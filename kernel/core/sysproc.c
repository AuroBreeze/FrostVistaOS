
#define LOG_MODULE "SYSP"

#include "kernel/mm/kmalloc.h"
#include "kernel/signal.h"
#include "asm/signal.h"
#include "asm/defs.h"
#include "kernel/arch/timer.h"
#include "kernel/arch/power.h"
#include "kernel/proc.h"
#include "kernel/defs.h"
#include "kernel/string.h"
#include "kernel/log.h"
#include "kernel/syscall.h"
#include "kernel/sysfile.h"
#include "kernel/errno.h"
#include "kernel/time.h"

struct linux_utsname {
	char sysname[65];
	char nodename[65];
	char release[65];
	char version[65];
	char machine[65];
	char domainname[65];
};

uint64 sys_fork()
{
	LOG_TRACE("sys_fork called");
	return fork();
}

uint64 sys_exit()
{
	LOG_TRACE("sys_exit called");
	int exit_code;
	argint(ARG0, &exit_code);

	exit(exit_code);
	return 0;
}

uint64 sys_wait4()
{
	LOG_TRACE("sys_wait4 called");
	int pid;
	uint64 wstatus;
	int options;

	argint(ARG0, &pid);
	argaddr(ARG1, &wstatus);
	argint(ARG2, &options);

	if (pid == 0 || pid < -1) {
		LOG_WARN("sys_wait4 not supported for group pid");
		return -EOPNOTSUPP;
	}
	if (options & ~(WNOHANG | WUNTRACED))
		return -EINVAL;
	// Accept WUNTRACED for normal exits; stopped-child events are not
	// implemented yet.

	int child = wait4(pid, wstatus, options);
	LOG_TRACE("sys_wait4 returned %d", child);

	return child;
}

uint64 sys_getpid()
{
	struct Process *p = get_proc();
	return p->pid;
}

uint64 sys_gettid()
{
	/* Each process currently has one thread, so TID equals PID. */
	return get_proc()->pid;
}

uint64 sys_set_tid_address()
{
	uint64 tidptr;
	argaddr(ARG0, &tidptr);

	struct Process *p = get_proc();
	return p->pid;
}

uint64 sys_getuid()
{
	return 0;
}

uint64 sys_getgid()
{
	return 0;
}

uint64 sys_setgid()
{
	return 0;
}

uint64 sys_setuid()
{
	return 0;
}

uint64 sys_brk()
{
	LOG_TRACE("sys_brk called");
	uint64 addr;

	argaddr(ARG0, &addr);
	return brk(addr);
}

uint64 sys_shutdown()
{
	LOG_INFO("sys_shutdown called");
	arch_shutdown();
	return 0;
}

uint64 sys_getppid()
{
	struct Process *p = get_proc();

	if (p->parent == 0)
		return 0;

	return p->parent->pid;
}

uint64 sys_gettimeofday()
{
	uint64 tv_addr;
	uint64 tz_addr;
	argaddr(ARG0, &tv_addr);
	argaddr(ARG1, &tz_addr);

	if (tv_addr != 0) {
		uint64 time = arch_read_time_us();
		struct timeval tv = {
		    .tv_sec = time / 1000000,
		    .tv_usec = time % 1000000,
		};

		struct Process *p = get_proc();
		if (copyout(p->pagetable, (char *) tv_addr, (uint64) &tv,
			    sizeof(tv)) < 0) {
			return -EFAULT;
		}
	}

	return 0;
}

/**
 * sys_clock_gettime - syscall 113 (clock_gettime)
 *
 * Used by busybox touch to fetch the current time. Only the realtime clock
 * is provided; the clockid argument is accepted and ignored. The value
 * mirrors sys_gettimeofday at microsecond resolution.
 * */
uint64 sys_clock_gettime()
{
	uint64 tp_addr;
	argaddr(ARG1, &tp_addr); /* struct timespec * */
	if (tp_addr == 0)
		return -EFAULT;

	uint64 time = arch_read_time_us();
	struct timespec ts = {
	    .tv_sec = time / 1000000,
	    .tv_nsec = (time % 1000000) * 1000,
	};
	struct Process *p = get_proc();
	if (copyout(p->pagetable, (char *) tp_addr, (uint64) &ts, sizeof(ts)) <
	    0) {
		return -EFAULT;
	}
	return 0;
}

uint64 sys_times()
{
	uint64 tms_addr;
	argaddr(ARG0, &tms_addr);

	if (tms_addr != 0) {
		struct tms tms = {0};
		struct Process *p = get_proc();
		if (copyout(p->pagetable, (char *) tms_addr, (uint64) &tms,
			    sizeof(tms)) < 0) {
			return -EFAULT;
		}
	}

	/* Preserve the userspace ABI's 100 clock ticks per second. */
	return arch_read_time_us() / 10000;
}

uint64 sys_uname()
{
	uint64 uts_addr;
	argaddr(ARG0, &uts_addr);

	struct linux_utsname uts = {0};
	strcpy(uts.sysname, "FrostVistaOS");
	strcpy(uts.nodename, "frostvista");
	strcpy(uts.release, "0.6");
	strcpy(uts.version, "oscomp");
	strcpy(uts.machine, "riscv64");
	strcpy(uts.domainname, "local");

	struct Process *p = get_proc();
	if (copyout(p->pagetable, (char *) uts_addr, (uint64) &uts,
		    sizeof(uts)) < 0) {
		return -EFAULT;
	}

	return 0;
}

uint64 sys_sched_yield()
{
	yield();
	return 0;
}

uint64 sys_setpriority()
{
	// Scheduler priority is not implemented yet. Returning success keeps
	// simple ABI probes moving without changing the current scheduler.
	return 0;
}

uint64 sys_prlimit64()
{
	int pid;
	int resource;
	uint64 new_addr;
	uint64 old_addr;
	argint(ARG0, &pid);
	argint(ARG1, &resource);
	argaddr(ARG2, &new_addr);
	argaddr(ARG3, &old_addr);

	struct Process *p = get_proc();
	if (pid != 0 && pid != p->pid)
		return -EPERM;
	struct rlimit64 *limit;
	switch (resource) {
	case RLIMIT_NOFILE:
		limit = &p->limits.nofile;
		break;
	case RLIMIT_STACK:
		limit = &p->limits.stack;
		break;
	default:
		return -EINVAL;
	}

	struct rlimit64 new_limit;
	if (new_addr) {
		if (copyin(p->pagetable, (char *) &new_limit, new_addr,
			   sizeof(new_limit)) < 0)
			return -EFAULT;
		if (new_limit.rlim_cur > new_limit.rlim_max)
			return -EINVAL;
	}

	acquire(&p->lock);
	struct rlimit64 old_limit = *limit;
	if (new_addr) {
		if (new_limit.rlim_max > old_limit.rlim_max) {
			release(&p->lock);
			return -EPERM;
		}
		*limit = new_limit;
	}
	release(&p->lock);

	if (old_addr && copyout(p->pagetable, (char *) old_addr,
			       (uint64) &old_limit, sizeof(old_limit)) < 0)
		return -EFAULT;
	return 0;
}

static struct spinlock timer_lock;
static char timer_chan = 0;
void timer_subsystem_init(void)
{
	initlock(&timer_lock, "timer");
	poll_init();
}

void timerintr(void)
{
	acquire(&timer_lock);
	wakeup(&timer_chan);
	release(&timer_lock);
	poll_timer_tick();
}

uint64 sys_nanosleep()
{
	uint64 req_addr;

	argaddr(ARG0, &req_addr);
	if (req_addr == 0)
		return -EFAULT;

	struct Process *p = get_proc();

	struct timespec req;

	if (copyin(p->pagetable, (char *) &req, req_addr, sizeof(req)) < 0)
		return -EFAULT;

	if (!timespec_valid_duration(&req))
		return -EINVAL;

	/* Round up so a sub-microsecond request cannot become a zero sleep. */
	uint64 fraction_us = (req.tv_nsec + 999) / 1000;
	uint64 seconds = (uint64) req.tv_sec;
	if (seconds > (~0ULL - fraction_us) / 1000000ULL)
		return -1;
	uint64 delta = (seconds * 1000000ULL) + fraction_us;
	uint64 now = arch_read_time_us();
	if (delta > ~0ULL - now)
		return -1;
	uint64 deadline = now + delta;

	acquire(&timer_lock);

	while (arch_read_time_us() < deadline) {
		acquire(&p->lock);
		int pending = signal_pending(p);
		release(&p->lock);
		if (pending) {
			release(&timer_lock);
			return -EINTR;
		}

		sleep(&timer_chan, &timer_lock);
	}

	release(&timer_lock);

	return 0;
}
uint64 sys_kill()
{
	int pid;
	int sig;
	argint(ARG0, &pid);
	argint(ARG1, &sig);

	return kill(pid, sig);
}

uint64 sys_rt_sigaction()
{
	int sig;
	uint64 act_addr;
	uint64 old_act_addr;
	int sigsetsize;

	argint(ARG0, &sig);
	argaddr(ARG1, &act_addr);
	argaddr(ARG2, &old_act_addr);
	argint(ARG3, &sigsetsize);

	if (sig < 1 || sig >= NSIG)
		return -EINVAL;
	if (sigsetsize != (NSIG / 8)) // musl : _NSIG / 8
		return -EINVAL;

	if (sig == SIGKILL || sig == SIGSTOP)
		return -EINVAL;

	struct Process *p = get_proc();
	struct sigaction *act = kmalloc(sizeof(struct sigaction));
	if (act == 0)
		return -ENOMEM;
	if (act_addr && (copyin(p->pagetable, (char *) act, act_addr,
				sizeof(struct sigaction)) < 0)) {
		kmfree(act);
		return -EFAULT;
	}

	acquire(&p->lock);
	if (old_act_addr != 0) {
		if (copyout(p->pagetable, (char *) old_act_addr,
			    (uint64) &p->sighand.actions[sig],
			    sizeof(struct sigaction)) < 0) {
			release(&p->lock);
			kmfree(act);
			return -EFAULT;
		}
	}
	if (act_addr != 0)
		p->sighand.actions[sig] = *act;
	release(&p->lock);
	kmfree(act);

	return 0;
}

uint64 sys_rt_sigprocmask()
{
	int how;
	uint64 set_addr;
	uint64 old_set_addr;
	int sigsetsize;

	argint(ARG0, &how);
	argaddr(ARG1, &set_addr);
	argaddr(ARG2, &old_set_addr);
	argint(ARG3, &sigsetsize);

	if (sigsetsize != (NSIG / 8)) // musl : _NSIG / 8
		return -EINVAL;
	if (set_addr != 0 && (how < SIG_BLOCK || how > SIG_SETMASK))
		return -EINVAL;

	struct Process *p = get_proc();

	// Snapshot the old mask before any change: old_set must report the
	// mask as it was before this call.
	uint64 old = p->sighand.sig_blocked;

	if (set_addr != 0) {
		uint64 new_set;
		if (copyin(p->pagetable, (char *) &new_set, set_addr,
			   sizeof(new_set)) < 0)
			return -EFAULT;

		// POSIX: SIGKILL/SIGSTOP can never be blocked, even if the
		// caller asked for them.
		new_set &= ~(SIGMASK(SIGKILL) | SIGMASK(SIGSTOP));

		acquire(&p->lock);
		switch (how) {
		case SIG_BLOCK:
			p->sighand.sig_blocked |= new_set;
			break;
		case SIG_UNBLOCK:
			p->sighand.sig_blocked &= ~new_set;
			break;
		case SIG_SETMASK:
			p->sighand.sig_blocked = new_set;
			break;
		default:
			release(&p->lock);
			return -EINVAL;
		}
		release(&p->lock);
	}

	if (old_set_addr != 0) {
		if (copyout(p->pagetable, (char *) old_set_addr, (uint64) &old,
			    sizeof(old)) < 0)
			return -EFAULT;
	}

	return 0;
}

uint64 sys_rt_sigreturn()
{
	struct Process *p = get_proc();
	struct sigframe frame;
	uint64 frame_addr = p->trapframe->sp;

	if (copyin(p->pagetable, (char *) &frame, frame_addr, sizeof(frame)) <
	    0)
		return -EFAULT;

	// The saved context must return to a user stack and instruction
	// address. Full address-range validation belongs with the VM policy;
	// copyin above already validates the sigframe address itself.
	if (frame.saved_tf.arch_epc == 0 || frame.saved_tf.sp == 0)
		return -EINVAL;

	acquire(&p->lock);
	*p->trapframe = frame.saved_tf;
	p->sighand.sig_blocked = frame.saved_mask;
	release(&p->lock);

	return 0;
}

/* Placeholder until timed signal waiting is implemented. */
uint64 sys_rt_sigtimedwait()
{
	uint64 set_addr;
	uint64 info_addr;
	uint64 timeout_addr;
	uint64 set_size;
	argaddr(ARG0, &set_addr);
	argaddr(ARG1, &info_addr);
	argaddr(ARG2, &timeout_addr);
	argaddr(ARG3, &set_size);

	uint64 set;
	if (set_size != sizeof(set))
		return -EINVAL;
	if (!set_addr)
		return -EFAULT;
	// The pending bitmap carries signal numbers without siginfo metadata.
	if (info_addr)
		return -ENOSYS;

	struct Process *p = get_proc();
	if (copyin(p->pagetable, (char *) &set, set_addr, sizeof(set)) < 0)
		return -EFAULT;
	set &= ~(SIGMASK(SIGKILL) | SIGMASK(SIGSTOP));

	uint64 deadline = 0;
	if (timeout_addr) {
		struct timespec timeout;
		if (copyin(p->pagetable, (char *) &timeout, timeout_addr,
			   sizeof(timeout)) < 0)
			return -EFAULT;
		if (!timespec_valid_duration(&timeout))
			return -EINVAL;

		uint64 now = arch_read_time_us();
		uint64 fraction_us = (timeout.tv_nsec + 999) / 1000;
		uint64 seconds = (uint64) timeout.tv_sec;
		uint64 remaining = ~0ULL - now;
		deadline = ~0ULL;
		if (fraction_us <= remaining &&
		    seconds <= (remaining - fraction_us) / 1000000ULL)
			deadline = now + (seconds * 1000000ULL) + fraction_us;
		acquire(&timer_lock);
	}

	int result;
	acquire(&p->lock);
	for (;;) {
		uint64 pending = p->sighand.sig_pending & set;
		if (pending) {
			int sig = 1;
			while ((pending & 1) == 0) {
				pending >>= 1;
				sig++;
			}
			p->sighand.sig_pending &= ~SIGMASK(sig);
			result = sig;
			break;
		}
		if (timeout_addr && arch_read_time_us() >= deadline) {
			result = -EAGAIN;
			break;
		}
		if (signal_pending(p)) {
			result = -EINTR;
			break;
		}

		if (timeout_addr) {
			// Recheck pending signals on each timer tick.
			release(&p->lock);
			sleep(&timer_chan, &timer_lock);
			acquire(&p->lock);
		} else {
			// signal_send() already wakes sleepers on this channel.
			sleep(p, &p->lock);
		}
	}
	release(&p->lock);
	if (timeout_addr)
		release(&timer_lock);
	return result;
}

uint64 sys_rt_sigpending()
{
	uint64 set_addr;

	argaddr(ARG0, &set_addr);

	if (set_addr == 0) {
		return -EFAULT;
	}

	struct Process *p = get_proc();
	uint64 pending;
	acquire(&p->lock);
	pending = p->sighand.sig_pending;
	release(&p->lock);
	if (copyout(p->pagetable, (char *) set_addr, (uint64) &pending,
		    sizeof(pending)) < 0)
		return -EFAULT;

	return 0;
}
