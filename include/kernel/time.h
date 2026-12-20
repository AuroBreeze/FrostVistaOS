#ifndef FV_KERNEL_TIME_H
#define FV_KERNEL_TIME_H

#include "kernel/types.h"

struct timeval {
	uint64 tv_sec;
	uint64 tv_usec;
};

struct timespec {
	int64 tv_sec;
	int64 tv_nsec;
};

static inline int timespec_valid_duration(const struct timespec *ts)
{
	return ts->tv_sec >= 0 && ts->tv_nsec >= 0 && ts->tv_nsec < 1000000000;
}

struct tms {
	uint64 tms_utime;
	uint64 tms_stime;
	uint64 tms_cutime;
	uint64 tms_cstime;
};


/* POSIX utimensat: special tv_nsec values (outside 0..999999999) */
#define UTIME_NOW  ((1L << 30) - 1L)
#define UTIME_OMIT ((1L << 30) - 2L)

#endif
