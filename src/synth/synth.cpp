#include <divisi/synth.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace divisi {
namespace {
constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kTwoPi = 2.0F * kPi;
constexpr NoteToken kPerformanceTokenBit = 1ULL << 63U;
constexpr float kSemitonesToOctaves = 1.0F / 12.0F;
constexpr double kMinSampleRate = 8000.0;
constexpr double kMaxSampleRate = 384000.0;
[[nodiscard]] constexpr bool isUnipolarModulationSource(std::size_t source) noexcept {
    // Source rows: env1, env2, LFOs, voice LFOs, velocity, keytrack,
    // pressure, timbre, then macros.
    switch (source) {
    case 0U: case 1U: case 6U: case 8U: case 9U: return true;
    default: return false;
    }
}

[[nodiscard]] float polyBlep(float phase, float increment) noexcept {
    if (increment <= 0.0F || increment >= 0.5F) return 0.0F;
    if (phase < increment) {
        const float t = phase / increment;
        return t + t - t * t - 1.0F;
    }
    if (phase > 1.0F - increment) {
        const float t = (phase - 1.0F) / increment;
        return t * t + t + t + 1.0F;
    }
    return 0.0F;
}
[[nodiscard]] float squareSample(float phase, float increment) noexcept {
    const float raw = phase < 0.5F ? 1.0F : -1.0F;
    float shifted = phase + 0.5F;
    if (shifted >= 1.0F) shifted -= 1.0F;
    return raw + polyBlep(phase, increment) - polyBlep(shifted, increment);
}
[[nodiscard]] float noiseSample(std::uint64_t& state) noexcept {
    std::uint64_t x = state;
    x ^= x << 13U;
    x ^= x >> 7U;
    x ^= x << 17U;
    state = x == 0 ? 0xA341316CULL : x;
    constexpr double scale = 1.0 / 9007199254740992.0;
    return static_cast<float>(static_cast<double>(state >> 11U) * scale * 2.0 - 1.0);
}
[[nodiscard]] float phaseAdvance(float phase, float increment) noexcept {
    const float next = phase + increment;
    return next >= 1.0F ? next - 1.0F : next;
}
[[nodiscard]] Stereo panGains(const std::array<Stereo, kSynthPanTableSize>& table,
                              float position) noexcept {
    const float index = (std::clamp(position, -1.0F, 1.0F) + 1.0F) *
                        (static_cast<float>(kSynthPanTableSize - 1U) * 0.5F);
    const std::size_t i = std::min<std::size_t>(static_cast<std::size_t>(index), kSynthPanTableSize - 2U);
    const float fraction = index - static_cast<float>(i);
    return {table[i].l + fraction * (table[i + 1U].l - table[i].l),
            table[i].r + fraction * (table[i + 1U].r - table[i].r)};
}

void advanceEnvelope(float& value, float& attackStep, float& decayStep, float& releaseStep,
                     SynthEnvelopeStage& stage, float sustain, float decayMs,
                     double sampleRate) noexcept {
    switch (stage) {
    case SynthEnvelopeStage::attack:
        value += attackStep;
        if (value >= 1.0F) {
            value = 1.0F;
            const double decayFrames = std::round(sampleRate * decayMs * 0.001);
            if (decayFrames <= 0.0 || sustain >= 1.0F) {
                value = sustain;
                stage = SynthEnvelopeStage::sustain;
            } else {
                decayStep = (1.0F - sustain) / static_cast<float>(decayFrames);
                stage = SynthEnvelopeStage::decay;
            }
        }
        break;
    case SynthEnvelopeStage::decay:
        value -= decayStep;
        if (value <= sustain) {
            value = sustain;
            stage = SynthEnvelopeStage::sustain;
        }
        break;
    case SynthEnvelopeStage::release:
        value -= releaseStep;
        if (value <= 0.0F) {
            value = 0.0F;
            stage = SynthEnvelopeStage::idle;
        }
        break;
    case SynthEnvelopeStage::idle:
    case SynthEnvelopeStage::sustain:
        break;
    }
}
} // namespace

Synthesizer::Synthesizer(const SynthConfig& config) noexcept {
    (void)prepare(config);
    setParameters(parameters_);
}

float Synthesizer::sanitize(float value, float low, float high, float fallback) noexcept {
    return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
}

bool Synthesizer::prepare(const SynthConfig& config) noexcept {
    if (!std::isfinite(config.sampleRate) || config.sampleRate < kMinSampleRate ||
        config.sampleRate > kMaxSampleRate || config.maxVoices == 0 ||
        config.maxVoices > kSynthMaxVoices) return false;
    sampleRate_ = config.sampleRate;
    maxVoices_ = config.maxVoices;
    seed_ = config.seed;
    reset();
    refreshOscillatorRatios();
    return true;
}

void Synthesizer::reset() noexcept {
    for (Voice& voice : voices_) {
        voice = Voice{};
        voice.filter.prepare(sampleRate_);
        voice.filter.set_cutoff(parameters_.filterCutoffHz);
        voice.filter.set_resonance(parameters_.filterResonance);
        voice.filter.set_mode(parameters_.filterMode);
        (void)voice.filter.set_parameter(ParameterId::filter_drive_db, parameters_.filterDriveDb);
        (void)voice.filter.set_parameter(ParameterId::filter_oversample, parameters_.filterOversample ? 1.0F : 0.0F);
    }
    monoNotes_.fill(MonoNote{});
    monoNoteCount_ = 0;
    channelSustain_ = {};
    sharedChannelSustain_ = {};
    channelControls_ = {};
    globalLfoPhase_.fill(0.0F);
    globalLfoValue_.fill(0.5F);
    syncBpm_ = 120.0;
    syncBeatPosition_ = 0.0;
    ageCounter_ = renderedFrames_ = stolenVoices_ = 0;
    outputPeak_ = subPeak_ = 0.0F;
    sustainPedalDown_ = false;
    nonFiniteOutputSeen_ = faulted_ = false;
    EffectFaultStatus::clear_fault();
}

void Synthesizer::isolateFaultedVoice(Voice& voice, bool& monoNoteRemoved) noexcept {
    if (parameters_.playMode != SynthPlayMode::polyphonic) {
        for (std::size_t index = 0; index < monoNoteCount_;) {
            const MonoNote& note = monoNotes_[index];
            if (note.token == voice.token && note.channel == voice.channel) {
                removeMonoNote(index);
                monoNoteRemoved = true;
            } else {
                ++index;
            }
        }
    }
    voice.active = voice.keyDown = voice.sustained = false;
    voice.stage = voice.stage2 = SynthEnvelopeStage::idle;
    voice.filter.reset();
}
Stereo Synthesizer::renderVoice(Voice& voice, bool& monoNoteRemoved) noexcept {
    if (!voice.active) return {};
    const ChannelControlState& channelControl =
        channelControls_[voice.performanceSource ? 1U : 0U][voice.channel];
    const float pitchBendSemitones = voice.tailControlsLatched
        ? voice.latchedPitchBendSemitones
        : channelControl.pitchBendSet
            ? (static_cast<float>(static_cast<int>(channelControl.pitchBend) - 8192) /
               8192.0F) * parameters_.pitchBendRange
            : 0.0F;
    const float channelTimbre = voice.tailControlsLatched
        ? voice.latchedTimbre : (channelControl.timbreSet ? channelControl.timbre : 0.0F);
    const bool channelMacro1Set = voice.tailControlsLatched
        ? voice.latchedMacro1Set : channelControl.macro1Set;
    const float channelMacro1 = voice.tailControlsLatched
        ? voice.latchedMacro1 : channelControl.macro1;
    if (voice.glideSamples != 0) {
        voice.frequencyHz += voice.glideStep;
        if (--voice.glideSamples == 0) voice.frequencyHz = voice.targetFrequencyHz;
        const std::array<std::uint8_t, 2> count{parameters_.unison, parameters_.oscillator2Unison};
        for (std::size_t bank = 0; bank < 2; ++bank)
            for (std::size_t lane = 0; lane < count[bank]; ++lane)
                voice.increment[bank][lane] = std::clamp(
                    static_cast<float>(voice.frequencyHz / sampleRate_) * detuneRatios_[bank][lane], 0.0F, 0.45F);
        voice.subIncrement = std::clamp(static_cast<float>(voice.frequencyHz / sampleRate_) *
                                        std::exp2(-parameters_.subOctaves), 0.0F, 0.45F);
    }

    auto& sources = voice.modulationSources;
    sources[0] = voice.envelope;
    sources[1] = voice.envelope2;
    sources[2] = globalLfoValue_[0];
    sources[3] = globalLfoValue_[1];
    sources[4] = parameters_.lfo[0].voiceSync ? lfo_output(0, lfo_phase_for(voice, 0, true)) : sources[2];
    sources[5] = parameters_.lfo[1].voiceSync ? lfo_output(1, lfo_phase_for(voice, 1, true)) : sources[3];
    sources[6] = voice.velocity;
    sources[7] = static_cast<float>(voice.midiNote) / 127.0F;
    sources[8] = voice.pressure;
    sources[9] = std::clamp(voice.timbre + channelTimbre, 0.0F, 1.0F);
    for (std::size_t i = 0; i < parameters_.macros.size(); ++i)
        sources[10U + i] = i == 0U && channelMacro1Set
            ? channelMacro1 : parameters_.macros[i];

    auto& contributions = voice.modulationContributions;
    contributions.fill(0.0F);
    for (std::size_t source = 0; source < kSynthModSourceCount; ++source) {
        const float sourceValue = sources[source];
        const float bipolar = sourceValue * 2.0F - 1.0F;
        const float nonLevelMapped = legacyBipolarModulation_ ||
            !isUnipolarModulationSource(source) ? bipolar : sourceValue;
        for (std::size_t destination = 0; destination < kSynthModDestinationCount; ++destination) {
            const float depth = parameters_.modulationDepths[source][destination];
            if (depth == 0.0F) continue;
            const bool levelDestination =
                destination == static_cast<std::size_t>(SynthModDestination::oscillator1Level) ||
                destination == static_cast<std::size_t>(SynthModDestination::oscillator2Level);
            const float mapped = levelDestination ? sourceValue : nonLevelMapped;
            contributions[destination] += depth * mapped;
        }
    }
    const float pitchSemitones = voice.expressionPitchCents / 100.0F +
        pitchBendSemitones + voice.pitchEnvSemitones * voice.pitchEnv +
        contributions[static_cast<std::size_t>(SynthModDestination::pitchSemitones)];
    const float pitchRatio = std::exp2(pitchSemitones * kSemitonesToOctaves);
    const float cutoff = std::clamp(parameters_.filterCutoffHz * std::exp2(
        contributions[static_cast<std::size_t>(SynthModDestination::filterCutoffOctaves)]),
        10.0F, static_cast<float>(sampleRate_ * 0.49));
    if (parameters_.filterEnabled) voice.filter.set_cutoff(cutoff);

    const float velocityGain = voice.velocity * voice.velocity;
    const float channelGain = voice.tailControlsLatched
        ? voice.latchedChannelGain
        : (channelControl.volumeSet ? channelControl.volume : 1.0F) *
          (channelControl.expressionSet ? channelControl.expression : 1.0F);
    const float channelPan = voice.tailControlsLatched
        ? voice.latchedPan : (channelControl.panSet ? channelControl.pan : 0.0F);
    const float envelopeGain = voice.envelope * velocityGain * parameters_.level;
    Stereo banks[2]{};
    const std::array<std::uint8_t, 2> unison{parameters_.unison, parameters_.oscillator2Unison};
    const std::array<SynthWaveform, 2> waveform{parameters_.waveform, parameters_.oscillator2Waveform};
    const std::array<float, 2> bankLevel{
        std::clamp(parameters_.oscillator1Level + contributions[static_cast<std::size_t>(SynthModDestination::oscillator1Level)], 0.0F, 2.0F),
        std::clamp(parameters_.oscillator2Level + contributions[static_cast<std::size_t>(SynthModDestination::oscillator2Level)], 0.0F, 2.0F)};
    const std::array<float, 2> driftCents{parameters_.oscillator1DriftCents, parameters_.oscillator2DriftCents};
    const std::array<float, 2> driftHz{parameters_.oscillator1DriftHz, parameters_.oscillator2DriftHz};
    const std::array<float, 2> pan{parameters_.oscillator1Pan, parameters_.oscillator2Pan};
    const std::array<float, 2> width{parameters_.stereoWidth, parameters_.oscillator2StereoWidth};
    const float widthMod = contributions[static_cast<std::size_t>(SynthModDestination::stereoWidth)];
    const std::array<float, 2> effectiveWidth{
        std::clamp(width[0] + widthMod, 0.0F, 1.0F),
        std::clamp(width[1] + widthMod, 0.0F, 1.0F)};

    for (std::size_t bank = 0; bank < 2; ++bank) {
        const float gain = envelopeGain * bankLevel[bank] * unisonGain_[bank];
        for (std::size_t lane = 0; lane < unison[bank]; ++lane) {
            float increment = voice.increment[bank][lane] * pitchRatio;
            float drift = 1.0F;
            if (driftCents[bank] > 0.0F && driftHz[bank] > 0.0F) {
                float& driftPhase = voice.driftPhase[bank][lane];
                driftPhase = phaseAdvance(driftPhase, driftHz[bank] / static_cast<float>(sampleRate_));
                const float driftWave = 1.0F - 4.0F * std::abs(driftPhase - 0.5F);
                // For the bounded <=10-cent range, the linearized ratio error stays below 0.00006.
                drift = 1.0F + driftCents[bank] * (0.00057762265F * driftWave);
                increment = voice.increment[bank][lane] * pitchRatio * drift;
            }
            increment = std::clamp(increment, 0.0F, 0.45F);
            float sample{};
            switch (waveform[bank]) {
            case SynthWaveform::sine:
                sample = std::sin(kTwoPi * voice.phase[bank][lane]);
                break;
            case SynthWaveform::triangle: {
                const float square = squareSample(voice.phase[bank][lane], increment);
                voice.triangle[bank][lane] -= square * (4.0F * increment);
                voice.triangle[bank][lane] = std::clamp(voice.triangle[bank][lane], -1.0F, 1.0F);
                sample = voice.triangle[bank][lane];
                break;
            }
            case SynthWaveform::saw:
                sample = 2.0F * voice.phase[bank][lane] - 1.0F - polyBlep(voice.phase[bank][lane], increment);
                break;
            case SynthWaveform::square:
                sample = squareSample(voice.phase[bank][lane], increment);
                break;
            case SynthWaveform::noise:
                sample = noiseSample(voice.noiseState[bank][lane]);
                break;
            case SynthWaveform::wavetable: {
                const auto tableIndex = bank == 0 ? parameters_.wavetableIndex : parameters_.oscillator2WavetableIndex;
                sample = sampleWavetable(bank, voice.phase[bank][lane], increment);
                (void)tableIndex;
                break;
            }
            }
            const float laneAmplitude = sample * gain * laneGain_[bank][lane];
            float leftPan = panLeft_[bank][lane];
            float rightPan = panRight_[bank][lane];
            if (widthMod != 0.0F) {
                const float location = pan[bank] + lanePosition_[bank][lane] * effectiveWidth[bank];
                const Stereo gains = panGains(panTable_, location);
                leftPan = gains.l;
                rightPan = gains.r;
            }
            banks[bank].l += laneAmplitude * leftPan;
            banks[bank].r += laneAmplitude * rightPan;
            voice.phase[bank][lane] = phaseAdvance(voice.phase[bank][lane], increment);
        }
    }

    const float subIncrement = std::clamp(voice.subIncrement * pitchRatio, 0.0F, 0.45F);
    const float subGain = envelopeGain * parameters_.subLevel;
    const float subValue = parameters_.subEnabled ? std::sin(kTwoPi * voice.subPhase) * subGain : 0.0F;
    Stereo sub{subValue, subValue};
    voice.subPhase = phaseAdvance(voice.subPhase, subIncrement);
    Stereo filterInput{banks[0].l + banks[1].l, banks[0].r + banks[1].r};
    if (parameters_.subEnabled && !parameters_.subBypassFilter) {
        filterInput.l += sub.l;
        filterInput.r += sub.r;
    }
    Stereo filtered = filterInput;
    if (parameters_.filterEnabled) filtered = voice.filter.process(filterInput);
    Stereo output = filtered;
    if (parameters_.subEnabled && parameters_.subBypassFilter) {
        output.l += sub.l;
        output.r += sub.r;
    }
    output.l *= channelGain;
    output.r *= channelGain;
    if (channelPan > 0.0F) output.l *= 1.0F - channelPan;
    else if (channelPan < 0.0F) output.r *= 1.0F + channelPan;
    if (!std::isfinite(output.l) || !std::isfinite(output.r)) {
        nonFiniteOutputSeen_ = faulted_ = true;
        flag_fault(EffectFaultCode::non_finite_output);
        output = {};
        banks[0] = {};
        banks[1] = {};
        sub = {};
        filterInput = {};
        filtered = {};
        isolateFaultedVoice(voice, monoNoteRemoved);
    }
    voice.outputPeak = std::max(std::abs(output.l), std::abs(output.r));
    if (tapsEnabled_) {
        voice.oscillator1Tap = banks[0];
        voice.oscillator2Tap = banks[1];
        voice.subTap = sub;
        voice.filterInputTap = filterInput;
        voice.filterOutputTap = filtered;
        voice.voiceOutputTap = output;
    }
    const EffectFaultCode filterFault = parameters_.filterEnabled
        ? voice.filter.consume_fault_code() : EffectFaultCode::none;
    if (filterFault != EffectFaultCode::none) {
        faulted_ = true;
        flag_fault(filterFault);
        output = {};
        voice.outputPeak = 0.0F;
        banks[0] = {};
        banks[1] = {};
        sub = {};
        filterInput = {};
        filtered = {};
        if (tapsEnabled_) {
            voice.oscillator1Tap = {};
            voice.oscillator2Tap = {};
            voice.subTap = {};
            voice.filterInputTap = {};
            voice.filterOutputTap = {};
            voice.voiceOutputTap = {};
        }
        isolateFaultedVoice(voice, monoNoteRemoved);
    }
    subPeak_ = std::max(subPeak_, std::max(std::abs(sub.l), std::abs(sub.r)));

    advanceEnvelope(voice.envelope, voice.attackStep, voice.decayStep, voice.releaseStep,
                    voice.stage, parameters_.sustain, parameters_.decayMs, sampleRate_);
    advanceEnvelope(voice.envelope2, voice.attack2Step, voice.decay2Step, voice.release2Step,
                    voice.stage2, parameters_.envelope2Sustain, parameters_.envelope2DecayMs, sampleRate_);
    if (voice.pitchEnv > 0.0F)
        voice.pitchEnv = std::max(0.0F, voice.pitchEnv - voice.pitchEnvDecayStep);
    if (!voice.keyDown && !voice.sustained && voice.stage == SynthEnvelopeStage::idle &&
        voice.stage2 == SynthEnvelopeStage::idle) voice = Voice{};
    return output;
}

Stereo Synthesizer::renderFrame() noexcept {
    Stereo mixed{};
    bool monoNoteRemoved = false;
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        const Stereo voice = renderVoice(voices_[i], monoNoteRemoved);
        const Stereo next{mixed.l + voice.l, mixed.r + voice.r};
        if (!std::isfinite(next.l) || !std::isfinite(next.r)) {
            nonFiniteOutputSeen_ = faulted_ = true;
            flag_fault(EffectFaultCode::non_finite_output);
            isolateFaultedVoice(voices_[i], monoNoteRemoved);
            continue;
        }
        mixed = next;
    }
    if (monoNoteRemoved) updateMonoTop(parameters_.playMode == SynthPlayMode::mono);
    outputPeak_ = std::max(outputPeak_, std::max(std::abs(mixed.l), std::abs(mixed.r)));
    ++renderedFrames_;
    advanceLfos();
    return mixed;
}
void Synthesizer::enable_taps(bool enabled) noexcept {
    tapsEnabled_ = enabled;
    if (enabled) return;
    for (Voice& voice : voices_) {
        voice.oscillator1Tap = {};
        voice.oscillator2Tap = {};
        voice.subTap = {};
        voice.filterInputTap = {};
        voice.filterOutputTap = {};
        voice.voiceOutputTap = {};
    }
}

void Synthesizer::render(Stereo* output, std::uint32_t frames) noexcept {
    if (output == nullptr) return;
    outputPeak_ = subPeak_ = 0.0F;
    for (std::uint32_t i = 0; i < frames; ++i) output[i] = renderFrame();
}

Stereo Synthesizer::renderSample() noexcept {
    outputPeak_ = subPeak_ = 0.0F;
    return renderFrame();
}

SynthInspection Synthesizer::inspect() const noexcept {
    SynthInspection result{};
    result.outputPeak = outputPeak_;
    result.subPeak = subPeak_;
    result.renderedFrames = renderedFrames_;
    result.stolenVoices = stolenVoices_;
    result.nonFiniteOutputSeen = nonFiniteOutputSeen_;
    result.faulted = faulted_;
    result.globalLfo = globalLfoValue_;
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        const Voice& voice = voices_[i];
        if (!voice.active) continue;
        ++result.activeVoices;
        if (voice.keyDown || voice.sustained) ++result.heldVoices;
        if (voice.stage == SynthEnvelopeStage::release || voice.stage2 == SynthEnvelopeStage::release)
            ++result.releasingVoices;
    }
    return result;
}

SynthVoiceInfo Synthesizer::inspectVoice(std::size_t index) const noexcept {
    if (index >= maxVoices_) return {};
    const Voice& voice = voices_[index];
    SynthVoiceInfo result{};
    result.token = voice.token;
    result.midiNote = voice.midiNote;
    result.channel = voice.channel;
    const ChannelControlState& channelControl =
        channelControls_[voice.performanceSource ? 1U : 0U][voice.channel];
    const float pitchBendSemitones = voice.tailControlsLatched
        ? voice.latchedPitchBendSemitones
        : channelControl.pitchBendSet
            ? (static_cast<float>(static_cast<int>(channelControl.pitchBend) - 8192) /
               8192.0F) * parameters_.pitchBendRange
            : 0.0F;
    const float pitchSemitones = voice.expressionPitchCents / 100.0F +
        pitchBendSemitones + voice.pitchEnvSemitones * voice.pitchEnv +
        voice.modulationContributions[static_cast<std::size_t>(SynthModDestination::pitchSemitones)];
    result.frequencyHz = voice.frequencyHz * std::exp2(pitchSemitones * kSemitonesToOctaves);
    result.targetFrequencyHz = voice.targetFrequencyHz;
    result.envelope = voice.envelope;
    result.envelope2 = voice.envelope2;
    result.outputPeak = voice.outputPeak;
    result.phase = voice.phase[0][0];
    result.pressure = voice.pressure;
    result.timbre = std::clamp(voice.timbre +
        (voice.tailControlsLatched ? voice.latchedTimbre :
         (channelControl.timbreSet ? channelControl.timbre : 0.0F)), 0.0F, 1.0F);
    result.effectiveCutoffHz = voice.filter.effective_cutoff();
    result.filterInputPeak = std::max(std::abs(voice.filterInputTap.l), std::abs(voice.filterInputTap.r));
    result.filterOutputPeak = std::max(std::abs(voice.filterOutputTap.l), std::abs(voice.filterOutputTap.r));
    result.oscillator1Tap = voice.oscillator1Tap;
    result.oscillator2Tap = voice.oscillator2Tap;
    result.subTap = voice.subTap;
    result.filterInputTap = voice.filterInputTap;
    result.filterOutputTap = voice.filterOutputTap;
    result.modulationSources = voice.modulationSources;
    result.modulationContributions = voice.modulationContributions;
    result.stage = voice.stage;
    result.stage2 = voice.stage2;
    result.active = voice.active;
    result.keyDown = voice.keyDown;
    result.sustained = voice.sustained;
    result.oscillatorPhases = voice.phase;
    result.subPhase = voice.subPhase;
    result.voiceLfoPhases = voice.voiceLfoPhase;
    result.voiceOutputTap = voice.voiceOutputTap;
    return result;
}

void Synthesizer::copy_state_from(const Synthesizer& other) noexcept {
    if (this == &other || sampleRate_ != other.sampleRate_ || maxVoices_ != other.maxVoices_) return;
    voices_ = other.voices_;
    detuneRatios_ = other.detuneRatios_;
    panLeft_ = other.panLeft_;
    lanePosition_ = other.lanePosition_;
    panRight_ = other.panRight_;
    laneGain_ = other.laneGain_;
    unisonGain_ = other.unisonGain_;
    panTable_ = other.panTable_;
    panTableReady_ = other.panTableReady_;
    // Retain each target-owned view, filling only slots that have no binding.
    for (std::size_t slot = 0; slot < wavetableLevelCount_.size(); ++slot) {
        if (wavetableLevelCount_[slot] != 0) continue;
        wavetableLevels_[slot] = other.wavetableLevels_[slot];
        wavetableLevelCount_[slot] = other.wavetableLevelCount_[slot];
    }
    monoNotes_ = other.monoNotes_;
    monoNoteCount_ = other.monoNoteCount_;
    channelSustain_ = other.channelSustain_;
    sharedChannelSustain_ = other.sharedChannelSustain_;
    channelControls_ = other.channelControls_;
    globalLfoPhase_ = other.globalLfoPhase_;
    globalLfoValue_ = other.globalLfoValue_;
    syncBpm_ = other.syncBpm_;
    syncBeatPosition_ = other.syncBeatPosition_;
    parameters_ = other.parameters_;
    legacyBipolarModulation_ = other.legacyBipolarModulation_;
    seed_ = other.seed_;
    ageCounter_ = other.ageCounter_;
    renderedFrames_ = other.renderedFrames_;
    stolenVoices_ = other.stolenVoices_;
    outputPeak_ = other.outputPeak_;
    subPeak_ = other.subPeak_;
    sustainPedalDown_ = other.sustainPedalDown_;
    nonFiniteOutputSeen_ = other.nonFiniteOutputSeen_;
    faulted_ = other.faulted_;
    EffectFaultStatus::clear_fault();
    tapsEnabled_ = other.tapsEnabled_;
}

bool Synthesizer::can_copy_performance_voices_from(const Synthesizer& source,
                                                   NoteToken tokenMask,
                                                   NoteToken tokenValue) const noexcept {
    if ((tokenValue & ~tokenMask) != 0U) return false;
    if (this == &source) return true;
    const bool copyFullPerformanceBank =
        tokenMask == kPerformanceTokenBit && tokenValue == kPerformanceTokenBit;
    const auto selected = [tokenMask, tokenValue](const Voice& voice) noexcept {
        return voice.active && (voice.token & tokenMask) == tokenValue;
    };
    std::size_t sourceCount = 0;
    std::size_t replaceCount = 0;
    std::size_t freeCount = 0;
    std::array<bool, 16> affectedChannels{};
    for (std::size_t i = 0; i < source.maxVoices_; ++i) {
        const Voice& voice = source.voices_[i];
        if (!selected(voice)) continue;
        if (voice.channel >= affectedChannels.size()) return false;
        affectedChannels[voice.channel] = true;
        ++sourceCount;
    }
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        const Voice& voice = voices_[i];
        if (!voice.active) {
            ++freeCount;
            continue;
        }
        if (!selected(voice)) continue;
        if (voice.channel >= affectedChannels.size()) return false;
        affectedChannels[voice.channel] = true;
        ++replaceCount;
    }
    if (sourceCount == 0 && replaceCount == 0) return true;
    if (sourceCount != 0 &&
        (sampleRate_ != source.sampleRate_ ||
         parameters_.playMode != SynthPlayMode::polyphonic ||
         source.parameters_.playMode != SynthPlayMode::polyphonic)) return false;
    if (sourceCount == 0 && parameters_.playMode != SynthPlayMode::polyphonic) return false;
    if (sourceCount > freeCount + replaceCount) return false;
    for (std::size_t channel = 0; channel < affectedChannels.size(); ++channel) {
        if (!copyFullPerformanceBank && !affectedChannels[channel]) continue;
        if (source.channelControls_[1][channel].has_same_sound_controls(
                channelControls_[1][channel])) continue;
        for (std::size_t i = 0; i < maxVoices_; ++i) {
            const Voice& voice = voices_[i];
            if (voice.active && voice.performanceSource && !voice.tailControlsLatched &&
                !selected(voice) && voice.channel == channel) return false;
        }
    }

    for (std::size_t channel = 0; channel < affectedChannels.size(); ++channel) {
        if (!affectedChannels[channel]) continue;
        bool sourcePedal = source.sustainPedalDown_;
        bool targetPedal = sustainPedalDown_;
        for (std::size_t slot = 0; slot <= kMidiSourceSlotCount; ++slot) {
            sourcePedal = sourcePedal || source.channelSustain_[1][slot][channel];
            targetPedal = targetPedal || channelSustain_[1][slot][channel];
        }
        if (sustainPedalDown_ && !sourcePedal) return false;
        if (targetPedal == sourcePedal) continue;
        for (std::size_t i = 0; i < maxVoices_; ++i) {
            const Voice& voice = voices_[i];
            if (voice.active && !selected(voice) && voice.channel == channel) return false;
        }
    }
    return true;
}

bool Synthesizer::copy_performance_voices_from(const Synthesizer& source,
                                               NoteToken tokenMask,
                                               NoteToken tokenValue) noexcept {
    if (!can_copy_performance_voices_from(source, tokenMask, tokenValue)) return false;
    if (this == &source) return true;
    const bool copyFullPerformanceBank =
        tokenMask == kPerformanceTokenBit && tokenValue == kPerformanceTokenBit;
    const auto selected = [tokenMask, tokenValue](const Voice& voice) noexcept {
        return voice.active && (voice.token & tokenMask) == tokenValue;
    };
    std::array<std::size_t, kSynthMaxVoices> targetSlots{};
    std::size_t targetSlotCount = 0;
    std::array<bool, 16> affectedChannels{};
    std::size_t sourceCount = 0;
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        if (!voices_[i].active || selected(voices_[i])) targetSlots[targetSlotCount++] = i;
        if (selected(voices_[i])) affectedChannels[voices_[i].channel] = true;
    }
    for (std::size_t i = 0; i < source.maxVoices_; ++i) {
        const Voice& voice = source.voices_[i];
        if (!selected(voice)) continue;
        affectedChannels[voice.channel] = true;
        ++sourceCount;
    }
    if (targetSlotCount < sourceCount) return false;

    for (std::size_t i = 0; i < maxVoices_; ++i) {
        if (selected(voices_[i])) voices_[i] = Voice{};
    }
    std::size_t destination = 0;
    std::uint64_t newestAge = ageCounter_;
    const std::array<std::uint8_t, 2> unison{parameters_.unison, parameters_.oscillator2Unison};
    for (std::size_t i = 0; i < source.maxVoices_; ++i) {
        const Voice& sourceVoice = source.voices_[i];
        if (!selected(sourceVoice)) continue;
        Voice migrated = sourceVoice;
        migrated.filter.copy_state_from(sourceVoice.filter);
        migrated.filter.set_cutoff(parameters_.filterCutoffHz);
        migrated.filter.set_resonance(parameters_.filterResonance);
        migrated.filter.set_mode(parameters_.filterMode);
        migrated.filter.set_drive_db(parameters_.filterDriveDb);
        migrated.filter.set_oversample(parameters_.filterOversample);
        for (std::size_t bank = 0; bank < unison.size(); ++bank) {
            for (std::size_t lane = 0; lane < unison[bank]; ++lane) {
                migrated.increment[bank][lane] = std::clamp(
                    static_cast<float>(migrated.frequencyHz / sampleRate_) *
                        detuneRatios_[bank][lane],
                    0.0F, 0.45F);
            }
        }
        migrated.subIncrement = std::clamp(
            static_cast<float>(migrated.frequencyHz / sampleRate_) *
                std::exp2(-parameters_.subOctaves),
            0.0F, 0.45F);
        if (!tapsEnabled_) {
            migrated.oscillator1Tap = {};
            migrated.oscillator2Tap = {};
            migrated.subTap = {};
            migrated.filterInputTap = {};
            migrated.filterOutputTap = {};
            migrated.voiceOutputTap = {};
        }
        voices_[targetSlots[destination++]] = migrated;
        newestAge = std::max(newestAge, migrated.age);
    }
    if (copyFullPerformanceBank) {
        channelControls_[1] = source.channelControls_[1];
        channelSustain_[1] = source.channelSustain_[1];
    } else {
        for (std::size_t channel = 0; channel < affectedChannels.size(); ++channel) {
            if (affectedChannels[channel]) {
                channelControls_[1][channel] = source.channelControls_[1][channel];
                for (std::size_t slot = 0; slot <= kMidiSourceSlotCount; ++slot)
                    channelSustain_[1][slot][channel] =
                        source.channelSustain_[1][slot][channel];
            }
        }
    }
    ageCounter_ = newestAge;
    for (std::size_t channel = 0; channel < affectedChannels.size(); ++channel) {
        if (affectedChannels[channel]) {
            if (sharedChannelSustain_[channel]) {
                bool sharedDown = source.sustainPedalDown_;
                for (std::size_t slot = 0; slot <= kMidiSourceSlotCount; ++slot) {
                    channelSustain_[0][slot][channel] =
                        source.channelSustain_[1][slot][channel] ||
                        source.sustainPedalDown_;
                    sharedDown = sharedDown || channelSustain_[0][slot][channel];
                }
                sharedChannelSustain_[channel] = sharedDown;
            }
            for (std::size_t slot = 0; slot <= kMidiSourceSlotCount; ++slot)
                channelSustain_[1][slot][channel] =
                    source.channelSustain_[1][slot][channel] ||
                    source.sustainPedalDown_;
        }
    }
    return true;
}

} // namespace divisi
