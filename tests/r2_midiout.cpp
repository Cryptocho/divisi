#include <divisi/delivery.hpp>

#include <doctest/doctest.h>

#include <algorithm>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace divisi;

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("divisi-r2-midiout-" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
};

struct MidiEvent {
    std::uint64_t tick{};
    std::uint8_t status{};
    std::uint8_t data1{};
    std::uint8_t data2{};
    bool operator==(const MidiEvent&) const = default;
};

struct MidiTrack {
    std::string name;
    std::vector<MidiEvent> events;
    std::uint64_t endTick{};
};

struct ParsedMidi {
    std::uint16_t ppqn{};
    std::vector<MidiTrack> tracks;
};

[[nodiscard]] std::vector<std::uint8_t> read_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not open exported SMF");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::uint32_t read_be32(const std::vector<std::uint8_t>& bytes,
                                      std::size_t offset) {
    if (offset + 4U > bytes.size()) throw std::runtime_error("truncated SMF integer");
    return (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
           (static_cast<std::uint32_t>(bytes[offset + 1U]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 2U]) << 8U) |
           static_cast<std::uint32_t>(bytes[offset + 3U]);
}

[[nodiscard]] std::uint64_t read_varlen(const std::vector<std::uint8_t>& bytes,
                                        std::size_t& cursor, std::size_t end) {
    std::uint64_t value = 0;
    for (unsigned count = 0; count < 4; ++count) {
        if (cursor >= end) throw std::runtime_error("truncated SMF variable-length quantity");
        const std::uint8_t byte = bytes[cursor++];
        value = (value << 7U) | (byte & 0x7fU);
        if ((byte & 0x80U) == 0) return value;
    }
    throw std::runtime_error("SMF variable-length quantity exceeded four bytes");
}

[[nodiscard]] ParsedMidi parse_smf(const std::filesystem::path& path) {
    const auto bytes = read_bytes(path);
    if (bytes.size() < 14U || std::string(bytes.begin(), bytes.begin() + 4) != "MThd" ||
        read_be32(bytes, 4U) != 6U || bytes[8] != 0U || bytes[9] != 1U) {
        throw std::runtime_error("invalid format-1 SMF header");
    }
    const std::uint16_t trackCount = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(bytes[10]) << 8U) | bytes[11]);
    ParsedMidi parsed;
    parsed.ppqn = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(bytes[12]) << 8U) | bytes[13]);
    std::size_t cursor = 14U;
    parsed.tracks.reserve(trackCount);
    for (std::uint16_t trackNumber = 0; trackNumber < trackCount; ++trackNumber) {
        if (cursor + 8U > bytes.size() ||
            std::string(bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                        bytes.begin() + static_cast<std::ptrdiff_t>(cursor + 4U)) != "MTrk") {
            throw std::runtime_error("invalid or truncated SMF track chunk");
        }
        const std::size_t trackStart = cursor + 8U;
        const std::size_t trackEnd = trackStart + read_be32(bytes, cursor + 4U);
        if (trackEnd > bytes.size()) throw std::runtime_error("truncated SMF track data");
        cursor = trackStart;
        std::uint64_t tick = 0;
        MidiTrack track;
        while (cursor < trackEnd) {
            tick += read_varlen(bytes, cursor, trackEnd);
            if (cursor >= trackEnd) throw std::runtime_error("truncated SMF event");
            const std::uint8_t status = bytes[cursor++];
            if (status == 0xffU) {
                if (cursor >= trackEnd) throw std::runtime_error("truncated SMF meta event");
                const std::uint8_t type = bytes[cursor++];
                const std::uint64_t length = read_varlen(bytes, cursor, trackEnd);
                if (length > trackEnd - cursor) throw std::runtime_error("truncated SMF meta payload");
                if (type == 0x03U) {
                    track.name.assign(bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                                      bytes.begin() + static_cast<std::ptrdiff_t>(cursor + length));
                }
                const bool endOfTrack = type == 0x2fU;
                cursor += static_cast<std::size_t>(length);
                if (endOfTrack) {
                    track.endTick = tick;
                    break;
                }
                continue;
            }
            if ((status & 0x80U) == 0U || status >= 0xf0U) {
                throw std::runtime_error("unsupported SMF channel/system event");
            }
            const std::uint8_t command = status & 0xf0U;
            const std::size_t dataLength = command == 0xc0U || command == 0xd0U ? 1U : 2U;
            if (cursor + dataLength > trackEnd) throw std::runtime_error("truncated SMF channel event");
            const std::uint8_t data1 = bytes[cursor++];
            const std::uint8_t data2 = dataLength == 2U ? bytes[cursor++] : 0U;
            if (trackNumber != 0U) track.events.push_back({tick, status, data1, data2});
        }
        parsed.tracks.push_back(std::move(track));
        cursor = trackEnd;
    }
    if (cursor != bytes.size()) throw std::runtime_error("trailing SMF data");
    return parsed;
}

[[nodiscard]] std::uint64_t frame_at_beat(std::uint64_t beat) {
    return beat * 24'000U; // 48 kHz at 120 quarter-notes per minute.
}

[[nodiscard]] MidiControlPoint cc(std::string id, MusicalTime at, std::uint8_t channel,
                                  std::uint8_t controller, std::uint16_t value) {
    return {std::move(id), at, MidiControlKind::controlChange, channel, controller, value};
}

[[nodiscard]] MidiControlPoint bend(std::string id, MusicalTime at, std::uint8_t channel,
                                    std::uint16_t value) {
    return {std::move(id), at, MidiControlKind::pitchBend, channel, 0, value};
}

[[nodiscard]] Project midi_project() {
    Project project;
    project.id = "r2.midiout.project";
    project.name = "R2 MIDI control export";
    project.revisionId = "r2.midiout.revision";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}};
    project.timeSignatureMap = {{MusicalTime{0}, 4, 4, {}}};

    Track active;
    active.id = "track.active";
    active.name = "Active controls";
    active.kind = TrackKind::instrument;
    active.order = 0;
    Track other;
    other.id = "track.other";
    other.name = "Other controls";
    other.kind = TrackKind::instrument;
    other.order = 1;
    Track reference;
    reference.id = "track.reference";
    reference.name = "Reference controls";
    reference.kind = TrackKind::reference;
    reference.order = 2;
    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 3;
    project.tracks = {active, other, reference, master};

    Pattern pattern;
    pattern.id = "pattern.looped-controls";
    pattern.name = "Looped controls";
    pattern.loopDuration = MusicalTime{2};
    pattern.midiControls = {
        cc("cc.loop.base", MusicalTime{0}, 1, 7, 10),
        cc("cc.loop.channel-1", MusicalTime{1}, 1, 7, 20),
        cc("cc.loop.channel-2", MusicalTime{1}, 2, 10, 63),
        bend("bend.loop.channel-2", MusicalTime{1}, 2, 0x2345),
        cc("cc.loop.crop-boundary", MusicalTime{3, 2}, 1, 7, 88),
    };
    project.patterns.push_back(pattern);

    Pattern otherPattern;
    otherPattern.id = "pattern.other-controls";
    otherPattern.loopDuration = MusicalTime{2};
    otherPattern.midiControls = {cc("cc.other", MusicalTime{0}, 9, 1, 127)};
    project.patterns.push_back(otherPattern);

    Pattern edgePattern;
    edgePattern.id = "pattern.last-sample";
    edgePattern.loopDuration = MusicalTime{2};
    edgePattern.midiControls = {
        cc("cc.last-sample", MusicalTime{47'999, 24'000}, 4, 74, 101)};
    project.patterns.push_back(edgePattern);

    Pattern boundaryPattern;
    boundaryPattern.id = "pattern.window-boundary";
    boundaryPattern.loopDuration = MusicalTime{1};
    boundaryPattern.midiControls = {cc("cc.at-window-end", MusicalTime{0}, 5, 74, 102)};
    project.patterns.push_back(boundaryPattern);

    Clip first;
    first.id = "clip.first-loop";
    first.trackId = active.id;
    first.start = MusicalTime{0};
    first.length = MusicalTime{6};
    first.patternId = pattern.id;
    first.loop = true;
    first.sourceOffset = MusicalTime{1, 2};
    Clip second = first;
    second.id = "clip.second-loop";
    second.start = MusicalTime{6};
    second.length = MusicalTime{2};
    Clip otherClip;
    otherClip.id = "clip.other";
    otherClip.trackId = other.id;
    otherClip.length = MusicalTime{8};
    otherClip.patternId = otherPattern.id;
    Clip referenceClip = otherClip;
    referenceClip.id = "clip.reference";
    referenceClip.trackId = reference.id;
    Clip lastSample;
    lastSample.id = "clip.last-sample";
    lastSample.trackId = active.id;
    lastSample.start = MusicalTime{6};
    lastSample.length = MusicalTime{2};
    lastSample.patternId = edgePattern.id;
    Clip atWindowEnd;
    atWindowEnd.id = "clip.at-window-end";
    atWindowEnd.trackId = active.id;
    atWindowEnd.start = MusicalTime{8};
    atWindowEnd.length = MusicalTime{1};
    atWindowEnd.patternId = boundaryPattern.id;
    project.clips = {first, second, otherClip, referenceClip, lastSample, atWindowEnd};
    return project;
}

[[nodiscard]] ParsedMidi export_and_parse(const Project& project,
                                          const std::filesystem::path& root,
                                          std::string name,
                                          std::uint64_t startBeat,
                                          std::uint64_t endBeat,
                                          std::vector<std::string> trackIds = {}) {
    ExportPlan plan;
    plan.destination = root / name;
    plan.startFrame = frame_at_beat(startBeat);
    plan.endFrame = frame_at_beat(endBeat);
    plan.stereoMix = false;
    plan.midi = true;
    plan.midiPpqn = 960;
    plan.trackIds = std::move(trackIds);
    const auto exported = export_snapshot(project, root, plan);
    if (!exported) throw std::runtime_error(exported.error().message);
    if (exported->manifest.artifacts.size() != 1U)
        throw std::runtime_error("MIDI export returned an unexpected artifact count");
    return parse_smf(exported->directory / exported->manifest.artifacts.front().fileName);
}

} // namespace

TEST_CASE("R2 SMF writes scheduled CC and 14-bit pitch bend, cropping/chasing in stable channel order") {
    TemporaryDirectory directory;
    const Project project = midi_project();

    const ParsedMidi full = export_and_parse(project, directory.path(), "full", 0, 8);
    REQUIRE(full.ppqn == 960);
    REQUIRE(full.tracks.size() == 3);
    CHECK(full.tracks[1].name == "Active controls");
    CHECK(full.tracks[2].name == "Other controls");
    CHECK(full.tracks[0].endTick == 7'680);
    CHECK(full.tracks[1].endTick == 7'680);
    CHECK(full.tracks[2].endTick == 7'680);

    const std::vector<MidiEvent> expectedFull{
        {0, 0xb1, 7, 10},
        {480, 0xb1, 7, 20}, {480, 0xb2, 10, 63}, {480, 0xe2, 0x45, 0x46},
        {960, 0xb1, 7, 88},
        {1'440, 0xb1, 7, 10},
        {2'400, 0xb1, 7, 20}, {2'400, 0xb2, 10, 63}, {2'400, 0xe2, 0x45, 0x46},
        {2'880, 0xb1, 7, 88},
        {3'360, 0xb1, 7, 10},
        {4'320, 0xb1, 7, 20}, {4'320, 0xb2, 10, 63}, {4'320, 0xe2, 0x45, 0x46},
        {4'800, 0xb1, 7, 88},
        {5'280, 0xb1, 7, 10},
        {5'760, 0xb1, 7, 10},
        {6'240, 0xb1, 7, 20}, {6'240, 0xb2, 10, 63}, {6'240, 0xe2, 0x45, 0x46},
        {6'720, 0xb1, 7, 88},
        {7'200, 0xb1, 7, 10},
        {7'680, 0xb4, 74, 101},
    };
    CHECK(full.tracks[1].events == expectedFull);
    REQUIRE(full.tracks[2].events.size() == 1);
    CHECK(full.tracks[2].events[0] == (MidiEvent{0, 0xb9, 1, 127}));
    CHECK(std::none_of(full.tracks[1].events.begin(), full.tracks[1].events.end(),
                       [](const MidiEvent& event) {
                           return event.status == 0xb5U || (event.status == 0xb4U && event.data2 == 102U);
                       }));

    const ParsedMidi cropped = export_and_parse(
        project, directory.path(), "cropped", 3, 5, {"track.active"});
    REQUIRE(cropped.ppqn == 960);
    REQUIRE(cropped.tracks.size() == 2);
    CHECK(cropped.tracks[1].name == "Active controls");
    CHECK(cropped.tracks[0].endTick == 1'920);
    CHECK(cropped.tracks[1].endTick == 1'920);
    const std::vector<MidiEvent> expectedCropped{
        {0, 0xb1, 7, 20}, {0, 0xb2, 10, 63}, {0, 0xe2, 0x45, 0x46},
        {0, 0xb1, 7, 88},
        {480, 0xb1, 7, 10},
        {1'440, 0xb1, 7, 20}, {1'440, 0xb2, 10, 63}, {1'440, 0xe2, 0x45, 0x46},
    };
    CHECK(cropped.tracks[1].events == expectedCropped);
    CHECK(std::none_of(cropped.tracks[1].events.begin(), cropped.tracks[1].events.end(),
                       [](const MidiEvent& event) {
                           return event.status == 0xb9U || event.status == 0xb4U || event.status == 0xb5U;
                       }));
}

TEST_CASE("R2 SMF chase resets controller state before the first cropped note") {
    TemporaryDirectory directory;
    Project project;
    project.id = "r2.midiout.reset";
    project.name = "R2 MIDI reset chase";
    project.revisionId = "r2.midiout.reset.revision";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}};
    project.timeSignatureMap = {{MusicalTime{0}, 4, 4, {}}};

    Track instrument;
    instrument.id = "track.reset";
    instrument.name = "Reset chase";
    instrument.kind = TrackKind::instrument;
    instrument.order = 0;
    Track master;
    master.id = "track.reset.master";
    master.kind = TrackKind::master;
    master.order = 1;
    project.tracks = {instrument, master};

    Pattern pattern;
    pattern.id = "pattern.reset";
    pattern.loopDuration = MusicalTime{4};
    Note note;
    note.id = "note.at-window-start";
    note.start = MusicalTime{2};
    note.length = MusicalTime{1};
    note.pitch = 60;
    note.channel = 1;
    note.velocity = 1.0;
    pattern.notes.push_back(note);
    pattern.midiControls = {
        cc("cc.stale", MusicalTime{0}, 1, 7, 11),
        bend("bend.stale", MusicalTime{0}, 1, 0x2345),
        bend("bend.other-channel", MusicalTime{0}, 2, 0x1234),
        cc("cc.reset", MusicalTime{1}, 1, 121, 0),
        cc("cc.after-reset", MusicalTime{3, 2}, 1, 7, 33),
    };
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "clip.reset";
    clip.trackId = instrument.id;
    clip.length = MusicalTime{4};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);

    const ParsedMidi cropped = export_and_parse(
        project, directory.path(), "reset-crop", 2, 3, {"track.reset"});
    REQUIRE(cropped.ppqn == 960);
    REQUIRE(cropped.tracks.size() == 2);
    const std::vector<MidiEvent> expected{
        {0, 0xe2, 0x34, 0x24},
        {0, 0xb1, 121, 0},
        {0, 0xb1, 7, 33},
        {0, 0x91, 60, 127},
        {960, 0x81, 60, 0},
    };
    CHECK(cropped.tracks[1].events == expected);
}
