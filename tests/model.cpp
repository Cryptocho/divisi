#include <divisi/model.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <limits>
#include <stdexcept>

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

    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 3;
    master.outputId = "output.main";
    project.tracks = {kick, lead, audio, master};

    Device kickDevice;
    kickDevice.id = "device.kick";
    kickDevice.kind = "synth";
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
    lane.target = {"device.lead", "cutoff"};
    lane.points = {{MusicalTime{0, 1}, 12000.0, {}}, {MusicalTime{4, 1}, 4200.0, {}}};
    project.automation.push_back(lane);

    Modulation modulation;
    modulation.id = "mod.kick.cutoff";
    modulation.sourceDeviceId = "device.kick";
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

TEST_CASE("Project JSON codec is deterministic and preserves unknown fields") {
    using namespace divisi;
    const Project project = sampleProject();
    CHECK(validate(project).ok());

    const auto encoded = encodeProject(project);
    auto reordered = project;
    std::reverse(reordered.tracks.begin(), reordered.tracks.end());
    std::reverse(reordered.devices.begin(), reordered.devices.end());
    std::reverse(reordered.patterns.begin(), reordered.patterns.end());
    std::reverse(reordered.clips.begin(), reordered.clips.end());
    std::reverse(reordered.automation.begin(), reordered.automation.end());
    std::reverse(reordered.modulations.begin(), reordered.modulations.end());
    std::reverse(reordered.assets.begin(), reordered.assets.end());
    CHECK(encodeProject(reordered) == encoded);
    CHECK(encoded == encodeProject(project));
    const auto decoded = decodeProject(encoded);
    CHECK(decoded.id == project.id);
    const auto* decodedLead = findTrack(decoded, "track.lead");
    REQUIRE(decodedLead != nullptr);
    CHECK(decodedLead->faderDb == doctest::Approx(-2.5));
    CHECK(decodedLead->pan == doctest::Approx(0.25));
    CHECK(decoded.devices[1].sidechainTrackId == "track.kick");
    CHECK((decoded.patterns[0].loopDuration == MusicalTime{4, 1}));
    const auto* decodedAudio = findClip(decoded, "clip.audio");
    REQUIRE(decodedAudio != nullptr);
    CHECK((decodedAudio->sourceOffset == MusicalTime{1, 2}));
    CHECK(decodedAudio->absoluteFrameAnchor == 512);
    CHECK(decoded.extensions.rawValues.at("future_project") == R"({"features":["a","b"],"version":9})");
    CHECK(toJson(decoded) == toJson(project));
}

TEST_CASE("Project JSON codec rejects malformed or unsupported schemas") {
    using namespace divisi;
    auto value = toJson(sampleProject());
    value["schema_version"] = 999;
    CHECK_THROWS_AS((static_cast<void>(fromJson(value))), ModelError);
    CHECK_THROWS_AS((static_cast<void>(decodeProject("{ definitely not json }"))), ModelError);
}
