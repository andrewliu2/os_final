#pragma once

// Host stand-in for the kernel's sched/atomic.h: only LockGuard is used.

template <typename T> class LockGuard {
  T &it;

public:
  LockGuard(T &it) : it(it) { it.lock(); }
  ~LockGuard() { it.unlock(); }
};
