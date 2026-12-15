#pragma once

#include "sphaira_video.h"

extern "C" {
#include <libavutil/log.h>
#include <libavutil/mem.h>
}

#include <pthread.h>

namespace video {

// the plugin does not link the c++ runtime, so these stand in for the few
// things that are needed from it.
struct Mutex {
    Mutex() { pthread_mutex_init(&m_mutex, nullptr); }
    ~Mutex() { pthread_mutex_destroy(&m_mutex); }
    Mutex(const Mutex&) = delete;
    void operator=(const Mutex&) = delete;

    pthread_mutex_t m_mutex;
};

struct Lock {
    explicit Lock(Mutex& mutex) : m_mutex{mutex} { pthread_mutex_lock(&m_mutex.m_mutex); }
    ~Lock() { pthread_mutex_unlock(&m_mutex.m_mutex); }
    Lock(const Lock&) = delete;
    void operator=(const Lock&) = delete;

    Mutex& m_mutex;
};

struct Cond {
    Cond() { pthread_cond_init(&m_cond, nullptr); }
    ~Cond() { pthread_cond_destroy(&m_cond); }
    Cond(const Cond&) = delete;
    void operator=(const Cond&) = delete;

    void Wait(Lock& lock) { pthread_cond_wait(&m_cond, &lock.m_mutex.m_mutex); }
    void Wake() { pthread_cond_broadcast(&m_cond); }

    pthread_cond_t m_cond;
};

template<typename T>
struct Array {
    ~Array() { av_free(data); }

    auto Add(const T& value) -> bool {
        if (count == capacity) {
            const auto next = capacity ? capacity * 2 : 8;
            const auto grown = static_cast<T*>(av_realloc_array(data, next, sizeof(T)));
            if (!grown) {
                return false;
            }
            data = grown;
            capacity = next;
        }
        data[count++] = value;
        return true;
    }

    void RemoveFirst(int n) {
        count -= n;
        __builtin_memmove(data, data + n, count * sizeof(T));
    }

    auto begin() { return data; }
    auto end() { return data + count; }
    auto operator[](int i) -> T& { return data[i]; }

    T* data{};
    int count{};
    int capacity{};
};

template<typename T> constexpr auto Min(T a, T b) -> T { return a < b ? a : b; }
template<typename T> constexpr auto Max(T a, T b) -> T { return a > b ? a : b; }
template<typename T> constexpr auto Clamp(T v, T lo, T hi) -> T { return Min(Max(v, lo), hi); }

extern const SphVideoHost* g_host;

#define LOG_ERROR(...) av_log(nullptr, AV_LOG_ERROR, __VA_ARGS__)
#define LOG_INFO(...) av_log(nullptr, AV_LOG_INFO, __VA_ARGS__)

} // namespace video
