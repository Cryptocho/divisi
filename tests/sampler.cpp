#include <divisi/sampler.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <limits>

namespace {
using namespace divisi;

SamplerSlice fullSlice(std::uint64_t frames) {
    SamplerSlice slice{};
    slice.startFrame = 0;
    slice.endFrame = frames;
    return slice;
}

[[nodiscard]] bool near(float value, float expected, float epsilon = 1.0e-5F) {
    return std::abs(value - expected) <= epsilon;
}
} // namespace

TEST_CASE("sampler honors original source frames and converts 44.1 kHz to 48 kHz") {
    std::array<Stereo, 12> ramp{};
    for (std::size_t i = 0; i < ramp.size(); ++i) ramp[i] = {static_cast<float>(i), static_cast<float>(i)};
    Sampler sampler({48'000.0, 4});
    SamplerSlice slice = fullSlice(ramp.size());
    slice.startFrame = 2;
    slice.endFrame = 8;
    slice.rootKey = 60;
    REQUIRE(sampler.setSlice(0, {ramp.data(), ramp.size(), 44'100}, slice));
    sampler.noteOn(101, 60, 1.0F);
    std::array<Stereo, 4> first{};
    std::array<Stereo, 4> second{};
    sampler.render(first.data(), 2);
    sampler.render(second.data(), 2);
    CHECK(near(first[0].l, 2.0F));
    CHECK(near(first[1].l, 2.91875F));
    CHECK(near(second[0].l, 3.8375F));
    CHECK(near(second[1].l, 4.75625F));
    CHECK(sampler.inspect().renderedFrames == 4);
    CHECK(sampler.inspectVoice(0).sourcePosition > 5.67);
}

TEST_CASE("sampler applies source-frame fades and a deterministic half-open loop") {
    std::array<Stereo, 12> ones{};
    ones.fill({1.0F, 1.0F});
    Sampler faded({48'000.0, 2});
    SamplerSlice slice = fullSlice(ones.size());
    slice.fadeInFrames = 4;
    slice.fadeOutFrames = 4;
    REQUIRE(faded.setSlice(0, {ones.data(), ones.size(), 48'000}, slice));
    faded.noteOn(1, 60, 1.0F);
    std::array<Stereo, 12> fadeOutput{};
    faded.render(fadeOutput.data(), static_cast<std::uint32_t>(fadeOutput.size()));
    CHECK(near(fadeOutput[0].l, 0.0F));
    CHECK(near(fadeOutput[1].l, 0.25F));
    CHECK(near(fadeOutput[3].l, 0.75F));
    CHECK(near(fadeOutput[4].l, 1.0F));
    CHECK(near(fadeOutput[8].l, 1.0F));
    CHECK(near(fadeOutput[9].l, 0.75F));
    CHECK(near(fadeOutput[10].l, 0.5F));
    CHECK(near(fadeOutput[11].l, 0.25F));

    std::array<Stereo, 8> ramp{};
    for (std::size_t i = 0; i < ramp.size(); ++i) ramp[i] = {static_cast<float>(i), static_cast<float>(i)};
    Sampler looping({48'000.0, 1});
    SamplerSlice loop = fullSlice(ramp.size());
    loop.startFrame = 2;
    loop.endFrame = 6;
    loop.loop = true;
    loop.loopStartFrame = 3;
    loop.loopEndFrame = 5;
    REQUIRE(looping.setSlice(0, {ramp.data(), ramp.size(), 48'000}, loop));
    looping.noteOn(1, 60, 1.0F);
    std::array<Stereo, 7> loopOutput{};
    looping.render(loopOutput.data(), static_cast<std::uint32_t>(loopOutput.size()));
    const std::array<float, 7> expected{2, 3, 4, 3, 4, 3, 4};
    for (std::size_t i = 0; i < expected.size(); ++i) CHECK(near(loopOutput[i].l, expected[i]));
}

TEST_CASE("sampler amp and pitch envelopes use output-sample timing") {
    std::array<Stereo, 64> ones{};
    ones.fill({1.0F, 1.0F});
    Sampler sampler({48'000.0, 2});
    SamplerSlice slice = fullSlice(ones.size());
    slice.attackMs = 3.0F * 1000.0F / 48'000.0F;
    slice.decayMs = 2.0F * 1000.0F / 48'000.0F;
    slice.sustain = 0.5F;
    slice.releaseMs = 4.0F * 1000.0F / 48'000.0F;
    REQUIRE(sampler.setSlice(0, {ones.data(), ones.size(), 48'000}, slice));
    sampler.noteOn(71, 60, 1.0F);
    std::array<Stereo, 6> output{};
    sampler.render(output.data(), static_cast<std::uint32_t>(output.size()));
    CHECK(near(output[0].l, 0.0F));
    CHECK(near(output[1].l, 1.0F / 3.0F));
    CHECK(near(output[2].l, 2.0F / 3.0F));
    CHECK(near(output[3].l, 1.0F));
    CHECK(near(output[4].l, 0.75F));
    CHECK(near(output[5].l, 0.5F));
    sampler.noteOff(71);
    CHECK(sampler.inspect().releasingVoices == 1);
    std::array<Stereo, 4> release{};
    sampler.render(release.data(), static_cast<std::uint32_t>(release.size()));
    CHECK(near(release[0].l, 0.5F));
    CHECK(near(release[1].l, 0.375F));
    CHECK(near(release[2].l, 0.25F));
    CHECK(near(release[3].l, 0.125F));
    CHECK(sampler.inspect().activeVoices == 0);

    Sampler pitch({48'000.0, 1});
    SamplerSlice pitched = fullSlice(ones.size());
    pitched.pitchEnvSemitones = 12.0F;
    pitched.pitchEnvDecayMs = 2.0F * 1000.0F / 48'000.0F;
    REQUIRE(pitch.setSlice(0, {ones.data(), ones.size(), 48'000}, pitched));
    pitch.noteOn(72, 60, 1.0F);
    (void)pitch.renderSample();
    CHECK(near(static_cast<float>(pitch.inspectVoice(0).sourcePosition), 2.0F));
    (void)pitch.renderSample();
    CHECK(near(static_cast<float>(pitch.inspectVoice(0).sourcePosition), 2.0F + std::sqrt(2.0F)));
}

TEST_CASE("sampler voice stealing, pedal, panic, reset, and checkpoints are deterministic") {
    std::array<Stereo, 128> ramp{};
    for (std::size_t i = 0; i < ramp.size(); ++i) ramp[i] = {static_cast<float>(i) * 0.01F,
                                                               static_cast<float>(i) * 0.01F};
    Sampler source({48'000.0, 1});
    SamplerSlice slice = fullSlice(ramp.size());
    slice.releaseMs = 10.0F;
    REQUIRE(source.setSlice(0, {ramp.data(), ramp.size(), 48'000}, slice));
    source.noteOn(10, 60, 1.0F);
    std::array<Stereo, 5> advance{};
    source.render(advance.data(), 5);
    Sampler checkpoint({48'000.0, 1});
    checkpoint.copy_state_from(source);
    std::array<Stereo, 16> a{};
    std::array<Stereo, 16> b{};
    source.render(a.data(), static_cast<std::uint32_t>(a.size()));
    checkpoint.render(b.data(), static_cast<std::uint32_t>(b.size()));
    for (std::size_t i = 0; i < a.size(); ++i) {
        CHECK(a[i].l == b[i].l);
        CHECK(a[i].r == b[i].r);
    }
    CHECK(source.inspect().renderedFrames == checkpoint.inspect().renderedFrames);

    source.noteOn(11, 61, 1.0F);
    CHECK(source.inspect().stolenVoices == 1);
    source.setSustainPedal(true);
    source.noteOff(11);
    CHECK(source.inspect().heldVoices == 1);
    source.setSustainPedal(false);
    CHECK(source.inspect().releasingVoices == 1);
    source.allNotesOff(true);
    CHECK(source.inspect().activeVoices == 0);
    source.reset();
    CHECK(source.inspect().renderedFrames == 0);
    CHECK(source.inspect().stolenVoices == 0);
    CHECK(source.setSlice(0, {ramp.data(), ramp.size(), 48'000}, slice));
    source.noteOn(12, 60, 1.0F);
    CHECK(source.inspect().activeVoices == 1);
}

TEST_CASE("drum rack maps keys, chokes groups, and keeps independent output dry-free") {
    std::array<Stereo, 32> samples{};
    samples.fill({0.5F, 0.25F});
    DrumRack rack({48'000.0, 8});
    SamplerSlice slice = fullSlice(samples.size());
    DrumPad chainPad{36, 0, 0, 0, true};
    DrumPad lanePad{38, 0, 1, 1, true};
    REQUIRE(rack.setPad(chainPad, {samples.data(), samples.size(), 48'000}, slice));
    REQUIRE(rack.setPad(lanePad, {samples.data(), samples.size(), 48'000}, slice));
    DrumPad queried{};
    CHECK(rack.getPad(38, queried));
    CHECK(queried.outputIndex == 1);
    CHECK(rack.hasPad(36));
    rack.noteOn(1, 36, 1.0F);
    rack.noteOn(2, 38, 1.0F);
    std::array<Stereo, 4> chain{};
    std::array<Stereo, 4> lane{};
    std::array<Stereo*, 1> outputs{lane.data()};
    rack.render(chain.data(), outputs, 4);
    for (std::size_t i = 0; i < chain.size(); ++i) {
        CHECK(near(chain[i].l, 0.5F));
        CHECK(near(chain[i].r, 0.25F));
        CHECK(near(lane[i].l, 0.5F));
        CHECK(near(lane[i].r, 0.25F));
    }

    DrumRack hats({48'000.0, 8});
    DrumPad open{46, 3, 1, 0, true};
    DrumPad closed{42, 3, 0, 1, true};
    REQUIRE(hats.setPad(open, {samples.data(), samples.size(), 48'000}, slice));
    REQUIRE(hats.setPad(closed, {samples.data(), samples.size(), 48'000}, slice));
    hats.noteOn(4, 46, 1.0F);
    std::array<Stereo, 2> openLane{};
    std::array<Stereo*, 1> openOutputs{openLane.data()};
    std::array<Stereo, 2> noChain{};
    hats.render(noChain.data(), openOutputs, 2);
    hats.noteOn(5, 42, 1.0F);
    CHECK(hats.inspect().releasingVoices == 1);
    std::array<Stereo, 2> rackLanes{};
    hats.renderSample(rackLanes);
    CHECK(near(rackLanes[0].l, 0.5F));
    CHECK(near(rackLanes[1].l, 0.5F));
    CHECK(hats.inspectVoice(0).outputIndex == 1);
    CHECK(hats.inspectVoice(1).outputIndex == 0);

    hats.noteOff(5); // one-shot pads ignore musical key release
    CHECK(hats.inspect().activeVoices == 2);
    DrumRack rackCheckpoint({48'000.0, 8});
    rackCheckpoint.copy_state_from(hats);
    std::array<Stereo, 2> originalLanes{};
    std::array<Stereo, 2> copiedLanes{};
    hats.renderSample(originalLanes);
    rackCheckpoint.renderSample(copiedLanes);
    CHECK(originalLanes[0].l == copiedLanes[0].l);
    CHECK(originalLanes[1].l == copiedLanes[1].l);
    rackCheckpoint.reset();
    CHECK(rackCheckpoint.inspect().activeVoices == 0);
    CHECK(rackCheckpoint.hasPad(42));
    rackCheckpoint.noteOn(9, 42, 1.0F);
    CHECK(rackCheckpoint.inspect().activeVoices == 1);
    hats.allNotesOff(true);
    CHECK(hats.inspect().activeVoices == 0);
    hats.clearPad(42);
    CHECK_FALSE(hats.hasPad(42));
}

TEST_CASE("drum rack choke groups release same-key retriggers without changing other notes") {
    std::array<Stereo, 512> samples{};
    samples.fill({0.5F, 0.5F});
    const SampleData data{samples.data(), samples.size(), 48'000};
    SamplerSlice slice = fullSlice(samples.size());
    slice.releaseMs = 6.0F;

    DrumRack rack({48'000.0, 8});
    REQUIRE(rack.setPad({42, 3, 0, 0, false}, data, slice));
    rack.noteOn(0, 101, 42, 1.0F);
    rack.noteOn(16, 102, 42, 1.0F); // invalid channel must not choke
    rack.noteOn(0, 103, 200, 1.0F); // unmapped key must not choke
    CHECK(rack.inspect().activeVoices == 1);
    CHECK(rack.inspect().releasingVoices == 0);
    CHECK(rack.inspectVoice(0).stage == SamplerEnvelopeStage::sustain);

    rack.noteOn(0, 104, 42, 1.0F);
    CHECK(rack.inspect().activeVoices == 2);
    CHECK(rack.inspect().releasingVoices == 1);
    CHECK(rack.inspectVoice(0).token == 101);
    CHECK(rack.inspectVoice(0).midiNote == 42);
    CHECK(rack.inspectVoice(0).stage == SamplerEnvelopeStage::release);
    CHECK_FALSE(rack.inspectVoice(0).keyDown);
    CHECK(rack.inspectVoice(1).token == 104);
    CHECK(rack.inspectVoice(1).stage == SamplerEnvelopeStage::sustain);
    CHECK(near(rack.renderSample().l, 1.0F)); // both voices sound on the first release frame

    for (int frame = 1; frame < 143; ++frame) (void)rack.renderSample();
    CHECK(rack.inspect().releasingVoices == 1);
    CHECK(near(rack.inspectVoice(0).envelope, 1.0F / 144.0F));
    CHECK(near(rack.renderSample().l, 0.5F + 0.5F / 144.0F));
    CHECK(rack.inspect().activeVoices == 1);
    CHECK(rack.inspect().releasingVoices == 0);

    rack.noteOff(104, 0);
    CHECK(rack.inspect().releasingVoices == 1);
    for (int frame = 0; frame < 144; ++frame) (void)rack.renderSample();
    CHECK(rack.inspect().activeVoices == 1); // normal note-off keeps the configured 6 ms release

    DrumRack ungrouped({48'000.0, 4});
    REQUIRE(ungrouped.setPad({42, 0, 0, 0, false}, data, slice));
    ungrouped.noteOn(0, 201, 42, 1.0F);
    ungrouped.noteOn(0, 202, 42, 1.0F);
    CHECK(ungrouped.inspect().activeVoices == 2);
    CHECK(ungrouped.inspect().releasingVoices == 0);
}

TEST_CASE("sampler validates extreme inputs and reports non-finite source samples") {
    std::array<Stereo, 4> values{{{std::numeric_limits<float>::infinity(), 0.0F},
                                  {1.0F, 1.0F}, {1.0F, 1.0F}, {1.0F, 1.0F}}};
    Sampler sampler({48'000.0, 1});
    SamplerSlice slice = fullSlice(values.size());
    REQUIRE(sampler.setSlice(0, {values.data(), values.size(), 48'000}, slice));
    const double rate = sampler.sampleRate();
    CHECK_FALSE(sampler.prepare({0.0, 1}));
    CHECK(sampler.sampleRate() == rate);
    sampler.setParameters({std::numeric_limits<float>::quiet_NaN(), 99.0F});
    CHECK(sampler.parameters().level == 1.0F);
    CHECK(sampler.parameters().velocitySensitivity == 2.0F);
    sampler.noteOn(1, 60, std::numeric_limits<float>::infinity());
    const Stereo result = sampler.renderSample();
    CHECK(result.l == 0.0F);
    CHECK(result.r == 0.0F);
    CHECK(sampler.inspect().nonFiniteOutputSeen);

    SamplerParameter parameter{};
    CHECK(sampler_parameter_id("level", parameter));
    CHECK(parameter == SamplerParameter::level);
    CHECK(sampler_parameter_key(SamplerParameter::level) == "level");
    CHECK(sampler_parameter_id("velocity_sensitivity", parameter));
    CHECK(parameter == SamplerParameter::velocitySensitivity);
    CHECK(sampler_parameter_key(SamplerParameter::velocitySensitivity) == "velocity_sensitivity");
    CHECK_FALSE(sampler_parameter_id("velocitySensitivity", parameter));
    CHECK_FALSE(sampler_parameter_id("not-a-param", parameter));
    const auto specs = samplerParameterSpecs();
    REQUIRE(specs.size() == 2);
    CHECK(specs[0].unit == "linear");
    CHECK(specs[1].unit == "linear");
    DrumRack rack;
    rack.setParameter(SamplerParameter::level, 2.25);
    rack.setParameter(SamplerParameter::velocitySensitivity, 0.4);
    CHECK(rack.parameter(SamplerParameter::level) == 2.25);
    CHECK(std::abs(rack.parameter(SamplerParameter::velocitySensitivity) - 0.4) < 1.0e-6);
}

TEST_CASE("sampler keeps pedal, note-off, and panic state isolated by MIDI channel") {
    std::array<Stereo, 256> samples{};
    samples.fill({0.75F, 0.5F});
    Sampler sampler({48'000.0, 4});
    SamplerSlice slice = fullSlice(samples.size());
    slice.releaseMs = 8.0F;
    REQUIRE(sampler.setSlice(0, {samples.data(), samples.size(), 48'000}, slice));
    sampler.noteOn(2, 55, 60, 1.0F);
    sampler.noteOn(3, 55, 60, 0.8F);
    CHECK(sampler.inspect().activeVoices == 2);
    CHECK(sampler.inspectVoice(0).midiChannel == 2);
    CHECK(sampler.inspectVoice(1).midiChannel == 3);

    sampler.setSustainPedal(2, true);
    sampler.noteOff(55, 2);
    sampler.noteOff(55, 3);
    CHECK(sampler.inspectVoice(0).sustained);
    CHECK_FALSE(sampler.inspectVoice(1).sustained);
    CHECK(sampler.inspectVoice(0).stage == SamplerEnvelopeStage::sustain);
    CHECK(sampler.inspectVoice(1).stage == SamplerEnvelopeStage::release);
    CHECK(sampler.inspect().heldVoices == 1);

    Sampler checkpoint({48'000.0, 4});
    checkpoint.copy_state_from(sampler);
    checkpoint.setSustainPedal(2, false);
    CHECK(checkpoint.inspect().releasingVoices == 2);
    CHECK(sampler.inspectVoice(0).sustained); // pedal state was copied, not aliased

    sampler.allNotesOff(3, true);
    CHECK(sampler.inspect().activeVoices == 1);
    CHECK(sampler.inspectVoice(0).midiChannel == 2);
    sampler.allNotesOff(2, true);
    CHECK(sampler.inspect().activeVoices == 0);

    sampler.noteOn(16, 99, 60, 1.0F);
    sampler.setSustainPedal(16, true);
    sampler.noteOff(99, 16);
    sampler.allNotesOff(16, true);
    CHECK(sampler.inspect().activeVoices == 0);
}

TEST_CASE("drum rack forwards channel-specific note and pedal events") {
    std::array<Stereo, 256> samples{};
    samples.fill({0.5F, 0.5F});
    DrumRack rack({48'000.0, 4});
    SamplerSlice slice = fullSlice(samples.size());
    slice.releaseMs = 5.0F;
    DrumPad pad{36, 0, 0, 0, false};
    REQUIRE(rack.setPad(pad, {samples.data(), samples.size(), 48'000}, slice));

    rack.noteOn(4, 77, 36, 1.0F);
    rack.noteOn(5, 77, 36, 1.0F);
    rack.setSustainPedal(4, true);
    rack.noteOff(77, 4);
    rack.noteOff(77, 5);
    CHECK(rack.inspect().activeVoices == 2);
    CHECK(rack.inspectVoice(0).sustained);
    CHECK(rack.inspectVoice(1).stage == SamplerEnvelopeStage::release);
    rack.allNotesOff(5, true);
    CHECK(rack.inspect().activeVoices == 1);
    CHECK(rack.inspectVoice(0).midiChannel == 4);
    rack.allNotesOff(4, true);
    CHECK(rack.inspect().activeVoices == 0);
}

TEST_CASE("sampler pads play chromatically with exact-key priority, tuning, routing and release") {
    std::array<Stereo, 2'048> samples{};
    samples.fill({0.5F, 0.5F});
    SamplerSlice slice = fullSlice(samples.size());
    slice.rootKey = 60;
    slice.tuningCents = 100.0F;
    slice.releaseMs = 1.0F;

    DrumRack sampler({48'000.0, 4});
    sampler.setChromatic(true);
    const DrumPad routedPad{60, 0, 1, 0, true};
    REQUIRE(sampler.setPad(routedPad, {samples.data(), samples.size(), 48'000}, slice));
    sampler.noteOn(0, 101, 61, 1.0F); // unmapped key selects the sole sample
    std::array<Stereo, 2> lanes{};
    sampler.renderSample(lanes);
    CHECK(near(lanes[0].l, 0.0F));
    CHECK(near(lanes[1].l, 0.5F));
    CHECK(sampler.inspectVoice(0).sliceIndex == 0);
    CHECK(sampler.inspectVoice(0).outputIndex == 1);
    CHECK(sampler.inspectVoice(0).sourcePosition == doctest::Approx(std::exp2(2.0 / 12.0)));
    sampler.noteOn(0, 102, 62, 1.0F);
    CHECK(sampler.inspect().activeVoices == 2);
    CHECK(sampler.inspectVoice(1).token == 102);
    sampler.noteOff(101, 0);
    sampler.noteOff(102, 0);
    CHECK(sampler.inspectVoice(0).stage == SamplerEnvelopeStage::release);
    CHECK(sampler.inspect().releasingVoices == 2);
    for (int frame = 0; frame < 48; ++frame) {
        lanes.fill({});
        sampler.renderSample(lanes);
    }
    CHECK(sampler.inspect().activeVoices == 0);

    // Exact key mappings win; unmapped keys choose the nearest anchor, lower key on ties.
    DrumRack multi({48'000.0, 4});
    multi.setChromatic(true);
    SamplerSlice lowSlice = fullSlice(samples.size());
    SamplerSlice highSlice = lowSlice;
    highSlice.startFrame = 16;
    highSlice.endFrame = 512;
    REQUIRE(multi.setPad({36, 0, 0, 0, false},
                         {samples.data(), samples.size(), 48'000}, lowSlice));
    REQUIRE(multi.setPad({60, 0, 0, 1, false},
                         {samples.data(), samples.size(), 48'000}, highSlice));
    multi.noteOn(0, 201, 48, 1.0F);
    multi.noteOn(0, 202, 60, 1.0F);
    CHECK(multi.inspectVoice(0).sliceIndex == 0);
    CHECK(multi.inspectVoice(1).sliceIndex == 1);
    CHECK(multi.inspectVoice(1).sourcePosition == doctest::Approx(16.0));
    multi.noteOn(0, 203, 200, 1.0F);
    CHECK(multi.inspect().activeVoices == 2);

    DrumRack drums({48'000.0, 2});
    REQUIRE(drums.setPad({60, 0, 0, 0, true},
                         {samples.data(), samples.size(), 48'000}, slice));
    drums.noteOn(0, 301, 60, 1.0F);
    drums.noteOff(301, 0);
    CHECK(drums.inspect().activeVoices == 1);
    CHECK(drums.inspectVoice(0).stage == SamplerEnvelopeStage::sustain);
}
