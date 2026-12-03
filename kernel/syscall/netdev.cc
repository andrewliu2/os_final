#include "lib/errno.h"
#include "mm/vmm.h"
#include "net/e1000.h"
#include "net/net.h"
#include "proc/pcb.h"
#include "proc/tcb.h"
#include "syscall/syscall.h"

// Two system calls of our own for the network card (not Linux's):
//
// getmac(uint8_t mac[6]) (1000): copies the e1000's MAC address out.
// Returns 0, or -ENODEV if there's no card. The game's launcher reads the
// last byte to pick its role (..:01 listens, ..:02 connects).
sync<int64_t> Syscall::getmac(Thread thread) {
  if (!e1000_up()) {
    co_return Errno::ENODEV;
  }
  if (!co_await VMM::copy_out(thread->process, VA{thread->state.rdi},
                              e1000_mac(), 6)) {
    co_return EFAULT;
  }
  co_return 0;
}

// net_drop(int percent) (1001): the driver throws away that share (0-100) of
// the frames it receives, to test resends. Returns the old share; -1 only
// reads it. -ENODEV if there's no card, -EINVAL for anything else.
sync<int64_t> Syscall::net_drop(Thread thread) {
  if (!e1000_up()) {
    co_return Errno::ENODEV;
  }
  const int64_t percent = int64_t(thread->state.rdi);
  if (percent < -1 || percent > 100) {
    co_return EINVAL;
  }
  co_return e1000_set_drop_percent(int(percent));
}
