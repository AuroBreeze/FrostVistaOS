// Dynamic ELF loading regression test for execve().
//
// The test crafts ELF images at runtime, writes them into the root filesystem
// and then checks both sides of the dynamic loading contract:
//
//   * success path: the process must start inside the PT_INTERP interpreter
//     (not at the main image entry) and must receive a correct auxv.
//   * rejection paths: every guard in load_elf() has to return an errno
//     instead of reaching mappages, which panics on an already mapped page.
//
// The interpreter is a tiny position independent stub. It dumps the initial
// stack and exits with a checksum over six auxv values, so the parent can
// verify AT_PHDR / AT_PHENT / AT_PHNUM / AT_PAGESZ / AT_ENTRY / AT_BASE
// without needing a real dynamic linker in the image.
//
// The stub assumes argc == 1, which keeps every auxv slot at a fixed offset
// from the initial stack pointer:
//   sp+0 argc, sp+8 argv[0], sp+16 argv NULL, sp+24 envp NULL,
//   sp+32 AT_PHDR key, sp+40 value, ... AT_ENTRY value at sp+104,
//   AT_BASE value at sp+120.

#include "user/user.h"
#include "user/libtest.h"

#define PGSIZE 4096
#define IMG_SIZE 0x2000

#define ET_EXEC 2
#define ET_DYN 3

#define PT_LOAD 1
#define PT_INTERP 3

#define PF_X 0x1
#define PF_W 0x2
#define PF_R 0x4

#define EHDR_SIZE 64
#define PHDR_SIZE 56
#define PHDR_OFF 64
#define STR_OFF 256

#define MAIN_VADDR 0x10000
#define MAIN_LOAD_SIZE 0x1000
#define INTERP_VADDR 0x0
#define INTERP_LOAD_SIZE 0x1000
#define INTERP_CODE_OFF 0x100
#define INTERP_ENTRY 0x100
#define INTERP_GAP PGSIZE

#if defined(__riscv)
#define EM_MACHINE 0xF3
// write(1, sp, 256); exit((AT_PHDR+AT_PHENT+AT_PHNUM+AT_PAGESZ+AT_ENTRY+AT_BASE) & 0xff)
static const uint32 stub_words[] = {
	0x00100513, 0x00010593, 0x10000613, 0x04000893, 0x00000073,
	0x02813283, 0x03813303, 0x006282b3, 0x04813303, 0x006282b3,
	0x05813303, 0x006282b3, 0x06813303, 0x006282b3, 0x07813303,
	0x006282b3, 0x0ff2f513, 0x05d00893, 0x00000073,
};
#elif defined(__loongarch64) || defined(__loongarch__)
#define EM_MACHINE 0x102
static const uint32 stub_words[] = {
	0x03800404, 0x00150065, 0x03840006, 0x0381000b, 0x002b0000,
	0x28c0a06c, 0x28c0e06d, 0x0010b58c, 0x28c1206d, 0x0010b58c,
	0x28c1606d, 0x0010b58c, 0x28c1a06d, 0x0010b58c, 0x28c1e06d,
	0x0010b58c, 0x0343fd84, 0x0381740b, 0x002b0000,
};
#else
#error "unsupported architecture"
#endif

static uint8 main_img[IMG_SIZE];
static uint8 interp_img[IMG_SIZE];

static void memzero(uint8 *p, uint64 n)
{
	for (uint64 i = 0; i < n; i++)
		p[i] = 0;
}

static uint64 str_len(const char *s)
{
	uint64 n = 0;
	while (s[n] != '\0')
		n++;
	return n;
}

static void put16(uint8 *b, uint64 off, uint16 v)
{
	b[off] = (uint8)(v & 0xff);
	b[off + 1] = (uint8)((v >> 8) & 0xff);
}

static void put32(uint8 *b, uint64 off, uint32 v)
{
	for (int i = 0; i < 4; i++)
		b[off + i] = (uint8)((v >> (8 * i)) & 0xff);
}

static void put64(uint8 *b, uint64 off, uint64 v)
{
	for (int i = 0; i < 8; i++)
		b[off + i] = (uint8)((v >> (8 * i)) & 0xff);
}

static void put_str(uint8 *b, uint64 off, const char *s, uint64 n)
{
	for (uint64 i = 0; i < n; i++)
		b[off + i] = (uint8)s[i];
}

static void elf_header(uint8 *b, uint16 etype, uint16 machine, uint64 entry,
		       uint64 phoff, uint16 phnum)
{
	memzero(b, IMG_SIZE);
	b[0] = 0x7f;
	b[1] = 'E';
	b[2] = 'L';
	b[3] = 'F';
	b[4] = 2; // ELFCLASS64
	b[5] = 1; // ELFDATA2LSB
	b[6] = 1; // EV_CURRENT
	put16(b, 16, etype);
	put16(b, 18, machine);
	put32(b, 20, 1);
	put64(b, 24, entry);
	put64(b, 32, phoff);
	put64(b, 40, 0);
	put32(b, 48, 0);
	put16(b, 52, EHDR_SIZE);
	put16(b, 54, PHDR_SIZE);
	put16(b, 56, phnum);
}

static void set_phdr(uint8 *b, uint64 phoff, int idx, uint32 type,
		     uint32 flags, uint64 off, uint64 vaddr, uint64 filesz,
		     uint64 memsz)
{
	uint64 p = phoff + (uint64)idx * PHDR_SIZE;
	put32(b, p + 0, type);
	put32(b, p + 4, flags);
	put64(b, p + 8, off);
	put64(b, p + 16, vaddr);
	put64(b, p + 24, vaddr);
	put64(b, p + 32, filesz);
	put64(b, p + 40, memsz);
	put64(b, p + 48, PGSIZE);
}

// A main image with a single executable PT_LOAD and one PT_INTERP.
static void build_main(uint8 *b, const char *interp)
{
	uint64 n = str_len(interp) + 1;
	elf_header(b, ET_EXEC, EM_MACHINE, MAIN_VADDR, PHDR_OFF, 2);
	set_phdr(b, PHDR_OFF, 0, PT_LOAD, PF_R | PF_X, 0, MAIN_VADDR,
		 MAIN_LOAD_SIZE, MAIN_LOAD_SIZE);
	set_phdr(b, PHDR_OFF, 1, PT_INTERP, 0, STR_OFF, 0, n, 0);
	put_str(b, STR_OFF, interp, n);
}

// A minimal ET_DYN interpreter holding the auxv checksum stub.
static void build_interp(uint8 *b)
{
	uint64 words = sizeof(stub_words) / sizeof(stub_words[0]);
	elf_header(b, ET_DYN, EM_MACHINE, INTERP_ENTRY, PHDR_OFF, 1);
	set_phdr(b, PHDR_OFF, 0, PT_LOAD, PF_R | PF_X, 0, INTERP_VADDR,
		 INTERP_LOAD_SIZE, INTERP_LOAD_SIZE);
	for (uint64 i = 0; i < words; i++)
		put32(b, INTERP_CODE_OFF + i * 4, stub_words[i]);
}

static int write_file(const char *path, const uint8 *buf, uint64 size)
{
	unlinkat(AT_FDCWD, path, 0);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
	if (fd < 0) {
		printf("open(%s) -> %d\n", path, fd);
		return -1;
	}
	long n = write(fd, (const char *)buf, size);
	close(fd);
	if (n != (long)size) {
		printf("write(%s) -> %d, want %d\n", path, (int)n, (int)size);
		return -1;
	}
	return 0;
}

// Executes @path in a child and reports the raw errno execve() returned.
// A negative result means the kernel accepted the image and the child died
// while running it, which is exactly what must not happen for a bad image.
static int execve_errno(const char *path)
{
	int pid = fork();
	if (pid < 0)
		return -3;
	if (pid == 0) {
		char *argv[] = {"execve-dyn", 0};
		char *envp[] = {0};
		long r = execve(path, argv, envp);
		exit(r < 0 ? (int)(-r) : 200);
	}
	int status = 0;
	waitpid(pid, &status, 0);
	if (status & 0xff)
		return -2;
	return (status >> 8) & 0xff;
}

static void expect_errno(const char *what, const char *path, int want)
{
	int got = execve_errno(path);
	printf("%s: execve(%s) -> %d, want %d\n", what, path, got, want);
	TEST_ASSERT(got == want, "execve_dyn", what);
}

// The kernel must start the interpreter and hand it a correct auxv.
static void test_dynamic_start(void)
{
	TEST_START("execve_dyn_start");

	build_main(main_img, "/dyn-interp.elf");
	build_interp(interp_img);
	TEST_ASSERT(write_file("/dyn-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_start", "should write the main image");
	TEST_ASSERT(write_file("/dyn-interp.elf", interp_img, IMG_SIZE) == 0,
		    "execve_dyn_start", "should write the interpreter image");

	uint64 at_phdr = MAIN_VADDR + PHDR_OFF;
	uint64 at_phent = PHDR_SIZE;
	uint64 at_phnum = 2;
	uint64 at_pagesz = PGSIZE;
	uint64 at_entry = MAIN_VADDR;
	uint64 at_base = MAIN_VADDR + MAIN_LOAD_SIZE + INTERP_GAP;
	uint64 sum = at_phdr + at_phent + at_phnum + at_pagesz + at_entry +
		     at_base;
	int want = (int)(sum & 0xff);

	printf("expect AT_PHDR=0x%x AT_ENTRY=0x%x AT_BASE=0x%x checksum=%d\n",
	       (int)at_phdr, (int)at_entry, (int)at_base, want);

	int pid = fork();
	TEST_ASSERT(pid >= 0, "execve_dyn_start", "fork should succeed");
	if (pid == 0) {
		char *argv[] = {"execve-dyn", 0};
		char *envp[] = {0};
		execve("/dyn-main.elf", argv, envp);
		exit(201);
	}

	int status = 0;
	TEST_ASSERT(waitpid(pid, &status, 0) == pid, "execve_dyn_start",
		    "waitpid should collect the dynamic child");
	printf("dynamic child status=0x%x, want exit %d\n", status, want);
	TEST_ASSERT(status == (want << 8), "execve_dyn_start",
		    "the interpreter must run and report the auxv checksum");
	TEST_PASS("execve_dyn_start");
}

static void test_interpreter_missing(void)
{
	TEST_START("execve_dyn_interp_missing");
	build_main(main_img, "/no-such-interp.elf");
	TEST_ASSERT(write_file("/n1-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_interp_missing", "should write the main image");
	expect_errno("interpreter missing", "/n1-main.elf", ENOENT);
	TEST_PASS("execve_dyn_interp_missing");
}

static void test_interpreter_not_dyn(void)
{
	TEST_START("execve_dyn_interp_not_dyn");
	build_main(main_img, "/n2-interp.elf");
	build_interp(interp_img);
	put16(interp_img, 16, ET_EXEC);
	TEST_ASSERT(write_file("/n2-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_interp_not_dyn", "should write the main image");
	TEST_ASSERT(write_file("/n2-interp.elf", interp_img, IMG_SIZE) == 0,
		    "execve_dyn_interp_not_dyn",
		    "should write the interpreter image");
	expect_errno("interpreter is ET_EXEC", "/n2-main.elf", ENOEXEC);
	TEST_PASS("execve_dyn_interp_not_dyn");
}

static void test_two_interp(void)
{
	TEST_START("execve_dyn_two_interp");
	build_main(main_img, "/n3-interp.elf");
	put16(main_img, 56, 3);
	set_phdr(main_img, PHDR_OFF, 2, PT_INTERP, 0, STR_OFF, 0, 15, 0);
	TEST_ASSERT(write_file("/n3-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_two_interp", "should write the main image");
	expect_errno("two PT_INTERP", "/n3-main.elf", ENOEXEC);
	TEST_PASS("execve_dyn_two_interp");
}

static void test_interp_has_interp(void)
{
	TEST_START("execve_dyn_interp_has_interp");
	build_main(main_img, "/n4-interp.elf");
	build_interp(interp_img);
	put16(interp_img, 56, 2);
	set_phdr(interp_img, PHDR_OFF, 1, PT_INTERP, 0, STR_OFF, 0, 15, 0);
	put_str(interp_img, STR_OFF, "/n4-interp.elf", 15);
	TEST_ASSERT(write_file("/n4-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_interp_has_interp",
		    "should write the main image");
	TEST_ASSERT(write_file("/n4-interp.elf", interp_img, IMG_SIZE) == 0,
		    "execve_dyn_interp_has_interp",
		    "should write the interpreter image");
	expect_errno("interpreter with its own PT_INTERP", "/n4-main.elf",
		     ENOEXEC);
	TEST_PASS("execve_dyn_interp_has_interp");
}

static void test_interp_path_too_long(void)
{
	TEST_START("execve_dyn_interp_too_long");
	build_main(main_img, "/n5-interp.elf");
	put64(main_img, PHDR_OFF + PHDR_SIZE + 32, 129);
	TEST_ASSERT(write_file("/n5-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_interp_too_long",
		    "should write the main image");
	expect_errno("PT_INTERP larger than PATH_MAX", "/n5-main.elf", ENOEXEC);
	TEST_PASS("execve_dyn_interp_too_long");
}

static void test_overlapping_load(void)
{
	TEST_START("execve_dyn_overlap");
	elf_header(main_img, ET_EXEC, EM_MACHINE, MAIN_VADDR, PHDR_OFF, 2);
	set_phdr(main_img, PHDR_OFF, 0, PT_LOAD, PF_R | PF_X, 0, MAIN_VADDR,
		 0x1000, 0x1000);
	set_phdr(main_img, PHDR_OFF, 1, PT_LOAD, PF_R | PF_W, 0,
		 MAIN_VADDR + 0xfff, 0x1000, 0x1000);
	TEST_ASSERT(write_file("/n6-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_overlap", "should write the main image");
	expect_errno("overlapping PT_LOAD", "/n6-main.elf", ENOEXEC);
	TEST_PASS("execve_dyn_overlap");
}

static void test_wrong_machine(void)
{
	TEST_START("execve_dyn_wrong_machine");
	build_main(main_img, "/n7-interp.elf");
	put16(main_img, 18, 0x9999);
	TEST_ASSERT(write_file("/n7-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_wrong_machine", "should write the main image");
	expect_errno("wrong e_machine", "/n7-main.elf", ENOEXEC);
	TEST_PASS("execve_dyn_wrong_machine");
}

static void test_bad_magic(void)
{
	TEST_START("execve_dyn_bad_magic");
	build_main(main_img, "/n8-interp.elf");
	main_img[0] = 0;
	TEST_ASSERT(write_file("/n8-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_bad_magic", "should write the main image");
	expect_errno("bad ELF magic", "/n8-main.elf", ENOEXEC);
	TEST_PASS("execve_dyn_bad_magic");
}

static void test_image_above_stack(void)
{
	TEST_START("execve_dyn_too_high");
	build_main(main_img, "/n9-interp.elf");
	put64(main_img, PHDR_OFF + 16, 0x8000000000ULL);
	put64(main_img, PHDR_OFF + 24, 0x8000000000ULL);
	TEST_ASSERT(write_file("/n9-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_too_high", "should write the main image");
	expect_errno("image above the user stack", "/n9-main.elf", ENOMEM);
	TEST_PASS("execve_dyn_too_high");
}

static void test_phdr_not_mapped(void)
{
	TEST_START("execve_dyn_phdr_unmapped");
	elf_header(main_img, ET_EXEC, EM_MACHINE, MAIN_VADDR, 0x1000, 2);
	set_phdr(main_img, 0x1000, 0, PT_LOAD, PF_R | PF_X, 0, MAIN_VADDR,
		 0x1000, 0x1000);
	set_phdr(main_img, 0x1000, 1, PT_INTERP, 0, STR_OFF, 0, 15, 0);
	put_str(main_img, STR_OFF, "/n10-interp.elf", 15);
	TEST_ASSERT(write_file("/n10-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_phdr_unmapped", "should write the main image");
	expect_errno("program header table not mapped", "/n10-main.elf",
		     ENOEXEC);
	TEST_PASS("execve_dyn_phdr_unmapped");
}

static void test_interp_entry_outside(void)
{
	TEST_START("execve_dyn_entry_outside");
	build_main(main_img, "/n11-interp.elf");
	build_interp(interp_img);
	put64(interp_img, 24, 0x2000);
	TEST_ASSERT(write_file("/n11-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_entry_outside", "should write the main image");
	TEST_ASSERT(write_file("/n11-interp.elf", interp_img, IMG_SIZE) == 0,
		    "execve_dyn_entry_outside",
		    "should write the interpreter image");
	expect_errno("interpreter entry outside its mapping", "/n11-main.elf",
		     ENOEXEC);
	TEST_PASS("execve_dyn_entry_outside");
}

static void test_interp_bias_underflow(void)
{
	TEST_START("execve_dyn_bias_underflow");
	build_main(main_img, "/n12-interp.elf");
	build_interp(interp_img);
	put64(interp_img, PHDR_OFF + 16, 0x8000000000ULL);
	put64(interp_img, PHDR_OFF + 24, 0x8000000000ULL);
	TEST_ASSERT(write_file("/n12-main.elf", main_img, IMG_SIZE) == 0,
		    "execve_dyn_bias_underflow",
		    "should write the main image");
	TEST_ASSERT(write_file("/n12-interp.elf", interp_img, IMG_SIZE) == 0,
		    "execve_dyn_bias_underflow",
		    "should write the interpreter image");
	expect_errno("interpreter bias underflow", "/n12-main.elf", ENOMEM);
	TEST_PASS("execve_dyn_bias_underflow");
}

int main(int argc, char **argv)
{
	TEST_START("execve_dyn");
	test_dynamic_start();
	test_interpreter_missing();
	test_interpreter_not_dyn();
	test_two_interp();
	test_interp_has_interp();
	test_interp_path_too_long();
	test_overlapping_load();
	test_wrong_machine();
	test_bad_magic();
	test_image_above_stack();
	test_phdr_not_mapped();
	test_interp_entry_outside();
	test_interp_bias_underflow();
	TEST_PASS("execve_dyn");
	shutdown();
}
