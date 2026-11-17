#pragma once

#include "proc/thread.h"
#include "sched/sync.h"
#include <cstdint>

namespace Signals {
sync<int64_t> action(Thread thread);
sync<int64_t> sigreturn(Thread thread);
sync<int64_t> kill(Thread thread);
sync<int64_t> alarm(Thread thread);
sync<bool> deliver(Thread thread);
sync<void> fault(Thread thread, uint64_t address);
}
