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

#include "proc/pcb.h"

#include "lib/errno.h"
#include "mm/vmm.h"
#include "proc/tcb.h"
#include "sched/spin_lock.h"
#include <utility>

namespace {
SpinLock signal_registry_lock{};
PCB *signal_registry = nullptr;
SpinLock orphan_lock{};
PCB::Child *orphans = nullptr;
}

PCB::Child *PCB::take_orphans() {
  LockGuard g{orphan_lock};
  return std::exchange(orphans, nullptr);
}

PCB::PCB(uint64_t cr3, uint64_t pid, impl::VME *vmes, bool register_signal)
    : pid(pid), cr3(cr3), vmes(vmes) {
  if (!register_signal) return;
  LockGuard g{signal_registry_lock};
  signal_next = signal_registry;
  signal_registry = this;
}

int PCB::send_signal(int pid, int signal, int sender) {
  LockGuard g{signal_registry_lock};
  for (PCB *p = signal_registry; p != nullptr; p = p->signal_next) {
    if (p->pid == uint64_t(pid) && !p->exiting()) {
      if (signal != 0) {
        LockGuard signal_guard{p->signal_lock};
        p->pending_signals |= uint64_t(1) << (signal - 1);
        p->signal_senders[signal] = sender;
      }
      return 0;
    }
  }
  return -3;
}

void PCB::replace_signal_target(PCB *old, PCB *image) {
  LockGuard g{signal_registry_lock};
  LockGuard signal_guard{old->signal_lock};
  for (int i = 0; i < 16; i++) {
    if (old->actions[i].handler == 1) image->actions[i] = old->actions[i];
  }
  image->pending_signals = old->pending_signals;
  image->alarm_deadline = old->alarm_deadline;
  PCB **at = &signal_registry;
  while (*at != old) at = &(*at)->signal_next;
  image->signal_next = old->signal_next;
  *at = image;
}

PCB::~PCB() {
  {
    LockGuard g{signal_registry_lock};
    PCB **at = &signal_registry;
    while (*at != nullptr && *at != this) at = &(*at)->signal_next;
    if (*at == this) *at = signal_next;
  }
  // nobody can use its memory any more, no TLB has it (see VMM::free_memory)
  VMM::free_memory(cr3, vmes);
  Files::destroy(files.unshared());
  Child *child = children.unshared();
  if (child != nullptr) {
    Child *tail = child;
    while (tail->next != nullptr) {
      tail = tail->next;
    }
    LockGuard g{orphan_lock};
    tail->next = orphans;
    orphans = child;
  }
  // exit_group's if there was one, its leader's otherwise (like Linux)
  if (notify_exit) {
    std::move(exit_setter).set(exiting_ ? group_status : leader_status);
  }
  // the process is done (see Process::create)
  impl::finished.fetch_add(1);
}

StrongRef<Ext2> Files::filesystem{};

sync<StrongRef<OpenFile>> Files::get(Process process, int fd) {
  auto proof = co_await process->files;
  for (Descriptor *p = proof.data(); p != nullptr; p = p->next) {
    if (p->number == fd) {
      co_return p->file;
    }
  }
  co_return StrongRef<OpenFile>{};
}

sync<int64_t> Files::add(Process process, StrongRef<OpenFile> file,
                         bool close_on_exec) {
  auto proof = co_await process->files;
  Descriptor **at = &proof.data();
  int fd = 0;
  while (*at != nullptr && (*at)->number == fd) {
    if (fd == INT32_MAX) {
      co_return Errno::EMFILE;
    }
    fd++;
    at = &(*at)->next;
  }
  *at = new Descriptor{fd, file, close_on_exec, *at};
  co_return fd;
}

sync<int64_t> Files::close(Process process, int fd) {
  auto proof = co_await process->files;
  Descriptor **at = &proof.data();
  while (*at != nullptr && (*at)->number != fd) {
    at = &(*at)->next;
  }
  if (*at == nullptr) {
    co_return Errno::EBADF;
  }
  Descriptor *old = *at;
  *at = old->next;
  delete old;
  co_return 0;
}

sync<void> Files::inherit(Process from, Process to, bool exec) {
  auto proof = co_await from->files;
  Descriptor **at = &to->files.unshared();
  for (Descriptor *p = proof.data(); p != nullptr; p = p->next) {
    if (!exec || !p->close_on_exec) {
      *at = new Descriptor{p->number, p->file, p->close_on_exec, nullptr};
      at = &(*at)->next;
    }
  }
}

void Files::destroy(Descriptor *head) {
  while (head != nullptr) {
    Descriptor *next = head->next;
    delete head;
    head = next;
  }
}

sync<int64_t> Files::string(Process process, uint64_t address, char *out,
                            uint64_t capacity) {
  uint64_t done = 0;
  bool ended = false;
  while (done < capacity && !ended) {
    if (address >= VA_END.va() || done >= VA_END.va() - address) {
      co_return Errno::EFAULT;
    }
    const uint64_t page_left = FRAME_SIZE - (address + done) % FRAME_SIZE;
    const uint64_t count = capacity - done < page_left ? capacity - done
                                                       : page_left;
    const auto n = co_await VMM::with_user_page(
        process, VA{address + done}, count, false,
        [&](char *bytes, uint64_t, uint64_t count) {
          uint64_t i = 0;
          while (i < count) {
            const char ch = bytes[i];
            out[done + i++] = ch;
            if (ch == 0) {
              ended = true;
              break;
            }
          }
          return i;
        });
    if (!n) {
      co_return Errno::EFAULT;
    }
    done += *n;
  }
  co_return ended ? int64_t(done) : Errno::ENAMETOOLONG;
}

sync<std::expected<StrongRef<Node>, int64_t>>
Files::lookup(Thread thread, int dirfd, const char *path, bool nofollow,
              bool empty_path) {
  StrongRef<Node> node = filesystem->root;
  if (path[0] != '/' && dirfd == AT_FDCWD) {
    auto cwd = co_await *thread->cwd.operator->();
    if (cwd.data() != nullptr) node = cwd.data();
  }
  if (path[0] != '/' && dirfd != AT_FDCWD) {
    const auto file = co_await get(thread->process, dirfd);
    if (file == nullptr) {
      co_return std::unexpected(Errno::EBADF);
    }
    node = file->node;
    if (node == nullptr) {
      co_return std::unexpected(Errno::ENOTDIR);
    }
  }
  if (path[0] == 0) {
    if (empty_path) {
      co_return node;
    }
    co_return std::unexpected(Errno::ENOENT);
  }

  char remaining[4096];
  uint64_t length = 0;
  while (path[length] != 0) {
    if (length == sizeof(remaining) - 1) {
      co_return std::unexpected(Errno::ENAMETOOLONG);
    }
    remaining[length] = path[length];
    length++;
  }
  remaining[length] = 0;
  unsigned links = 0;
  uint64_t pos = 0;
  while (true) {
    while (remaining[pos] == '/') {
      pos++;
      if (remaining[pos] == 0 && !co_await node->is_dir()) {
        co_return std::unexpected(Errno::ENOTDIR);
      }
    }
    if (remaining[pos] == 0) {
      co_return node;
    }
    if (!co_await node->is_dir()) {
      co_return std::unexpected(Errno::ENOTDIR);
    }
    char name[256];
    unsigned n = 0;
    while (remaining[pos] != 0 && remaining[pos] != '/') {
      if (n == sizeof(name) - 1) {
        co_return std::unexpected(Errno::ENAMETOOLONG);
      }
      name[n++] = remaining[pos++];
    }
    name[n] = 0;
    const uint32_t number = co_await node->find(name);
    if (number == 0) {
      co_return std::unexpected(Errno::ENOENT);
    }
    auto found = co_await filesystem->get_node(number);
    if (!co_await found->is_symlink()) {
      node = found;
      continue;
    }
    if (nofollow && remaining[pos] == 0) {
      co_return std::unexpected(Errno::ELOOP);
    }
    if (++links > 40) {
      co_return std::unexpected(Errno::ELOOP);
    }
    const uint64_t size = co_await found->size_in_bytes();
    uint64_t rest = 0;
    while (remaining[pos + rest] != 0) {
      rest++;
    }
    if (size == 0) {
      co_return std::unexpected(Errno::ENOENT);
    }
    if (size + rest >= sizeof(remaining)) {
      co_return std::unexpected(Errno::ENAMETOOLONG);
    }
    char target[4096];
    co_await found->get_symbol(target);
    for (uint64_t i = 0; i <= rest; i++) {
      target[size + i] = remaining[pos + i];
    }
    memcpy(remaining, target, size + rest + 1);
    if (remaining[0] == '/') {
      node = filesystem->root;
    }
    pos = 0;
  }
}
