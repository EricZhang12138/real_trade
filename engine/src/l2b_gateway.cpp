#include "tp/l2b_gateway.hpp"
#include "tp/clock.hpp"

#include <chrono>
#include <poll.h>

namespace tp {

L2bGateway::L2bGateway(const L2aConfig& l2, L2bConfig cfg, int participants)
    : l2_(l2), cfg_(std::move(cfg)), n_(participants), slots_(static_cast<std::size_t>(participants)) {
    if (static_cast<int>(cfg_.tokens.size()) != n_) return;
    if (cfg_.bridge.empty())
        for (int i = 0; i < n_; ++i) cfg_.bridge.push_back(i);
    for (const int i : cfg_.bridge) {
        if (i < 0 || i >= n_) return;
        Slot& s = slots_[static_cast<std::size_t>(i)];
        s.bridged = true;
        s.shm = L2aClient::connect(l2_, i);
        if (!s.shm.valid()) return;
    }
    valid_ = true;
}

L2bGateway::~L2bGateway() { stop(); }

bool L2bGateway::start() {
    if (!valid_) return false;
    lo_ = net::listen_on(cfg_.order_port);
    lm_ = net::listen_on(cfg_.md_port);
    if (lo_ < 0 || lm_ < 0) return false;
    accept_thread_ = std::thread([this] { acceptor(); });
    return true;
}

bool L2bGateway::wait_ready(int timeout_ms) {
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        bool all = true;
        for (auto& s : slots_)
            if (s.bridged && (!s.has_order.load() || !s.has_md.load())) { all = false; break; }
        if (all) return true;
        if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(timeout_ms))
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void L2bGateway::acceptor() {
    while (!stop_.load()) {
        pollfd pfds[2] = {{lo_, POLLIN, 0}, {lm_, POLLIN, 0}};
        if (::poll(pfds, 2, 100) <= 0) continue;
        for (int k = 0; k < 2; ++k) {
            if (!(pfds[k].revents & POLLIN)) continue;
            const int fd = ::accept(k == 0 ? lo_ : lm_, nullptr, nullptr);
            if (fd >= 0) handle_hello(fd);
        }
    }
}

// Session start [D-E3]: read the hello (short timeout — a silent connection
// must not wedge the acceptor), validate, echo kind-2 on success, spawn the
// bridge thread(s). Anything invalid is simply closed.
void L2bGateway::handle_hello(int fd) {
    net::nodelay(fd);
    net::recv_timeout(fd, 3000);
    HelloWire h{};
    const bool ok_read = net::read_full(fd, &h, 64);
    const int p = h.participant;
    if (!ok_read || h.magic != HelloWire::kMagic || (h.kind != 0 && h.kind != 1) ||
        p < 0 || p >= n_ || !slots_[static_cast<std::size_t>(p)].bridged ||
        h.token != cfg_.tokens[static_cast<std::size_t>(p)]) {
        ::close(fd);
        return;
    }
    Slot& s = slots_[static_cast<std::size_t>(p)];
    bool expected = false;
    if (h.kind == 0) {
        if (!s.has_order.compare_exchange_strong(expected, true)) { ::close(fd); return; }
        HelloWire ack; ack.kind = 2; ack.participant = p;
        net::write_full(fd, &ack, 64);
        net::recv_timeout(fd, 0);
        s.ofd.store(fd);
        s.rx = std::thread([this, p] { rx_loop(p); });
        s.tx = std::thread([this, p] { tx_loop(p); });
    } else {
        if (!s.has_md.compare_exchange_strong(expected, true)) { ::close(fd); return; }
        HelloWire ack; ack.kind = 2; ack.participant = p;
        net::write_full(fd, &ack, 64);
        net::recv_timeout(fd, 0);
        s.mfd.store(fd);
        s.md = std::thread([this, p] { md_loop(p); });
    }
}

// Order session, inbound: socket -> this participant's order ring. Blocking
// reads; stop() shuts the socket down to unblock. The per-second rate limit
// drops here — over-limit messages never reach the ring, the core or the tape;
// the sender gets a gateway-injected reject (reason 3) on the ack path.
void L2bGateway::rx_loop(int i) {
    Slot& s = slots_[static_cast<std::size_t>(i)];
    const int fd = s.ofd.load();
    HwClock clk;
    std::int64_t window = clk.now_ns() / 1'000'000'000;
    int in_window = 0;
    OrderWire w;
    while (!stop_.load() && net::read_full(fd, &w, 64)) {
        const std::int64_t now_s = clk.now_ns() / 1'000'000'000;
        if (now_s != window) { window = now_s; in_window = 0; }
        if (++in_window > cfg_.max_msgs_per_sec) {
            s.dropped.fetch_add(1);
            AckWire k;
            k.kind = 1; k.reason = 3; k.tag = w.tag; k.px = w.px; k.qty = w.qty;
            std::lock_guard<std::mutex> g(s.gw_mu);
            s.gw_acks.push_back(k);
            continue;
        }
        while (!s.shm.send(w)) {              // ring full: engine is mid-match busy
            if (stop_.load()) return;
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    }
}

// Order session, outbound: ack ring (+ gateway rejects) -> socket.
void L2bGateway::tx_loop(int i) {
    Slot& s = slots_[static_cast<std::size_t>(i)];
    const int fd = s.ofd.load();
    AckWire a;
    while (!stop_.load()) {
        bool moved = false;
        while (s.shm.poll_ack(a)) {
            if (!net::write_full(fd, &a, 64)) return;
            moved = true;
        }
        {
            std::lock_guard<std::mutex> g(s.gw_mu);
            for (const AckWire& k : s.gw_acks)
                if (!net::write_full(fd, &k, 64)) return;
            moved = moved || !s.gw_acks.empty();
            s.gw_acks.clear();
        }
        if (!moved) std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    while (s.shm.poll_ack(a) && net::write_full(fd, &a, 64)) {}   // final drain
}

// MD session: BroadcastLog -> socket, ending with the End record. Not latency-
// equalized — the wire between here and the client is the participant's edge.
void L2bGateway::md_loop(int i) {
    Slot& s = slots_[static_cast<std::size_t>(i)];
    const int fd = s.mfd.load();
    MdWire m;
    while (!stop_.load()) {
        if (!s.shm.poll_md(m)) {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            continue;
        }
        if (!net::write_full(fd, &m, 64)) return;
        if (m.kind == 2) return;              // End delivered; session complete
    }
}

void L2bGateway::stop() {
    if (stop_.exchange(true)) return;
    // Join the acceptor BEFORE touching the listen fds: it re-reads lo_/lm_
    // (plain ints) every poll loop, so closing/overwriting them first is a
    // data race and a potential accept() on a recycled fd (TSan-caught). The
    // poll has a 100 ms timeout, so the stop_ flag alone unblocks it.
    if (accept_thread_.joinable()) accept_thread_.join();
    if (lo_ >= 0) { ::close(lo_); lo_ = -1; }
    if (lm_ >= 0) { ::close(lm_); lm_ = -1; }
    for (auto& s : slots_) {
        const int ofd = s.ofd.exchange(-1), mfd = s.mfd.exchange(-1);
        if (ofd >= 0) ::shutdown(ofd, SHUT_RDWR);
        if (mfd >= 0) ::shutdown(mfd, SHUT_RDWR);
        if (s.rx.joinable()) s.rx.join();
        if (s.tx.joinable()) s.tx.join();
        if (s.md.joinable()) s.md.join();
        if (ofd >= 0) ::close(ofd);
        if (mfd >= 0) ::close(mfd);
    }
}

std::uint64_t L2bGateway::rate_dropped(int participant) const {
    return slots_[static_cast<std::size_t>(participant)].dropped.load();
}

} // namespace tp
