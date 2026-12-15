#include <divisi/freeze.hpp>
#include <divisi/catalog.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace {

using namespace divisi;

Asset makeAsset(Id id, std::string hash, std::uint64_t frames = 48000) {
    Asset asset;
    asset.id = std::move(id);
    asset.contentHash = std::move(hash);
    asset.mediaType = "audio/wav";
    asset.sampleRate = 48000;
    asset.channels = 2;
    asset.frames = frames;
    return asset;
}

Project makeProject() {
    Project project;
    project.id = "project.freeze";
    project.name = "Freeze dependency fixture";
    project.sampleRate = 48000;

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

    Asset audio = makeAsset("asset.offline", "offline-bytes-v1");
    project.assets.push_back(audio);
    Clip audioClip;
    audioClip.id = "clip.offline";
    audioClip.trackId = offline.id;
    audioClip.assetId = audio.id;
    audioClip.sourceStartFrame = 0;
    audioClip.sourceEndFrame = 24000;
    audioClip.length = MusicalTime{2, 1};
    project.clips.push_back(audioClip);
    return project;
}

const Track& trackById(const Project& project, const Id& id) {
    return *std::find_if(project.tracks.begin(), project.tracks.end(), [&](const Track& track) {
        return track.id == id;
    });
}
Track& trackById(Project& project, const Id& id) {
    return *std::find_if(project.tracks.begin(), project.tracks.end(), [&](const Track& track) {
        return track.id == id;
    });
}
Device& deviceById(Project& project, const Id& id) {
    return *std::find_if(project.devices.begin(), project.devices.end(), [&](const Device& device) {
        return device.id == id;
    });
}
Clip& clipById(Project& project, const Id& id) {
    return *std::find_if(project.clips.begin(), project.clips.end(), [&](const Clip& clip) {
        return clip.id == id;
    });
}

const Clip& clipById(const Project& project, const Id& id) {
    return *std::find_if(project.clips.begin(), project.clips.end(), [&](const Clip& clip) {
        return clip.id == id;
    });
}

FreezeCandidateInputs candidate(const Project& project, std::string_view target = "track.target",
                                std::uint64_t seed = 1234) {
    return computeFreezeCandidateInputs(project, target, 1, seed);
}

bool containsId(const std::vector<Id>& values, std::string_view id) {
    return std::find(values.begin(), values.end(), id) != values.end();
}
bool containsAddress(const std::vector<ParameterAddress>& values,
                     const ParameterAddress& address) {
    return std::find(values.begin(), values.end(), address) != values.end();
}

void attachValidFreeze(Project& project, const Id& trackId,
                       const FreezeCandidateInputs& inputs,
                       const Id& assetId = "asset.freeze",
                       std::uint32_t schemaVersion = currentTrackFreezeSchemaVersion) {
    REQUIRE(inputs.closure.supported);
    const Asset asset = makeAsset(assetId, "freeze-pcm-hash", 128);
    project.assets.push_back(asset);
    TrackFreeze binding;
    binding.schemaVersion = schemaVersion;
    binding.algorithmVersion = 1;
    binding.assetId = assetId;
    binding.contentHash = asset.contentHash;
    binding.sourceRevision = "old-revision-provenance";
    binding.dependencyHash = inputs.dependencyHash;
    binding.sampleRate = 48000;
    binding.seed = 1234;
    binding.programEndFrame = 128;
    trackById(project, trackId).preFaderFreeze = binding;
}

} // namespace

TEST_CASE("P3 freeze dependency closure ignores names, unrelated tracks, and target post boundary") {
    Project project = makeProject();
    const auto original = candidate(project);
    CHECK(candidate(project).dependencyHash == original.dependencyHash);
    REQUIRE(original.closure.supported);
    CHECK(original.dependencyHash.size() == 64);
    CHECK(containsId(original.closure.sourceTrackIds, "track.target"));
    CHECK(containsId(original.closure.sourceTrackIds, "track.offline"));
    CHECK(containsAddress(original.closure.blockedLiveParameterAddresses,
                          ParameterAddress{"device.target", "gain"}));

    Project renamed = project;
    trackById(renamed, "track.target").name = "Renamed target";
    trackById(renamed, "track.offline").name = "Renamed source";
    trackById(renamed, "track.unrelated").name = "Unrelated label edit";
    renamed.patterns.front().name = "Renamed pattern";
    renamed.revisionId = "different-revision";
    renamed.name = "Different project title";
    renamed.assets.front().uri = "assets/renamed-path.wav";
    trackById(renamed, "track.target").outputId = "track.unrelated";
    CHECK(candidate(renamed).dependencyHash == original.dependencyHash);

    Project postBoundary = project;
    Track& target = trackById(postBoundary, "track.target");
    target.faderDb = -11.0;
    target.pan = 0.8;
    target.muted = true;
    target.outputId = "track.unrelated";
    target.sends.push_back({"send.post", "track.unrelated", 0.3, false, {}, false});
    target.color = "#13579B";
    target.order = 999;
    CHECK(candidate(postBoundary).dependencyHash == original.dependencyHash);

    Project upstreamMix = project;
    trackById(upstreamMix, "track.offline").faderDb = -6.0;
    CHECK(candidate(upstreamMix).dependencyHash != original.dependencyHash);
    Project sourceAudio = project;
    clipById(sourceAudio, "clip.offline").gain = 0.5;
    CHECK(candidate(sourceAudio).dependencyHash != original.dependencyHash);
    Project assetBytes = project;
    assetBytes.assets.front().contentHash = "offline-bytes-v2";
    CHECK(candidate(assetBytes).dependencyHash != original.dependencyHash);
    Project noteEdit = project;
    noteEdit.patterns.front().notes.front().pitch = 67;
    CHECK(candidate(noteEdit).dependencyHash != original.dependencyHash);
    Project midiControlEdit = project;
    midiControlEdit.patterns.front().midiControls.front().value = 12;
    CHECK(candidate(midiControlEdit).dependencyHash != original.dependencyHash);
    Project parameterEdit = project;
    deviceById(parameterEdit, "device.target").parameters["gain"] = 0.25;
    CHECK(candidate(parameterEdit).dependencyHash != original.dependencyHash);
    Project deviceSeedEdit = project;
    deviceById(deviceSeedEdit, "device.target").seed = 99;
    CHECK(candidate(deviceSeedEdit).dependencyHash != original.dependencyHash);
    Project deviceAlgorithmEdit = project;
    deviceById(deviceAlgorithmEdit, "device.target").algorithmVersion = 2;
    CHECK(candidate(deviceAlgorithmEdit).dependencyHash != original.dependencyHash);
    CHECK(candidate(project, "track.target", 1235).dependencyHash != original.dependencyHash);
    CHECK(computeFreezeCandidateInputs(project, "track.target", 2, 1234).dependencyHash !=
          original.dependencyHash);
    Project rateEdit = project;
    rateEdit.sampleRate = 44100;
    CHECK(candidate(rateEdit).dependencyHash != original.dependencyHash);
    Project tempoEdit = project;
    tempoEdit.tempoMap.front().bpm = 90.0;
    CHECK(candidate(tempoEdit).dependencyHash != original.dependencyHash);
    Project meterEdit = project;
    meterEdit.timeSignatureMap.front().numerator = 3;
    CHECK(candidate(meterEdit).dependencyHash != original.dependencyHash);

    Project maskEdit = project;
    clipById(maskEdit, "clip.offline").playbackMask.push_back(
        ClipPlaybackMask{1, "take.1", 48000, 0, "0.000000", {{120, 480}}});
    CHECK(candidate(maskEdit).dependencyHash != original.dependencyHash);
}

TEST_CASE("P3 freeze closure locks unmaterialized default catalog controls") {
    Project project = makeProject();
    deviceById(project, "device.target").parameters.clear();

    Device filter;
    filter.id = "device.target.filter";
    filter.kind = "filter";
    trackById(project, "track.target").deviceIds.push_back(filter.id);
    project.devices.push_back(filter);
    Device upstreamFilter;
    upstreamFilter.id = "device.offline.filter";
    upstreamFilter.kind = "filter";
    trackById(project, "track.offline").deviceIds.push_back(upstreamFilter.id);
    project.devices.push_back(upstreamFilter);

    const auto inputs = candidate(project);
    REQUIRE(inputs.closure.supported);
    for (const ParamSpec& parameter : catalog_parameters("synth")) {
        CHECK(containsAddress(inputs.closure.blockedLiveParameterAddresses,
                              ParameterAddress{"device.target", parameter.key}));
        CHECK_FALSE(deviceById(project, "device.target").parameters.contains(parameter.key));
    }
    for (const ParamSpec& parameter : catalog_parameters("filter")) {
        CHECK(containsAddress(inputs.closure.blockedLiveParameterAddresses,
                              ParameterAddress{"device.target.filter", parameter.key}));
        CHECK_FALSE(deviceById(project, "device.target.filter").parameters.contains(parameter.key));
        CHECK(containsAddress(inputs.closure.blockedLiveParameterAddresses,
                              ParameterAddress{"device.offline.filter", parameter.key}));
        CHECK_FALSE(deviceById(project, "device.offline.filter").parameters.contains(parameter.key));
    }
}

TEST_CASE("P3 freeze closure tracks pre/post sends and detector routing") {
    Project project = makeProject();
    Track& offline = trackById(project, "track.offline");
    offline.outputId.clear();
    offline.sends.push_back({"send.detector", "track.target", 0.4, true, {}, true});
    Device& synth = deviceById(project, "device.target");
    synth.kind = "compressor";
    synth.sidechainTrackId = "track.offline";
    synth.sidechainPreFader = true;
    const auto pre = candidate(project);
    REQUIRE(pre.closure.supported);

    Project preFaderOnlyChange = project;
    trackById(preFaderOnlyChange, "track.offline").faderDb = -20.0;
    CHECK(candidate(preFaderOnlyChange).dependencyHash == pre.dependencyHash);

    Project sendGain = project;
    trackById(sendGain, "track.offline").sends.front().gain = 0.6;
    CHECK(candidate(sendGain).dependencyHash != pre.dependencyHash);
    Project sendBoundary = project;
    trackById(sendBoundary, "track.offline").sends.front().preFader = false;
    CHECK(candidate(sendBoundary).dependencyHash != pre.dependencyHash);
    Project detectorBoundary = project;
    deviceById(detectorBoundary, "device.target").sidechainPreFader = false;
    CHECK(candidate(detectorBoundary).dependencyHash != pre.dependencyHash);

    Project postSidechain = project;
    deviceById(postSidechain, "device.target").sidechainPreFader = false;
    trackById(postSidechain, "track.offline").sends.front().preFader = false;
    const auto post = candidate(postSidechain);
    REQUIRE(post.closure.supported);
    trackById(postSidechain, "track.offline").faderDb = -9.0;
    CHECK(candidate(postSidechain).dependencyHash != post.dependencyHash);
}

TEST_CASE("P3 freeze dependency cycles include cross-track modulation edges") {
    Project project = makeProject();
    trackById(project, "track.offline").outputId.clear();
    trackById(project, "track.offline").deviceIds.push_back("device.offline");
    Track cycleTrack;
    cycleTrack.id = "track.mod-cycle";
    cycleTrack.kind = TrackKind::instrument;
    cycleTrack.deviceIds = {"device.mod-cycle"};
    project.tracks.push_back(cycleTrack);
    Device offlineGain;
    offlineGain.id = "device.offline";
    offlineGain.kind = "gain";
    offlineGain.parameters["gain_db"] = 0.0;
    project.devices.push_back(offlineGain);
    Device cycleGain;
    cycleGain.id = "device.mod-cycle";
    cycleGain.kind = "gain";
    cycleGain.parameters["gain_db"] = 0.0;
    project.devices.push_back(cycleGain);
    project.modulations = {
        {"mod.offline-to-target", "device.offline",
         {"device.target", "gain"}, 0.5, true, "linear", {}, "out"},
        {"mod.offline-to-cycle", "device.offline",
         {"device.mod-cycle", "gain_db"}, 0.5, true, "linear", {}, "out"},
        {"mod.cycle-to-offline", "device.mod-cycle",
         {"device.offline", "gain_db"}, 0.5, true, "linear", {}, "out"},
    };

    const auto inputs = candidate(project);
    CHECK_FALSE(inputs.closure.supported);
    CHECK(inputs.closure.failureReason.find("cycle") != std::string::npos);
    CHECK(containsId(inputs.closure.failureIds, "track.offline"));
    CHECK(containsId(inputs.closure.failureIds, "track.mod-cycle"));
}

TEST_CASE("P3 freeze closure follows sampler pad lanes and rejects unrepresentable outputs") {
    Project project;
    project.id = "project.pad";
    Track target;
    target.id = "track.target";
    target.kind = TrackKind::audio;
    Track bus;
    bus.id = "track.bus";
    bus.kind = TrackKind::bus;
    bus.outputId = target.id;
    Track otherBus;
    otherBus.id = "track.other.bus";
    otherBus.kind = TrackKind::bus;
    Track drums;
    drums.id = "track.drums";
    drums.kind = TrackKind::instrument;
    drums.deviceIds = {"device.drums"};
    project.tracks = {target, bus, otherBus, drums};
    Device rack;
    rack.id = "device.drums";
    rack.kind = "drums";
    SamplePad pad;
    pad.id = "pad.kick";
    pad.key = 36;
    pad.assetId = "asset.kick";
    pad.endFrame = 24000;
    pad.outputTrackId = bus.id;
    pad.chokeGroup = "shared.drums";
    SamplePad companion = pad;
    companion.id = "pad.snare";
    companion.key = 38;
    companion.assetId = "asset.snare";
    companion.outputTrackId = otherBus.id;
    rack.pads = {pad, companion};
    project.devices.push_back(rack);
    project.assets.push_back(makeAsset("asset.kick", "kick-hash"));
    project.assets.push_back(makeAsset("asset.snare", "snare-hash"));
    Pattern pattern;
    pattern.id = "pattern.kick";
    Note note;
    note.id = "note.kick";
    note.pitch = 36;
    pattern.notes.push_back(note);
    Note companionNote;
    companionNote.id = "note.snare";
    companionNote.pitch = 38;
    pattern.notes.push_back(companionNote);
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "clip.kick";
    clip.trackId = drums.id;
    clip.patternId = pattern.id;
    project.clips.push_back(clip);

    const auto laneInputs = candidate(project);
    REQUIRE(laneInputs.closure.supported);
    CHECK(containsId(laneInputs.closure.sourceTrackIds, bus.id));
    CHECK(containsId(laneInputs.closure.sourceTrackIds, drums.id));
    CHECK_FALSE(containsId(laneInputs.closure.sourceTrackIds, otherBus.id));
    const auto legacyInputs = computeFreezeCandidateInputs(
        project, target.id, 1, 1234, legacyTrackFreezeSchemaVersion);
    REQUIRE(legacyInputs.closure.supported);
    Project legacyBound = project;
    attachValidFreeze(legacyBound, target.id, legacyInputs, "asset.legacy.freeze",
                      legacyTrackFreezeSchemaVersion);
    CHECK(checkFreezeBinding(legacyBound, target.id).current);
    Project currentBound = project;
    attachValidFreeze(currentBound, target.id, laneInputs, "asset.current.freeze");
    CHECK(checkFreezeBinding(currentBound, target.id).current);
    Project staleCurrentBound = currentBound;
    deviceById(staleCurrentBound, "device.drums").pads.back().gain = 0.25;
    CHECK_FALSE(checkFreezeBinding(staleCurrentBound, target.id).current);

    Project padChange = project;
    deviceById(padChange, "device.drums").pads.front().gain = 0.5;
    CHECK(candidate(padChange).dependencyHash != laneInputs.dependencyHash);
    Project sharedChokeChange = project;
    deviceById(sharedChokeChange, "device.drums").pads.back().chokeGroup = "unshared";
    CHECK(candidate(sharedChokeChange).dependencyHash != laneInputs.dependencyHash);
    Project sharedVoicePoolAssetChange = project;
    for (Asset& asset : sharedVoicePoolAssetChange.assets)
        if (asset.id == "asset.snare") asset.contentHash = "snare-bytes-v2";
    CHECK(candidate(sharedVoicePoolAssetChange).dependencyHash != laneInputs.dependencyHash);
    Project sharedOutputRouteChange = project;
    deviceById(sharedOutputRouteChange, "device.drums").pads.back().outputTrackId = bus.id;
    CHECK(candidate(sharedOutputRouteChange).dependencyHash != laneInputs.dependencyHash);

    Track& selected = trackById(project, "track.target");
    selected.kind = TrackKind::instrument;
    selected.deviceIds = {"device.selected.drums"};
    Device selectedRack;
    selectedRack.id = "device.selected.drums";
    selectedRack.kind = "drums";
    pad.outputTrackId = "track.bus";
    selectedRack.pads.push_back(pad);
    project.devices.push_back(selectedRack);
    const auto unsupportedLane = candidate(project);
    CHECK_FALSE(unsupportedLane.closure.supported);
    CHECK(unsupportedLane.closure.failureReason.find("independent sampler pad output") != std::string::npos);
    CHECK(containsId(unsupportedLane.closure.failureIds, "pad.kick"));
}

TEST_CASE("P3 freeze guards reject external scalar fan-out and damaged references") {
    Project project = makeProject();
    Track external;
    external.id = "track.external";
    external.kind = TrackKind::instrument;
    external.deviceIds = {"device.external"};
    project.tracks.push_back(external);
    Device externalDevice;
    externalDevice.id = "device.external";
    externalDevice.kind = "gain";
    externalDevice.parameters["gain"] = 1.0;
    project.devices.push_back(externalDevice);
    project.modulations.push_back({"mod.external", "device.target",
                                    {"device.external", "gain"}, 0.5, true, "linear", {}, "out"});
    const auto scalar = candidate(project);
    CHECK_FALSE(scalar.closure.supported);
    CHECK(scalar.closure.failureReason.find("external scalar") != std::string::npos);
    CHECK(containsId(scalar.closure.failureIds, "device.external"));

    Project missing = makeProject();
    clipById(missing, "clip.offline").assetId = "asset.missing";
    const auto missingAsset = candidate(missing);
    CHECK_FALSE(missingAsset.closure.supported);
    CHECK(containsId(missingAsset.closure.failureIds, "asset.missing"));
}

TEST_CASE("P3 freeze bindings detect changed source and invalid material without changing source") {
    Project project = makeProject();
    const Project before = project;
    const auto inputs = candidate(project);
    REQUIRE(inputs.closure.supported);
    attachValidFreeze(project, "track.target", inputs);
    CHECK(checkFreezeBinding(project, "track.target").current);

    // Provenance is not a liveness requirement.
    trackById(project, "track.target").preFaderFreeze->sourceRevision = "new-root-revision";
    CHECK(checkFreezeBinding(project, "track.target").current);

    TrackFreeze binding = *trackById(project, "track.target").preFaderFreeze;
    Project stale = project;
    clipById(stale, "clip.offline").gain = 0.2;
    const auto staleStatus = checkFreezeBinding(stale, "track.target", binding);
    CHECK_FALSE(staleStatus.current);
    CHECK(staleStatus.reason.find("dependencies") != std::string::npos);
    CHECK(containsId(staleStatus.failureIds, "track.offline"));

    Project damaged = project;
    for (Asset& asset : damaged.assets) if (asset.id == binding.assetId) asset.contentHash = "damaged-pcm";
    const auto damagedStatus = checkFreezeBinding(damaged, "track.target", binding);
    CHECK_FALSE(damagedStatus.current);
    CHECK(damagedStatus.reason.find("content hash") != std::string::npos);

    Project missingMaterial = project;
    missingMaterial.assets.erase(std::remove_if(missingMaterial.assets.begin(), missingMaterial.assets.end(),
        [&](const Asset& asset) { return asset.id == binding.assetId; }), missingMaterial.assets.end());
    CHECK_FALSE(checkFreezeBinding(missingMaterial, "track.target", binding).current);

    // Analysis is observational: ordinary source model data stays untouched.
    CHECK(trackById(before, "track.offline").id == trackById(project, "track.offline").id);
    CHECK(clipById(before, "clip.offline").gain == clipById(project, "clip.offline").gain);
    CHECK(before.revisionId == project.revisionId);
}

TEST_CASE("P3 freeze bindings consume already-frozen dependencies and detect their staleness") {
    Project project = makeProject();
    const auto sourceInputs = candidate(project, "track.offline");
    REQUIRE(sourceInputs.closure.supported);
    attachValidFreeze(project, "track.offline", sourceInputs, "asset.offline.freeze");

    const auto targetInputs = candidate(project);
    REQUIRE(targetInputs.closure.supported);
    CHECK(containsId(targetInputs.closure.sourceTrackIds, "track.offline"));
    CHECK(containsAddress(targetInputs.closure.blockedLiveParameterAddresses,
                          ParameterAddress{"device.target", "gain"}));

    Project staleSource = project;
    clipById(staleSource, "clip.offline").gain = 0.1;
    const auto blocked = candidate(staleSource);
    CHECK_FALSE(blocked.closure.supported);
    CHECK(blocked.closure.failureReason.find("frozen dependency") != std::string::npos);
}

TEST_CASE("P3 freeze closure includes automation and scalar modulation dependencies") {
    Project project = makeProject();
    Track& target = trackById(project, "track.target");
    target.deviceIds.push_back("device.target.filter");
    Device filter;
    filter.id = "device.target.filter";
    filter.kind = "filter";
    filter.parameters["cutoff"] = 1200.0;
    project.devices.push_back(filter);

    Automation lane;
    lane.id = "automation.cutoff";
    lane.target = {"device.target.filter", "cutoff"};
    lane.interpolation = "step";
    lane.points.push_back({MusicalTime{1, 1}, 900.0, {}});
    project.automation.push_back(lane);
    project.modulations.push_back({"mod.cutoff", "device.target",
                                   {"device.target.filter", "cutoff"}, 0.25, true,
                                   "linear", {}, "out"});

    const auto inputs = candidate(project);
    REQUIRE(inputs.closure.supported);
    CHECK(containsAddress(inputs.closure.blockedLiveParameterAddresses,
                          ParameterAddress{"device.target.filter", "cutoff"}));
    Project automated = project;
    automated.automation.front().points.front().value = 800.0;
    CHECK(candidate(automated).dependencyHash != inputs.dependencyHash);
    Project modulated = project;
    modulated.modulations.front().amount = 0.5;
    CHECK(candidate(modulated).dependencyHash != inputs.dependencyHash);
}

TEST_CASE("P3 original-source policy query covers rate, seed, end, and explicit force") {
    Project project = makeProject();
    CHECK_FALSE(requiresOriginalFreezeSources(project, 44100, 999, 50, true));

    TrackFreeze binding;
    binding.sampleRate = 48000;
    binding.seed = 17;
    binding.programEndFrame = 100;
    trackById(project, "track.target").preFaderFreeze = binding;

    CHECK_FALSE(requiresOriginalFreezeSources(project, 48000, 17, std::nullopt));
    CHECK(requiresOriginalFreezeSources(project, 44100, 17, std::nullopt));
    CHECK(requiresOriginalFreezeSources(project, 48000, 18, std::nullopt));
    CHECK(requiresOriginalFreezeSources(project, 48000, 17, 99));
    CHECK_FALSE(requiresOriginalFreezeSources(project, 48000, 17, 100));
    CHECK(requiresOriginalFreezeSources(project, 48000, 17, 100, true));
}
