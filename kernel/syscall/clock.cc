#include "syscall/syscall.h"
#include "arch/pit.h"
#include "mm/vmm.h"
#include "proc/pcb.h"
#include "proc/tcb.h"

// clock_gettime(clockid, struct timespec *tp): the time since boot, from the
// APIC timer's ticks (1 ms each). There's no real-time clock, so every clock
// (CLOCK_REALTIME, CLOCK_MONOTONIC, ...) reads the same. The game's resend
// timer (every 500 ms) is what needs it.
sync<int64_t> Syscall::clock_gettime(Thread thread) {
  const int64_t clock = int64_t(thread->state.rdi);
  if (clock < 0 || clock > 11) {
    co_return EINVAL;
  }
  const uint64_t hz = Pit::jiffies_per_second;
  const uint64_t ticks = Pit::jiffies.get();
  struct {
    int64_t sec;
    int64_t nsec;
  } now{int64_t(ticks / hz), int64_t((ticks % hz) * (1000000000 / hz))};
  if (!co_await VMM::copy_out(thread->process, VA{thread->state.rsi}, &now,
                              sizeof(now))) {
    co_return EFAULT;
  }
  co_return 0;
}
