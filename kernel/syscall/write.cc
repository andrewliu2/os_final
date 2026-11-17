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

#include "syscall/syscall.h"

#include "io/console.h"
#include "lib/debug.h"
#include "lib/print.h"
#include "proc/pcb.h"
#include "proc/tcb.h"

namespace {

//   Q: Why copy the bytes in instead of sending them from the user's page?
//   Q: Why does a bigger MAX_WRITE make the coroutine's frame bigger?
constexpr uint64_t MAX_WRITE = 256;

// stderr: the debug output (COM1), with the kernel's own prints, under
// KPRINT's lock.
//   Q: Why hold the lock for the whole write?
//   Q: Why is busy-waiting (putch) acceptable here but not for stdout?
void debug_write(const char *bytes, uint64_t n) {
  impl::print_lock();
  for (uint64_t i = 0; i < n; i++) {
    putch(bytes[i]);
  }
  impl::print_unlock();
}

} // namespace

// write(fd, buf, len): stdout (1) goes to the console (COM2), stderr (2) to
// the debug output (COM1).
//   Q: How much of buf does it send?
//   Q: What does it return for any other fd?
//
// BOGUS: the file descriptors are hard-wired (fd 1 is always the console,
// fd 2 the debug output). There's no per-process table of open files, so
// nothing can be opened, closed, duplicated or redirected. Replace this with
// the real thing: look fd up in the process's file table and write to
// whatever file it names.
sync<int64_t> Syscall::write(Thread thread) {
  const int fd = int(thread->state.rdi);
  const VA buf{thread->state.rsi};
  const uint64_t len = thread->state.rdx;
  const Process process = thread->process;
  const auto file = co_await Files::get(process, fd);
  if (file == nullptr || file->kind == FileKind::INPUT ||
      file->kind == FileKind::PIPE_READ) { // BOGUS: hard-wired, see above
    co_return EBADF;
  }
  if (file->kind == FileKind::NODE && file->mode == 0) co_return EBADF;
  if (file->kind == FileKind::NODE && co_await file->node->is_dir()) co_return Errno::EISDIR;
  if (!user_range(buf.va(), len)) {
    co_return EFAULT;
  }
  if (len == 0) {
    co_return 0;
  }
  char bytes[MAX_WRITE];
  uint64_t n = len < sizeof(bytes) ? len : sizeof(bytes);

  if (file->kind == FileKind::NODE) {
    auto proof = co_await file->offset;
    auto write_proof = co_await file->node->writes;
    uint64_t done = 0;
    while (done < len && uint64_t(proof.data()) < UINT32_MAX) {
      n = len - done < sizeof(bytes) ? len - done : sizeof(bytes);
      if (n > UINT32_MAX - uint64_t(proof.data())) n = UINT32_MAX - uint64_t(proof.data());
      if (!co_await VMM::copy_in(process, bytes, VA{buf.va() + done}, n))
        co_return done ? int64_t(done) : EFAULT;
      const int64_t written = co_await file->node->write_cached(uint32_t(proof.data()), n, bytes);
      proof.data() += written;
      done += written;
    }
    co_return done ? int64_t(done) : Errno::EFBIG;
  }

  if (file->kind == FileKind::PIPE_WRITE) {
    uint64_t done = 0;
    while (done < len) {
      n = len - done < sizeof(bytes) ? len - done : sizeof(bytes);
      if (!co_await VMM::copy_in(process, bytes, VA{buf.va() + done}, n)) {
        co_return done ? int64_t(done) : EFAULT;
      }
      while (true) {
        {
          auto proof = co_await file->pipe->data;
          auto &data = proof.data();
          if (!file->pipe->reader) co_return done ? int64_t(done) : Errno::EPIPE;
          if (sizeof(data.bytes) - data.size >= n) {
            for (uint64_t i = 0; i < n; i++) data.bytes[(data.start + data.size + i) % sizeof(data.bytes)] = bytes[i];
            data.size += n;
            done += n;
            break;
          }
        }
        if (process->exiting()) co_return done ? int64_t(done) : Errno::EINTR;
        co_await yield();
      }
    }
    co_return done;
  }
  // The most one write sends: the rest is a short write.
  if (!co_await VMM::copy_in(process, bytes, buf, n)) {
    co_return EFAULT;
  }
  if (file->kind == FileKind::OUTPUT) { // BOGUS: hard-wired, see above
    co_await Console::write(bytes, n);
  } else {
    debug_write(bytes, n);
  }
  co_return n;
}
