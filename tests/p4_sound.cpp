#include <divisi/delivery.hpp>
#include <divisi/effects.hpp>
#include <divisi/engine.hpp>
#include <divisi/mastering.hpp>
#include <divisi/media.hpp>
#include <divisi/model.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <limits>
#include <string>
#include <vector>
namespace {
using namespace divisi;

[[nodiscard]] std::string modularPatchJson(double waveform = 1.0) {
    using Json = nlohmann::json;
    const Json patch{
        {"version", 1},
        {"nodes", Json::array({
            {{"id", 1}, {"kind", "oscillator"}, {"parameters", {
                {"osc.waveform", waveform}, {"osc.level", 0.55}, {"osc.octave", 0.0},
                {"osc.detune_cents", 0.0}, {"osc.fm_depth_hz", 0.0}}}},
            {{"id", 2}, {"kind", "oscillator"}, {"parameters", {
                {"osc.waveform", 1.0}, {"osc.level", 0.35}, {"osc.octave", 0.0},
                {"osc.detune_cents", 0.0}, {"osc.fm_depth_hz", 120.0}}}},
            {{"id", 3}, {"kind", "envelope"}, {"parameters", {
                {"env.attack_ms", 0.0}, {"env.decay_ms", 0.0}, {"env.sustain", 0.8},
                {"env.release_ms", 25.0}}}},
            {{"id", 4}, {"kind", "filter"}, {"parameters", {
                {"filter.cutoff_hz", 8000.0}, {"filter.q", 0.70710678},
                {"filter.envelope_octaves", 2.0}}}},
            {{"id", 5}, {"kind", "mixer"}, {"parameters", {
                {"mix.input_a", 0.7}, {"mix.input_b", 0.7}}}},
            {{"id", 6}, {"kind", "vca"}, {"parameters", {{"vca.amount", 1.0}}}},
            {{"id", 7}, {"kind", "output"}, {"parameters", {{"out.level", 0.7}}}},
        })},
        {"connections", Json::array({
            {{"source", 1}, {"source_port", 0}, {"destination", 2}, {"destination_port", 0}},
            {{"source", 1}, {"source_port", 0}, {"destination", 5}, {"destination_port", 0}},
            {{"source", 2}, {"source_port", 0}, {"destination", 5}, {"destination_port", 1}},
            {{"source", 5}, {"source_port", 0}, {"destination", 4}, {"destination_port", 0}},
            {{"source", 3}, {"source_port", 0}, {"destination", 4}, {"destination_port", 1}},
            {{"source", 4}, {"source_port", 0}, {"destination", 6}, {"destination_port", 0}},
            {{"source", 3}, {"source_port", 0}, {"destination", 6}, {"destination_port", 1}},
            {{"source", 6}, {"source_port", 0}, {"destination", 7}, {"destination_port", 0}},
        })},
    };
    return patch.dump();
}

[[nodiscard]] Project soundProject(bool arrangementNote, double waveform = 1.0,
                                   bool mastering = false, bool lookahead = false,
                                   bool shapedMastering = false, bool noteAtZero = false) {
    Project project;
    project.id = "p4.sound.project";
    project.name = "M3 sound integration";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};

    Track master;
    master.id = "master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track voice;
    voice.id = "voice";
    voice.name = "Modular voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"voice.modular"};

    Device modular;
    modular.id = "voice.modular";
    modular.kind = "modular";
    modular.seed = 0xA55A1234ULL;
    modular.parameters = {{"level", 1.0}};
    modular.extensions.rawValues["modular_patch"] = modularPatchJson(waveform);
    project.devices.push_back(std::move(modular));

    if (mastering) {
        master.deviceIds.push_back("master.mastering");
        Device effect;
        effect.id = "master.mastering";
        effect.kind = "mastering";
        if (shapedMastering) {
            effect.parameters = {{"band1_enabled", 1.0}, {"band1_center_hz", 261.6256},
                                 {"band1_gain_db", 6.0}};
        }
        project.devices.push_back(std::move(effect));
    }
    if (lookahead) {
        master.deviceIds.push_back("master.limiter");
        Device limiter;
        limiter.id = "master.limiter";
        limiter.kind = "limiter";
        limiter.parameters = {{"lookahead_frames", 16.0}};
        project.devices.push_back(std::move(limiter));
    }
    project.tracks = {master, voice};

    if (arrangementNote) {
        Pattern pattern;
        pattern.id = "voice.pattern";
        pattern.name = "scheduled note";
        pattern.loopDuration = MusicalTime{4, 1};
        Note note;
        note.id = "voice.note";
        note.start = noteAtZero ? MusicalTime{0, 1} : MusicalTime{1, 8};
        note.length = MusicalTime{1, 4};
        note.pitch = 60;
        note.velocity = 0.9;
        pattern.notes.push_back(note);
        project.patterns.push_back(std::move(pattern));
        Clip clip;
        clip.id = "voice.clip";
        clip.trackId = "voice";
        clip.start = MusicalTime{0, 1};
        clip.length = MusicalTime{4, 1};
        clip.patternId = "voice.pattern";
        project.clips.push_back(std::move(clip));
    }
    return project;
}

[[nodiscard]] bool renderAudio(Engine& engine, std::uint64_t frames,
                               std::vector<Stereo>& output, std::uint32_t blockFrames = 128) {
    output.assign(static_cast<std::size_t>(frames), Stereo{});
    std::vector<float> left(blockFrames), right(blockFrames);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto amount = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(blockFrames, frames - written));
        if (!engine.render(left.data(), right.data(), amount)) return false;
        for (std::uint32_t i = 0; i < amount; ++i)
            output[static_cast<std::size_t>(written + i)] = {left[i], right[i]};
        written += amount;
    }
    return true;
}

[[nodiscard]] double peak(const std::vector<Stereo>& samples, std::size_t begin,
                          std::size_t end) {
    double result = 0.0;
    end = std::min(end, samples.size());
    for (std::size_t i = begin; i < end; ++i)
        result = std::max(result, std::max(std::abs(static_cast<double>(samples[i].l)),
                                           std::abs(static_cast<double>(samples[i].r))));
    return result;
}

[[nodiscard]] double differenceRms(const std::vector<Stereo>& a,
                                   const std::vector<Stereo>& b,
                                   std::size_t begin = 0) {
    if (a.size() != b.size() || begin >= a.size()) return 0.0;
    long double sum = 0.0L;
    for (std::size_t i = begin; i < a.size(); ++i) {
        const long double left = static_cast<long double>(a[i].l) - b[i].l;
        const long double right = static_cast<long double>(a[i].r) - b[i].r;
        sum += left * left + right * right;
    }
    return std::sqrt(static_cast<double>(sum /
        (2.0L * static_cast<long double>(a.size() - begin))));
}

[[nodiscard]] std::unique_ptr<Engine> compileSound(
    const Project& project, std::string* error = nullptr, EngineConfig config = {},
    const EngineCompileOptions& options = {}) {
    return Engine::compile(project, config, options, error);
}

} // namespace

TEST_CASE("Engine schedules modular notes sample-exactly, releases voices, and exposes timbre [p4][sound]") {
    Project sawProject = soundProject(true, 1.0);
    std::string error;

    Project defaultPatch = soundProject(false);
    defaultPatch.devices.front().extensions.rawValues.erase("modular_patch");
    auto defaultEngine = compileSound(defaultPatch, &error);
    REQUIRE_MESSAGE(defaultEngine != nullptr, error);
    CHECK(defaultEngine->find_device("voice.modular"));
    Project malformedPatch = soundProject(false);
    malformedPatch.devices.front().extensions.rawValues["modular_patch"] = "not-json";
    auto invalid = compileSound(malformedPatch, &error);
    CHECK(invalid == nullptr);
    CHECK(error.find("devices[0].$extensions.modular_patch:") != std::string::npos);
    auto saw = compileSound(sawProject, &error);
    REQUIRE_MESSAGE(saw != nullptr, error);
    const auto schedule = saw->schedule();
    REQUIRE(schedule.notes.size() == 1);
    const std::uint64_t onset = schedule.notes.front().startFrame;
    const std::uint64_t noteOff = schedule.notes.front().endFrame;
    CHECK(onset == 3'000);
    REQUIRE(saw->find_device("voice.modular"));
    CHECK(saw->device_id(saw->find_device("voice.modular")) == "voice.modular");

    std::vector<Stereo> sawAudio;
    REQUIRE(renderAudio(*saw, noteOff + 2'000, sawAudio));
    CHECK(std::all_of(sawAudio.begin(), sawAudio.begin() + static_cast<std::ptrdiff_t>(onset),
                      [](Stereo sample) { return sample.l == 0.0F && sample.r == 0.0F; }));
    CHECK(peak(sawAudio, static_cast<std::size_t>(onset), static_cast<std::size_t>(onset + 16)) > 1.0e-6);
    CHECK(peak(sawAudio, static_cast<std::size_t>(noteOff), static_cast<std::size_t>(noteOff + 16)) > 1.0e-7);
    CHECK(sawAudio[static_cast<std::size_t>(noteOff + 1'500)].l == 0.0F);

    Project sineProject = soundProject(true, 0.0, false, false, false, true);
    Project secondSawProject = soundProject(true, 1.0, false, false, false, true);
    auto sine = compileSound(sineProject, &error);
    REQUIRE_MESSAGE(sine != nullptr, error);
    auto secondSaw = compileSound(secondSawProject, &error);
    REQUIRE_MESSAGE(secondSaw != nullptr, error);
    std::vector<Stereo> sineAudio, secondSawAudio;
    REQUIRE(renderAudio(*sine, 512, sineAudio));
    REQUIRE(renderAudio(*secondSaw, 512, secondSawAudio));
    CHECK(differenceRms(sineAudio, secondSawAudio) > 1.0e-3);
}

TEST_CASE("Live MIDI reaches modular voices in zero and delayed PDC paths with exact onset and release [p4][sound]") {
    for (const bool delayed : {false, true}) {
        Project project = soundProject(true, 1.0, true, delayed, false);
        std::string error;
        EngineConfig liveConfig;
        liveConfig.performanceEventCapacity = 512;
        auto engine = compileSound(project, &error, liveConfig);
        REQUIRE_MESSAGE(engine != nullptr, error);
        const auto track = engine->find_track("voice");
        REQUIRE(track);
        CHECK(engine->latency_frames() == (delayed ? 16U : 0U));
        const auto parameter = engine->find_parameter("voice.modular", "level");
        REQUIRE(parameter);

        PerformanceEvent noteOn;
        noteOn.frameOffset = 13;
        noteOn.track = track;
        noteOn.token = 73;
        noteOn.sequence = 1;
        noteOn.kind = PerformanceEventKind::noteOn;
        noteOn.channel = 3;
        noteOn.pitch = 60;
        noteOn.velocity = 0.9F;
        std::array<PerformanceEvent, 1> onEvents{noteOn};
        std::array<float, 64> left{}, right{};
        REQUIRE(engine->render(left.data(), right.data(), 64, onEvents));
        const std::size_t onset = 13U + engine->latency_frames();
        for (std::size_t i = 0; i < onset; ++i) CHECK(left[i] == 0.0F);
        std::vector<Stereo> firstBlock(64);
        for (std::size_t i = 0; i < firstBlock.size(); ++i)
            firstBlock[i] = {left[i], right[i]};
        CHECK(peak(firstBlock, onset, 64) > 1.0e-6);
        CHECK(engine->has_live_performance_for_track(track));

        CHECK(engine->enqueue_parameter(parameter, engine->monotonic_frame_position(), 0.25));
        PerformanceEvent noteOff;
        noteOff.frameOffset = 5;
        noteOff.track = track;
        noteOff.token = noteOn.token;
        noteOff.sequence = 2;
        noteOff.kind = PerformanceEventKind::noteOff;
        noteOff.channel = noteOn.channel;
        noteOff.pitch = noteOn.pitch;
        std::array<PerformanceEvent, 1> offEvents{noteOff};
        REQUIRE(engine->render(left.data(), right.data(), 64, offEvents));
        CHECK(engine->parameter_target(parameter) == doctest::Approx(0.25));
        CHECK(engine->has_live_performance_for_track(track)); // release tail remains active

        std::vector<Stereo> tail;
        REQUIRE(renderAudio(*engine, 2'048, tail));
        CHECK_FALSE(engine->has_live_performance_for_track(track));
    }
}

TEST_CASE("Live 512-event same-offset block with note releases fits modular phrase buffering [p4][sound]") {
    EngineConfig liveConfig;
    liveConfig.performanceEventCapacity = 512;
    Project project = soundProject(true, 1.0, false, false, false, true);
    std::string error;
    auto engine = compileSound(project, &error, liveConfig);
    REQUIRE_MESSAGE(engine != nullptr, error);
    const auto track = engine->find_track("voice");
    REQUIRE(track);

    std::array<PerformanceEvent, 256> initial{};
    for (std::size_t index = 0; index < initial.size(); ++index) {
        auto& event = initial[index];
        event.track = track;
        event.token = index + 1;
        event.sequence = index;
        event.kind = PerformanceEventKind::noteOn;
        event.channel = static_cast<std::uint8_t>(index % 16);
        event.pitch = static_cast<std::uint8_t>(48 + index % 36);
        event.velocity = 0.7F;
    }
    std::array<float, 64> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 64, initial));

    std::array<PerformanceEvent, 512> releasesAndStarts{};
    for (std::size_t index = 0; index < 256; ++index) {
        auto& release = releasesAndStarts[index];
        release.track = track;
        release.token = index + 1;
        release.sequence = index;
        release.kind = PerformanceEventKind::noteOff;
        release.channel = static_cast<std::uint8_t>(index % 16);
        release.pitch = static_cast<std::uint8_t>(48 + index % 36);

        auto& start = releasesAndStarts[index + 256];
        start.track = track;
        start.token = index + 257;
        start.sequence = index + 256;
        start.kind = PerformanceEventKind::noteOn;
        start.channel = static_cast<std::uint8_t>(index % 16);
        start.pitch = static_cast<std::uint8_t>(48 + index % 36);
        start.velocity = 0.8F;
    }
    REQUIRE(engine->render(left.data(), right.data(), 64, releasesAndStarts));
    CHECK(engine->dropped_performance_starts() == 0);
    CHECK(engine->has_live_performance_for_track(track));
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return std::isfinite(sample); }));
}

TEST_CASE("Mastering is transparent by default, responds to gestures, and adds no latency before PDC [p4][sound]") {
    std::string error;
    Project dryProject = soundProject(true, 1.0, false, false, false, true);
    Project identityProject = soundProject(true, 1.0, true, false, false, true);
    Project shapedProject = soundProject(true, 1.0, true, false, true, true);
    auto dry = compileSound(dryProject, &error);
    REQUIRE_MESSAGE(dry != nullptr, error);
    auto identity = compileSound(identityProject, &error);
    REQUIRE_MESSAGE(identity != nullptr, error);
    auto shaped = compileSound(shapedProject, &error);
    REQUIRE_MESSAGE(shaped != nullptr, error);
    CHECK(identity->latency_frames() == 0);
    REQUIRE(identity->find_device("master.mastering"));
    CHECK(identity->device_id(identity->find_device("master.mastering")) == "master.mastering");

    std::vector<Stereo> dryAudio, identityAudio, shapedAudio;
    REQUIRE(renderAudio(*dry, 512, dryAudio));
    REQUIRE(renderAudio(*identity, 512, identityAudio));
    REQUIRE(renderAudio(*shaped, 512, shapedAudio));
    CHECK(differenceRms(dryAudio, identityAudio) == 0.0);
    CHECK(differenceRms(dryAudio, shapedAudio) > 1.0e-4);

    Project dynamicsProject = soundProject(true, 1.0, true, false, false, true);
    const auto dynamics = std::find_if(dynamicsProject.devices.begin(), dynamicsProject.devices.end(),
        [](const Device& device) { return device.kind == "mastering"; });
    REQUIRE(dynamics != dynamicsProject.devices.end());
    dynamics->parameters = {{"threshold_dbfs", -24.0}, {"ratio", 4.0},
                            {"attack_ms", 0.1}, {"release_ms", 5.0},
                            {"maximum_reduction_db", 6.0}};
    const std::array<std::string_view, 1> sources{{"master.mastering/gain_reduction_db"}};
    EngineCompileOptions probeOptions;
    probeOptions.probeSources = sources;
    auto dynamicsEngine = compileSound(dynamicsProject, &error, {}, probeOptions);
    REQUIRE_MESSAGE(dynamicsEngine != nullptr, error);
    const auto reduction = dynamicsEngine->find_probe(sources.front());
    REQUIRE(reduction);
    REQUIRE(dynamicsEngine->subscribe_probe(reduction));
    std::vector<Stereo> dynamicsAudio;
    REQUIRE(renderAudio(*dynamicsEngine, 512, dynamicsAudio));
    const auto reductionBlock = dynamicsEngine->probe_buffer(reduction);
    CHECK(reductionBlock.kind == ProbeValueKind::scalar);
    CHECK(std::any_of(reductionBlock.samples.begin(), reductionBlock.samples.end(),
                      [](const ProbeSample& sample) { return sample.value > 0.5F; }));

    auto gesture = compileSound(shapedProject, &error);
    REQUIRE_MESSAGE(gesture != nullptr, error);
    const auto bypass = gesture->find_parameter("master.mastering", "bypass");
    REQUIRE(bypass);
    CHECK(gesture->enqueue_parameter(bypass, 0, 1.0));
    std::vector<Stereo> bypassAudio;
    REQUIRE(renderAudio(*gesture, 512, bypassAudio));
    CHECK(gesture->parameter_target(bypass) == doctest::Approx(1.0));
    CHECK(differenceRms(dryAudio, bypassAudio) == 0.0);

    Project pdcDryProject = soundProject(true, 1.0, false, true, false, true);
    Project pdcMasteringProject = soundProject(true, 1.0, true, true, true, true);
    auto pdcDry = compileSound(pdcDryProject, &error);
    REQUIRE_MESSAGE(pdcDry != nullptr, error);
    auto pdcMastering = compileSound(pdcMasteringProject, &error);
    REQUIRE_MESSAGE(pdcMastering != nullptr, error);
    CHECK(pdcDry->latency_frames() == 16);
    CHECK(pdcMastering->latency_frames() == pdcDry->latency_frames());
    std::vector<Stereo> pdcDryAudio, pdcMasteringAudio;
    REQUIRE(renderAudio(*pdcDry, 512, pdcDryAudio));
    REQUIRE(renderAudio(*pdcMastering, 512, pdcMasteringAudio));
    CHECK(differenceRms(pdcDryAudio, pdcMasteringAudio, 16) > 1.0e-4);
}

TEST_CASE("Modular loop checkpoints reproduce state and mastering reports isolated non-finite faults [p4][sound]") {
    std::string error;
    Project project = soundProject(true, 1.0, false, false, false, true);
    auto engine = compileSound(project, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    REQUIRE(engine->set_loop({0, 128, LoopMode::restartFromPreRoll}));
    std::vector<Stereo> loops;
    REQUIRE(renderAudio(*engine, 384, loops, 64));
    CHECK(differenceRms(std::vector<Stereo>(loops.begin() + 128, loops.begin() + 256),
                        std::vector<Stereo>(loops.begin() + 256, loops.end())) < 1.0e-7);
    CHECK(engine->clear_loop());

    Project faultProject;
    faultProject.id = "p4.sound.fault";
    faultProject.name = "Mastering fault isolation";
    faultProject.sampleRate = 48'000;
    Track master;
    master.id = "fault.master";
    master.kind = TrackKind::master;
    master.order = 100;
    master.deviceIds = {"fault.mastering"};
    Track audio;
    audio.id = "fault.audio";
    audio.kind = TrackKind::audio;
    audio.order = 0;
    audio.outputId = master.id;
    Device mastering;
    mastering.id = "fault.mastering";
    mastering.kind = "mastering";
    faultProject.tracks = {master, audio};
    faultProject.devices.push_back(mastering);
    faultProject.assets.push_back({"fault.pcm", std::string(64, 'a'), "audio/wav", "memory:fault",
                                   48'000, 2, 1, {}});
    Clip clip;
    clip.id = "fault.clip";
    clip.trackId = "fault.audio";
    clip.assetId = "fault.pcm";
    clip.timebase = ClipTimebase::absolute;
    clip.sourceEndFrame = 1;
    clip.absoluteDurationFrames = 1;
    faultProject.clips.push_back(clip);
    const std::array<Stereo, 1> invalidPcm{{{std::numeric_limits<float>::quiet_NaN(), 0.5F}}};
    const std::array<AudioAssetView, 1> views{{{"fault.pcm", invalidPcm.data(), 1, 48'000}}};
    EngineCompileOptions options;
    options.assets = views;
    auto faulty = Engine::compile(faultProject, {}, options, &error);
    REQUIRE_MESSAGE(faulty != nullptr, error);
    std::array<float, 1> left{}, right{};
    REQUIRE(faulty->render(left.data(), right.data(), 1));
    CHECK(std::isfinite(left[0]));
    CHECK(std::isfinite(right[0]));
    EngineFault fault;
    REQUIRE(faulty->consume_fault(fault));
    CHECK(fault.device.value == faulty->find_device("fault.mastering").value);
    CHECK(fault.code == static_cast<std::uint8_t>(EffectFaultCode::non_finite_input));
}

TEST_CASE("Mastering explicitly rejects sidechain input while modular MIDI safely gates live graph adoption [p4][sound]") {
    Project unsupported = soundProject(false, 1.0, true, false, false);
    const auto mastering = std::find_if(unsupported.devices.begin(), unsupported.devices.end(),
        [](const Device& device) { return device.kind == "mastering"; });
    REQUIRE(mastering != unsupported.devices.end());
    mastering->sidechainTrackId = "voice";
    std::string error;
    CHECK(Engine::compile(unsupported, {}, {}, &error) == nullptr);
    CHECK(error.find("does not support sidechain") != std::string::npos);

    Project project = soundProject(false, 1.0);
    auto source = compileSound(project, &error);
    REQUIRE_MESSAGE(source != nullptr, error);
    auto target = compileSound(project, &error);
    REQUIRE_MESSAGE(target != nullptr, error);
    REQUIRE(target->prepare_live_performance_state_transfer_from(source->performance_state_metadata()));
    const auto track = source->find_track("voice");
    REQUIRE(track);
    PerformanceEvent on;
    on.track = track;
    on.token = 91;
    on.kind = PerformanceEventKind::noteOn;
    on.channel = 2;
    on.pitch = 60;
    on.velocity = 0.8F;
    std::array<PerformanceEvent, 1> onEvents{on};
    std::array<float, 32> left{}, right{};
    REQUIRE(source->render(left.data(), right.data(), 32, onEvents));
    CHECK_FALSE(target->can_apply_live_performance_state_transfer_from(*source));

    PerformanceEvent off = on;
    off.kind = PerformanceEventKind::noteOff;
    off.frameOffset = 0;
    std::array<PerformanceEvent, 1> offEvents{off};
    REQUIRE(source->render(left.data(), right.data(), 32, offEvents));
    CHECK_FALSE(target->can_apply_live_performance_state_transfer_from(*source));
    std::vector<Stereo> releaseTail;
    REQUIRE(renderAudio(*source, 2'048, releaseTail));
    CHECK_FALSE(source->has_live_performance_for_track(track));
    CHECK(target->can_apply_live_performance_state_transfer_from(*source));
}

TEST_CASE("A modular track retains existing sidechain detector routing beside mastering and PDC [p4][sound]") {
    Project project = soundProject(true, 1.0, true, true, false, true);
    project.tracks[1].deviceIds.push_back("voice.compressor");
    Device compressor;
    compressor.id = "voice.compressor";
    compressor.kind = "compressor";
    project.devices.push_back(std::move(compressor));

    Track kick;
    kick.id = "sidechain.kick";
    kick.name = "Sidechain source";
    kick.kind = TrackKind::audio;
    kick.order = -1;
    kick.outputId = "master";
    kick.sends.push_back({"kick.to.voice.detector", "voice", 1.0, true, {}, true});
    project.tracks.push_back(std::move(kick));

    std::vector<Stereo> pcm(256);
    pcm[0] = {0.8F, 0.8F};
    pcm[64] = {0.6F, 0.6F};
    project.assets.push_back({"sidechain.pcm", std::string(64, 'c'), "audio/wav", "memory:kick",
                              48'000, 2, pcm.size(), {}});
    Clip kickClip;
    kickClip.id = "sidechain.clip";
    kickClip.trackId = "sidechain.kick";
    kickClip.assetId = "sidechain.pcm";
    kickClip.timebase = ClipTimebase::absolute;
    kickClip.sourceEndFrame = pcm.size();
    kickClip.absoluteDurationFrames = pcm.size();
    project.clips.push_back(std::move(kickClip));

    const std::array<AudioAssetView, 1> assets{{{"sidechain.pcm", pcm.data(), pcm.size(), 48'000}}};
    EngineCompileOptions options;
    options.assets = assets;
    std::string error;
    auto engine = Engine::compile(project, {}, options, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    CHECK(engine->latency_frames() == 16);
    REQUIRE(engine->find_device("voice.modular"));
    REQUIRE(engine->find_device("voice.compressor"));
    std::vector<Stereo> output;
    REQUIRE(renderAudio(*engine, 256, output));
    CHECK(std::all_of(output.begin(), output.end(), [](Stereo sample) {
        return std::isfinite(sample.l) && std::isfinite(sample.r);
    }));
    CHECK(engine->track_execution_stats(engine->find_track("voice")).deviceCalls > 0);
}
TEST_CASE("delivery WAV preserves bounded seeded modular mastering render PCM [p4][sound]") {
    const auto root = std::filesystem::temp_directory_path() /
        ("divisi-p4-sound-delivery-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } cleanup{root};
    REQUIRE(std::filesystem::is_directory(root));

    for (const bool delayed : {false, true}) {
        Project project = soundProject(true, 1.0, true, delayed, true);
        ExportPlan plan;
        plan.destination = root / (delayed ? "lookahead" : "zero-latency");
        plan.startFrame = 2'048;
        plan.endFrame = 14'336;
        plan.sampleRate = 48'000;
        plan.seed = 0x5EED'D15CULL;
        plan.blockFrames = 128;
        plan.wavEncoding = WavEncoding::float32;
        plan.tail.mode = ExportTailMode::none;

        std::string error;
        const EngineConfig config{48'000.0, plan.blockFrames, plan.seed};
        auto monitor = compileSound(project, &error, config);
        REQUIRE_MESSAGE(monitor != nullptr, error);
        REQUIRE(monitor->schedule().notes.size() == 1);
        CHECK(monitor->schedule().notes.front().startFrame == 3'000);
        CHECK(monitor->latency_frames() == (delayed ? 16U : 0U));

        std::vector<Stereo> fullRender;
        REQUIRE(renderAudio(*monitor, plan.endFrame, fullRender, plan.blockFrames));
        const auto first = fullRender.begin() + static_cast<std::ptrdiff_t>(plan.startFrame);
        const auto last = fullRender.begin() + static_cast<std::ptrdiff_t>(plan.endFrame);
        const std::vector<Stereo> monitorPcm(first, last);

        Project bypassProject = project;
        const auto mastering = std::find_if(
            bypassProject.devices.begin(), bypassProject.devices.end(),
            [](const Device& device) { return device.id == "master.mastering"; });
        REQUIRE(mastering != bypassProject.devices.end());
        mastering->parameters["bypass"] = 1.0;
        auto bypassEngine = compileSound(bypassProject, &error, config);
        REQUIRE_MESSAGE(bypassEngine != nullptr, error);
        std::vector<Stereo> fullBypass;
        REQUIRE(renderAudio(*bypassEngine, plan.endFrame, fullBypass, plan.blockFrames));
        const std::vector<Stereo> bypassPcm(
            fullBypass.begin() + static_cast<std::ptrdiff_t>(plan.startFrame),
            fullBypass.begin() + static_cast<std::ptrdiff_t>(plan.endFrame));
        CHECK(differenceRms(monitorPcm, bypassPcm) > 1.0e-4);

        const auto exported = export_snapshot(project, root, plan);
        REQUIRE(exported.has_value());
        CHECK(exported->manifest.startFrame == plan.startFrame);
        CHECK(exported->manifest.endFrame == plan.endFrame);
        CHECK(exported->manifest.renderSeed == plan.seed);
        CHECK(exported->manifest.tailFrames == 0);
        CHECK(exported->manifest.wavEncoding == "float32");
        CHECK(exported->manifest.delayCompensationFrames == (delayed ? 16U : 0U));
        REQUIRE(exported->manifest.artifacts.size() == 1);
        const ExportArtifact& mixArtifact = exported->manifest.artifacts.front();
        CHECK(mixArtifact.kind == ExportArtifactKind::stereoMix);
        CHECK(mixArtifact.startFrame == plan.startFrame);
        CHECK(mixArtifact.frames == plan.endFrame - plan.startFrame);

        const auto mix = decode_audio_file(exported->directory / "mix.wav");
        REQUIRE(mix.has_value());
        CHECK(mix->sampleRate == plan.sampleRate);
        REQUIRE(mix->samples.size() == monitorPcm.size());
        CHECK(peak(mix->samples, 0, mix->samples.size()) > 1.0e-5);
        CHECK(peak(monitorPcm, 0, monitorPcm.size()) > 1.0e-5);
        double leftResidual = 0.0;
        double rightResidual = 0.0;
        for (std::size_t frame = 0; frame < monitorPcm.size(); ++frame) {
            leftResidual = std::max(leftResidual, std::abs(
                static_cast<double>(mix->samples[frame].l) - monitorPcm[frame].l));
            rightResidual = std::max(rightResidual, std::abs(
                static_cast<double>(mix->samples[frame].r) - monitorPcm[frame].r));
        }
        CHECK(leftResidual < 1.0e-7);
        CHECK(rightResidual < 1.0e-7);
        CHECK(differenceRms(mix->samples, monitorPcm) < 1.0e-8);
    }
}
