#include "user/user.h"
#include "user/libtest.h"
#include "asm/user.h"

#define TEST_NAME "prlimit64"
#define SYS_prlimit64 261
#define SYS_fcntl 25
#define SYS_newfstatat 79
#define F_DUPFD 0
#define RLIMIT_STACK 3
#define RLIMIT_NOFILE 7
#define PAGE_SIZE 4096
#define TEST_STACK_LIMIT (PAGE_SIZE + 512)
#define CHECK(cond) TEST_ASSERT(cond, TEST_NAME, #cond)

struct rlimit64 {
	uint64 rlim_cur;
	uint64 rlim_max;
};

static const char test_path[] = "/prlimit64-test";

static long prlimit64(int pid, int resource, const struct rlimit64 *new_limit,
		      struct rlimit64 *old_limit)
{
	return arch_user_syscall4(SYS_prlimit64, pid, resource,
				  (long) new_limit, (long) old_limit);
}

static struct rlimit64 get_nofile_limit(void)
{
	struct rlimit64 limit;
	CHECK(prlimit64(0, RLIMIT_NOFILE, 0, &limit) == 0);
	return limit;
}

static void test_fd_limit(const struct rlimit64 *initial)
{
	int fd = open(test_path, O_CREATE | O_TRUNC | O_RDWR);
	CHECK(fd >= 0 && (uint64) fd + 2 < 42);
	CHECK(write(fd, "x", 1) == 1);
	CHECK(dup3(fd, 42, 0) == 42);

	struct rlimit64 limit = {(uint64) fd + 2, initial->rlim_max};
	struct rlimit64 old;
	CHECK(prlimit64(0, RLIMIT_NOFILE, &limit, &old) == 0);
	CHECK(old.rlim_cur == initial->rlim_cur && old.rlim_max == initial->rlim_max);
	CHECK(get_nofile_limit().rlim_cur == limit.rlim_cur);

	CHECK(dup3(fd, 42, 0) == -EBADF);
	CHECK(arch_user_syscall3(SYS_fcntl, fd, F_DUPFD, limit.rlim_cur) == -EINVAL);
	int pipefd[] = {-1, -1};
	CHECK(pipe2(pipefd, 0) == -EMFILE);
	CHECK(pipefd[0] == -1 && pipefd[1] == -1);
	int last_fd = dup(fd);
	CHECK(last_fd == fd + 1);
	CHECK(dup(fd) == -EMFILE);
	CHECK(open(test_path, O_WRONLY | O_TRUNC) == -EMFILE);
	uint64 stat_buf[16];
	CHECK(arch_user_syscall4(SYS_newfstatat, AT_FDCWD, (long) test_path,
				 (long) stat_buf, 0) == 0);
	CHECK(lseek(42, 0, 0) == 0);
	char byte;
	CHECK(read(42, &byte, 1) == 1 && byte == 'x');

	CHECK(close(last_fd) == 0);
	CHECK(close(42) == 0);
	CHECK(close(fd) == 0);
	CHECK(unlink(test_path) == 0);
	CHECK(prlimit64(0, RLIMIT_NOFILE, initial, 0) == 0);
}

static void test_inheritance(const struct rlimit64 *initial)
{
	struct rlimit64 limit = {42, initial->rlim_max};
	CHECK(prlimit64(0, RLIMIT_NOFILE, &limit, 0) == 0);
	int child = fork();
	CHECK(child >= 0);
	if (!child) {
		struct rlimit64 inherited = get_nofile_limit();
		CHECK(inherited.rlim_cur == limit.rlim_cur);
		CHECK(inherited.rlim_max == limit.rlim_max);
		struct rlimit64 child_limit = {17, 24};
		CHECK(prlimit64(0, RLIMIT_NOFILE, &child_limit, 0) == 0);
		char *argv[] = {TEST_NAME, "exec-child", 0};
		execv("/init", argv);
		CHECK(0);
	}

	int status;
	CHECK(waitpid(child, &status, 0) == child && status == 0);
	struct rlimit64 current = get_nofile_limit();
	CHECK(current.rlim_cur == limit.rlim_cur && current.rlim_max == limit.rlim_max);
	CHECK(prlimit64(0, RLIMIT_NOFILE, initial, 0) == 0);
}

static void test_stack_limit(void)
{
	struct rlimit64 initial;
	CHECK(prlimit64(0, RLIMIT_STACK, 0, &initial) == 0);
	CHECK(initial.rlim_cur == 16 * PAGE_SIZE && initial.rlim_max == initial.rlim_cur);
	struct rlimit64 reduced = {PAGE_SIZE - 1, initial.rlim_max};
	CHECK(prlimit64(0, RLIMIT_STACK, &reduced, 0) == 0);
	char *argv[] = {TEST_NAME, "stack-child", 0};
	CHECK(execv("/init", argv) == -E2BIG);

	reduced.rlim_cur = TEST_STACK_LIMIT;
	CHECK(prlimit64(0, RLIMIT_STACK, &reduced, 0) == 0);
	int child = fork();
	CHECK(child >= 0);
	if (!child) {
		struct rlimit64 inherited;
		CHECK(prlimit64(0, RLIMIT_STACK, 0, &inherited) == 0);
		CHECK(inherited.rlim_cur == reduced.rlim_cur);
		execv("/init", argv);
		CHECK(0);
	}

	int status;
	CHECK(waitpid(child, &status, 0) == child && status == 0);
	CHECK(prlimit64(0, RLIMIT_STACK, &initial, 0) == 0);
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "exec-child") == 0) {
		struct rlimit64 limit = get_nofile_limit();
		CHECK(limit.rlim_cur == 17 && limit.rlim_max == 24);
		exit(0);
	}
	if (argc == 2 && strcmp(argv[1], "stack-child") == 0) {
		struct rlimit64 limit;
		CHECK(prlimit64(0, RLIMIT_STACK, 0, &limit) == 0);
		CHECK(limit.rlim_cur == TEST_STACK_LIMIT);
		CHECK(limit.rlim_max == 16 * PAGE_SIZE);
		uint64 page = (uint64) &limit & ~(PAGE_SIZE - 1UL);
		const struct rlimit64 *below_stack = (void *) (page - PAGE_SIZE);
		CHECK(prlimit64(0, RLIMIT_STACK, below_stack, 0) == -EFAULT);
		exit(0);
	}

	TEST_START(TEST_NAME);
	struct rlimit64 initial;
	CHECK(prlimit64(getpid(), RLIMIT_NOFILE, 0, &initial) == 0);
	CHECK(initial.rlim_cur == 128 && initial.rlim_max == 128);
	CHECK(prlimit64(0, -1, 0, 0) == -EINVAL);
	struct rlimit64 invalid = {43, 42};
	CHECK(prlimit64(0, RLIMIT_NOFILE, &invalid, 0) == -EINVAL);
	invalid = (struct rlimit64){42, initial.rlim_max + 1};
	CHECK(prlimit64(0, RLIMIT_NOFILE, &invalid, 0) == -EPERM);

	test_fd_limit(&initial);
	test_inheritance(&initial);
	test_stack_limit();
	TEST_PASS(TEST_NAME);
	shutdown();
}
