#include "tp_test.hpp"
#include "tp/clock.hpp"

#include <chrono>
#include <cstdint>

// The clock seam is live-only (L2a stamps messages with it; replay never reads
// it), so these are sanity/portability checks, not determinism checks.

TEST_CASE("clock: counter frequency is sane") {
    tp::HwClock clk;
    CHECK(clk.freq_hz() >= 1'000'000ULL);        // >= 1 MHz
    CHECK(clk.freq_hz() <= 10'000'000'000ULL);   // <= 10 GHz
}

TEST_CASE("clock: raw counter is monotonic") {
    tp::HwClock clk;
    std::uint64_t prev = clk.raw();
    bool mono = true;
    for (int i = 0; i < 100'000 && mono; ++i) {
        const std::uint64_t t = clk.raw();
        if (t < prev) mono = false;
        prev = t;
    }
    CHECK(mono);
}

TEST_CASE("clock: to_ns preserves order and is monotone in ticks") {
    tp::HwClock clk;
    // Order preservation of the fixed-point conversion itself.
    std::int64_t prev_ns = clk.to_ns(0);
    bool mono = true;
    for (std::uint64_t t = 1; t <= 1'000'000 && mono; t += 997) {
        const std::int64_t ns = clk.to_ns(t);
        if (ns < prev_ns) mono = false;
        prev_ns = ns;
    }
    CHECK(mono);
    // And of the live path.
    const std::int64_t a = clk.now_ns();
    const std::int64_t b = clk.now_ns();
    CHECK(b >= a);
}

TEST_CASE("clock: to_ns stays near exact division") {
    tp::HwClock clk;
    // Fixed-point truncation must stay within 1 ppb of exact integer division
    // across a day's worth of ticks (error <= ticks * 2^-32 ns by design).
    bool close = true;
    const std::uint64_t day_ticks = clk.freq_hz() * 86'400ULL;
    for (std::uint64_t t = 1; t <= day_ticks && close; t = t * 3 + 1) {
        const auto exact = static_cast<std::int64_t>(
            (static_cast<unsigned __int128>(t) * 1'000'000'000ULL) / clk.freq_hz());
        const std::int64_t got = clk.to_ns(t);
        if (got > exact || exact - got > 1 + static_cast<std::int64_t>(t >> 32)) close = false;
    }
    CHECK(close);
}

TEST_CASE("clock: tracks steady_clock over a busy wait") {
    tp::HwClock clk;
    const auto c0 = std::chrono::steady_clock::now();
    const std::int64_t n0 = clk.now_ns();
    // Busy-wait ~20 ms (no sleep: keeps the measurement scheduler-independent).
    while (std::chrono::steady_clock::now() - c0 < std::chrono::milliseconds(20)) {}
    const std::int64_t hw_ns = clk.now_ns() - n0;
    const std::int64_t ref_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - c0)
                                    .count();
    // Generous bounds: this guards against a wrong cntfrq_el0, not jitter.
    CHECK(hw_ns > ref_ns / 2);
    CHECK(hw_ns < ref_ns * 2);
}
