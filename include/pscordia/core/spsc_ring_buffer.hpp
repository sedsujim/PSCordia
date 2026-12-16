#pragma once

#include <atomic>
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace pscordia {

/**
 * Buffer circular lock-free Single-Producer Single-Consumer para audio PCM en tiempo real.
 * Capacity debe ser potencia de dos.
 */
template <typename T, size_t Capacity>
class SpscRingBuffer {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
    static_assert(std::is_trivially_copyable<T>::value, "T must be trivially copyable");

public:
    SpscRingBuffer() = default;

    void clear() {
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
    }

    size_t availableRead() const {
        const size_t h = head_.load(std::memory_order_acquire);
        const size_t t = tail_.load(std::memory_order_relaxed);
        return h - t;
    }

    size_t availableWrite() const {
        const size_t h = head_.load(std::memory_order_relaxed);
        const size_t t = tail_.load(std::memory_order_acquire);
        return Capacity - (h - t);
    }

    size_t push(const T* src, size_t count) {
        const size_t h = head_.load(std::memory_order_relaxed);
        const size_t t = tail_.load(std::memory_order_acquire);
        const size_t freeSpace = Capacity - (h - t);
        const size_t toWrite = count < freeSpace ? count : freeSpace;
        if (toWrite == 0) {
            return 0;
        }

        const size_t mask = Capacity - 1;
        const size_t idx = h & mask;
        const size_t firstPart = (Capacity - idx) < toWrite ? (Capacity - idx) : toWrite;
        std::memcpy(&buffer_[idx], src, firstPart * sizeof(T));
        if (toWrite > firstPart) {
            std::memcpy(&buffer_[0], src + firstPart, (toWrite - firstPart) * sizeof(T));
        }

        head_.store(h + toWrite, std::memory_order_release);
        return toWrite;
    }

    size_t pop(T* dst, size_t count) {
        const size_t h = head_.load(std::memory_order_acquire);
        const size_t t = tail_.load(std::memory_order_relaxed);
        const size_t avail = h - t;
        const size_t toRead = count < avail ? count : avail;
        if (toRead == 0) {
            return 0;
        }

        const size_t mask = Capacity - 1;
        const size_t idx = t & mask;
        const size_t firstPart = (Capacity - idx) < toRead ? (Capacity - idx) : toRead;
        std::memcpy(dst, &buffer_[idx], firstPart * sizeof(T));
        if (toRead > firstPart) {
            std::memcpy(dst + firstPart, &buffer_[0], (toRead - firstPart) * sizeof(T));
        }

        tail_.store(t + toRead, std::memory_order_release);
        return toRead;
    }

    size_t discard(size_t count) {
        const size_t h = head_.load(std::memory_order_acquire);
        const size_t t = tail_.load(std::memory_order_relaxed);
        const size_t avail = h - t;
        const size_t toDrop = count < avail ? count : avail;
        if (toDrop > 0) {
            tail_.store(t + toDrop, std::memory_order_release);
        }
        return toDrop;
    }

private:
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
    T buffer_[Capacity]{};
};

}  // namespace pscordia
