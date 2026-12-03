// Part 1: the Intel e1000 driver (82540EM, what QEMU's -device e1000 is).
//
// Register names and bits are from Intel's "PCI/PCI-X Family of Gigabit
// Ethernet Controllers Software Developer's Manual" (8254x), chapters 13
// (registers) and 3 (descriptors).
//
// The card and the driver share two rings of descriptors in physical memory,
// one for receiving and one for sending. Each descriptor points at a 2 KB
// buffer. The card moves each ring's head; the driver only ever moves the
// tail, so neither side needs a lock to share a ring with the other.
//
// No interrupts: this kernel has no IOAPIC or MSI setup, so the card has no
// way to interrupt us. A task polls the receive ring instead (rx_task).

#include "net/e1000.h"
#include "arch/machine.h"
#include "io/pci.h"
#include "lib/errno.h"
#include "lib/print.h"
#include "mm/physmem.h"
#include "mm/vmm.h"
#include "net/net.h"
#include "sched/async.h"
#include "sched/spin_lock.h"

#ifndef NET_DROP_PERCENT
#define NET_DROP_PERCENT 0
#endif

namespace {

constexpr uint16_t VENDOR_INTEL = 0x8086;
constexpr uint16_t DEVICE_82540EM = 0x100E;

// PCI configuration space
constexpr uint32_t PCI_COMMAND = 0x04;
constexpr uint32_t PCI_COMMAND_MEMORY = 1 << 1; // decode the register BAR
constexpr uint32_t PCI_COMMAND_MASTER = 1 << 2; // let the card DMA

// Registers: byte offsets into BAR 0
constexpr uint32_t CTRL = 0x0000;
constexpr uint32_t STATUS = 0x0008;
constexpr uint32_t EERD = 0x0014;  // EEPROM read
constexpr uint32_t ICR = 0x00C0;   // interrupt cause (read clears)
constexpr uint32_t IMC = 0x00D8;   // interrupt mask clear
constexpr uint32_t RCTL = 0x0100;  // receive control
constexpr uint32_t TCTL = 0x0400;  // transmit control
constexpr uint32_t TIPG = 0x0410;  // transmit inter-packet gap
constexpr uint32_t RDBAL = 0x2800; // receive ring: base low/high, length,
constexpr uint32_t RDBAH = 0x2804; //   head, tail
constexpr uint32_t RDLEN = 0x2808;
constexpr uint32_t RDH = 0x2810;
constexpr uint32_t RDT = 0x2818;
constexpr uint32_t TDBAL = 0x3800; // transmit ring: same layout
constexpr uint32_t TDBAH = 0x3804;
constexpr uint32_t TDLEN = 0x3808;
constexpr uint32_t TDH = 0x3810;
constexpr uint32_t TDT = 0x3818;
constexpr uint32_t MTA = 0x5200; // multicast table, 128 words
constexpr uint32_t RAL0 = 0x5400; // receive address 0: our MAC
constexpr uint32_t RAH0 = 0x5404;

constexpr uint32_t CTRL_ASDE = 1 << 5;     // auto speed detection
constexpr uint32_t CTRL_SLU = 1 << 6;      // set link up
constexpr uint32_t CTRL_RST = 1 << 26;     // reset (self-clearing)
constexpr uint32_t CTRL_PHY_RST = 1u << 31;
constexpr uint32_t CTRL_LRST = 1 << 3;
constexpr uint32_t CTRL_ILOS = 1 << 7;
constexpr uint32_t STATUS_LU = 1 << 1; // link up

constexpr uint32_t EERD_START = 1 << 0;
constexpr uint32_t EERD_DONE = 1 << 4;

constexpr uint32_t RCTL_EN = 1 << 1;
constexpr uint32_t RCTL_BAM = 1 << 15;   // accept broadcasts (ARP requests)
constexpr uint32_t RCTL_SECRC = 1 << 26; // strip the 4-byte CRC
// buffer size bits 16-17 = 00 and BSEX = 0: 2048-byte buffers

constexpr uint32_t TCTL_EN = 1 << 1;
constexpr uint32_t TCTL_PSP = 1 << 3;    // pad short packets
constexpr uint32_t TCTL_CT = 0x10 << 4;  // collision threshold
constexpr uint32_t TCTL_COLD = 0x40 << 12; // collision distance (full duplex)

constexpr uint32_t RAH_AV = 1u << 31; // the address is valid

// Descriptors (section 3.2.3 and 3.3.3), 16 bytes each.
struct RxDesc {
  volatile uint64_t addr;
  volatile uint16_t length;
  volatile uint16_t checksum;
  volatile uint8_t status;
  volatile uint8_t errors;
  volatile uint16_t special;
};
static_assert(sizeof(RxDesc) == 16);

struct TxDesc {
  volatile uint64_t addr;
  volatile uint16_t length;
  volatile uint8_t cso;
  volatile uint8_t cmd;
  volatile uint8_t status;
  volatile uint8_t css;
  volatile uint16_t special;
};
static_assert(sizeof(TxDesc) == 16);

constexpr uint8_t DESC_DD = 1 << 0;  // status: the card is done with it
constexpr uint8_t DESC_EOP = 1 << 1; // rx status: last buffer of a frame
constexpr uint8_t CMD_EOP = 1 << 0;  // tx: last buffer of the frame
constexpr uint8_t CMD_IFCS = 1 << 1; // tx: card appends the CRC
constexpr uint8_t CMD_RS = 1 << 3;   // tx: report status (set DD when sent)

// Ring sizes: the ring's byte length must be a multiple of 128, so a
// multiple of 8 descriptors. 32 of each fit in one page.
constexpr uint32_t RX_COUNT = 32;
constexpr uint32_t TX_COUNT = 32;
constexpr uint32_t BUFFER_BYTES = 2048;
static_assert(RX_COUNT * sizeof(RxDesc) <= FRAME_SIZE);
static_assert(TX_COUNT * sizeof(TxDesc) <= FRAME_SIZE);
static_assert(FRAME_SIZE % BUFFER_BYTES == 0);

constexpr uint16_t ETH_HEADER = 14;
constexpr uint16_t ETH_MIN_FRAME = 60; // without the CRC

// The driver's state. Written once by e1000_init, before `up` is set.
struct Card {
  volatile uint32_t *regs = nullptr;
  uint8_t mac[6] = {};
  RxDesc *rx = nullptr;
  TxDesc *tx = nullptr;
  uint8_t *rx_buf[RX_COUNT] = {};
  uint8_t *tx_buf[TX_COUNT] = {};
  uint32_t rx_next = 0; // the next descriptor the card fills (rx_task only)
  uint32_t tx_tail = 0; // the next free transmit descriptor (tx_lock)
} card;

bool up = false;          // (atomic) e1000_init finished
bool stopping = false;    // (atomic) e1000_stop was called
SpinLock tx_lock{};
int drop_percent = NET_DROP_PERCENT; // (atomic)
uint64_t rng_state = 0;              // rx_task only

// Counters, printed by e1000_stop.
struct Counters {
  uint64_t rx_frames, rx_dropped_debug, rx_bad, rx_ignored;
  uint64_t tx_frames, tx_ring_full;
} counters;

inline void bump(uint64_t &counter) {
  __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED);
}

inline uint32_t reg_read(uint32_t offset) {
  return card.regs[offset / 4];
}

inline void reg_write(uint32_t offset, uint32_t value) {
  card.regs[offset / 4] = value;
}

// Orders our writes to a descriptor before the register write that hands it
// to the card. x86 doesn't reorder stores with stores, so a compiler barrier
// is enough; the sfence is cheap insurance.
inline void barrier() { asm volatile("sfence" ::: "memory"); }

// One zeroed physical page; *pa gets its physical address.
uint8_t *alloc_page(uint64_t *pa) {
  const PPN ppn = physMem.alloc();
  uint8_t *page = (uint8_t *)VA{ppn}.va();
  for (uint64_t i = 0; i < FRAME_SIZE; i++) {
    page[i] = 0;
  }
  *pa = PA{ppn}.pa();
  return page;
}

// Waits for at most about 'spins' polls for (reg & bit) == want.
bool wait_for(uint32_t offset, uint32_t bit, bool want, uint64_t spins) {
  for (uint64_t i = 0; i < spins; i++) {
    if (((reg_read(offset) & bit) != 0) == want) {
      return true;
    }
    pause();
  }
  return false;
}

uint16_t eeprom_read(uint8_t word) {
  reg_write(EERD, (uint32_t(word) << 8) | EERD_START);
  if (!wait_for(EERD, EERD_DONE, true, 1000000)) {
    return 0;
  }
  return uint16_t(reg_read(EERD) >> 16);
}

void read_mac() {
  const uint32_t low = reg_read(RAL0);
  const uint32_t high = reg_read(RAH0);
  if (low != 0 || (high & 0xFFFF) != 0) {
    for (int i = 0; i < 4; i++) {
      card.mac[i] = uint8_t(low >> (8 * i));
    }
    card.mac[4] = uint8_t(high);
    card.mac[5] = uint8_t(high >> 8);
  } else {
    // Not loaded into RA[0]: the EEPROM's words 0-2 hold it.
    for (uint8_t w = 0; w < 3; w++) {
      const uint16_t v = eeprom_read(w);
      card.mac[2 * w] = uint8_t(v);
      card.mac[2 * w + 1] = uint8_t(v >> 8);
    }
  }
  // Make sure RA[0] holds it, marked valid, so the card accepts our frames.
  reg_write(RAL0, uint32_t(card.mac[0]) | uint32_t(card.mac[1]) << 8 |
                      uint32_t(card.mac[2]) << 16 |
                      uint32_t(card.mac[3]) << 24);
  reg_write(RAH0,
            uint32_t(card.mac[4]) | uint32_t(card.mac[5]) << 8 | RAH_AV);
}

void print_mac(const uint8_t mac[6]) {
  constexpr char HEX[] = "0123456789abcdef";
  char text[18];
  for (int i = 0; i < 6; i++) {
    text[3 * i] = HEX[mac[i] >> 4];
    text[3 * i + 1] = HEX[mac[i] & 0xF];
    text[3 * i + 2] = i == 5 ? 0 : ':';
  }
  KPRINT("?", (const char *)text);
}

void init_rx() {
  uint64_t ring_pa;
  card.rx = (RxDesc *)alloc_page(&ring_pa);
  constexpr uint32_t PER_PAGE = FRAME_SIZE / BUFFER_BYTES;
  for (uint32_t i = 0; i < RX_COUNT; i += PER_PAGE) {
    uint64_t pa;
    uint8_t *page = alloc_page(&pa);
    for (uint32_t j = 0; j < PER_PAGE && i + j < RX_COUNT; j++) {
      card.rx_buf[i + j] = page + j * BUFFER_BYTES;
      card.rx[i + j].addr = pa + j * BUFFER_BYTES;
      card.rx[i + j].status = 0;
    }
  }
  reg_write(RDBAL, uint32_t(ring_pa));
  reg_write(RDBAH, uint32_t(ring_pa >> 32));
  reg_write(RDLEN, RX_COUNT * sizeof(RxDesc));
  reg_write(RDH, 0);
  // Every buffer but one is the card's: head == tail would mean "none".
  reg_write(RDT, RX_COUNT - 1);
  card.rx_next = 0;
  reg_write(RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
}

void init_tx() {
  uint64_t ring_pa;
  card.tx = (TxDesc *)alloc_page(&ring_pa);
  constexpr uint32_t PER_PAGE = FRAME_SIZE / BUFFER_BYTES;
  for (uint32_t i = 0; i < TX_COUNT; i += PER_PAGE) {
    uint64_t pa;
    uint8_t *page = alloc_page(&pa);
    for (uint32_t j = 0; j < PER_PAGE && i + j < TX_COUNT; j++) {
      card.tx_buf[i + j] = page + j * BUFFER_BYTES;
      card.tx[i + j].addr = pa + j * BUFFER_BYTES;
      card.tx[i + j].status = DESC_DD; // free: "already sent"
    }
  }
  reg_write(TDBAL, uint32_t(ring_pa));
  reg_write(TDBAH, uint32_t(ring_pa >> 32));
  reg_write(TDLEN, TX_COUNT * sizeof(TxDesc));
  reg_write(TDH, 0);
  reg_write(TDT, 0);
  card.tx_tail = 0;
  // The gap values the manual recommends for 802.3 (IPGT 10, IPGR1 8, IPGR2 6)
  reg_write(TIPG, 10 | (8 << 10) | (6 << 20));
  reg_write(TCTL, TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD);
}

// xorshift64: good enough to pick frames to drop.
uint32_t random_percent() {
  uint64_t x = rng_state;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  rng_state = x;
  return uint32_t(x % 100);
}

// One received frame: hands its payload to the stack by EtherType.
void deliver(const uint8_t *frame, uint16_t len) {
  if (len < ETH_HEADER) {
    bump(counters.rx_bad);
    return;
  }
  bump(counters.rx_frames);
  const int drop = __atomic_load_n(&drop_percent, __ATOMIC_RELAXED);
  if (drop > 0 && int(random_percent()) < drop) {
    bump(counters.rx_dropped_debug);
    return;
  }
  const uint16_t type = uint16_t(frame[12] << 8 | frame[13]);
  const uint8_t *payload = frame + ETH_HEADER;
  const uint16_t payload_len = uint16_t(len - ETH_HEADER);
  if (type == ETHERTYPE_ARP) {
    arp_receive(payload, payload_len);
  } else if (type == ETHERTYPE_IPV4) {
    ip_receive(payload, payload_len);
  } else {
    bump(counters.rx_ignored); // IPv6 and the like
  }
}

// Takes every frame the card has finished. Only rx_task calls it, so the
// receive side needs no lock (and the stack, which may call eth_send to
// answer, is never called with a driver lock held).
void poll_rx() {
  for (uint32_t n = 0; n < RX_COUNT; n++) {
    RxDesc &d = card.rx[card.rx_next];
    if ((d.status & DESC_DD) == 0) {
      return;
    }
    asm volatile("" ::: "memory"); // read the status before the data
    if ((d.status & DESC_EOP) && d.errors == 0 && d.length <= BUFFER_BYTES) {
      deliver(card.rx_buf[card.rx_next], d.length);
    } else {
      bump(counters.rx_bad); // a frame bigger than one buffer, or damaged
    }
    // Give the buffer back: it becomes the card's when the tail passes it.
    d.status = 0;
    barrier();
    reg_write(RDT, card.rx_next);
    card.rx_next = (card.rx_next + 1) % RX_COUNT;
  }
}

async<void> rx_task() {
  while (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
    poll_rx();
    co_await yield();
  }
  co_return;
}

} // namespace

////////////////////////////////////////////////////////////////////////////
// net/net.h: what the stack calls
////////////////////////////////////////////////////////////////////////////

int eth_send(const uint8_t dst_mac[6], uint16_t ethertype, const void *buf,
             uint16_t len) {
  if (!__atomic_load_n(&up, __ATOMIC_ACQUIRE)) {
    return int(Errno::ENODEV);
  }
  if (len > ETH_MTU) {
    return int(Errno::EMSGSIZE);
  }
  LockGuard g{tx_lock};
  const uint32_t i = card.tx_tail;
  TxDesc &d = card.tx[i];
  if ((d.status & DESC_DD) == 0) {
    // The card hasn't sent what's here yet: the whole ring is waiting.
    bump(counters.tx_ring_full);
    return int(Errno::ENOBUFS);
  }
  uint8_t *frame = card.tx_buf[i];
  for (int k = 0; k < 6; k++) {
    frame[k] = dst_mac[k];
    frame[6 + k] = card.mac[k];
  }
  frame[12] = uint8_t(ethertype >> 8);
  frame[13] = uint8_t(ethertype);
  const uint8_t *src = (const uint8_t *)buf;
  for (uint16_t k = 0; k < len; k++) {
    frame[ETH_HEADER + k] = src[k];
  }
  uint16_t total = uint16_t(ETH_HEADER + len);
  while (total < ETH_MIN_FRAME) {
    frame[total++] = 0; // the card pads too (PSP), but zeros are tidier
  }
  d.length = total;
  d.cmd = CMD_EOP | CMD_IFCS | CMD_RS;
  d.status = 0;
  barrier();
  card.tx_tail = (i + 1) % TX_COUNT;
  reg_write(TDT, card.tx_tail);
  bump(counters.tx_frames);
  return 0;
}

const uint8_t *e1000_mac() {
  static const uint8_t none[6] = {};
  return __atomic_load_n(&up, __ATOMIC_ACQUIRE) ? card.mac : none;
}

////////////////////////////////////////////////////////////////////////////
// net/e1000.h
////////////////////////////////////////////////////////////////////////////

bool e1000_up() { return __atomic_load_n(&up, __ATOMIC_ACQUIRE); }

bool e1000_init() {
  auto found = PCI::find(VENDOR_INTEL, DEVICE_82540EM);
  if (!found) {
    KPRINT("e1000: no card\n");
    return false;
  }
  const PCI::Function f = *found;

  // Registers: BAR 0 (128 KB), mapped into the kernel's device region.
  const PCI::Bar bar = f.bar(0);
  card.regs = (volatile uint32_t *)VMM::map_device(bar.pa, bar.bytes).va();

  // Let it answer memory accesses and read/write our memory (DMA). Only the
  // low half: the high half is status bits that writing 1 clears.
  const uint32_t command = f.read(PCI_COMMAND) & 0xFFFF;
  f.write(PCI_COMMAND, command | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);

  // Reset, then no interrupts (we poll), then link up.
  reg_write(IMC, 0xFFFFFFFF);
  reg_write(CTRL, reg_read(CTRL) | CTRL_RST);
  if (!wait_for(CTRL, CTRL_RST, false, 1000000)) {
    KPRINT("e1000: reset didn't finish\n");
    return false;
  }
  reg_write(IMC, 0xFFFFFFFF);
  (void)reg_read(ICR);
  reg_write(CTRL, (reg_read(CTRL) | CTRL_SLU | CTRL_ASDE) &
                      ~(CTRL_LRST | CTRL_PHY_RST | CTRL_ILOS));

  read_mac();
  for (uint32_t i = 0; i < 128; i++) {
    reg_write(MTA + 4 * i, 0);
  }
  init_rx();
  init_tx();

  rng_state = rdtsc() | 1;

  KPRINT("e1000: up, mac ");
  print_mac(card.mac);
  KPRINT(", link ?, dropping ?% of received frames\n",
         (reg_read(STATUS) & STATUS_LU) ? "up" : "down",
         Dec(__atomic_load_n(&drop_percent, __ATOMIC_RELAXED)));

  __atomic_store_n(&up, true, __ATOMIC_RELEASE);
  rx_task();
  return true;
}

void e1000_stop() {
  if (!e1000_up()) {
    return;
  }
  __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
  KPRINT("e1000: received ? (? dropped on purpose, ? bad, ? not IPv4/ARP), "
         "sent ? (? refused, ring full)\n",
         Dec(counters.rx_frames), Dec(counters.rx_dropped_debug),
         Dec(counters.rx_bad), Dec(counters.rx_ignored),
         Dec(counters.tx_frames), Dec(counters.tx_ring_full));
}

int e1000_set_drop_percent(int percent) {
  const int old = __atomic_load_n(&drop_percent, __ATOMIC_RELAXED);
  if (percent >= 0 && percent <= 100) {
    __atomic_store_n(&drop_percent, percent, __ATOMIC_RELAXED);
  }
  return old;
}
