#pragma once

#include <sys/types.h>

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

__BEGIN_DECLS
__attribute__((noreturn)) void exit(int status);
__attribute__((noreturn)) void _Exit(int status);
__END_DECLS
