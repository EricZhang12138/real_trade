#include "tp_test.hpp"
#include "tp/rng.hpp"
using namespace tp;

TEST_CASE("rng is reproducible from the same seed") {
    Rng a(123), b(123);
    for (int i = 0; i < 1000; ++i) CHECK(a.next() == b.next());
}

TEST_CASE("different seeds diverge") {
    Rng a(1), b(2);
    bool diff = false;
    for (int i = 0; i < 10; ++i) if (a.next() != b.next()) diff = true;
    CHECK(diff);
}

TEST_CASE("below stays in range") {
    Rng r(7);
    for (int i = 0; i < 100000; ++i) CHECK(r.below(10) < 10);
    CHECK(r.below(1) == 0);
    CHECK(r.below(0) == 0);
}

TEST_CASE("named sub-streams are a pure function of (seed,name,id)") {
    Rng x1 = make_stream(42, "signal", 0);
    Rng x2 = make_stream(42, "signal", 0);
    for (int i = 0; i < 100; ++i) CHECK(x1.next() == x2.next());

    // Different name or id => different stream.
    Rng m = make_stream(42, "market");
    Rng s = make_stream(42, "signal", 0);
    bool diff = false;
    for (int i = 0; i < 10; ++i) if (m.next() != s.next()) diff = true;
    CHECK(diff);
}

TEST_CASE("noise is zero-mean-ish and bounded") {
    Rng r = make_stream(1, "x");
    const std::int64_t sigma = 20;
    long long sum = 0;
    const int N = 200000;
    for (int i = 0; i < N; ++i) {
        std::int64_t v = noise(r, sigma);
        sum += v;
        CHECK(v >= -6 * (sigma - 1));
        CHECK(v <=  6 * (sigma - 1));
    }
    const double mean = static_cast<double>(sum) / N;   // double only for the assertion
    CHECK(mean > -1.0 && mean < 1.0);
}
