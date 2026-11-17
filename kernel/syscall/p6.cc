#include "syscall/syscall.h"
#include "arch/pit.h"
#include "proc/pcb.h"
#include "proc/tcb.h"

namespace {
constexpr int CLOEXEC = 0x80000;
struct FutexWaiter {
  Process process;
  uint64_t address;
  bool private_flag;
  bool woken = false;
  FutexWaiter *next = nullptr;
};
SpinLock futex_lock;
FutexWaiter *waiters = nullptr;
}

sync<int64_t> Syscall::dup3(Thread thread) {
  const int oldfd = int(thread->state.rdi), newfd = int(thread->state.rsi);
  const int flags = int(thread->state.rdx);
  if (oldfd == newfd || (flags & ~CLOEXEC)) co_return EINVAL;
  if (newfd < 0) co_return EBADF;
  auto proof = co_await thread->process->files;
  Descriptor *source = proof.data();
  while (source && source->number != oldfd) source = source->next;
  if (!source) co_return EBADF;
  auto file = source->file;
  Descriptor **at = &proof.data();
  while (*at && (*at)->number < newfd) at = &(*at)->next;
  if (*at && (*at)->number == newfd) {
    Descriptor *old = *at;
    *at = old->next;
    delete old;
  }
  *at = new Descriptor{newfd, file, bool(flags & CLOEXEC), *at};
  co_return newfd;
}

sync<int64_t> Syscall::pipe2(Thread thread) {
  int flags = int(thread->state.rsi);
  if (flags & ~CLOEXEC) co_return EINVAL;
  auto process = thread->process;
  auto pipe = StrongRef<Pipe>::make();
  int fds[2];
  fds[0] = co_await Files::add(process, StrongRef<OpenFile>::make(FileKind::PIPE_READ, pipe), flags & CLOEXEC);
  if (fds[0] < 0) co_return fds[0];
  fds[1] = co_await Files::add(process, StrongRef<OpenFile>::make(FileKind::PIPE_WRITE, pipe), flags & CLOEXEC);
  if (fds[1] < 0) {
    co_await Files::close(process, fds[0]);
    co_return fds[1];
  }
  if (!co_await VMM::copy_out(process, VA{thread->state.rdi}, fds, sizeof(fds))) {
    co_await Files::close(process, fds[0]);
    co_await Files::close(process, fds[1]);
    co_return EFAULT;
  }
  co_return 0;
}

sync<int64_t> Syscall::chdir(Thread thread) {
  char path[4096];
  auto process = thread->process;
  auto n = co_await Files::string(process, thread->state.rdi, path, sizeof(path));
  if (n < 0) co_return n;
  auto node = co_await Files::lookup(thread, Files::AT_FDCWD, path);
  if (!node) co_return node.error();
  if (!co_await (*node)->is_dir()) co_return Errno::ENOTDIR;
  auto cwd = co_await *thread->cwd.operator->();
  cwd.data() = *node;
  co_return 0;
}

sync<int64_t> Syscall::getcwd(Thread thread) {
  auto process = thread->process;
  StrongRef<Node> node;
  {
    auto cwd = co_await *thread->cwd.operator->();
    node = cwd.data();
  }
  if (node == nullptr) node = Files::filesystem->root;
  char path[4096];
  uint64_t pos = sizeof(path) - 1;
  path[pos] = 0;
  while (node->number != Files::filesystem->root->number) {
    auto parent = co_await Files::filesystem->get_node(co_await node->find(".."));
    char name[256]{};
    co_await parent->entries([&](uint32_t inode, const char *entry) {
      if (inode == node->number && !(entry[0] == '.' && (entry[1] == 0 || (entry[1] == '.' && entry[2] == 0)))) {
        uint64_t i = 0;
        while ((name[i] = entry[i]) != 0) i++;
      }
    });
    uint64_t n = 0;
    while (name[n]) n++;
    if (!n || n + 1 > pos) co_return Errno::ENAMETOOLONG;
    pos -= n;
    for (uint64_t i = 0; i < n; i++) path[pos + i] = name[i];
    path[--pos] = '/';
    node = parent;
  }
  if (pos == sizeof(path) - 1) path[--pos] = '/';
  uint64_t n = sizeof(path) - pos;
  if (thread->state.rsi < n) co_return Errno::ERANGE;
  if (!co_await VMM::copy_out(process, VA{thread->state.rdi}, path + pos, n)) co_return EFAULT;
  co_return n;
}

sync<int64_t> Syscall::nanosleep(Thread thread) {
  struct Timespec { int64_t sec, nsec; } time;
  if (!co_await VMM::copy_in(thread->process, &time, VA{thread->state.rdi}, sizeof(time))) co_return EFAULT;
  if (time.sec < 0 || time.nsec < 0 || time.nsec >= 1000000000) co_return EINVAL;
  uint64_t hz = Pit::jiffies_per_second;
  uint64_t fraction = (uint64_t(time.nsec) * hz + 999999999) / 1000000000;
  uint64_t ticks = uint64_t(time.sec) > (UINT64_MAX - fraction) / hz
                       ? UINT64_MAX : uint64_t(time.sec) * hz + fraction;
  if (ticks) {
    uint64_t start = Pit::jiffies.get();
    while (Pit::jiffies.get() - start <= ticks) {
      if (thread->process->exiting()) co_return Errno::EINTR;
      co_await yield();
    }
  }
  co_return 0;
}

sync<int64_t> Syscall::futex(Thread thread) {
  auto process = thread->process;
  uint64_t address = thread->state.rdi;
  int op = int(thread->state.rsi);
  uint32_t value = uint32_t(thread->state.rdx);
  if ((address & 3) || (op & ~128) > 1 || (op & ~129)) co_return EINVAL;
  if ((op & 1) == 0) {
    if (thread->state.r10) co_return EINVAL;
    FutexWaiter waiter{process, address, bool(op & 128)};
    bool match = false;
    auto copied = co_await VMM::with_user_page(process, VA{address}, 4, false,
      [&](char *p, uint64_t, uint64_t) {
        LockGuard guard{futex_lock};
        if (!waiter.private_flag) waiter.address = uint64_t(p);
        match = __atomic_load_n(reinterpret_cast<uint32_t *>(p), __ATOMIC_SEQ_CST) == value;
        if (match) { waiter.next = waiters; waiters = &waiter; }
        return 4;
      });
    if (!copied) co_return EFAULT;
    if (!match) co_return EAGAIN;
    while (true) {
      {
        LockGuard guard{futex_lock};
        if (waiter.woken || process->exiting()) {
          FutexWaiter **at = &waiters;
          while (*at && *at != &waiter) at = &(*at)->next;
          if (*at) *at = waiter.next;
          co_return waiter.woken ? 0 : Errno::EINTR;
        }
      }
      co_await yield();
    }
  }
  co_return co_await wake_futex(process, address, value, bool(op & 128));
}

sync<int64_t> Syscall::wake_futex(Process process, uint64_t address,
                                  uint32_t value, bool private_flag) {
  int count = 0;
  auto copied = co_await VMM::with_user_page(process, VA{address}, 4, false,
    [&](char *p, uint64_t, uint64_t) {
      uint64_t key = private_flag ? address : uint64_t(p);
      LockGuard guard{futex_lock};
      for (auto waiter = waiters; waiter && uint32_t(count) < value; waiter = waiter->next) {
        if (waiter->private_flag == private_flag && waiter->address == key &&
            (!private_flag || waiter->process == process) && !waiter->woken) {
          waiter->woken = true;
          count++;
        }
      }
      return 4;
    });
  if (!copied) co_return EFAULT;
  co_return count;
}
