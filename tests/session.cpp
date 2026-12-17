#include <divisi/demo.hpp>
#include <divisi/engine.hpp>
#include <divisi/audition.hpp>
#include <divisi/history.hpp>
#include <divisi/commands.hpp>
#include <divisi/kit.hpp>
#include <divisi/live.hpp>
#include <divisi/session.hpp>
#include <divisi/authorized_jobs.hpp>
#include <divisi/media.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <atomic>
#include <filesystem>
#include <string>
#include <stdexcept>
#include <utility>
#include <thread>
#include <vector>

namespace {
using Json = nlohmann::json;

struct RecordingLiveSink final : divisi::LiveSink {
    std::vector<std::pair<std::string, std::string>> publications;
    std::vector<std::string> projectIds;
    std::vector<std::size_t> trackCounts;
    std::vector<std::string> masterTrackIds;
    std::vector<std::vector<std::pair<std::string, std::uint32_t>>> deviceAlgorithmVersions;
    bool acceptPublications{true};
    std::size_t publicationCount{};
    std::size_t publicationCountAtGestureBegin{};
    std::size_t gestureEndCount{};
    bool gestureEndAfterPublication{};
    bool throwOnPublication{false};
    bool publish_committed_snapshot(divisi::LiveCommittedSnapshot snapshot) override {
        ++publicationCount;
        publications.emplace_back(snapshot.branch, snapshot.revision);
        projectIds.push_back(snapshot.project ? snapshot.project->id : std::string{});
        trackCounts.push_back(snapshot.project ? snapshot.project->tracks.size() : 0);
        std::string masterId;
        if (snapshot.project) {
            const auto master = std::find_if(snapshot.project->tracks.begin(), snapshot.project->tracks.end(),
                [](const auto& track) { return track.kind == divisi::TrackKind::master; });
            if (master != snapshot.project->tracks.end()) masterId = master->id;
        }
        masterTrackIds.push_back(std::move(masterId));
        std::vector<std::pair<std::string, std::uint32_t>> versions;
        if (snapshot.project) {
            for (const auto& device : snapshot.project->devices) {
                versions.emplace_back(device.id, device.algorithmVersion);
            }
        }
        deviceAlgorithmVersions.push_back(std::move(versions));
        if (throwOnPublication) throw std::runtime_error("test Live sink exception");
        return acceptPublications;
    }
    bool parameter_gesture_begin(const divisi::LiveParameterGesture&) noexcept override {
        publicationCountAtGestureBegin = publicationCount;
        return true;
    }
    bool parameter_gesture_change(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool parameter_gesture_cancel(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool parameter_gesture_end(const divisi::LiveParameterGesture&) noexcept override {
        ++gestureEndCount;
        gestureEndAfterPublication = publicationCount > publicationCountAtGestureBegin;
        return true;
    }
    bool submit_agent_parameter(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool invalidate_agent_target(const divisi::LiveParameterTarget&, std::uint64_t) noexcept override { return true; }
};

struct RecordingLiveInspector final : divisi::LiveInspector {
    divisi::LiveTapContext context;
    std::uint64_t nextCaptureId{1};
    std::map<std::uint64_t, divisi::LiveTapCapturePage> captures;
    std::vector<divisi::LiveTapCaptureRequest> requests;
    std::vector<std::uint64_t> cancelled;
    std::vector<std::uint64_t> released;
    mutable std::vector<std::uint32_t> readLimits;

    divisi::LiveGraphStatus active_live_graph_status() const override { return context.graph; }
    divisi::LiveTapContext active_live_tap_context() const override { return context; }
    std::vector<divisi::LiveProbeDescriptor> live_probe_descriptors() const override {
        return {{"synth/voice/0/osc1", divisi::ProbeValueKind::stereo}};
    }
    bool begin_live_tap_capture(const divisi::LiveTapCaptureRequest& request,
                                std::uint64_t& captureId) override {
        if (context.graph.compiling || request.expectedProjectId != context.graph.activeProjectId ||
            request.expectedBranch != context.graph.activeBranch ||
            request.expectedRevision != context.graph.activeRevision ||
            request.durationMs == 0 || request.durationMs > 5'000) return false;
        requests.push_back(request);
        captureId = nextCaptureId++;
        divisi::LiveTapCapturePage page;
        page.status.captureId = captureId;
        page.status.state = divisi::LiveTapCaptureState::capturing;
        page.status.projectId = request.expectedProjectId;
        page.status.branch = request.expectedBranch;
        page.status.revision = request.expectedRevision;
        page.status.sourceId = request.sourceId;
        page.status.kind = divisi::ProbeValueKind::stereo;
        page.status.sampleRate = 48'000;
        page.status.delayCompensationFrames = context.graph.delayCompensationFrames;
        page.status.requestedFrames = static_cast<std::uint64_t>(request.durationMs) * 48;
        page.status.capturedFrames = 1;
        page.status.firstTimelineFrame = 100;
        page.status.firstMonotonicFrame = 200;
        page.status.lastTimelineFrame = 100;
        page.status.lastMonotonicFrame = 200;
        page.status.activeOverrides = context.activeOverrides;
        divisi::ProbeSample sample;
        sample.timelineFrame = 100;
        sample.monotonicFrame = 200;
        sample.stereo = {0.25F, -0.25F};
        page.samples.push_back(sample);
        page.nextOffset = 1;
        captures.emplace(captureId, std::move(page));
        return true;
    }
    bool read_live_tap_capture(std::uint64_t captureId, std::uint64_t offset,
                               std::uint32_t limit,
                               divisi::LiveTapCapturePage& page) const override {
        const auto found = captures.find(captureId);
        if (found == captures.end() || limit == 0 || limit > 4096) return false;
        readLimits.push_back(limit);
        page.status = found->second.status;
        const auto begin = std::min<std::size_t>(offset, found->second.samples.size());
        const auto end = std::min(found->second.samples.size(), begin + limit);
        page.samples.assign(found->second.samples.begin() + static_cast<std::ptrdiff_t>(begin),
                            found->second.samples.begin() + static_cast<std::ptrdiff_t>(end));
        page.nextOffset = end;
        return true;
    }
    bool cancel_live_tap_capture(std::uint64_t captureId) noexcept override {
        cancelled.push_back(captureId);
        const auto found = captures.find(captureId);
        if (found == captures.end()) return false;
        found->second.status.state = divisi::LiveTapCaptureState::cancelled;
        found->second.status.endReason = divisi::LiveTapCaptureEndReason::cancelled;
        return true;
    }
    bool release_live_tap_capture(std::uint64_t captureId) noexcept override {
        released.push_back(captureId);
        return captures.erase(captureId) != 0;
    }
};

struct ScopedObservationProvider final : divisi::ObservationProvider {
    std::string owner;
    std::string projectId;
    std::filesystem::path root;
    static constexpr std::string_view jobId = "observation-test-job";

    Json submit(std::string_view method, const Json& params, const divisi::Project& snapshot,
                const std::filesystem::path& projectRoot,
                const divisi::ClientContext& client) override {
        if (method == "listen" || method == "observe") {
            owner = client.clientId;
            projectId = snapshot.id;
            root = projectRoot;
            return {{"job_id", jobId}, {"observation_id", jobId}, {"state", "queued"}};
        }
        const auto requestedJob = params.value("observation_id",
            params.value("job_id", std::string{}));
        if (requestedJob != jobId || client.clientId != owner ||
            snapshot.id != projectId || projectRoot.lexically_normal() != root.lexically_normal()) {
            if (method == "media.chunk") {
                return {{"error", {{"code", "NOT_FOUND"},
                                   {"message", "missing /private/root/asset.wav bytes=secret"}}}};
            }
            return {{"code", "NOT_FOUND"}};
        }
        if (method == "observation.status") return {{"job_id", jobId}, {"state", "completed"}};
        if (method == "observation.get") return {{"job_id", jobId}, {"result", "owned"}};
        if (method == "observation.cancel") return {{"job_id", jobId}, {"cancelled", true}};
        if (method == "media.chunk") {
            const auto offset = params.value("offset", std::size_t{0});
            return {{"job_id", jobId}, {"artifact_id", params.value("artifact_id", std::string{})},
                    {"offset", offset}, {"chunk_bytes", 1}, {"total_bytes", 1},
                    {"mime_type", "audio/wav"}, {"sha256", "test-hash"},
                    {"data_base64", "AA=="}, {"done", true}, {"next_offset", offset + 1}};
        }
        return {{"code", "UNSUPPORTED"}};
};
};

struct RecordingObservationProvider final : divisi::ObservationProvider {
    std::string lastMethod;
    Json lastParams{Json::object()};
    divisi::Project lastSnapshot;
    std::vector<divisi::Project> lastSnapshots;
    std::size_t submitCount{};
    std::size_t groupSubmitCount{};

    Json submit(std::string_view method, const Json& params, const divisi::Project& snapshot,
                const std::filesystem::path&, const divisi::ClientContext&) override {
        lastMethod = std::string(method);
        lastParams = params;
        lastSnapshot = snapshot;
        ++submitCount;
        return {{"accepted", true}, {"job_id", "recorded-job"}};
    }

    Json submitGroup(std::string_view method, const Json& params,
                     std::span<const divisi::Project> snapshots,
                     const std::filesystem::path&,
                     const divisi::ClientContext&) override {
        lastMethod = std::string(method);
        lastParams = params;
        lastSnapshots.assign(snapshots.begin(), snapshots.end());
        ++groupSubmitCount;
        return {{"accepted", true}, {"group_id", "recorded-group"},
                {"job_id", "recorded-group-job"}};
    }
    std::vector<std::string> revokedClients;

    void revokeClient(std::string_view clientId) override {
        revokedClients.emplace_back(clientId);
    }
    std::shared_ptr<const divisi::AuditionGroup> audition;

    std::expected<std::shared_ptr<const divisi::AuditionGroup>, divisi::ObservationAccessError>
    auditionGroup(std::string_view jobId, const divisi::ClientContext& client,
                  const std::filesystem::path&) const override {
        if (!client.trustedUser) {
            return std::unexpected(divisi::ObservationAccessError{
                "FORBIDDEN", "trusted in-process access is required"});
        }
        if (jobId != "recorded-group-job" || lastMethod != "compare" ||
            !lastParams.value("audition_group", false) || !audition) {
            return std::unexpected(divisi::ObservationAccessError{
                "NOT_FOUND", "requested compare audition group is unavailable"});
        }
        return audition;
    }
};

struct ScratchRepository {
    std::filesystem::path root;
    explicit ScratchRepository(std::string_view name) {
        static std::atomic_uint64_t sequence{0};
        root = std::filesystem::current_path() / "build" / "Session" / "repositories" /
               (std::string(name) + "-" + std::to_string(sequence.fetch_add(1)) + ".divisi");
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root.parent_path());
    }
    ~ScratchRepository() { std::filesystem::remove_all(root); }
};

struct ScratchPath {
    std::filesystem::path path;
    bool directory{false};
    ScratchPath(std::filesystem::path value, bool isDirectory = false)
        : path(std::move(value)), directory(isDirectory) {}
    ScratchPath(const ScratchPath&) = delete;
    ScratchPath& operator=(const ScratchPath&) = delete;
    ScratchPath(ScratchPath&& other) noexcept
        : path(std::move(other.path)), directory(other.directory) {
        other.directory = false;
        other.path.clear();
    }
    ScratchPath& operator=(ScratchPath&&) = delete;
    ~ScratchPath() {
        std::error_code ignored;
        if (directory) std::filesystem::remove_all(path, ignored);
        else std::filesystem::remove(path, ignored);
    }
};

[[nodiscard]] ScratchPath writeTestWav(const std::filesystem::path& parent,
                                       std::string_view name,
                                       std::size_t frames,
                                       std::uint32_t sampleRate,
                                       std::uint32_t variant = 0) {
    const auto path = parent / (std::string(name) + ".wav");
    std::vector<divisi::Stereo> samples(frames);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const auto value = static_cast<float>((i * 37U + variant * 19U) % 997U) / 997.0F - 0.5F;
        samples[i] = {value * 0.4F, -value * 0.25F};
    }
    const auto written = divisi::write_wav(path, samples, sampleRate,
                                            divisi::WavEncoding::float32);
    if (!written) throw std::runtime_error(written.error().message);
    return ScratchPath(path);
}

void mutateSameSize(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not read test asset for mutation");
    std::vector<char> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (bytes.size() < 64) throw std::runtime_error("test WAV is unexpectedly short");
    bytes[bytes.size() / 2U] ^= 0x01;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!output) throw std::runtime_error("could not mutate test asset");
}

[[nodiscard]] divisi::SessionOptions testOptions() {
    divisi::SessionOptions options;
    options.compileCandidate = [](const divisi::Project&) -> std::optional<std::string> { return std::nullopt; };
    return options;
}

[[nodiscard]] Json rpc(divisi::Session& session, std::string_view method, Json params,
                       const divisi::ClientContext& client, std::string id = "test") {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", method}, {"params", std::move(params)}}, client);
}

[[nodiscard]] std::string errorCode(const Json& response) {
    if (!response.contains("error")) return {};
    return response.at("error").value("data", Json::object()).value("code", std::string{});
}

[[nodiscard]] const divisi::Clip& clipOnTrack(const divisi::Project& project, std::string_view trackId) {
    const auto it = std::find_if(project.clips.begin(), project.clips.end(), [&](const auto& clip) {
        return clip.trackId == trackId;
    });
    REQUIRE(it != project.clips.end());
    return *it;
}

[[nodiscard]] const divisi::Note& noteById(const divisi::Project& project,
                                           std::string_view patternId, std::string_view noteId) {
    const auto pattern = std::find_if(project.patterns.begin(), project.patterns.end(), [&](const auto& value) {
        return value.id == patternId;
    });
    REQUIRE(pattern != project.patterns.end());
    const auto note = std::find_if(pattern->notes.begin(), pattern->notes.end(), [&](const auto& value) {
        return value.id == noteId;
    });
    REQUIRE(note != pattern->notes.end());
    return *note;
}

[[nodiscard]] divisi::Device& device(divisi::Project& project, std::string_view id) {
    const auto it = std::find_if(project.devices.begin(), project.devices.end(), [&](const auto& value) {
        return value.id == id;
    });
    REQUIRE(it != project.devices.end());
    return *it;
}

[[nodiscard]] divisi::ClientContext candidateClient(std::string id = "agent-a") {
    divisi::ClientContext client;
    client.clientId = std::move(id);
    client.permissions = {divisi::Permission::readProject, divisi::Permission::createBranch,
                          divisi::Permission::writeBranch, divisi::Permission::rewind};
    client.readableBranches = {"main"};
    return client;
}

[[nodiscard]] std::string commitEdit(divisi::Session& session, const divisi::ClientContext& client,
                                     std::string branch, std::string baseRevision,
                                     Json ops, std::string key) {
    const auto edited = rpc(session, "edit", {
        {"branch", branch}, {"base_revision", baseRevision}, {"idempotency_key", key + "-edit"},
        {"label", key}, {"ops", std::move(ops)},
    }, client, key + "-edit-request");
    REQUIRE(edited.contains("result"));
    const auto tx = edited.at("result").at("transaction_id").get<std::string>();
    const auto committed = rpc(session, "commit", {
        {"branch", branch}, {"transaction_id", tx}, {"expected_head", baseRevision},
        {"idempotency_key", key + "-commit"},
    }, client, key + "-commit-request");
    REQUIRE(committed.contains("result"));
    return committed.at("result").at("revision").get<std::string>();
}
constexpr std::uint32_t kSessionTapBlock = 128;

[[nodiscard]] divisi::Project makeSessionTapProject() {
    divisi::Project project;
    project.id = "session.tap.project";
    project.name = "Session Live tap integration";
    project.sampleRate = 48'000;

    divisi::Track master;
    master.id = "session.tap.master";
    master.name = "Master";
    master.kind = divisi::TrackKind::master;
    master.order = 1;

    divisi::Track voice;
    voice.id = "demo.mid_saw";
    voice.name = "Sustained voice";
    voice.kind = divisi::TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"demo.mid_saw.synth"};
    project.tracks = {master, voice};

    divisi::Device synth;
    synth.id = "demo.mid_saw.synth";
    synth.kind = "synth";
    synth.seed = 123;
    synth.parameters = {{"level", 1.0}, {"unison", 1.0}, {"detune_cents", 0.0},
                        {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                        {"oscillator2_level", 0.0}, {"waveform", 4.0}};
    project.devices.push_back(std::move(synth));

    divisi::Pattern pattern;
    pattern.id = "session.tap.pattern";
    pattern.name = "Sustained note";
    pattern.loopDuration = divisi::MusicalTime{8, 1};
    divisi::Note note;
    note.id = "session.tap.note";
    note.start = divisi::MusicalTime{0, 1};
    note.length = divisi::MusicalTime{8, 1};
    note.pitch = 60;
    note.velocity = 1.0;
    pattern.notes.push_back(std::move(note));
    project.patterns.push_back(std::move(pattern));

    divisi::Clip clip;
    clip.id = "session.tap.clip";
    clip.trackId = voice.id;
    clip.length = divisi::MusicalTime{8, 1};
    clip.patternId = "session.tap.pattern";
    project.clips.push_back(std::move(clip));
    return project;
}

[[nodiscard]] bool processSessionTapBlock(divisi::LiveRuntime& live) {
    std::array<float, kSessionTapBlock> left{};
    std::array<float, kSessionTapBlock> right{};
    return live.process(left.data(), right.data(), kSessionTapBlock, 48'000);
}

[[nodiscard]] bool waitForSessionTapGraph(divisi::LiveRuntime& live, std::uint64_t request,
                                         std::string_view revision) {
    std::array<float, kSessionTapBlock> left{};
    std::array<float, kSessionTapBlock> right{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        if (!live.process(left.data(), right.data(), kSessionTapBlock, 48'000)) return false;
        const auto graph = live.graph_status();
        if (graph.request != request || graph.requestedRevision != revision) return false;
        if (!graph.compiling && graph.activeRequest == request && graph.activeRevision == revision)
            return true;
        if (!graph.compiling && graph.activeRequest != request && !graph.error.empty()) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(2'667));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

} // namespace

TEST_CASE("A02 shared Pattern edits and instance-only edits undo back to shared references") {
    ScratchRepository scratch("a02-pattern");
    auto project = divisi::make_demo_project(divisi::DemoVariant::dry);
    const std::string trackId{divisi::kDemoMidSawTrackId};
    const auto sourceClip = clipOnTrack(project, trackId);
    const std::string patternId = sourceClip.patternId;
    const auto& sourcePattern = *std::find_if(project.patterns.begin(), project.patterns.end(), [&](const auto& p) {
        return p.id == patternId;
    });
    REQUIRE(!sourcePattern.notes.empty());
    const std::string noteId = sourcePattern.notes.front().id;
    const int pitch = sourcePattern.notes.front().pitch;
    REQUIRE(pitch < 127);
    for (int i = 1; i < 4; ++i) {
        auto copy = sourceClip;
        copy.id = "demo.mid_saw.shared_copy_" + std::to_string(i);
        copy.start = divisi::MusicalTime{128 * i, 1};
        project.clips.push_back(std::move(copy));
    }

    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    const Json editParams = {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a02-shared-edit"},
        {"label", "Edit shared source"},
        {"ops", Json::array({{{"op", "note.update"}, {"pattern_id", patternId}, {"note_id", noteId},
            {"scope", "shared"}, {"fields", {{"pitch", pitch + 1}}}}})},
    };
    const auto staged1 = rpc(*session, "edit", editParams, user, "a02-edit-1");
    const auto staged2 = rpc(*session, "edit", editParams, user, "a02-edit-2");
    REQUIRE(staged1.contains("result"));
    REQUIRE(staged2.contains("result"));
    CHECK(staged1.at("result").at("transaction_id") == staged2.at("result").at("transaction_id"));
    CHECK_FALSE(staged1.at("result").contains("transaction_consumed"));
    CHECK_FALSE(staged2.at("result").contains("transaction_consumed"));
    const auto tx = staged1.at("result").at("transaction_id").get<std::string>();
    const Json commitParams = {{"branch", "main"}, {"transaction_id", tx}, {"expected_head", base},
                              {"idempotency_key", "a02-shared-commit"}};
    const auto commit1 = rpc(*session, "commit", commitParams, user, "a02-commit-1");
    const auto commit2 = rpc(*session, "commit", commitParams, user, "a02-commit-2");
    REQUIRE(commit1.contains("result"));
    REQUIRE(commit2.contains("result"));
    CHECK(commit1.at("result").at("revision") == commit2.at("result").at("revision"));
    const auto committedEditReplay = rpc(*session, "edit", editParams, user, "a02-edit-after-commit");
    REQUIRE(committedEditReplay.contains("result"));
    CHECK(committedEditReplay.at("result").at("transaction_id") == tx);
    CHECK(committedEditReplay.at("result").at("transaction_consumed") == true);

    auto otherUser = divisi::ClientContext::trustedStudio();
    otherUser.clientId = "a02-other-user";
    const auto foreignEditReplay = rpc(*session, "edit", editParams, otherUser,
                                       "a02-edit-foreign-identity");
    CHECK(errorCode(foreignEditReplay) == "STALE_REVISION");
    CHECK_FALSE(foreignEditReplay.contains("result"));

    const auto shared = session->snapshot(user);
    CHECK(std::count_if(shared.clips.begin(), shared.clips.end(), [&](const auto& clip) {
        return clip.patternId == patternId;
    }) == 4);
    CHECK(noteById(shared, patternId, noteId).pitch == pitch + 1);
    const auto instanceBase = session->state(user).headRevision;
    const auto onlyClip = clipOnTrack(shared, trackId).id;
    const auto instanceRevision = commitEdit(*session, user, "main", instanceBase,
        Json::array({{{"op", "note.update"}, {"pattern_id", patternId}, {"note_id", noteId},
            {"scope", "clip"}, {"clip_id", onlyClip}, {"new_pattern_id", "demo.mid_saw.one_instance"},
            {"fields", {{"pitch", pitch + 2}}}}}), "a02-instance");
    REQUIRE(!instanceRevision.empty());
    const auto instance = session->snapshot(user);
    CHECK(std::count_if(instance.clips.begin(), instance.clips.end(), [&](const auto& clip) {
        return clip.patternId == patternId;
    }) == 3);
    CHECK(std::count_if(instance.clips.begin(), instance.clips.end(), [](const auto& clip) {
        return clip.patternId == "demo.mid_saw.one_instance";
    }) == 1);
    REQUIRE(session->undo(user, "main").ok);
    const auto restored = session->snapshot(user);
    CHECK(std::count_if(restored.clips.begin(), restored.clips.end(), [&](const auto& clip) {
        return clip.patternId == patternId;
    }) == 4);
    CHECK(std::none_of(restored.patterns.begin(), restored.patterns.end(), [](const auto& value) {
        return value.id == "demo.mid_saw.one_instance";
    }));
    CHECK(noteById(restored, patternId, noteId).pitch == pitch + 1);
}

TEST_CASE("A08 gestures rebase over unrelated edits; generations block same-target writes and selective merge preserves manual value") {
    ScratchRepository scratch("a08-override");
    auto project = divisi::make_demo_project();
    device(project, "demo.chord_bus.filter").parameters["cutoff"] = 8'000.0;
    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    auto agent = candidateClient();
    const auto base = session->state(user).headRevision;
    const auto branch = rpc(*session, "branch", {
        {"name", "take-b"}, {"from_revision", base}, {"private", true}, {"idempotency_key", "a08-branch"},
    }, agent, "a08-branch");
    REQUIRE(branch.contains("result"));
    const std::string candidateBranch = branch.at("result").at("branch").get<std::string>();
    const auto candidateRevision = commitEdit(*session, agent, candidateBranch, base,
        Json::array({
            {{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"}, {"value", 12'000.0}, {"unit", "Hz"}},
            {{"op", "modulation.connect"}, {"id", "agent.mod.to_upper_filter"}, {"source", "demo.chord_bus.envelope"},
             {"target", "demo.upper_saw.high_pass/cutoff"}, {"depth", -3.0}, {"unit", "octave"}},
        }), "a08-candidate");
    agent.permissions.insert(divisi::Permission::merge);
    agent.mergeTargets = {"main"};

    const auto staged = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a08-staged-write"},
        {"ops", Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 12'000.0}, {"unit", "Hz"}}})},
    }, user, "a08-stage-write");
    REQUIRE(staged.contains("result"));
    auto [gesture, begun] = session->beginGesture(user, "main", {"demo.chord_bus.filter", "cutoff"}, 8'000.0);
    REQUIRE(begun.ok);
    const auto remoteMutation = rpc(*session, "merge", {
        {"source_branch", candidateBranch}, {"source_revision", candidateRevision},
        {"target_branch", "main"}, {"base_revision", base}, {"expected_head", base},
        {"idempotency_key", "a08-remote-mutation"},
    }, agent, "a08-remote-mutation");
    CHECK(errorCode(remoteMutation) == "HUMAN_OVERRIDE");
    CHECK(remoteMutation.at("error").at("data").at("targets").at(0).at("target") ==
          "demo.chord_bus.filter/cutoff");
    CHECK(session->state(user).headRevision == base);
    CHECK(session->state(user).dirty);
    REQUIRE(session->changeGesture(user, gesture.value, 9'200.0).ok);

    const auto deleteBranch = rpc(*session, "branch", {
        {"name", "take-delete"}, {"from_revision", base}, {"idempotency_key", "a08-delete-branch"},
    }, agent, "a08-delete-branch");
    REQUIRE(deleteBranch.contains("result"));
    const auto deleteBranchName = deleteBranch.at("result").at("branch").get<std::string>();
    const auto deleteRevision = commitEdit(*session, agent, deleteBranchName, base,
        Json::array({{{"op", "device.remove"}, {"device_id", "demo.chord_bus.filter"}}}),
        "a08-delete-target");
    const auto remoteDelete = rpc(*session, "merge", {
        {"source_branch", deleteBranchName}, {"source_revision", deleteRevision},
        {"target_branch", "main"}, {"base_revision", base}, {"expected_head", base},
        {"idempotency_key", "a08-remote-delete"},
    }, agent, "a08-remote-delete");
    CHECK(errorCode(remoteDelete) == "HUMAN_OVERRIDE");
    CHECK(session->state(user).headRevision == base);
    CHECK(session->state(user).dirty);
    REQUIRE(session->changeGesture(user, gesture.value, 9'300.0).ok);
    const auto superseded = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", staged.at("result").at("transaction_id")},
        {"expected_head", base}, {"idempotency_key", "a08-superseded-commit"},
    }, user, "a08-superseded-commit");
    CHECK(errorCode(superseded) == "HUMAN_OVERRIDE");
    CHECK(superseded.at("error").at("data").at("targets").at(0).at("target") ==
          "demo.chord_bus.filter/cutoff");
    const auto historyBefore = rpc(*session, "history", {{"branch", "main"}}, user);
    const auto revisionCount = historyBefore.at("result").at("revisions").size();
    REQUIRE(session->changeGesture(user, gesture.value, 9'300.0).ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'400.0).ok);
    CHECK(session->state(user).headRevision == base);
    const auto historyAfter = rpc(*session, "history", {{"branch", "main"}}, user);
    CHECK(historyAfter.at("result").at("revisions").size() == revisionCount);

    const auto projectDuringDrag = session->snapshot(user);
    const auto& midClip = clipOnTrack(projectDuringDrag, divisi::kDemoMidSawTrackId);
    const auto& midPattern = *std::find_if(projectDuringDrag.patterns.begin(), projectDuringDrag.patterns.end(), [&](const auto& p) {
        return p.id == midClip.patternId;
    });
    const std::string patternId = midPattern.id;
    const std::string noteId = midPattern.notes.front().id;
    const int oldPitch = midPattern.notes.front().pitch;
    const auto noteHead = session->state(user).headRevision;
    const auto noteCommit = commitEdit(*session, user, "main", noteHead,
        Json::array({{{"op", "note.update"}, {"pattern_id", patternId}, {"note_id", noteId},
            {"scope", "shared"}, {"fields", {{"pitch", oldPitch + 1}}}}}), "a08-unrelated-note");
    REQUIRE(!noteCommit.empty());
    REQUIRE(session->changeGesture(user, gesture.value, 9'600.0).ok);
    REQUIRE(session->endGesture(user, gesture.value, "Manual cutoff").ok);
    CHECK_FALSE(session->state(user).dirty);

    REQUIRE(session->undo(user, "main").ok);
    const auto undoGesture = session->snapshot(user);
    const auto undoFilter = std::find_if(undoGesture.devices.begin(), undoGesture.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(undoFilter != undoGesture.devices.end());
    CHECK(undoFilter->parameters.at("cutoff") == doctest::Approx(8'000.0));
    CHECK(noteById(undoGesture, patternId, noteId).pitch == oldPitch + 1);
    REQUIRE(session->redo(user, "main").ok);

    const auto beforeNoOp = session->state(user).headRevision;
    auto [noOpGesture, noOpBegin] = session->beginGesture(user, "main", {"demo.chord_bus.filter", "cutoff"}, 9'600.0);
    REQUIRE(noOpBegin.ok);
    const auto noOp = session->endGesture(user, noOpGesture.value);
    REQUIRE(noOp.ok);
    CHECK(noOp.transactionId.empty());
    CHECK(noOp.revisionId == beforeNoOp);
    CHECK_FALSE(session->state(user).dirty);
    const auto targetHead = session->state(user).headRevision;

    const auto candidateDiff = session->diff(agent, candidateBranch, base, candidateRevision, 0, 100);
    Json selector;
    for (const auto& change : candidateDiff.at("changes")) {
        const auto& item = change.at("selector");
        if (item.value("entity", std::string{}) == "modulation" &&
            item.value("id", std::string{}) == "agent.mod.to_upper_filter") selector = item;
    }
    REQUIRE(!selector.is_null());
    const auto merge = rpc(*session, "merge", {
        {"source_branch", candidateBranch}, {"source_revision", candidateRevision},
        {"target_branch", "main"}, {"base_revision", base}, {"expected_head", targetHead},
        {"idempotency_key", "a08-selective-merge"},
        {"selections", Json::array({{{"selector", selector}, {"decision", "takeCandidate"}}})},
    }, user, "a08-merge");
    REQUIRE(merge.contains("result"));
    divisi::ClientContext mainReader;
    mainReader.clientId = "main-reader";
    mainReader.permissions = {divisi::Permission::readProject};
    mainReader.readableBranches = {"main"};
    const auto hiddenSecondParent = rpc(*session, "inspect", {
        {"branch", "main"}, {"revision", candidateRevision}, {"object", "summary"},
    }, mainReader, "a08-hidden-second-parent");
    CHECK(errorCode(hiddenSecondParent) == "PERMISSION_DENIED");
    const auto visibleHistory = rpc(*session, "history", {{"branch", "main"}}, mainReader,
                                    "a08-visible-first-parent-history");
    REQUIRE(visibleHistory.contains("result"));
    CHECK(std::none_of(visibleHistory.at("result").at("revisions").begin(),
                       visibleHistory.at("result").at("revisions").end(), [&](const auto& revision) {
        return revision.at("revision") == candidateRevision;
    }));
    const auto merged = session->snapshot(user);
    const auto filter = std::find_if(merged.devices.begin(), merged.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(filter != merged.devices.end());
    CHECK(filter->parameters.at("cutoff") == doctest::Approx(9'600.0));
    CHECK(noteById(merged, patternId, noteId).pitch == oldPitch + 1);
    CHECK(std::any_of(merged.modulations.begin(), merged.modulations.end(), [](const auto& m) {
        return m.id == "agent.mod.to_upper_filter";
    }));
    REQUIRE(session->canUndo(user, "main"));
    REQUIRE(session->undo(user, "main").ok);
    const auto mergeUndo = session->snapshot(user);
    const auto undoMergedFilter = std::find_if(mergeUndo.devices.begin(), mergeUndo.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(undoMergedFilter != mergeUndo.devices.end());
    CHECK(undoMergedFilter->parameters.at("cutoff") == doctest::Approx(9'600.0));
    CHECK(noteById(mergeUndo, patternId, noteId).pitch == oldPitch + 1);
    CHECK(std::none_of(mergeUndo.modulations.begin(), mergeUndo.modulations.end(), [](const auto& m) {
        return m.id == "agent.mod.to_upper_filter";
    }));
    CHECK(session->canRedo(user, "main"));
    CHECK(session->redo(user, "main").ok);
}

TEST_CASE("A08 deleting a gesture target during drag releases the lease") {
    ScratchRepository scratch("a08-target-delete");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    auto [gesture, begun] = session->beginGesture(user, "main", {"demo.chord_bus.filter", "cutoff"}, 12'000.0);
    REQUIRE(begun.ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'600.0).ok);
    REQUIRE(!commitEdit(*session, user, "main", base,
        Json::array({{{"op", "device.remove"}, {"device_id", "demo.chord_bus.filter"}}}), "a08-remove-target").empty());
    CHECK(session->changeGesture(user, gesture.value, 9'000.0).code == "NOT_FOUND");
    CHECK_FALSE(session->state(user).dirty);
    CHECK(session->cancelGesture(user, gesture.value).code == "NOT_FOUND");
}

TEST_CASE("A09 invalid batches are atomic and request retries are idempotent") {
    ScratchRepository scratch("a09-transaction");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    const auto before = rpc(*session, "history", {{"branch", "main"}}, user);
    REQUIRE(before.contains("result"));
    const auto initialCount = before.at("result").at("revisions").size();

    const auto badRange = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a09-bad-range"},
        {"ops", Json::array({
            {{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'000.0}, {"unit", "Hz"}},
            {{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"}, {"value", 99'000.0}, {"unit", "Hz"}},
        })},
    }, user, "a09-bad-range");
    CHECK(errorCode(badRange) == "INVALID_EDIT");
    CHECK(session->state(user).headRevision == base);
    const auto badCycle = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a09-bad-cycle"},
        {"ops", Json::array({
            {{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'100.0}, {"unit", "Hz"}},
            {{"op", "routing.output.set"}, {"track_id", "demo.chord_bus"}, {"output_id", "demo.reverb_return"}},
            {{"op", "routing.output.set"}, {"track_id", "demo.reverb_return"}, {"output_id", "demo.chord_bus"}},
        })},
    }, user, "a09-bad-cycle");
    CHECK(errorCode(badCycle) == "INVALID_EDIT");
    CHECK(session->state(user).headRevision == base);

    const Json editParams = {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a09-valid-edit"},
        {"label", "One idempotent edit"},
        {"ops", Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'200.0}, {"unit", "Hz"}}})},
    };
    const auto edit1 = rpc(*session, "edit", editParams, user, "a09-edit-1");
    const auto edit2 = rpc(*session, "edit", editParams, user, "a09-edit-2");
    REQUIRE(edit1.contains("result"));
    REQUIRE(edit2.contains("result"));
    CHECK(edit1.at("result").at("transaction_id") == edit2.at("result").at("transaction_id"));
    const auto tx = edit1.at("result").at("transaction_id").get<std::string>();
    const Json commitParams = {{"branch", "main"}, {"transaction_id", tx}, {"expected_head", base},
                              {"idempotency_key", "a09-valid-commit"}};
    const auto commit1 = rpc(*session, "commit", commitParams, user, "a09-commit-1");
    const auto commit2 = rpc(*session, "commit", commitParams, user, "a09-commit-2");
    REQUIRE(commit1.contains("result"));
    REQUIRE(commit2.contains("result"));
    CHECK(commit1.at("result").at("revision") == commit2.at("result").at("revision"));
    const auto after = rpc(*session, "history", {{"branch", "main"}}, user);
    CHECK(after.at("result").at("revisions").size() == initialCount + 1);
}

TEST_CASE("Session reopens unsupported positive algorithm versions for inspection without legacy DSP fallback") {
    ScratchRepository scratch("session-unsupported-algorithm-version");
    auto project = divisi::make_demo_project();
    const auto device = std::find_if(project.devices.begin(), project.devices.end(),
        [](const auto& item) { return item.id == "demo.chord_bus.filter"; });
    REQUIRE(device != project.devices.end());
    const auto deviceId = device->id;
    device->algorithmVersion = 2;
    auto created = divisi::Session::createNew(scratch.root, std::move(project));
    created.reset();

    RecordingLiveSink live;
    live.acceptPublications = false;
    divisi::SessionOptions options;
    options.live = &live;
    auto session = divisi::Session::open(scratch.root, options);
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto base = session->state(trusted).headRevision;
    REQUIRE(live.publications.size() == 1);
    REQUIRE(live.deviceAlgorithmVersions.size() == 1);
    const auto liveDevice = std::find_if(live.deviceAlgorithmVersions.front().begin(),
        live.deviceAlgorithmVersions.front().end(),
        [&](const auto& item) { return item.first == deviceId; });
    REQUIRE(liveDevice != live.deviceAlgorithmVersions.front().end());
    CHECK(liveDevice->second == 2);

    const auto inspected = rpc(*session, "inspect", {
        {"branch", "main"}, {"revision", base}, {"object", "device"}, {"id", deviceId},
    }, trusted, "unsupported-algorithm-inspect");
    REQUIRE(inspected.contains("result"));
    CHECK(inspected.at("result").at("data").at("algorithm_version") == 2);

    const auto rejectedEdit = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "unsupported-algorithm-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 8'200.0}, {"unit", "Hz"}}})},
    }, trusted, "unsupported-algorithm-edit");
    REQUIRE(errorCode(rejectedEdit) == "UNRESOLVED_DEPENDENCY");
    const auto message = rejectedEdit.at("error").at("message").get<std::string>();
    CHECK(message.find("unsupported_device_algorithm_version:") != std::string::npos);
    CHECK(message.find(deviceId) != std::string::npos);
    CHECK(message.find("requested=2") != std::string::npos);
    CHECK(message.find("supported=1") != std::string::npos);
    CHECK(session->state(trusted).headRevision == base);
    const auto afterFailure = rpc(*session, "inspect", {
        {"branch", "main"}, {"revision", base}, {"object", "device"}, {"id", deviceId},
    }, trusted, "unsupported-algorithm-inspect-after-failure");
    REQUIRE(afterFailure.contains("result"));
    CHECK(afterFailure.at("result").at("data").at("algorithm_version") == 2);
    CHECK(live.publications.size() == 1);
}

TEST_CASE("Session commit rejects unsupported algorithm diagnostic without moving the branch head") {
    ScratchRepository scratch("session-unsupported-algorithm-commit");
    auto project = divisi::make_demo_project();
    const auto device = std::find_if(project.devices.begin(), project.devices.end(),
        [](const auto& item) { return item.id == "demo.chord_bus.filter"; });
    REQUIRE(device != project.devices.end());
    const auto deviceId = device->id;
    device->algorithmVersion = 2;
    std::size_t compileCalls = 0;
    divisi::SessionOptions options;
    options.compileCandidate = [&](const divisi::Project&) -> std::optional<std::string> {
        ++compileCalls;
        if (compileCalls == 1) return std::nullopt;
        return "unsupported_device_algorithm_version: device '" + deviceId +
               "' (kind 'filter') requested=2 supported=1; Built-in support is version 1 only";
    };
    auto session = divisi::Session::createNew(scratch.root, std::move(project), options);
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto base = session->state(trusted).headRevision;
    const auto staged = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "unsupported-commit-stage"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 8'200.0}, {"unit", "Hz"}}})},
    }, trusted, "unsupported-commit-stage");
    REQUIRE(staged.contains("result"));
    CHECK(compileCalls == 1);
    const auto transaction = staged.at("result").at("transaction_id").get<std::string>();
    const auto rejectedCommit = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", transaction}, {"expected_head", base},
        {"idempotency_key", "unsupported-commit-reject"},
    }, trusted, "unsupported-commit-reject");
    REQUIRE(errorCode(rejectedCommit) == "UNRESOLVED_DEPENDENCY");
    const auto message = rejectedCommit.at("error").at("message").get<std::string>();
    CHECK(message.find("unsupported_device_algorithm_version:") != std::string::npos);
    CHECK(message.find(deviceId) != std::string::npos);
    CHECK(message.find("requested=2") != std::string::npos);
    CHECK(message.find("supported=1") != std::string::npos);
    CHECK(compileCalls == 2);
    CHECK(session->state(trusted).headRevision == base);
}

TEST_CASE("Session permissions scope branches and explicit revision reads") {
    ScratchRepository scratch("permission-scope");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto trusted = divisi::ClientContext::trustedStudio();
    auto agent = candidateClient("agent-scope");
    const auto base = session->state(trusted).headRevision;
    const auto deniedMain = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "scope-main-edit"},
        {"ops", Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 8'000.0}, {"unit", "Hz"}}})},
    }, agent, "scope-main-write");
    CHECK(errorCode(deniedMain) == "PERMISSION_DENIED");

    divisi::ClientContext reader;

    reader.clientId = "reader";
    reader.permissions = {divisi::Permission::readProject};
    reader.readableBranches = {"main"};
    const auto humanBranchResult = rpc(*session, "branch", {
        {"name", "human-unlisted"}, {"from_revision", base}, {"private", false},
        {"idempotency_key", "scope-human-branch"},
    }, trusted, "scope-human-branch-request");
    REQUIRE(humanBranchResult.contains("result"));
    const auto humanBranch = humanBranchResult.at("result").at("branch").get<std::string>();
    const auto hiddenHumanBranch = rpc(*session, "inspect", {
        {"branch", humanBranch}, {"object", "summary"},
    }, reader, "scope-hidden-human-branch");
    CHECK(errorCode(hiddenHumanBranch) == "PERMISSION_DENIED");
    reader.readableBranches.insert(humanBranch);
    CHECK(rpc(*session, "inspect", {{"branch", humanBranch}, {"object", "summary"}},
              reader, "scope-explicit-human-branch").contains("result"));
    reader.readableBranches.erase(humanBranch);
    const auto deniedBranch = rpc(*session, "branch", {
        {"name", "readonly-branch"}, {"from_revision", base}, {"idempotency_key", "scope-deny-create"},
    }, reader, "scope-denied-create");
    CHECK(errorCode(deniedBranch) == "PERMISSION_DENIED");

    const auto created = rpc(*session, "branch", {
        {"name", "private-agent"}, {"from_revision", base}, {"idempotency_key", "scope-private"},
    }, agent, "scope-create");
    REQUIRE(created.contains("result"));
    const std::string privateBranch = created.at("result").at("branch").get<std::string>();
    const auto privateRevision = commitEdit(*session, agent, privateBranch, base,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 7'500.0}, {"unit", "Hz"}}}), "scope-private-edit");
    REQUIRE(!privateRevision.empty());
    const auto hiddenBranch = rpc(*session, "inspect", {
        {"branch", privateBranch}, {"revision", privateRevision}, {"object", "summary"},
    }, reader, "scope-hidden-branch");
    CHECK(errorCode(hiddenBranch) == "PERMISSION_DENIED");
    const auto hiddenRevision = rpc(*session, "inspect", {
        {"branch", "main"}, {"revision", privateRevision}, {"object", "summary"},
    }, reader, "scope-hidden-revision");
    CHECK(errorCode(hiddenRevision) == "PERMISSION_DENIED");
    CHECK(rpc(*session, "inspect", {{"object", "summary"}}, reader, "scope-no-implicit-branch").contains("error"));
    const auto branches = rpc(*session, "branches", Json::object(), reader, "scope-branches");
    REQUIRE(branches.contains("result"));
    CHECK(std::none_of(branches.at("result").at("branches").begin(), branches.at("result").at("branches").end(),
        [&](const auto& branch) { return branch.at("name") == privateBranch; }));
    CHECK_FALSE(session->canUndo(reader, privateBranch));
    CHECK(std::none_of(branches.at("result").at("branches").begin(), branches.at("result").at("branches").end(),
        [&](const auto& branch) { return branch.at("name") == humanBranch; }));
    session.reset();
    auto reopened = divisi::Session::open(scratch.root, testOptions());
    const auto hiddenAfterReopen = rpc(*reopened, "inspect", {
        {"branch", humanBranch}, {"object", "summary"},
    }, reader, "scope-hidden-after-reopen");
    CHECK(errorCode(hiddenAfterReopen) == "PERMISSION_DENIED");
}

TEST_CASE("createBranch and rewind are separate permissions for historical bases") {
    ScratchRepository scratch("branch-rewind-scope");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto originalHead = session->state(trusted).headRevision;
    divisi::ClientContext brancher;
    brancher.clientId = "branch-only-client";
    brancher.permissions = {divisi::Permission::readProject, divisi::Permission::createBranch};
    brancher.readableBranches = {"main"};

    const auto fromCurrent = rpc(*session, "branch", {
        {"name", "branch-from-main-head"}, {"from_revision", originalHead},
        {"idempotency_key", "branch-from-main-head"},
    }, brancher, "branch-from-main-head");
    REQUIRE(fromCurrent.contains("result"));
    const auto privateCandidate = fromCurrent.at("result").at("branch").get<std::string>();
    const auto fromPrivateCurrent = rpc(*session, "branch", {
        {"name", "branch-from-private-head"}, {"source_branch", privateCandidate},
        {"idempotency_key", "branch-from-private-head"},
    }, brancher, "branch-from-private-head");
    REQUIRE(fromPrivateCurrent.contains("result"));
    const auto privateChild = fromPrivateCurrent.at("result").at("branch").get<std::string>();

    const auto mainHead = commitEdit(*session, trusted, "main", originalHead,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'100.0}, {"unit", "Hz"}}}), "branch-rewind-main-advance");
    const auto privateHead = commitEdit(*session, trusted, privateCandidate, originalHead,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/resonance"},
            {"value", 1.1}, {"unit", "Q"}}}), "branch-rewind-private-advance");
    REQUIRE(!mainHead.empty());
    REQUIRE(!privateHead.empty());
    const auto privateChildHead = commitEdit(*session, trusted, privateChild, originalHead,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 8'900.0}, {"unit", "Hz"}}}), "branch-rewind-private-child-advance");
    REQUIRE(!privateChildHead.empty());

    const auto currentFromMain = rpc(*session, "branch", {
        {"name", "branch-current-main-after-advance"}, {"source_branch", "main"},
        {"idempotency_key", "branch-current-main-after-advance"},
    }, brancher, "branch-current-main-after-advance");
    REQUIRE(currentFromMain.contains("result"));
    const auto deniedHistorical = rpc(*session, "branch", {
        {"name", "branch-historical-denied"}, {"source_branch", "main"},
        {"from_revision", originalHead}, {"idempotency_key", "branch-historical-denied"},
    }, brancher, "branch-historical-denied");
    CHECK(errorCode(deniedHistorical) == "PERMISSION_DENIED");
    const auto deniedWithoutSource = rpc(*session, "branch", {
        {"name", "branch-historical-no-source-denied"}, {"from_revision", originalHead},
        {"idempotency_key", "branch-historical-no-source-denied"},
    }, brancher, "branch-historical-no-source-denied");
    CHECK(errorCode(deniedWithoutSource) == "PERMISSION_DENIED");

    brancher.permissions.insert(divisi::Permission::rewind);
    const auto allowedNoSource = rpc(*session, "branch", {
        {"name", "branch-historical-no-source-allowed"}, {"from_revision", originalHead},
        {"idempotency_key", "branch-historical-no-source-allowed"},
    }, brancher, "branch-historical-no-source-allowed");
    REQUIRE(allowedNoSource.contains("result"));
    const auto allowedHistorical = rpc(*session, "branch", {
        {"name", "branch-historical-allowed"}, {"source_branch", "main"},
        {"from_revision", originalHead}, {"idempotency_key", "branch-historical-allowed"},
    }, brancher, "branch-historical-allowed");
    REQUIRE(allowedHistorical.contains("result"));

    const auto trustedHistorical = rpc(*session, "branch", {
        {"name", "branch-trusted-history"}, {"from_revision", originalHead},
        {"idempotency_key", "branch-trusted-history"},
    }, trusted, "branch-trusted-history");
    REQUIRE(trustedHistorical.contains("result"));
    divisi::ClientContext rewindOnly;
    rewindOnly.clientId = "rewind-only-client";
    rewindOnly.permissions = {divisi::Permission::readProject, divisi::Permission::rewind};
    rewindOnly.readableBranches = {"main"};
    const auto missingCreate = rpc(*session, "branch", {
        {"name", "branch-rewind-only-denied"}, {"source_branch", "main"},
        {"from_revision", originalHead}, {"idempotency_key", "branch-rewind-only-denied"},
    }, rewindOnly, "branch-rewind-only-denied");
    CHECK(errorCode(missingCreate) == "PERMISSION_DENIED");
    rewindOnly.permissions.insert(divisi::Permission::createBranch);
    const auto bothPermissions = rpc(*session, "branch", {
        {"name", "branch-both-permissions"}, {"source_branch", "main"},
        {"from_revision", originalHead}, {"idempotency_key", "branch-both-permissions"},
    }, rewindOnly, "branch-both-permissions");
    REQUIRE(bothPermissions.contains("result"));
}

TEST_CASE("Session P2c compare scopes each member and sends exact staged preview snapshots") {
    ScratchRepository scratch("compare-scope");
    auto provider = std::make_shared<RecordingObservationProvider>();
    auto options = testOptions();
    options.observations = provider;
    auto session = divisi::Session::createDemo(scratch.root, options);
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto base = session->state(trusted).headRevision;

    const auto variantCreated = rpc(*session, "branch", {
        {"name", "compare-variant"}, {"from_revision", base}, {"private", false},
        {"idempotency_key", "compare-variant-create"},
    }, trusted, "compare-variant-create");
    REQUIRE(variantCreated.contains("result"));
    const auto variant = variantCreated.at("result").at("branch").get<std::string>();
    const auto variantRevision = commitEdit(*session, trusted, variant, base,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'200.0}, {"unit", "Hz"}}}), "compare-variant-edit");
    REQUIRE(!variantRevision.empty());

    divisi::ClientContext reader;
    reader.clientId = "compare-reader";
    reader.permissions = {divisi::Permission::readProject, divisi::Permission::observe};
    reader.readableBranches = {"main", variant};
    const auto committed = rpc(*session, "compare", {
        {"members", Json::array({
            {{"branch", "main"}, {"revision", base}},
            {{"branch", variant}, {"revision", variantRevision}},
        })},
        {"start_frame", 0}, {"end_frame", 4'800}, {"signal", {{"kind", "master"}}},
        {"idempotency_key", "compare-committed"},
    }, reader, "compare-committed");
    REQUIRE(committed.contains("result"));
    CHECK(committed.at("result").at("group_id") == "recorded-group");
    REQUIRE(provider->groupSubmitCount == 1);
    REQUIRE(provider->lastSnapshots.size() == 2);
    CHECK(provider->lastMethod == "compare");
    REQUIRE(provider->lastParams.at("members").size() == 2);
    CHECK(provider->lastParams.at("members")[0].at("preview") == false);
    CHECK(provider->lastParams.at("members")[0].at("committed") == true);
    CHECK(provider->lastParams.at("members")[0].at("member_id") !=
          provider->lastParams.at("members")[1].at("member_id"));
    const auto findDevice = rpc(*session, "find", {
        {"branch", "main"}, {"revision", base}, {"entity", "device"},
        {"query", "demo.chord_bus.filter"},
    }, reader, "compare-find-device");
    REQUIRE(findDevice.contains("result"));
    REQUIRE(findDevice.at("result").at("matches").size() == 1);
    const auto selected = findDevice.at("result").at("matches")[0].at("selector");
    const auto inspectedSelection = rpc(*session, "inspect", {
        {"branch", "main"}, {"revision", base}, {"object", "selection"},
        {"selectors", Json::array({selected})},
    }, reader, "compare-inspect-selection");
    REQUIRE(inspectedSelection.contains("result"));
    CHECK(inspectedSelection.at("result").at("data")[0].at("object").at("id") ==
          "demo.chord_bus.filter");

    const Json taps = Json::array({"synth/voice/0/osc1"});
    const auto analysis = rpc(*session, "analyze", {
        {"branch", "main"}, {"revision", base}, {"start_frame", 0}, {"end_frame", 4'800},
        {"signal", {{"kind", "probe"}, {"probe_id", "synth/voice/0/out"}}},
        {"taps", taps}, {"idempotency_key", "analyze-taps"},
    }, reader, "analyze-taps");
    REQUIRE(analysis.contains("result"));
    CHECK(provider->lastMethod == "analyze");
    CHECK(provider->lastParams.at("taps") == taps);
    CHECK(provider->lastParams.at("signal").at("probe_id") == "synth/voice/0/out");

    const auto hiddenCreated = rpc(*session, "branch", {
        {"name", "compare-hidden"}, {"from_revision", base}, {"private", false},
        {"idempotency_key", "compare-hidden-create"},
    }, trusted, "compare-hidden-create");
    REQUIRE(hiddenCreated.contains("result"));
    const auto hiddenBranch = hiddenCreated.at("result").at("branch").get<std::string>();
    const auto denied = rpc(*session, "compare", {
        {"members", Json::array({
            {{"branch", "main"}, {"revision", base}},
            {{"branch", hiddenBranch}, {"revision", base}},
        })},
        {"start_frame", 0}, {"end_frame", 4'800},
        {"idempotency_key", "compare-hidden-member"},
    }, reader, "compare-hidden-member");
    CHECK(errorCode(denied) == "PERMISSION_DENIED");
    CHECK(provider->groupSubmitCount == 1);

    const auto staged = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "compare-stage-edit"},
        {"ops", Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'400.0}, {"unit", "Hz"}}})},
    }, trusted, "compare-stage-edit");
    REQUIRE(staged.contains("result"));
    const auto transaction = staged.at("result").at("transaction_id").get<std::string>();
    const auto preview = rpc(*session, "compare", {
        {"members", Json::array({
            {{"branch", "main"}, {"revision", base}},
            {{"branch", "main"}, {"base_revision", base}, {"transaction_id", transaction}},
        })},
        {"start_frame", 0}, {"end_frame", 4'800}, {"signal", {{"kind", "master"}}},
        {"idempotency_key", "compare-staged-preview"},
    }, trusted, "compare-staged-preview");
    REQUIRE(preview.contains("result"));
    REQUIRE(provider->lastSnapshots.size() == 2);
    CHECK(provider->lastParams.at("members")[1].at("preview") == true);
    CHECK(provider->lastParams.at("members")[1].at("base_revision") == base);
    CHECK(provider->lastParams.at("members")[1].at("transaction_id") == transaction);
    const auto* previewCutoff = divisi::findParameter(
        provider->lastSnapshots[1], {"demo.chord_bus.filter", "cutoff"});
    REQUIRE(previewCutoff != nullptr);
    CHECK(*previewCutoff == doctest::Approx(9'400.0));
    CHECK(session->state(trusted).headRevision == base);
    std::vector<divisi::AuditionMember> members;
    members.push_back({{{0.1F, 0.1F}}, 1.0F});
    members.push_back({{{0.2F, 0.2F}}, 1.0F});
    const auto group = divisi::make_audition_group(48'000, std::move(members));
    REQUIRE(group.has_value());
    provider->audition = group.value();
    const auto auditionCompare = rpc(*session, "compare", {
        {"members", Json::array({
            {{"branch", "main"}, {"revision", base}},
            {{"branch", variant}, {"revision", variantRevision}},
        })},
        {"start_frame", 0}, {"end_frame", 4'800}, {"signal", {{"kind", "master"}}},
        {"audition_group", true}, {"idempotency_key", "compare-audition-group"},
    }, trusted, "compare-audition-group");
    REQUIRE(auditionCompare.contains("result"));
    const auto audition = session->auditionGroup("recorded-group-job", trusted);
    REQUIRE(audition.has_value());
    REQUIRE(audition.value());
    CHECK(audition.value()->member_count() == 2);
    const auto untrustedAudition = session->auditionGroup("recorded-group-job", reader);
    CHECK_FALSE(untrustedAudition.has_value());
    CHECK(untrustedAudition.error().code == "FORBIDDEN");
}

TEST_CASE("Session trusted multi-source merge previews, commits once, and undoes together") {
    ScratchRepository scratch("session-multi-merge");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto base = session->state(trusted).headRevision;
    const auto baseProject = session->snapshot(trusted, "main", base);

    const auto branchAResult = rpc(*session, "branch", {
        {"name", "merge-a"}, {"from_revision", base}, {"private", false},
        {"idempotency_key", "merge-a-create"},
    }, trusted, "merge-a-create");
    REQUIRE(branchAResult.contains("result"));
    const auto branchA = branchAResult.at("result").at("branch").get<std::string>();
    const auto revisionA = commitEdit(*session, trusted, branchA, base,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'600.0}, {"unit", "Hz"}}}), "merge-a-edit");
    REQUIRE(!revisionA.empty());

    const auto branchBResult = rpc(*session, "branch", {
        {"name", "merge-b"}, {"from_revision", base}, {"private", false},
        {"idempotency_key", "merge-b-create"},
    }, trusted, "merge-b-create");
    REQUIRE(branchBResult.contains("result"));
    const auto branchB = branchBResult.at("result").at("branch").get<std::string>();
    const auto revisionB = commitEdit(*session, trusted, branchB, base,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/resonance"},
            {"value", 1.2}, {"unit", "Q"}}}), "merge-b-edit");
    REQUIRE(!revisionB.empty());

    const auto projectA = session->snapshot(trusted, branchA, revisionA);
    const auto projectB = session->snapshot(trusted, branchB, revisionB);
    const auto changesA = divisi::history::diff(baseProject, projectA);
    const auto changesB = divisi::history::diff(baseProject, projectB);
    const auto selectorFor = [](const auto& changes, std::string_view key) {
        const auto found = std::find_if(changes.begin(), changes.end(), [&](const auto& change) {
            return change.selector.entity == divisi::history::ChangeEntity::device &&
                   change.selector.field == "parameters" && change.selector.key == key;
        });
        if (found == changes.end()) throw std::runtime_error("parameter selector is missing");
        return divisi::history::selectorToJson(found->selector);
    };
    const auto cutoffSelector = selectorFor(changesA, "cutoff");
    const auto resonanceSelector = selectorFor(changesB, "resonance");

    const Json stagedParams = {
        {"target_branch", "main"}, {"expected_head", base}, {"preview", true},
        {"idempotency_key", "multi-merge-preview"},
        {"sources", Json::array({
            {{"source_branch", branchA}, {"source_revision", revisionA}, {"base_revision", base},
             {"selections", Json::array({{{"selector", cutoffSelector},
                                            {"decision", "takeCandidate"}}})}},
            {{"source_branch", branchB}, {"source_revision", revisionB}, {"base_revision", base},
             {"selections", Json::array({{{"selector", resonanceSelector},
                                            {"decision", "takeCandidate"}}})}},
        })},
    };
    const auto staged = rpc(*session, "merge", stagedParams, trusted, "multi-merge-preview");
    REQUIRE(staged.contains("result"));
    const auto transaction = staged.at("result").at("transaction_id").get<std::string>();
    CHECK(staged.at("result").at("preview") == true);
    CHECK(staged.at("result").at("merge") == true);
    const auto stagedReplay = rpc(*session, "merge", stagedParams, trusted,
                                  "multi-merge-preview-before-commit");
    REQUIRE(stagedReplay.contains("result"));
    CHECK(stagedReplay.at("result").at("transaction_id") == transaction);
    CHECK_FALSE(stagedReplay.at("result").contains("transaction_consumed"));
    CHECK(session->state(trusted).headRevision == base);

    const auto committed = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", transaction}, {"expected_head", base},
        {"idempotency_key", "multi-merge-commit"},
    }, trusted, "multi-merge-commit");
    REQUIRE(committed.contains("result"));
    const auto mergeRevision = committed.at("result").at("revision").get<std::string>();
    const auto committedPreviewReplay = rpc(*session, "merge", stagedParams, trusted,
                                             "multi-merge-preview-after-commit");
    REQUIRE(committedPreviewReplay.contains("result"));
    CHECK(committedPreviewReplay.at("result").at("transaction_id") == transaction);
    CHECK(committedPreviewReplay.at("result").at("transaction_consumed") == true);
    const auto history = rpc(*session, "history", {{"branch", "main"}, {"limit", 1}},
                             trusted, "multi-merge-history");
    REQUIRE(history.contains("result"));
    REQUIRE(history.at("result").at("revisions").size() == 1);
    const auto parents = history.at("result").at("revisions")[0].at("parents");
    REQUIRE(parents.size() == 3);
    CHECK(std::find(parents.begin(), parents.end(), base) != parents.end());
    CHECK(std::find(parents.begin(), parents.end(), revisionA) != parents.end());
    CHECK(std::find(parents.begin(), parents.end(), revisionB) != parents.end());
    const auto mergedProject = session->snapshot(trusted, "main", mergeRevision);
    const auto* mergedCutoff = divisi::findParameter(
        mergedProject, {"demo.chord_bus.filter", "cutoff"});
    const auto* mergedResonance = divisi::findParameter(
        mergedProject, {"demo.chord_bus.filter", "resonance"});
    REQUIRE(mergedCutoff != nullptr);
    REQUIRE(mergedResonance != nullptr);
    CHECK(*mergedCutoff == doctest::Approx(9'600.0));
    CHECK(*mergedResonance == doctest::Approx(1.2));

    CHECK(session->undo(trusted, "main").ok);
    const auto undone = session->snapshot(trusted, "main");
    const auto* undoneCutoff = divisi::findParameter(
        undone, {"demo.chord_bus.filter", "cutoff"});
    const auto* undoneResonance = divisi::findParameter(
        undone, {"demo.chord_bus.filter", "resonance"});
    REQUIRE(undoneCutoff != nullptr);
    REQUIRE(undoneResonance != nullptr);
    const auto* baseCutoff = divisi::findParameter(baseProject, {"demo.chord_bus.filter", "cutoff"});
    const auto* baseResonance = divisi::findParameter(baseProject, {"demo.chord_bus.filter", "resonance"});
    REQUIRE(baseCutoff != nullptr);
    REQUIRE(baseResonance != nullptr);
    CHECK(*undoneCutoff == doctest::Approx(*baseCutoff));
    CHECK(*undoneResonance == doctest::Approx(*baseResonance));
    const auto undoHead = session->state(trusted).headRevision;
    const auto stagedWithGesture = rpc(*session, "merge", {
        {"target_branch", "main"}, {"expected_head", undoHead}, {"preview", true},
        {"idempotency_key", "multi-merge-gesture-preview"},
        {"sources", Json::array({
            {{"source_branch", branchA}, {"source_revision", revisionA}, {"base_revision", base},
             {"selections", Json::array({{{"selector", cutoffSelector},
                                            {"decision", "takeCandidate"}}})}},
            {{"source_branch", branchB}, {"source_revision", revisionB}, {"base_revision", base},
             {"selections", Json::array({{{"selector", resonanceSelector},
                                            {"decision", "takeCandidate"}}})}},
        })},
    }, trusted, "multi-merge-gesture-preview");
    REQUIRE(stagedWithGesture.contains("result"));
    const auto gestureTransaction =
        stagedWithGesture.at("result").at("transaction_id").get<std::string>();
    auto [gestureToken, gestureBegin] = session->beginGesture(
        trusted, "main", {"demo.chord_bus.filter", "cutoff"}, *baseCutoff);
    REQUIRE(gestureBegin.ok);
    const auto blockedByGesture = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", gestureTransaction}, {"expected_head", undoHead},
        {"idempotency_key", "multi-merge-gesture-commit"},
    }, trusted, "multi-merge-gesture-commit");
    CHECK(errorCode(blockedByGesture) == "HUMAN_OVERRIDE");
    CHECK(session->state(trusted).headRevision == undoHead);
    CHECK(session->cancelGesture(trusted, gestureToken.value).ok);
}

TEST_CASE("Session multi-source merge rejects cross-source conflicts and clears stale source proposals") {
    ScratchRepository scratch("session-multi-merge-stale");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto base = session->state(trusted).headRevision;
    const auto baseProject = session->snapshot(trusted, "main", base);
    const auto makeSourceBranch = [&](std::string_view name) {
        const auto created = rpc(*session, "branch", {
            {"name", name}, {"from_revision", base}, {"private", false},
            {"idempotency_key", std::string(name) + "-create"},
        }, trusted, std::string(name) + "-create");
        if (!created.contains("result")) throw std::runtime_error("source branch creation failed");
        return created.at("result").at("branch").get<std::string>();
    };
    const auto selectorFor = [&](const std::string& branch, const std::string& revision,
                                 std::string_view parameter) {
        const auto candidate = session->snapshot(trusted, branch, revision);
        const auto changes = divisi::history::diff(baseProject, candidate);
        const auto found = std::find_if(changes.begin(), changes.end(), [&](const auto& change) {
            return change.selector.entity == divisi::history::ChangeEntity::device &&
                   change.selector.field == "parameters" && change.selector.key == parameter;
        });
        if (found == changes.end()) throw std::runtime_error("parameter selector is missing");
        return divisi::history::selectorToJson(found->selector);
    };

    const auto conflictA = makeSourceBranch("conflict-a");
    const auto conflictB = makeSourceBranch("conflict-b");
    const auto conflictRevisionA = commitEdit(*session, trusted, conflictA, base,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'000.0}, {"unit", "Hz"}}}), "conflict-a-edit");
    const auto conflictRevisionB = commitEdit(*session, trusted, conflictB, base,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 10'000.0}, {"unit", "Hz"}}}), "conflict-b-edit");
    REQUIRE(!conflictRevisionA.empty());
    REQUIRE(!conflictRevisionB.empty());
    const auto cutoffA = selectorFor(conflictA, conflictRevisionA, "cutoff");
    const auto cutoffB = selectorFor(conflictB, conflictRevisionB, "cutoff");
    const auto conflict = rpc(*session, "merge", {
        {"target_branch", "main"}, {"expected_head", base}, {"preview", true},
        {"idempotency_key", "multi-merge-conflict"},
        {"sources", Json::array({
            {{"source_branch", conflictA}, {"source_revision", conflictRevisionA},
             {"base_revision", base}, {"selections", Json::array({
                 {{"selector", cutoffA}, {"decision", "takeCandidate"}},
             })}},
            {{"source_branch", conflictB}, {"source_revision", conflictRevisionB},
             {"base_revision", base}, {"selections", Json::array({
                 {{"selector", cutoffB}, {"decision", "takeCandidate"}},
             })}},
        })},
    }, trusted, "multi-merge-conflict");
    CHECK(errorCode(conflict) == "CONFLICT");
    CHECK(session->state(trusted).headRevision == base);

    const auto staleSource = makeSourceBranch("stale-source");
    const auto pinnedSourceRevision = commitEdit(*session, trusted, staleSource, base,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'300.0}, {"unit", "Hz"}}}), "stale-source-pinned-edit");
    REQUIRE(!pinnedSourceRevision.empty());
    const auto cutoff = selectorFor(staleSource, pinnedSourceRevision, "cutoff");
    const auto staged = rpc(*session, "merge", {
        {"target_branch", "main"}, {"expected_head", base}, {"preview", true},
        {"idempotency_key", "multi-merge-stale-preview"},
        {"sources", Json::array({{
            {"source_branch", staleSource}, {"source_revision", pinnedSourceRevision},
            {"base_revision", base}, {"selections", Json::array({
                {{"selector", cutoff}, {"decision", "takeCandidate"}},
            })},
        }})},
    }, trusted, "multi-merge-stale-preview");
    REQUIRE(staged.contains("result"));
    const auto transaction = staged.at("result").at("transaction_id").get<std::string>();
    const auto advancedSource = commitEdit(*session, trusted, staleSource, pinnedSourceRevision,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/resonance"},
            {"value", 1.5}, {"unit", "Q"}}}), "stale-source-advance");
    REQUIRE(!advancedSource.empty());
    const auto staleCommit = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", transaction}, {"expected_head", base},
        {"idempotency_key", "multi-merge-stale-commit"},
    }, trusted, "multi-merge-stale-commit");
    CHECK(errorCode(staleCommit) == "STALE_REVISION");
    CHECK(session->state(trusted).headRevision == base);
    const auto expiredPreview = rpc(*session, "inspect", {
        {"branch", "main"}, {"base_revision", base}, {"transaction_id", transaction},
        {"object", "summary"},
    }, trusted, "multi-merge-expired-preview");
    CHECK(errorCode(expiredPreview) == "NOT_FOUND");
}

TEST_CASE("Session authorized render and execute require independent permission and JobAuthority") {
    ScratchRepository scratch("authorized-job-scope");
    auto provider = std::make_shared<RecordingObservationProvider>();
    auto options = testOptions();
    options.observations = provider;
    auto session = divisi::Session::createDemo(scratch.root, options);
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto base = session->state(trusted).headRevision;

    const auto exportDirectory = scratch.root / "exports";
    std::filesystem::create_directories(exportDirectory);
    auto renderRevocation = std::make_shared<divisi::JobRevocation>();
    auto renderAuthorityResult = divisi::JobAuthority::issueForTrustedGate(
        std::optional<std::filesystem::path>{exportDirectory}, false, renderRevocation);
    REQUIRE(renderAuthorityResult.has_value());
    divisi::ClientContext renderer;
    renderer.clientId = "scoped-renderer";
    renderer.permissions = {divisi::Permission::readProject, divisi::Permission::render};
    renderer.readableBranches = {"main"};
    renderer.jobAuthority = renderAuthorityResult.value();
    const auto render = rpc(*session, "render", {
        {"branch", "main"}, {"start_frame", 0}, {"end_frame", 4'800},
        {"name", "authorized.wav"}, {"idempotency_key", "render-authorized"},
    }, renderer, "render-authorized");
    REQUIRE(render.contains("result"));
    CHECK(provider->lastMethod == "render");
    CHECK(provider->lastSnapshot.revisionId == base);

    auto noGrant = renderer;
    noGrant.clientId = "renderer-without-job-grant";
    noGrant.jobAuthority.reset();
    const auto deniedRender = rpc(*session, "render", {
        {"branch", "main"}, {"start_frame", 0}, {"end_frame", 4'800},
        {"name", "denied.wav"}, {"idempotency_key", "render-no-grant"},
    }, noGrant, "render-no-grant");
    CHECK(errorCode(deniedRender) == "PERMISSION_DENIED");

    auto executeRevocation = std::make_shared<divisi::JobRevocation>();
    auto executeAuthorityResult = divisi::JobAuthority::issueForTrustedGate(
        std::nullopt, true, executeRevocation);
    REQUIRE(executeAuthorityResult.has_value());
    divisi::ClientContext executor;
    executor.clientId = "scoped-executor";
    executor.permissions = {divisi::Permission::execute, divisi::Permission::writeMain};
    executor.writableBranches = {"main"};
    executor.jobAuthority = executeAuthorityResult.value();
    const auto execute = rpc(*session, "execute", {
        {"branch", "main"}, {"base_revision", base}, {"source", "def generate(context): return []"},
        {"idempotency_key", "execute-authorized"},
    }, executor, "execute-authorized");
    REQUIRE(execute.contains("result"));
    CHECK(provider->lastMethod == "execute");
    CHECK(provider->lastSnapshot.revisionId == base);

    auto noWrite = executor;
    noWrite.clientId = "executor-without-write";
    noWrite.permissions = {divisi::Permission::execute};
    noWrite.writableBranches.clear();
    const auto deniedExecute = rpc(*session, "execute", {
        {"branch", "main"}, {"base_revision", base}, {"source", "def generate(context): return []"},
        {"idempotency_key", "execute-no-write"},
    }, noWrite, "execute-no-write");
    CHECK(errorCode(deniedExecute) == "PERMISSION_DENIED");

    executeRevocation->revoke();
    const auto revokedStatus = rpc(*session, "observation.status", {
        {"observation_id", "recorded-job"},
    }, executor, "execute-revoked-status");
    CHECK(errorCode(revokedStatus) == "PERMISSION_DENIED");
}

TEST_CASE("Session Live tap is branch-scoped, owner-scoped, bounded, and cleared on graph change") {
    ScratchRepository scratch("live-tap-session");
    RecordingLiveInspector inspector;
    auto options = testOptions();
    options.liveInspector = &inspector;
    auto session = divisi::Session::createDemo(scratch.root, options);
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto state = session->state(trusted);
    inspector.context.graph.activeProjectId = state.projectId;
    inspector.context.graph.request = 1;
    inspector.context.graph.activeRequest = 1;
    inspector.context.graph.requestedProjectId = state.projectId;
    inspector.context.graph.requestedBranch = "main";
    inspector.context.graph.requestedRevision = state.headRevision;
    inspector.context.graph.activeBranch = "main";
    inspector.context.graph.delayCompensationFrames = 37;
    inspector.context.graph.renderingOriginalSources = true;
    inspector.context.graph.activeRevision = state.headRevision;
    inspector.context.transport.state = divisi::LiveTransportSnapshot::State::playing;
    inspector.context.transport.timelineFrame = 123;
    inspector.context.transport.monotonicFrame = 456;
    inspector.context.transport.loopPass = 2;
    divisi::LiveCapturedOverride manualOverride;
    manualOverride.target.branch = "main";
    manualOverride.target.address = {"demo.chord_bus.filter", "cutoff"};
    manualOverride.generation = 7;
    manualOverride.value = 9'600.0;
    inspector.context.activeOverrides.push_back(manualOverride);

    divisi::ClientContext monitor;
    monitor.clientId = "monitor-client";
    monitor.permissions = {divisi::Permission::readProject};
    monitor.readableBranches = {"main"};
    monitor.sharedMonitor = true;
    monitor.audioMediaAllowed = true;
    CHECK(session->hasLiveTapInspector());

    const auto found = rpc(*session, "find", {
        {"branch", "main"}, {"revision", state.headRevision}, {"entity", "tap"},
        {"query", "osc1"},
    }, monitor, "live-tap-find");
    REQUIRE(found.contains("result"));
    REQUIRE(found.at("result").at("matches").size() == 1);
    CHECK(found.at("result").at("matches")[0].at("source_id") == "synth/voice/0/osc1");
    const auto inspected = rpc(*session, "inspect", {
        {"branch", "main"}, {"revision", state.headRevision}, {"object", "tap"},
        {"id", "synth/voice/0/osc1"},
    }, monitor, "live-tap-inspect");
    REQUIRE(inspected.contains("result"));
    CHECK(inspected.at("result").at("live").at("transport").at("timeline_frame") == 123);
    CHECK(inspected.at("result").at("live").at("delay_compensation_frames") == 37);
    CHECK(inspected.at("result").at("live").at("rendering_original_sources") == true);
    REQUIRE(inspected.at("result").at("live").at("active_overrides").size() == 1);

    const Json tapStartParams = {
        {"branch", "main"}, {"revision", state.headRevision},
        {"source_id", "synth/voice/0/osc1"}, {"duration_ms", 1000},
        {"idempotency_key", "live-tap-start"},
    };
    const auto started = rpc(*session, "tap.start", tapStartParams, monitor, "live-tap-start");
    REQUIRE(started.contains("result"));
    const auto tapId = started.at("result").at("tap_id").get<std::string>();
    REQUIRE(inspector.requests.size() == 1);
    REQUIRE(inspector.readLimits.size() == 1);
    CHECK(inspector.readLimits.front() == 1);
    CHECK(inspector.requests.front().expectedProjectId == state.projectId);
    CHECK(inspector.requests.front().expectedBranch == "main");
    CHECK(inspector.requests.front().expectedRevision == state.headRevision);

    auto foreign = monitor;
    foreign.clientId = "foreign-monitor";
    const auto foreignPoll = rpc(*session, "tap.poll", {{"tap_id", tapId}}, foreign,
                                 "live-tap-foreign-poll");
    CHECK(errorCode(foreignPoll) == "NOT_FOUND");
    CHECK(inspector.cancelled.empty());
    auto trustedForeign = divisi::ClientContext::trustedStudio();
    trustedForeign.clientId = "other-trusted-studio";
    const auto trustedForeignPoll = rpc(*session, "tap.poll", {{"tap_id", tapId}},
                                       trustedForeign, "live-tap-trusted-foreign-poll");
    CHECK(errorCode(trustedForeignPoll) == "NOT_FOUND");
    const auto trustedForeignCancel = rpc(*session, "tap.cancel", {{"tap_id", tapId}},
                                          trustedForeign, "live-tap-trusted-foreign-cancel");
    CHECK(errorCode(trustedForeignCancel) == "NOT_FOUND");
    CHECK(inspector.cancelled.empty());

    const auto page = rpc(*session, "tap.poll", {{"tap_id", tapId}, {"offset", 0}, {"limit", 1}},
                          monitor, "live-tap-poll");
    REQUIRE(page.contains("result"));
    CHECK(page.at("result").at("branch") == "main");
    CHECK(page.at("result").at("delay_compensation_frames") == 37);
    CHECK(page.at("result").at("revision") == state.headRevision);
    REQUIRE(page.at("result").at("samples").size() == 1);
    CHECK(page.at("result").at("samples")[0].at("timeline_frame") == 100);
    CHECK(page.at("result").at("samples")[0].at("stereo").at("left") == doctest::Approx(0.25));
    CHECK(inspector.readLimits.size() == 2);
    CHECK(inspector.readLimits.back() == 1);
    CHECK_FALSE(page.at("result").at("samples")[0].contains("voice_token"));
    REQUIRE(page.at("result").at("active_overrides").size() == 1);

    const auto cancelled = rpc(*session, "tap.cancel", {{"tap_id", tapId}}, monitor,
                               "live-tap-cancel");
    REQUIRE(cancelled.contains("result"));
    CHECK(cancelled.at("result").at("cancelled") == true);
    REQUIRE(inspector.released.size() == 1);
    REQUIRE(session->disconnectClient(monitor.clientId).ok);
    CHECK(errorCode(rpc(*session, "tap.start", tapStartParams, monitor,
                        "live-tap-cancelled-start-replay")) == "IDEMPOTENCY_KEY_EXPIRED");

    const auto staleStart = rpc(*session, "tap.start", {
        {"branch", "main"}, {"revision", state.headRevision},
        {"source_id", "synth/voice/0/osc1"}, {"duration_ms", 500},
        {"idempotency_key", "live-tap-stale-start"},
    }, monitor, "live-tap-stale-start");
    REQUIRE(staleStart.contains("result"));
    inspector.context.graph.activeRevision = "new-active-revision";
    const auto stalePoll = rpc(*session, "tap.poll", {
        {"tap_id", staleStart.at("result").at("tap_id")},
    }, monitor, "live-tap-stale-poll");
    CHECK(errorCode(stalePoll) == "STALE_REVISION");
    CHECK(inspector.cancelled.size() == 2);
    CHECK(inspector.released.size() == 2);

    inspector.context.graph.activeRevision = state.headRevision;
    const Json disconnectStartParams = {
        {"branch", "main"}, {"revision", state.headRevision},
        {"source_id", "synth/voice/0/osc1"}, {"duration_ms", 500},
        {"idempotency_key", "live-tap-disconnect-start"},
    };
    const auto disconnectStart = rpc(*session, "tap.start", disconnectStartParams, monitor,
                                     "live-tap-disconnect-start");
    REQUIRE(disconnectStart.contains("result"));
    const auto disconnectTapId =
        disconnectStart.at("result").at("tap_id").get<std::string>();
    REQUIRE(session->disconnectClient(monitor.clientId).ok);
    const auto startReplay = rpc(*session, "tap.start", disconnectStartParams, monitor,
                                 "live-tap-disconnect-replay");
    CHECK(errorCode(startReplay) == "IDEMPOTENCY_KEY_EXPIRED");
    CHECK(errorCode(rpc(*session, "tap.poll", {{"tap_id", disconnectTapId}}, monitor,
                        "live-tap-after-disconnect")) == "NOT_FOUND");
}

TEST_CASE("Session real LiveRuntime tap start/poll/cancel preserves the first sample and transport") {
    ScratchRepository scratch("session-live-runtime-tap");
    divisi::LiveRuntime live;
    divisi::SessionOptions options;
    options.live = &live;
    options.liveInspector = &live;
    auto session = divisi::Session::createNew(scratch.root, makeSessionTapProject(), options);
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto project = session->state(trusted);

    auto graph = live.graph_status();
    const bool initialGraphReady =
        waitForSessionTapGraph(live, graph.request, project.headRevision);
    const auto initialGraphAfter = live.graph_status();
    INFO("initial request=" << graph.request << " after=" << initialGraphAfter.request
        << " active=" << initialGraphAfter.activeRequest << " compiling="
        << initialGraphAfter.compiling << " error=" << initialGraphAfter.error);
    REQUIRE(initialGraphReady);
    REQUIRE(live.play());
    graph = live.graph_status();
    const bool playingGraphReady =
        waitForSessionTapGraph(live, graph.request, project.headRevision);
    const auto playingGraphAfter = live.graph_status();
    INFO("play request=" << graph.request << " after=" << playingGraphAfter.request
        << " active=" << playingGraphAfter.activeRequest << " compiling="
        << playingGraphAfter.compiling << " error=" << playingGraphAfter.error);
    REQUIRE(playingGraphReady);
    const auto beforeTap = live.transport();
    REQUIRE(beforeTap.state == divisi::LiveTransportSnapshot::State::playing);
    CHECK_FALSE(beforeTap.loop.has_value());

    const std::string sourceId = "demo.mid_saw.synth/voice/0/out";
    const auto descriptors = live.live_probe_descriptors();
    REQUIRE(std::none_of(descriptors.begin(), descriptors.end(), [&](const auto& descriptor) {
        return descriptor.sourceId == sourceId;
    }));
    const auto started = rpc(*session, "tap.start", {
        {"branch", "main"}, {"revision", project.headRevision},
        {"source_id", sourceId}, {"duration_ms", 5'000},
        {"idempotency_key", "session-live-runtime-tap-start"},
    }, trusted, "session-live-runtime-tap-start");
    REQUIRE(started.contains("result"));
    const auto tapId = started.at("result").at("tap_id").get<std::string>();
    CHECK(started.at("result").at("project_id") == project.projectId);
    CHECK(started.at("result").at("branch") == "main");
    CHECK(started.at("result").at("revision") == project.headRevision);
    CHECK(started.at("result").at("source_id") == sourceId);

    const auto immediatelyAfterStart = live.transport();
    CHECK(immediatelyAfterStart.state == beforeTap.state);
    CHECK(immediatelyAfterStart.timelineFrame == beforeTap.timelineFrame);
    CHECK(immediatelyAfterStart.monotonicFrame == beforeTap.monotonicFrame);
    CHECK_FALSE(immediatelyAfterStart.loop.has_value());
    CHECK(immediatelyAfterStart.loopPass == beforeTap.loopPass);

    const auto preparingPage = rpc(*session, "tap.poll", {
        {"tap_id", tapId}, {"offset", 0}, {"limit", 64},
    }, trusted, "session-live-runtime-tap-preparing-poll");
    REQUIRE(preparingPage.contains("result"));
    CHECK(preparingPage.at("result").at("state") == "preparing");
    CHECK(preparingPage.at("result").at("done") == false);
    CHECK(preparingPage.at("result").at("project_id") == project.projectId);
    CHECK(preparingPage.at("result").at("branch") == "main");
    CHECK(preparingPage.at("result").at("revision") == project.headRevision);
    CHECK(preparingPage.at("result").at("source_id") == sourceId);
    CHECK(preparingPage.at("result").at("samples").empty());

    graph = live.graph_status();
    const bool tapGraphReady =
        waitForSessionTapGraph(live, graph.request, project.headRevision);
    const auto tapGraphAfter = live.graph_status();
    INFO("tap request=" << graph.request << " after=" << tapGraphAfter.request
        << " active=" << tapGraphAfter.activeRequest << " compiling="
        << tapGraphAfter.compiling << " error=" << tapGraphAfter.error);
    REQUIRE(tapGraphReady);
    for (int block = 0; block < 8; ++block) REQUIRE(processSessionTapBlock(live));
    const auto afterCapture = live.transport();
    CHECK(afterCapture.state == beforeTap.state);
    CHECK(afterCapture.monotonicFrame > beforeTap.monotonicFrame);
    CHECK(afterCapture.timelineFrame >= beforeTap.timelineFrame);
    CHECK_FALSE(afterCapture.loop.has_value());
    CHECK(afterCapture.loopPass == beforeTap.loopPass);

    const auto page = rpc(*session, "tap.poll", {
        {"tap_id", tapId}, {"offset", 0}, {"limit", 64},
    }, trusted, "session-live-runtime-tap-poll");
    REQUIRE(page.contains("result"));
    const auto& result = page.at("result");
    CHECK(result.at("project_id") == project.projectId);
    CHECK(result.at("branch") == "main");
    CHECK(result.at("revision") == project.headRevision);
    CHECK(result.at("source_id") == sourceId);
    CHECK(result.at("sample_rate") == 48'000);
    CHECK(result.at("state") == "capturing");
    CHECK(result.at("done") == false);
    CHECK(result.at("requested_frames") > 0);
    REQUIRE_FALSE(result.at("samples").empty());
    CHECK(result.at("samples")[0].at("timeline_frame") == result.at("first_timeline_frame"));
    CHECK(std::any_of(result.at("samples").begin(), result.at("samples").end(), [](const Json& sample) {
        return std::abs(sample.at("stereo").at("left").get<double>()) > 1.0e-6 ||
               std::abs(sample.at("stereo").at("right").get<double>()) > 1.0e-6;
    }));

    const auto cancelled = rpc(*session, "tap.cancel", {{"tap_id", tapId}}, trusted,
                               "session-live-runtime-tap-cancel");
    REQUIRE(cancelled.contains("result"));
    CHECK(cancelled.at("result").at("cancelled") == true);
    REQUIRE(processSessionTapBlock(live));
    const auto cancelledPage = rpc(*session, "tap.poll", {
        {"tap_id", tapId}, {"offset", 0}, {"limit", 1},
    }, trusted, "session-live-runtime-tap-cancelled-poll");
    REQUIRE(cancelledPage.contains("result"));
    CHECK(cancelledPage.at("result").at("state") == "cancelled");
    CHECK(cancelledPage.at("result").at("done") == true);
    const auto afterCancel = live.transport();
    CHECK(afterCancel.state == beforeTap.state);
    CHECK(afterCancel.monotonicFrame > afterCapture.monotonicFrame);
    CHECK_FALSE(afterCancel.loop.has_value());
    CHECK(afterCancel.loopPass == beforeTap.loopPass);
}
TEST_CASE("Session reopens durable repository and exposes project asset roots") {
    ScratchRepository scratch("session-reopen");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    CHECK(session->projectRoot() == scratch.root);
    CHECK(session->assetRoot() == scratch.root / "assets");
    const auto initial = session->state(user).headRevision;
    const auto revisionA = commitEdit(*session, user, "main", initial,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'400.0}, {"unit", "Hz"}}}), "session-edit-a");
    const auto revisionB = commitEdit(*session, user, "main", revisionA,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'200.0}, {"unit", "Hz"}}}), "session-edit-b");
    REQUIRE(session->undo(user, "main").ok); // undo B before reopening
    const auto undoBHead = session->state(user).headRevision;
    CHECK(session->snapshot(user).revisionId == undoBHead);
    session.reset();

    auto reopened = divisi::Session::open(scratch.root, testOptions());
    CHECK(reopened->state(user).headRevision == undoBHead);
    CHECK(reopened->assetRoot() == scratch.root / "assets");
    CHECK(reopened->canUndo(user, "main"));
    CHECK(reopened->canRedo(user, "main"));
    REQUIRE(reopened->redo(user, "main").ok);
    auto snapshot = reopened->snapshot(user);
    auto filter = std::find_if(snapshot.devices.begin(), snapshot.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(filter != snapshot.devices.end());
    CHECK(filter->parameters.at("cutoff") == doctest::Approx(9'200.0));
    REQUIRE(reopened->undo(user, "main").ok);
    snapshot = reopened->snapshot(user);
    filter = std::find_if(snapshot.devices.begin(), snapshot.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(filter != snapshot.devices.end());
    CHECK(filter->parameters.at("cutoff") == doctest::Approx(9'400.0));
    REQUIRE(reopened->undo(user, "main").ok);
    snapshot = reopened->snapshot(user);
    filter = std::find_if(snapshot.devices.begin(), snapshot.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(filter != snapshot.devices.end());
    CHECK(filter->parameters.at("cutoff") == doctest::Approx(12'000.0));
}
TEST_CASE("inactive candidate commits never publish to Live; explicit branch selection does") {
    ScratchRepository scratch("live-branch-isolation");
    RecordingLiveSink live;
    auto options = testOptions();
    options.live = &live;
    auto session = divisi::Session::createDemo(scratch.root, options);
    const auto user = divisi::ClientContext::trustedStudio();
    const auto agent = candidateClient("live-agent");
    const auto mainRevision = session->state(user).headRevision;
    REQUIRE(live.publications.size() == 1);
    CHECK(live.publications.back().first == "main");

    const auto created = rpc(*session, "branch", {
        {"name", "private-listen"}, {"from_revision", mainRevision},
        {"idempotency_key", "live-branch"},
    }, agent, "live-branch");
    REQUIRE(created.contains("result"));
    const auto branch = created.at("result").at("branch").get<std::string>();
    const auto candidateRevision = commitEdit(*session, agent, branch, mainRevision,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 10'500.0}, {"unit", "Hz"}}}), "live-candidate-edit");
    REQUIRE(!candidateRevision.empty());
    CHECK(live.publications.size() == 1);
    CHECK(session->state(user).activeBranch == "main");
    CHECK(session->state(user).headRevision == mainRevision);
    REQUIRE(session->undo(agent, branch).ok);
    CHECK(live.publications.size() == 1);
    CHECK(session->state(user).headRevision == mainRevision);

    const auto selected = session->selectBranch(branch, user);
    REQUIRE(selected.ok);
    REQUIRE(live.publications.size() == 2);
    CHECK(live.publications.back().first == branch);
    CHECK(live.publications.back().second == selected.revisionId);
    REQUIRE(session->redo(agent, branch).ok);
    REQUIRE(live.publications.size() == 3);
    CHECK(live.publications.back().first == branch);
    const auto selectedMain = session->selectBranch("main", user);
    REQUIRE(selectedMain.ok);
    REQUIRE(live.publications.size() == 4);
    CHECK(live.publications.back().first == "main");
    CHECK(live.publications.back().second == mainRevision);
}

TEST_CASE("empty new project gets a fresh Master and replaces the prior Live snapshot") {
    ScratchRepository demoScratch("empty-project-demo");
    ScratchRepository emptyScratch("empty-project-new");
    RecordingLiveSink live;
    divisi::SessionOptions options;
    options.live = &live;
    const auto user = divisi::ClientContext::trustedStudio();
    auto demo = divisi::Session::createDemo(demoScratch.root, options);
    const auto oldProjectId = demo->state(user).projectId;
    REQUIRE(live.publications.size() == 1);
    demo.reset();

    auto session = divisi::Session::createNew(emptyScratch.root, divisi::Project{}, options);
    const auto initial = session->snapshot(user);
    REQUIRE(live.publications.size() == 2);
    CHECK(live.projectIds.back() == initial.id);
    CHECK(live.projectIds.back() != oldProjectId);
    CHECK(live.trackCounts.back() == 1);
    CHECK_FALSE(live.masterTrackIds.back().empty());
    CHECK(initial.name == "Untitled");
    REQUIRE(initial.tracks.size() == 1);
    CHECK(initial.tracks.front().kind == divisi::TrackKind::master);
    CHECK(initial.tracks.front().id == live.masterTrackIds.back());
    std::string compileError;
    auto engine = divisi::Engine::compile(initial, {}, {}, &compileError);
    REQUIRE(engine != nullptr);

    const auto base = session->state(user).headRevision;
    const auto renamed = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "new-master-rename"},
        {"ops", Json::array({{{"op", "track.rename"}, {"track_id", initial.tracks.front().id},
            {"name", "Main Output"}}})},
    }, user, "new-master-rename");
    REQUIRE(renamed.contains("result"));
    const auto tx = renamed.at("result").at("transaction_id").get<std::string>();
    const auto commit = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", tx}, {"expected_head", base},
        {"idempotency_key", "new-master-rename-commit"},
    }, user, "new-master-rename-commit");
    REQUIRE(commit.contains("result"));
    const auto after = session->snapshot(user);
    REQUIRE(after.tracks.size() == 1);
    CHECK(after.tracks.front().name == "Main Output");
    CHECK(live.publications.size() == 3);
    CHECK(live.projectIds.back() == initial.id);
}

TEST_CASE("Session keeps unknown methods outside all protocol domain handlers") {
    ScratchRepository scratch("session-unknown-method");
    auto provider = std::make_shared<RecordingObservationProvider>();
    auto options = testOptions();
    options.observations = provider;
    auto session = divisi::Session::createDemo(scratch.root, options);
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto head = session->state(trusted).headRevision;

    const auto response = rpc(*session, "observation.unknown", {
        {"branch", "main"},
    }, trusted, "unknown-method");
    REQUIRE(response.contains("error"));
    CHECK(response.at("error").at("code") == -32601);
    CHECK(provider->submitCount == 0);
    CHECK(session->state(trusted).headRevision == head);
}

TEST_CASE("observation job controls require the job owner, not a repeated branch") {
    ScratchRepository scratch("observation-controls");
    auto provider = std::make_shared<ScopedObservationProvider>();
    auto options = testOptions();
    options.observations = provider;
    auto session = divisi::Session::createDemo(scratch.root, options);
    divisi::ClientContext owner;
    owner.clientId = "observer-owner";
    owner.permissions = {divisi::Permission::readProject, divisi::Permission::observe};
    owner.readableBranches = {"main"};
    owner.audioMediaAllowed = true;
    owner.inlineMediaAllowed = true;
    const auto submitted = rpc(*session, "listen", {{"branch", "main"}}, owner, "observation-submit");
    REQUIRE(submitted.contains("result"));
    const auto jobId = submitted.at("result").at("observation_id").get<std::string>();

    const auto status = rpc(*session, "observation.status", {{"observation_id", jobId}},
                            owner, "observation-status");
    REQUIRE(status.contains("result"));
    CHECK(status.at("result").at("state") == "completed");
    const auto artifact = rpc(*session, "observation.get", {{"observation_id", jobId}},
                              owner, "observation-get");
    REQUIRE(artifact.contains("result"));
    CHECK(artifact.at("result").at("result") == "owned");
    const auto cancelled = rpc(*session, "observation.cancel", {{"observation_id", jobId}},
                               owner, "observation-cancel");
    REQUIRE(cancelled.contains("result"));
    CHECK(cancelled.at("result").at("cancelled"));
    const auto chunk = rpc(*session, "media.chunk", {
        {"job_id", jobId}, {"artifact_id", "artifact-test"}, {"offset", 0}, {"max_bytes", 1024},
    }, owner, "observation-media-chunk");
    REQUIRE(chunk.contains("result"));
    CHECK(chunk.at("result").at("job_id") == jobId);
    CHECK(chunk.at("result").at("done") == true);

    divisi::ClientContext other;
    other.clientId = "other-observer";
    other.permissions = {divisi::Permission::observe};
    other.audioMediaAllowed = true;
    other.inlineMediaAllowed = true;
    const auto foreign = rpc(*session, "observation.status", {{"observation_id", jobId}},
                             other, "observation-foreign");
    REQUIRE(foreign.contains("result"));
    CHECK(foreign.at("result").at("code") == "NOT_FOUND");
    const auto foreignChunk = rpc(*session, "media.chunk", {
        {"job_id", jobId}, {"artifact_id", "artifact-test"}, {"offset", 0}, {"max_bytes", 1024},
    }, other, "observation-media-foreign");
    CHECK(errorCode(foreignChunk) == "NOT_FOUND");
    CHECK(foreignChunk.dump().find("/private/root/asset.wav") == std::string::npos);
}

TEST_CASE("P2 audio clip import preserves source frames, clones history/assets, and undoes once") {
    ScratchRepository scratch("p2-audio-clip");
    const auto sourceParent = scratch.root.parent_path();
    auto source = writeTestWav(sourceParent, scratch.root.filename().string() + "-source",
                               44'100, 44'100);
    const auto clonePath = sourceParent / (scratch.root.filename().string() + "-save-as.divisi");
    ScratchPath clone(clonePath, true);
    const auto wrongClonePath = sourceParent / (scratch.root.filename().string() + "-wrong-save-as");
    ScratchPath wrongClone(wrongClonePath, true);
    std::filesystem::remove_all(wrongClonePath);
    std::filesystem::remove_all(clonePath);

    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto initial = session->state(user).headRevision;
    divisi::AudioClipImportRequest request;
    request.sourcePath = source.path;
    request.branch = "main";
    request.expectedHead = initial;
    request.start = divisi::MusicalTime{1, 1};
    request.sourceStartFrame = 4'410;
    request.sourceEndFrame = 22'050;
    const auto imported = session->importAudioClip(user, request);
    REQUIRE(imported.ok);
    CHECK(imported.trackId.size() > 0);
    CHECK(imported.clipId.size() > 0);
    CHECK(imported.assetId.size() > 0);
    CHECK(imported.contentHash.size() == 64);

    const auto project = session->snapshot(user);
    REQUIRE(project.assets.size() == 1);
    REQUIRE(project.clips.size() == 1);
    const auto& asset = project.assets.front();
    CHECK(asset.id == imported.assetId);
    CHECK(asset.contentHash == imported.contentHash);
    CHECK(asset.uri == "assets/" + imported.contentHash);
    CHECK(asset.mediaType == "audio/wav");
    CHECK(asset.sampleRate == 44'100);
    CHECK(asset.channels == 2);
    CHECK(asset.frames == 44'100);
    const auto& clip = project.clips.front();
    CHECK(clip.id == imported.clipId);
    CHECK(clip.trackId == imported.trackId);
    CHECK(clip.assetId == imported.assetId);
    CHECK(clip.timebase == divisi::ClipTimebase::absolute);
    CHECK(clip.sourceStartFrame == 4'410);
    CHECK(clip.sourceEndFrame == 22'050);
    CHECK(clip.absoluteFrameAnchor == 24'000);
    CHECK(clip.absoluteDurationFrames == 19'200); // 0.4 s at the 48 kHz project rate
    const auto importedTrack = std::find_if(project.tracks.begin(), project.tracks.end(), [&](const auto& track) {
        return track.id == imported.trackId;
    });
    REQUIRE(importedTrack != project.tracks.end());
    CHECK(importedTrack->kind == divisi::TrackKind::audio);

    const auto statuses = session->assetStatuses(user, "main");
    REQUIRE(statuses.size() == 1);
    CHECK(statuses.front().status == "available");
    CHECK(statuses.front().sampleRate == 44'100);
    CHECK(statuses.front().mediaType == "audio/wav");
    CHECK(statuses.front().frames == 44'100);
    divisi::DecodeOptions decodeOptions;
    decodeOptions.sourceStartFrame = 4'410;
    decodeOptions.sourceEndFrame = 22'050;
    decodeOptions.targetSampleRate = 48'000;
    const auto resampled = divisi::decode_audio_file(
        session->assetRoot() / imported.contentHash, decodeOptions);
    REQUIRE(resampled);
    CHECK(resampled->sourceSampleRate == 44'100);
    CHECK(resampled->sampleRate == 48'000);
    CHECK(resampled->sourceFrames == 44'100);
    CHECK(resampled->sourceStartFrame == 4'410);
    CHECK(resampled->sourceEndFrame == 22'050);
    CHECK(resampled->samples.size() == 19'200);

    const auto untrusted = candidateClient("untrusted-importer");
    CHECK(session->importAudioClip(untrusted, request).code == "PERMISSION_DENIED");
    CHECK(rpc(*session, "asset.import", {{"source_path", source.path.string()}},
              user, "asset-path-rpc-is-not-exposed").contains("error"));

    const auto wrongSave = session->saveAs(wrongClonePath, user, true);
    INFO("wrong-suffix Save As code: " << wrongSave.code << ", message: " << wrongSave.message);
    CHECK_FALSE(wrongSave.ok);
    CHECK(wrongSave.code == "SAVE_AS_FAILED");
    CHECK_FALSE(std::filesystem::exists(wrongClonePath));
    CHECK(session->projectRoot().lexically_normal() == scratch.root.lexically_normal());
    CHECK(session->saveAs(clonePath, user).code == "CONFIRMATION_REQUIRED");
    CHECK(session->projectRoot().lexically_normal() == scratch.root.lexically_normal());
    const auto saved = session->saveAs(clonePath, user, true);
    INFO("confirmed Save As code: " << saved.code << ", message: " << saved.message);
    REQUIRE(saved.ok);
    CHECK(session->projectRoot().lexically_normal() == clonePath.lexically_normal());
    session.reset();

    auto reopened = divisi::Session::open(clonePath, testOptions());
    CHECK(reopened->state(user).projectId == project.id);
    CHECK(reopened->assetRoot() == clonePath / "assets");
    CHECK(reopened->snapshot(user).clips.size() == 1);
    REQUIRE(reopened->assetStatuses(user).size() == 1);
    CHECK(reopened->assetStatuses(user).front().status == "available");
    REQUIRE(reopened->canUndo(user, "main"));
    REQUIRE(reopened->undo(user, "main").ok);
    const auto undone = reopened->snapshot(user);
    CHECK(undone.clips.empty());
    CHECK(undone.assets.empty());
    CHECK(undone.tracks.size() == 1); // the Master is retained; imported audio track is one undo
}

TEST_CASE("Session defers Live until trusted handoff and reopens a cloned preferred branch") {
    ScratchRepository sourceScratch("session-deferred-source");
    ScratchRepository cloneScratch("session-deferred-clone");
    RecordingLiveSink sourceLive;
    auto sourceOptions = testOptions();
    sourceOptions.live = &sourceLive;
    sourceOptions.deferInitialLivePublication = true;
    sourceOptions.preferredBranch = "ignored-on-create";
    sourceOptions.preferredProjectId = "divisi.m1.demo";
    auto source = divisi::Session::createDemo(sourceScratch.root, sourceOptions);
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto projectId = source->state(trusted).projectId;
    CHECK(source->state(trusted).activeBranch == "main");
    CHECK(sourceLive.publications.empty());

    const auto base = source->state(trusted).headRevision;
    const auto branchCreated = rpc(*source, "branch", {
        {"name", "drop-base"}, {"source_branch", "main"}, {"from_revision", base},
        {"idempotency_key", "deferred-drop-base-branch"},
    }, trusted, "deferred-drop-base-branch");
    REQUIRE(branchCreated.contains("result"));
    REQUIRE(source->selectBranch("drop-base", trusted).ok);
    const auto selectedRevision = commitEdit(*source, trusted, "drop-base", base,
        Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 6'400.0}, {"unit", "Hz"}}}),
        "deferred-drop-base-edit");
    CHECK(source->state(trusted).activeBranch == "drop-base");
    CHECK(sourceLive.publications.empty());

    const auto saved = source->saveAs(cloneScratch.root, trusted, true);
    REQUIRE(saved.ok);
    CHECK(saved.branch == "drop-base");
    CHECK(saved.revisionId == selectedRevision);
    CHECK(source->branches(trusted).size() == 2);
    CHECK(sourceLive.publications.empty());
    source.reset();

    RecordingLiveSink reopenedLive;
    auto reopenOptions = testOptions();
    reopenOptions.live = &reopenedLive;
    reopenOptions.deferInitialLivePublication = true;
    reopenOptions.preferredBranch = "drop-base";
    reopenOptions.preferredProjectId = projectId;
    auto reopened = divisi::Session::open(cloneScratch.root, reopenOptions);
    const auto reopenedState = reopened->state(trusted);
    CHECK(reopenedState.projectId == projectId);
    CHECK(reopenedState.activeBranch == "drop-base");
    CHECK(reopenedState.headRevision == selectedRevision);
    CHECK(reopenedLive.publications.empty());
    const auto copiedBranches = reopened->branches(trusted);
    CHECK(copiedBranches.size() == 2);
    CHECK(std::any_of(copiedBranches.begin(), copiedBranches.end(),
        [](const auto& branch) { return branch.name == "main"; }));
    CHECK(std::any_of(copiedBranches.begin(), copiedBranches.end(),
        [](const auto& branch) { return branch.name == "drop-base"; }));

    const auto selectedProject = reopened->snapshot(trusted);
    const auto mainProject = reopened->snapshot(trusted, "main");
    const auto* selectedCutoff = divisi::findParameter(
        selectedProject, {"demo.chord_bus.filter", "cutoff"});
    const auto* mainCutoff = divisi::findParameter(
        mainProject, {"demo.chord_bus.filter", "cutoff"});
    REQUIRE(selectedCutoff != nullptr);
    REQUIRE(mainCutoff != nullptr);
    CHECK(*selectedCutoff == doctest::Approx(6'400.0));
    CHECK(*mainCutoff != doctest::Approx(6'400.0));

    divisi::ClientContext untrusted;
    untrusted.clientId = "untrusted-handoff";
    CHECK(reopened->activateDeferredLivePublication(untrusted).code == "PERMISSION_DENIED");
    CHECK(reopenedLive.publications.empty());
    const auto activated = reopened->activateDeferredLivePublication(trusted);
    REQUIRE(activated.ok);
    CHECK(activated.branch == "drop-base");
    CHECK(activated.revisionId == selectedRevision);
    REQUIRE(reopenedLive.publications.size() == 1);
    CHECK(reopenedLive.publications.front().first == "drop-base");
    CHECK(reopenedLive.publications.front().second == selectedRevision);
    CHECK(reopenedLive.projectIds.front() == projectId);
    CHECK(reopened->activateDeferredLivePublication(trusted).ok);
    CHECK(reopenedLive.publications.size() == 1);
    reopened.reset();

    RecordingLiveSink mismatchedProjectLive;
    auto mismatchedProjectOptions = testOptions();
    mismatchedProjectOptions.live = &mismatchedProjectLive;
    mismatchedProjectOptions.deferInitialLivePublication = true;
    mismatchedProjectOptions.preferredBranch = "drop-base";
    mismatchedProjectOptions.preferredProjectId = "stale-project-id";
    auto mismatchedProject = divisi::Session::open(cloneScratch.root, mismatchedProjectOptions);
    CHECK(mismatchedProject->state(trusted).activeBranch == "main");
    CHECK(mismatchedProjectLive.publications.empty());
    mismatchedProject.reset();

    RecordingLiveSink missingBranchLive;
    auto missingBranchOptions = testOptions();
    missingBranchOptions.live = &missingBranchLive;
    missingBranchOptions.deferInitialLivePublication = true;
    missingBranchOptions.preferredBranch = "missing-candidate";
    missingBranchOptions.preferredProjectId = projectId;
    auto missingBranch = divisi::Session::open(cloneScratch.root, missingBranchOptions);
    CHECK(missingBranch->state(trusted).activeBranch == "main");
    CHECK(missingBranchLive.publications.empty());
    missingBranch.reset();

    ScratchRepository newScratch("session-new-deferred");
    RecordingLiveSink newLive;
    auto newOptions = testOptions();
    newOptions.live = &newLive;
    newOptions.deferInitialLivePublication = true;
    newOptions.preferredBranch = "drop-base";
    newOptions.preferredProjectId = projectId;
    auto created = divisi::Session::createNew(
        newScratch.root, divisi::make_demo_project(), newOptions);
    CHECK(created->state(trusted).activeBranch == "main");
    CHECK(newLive.publications.empty());
    const auto newActivation = created->activateDeferredLivePublication(trusted);
    REQUIRE(newActivation.ok);
    CHECK(newActivation.branch == "main");
    CHECK(newLive.publications.size() == 1);

    RecordingLiveSink defaultLive;
    auto defaultOptions = testOptions();
    defaultOptions.live = &defaultLive;
    auto defaultOpen = divisi::Session::open(cloneScratch.root, defaultOptions);
    REQUIRE(defaultLive.publications.size() == 1);
    CHECK(defaultLive.publications.front().first == "main");
}

TEST_CASE("Session activation failures stay deferred, preserve causes, and recover after reentrant observers") {
    ScratchRepository scratch("session-deferred-recovery");
    RecordingLiveSink live;
    live.acceptPublications = false;
    auto options = testOptions();
    options.live = &live;
    options.deferInitialLivePublication = true;
    auto session = divisi::Session::createDemo(scratch.root, options);
    const auto trusted = divisi::ClientContext::trustedStudio();
    const auto initialRevision = session->state(trusted).headRevision;
    bool reentered = false;
    std::string reentrantRevision;
    const auto reentrantObserver = session->subscribe([&](const divisi::SessionEvent& event) {
        if (reentered || event.kind != divisi::SessionEventKind::requestFailed ||
            event.code != "LIVE_PUBLISH_REJECTED") return;
        reentered = true;
        reentrantRevision = commitEdit(*session, trusted, "main", initialRevision,
            Json::array({{{"op", "parameter.set"},
                {"target", "demo.chord_bus.filter/cutoff"}, {"value", 5'600.0}, {"unit", "Hz"}}}),
            "activation-reentrant-edit");
    });
    const auto throwingObserver = session->subscribe([](const divisi::SessionEvent& event) {
        if (event.kind == divisi::SessionEventKind::requestFailed &&
            event.code == "LIVE_PUBLISH_REJECTED") {
            throw std::runtime_error("test observer exception");
        }
    });

    const auto rejected = session->activateDeferredLivePublication(trusted);
    CHECK_FALSE(rejected.ok);
    CHECK(rejected.code == "LIVE_PUBLISH_REJECTED");
    CHECK_FALSE(rejected.message.empty());
    CHECK(rejected.revisionId == initialRevision);
    CHECK(reentered);
    CHECK_FALSE(reentrantRevision.empty());
    CHECK(session->state(trusted).headRevision == reentrantRevision);
    REQUIRE(live.publications.size() == 1);

    live.throwOnPublication = true;
    const auto threw = session->activateDeferredLivePublication(trusted);
    CHECK_FALSE(threw.ok);
    CHECK(threw.code == "LIVE_PUBLISH_FAILED");
    CHECK(threw.message == "test Live sink exception");
    CHECK(session->state(trusted).headRevision == reentrantRevision);
    CHECK(live.publications.size() == 2);

    live.throwOnPublication = false;
    live.acceptPublications = true;
    const auto recovered = session->activateDeferredLivePublication(trusted);
    REQUIRE(recovered.ok);
    CHECK(recovered.branch == "main");
    CHECK(recovered.revisionId == reentrantRevision);
    REQUIRE(live.publications.size() == 3);
    CHECK(live.publications.back().second == reentrantRevision);
    session->unsubscribe(reentrantObserver);
    session->unsubscribe(throwingObserver);
}

TEST_CASE("Session missing-asset activation reports repairable error and offline sessions remain editable") {
    ScratchRepository scratch("session-deferred-missing-asset");
    auto source = writeTestWav(scratch.root.parent_path(),
        scratch.root.filename().string() + "-source", 44'100, 44'100);
    RecordingLiveSink live;
    auto options = testOptions();
    options.live = &live;
    options.deferInitialLivePublication = true;
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, options);
    const auto trusted = divisi::ClientContext::trustedStudio();
    divisi::AudioClipImportRequest request;
    request.sourcePath = source.path;
    request.branch = "main";
    request.expectedHead = session->state(trusted).headRevision;
    request.start = divisi::MusicalTime{1, 1};
    const auto imported = session->importAudioClip(trusted, request);
    REQUIRE(imported.ok);
    const auto importedHead = session->state(trusted).headRevision;
    const auto managedAsset = session->assetRoot() / imported.contentHash;
    REQUIRE(std::filesystem::exists(managedAsset));
    CHECK(live.publications.empty());
    REQUIRE(std::filesystem::remove(managedAsset));

    const auto missing = session->activateDeferredLivePublication(trusted);
    CHECK_FALSE(missing.ok);
    CHECK(missing.code == "ASSET_LOAD_FAILED");
    CHECK_FALSE(missing.message.empty());
    CHECK(session->state(trusted).headRevision == importedHead);
    CHECK(session->snapshot(trusted).clips.size() == 1);
    CHECK(live.publications.empty());
    std::filesystem::copy_file(source.path, managedAsset,
        std::filesystem::copy_options::overwrite_existing);
    const auto resolved = session->activateDeferredLivePublication(trusted);
    REQUIRE(resolved.ok);
    CHECK(resolved.revisionId == importedHead);
    CHECK(live.publications.size() == 1);

    ScratchRepository offlineScratch("session-offline-deferred");
    auto offlineOptions = testOptions();
    offlineOptions.deferInitialLivePublication = true;
    auto offline = divisi::Session::createNew(
        offlineScratch.root, divisi::make_demo_project(), offlineOptions);
    const auto offlineBase = offline->state(trusted).headRevision;
    CHECK(offline->activateDeferredLivePublication(trusted).code == "CAPABILITY_MISSING");
    const auto edited = commitEdit(*offline, trusted, "main", offlineBase,
        Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 7'200.0}, {"unit", "Hz"}}}),
        "offline-edit-without-live");
    CHECK(offline->state(trusted).headRevision == edited);
    CHECK(edited != offlineBase);
}

TEST_CASE("P2 asset status survives reopen; missing same-hash relink and confirmed replacement are safe") {
    ScratchRepository scratch("p2-asset-repair");
    const auto sourceParent = scratch.root.parent_path();
    auto source = writeTestWav(sourceParent, scratch.root.filename().string() + "-original",
                               44'100, 44'100, 1);
    auto replacement = writeTestWav(sourceParent, scratch.root.filename().string() + "-replacement",
                                    44'100, 44'100, 2);
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    divisi::AudioClipImportRequest import;
    import.sourcePath = source.path;
    import.branch = "main";
    import.expectedHead = session->state(user).headRevision;
    import.sourceStartFrame = 100;
    import.sourceEndFrame = 12'000;
    const auto first = session->importAudioClip(user, import);
    REQUIRE(first.ok);
    const auto assetPath = session->assetRoot() / first.contentHash;
    const auto importedHead = first.revisionId;
    REQUIRE(std::filesystem::exists(assetPath));

    std::filesystem::remove(assetPath);
    session.reset();
    auto reopened = divisi::Session::open(scratch.root, testOptions());
    auto statuses = reopened->assetStatuses(user, "main");
    REQUIRE(statuses.size() == 1);
    CHECK(statuses.front().status == "missing");

    divisi::AssetRelinkRequest relink;
    relink.assetId = first.assetId;
    relink.sourcePath = source.path;
    relink.expectedSha256 = first.contentHash;
    relink.branch = "main";
    relink.expectedHead = importedHead;
    const auto restored = reopened->relinkAssetSource(user, relink);
    REQUIRE(restored.ok);
    CHECK(restored.revisionId == importedHead); // restoring identical bytes does not create a fake edit
    CHECK(reopened->assetStatuses(user, "main").front().status == "available");

    reopened.reset();
    mutateSameSize(assetPath);
    reopened = divisi::Session::open(scratch.root, testOptions());
    statuses = reopened->assetStatuses(user, "main");
    REQUIRE(statuses.size() == 1);
    CHECK(statuses.front().status == "mismatch");
    CHECK(statuses.front().frames == 44'100);
    relink.expectedHead = reopened->state(user).headRevision;
    const auto unsafeRelink = reopened->relinkAssetSource(user, relink);
    CHECK_FALSE(unsafeRelink.ok); // immutable corrupt hash objects are never overwritten
    CHECK(reopened->assetStatuses(user, "main").front().status == "mismatch");

    divisi::AssetReplacementRequest replace;
    replace.assetId = first.assetId;
    replace.sourcePath = replacement.path;
    replace.branch = "main";
    replace.expectedHead = reopened->state(user).headRevision;
    CHECK(reopened->replaceAsset(user, replace).code == "CONFIRMATION_REQUIRED");
    CHECK(reopened->state(user).headRevision == replace.expectedHead);
    replace.confirmed = true;
    const auto replaced = reopened->replaceAsset(user, replace);
    REQUIRE(replaced.ok);
    CHECK(replaced.assetId == first.assetId);
    CHECK(replaced.contentHash != first.contentHash);
    statuses = reopened->assetStatuses(user, "main");
    REQUIRE(statuses.size() == 1);
    CHECK(statuses.front().status == "available");
    CHECK(statuses.front().sampleRate == 44'100);
    CHECK(statuses.front().frames == 44'100);
    const auto current = reopened->snapshot(user);
    REQUIRE(current.clips.size() == 1);
    CHECK(current.clips.front().sourceStartFrame == 100);
    CHECK(current.clips.front().sourceEndFrame == 12'000);
    CHECK(current.clips.front().assetId == first.assetId);
}

TEST_CASE("P2 arbitrary sampler import binds a named pad and original source-frame trim in one undo") {
    ScratchRepository scratch("p2-sampler-import");
    auto source = writeTestWav(scratch.root.parent_path(),
        scratch.root.filename().string() + "-kick-source", 8'000, 44'100, 3);
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    divisi::SamplerPadImportRequest request;
    request.sourcePath = source.path;
    request.branch = "main";
    request.expectedHead = session->state(user).headRevision;
    request.deviceKind = "sampler";
    request.key = 36;
    request.rootKey = 36;
    request.sourceStartFrame = 100;
    request.sourceEndFrame = 4'000;
    request.gain = 0.5;
    request.chokeGroup = "closed-hat";
    const auto imported = session->importSamplerPad(user, request);
    REQUIRE(imported.ok);
    CHECK(imported.padIds.size() == 1);
    CHECK(imported.trackId.size() > 0);
    CHECK(imported.deviceId.size() > 0);
    const auto project = session->snapshot(user);
    CHECK(project.clips.empty()); // sample binding does not add an audible timeline clip
    REQUIRE(project.assets.size() == 1);
    CHECK(project.assets.front().sampleRate == 44'100);
    CHECK(project.assets.front().frames == 8'000);
    const auto device = std::find_if(project.devices.begin(), project.devices.end(), [&](const auto& item) {
        return item.id == imported.deviceId;
    });
    REQUIRE(device != project.devices.end());
    CHECK(device->kind == "sampler");
    REQUIRE(device->pads.size() == 1);
    CHECK(device->pads.front().id == imported.padIds.front());
    CHECK(device->pads.front().assetId == imported.assetId);
    CHECK(device->pads.front().startFrame == 100);
    CHECK(device->pads.front().endFrame == 4'000);
    CHECK(device->pads.front().key == 36);
    CHECK(device->pads.front().extensions.rawValues.contains("name"));
    CHECK(std::find(device->assetIds.begin(), device->assetIds.end(), imported.assetId) != device->assetIds.end());
    REQUIRE(session->assetStatuses(user).size() == 1);
    CHECK(session->assetStatuses(user).front().status == "available");
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    CHECK(undone.assets.empty());
    CHECK(undone.devices.empty());
    CHECK(undone.tracks.size() == 1);
}

TEST_CASE("P2 wavetable import uses stable synth asset order without adding a clip") {
    ScratchRepository scratch("p2-wavetable-import");
    auto source = writeTestWav(scratch.root.parent_path(),
        scratch.root.filename().string() + "-cycle", 2'048, 44'100, 4);
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto before = session->snapshot(user);
    const auto synth = std::find_if(before.devices.begin(), before.devices.end(), [](const auto& device) {
        return device.kind == "synth";
    });
    REQUIRE(synth != before.devices.end());
    const auto clipsBefore = before.clips.size();
    divisi::WavetableImportRequest request;
    request.sourcePath = source.path;
    request.branch = "main";
    request.expectedHead = before.revisionId;
    request.deviceId = synth->id;
    request.assetIndex = synth->assetIds.size();
    const auto imported = session->importWavetableAsset(user, request);
    REQUIRE(imported.ok);
    REQUIRE(imported.assetIndex);
    CHECK(*imported.assetIndex == synth->assetIds.size());
    const auto after = session->snapshot(user);
    CHECK(after.clips.size() == clipsBefore);
    const auto updatedSynth = std::find_if(after.devices.begin(), after.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(updatedSynth != after.devices.end());
    CHECK(updatedSynth->assetIds.at(*imported.assetIndex) == imported.assetId);
    const auto asset = std::find_if(after.assets.begin(), after.assets.end(), [&](const auto& item) {
        return item.id == imported.assetId;
    });
    REQUIRE(asset != after.assets.end());
    CHECK(asset->sampleRate == 44'100);
    CHECK(asset->channels == 2);
    CHECK(asset->frames == 2'048);
    const auto wavetableStatuses = session->assetStatuses(user);
    REQUIRE(wavetableStatuses.size() == before.assets.size() + 1);
    CHECK(wavetableStatuses.back().status == "available");
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    CHECK(undone.assets.size() == before.assets.size());
    const auto undoneSynth = std::find_if(undone.devices.begin(), undone.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(undoneSynth != undone.devices.end());
    CHECK(undoneSynth->assetIds == synth->assetIds);
}

TEST_CASE("P2 reference import creates a non-audible reference track unless explicitly included") {
    ScratchRepository scratch("p2-reference-import");
    auto source = writeTestWav(scratch.root.parent_path(),
        scratch.root.filename().string() + "-reference", 2'048, 48'000, 5);
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    divisi::AudioClipImportRequest request;
    request.sourcePath = source.path;
    request.branch = "main";
    request.expectedHead = session->state(user).headRevision;
    request.sourceEndFrame = 2'048;
    request.referenceTrack = true;
    const auto imported = session->importAudioClip(user, request);
    REQUIRE(imported.ok);
    const auto project = session->snapshot(user);
    const auto track = std::find_if(project.tracks.begin(), project.tracks.end(), [&](const auto& item) {
        return item.id == imported.trackId;
    });
    REQUIRE(track != project.tracks.end());
    CHECK(track->kind == divisi::TrackKind::reference);
    REQUIRE(project.clips.size() == 1);

    const auto decoded = divisi::load_project_assets(project, session->projectRoot());
    REQUIRE(decoded);
    const auto views = divisi::make_audio_asset_views(*decoded);
    divisi::EngineCompileOptions options;
    options.assets = views;
    std::string error;
    auto excluded = divisi::Engine::compile(project, {}, options, &error);
    REQUIRE_MESSAGE(excluded, error);
    std::vector<float> left(512), right(512);
    REQUIRE(excluded->render(left.data(), right.data(), 512));
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.0F; }));

    options.includeReferenceTracks = true;
    auto included = divisi::Engine::compile(project, {}, options, &error);
    REQUIRE_MESSAGE(included, error);
    REQUIRE(included->render(left.data(), right.data(), 512));
    CHECK(std::any_of(left.begin(), left.end(), [](float sample) { return sample != 0.0F; }));
}

TEST_CASE("Session gestures resolve new catalog defaults on sparse legacy synths without bulk materialization") {
    ScratchRepository scratch("session-sparse-synth-parameter");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto initial = session->snapshot(user);
    const auto synth = std::find_if(initial.devices.begin(), initial.devices.end(), [](const auto& device) {
        return device.kind == "synth";
    });
    REQUIRE(synth != initial.devices.end());
    CHECK_FALSE(synth->parameters.contains("macro1"));

    const auto catalog = divisi::deviceCatalog();
    const auto synthSpec = std::find_if(catalog.begin(), catalog.end(), [](const Json& item) {
        return item.value("kind", std::string{}) == "synth";
    });
    REQUIRE(synthSpec != catalog.end());
    const auto parameters = synthSpec->value("parameters", Json::array());
    const auto macro = std::find_if(parameters.begin(), parameters.end(), [](const Json& item) {
        return item.value("key", std::string{}) == "macro1";
    });
    REQUIRE(macro != parameters.end());
    const double defaultValue = macro->at("default").get<double>();
    const double changedValue = macro->at("max").get<double>() != defaultValue
        ? macro->at("max").get<double>() : macro->at("min").get<double>();

    auto [gesture, begun] = session->beginGesture(user, "main",
        {synth->id, "macro1"}, defaultValue);
    REQUIRE(begun.ok);
    const auto preview = session->snapshot(user);
    const auto previewSynth = std::find_if(preview.devices.begin(), preview.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(previewSynth != preview.devices.end());
    CHECK_FALSE(previewSynth->parameters.contains("macro1")); // no bulk materialization on begin/preview
    REQUIRE(session->changeGesture(user, gesture.value, changedValue).ok);
    REQUIRE(session->endGesture(user, gesture.value).ok);
    auto edited = session->snapshot(user);
    const auto editedSynth = std::find_if(edited.devices.begin(), edited.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(editedSynth != edited.devices.end());
    REQUIRE(editedSynth->parameters.contains("macro1"));
    CHECK(editedSynth->parameters.at("macro1") == doctest::Approx(changedValue));
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    const auto undoneSynth = std::find_if(undone.devices.begin(), undone.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(undoneSynth != undone.devices.end());
    CHECK_FALSE(undoneSynth->parameters.contains("macro1"));
}

TEST_CASE("P2 built-in Drop Kit imports generated WAV assets and stable named pads in one undo") {
    ScratchRepository scratch("p2-built-in-kit");
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    divisi::BuiltInKitRequest request;
    request.branch = "main";
    request.expectedHead = session->state(user).headRevision;
    const auto instantiated = session->instantiateBuiltInKit(user, request);
    REQUIRE(instantiated.ok);
    CHECK(instantiated.deviceId.size() > 0);
    CHECK(instantiated.trackId.size() > 0);
    CHECK(instantiated.assetIds.size() == divisi::kBuiltInDrumSoundCount);
    CHECK(instantiated.padIds.size() == divisi::kBuiltInDrumSoundCount);
    const auto project = session->snapshot(user);
    CHECK(project.clips.empty());
    CHECK(project.assets.size() == divisi::kBuiltInDrumSoundCount);
    CHECK(project.devices.size() == 1);
    CHECK(project.tracks.size() == 2);
    const auto rack = std::find_if(project.devices.begin(), project.devices.end(), [&](const auto& device) {
        return device.id == instantiated.deviceId;
    });
    REQUIRE(rack != project.devices.end());
    CHECK(rack->kind == "drums");
    REQUIRE(rack->pads.size() == divisi::kBuiltInDrumSoundCount);
    for (const auto& pad : rack->pads) {
        CHECK(std::find(instantiated.padIds.begin(), instantiated.padIds.end(), pad.id) !=
              instantiated.padIds.end());
        CHECK(pad.endFrame > pad.startFrame);
        CHECK(pad.extensions.rawValues.contains("name"));
    }
    const auto statuses = session->assetStatuses(user);
    REQUIRE(statuses.size() == divisi::kBuiltInDrumSoundCount);
    CHECK(std::all_of(statuses.begin(), statuses.end(), [](const auto& status) {
        return status.status == "available" && status.sampleRate == 48'000 && status.channels == 2;
    }));
    const auto untrusted = candidateClient("untrusted-kit-instantiator");
    request.expectedHead = session->state(user).headRevision;
    CHECK(session->instantiateBuiltInKit(untrusted, request).code == "PERMISSION_DENIED");
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    CHECK(undone.assets.empty());
    CHECK(undone.devices.empty());
    CHECK(undone.tracks.size() == 1);
}

TEST_CASE("Session gesture conflicts include device-chain and drum-pad semantic changes") {
    ScratchRepository scratch("session-chain-pad-gesture");
    auto project = divisi::make_demo_project(divisi::DemoVariant::dry);
    constexpr std::string_view rackId = "session.gesture.drums";
    constexpr std::string_view assetId = "session.gesture.pad.asset";
    divisi::Asset padAsset;
    padAsset.id = assetId;
    padAsset.contentHash = std::string(64, 'a');
    padAsset.mediaType = "audio/wav";
    padAsset.uri = "assets/" + padAsset.contentHash;
    padAsset.sampleRate = 48'000;
    padAsset.channels = 2;
    padAsset.frames = 128;
    project.assets.push_back(padAsset);
    divisi::Device rack;
    rack.id = rackId;
    rack.kind = "drums";
    rack.seed = 19;
    rack.parameters["level"] = 1.0;
    rack.assetIds.emplace_back(assetId);
    divisi::SamplePad firstPad;
    firstPad.id = "session.gesture.pad.one";
    firstPad.key = 36;
    firstPad.assetId = assetId;
    firstPad.endFrame = 128;
    divisi::SamplePad secondPad = firstPad;
    secondPad.id = "session.gesture.pad.two";
    secondPad.key = 38;
    rack.pads = {firstPad, secondPad};
    const auto kick = std::find_if(project.tracks.begin(), project.tracks.end(),
        [](const divisi::Track& track) { return track.id == divisi::kDemoKickTrackId; });
    REQUIRE(kick != project.tracks.end());
    kick->deviceIds.emplace_back(rackId);
    project.devices.push_back(std::move(rack));

    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    auto agent = candidateClient("chain-pad-gesture-agent");
    agent.permissions.insert(divisi::Permission::writeMain);
    agent.writableBranches = {"main"};
    const auto base = session->state(user).headRevision;
    auto [filterGesture, filterBegin] = session->beginGesture(
        user, "main", {"demo.chord_bus.filter", "cutoff"}, 12'000.0);
    REQUIRE(filterBegin.ok);

    const auto chainRemove = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "chain-remove-gesture"},
        {"ops", Json::array({{{"op", "device.chain.remove"},
            {"track_id", "demo.chord_bus"}, {"device_id", "demo.chord_bus.filter"}}})},
    }, agent, "chain-remove-gesture");
    CHECK(errorCode(chainRemove) == "HUMAN_OVERRIDE");

    const auto trackUpdate = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "track-device-ids-gesture"},
        {"ops", Json::array({{{"op", "track.update"}, {"track_id", "demo.chord_bus"},
            {"fields", {{"device_ids", Json::array({"demo.chord_bus.envelope",
                                                       "demo.chord_bus.gain"})}}}}})},
    }, agent, "track-device-ids-gesture");
    CHECK(errorCode(trackUpdate) == "HUMAN_OVERRIDE");
    REQUIRE(session->cancelGesture(user, filterGesture.value).ok);

    auto [padGesture, padBegin] = session->beginGesture(
        user, "main", {std::string(rackId), "level"}, 1.0);
    REQUIRE(padBegin.ok);
    const auto padUpdate = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "pad-update-gesture"},
        {"ops", Json::array({{{"op", "pad.update"}, {"device_id", std::string(rackId)},
            {"pad_id", "session.gesture.pad.one"}, {"fields", {{"gain", 0.5}}}}})},
    }, agent, "pad-update-gesture");
    CHECK(errorCode(padUpdate) == "HUMAN_OVERRIDE");

    const auto padOrder = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "pad-order-gesture"},
        {"ops", Json::array({{{"op", "pad.reorder"}, {"device_id", std::string(rackId)},
            {"pad_ids", Json::array({"session.gesture.pad.two",
                                     "session.gesture.pad.one"})}}})},
    }, agent, "pad-order-gesture");
    CHECK(errorCode(padOrder) == "HUMAN_OVERRIDE");
    CHECK(session->state(user).headRevision == base);
    REQUIRE(session->cancelGesture(user, padGesture.value).ok);
}

TEST_CASE("Session resolves missing legacy synth B controls from explicit A values for every gesture phase") {
    ScratchRepository scratch("session-legacy-synth-child-gesture");
    auto project = divisi::make_demo_project(divisi::DemoVariant::dry);
    const auto synth = std::find_if(project.devices.begin(), project.devices.end(), [](const auto& device) {
        return device.kind == "synth";
    });
    REQUIRE(synth != project.devices.end());
    const std::string synthId = synth->id;
    synth->parameters["unison"] = 1.0;
    synth->parameters.erase("osc2_unison");
    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    const divisi::ParameterAddress child{synthId, "osc2_unison"};

    auto [cancelToken, cancelBegin] = session->beginGesture(user, "main", child, 1.0);
    REQUIRE(cancelBegin.ok);
    const auto afterBegin = session->snapshot(user);
    const auto begunSynth = std::find_if(afterBegin.devices.begin(), afterBegin.devices.end(),
        [&](const auto& device) { return device.id == synthId; });
    REQUIRE(begunSynth != afterBegin.devices.end());
    CHECK_FALSE(begunSynth->parameters.contains("osc2_unison"));
    REQUIRE(session->cancelGesture(user, cancelToken.value).ok);
    auto afterCancel = session->snapshot(user);
    const auto cancelledSynth = std::find_if(afterCancel.devices.begin(), afterCancel.devices.end(),
        [&](const auto& device) { return device.id == synthId; });
    REQUIRE(cancelledSynth != afterCancel.devices.end());
    CHECK(cancelledSynth->parameters.at("unison") == doctest::Approx(1.0));
    CHECK_FALSE(cancelledSynth->parameters.contains("osc2_unison"));

    auto [gesture, begun] = session->beginGesture(user, "main", child, 1.0);
    REQUIRE(begun.ok);
    divisi::ClientContext agent;
    agent.clientId = "legacy-child-conflict";
    agent.permissions = {divisi::Permission::readProject, divisi::Permission::writeMain};
    agent.readableBranches = {"main"};
    agent.writableBranches = {"main"};
    const auto blockedStage = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base},
        {"idempotency_key", "legacy-parent-write-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", synthId + "/unison"}, {"value", 2.0}, {"unit", "voices"}}})},
    }, agent, "legacy-parent-write-edit-request");
    CHECK(errorCode(blockedStage) == "HUMAN_OVERRIDE");
    CHECK(session->state(user).headRevision == base);
    CHECK(session->state(user).dirty);

    REQUIRE(session->changeGesture(user, gesture.value, 3.0).ok);
    REQUIRE(session->endGesture(user, gesture.value).ok);
    auto authored = session->snapshot(user);
    const auto authoredSynth = std::find_if(authored.devices.begin(), authored.devices.end(),
        [&](const auto& device) { return device.id == synthId; });
    REQUIRE(authoredSynth != authored.devices.end());
    CHECK(authoredSynth->parameters.at("unison") == doctest::Approx(1.0));
    CHECK(authoredSynth->parameters.at("osc2_unison") == doctest::Approx(3.0));
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    const auto undoneSynth = std::find_if(undone.devices.begin(), undone.devices.end(),
        [&](const auto& device) { return device.id == synthId; });
    REQUIRE(undoneSynth != undone.devices.end());
    CHECK(undoneSynth->parameters.at("unison") == doctest::Approx(1.0));
    CHECK_FALSE(undoneSynth->parameters.contains("osc2_unison"));
}

TEST_CASE("Session explicit legacy synth oscillator-two overrides are not inherited from parent edits") {
    ScratchRepository scratch("session-explicit-synth-child-gesture");
    auto project = divisi::make_demo_project(divisi::DemoVariant::dry);
    const auto synth = std::find_if(project.devices.begin(), project.devices.end(),
        [](const auto& device) { return device.kind == "synth"; });
    REQUIRE(synth != project.devices.end());
    const std::string synthId = synth->id;
    synth->parameters["unison"] = 1.0;
    synth->parameters["osc2_unison"] = 3.0;
    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    auto [gesture, begun] = session->beginGesture(
        user, "main", {synthId, "osc2_unison"}, 3.0);
    REQUIRE(begun.ok);

    auto agent = candidateClient("explicit-synth-child-agent");
    agent.permissions.insert(divisi::Permission::writeMain);
    agent.writableBranches = {"main"};
    const auto staged = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base},
        {"idempotency_key", "explicit-parent-unison-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", synthId + "/unison"}, {"value", 2.0}, {"unit", "voices"}}})},
    }, agent, "explicit-parent-unison-stage");
    REQUIRE_MESSAGE(staged.contains("result"), staged.dump());
    const auto committed = rpc(*session, "commit", {
        {"branch", "main"},
        {"transaction_id", staged.at("result").at("transaction_id")},
        {"expected_head", base}, {"idempotency_key", "explicit-parent-unison-commit"},
    }, agent, "explicit-parent-unison-commit");
    REQUIRE_MESSAGE(committed.contains("result"), committed.dump());
    const auto after = session->snapshot(user);
    const auto afterSynth = std::find_if(after.devices.begin(), after.devices.end(),
        [&](const auto& device) { return device.id == synthId; });
    REQUIRE(afterSynth != after.devices.end());
    CHECK(afterSynth->parameters.at("unison") == doctest::Approx(2.0));
    CHECK(afterSynth->parameters.at("osc2_unison") == doctest::Approx(3.0));
    REQUIRE(session->cancelGesture(user, gesture.value).ok);
}

TEST_CASE("Session release retires replay while terminal revocation removes staged edits and jobs") {
    ScratchRepository scratch("session-client-lifecycle");
    auto provider = std::make_shared<RecordingObservationProvider>();
    auto options = testOptions();
    options.observations = provider;
    auto session = divisi::Session::createDemo(scratch.root, options);
    auto client = divisi::ClientContext::trustedStudio();
    client.clientId = "lifecycle-client";

    const auto firstBase = session->state(client).headRevision;
    const Json firstEdit = {
        {"branch", "main"}, {"base_revision", firstBase},
        {"idempotency_key", "lifecycle-disconnect-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'000.0}, {"unit", "Hz"}}})},
    };
    const auto firstStage = rpc(*session, "edit", firstEdit, client, "lifecycle-disconnect-stage");
    REQUIRE(firstStage.contains("result"));
    const auto firstTransaction = firstStage.at("result").at("transaction_id").get<std::string>();
    REQUIRE(session->releaseClient(client.clientId).ok);
    CHECK(errorCode(rpc(*session, "edit", firstEdit, client,
                        "lifecycle-disconnect-idempotency-retry")) ==
          "IDEMPOTENCY_KEY_EXPIRED");
    const auto reconnectedCommit = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", firstTransaction}, {"expected_head", firstBase},
        {"idempotency_key", "lifecycle-disconnect-commit"},
    }, client, "lifecycle-disconnect-commit");
    REQUIRE(reconnectedCommit.contains("result"));
    const auto durableHead = session->state(client).headRevision;
    CHECK(durableHead != firstBase);

    const Json secondEdit = {
        {"branch", "main"}, {"base_revision", durableHead},
        {"idempotency_key", "lifecycle-revoke-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 10'000.0}, {"unit", "Hz"}}})},
    };
    const auto secondStage = rpc(*session, "edit", secondEdit, client, "lifecycle-revoke-stage");
    REQUIRE(secondStage.contains("result"));
    const auto secondTransaction = secondStage.at("result").at("transaction_id").get<std::string>();
    REQUIRE(session->revokeClient(client.clientId).ok);
    CHECK(provider->revokedClients == std::vector<std::string>{client.clientId});
    auto recovery = divisi::ClientContext::trustedStudio();
    recovery.clientId = "lifecycle-recovery";
    CHECK(errorCode(rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", secondTransaction}, {"expected_head", durableHead},
        {"idempotency_key", "lifecycle-revoke-commit"},
    }, recovery, "lifecycle-revoke-commit")) == "NOT_FOUND");
    CHECK(errorCode(rpc(*session, "edit", secondEdit, client, "lifecycle-revoked-retry")) ==
          "CLIENT_REVOKED");
    CHECK(session->state(recovery).headRevision == durableHead);
}

TEST_CASE("Session ordinary disconnect preserves full idempotency replay for the reconnect identity") {
    ScratchRepository scratch("session-disconnect-replay");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    auto client = divisi::ClientContext::trustedStudio();
    client.clientId = "disconnect-replay-client";
    const auto base = session->state(client).headRevision;
    const Json params = {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "disconnect-replay-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'000.0}, {"unit", "Hz"}}})},
    };
    const auto staged = rpc(*session, "edit", params, client, "disconnect-replay-stage");
    REQUIRE(staged.contains("result"));
    const auto transaction = staged.at("result").at("transaction_id").get<std::string>();
    auto [gesture, begun] = session->beginGesture(
        client, "main", {"demo.upper_saw.high_pass", "cutoff"}, 800.0);
    REQUIRE(begun.ok);

    REQUIRE(session->disconnectClient(client.clientId).ok);
    CHECK(session->changeGesture(client, gesture.value, 900.0).code == "NOT_FOUND");
    const auto replay = rpc(*session, "edit", params, client, "disconnect-replay-after-close");
    REQUIRE_MESSAGE(replay.contains("result"), replay.dump());
    CHECK(replay.at("result").at("transaction_id") == transaction);
    const auto committed = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", transaction}, {"expected_head", base},
        {"idempotency_key", "disconnect-replay-commit"},
    }, client, "disconnect-replay-commit-request");
    CHECK_MESSAGE(committed.contains("result"), committed.dump());
}

TEST_CASE("Session discard retires staged edit replay before reentrant gesture-cancel observers") {
    ScratchRepository scratch("session-discard-reentrant-replay");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    auto client = divisi::ClientContext::trustedStudio();
    client.clientId = "discard-reentrant-client";
    const auto base = session->state(client).headRevision;
    const Json editParams = {
        {"branch", "main"}, {"base_revision", base},
        {"idempotency_key", "discard-reentrant-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'000.0}, {"unit", "Hz"}}})},
    };
    const auto staged = rpc(*session, "edit", editParams, client, "discard-reentrant-stage");
    REQUIRE(staged.contains("result"));
    const auto originalTransaction = staged.at("result").at("transaction_id").get<std::string>();
    auto [gesture, begun] = session->beginGesture(
        client, "main", {"demo.upper_saw.high_pass", "cutoff"}, 800.0);
    REQUIRE(begun.ok);
    CHECK_FALSE(gesture.value.empty());

    bool sawCancellation = false;
    Json callbackReplay;
    const auto subscription = session->subscribe([&](const divisi::SessionEvent& event) {
        if (event.kind != divisi::SessionEventKind::gestureCancelled ||
            event.clientId != client.clientId) return;
        sawCancellation = true;
        callbackReplay = rpc(*session, "edit", editParams, client,
                             "discard-reentrant-edit-during-callback");
    });
    const auto discarded = session->discardClient(client.clientId);
    REQUIRE(discarded.ok);
    CHECK(sawCancellation);
    CHECK(errorCode(callbackReplay) == "IDEMPOTENCY_KEY_EXPIRED");

    const auto retried = rpc(*session, "edit", editParams, client, "discard-reentrant-edit-after");
    REQUIRE_MESSAGE(retried.contains("result"), retried.dump());
    CHECK(retried.at("result").at("transaction_id") != originalTransaction);
    CHECK_FALSE(retried.at("result").contains("transaction_consumed"));
    session->unsubscribe(subscription);
}

TEST_CASE("Session staged transactions enforce per-client and global count bounds without consuming denied replay keys") {
    ScratchRepository scratch("session-transaction-count-bounds");
    auto options = testOptions();
    options.maxStagedTransactionsPerClient = 2;
    options.maxStagedTransactions = 3;
    auto session = divisi::Session::createDemo(scratch.root, options);
    const auto base = session->state(divisi::ClientContext::trustedStudio()).headRevision;
    auto clientA = divisi::ClientContext::trustedStudio();
    clientA.clientId = "transaction-limit-a";
    auto clientB = divisi::ClientContext::trustedStudio();
    clientB.clientId = "transaction-limit-b";
    auto clientC = divisi::ClientContext::trustedStudio();
    clientC.clientId = "transaction-limit-c";
    const auto stage = [&](const divisi::ClientContext& client, std::string key, double value) {
        return rpc(*session, "edit", {
            {"branch", "main"}, {"base_revision", base}, {"idempotency_key", key},
            {"ops", Json::array({{{"op", "parameter.set"},
                {"target", "demo.chord_bus.filter/cutoff"}, {"value", value}, {"unit", "Hz"}}})},
        }, client, key + "-request");
    };

    const auto a1 = stage(clientA, "transaction-limit-a1", 8'000.0);
    const auto a2 = stage(clientA, "transaction-limit-a2", 8'100.0);
    REQUIRE(a1.contains("result"));
    REQUIRE(a2.contains("result"));
    const auto a3Params = Json{
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "transaction-limit-a3"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 8'200.0}, {"unit", "Hz"}}})},
    };
    CHECK(errorCode(stage(clientA, "transaction-limit-a3", 8'200.0)) ==
          "TRANSACTION_CAPACITY");

    const auto discardA1 = rpc(*session, "discard", {
        {"branch", "main"}, {"transaction_id", a1.at("result").at("transaction_id")},
        {"idempotency_key", "transaction-limit-discard-a1"},
    }, clientA, "transaction-limit-discard-a1");
    REQUIRE(discardA1.contains("result"));
    const auto discardedEditReplay = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "transaction-limit-a1"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 8'000.0}, {"unit", "Hz"}}})},
    }, clientA, "transaction-limit-discarded-edit-replay");
    CHECK(errorCode(discardedEditReplay) == "IDEMPOTENCY_KEY_EXPIRED");
    const auto retriedA3 = rpc(*session, "edit", a3Params, clientA, "transaction-limit-a3-retry");
    REQUIRE_MESSAGE(retriedA3.contains("result"), retriedA3.dump());

    const auto b1 = stage(clientB, "transaction-limit-b1", 8'300.0);
    REQUIRE(b1.contains("result"));
    const auto c1Params = Json{
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "transaction-limit-c1"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 8'400.0}, {"unit", "Hz"}}})},
    };
    CHECK(errorCode(stage(clientC, "transaction-limit-c1", 8'400.0)) ==
          "TRANSACTION_CAPACITY");

    const auto discardA2 = rpc(*session, "discard", {
        {"branch", "main"}, {"transaction_id", a2.at("result").at("transaction_id")},
        {"idempotency_key", "transaction-limit-discard-a2"},
    }, clientA, "transaction-limit-discard-a2");
    REQUIRE(discardA2.contains("result"));
    const auto retriedC1 = rpc(*session, "edit", c1Params, clientC,
                               "transaction-limit-c1-retry");
    CHECK_MESSAGE(retriedC1.contains("result"), retriedC1.dump());
}

TEST_CASE("Session staged transaction idle expiry retires replay but preserves pre-expiry reconnect") {
    ScratchRepository scratch("session-transaction-idle-expiry");
    auto now = std::chrono::steady_clock::time_point{};
    auto options = testOptions();
    options.transactionClock = [&now] { return now; };
    options.stagedTransactionIdleTtl = std::chrono::seconds(30);
    options.maxStagedTransactionsPerClient = 1;
    options.maxStagedTransactions = 1;
    auto session = divisi::Session::createDemo(scratch.root, options);
    auto client = divisi::ClientContext::trustedStudio();
    client.clientId = "transaction-idle-client";
    const auto firstBase = session->state(client).headRevision;
    const Json firstParams = {
        {"branch", "main"}, {"base_revision", firstBase},
        {"idempotency_key", "transaction-idle-resume-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 8'500.0}, {"unit", "Hz"}}})},
    };
    const auto firstStage = rpc(*session, "edit", firstParams, client, "transaction-idle-first-stage");
    REQUIRE(firstStage.contains("result"));
    const auto firstTransaction =
        firstStage.at("result").at("transaction_id").get<std::string>();
    REQUIRE(session->disconnectClient(client.clientId).ok);
    now += std::chrono::seconds(29);
    const auto resumedCommit = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", firstTransaction}, {"expected_head", firstBase},
        {"idempotency_key", "transaction-idle-resume-commit"},
    }, client, "transaction-idle-resumed-commit");
    CHECK_MESSAGE(resumedCommit.contains("result"), resumedCommit.dump());

    const auto secondBase = session->state(client).headRevision;
    const Json expiringParams = {
        {"branch", "main"}, {"base_revision", secondBase},
        {"idempotency_key", "transaction-idle-expire-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 8'600.0}, {"unit", "Hz"}}})},
    };
    const auto expiringStage = rpc(*session, "edit", expiringParams, client,
                                   "transaction-idle-expiring-stage");
    REQUIRE(expiringStage.contains("result"));
    const auto expiredTransaction =
        expiringStage.at("result").at("transaction_id").get<std::string>();
    const Json capacityProbeParams = {
        {"branch", "main"}, {"base_revision", secondBase},
        {"idempotency_key", "transaction-idle-capacity-probe"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 8'700.0}, {"unit", "Hz"}}})},
    };
    CHECK(errorCode(rpc(*session, "edit", capacityProbeParams, client,
                        "transaction-idle-capacity-probe")) == "TRANSACTION_CAPACITY");
    now += std::chrono::seconds(31);
    CHECK(errorCode(rpc(*session, "edit", expiringParams, client,
                        "transaction-idle-expired-edit-replay")) == "IDEMPOTENCY_KEY_EXPIRED");
    CHECK(errorCode(rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", expiredTransaction},
        {"expected_head", secondBase}, {"idempotency_key", "transaction-idle-expired-commit"},
    }, client, "transaction-idle-expired-commit")) == "NOT_FOUND");
    const auto capacityAfterExpiry = rpc(*session, "edit", capacityProbeParams, client,
                                         "transaction-idle-capacity-probe-retry");
    CHECK_MESSAGE(capacityAfterExpiry.contains("result"), capacityAfterExpiry.dump());
}

TEST_CASE("Session failed authorization does not consume a mutation idempotency key") {
    ScratchRepository scratch("session-idempotency-auth-retry");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    auto agent = candidateClient("idempotency-auth-retry-agent");
    const auto head = session->state(divisi::ClientContext::trustedStudio()).headRevision;
    const Json params = {
        {"branch", "main"}, {"base_revision", head}, {"idempotency_key", "auth-retry-key"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'000.0}, {"unit", "Hz"}}})},
    };
    const auto denied = rpc(*session, "edit", params, agent, "auth-retry-denied");
    CHECK(errorCode(denied) == "PERMISSION_DENIED");

    agent.permissions.insert(divisi::Permission::writeMain);
    agent.writableBranches = {"main"};
    const auto allowed = rpc(*session, "edit", params, agent, "auth-retry-allowed");
    CHECK_MESSAGE(allowed.contains("result"), allowed.dump());
}

TEST_CASE("Session gesture ownership detects automation and modulation writes to the same parameter") {
    ScratchRepository scratch("session-semantic-gesture");
    auto project = divisi::make_demo_project(divisi::DemoVariant::filter);
    device(project, "demo.chord_bus.filter").parameters["cutoff"] = 8'000.0;
    divisi::Automation lane;
    lane.id = "session.cutoff.automation";
    lane.target = {"demo.chord_bus.filter", "cutoff"};
    lane.points.push_back({divisi::MusicalTime{0, 1}, 8'000.0, {}});
    project.automation.push_back(std::move(lane));
    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    auto agent = candidateClient("semantic-agent");
    agent.permissions.insert(divisi::Permission::writeMain);
    agent.writableBranches = {"main"};
    const auto base = session->state(user).headRevision;
    auto [gesture, begun] = session->beginGesture(
        user, "main", {"demo.chord_bus.filter", "cutoff"}, 8'000.0);
    REQUIRE(begun.ok);

    const auto directWrite = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "semantic-direct"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'100.0}, {"unit", "Hz"}}})},
    }, agent, "semantic-direct");
    CHECK(errorCode(directWrite) == "HUMAN_OVERRIDE");

    const auto trustedDirectWrite = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "semantic-trusted-direct"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'150.0}, {"unit", "Hz"}}})},
    }, user, "semantic-trusted-direct");
    CHECK(errorCode(trustedDirectWrite) == "HUMAN_OVERRIDE");

    const auto automationWrite = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "semantic-automation"},
        {"ops", Json::array({{{"op", "automation.point.set"},
            {"automation_id", "session.cutoff.automation"}, {"at", 0}, {"value", 9'200.0},
            {"unit", "Hz"}}})},
    }, agent, "semantic-automation");
    CHECK(errorCode(automationWrite) == "HUMAN_OVERRIDE");

    const auto modulationWrite = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "semantic-modulation"},
        {"ops", Json::array({{{"op", "modulation.update"},
            {"id", "demo.mod.kick_to_chord_cutoff"}, {"fields", {{"depth", -2.0}}}}})},
    }, agent, "semantic-modulation");
    CHECK(errorCode(modulationWrite) == "HUMAN_OVERRIDE");
    CHECK(session->state(user).headRevision == base);
    CHECK(session->cancelGesture(user, gesture.value).ok);
}

TEST_CASE("Session stale semantic stages capture gesture generations and retire their edit replay") {
    ScratchRepository scratch("session-semantic-generation");
    auto project = divisi::make_demo_project(divisi::DemoVariant::filter);
    device(project, "demo.chord_bus.filter").parameters["cutoff"] = 8'000.0;
    divisi::Automation lane;
    lane.id = "session.cutoff.automation";
    lane.target = {"demo.chord_bus.filter", "cutoff"};
    lane.points.push_back({divisi::MusicalTime{0, 1}, 8'000.0, {}});
    project.automation.push_back(std::move(lane));
    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    auto agent = candidateClient("semantic-generation-agent");
    agent.permissions.insert(divisi::Permission::writeMain);
    agent.writableBranches = {"main"};
    const auto base = session->state(user).headRevision;
    const Json stageParams = {
        {"branch", "main"}, {"base_revision", base},
        {"idempotency_key", "semantic-staged-edit"},
        {"ops", Json::array({{{"op", "automation.point.set"},
            {"automation_id", "session.cutoff.automation"}, {"at", 0}, {"value", 9'500.0},
            {"unit", "Hz"}}})},
    };
    const auto stage = rpc(*session, "edit", stageParams, agent, "semantic-staged-edit");
    REQUIRE(stage.contains("result"));
    const auto transaction = stage.at("result").at("transaction_id").get<std::string>();
    auto [gesture, begun] = session->beginGesture(
        user, "main", {"demo.chord_bus.filter", "cutoff"}, 8'000.0);
    REQUIRE(begun.ok);
    const Json commitParams = {
        {"branch", "main"}, {"transaction_id", transaction}, {"expected_head", base},
        {"idempotency_key", "semantic-staged-commit"},
    };
    const auto blocked = rpc(*session, "commit", commitParams, agent, "semantic-staged-commit");
    CHECK(errorCode(blocked) == "HUMAN_OVERRIDE");
    const auto blockedReplay = rpc(*session, "commit", commitParams, agent,
                                   "semantic-staged-commit-replay");
    CHECK(errorCode(blockedReplay) == "HUMAN_OVERRIDE");
    CHECK(blockedReplay.at("error") == blocked.at("error"));
    CHECK(errorCode(rpc(*session, "edit", stageParams, agent, "semantic-stage-replay")) ==
          "IDEMPOTENCY_KEY_EXPIRED");
    CHECK(session->state(user).headRevision == base);
    CHECK(session->cancelGesture(user, gesture.value).ok);
}

TEST_CASE("Session no-op direct parameter stage captures its target generation") {
    ScratchRepository scratch("session-noop-direct-generation");
    auto project = divisi::make_demo_project(divisi::DemoVariant::filter);
    device(project, "demo.chord_bus.filter").parameters["cutoff"] = 8'000.0;
    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    auto agent = candidateClient("noop-generation-agent");
    agent.permissions.insert(divisi::Permission::writeMain);
    agent.writableBranches = {"main"};
    const auto base = session->state(user).headRevision;
    const Json stageParams = {
        {"branch", "main"}, {"base_revision", base},
        {"idempotency_key", "noop-direct-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 8'000.0}, {"unit", "Hz"}}})},
    };
    const auto stage = rpc(*session, "edit", stageParams, agent, "noop-direct-stage");
    REQUIRE(stage.contains("result"));
    const auto transaction = stage.at("result").at("transaction_id").get<std::string>();
    auto [gesture, begun] = session->beginGesture(
        user, "main", {"demo.chord_bus.filter", "cutoff"}, 8'000.0);
    REQUIRE(begun.ok);
    const auto blocked = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", transaction}, {"expected_head", base},
        {"idempotency_key", "noop-direct-commit"},
    }, agent, "noop-direct-commit");
    CHECK(errorCode(blocked) == "HUMAN_OVERRIDE");
    CHECK(session->state(user).headRevision == base);
    CHECK(session->cancelGesture(user, gesture.value).ok);
}


TEST_CASE("Session stale staged edit cannot replay after its base head advances") {
    ScratchRepository scratch("session-stale-replay");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    const Json stageParams = {
        {"branch", "main"}, {"base_revision", base},
        {"idempotency_key", "stale-stage-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'000.0}, {"unit", "Hz"}}})},
    };
    const auto staged = rpc(*session, "edit", stageParams, user, "stale-stage-edit");
    REQUIRE(staged.contains("result"));
    const auto transaction = staged.at("result").at("transaction_id").get<std::string>();
    REQUIRE(!commitEdit(*session, user, "main", base,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/resonance"},
            {"value", 1.2}, {"unit", "Q"}}}), "stale-stage-advance").empty());

    const auto staleCommit = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", transaction}, {"expected_head", base},
        {"idempotency_key", "stale-stage-commit"},
    }, user, "stale-stage-commit");
    CHECK(errorCode(staleCommit) == "STALE_REVISION");
    const auto staleCommitRetry = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", transaction}, {"expected_head", base},
        {"idempotency_key", "stale-stage-commit"},
    }, user, "stale-stage-commit-retry");
    CHECK(errorCode(staleCommitRetry) == "STALE_REVISION");
    CHECK(staleCommitRetry.at("error") == staleCommit.at("error"));
    CHECK(errorCode(rpc(*session, "edit", stageParams, user, "stale-stage-replay")) ==
          "IDEMPOTENCY_KEY_EXPIRED");
}

TEST_CASE("Session idempotency bounds replay memory and rejects expired keys without reapplying") {
    ScratchRepository scratch("session-idempotency-bound");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    for (std::size_t index = 0; index < 130; ++index) {
        const auto name = "bounded-branch-" + std::to_string(index);
        const auto key = "bounded-key-" + std::to_string(index);
        const auto created = rpc(*session, "branch", {
            {"name", name}, {"from_revision", base}, {"private", true},
            {"idempotency_key", key},
        }, user, key);
        REQUIRE(created.contains("result"));
    }
    const auto expired = rpc(*session, "branch", {
        {"name", "bounded-branch-0"}, {"from_revision", base}, {"private", true},
        {"idempotency_key", "bounded-key-0"},
    }, user, "bounded-expired-replay");
    CHECK(errorCode(expired) == "IDEMPOTENCY_KEY_EXPIRED");
    const auto expiredWithDifferentBody = rpc(*session, "branch", {
        {"name", "bounded-other-branch"}, {"from_revision", base}, {"private", true},
        {"idempotency_key", "bounded-key-0"},
    }, user, "bounded-expired-different-body");
    CHECK(errorCode(expiredWithDifferentBody) == "IDEMPOTENCY_KEY_REUSED");
    const auto cachedWithDifferentBody = rpc(*session, "branch", {
        {"name", "bounded-other-latest"}, {"from_revision", base}, {"private", true},
        {"idempotency_key", "bounded-key-129"},
    }, user, "bounded-cached-different-body");
    CHECK(errorCode(cachedWithDifferentBody) == "IDEMPOTENCY_KEY_REUSED");
    const auto nextMutation = rpc(*session, "branch", {
        {"name", "bounded-branch-after-eviction"}, {"from_revision", base}, {"private", true},
        {"idempotency_key", "bounded-key-after-eviction"},
    }, user, "bounded-next-mutation");
    CHECK(nextMutation.contains("result"));
}

TEST_CASE("Session bounds aggregate trusted replay across distinct trusted client IDs") {
    ScratchRepository scratch("session-trusted-idempotency-bound");
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto base = session->state(divisi::ClientContext::trustedStudio()).headRevision;
    Json firstParams;
    auto firstTrusted = divisi::ClientContext::trustedStudio();
    firstTrusted.clientId = "trusted-pool-client-0";
    for (std::size_t clientIndex = 0; clientIndex < 3; ++clientIndex) {
        auto trusted = divisi::ClientContext::trustedStudio();
        trusted.clientId = "trusted-pool-client-" + std::to_string(clientIndex);
        for (std::size_t entryIndex = 0; entryIndex < 128; ++entryIndex) {
            const auto name = "trusted-pool-branch-" + std::to_string(clientIndex) + "-" +
                              std::to_string(entryIndex);
            const auto key = "trusted-pool-key-" + std::to_string(clientIndex) + "-" +
                             std::to_string(entryIndex);
            const Json params = {
                {"name", name}, {"from_revision", base}, {"private", true},
                {"idempotency_key", key},
            };
            const auto created = rpc(*session, "branch", params, trusted, key);
            REQUIRE_MESSAGE(created.contains("result"), created.dump());
            if (clientIndex == 0 && entryIndex == 0) firstParams = params;
        }
    }
    const auto expired = rpc(*session, "branch", firstParams, firstTrusted,
                             "trusted-pool-expired");
    CHECK(errorCode(expired) == "IDEMPOTENCY_KEY_EXPIRED");

    divisi::ClientContext untrusted;
    untrusted.clientId = "untrusted-after-trusted-pool";
    untrusted.permissions = {divisi::Permission::readProject,
                             divisi::Permission::createBranch};
    untrusted.readableBranches = {"main"};
    const auto untrustedMutation = rpc(*session, "branch", {
        {"name", "untrusted-after-trusted-pool-branch"}, {"from_revision", base},
        {"private", true}, {"idempotency_key", "untrusted-after-trusted-pool-key"},
    }, untrusted, "untrusted-after-trusted-pool");
    CHECK(untrustedMutation.contains("result"));
}

TEST_CASE("Session media dispatch permits structured metrics but requires negotiated delivery") {
    ScratchRepository scratch("session-media-grants");
    auto provider = std::make_shared<RecordingObservationProvider>();
    auto options = testOptions();
    options.observations = provider;
    auto session = divisi::Session::createDemo(scratch.root, options);
    divisi::ClientContext reader;
    reader.clientId = "media-reader";
    reader.permissions = {divisi::Permission::readProject, divisi::Permission::observe};
    reader.readableBranches = {"main"};
    const auto base = session->state(divisi::ClientContext::trustedStudio()).headRevision;

    const auto metrics = rpc(*session, "analyze", {
        {"branch", "main"}, {"revision", base}, {"idempotency_key", "media-metrics-only"},
        {"outputs", Json::array({"metrics"})}, {"start_frame", 0}, {"end_frame", 4'800},
        {"sample_rate", 48'000}, {"signal", {{"kind", "master"}}},
    }, reader, "media-structured-metrics");
    CHECK(metrics.contains("result"));
    CHECK(provider->submitCount == 1);

    const auto audioDenied = rpc(*session, "listen", {
        {"branch", "main"}, {"revision", base}, {"signal", {{"kind", "master"}}},
        {"start_frame", 0}, {"duration_frames", 4'800},
    }, reader, "media-audio-denied");
    CHECK(errorCode(audioDenied) == "PERMISSION_DENIED");
    reader.imageMediaAllowed = true;
    const auto imageRepresentationDenied = rpc(*session, "observe", {
        {"branch", "main"}, {"revision", base}, {"view", "arrangement"},
    }, reader, "media-image-denied");
    CHECK(errorCode(imageRepresentationDenied) == "PERMISSION_DENIED");
    reader.audioMediaAllowed = true;
    const auto inlineDenied = rpc(*session, "media.chunk", {
        {"job_id", "recorded-job"}, {"artifact_id", "artifact-1"},
        {"offset", 0}, {"max_bytes", 128},
    }, reader, "media-inline-denied");
    CHECK(errorCode(inlineDenied) == "PERMISSION_DENIED");
    CHECK(provider->submitCount == 1);

    reader.inlineMediaAllowed = true;
    const auto imageAllowed = rpc(*session, "observe", {
        {"branch", "main"}, {"revision", base}, {"view", "arrangement"},
    }, reader, "media-image-allowed");
    CHECK(imageAllowed.contains("result"));
    const auto chunkAllowed = rpc(*session, "media.chunk", {
        {"job_id", "recorded-job"}, {"artifact_id", "artifact-1"},
        {"offset", 0}, {"max_bytes", 128},
    }, reader, "media-inline-allowed");
    CHECK(chunkAllowed.contains("result"));
}

TEST_CASE("Session gesture end publishes durable changes before transient handoff release") {
    ScratchRepository scratch("session-live-gesture-handoff");
    RecordingLiveSink live;
    auto options = testOptions();
    options.live = &live;
    auto project = divisi::make_demo_project();
    device(project, "demo.chord_bus.filter").parameters["cutoff"] = 8'000.0;
    auto session = divisi::Session::createNew(scratch.root, std::move(project), options);
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;

    auto [noOpGesture, noOpBegin] = session->beginGesture(
        user, "main", {"demo.chord_bus.filter", "cutoff"}, 8'000.0);
    REQUIRE(noOpBegin.ok);
    REQUIRE(session->endGesture(user, noOpGesture.value).ok);
    CHECK(session->state(user).headRevision == base);
    CHECK(live.gestureEndCount == 1);
    CHECK_FALSE(live.gestureEndAfterPublication);

    auto [changedGesture, changedBegin] = session->beginGesture(
        user, "main", {"demo.chord_bus.filter", "cutoff"}, 8'000.0);
    REQUIRE(changedBegin.ok);
    REQUIRE(session->changeGesture(user, changedGesture.value, 9'000.0).ok);
    REQUIRE(session->endGesture(user, changedGesture.value).ok);
    CHECK(session->state(user).headRevision != base);
    CHECK(live.gestureEndCount == 2);
    CHECK(live.gestureEndAfterPublication);
    CHECK(*divisi::findParameter(session->snapshot(user), {"demo.chord_bus.filter", "cutoff"}) ==
          doctest::Approx(9'000.0));
}
