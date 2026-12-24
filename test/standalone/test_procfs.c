#include "user/user.h"
#include "user/libtest.h"
#include "asm/user.h"

#define TEST_NAME "procfs"
#define CHECK(expr) TEST_ASSERT(expr, TEST_NAME, #expr)

#ifndef SYS_getdents64
#define SYS_getdents64 61
#endif

static void test_mount(void)
{
	TEST_START("procfs_mount");
	int fd = open("/proc", O_RDONLY);
	CHECK(fd >= 0);
	close(fd);
}

static void test_version(void)
{
	TEST_START("procfs_version");

	int fd = open("/proc/version", O_RDONLY);
	CHECK(fd >= 0);

	char buf[64];
	int n = read(fd, buf, sizeof(buf));
	CHECK(n > 0);

	int m = read(fd, buf, sizeof(buf));
	CHECK(m == 0);

	close(fd);

	static const char expect[] = "FrostVistaOS";
	int ok = n >= 12;
	for (int i = 0; ok && i < 12; i++) {
		if (buf[i] != expect[i])
			ok = 0;
	}
	CHECK(ok);
}

static void test_readdir(void)
{
	TEST_START("procfs_readdir");

	int fd = open("/proc", O_RDONLY);
	CHECK(fd >= 0);

	char buf[512];
	int n = (int) arch_user_syscall3(SYS_getdents64, fd, (long) buf,
					 sizeof(buf));
	CHECK(n > 0);
	close(fd);

	static const char want[] = "version";
	int found = 0;
	for (int i = 0; i + 7 <= n; i++) {
		int k = 0;
		while (k < 7 && buf[i + k] == want[k])
			k++;
		if (k == 7) {
			found = 1;
			break;
		}
	}
	CHECK(found);
}

static void test_uptime(void)
{
	TEST_START("procfs_uptime");

	int fd = open("/proc/uptime", O_RDONLY);
	CHECK(fd >= 0);

	char buf[64];
	int n = read(fd, buf, sizeof(buf));
	CHECK(n > 0);
	close(fd);

	int has_digit = 0;
	int has_space = 0;
	for (int i = 0; i < n; i++) {
		if (buf[i] >= '0' && buf[i] <= '9')
			has_digit = 1;
		if (buf[i] == ' ')
			has_space = 1;
	}
	CHECK(has_digit);
	CHECK(has_space);
}

static void test_readonly(void)
{
	TEST_START("procfs_readonly");

	int fd = open("/proc/version", O_RDONLY);
	CHECK(fd >= 0);
	CHECK(write(fd, "x", 1) == -EBADF);
	close(fd);

	fd = open("/proc/version", O_RDWR);
	CHECK(fd >= 0);
	CHECK(write(fd, "x", 1) == -EINVAL);
	close(fd);

	CHECK(open("/proc/notexist", O_CREAT | O_RDWR) == -EIO);
	CHECK(open("/proc/version", O_WRONLY | O_TRUNC) == -EOPNOTSUPP);
	CHECK(mkdir("/proc/newdir", 0) == -EOPNOTSUPP);
	CHECK(unlinkat(AT_FDCWD, "/proc/version", 0) == -EOPNOTSUPP);
}

int main(int argc, char **argv)
{
	TEST_START(TEST_NAME);

	test_mount();
	test_version();
	test_readdir();
	test_uptime();
	test_readonly();

	TEST_PASS(TEST_NAME);
	shutdown();
	return 0;
}
