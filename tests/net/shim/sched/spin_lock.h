#pragma once

// Host stand-in for the kernel's SpinLock.

#include <mutex>

#include "no_host_errno.h"

class SpinLock {
  std::mutex m;

public:
  SpinLock() = default;
  SpinLock(const SpinLock &) = delete;
  SpinLock &operator=(const SpinLock &) = delete;
  void lock() { m.lock(); }
  void unlock() { m.unlock(); }
};
