#include "../src/recording/audio_storage.hpp"

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>
#include <unistd.h>

namespace {
using namespace divisi;
using namespace divisi::recording;
using Json = nlohmann::json;

class PrivateProject final {
public:
    PrivateProject() {
        auto pattern = (std::filesystem::temp_directory_path() / "divisi-p3-audio-XXXXXX").string();
        std::vector<char> mutablePattern(pattern.begin(), pattern.end());
        mutablePattern.push_back('\0');
        const char* created = ::mkdtemp(mutablePattern.data());
        if (!created) throw std::runtime_error("mkdtemp failed for private storage test");
        path_ = created;
    }
    ~PrivateProject() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    PrivateProject(const PrivateProject&) = delete;
    PrivateProject& operator=(const PrivateProject&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
};

[[nodiscard]] AudioTakeRequest requestFor(const PrivateProject& project, std::string takeId,
                                          std::uint64_t endFrame = 8) {
    (void)project;
    AudioTakeRequest request;
    request.takeId = std::move(takeId);
    request.projectId = "project.p3-audio-storage";
    request.sessionIdentity = "session.private-test";
    request.branch = "main";
    request.expectedHead = "revision-expected";
    request.sessionEpoch = 3;
    request.sourceSerial = "private-input-serial-must-not-be-stored";
    request.mode = AudioTakeMode::record;
    request.startFrame = 0;
    request.endFrame = endFrame;
    request.sampleRate = 48'000;
    request.sourceChannels = 2;
    request.expectedClockId = 9;
    request.placementDelayFrames = 2;
    request.maximumFramesPerBlock = 64;
    request.ringSlots = 8;
    request.maximumGapRecords = 128;
    request.routes = {
        AudioTakeRoute{"track.alpha", 0, std::nullopt},
        AudioTakeRoute{"track.beta", 1, std::nullopt}
    };
    return request;
}

[[nodiscard]] AudioTakeReport reportFor(const AudioTakeRequest& request,
                                        AudioTakeState state,
                                        std::uint64_t actualStart,
                                        std::uint64_t actualEnd,
                                        AudioTakeReason reason = AudioTakeReason::none) {
    AudioTakeReport report;
    report.takeId = request.takeId;
    report.projectId = request.projectId;
    report.sessionIdentity = request.sessionIdentity;
    report.branch = request.branch;
    report.expectedHead = request.expectedHead;
    report.sessionEpoch = request.sessionEpoch;
    report.mode = request.mode;
    report.routes = request.routes;
    report.requestedRange = {request.startFrame, request.endFrame};
    report.actualRange = {actualStart, actualEnd};
    report.state = state;
    report.reason = reason;
    report.sampleRate = request.sampleRate;
    report.clockId = request.expectedClockId.value_or(0);
    return report;
}

[[nodiscard]] AudioTakePcmTrack monoTrack(const AudioTakeRequest& request,
                                          std::size_t route,
                                          std::span<const float> samples) {
    return AudioTakePcmTrack{request.routes[route].trackId, samples, {}};
}

void verifyWav(const std::filesystem::path& path, std::uint64_t frames,
               std::uint32_t sampleRate = 48'000) {
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    std::array<unsigned char, 44> header{};
    input.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(header.size()));
    REQUIRE(input.gcount() == static_cast<std::streamsize>(header.size()));
    CHECK(std::string(reinterpret_cast<const char*>(header.data()), 4) == "RIFF");
    CHECK(std::string(reinterpret_cast<const char*>(header.data() + 8), 4) == "WAVE");
    CHECK(std::string(reinterpret_cast<const char*>(header.data() + 36), 4) == "data");
    const std::uint32_t dataBytes = static_cast<std::uint32_t>(header[40]) |
        (static_cast<std::uint32_t>(header[41]) << 8U) |
        (static_cast<std::uint32_t>(header[42]) << 16U) |
        (static_cast<std::uint32_t>(header[43]) << 24U);
    CHECK(dataBytes == frames * 8);
    CHECK(std::filesystem::file_size(path) == 44 + frames * 8);
    const std::uint32_t rate = static_cast<std::uint32_t>(header[24]) |
        (static_cast<std::uint32_t>(header[25]) << 8U) |
        (static_cast<std::uint32_t>(header[26]) << 16U) |
        (static_cast<std::uint32_t>(header[27]) << 24U);
    CHECK(rate == sampleRate);
}

[[nodiscard]] bool hasFile(const AudioTakeReport& report, std::string_view trackId,
                           std::uint64_t start, std::uint64_t end) {
    for (const auto& file : report.files) {
        if (file.trackId == trackId && file.startFrame == start && file.endFrame == end) return true;
    }
    return false;
}

constexpr std::string_view kTakeOne = "11111111-1111-4111-8111-111111111111";
constexpr std::string_view kTakeTwo = "22222222-2222-4222-8222-222222222222";
constexpr std::string_view kTakeThree = "33333333-3333-4333-8333-333333333333";
constexpr std::string_view kTakeFour = "44444444-4444-4444-8444-444444444444";
constexpr std::string_view kTakeFive = "55555555-5555-4555-8555-555555555555";
constexpr std::string_view kTakeSix = "66666666-6666-4666-8666-666666666666";
constexpr std::string_view kTakeSeven = "77777777-7777-4777-8777-777777777777";
constexpr std::string_view kTakeEight = "88888888-8888-4888-8888-888888888888";

} // namespace

TEST_CASE("P3 audio storage: multi-track blocks stay contiguous and expose valid per-track WAVs") {
    PrivateProject project;
    auto storage = make_audio_take_storage(project.path());
    REQUIRE(storage);
    auto request = requestFor(project, std::string(kTakeOne));
    std::string error;
    auto writer = storage->create(request, error);
    REQUIRE(writer);
    CHECK(error.empty());

    const std::array<float, 4> leftA{0.1F, 0.2F, 0.3F, 0.4F};
    const std::array<float, 4> leftB{-0.1F, -0.2F, -0.3F, -0.4F};
    const std::array<AudioTakePcmTrack, 2> firstTracks{
        monoTrack(request, 0, leftA), monoTrack(request, 1, leftB)};
    const AudioTakePcmBlock first{0, 500, 9, 48'000, 4, firstTracks};
    REQUIRE(writer->append(first, error));


    const std::array<float, 4> nextA{0.5F, 0.6F, 0.7F, 0.8F};
    const std::array<float, 4> nextB{-0.5F, -0.6F, -0.7F, -0.8F};
    const std::array<AudioTakePcmTrack, 2> secondTracks{
        monoTrack(request, 0, nextA), monoTrack(request, 1, nextB)};
    const AudioTakePcmBlock second{4, 504, 9, 48'000, 4, secondTracks};
    REQUIRE(writer->append(second, error));
    auto final = reportFor(request, AudioTakeState::finalized, 0, 8, AudioTakeReason::rangeComplete);
    REQUIRE(writer->finish(final, error));
    writer.reset();

    CHECK(final.state == AudioTakeState::finalized);
    CHECK(final.gaps.empty());
    REQUIRE(final.files.size() == 2);
    CHECK(final.routes.size() == 2);
    CHECK(final.routes[0].trackId == "track.alpha");
    CHECK(final.routes[1].trackId == "track.beta");
    CHECK(final.capturedFrames == 8);
    CHECK(final.files[0].relativePath.find(std::string(kTakeOne)) != std::string::npos);
    CHECK(final.files[0].relativePath.find("track.alpha") == std::string::npos);
    CHECK(final.files[0].relativePath.front() != '/');
    for (const auto& file : final.files) {
        CHECK(file.complete);
        CHECK(file.channels == 2);
        CHECK(file.sampleRate == 48'000);
        CHECK(file.sha256.size() == 64);
        CHECK(file.endFrame - file.startFrame == file.frames);
        verifyWav(project.path() / file.relativePath, file.frames);
    }

    std::ifstream manifest(project.path() / "recordings" / std::string(kTakeOne) / "manifest.json");
    REQUIRE(manifest.good());
    const std::string manifestText((std::istreambuf_iterator<char>(manifest)),
                                   std::istreambuf_iterator<char>());
    CHECK(manifestText.find(request.sourceSerial) == std::string::npos);

    const auto recovered = storage->recover(request.projectId, error);
    CHECK(error.empty());
    REQUIRE(recovered.size() == 1);
    CHECK(recovered[0].state == AudioTakeState::finalized);
    CHECK(recovered[0].routes.size() == request.routes.size());
    CHECK(recovered[0].routes[0].trackId == request.routes[0].trackId);
    CHECK(recovered[0].routes[0].inputLeftChannel == request.routes[0].inputLeftChannel);
    CHECK(recovered[0].routes[1].trackId == request.routes[1].trackId);
    CHECK(recovered[0].routes[1].inputLeftChannel == request.routes[1].inputLeftChannel);
    REQUIRE(recovered[0].files.size() == final.files.size());
    CHECK(recovered[0].files[0].relativePath == final.files[0].relativePath);
    const auto recoveredAgain = storage->recover(request.projectId, error);
    CHECK(error.empty());
    REQUIRE(recoveredAgain.size() == 1);
    CHECK(recoveredAgain[0].files.size() == recovered[0].files.size());

    CHECK(storage->discard(request.projectId, request.takeId, error));
    CHECK(error.empty());
    CHECK(storage->discard(request.projectId, request.takeId, error));
    CHECK(error.empty());
    CHECK(storage->recover(request.projectId, error).empty());
    CHECK(error.empty());
}

TEST_CASE("P3 audio storage: per-route gaps remain exact and user stop has no synthetic tail") {
    PrivateProject project;
    AudioTakeStorageImpl storage(project.path());
    auto request = requestFor(project, std::string(kTakeTwo), 14);
    std::string error;
    auto writer = storage.create(request, error);
    REQUIRE(writer);

    const std::array<float, 4> a0{0.1F, 0.2F, 0.3F, 0.4F};
    const std::array<float, 4> b0{-0.1F, -0.2F, -0.3F, -0.4F};
    const std::array<AudioTakePcmTrack, 2> both0{
        monoTrack(request, 0, a0), monoTrack(request, 1, b0)};
    REQUIRE(writer->append(AudioTakePcmBlock{0, 0, 9, 48'000, 4, both0}, error));

    const std::array<float, 4> a1{0.5F, 0.6F, 0.7F, 0.8F};
    const std::array<AudioTakePcmTrack, 1> alphaOnly{monoTrack(request, 0, a1)};
    REQUIRE(writer->append(AudioTakePcmBlock{4, 4, 9, 48'000, 4, alphaOnly}, error));
    REQUIRE(writer->mark_gap(AudioTakeGap{4, 8, std::uint64_t{2},
        AudioTakeGapReason::invalidChannel, true}, error));
    const auto bothMask = std::uint64_t{3};
    REQUIRE(writer->mark_gap(AudioTakeGap{8, 9, bothMask,
        AudioTakeGapReason::inputOverflow, true}, error));
    REQUIRE(writer->mark_gap(AudioTakeGap{8, 10, bothMask,
        AudioTakeGapReason::inputOverflow, true}, error));

    const std::array<float, 2> a2{0.9F, 1.0F};
    const std::array<float, 2> b2{-0.9F, -1.0F};
    const std::array<AudioTakePcmTrack, 2> both2{
        monoTrack(request, 0, a2), monoTrack(request, 1, b2)};
    REQUIRE(writer->append(AudioTakePcmBlock{10, 10, 9, 48'000, 2, both2}, error));

    auto final = reportFor(request, AudioTakeState::finalized, 0, 12, AudioTakeReason::userStop);
    final.droppedFrames = 2;
    REQUIRE(writer->finish(final, error));
    writer.reset();

    CHECK(hasFile(final, "track.alpha", 0, 8));
    CHECK(hasFile(final, "track.alpha", 10, 12));
    CHECK(hasFile(final, "track.beta", 0, 4));
    CHECK(hasFile(final, "track.beta", 10, 12));
    CHECK_FALSE(hasFile(final, "track.beta", 0, 8));
    REQUIRE(final.gaps.size() == 2);
    CHECK(final.gaps[0].startFrame == 4);
    CHECK(final.gaps[0].endFrame == 8);
    CHECK(final.gaps[0].routeMask == 2);
    CHECK(final.gaps[0].reason == AudioTakeGapReason::invalidChannel);
    CHECK(final.gaps[0].exact);
    CHECK(final.gaps[1].startFrame == 8);
    CHECK(final.gaps[1].endFrame == 10);
    CHECK(final.gaps[1].routeMask == bothMask);
    CHECK(final.actualRange.startFrame == 0);
    CHECK(final.actualRange.endFrame == 12);
    CHECK(final.droppedFrames == 2);
    for (const auto& file : final.files) {
        CHECK(file.frames == file.endFrame - file.startFrame);
        CHECK(file.complete);
        verifyWav(project.path() / file.relativePath, file.frames);
    }
}

TEST_CASE("P3 audio storage: clean early stop and empty user stop preserve their exact range") {
    PrivateProject project;
    AudioTakeStorageImpl storage(project.path());
    std::string error;

    auto request = requestFor(project, std::string(kTakeFive), 8);
    auto writer = storage.create(request, error);
    REQUIRE(writer);
    const std::array<float, 4> left{0.1F, 0.2F, 0.3F, 0.4F};
    const std::array<float, 4> right{-0.1F, -0.2F, -0.3F, -0.4F};
    const std::array<AudioTakePcmTrack, 2> tracks{
        monoTrack(request, 0, left), monoTrack(request, 1, right)};
    REQUIRE(writer->append(AudioTakePcmBlock{0, 10, 9, 48'000, 4, tracks}, error));
    auto stopped = reportFor(request, AudioTakeState::finalized, 0, 4,
                             AudioTakeReason::userStop);
    REQUIRE(writer->finish(stopped, error));
    writer.reset();
    CHECK(stopped.actualRange.startFrame == 0);
    CHECK(stopped.actualRange.endFrame == 4);
    CHECK(stopped.gaps.empty());
    CHECK(stopped.capturedFrames == 4);

    const auto recovered = storage.recover(request.projectId, error);
    CHECK(error.empty());
    REQUIRE(recovered.size() == 1);
    CHECK(recovered.front().state == AudioTakeState::finalized);
    CHECK(recovered.front().reason == AudioTakeReason::userStop);
    CHECK(recovered.front().actualRange.endFrame == 4);
    CHECK(recovered.front().gaps.empty());

    auto emptyRequest = requestFor(project, std::string(kTakeSix), 8);
    auto emptyWriter = storage.create(emptyRequest, error);
    REQUIRE(emptyWriter);
    auto empty = reportFor(emptyRequest, AudioTakeState::finalized, 0, 0,
                           AudioTakeReason::userStop);
    REQUIRE(emptyWriter->finish(empty, error));
    emptyWriter.reset();
    CHECK(empty.actualRange.startFrame == 0);
    CHECK(empty.actualRange.endFrame == 0);
    CHECK(empty.gaps.empty());
    CHECK(empty.files.empty());
    CHECK(empty.capturedFrames == 0);
    const auto withEmpty = storage.recover(emptyRequest.projectId, error);
    CHECK(error.empty());
    REQUIRE(withEmpty.size() == 2);
    const auto emptyRecovered = std::find_if(withEmpty.begin(), withEmpty.end(),
        [&](const auto& item) { return item.takeId == emptyRequest.takeId; });
    REQUIRE(emptyRecovered != withEmpty.end());
    CHECK(emptyRecovered->state == AudioTakeState::finalized);
    CHECK(emptyRecovered->reason == AudioTakeReason::userStop);
    CHECK(emptyRecovered->actualRange.startFrame == 0);
    CHECK(emptyRecovered->actualRange.endFrame == 0);
    CHECK(emptyRecovered->gaps.empty());
    CHECK(emptyRecovered->files.empty());

    auto interruptedRequest = requestFor(project, std::string(kTakeEight), 8);
    auto interruptedWriter = storage.create(interruptedRequest, error);
    REQUIRE(interruptedWriter);
    REQUIRE(interruptedWriter->append(
        AudioTakePcmBlock{0, 30, 9, 48'000, 4, tracks}, error));
    auto interrupted = reportFor(interruptedRequest, AudioTakeState::interrupted, 0, 4,
                                 AudioTakeReason::clockMismatch);
    interrupted.unknownResidual = true;
    interrupted.residualFromFrame = 4;
    REQUIRE(interruptedWriter->finish(interrupted, error));
    interruptedWriter.reset();
    CHECK(interrupted.state == AudioTakeState::interrupted);
    CHECK(interrupted.reason == AudioTakeReason::clockMismatch);
    CHECK(interrupted.actualRange.startFrame == 0);
    CHECK(interrupted.actualRange.endFrame == 4);
    CHECK(interrupted.capturedFrames == 4);
    CHECK(interrupted.gaps.empty());
    CHECK(interrupted.unknownResidual);
    CHECK(interrupted.residualFromFrame == 4);
    const auto withInterrupted = storage.recover(interruptedRequest.projectId, error);
    CHECK(error.empty());
    const auto interruptedRecovered = std::find_if(withInterrupted.begin(), withInterrupted.end(),
        [&](const auto& item) { return item.takeId == interruptedRequest.takeId; });
    REQUIRE(interruptedRecovered != withInterrupted.end());
    CHECK(interruptedRecovered->actualRange.endFrame == 4);
    CHECK(interruptedRecovered->capturedFrames == 4);
    CHECK(interruptedRecovered->reason == AudioTakeReason::clockMismatch);
    CHECK(interruptedRecovered->gaps.empty());
    CHECK(interruptedRecovered->unknownResidual);
    CHECK(interruptedRecovered->residualFromFrame == 4);
}

TEST_CASE("P3 audio storage: interrupted segment scan and idempotent settle preserve residual frames") {
    PrivateProject project;
    AudioTakeStorageImpl storage(project.path());
    auto request = requestFor(project, std::string(kTakeThree), 16);
    std::string error;
    {
        auto writer = storage.create(request, error);
        REQUIRE(writer);
        const std::array<float, 4> a0{0.1F, 0.2F, 0.3F, 0.4F};
        const std::array<float, 4> b0{-0.1F, -0.2F, -0.3F, -0.4F};
        const std::array<AudioTakePcmTrack, 2> firstTracks{
            monoTrack(request, 0, a0), monoTrack(request, 1, b0)};
        REQUIRE(writer->append(AudioTakePcmBlock{0, 100, 9, 48'000, 4, firstTracks}, error));
        auto checkpoint = reportFor(request, AudioTakeState::recording, 0, 4);
        REQUIRE(writer->checkpoint(checkpoint, error));

        const std::array<float, 3> a1{0.5F, 0.6F, 0.7F};
        const std::array<float, 3> b1{-0.5F, -0.6F, -0.7F};
        const std::array<AudioTakePcmTrack, 2> secondTracks{
            monoTrack(request, 0, a1), monoTrack(request, 1, b1)};
        REQUIRE(writer->append(AudioTakePcmBlock{4, 104, 9, 48'000, 3, secondTracks}, error));
        // Leaving scope without finish simulates a process interruption: the first
        // all-track group is committed, while the active group remains recoverable.
    }

    const auto pending = project.path() / "recordings" / request.takeId / ".pending-00000002" /
                         "track-0000-run-0000.wav.part";
    REQUIRE(std::filesystem::exists(pending));
    {
        std::ofstream torn(pending, std::ios::binary | std::ios::app);
        REQUIRE(torn.good());
        const std::array<char, 3> tornTail{1, 2, 3};
        torn.write(tornTail.data(), static_cast<std::streamsize>(tornTail.size()));
        REQUIRE(torn.good());
    }
    const auto truncatedRoute = project.path() / "recordings" / request.takeId /
        ".pending-00000002" / "track-0001-run-0000.wav.part";
    std::filesystem::resize_file(truncatedRoute, 0);

    auto recovered = storage.recover(request.projectId, error);
    CHECK(error.empty());
    REQUIRE(recovered.size() == 1);
    CHECK(recovered[0].state == AudioTakeState::interrupted);
    CHECK(recovered[0].unknownResidual);
    CHECK(recovered[0].residualFromFrame == 7);
    CHECK(recovered[0].actualRange.endFrame == 4);
    REQUIRE(recovered[0].files.size() == 2); // pending bytes are not yet importable

    AudioTakeReport settled;
    REQUIRE(storage.settle(request.projectId, request.takeId, settled, error));
    CHECK(error.empty());
    CHECK(settled.state == AudioTakeState::interrupted);
    CHECK(settled.reason == AudioTakeReason::writerFailure);
    CHECK(settled.unknownResidual);
    CHECK(settled.residualFromFrame == 7);
    REQUIRE(settled.files.size() == 3);
    const auto interruptedRouteGap = std::find_if(settled.gaps.begin(), settled.gaps.end(),
        [](const auto& gap) {
            return gap.startFrame == 4 && gap.endFrame == 7 && gap.routeMask == 2 &&
                   gap.reason == AudioTakeGapReason::interrupted;
        });
    REQUIRE(interruptedRouteGap != settled.gaps.end());
    const auto tail = std::find_if(settled.files.begin(), settled.files.end(), [](const auto& file) {
        return file.trackId == "track.alpha" && file.startFrame == 4;
    });
    REQUIRE(tail != settled.files.end());
    CHECK(tail->frames == 3); // the trailing three torn bytes are not counted
    CHECK(tail->endFrame == 7);
    verifyWav(project.path() / tail->relativePath, 3);

    AudioTakeReport settledAgain;
    REQUIRE(storage.settle(request.projectId, request.takeId, settledAgain, error));
    CHECK(error.empty());
    CHECK(settledAgain.state == settled.state);
    CHECK(settledAgain.reason == settled.reason);
    CHECK(settledAgain.files.size() == settled.files.size());
    CHECK(settledAgain.files[2].relativePath == settled.files[2].relativePath);
    const auto onceMore = storage.recover(request.projectId, error);
    CHECK(error.empty());
    REQUIRE(onceMore.size() == 1);
    CHECK(onceMore[0].routes.size() == request.routes.size());
    CHECK(onceMore[0].routes[0].trackId == request.routes[0].trackId);
    CHECK(onceMore[0].routes[1].trackId == request.routes[1].trackId);
    CHECK(onceMore[0].files.size() == settled.files.size());
}

TEST_CASE("P3 audio storage: settling a zero-frame interrupted run removes the empty pending segment") {
    PrivateProject project;
    AudioTakeStorageImpl storage(project.path());
    auto request = requestFor(project, std::string(kTakeSeven), 8);
    std::string error;
    {
        auto writer = storage.create(request, error);
        REQUIRE(writer);
        const std::array<float, 2> left{0.1F, 0.2F};
        const std::array<float, 2> right{-0.1F, -0.2F};
        const std::array<AudioTakePcmTrack, 2> tracks{
            monoTrack(request, 0, left), monoTrack(request, 1, right)};
        REQUIRE(writer->append(AudioTakePcmBlock{0, 20, 9, 48'000, 2, tracks}, error));
        // Leaving the writer open simulates a crash while this segment is pending.
    }

    const auto takeDirectory = project.path() / "recordings" / request.takeId;
    std::filesystem::path pendingDirectory;
    for (const auto& entry : std::filesystem::directory_iterator(takeDirectory)) {
        if (entry.path().filename().string().starts_with(".pending-")) {
            pendingDirectory = entry.path();
            break;
        }
    }
    REQUIRE_FALSE(pendingDirectory.empty());
    std::vector<std::filesystem::path> pendingRuns;
    for (const auto& entry : std::filesystem::directory_iterator(pendingDirectory)) {
        if (entry.path().filename().string().ends_with(".wav.part")) {
            pendingRuns.push_back(entry.path());
        }
    }
    REQUIRE(pendingRuns.size() == request.routes.size());
    for (const auto& pendingRun : pendingRuns)
        std::filesystem::resize_file(pendingRun, 44); // Every route has a header but no PCM.

    AudioTakeReport settled;
    REQUIRE(storage.settle(request.projectId, request.takeId, settled, error));
    CHECK(error.empty());
    CHECK(settled.state == AudioTakeState::interrupted);
    CHECK(settled.reason == AudioTakeReason::writerFailure);
    CHECK(settled.files.empty());
    CHECK(settled.capturedFrames == 0);
    CHECK(settled.actualRange.startFrame == 0);
    CHECK(settled.actualRange.endFrame == 0);
    CHECK(settled.unknownResidual);
    CHECK(settled.residualFromFrame == 0);
    CHECK_FALSE(std::filesystem::exists(pendingDirectory));

    AudioTakeReport settledAgain;
    REQUIRE(storage.settle(request.projectId, request.takeId, settledAgain, error));
    CHECK(error.empty());
    CHECK(settledAgain.state == settled.state);
    CHECK(settledAgain.reason == settled.reason);
    CHECK(settledAgain.actualRange.startFrame == settled.actualRange.startFrame);
    CHECK(settledAgain.actualRange.endFrame == settled.actualRange.endFrame);
    CHECK(settledAgain.unknownResidual == settled.unknownResidual);
    CHECK_FALSE(std::filesystem::exists(pendingDirectory));
}

TEST_CASE("P3 audio storage: missing pending directory after checkpoint initialization settles safely") {
    PrivateProject project;
    AudioTakeStorageImpl storage(project.path());
    auto request = requestFor(project, std::string(kTakeFour), 32);
    std::string error;
    {
        auto writer = storage.create(request, error);
        REQUIRE(writer);
        const std::array<float, 4> left{0.1F, 0.2F, 0.3F, 0.4F};
        const std::array<float, 4> right{-0.1F, -0.2F, -0.3F, -0.4F};
        const std::array<AudioTakePcmTrack, 2> tracks{
            monoTrack(request, 0, left), monoTrack(request, 1, right)};
        REQUIRE(writer->append(AudioTakePcmBlock{0, 10, 9, 48'000, 4, tracks}, error));
        auto checkpoint = reportFor(request, AudioTakeState::recording, 0, 4);
        REQUIRE(writer->checkpoint(checkpoint, error));
    }

    // Simulate power loss after the manifest pointer is durable but before the
    // private segment directory is created.
    const auto takeDirectory = project.path() / "recordings" / request.takeId;
    const auto manifestPath = takeDirectory / "manifest.json";
    Json manifest;
    {
        std::ifstream file(manifestPath);
        REQUIRE(file.good());
        file >> manifest;
    }
    manifest["pendingSegment"] = 2;
    manifest["nextSegment"] = 3;
    {
        std::ofstream file(manifestPath, std::ios::trunc);
        REQUIRE(file.good());
        file << manifest.dump();
        REQUIRE(file.good());
    }
    CHECK_FALSE(std::filesystem::exists(takeDirectory / ".pending-00000002"));

    const auto scan = storage.recover_with_diagnostics(request.projectId);
    REQUIRE(scan.takes.size() == 1);
    CHECK(scan.diagnostics.empty());
    CHECK(scan.takes.front().state == AudioTakeState::interrupted);
    CHECK(scan.takes.front().residualFromFrame == 4);
    REQUIRE(scan.takes.front().files.size() == 2);

    AudioTakeReport settled;
    REQUIRE(storage.settle(request.projectId, request.takeId, settled, error));
    CHECK(error.empty());
    CHECK(settled.state == AudioTakeState::interrupted);
    CHECK(settled.residualFromFrame == 4);
    REQUIRE(settled.files.size() == 2);
    CHECK_FALSE(std::filesystem::exists(takeDirectory / ".pending-00000002"));
    AudioTakeReport settledAgain;
    REQUIRE(storage.settle(request.projectId, request.takeId, settledAgain, error));
    CHECK(settledAgain.files.size() == settled.files.size());
    CHECK(settledAgain.state == settled.state);
    const auto repeated = storage.recover(request.projectId, error);
    CHECK(error.empty());
    REQUIRE(repeated.size() == 1);
    CHECK(repeated.front().files.size() == settled.files.size());
}

TEST_CASE("P3 audio storage: traversal symlinks and corruption fail closed without external access") {
    PrivateProject project;
    PrivateProject external;
    const auto sentinel = external.path() / "sentinel.txt";
    {
        std::ofstream file(sentinel);
        REQUIRE(file.good());
        file << "outside-data";
    }

    // A symlink at the selected project's recovery root is never followed.
    std::filesystem::create_symlink(external.path(), project.path() / "recordings");
    AudioTakeStorageImpl symlinkRoot(project.path());
    auto invalid = requestFor(project, std::string(kTakeFour));
    std::string error;
    CHECK_FALSE(symlinkRoot.create(invalid, error));
    CHECK_FALSE(error.empty());
    CHECK(std::filesystem::exists(sentinel));
    {
        std::ifstream file(sentinel);
        std::string contents;
        file >> contents;
        CHECK(contents == "outside-data");
    }

    invalid.takeId = "../../outside";
    CHECK_FALSE(symlinkRoot.create(invalid, error));
    CHECK_FALSE(error.empty());

    // A symbolic-link segment and a hash-corrupted segment are rejected by
    // trusted rescan; neither can redirect the importer outside this project.
    PrivateProject linked;
    AudioTakeStorageImpl linkedStorage(linked.path());
    auto linkedRequest = requestFor(linked, std::string(kTakeOne));
    auto linkedWriter = linkedStorage.create(linkedRequest, error);
    REQUIRE(linkedWriter);
    const std::array<float, 2> left{0.1F, 0.2F};
    const std::array<float, 2> right{-0.1F, -0.2F};
    const std::array<AudioTakePcmTrack, 2> tracks{
        monoTrack(linkedRequest, 0, left), monoTrack(linkedRequest, 1, right)};
    REQUIRE(linkedWriter->append(AudioTakePcmBlock{0, 0, 9, 48'000, 2, tracks}, error));
    auto done = reportFor(linkedRequest, AudioTakeState::finalized, 0, 2, AudioTakeReason::rangeComplete);
    REQUIRE(linkedWriter->finish(done, error));
    linkedWriter.reset();
    REQUIRE(done.files.size() == 2);
    const auto linkedWav = linked.path() / done.files.front().relativePath;
    std::filesystem::remove(linkedWav);
    std::filesystem::create_symlink(sentinel, linkedWav);
    CHECK(linkedStorage.recover(linkedRequest.projectId, error).empty());
    CHECK_FALSE(error.empty());
    CHECK(std::filesystem::exists(sentinel));

    PrivateProject corrupt;
    AudioTakeStorageImpl corruptStorage(corrupt.path());
    auto corruptRequest = requestFor(corrupt, std::string(kTakeTwo));
    auto corruptWriter = corruptStorage.create(corruptRequest, error);
    REQUIRE(corruptWriter);
    const std::array<AudioTakePcmTrack, 2> corruptTracks{
        monoTrack(corruptRequest, 0, left), monoTrack(corruptRequest, 1, right)};
    REQUIRE(corruptWriter->append(AudioTakePcmBlock{0, 0, 9, 48'000, 2, corruptTracks}, error));
    auto corruptDone = reportFor(corruptRequest, AudioTakeState::finalized, 0, 2,
                                 AudioTakeReason::rangeComplete);
    REQUIRE(corruptWriter->finish(corruptDone, error));
    corruptWriter.reset();
    auto pcm = corrupt.path() / corruptDone.files.front().relativePath;
    {
        std::fstream file(pcm, std::ios::binary | std::ios::in | std::ios::out);
        REQUIRE(file.good());
        file.seekg(44);
        char sampleByte{};
        file.read(&sampleByte, 1);
        REQUIRE(file.gcount() == 1);
        sampleByte ^= 1;
        file.seekp(44);
        file.write(&sampleByte, 1);
        REQUIRE(file.good());
    }
    auto healthyRequest = requestFor(corrupt, std::string(kTakeFour));
    auto healthyWriter = corruptStorage.create(healthyRequest, error);
    REQUIRE(healthyWriter);
    const std::array<AudioTakePcmTrack, 2> healthyTracks{
        monoTrack(healthyRequest, 0, left), monoTrack(healthyRequest, 1, right)};
    REQUIRE(healthyWriter->append(AudioTakePcmBlock{0, 0, 9, 48'000, 2, healthyTracks}, error));
    auto healthyDone = reportFor(healthyRequest, AudioTakeState::finalized, 0, 2,
                                 AudioTakeReason::rangeComplete);
    REQUIRE(healthyWriter->finish(healthyDone, error));
    healthyWriter.reset();
    const auto scan = corruptStorage.recover_with_diagnostics(corruptRequest.projectId);
    REQUIRE(scan.takes.size() == 1);
    CHECK(scan.takes.front().takeId == healthyRequest.takeId);
    REQUIRE(scan.diagnostics.size() == 1);
    CHECK(scan.diagnostics.front().takeId == corruptRequest.takeId);
    CHECK(scan.diagnostics.front().message.find('/') == std::string::npos);
    const auto publicScan = corruptStorage.recover(corruptRequest.projectId, error);
    CHECK(publicScan.size() == 1);
    CHECK(publicScan.front().takeId == healthyRequest.takeId);
    CHECK_FALSE(error.empty());
    PrivateProject malformed;
    AudioTakeStorageImpl malformedStorage(malformed.path());
    auto malformedRequest = requestFor(malformed, std::string(kTakeThree));
    auto malformedWriter = malformedStorage.create(malformedRequest, error);
    REQUIRE(malformedWriter);
    const std::array<AudioTakePcmTrack, 2> malformedTracks{
        monoTrack(malformedRequest, 0, left), monoTrack(malformedRequest, 1, right)};
    REQUIRE(malformedWriter->append(AudioTakePcmBlock{0, 0, 9, 48'000, 2, malformedTracks}, error));
    auto malformedDone = reportFor(malformedRequest, AudioTakeState::finalized, 0, 2,
                                   AudioTakeReason::rangeComplete);
    REQUIRE(malformedWriter->finish(malformedDone, error));
    malformedWriter.reset();
    const auto manifestPath = malformed.path() / "recordings" / malformedRequest.takeId / "manifest.json";
    Json tampered;
    {
        std::ifstream file(manifestPath);
        REQUIRE(file.good());
        file >> tampered;
    }
    tampered["materialPath"] = "../../outside/sentinel.txt";
    {
        std::ofstream file(manifestPath, std::ios::trunc);
        REQUIRE(file.good());
        file << tampered.dump();
        REQUIRE(file.good());
    }
    CHECK(malformedStorage.recover(malformedRequest.projectId, error).empty());
    CHECK_FALSE(error.empty());
    CHECK(std::filesystem::exists(sentinel));
}
