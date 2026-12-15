#include <divisi/external.hpp>
#include <divisi/freeze.hpp>
#include <divisi/history.hpp>
#include <divisi/model.hpp>

#include "p5_fixture.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <string>

TEST_CASE("P5 external binding snapshots are typed inert v3 only [p5_binding]") {
    using namespace divisi;
    Project project = test::p5::makeProject(true, false);
    const auto wire = toJson(project);
    REQUIRE(wire.at("schema_version") == 3);
    const auto& external = wire.at("devices").at(0).at("external");
    CHECK(external.at("format") == "synthetic");
    CHECK(external.at("class_id") == "divisi.p5.synthetic-effect");
    CHECK(external.at("version") == "fixture-1");
    CHECK(external.at("role") == "effect");
    CHECK(external.at("state_hash").get<std::string>().size() == 64);
    CHECK(external.at("parameters").at(0).at("key") == "wet");
    CHECK(external.at("parameters").at(0).at("default_value") == 0.5);
    CHECK_FALSE(external.contains("path"));
    CHECK_FALSE(external.contains("module_path"));

    const Project decoded = fromJson(wire);
    REQUIRE(decoded.devices.size() == 1);
    REQUIRE(decoded.devices[0].external);
    CHECK(*decoded.devices[0].external == *project.devices[0].external);
    CHECK(toJson(decoded) == wire);
    Project mixed = project;
    Device legacyOpaque;
    legacyOpaque.id = "device.p5.synthetic.opaque";
    legacyOpaque.kind = "synth";
    legacyOpaque.extensions.rawValues.emplace("external", R"({"opaque":"preserved in v3"})");
    mixed.devices.push_back(legacyOpaque);
    const auto mixedWire = toJson(mixed);
    REQUIRE(mixedWire.at("schema_version") == 3);
    const Project mixedDecoded = fromJson(mixedWire);
    const Device* opaqueDecoded = findDevice(mixedDecoded, legacyOpaque.id);
    REQUIRE(opaqueDecoded != nullptr);
    CHECK_FALSE(opaqueDecoded->external.has_value());
    CHECK(opaqueDecoded->extensions.rawValues.at("external") == R"({"opaque":"preserved in v3"})");
    CHECK(toJson(mixedDecoded) == mixedWire);


    auto wrongVersion = wire;
    wrongVersion["schema_version"] = 2;
    CHECK_THROWS_AS(static_cast<void>(fromJson(wrongVersion)), ModelError);
    auto frozenVersionDowngrade = toJson(test::p5::makeProject(true, true));
    frozenVersionDowngrade["schema_version"] = 2;
    CHECK_THROWS_AS(static_cast<void>(fromJson(frozenVersionDowngrade)), ModelError);


    auto pathAuthority = wire;
    pathAuthority["devices"][0]["external"]["module_path"] = "/tmp/not-a-module";
    CHECK_THROWS_AS(static_cast<void>(fromJson(pathAuthority)), ModelError);
    auto invalidFingerprint = wire;
    invalidFingerprint["devices"][0]["external"]["module_fingerprint"] = std::string(64, 'A');
    CHECK_THROWS_AS(static_cast<void>(fromJson(invalidFingerprint)), ModelError);
    auto unsafeClassId = wire;
    unsafeClassId["devices"][0]["external"]["class_id"] = "/tmp/not-an-identifier";
    CHECK_THROWS_AS(static_cast<void>(fromJson(unsafeClassId)), ModelError);
    auto invalidParameterKey = wire;
    invalidParameterKey["devices"][0]["external"]["parameters"][0]["key"] = "bad/key";
    CHECK_THROWS_AS(static_cast<void>(fromJson(invalidParameterKey)), ModelError);
    auto oversizedDescriptors = wire;
    const auto descriptor = oversizedDescriptors["devices"][0]["external"]["parameters"][0];
    for (std::size_t i = 1; i < maxExternalParameterDescriptors + 1; ++i)
        oversizedDescriptors["devices"][0]["external"]["parameters"].push_back(descriptor);
    CHECK_THROWS_AS(static_cast<void>(fromJson(oversizedDescriptors)), ModelError);
    auto missingExternalBinding = wire;
    missingExternalBinding["devices"].push_back(
        nlohmann::json{{"algorithm_version", 1}, {"id", "device.p5.synthetic.unbound"},
                       {"kind", "external"}});
    CHECK_THROWS_AS(static_cast<void>(fromJson(missingExternalBinding)), ModelError);
    Project incompleteMixed = project;
    Device unbound;
    unbound.id = "device.p5.synthetic.unbound";
    unbound.kind = "external";
    incompleteMixed.devices.push_back(unbound);
    CHECK_THROWS_AS(static_cast<void>(toJson(incompleteMixed)), ModelError);
    const auto noStateWire = toJson(test::p5::makeProject(false, false));
    CHECK_FALSE(noStateWire.at("devices").at(0).at("external").contains("state_hash"));
    CHECK(fromJson(noStateWire).devices[0].external->stateHash == std::nullopt);


    Project legacyV1;
    legacyV1.id = "project.p5.legacy.v1";
    Device legacyV1Device;
    legacyV1Device.id = "device.p5.legacy.future";
    legacyV1Device.kind = "gain";
    legacyV1Device.extensions.rawValues.emplace("external", R"({"future_field":1})");
    legacyV1.devices.push_back(legacyV1Device);
    const std::string v1Bytes = encodeProject(legacyV1);
    CHECK(snapshotSchemaVersion(legacyV1) == 1);
    CHECK(encodeProject(fromJson(nlohmann::json::parse(v1Bytes))) == v1Bytes);

    const auto pcm = test::p5::syntheticPcm();
    Project legacyV2;
    legacyV2.id = "project.p5.legacy.v2";
    legacyV2.sampleRate = test::p5::SyntheticPcm::sampleRate;
    Track source;
    source.id = "track.p5.legacy.audio";
    source.name = "Synthetic Legacy Freeze Source";
    source.kind = TrackKind::audio;
    source.outputId = "track.p5.legacy.master";
    Track master;
    master.id = "track.p5.legacy.master";
    master.name = "Synthetic Legacy Master";
    master.kind = TrackKind::master;
    Asset frozenAsset;
    frozenAsset.id = "asset.p5.legacy.freeze";
    frozenAsset.contentHash = pcm.contentHash;
    frozenAsset.mediaType = "audio/pcm;format=float32le";
    frozenAsset.uri = "assets/p5.legacy.freeze";
    frozenAsset.sampleRate = test::p5::SyntheticPcm::sampleRate;
    frozenAsset.channels = test::p5::SyntheticPcm::channels;
    frozenAsset.frames = pcm.frames();
    TrackFreeze legacyFreeze;
    legacyFreeze.schemaVersion = legacyTrackFreezeSchemaVersion;
    legacyFreeze.assetId = frozenAsset.id;
    legacyFreeze.contentHash = pcm.contentHash;
    legacyFreeze.sourceRevision = "revision.p5.legacy";
    legacyFreeze.dependencyHash = test::p5::sha256("synthetic legacy dependency identity");
    legacyFreeze.sampleRate = test::p5::SyntheticPcm::sampleRate;
    legacyFreeze.programEndFrame = pcm.frames();
    source.preFaderFreeze = legacyFreeze;
    legacyV2.tracks = {source, master};
    legacyV2.assets.push_back(frozenAsset);
    Device legacyV2Device;
    legacyV2Device.id = "device.p5.legacy.future";
    legacyV2Device.kind = "gain";
    legacyV2Device.extensions.rawValues.emplace("external", R"({"future_field":2})");
    legacyV2.devices.push_back(legacyV2Device);
    const std::string v2Bytes = encodeProject(legacyV2);
    CHECK(snapshotSchemaVersion(legacyV2) == 2);
    CHECK(encodeProject(fromJson(nlohmann::json::parse(v2Bytes))) == v2Bytes);
}

TEST_CASE("P5 external bindings invalidate freeze identity and remain atomic in history [p5_binding]") {
    using namespace divisi;
    const std::string trackId = "track.p5.synthetic.audio";
    const std::string deviceId = "device.p5.synthetic.effect";
    const Project frozen = test::p5::makeProject(true, true);
    const ExternalDependencyInspection inspection = inspectExternalDependencies(frozen);
    REQUIRE(inspection.devices.size() == 1);
    REQUIRE(inspection.tracks.size() == 1);
    CHECK(inspection.devices[0].deviceId == deviceId);
    CHECK(inspection.devices[0].unresolved);
    CHECK(inspection.devices[0].currentFreezeBindingTrackIds == std::vector<std::string>{trackId});
    CHECK(inspection.devices[0].currentFrozenTrackIds.empty());
    CHECK(inspection.tracks[0].freezeBindingCurrent);
    CHECK_FALSE(inspection.tracks[0].currentFreezeEligible);
    CHECK(inspection.tracks[0].freezeReason.find("refuses") != std::string::npos);
    CHECK(inspection.hasUnresolvedDevices());

    Project eligible = frozen;
    findDevice(eligible, deviceId)->external->fallbackPolicy = ExternalFallbackPolicy::frozenOnly;
    const FreezeCandidateInputs eligibleInputs = computeFreezeCandidateInputs(eligible, trackId, 1, 0);
    REQUIRE(eligibleInputs.closure.supported);
    findTrack(eligible, trackId)->preFaderFreeze->dependencyHash = eligibleInputs.dependencyHash;
    const ExternalDependencyInspection eligibleInspection = inspectExternalDependencies(eligible);
    REQUIRE(eligibleInspection.tracks.size() == 1);
    CHECK(eligibleInspection.tracks[0].freezeBindingCurrent);
    CHECK(eligibleInspection.tracks[0].currentFreezeEligible);
    CHECK(eligibleInspection.devices[0].currentFrozenTrackIds == std::vector<std::string>{trackId});

    Project mixedPolicy = eligible;
    Device secondExternal = *findDevice(mixedPolicy, deviceId);
    secondExternal.id = "device.p5.synthetic.second-effect";
    secondExternal.external->classId = "divisi.p5.synthetic-second-effect";
    secondExternal.external->fallbackPolicy = ExternalFallbackPolicy::refuse;
    mixedPolicy.devices.push_back(secondExternal);
    findTrack(mixedPolicy, trackId)->deviceIds.push_back(secondExternal.id);
    const FreezeCandidateInputs mixedInputs = computeFreezeCandidateInputs(mixedPolicy, trackId, 1, 0);
    REQUIRE(mixedInputs.closure.supported);
    findTrack(mixedPolicy, trackId)->preFaderFreeze->dependencyHash = mixedInputs.dependencyHash;
    const ExternalDependencyInspection mixedPolicyInspection = inspectExternalDependencies(mixedPolicy);
    REQUIRE(mixedPolicyInspection.tracks.size() == 1);
    CHECK(mixedPolicyInspection.tracks[0].freezeBindingCurrent);
    CHECK_FALSE(mixedPolicyInspection.tracks[0].currentFreezeEligible);
    CHECK(mixedPolicyInspection.devices[0].currentFrozenTrackIds.empty());

    Project parameterChanged = frozen;
    findDevice(parameterChanged, deviceId)->parameters["wet"] = 0.75;
    CHECK_FALSE(checkFreezeBinding(parameterChanged, trackId).current);
    CHECK_FALSE(inspectExternalDependencies(parameterChanged).tracks[0].currentFreezeEligible);

    Project metadataChanged = frozen;
    findDevice(metadataChanged, deviceId)->external->version = "fixture-2";
    CHECK_FALSE(checkFreezeBinding(metadataChanged, trackId).current);
    Project descriptorChanged = frozen;
    findDevice(descriptorChanged, deviceId)->external->parameters[0].maximum = 0.8;
    CHECK_FALSE(checkFreezeBinding(descriptorChanged, trackId).current);

    Project stateChanged = frozen;
    findDevice(stateChanged, deviceId)->external->stateHash =
        test::p5::sha256("different synthetic saved state bytes");
    CHECK_FALSE(checkFreezeBinding(stateChanged, trackId).current);

    const Project base = test::p5::makeProject(true, false);
    Project current = base;
    findDevice(current, deviceId)->external->stateHash =
        test::p5::sha256("synthetic concurrent state snapshot");
    Project candidate = base;
    findDevice(candidate, deviceId)->external->version = "fixture-candidate";
    const history::MergeResult merged = history::merge(base, current, candidate);
    REQUIRE(merged.conflicts.size() == 1);
    CHECK(merged.conflicts[0].selector.entity == history::ChangeEntity::device);
    CHECK(merged.conflicts[0].selector.id == deviceId);
    CHECK(merged.conflicts[0].selector.field == "$extensions");
    CHECK(merged.conflicts[0].selector.key == "external");
    CHECK(merged.applied.empty());
    CHECK(merged.errors.empty());
}
