#pragma once
#include <cstddef>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// RAII POSIX shared-memory region for the L2a transport. The sequencer
// creates one region per participant (rings live inside it, tp/spsc_ring.hpp);
// the participant process opens it by name. Owner unlinks on destruction.
//
// Names must start with '/' and stay short — macOS caps them around 30 chars.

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

    // Create a fresh region (removing any stale one left by a crashed run).
    static ShmRegion create(const char* name, std::size_t bytes) {
        ::shm_unlink(name); // stale leftover is not an error
        const int fd = ::shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        return from_fd(fd, name, bytes, /*owner=*/true, /*truncate=*/true);
    }

    // Open an existing region created by the other side.
    static ShmRegion open(const char* name, std::size_t bytes) {
        const int fd = ::shm_open(name, O_RDWR, 0600);
        return from_fd(fd, name, bytes, /*owner=*/false, /*truncate=*/false);
    }

    bool valid() const { return data_ != nullptr; }
    void* data() const { return data_; }
    std::size_t size() const { return size_; }

    // A fork()ed child inherits owner_ == true; if it lets the destructor run
    // (rather than _exit()), it would unlink the name out from under everyone.
    void disown() { owner_ = false; }

private:
    static ShmRegion from_fd(int fd, const char* name, std::size_t bytes,
                             bool owner, bool truncate) {
        ShmRegion r;
        if (fd < 0) return r;
        // Fail loudly on a name we couldn't unlink later — a silent truncation
        // in name_ would leak the region or unlink an unrelated one.
        std::size_t len = 0;
        while (name[len] != '\0') ++len;
        if (len + 1 > sizeof(r.name_)) {
            ::close(fd);
            if (owner) ::shm_unlink(name);
            return r;
        }
        if (truncate && ::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
            ::close(fd);
            if (owner) ::shm_unlink(name);
            return r;
        }
        // Openers must not map beyond the object: a config-drifted participant
        // computing a larger size would fault mid-match on first touch past
        // the real end, instead of failing here at connect.
        if (!owner) {
            struct stat st{};
            if (::fstat(fd, &st) != 0 || static_cast<std::size_t>(st.st_size) < bytes) {
                ::close(fd);
                return r;
            }
        }
        void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd); // the mapping keeps the region alive
        if (p == MAP_FAILED) {
            if (owner) ::shm_unlink(name);
            return r;
        }
        r.data_ = p;
        r.size_ = bytes;
        r.owner_ = owner;
        std::size_t i = 0;
        for (; name[i] != '\0' && i + 1 < sizeof(r.name_); ++i) r.name_[i] = name[i];
        r.name_[i] = '\0';
        return r;
    }

    void reset() {
        if (data_) ::munmap(data_, size_);
        if (owner_ && name_[0] != '\0') ::shm_unlink(name_);
        data_ = nullptr;
        size_ = 0;
        owner_ = false;
        name_[0] = '\0';
    }
    void swap(ShmRegion& o) {
        auto* d = data_; data_ = o.data_; o.data_ = d;
        auto s = size_; size_ = o.size_; o.size_ = s;
        auto w = owner_; owner_ = o.owner_; o.owner_ = w;
        for (std::size_t i = 0; i < sizeof(name_); ++i) {
            const char c = name_[i]; name_[i] = o.name_[i]; o.name_[i] = c;
        }
    }

    void* data_ = nullptr;
    std::size_t size_ = 0;
    bool owner_ = false;
    char name_[32] = {};
};

} // namespace tp
