#include <divisi/commands.hpp>
#include <divisi/demo.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>

namespace {
using nlohmann::json;
using namespace divisi;

Project blankProject() {
    Project project;
    project.id = "project.blank";
    project.name = "Blank";
    return project;
}

json rational(std::int64_t n, std::int64_t d = 1) {
    return {{"numerator", n}, {"denominator", d}};
}

OperationResult makeBlankArrangement() {
    const auto ops = json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.lead"}, {"name", "Lead"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.lead"}, {"kind", "synth"}, {"track_id", "track.lead"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.filter"}, {"kind", "filter"}, {"track_id", "track.lead"}}}},
        {{"op", "pattern.create"}, {"pattern", {{"id", "pattern.phrase"}, {"name", "Phrase"}, {"loop_duration", rational(4)}}}},
        {{"op", "note.create"}, {"pattern_id", "pattern.phrase"}, {"scope", "shared"},
         {"note", {{"id", "note.hit"}, {"start", rational(0)}, {"length", rational(1, 2)}, {"pitch", 60}, {"velocity", 0.8}}}},
        {{"op", "clip.create"}, {"clip", {{"id", "clip.one"}, {"track_id", "track.lead"}, {"start", rational(0)}, {"length", rational(4)}, {"pattern_id", "pattern.phrase"}}}},
        {{"op", "clip.copy"}, {"clip_id", "clip.one"}, {"id", "clip.two"}, {"start", rational(4)}, {"scope", "shared"}},
    });
    return applyOperations(blankProject(), ops);
}

Project blankSamplerProject() {
    Project project = blankProject();
    Asset asset;
    asset.id = "asset.sample";
    asset.sampleRate = 48000;
    asset.channels = 1;
    asset.frames = 100;
    project.assets.push_back(asset);

    Track track;
    track.id = "track.sampler";
    track.name = "Sampler";
    track.kind = TrackKind::instrument;
    track.deviceIds = {"device.sampler"};
    project.tracks.push_back(track);

    Device device;
    device.id = "device.sampler";
    device.kind = "sampler";
    project.devices.push_back(device);
    return project;
}

} // namespace

TEST_CASE("deviceCatalog publishes real stable keys, physical units, and parameter ranges") {
    const auto catalog = deviceCatalog();
    REQUIRE(catalog.is_array());
    const auto filter = std::find_if(catalog.begin(), catalog.end(), [](const json& item) { return item.at("kind") == "filter"; });
    REQUIRE(filter != catalog.end());
    const auto cutoff = std::find_if(filter->at("parameters").begin(), filter->at("parameters").end(), [](const json& item) { return item.at("key") == "cutoff"; });
    REQUIRE(cutoff != filter->at("parameters").end());
    CHECK(cutoff->at("unit") == "Hz");
    CHECK(cutoff->at("min") == 10.0);
    CHECK(cutoff->at("max") == 20000.0);
    const auto synth = std::find_if(catalog.begin(), catalog.end(), [](const json& item) { return item.at("kind") == "synth"; });
    REQUIRE(synth != catalog.end());
    const auto detune = std::find_if(synth->at("parameters").begin(), synth->at("parameters").end(), [](const json& item) { return item.at("key") == "detune_cents"; });
    REQUIRE(detune != synth->at("parameters").end());
    CHECK(detune->at("unit") == "cents");
}

TEST_CASE("a blank Project can become a real editable arrangement in one stable-ID batch") {
    const auto result = makeBlankArrangement();
    REQUIRE(result.ok());
    const auto& project = *result.candidate;
    CHECK(validate(project).ok());
    REQUIRE(findTrack(project, "track.lead") != nullptr);
    REQUIRE(findTrack(project, "project.blank.master") != nullptr);
    REQUIRE(findDevice(project, "device.lead") != nullptr);
    REQUIRE(findPattern(project, "pattern.phrase") != nullptr);
    CHECK(findPattern(project, "pattern.phrase")->notes.size() == 1);
    REQUIRE(findClip(project, "clip.one") != nullptr);
    REQUIRE(findClip(project, "clip.two") != nullptr);
    CHECK(findClip(project, "clip.one")->patternId == findClip(project, "clip.two")->patternId);

    const auto moved = applyOperations(project, json::array({
        {{"op", "clip.move"}, {"clip_id", "clip.two"}, {"start", rational(8)}},
        {{"op", "clip.resize"}, {"clip_id", "clip.two"}, {"length", rational(8)}},
    }));
    REQUIRE(moved.ok());
    CHECK((findClip(*moved.candidate, "clip.two")->start == MusicalTime{8, 1}));
    CHECK((findClip(*moved.candidate, "clip.two")->length == MusicalTime{8, 1}));
}

TEST_CASE("A02 shared Pattern edits propagate; this-copy edits split and rebind atomically") {
    const auto initial = makeBlankArrangement();
    REQUIRE(initial.ok());
    const auto shared = applyOperations(*initial.candidate, json::array({
        {{"op", "note.update"}, {"pattern_id", "pattern.phrase"}, {"note_id", "note.hit"},
         {"scope", "shared"}, {"fields", {{"velocity", 0.6}, {"start", rational(1, 4)}}}},
    }));
    REQUIRE(shared.ok());
    CHECK(findClip(*shared.candidate, "clip.one")->patternId == findClip(*shared.candidate, "clip.two")->patternId);
    CHECK(findPattern(*shared.candidate, "pattern.phrase")->notes.front().velocity == doctest::Approx(0.6));

    const auto local = applyOperations(*shared.candidate, json::array({
        {{"op", "note.update"}, {"pattern_id", "pattern.phrase"}, {"note_id", "note.hit"},
         {"scope", "this_copy"}, {"clip_id", "clip.two"}, {"new_pattern_id", "pattern.clip_two"},
         {"fields", {{"velocity_midi", 32}, {"start", rational(1, 2)}}}},
    }));
    REQUIRE(local.ok());
    CHECK(findClip(*local.candidate, "clip.one")->patternId == "pattern.phrase");
    CHECK(findClip(*local.candidate, "clip.two")->patternId == "pattern.clip_two");
    CHECK(findPattern(*local.candidate, "pattern.phrase")->notes.front().velocity == doctest::Approx(0.6));
    const auto* localPattern = findPattern(*local.candidate, "pattern.clip_two");
    REQUIRE(localPattern != nullptr);
    REQUIRE(localPattern->notes.size() == 1);
    CHECK(localPattern->notes.front().id == "pattern.clip_two.note.hit");
    CHECK(localPattern->notes.front().velocity == doctest::Approx(32.0 / 127.0));
    CHECK((localPattern->notes.front().start == MusicalTime{1, 2}));
    CHECK(validate(*local.candidate).ok());
}

TEST_CASE("A09 invalid parameters and cyclic routing abort the entire batch with an operation index") {
    const auto initial = makeBlankArrangement();
    REQUIRE(initial.ok());
    const Project original = *initial.candidate;
    const double oldCutoff = *findParameter(original, {"device.filter", "cutoff"});

    const auto badParameterBatch = applyOperations(original, json::array({
        {{"op", "parameter.set"}, {"target", "device.filter/cutoff"}, {"value", 15000}, {"unit", "Hz"}},
        {{"op", "parameter.set"}, {"target", "device.filter/cutoff"}, {"value", 20001}, {"unit", "Hz"}},
    }));
    CHECK_FALSE(badParameterBatch.ok());
    CHECK_FALSE(badParameterBatch.candidate.has_value());
    REQUIRE(badParameterBatch.issues.size() == 1);
    CHECK(badParameterBatch.issues.front().code == "out_of_range");
    REQUIRE(badParameterBatch.issues.front().opIndex.has_value());
    CHECK(*badParameterBatch.issues.front().opIndex == 1);
    CHECK(*findParameter(original, {"device.filter", "cutoff"}) == oldCutoff);

    const auto cycle = applyOperations(original, json::array({
        {{"op", "routing.send.add"}, {"track_id", "track.lead"}, {"id", "send.lead.master"}, {"target_track_id", "project.blank.master"}},
        {{"op", "routing.send.add"}, {"track_id", "project.blank.master"}, {"id", "send.master.lead"}, {"target_track_id", "track.lead"}},
    }));
    CHECK_FALSE(cycle.ok());
    CHECK_FALSE(cycle.candidate.has_value());
    REQUIRE(cycle.issues.size() == 1);
    CHECK(cycle.issues.front().code == "cyclic_routing");
    REQUIRE(cycle.issues.front().opIndex.has_value());
    CHECK(*cycle.issues.front().opIndex == 1);
    CHECK(findTrack(original, "track.lead")->sends.empty());
    CHECK(findTrack(original, "project.blank.master")->sends.empty());
}

TEST_CASE("new synth device commands default to v2 and preserve explicit algorithm choices") {
    const auto result = applyOperations(blankProject(), json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.versions"}, {"name", "Versions"}, {"kind", "instrument"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.synth.default"}, {"kind", "synth"}, {"track_id", "track.versions"}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.synth.v1"}, {"kind", "synth"}, {"track_id", "track.versions"}, {"algorithm_version", 1}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.synth.v2"}, {"kind", "synth"}, {"track_id", "track.versions"}, {"algorithm_version", 2}}}},
        {{"op", "device.create"}, {"device", {{"id", "device.filter"}, {"kind", "filter"}, {"track_id", "track.versions"}}}},
    }));
    REQUIRE(result.ok());
    CHECK(findDevice(*result.candidate, "device.synth.default")->algorithmVersion == 2);
    CHECK(findDevice(*result.candidate, "device.synth.v1")->algorithmVersion == 1);
    CHECK(findDevice(*result.candidate, "device.synth.v2")->algorithmVersion == 2);
    CHECK(findDevice(*result.candidate, "device.filter")->algorithmVersion == 1);
}

TEST_CASE("demo synth factories opt into modern algorithm v2") {
    const Project demo = make_demo_project();
    REQUIRE(validate(demo).ok());
    REQUIRE(findDevice(demo, "demo.kick.synth") != nullptr);
    REQUIRE(findDevice(demo, "demo.snare.synth") != nullptr);
    REQUIRE(findDevice(demo, "demo.snare.filter") != nullptr);
    CHECK(findDevice(demo, "demo.kick.synth")->algorithmVersion == 2);
    CHECK(findDevice(demo, "demo.snare.synth")->algorithmVersion == 2);
    CHECK(findDevice(demo, "demo.snare.filter")->algorithmVersion == 1);
}

TEST_CASE("typed operation parsing accepts the SPEC modulation example and edits the real demo") {
    Project demo = make_demo_project();
    REQUIRE(validate(demo).ok());
    const auto result = applyOperations(demo, json::array({
        {{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"}, {"value", 10500}, {"unit", "Hz"}},
        {{"op", "modulation.connect"}, {"source", "demo.chord_bus.envelope/out"},
         {"target", "demo.chord_bus.filter/cutoff"}, {"depth", -3}, {"unit", "octave"}},
    }));
    REQUIRE(result.ok());
    CHECK(*findParameter(*result.candidate, {"demo.chord_bus.filter", "cutoff"}) == doctest::Approx(10500.0));
    CHECK(result.candidate->modulations.size() == demo.modulations.size() + 1);
    CHECK(validate(*result.candidate).ok());
}

TEST_CASE("invalid references, duplicate IDs, and malformed batches are indexed and atomic") {
    const auto initial = makeBlankArrangement();
    REQUIRE(initial.ok());
    const auto duplicate = applyOperations(*initial.candidate, json::array({
        {{"op", "track.create"}, {"track", {{"id", "track.new"}, {"kind", "audio"}}}},
        {{"op", "track.create"}, {"track", {{"id", "track.lead"}, {"kind", "audio"}}}},
    }));
    CHECK_FALSE(duplicate.ok());
    REQUIRE(duplicate.issues.size() == 1);
    CHECK(duplicate.issues.front().code == "duplicate_id");
    CHECK(duplicate.issues.front().opIndex == 1);
    CHECK(findTrack(*initial.candidate, "track.new") == nullptr);

    const auto malformed = applyOperations(*initial.candidate, json::array({{{"op", "clip.move"}, {"clip_id", "missing"}, {"start", rational(2)}}}));
    CHECK_FALSE(malformed.ok());
    REQUIRE(malformed.issues.size() == 1);
    CHECK(malformed.issues.front().code == "invalid_reference");
    CHECK(malformed.issues.front().opIndex == 0);
    CHECK_FALSE(applyOperations(*initial.candidate, json::object()).ok());
}

TEST_CASE("mixer, chain, routing, automation, tempo, and removals use stable IDs atomically") {
    const auto initial = makeBlankArrangement();
    REQUIRE(initial.ok());
    const auto edited = applyOperations(*initial.candidate, json::array({
        {{"op", "track.update"}, {"track_id", "track.lead"},
         {"fields", {{"name", "Lead Two"}, {"muted", true}, {"fader_db", -3.0}, {"pan", 0.25}}}},
        {{"op", "device.chain.move"}, {"track_id", "track.lead"}, {"device_id", "device.filter"}, {"index", 0}},
        {{"op", "routing.send.add"}, {"track_id", "track.lead"}, {"id", "send.lead.master"},
         {"target_track_id", "project.blank.master"}, {"gain", 0.5}, {"pre_fader", true}},
        {{"op", "automation.create"}, {"automation", {{"id", "automation.cutoff"},
         {"target", "device.filter/cutoff"}, {"unit", "Hz"},
         {"points", json::array({{{"at", rational(4)}, {"value", 15000}}, {{"at", rational(0)}, {"value", 10000}}})}}}},
        {{"op", "automation.point.set"}, {"automation_id", "automation.cutoff"}, {"at", rational(4)}, {"value", 16000}, {"unit", "Hz"}},
        {{"op", "automation.point.add"}, {"automation_id", "automation.cutoff"}, {"at", rational(2)}, {"value", 12000}, {"unit", "Hz"}},
        {{"op", "automation.update"}, {"automation_id", "automation.cutoff"},
         {"fields", {{"interpolation", "cubic"}, {"target", "device.filter/cutoff"}, {"unit", "Hz"}}}},
        {{"op", "tempo.set"}, {"bpm", 118.0}},
        {{"op", "tempo.point.add"}, {"at", rational(16)}, {"bpm", 120.0}},
        {{"op", "tempo.point.update"}, {"at", rational(16)}, {"bpm", 122.0}},
    }));
    REQUIRE(edited.ok());
    const auto* lead = findTrack(*edited.candidate, "track.lead");
    REQUIRE(lead != nullptr);
    CHECK(lead->name == "Lead Two");
    CHECK(lead->muted);
    CHECK(lead->faderDb == doctest::Approx(-3.0));
    CHECK(lead->pan == doctest::Approx(0.25));
    REQUIRE(lead->deviceIds.size() == 2);
    CHECK(lead->deviceIds.front() == "device.filter");
    REQUIRE(lead->sends.size() == 1);
    CHECK(lead->sends.front().targetTrackId == "project.blank.master");
    REQUIRE(edited.candidate->automation.size() == 1);
    CHECK(edited.candidate->automation.front().points.size() == 3);
    CHECK(edited.candidate->automation.front().interpolation == "cubic");
    REQUIRE(edited.candidate->tempoMap.size() == 2);
    CHECK(edited.candidate->tempoMap.front().bpm == doctest::Approx(118.0));
    CHECK(edited.candidate->tempoMap.back().bpm == doctest::Approx(122.0));
    CHECK(validate(*edited.candidate).ok());

    const auto removed = applyOperations(*initial.candidate, json::array({
        {{"op", "note.add"}, {"pattern_id", "pattern.phrase"}, {"scope", "shared"},
         {"note", {{"id", "note.extra"}, {"start", rational(1)}, {"length", rational(1, 4)}, {"pitch", 64}, {"velocity_midi", 100}}}},
        {{"op", "note.delete"}, {"pattern_id", "pattern.phrase"}, {"note_id", "note.extra"}, {"scope", "shared"}},
        {{"op", "clip.delete"}, {"clip_id", "clip.two"}},
        {{"op", "clip.remove"}, {"clip_id", "clip.one"}},
        {{"op", "pattern.delete"}, {"pattern_id", "pattern.phrase"}},
        {{"op", "track.delete"}, {"track_id", "track.lead"}},
    }));
    REQUIRE(removed.ok());
    CHECK(removed.candidate->clips.empty());
    CHECK(removed.candidate->patterns.empty());
    CHECK(removed.candidate->devices.empty());
    CHECK(findTrack(*removed.candidate, "project.blank.master") != nullptr);
    CHECK(validate(*removed.candidate).ok());
}

TEST_CASE("Note add and update preserve unknown JSON without duplicating known fields") {
    const auto initial = makeBlankArrangement();
    REQUIRE(initial.ok());
    const json extension = {{"nested", {{"values", json::array({1, nullptr, {{"enabled", true}}})}}}};

    const auto added = applyOperations(*initial.candidate, json::array({
        {{"op", "note.add"}, {"pattern_id", "pattern.phrase"}, {"scope", "shared"},
         {"note", {{"id", "note.extended"}, {"start", rational(1)}, {"length", rational(1, 2)},
                   {"pitch", 65}, {"channel", 3}, {"velocity_midi", 96}, {"velocity_unit", "midi"},
                   {"future_null", nullptr}, {"future_nested", extension}}}},
    }));
    REQUIRE(added.ok());
    const auto* pattern = findPattern(*added.candidate, "pattern.phrase");
    REQUIRE(pattern != nullptr);
    REQUIRE(pattern->notes.size() == 2);
    const auto& note = pattern->notes.back();
    CHECK(note.extensions.rawValues.size() == 2);
    CHECK(json::parse(note.extensions.rawValues.at("future_null")).is_null());
    CHECK(json::parse(note.extensions.rawValues.at("future_nested")) == extension);
    CHECK_FALSE(note.extensions.rawValues.contains("velocity_midi"));
    CHECK_FALSE(note.extensions.rawValues.contains("velocity_unit"));
    CHECK_FALSE(note.extensions.rawValues.contains("channel"));

    Project importedAliases = *added.candidate;
    auto* importedPattern = findPattern(importedAliases, "pattern.phrase");
    REQUIRE(importedPattern != nullptr);
    importedPattern->notes.back().extensions.rawValues["velocity_midi"] = "96";
    importedPattern->notes.back().extensions.rawValues["velocity_unit"] = "\"midi\"";

    const auto pitchEdit = applyOperations(importedAliases, json::array({
        {{"op", "note.update"}, {"pattern_id", "pattern.phrase"}, {"note_id", "note.extended"},
         {"scope", "shared"}, {"fields", {{"pitch", 66}}}},
    }));
    REQUIRE(pitchEdit.ok());
    const auto* pitchPattern = findPattern(*pitchEdit.candidate, "pattern.phrase");
    REQUIRE(pitchPattern != nullptr);
    const auto& pitchEditedNote = pitchPattern->notes.back();
    CHECK(pitchEditedNote.pitch == 66);
    CHECK(pitchEditedNote.extensions.rawValues.at("velocity_midi") == "96");
    CHECK(pitchEditedNote.extensions.rawValues.at("velocity_unit") == "\"midi\"");

    const auto updated = applyOperations(*pitchEdit.candidate, json::array({
        {{"op", "note.update"}, {"pattern_id", "pattern.phrase"}, {"note_id", "note.extended"},
         {"scope", "shared"}, {"fields", {{"velocity_midi", 64}, {"velocity_unit", "midi"},
                                              {"future_null", nullptr}, {"future_update", extension}}}},
    }));
    REQUIRE(updated.ok());
    pattern = findPattern(*updated.candidate, "pattern.phrase");
    REQUIRE(pattern != nullptr);
    REQUIRE(pattern->notes.size() == 2);
    const auto& updatedNote = pattern->notes.back();
    CHECK(updatedNote.velocity == doctest::Approx(64.0 / 127.0));
    CHECK(updatedNote.extensions.rawValues.size() == 3);
    CHECK(json::parse(updatedNote.extensions.rawValues.at("future_null")).is_null());
    CHECK(json::parse(updatedNote.extensions.rawValues.at("future_nested")) == extension);
    CHECK(json::parse(updatedNote.extensions.rawValues.at("future_update")) == extension);

    const json serializedProject = toJson(*updated.candidate);
    const auto& serializedNotes = serializedProject.at("patterns").at(0).at("notes");
    const auto serializedNote = std::find_if(serializedNotes.begin(), serializedNotes.end(),
        [&](const json& item) { return item.at("id") == updatedNote.id; });
    REQUIRE(serializedNote != serializedNotes.end());
    const json& serialized = *serializedNote;
    CHECK(serialized.at("velocity").get<double>() == doctest::Approx(64.0 / 127.0));
    CHECK(serialized.at("channel") == 3);
    CHECK_FALSE(serialized.contains("velocity_midi"));
    CHECK_FALSE(serialized.contains("velocity_unit"));
    CHECK(serialized.at("future_null").is_null());
    CHECK(serialized.at("future_nested") == extension);
    CHECK(serialized.at("future_update") == extension);
}

TEST_CASE("flat Note operations and note.copy keep operation metadata out of extensions") {
    const auto initial = makeBlankArrangement();
    REQUIRE(initial.ok());
    const auto result = applyOperations(*initial.candidate, json::array({
        {{"op", "note.add"}, {"pattern_id", "pattern.phrase"}, {"scope", "shared"},
         {"id", "note.flat"}, {"start", rational(1)}, {"length", rational(1, 4)},
         {"pitch", 67}, {"future_flat", nullptr}},
        {{"op", "note.update"}, {"pattern_id", "pattern.phrase"}, {"note_id", "note.flat"},
         {"scope", "shared"}, {"cents", 12.0}, {"future_update", {{"kept", true}}}},
        {{"op", "note.copy"}, {"pattern_id", "pattern.phrase"}, {"note_id", "note.flat"},
         {"new_id", "note.copy"}, {"scope", "shared"}, {"fields", json::object()},
         {"velocity_midi", 50}, {"channel", 9}, {"cents", 4.0},
         {"copy_extension", {{"x", 1}}}},
    }));
    REQUIRE(result.ok());
    const auto* pattern = findPattern(*result.candidate, "pattern.phrase");
    REQUIRE(pattern != nullptr);
    REQUIRE(pattern->notes.size() == 3);
    const auto note = std::find_if(pattern->notes.begin(), pattern->notes.end(),
                                   [](const Note& item) { return item.id == "note.flat"; });
    REQUIRE(note != pattern->notes.end());
    CHECK(note->cents == doctest::Approx(12.0));
    CHECK(note->extensions.rawValues.size() == 2);
    CHECK(json::parse(note->extensions.rawValues.at("future_flat")).is_null());
    CHECK(json::parse(note->extensions.rawValues.at("future_update")) == json({{"kept", true}}));
    const auto copy = std::find_if(pattern->notes.begin(), pattern->notes.end(),
                                   [](const Note& item) { return item.id == "note.copy"; });
    REQUIRE(copy != pattern->notes.end());
    CHECK(copy->extensions.rawValues.size() == 3);
    CHECK(copy->velocity == doctest::Approx(50.0 / 127.0));
    CHECK(copy->channel == 9);
    CHECK(copy->cents == doctest::Approx(4.0));
    CHECK(json::parse(copy->extensions.rawValues.at("copy_extension")) == json({{"x", 1}}));
    CHECK_FALSE(copy->extensions.rawValues.contains("op"));
    CHECK_FALSE(copy->extensions.rawValues.contains("fields"));
    CHECK_FALSE(copy->extensions.rawValues.contains("changes"));
    CHECK_FALSE(copy->extensions.rawValues.contains("pattern_id"));
    CHECK_FALSE(copy->extensions.rawValues.contains("note_id"));
    CHECK_FALSE(copy->extensions.rawValues.contains("new_id"));
    CHECK_FALSE(copy->extensions.rawValues.contains("scope"));
}

TEST_CASE("SamplePad add and update canonicalize aliases and preserve envelope and extension data") {
    const json padBody = {
        {"id", "pad.one"}, {"key", 36}, {"assetId", "asset.sample"},
        {"startFrame", 0}, {"endFrame", 100}, {"rootKey", 36},
        {"attackMs", 5.0}, {"decayMs", 20.0}, {"pitchEnvDecayMs", 8.0},
        {"tuningCents", 2.5}, {"fadeInFrames", 4}, {"fadeOutFrames", 6},
        {"releaseMs", 18.0}, {"pitchEnvSemitones", -3.0}, {"chokeGroup", "kick"},
        {"future_null", nullptr}, {"future_nested", {{"shape", json::array({1, 2})}}}
    };
    const auto added = applyOperations(blankSamplerProject(), json::array({
        {{"op", "pad.add"}, {"device_id", "device.sampler"},
         {"pad", padBody}},
    }));
    REQUIRE(added.ok());
    const auto* device = findDevice(*added.candidate, "device.sampler");
    REQUIRE(device != nullptr);
    REQUIRE(device->pads.size() == 1);
    const auto& pad = device->pads.front();
    CHECK(pad.attackMs == doctest::Approx(5.0));
    CHECK(pad.decayMs == doctest::Approx(20.0));
    CHECK(pad.pitchEnvDecayMs == doctest::Approx(8.0));
    CHECK(pad.tuningCents == doctest::Approx(2.5));
    CHECK(pad.fadeInFrames == 4);
    CHECK(pad.fadeOutFrames == 6);
    CHECK(pad.releaseMs == doctest::Approx(18.0));
    CHECK(pad.pitchEnvSemitones == doctest::Approx(-3.0));
    CHECK(pad.chokeGroup == "kick");
    CHECK(pad.extensions.rawValues.size() == 2);
    CHECK(json::parse(pad.extensions.rawValues.at("future_null")).is_null());
    CHECK_FALSE(pad.extensions.rawValues.contains("assetId"));
    CHECK_FALSE(pad.extensions.rawValues.contains("attackMs"));
    CHECK_FALSE(pad.extensions.rawValues.contains("pitchEnvDecayMs"));
    CHECK_FALSE(pad.extensions.rawValues.contains("fadeInFrames"));
    CHECK_FALSE(pad.extensions.rawValues.contains("releaseMs"));

    Project importedAliases = *added.candidate;
    auto* importedDevice = findDevice(importedAliases, "device.sampler");
    REQUIRE(importedDevice != nullptr);
    REQUIRE(importedDevice->pads.size() == 1);
    importedDevice->pads.front().extensions.rawValues["assetId"] = "\"legacy.asset\"";
    importedDevice->pads.front().extensions.rawValues["attackMs"] = "5.0";
    importedDevice->pads.front().extensions.rawValues["outputTrackId"] = "\"legacy.track\"";

    const auto updated = applyOperations(importedAliases, json::array({
        {{"op", "pad.update"}, {"device_id", "device.sampler"}, {"pad_id", "pad.one"},
         {"fields", {{"attackMs", 12.0}, {"rootKey", 37}, {"fadeOutFrames", 3},
                     {"future_null", nullptr},
                     {"future_update", {{"kept", true}}}}}},
    }));
    REQUIRE(updated.ok());
    device = findDevice(*updated.candidate, "device.sampler");
    REQUIRE(device != nullptr);
    REQUIRE(device->pads.size() == 1);
    const auto& updatedPad = device->pads.front();
    CHECK(updatedPad.attackMs == doctest::Approx(12.0));
    CHECK(updatedPad.rootKey == 37);
    CHECK(updatedPad.fadeOutFrames == 3);
    CHECK(updatedPad.extensions.rawValues.size() == 2);
    CHECK_FALSE(updatedPad.extensions.rawValues.contains("future_null"));
    CHECK(json::parse(updatedPad.extensions.rawValues.at("future_nested")) ==
          json({{"shape", json::array({1, 2})}}));
    CHECK(json::parse(updatedPad.extensions.rawValues.at("future_update")) == json({{"kept", true}}));
    CHECK_FALSE(updatedPad.extensions.rawValues.contains("attack_ms"));
    CHECK_FALSE(updatedPad.extensions.rawValues.contains("attackMs"));
    CHECK_FALSE(updatedPad.extensions.rawValues.contains("root_key"));
    CHECK_FALSE(updatedPad.extensions.rawValues.contains("rootKey"));
    CHECK_FALSE(updatedPad.extensions.rawValues.contains("assetId"));
    CHECK_FALSE(updatedPad.extensions.rawValues.contains("outputTrackId"));
    CHECK_FALSE(updatedPad.extensions.rawValues.contains("fadeOutFrames"));
    const json serializedProject = toJson(*updated.candidate);
    const auto serializedDevice = std::find_if(serializedProject.at("devices").begin(),
        serializedProject.at("devices").end(),
        [](const json& item) { return item.at("id") == "device.sampler"; });
    REQUIRE(serializedDevice != serializedProject.at("devices").end());
    const auto serializedPad = std::find_if(serializedDevice->at("pads").begin(),
        serializedDevice->at("pads").end(),
        [](const json& item) { return item.at("id") == "pad.one"; });
    REQUIRE(serializedPad != serializedDevice->at("pads").end());
    CHECK_FALSE(serializedPad->contains("assetId"));
    CHECK_FALSE(serializedPad->contains("attackMs"));
    CHECK(serializedPad->contains("asset_id"));
    CHECK(serializedPad->at("future_nested") == json({{"shape", json::array({1, 2})}}));
    CHECK(serializedPad->at("future_update") == json({{"kept", true}}));
    CHECK(validate(*updated.candidate).ok());
}

TEST_CASE("flat SamplePad add and update keep operation metadata out of extensions") {
    const auto result = applyOperations(blankSamplerProject(), json::array({
        {{"op", "pad.add"}, {"device_id", "device.sampler"}, {"id", "pad.flat"}, {"key", 41},
         {"assetId", "asset.sample"}, {"startFrame", 0}, {"endFrame", 100}, {"attackMs", 4.0},
         {"future_flat", nullptr}},
        {{"op", "pad.update"}, {"device_id", "device.sampler"}, {"pad_id", "pad.flat"},
         {"attackMs", 9.0}, {"future_update", {{"kept", true}}}},
    }));
    REQUIRE(result.ok());
    const auto* device = findDevice(*result.candidate, "device.sampler");
    REQUIRE(device != nullptr);
    REQUIRE(device->pads.size() == 1);
    const auto& pad = device->pads.front();
    CHECK(pad.attackMs == doctest::Approx(9.0));
    CHECK(pad.extensions.rawValues.size() == 2);
    CHECK(json::parse(pad.extensions.rawValues.at("future_flat")).is_null());
    CHECK(json::parse(pad.extensions.rawValues.at("future_update")) == json({{"kept", true}}));
    for (const auto key : {"op", "device_id", "pad_id", "assetId", "attackMs", "attack_ms"})
        CHECK_FALSE(pad.extensions.rawValues.contains(key));

    const json serializedProject = toJson(*result.candidate);
    const auto serializedDevice = std::find_if(serializedProject.at("devices").begin(),
        serializedProject.at("devices").end(),
        [](const json& item) { return item.at("id") == "device.sampler"; });
    REQUIRE(serializedDevice != serializedProject.at("devices").end());
    const auto serializedPad = std::find_if(serializedDevice->at("pads").begin(),
        serializedDevice->at("pads").end(),
        [](const json& item) { return item.at("id") == "pad.flat"; });
    REQUIRE(serializedPad != serializedDevice->at("pads").end());
    const json& serialized = *serializedPad;
    CHECK(serialized.at("attack_ms").get<double>() == doctest::Approx(9.0));
    CHECK_FALSE(serialized.contains("device_id"));
    CHECK_FALSE(serialized.contains("pad_id"));
    CHECK(serialized.at("future_flat").is_null());
    CHECK(serialized.at("future_update") == json({{"kept", true}}));
}
