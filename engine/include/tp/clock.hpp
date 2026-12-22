#pragma once
#include <cstdint>

// Real wall-clock source for Tier L2a (docs/execution-tiers-design.md section 5).
//
// L0/L1 run on virtual time and never touch this; replay feeds recorded
// timestamps back through MatchCore and needs no clock at all. Only the live
// L2a driver reads this, stamping each inbound message at ring-pull time.
//
// On aarch64 this reads the ARM generic timer (cntvct_el0) directly — no
// syscall on the hot path. Everywhere else it falls back to
// clock_gettime(CLOCK_MONOTONIC_RAW) so the Mac build stays green. Concrete
// class, no virtuals: a vtable indirection has no place on the stamp path.

#include <time.h>

namespace tp {

class HwClock {
public:
    HwClock() : freq_(read_freq()) {
        // Virtualized hosts (CI runners, VMs) can expose a zero or absurd
        // cntfrq_el0 — and (x / 0) on aarch64 silently yields 0, which would
        // freeze now_ns() at 0 and spin every wall-clock loop forever. A VM
        // can also report a sane frequency while the counter itself never
        // advances — equally fatal, so probe advancement too (once per
        // process; see counter_advances). Fall back to clock_gettime if
        // either check fails.
        if (freq_ < 1'000'000ULL || freq_ > 10'000'000'000ULL || !counter_advances()) {
            syscall_fallback_ = true;
            freq_ = 1'000'000'000ULL;
        }
        // ns = ticks * (1e9 / freq) as fixed-point: mult = (1e9 << 32) / freq,
        // then (ticks * mult) >> 32. One 128-bit multiply per conversion, no
        // division on the hot path. 1e9 << 32 < 2^62, so the init fits u64.
        mult_ = (1'000'000'000ULL << 32) / freq_;
    }

    // Counter frequency in Hz (cntfrq_el0 on aarch64; 1 GHz on the fallback).
    std::uint64_t freq_hz() const { return freq_; }

#if defined(__aarch64__)
    // Ordered read: the isb keeps the counter read from being speculated ahead
    // of earlier instructions — required when the timestamp orders messages.
    static std::uint64_t raw() {
        std::uint64_t t;
        asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t)::"memory");
        return t;
    }
    // Unordered read, only for benchmarking the barrier cost.
    static std::uint64_t raw_relaxed() {
        std::uint64_t t;
        asm volatile("mrs %0, cntvct_el0" : "=r"(t));
        return t;
    }
#else
    // Fallback: raw ticks are already nanoseconds (freq_ = 1 GHz, mult_ = 1.0
    // in fixed-point), so to_ns() is exact identity.
    static std::uint64_t raw() { return syscall_ns(); }
    static std::uint64_t raw_relaxed() { return raw(); }
#endif

    static std::uint64_t syscall_ns() {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
        return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
               static_cast<std::uint64_t>(ts.tv_nsec);
    }

    // Multiplication by a positive constant preserves order, so now_ns() is
    // monotonic wherever raw() is. Product < 2^101, fits the 128-bit temporary.
    std::int64_t to_ns(std::uint64_t ticks) const {
        return static_cast<std::int64_t>(
            (static_cast<unsigned __int128>(ticks) * mult_) >> 32);
    }
    std::int64_t now_ns() const {
        if (syscall_fallback_) return static_cast<std::int64_t>(syscall_ns());
        return to_ns(raw());
    }

private:
    // One-time per process: does the architectural counter actually move
    // across 200 µs of real (syscall-clock) time? Static so the probe cost is
    // paid once, not per HwClock construction (busy_wait helpers construct
    // these freely).
    static bool counter_advances() {
#if defined(__aarch64__)
        static const bool ok = [] {
            const std::uint64_t a = raw();
            const std::uint64_t t0 = syscall_ns();
            while (syscall_ns() - t0 < 200'000ULL) {}
            return raw() != a;
        }();
        return ok;
#else
        return true;
#endif
    }

    static std::uint64_t read_freq() {
#if defined(__aarch64__)
        std::uint64_t f;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
        return f;
#else
        return 1'000'000'000ULL;
#endif
    }

    std::uint64_t freq_;
    std::uint64_t mult_ = 0;
    bool syscall_fallback_ = false;
};

} // namespace tp
