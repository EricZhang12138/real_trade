#pragma once
// Tiny zero-dependency test harness. Chosen over doctest/Catch2 to keep the
// engine build dependency-free and offline (the "dep-light" principle); trivial
// to swap for a richer framework later.
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace tptest {

struct Case { std::string name; std::function<void()> fn; };

inline std::vector<Case>& registry() { static std::vector<Case> r; return r; }
inline int& failures() { static int f = 0; return f; }

struct Reg {
    Reg(const std::string& n, std::function<void()> f) { registry().push_back({n, std::move(f)}); }
};

inline void check(bool cond, const char* expr, const char* file, int line) {
    if (!cond) { ++failures(); std::printf("    FAIL %s:%d: %s\n", file, line, expr); }
}

} // namespace tptest

#define TP_CONCAT2(a, b) a##b
#define TP_CONCAT(a, b) TP_CONCAT2(a, b)

#define TEST_CASE(name)                                                               \
    static void TP_CONCAT(tp_case_, __LINE__)();                                      \
    static tptest::Reg TP_CONCAT(tp_reg_, __LINE__)(name, &TP_CONCAT(tp_case_, __LINE__)); \
    static void TP_CONCAT(tp_case_, __LINE__)()

#define CHECK(cond) tptest::check((cond), #cond, __FILE__, __LINE__)
#define REQUIRE(cond) do { bool _c = (cond); tptest::check(_c, #cond, __FILE__, __LINE__); if (!_c) return; } while (0)

// `tp_tests some words` runs only the tests whose name contains "some words".
#define TP_TEST_MAIN                                                                  \
    int main(int argc, char** argv) {                                                 \
        std::string only;                                                             \
        for (int i = 1; i < argc; ++i) only += (i > 1 ? " " : "") + std::string(argv[i]); \
        int total = 0;                                                                \
        for (auto& c : tptest::registry()) {                                          \
            if (c.name.find(only) == std::string::npos) continue;                     \
            ++total;                                                                  \
            const int before = tptest::failures();                                    \
            std::printf("[ RUN  ] %s\n", c.name.c_str());                             \
            c.fn();                                                                   \
            if (tptest::failures() == before) std::printf("[  OK  ] %s\n", c.name.c_str()); \
            else                              std::printf("[ FAIL ] %s\n", c.name.c_str()); \
        }                                                                             \
        std::printf("\n%d tests, %d failures\n", total, tptest::failures());          \
        return tptest::failures() == 0 ? 0 : 1;                                       \
    }
