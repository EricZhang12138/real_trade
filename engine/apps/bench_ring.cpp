// D2 loopback bench for the L2a shm transport: parent (pinger) and forked
// child (echoer) exchange messages through two SpscRings in a POSIX shm
// region, each process pinned to its own core (Linux). Reports one-way
// latency two ways — child-stamped (valid because D1 showed the generic
// timer is synchronized across cores) and RTT/2 — plus drain throughput.
//
// Usage: bench_ring [coreA coreB]   (default 2 3: both on cluster 0)

#include "tp/clock.hpp"
#include "tp/shm.hpp"
#include "tp/spsc_ring.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#endif

namespace {

struct Msg {
    std::uint64_t t0 = 0;     // pinger's send timestamp (ticks)
    std::uint64_t t_echo = 0; // echoer's receive timestamp (ticks)
    std::uint64_t seq = 0;
    char pad[40] = {};        // one slot = one cache line
};
static_assert(sizeof(Msg) == 64);

constexpr std::size_t kCap = 1024;
constexpr std::uint64_t kStop = ~0ULL;
constexpr int kWarmup = 10'000;
constexpr int kPings = 200'000;
constexpr std::uint64_t kStream = 10'000'000;

bool pin_self(int core) {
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

// Child: open the region by name (the real cross-process path, not the
// inherited mapping), echo pings back with a receive stamp, then drain the
// throughput stream until the sentinel.
int run_echoer(const char* shm_name, std::size_t bytes, std::size_t ba_off, int core) {
    pin_self(core);
    auto region = tp::ShmRegion::open(shm_name, bytes);
    if (!region.valid()) return 1;
    auto ab = tp::SpscRing<Msg>::attach(region.data());
    auto ba = tp::SpscRing<Msg>::attach(static_cast<char*>(region.data()) + ba_off);
    if (!ab.valid() || !ba.valid()) return 1;

    Msg m{};
    for (;;) {
        while (!ab.try_pop(m)) {}
        if (m.seq == kStop) break;
        m.t_echo = tp::HwClock::raw();
        while (!ba.try_push(m)) {}
    }
    // Throughput phase: count until the next sentinel, report via the ring.
    std::uint64_t n = 0;
    for (;;) {
        while (!ab.try_pop(m)) {}
        if (m.seq == kStop) break;
        ++n;
    }
    Msg done{};
    done.seq = n;
    while (!ba.try_push(done)) {}
    return 0;
}

void report(const char* label, std::vector<std::int64_t>& ticks, const tp::HwClock& clk) {
    std::sort(ticks.begin(), ticks.end());
    const auto at = [&](double q) {
        return clk.to_ns(static_cast<std::uint64_t>(
            std::max<std::int64_t>(0, ticks[static_cast<std::size_t>(q * (ticks.size() - 1))])));
    };
    std::printf("%s: min %" PRId64 "  p50 %" PRId64 "  p99 %" PRId64 "  max %" PRId64 "  ns\n",
                label, at(0.0), at(0.5), at(0.99), at(1.0));
}

} // namespace

int main(int argc, char** argv) {
    const int core_a = argc > 2 ? std::atoi(argv[1]) : 2;
    const int core_b = argc > 2 ? std::atoi(argv[2]) : 3;
    const char* kName = "/tp_bench_ring";

    // One region, both rings: [AB ring][BA ring], each offset cache-aligned.
    const std::size_t ring_bytes =
        (tp::SpscRing<Msg>::bytes_for(kCap) + tp::kCacheLine - 1) & ~(tp::kCacheLine - 1);
    auto region = tp::ShmRegion::create(kName, 2 * ring_bytes);
    if (!region.valid()) {
        std::fprintf(stderr, "shm create failed\n");
        return 1;
    }
    auto ab = tp::SpscRing<Msg>::create(region.data(), kCap);
    auto ba = tp::SpscRing<Msg>::create(static_cast<char*>(region.data()) + ring_bytes, kCap);

    const pid_t child = fork();
    if (child < 0) {
        std::fprintf(stderr, "fork failed\n");
        return 1;
    }
    if (child == 0) {
        // The fork copied owner_ == true; disown so the child's exit (success
        // OR failure) can never unlink the name out from under the parent. It
        // then opens its own mapping by name — the real cross-process path.
        region.disown();
        return run_echoer(kName, 2 * ring_bytes, ring_bytes, core_b);
    }

    const bool pinned = pin_self(core_a);
    tp::HwClock clk;
    std::printf("cores       : %d <-> %d (%s)\n", core_a, core_b,
                pinned ? "pinned" : "unpinned");
    std::printf("slot        : %zu B, capacity %zu\n", sizeof(Msg), kCap);

    std::vector<std::int64_t> oneway, rtt2;
    oneway.reserve(kPings);
    rtt2.reserve(kPings);
    Msg m{}, echo{};
    for (int i = 0; i < kWarmup + kPings; ++i) {
        m.seq = static_cast<std::uint64_t>(i);
        m.t0 = tp::HwClock::raw();
        while (!ab.try_push(m)) {}
        while (!ba.try_pop(echo)) {}
        const std::uint64_t t1 = tp::HwClock::raw();
        if (i >= kWarmup && echo.seq == m.seq) {
            oneway.push_back(static_cast<std::int64_t>(echo.t_echo - echo.t0));
            rtt2.push_back(static_cast<std::int64_t>((t1 - echo.t0) / 2));
        }
    }
    report("one-way (stamped)", oneway, clk);
    report("one-way (rtt/2)  ", rtt2, clk);
#if !defined(__linux__)
    // macOS virtualizes cntvct_el0 per process (a forked child sees a
    // different counter base), so cross-process stamped deltas are garbage
    // here — trust rtt/2. Linux leaves the offset at zero. L2a fairness never
    // compares counters across processes anyway: only the sequencer stamps.
    std::printf("              (stamped one-way is invalid on macOS; use rtt/2)\n");
#endif

    Msg stop{};
    stop.seq = kStop;
    while (!ab.try_push(stop)) {}

    // Throughput: stream kStream messages, child counts and reports back.
    const std::uint64_t s0 = tp::HwClock::raw();
    for (std::uint64_t i = 0; i < kStream; ++i) {
        m.seq = i;
        while (!ab.try_push(m)) {}
    }
    while (!ab.try_push(stop)) {}
    Msg done{};
    while (!ba.try_pop(done)) {}
    const std::int64_t el_ns = clk.to_ns(tp::HwClock::raw() - s0);
    std::printf("throughput  : %.1f M msgs/s (%" PRIu64 "/%" PRIu64 " received)\n",
                static_cast<double>(done.seq) * 1e3 / static_cast<double>(el_ns),
                done.seq, kStream);

    int status = 0;
    waitpid(child, &status, 0);
    return status == 0 ? 0 : 1;
}
