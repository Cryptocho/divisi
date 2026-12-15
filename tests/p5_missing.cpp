#include <doctest/doctest.h>

#include <divisi/external.hpp>
#include <divisi/freeze.hpp>
#include <divisi/model.hpp>

#include "p5_fixture.hpp"

#include <string>
#include <vector>

namespace {

divisi::Project missingDeviceProject() {
    divisi::Project project;
    project.id = "p5.missing.roundtrip";
    project.name = "缺失设备离线检查";
    project.sampleRate = 48'000;

    divisi::Track lead;
    lead.id = "track.lead";
    lead.name = "主旋律";
    lead.kind = divisi::TrackKind::instrument;
    lead.order = 0;
    lead.deviceIds = {"device.pre", "device.external", "device.post"};
    project.tracks.push_back(lead);

    divisi::Track master;
    master.id = "track.master";
    master.name = "主控";
    master.kind = divisi::TrackKind::master;
    master.order = 1;
    project.tracks.push_back(master);

    divisi::Device pre;
    pre.id = "device.pre";
    pre.kind = "filter";
    pre.parameters.emplace("cutoff_hz", 8'800.0);
    project.devices.push_back(pre);

    divisi::Device external;
    external.id = "device.external";
    external.kind = "external";
    external.algorithmVersion = 1;
    external.parameters.emplace("gain", 0.375);
    divisi::ExternalBinding binding;
    binding.format = "clap";
    binding.classId = "org.divisi.synthetic.inert";
    binding.version = "2.1.0";
    binding.moduleFingerprint = std::string(64, 'a');
    binding.role = divisi::ExternalDeviceRole::effect;
    binding.parameters.push_back({"gain", "输出电平", 0.0, 1.0, 0.5, "%", true});
    binding.stateHash = std::string(64, 'b');
    binding.latencyFrames = 32;
    binding.fallbackPolicy = divisi::ExternalFallbackPolicy::frozenOnly;
    external.external = binding;
    project.devices.push_back(external);

    divisi::Device post;
    post.id = "device.post";
    post.kind = "gain";
    post.parameters.emplace("gain_db", -1.5);
    project.devices.push_back(post);
    return project;
}

} // namespace

TEST_CASE("P5 missing device: snapshots preserve inert identity, state reference, order, and values") {
    const divisi::Project original = missingDeviceProject();
    CHECK(original.schemaVersion == divisi::currentSchemaVersion);
    CHECK(divisi::snapshotSchemaVersion(original) == 3);

    const std::string encoded = divisi::encodeProject(original);
    const divisi::Project restored = divisi::decodeProject(encoded);
    REQUIRE(restored.tracks.size() == 2);
    REQUIRE(restored.devices.size() == 3);
    CHECK(restored.schemaVersion == divisi::currentSchemaVersion);
    CHECK(divisi::snapshotSchemaVersion(restored) == 3);
    CHECK(restored.tracks[0].deviceIds ==
          std::vector<std::string>{"device.pre", "device.external", "device.post"});
    const divisi::Device* pre = divisi::findDevice(restored, "device.pre");
    const divisi::Device* external = divisi::findDevice(restored, "device.external");
    const divisi::Device* post = divisi::findDevice(restored, "device.post");
    REQUIRE_MESSAGE(pre != nullptr, "snapshot lost device.pre");
    REQUIRE_MESSAGE(external != nullptr, "snapshot lost device.external");
    REQUIRE_MESSAGE(post != nullptr, "snapshot lost device.post");
    CHECK(pre->parameters.at("cutoff_hz") == doctest::Approx(8'800.0));
    CHECK(external->parameters.at("gain") == doctest::Approx(0.375));
    CHECK(post->parameters.at("gain_db") == doctest::Approx(-1.5));
    REQUIRE_MESSAGE(external->external.has_value(), "external binding was not restored");
    CHECK(external->external->format == "clap");
    CHECK(external->external->classId == "org.divisi.synthetic.inert");
    CHECK(external->external->version == "2.1.0");
    CHECK(external->external->fallbackPolicy == divisi::ExternalFallbackPolicy::frozenOnly);
    REQUIRE_MESSAGE(external->external->stateHash.has_value(), "external state reference was not restored");
    CHECK(*external->external->stateHash == std::string(64, 'b'));
    REQUIRE_MESSAGE(external->external->parameters.size() == 1, "external parameter descriptors were not restored");
    CHECK(external->external->parameters.front().key == "gain");
    CHECK(external->external->parameters.front().defaultValue == doctest::Approx(0.5));
}

TEST_CASE("P5 missing device: dependency inspection keeps every external instance unresolved") {
    divisi::Project project = missingDeviceProject();
    const divisi::ExternalDependencyInspection inspection = divisi::inspectExternalDependencies(project);
    REQUIRE(inspection.devices.size() == 1);
    CHECK(inspection.hasUnresolvedDevices());
    CHECK(inspection.devices.front().unresolved);
    CHECK(inspection.devices.front().deviceId == "device.external");
    CHECK(inspection.devices.front().trackIds == std::vector<std::string>{"track.lead"});
    CHECK(inspection.devices.front().currentFrozenTrackIds.empty());
    REQUIRE(inspection.tracks.size() == 1);
    CHECK(inspection.tracks.front().trackId == "track.lead");
    CHECK(inspection.tracks.front().externalDeviceIds == std::vector<std::string>{"device.external"});
    CHECK_FALSE(inspection.tracks.front().currentFreezeEligible);
    CHECK_FALSE(inspection.tracks.front().freezeReason.empty());
}

TEST_CASE("P5 missing device: current freeze eligibility is invalidated by parameter changes") {
    divisi::Project project = missingDeviceProject();
    const divisi::test::p5::SyntheticPcm pcm = divisi::test::p5::syntheticPcm();
    divisi::Asset frozenAsset;
    frozenAsset.id = "asset.freeze";
    frozenAsset.contentHash = pcm.contentHash;
    frozenAsset.mediaType = "audio/pcm;format=float32le";
    frozenAsset.uri = "assets/p5.missing.freeze";
    frozenAsset.sampleRate = divisi::test::p5::SyntheticPcm::sampleRate;
    frozenAsset.channels = divisi::test::p5::SyntheticPcm::channels;
    frozenAsset.frames = pcm.frames();
    project.assets.push_back(frozenAsset);

    const divisi::FreezeCandidateInputs inputs = divisi::computeFreezeCandidateInputs(project, "track.lead", 1, 11);
    REQUIRE_MESSAGE(inputs.closure.supported, inputs.closure.failureReason);
    REQUIRE_MESSAGE(!inputs.dependencyHash.empty(), "freeze fixture has no dependency digest");
    divisi::TrackFreeze freeze;
    freeze.schemaVersion = divisi::currentTrackFreezeSchemaVersion;
    freeze.algorithmVersion = 1;
    freeze.assetId = frozenAsset.id;
    freeze.contentHash = frozenAsset.contentHash;
    freeze.sourceRevision = "revision.p5.missing";
    freeze.dependencyHash = inputs.dependencyHash;
    freeze.sampleRate = project.sampleRate;
    freeze.seed = 11;
    freeze.programEndFrame = frozenAsset.frames;
    divisi::Track* lead = divisi::findTrack(project, "track.lead");
    REQUIRE_MESSAGE(lead != nullptr, "freeze fixture is missing track.lead");
    lead->preFaderFreeze = freeze;
    REQUIRE_MESSAGE(divisi::validate(project).ok(), "freeze fixture model metadata must be valid");

    auto inspection = divisi::inspectExternalDependencies(project);
    REQUIRE_MESSAGE(inspection.devices.size() == 1, "expected one unresolved external device");
    REQUIRE_MESSAGE(inspection.tracks.size() == 1, "expected one affected track");
    CHECK(inspection.tracks.front().freezeBindingCurrent);
    CHECK(inspection.tracks.front().currentFreezeEligible);
    CHECK(inspection.devices.front().currentFreezeBindingTrackIds == std::vector<std::string>{"track.lead"});
    CHECK(inspection.devices.front().currentFrozenTrackIds == std::vector<std::string>{"track.lead"});

    divisi::Device* external = divisi::findDevice(project, "device.external");
    REQUIRE_MESSAGE(external != nullptr, "freeze fixture is missing device.external");
    external->parameters["gain"] = 0.8;
    inspection = divisi::inspectExternalDependencies(project);
    CHECK_FALSE(inspection.tracks.front().currentFreezeEligible);
    CHECK(inspection.devices.front().currentFrozenTrackIds.empty());

    external->parameters["gain"] = 0.375;
    REQUIRE_MESSAGE(external->external.has_value(), "external fallback policy was not initialized");
    external->external->fallbackPolicy = divisi::ExternalFallbackPolicy::refuse;
    const divisi::FreezeCandidateInputs refusedInputs =
        divisi::computeFreezeCandidateInputs(project, "track.lead", 1, 11);
    REQUIRE_MESSAGE(refusedInputs.closure.supported, refusedInputs.closure.failureReason);
    REQUIRE_MESSAGE(!refusedInputs.dependencyHash.empty(), "refuse-policy freeze fixture has no dependency digest");
    lead->preFaderFreeze->dependencyHash = refusedInputs.dependencyHash;
    inspection = divisi::inspectExternalDependencies(project);
    CHECK(inspection.tracks.front().freezeBindingCurrent);
    CHECK_FALSE(inspection.tracks.front().currentFreezeEligible);
    CHECK(inspection.tracks.front().freezeReason == "external fallback policy refuses frozen-only use");
    CHECK(inspection.devices.front().currentFreezeBindingTrackIds == std::vector<std::string>{"track.lead"});
    CHECK(inspection.devices.front().currentFrozenTrackIds.empty());
}
