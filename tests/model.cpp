#include <divisi/model.hpp>
#include <divisi/history.hpp>
#include <divisi/timeline_clock.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace {

divisi::Project sampleProject() {
    using namespace divisi;
    Project project;
    project.id = "project.m1";
    project.name = "JSON fixture";
    project.outputs.push_back({"output.main", "Main", 2, {}});

    Track kick;
    kick.id = "track.kick";
    kick.name = "Kick";
    kick.kind = TrackKind::instrument;
    kick.order = 0;
    kick.outputId = "track.master";
    kick.deviceIds = {"device.kick"};
    kick.sends.push_back({"send.kick.lead", "track.lead", 0.5, true, {}, true});

    Track lead;
    lead.id = "track.lead";
    lead.name = "Lead";
    lead.kind = TrackKind::instrument;
    lead.order = 1;
    lead.deviceIds = {"device.lead"};
    lead.faderDb = -2.5;
    lead.pan = 0.25;
    lead.color = "#AA55CC";

    Track audio;
    audio.id = "track.audio";
    audio.name = "Audio";
    audio.kind = TrackKind::audio;
    audio.order = 2;
    audio.outputId = "track.master";

    Track drumBus;
    drumBus.id = "track.drum_bus";
    drumBus.name = "Drum Bus";
    drumBus.kind = TrackKind::bus;
    drumBus.order = 3;
    drumBus.outputId = "track.master";

    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 4;
    master.outputId = "output.main";
    project.tracks = {kick, lead, audio, drumBus, master};

    Device kickDevice;
    kickDevice.id = "device.kick";
    kickDevice.kind = "drums";
    kickDevice.parameters = {{"gain", 0.75}};
    Device leadDevice;
    leadDevice.id = "device.lead";
    leadDevice.kind = "synth";
    leadDevice.parameters = {{"unison", 7.0}};
    leadDevice.sidechainTrackId = "track.kick";
    leadDevice.sidechainPreFader = false;
    project.devices = {kickDevice, leadDevice};

    Note note;
    note.id = "note.lead.0";
    note.start = MusicalTime{1, 3};
    note.length = MusicalTime{7, 4};
    note.pitch = 64;
    note.velocity = 0.83;
    note.channel = 9;
    note.pitchExpression.push_back({MusicalTime{1, 2}, 0.25, {}});
    note.extensions.rawValues["future_note"] = R"({"curve":[1,2,3]})";

    Pattern pattern;
    pattern.id = "pattern.lead";
    pattern.name = "Long note";
    pattern.loopDuration = MusicalTime{4, 1};
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);

    Clip midiClip;
    midiClip.id = "clip.midi";
    midiClip.trackId = "track.lead";
    midiClip.start = MusicalTime{4, 1};
    midiClip.length = MusicalTime{4, 1};
    midiClip.patternId = "pattern.lead";
    project.clips.push_back(midiClip);

    Asset asset;
    asset.id = "asset.kick";
    asset.contentHash = "sha256:fixture";
    asset.mediaType = "audio/wav";
    asset.uri = "assets/kick.wav";
    asset.sampleRate = 48000;
    asset.channels = 1;
    asset.frames = 48000;
    project.assets.push_back(asset);
    project.devices.front().assetIds.push_back("asset.kick");
    SamplePad kickPad;
    kickPad.id = "pad.kick";
    kickPad.key = 36;
    kickPad.assetId = "asset.kick";
    kickPad.startFrame = 0;
    kickPad.endFrame = 24000;
    kickPad.rootKey = 36;
    kickPad.tuningCents = 2.5;
    kickPad.gain = 0.8;
    kickPad.fadeInFrames = 32;
    kickPad.fadeOutFrames = 64;
    kickPad.attackMs = 1.0;
    kickPad.decayMs = 40.0;
    kickPad.sustain = 0.7;
    kickPad.releaseMs = 80.0;
    kickPad.pitchEnvSemitones = 3.0;
    kickPad.pitchEnvDecayMs = 25.0;
    kickPad.chokeGroup = "kick";
    kickPad.outputTrackId = "track.drum_bus";
    SamplePad snarePad;
    snarePad.id = "pad.snare";
    snarePad.key = 38;
    snarePad.assetId = "asset.kick";
    snarePad.startFrame = 24000;
    snarePad.endFrame = 48000;
    snarePad.rootKey = 38;
    snarePad.loop = true;
    snarePad.loopStartFrame = 25000;
    snarePad.loopEndFrame = 47000;
    snarePad.chokeGroup = "snare";
    project.devices.front().pads = {kickPad, snarePad};
    normalizeDeviceAssetIds(project.devices.front());

    Clip audioClip;
    audioClip.id = "clip.audio";
    audioClip.trackId = "track.audio";
    audioClip.timebase = ClipTimebase::absolute;
    audioClip.assetId = "asset.kick";
    audioClip.sourceStartFrame = 100;
    audioClip.sourceEndFrame = 1200;
    audioClip.sourceOffset = MusicalTime{1, 2};
    audioClip.absoluteFrameAnchor = 512;
    audioClip.absoluteDurationFrames = 1100;
    project.clips.push_back(audioClip);

    Automation lane;
    lane.id = "automation.cutoff";
    lane.target = {"device.lead", "filter_cutoff_hz"};
    lane.points = {{MusicalTime{0, 1}, 12000.0, {}}, {MusicalTime{4, 1}, 4200.0, {}}};
    project.automation.push_back(lane);

    Modulation modulation;
    modulation.id = "mod.kick.cutoff";
    modulation.sourceDeviceId = "device.lead";
    modulation.sourcePort = "macro1";
    modulation.target = {"device.lead", "cutoff"};
    modulation.amount = -3.0;
    modulation.mapping = "octaves";
    project.modulations.push_back(modulation);

    project.extensions.rawValues["future_project"] = R"({"version":9,"features":["a","b"]})";
    project.tracks[1].extensions.rawValues["future_track"] = R"(true)";
    return project;
}

} // namespace

TEST_CASE("MusicalTime keeps exact normalized rational positions") {
    using divisi::MusicalTime;
    CHECK((MusicalTime{2, 4} == MusicalTime{1, 2}));
    CHECK((MusicalTime{-6, -8} == MusicalTime{3, 4}));
    CHECK((MusicalTime{1, 3} + MusicalTime{1, 6} == MusicalTime{1, 2}));
    CHECK((MusicalTime{7, 4} - MusicalTime{3, 2} == MusicalTime{1, 4}));
    CHECK((MusicalTime{1, 3} < MusicalTime{1, 2}));
    CHECK((MusicalTime{3, 2}.toString() == "3/2"));
    CHECK_THROWS_AS((MusicalTime{1, 0}), std::invalid_argument);
    CHECK_THROWS_AS((static_cast<void>(MusicalTime{std::numeric_limits<std::int64_t>::max(), 1} + MusicalTime{1, 1})), std::overflow_error);
}

TEST_CASE("Project validation covers typed IDs, routing, assets, and parameter addresses") {
    using namespace divisi;
    auto project = sampleProject();
    CHECK(validate(project).ok());
    project.modulations.front().mapping = "octave";
    CHECK(validate(project).ok());
    auto invalidTime = sampleProject();
    invalidTime.tempoMap.front().at.denominator = 0;
    CHECK_FALSE(validate(invalidTime).ok());
    CHECK(findTrack(project, "track.lead") != nullptr);
    CHECK(findDevice(project, "device.lead") != nullptr);
    CHECK(findPattern(project, "pattern.lead") != nullptr);
    CHECK(findTrack(project, "missing") == nullptr);
    const ParameterAddress address{"device.lead", "cutoff"};
    CHECK(formatParameterAddress(address) == "device.lead/cutoff");
    const auto parsedAddress = parseParameterAddress("device.lead/cutoff");
    CHECK(parsedAddress.deviceId == address.deviceId);
    CHECK(parsedAddress.key == address.key);
    const auto* gain = findParameter(project, {"device.kick", "gain"});
    REQUIRE(gain != nullptr);
    CHECK(*gain == doctest::Approx(0.75));
    CHECK_THROWS_AS((static_cast<void>(parseParameterAddress("bad/address/with/slashes"))), std::invalid_argument);

    project.tracks[0].outputId = "not.a.bus";
    const auto badOutput = validate(project);
    CHECK_FALSE(badOutput.ok());
    CHECK(badOutput.issues.front().code == "invalid_track_output");

    project = sampleProject();
    project.automation.front().target.key = "plugin/unstable-address";
    const auto badAddress = validate(project);
    CHECK_FALSE(badAddress.ok());
    CHECK(std::any_of(badAddress.issues.begin(), badAddress.issues.end(), [](const ValidationIssue& issue) {
        return issue.code == "invalid_address";
    }));
}

TEST_CASE("Project validation rejects distinct timing-map knots that collapse to one sample frame") {
    using namespace divisi;
    auto collapsedTempo = sampleProject();
    collapsedTempo.tempoMap = {
        {MusicalTime{0}, 120.0, {}},
        {MusicalTime{1, 1'000'000}, 90.0, {}},
    };
    auto tempoResult = validate(collapsedTempo);
    CHECK_FALSE(tempoResult.ok());
    CHECK(std::any_of(tempoResult.issues.begin(), tempoResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.code == "unrepresentable_timeline_boundary";
    }));

    auto collapsedMeter = sampleProject();
    collapsedMeter.timeSignatureMap = {
        {MusicalTime{0}, 4, 4, {}},
        {MusicalTime{1, 1'000'000}, 3, 4, {}},
    };
    auto meterResult = validate(collapsedMeter);
    CHECK_FALSE(meterResult.ok());
    CHECK(std::any_of(meterResult.issues.begin(), meterResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.code == "unrepresentable_timeline_boundary";
    }));
}

TEST_CASE("SamplePad validation and asset dependency normalization use stable IDs") {
    using namespace divisi;
    auto project = sampleProject();
    auto* drums = findDevice(project, "device.kick");
    REQUIRE(drums != nullptr);
    CHECK(deviceAssetIdsNormalized(*drums));

    auto duplicateKey = sampleProject();
    findDevice(duplicateKey, "device.kick")->pads[1].key = 36;
    const auto duplicateKeyResult = validate(duplicateKey);
    CHECK(std::any_of(duplicateKeyResult.issues.begin(), duplicateKeyResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.code == "duplicate_pad_key";
    }));

    auto invalidFrames = sampleProject();
    findDevice(invalidFrames, "device.kick")->pads[0].endFrame = 48001;
    const auto invalidFramesResult = validate(invalidFrames);
    CHECK(std::any_of(invalidFramesResult.issues.begin(), invalidFramesResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.code == "sample_frame_out_of_asset";
    }));

    auto invalidOutput = sampleProject();
    findDevice(invalidOutput, "device.kick")->pads[0].outputTrackId = "track.lead";
    const auto invalidOutputResult = validate(invalidOutput);
    CHECK(std::any_of(invalidOutputResult.issues.begin(), invalidOutputResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.code == "invalid_pad_output";
    }));
    auto duplicateId = sampleProject();
    findDevice(duplicateId, "device.kick")->pads[0].id = "note.lead.0";
    const auto duplicateIdResult = validate(duplicateId);
    CHECK(std::any_of(duplicateIdResult.issues.begin(), duplicateIdResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.code == "duplicate_id";
    }));

    auto invalidMidi = sampleProject();
    invalidMidi.patterns[0].notes[0].channel = 16;
    const auto invalidMidiResult = validate(invalidMidi);
    CHECK(std::any_of(invalidMidiResult.issues.begin(), invalidMidiResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.code == "invalid_midi_channel";
    }));

    auto invalidPort = sampleProject();
    invalidPort.modulations[0].sourcePort = "bad/port";
    const auto invalidPortResult = validate(invalidPort);
    CHECK(std::any_of(invalidPortResult.issues.begin(), invalidPortResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.code == "invalid_source_port";
    }));


    Device device;
    device.assetIds = {"wave.z", "wave.a", "wave.z"};
    SamplePad padA;
    padA.assetId = "pad.z";
    SamplePad padB;
    padB.assetId = "pad.a";
    device.pads = {padA, padB};
    normalizeDeviceAssetIds(device);
    CHECK(deviceAssetIdsNormalized(device));
    CHECK((device.assetIds == std::vector<Id>{"wave.z", "wave.a", "pad.a", "pad.z"}));
}

TEST_CASE("Project validation rejects pads on non-sampler devices and invalid pan") {
    using namespace divisi;
    auto nonSamplerPads = sampleProject();
    auto pad = findDevice(nonSamplerPads, "device.kick")->pads.front();
    pad.id = "pad.on_synth";
    auto* synth = findDevice(nonSamplerPads, "device.lead");
    REQUIRE(synth != nullptr);
    synth->pads.push_back(pad);
    synth->assetIds = {"asset.kick"};
    const auto padResult = validate(nonSamplerPads);
    CHECK(std::any_of(padResult.issues.begin(), padResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.path == "devices[1].pads" && issue.code == "invalid_device_kind";
    }));

    auto nonFinitePan = sampleProject();
    findTrack(nonFinitePan, "track.lead")->pan = std::numeric_limits<double>::infinity();
    const auto nonFiniteResult = validate(nonFinitePan);
    CHECK(std::any_of(nonFiniteResult.issues.begin(), nonFiniteResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.path == "tracks[1].pan" && issue.code == "non_finite";
    }));

    auto outOfRangePan = sampleProject();
    findTrack(outOfRangePan, "track.lead")->pan = -1.01;
    const auto outOfRangeResult = validate(outOfRangePan);
    CHECK(std::any_of(outOfRangeResult.issues.begin(), outOfRangeResult.issues.end(), [](const ValidationIssue& issue) {
        return issue.path == "tracks[1].pan" && issue.code == "out_of_range";
    }));
}

TEST_CASE("Project JSON codec is deterministic and preserves unknown fields") {
    using namespace divisi;
    Project project = sampleProject();
    project.revisionId = "revision.codec-fixture";
    project.outputs.front().extensions.rawValues["future_output"] = R"({"shape":"stereo"})";
    project.tracks.front().sends.front().extensions.rawValues["future_send"] = "true";
    findDevice(project, "device.kick")->pads.front().extensions.rawValues["future_pad"] = R"([1,2])";
    project.patterns.front().extensions.rawValues["future_pattern"] = R"("pattern")";
    project.automation.front().extensions.rawValues["future_automation"] = R"({"unit":"future"})";
    project.modulations.front().extensions.rawValues["future_modulation"] = "17";
    project.assets.front().extensions.rawValues["future_asset"] = R"({"opaque":true})";
    CHECK(validate(project).ok());

    const auto encoded = encodeProject(project);
    const auto json = toJson(project);
    const auto kickJson = std::find_if(json.at("devices").begin(), json.at("devices").end(), [](const nlohmann::json& item) {
        return item.at("id") == "device.kick";
    });
    REQUIRE(kickJson != json.at("devices").end());
    REQUIRE(kickJson->contains("pads"));
    CHECK(kickJson->at("pads").size() == 2);
    CHECK(kickJson->at("pads")[0].at("id") == "pad.kick");
    CHECK(kickJson->at("pads")[1].at("id") == "pad.snare");
    CHECK(json.at("patterns")[0].at("notes")[0].at("channel") == 9);
    CHECK(json.at("modulations")[0].at("source_port") == "macro1");
    auto reordered = project;
    std::reverse(reordered.tracks.begin(), reordered.tracks.end());
    std::reverse(reordered.devices.begin(), reordered.devices.end());
    std::reverse(reordered.patterns.begin(), reordered.patterns.end());
    std::reverse(reordered.clips.begin(), reordered.clips.end());
    std::reverse(reordered.automation.begin(), reordered.automation.end());
    std::reverse(reordered.modulations.begin(), reordered.modulations.end());
    std::reverse(reordered.assets.begin(), reordered.assets.end());
    CHECK(encodeProject(reordered) == encoded);
    auto reorderedPads = project;
    auto* reorderedDrums = findDevice(reorderedPads, "device.kick");
    std::reverse(reorderedDrums->pads.begin(), reorderedDrums->pads.end());
    const auto reorderedPadsJson = toJson(reorderedPads);
    const auto reorderedKickJson = std::find_if(reorderedPadsJson.at("devices").begin(), reorderedPadsJson.at("devices").end(), [](const nlohmann::json& item) {
        return item.at("id") == "device.kick";
    });
    REQUIRE(reorderedKickJson != reorderedPadsJson.at("devices").end());
    CHECK(reorderedKickJson->at("pads")[0].at("id") == "pad.snare");
    CHECK(encoded == encodeProject(project));
    const auto decoded = decodeProjectSnapshot(encoded);
    CHECK(decoded.id == project.id);
    const auto* decodedLead = findTrack(decoded, "track.lead");
    REQUIRE(decodedLead != nullptr);
    CHECK(decodedLead->faderDb == doctest::Approx(-2.5));
    CHECK(decodedLead->pan == doctest::Approx(0.25));
    CHECK(decoded.devices[1].sidechainTrackId == "track.kick");
    const auto* decodedDrums = findDevice(decoded, "device.kick");
    REQUIRE(decodedDrums != nullptr);
    REQUIRE(decodedDrums->pads.size() == 2);
    CHECK(decodedDrums->pads[0].id == "pad.kick");
    CHECK(decodedDrums->pads[1].id == "pad.snare");
    CHECK(decodedDrums->assetIds == std::vector<Id>{"asset.kick"});
    CHECK(decoded.patterns[0].notes[0].channel == 9);
    CHECK(decoded.modulations[0].sourcePort == "macro1");
    CHECK((decoded.patterns[0].loopDuration == MusicalTime{4, 1}));
    const auto* decodedAudio = findClip(decoded, "clip.audio");
    REQUIRE(decodedAudio != nullptr);
    CHECK((decodedAudio->sourceOffset == MusicalTime{1, 2}));
    CHECK(decodedAudio->absoluteFrameAnchor == 512);
    CHECK(decoded.extensions.rawValues.at("future_project") == R"({"features":["a","b"],"version":9})");
    CHECK(decoded.outputs.front().extensions.rawValues.at("future_output") == R"({"shape":"stereo"})");
    const auto* decodedKick = findTrack(decoded, "track.kick");
    REQUIRE(decodedKick != nullptr);
    REQUIRE_FALSE(decodedKick->sends.empty());
    CHECK(decodedKick->sends.front().extensions.rawValues.at("future_send") == "true");
    CHECK(findDevice(decoded, "device.kick")->pads.front().extensions.rawValues.at("future_pad") == "[1,2]");
    CHECK(decoded.patterns.front().extensions.rawValues.at("future_pattern") == R"("pattern")");
    CHECK(decoded.automation.front().extensions.rawValues.at("future_automation") == R"({"unit":"future"})");
    CHECK(decoded.modulations.front().extensions.rawValues.at("future_modulation") == "17");
    CHECK(decoded.assets.front().extensions.rawValues.at("future_asset") == R"({"opaque":true})");
    CHECK(toJson(decoded) == toJson(project));
}

TEST_CASE("History uses canonical wire fields while retaining unknown properties as extensions") {
    using namespace divisi;
    const Project base = sampleProject();
    Project candidate = base;
    auto* lead = findTrack(candidate, "track.lead");
    REQUIRE(lead != nullptr);
    lead->faderDb = -4.0;
    lead->extensions.rawValues["future_track"] = R"({"mode":"opaque"})";
    auto* drums = findDevice(candidate, "device.kick");
    REQUIRE(drums != nullptr);
    drums->pads.front().gain = 0.7;
    drums->pads.front().extensions.rawValues["future_pad"] = "null";

    const auto changes = history::diff(base, candidate);
    const auto hasChange = [&](history::ChangeEntity entity, std::string_view id,
                               std::string_view field, std::string_view key = {}) {
        return std::any_of(changes.begin(), changes.end(), [&](const history::Change& change) {
            return change.selector.entity == entity && change.selector.id == id &&
                change.selector.field == field && change.selector.key == key;
        });
    };
    CHECK(hasChange(history::ChangeEntity::track, "track.lead", "fader_db"));
    CHECK(hasChange(history::ChangeEntity::track, "track.lead", "$extensions", "future_track"));
    CHECK(hasChange(history::ChangeEntity::pad, "pad.kick", "gain"));
    CHECK(hasChange(history::ChangeEntity::pad, "pad.kick", "$extensions", "future_pad"));

    const auto merged = history::merge(base, base, candidate);
    REQUIRE(merged.ok());
    const auto* mergedLead = findTrack(merged.project, "track.lead");
    REQUIRE(mergedLead != nullptr);
    CHECK(mergedLead->faderDb == doctest::Approx(-4.0));
    CHECK(mergedLead->extensions.rawValues.at("future_track") == R"({"mode":"opaque"})");
    const auto* mergedDrums = findDevice(merged.project, "device.kick");
    REQUIRE(mergedDrums != nullptr);
    CHECK(mergedDrums->pads.front().gain == doctest::Approx(0.7));
    CHECK(mergedDrums->pads.front().extensions.rawValues.at("future_pad") == "null");
}

TEST_CASE("Project validation rejects extension collisions but preserves legacy extension names") {
    using namespace divisi;
    auto trackCollision = sampleProject();
    auto* lead = findTrack(trackCollision, "track.lead");
    REQUIRE(lead != nullptr);
    lead->extensions.rawValues["pre_fader_freeze"] = "{}";
    const auto trackResult = validate(trackCollision);
    CHECK(std::any_of(trackResult.issues.begin(), trackResult.issues.end(), [](const auto& issue) {
        return issue.code == "extension_field_collision" &&
            issue.path == "tracks[1].$extensions.pre_fader_freeze";
    }));

    auto noteCollision = sampleProject();
    auto* pattern = findPattern(noteCollision, "pattern.lead");
    REQUIRE(pattern != nullptr);
    pattern->notes.front().extensions.rawValues["channel"] = "3";
    const auto noteResult = validate(noteCollision);
    CHECK(std::any_of(noteResult.issues.begin(), noteResult.issues.end(), [](const auto& issue) {
        return issue.code == "extension_field_collision" &&
            issue.path == "patterns[0].notes[0].$extensions.channel";
    }));

    auto deviceCollision = sampleProject();
    auto* drums = findDevice(deviceCollision, "device.kick");
    REQUIRE(drums != nullptr);
    drums->extensions.rawValues["pads"] = "[]";
    const auto deviceResult = validate(deviceCollision);
    CHECK(std::any_of(deviceResult.issues.begin(), deviceResult.issues.end(), [](const auto& issue) {
        return issue.code == "extension_field_collision" &&
            issue.path == "devices[0].$extensions.pads";
    }));

    auto legacyNames = sampleProject();
    auto* synth = findDevice(legacyNames, "device.lead");
    REQUIRE(synth != nullptr);
    synth->extensions.rawValues["external"] = R"({"legacy":true})";
    pattern = findPattern(legacyNames, "pattern.lead");
    REQUIRE(pattern != nullptr);
    pattern->notes.front().extensions.rawValues["velocity_midi"] = "96";
    CHECK(validate(legacyNames).ok());
    const auto encoded = toJson(legacyNames);
    const auto encodedSynth = std::find_if(encoded.at("devices").begin(), encoded.at("devices").end(),
        [](const nlohmann::json& item) { return item.at("id") == "device.lead"; });
    REQUIRE(encodedSynth != encoded.at("devices").end());
    const nlohmann::json expectedLegacyExternal{{"legacy", true}};
    CHECK(encodedSynth->at("external") == expectedLegacyExternal);
    CHECK(encoded.at("patterns")[0].at("notes")[0].at("velocity_midi") == 96);
}

TEST_CASE("absolute clip import normalizes coordinates while snapshots stay exact") {
    using namespace divisi;
    auto project = sampleProject();
    project.tempoMap = {{MusicalTime{0}, 120.0, {}},
                        {MusicalTime{1}, 60.0, {}}};
    auto* audio = findClip(project, "clip.audio");
    REQUIRE(audio != nullptr);
    audio->absoluteFrameAnchor = 24'000;
    audio->absoluteDurationFrames = 24'000;
    audio->start = MusicalTime{99};
    audio->length = MusicalTime{1, 4};
    CHECK(validate(project).ok());

    const auto encoded = toJson(project);
    const auto decoded = fromJson(encoded);
    const auto* decodedAudio = findClip(decoded, "clip.audio");
    REQUIRE(decodedAudio != nullptr);
    CHECK(decodedAudio->absoluteFrameAnchor == audio->absoluteFrameAnchor);
    CHECK(decodedAudio->absoluteDurationFrames == audio->absoluteDurationFrames);
    const TimelineClock clock(project);
    const auto frameEnd = audio->absoluteFrameAnchor + audio->absoluteDurationFrames;
    const auto expectedStart = clock.time_at_frame(audio->absoluteFrameAnchor);
    const auto expectedEnd = clock.time_at_frame(frameEnd);
    REQUIRE(expectedStart.has_value());
    REQUIRE(expectedEnd.has_value());
    CHECK(decodedAudio->start == *expectedStart);
    CHECK(decodedAudio->length == *expectedEnd - *expectedStart);

    auto revisioned = project;
    revisioned.revisionId = "revision.legacy-absolute";
    revisioned.parentRevisionId = "revision.parent";
    auto* revisionedAudio = findClip(revisioned, "clip.audio");
    REQUIRE(revisionedAudio != nullptr);
    revisionedAudio->start = MusicalTime{99};
    revisionedAudio->length = MusicalTime{1, 4};
    const auto revisionedJson = toJson(revisioned);
    const auto revisionedDecoded = decodeProjectSnapshot(revisionedJson.dump());
    const auto* preservedAudio = findClip(revisionedDecoded, "clip.audio");
    REQUIRE(preservedAudio != nullptr);
    CHECK(revisionedDecoded.revisionId == revisioned.revisionId);
    CHECK(revisionedDecoded.parentRevisionId == revisioned.parentRevisionId);
    CHECK(preservedAudio->start == revisionedAudio->start);
    CHECK(preservedAudio->length == revisionedAudio->length);
    CHECK(toJson(revisionedDecoded) == revisionedJson);
    const auto importedRevisionedJson = fromJson(revisionedJson);
    const auto* importedRevisionedAudio = findClip(importedRevisionedJson, "clip.audio");
    REQUIRE(importedRevisionedAudio != nullptr);
    CHECK(importedRevisionedAudio->start == *expectedStart);
    CHECK(importedRevisionedAudio->length == *expectedEnd - *expectedStart);

    auto invalidDuration = encoded;
    auto& invalidClip = *std::find_if(invalidDuration["clips"].begin(), invalidDuration["clips"].end(),
        [](const nlohmann::json& item) { return item.at("id") == "clip.audio"; });
    invalidClip["absolute_duration_frames"] = 0;
    CHECK_THROWS_AS((static_cast<void>(fromJson(invalidDuration))), ModelError);

    auto invalidStart = encoded;
    auto& negativeStart = *std::find_if(invalidStart["clips"].begin(), invalidStart["clips"].end(),
        [](const nlohmann::json& item) { return item.at("id") == "clip.audio"; });
    negativeStart["start"]["numerator"] = -1;
    CHECK_THROWS_AS((static_cast<void>(fromJson(invalidStart))), ModelError);

    auto invalidLength = encoded;
    auto& zeroLength = *std::find_if(invalidLength["clips"].begin(), invalidLength["clips"].end(),
        [](const nlohmann::json& item) { return item.at("id") == "clip.audio"; });
    zeroLength["length"]["numerator"] = 0;
    CHECK_THROWS_AS((static_cast<void>(fromJson(invalidLength))), ModelError);
}

TEST_CASE("P1 JSON omits empty pads, default MIDI channels, and default output ports") {
    using namespace divisi;
    Project project;
    project.id = "legacy.p1";
    Device synth;
    synth.id = "device.synth";
    synth.kind = "synth";
    project.devices.push_back(synth);

    Note note;
    note.id = "note.legacy";
    Pattern pattern;
    pattern.id = "pattern.legacy";
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);

    Modulation modulation;
    modulation.id = "mod.legacy";
    modulation.sourceDeviceId = synth.id;
    modulation.target = {synth.id, "gain"};
    project.modulations.push_back(modulation);

    const auto json = toJson(project);
    CHECK_FALSE(json.at("devices")[0].contains("pads"));
    CHECK_FALSE(json.at("patterns")[0].at("notes")[0].contains("channel"));
    CHECK_FALSE(json.at("modulations")[0].contains("source_port"));
    const auto decoded = fromJson(json);
    CHECK(decoded.devices[0].pads.empty());
    CHECK(decoded.patterns[0].notes[0].channel == 0);
    CHECK(decoded.modulations[0].sourcePort == "out");
}

TEST_CASE("Project JSON codec rejects malformed or unsupported schemas") {
    using namespace divisi;
    auto value = toJson(sampleProject());
    value["schema_version"] = 999;
    CHECK_THROWS_AS((static_cast<void>(fromJson(value))), ModelError);
    CHECK_THROWS_AS((static_cast<void>(decodeProject("{ definitely not json }"))), ModelError);
}
