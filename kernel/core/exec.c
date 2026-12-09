
#define LOG_MODULE "EXEC"

#include "kernel/minmax.h"
#include "kernel/arch/vm.h"
#include "kernel/fs.h"
#include "asm/defs.h"
#include "kernel/arch/mm.h"
#include "kernel/defs.h"
#include "kernel/string.h"
#include "kernel/elf.h"
#include "kernel/log.h"
#include "kernel/limits.h"
#include "kernel/types.h"
#include "kernel/vma.h"
#include "kernel/proc.h"
#include "kernel/errno.h"

// build_test generates build/gen/kernel/init_code.h.
// Present: exec("/init") loads the embedded user image.
// Absent: exec("/init") is resolved through the mounted filesystem.
#if __has_include("kernel/init_code.h")
#include "kernel/init_code.h"
#define HAVE_EMBEDDED_INIT 1
#else
#define HAVE_EMBEDDED_INIT 0
#endif

// Gap between the end of the main image and the interpreter mapping.
#define EXEC_INTERP_GAP PGSIZE

struct elf_section_range {
	uint64 start;
	uint64 end;
};

// Result of loading an image and its optional PT_INTERP interpreter.
struct elf_load_info {
	uint64 va_start;    // lowest mapped address
	uint64 va_end;	    // end of the highest mapped address, page aligned
	uint64 load_bias;   // AT_PHDR bias of the main image
	uint64 entry;	    // process entry: eh.entry, or interpreter entry
			    // plus the interpreter bias
	uint64 interp_base; // AT_BASE, the interpreter load base, 0 if static
};

#if defined(__riscv)
#define ELF_EXPECTED_MACHINE EM_RISCV
#elif defined(__loongarch64) || defined(__loongarch__)
#define ELF_EXPECTED_MACHINE EM_LOONGARCH
#endif

int flags2perm(int flags)
{
	int perm = 0;
	if (flags & 0x1)
		perm |= PTE_EXEC;
	if (flags & 0x2)
		perm |= PTE_WRITE;
	if (flags & 0x4)
		perm |= PTE_READ;
	return perm;
}

#define EXEC_MAX_PHDRS 16

#define AT_NULL 0
#define AT_PHDR 3
#define AT_PHENT 4
#define AT_PHNUM 5
#define AT_PAGESZ 6
#define AT_BASE 7
#define AT_ENTRY 9
#define AT_UID 11
#define AT_EUID 12
#define AT_GID 13
#define AT_EGID 14
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_EXECFN 31

struct elf_reader {
	struct vfs_inode *node;
	const uint8 *data;
	uint64 size;
};

static int writeback_vma_shared_file(struct Process *proc,
				     pagetable_t pagetable)
{
	for (int i = 0; i < NVMA; i++) {
		struct vm_area_struct *vma = &proc->vm_area[i];
		if (vma->used == 0)
			continue;

		uint64 len = vma->va_end - vma->va_start;
		if (vma->file == 0 || (vma->flags & MAP_TYPE) != MAP_SHARED ||
		    !(vma->vm_page_prot & PTE_WRITE))
			continue;
		int ret;
		if ((ret = writeback_vma_shared_mapping(
			 pagetable, vma, vma->va_start, len)) < 0) {
			return ret;
		}
	}
	return 0;
}

/**
 * free_pagetable_vma - release mmap VMAs owned by an old user pagetable
 *
 * @proc : Process whose VMA metadata is being cleared
 * @pagetable : User pagetable that still owns the mapped PTEs
 *
 * Context: Called after exec has committed to a new address space. It drops
 * old mmap pages and file references before the rest of the old user layout is
 * freed.
 * */
static void free_pagetable_vma(struct Process *proc, pagetable_t pagetable)
{
	for (int i = 0; i < NVMA; i++) {
		struct vm_area_struct *vma = &proc->vm_area[i];

		if (!vma->used)
			continue;

		if (vma->file != 0)
			remove_mapped_vma(proc, vma);

		uint64 len = vma->va_end - vma->va_start;
		kvmunmap(pagetable, vma->va_start, len, 1);

		if (vma->file != 0)
			fileclose(vma->file);

		memset(vma, 0, sizeof(*vma));
	}
}

static void free_user_layout(pagetable_t pagetable, uint64 heap_top,
			     uint64 stack_bottom, uint64 stack_top)
{
	if (heap_top > 0) {
		uint64 npage = PGROUNDUP(heap_top) / PGSIZE;
		uvmunmap(pagetable, 0, npage, 1);
	}

	if (stack_top > stack_bottom) {
		uint64 npage = PGROUNDUP(stack_top - stack_bottom) / PGSIZE;
		uvmunmap(pagetable, stack_bottom, npage, 1);
	}

	for (int i = 256; i < 512; i++) {
		pagetable[i] = 0;
	}

	freewalk(pagetable);
}

static int read_elf(struct elf_reader *reader, uint64 dst, uint64 off,
		    uint64 size)
{
	if (reader->data != 0) {
		if (off > reader->size || size > reader->size - off)
			return -1;
		memmove((void *) dst, reader->data + off, size);
		return size;
	}

	return vfs_read_at(reader->node, off, (uint8 *) dst, size);
}

/**
 * loadseg - Load a segment into pagetable
 * */
static int loadseg(pagetable_t pagetable, uint64 va, struct elf_reader *reader,
		   uint64 off, uint64 size)
{
	uint64 i = 0;
	while (i < size) {
		uint64 va_page = PGROUNDDOWN(va + i);
		uint64 offset = (va + i) - va_page;

		uint64 pa = walk_addr(pagetable, va_page);
		if (pa == 0) {
			LOG_WARN("loadseg: walk failed");
			return -1;
		}

		uint64 n = PGSIZE - offset;
		if (n > size - i) {
			n = size - i;
		}

		if (read_elf(reader, arch_pa_to_kva(pa) + offset, off + i, n) !=
		    n) {
			LOG_WARN("loadseg: readi failed");
			return -1;
		}
		i += n;
	}

	return 0;
}

int exec(char *path)
{
	char argv[1][PATH_MAX];

	strncpy(argv[0], path, PATH_MAX);
	argv[0][PATH_MAX - 1] = '\0';

	return execve_kernel(path, argv, 1);
}

int check_section_range(struct elf_reader *reader, struct elfhdr *eh,
			struct elf_section_range *range);

/**
 * read_phdrs - Read the whole program header table of an image
 *
 * @reader : ELF source
 * @eh : ELF header, already validated by check_section_range
 * @phs : Output table, must hold EXEC_MAX_PHDRS entries
 *
 * Context: check_section_range has already bounded eh->phnum to
 * EXEC_MAX_PHDRS and checked that eh->phentsize matches struct proghdr.
 *
 * Return: 0 on success, -ENOEXEC when a program header cannot be read
 * */
static int read_phdrs(struct elf_reader *reader, struct elfhdr *eh,
		      struct proghdr *phs)
{
	uint64 off = eh->phoff;
	for (int i = 0; i < eh->phnum; i++, off += sizeof(struct proghdr)) {
		if (read_elf(reader, (uint64) &phs[i], off,
			     sizeof(struct proghdr)) !=
		    sizeof(struct proghdr)) {
			LOG_WARN("exec: readi proghdr failed");
			return -ENOEXEC;
		}
	}

	return 0;
}

/**
 * map_load_segments - Map every PT_LOAD segment of an image at vaddr + bias
 *
 * @pagetable : User pagetable that receives the mappings
 * @reader : ELF source
 * @phs : Program header table of @reader
 * @phnum : Number of entries in @phs
 * @bias : Offset added to every segment vaddr
 *
 * Context: The caller must have validated the biased ranges first, because
 * mappages panics when a page is already mapped.
 *
 * Return: 0 on success, -ENOMEM when a segment cannot be mapped, -EIO when
 * the segment contents cannot be read
 * */
static int map_load_segments(pagetable_t pagetable, struct elf_reader *reader,
			     struct proghdr *phs, uint16 phnum, uint64 bias)
{
	for (int i = 0; i < phnum; i++) {
		struct proghdr ph = phs[i];
		if (ph.type != ELF_PT_LOAD || ph.memsz == 0)
			continue;

		uint64 va = ph.vaddr + bias;
		if (uvmalloc(pagetable, va, ph.memsz, flags2perm(ph.flags)) <
		    0) {
			LOG_WARN("exec: uvmalloc segment failed");
			return -ENOMEM;
		}

		if (loadseg(pagetable, va, reader, ph.off, ph.filesz) < 0) {
			LOG_WARN("exec: failed to read segment at 0x%x", va);
			return -EIO;
		}
	}

	return 0;
}

/**
 * load_elf - Load an ELF image and its PT_INTERP interpreter
 *
 * @reader : ELF source of the main image
 * @eh : Output ELF header of the main image
 * @user_pagetable : User pagetable that receives the mappings
 * @va_limit : First address that must stay unmapped, the user stack bottom
 * @info : Output load result
 *
 * Context: The main image is mapped at its literal p_vaddr. The interpreter
 * is an ET_DYN image whose vaddr starts at 0, so it is placed right after
 * the main image with EXEC_INTERP_GAP in between; otherwise both images
 * would claim the same pages and mappages would panic.
 *
 * For a dynamically linked image the process must start in the interpreter,
 * so info->entry becomes the interpreter entry plus the interpreter bias,
 * while the main image entry stays available through eh->entry for AT_ENTRY.
 *
 * Return: 0 on success, negative errno otherwise
 * */
int load_elf(struct elf_reader *reader, struct elfhdr *eh,
	     pagetable_t user_pagetable, uint64 va_limit,
	     struct elf_load_info *info)
{
	struct elf_section_range range = {0};
	int ret = check_section_range(reader, eh, &range);
	if (ret < 0)
		return ret;

	if (range.end > va_limit) {
		LOG_WARN("exec: image does not fit below the user stack");
		return -ENOMEM;
	}

	struct proghdr phs[EXEC_MAX_PHDRS];
	ret = read_phdrs(reader, eh, phs);
	if (ret < 0)
		return ret;

	info->load_bias = 0;
	info->interp_base = 0;
	info->entry = eh->entry;
	int have_load_bias = 0;
	int have_interp = 0;
	uint64 interp_off = 0;
	uint64 interp_filesz = 0;
	for (int i = 0; i < eh->phnum; i++) {
		struct proghdr ph = phs[i];
		if (ph.type == ELF_PT_INTERP) {
			if (have_interp) {
				LOG_WARN("exec: more than one PT_INTERP");
				return -ENOEXEC;
			}
			have_interp = 1;
			interp_off = ph.off;
			interp_filesz = ph.filesz;
			continue;
		}
		if (ph.type != ELF_PT_LOAD)
			continue;

		if (!have_load_bias) {
			info->load_bias = ph.vaddr - ph.off;
			have_load_bias = 1;
		}
	}

	ret = map_load_segments(user_pagetable, reader, phs, eh->phnum, 0);
	if (ret < 0)
		return ret;

	info->va_start = range.start;
	info->va_end = range.end;

	if (!have_interp)
		return 0;

	// Only the dynamic linker reads AT_PHDR, and it needs the main program
	// header table to be mapped. A static image may legitimately leave the
	// ELF header outside every PT_LOAD, so this is not checked above.
	if (eh->phoff > ~0ULL - info->load_bias) {
		LOG_WARN("exec: AT_PHDR overflows");
		return -ENOEXEC;
	}
	uint64 phdr_va = info->load_bias + eh->phoff;
	uint64 phdr_size = (uint64) eh->phnum * sizeof(struct proghdr);
	if (phdr_va < info->va_start || phdr_va >= info->va_end ||
	    info->va_end - phdr_va < phdr_size) {
		LOG_WARN("exec: program header table is not mapped");
		return -ENOEXEC;
	}

	char interp_path[PATH_MAX];
	if (interp_filesz < 2 || interp_filesz > sizeof(interp_path)) {
		LOG_WARN("exec: bad PT_INTERP size %d", interp_filesz);
		return -ENOEXEC;
	}
	if (read_elf(reader, (uint64) interp_path, interp_off, interp_filesz) !=
	    (int) interp_filesz) {
		LOG_WARN("exec: readi PT_INTERP failed");
		return -ENOEXEC;
	}
	if (interp_path[0] == '\0' || interp_path[interp_filesz - 1] != '\0') {
		LOG_WARN("exec: PT_INTERP is not a string");
		return -ENOEXEC;
	}

	struct vfs_inode *interp_node = vfs_namei(interp_path);
	if (interp_node == 0) {
		LOG_WARN("exec: interpreter not found: %s", interp_path);
		return -ENOENT;
	}

	struct elf_reader interp_reader = {0};
	interp_reader.node = interp_node;
	struct elfhdr interp_eh;
	struct elf_section_range interp_range = {0};

	ret = check_section_range(&interp_reader, &interp_eh, &interp_range);
	if (ret < 0) {
		vfs_iput(interp_node);
		return ret;
	}

	// The interpreter is relocated by itself at runtime, so it has to be
	// an ET_DYN image; an ET_EXEC interpreter cannot survive the bias.
	if (interp_eh.type != ET_DYN) {
		LOG_WARN("exec: interpreter %s is not ET_DYN", interp_path);
		vfs_iput(interp_node);
		return -ENOEXEC;
	}

	// The main program header table is no longer needed, reuse the buffer.
	ret = read_phdrs(&interp_reader, &interp_eh, phs);
	if (ret < 0) {
		vfs_iput(interp_node);
		return ret;
	}

	// Only one level of interpretation is supported.
	for (int i = 0; i < interp_eh.phnum; i++) {
		if (phs[i].type != ELF_PT_INTERP)
			continue;
		LOG_WARN("exec: interpreter %s has its own PT_INTERP",
			 interp_path);
		vfs_iput(interp_node);
		return -ENOEXEC;
	}

	uint64 base = PGROUNDUP(range.end) + EXEC_INTERP_GAP;
	uint64 span = interp_range.end - interp_range.start;
	if (base < interp_range.start) {
		LOG_WARN("exec: interpreter bias underflows");
		vfs_iput(interp_node);
		return -ENOMEM;
	}
	if (base > va_limit || span > va_limit - base) {
		LOG_WARN("exec: interpreter does not fit below the user stack");
		vfs_iput(interp_node);
		return -ENOMEM;
	}

	uint64 interp_bias = base - interp_range.start;

	// The process starts in the interpreter, so its entry has to be
	// biased and must land inside the mapping just validated.
	if (interp_eh.entry > ~0ULL - interp_bias) {
		LOG_WARN("exec: interpreter entry overflows");
		vfs_iput(interp_node);
		return -ENOEXEC;
	}
	uint64 interp_entry = interp_eh.entry + interp_bias;
	if (interp_entry < base || interp_entry >= base + span) {
		LOG_WARN("exec: interpreter entry is outside its mapping");
		vfs_iput(interp_node);
		return -ENOEXEC;
	}

	ret = map_load_segments(user_pagetable, &interp_reader, phs,
				interp_eh.phnum, interp_bias);
	vfs_iput(interp_node);
	if (ret < 0)
		return ret;

	info->entry = interp_entry;
	info->interp_base = base;
	if (base + span > info->va_end)
		info->va_end = base + span;

	return 0;
}

int check_section_range(struct elf_reader *reader, struct elfhdr *eh,
			struct elf_section_range *range)
{
	if (read_elf(reader, (uint64) eh, 0, sizeof(struct elfhdr)) !=
	    sizeof(struct elfhdr)) {
		LOG_WARN("exec: readi failed");
		return -ENOEXEC;
	}

	if (eh->magic != ELF_MAGIC) {
		LOG_WARN("exec: magic number is not ELF_MAGIC");
		return -ENOEXEC;
	}

	if (eh->elf[ELF_EI_CLASS - ELF_EI_SKIP] != ELF_CLASS64 ||
	    eh->elf[ELF_EI_DATA - ELF_EI_SKIP] != ELF_DATA_LSB) {
		LOG_WARN("exec: not a 64-bit little endian ELF");
		return -ENOEXEC;
	}

#ifdef ELF_EXPECTED_MACHINE
	if (eh->machine != ELF_EXPECTED_MACHINE) {
		LOG_WARN("exec: wrong e_machine: %d", eh->machine);
		return -ENOEXEC;
	}
#endif

	if (eh->phnum > EXEC_MAX_PHDRS) {
		LOG_WARN("exec: too many program headers: %d", eh->phnum);
		return -ENOEXEC;
	}

	if (eh->phentsize != sizeof(struct proghdr) ||
	    eh->phoff > ~0ULL - ((uint64) eh->phnum * eh->phentsize)) {
		LOG_WARN("exec: bad program header table");
		return -ENOEXEC;
	}

	uint64 start = ~0ULL;
	uint64 end = 0;
	uint64 seg_starts[EXEC_MAX_PHDRS];
	uint64 seg_ends[EXEC_MAX_PHDRS];
	int nseg = 0;
	uint64 off = eh->phoff;
	for (int i = 0; i < eh->phnum; i++, off += eh->phentsize) {
		struct proghdr ph;
		if (read_elf(reader, (uint64) &ph, off, sizeof(ph)) !=
		    sizeof(ph)) {
			LOG_WARN("exec: readi proghdr failed");
			return -ENOEXEC;
		}

		if (ph.type != ELF_PT_LOAD)
			continue;
		if (ph.filesz > ph.memsz || ph.memsz > ~0ULL - ph.vaddr) {
			LOG_WARN("exec: bad PT_LOAD sizes");
			return -ENOEXEC;
		}
		if (ph.memsz == 0)
			continue;

		uint64 seg_end = ph.vaddr + ph.memsz;
		if (seg_end > ~0ULL - (PGSIZE - 1)) {
			LOG_WARN("exec: PT_LOAD range overflows");
			return -ENOEXEC;
		}

		uint64 seg_start = PGROUNDDOWN(ph.vaddr);
		seg_end = PGROUNDUP(seg_end);

		// mappages panics on an already mapped page, so reject segments
		// that would share a page with an earlier one.
		for (int j = 0; j < nseg; j++) {
			if (seg_start < seg_ends[j] && seg_starts[j] < seg_end) {
				LOG_WARN("exec: overlapping PT_LOAD segments");
				return -ENOEXEC;
			}
		}
		seg_starts[nseg] = seg_start;
		seg_ends[nseg] = seg_end;
		nseg++;

		start = min_u64(start, seg_start);
		end = max_u64(end, seg_end);
	}

	if (start >= end) {
		LOG_WARN("exec: ELF image has no loadable segment");
		return -ENOEXEC;
	}

	range->start = start;
	range->end = end;
	return 0;
}

int execve_kernel(char *path, char argv[][PATH_MAX], int argc)
{
	if (path == 0)
		return -EFAULT;
	if (path[0] == '\0')
		return -ENOENT;

	if (argc <= 0 || argc > EXEC_MAX_ARGS)
		return -E2BIG;

	if (argv[0][0] == '\0')
		return -EINVAL;

	int error = -ENOEXEC;
	struct elf_load_info info = {0};
	struct Process *current_proc = get_proc();
	struct elf_reader reader = {0};

	struct elfhdr eh;
	struct vfs_inode *node = 0;

	pagetable_t user_pagetable = 0;
	uint64 new_heap_top = 0;
	uint64 new_stack_bottom = 0;
	uint64 new_stack_top = 0;

#if HAVE_EMBEDDED_INIT
	if (strcmp(path, "/init") == 0) {
		reader.data = init_code;
		reader.size = init_code_len;
	} else
#endif
	{
		node = vfs_namei(path);
		if (node == 0) {
			LOG_WARN("exec: namei failed, path: %s", path);
			return -ENOENT;
		}
		reader.node = node;
	}

	// The user stack has a fixed mapping for the lifetime of this image.
	acquire(&current_proc->lock);
	uint64 stack_size = PGROUNDDOWN(current_proc->limits.stack.rlim_cur);
	release(&current_proc->lock);
	if (stack_size == 0) {
		LOG_WARN("exec: stack rlimit is zero");
		error = -E2BIG;
		goto bad_unlock_node;
	}

	uint64 user_stack_top = USER_VA_TOP;
	uint64 user_stack_bottom = user_stack_top - stack_size;

	user_pagetable = uvmcreate();
	if (user_pagetable == 0) {
		error = -ENOMEM;
		LOG_WARN("exec: uvmcreate failed");
		goto bad_unlock_node;
	}

	int r = load_elf(&reader, &eh, user_pagetable, user_stack_bottom,
			 &info);
	if (r < 0) {
		error = r;
		goto bad_unlock_node;
	}

	if (node != 0) {
		// iunlockput(node);
		vfs_iput(node);
		node = 0;
	}

	uint64 sz = PGROUNDUP(info.va_end);

	// Protection Page
	if (uvmalloc(user_pagetable, sz, PGSIZE, 0) < 0) {
		error = -ENOMEM;
		LOG_WARN("uvmalloc failed");
		goto bad;
	}

	uint64 new_heap_bottom = sz + PGSIZE;
	new_heap_top = sz + PGSIZE;

	if (uvmalloc(user_pagetable, user_stack_bottom, stack_size,
		     PTE_READ | PTE_WRITE) < 0) {
		LOG_WARN("exec: failed to map the user stack");
		error = -ENOMEM;
		goto bad;
	}

	new_stack_bottom = user_stack_bottom;
	new_stack_top = user_stack_top;

	error = -E2BIG;
	uint64 sp = user_stack_top;
	uint64 argv_ptr[EXEC_MAX_ARGS + 1] = {0};
	for (int i = argc - 1; i >= 0; i--) {
		int len = strlen(argv[i]) + 1;
		sp -= len;
		sp &= ~0x0FUL;
		if (sp < user_stack_bottom) {
			LOG_WARN("exec: argv does not fit on the user stack");
			goto bad;
		}

		if (copyout(user_pagetable, (char *) sp, (uint64) argv[i],
			    len) < 0) {
			LOG_WARN("exec: failed to copy argv to user memory");
			goto bad;
		}

		argv_ptr[i] = sp;
	}
	argv_ptr[argc] = 0;

	uint8 random_bytes[16] = {0};
	sp -= sizeof(random_bytes);
	if (sp < user_stack_bottom) {
		LOG_WARN("exec: AT_RANDOM does not fit on the user stack");
		goto bad;
	}
	if (copyout(user_pagetable, (char *) sp, (uint64) random_bytes,
		    sizeof(random_bytes)) < 0) {
		LOG_WARN("exec: failed to copy AT_RANDOM to user memory");
		goto bad;
	}
	uint64 random_user = sp;

	sp &= ~0x0F;

	// Linux-style initial stack for ELF _start: argc, argv[], NULL,
	// envp NULL, then auxv key/value pairs.
	// NOTE: The following content will be used by musl or glibc, not the
	// kernel.
	// website:
	// https://git.musl-libc.org/cgit/musl/tree/src/env/__libc_start_main.c
	uint64 ustack[1 + EXEC_MAX_ARGS + 1 + 1 + 28] = {0};
	int n = 0;
	ustack[n++] = argc;
	for (int i = 0; i < argc; i++)
		ustack[n++] = argv_ptr[i];
	ustack[n++] = 0; // argv terminator
	ustack[n++] = 0; // envp terminator; envp is not populated yet
	// NOTE: AT_PHDR and AT_ENTRY are already runtime addresses because the
	// main image is loaded at its literal p_vaddr. If PIE (ET_DYN) support
	// is added later, both must be shifted by the main image bias.
	ustack[n++] = AT_PHDR;
	ustack[n++] = info.load_bias + eh.phoff;
	ustack[n++] = AT_PHENT;
	ustack[n++] = sizeof(struct proghdr);
	ustack[n++] = AT_PHNUM;
	ustack[n++] = eh.phnum;
	ustack[n++] = AT_PAGESZ;
	ustack[n++] = PGSIZE;
	ustack[n++] = AT_ENTRY;
	ustack[n++] = eh.entry;
	if (info.interp_base != 0) {
		// The dynamic linker starts first and jumps to AT_ENTRY itself.
		ustack[n++] = AT_BASE;
		ustack[n++] = info.interp_base;
	}
	ustack[n++] = AT_UID;
	ustack[n++] = 0;
	ustack[n++] = AT_EUID;
	ustack[n++] = 0;
	ustack[n++] = AT_GID;
	ustack[n++] = 0;
	ustack[n++] = AT_EGID;
	ustack[n++] = 0;
	ustack[n++] = AT_SECURE;
	ustack[n++] = 0;
	ustack[n++] = AT_RANDOM;
	ustack[n++] = random_user;
	ustack[n++] = AT_EXECFN;
	ustack[n++] = argv_ptr[0];
	ustack[n++] = AT_NULL;
	ustack[n++] = 0;

	sp -= n * sizeof(uint64);
	sp &= ~0x0F;
	if (sp < user_stack_bottom) {
		LOG_WARN("exec: auxv does not fit on the user stack");
		goto bad;
	}

	if (copyout(user_pagetable, (char *) sp, (uint64) ustack,
		    n * sizeof(uint64)) < 0) {
		LOG_WARN("exec: failed to copy auxv to user memory");
		goto bad;
	}

	pagetable_t old_pagetable = current_proc->pagetable;
	// NOTE: Do not copy struct Process here. The fd table is part of
	// Process, so raising PROCESS_MAX_OPEN_FILES can make a full stack copy
	// overflow the one-page kernel stack during fork+exec. Only these
	// layout fields are needed to release the old user page table.
	uint64 old_heap_top = current_proc->heap_top;
	uint64 old_stack_bottom = current_proc->stack_bottom;
	uint64 old_stack_top = current_proc->stack_top;

	acquiresleep(&vma_lifecycle_lock);
	int ret = writeback_vma_shared_file(current_proc, old_pagetable);
	if (ret < 0) {
		error = ret;
		releasesleep(&vma_lifecycle_lock);
		goto bad;
	}

	current_proc->pagetable = user_pagetable;
	arch_switch_to_process(user_pagetable);
	current_proc->heap_bottom = new_heap_bottom;
	current_proc->heap_top = new_heap_top;
	current_proc->stack_bottom = user_stack_bottom;
	current_proc->stack_top = user_stack_top;

	current_proc->trapframe->sp = sp;
	current_proc->trapframe->a0 = argc;
	current_proc->trapframe->a1 = sp + sizeof(uint64);
	current_proc->trapframe->arch_epc = info.entry;

	// Signal state belongs to the old image: drop pending signals and
	// handler registrations; sig_blocked is preserved (POSIX).
	signal_reset_on_exec(current_proc);

	if (old_heap_top > 0 || old_stack_top > old_stack_bottom) {
		free_pagetable_vma(current_proc, old_pagetable);
		free_user_layout(old_pagetable, old_heap_top, old_stack_bottom,
				 old_stack_top);
	}
	releasesleep(&vma_lifecycle_lock);
	LOG_TRACE("exec: program loaded to 0x%x", info.entry);
	return 0;

bad_unlock_node:
	if (node != 0)
		vfs_iput(node);
bad:
	if (user_pagetable != 0) {
		if (new_heap_top == 0)
			new_heap_top = PGROUNDUP(info.va_end);
		free_user_layout(user_pagetable, new_heap_top, new_stack_bottom,
				 new_stack_top);
	}
	return error;
}
