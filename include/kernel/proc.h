#ifndef FV_KERNEL_PROC_H
#define FV_KERNEL_PROC_H

#include "kernel/arch/types.h"
#include "kernel/fs.h"
#include "kernel/limits.h"
#include "kernel/types.h"
#include "kernel/vma.h"
#include "kernel/signal.h"

#define NPROC 64
#define NCPU 16

// wait4 options
#define WNOHANG 1
#define WUNTRACED 2

// NOTE: Increasing PROCESS_MAX_OPEN_FILES grows struct Process. Keep large
// Process copies out
// of the 4KB kernel stack; exec once hung when it copied struct Process after
// this value was raised for Linux ABI tests such as dup2(fd, 100).
// Per-CPU state.
struct cpu {
	struct Process *proc;	// The process running on this cpu, or null.
	arch_context_t context; // swtch() here to enter scheduler().
	int noff;		// Record nesting depth
	int intena; // Record the interrupt status before the first interrupt is
		    // disabled
};

enum proc_state { UNUSED, USED, RUNNABLE, RUNNING, SLEEPING, ZOMBIE };

struct rlimit64 {
	uint64 rlim_cur;
	uint64 rlim_max;
};

struct proc_limits {
	struct rlimit64 nofile;
	struct rlimit64 stack;
};

struct Process {
	enum proc_state state;
	struct spinlock lock; // Lock to protect the process
	void *chan;	      // wakeup channel
	int pid;	      // Process ID
	char name[16];	      // Process name
	struct file *ofile[PROCESS_MAX_OPEN_FILES]; // Open files
	struct proc_limits limits;                  // Protected by lock.
	char cwd[PATH_MAX];			    // Current working directory
	int exit_code;				    // Exit code

	uint64 kstack;		     // Kernel stack pointer
	struct Process *parent;	     // Parent process
	pagetable_t pagetable;	     // Page table
	arch_context_t *context;     // Kernel context
	arch_trapframe_t *trapframe; // User trap frame

	uint64 size;	    // Size of process memory but remove from the stack
	uint64 heap_bottom; // Low address
	uint64 heap_top;    // High address

	uint64 stack_bottom; // Low address
	uint64
	    stack_top; // Upper boundary in the pagetable, Usually PHYSTOP_LOW

	struct vm_area_struct vm_area[NVMA]; // Virtual memory areas
	struct sighand sighand;		     // Per-process signal state
};

extern struct cpu cpus[NCPU];
extern struct Process proc[NPROC];
extern struct spinlock pid_lock;
extern int pid;

#endif
