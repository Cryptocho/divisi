#pragma once

#include <divisi/pipewire.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace divisi::pipewire_detail {

enum class ClientBlockResult : std::uint8_t {
    rendered,
    callback_failed,
    already_failed,
    missing_callback,
};

/// Execute one bounded client block. On callback failure or a prior error, both
/// planes are cleared; this exact helper is shared by the native RT callback and tests.
inline ClientBlockResult render_client_block(PipeWireProcessCallback callback,
                                              void* context,
                                              float* left,
                                              float* right,
                                              std::uint32_t frames,
                                              std::uint32_t sample_rate,
                                              std::atomic<bool>& callback_failed) noexcept {
    if (callback_failed.load(std::memory_order_acquire)) {
        std::fill_n(left, frames, 0.0F);
        std::fill_n(right, frames, 0.0F);
        return ClientBlockResult::already_failed;
    }
    if (callback == nullptr) {
        std::fill_n(left, frames, 0.0F);
        std::fill_n(right, frames, 0.0F);
        return ClientBlockResult::missing_callback;
    }
    if (!callback(context, left, right, frames, sample_rate)) {
        std::fill_n(left, frames, 0.0F);
        std::fill_n(right, frames, 0.0F);
        callback_failed.store(true, std::memory_order_release);
        return ClientBlockResult::callback_failed;
    }
    return ClientBlockResult::rendered;
}

} // namespace divisi::pipewire_detail
