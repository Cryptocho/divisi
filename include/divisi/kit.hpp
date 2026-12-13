#pragma once

#include <divisi/sampler.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <span>
#include <vector>

namespace divisi {

inline constexpr std::size_t kBuiltInDrumSoundCount = 8;
inline constexpr std::uint64_t kBuiltInKitDefaultSeed = 0xD1A15EED5EEDULL;

enum class BuiltInDrumSoundId : std::uint8_t {
    kick, snare, closedHat, openHat, lowTom, clap, rim, crash
};

/// Generated PCM is intentionally mutable/editable and owned by the kit instance.
struct BuiltInDrumSound {
    std::string_view name;
    std::vector<Stereo> pcm;
    std::uint32_t sampleRate{};
    std::uint8_t midiKey{};
    std::uint8_t rootKey{};
    std::uint8_t chokeGroup{};
    double suggestedTrimDb{};
    std::uint64_t suggestedStartFrame{};
    std::uint64_t suggestedEndFrame{};

    [[nodiscard]] SampleData sampleData() const noexcept {
        return {pcm.data(), static_cast<std::uint64_t>(pcm.size()), sampleRate};
    }
    [[nodiscard]] SamplerSlice suggestedSlice() const noexcept;
    [[nodiscard]] DrumPad suggestedPad(std::uint16_t sliceIndex,
                                       std::uint8_t outputIndex = kDrumChainOutput) const noexcept;
};

struct BuiltInDrumKit {
    std::uint64_t seed{kBuiltInKitDefaultSeed};
    std::uint32_t sampleRate{48'000};
    std::array<BuiltInDrumSound, kBuiltInDrumSoundCount> sounds{};

    [[nodiscard]] const BuiltInDrumSound& sound(BuiltInDrumSoundId id) const noexcept {
        return sounds[static_cast<std::size_t>(id)];
    }
    [[nodiscard]] BuiltInDrumSound& sound(BuiltInDrumSoundId id) noexcept {
        return sounds[static_cast<std::size_t>(id)];
    }
    [[nodiscard]] std::span<const BuiltInDrumSound> allSounds() const noexcept { return sounds; }
};

/// Creates original, deterministic stereo PCM (no bundled third-party samples).
/// Build/edit this kit off the audio thread; fixed seed and rate reproduce the data.
[[nodiscard]] BuiltInDrumKit makeBuiltInDropKit(
    std::uint64_t seed = kBuiltInKitDefaultSeed, std::uint32_t sampleRate = 48'000);

} // namespace divisi
