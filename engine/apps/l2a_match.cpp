// One match of the L2a league (docs/l2a-fence-design.md, docs/l2a-league-design.md).
//
// The house bots are threads of this program and are given the seed. Each
// player's bot is a program of its own, started inside the fence with two
// handles and told nothing else. The seed is drawn here, after this program
// has made itself unreadable to others, and leaves it only in the result.
//
//   l2a_match --bot NAME=FILE [--bot NAME=FILE ...]
//             [--ticks N] [--interval-ns N] [--data-level 1|2|3] [--max-msgs-per-sec N]
//             [--watch-core C] [--match-core C] [--bot-cores A,B,...]   one per bot, in order
//             [--bot-memory-mb N] [--join-ms N] [--log FILE] [--no-fence]
//
// Prints one line of JSON when the match is over, and exits 0 if the match
// can be trusted (it ran, the feed was whole, the recording replays).
// --no-fence is for our own bots on a machine that has no fence (the Mac).

#include "tp/l2_house.hpp"
#include "tp/l2a_launch.hpp"
#include "tp/log.hpp"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace {

const char* kEngineVersion = "tp-engine-0.1.0";

std::int64_t arg_i64(int argc, char** argv, const char* name, std::int64_t dflt) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return std::atoll(argv[i + 1]);
    return dflt;
}
const char* arg_str(int argc, char** argv, const char* name, const char* dflt) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return dflt;
}
bool flag(int argc, char** argv, const char* name) {
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return true;
    return false;
}

// A name as it may appear inside the JSON line: letters, digits and a few signs.
std::string plain(const std::string& s) {
    std::string out;
    for (const char c : s)
        out += (std::isalnum(static_cast<unsigned char>(c)) || std::strchr(" ._-#()", c)) && c != '\0' ? c : '_';
    return out;
}

struct Player {
    std::string name, file;
    pid_t pid = -1;
    std::string left = "never started";   // how its program ended
};

int fail(const char* why) {
    std::printf("{\"ok\":false,\"error\":\"%s\"}\n", why);
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    tp::l2a_hide_this_program();                         // before there is a seed to hide

    std::vector<Player> players;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--bot") == 0) {
            const std::string spec = argv[i + 1];
            const auto eq = spec.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 == spec.size()) return fail("--bot wants NAME=FILE");
            players.push_back({plain(spec.substr(0, eq)), spec.substr(eq + 1)});
        }
    if (players.empty()) return fail("no --bot given");
    std::vector<int> bot_cores;
    if (const char* cs = arg_str(argc, argv, "--bot-cores", nullptr))
        for (const char* p = cs; *p;) {
            bot_cores.push_back(std::atoi(p));
            p = std::strchr(p, ',');
            if (!p) break;
            ++p;
        }
    const bool fence = !flag(argc, argv, "--no-fence");
    if (fence && !tp::l2a_fence_available()) return fail("this machine cannot build the fence (and --no-fence was not given)");

    const std::int64_t ticks = std::max<std::int64_t>(1, arg_i64(argc, argv, "--ticks", 20'000));
    const std::int64_t interval = std::max<std::int64_t>(1'000, arg_i64(argc, argv, "--interval-ns", 1'000'000));
    const std::uint64_t seed = tp::fresh_seed();
    tp::MatchConfig cfg = tp::default_config(seed);
    cfg.data_level = static_cast<int>(tp::clamp_i(arg_i64(argc, argv, "--data-level", cfg.data_level), 1, 3));
    std::vector<std::string> names = tp::seat_house_bots(cfg);
    const int house = static_cast<int>(names.size());
    for (const Player& p : players) names.push_back(p.name);
    const int n = static_cast<int>(names.size());

    tp::L2aConfig l2;
    l2.tick_interval_ns = interval;
    l2.num_ticks = ticks;
    l2.drain_ns = 10'000'000;
    l2.watch_core = static_cast<int>(arg_i64(argc, argv, "--watch-core", -1));
    // A league match always has a cap: without one a single seat can fill the
    // feed for everyone and put the whole match behind (measured by the review
    // of step 1: 70 ms behind). With one, the feed is made as big as it can
    // get. The cap is the same for every seat, house bots included, so it has
    // to leave them room: at 1 ms ticks the house market maker sends about
    // 5,000 messages in its busiest second. What a seat sends faster than the
    // cap waits in its own ring; "waiting" in the result says, seat by seat,
    // how much was still there at the end.
    l2.max_msgs_per_sec = static_cast<int>(tp::clamp_i(arg_i64(argc, argv, "--max-msgs-per-sec", 10'000), 1, 1'000'000));
    l2.md_capacity = std::max(l2.md_capacity, l2.md_needed(n, cfg.data_level));
    tp::L2aEngine eng(cfg, l2, names);
    if (!eng.valid()) return fail("the engine could not set up its shared memory");

    // The players' programs first, our own threads after: a fork copies only
    // the thread that calls it.
    const auto memory = static_cast<std::size_t>(tp::clamp_i(arg_i64(argc, argv, "--bot-memory-mb", 256), 16, 16'384)) << 20;
    for (std::size_t i = 0; i < players.size(); ++i) {
        tp::L2aLaunch how;
        how.program = players[i].file;
        how.handles = eng.handles(house + static_cast<int>(i));
        how.core = i < bot_cores.size() ? bot_cores[i] : -1;
        how.memory_bytes = fence ? memory : 0;
        how.fence = fence;
        players[i].pid = tp::l2a_launch(how);
    }
    std::vector<std::thread> bots;
    std::vector<tp::L2HouseStats> stats(static_cast<std::size_t>(house));
    for (int s = 0; s < house; ++s)
        bots.emplace_back([&, s] {
            tp::run_house_seat<tp::L2aBot>(cfg, s, interval, [&](tp::L2aBot& b) { return b.connect(eng.handles(s), s); },
                                           60'000'000'000LL, &stats[static_cast<std::size_t>(s)]);
        });
    // A bot that does not turn up has an empty seat; the match is played anyway.
    eng.wait_joined(arg_i64(argc, argv, "--join-ms", 10'000) * 1'000'000);

    const int match_core = static_cast<int>(arg_i64(argc, argv, "--match-core", -1));
    if (match_core >= 0) tp::pin_this_thread(match_core);
    tp::MatchLog live_log(/*keep_records=*/true);
    tp::L2aTape tape;
    const tp::MatchResult res = eng.run(&live_log, &tape);
    for (auto& t : bots) t.join();

    // The feed has said the match is over: a bot leaves by itself. One that
    // does not is ended.
    for (Player& p : players) {
        if (p.pid <= 0) continue;
        int st = 0;
        pid_t done = 0;
        for (int waited_ms = 0; waited_ms < 5'000 && (done = ::waitpid(p.pid, &st, WNOHANG)) == 0; waited_ms += 10)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (done == 0) {
            ::kill(p.pid, SIGKILL);                      // ours: started above
            ::waitpid(p.pid, &st, 0);
            p.left = "had to be stopped";
        } else if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            p.left = "ok";
        } else if (WIFEXITED(st) && fence && WEXITSTATUS(st) == 128 + SIGSYS) {
            // bubblewrap passes on how the bot ended. This is the fence ending it
            // for a system call that is not on its list.
            p.left = "was stopped by the fence";
        } else if (WIFEXITED(st)) {
            p.left = "ended with code " + std::to_string(WEXITSTATUS(st));
        } else {
            p.left = "was ended by signal " + std::to_string(WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        }
    }

    tp::MatchLog replay_log;
    tp::l2a_replay(cfg, names, tape, &replay_log);
    const bool replays = replay_log.hash() == live_log.hash();
    const bool feed_whole = eng.md_dropped() == 0;
    if (const char* path = arg_str(argc, argv, "--log", nullptr)) {
        std::ofstream f(path);
        f << live_log.to_jsonl(cfg, kEngineVersion, res);
        if (!f) return fail("could not write the log");
    }

    std::int64_t orders = 0;
    std::vector<std::int64_t> sent(static_cast<std::size_t>(n), 0);
    for (const tp::L2aTapeEvent& e : tape.events)
        if (!e.is_tick) { ++orders; ++sent[static_cast<std::size_t>(e.msg.agent)]; }
    std::printf("{\"ok\":%s,\"seed\":%" PRIu64 ",\"ticks\":%" PRId64 ",\"interval_ns\":%" PRId64
                ",\"data_level\":%d,\"max_msgs_per_sec\":%d,\"fenced\":%s,\"final_fair\":%" PRId64
                ",\"log_hash\":\"%" PRIu64 "\",\"volume\":%" PRId64 ",\"orders\":%" PRId64
                ",\"replays\":%s,\"feed_dropped\":%" PRIu64 ",\"stream_stalls\":%" PRIu64
                ",\"house_kept_up\":%s,\"house_bots\":%d,\"outcomes\":[",
                replays && feed_whole ? "true" : "false", seed, ticks, interval, cfg.data_level,
                l2.max_msgs_per_sec, fence ? "true" : "false", res.final_fair, live_log.hash(),
                res.total_volume, orders, replays ? "true" : "false", eng.md_dropped(), eng.stream_stalls(),
                tp::l2_house_kept_up(stats) ? "true" : "false", house);
    for (std::size_t i = 0; i < res.outcomes.size(); ++i) {
        const tp::AgentOutcome& o = res.outcomes[i];
        std::printf("%s{\"seat\":%d,\"name\":\"%s\",\"rank\":%d,\"position\":%" PRId64 ",\"cash\":%" PRId64
                    ",\"pnl\":%" PRId64 ",\"maker_volume\":%" PRId64 ",\"spread_earned\":%" PRId64
                    ",\"messages\":%" PRId64 ",\"waiting\":%" PRIu64,
                    i ? "," : "", o.id, plain(o.name).c_str(), o.rank, o.position, o.cash, o.pnl,
                    o.maker_volume, o.spread_earned, sent[static_cast<std::size_t>(o.id)], eng.left_waiting(o.id));
        if (o.id >= house) {
            const Player& p = players[static_cast<std::size_t>(o.id - house)];
            std::printf(",\"joined\":%s,\"left\":\"%s\",\"ring_faults\":%" PRIu64,
                        eng.joined(o.id) ? "true" : "false", p.left.c_str(), eng.ring_faults(o.id));
        }
        std::printf("}");
    }
    std::printf("]}\n");
    return replays && feed_whole ? 0 : 1;
}
