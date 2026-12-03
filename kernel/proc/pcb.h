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

#pragma once

#include "arch/machine.h"
#include "fs/ext2.h"
#include "lib/debug.h"
#include "lib/shared.h"
#include "mm/vmm.h"
#include "proc/ccb.h"
#include "proc/process.h"
#include "proc/thread.h"
#include "sched/async.h"
#include "sched/atomic.h"
#include "sched/event_loop.h"
#include "sched/mutex.h"
#include "sched/spin_lock.h"
#include "sched/sync.h"
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <type_traits>

struct SignalAction {
  uint64_t handler = 0;
  uint64_t flags = 0;
  uint64_t restorer = 0;
  uint64_t mask = 0;
};

enum class FileKind { INPUT, OUTPUT, DEBUG, NODE, PIPE_READ, PIPE_WRITE, SOCKET };

struct Pipe {
  struct Data {
    char bytes[4096]{};
    uint64_t start = 0;
    uint64_t size = 0;
  };
  Mutex<Data> data{};
  Atomic<bool> reader{true};
  Atomic<bool> writer{true};
};

struct Datagram {
  Datagram *next = nullptr;
  uint32_t ip;
  uint16_t port, length;
  char *bytes;
};

struct Socket {
  uint16_t port = 0;
  Socket *next = nullptr;
  Datagram *head = nullptr, *tail = nullptr;
  Queue<Event, NoLock> waiters{};
  ~Socket();
};

struct OpenFile {
  FileKind kind;
  StrongRef<Node> node;
  Mutex<int64_t> offset{0};
  StrongRef<Pipe> pipe;
  int mode = 0;
  Socket socket;

  OpenFile(FileKind kind, StrongRef<Node> node = {}) : kind(kind), node(node) {}
  OpenFile(FileKind kind, StrongRef<Pipe> pipe) : kind(kind), pipe(pipe) {}
  ~OpenFile() {
    if (kind == FileKind::PIPE_READ) pipe->reader = false;
    if (kind == FileKind::PIPE_WRITE) pipe->writer = false;
  }
};

struct Descriptor {
  int number;
  StrongRef<OpenFile> file;
  bool close_on_exec;
  Descriptor *next;
};

namespace Files {
constexpr int AT_FDCWD = -100;
extern StrongRef<Ext2> filesystem;

sync<StrongRef<OpenFile>> get(Process process, int fd);
sync<int64_t> add(Process process, StrongRef<OpenFile> file, bool close_on_exec);
sync<int64_t> close(Process process, int fd);
sync<void> inherit(Process from, Process to, bool exec);
void destroy(Descriptor *head);
sync<int64_t> string(Process process, uint64_t address, char *out,
                     uint64_t capacity);
sync<std::expected<StrongRef<Node>, int64_t>>
lookup(Thread thread, int dirfd, const char *path, bool nofollow = false,
       bool empty_path = false);
}

// Linux wait statuses: how to make one, and what a shell shows.
//   Q: How do the W* macros in user code decode them?
namespace wait_status {

// The status for exit(code): code's low 8 bits.
constexpr int exited(int64_t code) { return int((code & 0xff) << 8); }

// The status for death by signal (no core dump).
constexpr int killed(int signal) { return signal & 0x7f; }
constexpr int SIGSEGV = 11;

// $?: the exit code, or 128 + the signal that killed it.
constexpr int shell_code(int status) {
  return (status & 0x7f) == 0 ? (status >> 8) & 0xff : 128 + (status & 0x7f);
}

} // namespace wait_status

// Processes and threads: what runs, what owns memory, when it ends.
//   Q: When does a process end, and whose code is its status?
//   Q: How do other threads stop after exit_group?
//   Q: Which address space is loaded on a core, and when does it change?
//   Q: Why doesn't kernel code depend on the loaded address space?
// The process control block, reached only through a Process.
//   Q: Why can't code hold a PCB * of its own?
struct PCB {
  const uint64_t pid; // its first thread's tid, 0 for kernel()

  // The value for CR3: its PML4's physical address.
  const uint64_t cr3;
  // Its VMEs: sorted, non-overlapping, starting with a page-0 dummy.
  Mutex<impl::VME *> vmes;
  Mutex<Descriptor *> files{nullptr};
  struct Child {
    uint64_t pid;
    async<int> exited;
    Child *next = nullptr;
  };
  static Child *take_orphans();
  Mutex<Child *> children{nullptr};
  Mutex<bool> exec_lock{false};
  uint64_t ppid = 0;
  async<int> parent_exited{};
  Atomic<uint64_t> threads{0};
  SpinLock signal_lock{};
  SignalAction actions[16]{};
  uint64_t pending_signals = 0;
  int signal_senders[16]{};
  uint64_t alarm_deadline = 0;
  PCB *signal_next = nullptr;
  static int send_signal(int pid, int signal, int sender);
  static void replace_signal_target(PCB *old, PCB *image);

private:
  // Sets exited, once; only ~PCB uses it.
  //   Q: Why must it be declared before exited?
  async_setter<int> exit_setter{};

public:
  // The process's end: its status, once its memory is gone.
  //   Q: Why must you not wait for it while holding the process?
  async<int> exited = exit_setter.result();
  Atomic<bool> notify_exit{true};

  PCB(const PCB &) = delete;
  PCB &operator=(const PCB &) = delete;

  // Has exit_group been called?
  bool exiting() const { return exiting_; }

private:
  // Protects its life: exiting_ and the statuses.
  SpinLock lock{};
  Atomic<bool> exiting_{false}; // written under lock, read anywhere
  // Exit statuses (see wait_status)
  int group_status = 0;  // exit_group's, if exiting_
  int leader_status = 0; // its first thread's exit, once it ended

  // Process does the work; only StrongRef::make builds a PCB.
  friend class Process;
  friend class StrongRef<PCB>;
  friend class impl::Middle<PCB>;
  PCB(uint64_t cr3, uint64_t pid, impl::VME *vmes, bool register_signal = true);

  // The process is over: frees its memory, then sets exited.
  //   Q: Who holds the last reference, usually?
  //   Q: Why is no lock or TLB shootdown needed here?
  ~PCB();
};
