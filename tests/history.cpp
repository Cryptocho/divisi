#include <divisi/history.hpp>
#include <divisi/commands.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>
#include <utility>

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
    lane.target = {"device.filter", "cutoff"};
    lane.points = {{MusicalTime{0}, 10000.0, {}}, {MusicalTime{2}, 9000.0, {}},
                   {MusicalTime{4}, 8000.0, {}}, {MusicalTime{6}, 7000.0, {}},
                   {MusicalTime{8}, 6000.0, {}}};
    project.automation.push_back(lane);

    return project;
}

Asset sampleAsset(std::string id, std::string hash, std::string uri, std::uint64_t frames = 1000) {
    Asset asset;
    asset.id = std::move(id);
    asset.contentHash = std::move(hash);
    asset.mediaType = "audio/wav";
    asset.uri = std::move(uri);
    asset.sampleRate = 44100;
    asset.channels = 1;
    asset.frames = frames;
    return asset;
}

Project samplerFixture() {
    Project project = projectFixture();
    project.assets = {sampleAsset("asset.kick", "hash:kick", "samples/kick.wav"),
                      sampleAsset("asset.snare", "hash:snare", "samples/snare.wav")};
    Device sampler;
    sampler.id = "device.sampler";
    sampler.kind = "sampler";
    sampler.assetIds = {"asset.kick", "asset.snare"};

    SamplePad kick;
    kick.id = "pad.kick";
    kick.key = 36;
    kick.rootKey = 36;
    kick.assetId = "asset.kick";
    kick.startFrame = 0;
    kick.endFrame = 500;
    kick.outputTrackId = "track.bus";

    SamplePad snare;
    snare.id = "pad.snare";
    snare.key = 38;
    snare.rootKey = 38;
    snare.assetId = "asset.snare";
    snare.startFrame = 100;
    snare.endFrame = 700;

    sampler.pads = {kick, snare};
    project.devices.push_back(sampler);
    findTrack(project, "track.kick")->deviceIds.push_back("device.sampler");
    return project;
}

SamplePad* findPad(Project& project, const std::string& deviceId, const std::string& padId) {
    Device* device = findDevice(project, deviceId);
    if (!device) return nullptr;
    const auto found = std::find_if(device->pads.begin(), device->pads.end(),
                                    [&](const SamplePad& pad) { return pad.id == padId; });
    return found == device->pads.end() ? nullptr : &*found;
}
const SamplePad* findPad(const Project& project, const std::string& deviceId, const std::string& padId) {
    const Device* device = findDevice(project, deviceId);
    if (!device) return nullptr;
    const auto found = std::find_if(device->pads.begin(), device->pads.end(),
                                    [&](const SamplePad& pad) { return pad.id == padId; });
    return found == device->pads.end() ? nullptr : &*found;
}

void removeDevice(Project& project, const std::string& deviceId) {
    project.devices.erase(std::remove_if(project.devices.begin(), project.devices.end(),
                                         [&](const Device& device) { return device.id == deviceId; }),
                          project.devices.end());
    for (auto& track : project.tracks) {
        track.deviceIds.erase(std::remove(track.deviceIds.begin(), track.deviceIds.end(), deviceId),
                              track.deviceIds.end());
    }
}

const Asset* assetById(const Project& project, const std::string& id) {
    const auto found = std::find_if(project.assets.begin(), project.assets.end(),
                                    [&](const Asset& asset) { return asset.id == id; });
    return found == project.assets.end() ? nullptr : &*found;
}

bool deviceContainsAsset(const Project& project, const std::string& deviceId, const std::string& assetId) {
    const Device* device = findDevice(project, deviceId);
    return device && std::find(device->assetIds.begin(), device->assetIds.end(), assetId) != device->assetIds.end();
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

Project releaseAutomationFixture() {
    Project project = projectFixture();
    Device* device = findDevice(project, "device.filter");
    device->kind = "synth";
    device->algorithmVersion = 2;
    device->parameters = {{"release_ms", 100.0}};
    Automation* lane = findAutomation(project, "automation.cutoff");
    lane->id = "automation.release";
    lane->target = {"device.filter", "release_ms"};
    lane->points = {{MusicalTime{0}, 100.0, {}}};
    return project;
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

TEST_CASE("history rejects cross-branch automation made invalid by device kind changes") {
    using nlohmann::json;
    const Project base = releaseAutomationFixture();
    REQUIRE(validate(base).ok());
    const auto hasMergedReleaseRangeError = [](const MergeResult& result) {
        if (result.ok() || result.errors.empty()) return false;
        const auto& error = result.errors.front();
        return error.code == "dependency_or_validation_error" &&
               error.message.find(
                   "automation[0].points[0].value (out_of_range)") != std::string::npos;
    };
    const auto filtered = applyOperations(base, json::array({
        {{"op", "device.kind.set"}, {"device_id", "device.filter"},
         {"kind", "filter"}, {"reset_parameters", true}},
    }));
    REQUIRE(filtered.ok());
    REQUIRE(filtered.candidate.has_value());
    const auto raisedRelease = applyOperations(base, json::array({
        {{"op", "automation.point.set"}, {"automation_id", "automation.release"},
         {"at", {{"numerator", 0}, {"denominator", 1}}},
         {"value", 10000.0}, {"unit", "ms"}},
    }));
    REQUIRE(raisedRelease.ok());
    REQUIRE(raisedRelease.candidate.has_value());

    const auto merged = merge(base, *filtered.candidate, *raisedRelease.candidate);
    CHECK_FALSE(merged.ok());
    CHECK(hasMergedReleaseRangeError(merged));

    const auto pointChanges = diff(base, *raisedRelease.candidate);
    std::vector<ChangeSelection> pointSelection;
    for (const auto& change : pointChanges) {
        if (change.selector.entity == ChangeEntity::automation &&
            change.selector.id == "automation.release") {
            pointSelection.push_back({change.selector, SelectionDecision::takeCandidate});
        }
    }
    REQUIRE_FALSE(pointSelection.empty());
    const auto selected = selectiveMerge(base, *filtered.candidate,
                                         *raisedRelease.candidate, pointSelection);
    CHECK_FALSE(selected.ok());
    CHECK(hasMergedReleaseRangeError(selected));

    const auto takeAllChanges = [](const std::vector<Change>& changes) {
        std::vector<ChangeSelection> selections;
        selections.reserve(changes.size());
        for (const auto& change : changes)
            selections.push_back({change.selector, SelectionDecision::takeCandidate});
        return selections;
    };
    const auto filteredChanges = diff(base, *filtered.candidate);
    const std::vector<MergeContribution> contributions{
        {base, *filtered.candidate, takeAllChanges(filteredChanges)},
        {base, *raisedRelease.candidate, takeAllChanges(pointChanges)},
    };
    const auto multiSource = mergeContributions(base, contributions);
    CHECK_FALSE(multiSource.ok());
    CHECK(hasMergedReleaseRangeError(multiSource));

    const auto reverted = reverse(*raisedRelease.candidate, *filtered.candidate, base);
    CHECK_FALSE(reverted.ok());
    CHECK(hasMergedReleaseRangeError(reverted));
}

TEST_CASE("history rejects distinct automation IDs merged onto one parameter") {
    Project base = projectFixture();
    base.automation.clear();
    REQUIRE(validate(base).ok());

    Automation leftLane;
    leftLane.id = "automation.left";
    leftLane.target = {"device.filter", "cutoff"};
    leftLane.points = {{MusicalTime{0}, 5000.0, {}}};
    Project left = base;
    left.automation.push_back(leftLane);
    REQUIRE(validate(left).ok());

    Automation rightLane;
    rightLane.id = "automation.right";
    rightLane.target = {"device.filter", "cutoff"};
    rightLane.points = {{MusicalTime{0}, 7000.0, {}}};
    Project right = base;
    right.automation.push_back(rightLane);
    REQUIRE(validate(right).ok());

    const auto merged = merge(base, left, right);
    CHECK_FALSE(merged.ok());
    REQUIRE_FALSE(merged.errors.empty());
    CHECK(merged.errors.front().code == "dependency_or_validation_error");
    CHECK(merged.errors.front().message.find("(duplicate_automation_target)") !=
          std::string::npos);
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

TEST_CASE("automation identical point keys conflict across excluded support endpoints") {
    Project base = projectFixture();
    auto& basePoints = findAutomation(base, "automation.cutoff")->points;
    basePoints = {{MusicalTime{4}, 12000.0, {}}};

    Project ours = base;
    findAutomation(ours, "automation.cutoff")->points.front().value = 9600.0;
    Project theirs = base;
    auto& theirsPoints = findAutomation(theirs, "automation.cutoff")->points;
    theirsPoints.insert(theirsPoints.begin(), {MusicalTime{0}, 2000.0, {}});
    theirsPoints[1].value = 7100.0;

    const auto beatFourConflict = [](const MergeResult& result) -> const MergeConflict* {
        const auto found = std::find_if(result.conflicts.begin(), result.conflicts.end(),
                                        [](const MergeConflict& conflict) {
                                            return conflict.selector.entity == ChangeEntity::automation &&
                                                   conflict.selector.id == "automation.cutoff" &&
                                                   conflict.selector.field == "points" &&
                                                   conflict.selector.key == "4/1";
                                        });
        return found == result.conflicts.end() ? nullptr : &*found;
    };

    const auto oursCurrent = merge(base, ours, theirs);
    CHECK_FALSE(oursCurrent.ok());
    const auto* forwardConflict = beatFourConflict(oursCurrent);
    REQUIRE(forwardConflict != nullptr);
    REQUIRE(forwardConflict->ancestor.has_value());
    REQUIRE(forwardConflict->current.has_value());
    REQUIRE(forwardConflict->candidate.has_value());
    CHECK(forwardConflict->ancestor->at("value").get<double>() == doctest::Approx(12000.0));
    CHECK(forwardConflict->current->at("value").get<double>() == doctest::Approx(9600.0));
    CHECK(forwardConflict->candidate->at("value").get<double>() == doctest::Approx(7100.0));
    const auto* partial = findAutomation(oursCurrent.project, "automation.cutoff");
    REQUIRE(partial != nullptr);
    REQUIRE(partial->points.size() == 2);
    CHECK(partial->points[0].value == doctest::Approx(2000.0));
    CHECK(partial->points[1].value == doctest::Approx(9600.0));

    const auto theirsCurrent = merge(base, theirs, ours);
    CHECK_FALSE(theirsCurrent.ok());
    const auto* reverseConflict = beatFourConflict(theirsCurrent);
    REQUIRE(reverseConflict != nullptr);
    REQUIRE(reverseConflict->ancestor.has_value());
    REQUIRE(reverseConflict->current.has_value());
    REQUIRE(reverseConflict->candidate.has_value());
    CHECK(reverseConflict->ancestor->at("value").get<double>() == doctest::Approx(12000.0));
    CHECK(reverseConflict->current->at("value").get<double>() == doctest::Approx(7100.0));
    CHECK(reverseConflict->candidate->at("value").get<double>() == doctest::Approx(9600.0));

    const ChangeSelector beatFour{ChangeEntity::automation, "automation.cutoff", "points", "4/1", {},
                                  MusicalTime{4}, MusicalTime{4}};
    const auto selected = selectiveMerge(base, ours, theirs,
                                         {{beatFour, SelectionDecision::takeCandidate}});
    REQUIRE(selected.ok());
    CHECK(findAutomation(selected.project, "automation.cutoff")->points.front().value ==
          doctest::Approx(7100.0));
    const auto undone = reverse(selected.project, ours, selected.project);
    REQUIRE(undone.ok());
    CHECK(findAutomation(undone.project, "automation.cutoff")->points.front().value ==
          doctest::Approx(9600.0));

    Project sameOutcome = base;
    auto& samePoints = findAutomation(sameOutcome, "automation.cutoff")->points;
    samePoints.insert(samePoints.begin(), {MusicalTime{0}, 2000.0, {}});
    samePoints[1].value = 9600.0;
    const auto identical = merge(base, ours, sameOutcome);
    REQUIRE(identical.ok());
    CHECK(findAutomation(identical.project, "automation.cutoff")->points[1].value ==
          doctest::Approx(9600.0));

    Project deletion = base;
    findAutomation(deletion, "automation.cutoff")->points.clear();
    const auto deletionConflict = merge(base, theirs, deletion);
    CHECK_FALSE(deletionConflict.ok());
    const auto* deletionBeatFour = beatFourConflict(deletionConflict);
    REQUIRE(deletionBeatFour != nullptr);
    REQUIRE(deletionBeatFour->ancestor.has_value());
    REQUIRE(deletionBeatFour->current.has_value());
    CHECK_FALSE(deletionBeatFour->candidate.has_value());
    CHECK(deletionBeatFour->ancestor->at("value").get<double>() == doctest::Approx(12000.0));
    CHECK(deletionBeatFour->current->at("value").get<double>() == doctest::Approx(7100.0));
}

TEST_CASE("multi-source automation edits conflict when equal keys only meet at a support endpoint") {
    Project base = projectFixture();
    findAutomation(base, "automation.cutoff")->points = {{MusicalTime{4}, 12000.0, {}}};
    Project candidateA = base;
    findAutomation(candidateA, "automation.cutoff")->points.front().value = 9600.0;
    Project candidateB = base;
    auto& pointsB = findAutomation(candidateB, "automation.cutoff")->points;
    pointsB.insert(pointsB.begin(), {MusicalTime{0}, 2000.0, {}});
    pointsB[1].value = 7100.0;

    const ChangeSelector beatFour{ChangeEntity::automation, "automation.cutoff", "points", "4/1", {},
                                  MusicalTime{4}, MusicalTime{4}};
    const std::vector<MergeContribution> contributions{
        {base, candidateA, {{beatFour, SelectionDecision::takeCandidate}}},
        {base, candidateB, {{beatFour, SelectionDecision::takeCandidate}}},
    };
    const auto blocked = mergeContributions(base, contributions);
    CHECK_FALSE(blocked.ok());
    REQUIRE(!blocked.conflicts.empty());
    CHECK(blocked.conflicts.front().reason == "multi_source_automation_conflict");
    CHECK(findAutomation(blocked.project, "automation.cutoff")->points.front().value ==
          doctest::Approx(12000.0));
    CHECK(blocked.applied.empty());
}

TEST_CASE("automation curve conflicts include both support endpoints but preserve half-open ranges") {
    const auto endpointConflict = [](MusicalTime insertedAt) {
        Project base = projectFixture();
        findAutomation(base, "automation.cutoff")->points = {{MusicalTime{4}, 12000.0, {}}};

        Project changedPoint = base;
        findAutomation(changedPoint, "automation.cutoff")->points.front().value = 9600.0;
        Project insertedNeighbor = base;
        findAutomation(insertedNeighbor, "automation.cutoff")->points.push_back(
            {insertedAt, 2000.0, {}});
        auto& points = findAutomation(insertedNeighbor, "automation.cutoff")->points;
        std::sort(points.begin(), points.end(), [](const AutomationPoint& left,
                                                   const AutomationPoint& right) {
            return left.at < right.at;
        });

        const auto forward = merge(base, changedPoint, insertedNeighbor);
        CHECK_FALSE(forward.ok());
        CHECK(std::any_of(forward.conflicts.begin(), forward.conflicts.end(),
                          [](const MergeConflict& conflict) {
                              return conflict.selector.entity == ChangeEntity::automation &&
                                     conflict.selector.field == "points";
                          }));
        const auto reverseOrder = merge(base, insertedNeighbor, changedPoint);
        CHECK_FALSE(reverseOrder.ok());
        CHECK(std::any_of(reverseOrder.conflicts.begin(), reverseOrder.conflicts.end(),
                          [](const MergeConflict& conflict) {
                              return conflict.selector.entity == ChangeEntity::automation &&
                                     conflict.selector.field == "points";
                          }));
    };

    // An inserted key at zero changes the curve up to (but not through) key 4.
    // A separate edit at key 4 changes that endpoint and therefore overlaps.
    endpointConflict(MusicalTime{0});
    // The mirrored insertion at key 8 shares key 4 as its lower endpoint.
    endpointConflict(MusicalTime{8});

    Project base = projectFixture();
    findAutomation(base, "automation.cutoff")->points = {{MusicalTime{4}, 12000.0, {}}};
    Project leftInsertion = base;
    findAutomation(leftInsertion, "automation.cutoff")->points.push_back(
        {MusicalTime{0}, 2000.0, {}});
    std::sort(findAutomation(leftInsertion, "automation.cutoff")->points.begin(),
              findAutomation(leftInsertion, "automation.cutoff")->points.end(),
              [](const AutomationPoint& left, const AutomationPoint& right) {
                  return left.at < right.at;
              });
    Project rightInsertion = base;
    findAutomation(rightInsertion, "automation.cutoff")->points.push_back(
        {MusicalTime{8}, 4000.0, {}});
    const auto adjacent = merge(base, leftInsertion, rightInsertion);
    REQUIRE(adjacent.ok());
    REQUIRE(findAutomation(adjacent.project, "automation.cutoff")->points.size() == 3);
    const auto adjacentReverseOrder = merge(base, rightInsertion, leftInsertion);
    REQUIRE(adjacentReverseOrder.ok());
    REQUIRE(findAutomation(adjacentReverseOrder.project, "automation.cutoff")->points.size() == 3);

    Project current = base;
    Project candidate = base;
    findAutomation(candidate, "automation.cutoff")->points.front().value = 9000.0;
    const ChangeSelector halfOpenRange{ChangeEntity::automation, "automation.cutoff", "points", {}, {},
                                       MusicalTime{0}, MusicalTime{4}};
    const auto halfOpenSelection = selectiveMerge(
        base, current, candidate, {{halfOpenRange, SelectionDecision::takeCandidate}});
    CHECK_FALSE(halfOpenSelection.ok());
    REQUIRE(!halfOpenSelection.errors.empty());
    CHECK(halfOpenSelection.errors.front().code == "selector_not_found");
    CHECK(halfOpenSelection.applied.empty());
    CHECK(findAutomation(halfOpenSelection.project, "automation.cutoff")->points.front().value ==
          doctest::Approx(12000.0));
}

TEST_CASE("automation touching support intervals conflict when the shared endpoint key changes") {
    const auto checkTouchingChangedEndpoint = [](const Project& base, std::size_t changedIndex,
                                                 MusicalTime insertedAt) {
        Project changedEndpoint = base;
        findAutomation(changedEndpoint, "automation.cutoff")->points[changedIndex].value = 9600.0;
        Project insertedNeighbor = base;
        auto& points = findAutomation(insertedNeighbor, "automation.cutoff")->points;
        points.push_back({insertedAt, 2000.0, {}});
        std::sort(points.begin(), points.end(), [](const AutomationPoint& left,
                                                   const AutomationPoint& right) {
            return left.at < right.at;
        });

        const auto forward = merge(base, changedEndpoint, insertedNeighbor);
        CHECK_FALSE(forward.ok());
        CHECK(std::any_of(forward.conflicts.begin(), forward.conflicts.end(),
                          [](const MergeConflict& conflict) {
                              return conflict.selector.entity == ChangeEntity::automation &&
                                     conflict.selector.field == "points";
                          }));
        const auto reverseOrder = merge(base, insertedNeighbor, changedEndpoint);
        CHECK_FALSE(reverseOrder.ok());
        CHECK(std::any_of(reverseOrder.conflicts.begin(), reverseOrder.conflicts.end(),
                          [](const MergeConflict& conflict) {
                              return conflict.selector.entity == ChangeEntity::automation &&
                                     conflict.selector.field == "points";
                          }));
    };

    Project changedAtLeftSupportEnd = projectFixture();
    findAutomation(changedAtLeftSupportEnd, "automation.cutoff")->points = {
        {MusicalTime{4}, 12000.0, {}}, {MusicalTime{8}, 8000.0, {}}};
    checkTouchingChangedEndpoint(changedAtLeftSupportEnd, 0, MusicalTime{0});

    Project changedAtRightSupportEnd = projectFixture();
    findAutomation(changedAtRightSupportEnd, "automation.cutoff")->points = {
        {MusicalTime{0}, 10000.0, {}}, {MusicalTime{4}, 12000.0, {}}};
    checkTouchingChangedEndpoint(changedAtRightSupportEnd, 1, MusicalTime{8});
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

TEST_CASE("P2 stable diff covers pads, bindings, MIDI channel, modulation source port, and old JSON") {
    Project base = samplerFixture();
    base.modulations.push_back({"mod.port", "device.env", {"device.filter", "cutoff_hz"},
                                -1.0, true, "octave", {}});
    const auto oldJson = divisi::toJson(base);
    CHECK_FALSE(oldJson.at("patterns").front().at("notes").front().contains("channel"));
    CHECK_FALSE(oldJson.at("modulations").front().contains("source_port"));
    Project oldRoundTrip = divisi::fromJson(oldJson);
    CHECK(findPattern(oldRoundTrip, "pattern.shared")->notes.front().channel == 0);
    CHECK(oldRoundTrip.modulations.front().sourcePort == "out");
    CHECK(diff(base, oldRoundTrip).empty());

    Project candidate = base;
    findPad(candidate, "device.sampler", "pad.kick")->gain = 0.5;
    findPad(candidate, "device.sampler", "pad.kick")->outputTrackId.clear();
    std::reverse(findDevice(candidate, "device.sampler")->pads.begin(),
                 findDevice(candidate, "device.sampler")->pads.end());
    findPattern(candidate, "pattern.shared")->notes.front().channel = 7;
    candidate.modulations.front().sourcePort = "kick-envelope";
    std::reverse(findDevice(candidate, "device.sampler")->assetIds.begin(),
                 findDevice(candidate, "device.sampler")->assetIds.end());

    const auto changes = diff(base, candidate);
    const Change* padGain = findChange(changes, ChangeEntity::pad, "pad.kick", "gain");
    REQUIRE(padGain != nullptr);
    CHECK(padGain->selector.parentId == "device.sampler");
    REQUIRE(findChange(changes, ChangeEntity::pad, "pad.kick", "output_track_id") != nullptr);
    REQUIRE(findChange(changes, ChangeEntity::device, "device.sampler", "pads/order") != nullptr);
    REQUIRE(findChange(changes, ChangeEntity::device, "device.sampler", "asset_ids/order") != nullptr);
    REQUIRE(findChange(changes, ChangeEntity::note, "note.main", "channel") != nullptr);
    REQUIRE(findChange(changes, ChangeEntity::modulation, "mod.port", "source_port") != nullptr);

    const auto encoded = divisi::toJson(candidate);
    CHECK(encoded.at("patterns").front().at("notes").front().at("channel") == 7);
    CHECK(encoded.at("modulations").front().at("source_port") == "kick-envelope");
}

TEST_CASE("P2 pad edits and exclusive outputs merge by pad ID, retaining order") {
    const Project base = samplerFixture();
    Project ours = base;
    findPad(ours, "device.sampler", "pad.snare")->gain = 0.65;

    Project candidate = base;
    findPad(candidate, "device.sampler", "pad.kick")->gain = 0.45;
    findPad(candidate, "device.sampler", "pad.kick")->outputTrackId.clear();
    std::reverse(findDevice(candidate, "device.sampler")->pads.begin(),
                 findDevice(candidate, "device.sampler")->pads.end());

    const auto result = merge(base, ours, candidate);
    REQUIRE(result.ok());
    CHECK(findPad(result.project, "device.sampler", "pad.kick")->gain == doctest::Approx(0.45));
    CHECK(findPad(result.project, "device.sampler", "pad.kick")->outputTrackId.empty());
    CHECK(findPad(result.project, "device.sampler", "pad.snare")->gain == doctest::Approx(0.65));
    const auto& pads = findDevice(result.project, "device.sampler")->pads;
    REQUIRE(pads.size() == 2);
    CHECK(pads[0].id == "pad.snare");
    CHECK(pads[1].id == "pad.kick");
}

TEST_CASE("device deletion conflicts with edits to its pads and both choices resolve cleanly") {
    const Project base = samplerFixture();
    const ChangeSelector deviceDelete{ChangeEntity::device, "device.sampler", "$entity", {}, {},
                                      std::nullopt, std::nullopt};
    Project editedPad = base;
    findPad(editedPad, "device.sampler", "pad.kick")->gain = 0.45;
    const auto padChanges = diff(base, editedPad);
    const Change* padGain = findChange(padChanges, ChangeEntity::pad, "pad.kick", "gain");
    REQUIRE(padGain != nullptr);

    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    const auto deleteVsEdit = merge(base, editedPad, deletedDevice);
    CHECK_FALSE(deleteVsEdit.ok());
    REQUIRE(!deleteVsEdit.conflicts.empty());
    CHECK(deleteVsEdit.conflicts.front().selector == deviceDelete);
    CHECK(deleteVsEdit.conflicts.front().reason == "delete_modified_object");
    CHECK(deleteVsEdit.errors.empty());
    CHECK(findPad(deleteVsEdit.project, "device.sampler", "pad.kick")->gain == doctest::Approx(0.45));
    CHECK(std::find(findTrack(deleteVsEdit.project, "track.kick")->deviceIds.begin(),
                    findTrack(deleteVsEdit.project, "track.kick")->deviceIds.end(),
                    "device.sampler") != findTrack(deleteVsEdit.project, "track.kick")->deviceIds.end());

    MergeOptions keepCurrent;
    keepCurrent.selections = {{deviceDelete, SelectionDecision::keepCurrent}};
    const auto kept = merge(base, editedPad, deletedDevice, keepCurrent);
    REQUIRE(kept.ok());
    CHECK(findPad(kept.project, "device.sampler", "pad.kick")->gain == doctest::Approx(0.45));
    CHECK(std::find(findTrack(kept.project, "track.kick")->deviceIds.begin(),
                    findTrack(kept.project, "track.kick")->deviceIds.end(),
                    "device.sampler") != findTrack(kept.project, "track.kick")->deviceIds.end());

    MergeOptions takeCandidate;
    takeCandidate.selections = {{deviceDelete, SelectionDecision::takeCandidate}};
    const auto removed = merge(base, editedPad, deletedDevice, takeCandidate);
    REQUIRE(removed.ok());
    CHECK(findDevice(removed.project, "device.sampler") == nullptr);
    CHECK(std::find(findTrack(removed.project, "track.kick")->deviceIds.begin(),
                    findTrack(removed.project, "track.kick")->deviceIds.end(),
                    "device.sampler") == findTrack(removed.project, "track.kick")->deviceIds.end());

    const auto editVsDelete = merge(base, deletedDevice, editedPad);
    CHECK_FALSE(editVsDelete.ok());
    REQUIRE(!editVsDelete.conflicts.empty());
    CHECK(editVsDelete.conflicts.front().selector == padGain->selector);
    CHECK(editVsDelete.conflicts.front().reason == "overlapping_edit");
    CHECK(editVsDelete.errors.empty());
    CHECK(findDevice(editVsDelete.project, "device.sampler") == nullptr);

    MergeOptions keepDeletedCurrent;
    keepDeletedCurrent.selections = {{padGain->selector, SelectionDecision::keepCurrent}};
    const auto keptDeleted = merge(base, deletedDevice, editedPad, keepDeletedCurrent);
    REQUIRE(keptDeleted.ok());
    CHECK(findDevice(keptDeleted.project, "device.sampler") == nullptr);

    MergeOptions restoreCandidate;
    restoreCandidate.selections = {{padGain->selector, SelectionDecision::takeCandidate}};
    const auto restored = merge(base, deletedDevice, editedPad, restoreCandidate);
    REQUIRE(restored.ok());
    CHECK(findPad(restored.project, "device.sampler", "pad.kick")->gain == doctest::Approx(0.45));
    CHECK(std::find(findTrack(restored.project, "track.kick")->deviceIds.begin(),
                    findTrack(restored.project, "track.kick")->deviceIds.end(),
                    "device.sampler") != findTrack(restored.project, "track.kick")->deviceIds.end());

    Project missingOwner = deletedDevice;
    removeDevice(missingOwner, "device.env");
    missingOwner.tracks.erase(std::remove_if(missingOwner.tracks.begin(), missingOwner.tracks.end(),
                                             [](const Track& track) {
        return track.id == "track.kick";
    }), missingOwner.tracks.end());
    const auto noOwner = merge(base, missingOwner, editedPad, restoreCandidate);
    CHECK_FALSE(noOwner.ok());
    REQUIRE(!noOwner.conflicts.empty());
    CHECK(noOwner.conflicts.front().reason == "missing_pad_parent_owner");
    CHECK(noOwner.errors.empty());
    CHECK(findDevice(noOwner.project, "device.sampler") == nullptr);
}

TEST_CASE("device deletion and pad edits under unrelated parents remain disjoint") {
    Project base = samplerFixture();
    Device other = *findDevice(base, "device.sampler");
    other.id = "device.other";
    other.pads.front().id = "pad.other";
    other.pads.back().id = "pad.other.snare";
    base.devices.push_back(other);
    findTrack(base, "track.kick")->deviceIds.push_back("device.other");

    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    Project editedOtherPad = base;
    findPad(editedOtherPad, "device.other", "pad.other")->gain = 0.3;

    const auto merged = merge(base, editedOtherPad, deletedDevice);
    REQUIRE(merged.ok());
    CHECK(findDevice(merged.project, "device.sampler") == nullptr);
    CHECK(findPad(merged.project, "device.other", "pad.other")->gain == doctest::Approx(0.3));
}

TEST_CASE("keeping a deleted device does not attach it to another track") {
    const Project base = samplerFixture();
    Project current = base;
    findPad(current, "device.sampler", "pad.kick")->gain = 0.4;
    Project candidate = base;
    removeDevice(candidate, "device.sampler");
    Device extra;
    extra.id = "device.lead-extra";
    extra.kind = "filter";
    candidate.devices.push_back(extra);
    findTrack(candidate, "track.lead")->deviceIds.push_back(extra.id);

    const auto merged = merge(base, current, candidate);
    CHECK_FALSE(merged.ok());
    REQUIRE(!merged.conflicts.empty());
    CHECK(merged.errors.empty());
    CHECK(findDevice(merged.project, "device.sampler") != nullptr);
    CHECK(findDevice(merged.project, "device.lead-extra") != nullptr);
    CHECK(std::find(findTrack(merged.project, "track.kick")->deviceIds.begin(),
                    findTrack(merged.project, "track.kick")->deviceIds.end(),
                    "device.sampler") != findTrack(merged.project, "track.kick")->deviceIds.end());
    const auto& leadIds = findTrack(merged.project, "track.lead")->deviceIds;
    CHECK(std::find(leadIds.begin(), leadIds.end(), "device.lead-extra") != leadIds.end());
    CHECK(std::find(leadIds.begin(), leadIds.end(), "device.sampler") == leadIds.end());
}

TEST_CASE("taking a pad edit restores a device to its explicitly selected owner") {
    const Project base = samplerFixture();
    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    Project movedDevice = base;
    auto* source = findTrack(movedDevice, "track.kick");
    source->deviceIds.erase(std::remove(source->deviceIds.begin(), source->deviceIds.end(),
                                        "device.sampler"), source->deviceIds.end());
    findTrack(movedDevice, "track.lead")->deviceIds.push_back("device.sampler");
    findPad(movedDevice, "device.sampler", "pad.kick")->gain = 0.4;
    const auto candidateChanges = diff(base, movedDevice);
    const Change* padGain = findChange(candidateChanges, ChangeEntity::pad, "pad.kick", "gain");
    const Change* newOwner = findChange(candidateChanges, ChangeEntity::track,
                                        "track.lead", "device_ids");
    REQUIRE(padGain != nullptr);
    REQUIRE(newOwner != nullptr);

    MergeOptions selections;
    selections.selectAll = false;
    selections.selections = {{padGain->selector, SelectionDecision::takeCandidate},
                             {newOwner->selector, SelectionDecision::takeCandidate}};
    const auto merged = merge(base, deletedDevice, movedDevice, selections);
    REQUIRE(merged.ok());
    CHECK(findPad(merged.project, "device.sampler", "pad.kick")->gain == doctest::Approx(0.4));
    const auto* lead = findTrack(merged.project, "track.lead");
    const auto* kick = findTrack(merged.project, "track.kick");
    CHECK(std::find(lead->deviceIds.begin(), lead->deviceIds.end(), "device.sampler") !=
          lead->deviceIds.end());
    CHECK(std::find(kick->deviceIds.begin(), kick->deviceIds.end(), "device.sampler") ==
          kick->deviceIds.end());
}

TEST_CASE("selected pad recovery uses ancestor bindings and pad order") {
    const Project base = samplerFixture();
    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    Project candidate = base;
    findPad(candidate, "device.sampler", "pad.kick")->assetId = "asset.snare";
    findPad(candidate, "device.sampler", "pad.kick")->gain = 0.4;
    std::reverse(findDevice(candidate, "device.sampler")->pads.begin(),
                 findDevice(candidate, "device.sampler")->pads.end());
    const auto candidateChanges = diff(base, candidate);
    const Change* padAsset = findChange(candidateChanges, ChangeEntity::pad,
                                        "pad.kick", "asset_id");
    const Change* padGain = findChange(candidateChanges, ChangeEntity::pad,
                                        "pad.kick", "gain");
    const Change* padOrder = findChange(candidateChanges, ChangeEntity::device,
                                        "device.sampler", "pads/order");
    REQUIRE(padAsset != nullptr);
    REQUIRE(padGain != nullptr);
    REQUIRE(padOrder != nullptr);

    MergeOptions selections;
    selections.selectAll = false;
    selections.selections = {{padAsset->selector, SelectionDecision::takeCandidate},
                             {padGain->selector, SelectionDecision::takeCandidate},
                             {padOrder->selector, SelectionDecision::takeCandidate}};
    const auto merged = merge(base, deletedDevice, candidate, selections);
    REQUIRE(merged.ok());
    CHECK(findPad(merged.project, "device.sampler", "pad.kick")->assetId == "asset.snare");
    CHECK(findPad(merged.project, "device.sampler", "pad.kick")->gain == doctest::Approx(0.4));
    REQUIRE(findDevice(merged.project, "device.sampler")->pads.size() == 2);
    CHECK(findDevice(merged.project, "device.sampler")->pads.front().id == "pad.snare");
}

TEST_CASE("selecting deletion of a pad does not restore its deleted device") {
    const Project base = samplerFixture();
    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    Project deletedPad = base;
    auto* sampler = findDevice(deletedPad, "device.sampler");
    sampler->pads.erase(std::remove_if(sampler->pads.begin(), sampler->pads.end(),
                                       [](const SamplePad& pad) { return pad.id == "pad.kick"; }),
                        sampler->pads.end());
    const ChangeSelector padDelete{ChangeEntity::pad, "pad.kick", "$entity", {},
                                   "device.sampler", std::nullopt, std::nullopt};
    const auto merged = selectiveMerge(base, deletedDevice, deletedPad,
                                       {{padDelete, SelectionDecision::takeCandidate}});
    REQUIRE(merged.ok());
    CHECK(findDevice(merged.project, "device.sampler") == nullptr);
}

TEST_CASE("selected sibling pad deletion survives recovering its deleted device") {
    const Project base = samplerFixture();
    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    Project candidate = base;
    findPad(candidate, "device.sampler", "pad.kick")->gain = 0.4;
    auto* sampler = findDevice(candidate, "device.sampler");
    sampler->pads.erase(std::remove_if(sampler->pads.begin(), sampler->pads.end(),
                                       [](const SamplePad& pad) { return pad.id == "pad.snare"; }),
                        sampler->pads.end());
    const auto changes = diff(base, candidate);
    const Change* gain = findChange(changes, ChangeEntity::pad, "pad.kick", "gain");
    const Change* deletion = findChange(changes, ChangeEntity::pad, "pad.snare", "$entity");
    REQUIRE(gain != nullptr);
    REQUIRE(deletion != nullptr);

    MergeOptions selections;
    selections.selectAll = false;
    selections.selections = {{gain->selector, SelectionDecision::takeCandidate},
                             {deletion->selector, SelectionDecision::takeCandidate}};
    const auto merged = merge(base, deletedDevice, candidate, selections);
    REQUIRE(merged.ok());
    const Device* recovered = findDevice(merged.project, "device.sampler");
    REQUIRE(recovered != nullptr);
    REQUIRE(recovered->pads.size() == 1);
    CHECK(recovered->pads.front().id == "pad.kick");
    CHECK(recovered->pads.front().gain == doctest::Approx(0.4));
}

TEST_CASE("recovery is attached to an explicitly selected new owner track") {
    const Project base = samplerFixture();
    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    Project candidate = base;
    auto* oldOwner = findTrack(candidate, "track.kick");
    oldOwner->deviceIds.erase(std::remove(oldOwner->deviceIds.begin(), oldOwner->deviceIds.end(),
                                          "device.sampler"), oldOwner->deviceIds.end());
    Track newOwner;
    newOwner.id = "track.new-owner";
    newOwner.name = "New owner";
    newOwner.kind = TrackKind::instrument;
    newOwner.order = 4;
    newOwner.outputId = "track.master";
    newOwner.deviceIds = {"device.sampler"};
    candidate.tracks.push_back(newOwner);
    findPad(candidate, "device.sampler", "pad.kick")->gain = 0.4;
    const auto changes = diff(base, candidate);
    const Change* gain = findChange(changes, ChangeEntity::pad, "pad.kick", "gain");
    const Change* ownerAddition = findChange(changes, ChangeEntity::track,
                                             "track.new-owner", "$entity");
    REQUIRE(gain != nullptr);
    REQUIRE(ownerAddition != nullptr);

    MergeOptions selections;
    selections.selectAll = false;
    selections.selections = {{gain->selector, SelectionDecision::takeCandidate},
                             {ownerAddition->selector, SelectionDecision::takeCandidate}};
    const auto merged = merge(base, deletedDevice, candidate, selections);
    REQUIRE(merged.ok());
    CHECK(findPad(merged.project, "device.sampler", "pad.kick")->gain ==
          doctest::Approx(0.4));
    const Track* owner = findTrack(merged.project, "track.new-owner");
    REQUIRE(owner != nullptr);
    CHECK(std::find(owner->deviceIds.begin(), owner->deviceIds.end(), "device.sampler") !=
          owner->deviceIds.end());
    CHECK(std::find(findTrack(merged.project, "track.kick")->deviceIds.begin(),
                    findTrack(merged.project, "track.kick")->deviceIds.end(),
                    "device.sampler") == findTrack(merged.project, "track.kick")->deviceIds.end());
}

TEST_CASE("multi-source device deletion and pad edits conflict independent of contribution order") {
    const Project base = samplerFixture();
    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    Project editedPad = base;
    findPad(editedPad, "device.sampler", "pad.kick")->gain = 0.35;

    const auto deleteChanges = diff(base, deletedDevice);
    const auto padChanges = diff(base, editedPad);
    const Change* deviceDelete = findChange(deleteChanges, ChangeEntity::device,
                                            "device.sampler", "$entity");
    const Change* trackChain = findChange(deleteChanges, ChangeEntity::track,
                                          "track.kick", "device_ids");
    const Change* padGain = findChange(padChanges, ChangeEntity::pad, "pad.kick", "gain");
    REQUIRE(deviceDelete != nullptr);
    REQUIRE(trackChain != nullptr);
    REQUIRE(padGain != nullptr);

    const MergeContribution deletion{base, deletedDevice,
        {{deviceDelete->selector, SelectionDecision::takeCandidate},
         {trackChain->selector, SelectionDecision::takeCandidate}}};
    const MergeContribution padEdit{base, editedPad,
        {{padGain->selector, SelectionDecision::takeCandidate}}};
    const auto deleteThenEdit = mergeContributions(base, {deletion, padEdit});
    CHECK_FALSE(deleteThenEdit.ok());
    REQUIRE(!deleteThenEdit.conflicts.empty());
    CHECK(deleteThenEdit.conflicts.front().reason == "multi_source_conflict");
    CHECK(deleteThenEdit.errors.empty());
    CHECK(findDevice(deleteThenEdit.project, "device.sampler") != nullptr);
    CHECK(findPad(deleteThenEdit.project, "device.sampler", "pad.kick")->gain ==
          doctest::Approx(findPad(base, "device.sampler", "pad.kick")->gain));
    const auto editThenDelete = mergeContributions(base, {padEdit, deletion});
    CHECK_FALSE(editThenDelete.ok());
    REQUIRE(!editThenDelete.conflicts.empty());
    CHECK(editThenDelete.conflicts.front().reason == "multi_source_conflict");
    CHECK(editThenDelete.errors.empty());
    CHECK(findDevice(editThenDelete.project, "device.sampler") != nullptr);
    CHECK(findPad(editThenDelete.project, "device.sampler", "pad.kick")->gain ==
          doctest::Approx(findPad(base, "device.sampler", "pad.kick")->gain));

    const MergeContribution keepDeletion{base, deletedDevice,
        {{deviceDelete->selector, SelectionDecision::keepCurrent}}};
    const MergeContribution keepPadEdit{base, editedPad,
        {{padGain->selector, SelectionDecision::keepCurrent}}};
    const auto keepDevice = mergeContributions(base, {keepDeletion, padEdit});
    REQUIRE(keepDevice.ok());
    CHECK(findPad(keepDevice.project, "device.sampler", "pad.kick")->gain ==
          doctest::Approx(0.35));
    const auto deleteDevice = mergeContributions(base, {deletion, keepPadEdit});
    REQUIRE(deleteDevice.ok());
    CHECK(findDevice(deleteDevice.project, "device.sampler") == nullptr);
    CHECK(std::find(findTrack(deleteDevice.project, "track.kick")->deviceIds.begin(),
                    findTrack(deleteDevice.project, "track.kick")->deviceIds.end(),
                    "device.sampler") == findTrack(deleteDevice.project, "track.kick")->deviceIds.end());
}

TEST_CASE("multi-source pad recovery conflicts with a competing owner chain edit") {
    const Project base = samplerFixture();
    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    Project padEdit = base;
    findPad(padEdit, "device.sampler", "pad.kick")->gain = 0.4;
    const auto padChanges = diff(base, padEdit);
    const Change* padGain = findChange(padChanges, ChangeEntity::pad, "pad.kick", "gain");
    REQUIRE(padGain != nullptr);

    Project chainEdit = deletedDevice;
    Device extra;
    extra.id = "device.extra";
    extra.kind = "filter";
    chainEdit.devices.push_back(extra);
    findTrack(chainEdit, "track.kick")->deviceIds.push_back(extra.id);
    const auto chainChanges = diff(deletedDevice, chainEdit);
    const Change* deviceAdd = findChange(chainChanges, ChangeEntity::device,
                                         "device.extra", "$entity");
    const Change* trackChain = findChange(chainChanges, ChangeEntity::track,
                                          "track.kick", "device_ids");
    REQUIRE(deviceAdd != nullptr);
    REQUIRE(trackChain != nullptr);

    const MergeContribution recover{base, padEdit,
        {{padGain->selector, SelectionDecision::takeCandidate}}};
    const MergeContribution attach{deletedDevice, chainEdit,
        {{deviceAdd->selector, SelectionDecision::takeCandidate},
         {trackChain->selector, SelectionDecision::takeCandidate}}};
    for (const auto& contributions : {
             std::vector<MergeContribution>{recover, attach},
             std::vector<MergeContribution>{attach, recover}}) {
        const auto merged = mergeContributions(deletedDevice, contributions);
        CHECK_FALSE(merged.ok());
        REQUIRE(!merged.conflicts.empty());
        CHECK(merged.conflicts.front().reason == "multi_source_conflict");
        CHECK(merged.errors.empty());
        CHECK(findDevice(merged.project, "device.sampler") == nullptr);
    }
}

TEST_CASE("multi-source pad recovery conflicts with a sibling pad deletion") {
    const Project base = samplerFixture();
    Project deletedDevice = base;
    removeDevice(deletedDevice, "device.sampler");
    Project editedKick = base;
    findPad(editedKick, "device.sampler", "pad.kick")->gain = 0.4;
    Project deletedSnare = base;
    auto* sampler = findDevice(deletedSnare, "device.sampler");
    sampler->pads.erase(std::remove_if(sampler->pads.begin(), sampler->pads.end(),
                                       [](const SamplePad& pad) { return pad.id == "pad.snare"; }),
                        sampler->pads.end());
    const auto kickChanges = diff(base, editedKick);
    const auto snareChanges = diff(base, deletedSnare);
    const Change* kickGain = findChange(kickChanges, ChangeEntity::pad, "pad.kick", "gain");
    const Change* snareDelete = findChange(snareChanges, ChangeEntity::pad,
                                           "pad.snare", "$entity");
    REQUIRE(kickGain != nullptr);
    REQUIRE(snareDelete != nullptr);

    const MergeContribution recover{base, editedKick,
        {{kickGain->selector, SelectionDecision::takeCandidate}}};
    const MergeContribution removeSibling{base, deletedSnare,
        {{snareDelete->selector, SelectionDecision::takeCandidate}}};
    for (const auto& contributions : {
             std::vector<MergeContribution>{recover, removeSibling},
             std::vector<MergeContribution>{removeSibling, recover}}) {
        const auto merged = mergeContributions(deletedDevice, contributions);
        CHECK_FALSE(merged.ok());
        REQUIRE(!merged.conflicts.empty());
        CHECK(merged.conflicts.front().reason == "multi_source_conflict");
        CHECK(merged.errors.empty());
        CHECK(findDevice(merged.project, "device.sampler") == nullptr);
    }
}

TEST_CASE("multi-source recovery rejects divergent device origins and owners") {
    const Project firstBase = samplerFixture();
    Project secondBase = firstBase;
    auto* oldOwner = findTrack(secondBase, "track.kick");
    oldOwner->deviceIds.erase(std::remove(oldOwner->deviceIds.begin(), oldOwner->deviceIds.end(),
                                          "device.sampler"), oldOwner->deviceIds.end());
    findTrack(secondBase, "track.lead")->deviceIds.push_back("device.sampler");
    findPad(secondBase, "device.sampler", "pad.kick")->gain = 0.6;

    Project deletedDevice = secondBase;
    removeDevice(deletedDevice, "device.sampler");
    Project firstEdit = firstBase;
    findPad(firstEdit, "device.sampler", "pad.kick")->gain = 0.4;
    Project secondEdit = secondBase;
    findPad(secondEdit, "device.sampler", "pad.snare")->gain = 0.7;
    const auto firstChanges = diff(firstBase, firstEdit);
    const auto secondChanges = diff(secondBase, secondEdit);
    const Change* firstGain = findChange(firstChanges, ChangeEntity::pad, "pad.kick", "gain");
    const Change* secondGain = findChange(secondChanges, ChangeEntity::pad, "pad.snare", "gain");
    REQUIRE(firstGain != nullptr);
    REQUIRE(secondGain != nullptr);

    const MergeContribution first{firstBase, firstEdit,
        {{firstGain->selector, SelectionDecision::takeCandidate}}};
    const MergeContribution second{secondBase, secondEdit,
        {{secondGain->selector, SelectionDecision::takeCandidate}}};
    for (const auto& contributions : {
             std::vector<MergeContribution>{first, second},
             std::vector<MergeContribution>{second, first}}) {
        const auto merged = mergeContributions(deletedDevice, contributions);
        CHECK_FALSE(merged.ok());
        REQUIRE(!merged.conflicts.empty());
        CHECK(merged.conflicts.front().reason == "multi_source_conflict");
        CHECK(merged.errors.empty());
        CHECK(findDevice(merged.project, "device.sampler") == nullptr);
    }
}

TEST_CASE("P2 selecting a pad asset reference imports its binding and protects resolved asset values") {
    const Project base = samplerFixture();
    Project candidate = base;
    candidate.assets.push_back(sampleAsset("asset.new", "hash:new", "samples/new.wav", 1200));
    findDevice(candidate, "device.sampler")->assetIds.push_back("asset.new");
    findPad(candidate, "device.sampler", "pad.kick")->assetId = "asset.new";

    Project ours = base;
    findPad(ours, "device.sampler", "pad.snare")->gain = 0.7;
    const ChangeSelector assetRef{ChangeEntity::pad, "pad.kick", "asset_id", {}, "device.sampler",
                                  std::nullopt, std::nullopt};
    const auto imported = selectiveMerge(base, ours, candidate,
                                         {{assetRef, SelectionDecision::takeCandidate}});
    REQUIRE(imported.ok());
    CHECK(findPad(imported.project, "device.sampler", "pad.kick")->assetId == "asset.new");
    CHECK(findPad(imported.project, "device.sampler", "pad.snare")->gain == doctest::Approx(0.7));
    REQUIRE(assetById(imported.project, "asset.new") != nullptr);
    CHECK(deviceContainsAsset(imported.project, "device.sampler", "asset.new"));

    Project sameResolved = base;
    sameResolved.assets.push_back(sampleAsset("asset.new", "hash:new", "different/location.wav", 1200));
    findDevice(sameResolved, "device.sampler")->assetIds.push_back("asset.new");
    const auto same = selectiveMerge(base, sameResolved, candidate,
                                     {{assetRef, SelectionDecision::takeCandidate}});
    REQUIRE(same.ok());
    CHECK(findPad(same.project, "device.sampler", "pad.kick")->assetId == "asset.new");
    CHECK(assetById(same.project, "asset.new")->uri == "different/location.wav");

    Project differentResolved = base;
    differentResolved.assets.push_back(sampleAsset("asset.new", "hash:other", "samples/other.wav", 1200));
    findDevice(differentResolved, "device.sampler")->assetIds.push_back("asset.new");
    const auto mismatch = selectiveMerge(base, differentResolved, candidate,
                                         {{assetRef, SelectionDecision::takeCandidate}});
    CHECK_FALSE(mismatch.ok());
    REQUIRE(!mismatch.conflicts.empty());
    CHECK(mismatch.conflicts.front().reason == "asset_resolution_conflict");
    CHECK(findPad(mismatch.project, "device.sampler", "pad.kick")->assetId == "asset.kick");
}

TEST_CASE("P2 blocking a referenced asset or bus deletion, and selecting dependents together") {
    const Project base = samplerFixture();
    Project removeAsset = base;
    auto* sampler = findDevice(removeAsset, "device.sampler");
    sampler->pads.erase(std::remove_if(sampler->pads.begin(), sampler->pads.end(),
                                       [](const SamplePad& pad) { return pad.id == "pad.kick"; }),
                        sampler->pads.end());
    sampler->assetIds.erase(std::remove(sampler->assetIds.begin(), sampler->assetIds.end(), "asset.kick"),
                            sampler->assetIds.end());
    removeAsset.assets.erase(std::remove_if(removeAsset.assets.begin(), removeAsset.assets.end(),
                                             [](const Asset& asset) { return asset.id == "asset.kick"; }),
                             removeAsset.assets.end());
    const ChangeSelector padDelete{ChangeEntity::pad, "pad.kick", "$entity", {}, "device.sampler",
                                   std::nullopt, std::nullopt};
    const ChangeSelector bindingDelete{ChangeEntity::device, "device.sampler", "asset_ids", "asset.kick", {},
                                       std::nullopt, std::nullopt};
    const ChangeSelector assetDelete{ChangeEntity::asset, "asset.kick", "$entity", {}, {}, std::nullopt, std::nullopt};

    const auto blockedAsset = selectiveMerge(base, base, removeAsset,
                                             {{assetDelete, SelectionDecision::takeCandidate}});
    CHECK_FALSE(blockedAsset.ok());
    REQUIRE(!blockedAsset.errors.empty());
    CHECK(assetById(blockedAsset.project, "asset.kick") != nullptr);

    const auto removedTogether = selectiveMerge(base, base, removeAsset,
        {{padDelete, SelectionDecision::takeCandidate},
         {bindingDelete, SelectionDecision::takeCandidate},
         {assetDelete, SelectionDecision::takeCandidate}});
    REQUIRE(removedTogether.ok());
    CHECK(assetById(removedTogether.project, "asset.kick") == nullptr);
    CHECK(findPad(removedTogether.project, "device.sampler", "pad.kick") == nullptr);

    Project removeBus = base;
    removeBus.tracks.erase(std::remove_if(removeBus.tracks.begin(), removeBus.tracks.end(),
                                          [](const Track& track) { return track.id == "track.bus"; }),
                           removeBus.tracks.end());
    findPad(removeBus, "device.sampler", "pad.kick")->outputTrackId.clear();
    const ChangeSelector busDelete{ChangeEntity::track, "track.bus", "$entity", {}, {}, std::nullopt, std::nullopt};
    const ChangeSelector padOutput{ChangeEntity::pad, "pad.kick", "output_track_id", {}, "device.sampler",
                                   std::nullopt, std::nullopt};
    const auto blockedBus = selectiveMerge(base, base, removeBus,
                                           {{busDelete, SelectionDecision::takeCandidate}});
    CHECK_FALSE(blockedBus.ok());
    REQUIRE(!blockedBus.errors.empty());
    CHECK(findTrack(blockedBus.project, "track.bus") != nullptr);

    const auto removeBusTogether = selectiveMerge(base, base, removeBus,
        {{busDelete, SelectionDecision::takeCandidate},
         {padOutput, SelectionDecision::takeCandidate}});
    REQUIRE(removeBusTogether.ok());
    CHECK(findTrack(removeBusTogether.project, "track.bus") == nullptr);
    CHECK(findPad(removeBusTogether.project, "device.sampler", "pad.kick")->outputTrackId.empty());
}

TEST_CASE("SPEC 01 A+B contributions publish one net reversible diff and retain manual 9600 Hz") {
    Project base = projectFixture();
    Device upperSaw;
    upperSaw.id = "device.upper-saw";
    upperSaw.kind = "synth";
    upperSaw.parameters = {{"detune_cents", 0.0}};
    base.devices.push_back(upperSaw);
    findTrack(base, "track.lead")->deviceIds.push_back("device.upper-saw");

    Clip kickMovement;
    kickMovement.id = "clip.kick-movement";
    kickMovement.trackId = "track.kick";
    kickMovement.start = MusicalTime{0};
    kickMovement.length = MusicalTime{4};
    kickMovement.patternId = "pattern.shared";
    base.clips.push_back(kickMovement);

    Project current = base;
    *findParameter(current, {"device.filter", "cutoff_hz"}) = 9600.0;

    Project candidateA = base;
    findDevice(candidateA, "device.upper-saw")->parameters["detune_cents"] = 12.0;
    Project candidateB = base;
    findClip(candidateB, "clip.kick-movement")->start = MusicalTime{2};

    const ChangeSelector detune{ChangeEntity::device, "device.upper-saw", "parameters",
                                "detune_cents", {}, std::nullopt, std::nullopt};
    const ChangeSelector movement{ChangeEntity::clip, "clip.kick-movement", "start",
                                  {}, {}, std::nullopt, std::nullopt};
    const std::vector<MergeContribution> contributions{
        {base, candidateA, {{detune, SelectionDecision::takeCandidate}}},
        {base, candidateB, {{movement, SelectionDecision::takeCandidate}}},
    };
    const auto combined = mergeContributions(current, contributions);
    REQUIRE(combined.ok());
    CHECK(*findParameter(combined.project, {"device.filter", "cutoff_hz"}) == doctest::Approx(9600.0));
    CHECK(*findParameter(combined.project, {"device.upper-saw", "detune_cents"}) == doctest::Approx(12.0));
    CHECK(findClip(combined.project, "clip.kick-movement")->start == MusicalTime{2});
    REQUIRE(combined.candidateChanges.size() == 2);

    const auto undone = reverse(combined.project, current, combined.project);
    REQUIRE(undone.ok());
    CHECK(*findParameter(undone.project, {"device.filter", "cutoff_hz"}) == doctest::Approx(9600.0));
    CHECK(*findParameter(undone.project, {"device.upper-saw", "detune_cents"}) == doctest::Approx(0.0));
    CHECK(findClip(undone.project, "clip.kick-movement")->start == MusicalTime{0});
}

TEST_CASE("multi-source merge coalesces identical selections and conflicts on different values") {
    const Project base = projectFixture();
    Project current = base;
    *findParameter(current, {"device.filter", "cutoff_hz"}) = 9600.0;
    const ChangeSelector cutoff{ChangeEntity::device, "device.filter", "parameters",
                                "cutoff_hz", {}, std::nullopt, std::nullopt};

    Project candidateA = base;
    Project candidateB = base;
    *findParameter(candidateA, {"device.filter", "cutoff_hz"}) = 11000.0;
    *findParameter(candidateB, {"device.filter", "cutoff_hz"}) = 11000.0;
    const std::vector<MergeContribution> same{
        {base, candidateA, {{cutoff, SelectionDecision::takeCandidate}}},
        {base, candidateB, {{cutoff, SelectionDecision::takeCandidate}}},
    };
    const auto coalesced = mergeContributions(current, same);
    REQUIRE(coalesced.ok());
    CHECK(*findParameter(coalesced.project, {"device.filter", "cutoff_hz"}) == doctest::Approx(11000.0));
    REQUIRE(coalesced.candidateChanges.size() == 1);

    *findParameter(candidateB, {"device.filter", "cutoff_hz"}) = 12000.0;
    const std::vector<MergeContribution> different{
        {base, candidateA, {{cutoff, SelectionDecision::takeCandidate}}},
        {base, candidateB, {{cutoff, SelectionDecision::takeCandidate}}},
    };
    const auto conflict = mergeContributions(current, different);
    CHECK_FALSE(conflict.ok());
    REQUIRE(!conflict.conflicts.empty());
    CHECK(conflict.conflicts.front().reason == "multi_source_conflict");
    CHECK(*findParameter(conflict.project, {"device.filter", "cutoff_hz"}) == doctest::Approx(9600.0));
    CHECK(conflict.applied.empty());
}

TEST_CASE("multi-source merge blocks a bus deletion without its selected pad dependent") {
    const Project base = samplerFixture();
    Project candidate = base;
    candidate.tracks.erase(std::remove_if(candidate.tracks.begin(), candidate.tracks.end(),
                                          [](const Track& track) { return track.id == "track.bus"; }),
                           candidate.tracks.end());
    findPad(candidate, "device.sampler", "pad.kick")->outputTrackId.clear();
    const ChangeSelector busDelete{ChangeEntity::track, "track.bus", "$entity", {}, {},
                                   std::nullopt, std::nullopt};
    const std::vector<MergeContribution> contributions{
        {base, candidate, {{busDelete, SelectionDecision::takeCandidate}}},
    };
    const auto blocked = mergeContributions(base, contributions);
    CHECK_FALSE(blocked.ok());
    REQUIRE(!blocked.errors.empty());
    CHECK(findTrack(blocked.project, "track.bus") != nullptr);
    CHECK(findPad(blocked.project, "device.sampler", "pad.kick")->outputTrackId == "track.bus");
    CHECK(blocked.applied.empty());
}

TEST_CASE("multi-source merge requires explicit selections") {
    const Project base = projectFixture();
    Project candidate = base;
    *findParameter(candidate, {"device.filter", "cutoff_hz"}) = 11000.0;
    const auto implicit = mergeContributions(base, {{base, candidate, {}}});
    CHECK_FALSE(implicit.ok());
    REQUIRE(!implicit.errors.empty());
    CHECK(implicit.errors.front().code == "explicit_selection_required");
    CHECK(*findParameter(implicit.project, {"device.filter", "cutoff_hz"}) == doctest::Approx(10000.0));
    CHECK(implicit.applied.empty());
}

TEST_CASE("multi-source merge coalesces one asset binding and blocks different resolved bytes") {
    const Project base = samplerFixture();
    Project candidateA = base;
    candidateA.assets.push_back(sampleAsset("asset.shared", "hash:shared", "samples/a.wav", 1200));
    findDevice(candidateA, "device.sampler")->assetIds.push_back("asset.shared");
    findPad(candidateA, "device.sampler", "pad.kick")->assetId = "asset.shared";

    Project candidateB = base;
    candidateB.assets.push_back(sampleAsset("asset.shared", "hash:shared", "samples/alias.wav", 1200));
    findDevice(candidateB, "device.sampler")->assetIds.push_back("asset.shared");
    findPad(candidateB, "device.sampler", "pad.snare")->assetId = "asset.shared";

    const ChangeSelector kickAsset{ChangeEntity::pad, "pad.kick", "asset_id", {}, "device.sampler",
                                   std::nullopt, std::nullopt};
    const ChangeSelector snareAsset{ChangeEntity::pad, "pad.snare", "asset_id", {}, "device.sampler",
                                    std::nullopt, std::nullopt};
    const std::vector<MergeContribution> sameResolved{
        {base, candidateA, {{kickAsset, SelectionDecision::takeCandidate}}},
        {base, candidateB, {{snareAsset, SelectionDecision::takeCandidate}}},
    };
    const auto coalesced = mergeContributions(base, sameResolved);
    REQUIRE(coalesced.ok());
    CHECK(findPad(coalesced.project, "device.sampler", "pad.kick")->assetId == "asset.shared");
    CHECK(findPad(coalesced.project, "device.sampler", "pad.snare")->assetId == "asset.shared");
    REQUIRE(assetById(coalesced.project, "asset.shared") != nullptr);
    CHECK(assetById(coalesced.project, "asset.shared")->contentHash == "hash:shared");
    CHECK(std::count(findDevice(coalesced.project, "device.sampler")->assetIds.begin(),
                     findDevice(coalesced.project, "device.sampler")->assetIds.end(),
                     "asset.shared") == 1);

    Project differentBytes = candidateB;
    differentBytes.assets.back().contentHash = "hash:different";
    const std::vector<MergeContribution> differentResolved{
        {base, candidateA, {{kickAsset, SelectionDecision::takeCandidate}}},
        {base, differentBytes, {{snareAsset, SelectionDecision::takeCandidate}}},
    };
    const auto blocked = mergeContributions(base, differentResolved);
    CHECK_FALSE(blocked.ok());
    REQUIRE(!blocked.conflicts.empty());
    CHECK(findPad(blocked.project, "device.sampler", "pad.kick")->assetId == "asset.kick");
    CHECK(findPad(blocked.project, "device.sampler", "pad.snare")->assetId == "asset.snare");
    CHECK(assetById(blocked.project, "asset.shared") == nullptr);
}

TEST_CASE("multi-source merge conflicts on overlapping automation points atomically") {
    const Project base = projectFixture();
    Project candidateA = base;
    findAutomation(candidateA, "automation.cutoff")->points.insert(
        findAutomation(candidateA, "automation.cutoff")->points.begin() + 2,
        {MusicalTime{3}, 8200.0, {}});
    Project candidateB = base;
    findAutomation(candidateB, "automation.cutoff")->points.insert(
        findAutomation(candidateB, "automation.cutoff")->points.begin() + 2,
        {MusicalTime{5, 2}, 8400.0, {}});

    const auto changesA = diff(base, candidateA);
    const auto changesB = diff(base, candidateB);
    const Change* pointA = findChange(changesA, ChangeEntity::automation, "automation.cutoff", "points", "3/1");
    const Change* pointB = findChange(changesB, ChangeEntity::automation, "automation.cutoff", "points", "5/2");
    REQUIRE(pointA != nullptr);
    REQUIRE(pointB != nullptr);
    const std::vector<MergeContribution> contributions{
        {base, candidateA, {{pointA->selector, SelectionDecision::takeCandidate}}},
        {base, candidateB, {{pointB->selector, SelectionDecision::takeCandidate}}},
    };
    const auto blocked = mergeContributions(base, contributions);
    CHECK_FALSE(blocked.ok());
    REQUIRE(!blocked.conflicts.empty());
    CHECK(blocked.conflicts.front().reason == "multi_source_automation_conflict");
    CHECK(findAutomation(blocked.project, "automation.cutoff")->points.size() == 5);
    CHECK(blocked.applied.empty());
}
