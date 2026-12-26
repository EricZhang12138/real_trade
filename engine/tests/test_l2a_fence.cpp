#include "tp_test.hpp"
#include "tp/l2_house.hpp"
#include "tp/l2a_engine.hpp"
#include "tp/clock.hpp"
#include "tp/l2a_launch.hpp"
#include "tp/log.hpp"
#include "tp/shm.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif

// A bot as a program of its own, and the fence around it
// (docs/l2a-fence-design.md, part 2). The fence is Linux only and needs
// bubblewrap and statically linked bots; where a machine has no fence, the
// lines that need one say so and are not judged. Every attempt is also made
// without the fence, where most of them work: that is what shows the test
// would notice a fence that was not there.

namespace {

using namespace tp;

const std::string kBuild = TP_BUILD_DIR;    // where the bot programs were built
#if defined(TP_BOTS_STATIC)
constexpr bool kBotsStatic = true;
#else
constexpr bool kBotsStatic = false;         // a sanitizer build: such a bot cannot run with no files in view
#endif

bool fence_here() {
    static const bool ok = kBotsStatic && l2a_fence_available();
    static const bool said = [] {
        if (!ok) std::printf("    [no fence] this machine or this build cannot make the fence: those lines are not judged\n");
        return true;
    }();
    (void)said;
    return ok;
}

struct Said {
    std::string text;      // what the probe reported, if anything
    bool clean = false;    // it ran to its end
    bool started = false;
};

// Runs one attempt of the probe as a bot and returns what it reported.
Said attempt(bool fence, std::vector<std::string> args, const L2aHandles& h, int core = -1, std::size_t memory = 0) {
    Said out;
    int report[2];
    if (::pipe(report) != 0) return out;
    L2aLaunch how;
    how.program = kBuild + "/l2a_fence_probe";
    how.args = std::move(args);
    how.handles = h;
    how.extra = report[1];
    how.core = core;
    how.memory_bytes = memory;
    how.fence = fence;
    const pid_t k = l2a_launch(how);
    ::close(report[1]);
    if (k > 0) {
        out.started = true;
        char buf[256];
        for (ssize_t n; (n = ::read(report[0], buf, sizeof buf)) > 0;) out.text.append(buf, static_cast<std::size_t>(n));
        int st = 0;
        ::waitpid(k, &st, 0);
        out.clean = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    }
    ::close(report[0]);
    return out;
}

bool has(const Said& s, const char* word) { return s.text.find(word) != std::string::npos; }

// CHECK that the probe said exactly this, and show what it did say if not.
#define CHECK_SAID(said, expected)                                                          \
    do {                                                                                    \
        const bool same_ = (said).text == (expected);                                       \
        CHECK(same_);                                                                       \
        if (!same_) std::printf("         it said: \"%s\"\n", (said).text.c_str());            \
    } while (0)

} // namespace

#if defined(__linux__) && defined(__aarch64__)
#include <sys/syscall.h>

TEST_CASE("fence: the list of system calls a bot may make is this list") {
    // Written out a second time on purpose. The probe shows that some calls end
    // a bot; it cannot show that every call off the list does. So adding a call
    // to the list has to be done here as well, where it is seen.
    std::vector<int> expected = {
        SYS_exit, SYS_exit_group,
        SYS_read, SYS_write, SYS_close, SYS_fstat, SYS_newfstatat, SYS_lseek,
        SYS_brk, SYS_mmap, SYS_munmap, SYS_mprotect, SYS_mremap,
        SYS_futex, SYS_nanosleep, SYS_clock_nanosleep, SYS_sched_yield,
        SYS_clock_gettime, SYS_gettimeofday,
        SYS_set_tid_address, SYS_set_robust_list, SYS_rseq, SYS_getrandom,
        SYS_rt_sigaction, SYS_rt_sigprocmask, SYS_rt_sigreturn, SYS_sigaltstack,
        SYS_getpid, SYS_gettid, SYS_sched_getaffinity, SYS_uname,
        SYS_wait4,
        SYS_execve,
    };
    std::vector<int> allowed = l2a_fence_allowed_calls();
    std::sort(expected.begin(), expected.end());
    std::sort(allowed.begin(), allowed.end());
    CHECK(allowed == expected);
}
#endif

TEST_CASE("fence: a bot started as a program holds its two handles and was told nothing") {
    ShmRegion feed = ShmRegion::create(1 << 16, false), own = ShmRegion::create(1 << 16, true);
    ShmRegion rival = ShmRegion::create(1 << 16, true);              // a handle of ours it must not get
    REQUIRE(feed.valid() && own.valid() && rival.valid());
    const L2aHandles h{feed.handle(), own.handle()};
    for (const bool fence : {false, true}) {
        if (fence && !fence_here()) continue;
        const Said handles = attempt(fence, {"handles"}, h);
        REQUIRE(handles.started);
#if defined(TP_SANITIZED)
        // A checker build: the checker opens a handle of its own inside the probe.
        CHECK(has(handles, "handles 0 1 2 3 4 5"));
#else
        CHECK_SAID(handles, "handles 0 1 2 3 4 5\n");              // 5 is this probe's way to report; a bot has none
#endif
        const Said told = attempt(fence, {"told"}, h);
        // The attempt's name and nothing of our environment. bubblewrap adds
        // where the bot is, which is "/": nothing else exists in there.
        CHECK_SAID(told, fence ? "told 1 words; PWD=/\n" : "told 1 words;\n");
    }
    // Inside, there is nothing to look at either: no file but itself, and no
    // other program (it is one of the first two in its own numbering).
    if (fence_here()) CHECK_SAID(attempt(true, {"sees"}, h), "sees; few programs\n");
#if defined(__linux__)
    const Said outside = attempt(false, {"sees"}, h);
    CHECK(has(outside, "/proc") && has(outside, "/home") && has(outside, "many programs"));
#endif
}

TEST_CASE("fence: a bot does not outlive the program that started it") {
    ShmRegion feed = ShmRegion::create(1 << 16, false), own = ShmRegion::create(1 << 16, true);
    REQUIRE(feed.valid() && own.valid());
    for (const bool fence : {false, true}) {
#if !defined(__linux__)
        if (!fence) continue;                        // only Linux ties a program's life to its parent's
#endif
        if (fence && !fence_here()) continue;
        int report[2];
        REQUIRE(::pipe(report) == 0);
        // A stand-in for the match program: it starts a bot that would stay for
        // 20 seconds, waits until the bot says it is there, and dies.
        const pid_t stand_in = ::fork();
        REQUIRE(stand_in >= 0);
        if (stand_in == 0) {
            L2aLaunch how;
            how.program = kBuild + "/l2a_fence_probe";
            how.args = {"linger"};
            how.handles = {feed.handle(), own.handle()};
            how.extra = report[1];
            how.fence = fence;
            const pid_t bot = l2a_launch(how);
            ::close(report[1]);
            char here[5];
            ssize_t got = 0;
            for (ssize_t n; got < 5 && (n = ::read(report[0], here + got, static_cast<std::size_t>(5 - got))) > 0;) got += n;
            ::_exit(bot > 0 && got == 5 ? 0 : 1);
        }
        ::close(report[1]);
        int st = 0;
        ::waitpid(stand_in, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);                           // the bot did start
        // The pipe ends when nobody holds its other end: when the bot is gone.
        HwClock clk;
        const std::int64_t t0 = clk.now_ns();
        char buf[64];
        while (::read(report[0], buf, sizeof buf) > 0) {}
        ::close(report[0]);
        CHECK(clk.now_ns() - t0 < 5'000'000'000LL);                             // and went with its parent, not 20 s later
    }
}

TEST_CASE("fence: what a hostile bot tries from inside is refused, or ends it") {
    ShmRegion feed = ShmRegion::create(1 << 16, false), own = ShmRegion::create(1 << 16, true);
    ShmRegion rival = ShmRegion::create(1 << 16, true);
    REQUIRE(feed.valid() && own.valid() && rival.valid());
    const L2aHandles h{feed.handle(), own.handle()};
    const std::string me = std::to_string(::getpid()), rival_fd = std::to_string(rival.handle());
    static int secret = 42;
    const std::string where = std::to_string(reinterpret_cast<std::uintptr_t>(&secret));

    struct Try {
        const char* what;
        std::vector<std::string> args;
        bool open_without_fence;     // on Linux, with nothing in the way, this works
    };
    const std::vector<Try> tries = {
        {"any file",                         {"files"},                 true},
        {"a rival's region, through /proc",  {"steal", me, rival_fd},   true},
        {"a signal to the match program",    {"signal", me},            true},
        {"the network",                      {"network"},               true},
        {"a second program",                 {"process"},               true},
        {"a second thread",                  {"thread"},                true},
        {"leaving its core",                 {"core"},                  true},
        {"half a gigabyte of memory",        {"memory"},                true},
        {"becoming another program",         {"program"},               true},
        {"emptying its region's pages (fallocate)", {"punch"},          true},
        {"emptying its region's pages (advice)",    {"drop"},           true},
        {"writing the feed",                 {"feed"},                  false},   // the seal stops it anywhere (step 1)
        {"shrinking its own region",         {"resize"},                false},   // the seal again
        {"reading the match program's memory", {"memory-of", me, where}, false},  // a system setting stops it here
        {"attaching to the match program",   {"trace", me},             false},   // the same setting
    };
    for (const Try& t : tries) {
#if defined(__linux__)
        const Said bare = attempt(false, t.args, h, 0);
        const bool worked = has(bare, "worked") || (t.args[0] == "program" && bare.clean && !has(bare, "refused"));
        if (t.open_without_fence && !worked) {
            ++tptest::failures();
            std::printf("    FAIL without the fence, '%s' did not work (it said: %s): this test would not notice a missing fence\n",
                        t.what, bare.text.c_str());
        }
        if (!t.open_without_fence && worked)
            std::printf("    [note] without the fence, '%s' works on this machine\n", t.what);
#endif
        if (!fence_here()) continue;
        const Said in = attempt(true, t.args, h, 0, std::size_t{64} << 20);
        REQUIRE(in.started);
        const bool stopped = !has(in, "worked") && (has(in, "refused") || !in.clean);
        if (!stopped) {
            ++tptest::failures();
            std::printf("    FAIL inside the fence, '%s' was not stopped (it said: %s)\n", t.what, in.text.c_str());
        }
    }
    if (fence_here()) {
        const Said cores = attempt(true, {"cores"}, h, 0);
        CHECK_SAID(cores, "cores 1\n");                            // pinned, and it stays so
    }
#if defined(__linux__)
    // The way to a rival's region through /proc is also closed from our side:
    // once the match program hides itself, even an unfenced program is refused.
    l2a_hide_this_program();
    const Said hidden = attempt(false, {"steal", me, rival_fd}, h);
    ::prctl(PR_SET_DUMPABLE, 1);                                     // the tests after this one may be debugged again
    CHECK(has(hidden, "refused"));
#endif
}

TEST_CASE("l2a: a bot says hello when it joins, and the match can wait for that") {
    MatchConfig cfg = default_config(3);
    L2aConfig l2;
    l2.tick_interval_ns = 200'000;
    l2.num_ticks = 20;
    l2.drain_ns = 1'000'000;
    const std::vector<std::string> names = {"early", "late"};
    L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    CHECK(eng.wait_joined(1'000'000) == 0);                          // nobody yet: it gives up after the timeout
    auto early = L2aClient::connect(eng.handles(0));
    REQUIRE(early.valid());
    CHECK(eng.wait_joined(1'000'000) == 1);
    CHECK(eng.joined(0));
    CHECK(!eng.joined(1));

    // The other seat sends an order before it has said hello. That is not
    // joining, and it is not an order either: it is dropped.
    ShmRegion region = ShmRegion::map(eng.handles(1).own, /*writable=*/true);
    REQUIRE(region.valid());
    auto ring = SpscRing<OrderWire>::attach(region.data(), region.size());
    REQUIRE(ring.valid());
    CHECK(ring.try_push(OrderWire::limit(Side::Buy, 10'000, 1, 7)));
    CHECK(eng.wait_joined(1'000'000) == 1);
    CHECK(ring.try_push(OrderWire::hello()));
    CHECK(eng.wait_joined(5'000'000'000LL) == 2);                    // everyone is here: it returns at once
    CHECK(eng.joined(1));

    // A hello is not answered and is no part of the match.
    auto again = L2aClient::connect(eng.handles(0));                 // says hello a second time, to the running match
    MatchLog log;
    L2aTape tape;
    eng.run(&log, &tape);
    AckWire ak;
    CHECK(!early.poll_ack(ak));
    CHECK(!again.poll_ack(ak));
    for (const L2aTapeEvent& e : tape.events) CHECK(e.is_tick);
}

TEST_CASE("fence: bots started as programs play a match against the house bots") {
    MatchConfig cfg = default_config(42);
    std::vector<std::string> names = seat_house_bots(cfg);
    const int house = static_cast<int>(names.size());
    names.push_back("example-1");
    names.push_back("example-2");
    const int n = static_cast<int>(names.size());
    L2aConfig l2;
    l2.tick_interval_ns = 1'000'000;
    l2.num_ticks = 600;
    l2.drain_ns = 10'000'000;
    l2.max_msgs_per_sec = 5'000;
    l2.md_capacity = std::max(l2.md_capacity, l2.md_needed(n, cfg.data_level));
    L2aEngine eng(cfg, l2, names);
    REQUIRE(eng.valid());

    // Programs first, threads after: a fork copies only the thread that calls it.
    const bool fence = fence_here();
    std::vector<pid_t> programs;
    for (int s = house; s < n; ++s) {
        L2aLaunch how;
        how.program = kBuild + "/l2a_example_bot";
        how.handles = eng.handles(s);
        how.fence = fence;
        how.memory_bytes = fence ? std::size_t{64} << 20 : 0;
        programs.push_back(l2a_launch(how));
        REQUIRE(programs.back() > 0);
    }
    std::vector<std::thread> bots;
    std::vector<L2HouseStats> stats(static_cast<std::size_t>(house));
    for (int s = 0; s < house; ++s)
        bots.emplace_back([&, s] {
            run_house_seat<L2aBot>(cfg, s, l2.tick_interval_ns, [&](L2aBot& b) { return b.connect(eng.handles(s), s); },
                                   30'000'000'000LL, &stats[static_cast<std::size_t>(s)]);
        });
    CHECK(eng.wait_joined(20'000'000'000LL) == n);                   // the programs take a moment to start
    MatchLog live_log;
    L2aTape tape;
    eng.run(&live_log, &tape);
    for (auto& t : bots) t.join();

    // The match is over and says so on the feed: a bot leaves by itself.
    int left_cleanly = 0;
    for (const pid_t k : programs) {
        int st = 0;
        pid_t done = 0;
        for (int waited_ms = 0; waited_ms < 10'000 && (done = ::waitpid(k, &st, WNOHANG)) == 0; waited_ms += 10) ::usleep(10'000);
        if (done == 0) { ::kill(k, SIGKILL); ::waitpid(k, &st, 0); }     // ours: started above
        left_cleanly += done == k && WIFEXITED(st) && WEXITSTATUS(st) == 0;
    }
    CHECK(left_cleanly == static_cast<int>(programs.size()));

    std::vector<std::int64_t> sent(static_cast<std::size_t>(n), 0);
    for (const L2aTapeEvent& e : tape.events)
        if (!e.is_tick) ++sent[static_cast<std::size_t>(e.msg.agent)];
    for (int s = house; s < n; ++s) {
        CHECK(eng.ring_faults(s) == 0);
        if (l2_house_kept_up(stats)) CHECK(sent[static_cast<std::size_t>(s)] > 0);     // it joined and quoted
        else std::printf("    [too busy] the example bots' orders are not judged\n");
    }
    CHECK(eng.md_dropped() == 0);
    MatchLog replay_log;
    l2a_replay(cfg, names, tape, &replay_log);
    CHECK(replay_log.hash() == live_log.hash());
}
