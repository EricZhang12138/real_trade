#pragma once
#include <cstdint>
#include <cstring>
#include <utility>

#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include "tp/l2a_sdk.hpp"
#include "tp/l2a_wire.hpp"

// Tier L2b client side (Phase E, docs/l2b-gateway-design.md). The wire is the
// SAME 64-byte records as L2a — no framing bytes needed. Each participant runs
// two TCP sessions, like a real exchange: an order session (OrderWire up,
// AckWire down) and a market-data session (MdWire down). A session opens with
// a HelloWire; the gateway echoes it back (kind 2) iff the token is accepted.
//
// Deliberately NOT latency-equalized [D-E5]: your box, your wire, your edge.

namespace tp {

struct HelloWire {
    std::uint64_t magic = 0x74705F6C32622131ULL; // "tp_l2b!1"
    std::int32_t  kind = 0;                      // 0 = order session, 1 = md, 2 = gateway OK
    std::int32_t  participant = 0;
    std::uint64_t token = 0;
    char          pad[40] = {};
    static constexpr std::uint64_t kMagic = 0x74705F6C32622131ULL;
};
static_assert(sizeof(HelloWire) == 64);

// --- small blocking-socket helpers shared by client and gateway ---
namespace net {

inline void nodelay(int fd) {
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    // macOS: a send() to a peer-closed socket raises SIGPIPE and kills the
    // process by default — a racy teardown (client closes while a gateway
    // thread flushes) must be an error return, never process death.
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}
inline void recv_timeout(int fd, int ms) {
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}
inline bool write_full(int fd, const void* buf, std::size_t n) {
#if defined(MSG_NOSIGNAL)
    constexpr int kFlags = MSG_NOSIGNAL;   // Linux's SIGPIPE suppression
#else
    constexpr int kFlags = 0;              // macOS handled via SO_NOSIGPIPE
#endif
    const char* p = static_cast<const char*>(buf);
    while (n > 0) {
        const ssize_t k = ::send(fd, p, n, kFlags);
        if (k <= 0) return false;
        p += k;
        n -= static_cast<std::size_t>(k);
    }
    return true;
}
inline bool read_full(int fd, void* buf, std::size_t n) {
    char* p = static_cast<char*>(buf);
    while (n > 0) {
        const ssize_t k = ::recv(fd, p, n, 0);
        if (k <= 0) return false;
        p += k;
        n -= static_cast<std::size_t>(k);
    }
    return true;
}
inline int listen_on(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(fd, 16) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}
inline int connect_to(const char* host, std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (::inet_pton(AF_INET, host, &a.sin_addr) != 1 ||
        ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        ::close(fd);
        return -1;
    }
    nodelay(fd);
    return fd;
}

// Accumulates exact 64-byte records from a socket without blocking the caller.
struct Frame {
    char buf[64];
    int  have = 0;
    bool closed = false;
    // Returns true when a full record was copied into out.
    bool pull(int fd, void* out) {
        if (closed || fd < 0) return false;
        const ssize_t k = ::recv(fd, buf + have, sizeof(buf) - static_cast<std::size_t>(have),
                                 MSG_DONTWAIT);
        if (k == 0 || (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            closed = true;
            return false;
        }
        if (k > 0) have += static_cast<int>(k);
        if (have < 64) return false;
        std::memcpy(out, buf, 64);
        have = 0;
        return true;
    }
};

} // namespace net

// Same interface as L2aClient (send / poll_md / poll_ack), different physics.
class L2bClient {
public:
    L2bClient() = default;
    L2bClient(const L2bClient&) = delete;
    L2bClient& operator=(const L2bClient&) = delete;
    L2bClient(L2bClient&& o) noexcept { swap(o); }
    L2bClient& operator=(L2bClient&& o) noexcept { reset(); swap(o); return *this; }
    ~L2bClient() { reset(); }

    static L2bClient connect(const char* host, std::uint16_t order_port, std::uint16_t md_port,
                             int participant, std::uint64_t token) {
        L2bClient c;
        c.ofd_ = open_session(host, order_port, 0, participant, token);
        if (c.ofd_ < 0) return c;
        c.mfd_ = open_session(host, md_port, 1, participant, token);
        if (c.mfd_ < 0) { c.reset(); return c; }
        c.valid_ = true;
        return c;
    }

    bool valid() const { return valid_; }
    bool send(const OrderWire& w) { return ofd_ >= 0 && net::write_full(ofd_, &w, 64); }
    bool poll_md(MdWire& out) { return mbuf_.pull(mfd_, &out); }
    bool poll_ack(AckWire& out) { return obuf_.pull(ofd_, &out); }
    bool closed() const { return mbuf_.closed; }   // the feed is gone: nothing more will come

private:
    static int open_session(const char* host, std::uint16_t port, int kind, int participant,
                            std::uint64_t token) {
        const int fd = net::connect_to(host, port);
        if (fd < 0) return -1;
        HelloWire h;
        h.kind = kind;
        h.participant = participant;
        h.token = token;
        net::recv_timeout(fd, 5000);
        HelloWire ok{};
        if (!net::write_full(fd, &h, 64) || !net::read_full(fd, &ok, 64) ||
            ok.magic != HelloWire::kMagic || ok.kind != 2) {   // refused
            ::close(fd);
            return -1;
        }
        net::recv_timeout(fd, 0);   // back to non-timeout; polls use MSG_DONTWAIT
        return fd;
    }
    void reset() {
        if (ofd_ >= 0) ::close(ofd_);
        if (mfd_ >= 0) ::close(mfd_);
        ofd_ = mfd_ = -1;
        valid_ = false;
        obuf_ = net::Frame{};
        mbuf_ = net::Frame{};
    }
    void swap(L2bClient& o) {
        std::swap(ofd_, o.ofd_);
        std::swap(mfd_, o.mfd_);
        std::swap(valid_, o.valid_);
        std::swap(obuf_, o.obuf_);
        std::swap(mbuf_, o.mbuf_);
    }

    int ofd_ = -1, mfd_ = -1;
    bool valid_ = false;
    net::Frame obuf_{}, mbuf_{};
};

// Tier L2b: the network transport. Same strategy code as an L2aBot.
class L2bBot : public BasicBot<L2bClient> {
public:
    bool connect(const char* host, std::uint16_t order_port, std::uint16_t md_port,
                 int participant, std::uint64_t token) {
        adopt(L2bClient::connect(host, order_port, md_port, participant, token), participant);
        return c_.valid();
    }
};

} // namespace tp
