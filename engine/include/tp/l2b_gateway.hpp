#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "tp/l2a_engine.hpp"
#include "tp/l2b_client.hpp"

namespace tp {

// Gateway knobs (Phase E, docs/l2b-gateway-design.md). tokens[i] authenticates
// participant i on both of its sessions.
struct L2bConfig {
    std::uint16_t order_port = 47601;
    std::uint16_t md_port = 47602;
    int max_msgs_per_sec = 100'000;   // per-client order-session rate limit
    std::vector<std::uint64_t> tokens;
    // Participant ids the gateway serves (empty = all). Local bots attach to
    // their rings directly over shm and must NOT also be bridged — two
    // consumers on one ack ring would race.
    std::vector<int> bridge;
};

// The L2b doorway [D-E1]: per remote participant, one L2aClient (the same shm
// handles a local bot would hold) bridged to two TCP sessions by three
// threads — socket -> order ring (rx), ack ring -> socket (tx), BroadcastLog
// -> socket (md). The L2aEngine behind it is untouched: same sweep, same
// cntvct stamp, same tape, same replay. The network edge lands in the ring
// earlier or later; that is the whole game here.
class L2bGateway {
public:
    // Construct AFTER the L2aEngine (it owns and creates the shm regions).
    L2bGateway(const L2aConfig& l2, L2bConfig cfg, int participants);
    ~L2bGateway();

    bool valid() const { return valid_; }
    bool start();                          // bind, listen, start accepting
    bool wait_ready(int timeout_ms);       // both sessions up for every participant
    void stop();                           // shut sockets, join every thread

    std::uint64_t rate_dropped(int participant) const;

private:
    struct Slot {
        L2aClient shm;                      // this participant's rings/feed
        std::atomic<int> ofd{-1}, mfd{-1};
        std::atomic<bool> has_order{false}, has_md{false};
        std::atomic<std::uint64_t> dropped{0};
        std::mutex gw_mu;                   // gateway-injected acks (rate-limit rejects)
        std::vector<AckWire> gw_acks;
        std::thread rx, tx, md;
        bool bridged = false;
    };

    void acceptor();
    void handle_hello(int fd);
    void rx_loop(int i);
    void tx_loop(int i);
    void md_loop(int i);

    L2aConfig l2_;
    L2bConfig cfg_;
    int n_ = 0;
    int lo_ = -1, lm_ = -1;                 // listen fds
    std::atomic<bool> stop_{false};
    std::thread accept_thread_;
    std::vector<Slot> slots_;
    bool valid_ = false;
};

} // namespace tp
