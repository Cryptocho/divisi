#include <divisi/kit.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace divisi {
namespace {
struct RandomStream {
    std::uint64_t state;

    explicit RandomStream(std::uint64_t seed) noexcept : state(seed ? seed : 0x9e3779b97f4a7c15ULL) {}
    [[nodiscard]] float bipolar() noexcept {
        state ^= state >> 12U;
        state ^= state << 25U;
        state ^= state >> 27U;
        const std::uint64_t bits = state * 0x2545F4914F6CDD1DULL;
        const float unit = static_cast<float>((bits >> 40U) & 0x00ffffffU) / 16'777'216.0F;
        return unit * 2.0F - 1.0F;
    }
};

struct SoundSpec {
    std::string_view name;
    BuiltInDrumSoundId id;
    float durationSeconds;
    std::uint8_t key;
    std::uint8_t chokeGroup;
    double trimDb;
};

constexpr std::array<SoundSpec, kBuiltInDrumSoundCount> kSoundSpecs{{
    {"drop-kick", BuiltInDrumSoundId::kick, 0.56F, 36, 0, -2.5},
    {"layered-snare", BuiltInDrumSoundId::snare, 0.34F, 38, 0, -4.0},
    {"closed-metal-hat", BuiltInDrumSoundId::closedHat, 0.15F, 42, 1, -7.0},
    {"open-metal-hat", BuiltInDrumSoundId::openHat, 0.72F, 46, 1, -8.0},
    {"low-tom", BuiltInDrumSoundId::lowTom, 0.48F, 45, 0, -5.5},
    {"multi-hit-clap", BuiltInDrumSoundId::clap, 0.29F, 39, 0, -5.0},
    {"wood-rim", BuiltInDrumSoundId::rim, 0.12F, 37, 0, -8.0},
    {"wide-metal-crash", BuiltInDrumSoundId::crash, 1.28F, 49, 0, -9.0},
}};

[[nodiscard]] float expDecay(float time, float seconds) noexcept {
    return std::exp(-time / seconds);
}

[[nodiscard]] Stereo synthesize(BuiltInDrumSoundId id, float t, float sampleRate,
                                float& phase, float& filterL, float& filterR,
                                RandomStream& randomL, RandomStream& randomR) noexcept {
    const float noiseL = randomL.bipolar();
    const float noiseR = randomR.bipolar();
    const float noiseMid = (noiseL + noiseR) * 0.5F;
    float mid{};
    float side{};
    switch (id) {
    case BuiltInDrumSoundId::kick: {
        const float frequency = 43.0F + 101.0F * expDecay(t, 0.031F);
        phase += 2.0F * std::numbers::pi_v<float> * frequency / sampleRate;
        const float body = std::sin(phase) * (0.82F * expDecay(t, 0.175F) +
                                             0.18F * expDecay(t, 0.39F));
        const float knock = std::sin(phase * 2.02F + 0.17F) * 0.095F * expDecay(t, 0.025F);
        const float beater = noiseMid * 0.13F * expDecay(t, 0.0042F);
        mid = body + knock + beater;
        side = (noiseL - noiseR) * 0.018F * expDecay(t, 0.007F);
        break;
    }
    case BuiltInDrumSoundId::snare: {
        phase += 2.0F * std::numbers::pi_v<float> * 186.0F / sampleRate;
        const float body = (std::sin(phase) + 0.27F * std::sin(phase * 1.47F)) *
                           (0.31F * expDecay(t, 0.095F));
        filterL += 0.23F * (noiseL - filterL);
        filterR += 0.23F * (noiseR - filterR);
        const float snap = 0.48F * (noiseMid - (filterL + filterR) * 0.5F) * expDecay(t, 0.115F);
        const float wire = 0.12F * filterL * expDecay(t, 0.2F);
        mid = body + snap + wire;
        side = 0.13F * (filterL - filterR) * expDecay(t, 0.12F);
        break;
    }
    case BuiltInDrumSoundId::closedHat:
    case BuiltInDrumSoundId::openHat: {
        const bool open = id == BuiltInDrumSoundId::openHat;
        const float decay = open ? 0.17F : 0.026F;
        constexpr std::array<float, 7> ratios{1.0F, 1.414F, 1.732F, 2.31F, 2.83F, 3.57F, 4.63F};
        float metalL = 0.0F;
        float metalR = 0.0F;
        float weight = 0.0F;
        const float base = std::min(5'350.0F, sampleRate * 0.26F);
        for (std::size_t i = 0; i < ratios.size(); ++i) {
            const float frequency = std::min(base * ratios[i], sampleRate * 0.47F);
            const float amplitude = 1.0F / static_cast<float>(i + 2);
            const float offset = static_cast<float>(i) * 0.71F;
            metalL += std::sin(2.0F * std::numbers::pi_v<float> * frequency * t + offset) * amplitude;
            metalR += std::sin(2.0F * std::numbers::pi_v<float> * frequency * t + offset + 0.12F) * amplitude;
            weight += amplitude;
        }
        filterL += 0.22F * (noiseL - filterL);
        filterR += 0.22F * (noiseR - filterR);
        const float envelope = expDecay(t, decay);
        const float highL = noiseL - filterL;
        const float highR = noiseR - filterR;
        const float breath = 0.34F * noiseMid + 0.66F * (highL + highR) * 0.5F;
        const float ring = 0.54F * ((metalL + metalR) * 0.5F / weight);
        mid = (ring + 0.46F * breath) * envelope;
        side = (0.13F * (metalL - metalR) / weight + 0.24F * (highL - highR)) * envelope;
        break;
    }
    case BuiltInDrumSoundId::lowTom: {
        const float frequency = 88.0F + 78.0F * expDecay(t, 0.055F);
        phase += 2.0F * std::numbers::pi_v<float> * frequency / sampleRate;
        const float body = (std::sin(phase) + 0.18F * std::sin(phase * 2.0F)) *
                           (0.73F * expDecay(t, 0.21F));
        mid = body + noiseMid * 0.12F * expDecay(t, 0.008F);
        side = (noiseL - noiseR) * 0.015F * expDecay(t, 0.012F);
        break;
    }
    case BuiltInDrumSoundId::clap: {
        constexpr std::array<float, 4> hits{0.0F, 0.012F, 0.026F, 0.043F};
        float bursts = 0.0F;
        for (std::size_t i = 0; i < hits.size(); ++i) {
            const float age = t - hits[i];
            if (age >= 0.0F) bursts += expDecay(age, i == 3 ? 0.008F : 0.0045F);
        }
        const float tail = t > 0.052F ? expDecay(t - 0.052F, 0.105F) : 0.0F;
        filterL += 0.31F * (noiseL - filterL);
        filterR += 0.31F * (noiseR - filterR);
        mid = 0.2F * noiseMid * expDecay(t, 0.0018F) +
              0.25F * (noiseMid - (filterL + filterR) * 0.5F) * bursts +
              0.16F * ((filterL + filterR) * 0.5F) * tail;
        side = 0.14F * (noiseL - noiseR) * (bursts + 0.25F * tail);
        break;
    }
    case BuiltInDrumSoundId::rim: {
        phase += 2.0F * std::numbers::pi_v<float> * 1'470.0F / sampleRate;
        const float second = std::sin(2.0F * std::numbers::pi_v<float> * 2'180.0F * t + 0.43F);
        mid = 0.57F * std::sin(phase) * expDecay(t, 0.022F) +
              0.24F * second * expDecay(t, 0.014F) +
              0.11F * noiseMid * expDecay(t, 0.003F);
        side = 0.13F * (noiseL - noiseR) * expDecay(t, 0.007F);
        break;
    }
    case BuiltInDrumSoundId::crash: {
        // Inharmonic bell/plate partials, all above the low body band of a drum.
        constexpr std::array<float, 15> modes{
            1'903.0F, 2'381.0F, 2'917.0F, 3'559.0F, 4'211.0F,
            5'039.0F, 5'881.0F, 6'833.0F, 7'793.0F, 8'933.0F,
            10'007.0F, 11'437.0F, 12'907.0F, 14'519.0F, 16'231.0F};
        float metalL = 0.0F;
        float metalR = 0.0F;
        for (std::size_t i = 0; i < modes.size(); ++i) {
            const float detune = 1.0006F + 0.00023F * static_cast<float>(i % 5);
            const float frequencyL = std::min(modes[i], sampleRate * 0.46F);
            const float frequencyR = std::min(modes[i] * detune, sampleRate * 0.46F);
            const std::size_t decayGroup = i / 6;
            const float decay = 0.16F + 0.036F * static_cast<float>(i % 6) +
                                0.11F * static_cast<float>(decayGroup);
            const float amplitude = 0.37F / std::sqrt(static_cast<float>(i + 1));
            const float offset = static_cast<float>(i) * 1.913F;
            metalL += amplitude * std::sin(2.0F * std::numbers::pi_v<float> * frequencyL * t + offset) *
                      expDecay(t, decay);
            metalR += amplitude * std::sin(2.0F * std::numbers::pi_v<float> * frequencyR * t + offset + 0.47F) *
                      expDecay(t, decay * 1.037F);
        }
        filterL += 0.045F * (noiseL - filterL);
        filterR += 0.045F * (noiseR - filterR);
        const float highL = noiseL - filterL;
        const float highR = noiseR - filterR;
        const float splash = (noiseMid * 0.72F + (highL + highR) * 0.5F * 0.58F) *
                             expDecay(t, 0.014F);
        const float wash = expDecay(t, 0.33F);
        mid = 0.43F * (metalL + metalR) + 0.20F * (highL + highR) * 0.5F * wash +
              0.36F * splash;
        side = 0.75F * (metalL - metalR) + 0.36F * (highL - highR) * expDecay(t, 0.42F) +
               0.24F * (noiseL - noiseR) * expDecay(t, 0.025F);
        break;
    }
    }
    return {mid + side, mid - side};
}

[[nodiscard]] BuiltInDrumSound generateSound(const SoundSpec& spec, std::uint64_t seed,
                                             std::uint32_t sampleRate) {
    BuiltInDrumSound sound{};
    sound.name = spec.name;
    sound.sampleRate = sampleRate;
    sound.midiKey = spec.key;
    sound.rootKey = spec.key;
    sound.chokeGroup = spec.chokeGroup;
    sound.suggestedTrimDb = spec.trimDb;
    const auto frameCount = static_cast<std::size_t>(std::llround(
        static_cast<double>(spec.durationSeconds) * sampleRate));
    sound.pcm.resize(frameCount);
    const std::uint64_t soundSeed = seed ^
        (0x9e3779b97f4a7c15ULL * (static_cast<std::uint64_t>(spec.id) + 1ULL));
    RandomStream randomL(soundSeed ^ 0xa0761d6478bd642fULL);
    RandomStream randomR(soundSeed ^ 0xe7037ed1a0b428dbULL);
    float phase = 0.0F;
    float filterL = 0.0F;
    float filterR = 0.0F;
    float peak = 0.0F;
    const std::size_t fadeFrames = std::min(frameCount, static_cast<std::size_t>(
        std::max(2LL, std::llround(static_cast<double>(sampleRate) * 0.005))));
    const std::size_t fadeStart = frameCount - fadeFrames;
    for (std::size_t i = 0; i < frameCount; ++i) {
        const float time = static_cast<float>(i) / static_cast<float>(sampleRate);
        Stereo sample = synthesize(spec.id, time, static_cast<float>(sampleRate), phase,
                                   filterL, filterR, randomL, randomR);
        if (i >= fadeStart) {
            const double progress = static_cast<double>(i - fadeStart) /
                                    static_cast<double>(fadeFrames - 1);
            const float fade = static_cast<float>(0.5 * (1.0 + std::cos(
                std::numbers::pi * progress)));
            sample.l *= fade;
            sample.r *= fade;
        }
        sound.pcm[i] = sample;
        peak = std::max(peak, std::max(std::abs(sample.l), std::abs(sample.r)));
    }
    const float scale = peak > 1.0e-12F ? 0.82F / peak : 0.0F;
    for (Stereo& sample : sound.pcm) {
        sample.l *= scale;
        sample.r *= scale;
    }
    sound.suggestedStartFrame = 0;
    sound.suggestedEndFrame = static_cast<std::uint64_t>(sound.pcm.size());
    return sound;
}
} // namespace

SamplerSlice BuiltInDrumSound::suggestedSlice() const noexcept {
    SamplerSlice slice{};
    slice.startFrame = suggestedStartFrame;
    slice.endFrame = suggestedEndFrame;
    slice.rootKey = rootKey;
    slice.gain = static_cast<float>(std::pow(10.0, suggestedTrimDb / 20.0));
    slice.attackMs = 0.0F;
    slice.decayMs = 0.0F;
    slice.sustain = 1.0F;
    slice.releaseMs = 45.0F;
    return slice;
}

DrumPad BuiltInDrumSound::suggestedPad(std::uint16_t sliceIndex,
                                       std::uint8_t outputIndex) const noexcept {
    return {midiKey, chokeGroup, outputIndex, sliceIndex, true};
}

BuiltInDrumKit makeBuiltInDropKit(std::uint64_t seed, std::uint32_t sampleRate) {
    BuiltInDrumKit kit{};
    kit.seed = seed;
    kit.sampleRate = sampleRate;
    if (sampleRate < 8'000 || sampleRate > 384'000) return kit;
    for (const SoundSpec& spec : kSoundSpecs) {
        kit.sounds[static_cast<std::size_t>(spec.id)] = generateSound(spec, seed, sampleRate);
    }
    return kit;
}

} // namespace divisi
