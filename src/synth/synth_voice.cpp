#include <divisi/synth.hpp>

#include <algorithm>
#include <cmath>

namespace divisi {
constexpr NoteToken kPerformanceTokenBit = 1ULL << 63U;
namespace {
[[nodiscard]] std::uint64_t hash64(std::uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31U);
}
[[nodiscard]] float fraction(std::uint64_t bits) noexcept {
    return static_cast<float>(static_cast<double>(bits >> 11U) * (1.0 / 9007199254740992.0));
}
[[nodiscard]] std::uint64_t noiseSeed(std::uint64_t stableSeed, std::size_t bank,
                                      std::size_t lane, bool explicitSeed) noexcept {
    const std::uint64_t bankSalt = 0xD6E8FEB86659FD93ULL * (bank + 1U);
    const std::uint64_t laneSalt = 0xA5A3564E27F8862FULL * (lane + 1U);
    const auto state = explicitSeed
        ? hash64(hash64(hash64(stableSeed) ^ bankSalt) ^ laneSalt)
        : hash64(stableSeed ^ bankSalt ^ laneSalt);
    return state == 0 ? 0x9E3779B9ULL : state;
}
[[nodiscard]] float wrap(float phase) noexcept {
    phase -= std::floor(phase);
    return phase < 0.0F ? phase + 1.0F : phase;
}

void beginEnvelope(float& value, float& attackStep, float& decayStep,
                   SynthEnvelopeStage& stage, double sampleRate,
                   float attackMs, float decayMs, float sustain) noexcept {
    attackStep = 0.0F;
    decayStep = 0.0F;
    const double attackFrames = std::round(sampleRate * attackMs * 0.001);
    if (attackFrames <= 0.0) {
        value = 1.0F;
        const double decayFrames = std::round(sampleRate * decayMs * 0.001);
        if (decayFrames <= 0.0 || sustain >= 1.0F) {
            value = sustain;
            stage = SynthEnvelopeStage::sustain;
        } else {
            decayStep = (1.0F - sustain) / static_cast<float>(decayFrames);
            stage = SynthEnvelopeStage::decay;
        }
    } else {
        value = 0.0F;
        attackStep = 1.0F / static_cast<float>(attackFrames);
        stage = SynthEnvelopeStage::attack;
    }
}
} // namespace

void Synthesizer::startVoice(Voice& voice, NoteToken token, std::uint8_t midiNote,
                             float velocity, std::uint8_t channel, std::uint64_t stableSeed,
                             bool explicitSeed, std::uint8_t sourceSlot) noexcept {
    voice = Voice{};
    voice.filter.prepare(sampleRate_);
    voice.filter.set_cutoff(parameters_.filterCutoffHz);
    voice.filter.set_resonance(parameters_.filterResonance);
    voice.filter.set_mode(parameters_.filterMode);
    (void)voice.filter.set_parameter(ParameterId::filter_drive_db, parameters_.filterDriveDb);
    (void)voice.filter.set_parameter(ParameterId::filter_oversample, parameters_.filterOversample ? 1.0F : 0.0F);

    voice.token = token;
    voice.channel = std::min<std::uint8_t>(channel, 15U);
    voice.performanceSource = (token & kPerformanceTokenBit) != 0U;
    voice.sourceSlot = sourceSlot;
    voice.deterministicSeed = stableSeed;
    voice.explicitSeed = explicitSeed;
    voice.midiNote = std::min<std::uint8_t>(midiNote, 127U);
    voice.velocity = velocity;
    voice.frequencyHz = static_cast<float>(440.0 * std::exp2((static_cast<double>(voice.midiNote) - 69.0) / 12.0));
    voice.targetFrequencyHz = voice.frequencyHz;
    voice.age = ++ageCounter_;
    voice.active = true;
    voice.keyDown = true;
    voice.stage = SynthEnvelopeStage::idle;
    voice.stage2 = SynthEnvelopeStage::idle;
    beginEnvelope(voice.envelope, voice.attackStep, voice.decayStep, voice.stage,
                  sampleRate_, parameters_.attackMs, parameters_.decayMs, parameters_.sustain);
    beginEnvelope(voice.envelope2, voice.attack2Step, voice.decay2Step, voice.stage2,
                  sampleRate_, parameters_.envelope2AttackMs, parameters_.envelope2DecayMs,
                  parameters_.envelope2Sustain);
    voice.pitchEnvSemitones = parameters_.pitchEnvSemitones;
    const double pitchFrames = std::round(sampleRate_ * parameters_.pitchEnvDecayMs * 0.001);
    if (voice.pitchEnvSemitones != 0.0F && pitchFrames > 0.0) {
        voice.pitchEnv = 1.0F;
        voice.pitchEnvDecayStep = 1.0F / static_cast<float>(pitchFrames);
    }
    voice.subIncrement = std::clamp(static_cast<float>(voice.frequencyHz / sampleRate_) *
                                    std::exp2(-parameters_.subOctaves), 0.0F, 0.45F);
    for (std::size_t bank = 0; bank < 2; ++bank) {
        const bool randomPhase = bank == 0 ? parameters_.oscillator1PhaseRandom : parameters_.oscillator2PhaseRandom;
        const float phaseStart = bank == 0 ? parameters_.oscillator1PhaseStart : parameters_.oscillator2PhaseStart;
        const std::size_t count = bank == 0 ? parameters_.unison : parameters_.oscillator2Unison;
        const float drift = bank == 0 ? parameters_.oscillator1DriftCents : parameters_.oscillator2DriftCents;
        const float driftRate = bank == 0 ? parameters_.oscillator1DriftHz : parameters_.oscillator2DriftHz;
        (void)drift;
        (void)driftRate;
        for (std::size_t lane = 0; lane < kSynthMaxUnison; ++lane) {
            const std::uint64_t h = hash64(stableSeed ^
                (0xD6E8FEB86659FD93ULL * (bank + 1U)) ^
                (0xA5A3564E27F8862FULL * (lane + 1U)));
            const float start = randomPhase ? fraction(h) : 0.0F;
            voice.phase[bank][lane] = wrap(start + phaseStart);
            voice.noiseState[bank][lane] = noiseSeed(stableSeed, bank, lane, explicitSeed);
            voice.triangle[bank][lane] = 4.0F * std::abs(voice.phase[bank][lane] - 0.5F) - 1.0F;
            voice.driftPhase[bank][lane] = fraction(hash64(h ^ 0xA24BAED4963EE407ULL));
            voice.increment[bank][lane] = std::clamp(
                static_cast<float>(voice.frequencyHz / sampleRate_) * detuneRatios_[bank][lane], 0.0F, 0.45F);
        }
        const std::size_t lfoIndex = bank;
        const std::uint64_t lfoSeed = explicitSeed ? stableSeed : (seed_ ^ token);
        voice.voiceLfoPhase[lfoIndex] = fraction(hash64(lfoSeed ^ (0x9E3779B97F4A7C15ULL * (lfoIndex + 1U))));
        (void)count;
    }
}

void Synthesizer::retargetVoice(Voice& voice, NoteToken token, std::uint8_t midiNote,
                                float velocity, std::uint8_t channel, bool legato,
                                std::uint64_t stableSeed, bool explicitSeed,
                                std::uint8_t sourceSlot) noexcept {
    const Voice previous = voice;
    const float startingFrequency = voice.frequencyHz;
    startVoice(voice, token, midiNote, velocity, channel, stableSeed, explicitSeed,
               sourceSlot);
    if (legato) {
        voice.envelope = previous.envelope;
        voice.envelope2 = previous.envelope2;
        voice.attackStep = previous.attackStep;
        voice.decayStep = previous.decayStep;
        voice.releaseStep = previous.releaseStep;
        voice.attack2Step = previous.attack2Step;
        voice.decay2Step = previous.decay2Step;
        voice.release2Step = previous.release2Step;
        voice.stage = previous.stage;
        voice.stage2 = previous.stage2;
    }
    if (legato || !parameters_.oscillator1PhaseRetrigger) {
        voice.phase[0] = previous.phase[0];
        voice.triangle[0] = previous.triangle[0];
        voice.noiseState[0] = previous.noiseState[0];
        voice.driftPhase[0] = previous.driftPhase[0];
    }
    if (legato || !parameters_.oscillator2PhaseRetrigger) {
        voice.phase[1] = previous.phase[1];
        voice.triangle[1] = previous.triangle[1];
        voice.noiseState[1] = previous.noiseState[1];
        voice.driftPhase[1] = previous.driftPhase[1];
    }
    if (legato) {
        voice.filter.copy_state_from(previous.filter);
        voice.voiceLfoPhase = previous.voiceLfoPhase;
    }
    const double glideFrames = std::round(sampleRate_ * parameters_.glideMs * 0.001);
    if (startingFrequency > 0.0F && parameters_.glideMs > 0.0F) {
        voice.frequencyHz = startingFrequency;
        voice.glideSamples = static_cast<std::uint64_t>(std::max(1.0, glideFrames));
        voice.glideStep = (voice.targetFrequencyHz - startingFrequency) / static_cast<float>(voice.glideSamples);
    }
}

void Synthesizer::releaseEnvelope(Voice& voice, bool second) noexcept {
    float& value = second ? voice.envelope2 : voice.envelope;
    float& step = second ? voice.release2Step : voice.releaseStep;
    SynthEnvelopeStage& stage = second ? voice.stage2 : voice.stage;
    const float releaseMs = second ? parameters_.envelope2ReleaseMs : parameters_.releaseMs;
    const double releaseFrames = std::round(sampleRate_ * releaseMs * 0.001);
    if (releaseFrames <= 0.0 || value <= 0.0F) {
        value = 0.0F;
        stage = SynthEnvelopeStage::idle;
    } else {
        stage = SynthEnvelopeStage::release;
        step = value / static_cast<float>(releaseFrames);
    }
}

void Synthesizer::releaseVoice(Voice& voice) noexcept {
    if (!voice.active) return;
    voice.keyDown = false;
    voice.sustained = false;
    releaseEnvelope(voice, false);
    releaseEnvelope(voice, true);
    if (voice.stage == SynthEnvelopeStage::idle && voice.stage2 == SynthEnvelopeStage::idle)
        voice = Voice{};
}

void Synthesizer::noteOn(NoteToken token, std::uint8_t midiNote, float velocity) noexcept {
    noteOn(0, token, midiNote, velocity);
}

void Synthesizer::noteOn(std::uint8_t channel, NoteToken token, std::uint8_t midiNote,
                         float velocity, std::uint8_t sourceSlot) noexcept {
    noteOnImpl(channel, token, midiNote, velocity, seed_ ^ hash64(token), false,
               sourceSlot);
}

void Synthesizer::noteOnWithSeed(std::uint8_t channel, NoteToken token, std::uint8_t midiNote,
                                 float velocity, std::uint64_t stableSeed,
                                 std::uint8_t sourceSlot) noexcept {
    noteOnImpl(channel, token, midiNote, velocity, stableSeed, true, sourceSlot);
}

void Synthesizer::noteOnImpl(std::uint8_t channel, NoteToken token, std::uint8_t midiNote,
                             float velocity, std::uint64_t stableSeed, bool explicitSeed,
                             std::uint8_t sourceSlot) noexcept {
    if (channel >= channelSustain_[0][0].size()) return;
    if (!std::isfinite(velocity)) velocity = 0.0F;
    velocity = std::clamp(velocity, 0.0F, 1.0F);
    if (velocity <= 0.0F) {
        noteOff(token, channel);
        return;
    }
    midiNote = std::min<std::uint8_t>(midiNote, 127U);
    if (parameters_.playMode != SynthPlayMode::polyphonic) {
        std::size_t found = monoNoteCount_;
        for (std::size_t i = 0; i < monoNoteCount_; ++i) {
            if (monoNotes_[i].token == token && monoNotes_[i].channel == channel) { found = i; break; }
        }
        if (found == monoNoteCount_) {
            if (monoNoteCount_ == monoNotes_.size()) removeMonoNote(0);
            found = monoNoteCount_++;
        }
        monoNotes_[found] = {token, channel, midiNote, velocity, 0.0F, 0.0F, 0.0F,
                             true, stableSeed, explicitSeed, false,
                             (token & kPerformanceTokenBit) != 0U, sourceSlot};
        updateMonoTop(parameters_.playMode == SynthPlayMode::mono);
        return;
    }
    Voice* target = nullptr;
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        if (voices_[i].active && voices_[i].token == token && voices_[i].channel == channel) {
            target = &voices_[i];
            break;
        }
    }
    if (target != nullptr) {
        retargetVoice(*target, token, midiNote, velocity, channel, false, stableSeed,
                      explicitSeed, sourceSlot);
        return;
    }
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        if (!voices_[i].active) { target = &voices_[i]; break; }
    }
    if (target == nullptr) {
        std::size_t candidate = maxVoices_;
        for (std::size_t i = 0; i < maxVoices_; ++i) {
            if (voices_[i].stage != SynthEnvelopeStage::release) continue;
            if (candidate == maxVoices_ || voices_[i].envelope < voices_[candidate].envelope ||
                (voices_[i].envelope == voices_[candidate].envelope && voices_[i].age < voices_[candidate].age))
                candidate = i;
        }
        if (candidate == maxVoices_) {
            candidate = 0;
            for (std::size_t i = 1; i < maxVoices_; ++i)
                if (voices_[i].age < voices_[candidate].age) candidate = i;
        }
        target = &voices_[candidate];
        ++stolenVoices_;
    }
    startVoice(*target, token, midiNote, velocity, channel, stableSeed, explicitSeed,
               sourceSlot);
}

void Synthesizer::noteOff(NoteToken token) noexcept { noteOff(token, 0); }
void Synthesizer::noteOff(NoteToken token, std::uint8_t channel) noexcept {
    if (channel >= channelSustain_[0][0].size()) return;
    const bool performanceSource = (token & kPerformanceTokenBit) != 0U;
    if (parameters_.playMode != SynthPlayMode::polyphonic) {
        for (std::size_t i = 0; i < monoNoteCount_; ++i) {
            MonoNote& note = monoNotes_[i];
            if (note.token != token || note.channel != channel || !note.keyDown) continue;
            if (channelSustain_[performanceSource ? 1U : 0U]
                               [midiSourceIndex(note.sourceSlot)][channel] ||
                sustainPedalDown_) {
                note.keyDown = false;
                note.sustained = true;
                if (i + 1U == monoNoteCount_) updateMonoTop(false);
            } else {
                const bool wasTop = i + 1U == monoNoteCount_;
                if (wasTop && voices_[0].active && voices_[0].token == token && voices_[0].channel == channel)
                    voices_[0].keyDown = false;
                removeMonoNote(i);
                if (wasTop) updateMonoTop(parameters_.playMode == SynthPlayMode::mono);
            }
            return;
        }
        return;
    }
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active || voice.token != token || voice.channel != channel ||
            voice.performanceSource != performanceSource || !voice.keyDown) continue;
        voice.keyDown = false;
        if (channelSustain_[performanceSource ? 1U : 0U]
                           [midiSourceIndex(voice.sourceSlot)][channel] ||
            sustainPedalDown_)
            voice.sustained = true;
        else releaseVoice(voice);
    }
}

void Synthesizer::setSustainPedal(bool down) noexcept {
    sustainPedalDown_ = down;
    for (std::size_t channel = 0; channel < channelSustain_[0][0].size(); ++channel)
        set_sustain_pedal(static_cast<std::uint8_t>(channel), down);
}

void Synthesizer::set_sustain_pedal(std::uint8_t channel, bool down) noexcept {
    if (channel >= channelSustain_[0][0].size()) return;
    set_sustain_pedal(channel, down, false, kUnspecifiedMidiSourceSlot);
    set_sustain_pedal(channel, down, true, kUnspecifiedMidiSourceSlot);
    sharedChannelSustain_[channel] = down;
}

void Synthesizer::set_sustain_pedal(std::uint8_t channel, bool down,
                                    bool performanceSource,
                                    std::uint8_t sourceSlot) noexcept {
    if (channel >= channelSustain_[0][0].size()) return;
    sharedChannelSustain_[channel] = false;
    const std::size_t source = performanceSource ? 1U : 0U;
    const std::size_t first = sourceSlot == kUnspecifiedMidiSourceSlot
        ? 0U : midiSourceIndex(sourceSlot);
    const std::size_t last = sourceSlot == kUnspecifiedMidiSourceSlot
        ? kMidiSourceSlotCount : first;
    bool wasDown = false;
    for (std::size_t slot = first; slot <= last; ++slot) {
        wasDown = wasDown || channelSustain_[source][slot][channel];
        channelSustain_[source][slot][channel] = down;
    }
    if (down || (!wasDown && !sustainPedalDown_)) return;
    bool removedTop = false;
    for (std::size_t i = 0; i < monoNoteCount_;) {
        MonoNote& note = monoNotes_[i];
        if (note.channel == channel && note.performanceSource == performanceSource &&
            note.sustained &&
            (sourceSlot == kUnspecifiedMidiSourceSlot || note.sourceSlot == sourceSlot)) {
            removedTop = removedTop || i + 1U == monoNoteCount_;
            removeMonoNote(i);
        } else ++i;
    }
    if (removedTop) updateMonoTop(parameters_.playMode == SynthPlayMode::mono);
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (voice.active && voice.channel == channel &&
            voice.performanceSource == performanceSource &&
            voice.sustained && !voice.keyDown &&
            (sourceSlot == kUnspecifiedMidiSourceSlot || voice.sourceSlot == sourceSlot))
            releaseVoice(voice);
    }
}

void Synthesizer::allNotesOff(bool immediate) noexcept {
    sustainPedalDown_ = false;
    channelSustain_ = {};
    sharedChannelSustain_ = {};
    monoNoteCount_ = 0;
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active) continue;
        if (immediate) voice = Voice{};
        else releaseVoice(voice);
    }
}
void Synthesizer::all_notes_off(std::uint8_t channel, bool immediate) noexcept {
    if (channel >= channelSustain_[0][0].size()) return;
    if (parameters_.playMode != SynthPlayMode::polyphonic) {
        for (std::size_t i = 0; i < monoNoteCount_;) {
            if (monoNotes_[i].channel == channel) removeMonoNote(i);
            else ++i;
        }
        if (voices_[0].active && voices_[0].channel == channel) {
            if (immediate) voices_[0] = Voice{};
            else releaseVoice(voices_[0]);
        } else updateMonoTop(false);
        return;
    }
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active || voice.channel != channel) continue;
        if (immediate) voice = Voice{};
        else releaseVoice(voice);
    }
}

void Synthesizer::set_note_expression(NoteToken token, float pitchCents,
                                      float pressure, float timbre) noexcept {
    if (!std::isfinite(pitchCents)) pitchCents = 0.0F;
    if (!std::isfinite(pressure)) pressure = 0.0F;
    if (!std::isfinite(timbre)) timbre = 0.0F;
    pitchCents = std::clamp(pitchCents, -4800.0F, 4800.0F);
    pressure = std::clamp(pressure, 0.0F, 1.0F);
    timbre = std::clamp(timbre, 0.0F, 1.0F);
    for (std::size_t i = 0; i < monoNoteCount_; ++i) {
        if (monoNotes_[i].token == token) {
            monoNotes_[i].pitchCents = pitchCents;
            monoNotes_[i].pressureValue = pressure;
            monoNotes_[i].timbreValue = timbre;
        }
    }
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (voice.active && voice.token == token) {
            voice.expressionPitchCents = pitchCents;
            voice.pressure = pressure;
            voice.timbre = timbre;
        }
    }
}
bool Synthesizer::set_channel_control(std::uint8_t channel, MidiControlKind kind,
                                      std::uint8_t controller, std::uint16_t value,
                                      bool performanceSource,
                                      bool resetSustainOnControllerReset,
                                      std::uint8_t sourceSlot) noexcept {
    if (channel >= channelSustain_[0][0].size()) return false;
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
            set_sustain_pedal(channel, false, performanceSource, sourceSlot);
        return true;
    }
    if (controller != 120U && controller != 123U) {
        state.controllerValues[controller] = value;
        state.controllerSet[controller] = true;
    }
    const float normalized = static_cast<float>(value) / 127.0F;
    switch (controller) {
    case 1U:
        state.macro1 = normalized;
        state.macro1Set = true;
        break;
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
    case 74U:
        state.timbre = normalized;
        state.timbreSet = true;
        break;
    case 64U:
        set_sustain_pedal(channel, value >= 64U, performanceSource, sourceSlot);
        break;
    case 120U: {
        set_sustain_pedal(channel, false, performanceSource, sourceSlot);
        if (parameters_.playMode != SynthPlayMode::polyphonic) {
            bool removedTop = false;
            for (std::size_t i = 0; i < monoNoteCount_;) {
                const MonoNote& note = monoNotes_[i];
                if (note.channel == channel && note.performanceSource == performanceSource &&
                    (sourceSlot == kUnspecifiedMidiSourceSlot ||
                     note.sourceSlot == sourceSlot)) {
                    removedTop = removedTop || i + 1U == monoNoteCount_;
                    removeMonoNote(i);
                } else {
                    ++i;
                }
            }
            for (std::size_t i = 0; i < maxVoices_; ++i) {
                Voice& voice = voices_[i];
                if (voice.active && voice.channel == channel &&
                    voice.performanceSource == performanceSource &&
                    (sourceSlot == kUnspecifiedMidiSourceSlot ||
                     voice.sourceSlot == sourceSlot))
                    voice = Voice{};
            }
            if (removedTop) updateMonoTop(parameters_.playMode == SynthPlayMode::mono);
        } else {
            for (std::size_t i = 0; i < maxVoices_; ++i) {
                Voice& voice = voices_[i];
                if (voice.active && voice.channel == channel &&
                    voice.performanceSource == performanceSource &&
                    (sourceSlot == kUnspecifiedMidiSourceSlot ||
                     voice.sourceSlot == sourceSlot))
                    voice = Voice{};
            }
        }
        break;
    }
    case 123U: {
        state.controllerValues[64U] = 0;
        state.controllerSet[64U] = false;
        set_sustain_pedal(channel, false, performanceSource, sourceSlot);
        if (parameters_.playMode != SynthPlayMode::polyphonic) {
            Voice& top = voices_[0];
            if (top.active && top.channel == channel &&
                top.performanceSource == performanceSource &&
                (sourceSlot == kUnspecifiedMidiSourceSlot ||
                 top.sourceSlot == sourceSlot))
                top.keyDown = false;
            bool removedTop = false;
            for (std::size_t i = 0; i < monoNoteCount_;) {
                const MonoNote& note = monoNotes_[i];
                if (note.channel == channel && note.performanceSource == performanceSource &&
                    (sourceSlot == kUnspecifiedMidiSourceSlot ||
                     note.sourceSlot == sourceSlot)) {
                    removedTop = removedTop || i + 1U == monoNoteCount_;
                    removeMonoNote(i);
                } else {
                    ++i;
                }
            }
            if (removedTop) updateMonoTop(parameters_.playMode == SynthPlayMode::mono);
        } else {
            for (std::size_t i = 0; i < maxVoices_; ++i) {
                Voice& voice = voices_[i];
                if (voice.active && voice.channel == channel &&
                    voice.performanceSource == performanceSource &&
                    (sourceSlot == kUnspecifiedMidiSourceSlot ||
                     voice.sourceSlot == sourceSlot) &&
                    (voice.keyDown || voice.sustained))
                    releaseVoice(voice);
            }
        }
        break;
    }
    default:
        break;
    }
    return true;
}
void Synthesizer::latch_tail_controls() noexcept {
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        Voice& voice = voices_[i];
        if (!voice.active || voice.tailControlsLatched) continue;
        const ChannelControlState& state =
            channelControls_[voice.performanceSource ? 1U : 0U][voice.channel];
        voice.latchedPitchBendSemitones = state.pitchBendSet
            ? (static_cast<float>(static_cast<int>(state.pitchBend) - 8192) / 8192.0F) *
              parameters_.pitchBendRange
            : 0.0F;
        voice.latchedChannelGain = (state.volumeSet ? state.volume : 1.0F) *
            (state.expressionSet ? state.expression : 1.0F);
        voice.latchedPan = state.panSet ? state.pan : 0.0F;
        voice.latchedTimbre = state.timbreSet ? state.timbre : 0.0F;
        voice.latchedMacro1 = state.macro1;
        voice.latchedMacro1Set = state.macro1Set;
        voice.tailControlsLatched = true;
    }
}


void Synthesizer::removeMonoNote(std::size_t index) noexcept {
    if (index >= monoNoteCount_) return;
    for (std::size_t i = index + 1U; i < monoNoteCount_; ++i) monoNotes_[i - 1U] = monoNotes_[i];
    monoNotes_[--monoNoteCount_] = MonoNote{};
}

void Synthesizer::updateMonoTop(bool retrigger) noexcept {
    if (parameters_.playMode == SynthPlayMode::polyphonic) {
        monoNoteCount_ = 0;
        return;
    }
    if (monoNoteCount_ == 0) {
        std::size_t latest = maxVoices_;
        for (std::size_t i = 0; i < maxVoices_; ++i) {
            if (!voices_[i].active || !voices_[i].keyDown) continue;
            if (latest == maxVoices_ || voices_[i].age > voices_[latest].age) latest = i;
        }
        if (latest != maxVoices_) {
            const Voice& v = voices_[latest];
            monoNotes_[0] = {v.token, static_cast<std::uint8_t>(v.channel), v.midiNote, v.velocity,
                             v.expressionPitchCents, v.pressure, v.timbre, v.keyDown,
                             v.deterministicSeed, v.explicitSeed, v.sustained,
                             v.performanceSource, v.sourceSlot};
            monoNoteCount_ = 1;
        }
    }
    if (monoNoteCount_ == 0) {
        if (voices_[0].active) releaseVoice(voices_[0]);
        return;
    }
    const MonoNote& top = monoNotes_[monoNoteCount_ - 1U];
    Voice& voice = voices_[0];
    const bool same = voice.active && voice.token == top.token && voice.channel == top.channel;
    if (!same) {
        if (voice.active) {
            retargetVoice(voice, top.token, top.midiNote, top.velocity, top.channel,
                          !retrigger || parameters_.playMode == SynthPlayMode::legato,
                          top.deterministicSeed, top.explicitSeed, top.sourceSlot);
        } else {
            startVoice(voice, top.token, top.midiNote, top.velocity, top.channel,
                       top.deterministicSeed, top.explicitSeed, top.sourceSlot);
        }
    }
    voice.keyDown = top.keyDown;
    voice.sustained = top.sustained;
    voice.expressionPitchCents = top.pitchCents;
    voice.pressure = top.pressureValue;
    voice.timbre = top.timbreValue;
    for (std::size_t i = 1; i < maxVoices_; ++i) {
        if (voices_[i].active) voices_[i] = Voice{};
    }
}

} // namespace divisi
