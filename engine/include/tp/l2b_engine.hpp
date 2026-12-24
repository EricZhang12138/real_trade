#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "tp/heap_ring.hpp"
#include "tp/l2_match.hpp"
#include "tp/l2b_client.hpp"

namespace tp {

// Knobs for a network match. Market model, risk limits and fees still come from
// MatchConfig.
struct L2bConfig {
    std::int64_t tick_interval_ns = 1'000'000;
    std::int64_t num_ticks = 1'000;
    std::int64_t drain_ns = 5'000'000;        // grace after the last tick for in-flight orders

    // Below the range systems hand out to ordinary outgoing connections (Linux:
    // 32768 and up). Inside it, a port is sometimes already taken.
    std::uint16_t order_port = 27601;
    std::uint16_t md_port = 27602;
    std::vector<std::uint64_t> tokens;        // tokens[i] authenticates participant i on both sessions
    int           max_msgs_per_sec = 100'000; // per participant; the excess is refused (reason 3)
    std::size_t   max_backlog = 1u << 20;     // bytes a participant may fall behind before being cut off
    std::int64_t  settle_ns = 2'000;          // extra wait for messages the kernel has timed but not delivered

    std::size_t   queue_cap = 1u << 16;       // slots in the one inbound and the one outbound buffer
    int           receive_core = -1;          // CPU cores for our two network threads (-1 = not pinned)
    int           send_core = -1;
};

// Tier L2b: players connect over the network (docs/l2b-gateway-design.md).
//
//   players -> RECEIVER -> one ring buffer -> matcher -> one ring buffer -> SENDER -> players
//
// Three threads however many players there are. The receiver reads every order
// session, puts the messages in the order they arrived at this machine (the
// kernel's receive time on Linux, read time elsewhere) and stamps the ticks in
// between. The matcher is the thread that calls run(). The sender is the only
// one writing to players and never waits for any of them: whoever falls
// max_backlog behind is cut off. Who hears market data first is shuffled anew
// every time.
//
// Nothing here is shared memory, and every participant connects the same way,
// our own bots included.
class L2bEngine : private L2Sink {
public:
    L2bEngine(MatchConfig cfg, L2bConfig l2, std::vector<std::string> names);
    ~L2bEngine();
    L2bEngine(const L2bEngine&) = delete;
    L2bEngine& operator=(const L2bEngine&) = delete;

    bool valid() const { return valid_; }  // config makes sense
    bool start();                          // listen and let players in
    bool wait_ready(int timeout_ms);       // everyone has both sessions up

    // Play the match on the calling thread. Returns once every connected player
    // has been sent End (or has been given two seconds to take it). Players can
    // only join before this.
    MatchResult run(MatchLog* log = nullptr, L2aTape* tape = nullptr);
    void stop();                           // close everything; also done by the destructor

    std::uint64_t rate_dropped(int p) const { return seats_[static_cast<std::size_t>(p)].refused; }
    bool          cut_off(int p) const { return seats_[static_cast<std::size_t>(p)].cut_off; }
    // Messages that turned up after a newer one had already been passed on.
    std::uint64_t late() const { return late_; }
    const MatchCore& core() const { return match_.core(); }

private:
    struct Seat {
        int           ofd = -1, mfd = -1;  // under seats_mu_ until run() starts, fixed afterwards
        std::uint64_t refused = 0;         // receiver's; read after run()
        bool          cut_off = false;     // sender's; read after run()
    };
    struct alignas(64) Outgoing {
        std::int32_t to = -1;              // participant, or -1 = market data for everyone
        bool         end = false;
        char         rec[64] = {};
    };

    void ack(AgentId to, const AckWire& k) override;
    void md(const MdWire& m) override;
    void push_out(const Outgoing& o);

    void acceptor();
    void handle_hello(int fd);
    void receive(SpscRing<Arrival> out);
    void send(SpscRing<Outgoing> in);

    L2bConfig         l2_;
    int               n_ = 0;
    L2Match           match_;
    bool              valid_ = false;
    int               lo_ = -1, lm_ = -1;  // listening sockets
    std::atomic<bool> stop_{false};
    std::thread       accept_thread_;
    std::mutex        seats_mu_;
    bool              started_ = false;    // under seats_mu_: no one joins once the match runs
    std::vector<Seat> seats_;
    SpscRing<Outgoing> out_;               // matcher's end of the outbound buffer
    std::uint64_t     late_ = 0;
};

} // namespace tp
