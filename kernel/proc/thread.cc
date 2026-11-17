/* Copyright (C) 2026 Ahmed Gheith and contributors.
 *
 * Use restricted to classroom projects.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
 * SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "proc/thread.h"
#include "proc/signal.h"

#include "arch/gdt.h"
#include "arch/machine.h"
#include "lib/debug.h"
#include "mm/vmm.h"
#include "proc/ccb.h"
#include "proc/pcb.h"
#include "proc/tcb.h"
#include "sched/atomic.h"
#include "sched/event_loop.h"
#include "syscall/syscall.h"
#include <utility>

namespace {

// tids and pids come from the same counter, like on Linux.
//   Q: Why can it never wrap around?
Atomic<uint64_t> next_tid{1};
// The largest tid: tids are ints (Linux's pid_t).
constexpr uint64_t MAX_TID = 0x7FFFFFFF;

// The RFLAGS bits user code may change.
//   Q: Why can't user code set IF or IOPL?
constexpr uint64_t USER_FLAGS = 0xCD5;
// RFLAGS bits always set: IF, and bit 1.
constexpr uint64_t FORCED_FLAGS = 0x202;

// restore_context_ (machine.S) has the user selectors built in.
static_assert(GDT::USER_CS == 0x43);
static_assert(GDT::USER_DS == 0x3b);

// Is va a low-mem (user) address?
bool is_user(uint64_t va) { return va < (UINT64_C(1) << 47); }

// The rest of Thread::exit: clears clear_child_tid, then tells the process.
//   Q: Why does it run as its own coroutine?
//   Q: Why must thread hold on to the TCB until thread_ended?
async<void> thread_exit(Thread thread, int *clear_child_tid, int64_t code) {
  const Process process = thread->process;
  if (clear_child_tid != nullptr) {
    // A bad address is the thread's problem, it's gone anyway
    const int zero = 0;
    co_await VMM::copy_out(process, VA{uint64_t(clear_child_tid)}, &zero,
                           sizeof(zero));
    co_await Syscall::wake_futex(process, uint64_t(clear_child_tid), 1, false);
  }
  process.thread_ended(std::move(thread), code);
}
} // namespace

////////////////////////////// Thread //////////////////////////////

Thread::Thread(const StrongRef<TCB> &tcb) : tcb_(tcb) {}

Thread Thread::the_kernel{};

Thread Thread::kernel() { return the_kernel; }

const Thread &Thread::current() { return CCB::current()->running.thread(); }

void Thread::init_system() {
  ASSERT(the_kernel == nullptr);
  // not one of Process::kernel()'s threads it counts: that process never ends
  the_kernel = create(Process::kernel(), 0, false);
}

void Thread::enter() const {
  CCB *ccb = CCB::current();
  if (ccb->running.thread() == *this && get_cr3() == tcb_->process->cr3) {
    return;
  }
  ccb->running.set(*this);
}

Thread Thread::create(Process process, int tid, bool is_leader) {
  process->threads.fetch_add(1);
  return Thread{StrongRef<TCB>::make(std::move(process), tid, is_leader)};
}

int Thread::new_tid() {
  const uint64_t tid = next_tid.fetch_add(1);
  return tid <= MAX_TID ? int(tid) : -1;
}

Thread Thread::clone() const {
  const int tid = new_tid();
  if (tid < 0) {
    return {};
  }
  const Thread child = create(tcb_->process, tid, false);
  child->state.copy_from(tcb_->state);
  child->signal_mask = tcb_->signal_mask;
  return child;
}

void Thread::exit(this Thread self, int64_t code) {
  ASSERT(kernel() != self);
  int *const clear_child_tid = self->clear_child_tid;
  self->ended_.set(true);
  // Last: thread_exit holds the thread from here on
  thread_exit(std::move(self), clear_child_tid, code);
}

void Thread::schedule(this Thread self) {
  TCB *const tcb = self.tcb_.operator->(); // before self is moved from
  // the queued event holds the thread, until dispatch
  tcb->resume_event.thread = std::move(self);
  impl::ready_queue.add(&tcb->resume_event);
}

static sync<void> finish_delivery(Thread thread, sync<bool> delivery) {
  if (co_await delivery) std::move(thread).schedule();
}

static bool prepare_resume() {
  const Thread thread = Thread::current();
  sync<bool> delivery = Signals::deliver(thread);
  const auto result = delivery.peek();
  if (!result) {
    (void)finish_delivery(thread, std::move(delivery));
    return false;
  }
  return *result;
}

void ResumeThread::dispatch() {
  // From here on the core holds the thread, not the event.
  thread.enter();
  thread = nullptr;
  // Going back to user mode abandons this stack: a Thread only in here.
  //   Q: Why can nothing with a destructor be live when restore_context_ runs?
  if (prepare_resume()) restore_context_(Thread::prepare_return());
}

SavedState *Thread::prepare_return() {
  // No interrupts until iretq or sysret: GS is about to be the user's.
  asm volatile("cli" ::: "memory");

  // The core's thread, which the core keeps until it comes back.
  SavedState *const state = CCB::current()->running.saved_state();
  // A non-canonical RIP would fault in kernel mode with the user's GS.
  ASSERT(is_user(state->rip));
  state->rflags = (state->rflags & USER_FLAGS) | FORCED_FLAGS;

  // The thread's page tables are already loaded (CCB::Running::set).
  ASSERT(get_cr3() == CCB::current()->running.thread()->process->cr3);
  return state;
}
