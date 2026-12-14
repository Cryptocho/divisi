#include <divisi/audio_input.hpp>
#include <divisi/live.hpp>
#include <divisi/live_audio_capture.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <spawn.h>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <utility>
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {
using namespace divisi;

constexpr std::uint32_t kSampleRate = 48'000;

struct ChildProcess {
    pid_t pid{-1};
    ~ChildProcess() { stop(); }

    void stop() noexcept {
        if (pid <= 0)
            return;
        (void)::kill(pid, SIGTERM);
        int status{};
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        pid = -1;
    }
};

class PrivateProjectDirectory {
public:
    ~PrivateProjectDirectory() {
        if (!path_.empty()) {
            std::error_code error;
            std::filesystem::remove_all(path_, error);
        }
    }

    bool create() {
        const char* root = std::getenv("DIVISI_PRIVATE_ROOT");
        if (root == nullptr || root[0] == '\0')
            return false;
        std::string pattern = (std::filesystem::path(root) / "capture-project-XXXXXX").string();
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        char* created = ::mkdtemp(writable.data());
        if (created == nullptr)
            return false;
        path_ = created;
        return true;
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

[[nodiscard]] bool private_graph_enabled() noexcept {
    const char* value = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    return value != nullptr && std::string(value) == "1";
}

bool start_audio_sender(ChildProcess& child, const char* nodeName) {
    const char* executable = std::getenv("DIVISI_PRIVATE_AUDIO_SENDER");
    if (executable == nullptr || executable[0] == '\0')
        return false;
    std::array<char*, 14> arguments{};
    arguments[0] = const_cast<char*>(executable);
    arguments[1] = const_cast<char*>("--node-name");
    arguments[2] = const_cast<char*>(nodeName);
    arguments[3] = const_cast<char*>("--duration-ms");
    arguments[4] = const_cast<char*>("60000");
    arguments[5] = const_cast<char*>("--signal");
    arguments[6] = const_cast<char*>("tones");
    arguments[7] = const_cast<char*>("--left-hz");
    arguments[8] = const_cast<char*>("440");
    arguments[9] = const_cast<char*>("--right-hz");
    arguments[10] = const_cast<char*>("880");
    arguments[11] = const_cast<char*>("--amplitude");
    arguments[12] = const_cast<char*>("0.25");
    arguments[13] = nullptr;
    return ::posix_spawn(&child.pid, executable, nullptr, nullptr, arguments.data(), environ) == 0;
}

bool wait_for_source(AudioInputSource& source, const char* nodeName) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        try {
            const auto sources = AudioInput::enumerate_sources();
            const auto found = std::find_if(sources.begin(), sources.end(), [&](const auto& item) {
                return item.name == nodeName;
            });
            if (found != sources.end()) {
                source = *found;
                return true;
            }
        } catch (...) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

Project make_project() {
    Project project;
    project.id = "p3.live.capture.integration";
    project.name = "Private PipeWire capture fixture";
    project.revisionId = "capture-revision-1";
    project.sampleRate = kSampleRate;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};

    Track master;
    master.id = "capture.master";
    master.kind = TrackKind::master;
    master.order = 100;

    Track voice;
    voice.id = "capture.voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"capture.synth"};

    Track highRoute;
    highRoute.id = "capture.route.880";
    highRoute.kind = TrackKind::audio;
    highRoute.order = 1;
    highRoute.outputId = master.id;

    Track lowRoute;
    lowRoute.id = "capture.route.440";
    lowRoute.kind = TrackKind::audio;
    lowRoute.order = 2;
    lowRoute.outputId = master.id;
    project.tracks = {master, voice, highRoute, lowRoute};

    Device synth;
    synth.id = "capture.synth";
    synth.kind = "synth";
    synth.seed = 0x314159;
    synth.parameters = {{"level", 0.5}, {"unison", 1.0}, {"detune_cents", 0.0},
                        {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                        {"oscillator2_level", 0.0}, {"waveform", 4.0}};
    project.devices.push_back(std::move(synth));

    Pattern pattern;
    pattern.id = "capture.pattern";
    pattern.loopDuration = MusicalTime{16, 1};
    Note note;
    note.id = "capture.note";
    note.start = MusicalTime{0, 1};
    note.length = MusicalTime{16, 1};
    note.pitch = 60;
    note.velocity = 1.0;
    pattern.notes.push_back(std::move(note));
    project.patterns.push_back(std::move(pattern));

    Clip clip;
    clip.id = "capture.clip";
    clip.trackId = voice.id;
    clip.start = MusicalTime{0, 1};
    clip.length = MusicalTime{16, 1};
    clip.patternId = "capture.pattern";
    project.clips.push_back(std::move(clip));
    return project;
}

LiveCommittedSnapshot snapshot(const Project& project) {
    LiveCommittedSnapshot result;
    result.project = std::make_shared<const Project>(project);
    result.branch = "main";
    result.revision = project.revisionId;
    result.compileOptions.engine.sampleRate = kSampleRate;
    result.compileOptions.engine.maxFrames = 512;
    return result;
}

bool wait_for_graph(LiveRuntime& live, std::uint64_t request,
                    std::chrono::milliseconds timeout = std::chrono::seconds(8)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == request && status.activeRevision == "capture-revision-1")
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

template <typename Predicate>
bool wait_until(Predicate&& predicate,
                std::chrono::milliseconds timeout = std::chrono::seconds(8)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

LiveAudioCaptureRequest capture_request(const Project& project, std::string takeId,
                                        const std::string& sourceSerial,
                                        std::uint64_t graphRequest,
                                        std::uint64_t startFrame,
                                        std::uint64_t endFrame) {
    LiveAudioCaptureRequest request;
    request.take.takeId = std::move(takeId);
    request.take.projectId = project.id;
    request.take.sessionIdentity = "private-capture-session";
    request.take.branch = "main";
    request.take.expectedHead = project.revisionId;
    request.take.sessionEpoch = 1;
    request.take.sourceSerial = sourceSerial;
    request.take.mode = AudioTakeMode::record;
    request.take.startFrame = startFrame;
    request.take.endFrame = endFrame;
    request.take.sampleRate = project.sampleRate;
    request.take.placementDelayFrames = 0;
    request.take.maximumFramesPerBlock = 4096;
    request.take.ringSlots = 64;
    request.take.maximumGapRecords = 4096;
    request.graphRequest = graphRequest;
    request.callbackTimeout = std::chrono::milliseconds(500);
    request.sourcePrimeTimeout = std::chrono::seconds(5);
    // Deliberately reverse the physical channels; the controller must build a sorted
    // minimum union and remap both mono routes to their intended graph planes.
    request.routes = {
        {"capture.route.880", 1, std::nullopt},
        {"capture.route.440", 0, std::nullopt},
    };
    return request;
}

struct PcmSummary {
    std::size_t frames{};
    std::size_t crossings{};
    double squareSum{};
};

PcmSummary read_track_pcm(const std::filesystem::path& projectRoot,
                          const AudioTakeReport& report,
                          std::string_view trackId) {
    PcmSummary summary;
    for (const auto& file : report.files) {
        if (file.trackId != trackId || !file.complete || file.frames == 0)
            continue;
        const std::filesystem::path relative(file.relativePath);
        if (relative.is_absolute())
            continue;
        bool unsafe = false;
        for (const auto& component : relative)
            unsafe = unsafe || component == ".." || component == ".";
        if (unsafe)
            continue;

        std::ifstream input(projectRoot / relative, std::ios::binary);
        std::array<unsigned char, 44> header{};
        if (!input.read(reinterpret_cast<char*>(header.data()),
                        static_cast<std::streamsize>(header.size())))
            continue;
        if (header[0] != 'R' || header[1] != 'I' || header[2] != 'F' || header[3] != 'F' ||
            header[36] != 'd' || header[37] != 'a' || header[38] != 't' || header[39] != 'a')
            continue;

        float prior = 0.0F;
        bool havePrior = false;
        const std::size_t toRead = static_cast<std::size_t>(
            std::min<std::uint64_t>(file.frames, 16'384));
        for (std::size_t frame = 0; frame < toRead; ++frame) {
            std::array<unsigned char, 4> bytes{};
            if (!input.read(reinterpret_cast<char*>(bytes.data()), 4))
                break;
            const std::uint32_t bits = static_cast<std::uint32_t>(bytes[0]) |
                (static_cast<std::uint32_t>(bytes[1]) << 8U) |
                (static_cast<std::uint32_t>(bytes[2]) << 16U) |
                (static_cast<std::uint32_t>(bytes[3]) << 24U);
            const float sample = std::bit_cast<float>(bits);
            if (!std::isfinite(sample))
                break;
            summary.squareSum += static_cast<double>(sample) * sample;
            if (havePrior && std::abs(sample) > 1.0e-5F && std::abs(prior) > 1.0e-5F &&
                ((sample < 0.0F) != (prior < 0.0F)))
                ++summary.crossings;
            prior = sample;
            havePrior = true;
            ++summary.frames;
        }
    }
    return summary;
}

} // namespace

TEST_CASE("PipeWireAudioCapture: LiveAudioCapture correlates real output, trims, and requires explicit reconnect") {
    REQUIRE(private_graph_enabled());
    PrivateProjectDirectory projectDirectory;
    REQUIRE(projectDirectory.create());

    Project project = make_project();
    auto storage = make_audio_take_storage(projectDirectory.path());
    REQUIRE(storage != nullptr);

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project)));
    REQUIRE(live.start_pipewire());
    const std::uint64_t initialRequest = live.graph_status().request;
    REQUIRE_MESSAGE(wait_for_graph(live, initialRequest), live.graph_status().error);
    const std::uint64_t graphRequest = live.graph_status().activeRequest;
    REQUIRE(graphRequest != 0);

    ChildProcess firstSender;
    constexpr const char* firstNode = "divisi-capture-input-one";
    REQUIRE(start_audio_sender(firstSender, firstNode));
    AudioInputSource firstSource;
    REQUIRE(wait_for_source(firstSource, firstNode));
    REQUIRE(firstSource.channel_count == 2);

    LiveAudioCapture& capture = live.audio_capture();
    constexpr std::uint64_t firstStart = 2'048;
    constexpr std::uint64_t firstEnd = 200'000;
    LiveAudioCaptureRequest interruptedRequest = capture_request(
        project, "c7e0e983-61f4-4b0a-beb4-a84d533a48c1", firstSource.serial, graphRequest,
        firstStart, firstEnd);
    std::string error;
    REQUIRE_MESSAGE(capture.begin(interruptedRequest, project, *storage, error), error);
    REQUIRE(wait_until([&] { return capture.poll().sourcePrimed; }));
    CHECK(capture.poll().waitingFor == LiveAudioCaptureWait::transport);
    CHECK(capture.poll().transportObserved == false);

    REQUIRE(live.play());
    const bool correlatedInput = wait_until([&] {
        const auto status = capture.poll();
        return status.transportObserved && status.commonClockObserved &&
               status.take.capturedFrames >= 8'192;
    });
    const auto liveCaptureStatus = capture.poll();
    const std::string captureDiagnostic =
        "state=" + std::to_string(static_cast<int>(liveCaptureStatus.state)) +
        " wait=" + std::to_string(static_cast<int>(liveCaptureStatus.waitingFor)) +
        " reason=" + std::to_string(static_cast<int>(liveCaptureStatus.reason)) +
        " outputClock=" + std::to_string(liveCaptureStatus.outputClockId) +
        " inputClock=" + std::to_string(liveCaptureStatus.inputClockId) +
        " common=" + std::to_string(liveCaptureStatus.commonClockObserved) +
        " primed=" + std::to_string(liveCaptureStatus.sourcePrimed) +
        " transport=" + std::to_string(liveCaptureStatus.transportObserved) +
        " callbacks=" + std::to_string(liveCaptureStatus.inputCallbacks) +
        " frames=" + std::to_string(liveCaptureStatus.inputFrames) +
        " captured=" + std::to_string(liveCaptureStatus.take.capturedFrames) +
        " takeReason=" + std::to_string(static_cast<int>(liveCaptureStatus.take.reason)) +
        " message=" + liveCaptureStatus.message;
    REQUIRE_MESSAGE(correlatedInput, captureDiagnostic);
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(live.stats().pipewire.callbacks > 0);
    CHECK(live.stats().renderedCallbacks > 0);
    const auto meters = live.track_meters();
    const auto voiceMeter = std::find_if(meters.begin(), meters.end(), [](const auto& meter) {
        return meter.trackId == "capture.voice";
    });
    REQUIRE(voiceMeter != meters.end());
    CHECK((voiceMeter->peakLeft > 1.0e-6F || voiceMeter->peakRight > 1.0e-6F));
    CHECK(liveCaptureStatus.outputClockId == liveCaptureStatus.inputClockId);

    firstSender.stop(); // actual private PipeWire node unplug
    REQUIRE(wait_until([&] {
        const auto status = capture.poll();
        return status.state == LiveAudioCaptureState::interrupted;
    }, std::chrono::seconds(6)));
    const AudioTakeReport partial = capture.drain();
    CHECK(partial.state == AudioTakeState::interrupted);
    CHECK(partial.clockId == liveCaptureStatus.outputClockId);
    CHECK(partial.reason == AudioTakeReason::sourceDisconnected);
    CHECK(partial.actualRange.startFrame >= firstStart);
    CHECK(partial.actualRange.endFrame > partial.actualRange.startFrame);
    CHECK(partial.capturedFrames > 0);
    CHECK((partial.unknownResidual || !partial.gaps.empty()));
    REQUIRE_FALSE(partial.files.empty());
    const auto partialSamples = read_track_pcm(projectDirectory.path(), partial,
                                               "capture.route.880");
    CHECK(partialSamples.frames > 0);
    CHECK(partialSamples.squareSum > 0.0);

    std::string recoveryError;
    const auto recovered = LiveAudioCapture::recover(*storage, project.id, recoveryError);
    REQUIRE_MESSAGE(!recovered.empty(), recoveryError);
    const auto recoveredTake = std::find_if(recovered.begin(), recovered.end(), [](const auto& item) {
        return item.takeId == "c7e0e983-61f4-4b0a-beb4-a84d533a48c1";
    });
    REQUIRE(recoveredTake != recovered.end());
    CHECK(recoveredTake->state == AudioTakeState::interrupted);
    CHECK(recoveredTake->capturedFrames > 0);

    const auto callbacksAfterUnplug = capture.poll().inputCallbacks;
    ChildProcess replacementSender;
    constexpr const char* replacementNode = "divisi-capture-input-reselected";
    REQUIRE(start_audio_sender(replacementSender, replacementNode));
    AudioInputSource replacementSource;
    REQUIRE(wait_for_source(replacementSource, replacementNode));
    REQUIRE(replacementSource.serial != firstSource.serial);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(capture.poll().inputCallbacks == callbacksAfterUnplug);
    CHECK(capture.poll().state == LiveAudioCaptureState::interrupted);

    const std::uint64_t retryStart = live.transport().timelineFrame + 30'000;
    constexpr std::uint64_t retryLength = 16'384;
    LiveAudioCaptureRequest retryRequest = capture_request(
        project, "c7e0e983-61f4-4b0a-beb4-a84d533a48c2", replacementSource.serial, graphRequest,
        retryStart, retryStart + retryLength);
    REQUIRE_MESSAGE(capture.begin(retryRequest, project, *storage, error), error);
    REQUIRE(wait_until([&] {
        const auto status = capture.poll();
        return status.sourcePrimed && status.transportObserved && status.commonClockObserved;
    }));
    REQUIRE(wait_until([&] {
        return capture.poll().state == LiveAudioCaptureState::complete;
    }, std::chrono::seconds(6)));

    const AudioTakeReport complete = capture.drain();
    CHECK(complete.state == AudioTakeState::finalized);
    CHECK(complete.reason == AudioTakeReason::rangeComplete);
    CHECK(complete.requestedRange.startFrame == retryStart);
    CHECK(complete.requestedRange.endFrame == retryStart + retryLength);
    CHECK(complete.actualRange.startFrame == retryStart);
    CHECK(complete.actualRange.endFrame == retryStart + retryLength);
    CHECK(complete.capturedFrames == retryLength);
    CHECK(complete.droppedFrames == 0);
    CHECK(complete.gaps.empty());
    REQUIRE(complete.files.size() >= 2);

    const auto high = read_track_pcm(projectDirectory.path(), complete, "capture.route.880");
    const auto low = read_track_pcm(projectDirectory.path(), complete, "capture.route.440");
    CHECK(high.frames > 0);
    CHECK(low.frames > 0);
    CHECK(high.squareSum > 0.0);
    CHECK(low.squareSum > 0.0);
    CHECK(high.crossings > low.crossings * 3 / 2);

    const LiveAudioCaptureStatus finalStatus = capture.poll();
    CHECK(finalStatus.outputClockId == finalStatus.inputClockId);
    CHECK(complete.clockId == finalStatus.outputClockId);
    CHECK(finalStatus.commonClockObserved);
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
}
