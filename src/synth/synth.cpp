#include <divisi/synth.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace divisi {
namespace {
constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kTwoPi = 2.0F * kPi;
constexpr float kCentsToOctaves = 1.0F / 1200.0F;
constexpr float kSemitonesToOctaves = 1.0F / 12.0F;
constexpr double kMinSampleRate = 8000.0;
constexpr double kMaxSampleRate = 384000.0;

[[nodiscard]] std::uint64_t mixBits(std::uint64_t value) noexcept {
    value += 0x9E3779B97F4A7C15ULL;
    value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31U);
}

[[nodiscard]] float unitFromBits(std::uint64_t bits) noexcept {
    constexpr double scale = 1.0 / 9007199254740992.0;
    return static_cast<float>(static_cast<double>(bits >> 11U) * scale);
}

[[nodiscard]] float polyBlep(float phase, float increment) noexcept {
    if (increment <= 0.0F || increment >= 0.5F) {
        return 0.0F;
    }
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
    if (shifted >= 1.0F) {
        shifted -= 1.0F;
    }
    return raw + polyBlep(phase, increment) - polyBlep(shifted, increment);
}

[[nodiscard]] float oscillatorSample(SynthWaveform waveform, float phase, float increment,
                                     float& triangle, std::uint64_t& noiseState) noexcept {
    switch (waveform) {
    case SynthWaveform::sine:
        return std::sin(kTwoPi * phase);
    case SynthWaveform::triangle: {
        const float square = squareSample(phase, increment);
        triangle -= square * (4.0F * increment);
        if (triangle > 1.0F) {
            triangle = 1.0F;
        } else if (triangle < -1.0F) {
            triangle = -1.0F;
        }
        return triangle;
    }
    case SynthWaveform::saw:
        return 2.0F * phase - 1.0F - polyBlep(phase, increment);
    case SynthWaveform::square:
        return squareSample(phase, increment);
    case SynthWaveform::noise: {
        std::uint64_t x = noiseState;
        x ^= x << 13U;
        x ^= x >> 7U;
        x ^= x << 17U;
        noiseState = x == 0 ? 0xA341316CULL : x;
        return unitFromBits(noiseState) * 2.0F - 1.0F;
    }
    }
    return 0.0F;
}

[[nodiscard]] std::uint64_t noiseSeed(std::uint64_t seed, NoteToken token,
                                      std::size_t bank, std::size_t lane) noexcept {
    std::uint64_t state = mixBits(seed ^ mixBits(token));
    state = mixBits(state ^ (0xD6E8FEB86659FD93ULL * (bank + 1U)));
    state = mixBits(state ^ (0xA5A3564E27F8862FULL * (lane + 1U)));
    return state == 0 ? 0x9E3779B9ULL : state;
}

[[nodiscard]] SynthWaveform validWaveform(SynthWaveform value) noexcept {
    const auto raw = static_cast<std::uint8_t>(value);
    return raw <= static_cast<std::uint8_t>(SynthWaveform::noise) ? value : SynthWaveform::saw;
}

[[nodiscard]] ParamSpec makeSpec(const char* key, const char* name, const char* unit,
                                 double minimum, double maximum, double defaultValue,
                                 ParamValueType type = ParamValueType::continuous) {
    ParamSpec result{key, name, unit, minimum, maximum, defaultValue, true, false, false};
    result.valueType = type;
    return result;
}
} // namespace

Synthesizer::Synthesizer(const SynthConfig& config) noexcept {
    (void)prepare(config);
    setParameters(parameters_);
}

float Synthesizer::sanitize(float value, float low, float high, float fallback) noexcept {
    if (!std::isfinite(value)) {
        return fallback;
    }
    return std::clamp(value, low, high);
}

bool Synthesizer::prepare(const SynthConfig& config) noexcept {
    if (!std::isfinite(config.sampleRate) || config.sampleRate < kMinSampleRate ||
        config.sampleRate > kMaxSampleRate || config.maxVoices == 0 ||
        config.maxVoices > kSynthMaxVoices) {
        return false;
    }
    sampleRate_ = config.sampleRate;
    maxVoices_ = config.maxVoices;
    seed_ = config.seed;
    reset();
    refreshOscillatorRatios();
    return true;
}

void Synthesizer::setParameters(const SynthParameters& parameters) noexcept {
    parameters_.level = sanitize(parameters.level, 0.0F, 2.0F, 0.72F);
    parameters_.unison = static_cast<std::uint8_t>(std::clamp<unsigned>(parameters.unison, 1U,
                                                                        static_cast<unsigned>(kSynthMaxUnison)));
    parameters_.detuneCents = sanitize(parameters.detuneCents, 0.0F, 100.0F, 22.0F);
    parameters_.stereoWidth = sanitize(parameters.stereoWidth, 0.0F, 1.0F, 0.82F);
    parameters_.attackMs = sanitize(parameters.attackMs, 0.0F, 10000.0F, 24.0F);
    parameters_.decayMs = sanitize(parameters.decayMs, 0.0F, 10000.0F, 180.0F);
    parameters_.sustain = sanitize(parameters.sustain, 0.0F, 1.0F, 0.78F);
    parameters_.releaseMs = sanitize(parameters.releaseMs, 0.0F, 30000.0F, 420.0F);
    parameters_.subLevel = sanitize(parameters.subLevel, 0.0F, 1.0F, 0.28F);
    parameters_.subOctaves = sanitize(parameters.subOctaves, 0.0F, 4.0F, 1.0F);
    parameters_.pitchEnvSemitones = sanitize(parameters.pitchEnvSemitones, -48.0F, 48.0F, 0.0F);
    parameters_.pitchEnvDecayMs = sanitize(parameters.pitchEnvDecayMs, 0.0F, 2000.0F, 120.0F);
    parameters_.oscillator2Level = sanitize(parameters.oscillator2Level, 0.0F, 1.0F, 0.22F);
    parameters_.waveform = validWaveform(parameters.waveform);
    parameters_.oscillator2Waveform = validWaveform(parameters.oscillator2Waveform);
    refreshOscillatorRatios();
}

SynthParameters Synthesizer::parameters() const noexcept {
    return parameters_;
}

void Synthesizer::setParameter(SynthParameter parameterId, double value) noexcept {
    const float numeric = std::isfinite(value)
        ? static_cast<float>(std::clamp(value, -1000000.0, 1000000.0))
        : 0.0F;
    switch (parameterId) {
    case SynthParameter::level: parameters_.level = numeric; break;
    case SynthParameter::unison:
        parameters_.unison = static_cast<std::uint8_t>(std::clamp(std::lround(numeric), 1L,
                                                                  static_cast<long>(kSynthMaxUnison)));
        break;
    case SynthParameter::detuneCents: parameters_.detuneCents = numeric; break;
    case SynthParameter::stereoWidth: parameters_.stereoWidth = numeric; break;
    case SynthParameter::attackMs: parameters_.attackMs = numeric; break;
    case SynthParameter::decayMs: parameters_.decayMs = numeric; break;
    case SynthParameter::sustain: parameters_.sustain = numeric; break;
    case SynthParameter::releaseMs: parameters_.releaseMs = numeric; break;
    case SynthParameter::subLevel: parameters_.subLevel = numeric; break;
    case SynthParameter::subOctaves: parameters_.subOctaves = numeric; break;
    case SynthParameter::oscillator2Level: parameters_.oscillator2Level = numeric; break;
    case SynthParameter::pitchEnvSemitones: parameters_.pitchEnvSemitones = numeric; break;
    case SynthParameter::pitchEnvDecayMs: parameters_.pitchEnvDecayMs = numeric; break;
    case SynthParameter::waveform:
        parameters_.waveform = static_cast<SynthWaveform>(std::clamp(std::lround(numeric), 0L, 4L));
        break;
    case SynthParameter::oscillator2Waveform:
        parameters_.oscillator2Waveform = static_cast<SynthWaveform>(std::clamp(std::lround(numeric), 0L, 4L));
        break;
    }
    setParameters(parameters_);
}

double Synthesizer::parameter(SynthParameter parameterId) const noexcept {
    switch (parameterId) {
    case SynthParameter::level: return parameters_.level;
    case SynthParameter::unison: return parameters_.unison;
    case SynthParameter::detuneCents: return parameters_.detuneCents;
    case SynthParameter::stereoWidth: return parameters_.stereoWidth;
    case SynthParameter::attackMs: return parameters_.attackMs;
    case SynthParameter::decayMs: return parameters_.decayMs;
    case SynthParameter::sustain: return parameters_.sustain;
    case SynthParameter::releaseMs: return parameters_.releaseMs;
    case SynthParameter::subLevel: return parameters_.subLevel;
    case SynthParameter::subOctaves: return parameters_.subOctaves;
    case SynthParameter::oscillator2Level: return parameters_.oscillator2Level;
    case SynthParameter::waveform: return static_cast<double>(parameters_.waveform);
    case SynthParameter::oscillator2Waveform: return static_cast<double>(parameters_.oscillator2Waveform);
    case SynthParameter::pitchEnvSemitones: return parameters_.pitchEnvSemitones;
    case SynthParameter::pitchEnvDecayMs: return parameters_.pitchEnvDecayMs;
    }
    return 0.0;
}

void Synthesizer::refreshOscillatorRatios() noexcept {
    const std::size_t count = parameters_.unison;
    unisonGain_ = 1.0F / std::sqrt(static_cast<float>(count));
    const float detune = parameters_.detuneCents;
    const float width = parameters_.stereoWidth;
    for (std::size_t i = 0; i < kSynthMaxUnison; ++i) {
        if (i >= count) {
            detuneRatios_[i] = 1.0F;
            panLeft_[i] = panRight_[i] = 0.70710678F;
            continue;
        }
        const float position = count == 1 ? 0.0F :
            (2.0F * static_cast<float>(i) / static_cast<float>(count - 1U)) - 1.0F;
        detuneRatios_[i] = std::exp2(position * detune * kCentsToOctaves);
        const float pan = position * width;
        const float angle = (pan + 1.0F) * (kPi * 0.25F);
        panLeft_[i] = std::cos(angle);
        panRight_[i] = std::sin(angle);
    }
    for (std::size_t v = 0; v < maxVoices_; ++v) {
        Voice& voice = voices_[v];
        if (!voice.active) {
            continue;
        }
        const float subRatio = std::exp2(-parameters_.subOctaves);
        voice.subIncrement = std::clamp(static_cast<float>(voice.frequencyHz / sampleRate_) * subRatio,
                                        0.0F, 0.45F);
        for (std::size_t i = 0; i < count; ++i) {
            const float inc = static_cast<float>(voice.frequencyHz / sampleRate_) * detuneRatios_[i];
            voice.increment[0][i] = voice.increment[1][i] = std::clamp(inc, 0.0F, 0.45F);
        }
    }
}

void Synthesizer::startVoice(Voice& voice, NoteToken token, std::uint8_t midiNote, float velocity) noexcept {
    voice = Voice{};
    voice.token = token;
    voice.midiNote = std::min<std::uint8_t>(midiNote, 127U);
    voice.velocity = velocity * velocity;
    voice.frequencyHz = static_cast<float>(440.0 * std::exp2((static_cast<double>(voice.midiNote) - 69.0) / 12.0));
    voice.age = ++ageCounter_;
    voice.active = true;
    voice.keyDown = true;
    voice.stage = SynthEnvelopeStage::attack;
    voice.pitchEnvSemitones = parameters_.pitchEnvSemitones;
    const double attackSamples = std::round(sampleRate_ * parameters_.attackMs * 0.001);
    if (attackSamples <= 0.0) {
        voice.envelope = 1.0F;
        const double decaySamples = std::round(sampleRate_ * parameters_.decayMs * 0.001);
        if (decaySamples <= 0.0 || parameters_.sustain >= 1.0F) {
            voice.envelope = parameters_.sustain >= 1.0F ? 1.0F : parameters_.sustain;
            voice.stage = SynthEnvelopeStage::sustain;
        } else {
            voice.stage = SynthEnvelopeStage::decay;
            voice.decayStep = (1.0F - parameters_.sustain) / static_cast<float>(decaySamples);
        }
    } else {
        voice.attackStep = 1.0F / static_cast<float>(attackSamples);
    }
    const double pitchSamples = std::round(sampleRate_ * parameters_.pitchEnvDecayMs * 0.001);
    if (voice.pitchEnvSemitones != 0.0F && pitchSamples > 0.0) {
        voice.pitchEnv = 1.0F;
        voice.pitchEnvDecayStep = 1.0F / static_cast<float>(pitchSamples);
    }
    const float subRatio = std::exp2(-parameters_.subOctaves);
    voice.subIncrement = std::clamp(static_cast<float>(voice.frequencyHz / sampleRate_) * subRatio,
                                    0.0F, 0.45F);
    for (std::size_t bank = 0; bank < 2; ++bank) {
        for (std::size_t lane = 0; lane < kSynthMaxUnison; ++lane) {
            const std::uint64_t h = mixBits(seed_ ^ mixBits(token) ^
                (0xD6E8FEB86659FD93ULL * (bank + 1U)) ^
                (0xA5A3564E27F8862FULL * (lane + 1U)));
            voice.phase[bank][lane] = unitFromBits(h);
            voice.noiseState[bank][lane] = noiseSeed(seed_, token, bank, lane);
            voice.triangle[bank][lane] = 4.0F * std::abs(voice.phase[bank][lane] - 0.5F) - 1.0F;
            const float inc = static_cast<float>(voice.frequencyHz / sampleRate_) * detuneRatios_[lane];
            voice.increment[bank][lane] = std::clamp(inc, 0.0F, 0.45F);
        }
    }
}

void Synthesizer::noteOn(NoteToken token, std::uint8_t midiNote, float velocity) noexcept {
    if (!std::isfinite(velocity)) {
        velocity = 0.0F;
    }
    velocity = std::clamp(velocity, 0.0F, 1.0F);
    if (velocity <= 0.0F) {
        noteOff(token);
        return;
    }
    Voice* target = nullptr;
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        if (voices_[i].active && voices_[i].token == token) {
            target = &voices_[i];
            break;
        }
    }
    if (target == nullptr) {
        for (std::size_t i = 0; i < maxVoices_; ++i) {
            if (!voices_[i].active) {
                target = &voices_[i];
                break;
            }
        }
    }
    if (target == nullptr) {
        std::size_t candidate = maxVoices_;
        for (std::size_t i = 0; i < maxVoices_; ++i) {
            if (voices_[i].stage != SynthEnvelopeStage::release) {
                continue;
            }
            if (candidate == maxVoices_ || voices_[i].envelope < voices_[candidate].envelope ||
                (voices_[i].envelope == voices_[candidate].envelope && voices_[i].age < voices_[candidate].age)) {
                candidate = i;
            }
        }
        if (candidate == maxVoices_) {
            candidate = 0;
            for (std::size_t i = 1; i < maxVoices_; ++i) {
                if (voices_[i].age < voices_[candidate].age) {
                    candidate = i;
                }
            }
        }
        target = &voices_[candidate];
        ++stolenVoices_;
    }
    startVoice(*target, token, midiNote, velocity);
}

void Synthesizer::releaseVoice(Voice& voice) noexcept {
    if (!voice.active) {
        return;
    }
    voice.keyDown = false;
    voice.sustained = false;
    const double releaseSamples = std::round(sampleRate_ * parameters_.releaseMs * 0.001);
    if (releaseSamples <= 0.0 || voice.envelope <= 0.0F) {
        voice = Voice{};
        return;
    }
    voice.stage = SynthEnvelopeStage::release;
    voice.releaseStep = voice.envelope / static_cast<float>(releaseSamples);
}

void Synthesizer::noteOff(NoteToken token) noexcept {
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active || voice.token != token || !voice.keyDown) {
            continue;
        }
        voice.keyDown = false;
        if (sustainPedalDown_) {
            voice.sustained = true;
        } else {
            releaseVoice(voice);
        }
    }
}

void Synthesizer::setSustainPedal(bool down) noexcept {
    if (sustainPedalDown_ == down) {
        return;
    }
    sustainPedalDown_ = down;
    if (!down) {
        for (std::size_t i = 0; i < maxVoices_; ++i) {
            Voice& voice = voices_[i];
            if (voice.active && voice.sustained && !voice.keyDown) {
                releaseVoice(voice);
            }
        }
    }
}

void Synthesizer::allNotesOff(bool immediate) noexcept {
    sustainPedalDown_ = false;
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active) {
            continue;
        }
        if (immediate) {
            voice = Voice{};
        } else {
            voice.keyDown = false;
            releaseVoice(voice);
        }
    }
}

void Synthesizer::reset() noexcept {
    for (Voice& voice : voices_) {
        voice = Voice{};
    }
    ageCounter_ = 0;
    renderedFrames_ = 0;
    stolenVoices_ = 0;
    outputPeak_ = 0.0F;
    subPeak_ = 0.0F;
    sustainPedalDown_ = false;
    nonFiniteOutputSeen_ = false;
}

Stereo Synthesizer::renderVoice(Voice& voice) noexcept {
    Stereo output{};
    if (!voice.active) {
        return output;
    }
    const float pitchRatio = voice.pitchEnv > 0.0F && voice.pitchEnvSemitones != 0.0F
        ? std::exp2(voice.pitchEnvSemitones * voice.pitchEnv * kSemitonesToOctaves)
        : 1.0F;
    const std::size_t unison = parameters_.unison;
    const float envelopeGain = voice.envelope * voice.velocity * parameters_.level * unisonGain_;
    const float subGain = voice.envelope * voice.velocity * parameters_.level * parameters_.subLevel;
    float left = 0.0F;
    float right = 0.0F;
    for (std::size_t bank = 0; bank < 2; ++bank) {
        const SynthWaveform waveform = bank == 0 ? parameters_.waveform : parameters_.oscillator2Waveform;
        const float bankGain = bank == 0 ? 1.0F : parameters_.oscillator2Level;
        for (std::size_t lane = 0; lane < unison; ++lane) {
            float increment = voice.increment[bank][lane] * pitchRatio;
            increment = std::clamp(increment, 0.0F, 0.45F);
            const float sample = oscillatorSample(waveform, voice.phase[bank][lane], increment,
                                                  voice.triangle[bank][lane], voice.noiseState[bank][lane]);
            const float gain = sample * envelopeGain * bankGain;
            left += gain * panLeft_[lane];
            right += gain * panRight_[lane];
            float next = voice.phase[bank][lane] + increment;
            if (next >= 1.0F) {
                next -= 1.0F;
            }
            voice.phase[bank][lane] = next;
        }
    }
    const float subIncrement = std::clamp(voice.subIncrement * pitchRatio, 0.0F, 0.45F);
    const float subSample = std::sin(kTwoPi * voice.subPhase) * subGain;
    const float nextSub = voice.subPhase + subIncrement;
    voice.subPhase = nextSub >= 1.0F ? nextSub - 1.0F : nextSub;
    left += subSample;
    right += subSample;
    subPeak_ = std::max(subPeak_, std::abs(subSample));
    voice.outputPeak = std::max(std::abs(left), std::abs(right));

    switch (voice.stage) {
    case SynthEnvelopeStage::attack:
        voice.envelope += voice.attackStep;
        if (voice.envelope >= 1.0F) {
            voice.envelope = 1.0F;
            if (parameters_.decayMs <= 0.0F || parameters_.sustain >= 1.0F) {
                voice.envelope = parameters_.sustain;
                voice.stage = SynthEnvelopeStage::sustain;
            } else {
                const double decaySamples = std::round(sampleRate_ * parameters_.decayMs * 0.001);
                if (decaySamples <= 0.0) {
                    voice.envelope = parameters_.sustain;
                    voice.stage = SynthEnvelopeStage::sustain;
                } else {
                    voice.decayStep = (1.0F - parameters_.sustain) / static_cast<float>(decaySamples);
                    voice.stage = SynthEnvelopeStage::decay;
                }
            }
        }
        break;
    case SynthEnvelopeStage::decay:
        voice.envelope -= voice.decayStep;
        if (voice.envelope <= parameters_.sustain) {
            voice.envelope = parameters_.sustain;
            voice.stage = SynthEnvelopeStage::sustain;
        }
        break;
    case SynthEnvelopeStage::release:
        voice.envelope -= voice.releaseStep;
        if (voice.envelope <= 0.0F) {
            voice = Voice{};
        }
        break;
    case SynthEnvelopeStage::idle:
    case SynthEnvelopeStage::sustain:
        break;
    }
    if (voice.pitchEnv > 0.0F) {
        voice.pitchEnv = std::max(0.0F, voice.pitchEnv - voice.pitchEnvDecayStep);
    }
    return {left, right};
}

Stereo Synthesizer::renderFrame() noexcept {
    Stereo mixed{};
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        const Stereo voice = renderVoice(voices_[i]);
        mixed.l += voice.l;
        mixed.r += voice.r;
    }
    if (!std::isfinite(mixed.l) || !std::isfinite(mixed.r)) {
        nonFiniteOutputSeen_ = true;
        mixed = {};
    }
    outputPeak_ = std::max(outputPeak_, std::max(std::abs(mixed.l), std::abs(mixed.r)));
    ++renderedFrames_;
    return mixed;
}

void Synthesizer::render(Stereo* output, std::uint32_t frames) noexcept {
    if (output == nullptr) {
        return;
    }
    outputPeak_ = 0.0F;
    subPeak_ = 0.0F;
    for (std::uint32_t i = 0; i < frames; ++i) {
        output[i] = renderFrame();
    }
}

void Synthesizer::copy_state_from(const Synthesizer& other) noexcept {
    if (this == &other || sampleRate_ != other.sampleRate_ || maxVoices_ != other.maxVoices_) {
        return;
    }
    voices_ = other.voices_;
    detuneRatios_ = other.detuneRatios_;
    panLeft_ = other.panLeft_;
    unisonGain_ = other.unisonGain_;
    panRight_ = other.panRight_;
    parameters_ = other.parameters_;
    seed_ = other.seed_;
    ageCounter_ = other.ageCounter_;
    renderedFrames_ = other.renderedFrames_;
    stolenVoices_ = other.stolenVoices_;
    outputPeak_ = other.outputPeak_;
    subPeak_ = other.subPeak_;
    sustainPedalDown_ = other.sustainPedalDown_;
    nonFiniteOutputSeen_ = other.nonFiniteOutputSeen_;
}
Stereo Synthesizer::renderSample() noexcept {
    outputPeak_ = 0.0F;
    subPeak_ = 0.0F;
    return renderFrame();
}

SynthInspection Synthesizer::inspect() const noexcept {
    SynthInspection result{};
    result.outputPeak = outputPeak_;
    result.subPeak = subPeak_;
    result.renderedFrames = renderedFrames_;
    result.stolenVoices = stolenVoices_;
    result.nonFiniteOutputSeen = nonFiniteOutputSeen_;
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        const Voice& voice = voices_[i];
        if (!voice.active) {
            continue;
        }
        ++result.activeVoices;
        if (voice.keyDown || voice.sustained) {
            ++result.heldVoices;
        }
        if (voice.stage == SynthEnvelopeStage::release) {
            ++result.releasingVoices;
        }
    }
    return result;
}

SynthVoiceInfo Synthesizer::inspectVoice(std::size_t index) const noexcept {
    if (index >= maxVoices_) {
        return {};
    }
    const Voice& voice = voices_[index];
    return {voice.token, voice.midiNote, voice.frequencyHz, voice.envelope, voice.outputPeak,
            voice.phase[0][0], voice.stage, voice.active, voice.keyDown, voice.sustained};
}

std::span<const ParamSpec> synthParameterSpecs() noexcept {
    static const std::array<ParamSpec, 15> specs{
        makeSpec("level", "Level", "linear", 0.0, 2.0, 0.72),
        makeSpec("unison", "Unison", "voices", 1.0, 16.0, 7.0, ParamValueType::discrete),
        makeSpec("detune_cents", "Detune", "cents", 0.0, 100.0, 22.0),
        makeSpec("stereo_width", "Stereo width", "normalized", 0.0, 1.0, 0.82),
        makeSpec("attack_ms", "Attack", "ms", 0.0, 10000.0, 24.0),
        makeSpec("decay_ms", "Decay", "ms", 0.0, 10000.0, 180.0),
        makeSpec("sustain", "Sustain", "normalized", 0.0, 1.0, 0.78),
        makeSpec("release_ms", "Release", "ms", 0.0, 30000.0, 420.0),
        makeSpec("sub_level", "Sub level", "linear", 0.0, 1.0, 0.28),
        makeSpec("sub_octaves", "Sub octave offset", "octaves", 0.0, 4.0, 1.0),
        makeSpec("oscillator2_level", "Oscillator 2 level", "linear", 0.0, 1.0, 0.22),
        makeSpec("waveform", "Oscillator 1 waveform", "enum", 0.0, 4.0, 2.0, ParamValueType::discrete),
        makeSpec("oscillator2_waveform", "Oscillator 2 waveform", "enum", 0.0, 4.0, 2.0, ParamValueType::discrete),
        makeSpec("pitch_env_semitones", "Pitch envelope", "semitones", -48.0, 48.0, 0.0),
        makeSpec("pitch_env_decay_ms", "Pitch envelope decay", "ms", 0.0, 2000.0, 120.0),
    };
    return specs;
}

} // namespace divisi
