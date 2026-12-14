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
