#pragma once

// Part 1: the Intel e1000 (82540EM) driver, QEMU's -device e1000.
//
// The stack's side of the driver (eth_send, e1000_mac) is declared in
// net/net.h. This header is what the rest of the kernel uses to start and
// stop the card, and the debug knobs the syscalls expose.

#include <cstdint>

// Finds the card on the PCI bus and brings it up: maps its registers, resets
// it, reads its MAC address, sets up the receive and transmit rings and
// starts the task that polls the receive ring. Returns false (and the rest
// of this file does nothing) if there's no e1000. Call it once.
bool e1000_init();

// True once e1000_init found and started a card.
bool e1000_up();

// Stops the receive task, so the event loop can finish and the kernel can
// shut down once init exits, and prints the driver's counters.
void e1000_stop();

// The share of received frames the driver throws away on purpose, 0-100,
// to test the game's resends. Starts at NET_DROP_PERCENT (default 0).
// Returns the old value; a value outside 0-100 changes nothing.
int e1000_set_drop_percent(int percent);
