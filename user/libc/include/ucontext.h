#pragma once
#include <signal.h>

typedef long greg_t;
typedef greg_t gregset_t[23];
typedef struct {
  gregset_t gregs;
  void *fpregs;
  unsigned long __reserved[8];
} mcontext_t;
typedef struct ucontext {
  unsigned long uc_flags;
  struct ucontext *uc_link;
  struct { void *ss_sp; int ss_flags; unsigned long ss_size; } uc_stack;
  mcontext_t uc_mcontext;
  sigset_t uc_sigmask;
} ucontext_t;
#define REG_R8 0
#define REG_R9 1
#define REG_R10 2
#define REG_R11 3
#define REG_R12 4
#define REG_R13 5
#define REG_R14 6
#define REG_R15 7
#define REG_RDI 8
#define REG_RSI 9
#define REG_RBP 10
#define REG_RBX 11
#define REG_RDX 12
#define REG_RAX 13
#define REG_RCX 14
#define REG_RSP 15
#define REG_RIP 16
#define REG_EFL 17
