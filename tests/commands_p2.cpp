#include <divisi/commands.hpp>
#include <divisi/catalog.hpp>
#include <divisi/demo.hpp>
#include <divisi/model.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>

namespace {
using nlohmann::json;
using namespace divisi;

json musicalTime(std::int64_t numerator, std::int64_t denominator = 1) {
    return {{"numerator", numerator}, {"denominator", denominator}};
}

Project importedProject() {
    Project project;
    project.id = "p2.asset_fixture";
    project.name = "P2 asset fixture";
    Asset kick;
    kick.id = "asset.kick";
    kick.mediaType = "audio/wav";
    kick.sampleRate = 44100;
    kick.channels = 1;
    kick.frames = 1024;
    Asset snare;
    snare.id = "asset.snare";
    snare.mediaType = "audio/wav";
    snare.sampleRate = 44100;
    snare.channels = 1;
    snare.frames = 2048;
    project.assets = {kick, snare};
    return project;
}

json p2KitOps() {
    return json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.kit"}, {"name", "Kit"}, {"kind", "instrument"}}}},
        {{"op", "track.create"}, {"track", {{"id", "track.pad_bus"}, {"name", "Pad Bus"}, {"kind", "bus"}}}},
        {{"op", "track.create"}, {"track", {{"id", "track.sidechain"}, {"name", "Sidechain"}, {"kind", "audio"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.kit"}, {"kind", "drums"}, {"track_id", "track.kit"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.filter"}, {"kind", "filter"}, {"track_id", "track.kit"}}}},
        {{"op", "device.insert"}, {"device", {{"id", "device.lfo"}, {"kind", "lfo"}, {"track_id", "track.kit"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.delay"}, {"kind", "delay"}}}},
        {{"op", "device.chain.insert"}, {"track_id", "track.kit"}, {"device_id", "device.delay"}, {"index", 1}},
        {{"op", "device.asset.bind"}, {"device_id", "device.kit"}, {"asset_id", "asset.kick"}},
        {{"op", "device.asset.bind"}, {"device_id", "device.kit"}, {"asset_id", "asset.snare"}},
        {{"op", "pad.create"}, {"device_id", "device.kit"},
         {"pad", {{"id", "pad.kick"}, {"key", 36}, {"asset_id", "asset.kick"},
                  {"start_frame", 0}, {"end_frame", 512}, {"root_key", 36},
                  {"choke_group", "kick"}, {"output_track_id", "track.pad_bus"}}}},
        {{"op", "pad.slice"}, {"device_id", "device.kit"}, {"asset_id", "asset.snare"},
         {"slices", json::array({
             {{"id", "pad.snare.a"}, {"key", 38}, {"start_frame", 0}, {"end_frame", 1024}, {"root_key", 38}},
             {{"id", "pad.snare.b"}, {"key", 40}, {"start_frame", 1024}, {"end_frame", 2048}, {"root_key", 40}},
         })}},
        {{"op", "pad.update"}, {"device_id", "device.kit"}, {"pad_id", "pad.kick"},
         {"fields", {{"loop", true}, {"fade_in_frames", 12}, {"attack_ms", 2.0}, {"release_ms", 90.0}}}},
        {{"op", "pad.update"}, {"device_id", "device.kit"}, {"pad_id", "pad.snare.a"},
         {"fields", {{"choke_group", "snare"}, {"output_track_id", "track.pad_bus"}}}},
        {{"op", "pad.reorder"}, {"device_id", "device.kit"},
         {"pad_ids", json::array({"pad.snare.b", "pad.kick", "pad.snare.a"})}},
        {{"op", "device.chain.move"}, {"track_id", "track.kit"}, {"device_id", "device.filter"}, {"index", 0}},
        {{"op", "device.sidechain.set"}, {"device_id", "device.filter"},
         {"source_track_id", "track.sidechain"}, {"pre_fader", true}},
        {{"op", "modulation.connect"}, {"id", "mod.lfo.filter"}, {"source", "device.lfo/out"},
         {"target", "device.filter/cutoff"}, {"depth", -2.0}, {"unit", "octave"}},
        {{"op", "modulation.update"}, {"id", "mod.lfo.filter"},
         {"fields", {{"source", "device.lfo/out"}, {"depth", -1.5}, {"unit", "octave"}, {"bipolar", false}}}},
        {{"op", "preset.apply"}, {"device_id", "device.filter"},
         {"preset", {{"name", "Bright"},
                     {"parameters", {{"cutoff", {{"value", 9000}, {"unit", "Hz"}}}}}}}},
        {{"op", "automation.create"}, {"automation", {{"id", "automation.cutoff"},
         {"target", "device.filter/cutoff"}, {"unit", "Hz"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 8000}}, {{"at", musicalTime(4)}, {"value", 12000}}})}}}},
    });
}

} // namespace

TEST_CASE("empty imported project builds a routed drum kit using stable asset and pad IDs") {
    const auto result = applyOperations(importedProject(), p2KitOps());
    REQUIRE(result.ok());
    const Project& project = *result.candidate;
    CHECK(validate(project).ok());
    const auto* kitTrack = findTrack(project, "track.kit");
    REQUIRE(kitTrack != nullptr);
    CHECK(kitTrack->deviceIds == std::vector<Id>({"device.filter", "device.kit", "device.delay", "device.lfo"}));
    const auto* kit = findDevice(project, "device.kit");
    REQUIRE(kit != nullptr);
    REQUIRE(kit->pads.size() == 3);
    CHECK(kit->pads[0].id == "pad.snare.b");
    CHECK(kit->pads[1].id == "pad.kick");
    CHECK(kit->pads[2].id == "pad.snare.a");
    CHECK(kit->assetIds == std::vector<Id>({"asset.kick", "asset.snare"}));
    CHECK(deviceAssetIdsNormalized(*kit));
    const auto kick = std::find_if(kit->pads.begin(), kit->pads.end(), [](const SamplePad& pad) { return pad.id == "pad.kick"; });
    REQUIRE(kick != kit->pads.end());
    CHECK(kick->loop);
    CHECK(kick->loopStartFrame == kick->startFrame);
    CHECK(kick->loopEndFrame == kick->endFrame);
    CHECK(kick->fadeInFrames == 12);
    CHECK(kick->outputTrackId == "track.pad_bus");
    CHECK(kick->chokeGroup == "kick");
    const auto* filter = findDevice(project, "device.filter");
    REQUIRE(filter != nullptr);
    CHECK(filter->sidechainTrackId == "track.sidechain");
    CHECK(filter->sidechainPreFader);
    CHECK(*findParameter(project, {"device.filter", "cutoff"}) == doctest::Approx(9000.0));
    REQUIRE(project.modulations.size() == 1);
    CHECK(project.modulations.front().sourceDeviceId == "device.lfo");
    CHECK(project.modulations.front().sourcePort == "out");
    CHECK(project.modulations.front().amount == doctest::Approx(-1.5));
    CHECK_FALSE(project.modulations.front().bipolar);
    REQUIRE(project.automation.size() == 1);
    CHECK(project.automation.front().points.size() == 2);
    const auto detached = applyOperations(project, json::array({
        {{"op", "device.chain.remove"}, {"track_id", "track.kit"}, {"device_id", "device.delay"}},
    }));
    REQUIRE(detached.ok());
    CHECK(findDevice(*detached.candidate, "device.delay") != nullptr);
    CHECK(findTrack(*detached.candidate, "track.kit")->deviceIds.size() == 3);

    const auto reopened = decodeProject(encodeProject(project));
    REQUIRE(validate(reopened).ok());
    const auto* reopenedKit = findDevice(reopened, "device.kit");
    REQUIRE(reopenedKit != nullptr);
    REQUIRE(reopenedKit->pads.size() == 3);
    CHECK(reopenedKit->pads[0].id == "pad.snare.b");
    CHECK(reopenedKit->pads[1].id == "pad.kick");
    CHECK(reopenedKit->pads[2].id == "pad.snare.a");
    CHECK(reopenedKit->assetIds == kit->assetIds);
}

TEST_CASE("pad asset dependencies, key collisions, ranges and pad bus cycles are atomic") {
    const auto original = applyOperations(importedProject(), p2KitOps());
    REQUIRE(original.ok());
    const Project before = *original.candidate;

    const auto unbind = applyOperations(before, json::array({
        {{"op", "device.asset.unbind"}, {"device_id", "device.kit"}, {"asset_id", "asset.kick"}},
    }));
    CHECK_FALSE(unbind.ok());
    REQUIRE(unbind.issues.size() == 1);
    CHECK(unbind.issues.front().code == "dependency_exists");
    CHECK(unbind.issues.front().opIndex == 0);
    CHECK(findDevice(before, "device.kit")->assetIds.size() == 2);

    const auto duplicateId = applyOperations(before, json::array({
        {{"op", "pad.create"}, {"device_id", "device.kit"},
         {"pad", {{"id", "pad.kick"}, {"key", 41}, {"asset_id", "asset.kick"}, {"start_frame", 0}, {"end_frame", 128}}}},
    }));
    CHECK_FALSE(duplicateId.ok());
    CHECK(duplicateId.issues.front().code == "duplicate_id");
    CHECK(findDevice(before, "device.kit")->pads.size() == 3);

    const auto unknownAsset = applyOperations(before, json::array({
        {{"op", "pad.create"}, {"device_id", "device.kit"},
         {"pad", {{"id", "pad.unknown_asset"}, {"key", 41}, {"asset_id", "asset.missing"}, {"start_frame", 0}, {"end_frame", 128}}}},
    }));
    CHECK_FALSE(unknownAsset.ok());
    CHECK(unknownAsset.issues.front().code == "invalid_reference");

    const auto removedAndUnbound = applyOperations(before, json::array({
        {{"op", "pad.remove"}, {"device_id", "device.kit"}, {"pad_id", "pad.kick"}},
        {{"op", "device.asset.unbind"}, {"device_id", "device.kit"}, {"asset_id", "asset.kick"}},
    }));
    REQUIRE(removedAndUnbound.ok());
    CHECK(findDevice(*removedAndUnbound.candidate, "device.kit")->assetIds == std::vector<Id>({"asset.snare"}));

    const auto duplicateKey = applyOperations(before, json::array({
        {{"op", "pad.create"}, {"device_id", "device.kit"},
         {"pad", {{"id", "pad.duplicate"}, {"key", 36}, {"asset_id", "asset.kick"}, {"start_frame", 0}, {"end_frame", 512}}}},
    }));
    CHECK_FALSE(duplicateKey.ok());
    CHECK(duplicateKey.issues.front().code == "duplicate_pad_key");
    CHECK(findDevice(before, "device.kit")->pads.size() == 3);

    const auto badFrame = applyOperations(before, json::array({
        {{"op", "pad.create"}, {"device_id", "device.kit"},
         {"pad", {{"id", "pad.out_of_bounds"}, {"key", 41}, {"asset_id", "asset.kick"}, {"start_frame", 900}, {"end_frame", 1100}}}},
    }));
    CHECK_FALSE(badFrame.ok());
    CHECK(badFrame.issues.front().code == "out_of_range");
    CHECK(badFrame.issues.front().opIndex == 0);

    const auto outOfRange = applyOperations(before, json::array({
        {{"op", "automation.point.set"}, {"automation_id", "automation.cutoff"}, {"at", musicalTime(0)}, {"value", 25000}, {"unit", "Hz"}},
    }));
    CHECK_FALSE(outOfRange.ok());
    CHECK(outOfRange.issues.front().code == "out_of_range");
    CHECK(outOfRange.issues.front().opIndex == 0);
    CHECK(findDevice(before, "device.filter")->parameters.at("cutoff") == doctest::Approx(9000.0));

    const auto readOnly = applyOperations(before, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.lfo_output"},
         {"target", "device.lfo/out"}, {"unit", "normalized"}, {"points", json::array()}}}},
    }));
    CHECK_FALSE(readOnly.ok());
    CHECK(readOnly.issues.front().code == "not_automatable");
    CHECK(before.automation.size() == 1);

    const auto dynamicControl = applyOperations(before, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.lfo_curve"},
         {"target", "device.lfo/curve_00"}, {"unit", "normalized"}}}},
    }));
    CHECK_FALSE(dynamicControl.ok());
    CHECK(dynamicControl.issues.front().code == "not_automatable");

    const auto correctEmptyLane = applyOperations(before, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.empty"},
         {"target", "device.filter/cutoff"}, {"unit", "Hz"}}}},
    }));
    REQUIRE(correctEmptyLane.ok());
    CHECK(correctEmptyLane.candidate->automation.size() == 2);

    const auto correctEmptyArray = applyOperations(before, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.empty_array"},
         {"target", "device.filter/cutoff"}, {"unit", "Hz"}, {"points", json::array()}}}},
    }));
    REQUIRE(correctEmptyArray.ok());
    CHECK(correctEmptyArray.candidate->automation.size() == 2);

    const auto wrongUnitAbsentPoints = applyOperations(before, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.bad_unit.absent"},
         {"target", "device.filter/cutoff"}, {"unit", "kHz"}}}},
    }));
    CHECK_FALSE(wrongUnitAbsentPoints.ok());
    CHECK(wrongUnitAbsentPoints.issues.front().code == "invalid_unit");
    CHECK(wrongUnitAbsentPoints.issues.front().opIndex == 0);

    const auto wrongUnitEmptyPoints = applyOperations(before, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.bad_unit.empty"},
         {"target", "device.filter/cutoff"}, {"unit", "kHz"}, {"points", json::array()}}}},
    }));
    CHECK_FALSE(wrongUnitEmptyPoints.ok());
    CHECK(wrongUnitEmptyPoints.issues.front().code == "invalid_unit");
    CHECK(wrongUnitEmptyPoints.issues.front().opIndex == 0);

    const auto wrongRemoveUnit = applyOperations(before, json::array({
        {{"op", "automation.point.remove"}, {"automation_id", "automation.cutoff"},
         {"at", musicalTime(0)}, {"unit", "kHz"}},
    }));
    CHECK_FALSE(wrongRemoveUnit.ok());
    CHECK(wrongRemoveUnit.issues.front().code == "invalid_unit");
    CHECK(before.automation.front().points.size() == 2);

    const auto correctRemoveUnit = applyOperations(before, json::array({
        {{"op", "automation.point.remove"}, {"automation_id", "automation.cutoff"},
         {"at", musicalTime(0)}, {"unit", "Hz"}},
    }));
    REQUIRE(correctRemoveUnit.ok());
    CHECK(correctRemoveUnit.candidate->automation.front().points.size() == 1);

    const auto cycle = applyOperations(importedProject(), json::array({
        {{"op", "track.create"}, {"track", {{"id", "bus.one"}, {"kind", "bus"}}}},
        {{"op", "track.create"}, {"track", {{"id", "bus.two"}, {"kind", "bus"}}}},
        {{"op", "track.update"}, {"track_id", "bus.one"}, {"fields", {{"output_id", "bus.two"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.bus_kit"}, {"kind", "drums"}, {"track_id", "bus.one"}}}},
        {{"op", "pad.create"}, {"device_id", "device.bus_kit"},
         {"pad", {{"id", "pad.bus_cycle"}, {"key", 36}, {"asset_id", "asset.kick"}, {"start_frame", 0}, {"end_frame", 512}, {"output_track_id", "bus.two"}}}},
        {{"op", "track.update"}, {"track_id", "bus.two"}, {"fields", {{"output_id", "bus.one"}}}},
    }));
    CHECK_FALSE(cycle.ok());
    REQUIRE(cycle.issues.size() == 1);
    CHECK(cycle.issues.front().code == "cyclic_routing");
    CHECK(cycle.issues.front().opIndex == 5);
    CHECK(importedProject().tracks.empty());
}

TEST_CASE("device kind edits, presets and asset unbinding use catalog validation") {
    Project project = importedProject();
    const auto created = applyOperations(project, json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.fx"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.fx"}, {"kind", "filter"}, {"track_id", "track.fx"}}}},
    }));
    REQUIRE(created.ok());
    const auto rejectedKind = applyOperations(*created.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.fx"}, {"kind", "gain"}},
    }));
    CHECK_FALSE(rejectedKind.ok());
    CHECK(rejectedKind.issues.front().code == "incompatible_parameters");

    const auto changed = applyOperations(*created.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.fx"}, {"kind", "gain"}, {"reset_parameters", true}},
        {{"op", "preset.apply"}, {"device_id", "device.fx"},
         {"preset", {{"name", "Trimmed"}, {"parameters", {{"gain_db", {{"value", -6.0}, {"unit", "dB"}}}}}}}},
        {{"op", "device.asset.bind"}, {"device_id", "device.fx"}, {"asset_id", "asset.kick"}},
        {{"op", "device.asset.unbind"}, {"device_id", "device.fx"}, {"asset_id", "asset.kick"}},
    }));
    REQUIRE(changed.ok());
    const auto* effect = findDevice(*changed.candidate, "device.fx");
    REQUIRE(effect != nullptr);
    CHECK(effect->kind == "gain");
    CHECK(effect->parameters.at("gain_db") == doctest::Approx(-6.0));
    CHECK(effect->assetIds.empty());
    const auto defaultPreset = applyOperations(*changed.candidate, json::array({
        {{"op", "preset.apply"}, {"device_id", "device.fx"}, {"preset", {{"preset_id", "default"}}}},
    }));
    REQUIRE(defaultPreset.ok());
    CHECK(findDevice(*defaultPreset.candidate, "device.fx")->parameters.at("gain_db") ==
          doctest::Approx(catalog_parameter("gain", "gain_db")->defaultValue));
    const auto unsupportedPreset = applyOperations(*changed.candidate, json::array({
        {{"op", "preset.apply"}, {"device_id", "device.fx"}, {"preset", {{"preset_id", "library.unknown"}}}},
    }));
    CHECK_FALSE(unsupportedPreset.ok());
    CHECK(unsupportedPreset.issues.front().code == "unsupported_preset");
}

TEST_CASE("device kind changes use the new kind default and preserve only compatible automation") {
    const auto created = applyOperations(importedProject(), json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.fx"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.fx"}, {"kind", "filter"}, {"track_id", "track.fx"}}}},
    }));
    REQUIRE(created.ok());

    const auto withCompatibleAutomation = applyOperations(*created.candidate, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.attack"},
         {"target", "device.fx/attack_ms"}, {"unit", "ms"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 2.0}},
                                 {{"at", musicalTime(4)}, {"value", 100.0}}})}}}},
    }));
    REQUIRE(withCompatibleAutomation.ok());
    const auto compatible = applyOperations(*withCompatibleAutomation.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.fx"},
         {"kind", "gain"}, {"reset_parameters", true}},
    }));
    REQUIRE(compatible.ok());
    const auto* changed = findDevice(*compatible.candidate, "device.fx");
    REQUIRE(changed != nullptr);
    CHECK(changed->algorithmVersion == 1);
    REQUIRE(compatible.candidate->automation.size() == 1);
    CHECK(compatible.candidate->automation.front().id == "automation.attack");
    CHECK(compatible.candidate->automation.front().target.key == "attack_ms");
    REQUIRE(compatible.candidate->automation.front().points.size() == 2);
    CHECK(compatible.candidate->automation.front().points[1].value == doctest::Approx(100.0));

    const auto withInvalidatedAutomation = applyOperations(*created.candidate, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.cutoff"},
         {"target", "device.fx/cutoff"}, {"unit", "Hz"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 12000.0}}})}}}},
    }));
    REQUIRE(withInvalidatedAutomation.ok());
    const auto rejected = applyOperations(*withInvalidatedAutomation.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.fx"},
         {"kind", "gain"}, {"reset_parameters", true}},
    }));
    CHECK_FALSE(rejected.ok());
    REQUIRE(rejected.issues.size() == 1);
    CHECK(rejected.issues.front().code == "dependency_exists");
    CHECK(rejected.issues.front().message.find("automation.cutoff") != std::string::npos);
    CHECK(rejected.issues.front().message.find("cutoff") != std::string::npos);

    const auto withOutOfRangeAutomation = applyOperations(*created.candidate, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.attack.range"},
         {"target", "device.fx/attack_ms"}, {"unit", "ms"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 300.0}}})}}}},
    }));
    REQUIRE(withOutOfRangeAutomation.ok());
    const auto rejectedRange = applyOperations(*withOutOfRangeAutomation.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.fx"},
         {"kind", "compressor"}, {"reset_parameters", true}},
    }));
    CHECK_FALSE(rejectedRange.ok());
    REQUIRE(rejectedRange.issues.size() == 1);
    CHECK(rejectedRange.issues.front().code == "dependency_exists");
    CHECK(rejectedRange.issues.front().message.find("point 0") != std::string::npos);

    const auto changedToSynth = applyOperations(*created.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.fx"},
         {"kind", "synth"}, {"reset_parameters", true}},
    }));
    REQUIRE(changedToSynth.ok());
    CHECK(findDevice(*changedToSynth.candidate, "device.fx")->algorithmVersion == 2);
    const auto changedBack = applyOperations(*changedToSynth.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.fx"},
         {"kind", "filter"}, {"reset_parameters", true}},
    }));
    REQUIRE(changedBack.ok());
    CHECK(findDevice(*changedBack.candidate, "device.fx")->algorithmVersion == 1);

    const auto legacySynth = applyOperations(importedProject(), json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.synth"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.legacy"}, {"kind", "synth"},
         {"track_id", "track.synth"}, {"algorithm_version", 1}}}},
    }));
    REQUIRE(legacySynth.ok());
    const auto selfChange = applyOperations(*legacySynth.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.legacy"},
         {"kind", "synth"}, {"reset_parameters", true}},
    }));
    REQUIRE(selfChange.ok());
    CHECK(findDevice(*selfChange.candidate, "device.legacy")->algorithmVersion == 1);
}

TEST_CASE("removing a pad output bus returns routed pads to their owning track") {
    const auto created = applyOperations(importedProject(), json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.kit"}, {"kind", "instrument"}}}},
        {{"op", "track.create"}, {"track", {{"id", "track.pad_bus"}, {"kind", "bus"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.kit"}, {"kind", "drums"}, {"track_id", "track.kit"}}}},
        {{"op", "device.asset.bind"}, {"device_id", "device.kit"}, {"asset_id", "asset.kick"}},
        {{"op", "pad.create"}, {"device_id", "device.kit"},
         {"pad", {{"id", "pad.kick"}, {"key", 36}, {"asset_id", "asset.kick"},
                  {"start_frame", 0}, {"end_frame", 512}, {"output_track_id", "track.pad_bus"}}}},
    }));
    REQUIRE(created.ok());
    Project before = *created.candidate;
    auto* sourcePad = findDevice(before, "device.kit");
    REQUIRE(sourcePad != nullptr);
    sourcePad->pads.front().extensions.rawValues["outputTrackId"] = R"("track.pad_bus")";
    sourcePad->pads.front().extensions.rawValues["output_track_id"] = R"("track.pad_bus")";
    const auto removed = applyOperations(before, json::array({
        {{"op", "track.remove"}, {"track_id", "track.pad_bus"}},
    }));
    REQUIRE(removed.ok());
    const auto* kit = findDevice(*removed.candidate, "device.kit");
    REQUIRE(kit != nullptr);
    REQUIRE(kit->pads.size() == 1);
    CHECK(kit->pads.front().outputTrackId.empty());
    CHECK_FALSE(kit->pads.front().extensions.rawValues.contains("outputTrackId"));
    CHECK_FALSE(kit->pads.front().extensions.rawValues.contains("output_track_id"));
    CHECK(validate(*removed.candidate).ok());
}

TEST_CASE("track removal clears inbound routes and device dependencies without losing unrelated state") {
    const auto created = applyOperations(importedProject(), json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.owner"}, {"kind", "bus"}}}},
        {{"op", "track.create"}, {"track", {{"id", "track.source"}, {"kind", "instrument"}}}},
        {{"op", "track.create"}, {"track", {{"id", "track.survivor"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.dead"}, {"kind", "synth"}, {"track_id", "track.owner"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.control"}, {"kind", "synth"}, {"track_id", "track.source"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.drums"}, {"kind", "drums"}, {"track_id", "track.source"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.filter"}, {"kind", "filter"}, {"track_id", "track.survivor"}}}},
        {{"op", "device.asset.bind"}, {"device_id", "device.drums"}, {"asset_id", "asset.kick"}},
        {{"op", "pad.create"}, {"device_id", "device.drums"},
         {"pad", {{"id", "pad.owner_bus"}, {"key", 36}, {"asset_id", "asset.kick"},
                  {"start_frame", 0}, {"end_frame", 512}, {"output_track_id", "track.owner"}}}},
        {{"op", "track.update"}, {"track_id", "track.source"}, {"fields", {{"output_id", "track.owner"}}}},
        {{"op", "routing.send.add"}, {"track_id", "track.source"}, {"id", "send.owner"},
         {"target_track_id", "track.owner"}},
        {{"op", "device.sidechain.set"}, {"device_id", "device.filter"}, {"source_track_id", "track.owner"}},
        {{"op", "automation.create"}, {"automation", {{"id", "automation.dead"},
         {"target", "device.dead/macro1"}, {"unit", "normalized"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 0.5}}})}}}},
        {{"op", "automation.create"}, {"automation", {{"id", "automation.keep"},
         {"target", "device.filter/cutoff"}, {"unit", "Hz"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 8000}}})}}}},
        {{"op", "modulation.connect"}, {"id", "mod.into_dead"}, {"source", "device.control/lfo1"},
         {"target", "device.dead/macro1"}, {"depth", 0.25}, {"unit", "normalized"}},
        {{"op", "modulation.connect"}, {"id", "mod.out_of_dead"}, {"source", "device.dead/lfo1"},
         {"target", "device.filter/cutoff"}, {"depth", -0.5}, {"unit", "octave"}},
        {{"op", "modulation.connect"}, {"id", "mod.keep"}, {"source", "device.control/lfo1"},
         {"target", "device.filter/cutoff"}, {"depth", 0.25}, {"unit", "octave"}},
        {{"op", "clip.create"}, {"clip", {{"id", "clip.owner"}, {"track_id", "track.owner"},
         {"start", musicalTime(0)}, {"length", musicalTime(4)}, {"asset_id", "asset.kick"}}}},
    }));
    REQUIRE(created.ok());

    Project before = *created.candidate;
    auto* drums = findDevice(before, "device.drums");
    REQUIRE(drums != nullptr);
    drums->pads.front().extensions.rawValues["output_track_id"] = R"("track.owner")";
    drums->pads.front().extensions.rawValues["outputTrackId"] = R"("track.owner")";
    drums->pads.front().extensions.rawValues["vendor_pad"] = R"({"retain":true})";
    findTrack(before, "track.source")->extensions.rawValues["vendor_track"] = R"("retain")";

    Project sharedDevice = before;
    findTrack(sharedDevice, "track.survivor")->deviceIds.push_back("device.dead");
    const auto rejectedSharedOwner = applyOperations(sharedDevice, json::array({
        {{"op", "track.delete"}, {"trackId", "track.owner"}, {"future_field", "ignored"}},
    }));
    CHECK_FALSE(rejectedSharedOwner.ok());
    REQUIRE(rejectedSharedOwner.issues.size() == 1);
    CHECK(rejectedSharedOwner.issues.front().code == "shared_device");
    CHECK(findDevice(sharedDevice, "device.dead") != nullptr);

    const auto removed = applyOperations(before, json::array({
        {{"op", "track.delete"}, {"trackId", "track.owner"}, {"future_field", "ignored"}},
    }));
    REQUIRE(removed.ok());
    const Project& result = *removed.candidate;
    CHECK(findTrack(result, "track.owner") == nullptr);
    CHECK(findDevice(result, "device.dead") == nullptr);
    CHECK(result.clips.empty());
    const auto* source = findTrack(result, "track.source");
    REQUIRE(source != nullptr);
    CHECK(source->outputId.empty());
    CHECK(source->sends.empty());
    CHECK(source->extensions.rawValues.at("vendor_track") == R"("retain")");
    const auto* filter = findDevice(result, "device.filter");
    REQUIRE(filter != nullptr);
    CHECK(filter->sidechainTrackId.empty());
    REQUIRE(result.automation.size() == 1);
    CHECK(result.automation.front().id == "automation.keep");
    REQUIRE(result.modulations.size() == 1);
    CHECK(result.modulations.front().id == "mod.keep");
    const auto* survivingDrums = findDevice(result, "device.drums");
    REQUIRE(survivingDrums != nullptr);
    REQUIRE(survivingDrums->pads.size() == 1);
    CHECK(survivingDrums->pads.front().outputTrackId.empty());
    CHECK_FALSE(survivingDrums->pads.front().extensions.rawValues.contains("output_track_id"));
    CHECK_FALSE(survivingDrums->pads.front().extensions.rawValues.contains("outputTrackId"));
    CHECK(survivingDrums->pads.front().extensions.rawValues.at("vendor_pad") == R"({"retain":true})");
    CHECK(validate(result).ok());
}

TEST_CASE("device removal clears all chain and modulation dependencies") {
    const auto created = applyOperations(importedProject(), json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.main"}, {"kind", "instrument"}}}},
        {{"op", "track.create"}, {"track", {{"id", "track.other"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.source"}, {"kind", "synth"}, {"track_id", "track.main"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.removed"}, {"kind", "synth"}, {"track_id", "track.main"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.filter"}, {"kind", "filter"}, {"track_id", "track.other"}}}},
        {{"op", "automation.create"}, {"automation", {{"id", "automation.removed"},
         {"target", "device.removed/macro1"}, {"unit", "normalized"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 0.5}}})}}}},
        {{"op", "automation.create"}, {"automation", {{"id", "automation.keep"},
         {"target", "device.filter/cutoff"}, {"unit", "Hz"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 8000}}})}}}},
        {{"op", "modulation.connect"}, {"id", "mod.into_removed"}, {"source", "device.source/lfo1"},
         {"target", "device.removed/macro1"}, {"depth", 0.25}, {"unit", "normalized"}},
        {{"op", "modulation.connect"}, {"id", "mod.out_of_removed"}, {"source", "device.removed/lfo1"},
         {"target", "device.filter/cutoff"}, {"depth", -0.5}, {"unit", "octave"}},
        {{"op", "modulation.connect"}, {"id", "mod.keep"}, {"source", "device.source/lfo1"},
         {"target", "device.filter/cutoff"}, {"depth", 0.25}, {"unit", "octave"}},
    }));
    REQUIRE(created.ok());

    Project sharedDevice = *created.candidate;
    findTrack(sharedDevice, "track.other")->deviceIds.push_back("device.removed");
    const auto removed = applyOperations(sharedDevice, json::array({
        {{"op", "device.remove"}, {"id", "device.removed"}, {"future_field", "ignored"}},
    }));
    REQUIRE(removed.ok());
    CHECK(findDevice(*removed.candidate, "device.removed") == nullptr);
    CHECK(findTrack(*removed.candidate, "track.main")->deviceIds == std::vector<Id>({"device.source"}));
    CHECK(findTrack(*removed.candidate, "track.other")->deviceIds == std::vector<Id>({"device.filter"}));
    REQUIRE(removed.candidate->automation.size() == 1);
    CHECK(removed.candidate->automation.front().id == "automation.keep");
    REQUIRE(removed.candidate->modulations.size() == 1);
    CHECK(removed.candidate->modulations.front().id == "mod.keep");
    CHECK(validate(*removed.candidate).ok());
}

TEST_CASE("device kind changes reject unsupported modulation targets and sidechains") {
    const auto created = applyOperations(importedProject(), json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.main"}, {"kind", "instrument"}}}},
        {{"op", "track.create"}, {"track", {{"id", "track.side"}, {"kind", "audio"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.envelope"}, {"kind", "envelope"}, {"track_id", "track.main"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.source"}, {"kind", "lfo"}, {"track_id", "track.main"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.compressor"}, {"kind", "compressor"}, {"track_id", "track.main"}}}},
        {{"op", "device.sidechain.set"}, {"device_id", "device.compressor"}, {"source_track_id", "track.side"}},
    }));
    REQUIRE(created.ok());

    Project withReadOnlyTarget = *created.candidate;
    Modulation modulation;
    modulation.id = "mod.read_only_target";
    modulation.sourceDeviceId = "device.source";
    modulation.sourcePort = "out";
    modulation.target = {"device.envelope", "out"};
    withReadOnlyTarget.modulations.push_back(modulation);
    const auto readOnlyTarget = applyOperations(withReadOnlyTarget, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.envelope"},
         {"kind", "lfo"}, {"reset_parameters", true}},
    }));
    CHECK_FALSE(readOnlyTarget.ok());
    REQUIRE(readOnlyTarget.issues.size() == 1);
    CHECK(readOnlyTarget.issues.front().code == "dependency_exists");
    CHECK(readOnlyTarget.issues.front().message.find("modulation target") != std::string::npos);

    for (const auto kind : {"modular", "mastering"}) {
        const auto incompatible = applyOperations(*created.candidate, json::array({
            {{"op", "device.kind.set"}, {"device_id", "device.compressor"},
             {"kind", kind}, {"reset_parameters", true}},
        }));
        CHECK_FALSE(incompatible.ok());
        REQUIRE(incompatible.issues.size() == 1);
        CHECK(incompatible.issues.front().code == "dependency_exists");
        CHECK(incompatible.issues.front().message.find("sidechain") != std::string::npos);

        const auto setSidechain = applyOperations(importedProject(), json::array({
            {{"op", "track.create"}, {"track", {{"id", "track.main"}, {"kind", "instrument"}}}},
            {{"op", "track.create"}, {"track", {{"id", "track.side"}, {"kind", "audio"}}}},
            {{"op", "device.create"}, {"device", {{"id", "device.target"}, {"kind", kind}, {"track_id", "track.main"}}}},
            {{"op", "device.sidechain.set"}, {"device_id", "device.target"}, {"source_track_id", "track.side"}},
        }));
        CHECK_FALSE(setSidechain.ok());
        REQUIRE(setSidechain.issues.size() == 1);
        CHECK(setSidechain.issues.front().code == "unsupported_sidechain_kind");
    }
}

TEST_CASE("global modulation source ports are preserved; per-note sources are not graph ports") {
    const auto start = applyOperations(importedProject(), json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.synth"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.synth"}, {"kind", "synth"}, {"track_id", "track.synth"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.filter"}, {"kind", "filter"}, {"track_id", "track.synth"}}}},
        {{"op", "modulation.connect"}, {"id", "mod.synth.lfo"}, {"source", "device.synth/lfo1"},
         {"target", "device.filter/cutoff"}, {"depth", -1.0}, {"unit", "octave"}},
    }));
    REQUIRE(start.ok());
    CHECK(start.candidate->modulations.front().sourcePort == "lfo1");
    const auto invalidatedSource = applyOperations(*start.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.synth"},
         {"kind", "gain"}, {"reset_parameters", true}},
    }));
    CHECK_FALSE(invalidatedSource.ok());
    CHECK(invalidatedSource.issues.front().code == "dependency_exists");
    CHECK(invalidatedSource.issues.front().message.find("source port") != std::string::npos);

    const auto invalidatedTarget = applyOperations(*start.candidate, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.filter"},
         {"kind", "gain"}, {"reset_parameters", true}},
    }));
    CHECK_FALSE(invalidatedTarget.ok());
    CHECK(invalidatedTarget.issues.front().code == "dependency_exists");
    CHECK(invalidatedTarget.issues.front().message.find("modulation target") != std::string::npos);

    const auto invalid = applyOperations(*start.candidate, json::array({
        {{"op", "modulation.connect"}, {"id", "mod.synth.env"}, {"source", "device.synth/env1"},
         {"target", "device.filter/cutoff"}, {"depth", -1.0}, {"unit", "octave"}},
    }));
    CHECK_FALSE(invalid.ok());
    CHECK(invalid.issues.front().code == "capability_missing");

    const auto disconnected = applyOperations(*start.candidate, json::array({
        {{"op", "modulation.disconnect"}, {"id", "mod.synth.lfo"}},
    }));
    REQUIRE(disconnected.ok());
    CHECK(disconnected.candidate->modulations.empty());
}

TEST_CASE("commands materialize only touched catalog defaults on sparse legacy synths") {
    const Project demo = make_demo_project();
    const auto* oldKick = findDevice(demo, "demo.kick.synth");
    const auto* oldSnare = findDevice(demo, "demo.snare.synth");
    REQUIRE(oldKick != nullptr);
    REQUIRE(oldSnare != nullptr);
    CHECK_FALSE(oldKick->parameters.contains("macro1"));
    CHECK_FALSE(oldKick->parameters.contains("macro3"));
    CHECK_FALSE(oldSnare->parameters.contains("macro2"));

    const auto edited = applyOperations(demo, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.legacy.macro"},
         {"target", "demo.kick.synth/macro1"}, {"unit", "normalized"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 0.5}}, {{"at", musicalTime(4)}, {"value", 0.75}}})}}}},
        {{"op", "modulation.connect"}, {"id", "mod.legacy.macro"}, {"source", "demo.kick.synth/lfo1"},
         {"target", "demo.snare.synth/macro2"}, {"depth", 0.4}, {"unit", "normalized"}},
        {{"op", "parameter.set"}, {"target", "demo.kick.synth/macro3"}, {"value", 0.2}, {"unit", "normalized"}},
    }));
    REQUIRE(edited.ok());
    const auto* kick = findDevice(*edited.candidate, "demo.kick.synth");
    const auto* snare = findDevice(*edited.candidate, "demo.snare.synth");
    REQUIRE(kick != nullptr);
    REQUIRE(snare != nullptr);
    CHECK(kick->parameters.at("macro1") == doctest::Approx(0.5));
    CHECK(kick->parameters.at("macro3") == doctest::Approx(0.2));
    CHECK(snare->parameters.at("macro2") == doctest::Approx(0.5));
}

TEST_CASE("legacy synth child automation inherits only absent oscillator-two values") {
    const Project demo = make_demo_project();
    const auto* original = findDevice(demo, "demo.kick.synth");
    REQUIRE(original != nullptr);
    CHECK_FALSE(original->parameters.contains("osc2_unison"));
    CHECK_FALSE(original->parameters.contains("osc2_detune_cents"));
    CHECK_FALSE(original->parameters.contains("osc2_stereo_width"));

    const auto inherited = applyOperations(demo, json::array({
        {{"op", "automation.create"}, {"automation", {{"id", "automation.legacy.osc2_unison"},
         {"target", "demo.kick.synth/osc2_unison"}, {"unit", "voices"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 1}}})}}}},
        {{"op", "automation.create"}, {"automation", {{"id", "automation.legacy.osc2_detune"},
         {"target", "demo.kick.synth/osc2_detune_cents"}, {"unit", "cents"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 0}}})}}}},
        {{"op", "automation.create"}, {"automation", {{"id", "automation.legacy.osc2_width"},
         {"target", "demo.kick.synth/osc2_stereo_width"}, {"unit", "normalized"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 0}}})}}}},
    }));
    REQUIRE(inherited.ok());
    const auto* oldDevice = findDevice(*inherited.candidate, "demo.kick.synth");
    REQUIRE(oldDevice != nullptr);
    CHECK(oldDevice->parameters.at("osc2_unison") == doctest::Approx(oldDevice->parameters.at("unison")));
    CHECK(oldDevice->parameters.at("osc2_detune_cents") == doctest::Approx(oldDevice->parameters.at("detune_cents")));
    CHECK(oldDevice->parameters.at("osc2_stereo_width") == doctest::Approx(oldDevice->parameters.at("stereo_width")));
    CHECK(oldDevice->parameters.size() == original->parameters.size() + 3);

    Project empty;
    empty.id = "p2.full.synth";
    const auto full = applyOperations(empty, json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.full_synth"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.full_synth"}, {"kind", "synth"}, {"track_id", "track.full_synth"}}}},
        {{"op", "parameter.set"}, {"target", "device.full_synth/osc2_unison"}, {"value", 11}, {"unit", "voices"}},
        {{"op", "parameter.set"}, {"target", "device.full_synth/unison"}, {"value", 3}, {"unit", "voices"}},
        {{"op", "automation.create"}, {"automation", {{"id", "automation.full.osc2"},
         {"target", "device.full_synth/osc2_unison"}, {"unit", "voices"},
         {"points", json::array({{{"at", musicalTime(0)}, {"value", 11}}})}}}},
    }));
    REQUIRE(full.ok());
    CHECK(findDevice(*full.candidate, "device.full_synth")->parameters.at("osc2_unison") == doctest::Approx(11.0));
}

TEST_CASE("MIDI channel survives note add, update, copy and schema round-trip") {
    Project demo = make_demo_project();
    REQUIRE(!demo.patterns.empty());
    REQUIRE(!demo.patterns.front().notes.empty());
    const auto patternId = demo.patterns.front().id;
    const auto noteId = demo.patterns.front().notes.front().id;
    const auto updated = applyOperations(demo, json::array({
        {{"op", "note.update"}, {"pattern_id", patternId}, {"note_id", noteId}, {"scope", "shared"}, {"fields", {{"channel", 9}}}},
    }));
    REQUIRE(updated.ok());
    const auto* updatedPattern = findPattern(*updated.candidate, patternId);
    REQUIRE(updatedPattern != nullptr);
    const auto updatedNote = std::find_if(updatedPattern->notes.begin(), updatedPattern->notes.end(), [&](const Note& note) { return note.id == noteId; });
    REQUIRE(updatedNote != updatedPattern->notes.end());
    CHECK(updatedNote->channel == 9);

    const auto copied = applyOperations(*updated.candidate, json::array({
        {{"op", "note.copy"}, {"pattern_id", patternId}, {"note_id", noteId}, {"new_id", "note.channel_copy"}, {"scope", "shared"}},
    }));
    REQUIRE(copied.ok());
    const auto reopened = decodeProject(encodeProject(*copied.candidate));
    const auto* reopenedPattern = findPattern(reopened, patternId);
    REQUIRE(reopenedPattern != nullptr);
    const auto reopenedCopy = std::find_if(reopenedPattern->notes.begin(), reopenedPattern->notes.end(), [](const Note& note) { return note.id == "note.channel_copy"; });
    REQUIRE(reopenedCopy != reopenedPattern->notes.end());
    CHECK(reopenedCopy->channel == 9);

    const auto invalid = applyOperations(*updated.candidate, json::array({
        {{"op", "note.update"}, {"pattern_id", patternId}, {"note_id", noteId}, {"scope", "shared"}, {"fields", {{"channel", 16}}}},
    }));
    CHECK_FALSE(invalid.ok());
    CHECK(invalid.issues.front().code == "out_of_range");
    CHECK(invalid.issues.front().opIndex == 0);
}
