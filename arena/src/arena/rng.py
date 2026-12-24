"""Pure-Python port of the engine's RNG (engine/include/tp/rng.hpp).

Lets a sandboxed strategy's ``self.rng`` produce the *same* sequence as the
C++ engine's agent sub-stream, so out-of-process matches reproduce in-process
ones draw-for-draw. Integer-only, matches the C++ algorithm exactly.

The host builds ``Rng(rng_seed)`` from the per-strategy seed the worker sends
(the engine's ``agent_seed``). It is never given the match seed.
"""
_MASK = (1 << 64) - 1


def _splitmix64(x):
    x = (x + 0x9E3779B97F4A7C15) & _MASK
    z = x
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & _MASK
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & _MASK
    return (z ^ (z >> 31)) & _MASK, x


def _fnv1a64(data: bytes):
    h = 0xCBF29CE484222325
    for c in data:
        h ^= c
        h = (h * 0x100000001B3) & _MASK
    return h


def _rotl(x, k):
    return ((x << k) | (x >> (64 - k))) & _MASK


class Rng:
    """xoshiro256** — identical to the C++ implementation."""

    def __init__(self, seed):
        x = seed & _MASK
        s = []
        for _ in range(4):
            v, x = _splitmix64(x)
            s.append(v)
        if (s[0] | s[1] | s[2] | s[3]) == 0:
            s[0] = 0x9E3779B97F4A7C15
        self.s = s

    def next(self):
        s = self.s
        result = (_rotl((s[1] * 5) & _MASK, 7) * 9) & _MASK
        t = (s[1] << 17) & _MASK
        s[2] ^= s[0]
        s[3] ^= s[1]
        s[1] ^= s[2]
        s[0] ^= s[3]
        s[2] ^= t
        s[3] = _rotl(s[3], 45)
        return result

    def below(self, n):
        n &= _MASK
        if n == 0:
            return 0
        reject = ((1 << 64) - n) % n          # 2^64 mod n
        while True:
            r = self.next()
            if r >= reject:
                return r % n

    def uniform(self, lo, hi):
        if hi <= lo:
            return lo
        return lo + self.below(hi - lo + 1)


def make_stream(master, name, id=0):
    mix = (master ^ _fnv1a64(name.encode())
           ^ ((id * 0x9E3779B97F4A7C15 + 0x165667B19E3779F9) & _MASK)) & _MASK
    return Rng(mix)


def noise(rng, sigma):
    if sigma <= 1:
        return 0
    total = sum(rng.below(sigma) for _ in range(12))
    return total - 6 * (sigma - 1)
