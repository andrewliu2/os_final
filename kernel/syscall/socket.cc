#include "syscall/syscall.h"
#include "proc/pcb.h"
#include "proc/tcb.h"

namespace {
SpinLock socket_lock;
Socket *sockets = nullptr;
struct Address { uint16_t family, port; uint32_t ip; char zero[8]; };
uint16_t swap(uint16_t n) { return uint16_t((n << 8) | (n >> 8)); }
// sin_addr is big-endian; net/net.h takes and gives host order
uint32_t swap32(uint32_t n) { return __builtin_bswap32(n); }
struct WaitForDatagram {
  Socket &socket;
  Process process;
  bool await_ready() const noexcept { return false; }
  template <Queueable P> bool await_suspend(std::coroutine_handle<P> handle) {
    LockGuard guard{socket_lock};
    if (socket.head || process->exiting()) return false;
    socket.waiters.add(&handle.promise());
    return true;
  }
  void await_resume() const noexcept {}
};
}

void wake_socket_waiters() {
  LockGuard guard{socket_lock};
  for (auto socket = sockets; socket; socket = socket->next) {
    while (auto waiter = socket->waiters.remove()) impl::ready_queue.add(waiter);
  }
}

Socket::~Socket() {
  LockGuard guard{socket_lock};
  Socket **at = &sockets;
  while (*at && *at != this) at = &(*at)->next;
  if (*at) *at = next;
  while (head) {
    auto packet = head;
    head = packet->next;
    delete[] packet->bytes;
    delete packet;
  }
}

void udp_deliver(uint16_t dst_port, uint32_t src_ip, uint16_t src_port,
                 const void *buf, uint16_t len) {
  LockGuard guard{socket_lock};
  Socket *socket = sockets;
  while (socket && socket->port != dst_port) socket = socket->next;
  if (!socket) return;
  auto packet = new Datagram;
  packet->ip = src_ip;
  packet->port = src_port;
  packet->length = len;
  packet->bytes = new char[len];
  for (unsigned i = 0; i < len; i++) packet->bytes[i] = static_cast<const char *>(buf)[i];
  if (socket->tail) socket->tail->next = packet;
  else socket->head = packet;
  socket->tail = packet;
  if (auto waiter = socket->waiters.remove()) impl::ready_queue.add(waiter);
}

#ifdef UDP_LOOPBACK
int udp_send(uint16_t src_port, uint32_t, uint16_t dst_port, const void *buf, uint16_t len) {
  udp_deliver(dst_port, 0x7f000001, src_port, buf, len); // 127.0.0.1, host order
  return 0;
}
#else
extern int udp_send(uint16_t, uint32_t, uint16_t, const void *, uint16_t) __attribute__((weak));
#endif

sync<int64_t> Syscall::socket(Thread thread) {
  if (thread->state.rdi != 2 || thread->state.rsi != 2 || thread->state.rdx != 0) co_return EINVAL;
  co_return co_await Files::add(thread->process, StrongRef<OpenFile>::make(FileKind::SOCKET), false);
}

sync<int64_t> Syscall::bind(Thread thread) {
  auto file = co_await Files::get(thread->process, int(thread->state.rdi));
  if (file == nullptr || file->kind != FileKind::SOCKET) co_return EBADF;
  Address address;
  if (thread->state.rdx < sizeof(address)) co_return EINVAL;
  if (!co_await VMM::copy_in(thread->process, &address, VA{thread->state.rsi}, sizeof(address))) co_return EFAULT;
  if (address.family != 2 || !address.port) co_return EINVAL;
  LockGuard guard{socket_lock};
  if (file->socket.port) co_return EINVAL;
  auto port = swap(address.port);
  for (auto s = sockets; s; s = s->next) if (s->port == port) co_return -98;
  file->socket.port = port;
  file->socket.next = sockets;
  sockets = &file->socket;
  co_return 0;
}

sync<int64_t> Syscall::sendto(Thread thread) {
  auto process = thread->process;
  auto file = co_await Files::get(process, int(thread->state.rdi));
  if (file == nullptr || file->kind != FileKind::SOCKET) co_return EBADF;
  uint64_t len = thread->state.rdx;
  if (len > 65535 || thread->state.r10 || thread->state.r9 < sizeof(Address)) co_return EINVAL;
  Address address;
  if (!co_await VMM::copy_in(process, &address, VA{thread->state.r8}, sizeof(address))) co_return EFAULT;
  uint16_t source;
  {
    LockGuard guard{socket_lock};
    source = file->socket.port;
  }
  if (address.family != 2 || !source) co_return EINVAL;
  auto bytes = new char[len];
  if (!co_await VMM::copy_in(process, bytes, VA{thread->state.rsi}, len)) { delete[] bytes; co_return EFAULT; }
#ifndef UDP_LOOPBACK
  if (!udp_send) { delete[] bytes; co_return ENOSYS; }
#endif
  int result = udp_send(source, swap32(address.ip), swap(address.port), bytes, uint16_t(len));
  delete[] bytes;
  co_return result < 0 ? result : int64_t(len);
}

sync<int64_t> Syscall::recvfrom(Thread thread) {
  auto process = thread->process;
  auto file = co_await Files::get(process, int(thread->state.rdi));
  if (file == nullptr || file->kind != FileKind::SOCKET) co_return EBADF;
  if (thread->state.r10 & ~uint64_t(0x40)) co_return EINVAL;
  {
    LockGuard guard{socket_lock};
    if (!file->socket.port) co_return EINVAL;
  }
  Datagram *packet;
  while (true) {
    {
      LockGuard guard{socket_lock};
      packet = file->socket.head;
      if (packet) {
        file->socket.head = packet->next;
        if (!file->socket.head) file->socket.tail = nullptr;
        break;
      }
    }
    if (thread->state.r10 & 0x40) co_return EAGAIN;
    if (process->exiting()) co_return Errno::EINTR;
    co_await WaitForDatagram{file->socket, process};
  }
  uint64_t len = thread->state.rdx < packet->length ? thread->state.rdx : packet->length;
  bool ok = co_await VMM::copy_out(process, VA{thread->state.rsi}, packet->bytes, len);
  if (ok && thread->state.r8) {
    uint32_t capacity;
    ok = co_await VMM::copy_in(process, &capacity, VA{thread->state.r9}, sizeof(capacity));
    Address address{2, swap(packet->port), swap32(packet->ip), {}};
    if (ok) ok = co_await VMM::copy_out(process, VA{thread->state.r8}, &address, capacity < sizeof(address) ? capacity : sizeof(address));
    uint32_t size = sizeof(address);
    if (ok) ok = co_await VMM::copy_out(process, VA{thread->state.r9}, &size, sizeof(size));
  }
  delete[] packet->bytes;
  delete packet;
  co_return ok ? int64_t(len) : EFAULT;
}
