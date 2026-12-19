#include <divisi/modular.hpp>
#include <divisi/engine.hpp>
#include <divisi/modular_codec.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <cstdlib>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace divisi::modular;

[[nodiscard]] PatchNode& node(PatchGraph& graph, NodeId id) {
    for (std::uint8_t i = 0; i < graph.nodeCount; ++i) {
        if (graph.nodes[i].id == id) return graph.nodes[i];
    }
    std::abort();
}


[[nodiscard]] PatchGraph envelope_patch() {
    PatchGraph graph{};
    REQUIRE(graph.add_node(make_node(10, NodeKind::oscillator)));
    REQUIRE(graph.add_node(make_node(20, NodeKind::envelope)));
    REQUIRE(graph.add_node(make_node(30, NodeKind::vca)));
    REQUIRE(graph.add_node(make_node(40, NodeKind::output)));
    node(graph, 10).oscillator.waveform = Waveform::sine;
    node(graph, 10).oscillator.level = 1.0F;
    node(graph, 20).envelope = {0.0F, 0.0F, 1.0F, 20.0F};
    node(graph, 30).vca.amount = 1.0F;
    node(graph, 40).output.level = 1.0F;
    REQUIRE(graph.connect({10, 0, 30, 0}));
    REQUIRE(graph.connect({20, 0, 30, 1}));
    REQUIRE(graph.connect({30, 0, 40, 0}));
    return graph;
}

[[nodiscard]] float rms(const float* samples, std::size_t count) {
    double sum = 0.0;
    for (std::size_t i = 0; i < count; ++i) sum += static_cast<double>(samples[i]) * samples[i];
    return static_cast<float>(std::sqrt(sum / static_cast<double>(count)));
}
[[nodiscard]] float difference_rms(const float* left, const float* right, std::size_t count) {
    double sum = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double difference = static_cast<double>(left[i]) - right[i];
        sum += difference * difference;
    }
    return static_cast<float>(std::sqrt(sum / static_cast<double>(count)));
}

[[nodiscard]] float amplitude_at(const float* samples, std::size_t count, double sampleRate,
                                double frequency) {
    double real = 0.0;
    double imaginary = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double phase = 2.0 * std::numbers::pi * frequency * static_cast<double>(i) / sampleRate;
        real += static_cast<double>(samples[i]) * std::cos(phase);
        imaginary -= static_cast<double>(samples[i]) * std::sin(phase);
    }
    return static_cast<float>(2.0 * std::hypot(real, imaginary) / static_cast<double>(count));
}

[[nodiscard]] divisi::Project engine_modular_project(bool withPdc,
                                                      bool arrangementPedal = false,
                                                      bool heldBeforeLoop = false) {
    using namespace divisi;
    Project project;
    project.id = "p4.modular.engine.project";
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};

    Track voice;
    voice.id = "p4.modular.engine.voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = "p4.modular.engine.master";
    voice.deviceIds = {"p4.modular.engine.instrument"};
    Track master;
    master.id = "p4.modular.engine.master";
    master.kind = TrackKind::master;
    master.order = 100;
    if (withPdc) master.deviceIds = {"p4.modular.engine.limiter"};
    project.tracks = {voice, master};

    Device modularDevice;
    modularDevice.id = "p4.modular.engine.instrument";
    modularDevice.kind = "modular";
    modularDevice.parameters = {{"level", 1.0}};
    modularDevice.extensions.rawValues["modular_patch"] =
        divisi::modularPatchToJson(envelope_patch()).dump();
    project.devices.push_back(std::move(modularDevice));
    if (withPdc) {
        Device limiter;
        limiter.id = "p4.modular.engine.limiter";
        limiter.kind = "limiter";
        limiter.parameters = {{"lookahead_frames", 16.0}, {"ceiling_db", 0.0}};
        project.devices.push_back(std::move(limiter));
    }

    Pattern pattern;
    pattern.id = "p4.modular.engine.pattern";
    pattern.loopDuration = MusicalTime{2, 1};
    Note note;
    note.id = "p4.modular.engine.note";
    note.start = heldBeforeLoop ? MusicalTime{0, 1} : MusicalTime{1, 2};
    note.length = MusicalTime{1, 4};
    note.pitch = 60;
    note.velocity = 1.0;
    pattern.notes.push_back(note);
    if (arrangementPedal)
        pattern.midiControls.push_back(
            {"p4.modular.engine.pedal", MusicalTime{0, 1},
             MidiControlKind::controlChange, 0, 64, 127});
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "p4.modular.engine.clip";
    clip.trackId = voice.id;
    clip.patternId = pattern.id;
    clip.length = MusicalTime{2, 1};
    project.clips.push_back(clip);
    return project;
}

[[nodiscard]] MidiEvent note_on(std::uint32_t offset = 0, NoteId id = 77, std::uint8_t noteNumber = 60) {
    return {EventType::note_on, offset, id, 0, noteNumber, 1.0F};
}
} // namespace

TEST_CASE("modular patch has stable node, port, parameter, and physical-unit defaults") {
    PatchGraph graph = PatchGraph::default_patch();
    CHECK(node(graph, 1).kind == NodeKind::oscillator);
    CHECK(node(graph, 2).kind == NodeKind::oscillator);
    CHECK(node(graph, 3).kind == NodeKind::envelope);
    CHECK(node(graph, 4).kind == NodeKind::filter);
    CHECK(node(graph, 5).kind == NodeKind::mixer);
    CHECK(node(graph, 7).kind == NodeKind::output);

    PortDescriptor port{};
    REQUIRE(port_descriptor(NodeKind::filter, PortDirection::input, 1, port));
    CHECK(port.name == "cutoff_mod");
    CHECK(port.type == PortType::control);
    CHECK_FALSE(port.required);
    REQUIRE(port_descriptor(NodeKind::vca, PortDirection::input, 1, port));
    CHECK(port.type == PortType::control);
    CHECK(port.required);

    double value = 0.0;
    REQUIRE(get_parameter(node(graph, 4), "filter.cutoff_hz", value));
    CHECK(value == doctest::Approx(8000.0));
    REQUIRE(get_parameter(node(graph, 3), "env.attack_ms", value));
    CHECK(value == doctest::Approx(5.0));
    CHECK(set_parameter(node(graph, 4), "filter.cutoff_hz", 4000.0));
    REQUIRE(get_parameter(node(graph, 4), "filter.cutoff_hz", value));
    CHECK(value == doctest::Approx(4000.0));
    const auto specs = parameter_specs(NodeKind::oscillator);
    REQUIRE(!specs.empty());
    CHECK_FALSE(set_parameter(node(graph, 4), "filter.cutoff_hz", 20001.0));
    CHECK(specs[0].unit == "enum");
}

TEST_CASE("modular graph routing and source mute change only their audible branch") {
    CompileResult compiled = compile(PatchGraph::default_patch());
    REQUIRE(compiled);
    Renderer mixed{};
    REQUIRE(mixed.prepare(compiled.patch));
    const std::array<MidiEvent, 1> on{note_on()};
    std::array<float, 2048> full{};
    REQUIRE(mixed.render(full.data(), full.size(), on));

    PatchGraph mutedSecond = PatchGraph::default_patch();
    node(mutedSecond, 5).mixer.inputB = 0.0F;
    PatchGraph silentSecondOsc = PatchGraph::default_patch();
    node(silentSecondOsc, 2).oscillator.level = 0.0F;
    CompileResult mutedCompiled = compile(mutedSecond);
    CompileResult silentCompiled = compile(silentSecondOsc);
    REQUIRE(mutedCompiled);
    REQUIRE(silentCompiled);
    Renderer muted{}, silent{};
    REQUIRE(muted.prepare(mutedCompiled.patch));
    REQUIRE(silent.prepare(silentCompiled.patch));
    std::array<float, 2048> mutedOutput{};
    std::array<float, 2048> silentOutput{};
    REQUIRE(muted.render(mutedOutput.data(), mutedOutput.size(), on));
    REQUIRE(silent.render(silentOutput.data(), silentOutput.size(), on));
    CHECK(std::equal(mutedOutput.begin(), mutedOutput.end(), silentOutput.begin()));
    CHECK(difference_rms(full.data(), mutedOutput.data(), full.size()) > 0.02F);

    PatchGraph silentOutputGraph = PatchGraph::default_patch();
    node(silentOutputGraph, 7).output.level = 0.0F;
    CompileResult zeroCompiled = compile(silentOutputGraph);
    REQUIRE(zeroCompiled);
    Renderer zero{};
    REQUIRE(zero.prepare(zeroCompiled.patch));
    std::array<float, 2048> zeroOutput{};
    REQUIRE(zero.render(zeroOutput.data(), zeroOutput.size(), on));
    CHECK(rms(zeroOutput.data(), zeroOutput.size()) == doctest::Approx(0.0F));
    PatchGraph fmDisabled = PatchGraph::default_patch();
    node(fmDisabled, 2).oscillator.fmDepthHz = 0.0F;
    const CompileResult fmOffCompiled = compile(fmDisabled);
    REQUIRE(fmOffCompiled);
    Renderer fmOff{};
    REQUIRE(fmOff.prepare(fmOffCompiled.patch));
    std::array<float, 2048> fmOffOutput{};
    REQUIRE(fmOff.render(fmOffOutput.data(), fmOffOutput.size(), on));
    CHECK(difference_rms(full.data(), fmOffOutput.data(), full.size()) > 0.02F);

    PatchGraph lowerCutoff = PatchGraph::default_patch();
    node(lowerCutoff, 4).filter.cutoffHz = 100.0F;
    const CompileResult lowPassCompiled = compile(lowerCutoff);
    REQUIRE(lowPassCompiled);
    Renderer lowPass{};
    REQUIRE(lowPass.prepare(lowPassCompiled.patch));
    std::array<float, 2048> lowPassOutput{};
    REQUIRE(lowPass.render(lowPassOutput.data(), lowPassOutput.size(), on));
    CHECK(difference_rms(full.data(), lowPassOutput.data(), full.size()) > 0.02F);
}

TEST_CASE("modular envelope follows note-off, sustain pedal, and release time") {
    CompileResult compiled = compile(envelope_patch(), {48000.0, 2048, 2, 123});
    REQUIRE(compiled);
    Renderer renderer{};
    REQUIRE(renderer.prepare(compiled.patch));
    std::array<float, 512> held{};
    const std::array<MidiEvent, 3> startEvents{{
        note_on(0, 900),
        {EventType::sustain_pedal, 64, 0, 0, 0, 1.0F},
        {EventType::note_off, 128, 900, 0, 60, 0.0F},
    }};
    REQUIRE(renderer.render(held.data(), held.size(), startEvents));
    CHECK(rms(held.data() + 256, 256) > 0.6F);
    CHECK(renderer.active_voices() == 1);

    std::array<float, 1024> release{};
    const std::array<MidiEvent, 1> pedalUp{{{EventType::sustain_pedal, 0, 0, 0, 0, 0.0F}}};
    REQUIRE(renderer.render(release.data(), release.size(), pedalUp));
    CHECK(rms(release.data(), 128) > rms(release.data() + 896, 128));
    CHECK(rms(release.data() + 896, 128) < 0.03F);
    CHECK(renderer.active_voices() == 0);
}
TEST_CASE("modular all-notes-off clears pedal holds and preserves release tails") {
    const CompileResult compiled = compile(envelope_patch(), {48000.0, 1024, 1, 456});
    REQUIRE(compiled);
    Renderer renderer{};
    REQUIRE(renderer.prepare(compiled.patch));
    std::array<float, 512> held{};
    const std::array<MidiEvent, 3> events{{
        note_on(0, 901),
        {EventType::sustain_pedal, 16, 0, 0, 0, 1.0F},
        {EventType::note_off, 64, 901, 0, 60, 0.0F},
    }};
    REQUIRE(renderer.render(held.data(), held.size(), events));
    REQUIRE(renderer.active_voices() == 1);
    renderer.all_notes_off();
    CHECK(renderer.active_voices() == 1);

    std::array<float, 1024> tail{};
    REQUIRE(renderer.render(tail.data(), tail.size()));
    CHECK(rms(tail.data(), 128) > rms(tail.data() + 896, 128));
    CHECK(renderer.active_voices() == 0);
}
TEST_CASE("modular channel all-notes-off releases only its channel") {
    const CompileResult compiled = compile(envelope_patch(), {48000.0, 1024, 2, 457});
    REQUIRE(compiled);
    Renderer renderer{};
    REQUIRE(renderer.prepare(compiled.patch));
    std::array<float, 512> held{};
    const std::array<MidiEvent, 2> events{{
        {EventType::note_on, 0, 910, 0, 60, 1.0F},
        {EventType::note_on, 0, 911, 1, 67, 1.0F},
    }};
    REQUIRE(renderer.render(held.data(), held.size(), events));
    REQUIRE(renderer.active_voices() == 2);

    renderer.all_notes_off(1);
    std::array<float, 1024> releasedChannel{};
    REQUIRE(renderer.render(releasedChannel.data(), releasedChannel.size()));
    CHECK(renderer.active_voices() == 1);
    CHECK(rms(releasedChannel.data(), 128) > 0.0F);

    renderer.all_notes_off();
    CHECK(renderer.active_voices() == 1);
    std::array<float, 1024> finalTail{};
    REQUIRE(renderer.render(finalTail.data(), finalTail.size()));
    CHECK(renderer.active_voices() == 0);
}

TEST_CASE("modular source-scoped sustain keeps arrangement and performance voices independent") {
    const CompileResult compiled = compile(envelope_patch(), {48000.0, 2048, 2, 458});
    REQUIRE(compiled);
    Renderer renderer{};
    REQUIRE(renderer.prepare(compiled.patch));
    std::array<float, 128> first{};
    const std::array<MidiEvent, 6> held{{
        {EventType::note_on, 0, 912, 0, 60, 1.0F, false},
        {EventType::note_on, 0, 912, 0, 60, 1.0F, true},
        {EventType::sustain_pedal, 0, 0, 0, 0, 1.0F, false},
        {EventType::sustain_pedal, 0, 0, 0, 0, 1.0F, true},
        {EventType::note_off, 64, 912, 0, 60, 0.0F, false},
        {EventType::note_off, 64, 912, 0, 60, 0.0F, true},
    }};
    REQUIRE(renderer.render(first.data(), first.size(), held));
    CHECK(renderer.active_voices() == 2);

    std::array<float, 128> block{};
    const std::array<MidiEvent, 1> arrangementUp{{
        {EventType::sustain_pedal, 0, 0, 0, 0, 0.0F, false},
    }};
    REQUIRE(renderer.render(block.data(), block.size(), arrangementUp));
    std::array<float, 1024> release{};
    REQUIRE(renderer.render(release.data(), release.size()));
    CHECK(renderer.active_voices() == 1);
    const std::array<MidiEvent, 1> performanceUp{{
        {EventType::sustain_pedal, 0, 0, 0, 0, 0.0F, true},
    }};
    REQUIRE(renderer.render(release.data(), release.size(), performanceUp));
    CHECK(renderer.active_voices() == 0);
}

TEST_CASE("modular all-sound-off cuts only the selected MIDI source slot") {
    const CompileResult compiled = compile(envelope_patch(), {48000.0, 128, 2, 460});
    REQUIRE(compiled);
    Renderer renderer{};
    REQUIRE(renderer.prepare(compiled.patch));
    std::array<float, 128> output{};
    const std::array<MidiEvent, 4> notes{{
        {EventType::note_on, 0, 914, 4, 60, 1.0F, true, 3},
        {EventType::note_on, 0, 914, 4, 67, 1.0F, true, 7},
        {EventType::sustain_pedal, 0, 0, 4, 0, 1.0F, true, 3},
        {EventType::sustain_pedal, 0, 0, 4, 0, 1.0F, true, 7},
    }};
    REQUIRE(renderer.render(output.data(), output.size(), notes));
    REQUIRE(renderer.active_voices() == 2);
    const std::array<MidiEvent, 1> stopOne{{
        {EventType::all_sound_off, 0, 0, 4, 0, 0.0F, true, 3},
    }};
    REQUIRE(renderer.render(output.data(), output.size(), stopOne));
    CHECK(renderer.active_voices() == 1);
    const std::array<MidiEvent, 2> retriggerOne{{
        {EventType::note_on, 0, 915, 4, 60, 1.0F, true, 3},
        {EventType::note_off, 64, 915, 4, 60, 0.0F, true, 3},
    }};
    REQUIRE(renderer.render(output.data(), output.size(), retriggerOne));
    std::array<float, 1'024> tail{};
    for (std::size_t offset = 0; offset < tail.size(); offset += output.size())
        REQUIRE(renderer.render(tail.data() + offset, output.size()));
    CHECK(renderer.active_voices() == 1);
    renderer.all_sound_off(4, true);
    CHECK(renderer.active_voices() == 0);
}

TEST_CASE("modular sustain and all-notes-off are scoped to each MIDI source slot") {
    const CompileResult compiled = compile(envelope_patch(), {48000.0, 128, 2, 461});
    REQUIRE(compiled);
    Renderer renderer{};
    REQUIRE(renderer.prepare(compiled.patch));
    std::array<float, 128> held{};
    const std::array<MidiEvent, 6> events{{
        {EventType::note_on, 0, 917, 2, 60, 1.0F, true, 3},
        {EventType::note_on, 0, 917, 2, 67, 1.0F, true, 7},
        {EventType::sustain_pedal, 0, 0, 2, 0, 1.0F, true, 3},
        {EventType::sustain_pedal, 0, 0, 2, 0, 1.0F, true, 7},
        {EventType::note_off, 64, 917, 2, 60, 0.0F, true, 3},
        {EventType::note_off, 64, 917, 2, 67, 0.0F, true, 7},
    }};
    REQUIRE(renderer.render(held.data(), held.size(), events));
    REQUIRE(renderer.active_voices() == 2);

    std::array<float, 1'024> tail{};
    const std::array<MidiEvent, 1> stopOne{{
        {EventType::all_notes_off, 0, 0, 2, 0, 0.0F, true, 3},
    }};
    REQUIRE(renderer.render(tail.data(), held.size(), stopOne));
    for (std::size_t offset = held.size(); offset < tail.size(); offset += held.size())
        REQUIRE(renderer.render(tail.data() + offset, held.size()));
    CHECK(renderer.active_voices() == 1);
    const std::array<MidiEvent, 1> releaseOther{{
        {EventType::sustain_pedal, 0, 0, 2, 0, 0.0F, true, 7},
    }};
    REQUIRE(renderer.render(tail.data(), held.size(), releaseOther));
    for (std::size_t offset = held.size(); offset < tail.size(); offset += held.size())
        REQUIRE(renderer.render(tail.data() + offset, held.size()));
    CHECK(renderer.active_voices() == 0);
}

TEST_CASE("modular pedal snapshots safely preserve the unspecified source slot") {
    const CompileResult compiled = compile(envelope_patch(), {48000.0, 1024, 1, 462});
    REQUIRE(compiled);
    Renderer renderer{};
    REQUIRE(renderer.prepare(compiled.patch));
    std::array<float, 1024> output{};
    const std::array<MidiEvent, 3> held{{
        {EventType::note_on, 0, 918, 0, 60, 1.0F, true},
        {EventType::sustain_pedal, 0, 0, 0, 0, 1.0F, true},
        {EventType::note_off, 64, 918, 0, 60, 0.0F, true},
    }};
    REQUIRE(renderer.render(output.data(), 128, held));
    REQUIRE(renderer.active_voices() == 1);

    const std::array<MidiEvent, 1> snapshotDown{{
        {EventType::sustain_pedal_state, 0, 0, 0, 0, 1.0F, true,
         kAllSourceSlots, 0},
    }};
    REQUIRE(renderer.render(output.data(), 128, snapshotDown));
    CHECK(renderer.active_voices() == 1);
    const std::array<MidiEvent, 1> snapshotUp{{
        {EventType::sustain_pedal_state, 0, 0, 0, 0, 0.0F, true,
         kAllSourceSlots, 0},
    }};
    REQUIRE(renderer.render(output.data(), output.size(), snapshotUp));
    CHECK(renderer.active_voices() == 0);
}

TEST_CASE("modular polyphony normalization changes are smoothed without block dependence") {
    const CompileResult compiled = compile(envelope_patch(), {48000.0, 2048, 2, 459});
    REQUIRE(compiled);
    Renderer single{};
    Renderer paired{};
    REQUIRE(single.prepare(compiled.patch));
    REQUIRE(paired.prepare(compiled.patch));
    Renderer partitioned{};
    REQUIRE(partitioned.prepare(compiled.patch));
    constexpr std::uint32_t frames = 2048;
    std::array<float, frames> soloOutput{};
    std::array<float, frames> pairedOutput{};
    std::array<float, frames> partitionedOutput{};
    const std::array<MidiEvent, 1> soloOn{{note_on(0, 913)}};
    const std::array<MidiEvent, 2> pairedOn{{
        note_on(0, 913),
        {EventType::note_on, 0, 913, 0, 60, 1.0F, true},
    }};
    REQUIRE(single.render(soloOutput.data(), frames, soloOn));
    REQUIRE(paired.render(pairedOutput.data(), frames, pairedOn));
    REQUIRE(partitioned.render(partitionedOutput.data(), 73, pairedOn));
    for (std::uint32_t offset = 73; offset < frames;) {
        const std::uint32_t amount = std::min<std::uint32_t>(frames - offset, 73);
        REQUIRE(partitioned.render(partitionedOutput.data() + offset, amount));
        offset += amount;
    }
    CHECK(std::equal(pairedOutput.begin(), pairedOutput.end(), partitionedOutput.begin()));
    std::size_t loudest = 0;
    for (std::size_t i = 1; i < 8; ++i)
        if (std::abs(soloOutput[i]) > std::abs(soloOutput[loudest])) loudest = i;
    const float initialGain = pairedOutput[loudest] / soloOutput[loudest];
    CHECK(initialGain > 1.98F);
    CHECK(initialGain < 2.0F);

    const float soloTail = rms(soloOutput.data() + 1024, 1024);
    const float pairedTail = rms(pairedOutput.data() + 1024, 1024);
    const float tailGain = pairedTail / soloTail;
    CHECK(tailGain > 1.40F);
    CHECK(tailGain < 1.45F);
}



TEST_CASE("modular rendering is seed-stable and independent of block boundaries") {
    constexpr std::uint32_t totalFrames = 4096;
    const CompileResult compiled = compile(PatchGraph::default_patch(), {48000.0, 257, 2, 0x12345678});
    REQUIRE(compiled);
    Renderer whole{};
    REQUIRE(whole.prepare(compiled.patch));
    std::array<float, totalFrames> reference{};
    const std::array<MidiEvent, 4> events{{
        note_on(0, 101, 67),
        {EventType::sustain_pedal, 733, 0, 0, 0, 1.0F},
        {EventType::note_off, 1200, 101, 0, 67, 0.0F},
        {EventType::sustain_pedal, 2200, 0, 0, 0, 0.0F},
    }};

    std::size_t eventIndex = 0;
    for (std::uint32_t start = 0; start < totalFrames;) {
        const std::uint32_t count = std::min<std::uint32_t>(totalFrames - start, 257);
        std::array<MidiEvent, 4> blockEvents{};
        std::size_t blockEventCount = 0;
        while (eventIndex < events.size() && events[eventIndex].sampleOffset < start + count) {
            MidiEvent event = events[eventIndex++];
            event.sampleOffset -= start;
            blockEvents[blockEventCount++] = event;
        }
        REQUIRE(whole.render(reference.data() + start, count,
                             std::span<const MidiEvent>(blockEvents.data(), blockEventCount)));
        start += count;
    }

    // Replay at a different partition while keeping event timestamps in absolute sample time.
    Renderer alternate{};
    REQUIRE(alternate.prepare(compiled.patch));
    std::array<float, totalFrames> other{};
    eventIndex = 0;
    for (std::uint32_t start = 0; start < totalFrames;) {
        const std::uint32_t count = std::min<std::uint32_t>(totalFrames - start, 113);
        std::array<MidiEvent, 4> blockEvents{};
        std::size_t blockEventCount = 0;
        while (eventIndex < events.size() && events[eventIndex].sampleOffset < start + count) {
            MidiEvent event = events[eventIndex++];
            event.sampleOffset -= start;
            blockEvents[blockEventCount++] = event;
        }
        REQUIRE(alternate.render(other.data() + start, count,
                                 std::span<const MidiEvent>(blockEvents.data(), blockEventCount)));
        start += count;
    }
    CHECK(std::equal(reference.begin(), reference.end(), other.begin()));

    const CompileResult otherSeed = compile(PatchGraph::default_patch(), {48000.0, totalFrames, 2, 0x12345679});
    REQUIRE(otherSeed);
    Renderer different{};
    REQUIRE(different.prepare(otherSeed.patch));
    std::array<float, totalFrames> changedSeed{};
    REQUIRE(different.render(changedSeed.data(), changedSeed.size(), events));
    CHECK_FALSE(std::equal(reference.begin(), reference.end(), changedSeed.begin()));
}

TEST_CASE("modular PolyBLEP oscillator suppresses folded high-harmonic energy and remains finite") {
    PatchGraph graph{};
    REQUIRE(graph.add_node(make_node(1, NodeKind::oscillator)));
    REQUIRE(graph.add_node(make_node(2, NodeKind::output)));
    node(graph, 1).oscillator.waveform = Waveform::bandlimited_saw;
    node(graph, 1).oscillator.level = 1.0F;
    node(graph, 2).output.level = 1.0F;
    REQUIRE(graph.connect({1, 0, 2, 0}));
    const CompileResult compiled = compile(graph, {48000.0, 8192, 1, 0xBADC0FFEEULL});
    REQUIRE(compiled);
    Renderer renderer{};
    REQUIRE(renderer.prepare(compiled.patch));
    constexpr std::size_t frameCount = 8192;
    std::array<float, frameCount> output{};
    const std::array<MidiEvent, 1> on{note_on(0, 1, 100)};
    REQUIRE(renderer.render(output.data(), output.size(), on));
    const double fundamental = 440.0 * std::exp2((100.0 - 69.0) / 12.0);
    const double folded = std::abs(std::remainder(fundamental * 17.0, 48000.0));
    CHECK(amplitude_at(output.data(), output.size(), 48000.0, folded) < 0.03F);
    CHECK(std::all_of(output.begin(), output.end(), [](float value) {
        return std::isfinite(value) && std::abs(value) <= 1.01F;
    }));
    CHECK_FALSE(renderer.consume_non_finite_fault());
}

TEST_CASE("modular compiler rejects unsafe sizes, bad ports and types, disconnected paths, and feedback") {
    PatchGraph graph = PatchGraph::default_patch();
    CHECK(compile(graph));

    PatchGraph duplicateId = graph;
    duplicateId.nodes[1].id = duplicateId.nodes[0].id;
    const CompileResult duplicate = compile(duplicateId);
    CHECK_FALSE(duplicate);
    CHECK(duplicate.diagnostic.code == DiagnosticCode::duplicate_node_id);
    CHECK(duplicate.diagnostic.nodeId == duplicateId.nodes[0].id);
    PatchGraph multipleOutputs = graph;
    REQUIRE(multipleOutputs.add_node(make_node(8, NodeKind::output)));
    const CompileResult multiple = compile(multipleOutputs);
    CHECK(multiple.diagnostic.code == DiagnosticCode::multiple_outputs);
    CHECK(multiple.diagnostic.nodeId == 8);

    PatchGraph badType{};
    REQUIRE(badType.add_node(make_node(11, NodeKind::envelope)));
    REQUIRE(badType.add_node(make_node(12, NodeKind::output)));
    REQUIRE(badType.connect({11, 0, 12, 0}));
    const CompileResult mismatch = compile(badType);
    CHECK_FALSE(mismatch);
    CHECK(mismatch.diagnostic.code == DiagnosticCode::port_type_mismatch);
    CHECK(mismatch.diagnostic.nodeId == 12);

    PatchGraph badPort = graph;
    REQUIRE(badPort.connect({1, 1, 7, 0}));
    CHECK(compile(badPort).diagnostic.code == DiagnosticCode::invalid_port);

    PatchGraph duplicateInput = graph;
    REQUIRE(duplicateInput.connect({1, 0, 5, 0}));
    CHECK(compile(duplicateInput).diagnostic.code == DiagnosticCode::duplicate_input);

    PatchGraph missingInput = graph;
    --missingInput.connectionCount;
    const CompileResult missing = compile(missingInput);
    CHECK(missing.diagnostic.code == DiagnosticCode::missing_required_input);
    CHECK(missing.diagnostic.nodeId == 7);

    PatchGraph disconnected = graph;
    REQUIRE(disconnected.add_node(make_node(99, NodeKind::oscillator)));
    const CompileResult detached = compile(disconnected);
    CHECK(detached.diagnostic.code == DiagnosticCode::disconnected_node);
    CHECK(detached.diagnostic.nodeId == 99);

    PatchGraph feedback = graph;
    REQUIRE(feedback.connect({2, 0, 1, 0}));
    const CompileResult cyclic = compile(feedback);
    CHECK(cyclic.diagnostic.code == DiagnosticCode::cycle);
    CHECK((cyclic.diagnostic.nodeId == 1 || cyclic.diagnostic.nodeId == 2));

    PatchGraph invalidValue = graph;
    node(invalidValue, 4).filter.cutoffHz = std::numeric_limits<float>::infinity();
    CHECK(compile(invalidValue).diagnostic.code == DiagnosticCode::invalid_parameter);

    PatchGraph oversized = graph;
    oversized.nodeCount = static_cast<std::uint8_t>(kMaxNodes + 1);
    CHECK(compile(oversized).diagnostic.code == DiagnosticCode::unsafe_graph_size);
    CHECK(compile(graph, {48000.0, kMaxBlockFrames + 1, 1, 1}).diagnostic.code ==
          DiagnosticCode::invalid_options);
}

TEST_CASE("modular renderer rejects malformed event offsets and bounds") {
    const CompileResult compiled = compile(envelope_patch(), {48000.0, 128, 1, 1});
    REQUIRE(compiled);
    Renderer renderer{};
    REQUIRE(renderer.prepare(compiled.patch));
    std::array<float, 128> output{};
    output.fill(7.0F);
    const std::array<MidiEvent, 1> unorderedOrOutOfRange{note_on(128)};
    CHECK_FALSE(renderer.render(output.data(), output.size(), unorderedOrOutOfRange));
    CHECK(std::all_of(output.begin(), output.end(), [](float sample) { return sample == 0.0F; }));
    CHECK_FALSE(renderer.render(output.data(), kMaxBlockFrames + 1));
}

TEST_CASE("engine restores modular arrangement sustain over carry and restart loops with and without PDC") {
    using namespace divisi;
    constexpr std::uint64_t loopStart = 12'000;
    constexpr std::uint64_t loopEnd = 24'000;
    constexpr std::size_t outputFrames = 36'000;
    const std::array<LoopMode, 2> modes{
        LoopMode::carryEffectTails, LoopMode::restartFromPreRoll};
    for (const bool withPdc : {false, true}) {
        for (const LoopMode mode : modes) {
            EngineConfig config;
            config.maxFrames = 256;
            auto engine = Engine::compile(engine_modular_project(withPdc, true), config);
            REQUIRE(engine);
            REQUIRE(engine->set_loop({loopStart, loopEnd, mode}));
            std::vector<float> left(outputFrames);
            std::vector<float> right(outputFrames);
            for (std::size_t offset = 0; offset < outputFrames; offset += config.maxFrames) {
                const auto count = static_cast<std::uint32_t>(
                    std::min<std::size_t>(config.maxFrames, outputFrames - offset));
                REQUIRE(engine->render(left.data() + offset, right.data() + offset, count));
            }
            CHECK(rms(left.data() + 22'000, 1'000) > 0.05F);
            CHECK(rms(left.data() + 34'000, 1'000) > 0.05F);
        }
    }
}

TEST_CASE("modular restart repeats already sustained note PCM directly and through PDC") {
    using namespace divisi;
    constexpr std::uint64_t loopStart = 12'000;
    constexpr std::uint64_t loopEnd = 24'000;
    constexpr std::size_t outputFrames = 36'000;
    constexpr std::size_t edge = 64;
    constexpr std::size_t compareFrames = 12'000 - 2 * edge;
    for (const bool withPdc : {false, true}) {
        EngineConfig config;
        config.maxFrames = 256;
        auto engine = Engine::compile(engine_modular_project(withPdc, true, true), config);
        REQUIRE(engine);
        REQUIRE(engine->set_loop({loopStart, loopEnd, LoopMode::restartFromPreRoll}));
        std::vector<float> left(outputFrames);
        std::vector<float> right(outputFrames);
        for (std::size_t offset = 0; offset < outputFrames; offset += config.maxFrames) {
            const auto count = static_cast<std::uint32_t>(
                std::min<std::size_t>(config.maxFrames, outputFrames - offset));
            REQUIRE(engine->render(left.data() + offset, right.data() + offset, count));
        }
        const float* firstPass = left.data() + loopStart + edge;
        const float* secondPass = left.data() + loopEnd + edge;
        CHECK(rms(secondPass, compareFrames) > 0.05F);
        CHECK(difference_rms(firstPass, secondPass, compareFrames) < 1.0e-7F);
    }
}

TEST_CASE("live transfer restores compatible modular performance pedal and accepts pedal-up") {
    using namespace divisi;
    EngineConfig config;
    config.maxFrames = 1024;
    const Project project = engine_modular_project(false);
    auto source = Engine::compile(project, config);
    auto candidate = Engine::compile(project, config);
    REQUIRE(source);
    REQUIRE(candidate);
    const TrackHandle sourceTrack = source->find_track("p4.modular.engine.voice");
    const TrackHandle candidateTrack = candidate->find_track("p4.modular.engine.voice");
    REQUIRE(sourceTrack);
    REQUIRE(candidateTrack);
    PerformanceEvent pedalDownThree{
        0, sourceTrack, 0, 1, PerformanceEventKind::sustain, 3, 0, 0.0F, 1.0F};
    pedalDownThree.sourceSlot = 3;
    PerformanceEvent pedalDownSeven{
        0, sourceTrack, 0, 2, PerformanceEventKind::sustain, 3, 0, 0.0F, 1.0F};
    pedalDownSeven.sourceSlot = 7;
    const std::array<PerformanceEvent, 2> pedalDown{pedalDownThree, pedalDownSeven};
    std::array<float, 1> oneLeft{}, oneRight{};
    REQUIRE(source->render(oneLeft.data(), oneRight.data(), 1,
                           pedalDown));
    REQUIRE(candidate->seek(1));
    REQUIRE(candidate->prepare_live_performance_state_transfer_from(
        source->performance_state_metadata()));
    REQUIRE(candidate->can_apply_live_performance_state_transfer_from(*source));
    REQUIRE(candidate->apply_live_performance_state_transfer_from(*source));

    const std::array<PerformanceEvent, 4> sourceNoteEvents{{
        {0, sourceTrack, 915, 2, PerformanceEventKind::noteOn, 3, 60,
         1.0F, 0.0F, 0, 0, false, 3},
        {0, sourceTrack, 916, 3, PerformanceEventKind::noteOn, 3, 67,
         1.0F, 0.0F, 0, 0, false, 7},
        {16, sourceTrack, 915, 4, PerformanceEventKind::noteOff, 3, 60,
         0.0F, 0.0F, 0, 0, false, 3},
        {16, sourceTrack, 916, 5, PerformanceEventKind::noteOff, 3, 67,
         0.0F, 0.0F, 0, 0, false, 7},
    }};
    const std::array<PerformanceEvent, 4> candidateNoteEvents{{
        {0, candidateTrack, 915, 2, PerformanceEventKind::noteOn, 3, 60,
         1.0F, 0.0F, 0, 0, false, 3},
        {0, candidateTrack, 916, 3, PerformanceEventKind::noteOn, 3, 67,
         1.0F, 0.0F, 0, 0, false, 7},
        {16, candidateTrack, 915, 4, PerformanceEventKind::noteOff, 3, 60,
         0.0F, 0.0F, 0, 0, false, 3},
        {16, candidateTrack, 916, 5, PerformanceEventKind::noteOff, 3, 67,
         0.0F, 0.0F, 0, 0, false, 7},
    }};
    std::array<float, 64> sourceLeft{}, sourceRight{}, candidateLeft{}, candidateRight{};
    REQUIRE(source->render(sourceLeft.data(), sourceRight.data(), sourceLeft.size(),
                           sourceNoteEvents));
    REQUIRE(candidate->render(candidateLeft.data(), candidateRight.data(), candidateLeft.size(),
                              candidateNoteEvents));
    CHECK(rms(sourceLeft.data() + 32, 32) > 0.05F);
    CHECK(rms(candidateLeft.data() + 32, 32) > 0.05F);
    CHECK(difference_rms(sourceLeft.data(), candidateLeft.data(), sourceLeft.size()) < 1.0e-7F);

    PerformanceEvent sourcePedalUpThree{
        0, sourceTrack, 0, 6, PerformanceEventKind::sustain, 3, 0, 0.0F, 0.0F};
    sourcePedalUpThree.sourceSlot = 3;
    PerformanceEvent candidatePedalUpThree{
        0, candidateTrack, 0, 6, PerformanceEventKind::sustain, 3, 0, 0.0F, 0.0F};
    candidatePedalUpThree.sourceSlot = 3;
    std::array<float, 1'024> sourceSlotThreeTail{}, sourceSlotThreeRight{};
    std::array<float, 1'024> candidateSlotThreeTail{}, candidateSlotThreeRight{};
    REQUIRE(source->render(sourceSlotThreeTail.data(), sourceSlotThreeRight.data(),
                           sourceSlotThreeTail.size(),
                           std::span<const PerformanceEvent>(&sourcePedalUpThree, 1)));
    REQUIRE(candidate->render(candidateSlotThreeTail.data(), candidateSlotThreeRight.data(),
                              candidateSlotThreeTail.size(),
                              std::span<const PerformanceEvent>(&candidatePedalUpThree, 1)));
    CHECK(difference_rms(sourceSlotThreeTail.data(), candidateSlotThreeTail.data(),
                         sourceSlotThreeTail.size()) < 1.0e-7F);
    CHECK(rms(sourceSlotThreeTail.data() + 896, 128) > 0.05F);

    PerformanceEvent sourcePedalUpSeven{
        0, sourceTrack, 0, 7, PerformanceEventKind::sustain, 3, 0, 0.0F, 0.0F};
    sourcePedalUpSeven.sourceSlot = 7;
    PerformanceEvent candidatePedalUpSeven{
        0, candidateTrack, 0, 7, PerformanceEventKind::sustain, 3, 0, 0.0F, 0.0F};
    candidatePedalUpSeven.sourceSlot = 7;
    std::array<float, 1'024> sourceTail{}, sourceTailRight{}, candidateTail{}, candidateTailRight{};
    REQUIRE(source->render(sourceTail.data(), sourceTailRight.data(), sourceTail.size(),
                           std::span<const PerformanceEvent>(&sourcePedalUpSeven, 1)));
    REQUIRE(candidate->render(candidateTail.data(), candidateTailRight.data(), candidateTail.size(),
                              std::span<const PerformanceEvent>(&candidatePedalUpSeven, 1)));
    CHECK(difference_rms(sourceTail.data(), candidateTail.data(), sourceTail.size()) < 1.0e-7F);
    CHECK(rms(sourceTail.data(), 128) > rms(sourceTail.data() + 896, 128));
    CHECK(rms(candidateTail.data() + 896, 128) < 0.03F);
}

TEST_CASE("live transfer still rejects incompatible or active modular state") {
    using namespace divisi;
    EngineConfig config;
    config.maxFrames = 128;
    const Project project = engine_modular_project(false);
    auto source = Engine::compile(project, config);
    REQUIRE(source);
    const TrackHandle sourceTrack = source->find_track("p4.modular.engine.voice");
    REQUIRE(sourceTrack);
    const PerformanceEvent pedalDown{
        0, sourceTrack, 0, 1, PerformanceEventKind::sustain, 3, 0, 0.0F, 1.0F};
    std::array<float, 1> left{}, right{};
    REQUIRE(source->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&pedalDown, 1)));

    Project changedPatch = project;
    PatchGraph graph = envelope_patch();
    node(graph, 10).oscillator.level = 0.5F;
    for (Device& device : changedPatch.devices) {
        if (device.id == "p4.modular.engine.instrument")
            device.extensions.rawValues["modular_patch"] =
                divisi::modularPatchToJson(graph).dump();
    }
    auto incompatible = Engine::compile(changedPatch, config);
    REQUIRE(incompatible);
    REQUIRE(incompatible->prepare_live_performance_state_transfer_from(
        source->performance_state_metadata()));
    CHECK_FALSE(incompatible->can_apply_live_performance_state_transfer_from(*source));

    auto activeSource = Engine::compile(project, config);
    auto activeTarget = Engine::compile(project, config);
    REQUIRE(activeSource);
    REQUIRE(activeTarget);
    const TrackHandle activeSourceTrack = activeSource->find_track("p4.modular.engine.voice");
    REQUIRE(activeSourceTrack);
    const std::array<PerformanceEvent, 2> activeEvents{{
        {0, activeSourceTrack, 0, 1, PerformanceEventKind::sustain, 3, 0, 0.0F, 1.0F},
        {0, activeSourceTrack, 916, 2, PerformanceEventKind::noteOn, 3, 60, 1.0F, 0.0F},
    }};
    REQUIRE(activeSource->render(left.data(), right.data(), 1, activeEvents));
    REQUIRE(activeTarget->prepare_live_performance_state_transfer_from(
        activeSource->performance_state_metadata()));
    CHECK_FALSE(activeTarget->can_apply_live_performance_state_transfer_from(*activeSource));
}
