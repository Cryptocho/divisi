#include <divisi/history.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <string>

namespace {

using namespace divisi;
using namespace divisi::history;

Project projectFixture() {
    Project project;
    project.id = "project.history";
    project.name = "History fixture";

    Track lead;
    lead.id = "track.lead";
    lead.name = "Lead";
    lead.kind = TrackKind::instrument;
    lead.order = 0;
    lead.outputId = "track.master";
    lead.deviceIds = {"device.filter"};

    Track kick;
    kick.id = "track.kick";
    kick.name = "Kick";
    kick.kind = TrackKind::instrument;
    kick.order = 1;
    kick.outputId = "track.master";
    kick.deviceIds = {"device.env"};

    Track bus;
    bus.id = "track.bus";
    bus.name = "Bus";
    bus.kind = TrackKind::bus;
    bus.order = 2;
    bus.outputId = "track.master";

    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 3;

    project.tracks = {lead, kick, bus, master};

    Device filter;
    filter.id = "device.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff_hz", 10000.0}, {"resonance", 0.2}};

    Device envelope;
    envelope.id = "device.env";
    envelope.kind = "envelope";
    project.devices = {filter, envelope};

    Pattern pattern;
    pattern.id = "pattern.shared";
    pattern.name = "Shared";
    Note note;
    note.id = "note.main";
    note.start = MusicalTime{0};
    note.length = MusicalTime{1};
    note.pitch = 60;
    note.velocity = 0.8;
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);

    Clip first;
    first.id = "clip.first";
    first.trackId = "track.lead";
    first.start = MusicalTime{0};
    first.length = MusicalTime{4};
    first.patternId = "pattern.shared";

    Clip second;
    second.id = "clip.second";
    second.trackId = "track.lead";
    second.start = MusicalTime{4};
    second.length = MusicalTime{4};
    second.patternId = "pattern.shared";
    project.clips = {first, second};

    Automation lane;
    lane.id = "automation.cutoff";
    lane.target = {"device.filter", "cutoff_hz"};
    lane.points = {{MusicalTime{0}, 10000.0, {}}, {MusicalTime{2}, 9000.0, {}},
                   {MusicalTime{4}, 8000.0, {}}, {MusicalTime{6}, 7000.0, {}},
                   {MusicalTime{8}, 6000.0, {}}};
    project.automation.push_back(lane);

    return project;
}

const Change* findChange(const std::vector<Change>& changes, ChangeEntity entity,
                         const std::string& id, const std::string& field,
                         const std::string& key = {}) {
    const auto found = std::find_if(changes.begin(), changes.end(), [&](const Change& change) {
        return change.selector.entity == entity && change.selector.id == id &&
               change.selector.field == field && change.selector.key == key;
    });
    return found == changes.end() ? nullptr : &*found;
}

Automation* findAutomation(Project& project, const std::string& id) {
    const auto found = std::find_if(project.automation.begin(), project.automation.end(),
                                    [&](const Automation& item) { return item.id == id; });
    return found == project.automation.end() ? nullptr : &*found;
}

const Automation* findAutomation(const Project& project, const std::string& id) {
    const auto found = std::find_if(project.automation.begin(), project.automation.end(),
                                    [&](const Automation& item) { return item.id == id; });
    return found == project.automation.end() ? nullptr : &*found;
}

} // namespace

TEST_CASE("diff uses stable IDs, logical fields, and excludes revision metadata") {
    Project base = projectFixture();
    Project reordered = base;
    reordered.revisionId = "rev.new";
    reordered.parentRevisionId = "rev.parent";
    std::reverse(reordered.tracks.begin(), reordered.tracks.end());
    std::reverse(reordered.devices.begin(), reordered.devices.end());
    std::reverse(reordered.patterns.front().notes.begin(), reordered.patterns.front().notes.end());
    CHECK(diff(base, reordered).empty());

    Project edited = reordered;
    edited.patterns.front().notes.front().velocity = 0.4;
    findDevice(edited, "device.filter")->parameters["cutoff_hz"] = 12000.0;
    findTrack(edited, "track.lead")->outputId = "track.bus";
    const auto changes = diff(base, edited);
    REQUIRE(findChange(changes, ChangeEntity::note, "note.main", "velocity") != nullptr);
    REQUIRE(findChange(changes, ChangeEntity::device, "device.filter", "parameters", "cutoff_hz") != nullptr);
    REQUIRE(findChange(changes, ChangeEntity::track, "track.lead", "output_id") != nullptr);

    const auto page = diffPage(base, edited, 1, 1);
    CHECK(page.total == changes.size());
    CHECK(page.offset == 1);
    CHECK(page.changes.size() == 1);
    CHECK(page.hasMore() == (changes.size() > 2));

    const auto& selector = changes.front().selector;
    CHECK(selectorFromJson(selectorToJson(selector)) == selector);
    CHECK(selectorKey(selectorFromJson(selectorToJson(selector))) == selectorKey(selector));
    CHECK(changeFromJson(changeToJson(changes.front())).selector == changes.front().selector);
}

TEST_CASE("three-way merge combines note attributes and device/routing edits") {
    const Project base = projectFixture();
    Project ours = base;
    findPattern(ours, "pattern.shared")->notes.front().length = MusicalTime{2};
    findTrack(ours, "track.lead")->faderDb = -3.0;

    Project theirs = base;
    findPattern(theirs, "pattern.shared")->notes.front().velocity = 0.55;
    findDevice(theirs, "device.filter")->parameters["cutoff_hz"] = 11000.0;
    findTrack(theirs, "track.lead")->outputId = "track.bus";

    const auto result = merge(base, ours, theirs);
    REQUIRE(result.ok());
    const auto& note = findPattern(result.project, "pattern.shared")->notes.front();
    CHECK(note.length == MusicalTime{2});
    CHECK(note.velocity == doctest::Approx(0.55));
    CHECK(findTrack(result.project, "track.lead")->faderDb == doctest::Approx(-3.0));
    CHECK(findTrack(result.project, "track.lead")->outputId == "track.bus");
    CHECK(findParameter(result.project, {"device.filter", "cutoff_hz"}) != nullptr);
    CHECK(*findParameter(result.project, {"device.filter", "cutoff_hz"}) == doctest::Approx(11000.0));

    Project competingCurrent = ours;
    findPattern(competingCurrent, "pattern.shared")->notes.front().velocity = 0.7;
    Project competing = base;
    findPattern(competing, "pattern.shared")->notes.front().velocity = 0.9;
    const auto conflict = merge(base, competingCurrent, competing);
    CHECK_FALSE(conflict.ok());
    REQUIRE(!conflict.conflicts.empty());
    CHECK(findPattern(conflict.project, "pattern.shared")->notes.front().length == MusicalTime{2});
    CHECK(findPattern(conflict.project, "pattern.shared")->notes.front().velocity == doctest::Approx(0.7));
}

TEST_CASE("selecting a copied Pattern rebind imports its dependency and protects stale copies") {
    const Project base = projectFixture();
    Project candidate = base;
    Pattern copied = *findPattern(candidate, "pattern.shared");
    copied.id = "pattern.copy";
    copied.name = "Private copy";
    copied.notes.front().id = "note.copy";
    copied.notes.front().pitch = 67;
    candidate.patterns.push_back(copied);
    findClip(candidate, "clip.first")->patternId = "pattern.copy";

    Project ours = base;
    findClip(ours, "clip.second")->gain = 0.7;
    const ChangeSelector rebind{ChangeEntity::clip, "clip.first", "pattern_id", {}, {}, std::nullopt, std::nullopt};
    const auto selected = selectiveMerge(base, ours, candidate,
                                         {{rebind, SelectionDecision::takeCandidate}});
    REQUIRE(selected.ok());
    CHECK(findClip(selected.project, "clip.first")->patternId == "pattern.copy");
    CHECK(findClip(selected.project, "clip.second")->gain == doctest::Approx(0.7));
    REQUIRE(findPattern(selected.project, "pattern.copy") != nullptr);
    CHECK(findPattern(selected.project, "pattern.copy")->notes.front().pitch == 67);

    Project staleOurs = base;
    findPattern(staleOurs, "pattern.shared")->notes.front().velocity = 0.6;
    const auto stale = selectiveMerge(base, staleOurs, candidate,
                                      {{rebind, SelectionDecision::takeCandidate}});
    CHECK_FALSE(stale.ok());
    REQUIRE(!stale.conflicts.empty());
    CHECK(stale.conflicts.front().reason == "pattern_copy_source_changed");
    CHECK(findClip(stale.project, "clip.first")->patternId == "pattern.shared");
    CHECK(findPattern(stale.project, "pattern.copy") == nullptr);
}

TEST_CASE("automation merges disjoint intervals and reports overlapping intervals") {
    const Project base = projectFixture();
    Project ours = base;
    findAutomation(ours, "automation.cutoff")->points[1].value = 9100.0; // support [0,4)
    Project theirs = base;
    findAutomation(theirs, "automation.cutoff")->points[3].value = 7100.0; // support [4,8)
    const auto disjoint = merge(base, ours, theirs);
    REQUIRE(disjoint.ok());
    const auto& points = findAutomation(disjoint.project, "automation.cutoff")->points;
    CHECK(points[1].value == doctest::Approx(9100.0));
    CHECK(points[3].value == doctest::Approx(7100.0));

    Project overlappingOurs = base;
    Project overlappingTheirs = base;
    auto& leftPoints = findAutomation(overlappingOurs, "automation.cutoff")->points;
    leftPoints.insert(leftPoints.begin() + 2, {MusicalTime{3}, 8200.0, {}});
    auto& rightPoints = findAutomation(overlappingTheirs, "automation.cutoff")->points;
    rightPoints.insert(rightPoints.begin() + 2, {MusicalTime{5, 2}, 8400.0, {}});
    const auto overlap = merge(base, overlappingOurs, overlappingTheirs);
    CHECK_FALSE(overlap.ok());
    REQUIRE(!overlap.conflicts.empty());
    CHECK(overlap.conflicts.front().selector.entity == ChangeEntity::automation);
    CHECK(overlap.conflicts.front().selector.intervalStart.has_value());
    CHECK(overlap.conflicts.front().selector.intervalEnd.has_value());
}

TEST_CASE("automation point key selections outrank overlapping ranges and unselected overlaps remain conflicts") {
    const Project base = projectFixture();
    Project ours = base;
    findAutomation(ours, "automation.cutoff")->points[2].value = 8100.0; // manual beat 4

    Project candidate = base;
    auto& candidatePoints = findAutomation(candidate, "automation.cutoff")->points;
    candidatePoints[1].value = 9200.0; // beat 2
    candidatePoints[2].value = 8500.0; // beat 4
    const auto changes = diff(base, candidate);
    const Change* beat2 = findChange(changes, ChangeEntity::automation, "automation.cutoff", "points", "2/1");
    const Change* beat4 = findChange(changes, ChangeEntity::automation, "automation.cutoff", "points", "4/1");
    REQUIRE(beat2 != nullptr);
    REQUIRE(beat4 != nullptr);

    MergeOptions choices;
    choices.selectAll = false;

    const ChangeSelector beatRange{ChangeEntity::automation, "automation.cutoff", "points", {}, {},
                                   MusicalTime{0}, MusicalTime{4}};
    choices.selections = {{beatRange, SelectionDecision::takeCandidate},
                          {beat4->selector, SelectionDecision::keepCurrent}};
    const auto selected = merge(base, ours, candidate, choices);
    REQUIRE(selected.ok());
    const auto& mergedPoints = findAutomation(selected.project, "automation.cutoff")->points;
    CHECK(mergedPoints[1].value == doctest::Approx(9200.0));
    CHECK(mergedPoints[2].value == doctest::Approx(8100.0));

    MergeOptions nothingSelected;
    nothingSelected.selectAll = false;
    const auto unselected = merge(base, ours, candidate, nothingSelected);
    CHECK_FALSE(unselected.ok());
    REQUIRE(!unselected.conflicts.empty());
    CHECK(std::any_of(unselected.conflicts.begin(), unselected.conflicts.end(),
                      [](const MergeConflict& conflict) {
                          return conflict.selector.entity == ChangeEntity::automation &&
                                 conflict.selector.field == "points";
                      }));
}

TEST_CASE("SPEC 11 9600 Hz takeover selectively merges modulation and reverses cleanly") {
    const Project base = projectFixture();
    Project ours = base;
    *findParameter(ours, {"device.filter", "cutoff_hz"}) = 9600.0;

    Project candidate = base;
    *findParameter(candidate, {"device.filter", "cutoff_hz"}) = 12000.0;
    candidate.modulations.push_back({"mod.kick.cutoff", "device.env",
                                     {"device.filter", "cutoff_hz"}, -3.0, true, "octave", {}});

    const ChangeSelector modulation{ChangeEntity::modulation, "mod.kick.cutoff", "$entity", {}, {}, std::nullopt, std::nullopt};
    const auto merged = selectiveMerge(base, ours, candidate,
                                       {{modulation, SelectionDecision::takeCandidate}});
    REQUIRE(merged.ok());
    REQUIRE(merged.project.modulations.size() == 1);
    CHECK(*findParameter(merged.project, {"device.filter", "cutoff_hz"}) == doctest::Approx(9600.0));

    const auto undone = reverse(merged.project, ours, merged.project);
    REQUIRE(undone.ok());
    CHECK(undone.project.modulations.empty());
    CHECK(*findParameter(undone.project, {"device.filter", "cutoff_hz"}) == doctest::Approx(9600.0));
    const auto redone = forward(undone.project, ours, merged.project);
    REQUIRE(redone.ok());
    REQUIRE(redone.project.modulations.size() == 1);
    CHECK(*findParameter(redone.project, {"device.filter", "cutoff_hz"}) == doctest::Approx(9600.0));
}

TEST_CASE("partial device deletion cannot leave routing or modulation references dangling") {
    Project base = projectFixture();
    base.modulations.push_back({"mod.env.filter", "device.env", {"device.filter", "cutoff_hz"}, -1.0, true, "octave", {}});
    Project candidate = base;
    candidate.devices.erase(std::remove_if(candidate.devices.begin(), candidate.devices.end(), [](const Device& device) {
        return device.id == "device.env";
    }), candidate.devices.end());
    findTrack(candidate, "track.kick")->deviceIds.clear();
    candidate.modulations.clear();

    const ChangeSelector deletion{ChangeEntity::device, "device.env", "$entity", {}, {}, std::nullopt, std::nullopt};
    const auto partial = selectiveMerge(base, base, candidate,
                                       {{deletion, SelectionDecision::takeCandidate}});
    CHECK_FALSE(partial.ok());
    REQUIRE(!partial.errors.empty());
    CHECK(findDevice(partial.project, "device.env") != nullptr);
}
