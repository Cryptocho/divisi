#include <divisi/synth.hpp>

#include <algorithm>
#include <array>
#include <numbers>
#include <cmath>

namespace divisi {
namespace {
constexpr std::array<SynthModulationSourceSpec, kSynthModSourceCount> sources{{
    {SynthModSource::env1, "env1", "Envelope 1", "normalized", 0, 1, 0, SynthModScope::per_note},
    {SynthModSource::env2, "env2", "Envelope 2", "normalized", 0, 1, 0, SynthModScope::per_note},
    {SynthModSource::lfo1, "lfo1", "LFO 1", "normalized", 0, 1, 0.5, SynthModScope::global},
    {SynthModSource::lfo2, "lfo2", "LFO 2", "normalized", 0, 1, 0.5, SynthModScope::global},
    {SynthModSource::voiceLfo1, "voice_lfo1", "Voice LFO 1", "normalized", 0, 1, 0.5, SynthModScope::per_note},
    {SynthModSource::voiceLfo2, "voice_lfo2", "Voice LFO 2", "normalized", 0, 1, 0.5, SynthModScope::per_note},
    {SynthModSource::velocity, "velocity", "Velocity", "normalized", 0, 1, 0, SynthModScope::per_note},
    {SynthModSource::keytrack, "keytrack", "Key tracking", "normalized", 0, 1, 0.5, SynthModScope::per_note},
    {SynthModSource::pressure, "pressure", "Pressure", "normalized", 0, 1, 0, SynthModScope::per_note},
    {SynthModSource::timbre, "timbre", "Timbre", "normalized", 0, 1, 0, SynthModScope::per_note},
    {SynthModSource::macro1, "macro1", "Macro 1", "normalized", 0, 1, 0.5, SynthModScope::global},
    {SynthModSource::macro2, "macro2", "Macro 2", "normalized", 0, 1, 0.5, SynthModScope::global},
    {SynthModSource::macro3, "macro3", "Macro 3", "normalized", 0, 1, 0.5, SynthModScope::global},
    {SynthModSource::macro4, "macro4", "Macro 4", "normalized", 0, 1, 0.5, SynthModScope::global},
    {SynthModSource::macro5, "macro5", "Macro 5", "normalized", 0, 1, 0.5, SynthModScope::global},
    {SynthModSource::macro6, "macro6", "Macro 6", "normalized", 0, 1, 0.5, SynthModScope::global},
    {SynthModSource::macro7, "macro7", "Macro 7", "normalized", 0, 1, 0.5, SynthModScope::global},
    {SynthModSource::macro8, "macro8", "Macro 8", "normalized", 0, 1, 0.5, SynthModScope::global},
}};
constexpr std::array<SynthModulationSourceSpec, 10> globalSources{{
    sources[2], sources[3], sources[10], sources[11], sources[12], sources[13],
    sources[14], sources[15], sources[16], sources[17],
}};

[[nodiscard]] float wrap01(float value) noexcept {
    value -= std::floor(value);
    return value < 0.0F ? value + 1.0F : value;
}
[[nodiscard]] float lfoShape(SynthLfoWaveform waveform, float phase) noexcept {
    phase = wrap01(phase);
    switch (waveform) {
    case SynthLfoWaveform::sine:
        return 0.5F + 0.5F * std::sin(phase * (2.0F * std::numbers::pi_v<float>));
    case SynthLfoWaveform::triangle:
        return phase < 0.5F ? phase * 2.0F : 2.0F - phase * 2.0F;
    case SynthLfoWaveform::saw:
        return phase;
    case SynthLfoWaveform::square:
        return phase < 0.5F ? 1.0F : 0.0F;
    }
    return 0.5F;
}
[[nodiscard]] float phaseFor(const SynthLfoParameters& lfo, double bpm, double beat,
                             float freePhase, float phaseOffset) noexcept {
    if (!lfo.tempoSync || !std::isfinite(beat) || !std::isfinite(bpm) || bpm <= 0.0) {
        return wrap01(freePhase);
    }
    const double period = std::max(0.0625, static_cast<double>(lfo.periodBeats));
    return wrap01(static_cast<float>(std::fmod(beat / period, 1.0)) + phaseOffset);
}
} // namespace

std::span<const SynthModulationSourceSpec> synth_modulation_source_specs() noexcept {
    return sources;
}
std::span<const SynthModulationSourceSpec> synth_global_modulation_source_specs() noexcept {
    return globalSources;
}
bool synth_modulation_source_id(std::string_view key, SynthModSource& result) noexcept {
    for (const auto& source : sources) {
        if (source.key == key) {
            result = source.id;
            return true;
        }
    }
    return false;
}
float Synthesizer::lfo_output(std::size_t index, float phase) const noexcept {
    if (index >= parameters_.lfo.size()) return 0.5F;
    return lfoShape(parameters_.lfo[index].waveform, phase);
}

float Synthesizer::lfo_phase_for(const Voice& voice, std::size_t index, bool perVoice) const noexcept {
    if (index >= parameters_.lfo.size()) return 0.0F;
    const auto& lfo = parameters_.lfo[index];
    if (perVoice && lfo.voiceSync)
        return phaseFor(lfo, syncBpm_, syncBeatPosition_, voice.voiceLfoPhase[index], voice.voiceLfoPhase[index]);
    return phaseFor(lfo, syncBpm_, syncBeatPosition_, globalLfoPhase_[index], 0.0F);
}

void Synthesizer::set_sync_context(double bpm, double quarterNotePosition) noexcept {
    if (std::isfinite(bpm) && bpm > 0.0) syncBpm_ = std::clamp(bpm, 1.0, 1000.0);
    if (std::isfinite(quarterNotePosition)) syncBeatPosition_ = quarterNotePosition;
    for (std::size_t i = 0; i < globalLfoValue_.size(); ++i) {
        const auto& lfo = parameters_.lfo[i];
        globalLfoValue_[i] = lfoShape(lfo.waveform,
            phaseFor(lfo, syncBpm_, syncBeatPosition_, globalLfoPhase_[i], 0.0F));
    }
}

void Synthesizer::set_macro(std::size_t index, float value) noexcept {
    if (index >= parameters_.macros.size()) return;
    parameters_.macros[index] = std::isfinite(value) ? std::clamp(value, 0.0F, 1.0F) : 0.5F;
}

float Synthesizer::modulation_source_value(SynthModSource source, NoteToken token) const noexcept {
    const auto globalLfo = [&](std::size_t index) noexcept {
        return lfo_output(index, phaseFor(parameters_.lfo[index], syncBpm_, syncBeatPosition_,
                                         globalLfoPhase_[index], 0.0F));
    };
    switch (source) {
    case SynthModSource::lfo1: return globalLfo(0);
    case SynthModSource::lfo2: return globalLfo(1);
    case SynthModSource::macro1: case SynthModSource::macro2: case SynthModSource::macro3: case SynthModSource::macro4:
    case SynthModSource::macro5: case SynthModSource::macro6: case SynthModSource::macro7: case SynthModSource::macro8:
        return parameters_.macros[static_cast<std::size_t>(static_cast<std::uint16_t>(source) -
              static_cast<std::uint16_t>(SynthModSource::macro1))];
    default: break;
    }
    const Voice* voice = nullptr;
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        if (voices_[i].active && voices_[i].token == token) {
            voice = &voices_[i];
            break;
        }
    }
    if (voice == nullptr) return 0.0F;
    switch (source) {
    case SynthModSource::env1: return voice->envelope;
    case SynthModSource::env2: return voice->envelope2;
    case SynthModSource::velocity: return voice->velocity;
    case SynthModSource::keytrack: return static_cast<float>(voice->midiNote) / 127.0F;
    case SynthModSource::pressure: return voice->pressure;
    case SynthModSource::timbre: return voice->timbre;
    case SynthModSource::voiceLfo1:
        return parameters_.lfo[0].voiceSync ? lfo_output(0, lfo_phase_for(*voice, 0, true)) : globalLfo(0);
    case SynthModSource::voiceLfo2:
        return parameters_.lfo[1].voiceSync ? lfo_output(1, lfo_phase_for(*voice, 1, true)) : globalLfo(1);
    default: return 0.0F;
    }
}

void Synthesizer::advanceLfos() noexcept {
    for (std::size_t i = 0; i < globalLfoPhase_.size(); ++i) {
        const auto& lfo = parameters_.lfo[i];
        if (!lfo.tempoSync) globalLfoPhase_[i] = wrap01(globalLfoPhase_[i] + lfo.rateHz / static_cast<float>(sampleRate_));
        const float phase = phaseFor(lfo, syncBpm_, syncBeatPosition_, globalLfoPhase_[i], 0.0F);
        globalLfoValue_[i] = lfoShape(lfo.waveform, phase);
    }
    for (std::size_t v = 0; v < maxVoices_; ++v) {
        Voice& voice = voices_[v];
        if (!voice.active) continue;
        for (std::size_t i = 0; i < voice.voiceLfoPhase.size(); ++i) {
            const auto& lfo = parameters_.lfo[i];
            if (lfo.voiceSync && !lfo.tempoSync)
                voice.voiceLfoPhase[i] = wrap01(voice.voiceLfoPhase[i] + lfo.rateHz / static_cast<float>(sampleRate_));
        }
    }
    syncBeatPosition_ += syncBpm_ / (60.0 * sampleRate_);
}

} // namespace divisi
