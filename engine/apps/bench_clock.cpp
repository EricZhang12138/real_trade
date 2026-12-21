// D1 microbench for the L2a timestamp source (tp/clock.hpp): counter
// frequency, read overhead (ordered vs relaxed), observable resolution, and —
// on Linux — cross-core monotonicity of the ARM generic timer, which L2a
// depends on when the sequencer core stamps messages from pinned producers.
//
// Usage: bench_clock            (bench on the current core)
//        bench_clock --pairs    (also run the cross-core skew matrix; Linux)

#include "tp/clock.hpp"

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace {

volatile std::uint64_t g_sink; // defeat dead-code elimination

double bench_ns_per_call(std::uint64_t (*read)(), int iters) {
    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t acc = 0;
    for (int i = 0; i < iters; ++i) acc += read();
    const auto t1 = std::chrono::steady_clock::now();
    g_sink = acc;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count() /
           static_cast<double>(iters);
}

#if defined(__linux__)
bool pin_to_core(int core) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
}

// Ping-pong a timestamp between two pinned cores: the producer publishes
// raw() with release semantics, the consumer reads raw() after an acquire
// load. Any consumer read below the published value is a monotonicity
// violation; the minimum positive delta bounds skew + cacheline hop.
struct PairResult {
    int violations = 0;
    std::int64_t min_delta_ticks = INT64_MAX;
};

PairResult run_pair(const tp::HwClock& clk, int core_a, int core_b, int iters) {
    std::atomic<std::uint64_t> box{0};
    std::atomic<bool> ok_a{true}, ok_b{true};
    PairResult res;

    std::thread prod([&] {
        ok_a = pin_to_core(core_a);
        for (int i = 0; i < iters; ++i) {
            while (box.load(std::memory_order_acquire) != 0) {}
            box.store(tp::HwClock::raw(), std::memory_order_release);
        }
    });
    std::thread cons([&] {
        ok_b = pin_to_core(core_b);
        for (int i = 0; i < iters; ++i) {
            std::uint64_t sent;
            while ((sent = box.load(std::memory_order_acquire)) == 0) {}
            const std::uint64_t mine = tp::HwClock::raw();
            const std::int64_t d = static_cast<std::int64_t>(mine - sent);
            if (d < 0) ++res.violations;
            else if (d > 0 && d < res.min_delta_ticks) res.min_delta_ticks = d;
            box.store(0, std::memory_order_release);
        }
    });
    prod.join();
    cons.join();
    if (!ok_a.load() || !ok_b.load()) res.violations = -1; // pinning failed; result meaningless
    (void)clk;
    return res;
}
#endif // __linux__

} // namespace

int main(int argc, char** argv) {
    const bool pairs = argc > 1 && std::strcmp(argv[1], "--pairs") == 0;
    tp::HwClock clk;

#if defined(__aarch64__)
    std::printf("source      : ARM generic timer (cntvct_el0)\n");
#else
    std::printf("source      : clock_gettime(CLOCK_MONOTONIC_RAW) fallback\n");
#endif
    std::printf("freq        : %" PRIu64 " Hz (tick = %.3f ns)\n", clk.freq_hz(),
                1e9 / static_cast<double>(clk.freq_hz()));

    constexpr int kIters = 2'000'000;
    const double ordered = bench_ns_per_call(&tp::HwClock::raw, kIters);
    const double relaxed = bench_ns_per_call(&tp::HwClock::raw_relaxed, kIters);
    std::printf("read (isb)  : %.1f ns/call\n", ordered);
    std::printf("read (plain): %.1f ns/call  (barrier cost %.1f ns)\n", relaxed,
                ordered - relaxed);

    // Observable resolution: smallest positive step between consecutive reads.
    std::uint64_t min_step = UINT64_MAX;
    std::uint64_t prev = tp::HwClock::raw();
    for (int i = 0; i < 1'000'000; ++i) {
        const std::uint64_t t = tp::HwClock::raw();
        if (t > prev && t - prev < min_step) min_step = t - prev;
        prev = t;
    }
    std::printf("resolution  : %" PRIu64 " tick(s) = %" PRId64 " ns\n", min_step,
                clk.to_ns(min_step));

    // to_ns conversion cost on top of a relaxed read.
    {
        const auto t0 = std::chrono::steady_clock::now();
        std::uint64_t acc = 0;
        for (int i = 0; i < kIters; ++i)
            acc += static_cast<std::uint64_t>(clk.to_ns(tp::HwClock::raw_relaxed()));
        const auto t1 = std::chrono::steady_clock::now();
        g_sink = acc;
        const double per =
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count() /
            static_cast<double>(kIters);
        std::printf("read+to_ns  : %.1f ns/call\n", per);
    }

    if (pairs) {
#if defined(__linux__)
        const int n = static_cast<int>(std::thread::hardware_concurrency());
        std::printf("\ncross-core monotonicity (%d cores, 100k ping-pongs/pair)\n", n);
        std::printf("pair    violations  min one-way delta\n");
        for (int a = 0; a < n; ++a) {
            for (int b = 0; b < n; ++b) {
                if (a == b) continue;
                const PairResult r = run_pair(clk, a, b, 100'000);
                if (r.violations < 0) {
                    std::printf("%d -> %d  pinning failed\n", a, b);
                } else {
                    std::printf("%d -> %d  %10d  %" PRId64 " ticks = %" PRId64 " ns\n",
                                a, b, r.violations, r.min_delta_ticks,
                                clk.to_ns(static_cast<std::uint64_t>(r.min_delta_ticks)));
                }
            }
        }
#else
        std::printf("\ncross-core check: Linux only\n");
#endif
    }
    return 0;
}
