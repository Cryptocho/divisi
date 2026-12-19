#include <divisi/sampler.hpp>
#include <divisi/modular.hpp>
#include <divisi/synth.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstdint>

using namespace divisi;

namespace {
constexpr NoteToken kPerformanceTokenBit = 1ULL << 63U;

SynthParameters testSynthParameters() {
    SynthParameters parameters{};
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    parameters.envelope2AttackMs = 0.0F;
    parameters.envelope2DecayMs = 0.0F;
    parameters.envelope2Sustain = 1.0F;
    parameters.waveform = SynthWaveform::sine;
    parameters.oscillator2Level = 0.0F;
    parameters.subEnabled = false;
    return parameters;
}

SamplerSlice testSlice(std::uint64_t frames) {
    SamplerSlice slice{};
    slice.startFrame = 0;
    slice.endFrame = frames;
    slice.rootKey = 60;
    return slice;
}
template<std::size_t N>
void fillSine(std::array<Stereo, N>& samples) {
    for (std::size_t i = 0; i < N; ++i) {
        const float value = std::sin(6.2831853071795864769F * static_cast<float>(i) /
                                     static_cast<float>(N));
        samples[i] = {value, value};
    }
}
} // namespace

TEST_CASE("synth pitch bend is channel and source specific and adds to note expression") {
    Synthesizer synth({48'000.0, 8, 0xB3D});
    synth.setParameters(testSynthParameters());
    constexpr NoteToken arrangementA = 0x101U;
    constexpr NoteToken arrangementB = 0x102U;
    constexpr NoteToken liveA = kPerformanceTokenBit | 0x103U;
    synth.noteOn(0, arrangementA, 69, 1.0F);
    synth.noteOn(1, arrangementB, 69, 1.0F);
    synth.noteOn(0, liveA, 69, 1.0F);

    CHECK(synth.set_channel_control(0, MidiControlKind::pitchBend, 0, 16'383, false));
    const float upTwoSemitones = 440.0F * std::exp2((8191.0F / 8192.0F) * 2.0F / 12.0F);
    CHECK(synth.inspectVoice(0).frequencyHz == doctest::Approx(upTwoSemitones).epsilon(1e-5));
    synth.noteOn(0, 0x105U, 69, 1.0F);
    CHECK(synth.inspectVoice(3).frequencyHz == doctest::Approx(upTwoSemitones).epsilon(1e-5));
    CHECK(synth.inspectVoice(1).frequencyHz == doctest::Approx(440.0F));
    CHECK(synth.inspectVoice(2).frequencyHz == doctest::Approx(440.0F));

    synth.set_note_expression(arrangementA, 100.0F, 0.4F, 0.2F);
    CHECK(synth.inspectVoice(0).frequencyHz == doctest::Approx(
        440.0F * std::exp2((1.0F + (8191.0F / 8192.0F) * 2.0F) / 12.0F)).epsilon(1e-5));
    CHECK(synth.set_channel_control(0, MidiControlKind::pitchBend, 0, 0, true));
    CHECK(synth.inspectVoice(0).frequencyHz > 440.0F);
    CHECK(synth.inspectVoice(2).frequencyHz == doctest::Approx(440.0F * std::exp2(-2.0F / 12.0F)).epsilon(1e-5));
    constexpr NoteToken liveB = kPerformanceTokenBit | 0x106U;
    synth.noteOn(0, liveB, 69, 1.0F);
    CHECK(synth.inspectVoice(4).frequencyHz == doctest::Approx(440.0F * std::exp2(-2.0F / 12.0F)).epsilon(1e-5));

    CHECK_FALSE(synth.set_channel_control(16, MidiControlKind::pitchBend, 0, 8192, false));
    CHECK_FALSE(synth.set_channel_control(0, MidiControlKind::pitchBend, 1, 8192, false));
    CHECK_FALSE(synth.set_channel_control(0, MidiControlKind::pitchBend, 0, 16'384, false));
    CHECK_FALSE(synth.set_channel_control(0, MidiControlKind::controlChange, 7, 128, false));
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 99, 127, false));

    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 121, 0, true));
    CHECK(synth.inspectVoice(2).frequencyHz == doctest::Approx(440.0F));
    CHECK(synth.inspectVoice(4).frequencyHz == doctest::Approx(440.0F));
    CHECK(synth.inspectVoice(0).frequencyHz > 440.0F);
    synth.noteOn(2, 0x104U, 69, 1.0F);
    CHECK(synth.inspectVoice(5).frequencyHz == doctest::Approx(440.0F));
}

TEST_CASE("synth CC gain, pan, timbre, macro override, copy and reset remain isolated") {
    Synthesizer synth({48'000.0, 8, 0xC0FFEE});
    SynthParameters parameters = testSynthParameters();
    parameters.modulationDepths[10][static_cast<std::size_t>(SynthModDestination::pitchSemitones)] = 2.0F;
    synth.setParameters(parameters);
    synth.enable_taps(true);
    synth.noteOn(0, 201, 69, 1.0F);
    synth.noteOn(1, 202, 69, 1.0F);
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 1, 127, false));
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 74, 127, false));
    std::array<Stereo, 4> output{};
    synth.render(output.data(), static_cast<std::uint32_t>(output.size()));
    CHECK(synth.inspectVoice(0).modulationSources[10] == doctest::Approx(1.0F));
    CHECK(synth.inspectVoice(1).modulationSources[10] == doctest::Approx(0.5F));
    CHECK(synth.inspectVoice(0).modulationSources[9] == doctest::Approx(1.0F));
    CHECK(synth.inspectVoice(1).modulationSources[9] == doctest::Approx(0.0F));
    CHECK(synth.inspectVoice(0).frequencyHz == doctest::Approx(440.0F * std::exp2(2.0F / 12.0F)).epsilon(1e-5));
    CHECK(synth.parameters().macros[0] == doctest::Approx(0.5F));

    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 10, 0, false));
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 7, 0, false));
    synth.render(output.data(), static_cast<std::uint32_t>(output.size()));
    CHECK(synth.inspectVoice(0).outputPeak == doctest::Approx(0.0F));
    CHECK(synth.inspectVoice(1).outputPeak > 0.0F);
    CHECK(synth.inspectVoice(0).voiceOutputTap.r == doctest::Approx(0.0F));
    CHECK(synth.parameters().level == doctest::Approx(parameters.level));

    Synthesizer clone({48'000.0, 8, 0xC0FFEE});
    clone.copy_state_from(synth);
    CHECK(synth.set_channel_control(1, MidiControlKind::controlChange, 11, 0, false));
    CHECK(clone.set_channel_control(1, MidiControlKind::controlChange, 11, 0, false));
    std::array<Stereo, 16> a{};
    std::array<Stereo, 16> b{};
    synth.render(a.data(), static_cast<std::uint32_t>(a.size()));
    clone.render(b.data(), static_cast<std::uint32_t>(b.size()));
    for (std::size_t i = 0; i < a.size(); ++i) {
        CHECK(a[i].l == b[i].l);
        CHECK(a[i].r == b[i].r);
    }
    CHECK(synth.inspectVoice(1).outputPeak == doctest::Approx(0.0F));

    CHECK(clone.set_channel_control(0, MidiControlKind::controlChange, 121, 0, false));
    clone.reset();
    clone.setParameters(testSynthParameters());
    clone.noteOn(0, 203, 69, 1.0F);
    CHECK(clone.inspectVoice(0).frequencyHz == doctest::Approx(440.0F));
}

TEST_CASE("synth performance voice adoption carries only performance controls") {
    constexpr NoteToken live = kPerformanceTokenBit | 0x333U;
    Synthesizer source({48'000.0, 4, 0xA55A});
    Synthesizer target({48'000.0, 4, 0xA55A});
    source.setParameters(testSynthParameters());
    target.setParameters(testSynthParameters());
    source.noteOn(0, 0x331U, 69, 1.0F);
    source.noteOn(0, live, 69, 1.0F);
    target.noteOn(0, 0x332U, 69, 1.0F);
    CHECK(source.set_channel_control(0, MidiControlKind::pitchBend, 0, 16'383, false));
    CHECK(source.set_channel_control(0, MidiControlKind::pitchBend, 0, 0, true));
    CHECK(target.set_channel_control(0, MidiControlKind::pitchBend, 0, 8192, false));
    REQUIRE(target.can_copy_performance_voices_from(source, kPerformanceTokenBit, kPerformanceTokenBit));
    REQUIRE(target.copy_performance_voices_from(source, kPerformanceTokenBit, kPerformanceTokenBit));
    CHECK(target.inspectVoice(0).token == 0x332U);
    CHECK(target.inspectVoice(0).frequencyHz == doctest::Approx(440.0F));
    CHECK(target.inspectVoice(1).token == live);
    CHECK(target.inspectVoice(1).frequencyHz == doctest::Approx(440.0F * std::exp2(-2.0F / 12.0F)).epsilon(1e-5));
}

TEST_CASE("chromatic sampler controls bend and mix by channel and token source") {
    std::array<Stereo, 512> samples{};
    samples.fill({1.0F, 1.0F});
    Sampler sampler({48'000.0, 8});
    REQUIRE(sampler.setSlice(0, {samples.data(), samples.size(), 48'000}, testSlice(samples.size())));
    constexpr NoteToken live = kPerformanceTokenBit | 0x456U;
    sampler.noteOn(2, 0x451U, 60, 1.0F);
    sampler.noteOn(2, live, 60, 1.0F);
    sampler.noteOn(3, 0x452U, 60, 1.0F);
    CHECK(sampler.set_channel_control(2, MidiControlKind::pitchBend, 0, 16'383, false));
    (void)sampler.renderSample();
    CHECK(sampler.inspectVoice(0).sourcePosition == doctest::Approx(std::exp2((8191.0 / 8192.0) * 2.0 / 12.0)).epsilon(1e-6));
    CHECK(sampler.inspectVoice(1).sourcePosition == doctest::Approx(1.0));
    CHECK(sampler.inspectVoice(2).sourcePosition == doctest::Approx(1.0));

    CHECK(sampler.set_channel_control(2, MidiControlKind::pitchBend, 0, 0, true));
    (void)sampler.renderSample();
    CHECK(sampler.inspectVoice(0).sourcePosition == doctest::Approx(2.0 * std::exp2((8191.0 / 8192.0) * 2.0 / 12.0)).epsilon(1e-6));
    CHECK(sampler.inspectVoice(1).sourcePosition == doctest::Approx(1.0 + std::exp2(-2.0 / 12.0)).epsilon(1e-6));
    CHECK(sampler.inspectVoice(2).sourcePosition == doctest::Approx(2.0));

    sampler.noteOn(2, 0x453U, 60, 1.0F);
    (void)sampler.renderSample();
    CHECK(sampler.inspectVoice(3).sourcePosition == doctest::Approx(std::exp2((8191.0 / 8192.0) * 2.0 / 12.0)).epsilon(1e-6));
    CHECK_FALSE(sampler.set_channel_control(16, MidiControlKind::controlChange, 7, 100, false));
    CHECK_FALSE(sampler.set_channel_control(2, MidiControlKind::pitchBend, 0, 16'384, false));
    CHECK_FALSE(sampler.set_channel_control(2, MidiControlKind::controlChange, 7, 128, false));

    Sampler clone({48'000.0, 8});
    clone.copy_state_from(sampler);
    const Stereo copiedState = sampler.renderSample();
    const Stereo cloneState = clone.renderSample();
    CHECK(copiedState.l == cloneState.l);
    CHECK(copiedState.r == cloneState.r);
    CHECK(sampler.inspectVoice(0).sourcePosition == doctest::Approx(clone.inspectVoice(0).sourcePosition));
    CHECK(clone.set_channel_control(2, MidiControlKind::controlChange, 121, 0, false));
    CHECK(sampler.set_channel_control(2, MidiControlKind::controlChange, 121, 0, false));
    const Stereo sourceNext = sampler.renderSample();
    const Stereo cloneNext = clone.renderSample();
    CHECK(sourceNext.l == cloneNext.l);
    CHECK(sourceNext.r == cloneNext.r);
    sampler.reset();
    sampler.noteOn(2, 0x457U, 60, 1.0F);
    (void)sampler.renderSample();
    CHECK(sampler.inspectVoice(0).sourcePosition == doctest::Approx(1.0));
}

TEST_CASE("sampler CC gain and pan stay source-specific; drum mode ignores melodic controls") {
    std::array<Stereo, 64> samples{};
    samples.fill({1.0F, 1.0F});
    Sampler sampler({48'000.0, 8});
    REQUIRE(sampler.setSlice(0, {samples.data(), samples.size(), 48'000}, testSlice(samples.size())));
    constexpr NoteToken live = kPerformanceTokenBit | 0x567U;
    sampler.noteOn(0, 0x561U, 60, 1.0F);
    sampler.noteOn(0, live, 60, 1.0F);
    sampler.noteOn(1, 0x562U, 60, 1.0F);
    CHECK(sampler.set_channel_control(0, MidiControlKind::controlChange, 7, 0, false));
    CHECK(sampler.renderSample().l == doctest::Approx(2.0F));
    CHECK(sampler.set_channel_control(0, MidiControlKind::controlChange, 7, 0, true));
    CHECK(sampler.renderSample().l == doctest::Approx(1.0F));
    CHECK(sampler.set_channel_control(1, MidiControlKind::controlChange, 11, 0, false));
    CHECK(sampler.renderSample().l == doctest::Approx(0.0F));

    Sampler panned({48'000.0, 2});
    REQUIRE(panned.setSlice(0, {samples.data(), samples.size(), 48'000}, testSlice(samples.size())));
    panned.noteOn(4, 0x563U, 60, 1.0F);
    CHECK(panned.set_channel_control(4, MidiControlKind::controlChange, 10, 0, false));
    const Stereo left = panned.renderSample();
    CHECK(left.l == doctest::Approx(1.0F));
    CHECK(left.r == doctest::Approx(0.0F));

    DrumRack drums({48'000.0, 2});
    DrumPad pad{60, 0, 0, 0, true};
    REQUIRE(drums.setPad(pad, {samples.data(), samples.size(), 48'000}, testSlice(samples.size())));
    CHECK_FALSE(drums.set_channel_control(0, MidiControlKind::controlChange, 7, 0, false));
    drums.noteOn(0, 0x564U, 60, 1.0F);
    CHECK(drums.renderSample().l == doctest::Approx(1.0F));
}

TEST_CASE("mono synth and chromatic rack retain channel control behavior without changing defaults") {
    Synthesizer mono({48'000.0, 4, 0x1234});
    SynthParameters parameters = testSynthParameters();
    parameters.playMode = SynthPlayMode::mono;
    mono.setParameters(parameters);
    mono.noteOn(5, 0x601U, 69, 1.0F);
    CHECK(mono.inspectVoice(0).frequencyHz == doctest::Approx(440.0F));
    CHECK(mono.set_channel_control(5, MidiControlKind::pitchBend, 0, 16'383, false));
    CHECK(mono.inspectVoice(0).frequencyHz == doctest::Approx(
        440.0F * std::exp2((8191.0F / 8192.0F) * 2.0F / 12.0F)).epsilon(1e-5));

    std::array<Stereo, 64> samples{};
    samples.fill({1.0F, 1.0F});
    DrumRack chromatic({48'000.0, 2});
    chromatic.setChromatic(true);
    DrumPad pad{60, 0, 0, 0, true};
    REQUIRE(chromatic.setPad(pad, {samples.data(), samples.size(), 48'000}, testSlice(samples.size())));
    CHECK(chromatic.set_channel_control(4, MidiControlKind::pitchBend, 0, 16'383, false));
    chromatic.noteOn(4, 0x602U, 60, 1.0F);
    (void)chromatic.renderSample();
    CHECK(chromatic.inspectVoice(0).sourcePosition == doctest::Approx(
        std::exp2((8191.0 / 8192.0) * 2.0 / 12.0)).epsilon(1e-6));
}

TEST_CASE("source-scoped sustain and reset release only their own synth and sampler voices") {
    constexpr NoteToken arrangement = 0x611U;
    constexpr NoteToken live = kPerformanceTokenBit | 0x612U;
    Synthesizer synth({48'000.0, 4, 0x612});
    synth.setParameters(testSynthParameters());
    synth.noteOn(3, arrangement, 69, 1.0F);
    synth.noteOn(3, live, 69, 1.0F);
    REQUIRE(synth.set_channel_control(3, MidiControlKind::controlChange, 64, 127, false));
    REQUIRE(synth.set_channel_control(3, MidiControlKind::controlChange, 64, 127, true));
    synth.noteOff(arrangement, 3);
    synth.noteOff(live, 3);
    CHECK(synth.inspectVoice(0).sustained);
    CHECK(synth.inspectVoice(1).sustained);

    REQUIRE(synth.set_channel_control(3, MidiControlKind::controlChange, 121, 0, false));
    CHECK(synth.inspectVoice(0).stage == SynthEnvelopeStage::release);
    CHECK(synth.inspectVoice(1).sustained);
    REQUIRE(synth.set_channel_control(3, MidiControlKind::controlChange, 123, 0, true));
    CHECK(synth.inspectVoice(1).stage == SynthEnvelopeStage::release);

    std::array<Stereo, 128> samples{};
    samples.fill({1.0F, 1.0F});
    Sampler sampler({48'000.0, 4});
    SamplerSlice slice = testSlice(samples.size());
    slice.loop = true;
    slice.loopStartFrame = 0;
    slice.loopEndFrame = samples.size();
    slice.releaseMs = 100.0F;
    REQUIRE(sampler.setSlice(0, {samples.data(), samples.size(), 48'000}, slice));
    sampler.noteOn(3, arrangement, 60, 1.0F);
    sampler.noteOn(3, live, 60, 1.0F);
    REQUIRE(sampler.set_channel_control(3, MidiControlKind::controlChange, 64, 127, false));
    REQUIRE(sampler.set_channel_control(3, MidiControlKind::controlChange, 64, 127, true));
    sampler.noteOff(arrangement, 3);
    sampler.noteOff(live, 3);
    CHECK(sampler.inspectVoice(0).sustained);
    CHECK(sampler.inspectVoice(1).sustained);

    REQUIRE(sampler.set_channel_control(3, MidiControlKind::controlChange, 121, 0, false));
    CHECK(sampler.inspectVoice(0).stage == SamplerEnvelopeStage::release);
    CHECK(sampler.inspectVoice(1).sustained);
    REQUIRE(sampler.set_channel_control(3, MidiControlKind::controlChange, 123, 0, true));
    CHECK(sampler.inspectVoice(1).stage == SamplerEnvelopeStage::release);

    DrumRack drums({48'000.0, 2});
    DrumPad oneShot{60, 0, 0, 0, true};
    REQUIRE(drums.setPad(oneShot, {samples.data(), samples.size(), 48'000}, testSlice(samples.size())));
    REQUIRE(drums.set_channel_control(4, MidiControlKind::controlChange, 64, 127, false));
    drums.noteOn(4, arrangement, 60, 1.0F);
    REQUIRE(drums.set_channel_control(4, MidiControlKind::controlChange, 123, 0, false));
    CHECK(drums.inspectVoice(0).active);
    CHECK_FALSE(drums.inspectVoice(0).keyDown);
    DrumPad sustainedPad{61, 0, 0, 1, false};
    REQUIRE(drums.setPad(sustainedPad, {samples.data(), samples.size(), 48'000}, testSlice(samples.size())));
    REQUIRE(drums.set_channel_control(5, MidiControlKind::controlChange, 64, 127, false));
    drums.noteOn(5, 0x614U, 61, 1.0F);
    drums.noteOff(0x614U, 5);
    CHECK(drums.inspectVoice(1).sustained);
    REQUIRE(drums.set_channel_control(5, MidiControlKind::controlChange, 121, 0, false));
    CHECK(drums.inspectVoice(1).stage == SamplerEnvelopeStage::release);
    CHECK(drums.inspectVoice(0).active);

    Synthesizer mono({48'000.0, 4, 0x613});
    SynthParameters monoParameters = testSynthParameters();
    monoParameters.playMode = SynthPlayMode::mono;
    mono.setParameters(monoParameters);
    mono.noteOn(2, live, 69, 1.0F);
    REQUIRE(mono.set_channel_control(2, MidiControlKind::controlChange, 64, 127, true));
    mono.noteOff(live, 2);
    mono.noteOn(2, arrangement, 72, 1.0F);
    REQUIRE(mono.set_channel_control(2, MidiControlKind::controlChange, 64, 127, false));
    mono.noteOff(arrangement, 2);
    CHECK(mono.inspectVoice(0).token == arrangement);
    REQUIRE(mono.set_channel_control(2, MidiControlKind::controlChange, 121, 0, false));
    CHECK(mono.inspectVoice(0).token == live);
    CHECK(mono.inspectVoice(0).sustained);
    REQUIRE(mono.set_channel_control(2, MidiControlKind::controlChange, 121, 0, true));
    CHECK(mono.inspectVoice(0).stage == SynthEnvelopeStage::release);

    Synthesizer monoPanic({48'000.0, 4, 0x615});
    monoPanic.setParameters(monoParameters);
    monoPanic.noteOn(2, 0x615U, 69, 1.0F);
    REQUIRE(monoPanic.set_channel_control(2, MidiControlKind::controlChange, 123, 0, false));
    CHECK(monoPanic.inspectVoice(0).stage == SynthEnvelopeStage::release);

    Synthesizer channelPanic({48'000.0, 4, 0x616});
    channelPanic.setParameters(testSynthParameters());
    channelPanic.noteOn(15, 0x616U, 69, 1.0F);
    channelPanic.all_notes_off(15, false);
    CHECK(channelPanic.inspectVoice(0).stage == SynthEnvelopeStage::release);
}

TEST_CASE("synth CC123 and ordinary key-up release while CC120 hard-stops scoped tails") {
    constexpr NoteToken firstSource = kPerformanceTokenBit | 0x621U;
    constexpr NoteToken secondSource = kPerformanceTokenBit | 0x622U;
    constexpr NoteToken otherChannel = kPerformanceTokenBit | 0x623U;
    constexpr NoteToken arrangement = 0x624U;
    constexpr std::uint8_t firstSlot = 2;
    constexpr std::uint8_t secondSlot = 4;
    Synthesizer synth({48'000.0, 8, 0x624});
    SynthParameters parameters = testSynthParameters();
    parameters.releaseMs = 100.0F;
    synth.setParameters(parameters);
    synth.noteOn(3, firstSource, 69, 1.0F, firstSlot);
    synth.noteOn(3, secondSource, 65, 1.0F, secondSlot);
    synth.noteOn(6, otherChannel, 60, 1.0F, secondSlot);
    synth.noteOn(3, arrangement, 72, 1.0F);
    synth.noteOff(firstSource, 3);
    REQUIRE(synth.inspectVoice(0).stage == SynthEnvelopeStage::release);

    REQUIRE(synth.set_channel_control(3, MidiControlKind::controlChange, 123, 0,
                                      true, true, secondSlot));
    CHECK(synth.inspectVoice(1).stage == SynthEnvelopeStage::release);
    CHECK(synth.inspectVoice(2).active);
    CHECK(synth.inspectVoice(3).active);
    REQUIRE(synth.set_channel_control(3, MidiControlKind::controlChange, 120, 0,
                                      true, true, firstSlot));
    CHECK_FALSE(synth.inspectVoice(0).active); // CC120 removes even an ordinary release tail.
    CHECK(synth.inspectVoice(1).active);      // Same channel, unrelated source survives.
    CHECK(synth.inspectVoice(2).active);      // Other channel survives.
    CHECK(synth.inspectVoice(3).active);      // Arrangement source survives.
    REQUIRE(synth.set_channel_control(3, MidiControlKind::controlChange, 120, 0, true));
    CHECK_FALSE(synth.inspectVoice(1).active);
    CHECK(synth.inspectVoice(3).active);
}

TEST_CASE("CC123 is musical note-off for one-shot drums; CC120 silences only its source") {
    constexpr NoteToken firstSource = kPerformanceTokenBit | 0x631U;
    constexpr NoteToken secondSource = kPerformanceTokenBit | 0x632U;
    constexpr NoteToken secondGate = kPerformanceTokenBit | 0x635U;
    constexpr NoteToken otherChannel = kPerformanceTokenBit | 0x633U;
    constexpr NoteToken arrangement = 0x634U;
    constexpr std::uint8_t firstSlot = 3;
    constexpr std::uint8_t secondSlot = 8;
    std::array<Stereo, 256> samples{};
    samples.fill({1.0F, 1.0F});
    SamplerSlice slice = testSlice(samples.size());
    slice.loop = true;
    slice.loopStartFrame = 0;
    slice.loopEndFrame = samples.size();
    slice.releaseMs = 100.0F;

    DrumRack drums({48'000.0, 8});
    REQUIRE(drums.setPad({60, 0, 0, 0, true},
                         {samples.data(), samples.size(), 48'000}, slice));
    REQUIRE(drums.setPad({61, 0, 0, 0, false},
                         {samples.data(), samples.size(), 48'000}, slice));
    drums.noteOn(4, firstSource, 60, 1.0F, firstSlot);
    drums.noteOff(firstSource, 4); // Ordinary key-up intentionally leaves one-shot audio playing.
    drums.noteOn(4, firstSource + 0x10U, 61, 1.0F, firstSlot);
    drums.noteOn(4, secondSource, 60, 1.0F, secondSlot);
    REQUIRE(drums.set_channel_control(4, MidiControlKind::controlChange, 64, 127,
                                      true, true, secondSlot));
    drums.noteOn(4, secondGate, 61, 1.0F, secondSlot);
    drums.noteOff(secondGate, 4);
    drums.noteOn(7, otherChannel, 60, 1.0F, firstSlot);
    drums.noteOn(4, arrangement, 60, 1.0F);

    REQUIRE(drums.set_channel_control(4, MidiControlKind::controlChange, 123, 0,
                                      true, true, firstSlot));
    const auto hasVoice = [&drums](NoteToken token) {
        for (std::size_t index = 0; index < drums.maxVoices(); ++index) {
            const SamplerVoiceInfo voice = drums.inspectVoice(index);
            if (voice.active && voice.token == token) return true;
        }
        return false;
    };
    CHECK(hasVoice(firstSource)); // CC123, like ordinary key-up, does not cut a one-shot.
    CHECK(drums.inspectVoice(1).stage == SamplerEnvelopeStage::release);
    CHECK(hasVoice(secondSource));
    CHECK(hasVoice(secondGate));
    CHECK(hasVoice(arrangement));

    REQUIRE(drums.set_channel_control(4, MidiControlKind::controlChange, 120, 0,
                                      true, true, firstSlot));
    CHECK_FALSE(hasVoice(firstSource)); // Includes already-key-up and releasing voices.
    CHECK_FALSE(hasVoice(firstSource + 0x10U));
    CHECK(hasVoice(secondSource));      // Same channel, different input source survives.
    CHECK(hasVoice(secondGate));        // Its held pedal is not cleared by the other source's CC120.
    CHECK(drums.inspectVoice(3).sustained);
    CHECK(hasVoice(otherChannel));      // Other channel from first source survives.
    CHECK(hasVoice(arrangement));       // Arrangement source survives.
    drums.noteOn(4, secondGate + 1U, 61, 1.0F, secondSlot);
    drums.noteOff(secondGate + 1U, 4);
    CHECK(drums.inspectVoice(0).sustained);

    Sampler sampler({48'000.0, 4});
    REQUIRE(sampler.setSlice(0, {samples.data(), samples.size(), 48'000}, slice));
    sampler.noteOn(4, firstSource, 60, 1.0F, 0, firstSlot);
    sampler.noteOn(4, secondSource, 60, 1.0F, 0, secondSlot);
    sampler.noteOff(firstSource, 4);
    CHECK(sampler.inspectVoice(0).stage == SamplerEnvelopeStage::release);
    REQUIRE(sampler.set_channel_control(4, MidiControlKind::controlChange, 120, 0,
                                        true, true, firstSlot));
    CHECK_FALSE(sampler.inspectVoice(0).active);
    CHECK(sampler.inspectVoice(1).active);
}

TEST_CASE("modular CC120 hard-stops only its source; note-off and CC123 release envelopes") {
    modular::CompileOptions options;
    options.sampleRate = 48'000.0;
    options.maxBlockFrames = 1024;
    options.maxVoices = 4;
    const auto compiled = modular::compile(modular::PatchGraph::default_patch(), options);
    REQUIRE(compiled);
    modular::Renderer renderer;
    REQUIRE(renderer.prepare(compiled.patch));

    const std::array<modular::MidiEvent, 3> starts{{
        {modular::EventType::note_on, 0, 1, 0, 60, 1.0F, true, 2},
        {modular::EventType::note_on, 0, 2, 0, 64, 1.0F, true, 7},
        {modular::EventType::note_on, 0, 3, 2, 67, 1.0F, true, 2},
    }};
    std::array<float, 1024> output{};
    REQUIRE(renderer.render(output.data(), 1, starts));
    CHECK(renderer.active_voices() == 3);

    renderer.all_sound_off(0, true, 2);
    CHECK(renderer.active_voices() == 2); // Source slot 2 on another channel survives.
    const modular::MidiEvent ordinaryOff{
        modular::EventType::note_off, 0, 2, 0, 64, 0.0F, true, 7};
    REQUIRE(renderer.render(output.data(), 1,
                            std::span<const modular::MidiEvent>(&ordinaryOff, 1)));
    CHECK(renderer.active_voices() == 2);
    renderer.all_notes_off(0, true, 7);
    CHECK(renderer.active_voices() == 2); // CC123-style release, not a hard cut.
    renderer.all_sound_off(0, true, 7);
    CHECK(renderer.active_voices() == 1);
    renderer.all_notes_off(2, true, 2);
    for (int block = 0; block < 9; ++block)
        REQUIRE(renderer.render(output.data(), static_cast<std::uint32_t>(output.size())));
    CHECK(renderer.active_voices() == 0);
}

TEST_CASE("performance voice migration can clear a replaced channel's pedal") {
    constexpr NoteToken liveMask = 1ULL << 63U;
    constexpr NoteToken sourceToken = liveMask | 0x620U;
    constexpr NoteToken replacedToken = liveMask | 0x621U;
    Synthesizer source({48'000.0, 4, 0x620});
    Synthesizer target({48'000.0, 4, 0x620});
    source.setParameters(testSynthParameters());
    target.setParameters(testSynthParameters());
    source.noteOn(0, sourceToken, 69, 1.0F);
    target.noteOn(0, replacedToken, 67, 1.0F);
    REQUIRE(target.set_channel_control(0, MidiControlKind::controlChange, 64, 127, true));
    target.noteOff(replacedToken, 0);
    CHECK(target.inspectVoice(0).sustained);
    REQUIRE(target.can_copy_performance_voices_from(source, liveMask, liveMask));
    REQUIRE(target.copy_performance_voices_from(source, liveMask, liveMask));
    CHECK(target.inspectVoice(0).token == sourceToken);
    target.noteOff(sourceToken, 0);
    CHECK(target.inspectVoice(0).stage == SynthEnvelopeStage::release);
}

TEST_CASE("partial performance migration preserves unselected channels and rejects shared conflicts") {
    constexpr NoteToken selected = kPerformanceTokenBit | 1U;
    constexpr NoteToken unselected = kPerformanceTokenBit | 2U;
    constexpr NoteToken partialMask = kPerformanceTokenBit | 1U;
    Synthesizer source({48'000.0, 4, 0x7788});
    Synthesizer target({48'000.0, 4, 0x7788});
    source.setParameters(testSynthParameters());
    target.setParameters(testSynthParameters());
    source.noteOn(0, selected, 69, 1.0F);
    CHECK(source.set_channel_control(1, MidiControlKind::pitchBend, 0, 0, true));
    target.noteOn(1, unselected, 69, 1.0F);
    REQUIRE(target.can_copy_performance_voices_from(source, partialMask, partialMask));
    REQUIRE(target.copy_performance_voices_from(source, partialMask, partialMask));
    CHECK(target.inspectVoice(0).token == unselected);
    CHECK(target.inspectVoice(0).frequencyHz == doctest::Approx(440.0F));
    CHECK(target.inspectVoice(1).token == selected);
    CHECK(target.inspectVoice(1).frequencyHz == doctest::Approx(440.0F));

    Synthesizer conflictSource({48'000.0, 4, 0x7788});
    Synthesizer conflictTarget({48'000.0, 4, 0x7788});
    conflictSource.setParameters(testSynthParameters());
    conflictTarget.setParameters(testSynthParameters());
    conflictSource.noteOn(1, selected, 69, 1.0F);
    CHECK(conflictSource.set_channel_control(1, MidiControlKind::pitchBend, 0, 0, true));
    conflictTarget.noteOn(1, selected, 69, 1.0F);
    conflictTarget.noteOn(1, unselected, 69, 1.0F);
    CHECK_FALSE(conflictTarget.can_copy_performance_voices_from(
        conflictSource, partialMask, partialMask));
    CHECK_FALSE(conflictTarget.copy_performance_voices_from(
        conflictSource, partialMask, partialMask));
    CHECK(conflictTarget.inspectVoice(0).frequencyHz == doctest::Approx(440.0F));
    CHECK(conflictTarget.inspectVoice(1).frequencyHz == doctest::Approx(440.0F));
}

TEST_CASE("synth channel volume mutes after filter without changing filter excitation") {
    SynthParameters parameters = testSynthParameters();
    parameters.filterEnabled = true;
    parameters.filterCutoffHz = 900.0F;
    parameters.filterResonance = 1.1F;
    Synthesizer reference({48'000.0, 2, 0xDADA});
    Synthesizer muted({48'000.0, 2, 0xDADA});
    reference.setParameters(parameters);
    muted.setParameters(parameters);
    reference.enable_taps(true);
    muted.enable_taps(true);
    reference.noteOn(0, 0x710U, 69, 1.0F);
    muted.noteOn(0, 0x710U, 69, 1.0F);
    CHECK(muted.set_channel_control(0, MidiControlKind::controlChange, 7, 0, false));
    std::array<Stereo, 32> referenceOutput{};
    std::array<Stereo, 32> mutedOutput{};
    reference.render(referenceOutput.data(), static_cast<std::uint32_t>(referenceOutput.size()));
    muted.render(mutedOutput.data(), static_cast<std::uint32_t>(mutedOutput.size()));
    const SynthVoiceInfo referenceVoice = reference.inspectVoice(0);
    const SynthVoiceInfo mutedVoice = muted.inspectVoice(0);
    CHECK(mutedVoice.outputPeak == doctest::Approx(0.0F));
    CHECK(mutedVoice.voiceOutputTap.l == doctest::Approx(0.0F));
    CHECK(mutedVoice.voiceOutputTap.r == doctest::Approx(0.0F));
    CHECK(mutedVoice.filterInputTap.l == doctest::Approx(referenceVoice.filterInputTap.l));
    CHECK(mutedVoice.filterInputTap.r == doctest::Approx(referenceVoice.filterInputTap.r));
    CHECK(mutedVoice.filterOutputTap.l == doctest::Approx(referenceVoice.filterOutputTap.l));
    CHECK(mutedVoice.filterOutputTap.r == doctest::Approx(referenceVoice.filterOutputTap.r));
}

TEST_CASE("leaving chromatic mode clears only its melodic controls") {
    std::array<Stereo, 64> samples{};
    samples.fill({1.0F, 1.0F});
    SamplerSlice shortSlice = testSlice(2);
    DrumRack rack({48'000.0, 2});
    rack.setChromatic(true);
    DrumPad pad{60, 0, 0, 0, true};
    REQUIRE(rack.setPad(pad, {samples.data(), samples.size(), 48'000}, shortSlice));
    CHECK(rack.set_channel_control(0, MidiControlKind::controlChange, 7, 0, false));
    rack.noteOn(0, 0x720U, 60, 1.0F);
    CHECK(rack.renderSample().l == doctest::Approx(0.0F));
    CHECK(rack.inspectVoice(0).sourcePosition == doctest::Approx(1.0));

    rack.setChromatic(false);
    CHECK(rack.inspectVoice(0).active);
    CHECK(rack.inspectVoice(0).sourcePosition == doctest::Approx(1.0));
    CHECK(rack.renderSample().l == doctest::Approx(1.0F));
    CHECK(rack.inspectVoice(0).sourcePosition == doctest::Approx(2.0));
    rack.noteOn(0, 0x721U, 60, 1.0F);
    CHECK(rack.renderSample().l == doctest::Approx(1.0F));
}

TEST_CASE("switching drum-rack mode preserves channel sustain state") {
    std::array<Stereo, 64> samples{};
    samples.fill({1.0F, 1.0F});
    SamplerSlice slice = testSlice(samples.size());
    DrumRack rack({48'000.0, 2});
    rack.setChromatic(true);
    DrumPad pad{60, 0, 0, 0, false};
    REQUIRE(rack.setPad(pad, {samples.data(), samples.size(), 48'000}, slice));
    rack.noteOn(4, 0x722U, 60, 1.0F);
    rack.setSustainPedal(4, true);
    rack.noteOff(0x722U, 4);
    CHECK(rack.inspectVoice(0).sustained);
    rack.setChromatic(false);
    CHECK(rack.inspectVoice(0).sustained);
    rack.setSustainPedal(4, false);
    CHECK(rack.inspectVoice(0).stage == SamplerEnvelopeStage::release);
}

TEST_CASE("synth stop latches muted tails and resets control banks for new notes") {
    constexpr NoteToken live = kPerformanceTokenBit | 0x801U;
    constexpr NoteToken newLive = kPerformanceTokenBit | 0x803U;
    Synthesizer synth({48'000.0, 8, 0x811});
    synth.setParameters(testSynthParameters());
    synth.noteOn(0, 0x800U, 69, 1.0F);
    synth.noteOn(0, live, 69, 1.0F);
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 7, 0, false));
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 7, 0, true));

    synth.latch_tail_controls();
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 7, 127, false));
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 7, 127, true));
    synth.latch_tail_controls();
    synth.allNotesOff(false);
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 121, 0, false));
    CHECK(synth.set_channel_control(0, MidiControlKind::controlChange, 121, 0, true));
    std::array<Stereo, 16> tail{};
    synth.render(tail.data(), static_cast<std::uint32_t>(tail.size()));
    for (const Stereo sample : tail) {
        CHECK(sample.l == doctest::Approx(0.0F));
        CHECK(sample.r == doctest::Approx(0.0F));
    }

    synth.noteOn(0, 0x802U, 69, 1.0F);
    synth.noteOn(0, newLive, 69, 1.0F);
    std::array<Stereo, 32> newNotes{};
    synth.render(newNotes.data(), static_cast<std::uint32_t>(newNotes.size()));
    std::size_t arrangementIndex = synth.maxVoices();
    std::size_t performanceIndex = synth.maxVoices();
    for (std::size_t i = 0; i < synth.maxVoices(); ++i) {
        const SynthVoiceInfo voice = synth.inspectVoice(i);
        if (voice.token == 0x802U) arrangementIndex = i;
        if (voice.token == newLive) performanceIndex = i;
    }
    REQUIRE(arrangementIndex < synth.maxVoices());
    REQUIRE(performanceIndex < synth.maxVoices());
    CHECK(synth.inspectVoice(arrangementIndex).frequencyHz == doctest::Approx(440.0F));
    CHECK(synth.inspectVoice(performanceIndex).frequencyHz == doctest::Approx(440.0F));
    CHECK(synth.inspectVoice(arrangementIndex).outputPeak > 0.0F);
    CHECK(synth.inspectVoice(performanceIndex).outputPeak > 0.0F);
}

TEST_CASE("synth stop latches arrangement and performance bends across held and releasing voices") {
    constexpr NoteToken arrangement = 0x811U;
    constexpr NoteToken releasing = kPerformanceTokenBit | 0x812U;
    constexpr NoteToken pedalHeld = kPerformanceTokenBit | 0x813U;
    const SynthConfig config{48'000.0, 8, 0x822};
    Synthesizer reference(config);
    Synthesizer latched(config);
    SynthParameters parameters = testSynthParameters();
    parameters.modulationDepths[9][static_cast<std::size_t>(SynthModDestination::pitchSemitones)] = 0.25F;
    parameters.modulationDepths[10][static_cast<std::size_t>(SynthModDestination::pitchSemitones)] = 0.25F;
    reference.setParameters(parameters);
    latched.setParameters(parameters);
    for (Synthesizer* synth : {&reference, &latched}) {
        synth->noteOn(0, arrangement, 69, 1.0F);
        synth->noteOn(0, releasing, 69, 1.0F);
        synth->noteOn(0, pedalHeld, 69, 1.0F);
        CHECK(synth->set_channel_control(0, MidiControlKind::pitchBend, 0, 16'383, false));
        CHECK(synth->set_channel_control(0, MidiControlKind::controlChange, 1, 127, false));
        CHECK(synth->set_channel_control(0, MidiControlKind::controlChange, 7, 96, false));
        CHECK(synth->set_channel_control(0, MidiControlKind::controlChange, 10, 0, false));
        CHECK(synth->set_channel_control(0, MidiControlKind::controlChange, 11, 100, false));
        CHECK(synth->set_channel_control(0, MidiControlKind::controlChange, 74, 127, false));
        CHECK(synth->set_channel_control(0, MidiControlKind::pitchBend, 0, 0, true));
        CHECK(synth->set_channel_control(0, MidiControlKind::controlChange, 7, 110, true));
        CHECK(synth->set_channel_control(0, MidiControlKind::controlChange, 10, 127, true));
        CHECK(synth->set_channel_control(0, MidiControlKind::controlChange, 11, 96, true));
    }
    std::array<Stereo, 8> warmA{};
    std::array<Stereo, 8> warmB{};
    reference.render(warmA.data(), static_cast<std::uint32_t>(warmA.size()));
    latched.render(warmB.data(), static_cast<std::uint32_t>(warmB.size()));
    reference.noteOff(releasing, 0);
    latched.noteOff(releasing, 0);
    reference.set_sustain_pedal(0, true);
    latched.set_sustain_pedal(0, true);
    reference.noteOff(pedalHeld, 0);
    latched.noteOff(pedalHeld, 0);
    CHECK(latched.inspectVoice(1).stage == SynthEnvelopeStage::release);
    CHECK(latched.inspectVoice(2).sustained);

    latched.latch_tail_controls();
    CHECK(latched.set_channel_control(0, MidiControlKind::pitchBend, 0, 8192, false));
    CHECK(latched.set_channel_control(0, MidiControlKind::pitchBend, 0, 8192, true));
    latched.latch_tail_controls();
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 1, 0, false));
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 7, 127, false));
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 10, 64, false));
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 74, 0, false));
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 7, 0, true));
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 10, 64, true));
    reference.allNotesOff(false);
    latched.allNotesOff(false);
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 121, 0, false));
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 121, 0, true));
    CHECK(latched.inspectVoice(0).frequencyHz == doctest::Approx(
        440.0F * std::exp2(((8191.0F / 8192.0F) * 2.0F + 0.5F) / 12.0F)).epsilon(1e-5));
    CHECK(latched.inspectVoice(1).frequencyHz == doctest::Approx(440.0F * std::exp2(-2.0F / 12.0F)).epsilon(1e-5));

    std::array<Stereo, 32> referenceTail{};
    std::array<Stereo, 32> latchedTail{};
    reference.render(referenceTail.data(), static_cast<std::uint32_t>(referenceTail.size()));
    latched.render(latchedTail.data(), static_cast<std::uint32_t>(latchedTail.size()));
    for (std::size_t i = 0; i < referenceTail.size(); ++i) {
        CHECK(latchedTail[i].l == referenceTail[i].l);
        CHECK(latchedTail[i].r == referenceTail[i].r);
    }
}

TEST_CASE("sampler stop latches muted tails and reset controls only affect new notes") {
    std::array<Stereo, 256> samples{};
    samples.fill({1.0F, 1.0F});
    Sampler sampler({48'000.0, 8});
    REQUIRE(sampler.setSlice(0, {samples.data(), samples.size(), 48'000}, testSlice(samples.size())));
    constexpr NoteToken live = kPerformanceTokenBit | 0x821U;
    constexpr NoteToken newLive = kPerformanceTokenBit | 0x823U;
    sampler.noteOn(0, 0x820U, 60, 1.0F);
    sampler.noteOn(0, live, 60, 1.0F);
    CHECK(sampler.set_channel_control(0, MidiControlKind::controlChange, 7, 0, false));
    CHECK(sampler.set_channel_control(0, MidiControlKind::controlChange, 7, 0, true));

    sampler.latch_tail_controls();
    CHECK(sampler.set_channel_control(0, MidiControlKind::controlChange, 7, 127, false));
    CHECK(sampler.set_channel_control(0, MidiControlKind::controlChange, 7, 127, true));
    sampler.latch_tail_controls();
    sampler.allNotesOff(false);
    CHECK(sampler.set_channel_control(0, MidiControlKind::controlChange, 121, 0, false));
    CHECK(sampler.set_channel_control(0, MidiControlKind::controlChange, 121, 0, true));
    std::array<Stereo, 16> tail{};
    sampler.render(tail.data(), static_cast<std::uint32_t>(tail.size()));
    for (const Stereo sample : tail) {
        CHECK(sample.l == doctest::Approx(0.0F));
        CHECK(sample.r == doctest::Approx(0.0F));
    }

    sampler.noteOn(0, 0x822U, 60, 1.0F);
    sampler.noteOn(0, newLive, 60, 1.0F);
    std::array<Stereo, 32> newNotes{};
    sampler.render(newNotes.data(), static_cast<std::uint32_t>(newNotes.size()));
    CHECK(newNotes[0].l == doctest::Approx(2.0F));
    CHECK(sampler.inspect().outputPeak > 0.0F);
    std::size_t arrangementIndex = sampler.maxVoices();
    std::size_t performanceIndex = sampler.maxVoices();
    for (std::size_t i = 0; i < sampler.maxVoices(); ++i) {
        const SamplerVoiceInfo voice = sampler.inspectVoice(i);
        if (voice.token == 0x822U) arrangementIndex = i;
        if (voice.token == newLive) performanceIndex = i;
    }
    REQUIRE(arrangementIndex < sampler.maxVoices());
    REQUIRE(performanceIndex < sampler.maxVoices());
    CHECK(sampler.inspectVoice(arrangementIndex).sourcePosition == doctest::Approx(32.0));
    CHECK(sampler.inspectVoice(performanceIndex).sourcePosition == doctest::Approx(32.0));
}

TEST_CASE("sampler stop latches performance and arrangement bends onto held and released PCM tails") {
    std::array<Stereo, 256> samples{};
    fillSine(samples);
    SamplerSlice slice = testSlice(samples.size());
    slice.loop = true;
    slice.loopStartFrame = 0;
    slice.loopEndFrame = samples.size();
    const SamplerConfig config{48'000.0, 8};
    Sampler reference(config);
    Sampler latched(config);
    REQUIRE(reference.setSlice(0, {samples.data(), samples.size(), 48'000}, slice));
    REQUIRE(latched.setSlice(0, {samples.data(), samples.size(), 48'000}, slice));
    constexpr NoteToken arrangement = 0x831U;
    constexpr NoteToken releasing = kPerformanceTokenBit | 0x832U;
    constexpr NoteToken pedalHeld = kPerformanceTokenBit | 0x833U;
    for (Sampler* sampler : {&reference, &latched}) {
        sampler->noteOn(0, arrangement, 60, 1.0F);
        sampler->noteOn(0, releasing, 60, 1.0F);
        sampler->noteOn(0, pedalHeld, 60, 1.0F);
        CHECK(sampler->set_channel_control(0, MidiControlKind::pitchBend, 0, 16'383, false));
        CHECK(sampler->set_channel_control(0, MidiControlKind::pitchBend, 0, 0, true));
        CHECK(sampler->set_channel_control(0, MidiControlKind::controlChange, 7, 96, false));
        CHECK(sampler->set_channel_control(0, MidiControlKind::controlChange, 10, 0, false));
        CHECK(sampler->set_channel_control(0, MidiControlKind::controlChange, 11, 100, false));
        CHECK(sampler->set_channel_control(0, MidiControlKind::controlChange, 7, 110, true));
        CHECK(sampler->set_channel_control(0, MidiControlKind::controlChange, 10, 127, true));
        CHECK(sampler->set_channel_control(0, MidiControlKind::controlChange, 11, 96, true));
    }
    std::array<Stereo, 8> warmA{};
    std::array<Stereo, 8> warmB{};
    reference.render(warmA.data(), static_cast<std::uint32_t>(warmA.size()));
    latched.render(warmB.data(), static_cast<std::uint32_t>(warmB.size()));
    reference.noteOff(releasing, 0);
    latched.noteOff(releasing, 0);
    reference.setSustainPedal(0, true);
    latched.setSustainPedal(0, true);
    reference.noteOff(pedalHeld, 0);
    latched.noteOff(pedalHeld, 0);
    CHECK(latched.inspectVoice(1).stage == SamplerEnvelopeStage::release);
    CHECK(latched.inspectVoice(2).sustained);

    latched.latch_tail_controls();
    CHECK(latched.set_channel_control(0, MidiControlKind::pitchBend, 0, 8192, false));
    CHECK(latched.set_channel_control(0, MidiControlKind::pitchBend, 0, 8192, true));
    latched.latch_tail_controls();
    reference.allNotesOff(false);
    latched.allNotesOff(false);
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 121, 0, false));
    CHECK(latched.set_channel_control(0, MidiControlKind::controlChange, 121, 0, true));

    std::array<Stereo, 32> referenceTail{};
    std::array<Stereo, 32> latchedTail{};
    reference.render(referenceTail.data(), static_cast<std::uint32_t>(referenceTail.size()));
    latched.render(latchedTail.data(), static_cast<std::uint32_t>(latchedTail.size()));
    for (std::size_t i = 0; i < referenceTail.size(); ++i) {
        CHECK(latchedTail[i].l == referenceTail[i].l);
        CHECK(latchedTail[i].r == referenceTail[i].r);
    }
}
