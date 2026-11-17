#pragma once
#include <sys/types.h>

#define SIGINT 2
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGALRM 14
#define SIGTERM 15
#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SA_SIGINFO 0x00000004
#define SA_RESTORER 0x04000000
#define SA_RESTART 0x10000000

typedef unsigned long sigset_t;
typedef struct { int si_signo, si_errno, si_code, __pad; void *si_addr; char __reserved[104]; } siginfo_t;
struct sigaction {
  union {
    void (*sa_handler)(int);
    void (*sa_sigaction)(int, siginfo_t *, void *);
  };
  unsigned long sa_flags;
  void (*sa_restorer)(void);
  sigset_t sa_mask;
};

__BEGIN_DECLS
int sigemptyset(sigset_t *set);
int sigaddset(sigset_t *set, int signal);
int sigaction(int signal, const struct sigaction *action, struct sigaction *old);
int kill(pid_t pid, int signal);
unsigned int alarm(unsigned int seconds);
__END_DECLS
