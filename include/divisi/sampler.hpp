#pragma once

#include <divisi/model.hpp>
#include <divisi/types.hpp>
#include <divisi/effects.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <span>

namespace divisi {

using NoteToken = std::uint64_t;

inline constexpr std::size_t kSamplerMaxVoices = 32;
inline constexpr std::size_t kSamplerMaxSlices = 128;
inline constexpr std::size_t kDrumRackKeys = 128;
inline constexpr std::size_t kSamplerMidiChannels = 16;
inline constexpr std::uint8_t kDrumChainOutput = 0;

enum class SamplerEnvelopeStage : std::uint8_t { idle, attack, decay, sustain, release };

/// Immutable decoded PCM in its original sample-rate/frame domain.
struct SampleData {
    const Stereo* samples{};
    std::uint64_t frames{};
    std::uint32_t sampleRate{};
};

/// A source-frame slice. endFrame and loopEndFrame are exclusive.
struct SamplerSlice {
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    std::uint64_t loopStartFrame{};
    std::uint64_t loopEndFrame{};
    std::uint8_t rootKey{60};
    std::uint64_t fadeInFrames{};
    std::uint64_t fadeOutFrames{};
    float tuningCents{};
    bool loop{false};
    float gain{1.0F};
    float attackMs{0.0F};
    float decayMs{0.0F};
    float sustain{1.0F};
    float releaseMs{30.0F};
    float pitchEnvSemitones{0.0F};
    float pitchEnvDecayMs{120.0F};
};

struct SamplerConfig {
    double sampleRate{48'000.0};
    std::uint32_t maxVoices{16};
};

struct SamplerParameters {
    float level{1.0F};
    float velocitySensitivity{1.0F};
};

enum class SamplerParameter : std::uint32_t { level, velocitySensitivity };

struct SamplerVoiceInfo {
    NoteToken token{};
    std::uint8_t midiChannel{};
    std::uint8_t midiNote{};
    std::uint16_t sliceIndex{};
    double sourcePosition{};
    float envelope{};
    float velocity{};
    std::uint8_t chokeGroup{};
    std::uint8_t outputIndex{kDrumChainOutput};
    SamplerEnvelopeStage stage{SamplerEnvelopeStage::idle};
    bool active{};
    bool keyDown{};
    bool sustained{};
};

struct SamplerInspection {
    std::uint32_t activeVoices{};
    std::uint32_t releasingVoices{};
    std::uint32_t heldVoices{};
    float outputPeak{};
    std::uint64_t renderedFrames{};
    std::uint64_t stolenVoices{};
    bool nonFiniteOutputSeen{};
};

/// Allocation-free, fixed-capacity sampler. PCM lifetime is owned by the caller.
class Sampler final : private EffectFaultStatus {
public:
    /// Consume a one-shot DSP fault report; inspect() fault flags remain sticky.
    [[nodiscard]] EffectFaultCode consume_fault_code() noexcept {
        return EffectFaultStatus::consume_fault_code();
    }
    explicit Sampler(const SamplerConfig& config = {}) noexcept;

    [[nodiscard]] bool prepare(const SamplerConfig& config) noexcept;
    [[nodiscard]] bool setSlice(std::uint16_t index, SampleData data, const SamplerSlice& slice) noexcept;
    void clearSlice(std::uint16_t index) noexcept;
    void setParameters(const SamplerParameters& parameters) noexcept;
    [[nodiscard]] SamplerParameters parameters() const noexcept { return parameters_; }
    void setParameter(SamplerParameter parameter, double value) noexcept;
    [[nodiscard]] double parameter(SamplerParameter parameter) const noexcept;

    /// Channels are zero-based (0..15); legacy note-on uses channel 0 while legacy off/pedal/panic are global.
    void noteOn(NoteToken token, std::uint8_t midiNote, float velocity,
                std::uint16_t sliceIndex = 0,
                std::uint8_t sourceSlot = kUnspecifiedMidiSourceSlot) noexcept;
    void noteOn(std::uint8_t midiChannel, NoteToken token, std::uint8_t midiNote,
                float velocity, std::uint16_t sliceIndex = 0,
                std::uint8_t sourceSlot = kUnspecifiedMidiSourceSlot) noexcept;
    void noteOff(NoteToken token) noexcept;
    /// CC123 and ordinary note-off release gated voices but intentionally let
    /// one-shot voices play through; CC120 hard-stops the selected channel/source.
    [[nodiscard]] bool set_channel_control(std::uint8_t channel, MidiControlKind kind,
                                           std::uint8_t controller, std::uint16_t value,
                                           bool performanceSource,
                                           bool resetSustainOnControllerReset = true,
                                           std::uint8_t sourceSlot = kUnspecifiedMidiSourceSlot) noexcept;
    void latch_tail_controls() noexcept;
    void noteOff(NoteToken token, std::uint8_t midiChannel) noexcept;
    void setSustainPedal(bool down) noexcept;
    void setSustainPedal(std::uint8_t midiChannel, bool down) noexcept;
    void allNotesOff(bool immediate = false) noexcept;
    void allNotesOff(std::uint8_t midiChannel, bool immediate = false) noexcept;
    void reset() noexcept;

    /// Overwrites output[0..frames); accepts arbitrary block sizes.
    void render(Stereo* output, std::uint32_t frames) noexcept;
    [[nodiscard]] Stereo renderSample() noexcept;
    [[nodiscard]] SamplerInspection inspect() const noexcept;
    [[nodiscard]] SamplerVoiceInfo inspectVoice(std::size_t index) const noexcept;
    /// Copies configuration, slice bindings and exact runtime state when compatible.
    void copy_state_from(const Sampler& other) noexcept;
    [[nodiscard]] bool getSlice(std::uint16_t index, SampleData& data,
                                SamplerSlice& slice) const noexcept;
    [[nodiscard]] std::uint32_t maxVoices() const noexcept { return maxVoices_; }
    [[nodiscard]] double sampleRate() const noexcept { return sampleRate_; }

private:
    friend class DrumRack;
    void setSustainPedal(std::uint8_t midiChannel, bool down,
                         bool performanceSource) noexcept;
    void clear_channel_controls() noexcept { channelControls_ = {}; }
    struct ChannelControlState {
        std::array<std::uint16_t, 128> controllerValues{};
        std::array<bool, 128> controllerSet{};
        std::uint16_t pitchBend{8192};
        float volume{1.0F};
        float expression{1.0F};
        float pan{};
        bool pitchBendSet{};
        bool volumeSet{};
        bool expressionSet{};
        bool panSet{};
    };
    struct SliceBinding { SampleData data{}; SamplerSlice slice{}; bool valid{}; };
    struct Voice {
        NoteToken token{};
        std::uint8_t midiChannel{};
        std::uint8_t midiNote{};
        std::uint16_t sliceIndex{};
        double position{};
        double velocity{};
        float envelope{};
        float releaseStep{};
        float peak{};
        double playedSourceFrames{};
        double pitchEnvelope{1.0};
        SampleData data{};
        SamplerSlice slice{};
        std::uint64_t age{};
        std::uint32_t envelopeRemaining{};
        std::uint32_t pitchEnvelopeRemaining{};
        std::uint8_t chokeGroup{};
        std::uint8_t outputIndex{kDrumChainOutput};
        std::uint8_t sourceSlot{kUnspecifiedMidiSourceSlot};
        SamplerEnvelopeStage stage{SamplerEnvelopeStage::idle};
        bool active{};
        bool keyDown{};
        bool sustained{};
        bool oneShot{};
        bool performanceSource{};
        float latchedPitchBendSemitones{};
        float latchedChannelGain{1.0F};
        float latchedPan{};
        bool tailControlsLatched{};
    };

    void noteOnRouted(std::uint8_t midiChannel, NoteToken token, std::uint8_t midiNote,
                      float velocity, std::uint16_t sliceIndex, std::uint8_t chokeGroup,
                      std::uint8_t outputIndex, bool oneShot,
                      std::uint8_t sourceSlot) noexcept;
    void releaseChannel(std::uint8_t midiChannel, bool immediate) noexcept;
    void noteOffInternal(NoteToken token, std::uint8_t midiChannel,
                         bool channelSpecific) noexcept;
    void setSustainPedal(std::uint8_t midiChannel, bool down, bool performanceSource,
                         std::uint8_t sourceSlot) noexcept;
    void choke(std::uint8_t group) noexcept;
    void renderLanes(Stereo* laneOutputs, std::size_t laneCount,
                     std::uint32_t frames, bool add) noexcept;
    void renderRouted(Stereo* chainOutput, std::span<Stereo*> independentOutputs,
                      std::uint32_t frames) noexcept;
    void releaseVoice(Voice& voice, bool chokeRelease = false) noexcept;
    [[nodiscard]] Stereo renderFrame() noexcept;
    [[nodiscard]] Stereo renderVoice(Voice& voice) noexcept;
    [[nodiscard]] bool validSlice(SampleData data, const SamplerSlice& slice) const noexcept;

    std::array<SliceBinding, kSamplerMaxSlices> slices_{};
    std::array<Voice, kSamplerMaxVoices> voices_{};
    SamplerParameters parameters_{};
    double sampleRate_{48'000.0};
    std::uint32_t maxVoices_{16};
    std::uint64_t ageCounter_{};
    std::uint64_t renderedFrames_{};
    std::uint64_t stolenVoices_{};
    float outputPeak_{};
    std::array<std::array<std::array<bool, kSamplerMidiChannels>,
                          kMidiSourceSlotCount + 1U>, 2> sustainPedalDown_{};
    std::array<std::array<ChannelControlState, kSamplerMidiChannels>, 2> channelControls_{};
    bool nonFiniteOutputSeen_{};
};

struct DrumPad {
    std::uint8_t midiKey{};
    std::uint8_t chokeGroup{}; // zero disables choking
    std::uint8_t outputIndex{kDrumChainOutput}; // 0 is chain; 1+ index independent lanes
    std::uint16_t sliceIndex{};
    bool oneShot{true};
};

/// Fixed key-mapped drum rack. Routed pads are sent only to their lane, never also dry.
class DrumRack final {
public:
    explicit DrumRack(const SamplerConfig& config = {}) noexcept : sampler_(config) {}
    [[nodiscard]] bool prepare(const SamplerConfig& config) noexcept { return sampler_.prepare(config); }
    /// In sampler mode, exact pad keys win and other keys use the nearest mapped pad.
    /// Drum racks remain exact-key and one-shot behavior is unchanged.
    void setChromatic(bool enabled) noexcept {
        if (chromatic_ && !enabled) sampler_.clear_channel_controls();
        chromatic_ = enabled;
    }
    [[nodiscard]] bool setPad(const DrumPad& pad, SampleData data, const SamplerSlice& slice) noexcept;
    void clearPad(std::uint8_t midiKey) noexcept;
    [[nodiscard]] bool hasPad(std::uint8_t midiKey) const noexcept;
    [[nodiscard]] bool getPad(std::uint8_t midiKey, DrumPad& pad) const noexcept;
    void setParameters(const SamplerParameters& parameters) noexcept { sampler_.setParameters(parameters); }
    [[nodiscard]] SamplerParameters parameters() const noexcept { return sampler_.parameters(); }
    void setParameter(SamplerParameter parameter, double value) noexcept {
        sampler_.setParameter(parameter, value);
    }
    [[nodiscard]] double parameter(SamplerParameter parameter) const noexcept {
        return sampler_.parameter(parameter);
    }
    void noteOn(NoteToken token, std::uint8_t midiKey, float velocity) noexcept;
    void noteOn(std::uint8_t midiChannel, NoteToken token, std::uint8_t midiKey,
                float velocity,
                std::uint8_t sourceSlot = kUnspecifiedMidiSourceSlot) noexcept;
    void noteOff(NoteToken token) noexcept { sampler_.noteOff(token); }
    void noteOff(NoteToken token, std::uint8_t midiChannel) noexcept {
        sampler_.noteOff(token, midiChannel);
    }
    void setSustainPedal(bool down) noexcept { sampler_.setSustainPedal(down); }
    void setSustainPedal(std::uint8_t midiChannel, bool down) noexcept {
        sampler_.setSustainPedal(midiChannel, down);
    }
    void allNotesOff(bool immediate = false) noexcept { sampler_.allNotesOff(immediate); }
    void allNotesOff(std::uint8_t midiChannel, bool immediate = false) noexcept {
        sampler_.allNotesOff(midiChannel, immediate);
    }
    void reset() noexcept { sampler_.reset(); }
    [[nodiscard]] bool set_channel_control(std::uint8_t channel, MidiControlKind kind,
                                           std::uint8_t controller, std::uint16_t value,
                                           bool performanceSource,
                                           bool resetSustainOnControllerReset = true,
                                           std::uint8_t sourceSlot = kUnspecifiedMidiSourceSlot) noexcept {
        const bool pedalControl = kind == MidiControlKind::controlChange &&
            (controller == 64U || controller == 120U || controller == 121U ||
             controller == 123U);
        return (chromatic_ || pedalControl) && sampler_.set_channel_control(
            channel, kind, controller, value, performanceSource,
            resetSustainOnControllerReset, sourceSlot);
    }
    void latch_tail_controls() noexcept { sampler_.latch_tail_controls(); }
    /// Overwrites chain/lane outputs. Missing routed lane falls back to chain exactly once.
    void render(Stereo* chainOutput, std::span<Stereo*> independentOutputs,
                std::uint32_t frames) noexcept;
    /// Adds one rendered frame to caller-owned lanes; lane 0 is chain.
    void renderSample(std::span<Stereo> laneOutputs) noexcept;
    [[nodiscard]] Stereo renderSample() noexcept;
    [[nodiscard]] SamplerInspection inspect() const noexcept { return sampler_.inspect(); }
    [[nodiscard]] SamplerVoiceInfo inspectVoice(std::size_t index) const noexcept {
        return sampler_.inspectVoice(index);
    }
    void copy_state_from(const DrumRack& other) noexcept;
    [[nodiscard]] std::uint32_t maxVoices() const noexcept { return sampler_.maxVoices(); }
    [[nodiscard]] double sampleRate() const noexcept { return sampler_.sampleRate(); }
    [[nodiscard]] EffectFaultCode consume_fault_code() noexcept {
        return sampler_.consume_fault_code();
    }

private:
    struct PadBinding { DrumPad pad{}; bool valid{}; };
    Sampler sampler_{};
    std::array<PadBinding, kDrumRackKeys> pads_{};
    bool chromatic_{};
};

[[nodiscard]] std::span<const ParamSpec> samplerParameterSpecs() noexcept;
[[nodiscard]] bool sampler_parameter_id(std::string_view key, SamplerParameter& parameter) noexcept;
[[nodiscard]] std::string_view sampler_parameter_key(SamplerParameter parameter) noexcept;

} // namespace divisi
