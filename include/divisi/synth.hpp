#pragma once

#include <divisi/effects.hpp>
#include <divisi/model.hpp>
#include <divisi/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace divisi {

using NoteToken = std::uint64_t;

inline constexpr std::size_t kSynthMaxVoices = 32;
inline constexpr std::size_t kSynthMaxUnison = 16;
inline constexpr std::size_t kSynthMaxWavetables = 16;
inline constexpr std::size_t kSynthMaxWavetableLevels = 16;
inline constexpr std::size_t kSynthPanTableSize = 1025;

// Numeric values are stable for device-local waveform parameters.
enum class SynthWaveform : std::uint8_t { sine, triangle, saw, square, noise, wavetable };
enum class SynthEnvelopeStage : std::uint8_t { idle, attack, decay, sustain, release };
enum class SynthDetuneDistribution : std::uint8_t { linear, centerWeighted, random };
enum class SynthPlayMode : std::uint8_t { polyphonic, mono, legato };
enum class SynthLfoWaveform : std::uint8_t { sine, triangle, saw, square };
enum class SynthModScope : std::uint8_t { per_note, global };
enum class SynthModSource : std::uint16_t {
    env1 = 0x0101, env2 = 0x0102,
    lfo1 = 0x0201, lfo2 = 0x0202,
    voiceLfo1 = 0x0211, voiceLfo2 = 0x0212,
    velocity = 0x0301, keytrack = 0x0302, pressure = 0x0303, timbre = 0x0304,
    macro1 = 0x0401, macro2 = 0x0402, macro3 = 0x0403, macro4 = 0x0404,
    macro5 = 0x0405, macro6 = 0x0406, macro7 = 0x0407, macro8 = 0x0408,
};
enum class SynthModDestination : std::uint8_t {
    pitchSemitones, filterCutoffOctaves, oscillator1Level, oscillator2Level, stereoWidth
};
inline constexpr std::size_t kSynthModSourceCount = 18;
inline constexpr std::size_t kSynthModDestinationCount = 5;

enum class SynthParameter : std::uint32_t {
    level = 0, unison = 1, detuneCents = 2, stereoWidth = 3, attackMs = 4,
    decayMs = 5, sustain = 6, releaseMs = 7, subLevel = 8, subOctaves = 9,
    oscillator2Level = 10, waveform = 11, oscillator2Waveform = 12,
    pitchEnvSemitones = 13, pitchEnvDecayMs = 14,
    oscillator1Level = 15, oscillator1Pan = 16, oscillator1PhaseStart = 17,
    oscillator1PhaseRandom = 18, oscillator1PhaseRetrigger = 19,
    oscillator1VolumeSpread = 20, oscillator1DetuneDistribution = 21,
    oscillator1DriftCents = 22, oscillator1DriftHz = 23, wavetableIndex = 24,
    oscillator2Unison = 25, oscillator2DetuneCents = 26, oscillator2StereoWidth = 27,
    oscillator2Pan = 28, oscillator2PhaseStart = 29, oscillator2PhaseRandom = 30,
    oscillator2PhaseRetrigger = 31, oscillator2VolumeSpread = 32,
    oscillator2DetuneDistribution = 33, oscillator2DriftCents = 34,
    oscillator2DriftHz = 35, oscillator2WavetableIndex = 36,
    envelope2AttackMs = 37, envelope2DecayMs = 38, envelope2Sustain = 39,
    envelope2ReleaseMs = 40,
    lfo1RateHz = 41, lfo1TempoSync = 42, lfo1PeriodBeats = 43,
    lfo1Waveform = 44, lfo1VoiceSync = 45,
    lfo2RateHz = 46, lfo2TempoSync = 47, lfo2PeriodBeats = 48,
    lfo2Waveform = 49, lfo2VoiceSync = 50,
    filterEnabled = 51, filterCutoffHz = 52, filterResonance = 53,
    filterMode = 54, filterDriveDb = 55, filterOversample = 56,
    subEnabled = 57, subBypassFilter = 58,
    playMode = 59, glideMs = 60, pitchBendRange = 61,
    macro1 = 62, macro2 = 63, macro3 = 64, macro4 = 65,
    macro5 = 66, macro6 = 67, macro7 = 68, macro8 = 69,
    wavetableIndexBase = 0x1000,
    modulationDepthBase = 0x2000,
};

struct SynthModulationSourceSpec {
    SynthModSource id{SynthModSource::env1};
    std::string_view key;
    std::string_view name;
    std::string_view unit;
    double min{};
    double max{1.0};
    double defaultValue{};
    SynthModScope scope{SynthModScope::per_note};
};

struct SynthWavetableLevel {
    std::span<const float> samples; // exactly one periodic cycle
    std::uint32_t maxHarmonic{}; // pre-bandlimited highest harmonic, descending by level
};
struct SynthWavetableView {
    std::span<const SynthWavetableLevel> levels;
};

struct SynthLfoParameters {
    float rateHz{1.0F};
    bool tempoSync{};
    float periodBeats{1.0F};
    SynthLfoWaveform waveform{SynthLfoWaveform::sine};
    bool voiceSync{};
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
    // P1 fields above retain their exact keys/defaults. P2 controls are additive.
    float oscillator1Level{1.0F};
    float oscillator1Pan{};
    float oscillator1PhaseStart{};
    bool oscillator1PhaseRandom{true};
    bool oscillator1PhaseRetrigger{true};
    float oscillator1VolumeSpread{};
    SynthDetuneDistribution oscillator1DetuneDistribution{SynthDetuneDistribution::linear};
    float oscillator1DriftCents{};
    float oscillator1DriftHz{0.25F};
    std::uint8_t wavetableIndex{};
    std::uint8_t oscillator2Unison{7};
    float oscillator2DetuneCents{22.0F};
    float oscillator2StereoWidth{0.82F};
    float oscillator2Pan{};
    float oscillator2PhaseStart{};
    bool oscillator2PhaseRandom{true};
    bool oscillator2PhaseRetrigger{true};
    float oscillator2VolumeSpread{};
    SynthDetuneDistribution oscillator2DetuneDistribution{SynthDetuneDistribution::linear};
    float oscillator2DriftCents{};
    float oscillator2DriftHz{0.25F};
    std::uint8_t oscillator2WavetableIndex{};
    float envelope2AttackMs{};
    float envelope2DecayMs{};
    float envelope2Sustain{};
    float envelope2ReleaseMs{200.0F};
    std::array<SynthLfoParameters, 2> lfo{};
    bool filterEnabled{};
    float filterCutoffHz{12000.0F};
    float filterResonance{0.70710678F};
    FilterMode filterMode{FilterMode::low_pass};
    float filterDriveDb{};
    bool filterOversample{};
    bool subEnabled{true};
    bool subBypassFilter{true};
    SynthPlayMode playMode{SynthPlayMode::polyphonic};
    float glideMs{};
    float pitchBendRange{2.0F};
    std::array<float, 8> macros{0.5F, 0.5F, 0.5F, 0.5F, 0.5F, 0.5F, 0.5F, 0.5F};
    std::array<std::array<float, kSynthModDestinationCount>, kSynthModSourceCount> modulationDepths{};

};
struct SynthConfig {
    double sampleRate{48000.0};
    std::uint32_t maxVoices{16};
    std::uint64_t seed{0xD1A1515EEDULL};
};

struct SynthVoiceInfo {
    NoteToken token{};
    std::uint8_t midiNote{};
    std::uint32_t channel{};
    float frequencyHz{};
    float targetFrequencyHz{};
    float envelope{};
    float envelope2{};
    float outputPeak{};
    float phase{};
    float pressure{};
    float timbre{};
    float effectiveCutoffHz{};
    float filterInputPeak{};
    float filterOutputPeak{};
    Stereo oscillator1Tap{};
    Stereo oscillator2Tap{};
    Stereo subTap{};
    Stereo filterInputTap{};
    Stereo filterOutputTap{};
    std::array<float, kSynthModSourceCount> modulationSources{};
    std::array<float, kSynthModDestinationCount> modulationContributions{};
    SynthEnvelopeStage stage{SynthEnvelopeStage::idle};
    SynthEnvelopeStage stage2{SynthEnvelopeStage::idle};
    bool active{};
    bool keyDown{};
    bool sustained{};
    // Oscillator phases are indexed [bank][unison lane]; phase remains the bank-0/lane-0 alias.
    std::array<std::array<float, kSynthMaxUnison>, 2> oscillatorPhases{};
    float subPhase{};
    std::array<float, 2> voiceLfoPhases{};
    // Latest post-voice-processing stereo sample, before polyphonic summing; valid only with taps enabled.
    Stereo voiceOutputTap{};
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
    bool faulted{};
    std::array<float, 2> globalLfo{};
};

// Fixed-capacity, per-instance polyphonic instrument. All storage is owned by the
// object; prepare/configuration and rendering perform no dynamic allocation.
class Synthesizer final : private EffectFaultStatus {
public:
    /// Consume a one-shot DSP fault report; inspect() fault flags remain sticky.
    [[nodiscard]] EffectFaultCode consume_fault_code() noexcept {
        return EffectFaultStatus::consume_fault_code();
    }
    explicit Synthesizer(const SynthConfig& config = {}) noexcept;

    // Reconfigures sample rate/polyphony and deterministically clears runtime state.
    // Returns false for an invalid sample rate or voice count.
    [[nodiscard]] bool prepare(const SynthConfig& config) noexcept;
    void setParameters(const SynthParameters& parameters) noexcept;
    // Use the v1 source mapping when loading serialized legacy synth algorithms.
    void set_legacy_bipolar_modulation(bool enabled) noexcept { legacyBipolarModulation_ = enabled; }
    [[nodiscard]] SynthParameters parameters() const noexcept;
    void setParameter(SynthParameter parameter, double value) noexcept;
    [[nodiscard]] double parameter(SynthParameter parameter) const noexcept;

    // token identifies one note lifetime; same-token retrigger remains deterministic.
    void noteOn(NoteToken token, std::uint8_t midiNote, float velocity) noexcept;
    void noteOn(std::uint8_t channel, NoteToken token, std::uint8_t midiNote, float velocity,
                std::uint8_t sourceSlot = kUnspecifiedMidiSourceSlot) noexcept;
    // Explicit arrangement seed is independent of runtime token and instrument seed.
    void noteOnWithSeed(std::uint8_t channel, NoteToken token, std::uint8_t midiNote,
                        float velocity, std::uint64_t stableSeed,
                        std::uint8_t sourceSlot = kUnspecifiedMidiSourceSlot) noexcept;
    void noteOff(NoteToken token) noexcept;
    void noteOff(NoteToken token, std::uint8_t channel) noexcept;
    void setSustainPedal(bool down) noexcept;
    void set_sustain_pedal(std::uint8_t channel, bool down) noexcept;
    void allNotesOff(bool immediate = false) noexcept;
    void all_notes_off(std::uint8_t channel, bool immediate = false) noexcept;
    void set_note_expression(NoteToken token, float pitchCents, float pressure, float timbre) noexcept;
    [[nodiscard]] bool set_channel_control(std::uint8_t channel, MidiControlKind kind,
                                           std::uint8_t controller, std::uint16_t value,
                                           bool performanceSource,
                                           bool resetSustainOnControllerReset = true,
                                           std::uint8_t sourceSlot = kUnspecifiedMidiSourceSlot) noexcept;
    void latch_tail_controls() noexcept;
    void set_sync_context(double bpm, double quarterNotePosition) noexcept;
    void set_macro(std::size_t index, float value) noexcept;
    [[nodiscard]] float modulation_source_value(SynthModSource source, NoteToken token = 0) const noexcept;
    [[nodiscard]] bool bind_wavetable(std::uint8_t slot, const SynthWavetableView& view) noexcept;
    void enable_taps(bool enabled) noexcept;

    void reset() noexcept;
    // Overwrites output[0..frames); accepts arbitrary block sizes.
    void render(Stereo* output, std::uint32_t frames) noexcept;
    [[nodiscard]] Stereo renderSample() noexcept;

    [[nodiscard]] SynthInspection inspect() const noexcept;
    // Copies exact runtime state when sample rate and voice capacity match; otherwise no-op.
    void copy_state_from(const Synthesizer& other) noexcept;
    // Preflight/merge active voices selected by (token & mask) == value, replacing only that namespace.
    // Compatible polyphonic state only; never copies SynthParameters or replaces other target voices.
    // Both instances must be quiescent (no concurrent render/events); no locks or allocation are used.
    [[nodiscard]] bool can_copy_performance_voices_from(
        const Synthesizer& source, NoteToken tokenMask, NoteToken tokenValue) const noexcept;
    // Same preflight as above; false is atomic (no state mutation).
    [[nodiscard]] bool copy_performance_voices_from(
        const Synthesizer& source, NoteToken tokenMask, NoteToken tokenValue) noexcept;
    [[nodiscard]] SynthVoiceInfo inspectVoice(std::size_t index) const noexcept;
    [[nodiscard]] std::uint32_t maxVoices() const noexcept { return maxVoices_; }
    [[nodiscard]] double sampleRate() const noexcept { return sampleRate_; }

private:
    struct ChannelControlState {
        std::array<std::uint16_t, 128> controllerValues{};
        std::array<bool, 128> controllerSet{};
        std::uint16_t pitchBend{8192};
        float volume{1.0F};
        float expression{1.0F};
        float pan{};
        float timbre{};
        float macro1{};
        bool pitchBendSet{};
        bool volumeSet{};
        bool expressionSet{};
        bool panSet{};
        bool timbreSet{};
        bool macro1Set{};
        [[nodiscard]] bool has_same_sound_controls(const ChannelControlState& other) const noexcept {
            return pitchBendSet == other.pitchBendSet && pitchBend == other.pitchBend &&
                volumeSet == other.volumeSet && volume == other.volume &&
                expressionSet == other.expressionSet && expression == other.expression &&
                panSet == other.panSet && pan == other.pan &&
                timbreSet == other.timbreSet && timbre == other.timbre &&
                macro1Set == other.macro1Set && macro1 == other.macro1;
        }
    };
    struct Voice {
        NoteToken token{};
        std::uint32_t channel{};
        bool performanceSource{};
        std::uint8_t sourceSlot{kUnspecifiedMidiSourceSlot};
        std::uint8_t midiNote{};
        float velocity{};
        std::uint64_t deterministicSeed{};
        bool explicitSeed{};
        float frequencyHz{};
        float targetFrequencyHz{};
        float glideStep{};
        std::uint64_t glideSamples{};
        float envelope{};
        float attackStep{};
        float decayStep{};
        float releaseStep{};
        float envelope2{};
        float attack2Step{};
        float decay2Step{};
        float release2Step{};
        float pitchEnvSemitones{};
        float pitchEnvDecayStep{};
        float pitchEnv{};
        float expressionPitchCents{};
        float pressure{};
        float timbre{};
        float latchedPitchBendSemitones{};
        float latchedChannelGain{1.0F};
        float latchedPan{};
        float latchedTimbre{};
        float latchedMacro1{};
        bool latchedMacro1Set{};
        bool tailControlsLatched{};
        float outputPeak{};
        std::uint64_t age{};
        std::array<std::array<float, kSynthMaxUnison>, 2> phase{};
        std::array<std::array<float, kSynthMaxUnison>, 2> increment{};
        std::array<std::array<float, kSynthMaxUnison>, 2> driftPhase{};
        std::array<std::array<std::uint64_t, kSynthMaxUnison>, 2> noiseState{};
        std::array<std::array<float, kSynthMaxUnison>, 2> triangle{};
        std::array<float, 2> voiceLfoPhase{};
        float subPhase{};
        float subIncrement{};
        Stereo oscillator1Tap{};
        Stereo oscillator2Tap{};
        Stereo subTap{};
        Stereo filterInputTap{};
        Stereo filterOutputTap{};
        Stereo voiceOutputTap{};
        std::array<float, kSynthModSourceCount> modulationSources{};
        std::array<float, kSynthModDestinationCount> modulationContributions{};
        SynthEnvelopeStage stage{SynthEnvelopeStage::idle};
        SynthEnvelopeStage stage2{SynthEnvelopeStage::idle};
        Filter filter{};
        bool active{};
        bool keyDown{};
        bool sustained{};
    };
    struct MonoNote {
        NoteToken token{};
        std::uint8_t channel{};
        std::uint8_t midiNote{};
        float velocity{};
        float pitchCents{};
        float pressureValue{};
        float timbreValue{};
        bool keyDown{};
        std::uint64_t deterministicSeed{};
        bool explicitSeed{};
        bool sustained{};
        bool performanceSource{};
        std::uint8_t sourceSlot{kUnspecifiedMidiSourceSlot};
    };

    [[nodiscard]] static float sanitize(float value, float low, float high, float fallback) noexcept;
    void set_sustain_pedal(std::uint8_t channel, bool down, bool performanceSource,
                           std::uint8_t sourceSlot) noexcept;
    void refreshOscillatorRatios() noexcept;
    void noteOnImpl(std::uint8_t channel, NoteToken token, std::uint8_t midiNote,
                    float velocity, std::uint64_t stableSeed, bool explicitSeed,
                    std::uint8_t sourceSlot) noexcept;
    void startVoice(Voice& voice, NoteToken token, std::uint8_t midiNote, float velocity,
                    std::uint8_t channel, std::uint64_t stableSeed, bool explicitSeed,
                    std::uint8_t sourceSlot) noexcept;
    void retargetVoice(Voice& voice, NoteToken token, std::uint8_t midiNote, float velocity,
                       std::uint8_t channel, bool legato, std::uint64_t stableSeed,
                       bool explicitSeed, std::uint8_t sourceSlot) noexcept;
    void releaseVoice(Voice& voice) noexcept;
    [[nodiscard]] float sampleWavetable(std::size_t bank, float phase, float increment) const noexcept;
    void releaseEnvelope(Voice& voice, bool second) noexcept;
    void updateMonoTop(bool retrigger) noexcept;
    void removeMonoNote(std::size_t index) noexcept;
    void isolateFaultedVoice(Voice& voice, bool& monoNoteRemoved) noexcept;
    void advanceLfos() noexcept;
    [[nodiscard]] float lfo_output(std::size_t index, float phase) const noexcept;
    [[nodiscard]] float lfo_phase_for(const Voice& voice, std::size_t index, bool perVoice) const noexcept;
    [[nodiscard]] Stereo renderFrame() noexcept;
    [[nodiscard]] Stereo renderVoice(Voice& voice, bool& monoNoteRemoved) noexcept;

    std::array<Voice, kSynthMaxVoices> voices_{};
    std::array<std::array<float, kSynthMaxUnison>, 2> detuneRatios_{};
    std::array<std::array<float, kSynthMaxUnison>, 2> panLeft_{};
    std::array<std::array<float, kSynthMaxUnison>, 2> lanePosition_{};
    std::array<std::array<float, kSynthMaxUnison>, 2> panRight_{};
    std::array<std::array<float, kSynthMaxUnison>, 2> laneGain_{};
    std::array<float, 2> unisonGain_{1.0F, 1.0F};
    std::array<Stereo, kSynthPanTableSize> panTable_{};
    bool panTableReady_{};
    std::array<std::array<SynthWavetableLevel, 16>, 16> wavetableLevels_{};
    std::array<std::uint8_t, 16> wavetableLevelCount_{};
    std::array<MonoNote, 256> monoNotes_{};
    std::size_t monoNoteCount_{};
    std::array<std::array<std::array<bool, 16>, kMidiSourceSlotCount + 1U>, 2>
        channelSustain_{};
    std::array<bool, 16> sharedChannelSustain_{}; // legacy channel pedal API affects both sources
    std::array<std::array<ChannelControlState, 16>, 2> channelControls_{};
    std::array<float, 2> globalLfoPhase_{};
    std::array<float, 2> globalLfoValue_{0.5F, 0.5F};
    double syncBpm_{120.0};
    double syncBeatPosition_{};
    SynthParameters parameters_{};
    bool legacyBipolarModulation_{};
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
    bool faulted_{};
    bool tapsEnabled_{};
};

[[nodiscard]] std::span<const ParamSpec> synthParameterSpecs() noexcept;
[[nodiscard]] bool synth_parameter_id(std::string_view key, SynthParameter& result) noexcept;
[[nodiscard]] std::string_view synth_parameter_key(SynthParameter parameter) noexcept;
[[nodiscard]] std::span<const SynthModulationSourceSpec> synth_modulation_source_specs() noexcept;
[[nodiscard]] std::span<const SynthModulationSourceSpec> synth_global_modulation_source_specs() noexcept;
[[nodiscard]] bool synth_modulation_source_id(std::string_view key, SynthModSource& result) noexcept;

} // namespace divisi
