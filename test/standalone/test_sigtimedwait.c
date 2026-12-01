#include "user/user.h"
#include "user/libtest.h"
#include "asm/user.h"

#define TEST_NAME "sigtimedwait"
#define SYS_rt_sigtimedwait 137
#define SIG_BLOCK 0
#define SIG_SETMASK 2
#define SIGUSR2 12
#define SHORT_WAIT_US 20000

#define CHECK(cond) TEST_ASSERT(cond, TEST_NAME, #cond)

static const struct linux_timespec no_wait = {0, 0};
static const struct linux_timespec short_wait = {0, SHORT_WAIT_US * 1000};
static const struct linux_timespec long_wait = {2, 0};
static volatile int handled_signal;

static long timedwait(const uint64 *set, const struct linux_timespec *timeout,
		      uint64 set_size)
{
	return arch_user_syscall4(SYS_rt_sigtimedwait, (long) set, 0,
				  (long) timeout, set_size);
}

static long wait_for_signal(const uint64 *set,
			    const struct linux_timespec *timeout)
{
	return timedwait(set, timeout, sizeof(*set));
}

static uint64 now_us(void)
{
	struct linux_timeval tv;
	CHECK(gettimeofday(&tv, 0) == 0);
	return tv.tv_sec * 1000000 + tv.tv_usec;
}

static void test_arguments(void)
{
	TEST_START("sigtimedwait_arguments");
	uint64 set = SIGMASK(SIGUSR1);
	struct linux_timespec bad_timeout = {-1, 0};

	CHECK(timedwait(&set, &no_wait, sizeof(uint32)) == -EINVAL);
	CHECK(wait_for_signal(0, &no_wait) == -EFAULT);
	CHECK(wait_for_signal((const uint64 *) 1, &no_wait) == -EFAULT);
	CHECK(wait_for_signal(&set, (const struct linux_timespec *) 1) ==
	      -EFAULT);
	CHECK(wait_for_signal(&set, &bad_timeout) == -EINVAL);
	bad_timeout = (struct linux_timespec){0, -1};
	CHECK(wait_for_signal(&set, &bad_timeout) == -EINVAL);
	bad_timeout.tv_nsec = 1000000000;
	CHECK(wait_for_signal(&set, &bad_timeout) == -EINVAL);
}

static void test_pending_signals(void)
{
	TEST_START("sigtimedwait_pending");
	uint64 usr1 = SIGMASK(SIGUSR1);
	uint64 usr2 = SIGMASK(SIGUSR2);
	uint64 both = usr1 | usr2;
	uint64 old_mask, current_mask, pending;
	CHECK(rt_sigprocmask(SIG_BLOCK, &both, &old_mask) == 0);
	CHECK(wait_for_signal(&usr1, &no_wait) == -EAGAIN);
	CHECK(kill(getpid(), SIGUSR2) == 0);
	CHECK(kill(getpid(), SIGUSR1) == 0);

	CHECK(wait_for_signal(&usr1, &no_wait) == SIGUSR1);
	CHECK(rt_sigpending(&pending) == 0 && (pending & both) == usr2);
	CHECK(wait_for_signal(&usr1, &no_wait) == -EAGAIN);
	CHECK(wait_for_signal(&both, &no_wait) == SIGUSR2);
	CHECK(rt_sigpending(&pending) == 0 && (pending & both) == 0);
	CHECK(rt_sigprocmask(SIG_BLOCK, 0, &current_mask) == 0);
	CHECK(current_mask == (old_mask | both));
	CHECK(rt_sigprocmask(SIG_SETMASK, &old_mask, 0) == 0);
}

static void test_timeout(void)
{
	TEST_START("sigtimedwait_timeout");
	uint64 set = SIGMASK(SIGUSR1);
	uint64 start = now_us();
	CHECK(wait_for_signal(&set, &short_wait) == -EAGAIN);
	CHECK(now_us() - start >= SHORT_WAIT_US);
}

static void expect_signal_from_child(int sig, const uint64 *set,
				     const struct linux_timespec *timeout,
				     long expected)
{
	int parent = getpid();
	int child = fork();
	CHECK(child >= 0);
	if (!child) {
		struct linux_timespec delay = short_wait;
		CHECK(nanosleep(&delay) == 0);
		CHECK(kill(parent, sig) == 0);
		exit(0);
	}

	CHECK(wait_for_signal(set, timeout) == expected);
	int status;
	CHECK(waitpid(child, &status, 0) == child && status == 0);
}

static void test_signal_wakeup(void)
{
	TEST_START("sigtimedwait_wakeup");
	uint64 set = SIGMASK(SIGUSR1);
	uint64 old_mask;
	CHECK(rt_sigprocmask(SIG_BLOCK, &set, &old_mask) == 0);
	expect_signal_from_child(SIGUSR1, &set, 0, SIGUSR1);
	expect_signal_from_child(SIGUSR1, &set, &long_wait, SIGUSR1);
	CHECK(wait_for_signal(&set, &no_wait) == -EAGAIN);
	CHECK(rt_sigprocmask(SIG_SETMASK, &old_mask, 0) == 0);
}

static void signal_handler(int sig)
{
	handled_signal = sig;
}

static void test_interruption(void)
{
	TEST_START("sigtimedwait_interruption");
	struct sigaction action = {
	    .handler = (uint64) signal_handler,
	    .flags = SA_RESTORER,
	    .restorer = (uint64) __restore,
	};
	uint64 set = SIGMASK(SIGUSR1);
	CHECK(rt_sigaction(SIGUSR2, &action, 0) == 0);
	expect_signal_from_child(SIGUSR2, &set, &long_wait, -EINTR);
	CHECK(handled_signal == SIGUSR2);
	handled_signal = 0;
	expect_signal_from_child(SIGUSR2, &set, 0, -EINTR);
	CHECK(handled_signal == SIGUSR2);
}

int main(void)
{
	TEST_START(TEST_NAME);
	test_arguments();
	test_pending_signals();
	test_timeout();
	test_signal_wakeup();
	test_interruption();
	TEST_PASS(TEST_NAME);
	shutdown();
}
