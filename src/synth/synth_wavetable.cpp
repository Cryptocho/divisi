#include <divisi/synth.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace divisi {

bool Synthesizer::bind_wavetable(std::uint8_t slot, const SynthWavetableView& view) noexcept {
    if (slot >= kSynthMaxWavetables || view.levels.size() > kSynthMaxWavetableLevels) return false;
    if (view.levels.empty()) {
        wavetableLevelCount_[slot] = 0;
        wavetableLevels_[slot].fill(SynthWavetableLevel{});
        return true;
    }
    std::uint32_t previousHarmonic = std::numeric_limits<std::uint32_t>::max();
    for (const SynthWavetableLevel& level : view.levels) {
        if (level.samples.size() < 8 || level.maxHarmonic == 0 || level.maxHarmonic > previousHarmonic)
            return false;
        previousHarmonic = level.maxHarmonic;
        for (const float sample : level.samples)
            if (!std::isfinite(sample)) return false;
    }
    auto& destination = wavetableLevels_[slot];
    destination.fill(SynthWavetableLevel{});
    std::copy(view.levels.begin(), view.levels.end(), destination.begin());
    wavetableLevelCount_[slot] = static_cast<std::uint8_t>(view.levels.size());
    return true;
}

float Synthesizer::sampleWavetable(std::size_t bank, float phase, float increment) const noexcept {
    if (bank >= 2) return 0.0F;
    const std::size_t slot = bank == 0 ? parameters_.wavetableIndex : parameters_.oscillator2WavetableIndex;
    if (slot >= wavetableLevelCount_.size()) return 0.0F;
    const std::size_t count = wavetableLevelCount_[slot];
    if (count == 0) return 0.0F;
    const float availableHarmonic = 0.49F / std::max(increment, 1.0e-9F);
    std::size_t selected = count - 1U;
    for (std::size_t i = 0; i < count; ++i) {
        if (static_cast<float>(wavetableLevels_[slot][i].maxHarmonic) <= availableHarmonic) {
            selected = i;
            break;
        }
    }
    const auto samples = wavetableLevels_[slot][selected].samples;
    if (samples.size() < 2) return 0.0F;
    const float position = std::clamp(phase, 0.0F, 1.0F) * static_cast<float>(samples.size());
    const auto index = std::min<std::size_t>(static_cast<std::size_t>(position), samples.size() - 1U);
    const std::size_t next = index + 1U == samples.size() ? 0U : index + 1U;
    const float fraction = position - static_cast<float>(index);
    return samples[index] + fraction * (samples[next] - samples[index]);
}

} // namespace divisi
