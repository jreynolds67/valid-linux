// How many processors this thread, and what it starts, may use. With a network card
// some are for its packets alone (net/card.hpp), which hardware_concurrency() counts too.
#pragma once

#include <thread>
#ifdef __linux__
#include <sched.h>
#endif

namespace valid {

inline unsigned usable_cores() {
#ifdef __linux__
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof set, &set) == 0) return static_cast<unsigned>(CPU_COUNT(&set));
#endif
    return std::thread::hardware_concurrency();
}

}  // namespace valid
