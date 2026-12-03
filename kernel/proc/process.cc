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

#include "proc/process.h"

#include "arch/machine.h"
#include "lib/debug.h"
#include "mm/vmm.h"
#include "proc/pcb.h"
#include "proc/tcb.h"
#include "proc/thread.h"
#include "sched/event_loop.h"

// The kernel's page tables (Limine's), read at boot.
//   Q: Which core's CR3 is this, and when is it read?
static const uint64_t kernel_cr3 = get_cr3();

const Process Process::the_kernel{
    StrongRef<PCB>::make(kernel_cr3, uint64_t(0), VMM::new_vmes())};

Process Process::kernel() { return the_kernel; }

Process::Process(const StrongRef<PCB> &pcb) : pcb_(pcb) {}

Thread Process::create() {
  const int pid = Thread::new_tid();
  if (pid < 0) {
    return {};
  }
  const Process process{StrongRef<PCB>::make(VMM::new_page_tables(),
                                             uint64_t(pid), VMM::new_vmes())};
  // Outstanding work until it's gone; the event loop waits for it.
  impl::started.fetch_add(1);
  // its first thread: its tid is the pid, and it's the leader
  return Thread::create(process, pid, true);
}

Process Process::image(uint64_t pid) {
  impl::started.fetch_add(1);
  return Process{StrongRef<PCB>::make(VMM::new_page_tables(), pid,
                                     VMM::new_vmes(), false)};
}

void wake_socket_waiters();

sync<bool> Process::replace_image(Thread thread, Process image) {
  const Process old = thread->process;
  auto exec_proof = co_await old->exec_lock;
  co_await Files::inherit(old, image, true);
  auto child_proof = co_await old->children;
  {
    LockGuard g{old->lock};
    if (old->exiting_) {
      co_return false;
    }
    image->children.unshared() = child_proof.data();
    child_proof.data() = nullptr;
    PCB::replace_signal_target(old.operator->(), image.operator->());
    old->exiting_.set(true);
    old->notify_exit = false;
    image->exit_setter = std::move(old->exit_setter);
    image->exited = old->exited;
  }
  wake_socket_waiters();
  image->ppid = old->ppid;
  image->parent_exited = old->parent_exited;
  old->threads.fetch_sub(1);
  image->threads.fetch_add(1);
  {
    auto previous = thread->cwd;
    auto cwd = co_await *previous.operator->();
    auto copy = StrongRef<Mutex<StrongRef<Node>>>::make();
    copy->unshared() = cwd.data();
    thread->cwd = copy;
  }
  thread->process = image;
  thread->clear_signal_frames();
  thread->tid = int(image->pid);
  thread->is_leader = true;
  thread->clear_child_tid = nullptr;
  co_return true;
}

void Process::exit_group(int status) const {
  if (pcb_->pid == 1 && pcb_->notify_exit) {
    shutdown(false);
  }
  {
    LockGuard g{pcb_->lock};
    if (!pcb_->exiting_) {
      pcb_->group_status = status;
      pcb_->exiting_.set(true);
    }
  }
  wake_socket_waiters();
}

void Process::thread_ended(Thread thread, int64_t code) const {
  // only the leader's code counts
  if (thread->is_leader) {
    LockGuard g{pcb_->lock};
    pcb_->leader_status = wait_status::exited(code);
  }
  if (pcb_->threads.sub_fetch(1) == 0 && pcb_->pid == 1 && pcb_->notify_exit) {
    shutdown(false);
  }
}
