#include "proc/signal.h"

#include "arch/pit.h"
#include "lib/errno.h"
#include "mm/vmm.h"
#include "proc/ccb.h"
#include "proc/pcb.h"
#include "proc/tcb.h"

namespace {
constexpr uint64_t supported = (1ULL << 1) | (1ULL << 9) | (1ULL << 10) |
                               (1ULL << 13) | (1ULL << 14);
constexpr uint64_t flags = 0x4 | 0x04000000 | 0x10000000;

bool valid(int signal) {
  return signal > 0 && signal <= 15 && (supported & (1ULL << (signal - 1)));
}

struct Context {
  uint64_t flags, link, stack[3];
  uint64_t regs[23];
  uint64_t fpstate, reserved[8], mask;
};

void save_regs(Context &c, const SavedState &s) {
  uint64_t r[] = {s.r8, s.r9, s.r10, s.r11, s.r12, s.r13, s.r14, s.r15,
                  s.rdi, s.rsi, s.rbp, s.rbx, s.rdx, s.rax, s.rcx, s.rsp,
                  s.rip, s.rflags, 0x43, 0, 0, 0, 0};
  __builtin_memcpy(c.regs, r, sizeof(r));
}

void restore_regs(SavedState &s, const Context &c) {
  const auto *r = c.regs;
  s.r8=r[0]; s.r9=r[1]; s.r10=r[2]; s.r11=r[3]; s.r12=r[4];
  s.r13=r[5]; s.r14=r[6]; s.r15=r[7]; s.rdi=r[8]; s.rsi=r[9];
  s.rbp=r[10]; s.rbx=r[11]; s.rdx=r[12]; s.rax=r[13]; s.rcx=r[14];
  s.rsp=r[15]; s.rip=r[16]; s.rflags=r[17];
}

void terminate(Thread thread, int signal) {
  thread->process.exit_group(wait_status::killed(signal));
  thread.exit(0); // exit_group decided the status
}
}

sync<int64_t> Signals::action(Thread thread) {
  auto &s = thread->state;
  int signal = int(s.rdi);
  if (!valid(signal) || s.r10 != 8) co_return Errno::EINVAL;
  if (s.rsi == 0) co_return 0;
  SignalAction action;
  if (!co_await VMM::copy_in(thread->process, &action, VA{s.rsi}, sizeof(action)))
    co_return Errno::EFAULT;
  if (action.flags & ~flags) co_return Errno::EINVAL;
  action.mask &= supported;
  {
    LockGuard g{thread->process->signal_lock};
    thread->process->actions[signal] = action;
  }
  co_return 0;
}

sync<int64_t> Signals::kill(Thread thread) {
  int pid = int(thread->state.rdi);
  int signal = int(thread->state.rsi);
  if (pid <= 0 || (signal != 0 && !valid(signal))) co_return Errno::EINVAL;
  co_return PCB::send_signal(pid, signal, int(thread->process->pid));
}

sync<int64_t> Signals::alarm(Thread thread) {
  uint64_t seconds = uint32_t(thread->state.rdi);
  uint64_t now = Pit::jiffies;
  uint64_t hz = Pit::jiffies_per_second;
  LockGuard g{thread->process->signal_lock};
  uint64_t deadline = thread->process->alarm_deadline;
  uint64_t remaining = deadline > now ? (deadline - now - 1 + hz - 1) / hz : 0;
  if (deadline != 0 && deadline <= now)
    thread->process->pending_signals |= 1ULL << 13;
  thread->process->alarm_deadline = seconds ? now + seconds * hz + 1 : 0;
  co_return int64_t(remaining);
}

sync<int64_t> Signals::sigreturn(Thread thread) {
  auto *frame = thread->signal_frames;
  if (frame == nullptr) co_return Errno::EINVAL;
  Context context{};
  if (!co_await VMM::copy_in(thread->process, &context, VA{frame->context}, sizeof(context))) {
    thread->process.exit_group(wait_status::killed(11));
    co_return 0;
  }
  if (context.regs[16] >= (1ULL << 47)) {
    thread->process.exit_group(wait_status::killed(11));
    co_return 0;
  }
  thread->state.copy_from(frame->state);
  restore_regs(thread->state, context);
  thread->signal_mask = frame->mask;
  thread->signal_frames = frame->next;
  delete frame;
  co_return int64_t(thread->state.rax);
}

sync<bool> Signals::deliver(Thread thread) {
  if (thread->process->exiting()) {
    // exit_group: it ends instead
    thread.exit(0);
    co_return false;
  }
  int signal = 0;
  SignalAction action;
  int sender = 0;
  bool fault = thread->signal_fault;
  {
    LockGuard g{thread->process->signal_lock};
    auto &process = *thread->process.operator->();
    if (process.alarm_deadline && uint64_t(Pit::jiffies) >= process.alarm_deadline) {
      process.alarm_deadline = 0;
      process.pending_signals |= 1ULL << 13;
    }
    if (fault) {
      signal = 11;
      thread->signal_fault = false;
    } else {
      uint64_t ready = process.pending_signals & ~thread->signal_mask;
      if (ready) {
        signal = __builtin_ctzll(ready) + 1;
        process.pending_signals &= ~(1ULL << (signal - 1));
        sender = process.signal_senders[signal];
        process.signal_senders[signal] = 0;
      }
    }
    if (signal) action = process.actions[signal];
  }
  if (!signal) co_return true;
  if (action.handler == 1 && !fault) co_return co_await deliver(thread);
  if (action.handler <= 1 || action.handler >= (1ULL << 47) ||
      (fault && (thread->signal_mask & (1ULL << 10)))) {
    terminate(thread, signal);
    co_return false;
  }
  auto *frame = new TCB::SignalFrame{};
  frame->state.copy_from(thread->state);
  frame->mask = thread->signal_mask;
  frame->next = thread->signal_frames;
  Context context{};
  context.mask = frame->mask;
  save_regs(context, thread->state);
  uint64_t stack = (thread->state.rsp - 128 - sizeof(Context) - 128) & ~15ULL;
  uint64_t context_address = stack + 128;
  uint64_t info[16]{};
  info[0] = uint64_t(signal);
  info[1] = fault ? 1 : 0;
  info[2] = fault ? thread->signal_fault_address : uint64_t(sender);
  uint64_t return_address = stack - 8;
  if (!co_await VMM::copy_out(thread->process, VA{context_address}, &context, sizeof(context)) ||
      !co_await VMM::copy_out(thread->process, VA{stack}, info, sizeof(info)) ||
      !co_await VMM::copy_out(thread->process, VA{return_address}, &action.restorer, sizeof(action.restorer))) {
    delete frame;
    terminate(thread, 11);
    co_return false;
  }
  frame->context = context_address;
  thread->signal_frames = frame;
  thread->signal_mask |= action.mask | (1ULL << (signal - 1));
  thread->state.rsp = return_address;
  thread->state.rip = action.handler;
  thread->state.rdi = signal;
  thread->state.rsi = stack;
  thread->state.rdx = context_address;
  co_return true;
}

sync<void> Signals::fault(Thread thread, uint64_t address) {
  thread->signal_fault = true;
  thread->signal_fault_address = address;
  thread.schedule();
  co_return;
}

extern "C" [[noreturn]] void userGeneralProtection() {
  sti();
  (void)Signals::fault(Thread::current(), 0);
  CCB::restart_event_loop();
}
