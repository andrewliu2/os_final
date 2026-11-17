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

#include "proc/pcb.h"
#include "proc/tcb.h"

// mmap in the process's address space: anonymous mappings only.
//   Q: What does a file-backed request return, and why?
//   Q: Why is the offset checked before anything else?
//   Q: When does it wait?
sync<int64_t> Syscall::mmap(Thread thread) {
  const uint64_t addr = thread->state.arg<0, uint64_t>();
  const uint64_t length = thread->state.arg<1, uint64_t>();
  const int prot = thread->state.arg<2, int>();
  const int flags = thread->state.arg<3, int>();
  // (argument 4, the fd: anonymous mappings only, it's ignored)
  const int fd = thread->state.arg<4, int>();
  const uint64_t offset = thread->state.arg<5, uint64_t>();
  // Linux checks these two first (in the system call itself)
  if ((offset & (FRAME_SIZE - 1)) != 0) {
    co_return EINVAL;
  }
  // no file descriptors to map yet: none of them is a file
  StrongRef<Node> node;
  if ((flags & VMM::MAP_ANONYMOUS) == 0) {
    const auto file = co_await Files::get(thread->process, fd);
    if (file == nullptr || file->kind != FileKind::NODE) {
      co_return EBADF;
    }
    if (file->mode == 1 ||
        (file->mode == 0 && (flags & VMM::MAP_TYPE) == VMM::MAP_SHARED &&
         (prot & VMM::PROT_WRITE))) co_return Errno::EACCES;
    if (!co_await file->node->is_file()) {
      co_return Errno::ENODEV;
    }
    node = file->node;
  }
  const auto p = co_await VMM::mmap(thread->process, (void *)addr, length, prot,
                                   flags, node, offset);
  co_return p ? int64_t(*p) : p.error();
}
