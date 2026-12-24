#pragma once
#if defined(__linux__)
#include <sched.h>
#endif

namespace tp {

// Pin the calling thread to one CPU core. Linux only; elsewhere returns false.
inline bool pin_this_thread(int core) {
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return sched_setaffinity(0, sizeof(set), &set) == 0;
#else
    (void)core;
    return false;
#endif
}

} // namespace tp
