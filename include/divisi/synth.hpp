#pragma once

#include <divisi/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace divisi {

using NoteToken = std::uint64_t;

inline constexpr std::size_t kSynthMaxVoices = 32;
inline constexpr std::size_t kSynthMaxUnison = 16;

// Numeric values are stable for device-local waveform parameters.
enum class SynthWaveform : std::uint8_t { sine, triangle, saw, square, noise };
enum class SynthEnvelopeStage : std::uint8_t { idle, attack, decay, sustain, release };
enum class SynthParameter : std::uint32_t {
    level,
    unison,
    detuneCents,
    stereoWidth,
    attackMs,
    decayMs,
    sustain,
    releaseMs,
    subLevel,
    subOctaves,
    oscillator2Level,
    waveform,
    oscillator2Waveform,
    pitchEnvSemitones,
    pitchEnvDecayMs,
};

struct SynthParameters {
    float level{0.72F};
    std::uint8_t unison{7};
    float detuneCents{22.0F};
    float stereoWidth{0.82F};
    float attackMs{24.0F};
    float decayMs{180.0F};
    float sustain{0.78F};
    float releaseMs{420.0F};
    float subLevel{0.28F};
    float subOctaves{1.0F};
    float pitchEnvSemitones{0.0F};
    float pitchEnvDecayMs{120.0F};
    float oscillator2Level{0.22F};
    SynthWaveform waveform{SynthWaveform::saw};
    SynthWaveform oscillator2Waveform{SynthWaveform::saw};
};

struct SynthConfig {
    double sampleRate{48000.0};
    std::uint32_t maxVoices{16};
    std::uint64_t seed{0xD1A1515EEDULL};
};

struct SynthVoiceInfo {
    NoteToken token{};
    std::uint8_t midiNote{};
    float frequencyHz{};
    float envelope{};
    float outputPeak{};
    float phase{};
    SynthEnvelopeStage stage{SynthEnvelopeStage::idle};
    bool active{};
    bool keyDown{};
    bool sustained{};
};

struct SynthInspection {
    std::uint32_t activeVoices{};
    std::uint32_t releasingVoices{};
    std::uint32_t heldVoices{};
    float outputPeak{};
    float subPeak{};
    std::uint64_t renderedFrames{};
    std::uint64_t stolenVoices{};
    bool nonFiniteOutputSeen{};
};

// Fixed-capacity, per-instance polyphonic instrument. All storage is owned by the
// object; prepare/configuration and rendering perform no dynamic allocation.
class Synthesizer final {
public:
    explicit Synthesizer(const SynthConfig& config = {}) noexcept;

    // Reconfigures sample rate/polyphony and deterministically clears runtime state.
    // Returns false for an invalid sample rate or voice count.
    [[nodiscard]] bool prepare(const SynthConfig& config) noexcept;
    void setParameters(const SynthParameters& parameters) noexcept;
    [[nodiscard]] SynthParameters parameters() const noexcept;
    void setParameter(SynthParameter parameter, double value) noexcept;
    [[nodiscard]] double parameter(SynthParameter parameter) const noexcept;

    // token identifies one scheduled note lifetime; equal tokens retrigger in place.
    void noteOn(NoteToken token, std::uint8_t midiNote, float velocity) noexcept;
    void noteOff(NoteToken token) noexcept;
    void setSustainPedal(bool down) noexcept;
    void allNotesOff(bool immediate = false) noexcept;

    void reset() noexcept;
    // Overwrites output[0..frames); accepts arbitrary block sizes.
    void render(Stereo* output, std::uint32_t frames) noexcept;
    [[nodiscard]] Stereo renderSample() noexcept;

    [[nodiscard]] SynthInspection inspect() const noexcept;
    // Copies exact runtime state when sample rate and voice capacity match; otherwise no-op.
    void copy_state_from(const Synthesizer& other) noexcept;
    [[nodiscard]] SynthVoiceInfo inspectVoice(std::size_t index) const noexcept;
    [[nodiscard]] std::uint32_t maxVoices() const noexcept { return maxVoices_; }

private:
    struct Voice {
        NoteToken token{};
        std::uint8_t midiNote{};
        float velocity{};
        float frequencyHz{};
        float envelope{};
        float attackStep{};
        float decayStep{};
        float releaseStep{};
        float outputPeak{};
        std::uint64_t age{};
        std::array<std::array<float, kSynthMaxUnison>, 2> phase{};
        std::array<std::array<float, kSynthMaxUnison>, 2> increment{};
        std::array<std::array<std::uint64_t, kSynthMaxUnison>, 2> noiseState{};
        std::array<std::array<float, kSynthMaxUnison>, 2> triangle{};
        float pitchEnvSemitones{};
        float pitchEnvDecayStep{};
        float pitchEnv{};
        float subPhase{};
        float subIncrement{};
        SynthEnvelopeStage stage{SynthEnvelopeStage::idle};
        bool active{};
        bool keyDown{};
        bool sustained{};
    };

    [[nodiscard]] static float sanitize(float value, float low, float high, float fallback) noexcept;
    void refreshOscillatorRatios() noexcept;
    void startVoice(Voice& voice, NoteToken token, std::uint8_t midiNote, float velocity) noexcept;
    void releaseVoice(Voice& voice) noexcept;
    [[nodiscard]] Stereo renderFrame() noexcept;
    [[nodiscard]] Stereo renderVoice(Voice& voice) noexcept;

    std::array<Voice, kSynthMaxVoices> voices_{};
    std::array<float, kSynthMaxUnison> detuneRatios_{};
    std::array<float, kSynthMaxUnison> panLeft_{};
    float unisonGain_{1.0F};
    std::array<float, kSynthMaxUnison> panRight_{};
    SynthParameters parameters_{};
    double sampleRate_{48000.0};
    std::uint32_t maxVoices_{16};
    std::uint64_t seed_{0xD1A1515EEDULL};
    std::uint64_t ageCounter_{};
    std::uint64_t renderedFrames_{};
    std::uint64_t stolenVoices_{};
    float outputPeak_{};
    float subPeak_{};
    bool sustainPedalDown_{};
    bool nonFiniteOutputSeen_{};
};

[[nodiscard]] std::span<const ParamSpec> synthParameterSpecs() noexcept;

} // namespace divisi
