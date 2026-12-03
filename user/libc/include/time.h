#pragma once
#include <sys/types.h>
struct timespec { long tv_sec; long tv_nsec; };
typedef int clockid_t;
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
__BEGIN_DECLS
int nanosleep(const struct timespec *request, struct timespec *remaining);
int clock_gettime(clockid_t clock, struct timespec *tp);
__END_DECLS
