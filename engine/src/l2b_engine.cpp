#include "tp/l2b_engine.hpp"
#include "tp/arrival_sorter.hpp"
#include "tp/clock.hpp"
#include "tp/pin.hpp"
#include "tp/rng.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <sys/uio.h>
#include <time.h>
#include <utility>

#if defined(__linux__)
#include <linux/net_tstamp.h>
#endif

namespace tp {

namespace {

// The clock the kernel stamps incoming packets with. Elsewhere we cannot ask
// when a TCP message arrived, so "arrived" means "when we read it".
std::int64_t arrival_now(const HwClock& hw) {
#if defined(__linux__)
    (void)hw;
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return static_cast<std::int64_t>(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
#else
    return hw.now_ns();
#endif
}

void ask_for_arrival_times(int fd) {
#if defined(__linux__)
    const int flags = SOF_TIMESTAMPING_RX_SOFTWARE | SOF_TIMESTAMPING_SOFTWARE;
    ::setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof(flags));
#else
    (void)fd;
#endif
}

// Reads one player's order session, one 64-byte record at a time.
struct OrderReader {
    enum class Got { Record, Nothing, Closed };
    int          fd = -1;
    int          have = 0;
    std::int64_t arrived = 0;   // of the last bytes read; 0 = the kernel didn't say
    char         buf[64];

    Got next(OrderWire& w) {
        iovec io{buf + have, sizeof(buf) - static_cast<std::size_t>(have)};
        alignas(cmsghdr) char ctl[256];
        msghdr m{};
        m.msg_iov = &io;
        m.msg_iovlen = 1;
        m.msg_control = ctl;
        m.msg_controllen = sizeof(ctl);
        const ssize_t k = ::recvmsg(fd, &m, 0);
        if (k == 0) return Got::Closed;
        if (k < 0) return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? Got::Nothing : Got::Closed;
        arrived = 0;
#if defined(__linux__)
        for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_TIMESTAMPING) continue;
            timespec t;
            std::memcpy(&t, CMSG_DATA(c), sizeof(t));   // the first of three is the software stamp
            arrived = static_cast<std::int64_t>(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
        }
#endif
        have += static_cast<int>(k);
        if (have < 64) return Got::Nothing;
        std::memcpy(&w, buf, 64);
        have = 0;
        return Got::Record;
    }
};

// Bytes on their way to one socket. Never blocks: what the kernel won't take
// now stays here.
struct Outbox {
    int               fd = -1;
    std::vector<char> buf;
    std::size_t       off = 0;

    std::size_t waiting() const { return buf.size() - off; }
    void add(const char* rec) { if (fd >= 0) buf.insert(buf.end(), rec, rec + 64); }
    void drop() { fd = -1; buf.clear(); off = 0; }
    void flush() {
#if defined(MSG_NOSIGNAL)
        constexpr int kFlags = MSG_NOSIGNAL;
#else
        constexpr int kFlags = 0;                       // macOS: SO_NOSIGPIPE is set on the socket
#endif
        while (fd >= 0 && waiting() > 0) {
            const ssize_t k = ::send(fd, buf.data() + off, waiting(), kFlags);
            if (k > 0) { off += static_cast<std::size_t>(k); continue; }
            if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
            drop();                                     // the player is gone
        }
        if (waiting() == 0) { buf.clear(); off = 0; }
        else if (off > (1u << 16)) { buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(off)); off = 0; }
    }
};

} // namespace

L2bEngine::L2bEngine(MatchConfig cfg, L2bConfig l2, std::vector<std::string> names)
    : l2_(std::move(l2)), n_(static_cast<int>(names.size())),
      match_(std::move(cfg), std::move(names), *this), seats_(static_cast<std::size_t>(n_)) {
    valid_ = static_cast<int>(l2_.tokens.size()) == n_ && HeapRing<Arrival>::valid_capacity(l2_.queue_cap);
}

L2bEngine::~L2bEngine() { stop(); }

// ---- joining -------------------------------------------------------------

bool L2bEngine::start() {
    if (!valid_) return false;
    lo_ = net::listen_on(l2_.order_port);
    lm_ = net::listen_on(l2_.md_port);
    if (lo_ < 0 || lm_ < 0) return false;
    accept_thread_ = std::thread([this] { acceptor(); });
    return true;
}

bool L2bEngine::wait_ready(int timeout_ms) {
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        {
            const std::lock_guard<std::mutex> g(seats_mu_);
            bool all = true;
            for (const Seat& s : seats_) all = all && s.ofd >= 0 && s.mfd >= 0;
            if (all) return true;
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(timeout_ms)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void L2bEngine::acceptor() {
    while (!stop_.load()) {
        pollfd p[2] = {{lo_, POLLIN, 0}, {lm_, POLLIN, 0}};
        if (::poll(p, 2, 100) <= 0) continue;
        for (int k = 0; k < 2; ++k) {
            if (!(p[k].revents & POLLIN)) continue;
            const int fd = ::accept(k == 0 ? lo_ : lm_, nullptr, nullptr);
            if (fd >= 0) handle_hello(fd);
        }
    }
}

// Session start: read the hello (short timeout — a silent connection must not
// wedge the acceptor), check it, take the seat, echo kind 2. Anything invalid,
// a seat already taken, or a match already running: closed.
void L2bEngine::handle_hello(int fd) {
    net::nodelay(fd);
    net::recv_timeout(fd, 3000);
    HelloWire h{};
    const bool ok = net::read_full(fd, &h, 64) && h.magic == HelloWire::kMagic && (h.kind == 0 || h.kind == 1) &&
                    h.participant >= 0 && h.participant < n_ &&
                    h.token == l2_.tokens[static_cast<std::size_t>(h.participant)];
    if (!ok) { ::close(fd); return; }
    net::recv_timeout(fd, 0);
    const std::lock_guard<std::mutex> g(seats_mu_);
    int& seat = h.kind == 0 ? seats_[static_cast<std::size_t>(h.participant)].ofd
                            : seats_[static_cast<std::size_t>(h.participant)].mfd;
    if (started_ || seat >= 0) { ::close(fd); return; }
    if (h.kind == 0) ask_for_arrival_times(fd);
    HelloWire yes;
    yes.kind = 2;
    yes.participant = h.participant;
    if (!net::write_full(fd, &yes, 64)) { ::close(fd); return; }
    // Non-blocking from here on: one slow player must never hold up our threads.
    // Set on the socket because macOS ignores MSG_DONTWAIT for send().
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    seat = fd;
}

// ---- receiver: the one place arrival order is decided ----------------------

void L2bEngine::receive(SpscRing<Arrival> out) {
    if (l2_.receive_core >= 0) pin_this_thread(l2_.receive_core);
    constexpr int kPerPass = 16;           // records one player may hand in per pass
    const HwClock hw;
    std::vector<OrderReader> readers(static_cast<std::size_t>(n_));
    std::vector<pollfd> fds(static_cast<std::size_t>(n_));
    struct Rate { std::int64_t second = -1; int used = 0; };
    std::vector<Rate> rate(static_cast<std::size_t>(n_));
    for (std::size_t i = 0; i < seats_.size(); ++i) {
        readers[i].fd = seats_[i].ofd;
        fds[i] = pollfd{seats_[i].ofd, POLLIN, 0};    // poll() skips negative fds
    }

    ArrivalSorter sorter;
    std::int64_t  last_ts = 0, to_hw = 0;
    const auto put = [&](std::int64_t arrived, Arrival& x) {
        // Stamp in the engine's clock; the tape never goes back in time.
        last_ts = x.ts = std::max(last_ts, arrived + to_hw);
        while (!out.try_push(x)) {}                   // the matcher always makes progress
    };

    TickTimer timer(hw.now_ns(), l2_.tick_interval_ns, l2_.num_ticks, l2_.drain_ns);
    std::uint64_t arb = static_cast<std::uint64_t>(hw.now_ns()) | 1u;
    to_hw = hw.now_ns() - arrival_now(hw);
    for (;;) {
        const std::int64_t now = hw.now_ns();
        const std::int64_t pass_start = arrival_now(hw);
        // The kernel's clock is the wall clock, which can be set mid-match. If it
        // jumps, let everything we hold go rather than wait for a time that may
        // not come round again.
        if (std::llabs(now - pass_start - to_hw) > 1'000'000) sorter.release(INT64_MAX, put);
        to_hw = now - pass_start;

        while (timer.due(now)) {
            Arrival t;
            t.kind = Arrival::Kind::Tick;
            sorter.add(pass_start, t);
        }
        if (timer.over(now)) break;

        // One system call says who has something for us. Start at a random player:
        // it only matters for messages with the exact same arrival time.
        if (::poll(fds.data(), static_cast<nfds_t>(fds.size()), 0) > 0) {
            arb ^= arb << 13; arb ^= arb >> 7; arb ^= arb << 17;
            for (std::size_t k = 0; k < fds.size(); ++k) {
                const std::size_t i = (arb + k) % fds.size();
                if (!fds[i].revents) continue;
                OrderReader& r = readers[i];
                for (int c = 0; c < kPerPass; ++c) {
                    Arrival x;
                    const OrderReader::Got got = r.next(x.w);
                    if (got == OrderReader::Got::Closed) fds[i].fd = r.fd = -1;
                    if (got != OrderReader::Got::Record) break;
                    const std::int64_t arrived = r.arrived ? r.arrived : arrival_now(hw);
                    Rate& q = rate[i];
                    if (q.second != now / 1'000'000'000) q = Rate{now / 1'000'000'000, 0};
                    x.agent = static_cast<std::int32_t>(i);
                    x.kind = Arrival::Kind::Order;
                    if (++q.used > l2_.max_msgs_per_sec) {
                        x.kind = Arrival::Kind::Refuse;
                        ++seats_[i].refused;
                    }
                    sorter.add(arrived, x);
                    if (arrived > pass_start) break;  // already newer than this pass: next player
                }
            }
        }
        sorter.release(pass_start - l2_.settle_ns, put);
    }
    sorter.release(INT64_MAX, put);
    late_ = sorter.late();
    Arrival end;
    end.kind = Arrival::Kind::End;
    put(arrival_now(hw), end);
}

// ---- sender: the only one who talks to players -----------------------------

void L2bEngine::push_out(const Outgoing& o) {
    while (!out_.try_push(o)) {}                      // the sender never waits for a player, so this drains
}
void L2bEngine::ack(AgentId to, const AckWire& k) {
    Outgoing o;
    o.to = to;
    std::memcpy(o.rec, &k, 64);
    push_out(o);
}
void L2bEngine::md(const MdWire& m) {
    Outgoing o;
    o.end = m.kind == 2;
    std::memcpy(o.rec, &m, 64);
    push_out(o);
}

void L2bEngine::send(SpscRing<Outgoing> in) {
    if (l2_.send_core >= 0) pin_this_thread(l2_.send_core);
    const HwClock hw;
    std::vector<Outbox> acks(seats_.size()), feed(seats_.size());
    std::vector<std::size_t> turn(seats_.size());
    for (std::size_t i = 0; i < seats_.size(); ++i) {
        acks[i].fd = seats_[i].ofd;
        feed[i].fd = seats_[i].mfd;
        turn[i] = i;
    }
    Rng rng(static_cast<std::uint64_t>(hw.now_ns()));
    std::int64_t give_up = 0;                         // set once End is on its way
    Outgoing o;
    for (;;) {
        bool got = false;
        for (int k = 0; k < 256 && in.try_pop(o); ++k) {
            got = true;
            if (o.to >= 0) acks[static_cast<std::size_t>(o.to)].add(o.rec);
            else for (Outbox& b : feed) b.add(o.rec);
            if (o.end) give_up = hw.now_ns() + 2'000'000'000;
        }
        std::size_t waiting = 0;
        for (std::size_t i = turn.size(); i > 1; --i) std::swap(turn[i - 1], turn[rng.below(i)]);
        for (const std::size_t i : turn) {
            acks[i].flush();
            feed[i].flush();
            const std::size_t behind = std::max(acks[i].waiting(), feed[i].waiting());
            if (behind > l2_.max_backlog) {
                seats_[i].cut_off = true;
                ::shutdown(seats_[i].ofd, SHUT_RDWR);  // the receiver sees this as the player leaving
                ::shutdown(seats_[i].mfd, SHUT_RDWR);
                acks[i].drop();
                feed[i].drop();
                continue;
            }
            waiting += acks[i].waiting() + feed[i].waiting();
        }
        if (give_up && !got && (waiting == 0 || hw.now_ns() > give_up)) return;
        if (!got && l2_.send_core < 0) std::this_thread::yield();
    }
}

// ---- the match -------------------------------------------------------------

MatchResult L2bEngine::run(MatchLog* log, L2aTape* tape) {
    if (!valid_) return match_.result(log);
    {
        const std::lock_guard<std::mutex> g(seats_mu_);
        started_ = true;                              // from here on the seats don't change
    }
    const HeapRing<Arrival>  in(l2_.queue_cap);
    const HeapRing<Outgoing> out(l2_.queue_cap);
    out_ = out.producer();
    const SpscRing<Arrival>  from_receiver = in.consumer();
    const SpscRing<Outgoing> to_sender = out.consumer();
    std::thread sender([&] { send(to_sender); });
    std::thread receiver([&] { receive(in.producer()); });
    const MatchResult res = match_.run(from_receiver, log, tape, /*yield_idle=*/true);
    receiver.join();
    sender.join();
    return res;
}

void L2bEngine::stop() {
    if (stop_.exchange(true)) return;
    if (accept_thread_.joinable()) accept_thread_.join();  // before closing what it polls
    if (lo_ >= 0) ::close(lo_);
    if (lm_ >= 0) ::close(lm_);
    for (Seat& s : seats_) {
        if (s.ofd >= 0) ::close(s.ofd);
        if (s.mfd >= 0) ::close(s.mfd);
        s.ofd = s.mfd = -1;
    }
}

} // namespace tp
