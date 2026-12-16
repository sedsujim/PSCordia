#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <pthread.h>
#include <utility>

namespace pscordia {

/**
 * Hilo POSIX con stack explícito de 2 MiB para evitar stack overflows en musl (OpenOrbis),
 * donde std::thread suele crear hilos con ~80–128 KiB de stack.
 */
class LargeStackThread {
public:
    static constexpr size_t kDefaultStackBytes = 512u * 1024u;

    LargeStackThread() = default;
    ~LargeStackThread() {
        if (joinable_) {
            pthread_detach(thread_);
            joinable_ = false;
        }
    }

    LargeStackThread(const LargeStackThread&) = delete;
    LargeStackThread& operator=(const LargeStackThread&) = delete;

    bool start(std::function<void()> fn, size_t stackBytes = kDefaultStackBytes) {
        if (joinable_ || !fn) {
            return false;
        }

        auto payload = std::make_unique<std::function<void()>>(std::move(fn));

        pthread_attr_t attr;
        int rc = -1;
        if (pthread_attr_init(&attr) == 0) {
            pthread_attr_setstacksize(&attr, stackBytes);
            rc = pthread_create(&thread_, &attr, &LargeStackThread::trampoline, payload.get());
            pthread_attr_destroy(&attr);
        }

        if (rc != 0) {
            rc = pthread_create(&thread_, nullptr, &LargeStackThread::trampoline, payload.get());
        }

        if (rc != 0) {
            return false;
        }

        payload.release();
        joinable_ = true;
        return true;
    }

    bool joinable() const { return joinable_; }

    void join() {
        if (joinable_) {
            pthread_join(thread_, nullptr);
            joinable_ = false;
        }
    }

private:
    static void* trampoline(void* arg) {
        std::unique_ptr<std::function<void()>> fn(static_cast<std::function<void()>*>(arg));
        if (fn && *fn) {
            (*fn)();
        }
        return nullptr;
    }

    pthread_t thread_{};
    bool joinable_ = false;
};

}  // namespace pscordia
