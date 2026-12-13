#pragma once

#include <reshade.hpp>

#include <atomic>
#include <cstdarg>
#include <cstdio>

namespace su {

namespace detail {
inline std::atomic<bool> g_reshade_alive{true};
} // namespace detail

inline void set_reshade_alive(bool alive) {
    detail::g_reshade_alive.store(alive, std::memory_order_release);
}

inline bool is_reshade_alive() {
    return detail::g_reshade_alive.load(std::memory_order_acquire);
}

inline bool exchange_reshade_alive(bool alive) {
    return detail::g_reshade_alive.exchange(alive, std::memory_order_acq_rel);
}

inline void logf(reshade::log::level level, const char *fmt, ...) {
    if (!is_reshade_alive() || reshade::internal::get_reshade_module_handle() == nullptr) {
        return;
    }
    char buf[1024] = {};
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n < 0) {
        return;
    }
    reshade::log::message(level, buf);
}

} // namespace su

#define SU_LOG(...)  ::su::logf(reshade::log::level::info, __VA_ARGS__)
#define SU_WARN(...) ::su::logf(reshade::log::level::warning, __VA_ARGS__)
