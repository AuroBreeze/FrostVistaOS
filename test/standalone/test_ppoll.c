#include "user/user.h"
#include "user/libtest.h"
#include "asm/user.h"

#define TEST_NAME "ppoll"
#define SYS_ppoll 73
#define POLLIN 0x0001
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010
#define POLLNVAL 0x0020
#define PIPE_CAPACITY 512
#define PROT_READ 0x1
#define MAP_PRIVATE 0x02
#define MAP_ANONYMOUS 0x20
#define PAGE_SIZE 4096

#define CHECK(expr) TEST_ASSERT(expr, TEST_NAME, #expr)

struct pollfd {
	int fd;
	short events;
	short revents;
};

static const struct linux_timespec no_wait = {0, 0};
static struct linux_timespec short_wait = {0, 20000000};
static const struct linux_timespec event_deadline = {5, 0};
static volatile int handled_signal;

static long poll_fds(const struct pollfd *fds, int count,
		    const struct linux_timespec *timeout)
{
	return arch_user_syscall6(SYS_ppoll, (long) fds, count, (long) timeout,
				  0, sizeof(uint64), 0);
}

static uint64 now_us(void)
{
	struct linux_timeval tv;
	CHECK(gettimeofday(&tv, 0) == 0);
	return tv.tv_sec * 1000000 + tv.tv_usec;
}

static void wait_for_child(int pid)
{
	int status;
	CHECK(waitpid(pid, &status, 0) == pid && status == 0);
}

static void test_argument_errors(void)
{
	TEST_START("ppoll_argument_errors");
	struct pollfd fd = {-1, POLLIN, 123};
	struct linux_timespec bad_timeout = {-1, 0};

	CHECK(poll_fds(&fd, -1, &no_wait) == -EINVAL);
	CHECK(poll_fds(&fd, 1024, &no_wait) == -EINVAL);
	CHECK(poll_fds(0, 1, &no_wait) == -EFAULT);
	CHECK(poll_fds((const struct pollfd *) 1, 1, &no_wait) == -EFAULT);
	CHECK(poll_fds(&fd, 1, (const struct linux_timespec *) 1) == -EFAULT);
	CHECK(poll_fds(&fd, 1, &bad_timeout) == -EINVAL);
	bad_timeout.tv_sec = 0;
	bad_timeout.tv_nsec = -1;
	CHECK(poll_fds(&fd, 1, &bad_timeout) == -EINVAL);
	bad_timeout.tv_nsec = 1000000000;
	CHECK(poll_fds(&fd, 1, &bad_timeout) == -EINVAL);
	CHECK(fd.fd == -1 && fd.events == POLLIN && fd.revents == 123);

	// Input is readable, but the page cannot receive revents.
	struct pollfd *read_only = mmap(0, PAGE_SIZE, PROT_READ,
				       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK((int64) read_only > 0);
	CHECK(poll_fds(read_only, 1, &no_wait) == -EFAULT);
	CHECK(munmap(read_only, PAGE_SIZE) == 0);
}

static void test_timeouts(void)
{
	TEST_START("ppoll_timeouts");
	int pipefd[2];
	CHECK(pipe2(pipefd, 0) == 0);
	struct pollfd fd = {pipefd[0], POLLIN, 123};

	CHECK(poll_fds(&fd, 1, &no_wait) == 0 && fd.revents == 0);
	CHECK(fd.fd == pipefd[0] && fd.events == POLLIN);
	fd.revents = 123;
	uint64 start = now_us();
	CHECK(poll_fds(&fd, 1, &short_wait) == 0 && fd.revents == 0);
	CHECK(now_us() - start >= 20000);

	CHECK(poll_fds(0, 0, &no_wait) == 0);
	start = now_us();
	CHECK(poll_fds(0, 0, &short_wait) == 0);
	CHECK(now_us() - start >= 20000);

	CHECK(close(pipefd[0]) == 0 && close(pipefd[1]) == 0);
}

static void test_readable_and_hangup(void)
{
	TEST_START("ppoll_readable_and_hangup");
	int first[2], second[2];
	CHECK(pipe2(first, 0) == 0 && pipe2(second, 0) == 0);
	struct pollfd fds[] = {{first[0], POLLIN, 0}, {second[0], POLLIN, 0}};

	int child = fork();
	CHECK(child >= 0);
	if (!child) {
		CHECK(nanosleep(&short_wait) == 0);
		CHECK(write(second[1], "x", 1) == 1);
		exit(0);
	}

	CHECK(close(second[1]) == 0);
	uint64 start = now_us();
	CHECK(poll_fds(fds, 2, &event_deadline) == 1);
	CHECK(now_us() - start < 5000000);
	CHECK(fds[0].revents == 0 && (fds[1].revents & POLLIN));
	wait_for_child(child);

	struct pollfd mixed[] = {
	    {second[0], POLLIN, 0},
	    {second[1], POLLIN, 0},
	    {-1, POLLIN, 123},
	    {first[0], POLLIN, 123},
	};
	CHECK(poll_fds(mixed, 4, &no_wait) == 2);
	CHECK(mixed[0].revents == (POLLIN | POLLHUP));
	CHECK(mixed[1].revents == POLLNVAL);
	CHECK(mixed[2].revents == 0 && mixed[3].revents == 0);

	char byte;
	CHECK(read(second[0], &byte, 1) == 1 && byte == 'x');
	mixed[0].events = 0;
	CHECK(poll_fds(mixed, 1, &no_wait) == 1);
	CHECK(mixed[0].revents == POLLHUP && read(second[0], &byte, 1) == 0);

	CHECK(close(second[0]) == 0);
	CHECK(close(first[0]) == 0 && close(first[1]) == 0);
}

static void test_writable_and_error(void)
{
	TEST_START("ppoll_writable_and_error");
	int pipefd[2];
	CHECK(pipe2(pipefd, 0) == 0);
	struct pollfd fds[] = {
	    {pipefd[0], POLLOUT, 0},
	    {pipefd[1], POLLIN | POLLOUT, 0},
	};
	CHECK(poll_fds(fds, 2, &no_wait) == 1);
	CHECK(fds[0].revents == 0 && fds[1].revents == POLLOUT);

	char block[PIPE_CAPACITY] = {0};
	CHECK(write(pipefd[1], block, sizeof(block)) == sizeof(block));
	CHECK(poll_fds(fds, 2, &no_wait) == 0);

	int child = fork();
	CHECK(child >= 0);
	if (!child) {
		char byte;
		CHECK(nanosleep(&short_wait) == 0);
		CHECK(read(pipefd[0], &byte, 1) == 1);
		exit(0);
	}

	CHECK(poll_fds(&fds[1], 1, 0) == 1 && fds[1].revents == POLLOUT);
	wait_for_child(child);
	CHECK(close(pipefd[0]) == 0);
	fds[1].events = 0;
	CHECK(poll_fds(&fds[1], 1, &no_wait) == 1 && fds[1].revents == POLLERR);
	CHECK(close(pipefd[1]) == 0);
}

static void test_writer_blocked_on_full_pipe(void)
{
	TEST_START("ppoll_writer_blocked_on_full_pipe");
	int pipefd[2];
	CHECK(pipe2(pipefd, 0) == 0);
	int child = fork();
	CHECK(child >= 0);
	if (!child) {
		char data[2 * PIPE_CAPACITY];
		CHECK(close(pipefd[0]) == 0);
		memset(data, 'x', sizeof(data));
		CHECK(write(pipefd[1], data, sizeof(data)) == sizeof(data));
		exit(0);
	}

	CHECK(close(pipefd[1]) == 0);
	struct pollfd fd = {pipefd[0], POLLIN, 0};
	char buf[PIPE_CAPACITY];
	for (int received = 0; received < 2 * PIPE_CAPACITY;) {
		CHECK(poll_fds(&fd, 1, &event_deadline) == 1);
		CHECK(fd.revents & POLLIN);
		int n = read(pipefd[0], buf, sizeof(buf));
		CHECK(n > 0);
		for (int i = 0; i < n; i++)
			CHECK(buf[i] == 'x');
		received += n;
	}
	wait_for_child(child);
	CHECK(poll_fds(&fd, 1, &no_wait) == 1 && fd.revents == POLLHUP);
	CHECK(close(pipefd[0]) == 0);
}

static void test_regular_file(void)
{
	TEST_START("ppoll_regular_file");
	const char *path = "/ppoll-test-file";
	int file = open(path, O_CREATE | O_TRUNC | O_RDWR);
	CHECK(file >= 0);
	char byte;
	CHECK(read(file, &byte, 1) == 0);
	struct pollfd fd = {file, POLLIN | POLLOUT, 0};
	CHECK(poll_fds(&fd, 1, &no_wait) == 1);
	CHECK(fd.revents == (POLLIN | POLLOUT));
	CHECK(close(file) == 0);
	CHECK(unlink(path) == 0);
}

static void test_close_wakeup(void)
{
	TEST_START("ppoll_close_wakeup");
	int reader[2], writer[2];
	CHECK(pipe2(reader, 0) == 0 && pipe2(writer, 0) == 0);
	int child = fork();
	CHECK(child >= 0);
	if (!child) {
		CHECK(close(reader[0]) == 0 && close(writer[1]) == 0);
		CHECK(nanosleep(&short_wait) == 0);
		CHECK(close(reader[1]) == 0 && close(writer[0]) == 0);
		exit(0);
	}

	CHECK(close(reader[1]) == 0 && close(writer[0]) == 0);
	struct pollfd read_end = {reader[0], 0, 0};
	struct pollfd write_end = {writer[1], 0, 0};
	CHECK(poll_fds(&read_end, 1, &event_deadline) == 1);
	CHECK(read_end.revents == POLLHUP);
	CHECK(poll_fds(&write_end, 1, &event_deadline) == 1);
	CHECK(write_end.revents == POLLERR);
	wait_for_child(child);
	CHECK(close(reader[0]) == 0 && close(writer[1]) == 0);
}

static void signal_handler(int sig)
{
	handled_signal = sig;
}

static void test_signal_interrupt(void)
{
	TEST_START("ppoll_signal_interrupt");
	struct sigaction action = {
	    .handler = (uint64) signal_handler,
	    .flags = SA_RESTORER,
	    .restorer = (uint64) __restore,
	};
	CHECK(rt_sigaction(SIGUSR1, &action, 0) == 0);

	int parent = getpid();
	int child = fork();
	CHECK(child >= 0);
	if (!child) {
		CHECK(nanosleep(&short_wait) == 0);
		CHECK(kill(parent, SIGUSR1) == 0);
		exit(0);
	}

	CHECK(poll_fds(0, 0, 0) == -EINTR);
	CHECK(handled_signal == SIGUSR1);
	wait_for_child(child);
}

int main(void)
{
	TEST_START(TEST_NAME);
	test_argument_errors();
	test_timeouts();
	test_readable_and_hangup();
	test_writable_and_error();
	test_writer_blocked_on_full_pipe();
	test_regular_file();
	test_close_wakeup();
	test_signal_interrupt();
	TEST_PASS(TEST_NAME);
	shutdown();
}
