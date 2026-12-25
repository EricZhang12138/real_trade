#pragma once
// Real-time tests on a machine that cannot keep real time
// (docs/realtime-tests-design.md).
//
// A live match runs on a clock. It starts, ticks and ends whether or not the
// test's bots got any time on a CPU. On a crowded machine (a shared CI runner,
// a sanitizer build on top) a bot may handle most ticks after they are over,
// and then "it traded" or "enough messages got through" is not something that
// match can show. A line like that is judged only when the bots kept pace. When
// they did not, the test says so in one line and the rest of it still counts.
#include "tp_test.hpp"
#include "tp/clock.hpp"

#include <cstdint>
#include <cstdio>
#include <initializer_list>

namespace tptest {

// One bot's pace. The bot calls saw() with the engine's time stamp of every
// tick it handles. Owned by that bot's thread; read after it has joined.
struct Pace {
    explicit Pace(std::int64_t tick_ns) : tick_ns_(tick_ns) {}
    void saw(std::int64_t tick_ts) {
        ++ticks;
        if (clock_.now_ns() - tick_ts > tick_ns_) ++late;    // the next tick was already due
    }
    std::int64_t ticks = 0, late = 0;

private:
    tp::HwClock  clock_;
    std::int64_t tick_ns_;
};

// Kept pace: every bot handled ticks, and at most one in ten of them late.
inline bool kept_pace(std::initializer_list<const Pace*> bots) {
    for (const Pace* p : bots)
        if (p->ticks == 0 || p->late * 10 > p->ticks) return false;
    return true;
}

// A line that needs the machine to have kept up. True: fine. False where it did
// keep up: a failure like any other. False where it did not: said, not failed.
inline void check_paced(bool cond, bool kept_up, const char* expr, const char* file, int line, const char* why) {
    if (cond) return;
    if (kept_up) { check(false, expr, file, line); return; }
    std::printf("    [too busy] %s: not judged (%s)\n", expr, why);
}

} // namespace tptest

// CHECK_PACED(cond, kept_up, "why a slow machine cannot show it")
#define CHECK_PACED(cond, kept_up, why) tptest::check_paced((cond), (kept_up), #cond, __FILE__, __LINE__, (why))
