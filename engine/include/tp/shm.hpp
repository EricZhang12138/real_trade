#pragma once
#include <cstddef>
#include <cstdio>
#include <random>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// RAII shared-memory region for the L2a transport. The engine creates one
// region per participant (rings live inside it, tp/spsc_ring.hpp) and one for
// the feed (tp/broadcast_log.hpp).
//
// A region has no name (docs/l2a-fence-design.md, D-F5 to D-F7). Whoever is to
// use one is handed its handle, a file descriptor, and maps it; there is
// nothing to open. The handle is close-on-exec: a program started from this
// one gets it only if the launcher passes it on.
//
// On Linux the region is a memfd, sealed: its size can never change (a holder
// of a writable handle could otherwise shrink it to nothing and kill everyone
// who has it mapped, with a bus error), and a region that others may only read
// is sealed against every later writer (a read-only handle alone can be opened
// again for writing through /proc). Both measured on the Jetson, Dec 26, 2026.
// Elsewhere (the Mac, for development) it is a POSIX shm object under a random
// name that is removed at once: for that moment it could be opened by whoever
// knew the name, so nobody can work the name out. A reader's handle is opened
// read-only, and macOS does not resize such an object a second time.

#if defined(__linux__) && !defined(F_SEAL_FUTURE_WRITE)
#define F_SEAL_FUTURE_WRITE 0x0010   // Linux 5.1; older C library headers lack it
#endif

namespace tp {

class ShmRegion {
public:
    ShmRegion() = default;
    ShmRegion(const ShmRegion&) = delete;
    ShmRegion& operator=(const ShmRegion&) = delete;
    ShmRegion(ShmRegion&& o) noexcept { swap(o); }
    ShmRegion& operator=(ShmRegion&& o) noexcept {
        reset();
        swap(o);
        return *this;
    }
    ~ShmRegion() { reset(); }

    // A fresh region of `bytes`, mapped here for reading and writing.
    // `others_write` says what a holder of handle() can do with it: write it
    // too (a participant's own region), or only read it (the feed).
    static ShmRegion create(std::size_t bytes, bool others_write) {
        ShmRegion r;
#if defined(__linux__)
        const int fd = ::memfd_create("tp_l2a", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (fd < 0) return r;
        const int give = fd;
#else
        std::random_device os;                       // 96 random bits: not a name to guess, or to meet twice
        char name[32];
        std::snprintf(name, sizeof name, "/tp_%08x%08x%08x", os(), os(), os());
        const int fd = ::shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0) return r;
        const int give = others_write ? fd : ::shm_open(name, O_RDONLY, 0);
        ::shm_unlink(name);
        if (give < 0) { ::close(fd); return r; }   // shm_open makes its handles close-on-exec itself
#endif
        void* p = MAP_FAILED;
        if (::ftruncate(fd, static_cast<off_t>(bytes)) == 0)
            p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        bool ok = p != MAP_FAILED;
#if defined(__linux__)
        // After our own mapping: that one stays writable, no later one can be.
        ok = ok && ::fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL |
                                                (others_write ? 0 : F_SEAL_FUTURE_WRITE)) == 0;
#endif
        if (give != fd) ::close(fd);   // the mapping keeps the region alive
        if (!ok) {
            if (p != MAP_FAILED) ::munmap(p, bytes);
            ::close(give);
            return r;
        }
        r.data_ = p;
        r.size_ = bytes;
        r.fd_ = give;
        return r;
    }

    // Map a region we were handed. Its size is read from the handle, which
    // stays the caller's to close. Asking to write a region that is read-only
    // fails here, not at the first write.
    static ShmRegion map(int fd, bool writable) {
        ShmRegion r;
        struct stat st{};
        if (fd < 0 || ::fstat(fd, &st) != 0 || st.st_size <= 0) return r;
        const auto bytes = static_cast<std::size_t>(st.st_size);
        void* p = ::mmap(nullptr, bytes, writable ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) return r;
        r.data_ = p;
        r.size_ = bytes;
        return r;
    }

    bool valid() const { return data_ != nullptr; }
    void* data() const { return data_; }
    std::size_t size() const { return size_; }
    // The creator's: what to hand to whoever is to map this region. -1 for a
    // region that was itself mapped from a handle.
    int handle() const { return fd_; }

private:
    void reset() {
        if (data_) ::munmap(data_, size_);
        if (fd_ >= 0) ::close(fd_);
        data_ = nullptr;
        size_ = 0;
        fd_ = -1;
    }
    void swap(ShmRegion& o) {
        auto* d = data_; data_ = o.data_; o.data_ = d;
        auto s = size_; size_ = o.size_; o.size_ = s;
        auto f = fd_; fd_ = o.fd_; o.fd_ = f;
    }

    void* data_ = nullptr;
    std::size_t size_ = 0;
    int fd_ = -1;
};

} // namespace tp
