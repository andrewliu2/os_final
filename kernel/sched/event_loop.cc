/* Copyright (C) 2025 Ahmed Gheith and contributors.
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

#include "sched/event_loop.h"
#include "lib/print.h"
#include "proc/ccb.h"
#include "proc/tcb.h"

namespace impl {

Queue<Event, SpinLock> ready_queue{};
Atomic<uint64_t> started = 0;
Atomic<uint64_t> finished = 0;

[[noreturn]]
void event_loop(bool shutdown_when_done) {
  while ((started == 0) || (finished != started)) {
    if (Event *event = ready_queue.remove()) {
      event->dispatch();
    } else {
      // Idle: let go of an ended thread so its memory can be freed.
      Thread::kernel().enter();
    }
  }
  if (shutdown_when_done) {
    KPRINT("event_loop: all done started=? finished=?, shutting down\n",
           Dec(started.get()), Dec(finished.get()));
    shutdown(true);
  }
  while (true) {
    asm volatile("hlt");
  }
}

} // namespace impl
