#pragma once
#include <cstdint>
#include <string_view>
#include "tp/types.hpp"

// Deterministic, portable randomness. One generator (xoshiro256**), our own
// distribution sampling (std::*_distribution is NOT portable across stdlibs),
// and named independent sub-streams derived from the master seed.

namespace tp {

// SplitMix64 — expands a seed into generator state.
inline std::uint64_t splitmix64(std::uint64_t& x) {
    x += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = x;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

inline std::uint64_t fnv1a64(std::string_view s) {
    std::uint64_t h = 0xCBF29CE484222325ULL;
    for (unsigned char c : s) { h ^= c; h *= 0x100000001B3ULL; }
    return h;
}

class Rng {
public:
    Rng() { seed_from(0x243F6A8885A308D3ULL); }
    explicit Rng(std::uint64_t seed) { seed_from(seed); }

    std::uint64_t next() {                       // xoshiro256**
        const std::uint64_t result = rotl(s_[1] * 5, 7) * 9;
        const std::uint64_t t = s_[1] << 17;
        s_[2] ^= s_[0];
        s_[3] ^= s_[1];
        s_[1] ^= s_[2];
        s_[0] ^= s_[3];
        s_[2] ^= t;
        s_[3] = rotl(s_[3], 45);
        return result;
    }

    // Unbiased integer in [0, n) by rejection. Deterministic, no 128-bit math.
    std::uint64_t below(std::uint64_t n) {
        if (n == 0) return 0;
        const std::uint64_t reject = (-n) % n;   // = 2^64 mod n, rejected at the bottom
        std::uint64_t r;
        do { r = next(); } while (r < reject);
        return r % n;
    }

    std::int64_t uniform(std::int64_t lo, std::int64_t hi) {   // inclusive
        if (hi <= lo) return lo;
        return lo + static_cast<std::int64_t>(below(static_cast<std::uint64_t>(hi - lo + 1)));
    }

private:
    static std::uint64_t rotl(std::uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
    void seed_from(std::uint64_t seed) {
        std::uint64_t x = seed;
        for (auto& w : s_) w = splitmix64(x);
        if ((s_[0] | s_[1] | s_[2] | s_[3]) == 0) s_[0] = 0x9E3779B97F4A7C15ULL;
    }
    std::uint64_t s_[4];
};

// A named sub-stream, a pure function of (master seed, name, id). Independent
// streams mean a new draw in one subsystem never shifts another's sequence.
inline Rng make_stream(std::uint64_t master, std::string_view name, std::uint64_t id = 0) {
    const std::uint64_t mix =
        master ^ fnv1a64(name) ^ (id * 0x9E3779B97F4A7C15ULL + 0x165667B19E3779F9ULL);
    return Rng(mix);
}

// SipHash-2-4 of one 64-bit word under the key (k0, k1). One-way: seeing the
// result (and the word) does not give the key away, short of trying every key.
inline std::uint64_t siphash24(std::uint64_t k0, std::uint64_t k1, std::uint64_t m) {
    const auto rotl = [](std::uint64_t x, int k) { return (x << k) | (x >> (64 - k)); };
    std::uint64_t v0 = k0 ^ 0x736F6D6570736575ULL, v1 = k1 ^ 0x646F72616E646F6DULL;
    std::uint64_t v2 = k0 ^ 0x6C7967656E657261ULL, v3 = k1 ^ 0x7465646279746573ULL;
    const auto round = [&] {
        v0 += v1; v1 = rotl(v1, 13); v1 ^= v0; v0 = rotl(v0, 32);
        v2 += v3; v3 = rotl(v3, 16); v3 ^= v2;
        v0 += v3; v3 = rotl(v3, 21); v3 ^= v0;
        v2 += v1; v1 = rotl(v1, 17); v1 ^= v2; v2 = rotl(v2, 32);
    };
    const std::uint64_t len = 8ULL << 56;        // the final block: message length in the top byte
    v3 ^= m;   round(); round(); v0 ^= m;
    v3 ^= len; round(); round(); v0 ^= len;
    v2 ^= 0xFF;
    round(); round(); round(); round();
    return v0 ^ v1 ^ v2 ^ v3;
}

// The seed of one participant's own random stream. A sandboxed strategy is
// handed this number, so it must not lead back to the match seed: whoever has
// the match seed can work out the hidden fair price (docs/hidden-price-design.md).
// Every other stream stays inside the engine and uses make_stream.
inline std::uint64_t agent_seed(std::uint64_t master, std::uint64_t id) {
    return siphash24(master, fnv1a64("agent"), id);
}
inline Rng agent_stream(std::uint64_t master, std::uint64_t id) { return Rng(agent_seed(master, id)); }

// Zero-mean integer noise with std ~= sigma, via sum of 12 uniforms
// (Irwin-Hall). Integers only, no transcendental functions -> fully portable.
inline std::int64_t noise(Rng& rng, std::int64_t sigma) {
    if (sigma <= 1) return 0;
    const std::uint64_t m = static_cast<std::uint64_t>(sigma);
    std::int64_t sum = 0;
    for (int i = 0; i < 12; ++i) sum += static_cast<std::int64_t>(rng.below(m));
    return sum - 6 * (sigma - 1);                // exact mean of the sum is 6*(sigma-1)
}

} // namespace tp
