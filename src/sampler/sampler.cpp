#include <divisi/sampler.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace divisi {
namespace {
constexpr NoteToken kPerformanceTokenBit = 1ULL << 63U;
constexpr double kMinimumRate = 8'000.0;
constexpr double kMaximumRate = 384'000.0;
constexpr double kMaxEnvelopeMs = 60'000.0;

[[nodiscard]] float finiteClamp(float value, float minimum, float maximum, float fallback) noexcept {
    return std::isfinite(value) ? std::clamp(value, minimum, maximum) : fallback;
}

[[nodiscard]] std::uint32_t envelopeFrames(float milliseconds, double sampleRate) noexcept {
    if (!(milliseconds > 0.0F) || !std::isfinite(milliseconds)) return 0;
    const double frames = std::round(static_cast<double>(milliseconds) * sampleRate * 0.001);
    if (frames < 1.0) return 1;
    return static_cast<std::uint32_t>(std::min(frames,
        static_cast<double>(std::numeric_limits<std::uint32_t>::max())));
}

[[nodiscard]] float maxMagnitude(Stereo sample) noexcept {
    return std::max(std::abs(sample.l), std::abs(sample.r));
}

[[nodiscard]] bool finite(Stereo sample) noexcept {
    return std::isfinite(sample.l) && std::isfinite(sample.r);
}

} // namespace

Sampler::Sampler(const SamplerConfig& config) noexcept {
    (void)prepare(config);
}

bool Sampler::prepare(const SamplerConfig& config) noexcept {
    if (!std::isfinite(config.sampleRate) || config.sampleRate < kMinimumRate ||
        config.sampleRate > kMaximumRate || config.maxVoices == 0 ||
        config.maxVoices > kSamplerMaxVoices) return false;
    sampleRate_ = config.sampleRate;
    maxVoices_ = config.maxVoices;
    reset();
    return true;
}

bool Sampler::validSlice(SampleData data, const SamplerSlice& slice) const noexcept {
    if (data.samples == nullptr || data.frames == 0 || data.sampleRate < kMinimumRate ||
        data.sampleRate > kMaximumRate || slice.startFrame >= slice.endFrame ||
        slice.endFrame > data.frames) return false;
    if (slice.loop && (slice.loopStartFrame < slice.startFrame ||
        slice.loopEndFrame > slice.endFrame || slice.loopStartFrame >= slice.loopEndFrame)) return false;
    return std::isfinite(slice.gain) && std::isfinite(slice.attackMs) &&
        std::isfinite(slice.decayMs) && std::isfinite(slice.sustain) &&
        std::isfinite(slice.releaseMs) && std::isfinite(slice.pitchEnvSemitones) &&
        std::isfinite(slice.pitchEnvDecayMs) && std::isfinite(slice.tuningCents);
}

bool Sampler::setSlice(std::uint16_t index, SampleData data, const SamplerSlice& requested) noexcept {
    if (index >= slices_.size() || !validSlice(data, requested)) return false;
    SamplerSlice slice = requested;
    const std::uint64_t length = slice.endFrame - slice.startFrame;
    slice.fadeInFrames = std::min(slice.fadeInFrames, length);
    slice.fadeOutFrames = std::min(slice.fadeOutFrames, length);
    slice.gain = finiteClamp(slice.gain, 0.0F, 8.0F, 1.0F);
    slice.tuningCents = finiteClamp(slice.tuningCents, -2'400.0F, 2'400.0F, 0.0F);
    slice.attackMs = finiteClamp(slice.attackMs, 0.0F, static_cast<float>(kMaxEnvelopeMs), 0.0F);
    slice.decayMs = finiteClamp(slice.decayMs, 0.0F, static_cast<float>(kMaxEnvelopeMs), 0.0F);
    slice.sustain = finiteClamp(slice.sustain, 0.0F, 1.0F, 1.0F);
    slice.releaseMs = finiteClamp(slice.releaseMs, 0.0F, static_cast<float>(kMaxEnvelopeMs), 30.0F);
    slice.pitchEnvSemitones = finiteClamp(slice.pitchEnvSemitones, -48.0F, 48.0F, 0.0F);
    slice.pitchEnvDecayMs = finiteClamp(slice.pitchEnvDecayMs, 0.0F, static_cast<float>(kMaxEnvelopeMs), 120.0F);
    slices_[index] = SliceBinding{data, slice, true};
    return true;
}

void Sampler::clearSlice(std::uint16_t index) noexcept {
    if (index < slices_.size()) slices_[index] = {};
}

bool Sampler::getSlice(std::uint16_t index, SampleData& data, SamplerSlice& slice) const noexcept {
    if (index >= slices_.size() || !slices_[index].valid) return false;
    data = slices_[index].data;
    slice = slices_[index].slice;
    return true;
}

void Sampler::setParameters(const SamplerParameters& requested) noexcept {
    parameters_.level = finiteClamp(requested.level, 0.0F, 4.0F, 1.0F);
    parameters_.velocitySensitivity = finiteClamp(requested.velocitySensitivity, 0.0F, 2.0F, 1.0F);
}

void Sampler::setParameter(SamplerParameter parameterId, double value) noexcept {
    const float finiteValue = std::isfinite(value) ? static_cast<float>(value) : 0.0F;
    switch (parameterId) {
    case SamplerParameter::level:
        parameters_.level = std::clamp(finiteValue, 0.0F, 4.0F);
        break;
    case SamplerParameter::velocitySensitivity:
        parameters_.velocitySensitivity = std::clamp(finiteValue, 0.0F, 2.0F);
        break;
    }
}

double Sampler::parameter(SamplerParameter parameterId) const noexcept {
    switch (parameterId) {
    case SamplerParameter::level: return parameters_.level;
    case SamplerParameter::velocitySensitivity: return parameters_.velocitySensitivity;
    }
    return 0.0;
}
bool Sampler::set_channel_control(std::uint8_t channel, MidiControlKind kind,
                                  std::uint8_t controller, std::uint16_t value,
                                  bool performanceSource,
                                  bool resetSustainOnControllerReset,
                                  std::uint8_t sourceSlot) noexcept {
    if (channel >= kSamplerMidiChannels) return false;
    ChannelControlState& state =
        channelControls_[performanceSource ? 1U : 0U][channel];
    if (kind == MidiControlKind::pitchBend) {
        if (controller != 0U || value > 16'383U) return false;
        state.pitchBend = value;
        state.pitchBendSet = true;
        return true;
    }
    if (kind != MidiControlKind::controlChange || controller >= 128U || value > 127U)
        return false;
    if (controller == 121U) {
        state = ChannelControlState{};
        if (resetSustainOnControllerReset)
            setSustainPedal(channel, false, performanceSource, sourceSlot);
        return true;
    }
    if (controller != 120U && controller != 123U) {
        state.controllerValues[controller] = value;
        state.controllerSet[controller] = true;
    }
    const float normalized = static_cast<float>(value) / 127.0F;
    switch (controller) {
    case 7U:
        state.volume = normalized;
        state.volumeSet = true;
        break;
    case 10U:
        state.pan = value < 64U
            ? static_cast<float>(static_cast<int>(value) - 64) / 64.0F
            : static_cast<float>(static_cast<int>(value) - 64) / 63.0F;
        state.panSet = true;
        break;
    case 11U:
        state.expression = normalized;
        state.expressionSet = true;
        break;
    case 64U:
        setSustainPedal(channel, value >= 64U, performanceSource, sourceSlot);
        break;
    case 120U:
        setSustainPedal(channel, false, performanceSource, sourceSlot);
        for (std::uint32_t i = 0; i < maxVoices_; ++i) {
            Voice& voice = voices_[i];
            if (voice.active && voice.midiChannel == channel &&
                voice.performanceSource == performanceSource &&
                (sourceSlot == kUnspecifiedMidiSourceSlot ||
                 voice.sourceSlot == sourceSlot))
                voice = {};
        }
        break;
    case 123U:
        state.controllerValues[64U] = 0;
        state.controllerSet[64U] = false;
        setSustainPedal(channel, false, performanceSource, sourceSlot);
        for (std::uint32_t i = 0; i < maxVoices_; ++i) {
            Voice& voice = voices_[i];
            if (!voice.active || voice.midiChannel != channel ||
                voice.performanceSource != performanceSource || !voice.keyDown ||
                (sourceSlot != kUnspecifiedMidiSourceSlot &&
                 voice.sourceSlot != sourceSlot)) continue;
            voice.keyDown = false;
            if (!voice.oneShot) releaseVoice(voice);
        }
        break;
    default:
        break;
    }
    return true;
}
void Sampler::latch_tail_controls() noexcept {
    for (std::uint32_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active || voice.tailControlsLatched) continue;
        const ChannelControlState& state =
            channelControls_[voice.performanceSource ? 1U : 0U][voice.midiChannel];
        voice.latchedPitchBendSemitones = state.pitchBendSet
            ? (static_cast<float>(static_cast<int>(state.pitchBend) - 8192) / 8192.0F) * 2.0F
            : 0.0F;
        voice.latchedChannelGain = (state.volumeSet ? state.volume : 1.0F) *
            (state.expressionSet ? state.expression : 1.0F);
        voice.latchedPan = state.panSet ? state.pan : 0.0F;
        voice.tailControlsLatched = true;
    }
}


void Sampler::noteOn(NoteToken token, std::uint8_t midiNote, float velocity,
                     std::uint16_t sliceIndex, std::uint8_t sourceSlot) noexcept {
    noteOn(0, token, midiNote, velocity, sliceIndex, sourceSlot);
}

void Sampler::noteOn(std::uint8_t midiChannel, NoteToken token, std::uint8_t midiNote,
                     float velocity, std::uint16_t sliceIndex,
                     std::uint8_t sourceSlot) noexcept {
    noteOnRouted(midiChannel, token, midiNote, velocity, sliceIndex, 0,
                 kDrumChainOutput, false, sourceSlot);
}

void Sampler::noteOnRouted(std::uint8_t midiChannel, NoteToken token, std::uint8_t midiNote,
                           float velocity, std::uint16_t sliceIndex, std::uint8_t chokeGroup,
                           std::uint8_t outputIndex, bool oneShot,
                           std::uint8_t sourceSlot) noexcept {
    if (midiChannel >= kSamplerMidiChannels || sliceIndex >= slices_.size() ||
        !slices_[sliceIndex].valid) return;
    Voice* selected = nullptr;
    for (std::uint32_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (voice.active && voice.token == token && voice.midiChannel == midiChannel) {
            selected = &voice;
            break;
        }
    }
    if (selected == nullptr) {
        for (std::uint32_t i = 0; i < maxVoices_; ++i) {
            if (!voices_[i].active) {
                selected = &voices_[i];
                break;
            }
        }
    }
    if (selected == nullptr) {
        selected = &voices_[0];
        for (std::uint32_t i = 1; i < maxVoices_; ++i) {
            if (voices_[i].age < selected->age) selected = &voices_[i];
        }
        ++stolenVoices_;
    }

    const SliceBinding& binding = slices_[sliceIndex];
    Voice voice{};
    voice.token = token;
    voice.midiChannel = midiChannel;
    voice.midiNote = midiNote;
    voice.sliceIndex = sliceIndex;
    voice.position = static_cast<double>(binding.slice.startFrame);
    voice.velocity = static_cast<double>(std::clamp(
        std::isfinite(velocity) ? velocity : 0.0F, 0.0F, 1.0F));
    voice.pitchEnvelope = binding.slice.pitchEnvSemitones == 0.0F ? 0.0 : 1.0;
    voice.data = binding.data;
    voice.slice = binding.slice;
    voice.oneShot = oneShot;
    voice.performanceSource = (token & kPerformanceTokenBit) != 0U;
    voice.age = ++ageCounter_;
    voice.chokeGroup = chokeGroup;
    voice.outputIndex = outputIndex;
    voice.sourceSlot = sourceSlot;
    voice.active = true;
    voice.keyDown = true;
    voice.envelopeRemaining = envelopeFrames(voice.slice.attackMs, sampleRate_);
    if (voice.envelopeRemaining == 0) {
        voice.envelope = 1.0F;
        voice.envelopeRemaining = envelopeFrames(voice.slice.decayMs, sampleRate_);
        voice.stage = voice.envelopeRemaining == 0 ? SamplerEnvelopeStage::sustain
                                                   : SamplerEnvelopeStage::decay;
        if (voice.stage == SamplerEnvelopeStage::sustain) voice.envelope = voice.slice.sustain;
    } else {
        voice.stage = SamplerEnvelopeStage::attack;
    }
    voice.pitchEnvelopeRemaining = envelopeFrames(voice.slice.pitchEnvDecayMs, sampleRate_);
    if (voice.pitchEnvelopeRemaining == 0) voice.pitchEnvelope = 0.0;
    *selected = voice;
}

void Sampler::releaseVoice(Voice& voice, bool chokeRelease) noexcept {
    if (!voice.active || voice.stage == SamplerEnvelopeStage::release) return;
    voice.keyDown = false;
    voice.sustained = false;
    float milliseconds = voice.slice.releaseMs;
    if (chokeRelease) milliseconds = 3.0F;
    const std::uint32_t frames = envelopeFrames(milliseconds, sampleRate_);
    if (frames == 0 || !(voice.envelope > 0.0F)) {
        voice.active = false;
        voice.stage = SamplerEnvelopeStage::idle;
        voice.envelope = 0.0F;
        return;
    }
    voice.stage = SamplerEnvelopeStage::release;
    voice.envelopeRemaining = frames;
    voice.releaseStep = voice.envelope / static_cast<float>(frames);
}

void Sampler::noteOff(NoteToken token) noexcept {
    noteOffInternal(token, 0, false);
}

void Sampler::noteOff(NoteToken token, std::uint8_t midiChannel) noexcept {
    noteOffInternal(token, midiChannel, true);
}

void Sampler::noteOffInternal(NoteToken token, std::uint8_t midiChannel,
                              bool channelSpecific) noexcept {
    if (channelSpecific && midiChannel >= kSamplerMidiChannels) return;
    for (std::uint32_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active || voice.token != token || !voice.keyDown ||
            (channelSpecific && voice.midiChannel != midiChannel)) continue;
        voice.keyDown = false;
        if (voice.oneShot) continue;
        if (sustainPedalDown_[voice.performanceSource ? 1U : 0U]
                             [midiSourceIndex(voice.sourceSlot)][voice.midiChannel])
            voice.sustained = true;
        else releaseVoice(voice);
    }
}

void Sampler::setSustainPedal(bool down) noexcept {
    for (std::size_t channel = 0; channel < kSamplerMidiChannels; ++channel)
        setSustainPedal(static_cast<std::uint8_t>(channel), down);
}

void Sampler::setSustainPedal(std::uint8_t midiChannel, bool down) noexcept {
    if (midiChannel >= kSamplerMidiChannels) return;
    setSustainPedal(midiChannel, down, false, kUnspecifiedMidiSourceSlot);
    setSustainPedal(midiChannel, down, true, kUnspecifiedMidiSourceSlot);
}

void Sampler::setSustainPedal(std::uint8_t midiChannel, bool down,
                              bool performanceSource, std::uint8_t sourceSlot) noexcept {
    if (midiChannel >= kSamplerMidiChannels) return;
    const std::size_t source = performanceSource ? 1U : 0U;
    const std::size_t first = sourceSlot == kUnspecifiedMidiSourceSlot
        ? 0U : midiSourceIndex(sourceSlot);
    const std::size_t last = sourceSlot == kUnspecifiedMidiSourceSlot
        ? kMidiSourceSlotCount : first;
    bool changed = false;
    for (std::size_t slot = first; slot <= last; ++slot) {
        changed = changed || sustainPedalDown_[source][slot][midiChannel] != down;
        sustainPedalDown_[source][slot][midiChannel] = down;
    }
    if (down || !changed) return;
    for (std::uint32_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (voice.active && voice.midiChannel == midiChannel &&
            voice.performanceSource == performanceSource && voice.sustained &&
            (sourceSlot == kUnspecifiedMidiSourceSlot ||
             voice.sourceSlot == sourceSlot))
            releaseVoice(voice);
    }
}

void Sampler::choke(std::uint8_t group) noexcept {
    if (group == 0) return;
    for (std::uint32_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (voice.active && voice.chokeGroup == group)
            releaseVoice(voice, true);
    }
}

void Sampler::releaseChannel(std::uint8_t midiChannel, bool immediate) noexcept {
    if (midiChannel >= kSamplerMidiChannels) return;
    for (auto& source : sustainPedalDown_)
        for (auto& slot : source) slot[midiChannel] = false;
    for (std::uint32_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active || voice.midiChannel != midiChannel) continue;
        if (immediate) voice = {};
        else releaseVoice(voice);
    }
}

void Sampler::allNotesOff(bool immediate) noexcept {
    sustainPedalDown_ = {};
    for (std::uint32_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active) continue;
        if (immediate) voice = {};
        else releaseVoice(voice);
    }
}

void Sampler::allNotesOff(std::uint8_t midiChannel, bool immediate) noexcept {
    releaseChannel(midiChannel, immediate);
}

void Sampler::reset() noexcept {
    for (Voice& voice : voices_) voice = {};
    ageCounter_ = 0;
    renderedFrames_ = 0;
    stolenVoices_ = 0;
    outputPeak_ = 0.0F;
    sustainPedalDown_ = {};
    channelControls_ = {};
    nonFiniteOutputSeen_ = false;
    EffectFaultStatus::clear_fault();
}

Stereo Sampler::renderVoice(Voice& voice) noexcept {
    const ChannelControlState& channelControl =
        channelControls_[voice.performanceSource ? 1U : 0U][voice.midiChannel];
    if (!voice.active) return {};
    const float channelGain = voice.tailControlsLatched
        ? voice.latchedChannelGain
        : (channelControl.volumeSet ? channelControl.volume : 1.0F) *
          (channelControl.expressionSet ? channelControl.expression : 1.0F);
    const float channelPan = voice.tailControlsLatched
        ? voice.latchedPan : (channelControl.panSet ? channelControl.pan : 0.0F);
    const SamplerSlice& slice = voice.slice;
    const std::uint64_t loopStart = slice.loopStartFrame;
    const std::uint64_t loopEnd = slice.loopEndFrame;
    if (slice.loop && voice.position >= static_cast<double>(loopEnd)) {
        const double loopLength = static_cast<double>(loopEnd - loopStart);
        voice.position = static_cast<double>(loopStart) + std::fmod(
            voice.position - static_cast<double>(loopStart), loopLength);
    }
    if (!slice.loop && voice.position >= static_cast<double>(slice.endFrame)) {
        voice.active = false;
        voice.stage = SamplerEnvelopeStage::idle;
        return {};
    }
    if (!std::isfinite(voice.position) || voice.position < 0.0) {
        voice.active = false;
        voice.stage = SamplerEnvelopeStage::idle;
        nonFiniteOutputSeen_ = true;
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }

    const std::uint64_t first = static_cast<std::uint64_t>(voice.position);
    const double fraction = voice.position - static_cast<double>(first);
    std::uint64_t second = first + 1;
    if (slice.loop && second >= loopEnd) second = loopStart;
    else if (second >= slice.endFrame) second = first;
    if (first >= voice.data.frames || second >= voice.data.frames) {
        voice.active = false;
        voice.stage = SamplerEnvelopeStage::idle;
        nonFiniteOutputSeen_ = true;
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    const Stereo a = voice.data.samples[first];
    const Stereo b = voice.data.samples[second];
    Stereo sample{
        static_cast<float>(static_cast<double>(a.l) + (static_cast<double>(b.l) - a.l) * fraction),
        static_cast<float>(static_cast<double>(a.r) + (static_cast<double>(b.r) - a.r) * fraction)};

    double fade = 1.0;
    if (slice.fadeInFrames > 0) {
        fade *= std::clamp(voice.playedSourceFrames / static_cast<double>(slice.fadeInFrames), 0.0, 1.0);
    }
    if (slice.fadeOutFrames > 0) {
        const double remaining = static_cast<double>(slice.endFrame) - voice.position;
        fade *= std::clamp(remaining / static_cast<double>(slice.fadeOutFrames), 0.0, 1.0);
    }
    const float velocityGain = static_cast<float>(std::pow(voice.velocity,
        static_cast<double>(parameters_.velocitySensitivity)));
    const float controlGain = channelGain;
    const float gain = static_cast<float>(static_cast<double>(parameters_.level) *
        static_cast<double>(slice.gain) * fade * static_cast<double>(velocityGain) *
        static_cast<double>(voice.envelope) * static_cast<double>(controlGain));
    sample.l *= gain;
    sample.r *= gain;
    if (channelPan > 0.0F) sample.l *= 1.0F - channelPan;
    else if (channelPan < 0.0F) sample.r *= 1.0F + channelPan;
    if (!finite(sample)) {
        nonFiniteOutputSeen_ = true;
        flag_fault(EffectFaultCode::non_finite_output);
        voice.active = false;
        voice.stage = SamplerEnvelopeStage::idle;
        return {};
    }
    voice.peak = std::max(voice.peak, maxMagnitude(sample));

    const double bendSemitones = voice.tailControlsLatched
        ? static_cast<double>(voice.latchedPitchBendSemitones)
        : channelControl.pitchBendSet
            ? (static_cast<double>(static_cast<int>(channelControl.pitchBend) - 8192) /
               8192.0) * 2.0
            : 0.0;
    const double semitones = static_cast<double>(static_cast<int>(voice.midiNote) -
        static_cast<int>(slice.rootKey)) + static_cast<double>(slice.tuningCents) / 100.0 +
        static_cast<double>(slice.pitchEnvSemitones) * voice.pitchEnvelope + bendSemitones;
    const double pitchRatio = std::exp2(std::clamp(semitones / 12.0, -128.0, 128.0));
    const double sourceStep = (static_cast<double>(voice.data.sampleRate) / sampleRate_) * pitchRatio;
    voice.position += sourceStep;
    voice.playedSourceFrames += sourceStep;
    if (voice.pitchEnvelopeRemaining > 0) {
        voice.pitchEnvelope -= voice.pitchEnvelope / static_cast<double>(voice.pitchEnvelopeRemaining);
        --voice.pitchEnvelopeRemaining;
        if (voice.pitchEnvelopeRemaining == 0) voice.pitchEnvelope = 0.0;
    }
    switch (voice.stage) {
    case SamplerEnvelopeStage::attack:
        if (voice.envelopeRemaining > 0) {
            voice.envelope += (1.0F - voice.envelope) / static_cast<float>(voice.envelopeRemaining);
            --voice.envelopeRemaining;
        }
        if (voice.envelopeRemaining == 0) {
            voice.envelope = 1.0F;
            voice.envelopeRemaining = envelopeFrames(slice.decayMs, sampleRate_);
            voice.stage = voice.envelopeRemaining == 0 ? SamplerEnvelopeStage::sustain
                                                       : SamplerEnvelopeStage::decay;
            if (voice.stage == SamplerEnvelopeStage::sustain) voice.envelope = slice.sustain;
        }
        break;
    case SamplerEnvelopeStage::decay:
        if (voice.envelopeRemaining > 0) {
            voice.envelope += (slice.sustain - voice.envelope) /
                              static_cast<float>(voice.envelopeRemaining);
            --voice.envelopeRemaining;
        }
        if (voice.envelopeRemaining == 0) {
            voice.envelope = slice.sustain;
            voice.stage = SamplerEnvelopeStage::sustain;
        }
        break;
    case SamplerEnvelopeStage::release:
        if (voice.envelopeRemaining > 0) {
            voice.envelope = std::max(0.0F, voice.envelope - voice.releaseStep);
            --voice.envelopeRemaining;
        }
        if (voice.envelopeRemaining == 0 || !(voice.envelope > 0.0F)) {
            voice.active = false;
            voice.stage = SamplerEnvelopeStage::idle;
            voice.envelope = 0.0F;
        }
        break;
    case SamplerEnvelopeStage::idle:
        voice.active = false;
        break;
    case SamplerEnvelopeStage::sustain:
        break;
    }
    return sample;
}

Stereo Sampler::renderFrame() noexcept {
    Stereo result{};
    for (std::uint32_t i = 0; i < maxVoices_; ++i) {
        Voice& voiceState = voices_[i];
        if (!voiceState.active) continue;
        const Stereo voice = renderVoice(voiceState);
        const Stereo next{result.l + voice.l, result.r + voice.r};
        if (!finite(next)) {
            nonFiniteOutputSeen_ = true;
            flag_fault(EffectFaultCode::non_finite_output);
            voiceState.active = false;
            voiceState.stage = SamplerEnvelopeStage::idle;
            continue;
        }
        result = next;
    }
    outputPeak_ = std::max(outputPeak_, maxMagnitude(result));
    ++renderedFrames_;
    return result;
}

void Sampler::render(Stereo* output, std::uint32_t frames) noexcept {
    for (std::uint32_t i = 0; i < frames; ++i) {
        const Stereo sample = renderFrame();
        if (output != nullptr) output[i] = sample;
    }
}

Stereo Sampler::renderSample() noexcept {
    return renderFrame();
}

void Sampler::renderLanes(Stereo* lanes, std::size_t laneCount,
                          std::uint32_t frames, bool add) noexcept {
    if (lanes == nullptr) laneCount = 0;
    if (!add && lanes != nullptr) {
        for (std::size_t lane = 0; lane < laneCount; ++lane) lanes[lane] = {};
    }
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        for (std::uint32_t i = 0; i < maxVoices_; ++i) {
            Voice& voice = voices_[i];
            if (!voice.active) continue;
            const Stereo sample = renderVoice(voice);
            const std::size_t lane = voice.outputIndex < laneCount ? voice.outputIndex : 0;
            if (lane < laneCount) {
                if (!finite(lanes[lane])) {
                    lanes[lane] = {};
                    nonFiniteOutputSeen_ = true;
                    flag_fault(EffectFaultCode::non_finite_output);
                }
                const Stereo next{lanes[lane].l + sample.l, lanes[lane].r + sample.r};
                if (!finite(next)) {
                    nonFiniteOutputSeen_ = true;
                    flag_fault(EffectFaultCode::non_finite_output);
                    voice.active = false;
                    voice.stage = SamplerEnvelopeStage::idle;
                } else {
                    lanes[lane] = next;
                }
            }
        }
        if (lanes != nullptr && laneCount > 0) {
            for (std::size_t lane = 0; lane < laneCount; ++lane) {
                if (!finite(lanes[lane])) {
                    lanes[lane] = {};
                    nonFiniteOutputSeen_ = true;
                    flag_fault(EffectFaultCode::non_finite_output);
                }
                outputPeak_ = std::max(outputPeak_, maxMagnitude(lanes[lane]));
            }
        }
        ++renderedFrames_;
    }
}

void Sampler::renderRouted(Stereo* chainOutput, std::span<Stereo*> independentOutputs,
                           std::uint32_t frames) noexcept {
    if (chainOutput != nullptr) {
        for (std::uint32_t i = 0; i < frames; ++i) chainOutput[i] = {};
    }
    for (Stereo* lane : independentOutputs) {
        if (lane != nullptr) for (std::uint32_t i = 0; i < frames; ++i) lane[i] = {};
    }
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        Stereo chain{};
        for (std::uint32_t i = 0; i < maxVoices_; ++i) {
            Voice& voice = voices_[i];
            if (!voice.active) continue;
            const Stereo sample = renderVoice(voice);
            Stereo* destination = chainOutput;
            if (voice.outputIndex > 0) {
                const std::size_t laneIndex = static_cast<std::size_t>(voice.outputIndex - 1U);
                if (laneIndex < independentOutputs.size() && independentOutputs[laneIndex] != nullptr)
                    destination = independentOutputs[laneIndex];
            }
            if (destination == chainOutput) {
                const Stereo next{chain.l + sample.l, chain.r + sample.r};
                if (!finite(next)) {
                    nonFiniteOutputSeen_ = true;
                    flag_fault(EffectFaultCode::non_finite_output);
                    voice.active = false;
                    voice.stage = SamplerEnvelopeStage::idle;
                } else {
                    chain = next;
                }
            } else {
                Stereo& lane = destination[frame];
                const Stereo next{lane.l + sample.l, lane.r + sample.r};
                if (!finite(next)) {
                    nonFiniteOutputSeen_ = true;
                    flag_fault(EffectFaultCode::non_finite_output);
                    voice.active = false;
                    voice.stage = SamplerEnvelopeStage::idle;
                } else {
                    lane = next;
                }
            }
        }
        if (chainOutput != nullptr) {
            if (!finite(chain)) {
                chainOutput[frame] = {};
                nonFiniteOutputSeen_ = true;
                flag_fault(EffectFaultCode::non_finite_output);
            } else {
                chainOutput[frame] = chain;
            }
            outputPeak_ = std::max(outputPeak_, maxMagnitude(chainOutput[frame]));
        }
        for (Stereo* lane : independentOutputs) {
            if (lane == nullptr) continue;
            if (!finite(lane[frame])) {
                lane[frame] = {};
                nonFiniteOutputSeen_ = true;
                flag_fault(EffectFaultCode::non_finite_output);
            }
            outputPeak_ = std::max(outputPeak_, maxMagnitude(lane[frame]));
        }
        ++renderedFrames_;
    }
}

SamplerInspection Sampler::inspect() const noexcept {
    SamplerInspection info{};
    info.outputPeak = outputPeak_;
    info.renderedFrames = renderedFrames_;
    info.stolenVoices = stolenVoices_;
    info.nonFiniteOutputSeen = nonFiniteOutputSeen_;
    for (std::uint32_t i = 0; i < maxVoices_; ++i) {
        const Voice& voice = voices_[i];
        if (!voice.active) continue;
        ++info.activeVoices;
        if (voice.stage == SamplerEnvelopeStage::release) ++info.releasingVoices;
        if (voice.keyDown || voice.sustained) ++info.heldVoices;
    }
    return info;
}

SamplerVoiceInfo Sampler::inspectVoice(std::size_t index) const noexcept {
    if (index >= maxVoices_) return {};
    const Voice& voice = voices_[index];
    return {voice.token, voice.midiChannel, voice.midiNote, voice.sliceIndex, voice.position,
            voice.envelope, static_cast<float>(voice.velocity), voice.chokeGroup, voice.outputIndex,
            voice.stage, voice.active, voice.keyDown, voice.sustained};
}

void Sampler::copy_state_from(const Sampler& other) noexcept {
    if (sampleRate_ != other.sampleRate_ || maxVoices_ != other.maxVoices_) return;
    slices_ = other.slices_;
    voices_ = other.voices_;
    parameters_ = other.parameters_;
    ageCounter_ = other.ageCounter_;
    renderedFrames_ = other.renderedFrames_;
    stolenVoices_ = other.stolenVoices_;
    outputPeak_ = other.outputPeak_;
    sustainPedalDown_ = other.sustainPedalDown_;
    channelControls_ = other.channelControls_;
    nonFiniteOutputSeen_ = other.nonFiniteOutputSeen_;
    EffectFaultStatus::clear_fault();
}

bool DrumRack::setPad(const DrumPad& requested, SampleData data,
                      const SamplerSlice& slice) noexcept {
    if (requested.sliceIndex >= kSamplerMaxSlices ||
        !sampler_.setSlice(requested.sliceIndex, data, slice)) return false;
    pads_[requested.midiKey] = PadBinding{requested, true};
    return true;
}

void DrumRack::clearPad(std::uint8_t midiKey) noexcept {
    if (!pads_[midiKey].valid) return;
    const std::uint16_t sliceIndex = pads_[midiKey].pad.sliceIndex;
    pads_[midiKey] = {};
    for (const PadBinding& pad : pads_) {
        if (pad.valid && pad.pad.sliceIndex == sliceIndex) return;
    }
    sampler_.clearSlice(sliceIndex);
}

bool DrumRack::hasPad(std::uint8_t midiKey) const noexcept {
    return pads_[midiKey].valid;
}

bool DrumRack::getPad(std::uint8_t midiKey, DrumPad& pad) const noexcept {
    if (!pads_[midiKey].valid) return false;
    pad = pads_[midiKey].pad;
    return true;
}

void DrumRack::noteOn(NoteToken token, std::uint8_t midiKey, float velocity) noexcept {
    noteOn(0, token, midiKey, velocity);
}

void DrumRack::noteOn(std::uint8_t midiChannel, NoteToken token,
                      std::uint8_t midiKey, float velocity,
                      std::uint8_t sourceSlot) noexcept {
    if (midiChannel >= kSamplerMidiChannels ||
        static_cast<std::size_t>(midiKey) >= pads_.size()) return;
    const PadBinding* binding = pads_[midiKey].valid ? &pads_[midiKey] : nullptr;
    if (binding == nullptr && chromatic_) {
        std::uint16_t bestDistance = std::numeric_limits<std::uint16_t>::max();
        for (std::size_t key = 0; key < pads_.size(); ++key) {
            if (!pads_[key].valid) continue;
            const std::uint16_t distance = static_cast<std::uint16_t>(
                key > midiKey ? key - midiKey : midiKey - key);
            if (distance < bestDistance) {
                bestDistance = distance;
                binding = &pads_[key];
            }
        }
    }
    if (binding == nullptr) return;
    if (!chromatic_) sampler_.choke(binding->pad.chokeGroup);
    sampler_.noteOnRouted(midiChannel, token, midiKey, velocity, binding->pad.sliceIndex,
                          binding->pad.chokeGroup, binding->pad.outputIndex,
                          binding->pad.oneShot && !chromatic_, sourceSlot);
}

void DrumRack::render(Stereo* chainOutput, std::span<Stereo*> independentOutputs,
                      std::uint32_t frames) noexcept {
    sampler_.renderRouted(chainOutput, independentOutputs, frames);
}

void DrumRack::renderSample(std::span<Stereo> laneOutputs) noexcept {
    sampler_.renderLanes(laneOutputs.data(), laneOutputs.size(), 1, true);
}

Stereo DrumRack::renderSample() noexcept {
    Stereo chain{};
    renderSample(std::span<Stereo>(&chain, 1));
    return chain;
}

void DrumRack::copy_state_from(const DrumRack& other) noexcept {
    if (sampler_.sampleRate() != other.sampler_.sampleRate() ||
        sampler_.maxVoices() != other.sampler_.maxVoices()) return;
    sampler_.copy_state_from(other.sampler_);
    pads_ = other.pads_;
    chromatic_ = other.chromatic_;
}

} // namespace divisi
