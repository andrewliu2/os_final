#pragma once
#include <sys/types.h>
struct timespec { long tv_sec; long tv_nsec; };
__BEGIN_DECLS
int nanosleep(const struct timespec *request, struct timespec *remaining);
__END_DECLS
