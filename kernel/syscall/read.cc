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
#include "proc/pcb.h"
#include "proc/tcb.h"

// read(fd, buf, len): stdin only, one character from the console (COM2),
// raw: no echo, no line editing.
//   Q: Why does it return after one character instead of filling buf?
//   Q: What does the thread do while it waits for a key, and its core?
//   Q: Why read the key before touching buf?
//
// BOGUS: the file descriptors are hard-wired (fd 0 is always the console).
// There's no per-process table of open files, so nothing can be opened,
// closed, duplicated or inherited. Replace this with the real thing: look
// fd up in the process's file table and read from whatever file it names.
sync<int64_t> Syscall::read(Thread thread) {
  const int fd = int(thread->state.rdi);
  const VA buf{thread->state.rsi};
  const uint64_t len = thread->state.rdx;
  const Process process = thread->process;
  const auto file = co_await Files::get(process, fd);
  if (file == nullptr || file->kind == FileKind::OUTPUT ||
      file->kind == FileKind::DEBUG || file->kind == FileKind::PIPE_WRITE) { // BOGUS: hard-wired, see above
    co_return EBADF;
  }
  if (!user_range(buf.va(), len)) {
    co_return EFAULT;
  }
  if (file->kind == FileKind::NODE && file->mode == 1) co_return EBADF;
  if (file->kind == FileKind::NODE && co_await file->node->is_dir()) {
    co_return Errno::EISDIR;
  }
  // Nothing to read: Linux returns 0 without waiting.
  if (len == 0) {
    co_return 0;
  }
  if (file->kind == FileKind::INPUT) {
    const auto ch = co_await Console::getch(process);
    if (!ch) {
      co_return Errno::EINTR;
    }
    if (*ch == 4) co_return 0;
    co_return co_await VMM::copy_out(process, buf, &*ch, 1) ? 1 : EFAULT;
  }
  if (file->kind == FileKind::PIPE_READ) {
    while (true) {
      {
        auto proof = co_await file->pipe->data;
        auto &data = proof.data();
        if (data.size != 0) {
          char bytes[256];
          uint64_t n = len < sizeof(bytes) ? len : sizeof(bytes);
          if (n > data.size) n = data.size;
          for (uint64_t i = 0; i < n; i++) bytes[i] = data.bytes[(data.start + i) % sizeof(data.bytes)];
          if (!co_await VMM::copy_out(process, buf, bytes, n)) co_return EFAULT;
          data.start = (data.start + n) % sizeof(data.bytes);
          data.size -= n;
          co_return n;
        }
        if (!file->pipe->writer) co_return 0;
      }
      if (process->exiting()) co_return Errno::EINTR;
      co_await yield();
    }
  }
  auto proof = co_await file->offset;
  auto write_proof = co_await file->node->writes;
  const uint64_t size = co_await file->node->size_in_bytes();
  const uint64_t offset = uint64_t(proof.data());
  if (offset >= size) {
    co_return 0;
  }
  const uint64_t limit = len < size - offset ? len : size - offset;
  uint64_t done = 0;
  char bytes[4096];
  while (done < limit) {
    const uint64_t room = FRAME_SIZE - (buf.va() + done) % FRAME_SIZE;
    const uint64_t n = limit - done < room ? limit - done : room;
    const int64_t count = co_await file->node->read_all(
        uint32_t(offset + done), uint32_t(n), bytes);
    if (count <= 0) {
      co_return done != 0 ? int64_t(done) : Errno::EIO;
    }
    if (!co_await VMM::copy_out(process, VA{buf.va() + done}, bytes, count)) {
      co_return done != 0 ? int64_t(done) : EFAULT;
    }
    done += count;
    proof.data() += count;
  }
  co_return done;
}
