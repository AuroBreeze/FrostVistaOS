#ifndef FV_KERNEL_LIMITS_H
#define FV_KERNEL_LIMITS_H

#define KERNEL_MAX_FILES 128
#define PROCESS_MAX_OPEN_FILES 128
#define USER_STACK_MAX_PAGES 16
#define EXEC_MAX_ARGS 16
#define DIRSIZ 24

// Linux generic ABI resource numbers.
#define RLIMIT_STACK 3
#define RLIMIT_NOFILE 7

#endif
