#pragma once
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include "tp/spsc_ring.hpp"

namespace tp {

// An SpscRing in ordinary process memory, for passing work between two of our
// own threads. Every page is touched up front: otherwise the OS hands them over
// on first use and stalls the producer for microseconds each time — measured on
// the Jetson, that misordered 2-3% of orders sent more than 1.6 us apart.
template <typename T>
class HeapRing {
public:
    explicit HeapRing(std::size_t capacity)
        : mem_(::operator new(SpscRing<T>::bytes_for(capacity), std::align_val_t{64})) {
        std::memset(mem_.get(), 0, SpscRing<T>::bytes_for(capacity));
        SpscRing<T>::create(mem_.get(), capacity);
    }
    static bool valid_capacity(std::size_t c) { return SpscRing<T>::valid_capacity(c); }

    // Each end keeps its own counters, so each thread takes its own handle, once.
    SpscRing<T> producer() const { return SpscRing<T>::attach(mem_.get()); }
    SpscRing<T> consumer() const { return SpscRing<T>::attach(mem_.get()); }

private:
    struct Free { void operator()(void* p) const { ::operator delete(p, std::align_val_t{64}); } };
    std::unique_ptr<void, Free> mem_;
};

} // namespace tp
