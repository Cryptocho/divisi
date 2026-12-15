#include <divisi/effects.hpp>
#include <divisi/engine.hpp>
#include <divisi/freeze.hpp>
#include <divisi/history.hpp>
#include <divisi/modular.hpp>
#include <divisi/modular_codec.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace divisi;
using Json = nlohmann::json;

constexpr std::uint32_t kRate = 48'000;
constexpr std::uint32_t kFrames = 256;
constexpr std::string_view kTarget = "p4.freeze.target";
constexpr std::string_view kModular = "p4.freeze.modular";
constexpr std::string_view kMastering = "p4.freeze.mastering";

[[nodiscard]] Project modularMasteringProject(bool explicitPatch = true) {
    Project project;
    project.id = "p4.freeze.project";
    project.name = "P4 modular freeze regression";
    project.sampleRate = kRate;

    Track instrument;
    instrument.id = kTarget;
    instrument.kind = TrackKind::instrument;
    instrument.deviceIds = {std::string(kModular), std::string(kMastering)};
    instrument.outputId = "p4.freeze.master";

    Track master;
    master.id = "p4.freeze.master";
    master.kind = TrackKind::master;
    project.tracks = {instrument, master};

    Device modularDevice;
    modularDevice.id = kModular;
    modularDevice.kind = "modular";
    modularDevice.algorithmVersion = 1;
    modularDevice.seed = 37;
    if (explicitPatch) {
        modularDevice.extensions.rawValues["modular_patch"] =
            modularPatchToJson(modular::PatchGraph::default_patch()).dump();
    }

    Device mastering;
    mastering.id = kMastering;
    mastering.kind = "mastering";
    mastering.algorithmVersion = 1;
    mastering.parameters = {{"threshold_dbfs", -16.0}, {"ratio", 2.5}, {"width", 0.85}};
    project.devices = {modularDevice, mastering};

    Pattern pattern;
    pattern.id = "p4.freeze.pattern";
    pattern.loopDuration = MusicalTime{4, 1};
    Note note;
    note.id = "p4.freeze.note";
    note.start = MusicalTime{0, 1};
    note.length = MusicalTime{1, 1};
    note.pitch = 60;
    note.velocity = 0.8;
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);

    Clip clip;
    clip.id = "p4.freeze.clip";
    clip.trackId = std::string(kTarget);
    clip.start = MusicalTime{0, 1};
    clip.length = MusicalTime{4, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);
    return project;
}

[[nodiscard]] Project publishedM2FreezeFixture() {
    Project project;
    project.id = "project.freeze";
    project.name = "Freeze dependency fixture";
    project.sampleRate = 48'000;

    Track target;
    target.id = "track.target";
    target.name = "Target name";
    target.kind = TrackKind::instrument;
    target.deviceIds = {"device.target"};
    target.outputId.clear();

    Track offline;
    offline.id = "track.offline";
    offline.name = "Offline audio source";
    offline.kind = TrackKind::audio;
    offline.outputId = target.id;

    Track unrelated;
    unrelated.id = "track.unrelated";
    unrelated.name = "Not in source closure";
    unrelated.kind = TrackKind::bus;
    project.tracks = {target, offline, unrelated};

    Device synth;
    synth.id = "device.target";
    synth.kind = "synth";
    synth.seed = 17;
    synth.parameters = {{"gain", 0.75}, {"cutoff", 1800.0}};
    project.devices.push_back(synth);

    Pattern pattern;
    pattern.id = "pattern.target";
    pattern.name = "Name is metadata";
    pattern.loopDuration = MusicalTime{4, 1};
    Note note;
    note.id = "note.target";
    note.start = MusicalTime{1, 4};
    note.length = MusicalTime{1, 2};
    note.pitch = 64;
    note.velocity = 0.8;
    note.channel = 2;
    note.pitchExpression.push_back({MusicalTime{1, 4}, 0.1, {}});
    pattern.notes.push_back(note);
    pattern.midiControls.push_back({"control.target", MusicalTime{1, 2},
                                    MidiControlKind::controlChange, 2, 74, 90, {}});
    project.patterns.push_back(pattern);

    Clip midi;
    midi.id = "clip.midi";
    midi.trackId = target.id;
    midi.start = MusicalTime{0, 1};
    midi.length = MusicalTime{4, 1};
    midi.patternId = pattern.id;
    project.clips.push_back(midi);

    Asset audio;
    audio.id = "asset.offline";
    audio.contentHash = "offline-bytes-v1";
    audio.mediaType = "audio/wav";
    audio.sampleRate = 48'000;
    audio.channels = 2;
    audio.frames = 48'000;
    project.assets.push_back(audio);
    Clip audioClip;
    audioClip.id = "clip.offline";
    audioClip.trackId = offline.id;
    audioClip.assetId = audio.id;
    audioClip.sourceEndFrame = 24'000;
    audioClip.length = MusicalTime{2, 1};
    project.clips.push_back(audioClip);
    return project;
}

[[nodiscard]] Json changedDefaultPatch() {
    Json patch = modularPatchToJson(modular::PatchGraph::default_patch());
    auto oscillator = std::find_if(patch.at("nodes").begin(), patch.at("nodes").end(),
        [](const Json& node) { return node.at("kind") == "oscillator"; });
    if (oscillator == patch.at("nodes").end())
        throw std::runtime_error("default modular patch has no oscillator");
    oscillator->at("parameters")["osc.level"] = 0.2;
    return patch;
}

[[nodiscard]] std::vector<Stereo> render(const Project& project,
                                         std::span<const AudioAssetView> assets = {}) {
    EngineConfig config;
    config.sampleRate = kRate;
    config.maxFrames = kFrames;
    EngineCompileOptions options;
    options.assets = assets;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    if (!engine) throw std::runtime_error("freeze regression Engine compile failed: " + error);

    std::array<float, kFrames> left{};
    std::array<float, kFrames> right{};
    if (!engine->render(left.data(), right.data(), kFrames))
        throw std::runtime_error("freeze regression Engine render failed");
    std::vector<Stereo> result(kFrames);
    for (std::size_t i = 0; i < result.size(); ++i) result[i] = {left[i], right[i]};
    return result;
}

[[nodiscard]] double maxDifference(std::span<const Stereo> lhs,
                                   std::span<const Stereo> rhs) {
    if (lhs.size() != rhs.size()) return 1.0;
    double maximum = 0.0;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        maximum = std::max(maximum, std::abs(static_cast<double>(lhs[i].l) - rhs[i].l));
        maximum = std::max(maximum, std::abs(static_cast<double>(lhs[i].r) - rhs[i].r));
    }
    return maximum;
}

[[nodiscard]] bool containsId(const std::vector<Id>& ids, std::string_view id) {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}
} // namespace

TEST_CASE("P4 freeze: modular and mastering dependencies survive binding, undo, and reopen") {
    const Project source = modularMasteringProject();
    const auto inputs = computeFreezeCandidateInputs(source, kTarget, 1, EngineConfig{}.seed);
    REQUIRE_MESSAGE(inputs.closure.supported, inputs.closure.failureReason);
    CHECK(containsId(inputs.closure.sourceTrackIds, kTarget));
    CHECK(std::find(inputs.closure.blockedLiveParameterAddresses.begin(),
                    inputs.closure.blockedLiveParameterAddresses.end(),
                    ParameterAddress{std::string(kMastering), "threshold_dbfs"}) !=
          inputs.closure.blockedLiveParameterAddresses.end());

    Project omittedDefaultPatch = modularMasteringProject(false);
    const auto omittedPatchInputs = computeFreezeCandidateInputs(
        omittedDefaultPatch, kTarget, 1, EngineConfig{}.seed);
    REQUIRE(omittedPatchInputs.closure.supported);
    CHECK(omittedPatchInputs.dependencyHash == inputs.dependencyHash);

    const std::vector<Stereo> sourcePcm = render(source);
    CHECK(std::any_of(sourcePcm.begin(), sourcePcm.end(), [](Stereo sample) {
        return std::abs(sample.l) > 1.0e-5F || std::abs(sample.r) > 1.0e-5F;
    }));

    Project bound = source;
    const std::string contentHash(64, 'c');
    Asset stem{"p4.freeze.stem", contentHash, "audio/wav", "assets/" + contentHash,
               kRate, 2, kFrames, {}};
    bound.assets.push_back(stem);
    TrackFreeze freeze;
    freeze.schemaVersion = currentTrackFreezeSchemaVersion;
    freeze.algorithmVersion = 1;
    freeze.assetId = stem.id;
    freeze.contentHash = stem.contentHash;
    freeze.sourceRevision = "p4.freeze.source-revision";
    freeze.dependencyHash = inputs.dependencyHash;
    freeze.sampleRate = kRate;
    freeze.seed = EngineConfig{}.seed;
    freeze.programEndFrame = kFrames;
    findTrack(bound, kTarget)->preFaderFreeze = freeze;

    CHECK(checkFreezeBinding(bound, kTarget).current);
    const AudioAssetView stemView{stem.id, sourcePcm.data(), sourcePcm.size(), kRate};
    const std::array<AudioAssetView, 1> views{stemView};
    EngineCompileOptions frozenOptions;
    frozenOptions.assets = views;
    auto frozenEngine = Engine::compile(bound, EngineConfig{}, frozenOptions);
    REQUIRE(frozenEngine);
    std::array<float, kFrames> frozenLeft{};
    std::array<float, kFrames> frozenRight{};
    REQUIRE(frozenEngine->render(frozenLeft.data(), frozenRight.data(), kFrames));
    std::vector<Stereo> frozenPcm(kFrames);
    for (std::size_t i = 0; i < frozenPcm.size(); ++i)
        frozenPcm[i] = {frozenLeft[i], frozenRight[i]};
    CHECK(maxDifference(frozenPcm, sourcePcm) == doctest::Approx(0.0));
    const auto stats = frozenEngine->track_execution_stats(frozenEngine->find_track(kTarget));
    CHECK(stats.frozen);
    CHECK(stats.activeDevices == 0);
    CHECK(stats.deviceCalls == 0);
    CHECK(stats.frozenReads > 0);

    const auto undone = history::reverse(bound, source, bound);
    REQUIRE(undone.ok());
    REQUIRE_FALSE(findTrack(undone.project, kTarget)->preFaderFreeze.has_value());
    const auto restored = history::forward(undone.project, source, bound);
    REQUIRE(restored.ok());
    REQUIRE(findTrack(restored.project, kTarget)->preFaderFreeze.has_value());
    CHECK(checkFreezeBinding(restored.project, kTarget).current);
    CHECK(maxDifference(render(restored.project, views), sourcePcm) == doctest::Approx(0.0));

    const Project reopened = decodeProject(encodeProject(restored.project));
    REQUIRE(findTrack(reopened, kTarget)->preFaderFreeze.has_value());
    CHECK(findDevice(reopened, kModular)->extensions.rawValues.at("modular_patch") ==
          findDevice(bound, kModular)->extensions.rawValues.at("modular_patch"));
    CHECK(checkFreezeBinding(reopened, kTarget).current);
    CHECK(maxDifference(render(reopened, views), sourcePcm) == doctest::Approx(0.0));

    Project changedSource = source;
    findDevice(changedSource, kModular)->extensions.rawValues["modular_patch"] =
        changedDefaultPatch().dump();
    const auto changedInputs = computeFreezeCandidateInputs(
        changedSource, kTarget, 1, EngineConfig{}.seed);
    REQUIRE_MESSAGE(changedInputs.closure.supported, changedInputs.closure.failureReason);
    CHECK(changedInputs.dependencyHash != inputs.dependencyHash);

    Project changedBound = reopened;
    findDevice(changedBound, kModular)->extensions.rawValues["modular_patch"] =
        changedDefaultPatch().dump();
    CHECK_FALSE(checkFreezeBinding(changedBound, kTarget).current);

    Project changedMastering = source;
    findDevice(changedMastering, kMastering)->parameters["width"] = 0.4;
    CHECK(computeFreezeCandidateInputs(changedMastering, kTarget, 1,
                                       EngineConfig{}.seed).dependencyHash != inputs.dependencyHash);
}

TEST_CASE("P4 freeze: legacy synth remains eligible and unknown future kinds fail closed") {
    Project legacy = modularMasteringProject();
    auto* device = findDevice(legacy, kModular);
    REQUIRE(device != nullptr);
    device->kind = "synth";
    device->algorithmVersion = 1;
    device->extensions.rawValues.clear();
    const auto legacyInputs = computeFreezeCandidateInputs(legacy, kTarget, 1, EngineConfig{}.seed);
    CHECK_MESSAGE(legacyInputs.closure.supported, legacyInputs.closure.failureReason);
    CHECK(containsId(legacyInputs.closure.sourceTrackIds, kTarget));

    Project future = modularMasteringProject();
    findDevice(future, kModular)->kind = "future_modular_v99";
    const auto futureInputs = computeFreezeCandidateInputs(future, kTarget, 1, EngineConfig{}.seed);
    CHECK_FALSE(futureInputs.closure.supported);
    CHECK(futureInputs.closure.failureReason.find("kind is unsupported") != std::string::npos);
    CHECK(containsId(futureInputs.closure.failureIds, kModular));
    CHECK(containsId(futureInputs.closure.sourceTrackIds, kTarget));
}

TEST_CASE("P4 freeze: the published M2 synth digest remains byte-for-byte stable") {
    // This is the original p3_freeze_dependencies fixture and the pinned digest
    // was produced by the pre-M3 full-model library.
    constexpr std::string_view m2Digest =
        "9fc6f2b2ed7c4f4f5e6b9f10af0c9c9d266212ecce0d26d70ba5dfa6ae6083d7";
    const Project fixture = publishedM2FreezeFixture();
    const auto original = computeFreezeCandidateInputs(
        fixture, "track.target", 1, 1234, legacyTrackFreezeSchemaVersion);
    REQUIRE_MESSAGE(original.closure.supported, original.closure.failureReason);
    CHECK(original.dependencyHash == m2Digest);

    Project legacyMetadata = fixture;
    findDevice(legacyMetadata, "device.target")->extensions.rawValues["legacy_ui_metadata"] =
        R"({"label":"old synth panel","favorite":true})";
    CHECK(computeFreezeCandidateInputs(
              legacyMetadata, "track.target", 1, 1234,
              legacyTrackFreezeSchemaVersion).dependencyHash == m2Digest);
}

TEST_CASE("P4 freeze: supported effects follow the Engine registry names") {
    for (const EffectDescriptor& effect : effect_catalog()) {
        Project project = modularMasteringProject();
        Device* device = findDevice(project, kModular);
        REQUIRE(device != nullptr);
        device->kind = effect.deviceKind;
        device->extensions.rawValues.clear();
        const auto inputs = computeFreezeCandidateInputs(
            project, kTarget, 1, EngineConfig{}.seed);
        CHECK_MESSAGE(inputs.closure.supported, effect.deviceKind.data());
    }
}
