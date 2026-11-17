#include "syscall/syscall.h"

#include "lib/debug.h"
#include "proc/elf.h"
#include "proc/pcb.h"
#include "proc/tcb.h"

namespace {
constexpr int O_ACCMODE = 3;
constexpr int O_CREAT = 64;
constexpr int O_EXCL = 128;
constexpr int O_TRUNC = 512;
constexpr int O_APPEND = 1024;
constexpr int O_DIRECTORY = 0x10000;
constexpr int O_NOFOLLOW = 0x20000;
constexpr int O_CLOEXEC = 0x80000;
constexpr int O_PATH = 0x200000;
constexpr int O_TMPFILE = 0x400000;
}

sync<int64_t> Syscall::open(Thread thread, bool at) {
  const auto &state = thread->state;
  const int dirfd = at ? int(state.rdi) : Files::AT_FDCWD;
  const uint64_t path_address = at ? state.rsi : state.rdi;
  const int flags = int(at ? state.rdx : state.rsi);
  if ((flags & O_ACCMODE) == O_ACCMODE ||
      (flags & (O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_PATH | O_TMPFILE)) != 0) {
    co_return EINVAL;
  }
  char path[4096];
  const int64_t n = co_await Files::string(thread->process, path_address, path,
                                         sizeof(path));
  if (n < 0) {
    co_return n;
  }
  const auto node = co_await Files::lookup(thread, dirfd, path,
                                          (flags & O_NOFOLLOW) != 0);
  if (!node) {
    co_return node.error();
  }
  if ((flags & O_DIRECTORY) != 0 && !co_await (*node)->is_dir()) {
    co_return Errno::ENOTDIR;
  }
  if (!co_await (*node)->is_file() && !co_await (*node)->is_dir()) {
    co_return EINVAL;
  }
  auto file = StrongRef<OpenFile>::make(FileKind::NODE, *node);
  file->mode = flags & O_ACCMODE;
  co_return co_await Files::add(thread->process, file, (flags & O_CLOEXEC) != 0);
}

sync<int64_t> Syscall::close(Thread thread) {
  co_return co_await Files::close(thread->process, int(thread->state.rdi));
}

sync<int64_t> Syscall::lseek(Thread thread) {
  const auto file = co_await Files::get(thread->process, int(thread->state.rdi));
  if (file == nullptr) {
    co_return EBADF;
  }
  if (file->kind != FileKind::NODE) {
    co_return Errno::ESPIPE;
  }
  const int64_t offset = int64_t(thread->state.rsi);
  const int whence = int(thread->state.rdx);
  auto proof = co_await file->offset;
  int64_t base;
  switch (whence) {
  case 0:
    base = 0;
    break;
  case 1:
    base = proof.data();
    break;
  case 2:
    base = co_await file->node->size_in_bytes();
    break;
  default:
    co_return EINVAL;
  }
  if (offset > INT64_MAX - base || offset < -base) {
    co_return EINVAL;
  }
  proof.data() = base + offset;
  co_return proof.data();
}

sync<int64_t> Syscall::fork(Thread thread) {
  const Thread child = Process::create();
  if (child == nullptr) {
    co_return EAGAIN;
  }
  const Process parent = thread->process;
  auto exec_proof = co_await parent->exec_lock;
  const Process process = child->process;
  process->ppid = parent->pid;
  process->parent_exited = parent->exited;
  co_await VMM::fork(parent, process);
  co_await Files::inherit(parent, process, false);
  {
    auto cwd = co_await *thread->cwd.operator->();
    child->cwd->unshared() = cwd.data();
  }
  {
    LockGuard g{parent->signal_lock};
    for (int i = 0; i < 16; i++) process->actions[i] = parent->actions[i];
  }
  child->signal_mask = thread->signal_mask;
  auto **frame = &child->signal_frames;
  for (auto *source = thread->signal_frames; source != nullptr; source = source->next) {
    *frame = new TCB::SignalFrame{};
    (*frame)->state.copy_from(source->state);
    (*frame)->mask = source->mask;
    (*frame)->context = source->context;
    frame = &(*frame)->next;
  }
  child->state.copy_from(thread->state);
  child->state.rax = 0;
  {
    auto proof = co_await parent->children;
    if (parent->exiting()) {
      child.exit(0);
      co_return EAGAIN;
    }
    proof.data() = new PCB::Child{process->pid, process->exited, proof.data()};
  }
  child.schedule();
  co_return process->pid;
}

namespace {

constexpr uint64_t ARG_MAX = 128 * 1024;
constexpr int AT_EMPTY_PATH = 0x1000;
constexpr int AT_SYMLINK_NOFOLLOW = 0x100;

sync<int64_t> arguments(Process process, uint64_t address,
                        ELF::Arguments &out, uint64_t &left) {
  if (address == 0) {
    co_return 0;
  }
  for (uint64_t i = 0;; i++) {
    uint64_t pointer;
    if (left < sizeof(pointer)) {
      co_return Errno::E2BIG;
    }
    if (!co_await VMM::copy_in(process, &pointer,
                               VA{address + i * sizeof(pointer)},
                               sizeof(pointer))) {
      co_return Errno::EFAULT;
    }
    left -= sizeof(pointer);
    if (pointer == 0) {
      co_return 0;
    }
    auto &entry = out.add(nullptr, 0);
    bool ended = false;
    while (!ended) {
      if (left == 0) {
        co_return Errno::E2BIG;
      }
      if (pointer >= VA_END.va()) {
        co_return Errno::EFAULT;
      }
      const uint64_t room = FRAME_SIZE - pointer % FRAME_SIZE;
      const uint64_t count = left < room ? left : room;
      const auto copied = co_await VMM::with_user_page(
          process, VA{pointer}, count, false,
          [&](char *text, uint64_t, uint64_t length) {
            uint64_t n = 0;
            while (n < length) {
              if (text[n++] == 0) {
                ended = true;
                break;
              }
            }
            entry.append(text, n);
            return n;
          });
      if (!copied) {
        co_return Errno::EFAULT;
      }
      pointer += *copied;
      left -= *copied;
    }
  }
}

}

sync<int64_t> Syscall::exec(Thread thread, bool at) {
  const auto &state = thread->state;
  const int dirfd = at ? int(state.rdi) : Files::AT_FDCWD;
  const uint64_t path_address = at ? state.rsi : state.rdi;
  const uint64_t argv = at ? state.rdx : state.rsi;
  const uint64_t envp = at ? state.r10 : state.rdx;
  const int flags = at ? int(state.r8) : 0;
  if ((flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) != 0) {
    co_return EINVAL;
  }
  const Process old = thread->process;
  char path[4096];
  const int64_t n = co_await Files::string(old, path_address, path, sizeof(path));
  if (n < 0) {
    co_return n;
  }
  const auto file = co_await Files::lookup(thread, dirfd, path,
                                          (flags & AT_SYMLINK_NOFOLLOW) != 0,
                                          (flags & AT_EMPTY_PATH) != 0);
  if (!file) {
    co_return file.error();
  }
  if (!co_await (*file)->is_file()) {
    co_return Errno::EACCES;
  }
  ELF::Arguments args;
  ELF::Arguments env;
  uint64_t left = ARG_MAX;
  int64_t error = co_await arguments(old, argv, args, left);
  if (error == 0) {
    error = co_await arguments(old, envp, env, left);
  }
  if (error != 0) {
    co_return error;
  }
  const Process image = Process::image(old->pid);
  const uint64_t entry = co_await ELF::load(image, *file);
  if (entry == 0) {
    co_return Errno::ENOEXEC;
  }
  const uint64_t stack = co_await ELF::stack(image, args, env);
  if (stack == 0) {
    co_return Errno::ENOMEM;
  }
  if (!co_await Process::replace_image(thread, image)) {
    co_return EAGAIN;
  }
  SavedState clean;
  thread->state.copy_from(clean);
  thread->state.rip = entry;
  thread->state.rsp = stack;
  co_return 0;
}

namespace {
constexpr int WNOHANG = 1;
}

sync<int64_t> Syscall::wait4(Thread thread) {
  const int pid = int(thread->state.rdi);
  const VA status_address{thread->state.rsi};
  const int options = int(thread->state.rdx);
  const VA usage_address{thread->state.r10};
  if (pid <= 0 || (options & ~WNOHANG) != 0) {
    co_return EINVAL;
  }
  const Process process = thread->process;
  async<int> exited;
  {
    auto proof = co_await process->children;
    if (process->exiting()) {
      co_return Errno::EINTR;
    }
    if (process->pid == 1) {
      PCB::Child *adopted = PCB::take_orphans();
      if (adopted != nullptr) {
        PCB::Child *tail = adopted;
        while (tail->next != nullptr) {
          tail = tail->next;
        }
        tail->next = proof.data();
        proof.data() = adopted;
      }
    }
    PCB::Child *child = proof.data();
    while (child != nullptr && child->pid != uint64_t(pid)) {
      child = child->next;
    }
    if (child == nullptr) {
      co_return Errno::ECHILD;
    }
    if ((options & WNOHANG) != 0 && !child->exited.peek()) {
      co_return 0;
    }
    exited = child->exited;
  }
  auto result = exited.peek();
  while (!result) {
    if (process->exiting()) {
      co_return Errno::EINTR;
    }
    co_await yield();
    result = exited.peek();
  }
  if (process->exiting()) {
    co_return Errno::EINTR;
  }
  const int status = *result;
  auto proof = co_await process->children;
  if (process->exiting()) {
    co_return Errno::EINTR;
  }
  PCB::Child **at = &proof.data();
  while (*at != nullptr && (*at)->pid != uint64_t(pid)) {
    at = &(*at)->next;
  }
  if (*at == nullptr) {
    co_return Errno::ECHILD;
  }
  bool copied = true;
  if (status_address.va() != 0) {
    copied = co_await VMM::copy_out(process, status_address, &status,
                                   sizeof(status));
  }
  if (copied && usage_address.va() != 0) {
    const char zeros[144] = {};
    copied = co_await VMM::copy_out(process, usage_address, zeros, sizeof(zeros));
  }
  if (!copied) {
    co_return EFAULT;
  }
  PCB::Child *old = *at;
  *at = old->next;
  delete old;
  co_return pid;
}

sync<int64_t> Syscall::reboot(Thread thread) {
  const uint32_t magic1 = uint32_t(thread->state.rdi);
  const uint32_t magic2 = uint32_t(thread->state.rsi);
  if (magic1 != 0xfee1dead ||
      (magic2 != 672274793 && magic2 != 85072278 && magic2 != 369367448 &&
       magic2 != 537993216)) {
    co_return EINVAL;
  }
  shutdown(false);
}
