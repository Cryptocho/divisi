#pragma once

#include "options.hpp"

namespace divisi::cli {

struct PlaybackSource {
    void* context;
    bool (*render)(void* context, float* left, float* right, std::uint32_t frames) noexcept;
    std::uint32_t sampleRate;
    std::uint32_t maxBlockFrames;
    std::uint64_t frameCount;
};

// With --loop, the caller must configure exact looping in the engine beforehand.
// Returns the process exit status; a streaming failure throws with a diagnostic.
int play_on_pipewire(const Options& options, const PlaybackSource& source);
void list_pipewire_devices();

} // namespace divisi::cli
