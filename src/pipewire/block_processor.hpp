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
    transient_silence,
};

inline ClientBlockResult silence_client_block(float* left, float* right,
                                               std::uint32_t frames,
                                               ClientBlockResult result) noexcept {
    std::fill_n(left, frames, 0.0F);
    std::fill_n(right, frames, 0.0F);
    return result;
}

template <typename Invoke>
inline ClientBlockResult render_callback_block(Invoke&& invoke, bool callback_available,
                                                bool require_sample_rate,
                                                std::uint32_t sample_rate,
                                                float* left, float* right,
                                                std::uint32_t frames,
                                                std::atomic<bool>& callback_failed) noexcept {
    if (callback_failed.load(std::memory_order_acquire)) {
        return silence_client_block(left, right, frames, ClientBlockResult::already_failed);
    }
    if (!callback_available) {
        return silence_client_block(left, right, frames, ClientBlockResult::missing_callback);
    }
    if (require_sample_rate && sample_rate == 0) {
        return silence_client_block(left, right, frames, ClientBlockResult::transient_silence);
    }
    if (!invoke()) {
        callback_failed.store(true, std::memory_order_release);
        return silence_client_block(left, right, frames, ClientBlockResult::callback_failed);
    }
    return ClientBlockResult::rendered;
}

/// Both callback variants share failure, missing-callback and clearing semantics;
/// only timed callbacks defer until the negotiated format rate is available.
inline ClientBlockResult render_client_block(PipeWireProcessCallback callback,
                                              void* context,
                                              float* left,
                                              float* right,
                                              std::uint32_t frames,
                                              std::uint32_t sample_rate,
                                              std::atomic<bool>& callback_failed) noexcept {
    return render_callback_block(
        [&]() noexcept { return callback(context, left, right, frames, sample_rate); },
        callback != nullptr, false, sample_rate, left, right, frames, callback_failed);
}

inline ClientBlockResult render_timed_client_block(
    PipeWireTimedProcessCallback callback, void* context, float* left, float* right,
    std::uint32_t frames, std::uint32_t sample_rate, const AudioCycle& cycle,
    std::atomic<bool>& callback_failed) noexcept {
    return render_callback_block(
        [&]() noexcept {
            return callback(context, left, right, frames, sample_rate, cycle);
        },
        callback != nullptr, true, sample_rate, left, right, frames, callback_failed);
}

} // namespace divisi::pipewire_detail
