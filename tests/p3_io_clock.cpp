#include <divisi/delivery.hpp>
#include <divisi/observation.hpp>
#include <divisi/observation_views.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace {
using namespace divisi;
using Json = nlohmann::json;

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() / ("divisi-p3-io-clock-" + std::to_string(stamp));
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

struct MetaEvent {
    std::size_t track{};
    std::uint64_t tick{};
    std::uint8_t type{};
    std::vector<std::uint8_t> payload;
};
struct ChannelEvent {
    std::size_t track{};
    std::uint64_t tick{};
    std::uint8_t status{};
    std::uint8_t data1{};
    std::uint8_t data2{};
};
struct Smf {
    std::uint16_t ppqn{};
    std::vector<MetaEvent> metadata;
    std::vector<ChannelEvent> channelEvents;
    std::vector<std::uint64_t> endTicks;
};

[[nodiscard]] std::vector<std::uint8_t> readBytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not open exported SMF");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::uint32_t be32(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    if (offset + 4 > bytes.size()) throw std::runtime_error("truncated SMF integer");
    return (std::uint32_t(bytes[offset]) << 24U) | (std::uint32_t(bytes[offset + 1]) << 16U) |
           (std::uint32_t(bytes[offset + 2]) << 8U) | std::uint32_t(bytes[offset + 3]);
}

[[nodiscard]] std::uint64_t varlen(const std::vector<std::uint8_t>& bytes, std::size_t& cursor,
                                   std::size_t end) {
    std::uint64_t value = 0;
    for (unsigned count = 0; count < 4; ++count) {
        if (cursor >= end) throw std::runtime_error("truncated SMF variable-length quantity");
        const std::uint8_t byte = bytes[cursor++];
        value = (value << 7U) | (byte & 0x7fU);
        if ((byte & 0x80U) == 0) return value;
    }
    throw std::runtime_error("SMF variable-length quantity exceeds four bytes");
}

// Deliberately parse the serialized bytes independently of the exporter.
[[nodiscard]] Smf parseSmf(const std::filesystem::path& path) {
    const auto bytes = readBytes(path);
    if (bytes.size() < 14 || std::string(bytes.begin(), bytes.begin() + 4) != "MThd" ||
        be32(bytes, 4) != 6 || bytes[8] != 0 || bytes[9] != 1) {
        throw std::runtime_error("invalid format-1 SMF header");
    }
    Smf result;
    result.ppqn = static_cast<std::uint16_t>((bytes[12] << 8U) | bytes[13]);
    std::size_t cursor = 14;
    std::size_t track = 0;
    while (cursor + 8 <= bytes.size()) {
        if (std::string(bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                        bytes.begin() + static_cast<std::ptrdiff_t>(cursor + 4)) != "MTrk") {
            throw std::runtime_error("invalid SMF track header");
        }
        const std::size_t begin = cursor + 8;
        const std::size_t end = begin + be32(bytes, cursor + 4);
        if (end > bytes.size()) throw std::runtime_error("truncated SMF track");
        cursor = begin;
        std::uint64_t tick = 0;
        while (cursor < end) {
            tick += varlen(bytes, cursor, end);
            if (cursor >= end) throw std::runtime_error("truncated SMF event");
            const std::uint8_t status = bytes[cursor++];
            if (status == 0xffU) {
                if (cursor >= end) throw std::runtime_error("truncated SMF meta event");
                const std::uint8_t type = bytes[cursor++];
                const std::uint64_t length = varlen(bytes, cursor, end);
                if (length > end - cursor) throw std::runtime_error("truncated SMF metadata payload");
                const auto payloadEnd = cursor + static_cast<std::size_t>(length);
                result.metadata.push_back({track, tick, type,
                    std::vector<std::uint8_t>(bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                                              bytes.begin() + static_cast<std::ptrdiff_t>(payloadEnd))});
                cursor = payloadEnd;
                if (type == 0x2fU) result.endTicks.push_back(tick);
            } else {
                if ((status & 0x80U) == 0 || cursor >= end) throw std::runtime_error("invalid SMF channel event");
                const std::uint8_t high = status & 0xf0U;
                const unsigned dataBytes = high == 0xc0U || high == 0xd0U ? 1U : 2U;
                if (cursor + dataBytes > end) throw std::runtime_error("truncated SMF channel payload");
                const std::uint8_t data1 = bytes[cursor++];
                const std::uint8_t data2 = dataBytes == 2 ? bytes[cursor++] : 0;
                result.channelEvents.push_back({track, tick, status, data1, data2});
            }
        }
        cursor = end;
        ++track;
    }
    if (cursor != bytes.size()) throw std::runtime_error("trailing SMF data");
    return result;
}

[[nodiscard]] Project fixtureProject() {
    Project project;
    project.id = "p3.clock.project";
    project.name = "P3 clock SMF fixture";
    project.revisionId = "p3-clock-r1";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}},
                        {MusicalTime{4, 1}, 90.0, {}},
                        {MusicalTime{7, 1}, 150.0, {}}};
    project.timeSignatureMap = {{MusicalTime{0, 1}, 4, 4, {}},
                                {MusicalTime{4, 1}, 3, 4, {}},
                                {MusicalTime{7, 1}, 7, 8, {}}};
    Track instrument;
    instrument.id = "p3.clock.instrument";
    instrument.name = "Clock fixture";
    instrument.kind = TrackKind::instrument;
    instrument.order = 0;
    Track master;
    master.id = "p3.clock.master";
    master.kind = TrackKind::master;
    master.order = 1;
    project.tracks = {instrument, master};

    Note crossing;
    crossing.id = "p3.note.crossing";
    crossing.start = MusicalTime{7, 2};
    crossing.length = MusicalTime{4, 1};
    crossing.pitch = 60;
    crossing.velocity = 0.8;
    Note atRightEdge;
    atRightEdge.id = "p3.note.right-edge";
    atRightEdge.start = MusicalTime{8, 1};
    atRightEdge.length = MusicalTime{1, 1};
    atRightEdge.pitch = 67;
    atRightEdge.velocity = 0.8;

    MidiControlPoint inside{"p3.cc.inside", MusicalTime{5, 1}, MidiControlKind::controlChange,
                            0, 74, 64, {}};
    MidiControlPoint atRightEdgeControl{"p3.cc.right-edge", MusicalTime{8, 1},
                                        MidiControlKind::controlChange, 0, 74, 100, {}};
    Pattern pattern;
    pattern.id = "p3.clock.pattern";
    pattern.name = "Clock pattern";
    pattern.loopDuration = MusicalTime{16, 1};
    pattern.notes = {crossing, atRightEdge};
    pattern.midiControls = {inside, atRightEdgeControl};
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "p3.clock.clip";
    clip.trackId = instrument.id;
    clip.start = MusicalTime{0, 1};
    clip.length = MusicalTime{12, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);
    return project;
}

[[nodiscard]] Smf exportMidi(const Project& project, const std::filesystem::path& root,
                             std::string_view name, std::uint64_t start, std::uint64_t end) {
    ExportPlan plan;
    plan.destination = root / std::string(name);
    plan.startFrame = start;
    plan.endFrame = end;
    plan.sampleRate = 48'000;
    plan.stereoMix = false;
    plan.midi = true;
    plan.midiPpqn = 960;
    const auto exported = export_snapshot(project, root, plan);
    if (!exported) throw std::runtime_error(exported.error().message);
    const auto midi = std::find_if(exported->manifest.artifacts.begin(), exported->manifest.artifacts.end(),
        [](const ExportArtifact& artifact) { return artifact.kind == ExportArtifactKind::midi; });
    if (midi == exported->manifest.artifacts.end()) throw std::runtime_error("MIDI artifact was not published");
    return parseSmf(exported->directory / midi->fileName);
}

[[nodiscard]] std::uint32_t tempoValue(const MetaEvent& event) {
    if (event.payload.size() != 3) throw std::runtime_error("invalid SMF tempo payload");
    return (std::uint32_t(event.payload[0]) << 16U) |
           (std::uint32_t(event.payload[1]) << 8U) | std::uint32_t(event.payload[2]);
}

[[nodiscard]] std::vector<std::tuple<std::uint64_t, std::uint32_t>> tempoEvents(const Smf& smf) {
    std::vector<std::tuple<std::uint64_t, std::uint32_t>> result;
    for (const auto& event : smf.metadata) {
        if (event.track == 0 && event.type == 0x51U) result.emplace_back(event.tick, tempoValue(event));
    }
    return result;
}

[[nodiscard]] std::vector<std::tuple<std::uint64_t, std::uint8_t, std::uint8_t>> meterEvents(const Smf& smf) {
    std::vector<std::tuple<std::uint64_t, std::uint8_t, std::uint8_t>> result;
    for (const auto& event : smf.metadata) {
        if (event.track == 0 && event.type == 0x58U && event.payload.size() == 4) {
            result.emplace_back(event.tick, event.payload[0],
                                static_cast<std::uint8_t>(1U << event.payload[1]));
        }
    }
    return result;
}

[[nodiscard]] ClientContext observer() {
    ClientContext client;
    client.clientId = "p3-clock-observer";
    client.permissions.insert(Permission::observe);
    client.audioMediaAllowed = true;
    client.imageMediaAllowed = true;
    client.inlineMediaAllowed = true;
    client.localFileRefsAllowed = true;
    return client;
}

[[nodiscard]] Json waitFor(IndependentObservationProvider& provider, const Json& accepted,
                           const Project& project, const std::filesystem::path& root,
                           const ClientContext& client) {
    const std::string id = accepted.at("observation_id").get<std::string>();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    for (;;) {
        const Json status = provider.submit("observation.status", {{"observation_id", id}}, project, root, client);
        const std::string state = status.value("state", "failed");
        if (state == "completed") {
            return provider.submit("observation.get", {{"observation_id", id}}, project, root, client).at("result");
        }
        if (state == "failed" || state == "cancelled") throw std::runtime_error(status.dump());
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("observation timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
}

} // namespace

TEST_CASE("P3 IO clock: SMF parse-back preserves cropped tempo, meter, note and CC timing") {
    TemporaryDirectory directory;
    const Project project = fixtureProject();
    const Smf full = exportMidi(project, directory.path(), "full", 72'000, 211'200);
    CHECK(full.ppqn == 960);
    const std::vector<std::tuple<std::uint64_t, std::uint32_t>> expectedFullTempo{
        {0, 500'000}, {960, 666'667}, {3'840, 400'000}};
    const std::vector<std::tuple<std::uint64_t, std::uint8_t, std::uint8_t>> expectedFullMeters{
        {0, 4, 4}, {960, 3, 4}, {3'840, 7, 8}};
    CHECK(tempoEvents(full) == expectedFullTempo);
    CHECK(meterEvents(full) == expectedFullMeters);
    REQUIRE(full.endTicks.size() == 2);
    CHECK(std::all_of(full.endTicks.begin(), full.endTicks.end(), [](std::uint64_t tick) { return tick == 4'800; }));

    std::vector<ChannelEvent> notes;
    std::vector<ChannelEvent> controls;
    for (const auto& event : full.channelEvents) {
        if ((event.status & 0xf0U) == 0x80U || (event.status & 0xf0U) == 0x90U) notes.push_back(event);
        if ((event.status & 0xf0U) == 0xb0U) controls.push_back(event);
    }
    REQUIRE(notes.size() == 2);
    CHECK(notes[0].tick == 480);
    CHECK((notes[0].status & 0xf0U) == 0x90U);
    CHECK(notes[0].data1 == 60);
    CHECK(notes[1].tick == 4'320);
    CHECK((notes[1].status & 0xf0U) == 0x80U);
    CHECK(notes[1].data1 == 60);
    REQUIRE(controls.size() == 1);
    CHECK(controls[0].tick == 1'920);
    CHECK(controls[0].data1 == 74);
    CHECK(controls[0].data2 == 64);

    const Smf cropped = exportMidi(project, directory.path(), "cropped", 96'000, 192'000);
    const std::vector<std::tuple<std::uint64_t, std::uint32_t>> expectedCroppedTempo{{0, 666'667}};
    const std::vector<std::tuple<std::uint64_t, std::uint8_t, std::uint8_t>> expectedCroppedMeters{{0, 3, 4}};
    CHECK(tempoEvents(cropped) == expectedCroppedTempo);
    CHECK(meterEvents(cropped) == expectedCroppedMeters);
    REQUIRE(cropped.endTicks.size() == 2);
    CHECK(std::all_of(cropped.endTicks.begin(), cropped.endTicks.end(), [](std::uint64_t tick) { return tick == 2'880; }));
    notes.clear();
    controls.clear();
    for (const auto& event : cropped.channelEvents) {
        if ((event.status & 0xf0U) == 0x80U || (event.status & 0xf0U) == 0x90U) notes.push_back(event);
        if ((event.status & 0xf0U) == 0xb0U) controls.push_back(event);
    }
    REQUIRE(notes.size() == 2);
    CHECK(notes[0].tick == 0);
    CHECK(notes[1].tick == 2'880);
    REQUIRE(controls.size() == 1);
    CHECK(controls[0].tick == 960);
}

TEST_CASE("P3 IO clock: rounded-down right-edge tempo knot is excluded from the SMF conductor") {
    TemporaryDirectory directory;
    Project project = fixtureProject();
    project.tempoMap = {{MusicalTime{0, 1}, 127.0, {}}, {MusicalTime{1, 1}, 137.0, {}}};
    project.timeSignatureMap = {{MusicalTime{0, 1}, 4, 4, {}}};
    const Smf smf = exportMidi(project, directory.path(), "rounded-edge", 0, 22'677);
    const std::vector<std::tuple<std::uint64_t, std::uint32_t>> expectedTempo{{0, 472'441}};
    const std::vector<std::tuple<std::uint64_t, std::uint8_t, std::uint8_t>> expectedMeter{{0, 4, 4}};
    CHECK(tempoEvents(smf) == expectedTempo);
    CHECK(meterEvents(smf) == expectedMeter);
    REQUIRE(smf.endTicks.size() == 2);
    CHECK(std::all_of(smf.endTicks.begin(), smf.endTicks.end(), [](std::uint64_t tick) { return tick == 960; }));
}

TEST_CASE("P3 IO clock: requested-rate observation grids and view labels follow tempo and meter maps") {
    TemporaryDirectory directory;
    Project project;
    project.id = "p3.observation.project";
    project.name = "P3 observation clock";
    project.revisionId = "p3-observation-r1";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}},
                        {MusicalTime{4, 1}, 90.0, {}},
                        {MusicalTime{7, 1}, 150.0, {}}};
    project.timeSignatureMap = {{MusicalTime{0, 1}, 4, 4, {}},
                                {MusicalTime{4, 1}, 3, 4, {}},
                                {MusicalTime{7, 1}, 7, 8, {}}};
    Track track;
    track.id = "p3.observation.track";
    track.name = "Clock grid";
    track.kind = TrackKind::instrument;
    project.tracks.push_back(track);
    Track master;
    master.id = "p3.observation.master";
    master.kind = TrackKind::master;
    project.tracks.push_back(master);

    IndependentObservationProvider provider;
    const ClientContext client = observer();
    const Json accepted = provider.submit("observe",
        {{"view", "arrangement"}, {"width", 800}, {"height", 420},
         {"start_beat", 3.0}, {"duration_beats", 5.0}, {"sample_rate", 44'100}},
        project, directory.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json result = waitFor(provider, accepted, project, directory.path(), client);
    CHECK(result.at("sample_rate") == 44'100);
    CHECK(result.at("frame_start") == 66'150);
    CHECK(result.at("frame_end") == 194'040);
    CHECK(result.at("musical_range").at("start").at("bar") == 1);
    CHECK(result.at("musical_range").at("start").at("beat") == 4);
    CHECK(result.at("musical_range").at("end").at("bar") == 3);
    CHECK(result.at("musical_range").at("end").at("beat") == 3);
    const auto& transform = result.at("coordinate_transform");
    CHECK(transform.at("sample_rate") == 44'100);
    CHECK(transform.at("frame_start") == 66'150);
    CHECK(transform.at("frame_end") == 194'040);
    const auto& grid = transform.at("meter_grid");
    REQUIRE(grid.size() == 6);
    const std::array<std::uint64_t, 6> frames{66'150, 88'200, 117'600, 147'000, 176'400, 185'220};
    const std::array<double, 6> qns{3.0, 4.0, 5.0, 6.0, 7.0, 7.5};
    for (std::size_t index = 0; index < grid.size(); ++index) {
        CHECK(grid[index].at("frame") == frames[index]);
        CHECK(grid[index].at("qn").get<double>() == doctest::Approx(qns[index]));
    }
    CHECK(grid[0].at("bar") == 1);
    CHECK(grid[0].at("beat") == 4);
    CHECK(grid[1].at("bar") == 2);
    CHECK(grid[1].at("beat") == 1);
    CHECK(grid[4].at("bar") == 3);
    CHECK(grid[4].at("beat") == 1);
    CHECK(grid[4].at("numerator") == 7);
    CHECK(grid[4].at("denominator") == 8);
    CHECK(grid[5].at("beat") == 2);
    CHECK(std::none_of(grid.begin(), grid.end(), [](const Json& tick) {
        return tick.at("qn").get<double>() == 8.0;
    }));

    views::Request request;
    request.view = "mixer";
    request.width = 800;
    request.height = 420;
    request.sampleRate = 44'100;
    request.startFrame = 66'150;
    request.endFrame = 194'040;
    const auto view = views::render(project, request);
    REQUIRE(view.has_value());
    const auto& labels = view->coordinateTransform.at("time_labels");
    REQUIRE(labels.size() >= 2);
    CHECK(labels.front().at("frame") == 66'150);
    CHECK(labels.front().at("qn").get<double>() == doctest::Approx(3.0));
    CHECK(labels.front().at("bar") == 1);
    CHECK(labels.back().at("frame") == 194'040);
    CHECK(labels.back().at("qn").get<double>() == doctest::Approx(8.0));
    CHECK(view->coordinateTransform.at("sample_rate") == 44'100);
}
