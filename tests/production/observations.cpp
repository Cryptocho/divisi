#include <divisi/analysis.hpp>
#include <divisi/audition.hpp>
#include <divisi/delivery.hpp>
#include <divisi/demo.hpp>
#include <divisi/live.hpp>
#include <divisi/media.hpp>
#include <divisi/observation.hpp>
#include <divisi/session.hpp>

#include <cairo/cairo.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <numbers>
#include <span>
#include <stdexcept>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using divisi::Stereo;
using Json = nlohmann::json;
constexpr std::uint32_t kRate = 48'000;
constexpr std::uint64_t kWindowFrames = 48'000;
constexpr std::uint32_t kTapPreviewPoints = 512;
constexpr std::uint64_t kA06Seed = 0xA06'2026ULL;
constexpr std::uint64_t kA10Seed = 0xA10'2026ULL;
constexpr std::string_view kImpulseTrackId = "acceptance.impulse";
constexpr std::string_view kImpulseGainId = "acceptance.impulse_gain";
constexpr std::string_view kEnvelopeId = "demo.chord_bus.envelope";
constexpr std::string_view kEnvelopeProbe = "demo.chord_bus.envelope/out";
constexpr std::string_view kMasterId = divisi::kDemoMasterTrackId;

[[noreturn]] void fail(std::string message) { throw std::runtime_error(std::move(message)); }
void require(bool condition, std::string_view message) {
    if (!condition) fail(std::string(message));
}
void requireNear(double actual, double expected, double tolerance, std::string_view message) {
    if (!std::isfinite(actual) || std::abs(actual - expected) > tolerance) {
        fail(std::string(message) + ": expected " + std::to_string(expected) +
             ", got " + std::to_string(actual));
    }
}

struct Workspace {
    std::filesystem::path root;
    explicit Workspace(std::string_view name) {
        static std::atomic_uint64_t serial{};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = std::filesystem::current_path() / "build" / "MediaAcceptance" /
               (std::string(name) + "-" + std::to_string(stamp) + "-" +
                std::to_string(serial.fetch_add(1, std::memory_order_relaxed)));
        std::filesystem::create_directories(root);
    }
};

[[nodiscard]] std::vector<std::uint8_t> readBytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) fail("could not open artifact: " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::vector<std::uint8_t> decodeBase64(std::string_view encoded) {
    std::array<std::int16_t, 256> table{};
    table.fill(-1);
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (std::size_t i = 0; i < alphabet.size(); ++i)
        table[static_cast<unsigned char>(alphabet[i])] = static_cast<std::int16_t>(i);
    std::vector<std::uint8_t> bytes;
    bytes.reserve(encoded.size() * 3 / 4);
    std::uint32_t accumulator{};
    unsigned bits{};
    bool padding{};
    for (const unsigned char ch : encoded) {
        if (ch == '=') { padding = true; continue; }
        if (ch == '\r' || ch == '\n' || ch == ' ' || ch == '\t') continue;
        if (padding || table[ch] < 0) fail("media.chunk returned malformed base64");
        accumulator = (accumulator << 6U) | static_cast<std::uint32_t>(table[ch]);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes.push_back(static_cast<std::uint8_t>((accumulator >> bits) & 0xffU));
        }
    }
    return bytes;
}

struct ArtifactFile {
    std::filesystem::path path;
    std::vector<std::uint8_t> bytes;
};

[[nodiscard]] Json dispatch(divisi::Session& session, std::string_view method,
                            Json params, const divisi::ClientContext& client,
                            std::string requestId) {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(requestId)},
                             {"method", method}, {"params", std::move(params)}}, client);
}

[[nodiscard]] Json rpcResult(divisi::Session& session, std::string_view method,
                             Json params, const divisi::ClientContext& client,
                             std::string requestId) {
    const Json response = dispatch(session, method, std::move(params), client, std::move(requestId));
    if (response.contains("error")) fail(std::string(method) + " RPC failed: " + response.dump());
    if (!response.contains("result") || !response.at("result").is_object())
        fail(std::string(method) + " returned no object result: " + response.dump());
    const Json result = response.at("result");
    if (result.contains("error")) fail(std::string(method) + " rejected: " + result.dump());
    return result;
}

[[nodiscard]] Json waitForJob(divisi::Session& session, const divisi::ClientContext& client,
                              std::string_view jobId, std::string_view label) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        const Json status = rpcResult(session, "observation.status",
            {{"observation_id", jobId}}, client, std::string(label) + "-status");
        const std::string state = status.value("state", "failed");
        if (state == "completed") {
            const Json fetched = rpcResult(session, "observation.get",
                {{"observation_id", jobId}}, client, std::string(label) + "-get");
            require(fetched.value("observation_id", std::string{}) == jobId,
                    "get returned a different observation identity");
            return fetched.at("result");
        }
        if (state == "failed" || state == "cancelled")
            fail(std::string(label) + " job ended in " + state + ": " + status.dump());
        if (std::chrono::steady_clock::now() >= deadline)
            fail(std::string(label) + " job exceeded its 30-second deadline");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

[[nodiscard]] Json submitJob(divisi::Session& session, std::string_view method, Json params,
                             const divisi::ClientContext& client, std::string_view label) {
    params["idempotency_key"] = std::string(label) + "-idempotency";
    Json accepted = rpcResult(session, method, std::move(params), client, std::string(label) + "-submit");
    require(accepted.value("accepted", false),
            std::string(label) + " was not accepted: " + accepted.dump());
    require(accepted.contains("job_id") && accepted.contains("observation_id"),
            std::string(label) + " did not return a job identity");
    require(accepted.at("job_id") == accepted.at("observation_id"),
            std::string(label) + " has divergent job and observation identities");
    return accepted;
}

[[nodiscard]] ArtifactFile fetchArtifact(divisi::Session& session,
                                         const divisi::ClientContext& client,
                                         std::string_view jobId, const Json& descriptor,
                                         const std::filesystem::path& path,
                                         std::string_view label) {
    require(descriptor.is_object() && descriptor.contains("artifact_id") &&
            descriptor.contains("bytes") && descriptor.contains("sha256"),
            std::string(label) + " artifact descriptor is incomplete");
    const std::string artifactId = descriptor.at("artifact_id").get<std::string>();
    const std::uint64_t total = descriptor.at("bytes").get<std::uint64_t>();
    const std::string expectedHash = descriptor.at("sha256").get<std::string>();
    require(!artifactId.empty() && !expectedHash.empty(),
            std::string(label) + " artifact identity/hash is empty");
    std::vector<std::uint8_t> complete;
    complete.reserve(static_cast<std::size_t>(total));
    std::uint64_t offset{};
    while (offset < total) {
        const Json chunk = rpcResult(session, "media.chunk",
            {{"job_id", jobId}, {"artifact_id", artifactId}, {"offset", offset},
             {"max_bytes", 262'144}}, client,
            std::string(label) + "-chunk-" + std::to_string(offset));
        require(chunk.value("job_id", std::string{}) == jobId &&
                chunk.value("artifact_id", std::string{}) == artifactId,
                std::string(label) + " chunk identity does not match its job/artifact");
        require(chunk.value("offset", std::numeric_limits<std::uint64_t>::max()) == offset,
                std::string(label) + " chunk offset is not contiguous");
        require(chunk.value("sha256", std::string{}) == expectedHash,
                std::string(label) + " chunk SHA differs from the descriptor");
        require(chunk.value("total_bytes", std::numeric_limits<std::uint64_t>::max()) == total,
                std::string(label) + " chunk reports a different artifact length");
        auto bytes = decodeBase64(chunk.at("data_base64").get<std::string>());
        require(bytes.size() == chunk.at("chunk_bytes").get<std::size_t>() && !bytes.empty(),
                std::string(label) + " chunk byte count is invalid");
        complete.insert(complete.end(), bytes.begin(), bytes.end());
        const auto next = chunk.at("next_offset").get<std::uint64_t>();
        require(next == offset + bytes.size() && next <= total,
                std::string(label) + " chunk has a non-contiguous next offset");
        offset = next;
        require(chunk.value("done", false) == (offset == total),
                std::string(label) + " chunk completion flag is inconsistent");
    }
    require(complete.size() == total, std::string(label) + " artifact length differs from descriptor");
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(complete.data()),
                 static_cast<std::streamsize>(complete.size()));
    if (!output) fail(std::string(label) + " artifact could not be materialized below build/MediaAcceptance");
    return {path, std::move(complete)};
}

[[nodiscard]] const Json& viewByName(const Json& result, std::string_view view) {
    require(result.contains("views") && result.at("views").is_array(), "analyze omitted views");
    const auto it = std::find_if(result.at("views").begin(), result.at("views").end(),
        [&](const Json& item) { return item.value("view", std::string{}) == view; });
    if (it == result.at("views").end()) fail("analyze omitted requested view " + std::string(view));
    return *it;
}

[[nodiscard]] const Json& tapById(const Json& result, std::string_view id) {
    require(result.contains("taps") && result.at("taps").is_array(), "analyze omitted offline taps");
    const auto it = std::find_if(result.at("taps").begin(), result.at("taps").end(),
        [&](const Json& item) { return item.value("probe_id", std::string{}) == id; });
    if (it == result.at("taps").end()) fail("analyze omitted exact offline probe " + std::string(id));
    return *it;
}

cairo_status_t readPng(void* context, unsigned char* output, unsigned size) {
    auto& remaining = *static_cast<std::span<const std::uint8_t>*>(context);
    if (size > remaining.size()) return CAIRO_STATUS_READ_ERROR;
    std::copy_n(remaining.begin(), size, output);
    remaining = remaining.subspan(size);
    return CAIRO_STATUS_SUCCESS;
}

class PngPixels {
public:
    PngPixels(std::span<const std::uint8_t> bytes, std::uint32_t expectedWidth,
              std::uint32_t expectedHeight) {
        auto remaining = bytes;
        surface_.reset(cairo_image_surface_create_from_png_stream(readPng, &remaining));
        require(cairo_surface_status(surface_.get()) == CAIRO_STATUS_SUCCESS,
                "Cairo could not decode provider PNG bytes");
        require(cairo_image_surface_get_width(surface_.get()) == static_cast<int>(expectedWidth) &&
                cairo_image_surface_get_height(surface_.get()) == static_cast<int>(expectedHeight),
                "provider PNG dimensions differ from its descriptor");
        cairo_surface_flush(surface_.get());
    }
    [[nodiscard]] std::uint32_t at(int x, int y) const {
        if (x < 0 || y < 0 || x >= cairo_image_surface_get_width(surface_.get()) ||
            y >= cairo_image_surface_get_height(surface_.get())) fail("PNG sample coordinate is out of bounds");
        const auto* row = cairo_image_surface_get_data(surface_.get()) +
                          y * cairo_image_surface_get_stride(surface_.get());
        return reinterpret_cast<const std::uint32_t*>(row)[x] & 0x00ffffffU;
    }
private:
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface_{nullptr, cairo_surface_destroy};
};

[[nodiscard]] divisi::Project acceptanceProject(double audioFaderDb) {
    divisi::Project project = divisi::make_demo_project(divisi::DemoVariant::dry, false);
    for (auto& track : project.tracks) {
        ++track.order;
        if (track.id != kMasterId && track.id != divisi::kDemoChordBusTrackId)
            track.enabled = false;
    }
    auto envelope = std::find_if(project.devices.begin(), project.devices.end(), [](const auto& device) {
        return device.id == kEnvelopeId;
    });
    require(envelope != project.devices.end(), "demo project lacks the real envelope follower device");
    const std::string envelopeDeviceId = envelope->id;
    envelope->sidechainTrackId = std::string(kImpulseTrackId);
    envelope->sidechainPreFader = true;

    auto chordBus = std::find_if(project.tracks.begin(), project.tracks.end(), [](const auto& track) {
        return track.id == divisi::kDemoChordBusTrackId;
    });
    require(chordBus != project.tracks.end(), "demo project lacks the chord bus for envelope routing");
    chordBus->deviceIds = {envelopeDeviceId};
    chordBus->sends.clear();
    chordBus->faderDb = 0.0;
    std::erase_if(project.devices, [](const auto& device) {
        return device.id == "demo.chord_bus.filter" || device.id == "demo.chord_bus.gain";
    });

    divisi::Track audio;
    audio.id = kImpulseTrackId;
    audio.name = "off-grid impulse / reference tone";
    audio.kind = divisi::TrackKind::audio;
    audio.order = 0; // Keep the tested node inside the compact device-chain view.
    audio.outputId = std::string(divisi::kDemoChordBusTrackId);
    audio.deviceIds = {std::string(kImpulseGainId)};
    audio.faderDb = audioFaderDb;
    project.tracks.push_back(std::move(audio));

    divisi::Device gain;
    gain.id = kImpulseGainId;
    gain.kind = "gain";
    gain.parameters = {{"gain_db", 0.0}};
    project.devices.push_back(std::move(gain));
    return project;
}

[[nodiscard]] std::vector<Stereo> makeImpulseTone() {
    std::vector<Stereo> samples(static_cast<std::size_t>(kWindowFrames));
    for (std::size_t frame = 0; frame < samples.size(); ++frame) {
        const float left = 0.24F * static_cast<float>(std::sin(
            2.0 * std::numbers::pi * 997.0 * static_cast<double>(frame) / kRate));
        samples[frame] = {left, left * -0.72F};
    }
    // This sample is itself one of the deterministic 512-point taps, but lies
    // 23 frames after an eighth-note grid point at 120 BPM.
    constexpr std::uint64_t previewOrdinal = 128;
    constexpr std::uint64_t impulseFrame = previewOrdinal * (kWindowFrames - 1) /
                                           (kTapPreviewPoints - 1);
    static_assert(impulseFrame == 12'023);
    samples[static_cast<std::size_t>(impulseFrame)] = {0.8F, -0.5F};
    return samples;
}

[[nodiscard]] divisi::SessionResult importAudio(divisi::Session& session,
                                                 const divisi::ClientContext& user,
                                                 const std::filesystem::path& wavPath,
                                                 std::size_t frameCount) {
    divisi::AudioClipImportRequest request;
    request.sourcePath = wavPath;
    request.branch = "main";
    request.expectedHead = session.state(user).headRevision;
    request.trackId = std::string(kImpulseTrackId);
    request.start = {0, 1};
    request.sourceEndFrame = frameCount;
    request.label = "Acceptance sample asset";
    const auto imported = session.importAudioClip(user, request);
    require(imported.ok, "Session could not import the deterministic audio asset: " + imported.message);
    require(imported.trackId == kImpulseTrackId && !imported.assetId.empty(),
            "Session import did not bind the test track and managed project asset");
    return imported;
}

[[nodiscard]] std::string commitFader(divisi::Session& session,
                                      const divisi::ClientContext& user,
                                      std::string_view branch,
                                      std::string_view baseRevision,
                                      double faderDb,
                                      std::string_view key) {
    const Json staged = rpcResult(session, "edit", {
        {"branch", std::string(branch)}, {"base_revision", std::string(baseRevision)},
        {"idempotency_key", std::string(key) + "-edit"}, {"label", std::string(key)},
        {"ops", Json::array({{{"op", "track.update"}, {"track_id", std::string(kImpulseTrackId)},
                              {"fields", {{"fader_db", faderDb}}}}})},
    }, user, std::string(key) + "-edit-request");
    const std::string transaction = staged.at("transaction_id").get<std::string>();
    const Json committed = rpcResult(session, "commit", {
        {"branch", std::string(branch)}, {"transaction_id", transaction}, {"expected_head", std::string(baseRevision)},
        {"idempotency_key", std::string(key) + "-commit"},
    }, user, std::string(key) + "-commit-request");
    return committed.at("revision").get<std::string>();
}

void createBranch(divisi::Session& session, const divisi::ClientContext& user,
                  std::string_view name, std::string_view fromRevision) {
    const Json result = rpcResult(session, "branch", {
        {"name", std::string(name)}, {"from_revision", std::string(fromRevision)}, {"private", false},
        {"idempotency_key", "branch-" + std::string(name)},
    }, user, "branch-" + std::string(name) + "-request");
    require(result.value("branch", std::string{}) == std::string(name), "Session created an unexpected compare branch");
}

[[nodiscard]] std::string addAssetSession(divisi::Session& session,
                                           const divisi::ClientContext& user,
                                           const std::filesystem::path& sourcePath,
                                           std::span<const Stereo> samples) {
    const auto written = divisi::write_wav(sourcePath, samples, kRate, divisi::WavEncoding::float32);
    require(written.has_value(), "could not write deterministic float32 WAV source");
    const auto imported = importAudio(session, user, sourcePath, samples.size());
    const auto snapshot = session.snapshot(user, "main", imported.revisionId);
    const auto decoded = divisi::load_project_assets(snapshot, session.projectRoot());
    require(decoded.has_value(), "could not decode the Session-managed project asset");
    const auto asset = decoded->find(imported.assetId);
    require(asset != decoded->end() && asset->second.sampleRate == kRate &&
            asset->second.samples.size() == samples.size(), "Session-managed WAV metadata changed during import");
    return imported.revisionId;
}

[[nodiscard]] std::vector<Stereo> decodeWav(const std::filesystem::path& path,
                                             std::uint64_t expectedFrames) {
    const auto decoded = divisi::decode_audio_file(path);
    require(decoded.has_value(), "provider artifact is not a decodable WAV");
    require(decoded->sampleRate == kRate && decoded->samples.size() == expectedFrames,
            "provider WAV sample rate/frame count does not match the selected window");
    return decoded->samples;
}


void runA06(const std::filesystem::path& workspaceRoot) {
    const auto repositoryRoot = workspaceRoot / "a06-project.divisi";
    const auto sourcePath = workspaceRoot / "a06-impulse.wav";
    auto provider = std::make_shared<divisi::IndependentObservationProvider>();
    divisi::LiveRuntime live;
    divisi::SessionOptions options;
    options.observations = provider;
    options.live = &live;
    auto session = divisi::Session::createNew(repositoryRoot, acceptanceProject(0.0), options);
    require(session != nullptr, "could not create A06 Session");
    const auto user = divisi::ClientContext::trustedStudio();
    const auto samples = makeImpulseTone();
    const std::string sourceRevision = addAssetSession(*session, user, sourcePath, samples);
    constexpr std::uint64_t startFrame = 0;
    constexpr std::uint64_t endFrame = kWindowFrames;
    constexpr std::uint64_t impulseFrame = 12'023;
    const auto snapshot = session->snapshot(user, "main", sourceRevision);
    const auto loaded = divisi::load_project_assets(snapshot, session->projectRoot());
    require(loaded.has_value(), "could not load the immutable A06 asset snapshot");
    const auto importedClip = std::find_if(snapshot.clips.begin(), snapshot.clips.end(), [](const auto& clip) {
        return clip.trackId == kImpulseTrackId && !clip.assetId.empty();
    });
    require(importedClip != snapshot.clips.end(), "A06 imported audio clip is absent from its committed snapshot");
    const auto asset = loaded->find(importedClip->assetId);
    require(asset != loaded->end(), "A06 committed asset is absent from the decoded snapshot");
    require(asset->second.sampleRate == kRate && asset->second.samples.size() == kWindowFrames,
            "A06 committed project asset has unexpected native metadata");
    requireNear(asset->second.samples[impulseFrame].l, 0.8, 1e-7, "decoded project WAV impulse left sample");
    requireNear(asset->second.samples[impulseFrame].r, -0.5, 1e-7, "decoded project WAV impulse right sample");
    requireNear(std::max(std::abs(asset->second.samples[impulseFrame].l),
                         std::abs(asset->second.samples[impulseFrame].r)),
                0.8, 1e-7, "decoded project WAV impulse peak");
    require(impulseFrame % 12'000 != 0, "fixture impulse accidentally landed on the beat grid");

    const Json accepted = submitJob(*session, "analyze", {
        {"branch", "main"}, {"revision", sourceRevision},
        {"start_frame", startFrame}, {"end_frame", endFrame},
        {"signal", {{"kind", "master"}}}, {"channel", "stereo"}, {"sample_rate", kRate},
        {"format", "float32"},
        {"outputs", Json::array({"audio", "metrics", "routing", "envelope"})},
        {"views", Json::array({"waveform", "device_chain"})},
        {"taps", Json::array({std::string(kImpulseGainId) + "/in",
                               std::string(kImpulseGainId) + "/out",
                               std::string(kEnvelopeProbe)})},
        {"tap_preview_points", kTapPreviewPoints},
        {"analysis", {{"level_window_ms", 100}}},
        {"width", 960}, {"height", 540}, {"seed", kA06Seed},
    }, user, "a06-full-window");
    const std::string jobId = accepted.at("observation_id").get<std::string>();

    // The job is already accepted with a pinned immutable revision. Commit an
    // edit before fetching it; all artifacts and measures must still describe sourceRevision.
    const std::string changedRevision = commitFader(*session, user, "main", sourceRevision,
                                                    -6.0, "a06-change-after-submit");
    require(changedRevision != sourceRevision && session->state(user).headRevision == changedRevision,
            "A06 project edit after submission did not advance the Session head");
    Json result = waitForJob(*session, user, jobId, "a06-full-window");
    require(result.value("revision", std::string{}) == sourceRevision &&
            result.value("branch", std::string{}) == "main" &&
            result.value("signal_point", std::string{}) == "master" &&
            result.value("sample_rate", 0U) == kRate && result.value("seed", 0ULL) == kA06Seed &&
            result.value("frame_start", std::numeric_limits<std::uint64_t>::max()) == startFrame &&
            result.value("frame_end", std::numeric_limits<std::uint64_t>::max()) == endFrame &&
            result.value("frame_count", std::numeric_limits<std::uint64_t>::max()) == kWindowFrames,
            "A06 modalities do not share the pinned revision/rate/window/signal provenance");
    require(result.value("heard", true) == false, "offline render incorrectly claims that it was heard");
    require(result.at("outputs").contains("routing") && result.at("outputs").contains("envelope"),
            "A06 omitted the requested routing or envelope modality");

    const auto audioDescriptor = result.at("artifacts").at(0);
    require(audioDescriptor.value("mime_type", std::string{}) == "audio/wav" &&
            audioDescriptor.value("frame_start", std::numeric_limits<std::uint64_t>::max()) == startFrame &&
            audioDescriptor.value("frame_end", std::numeric_limits<std::uint64_t>::max()) == endFrame,
            "A06 audio artifact does not represent the selected half-open window");
    const auto audioFile = fetchArtifact(*session, user, jobId, audioDescriptor,
                                         workspaceRoot / "a06-artifacts" / "master.wav", "A06 audio");
    const auto rendered = decodeWav(audioFile.path, kWindowFrames);
    requireNear(rendered[impulseFrame].l, 0.8, 1e-5, "A06 rendered off-grid sample left channel");
    requireNear(rendered[impulseFrame].r, -0.5, 1e-5, "A06 rendered off-grid sample right channel");
    double wavPeak{};
    for (const auto& sample : rendered)
        wavPeak = std::max(wavPeak, std::max(std::abs(static_cast<double>(sample.l)),
                                             std::abs(static_cast<double>(sample.r))));
    requireNear(wavPeak, 0.8, 1e-5, "A06 decoded render peak");
    requireNear(result.at("metrics").at("peak").get<double>(), wavPeak, 1e-5,
                "A06 sample-peak analysis versus decoded WAV");

    const Json& levels = result.at("metrics").at("levels");
    require(levels.is_array() && levels.size() >= 5, "A06 omitted bounded measurement bins");
    const auto level = std::find_if(levels.begin(), levels.end(), [&](const Json& point) {
        return point.at("start_frame").get<std::uint64_t>() <= impulseFrame &&
               impulseFrame < point.at("end_frame").get<std::uint64_t>();
    });
    require(level != levels.end(), "A06 level bins do not cover the off-grid impulse");
    requireNear(level->at("peak_dbfs").get<double>(), 20.0 * std::log10(0.8), 0.08,
                "A06 impulse level-bin peak");
    for (const auto& point : levels)
        require(point.at("start_frame").get<std::uint64_t>() >= startFrame &&
                point.at("end_frame").get<std::uint64_t>() <= endFrame,
                "A06 measurement bin escaped the selected [start,end) window");

    const Json& routing = result.at("outputs").at("routing");
    require(routing.contains("nodes") && routing.at("nodes").is_array() &&
            routing.contains("edges") && routing.at("edges").is_array(),
            "A06 routing output omitted nodes/edges");
    require(std::any_of(routing.at("nodes").begin(), routing.at("nodes").end(), [](const Json& node) {
                return node.value("id", std::string{}) == kImpulseTrackId;
            }), "A06 routing graph omitted the actual imported-audio track");
    const auto hasAudioEdge = [&](std::string_view from, std::string_view to) {
        return std::any_of(routing.at("edges").begin(), routing.at("edges").end(), [&](const Json& edge) {
            return edge.value("from_id", std::string{}) == from &&
                   edge.value("to_id", std::string{}) == to &&
                   edge.value("kind", std::string{}) == "audio";
        });
    };
    require(hasAudioEdge(kImpulseTrackId, kImpulseGainId) &&
            hasAudioEdge(kImpulseGainId, divisi::kDemoChordBusTrackId) &&
            hasAudioEdge(kEnvelopeId, kMasterId),
            "A06 routing graph omitted the actual impulse -> gain -> envelope-bus -> master path");
    const Json& envelopeOutput = result.at("outputs").at("envelope");
    require(envelopeOutput.contains("probes") && envelopeOutput.at("probes").is_array(),
            "A06 scalar envelope series is missing");
    const auto envelopeIt = std::find_if(envelopeOutput.at("probes").begin(), envelopeOutput.at("probes").end(),
        [](const Json& item) { return item.value("probe_id", std::string{}) == kEnvelopeProbe; });
    require(envelopeIt != envelopeOutput.at("probes").end(),
            "A06 envelope output omitted the exact requested sidechain probe");
    const Json& envelope = *envelopeIt;
    require(envelope.value("unit", std::string{}) == "normalized" &&
            envelope.contains("points") && envelope.at("points").is_array() &&
            !envelope.at("points").empty(), "A06 scalar envelope points are missing");
    double envelopePeak{};
    for (const auto& point : envelope.at("points")) {
        const auto frame = point.at("frame").get<std::uint64_t>();
        require(frame >= startFrame && frame < endFrame, "A06 envelope point escaped its window");
        envelopePeak = std::max(envelopePeak, point.at("value").get<double>());
    }
    require(envelopePeak > 0.0, "A06 envelope follower did not measure the imported impulse");

    // The exact probe sample at the known transient is independently checked
    // against both decoded managed source PCM and the result's shared-window WAV.
    for (const std::string suffix : {"/in", "/out"}) {
        const Json& tap = tapById(result, std::string(kImpulseGainId) + suffix);
        require(tap.value("sample_rate", 0U) == kRate &&
                tap.value("frame_start", std::numeric_limits<std::uint64_t>::max()) == startFrame &&
                tap.value("frame_end", std::numeric_limits<std::uint64_t>::max()) == endFrame,
                "A06 exact offline tap provenance differs from the audio window");
        const auto& previews = tap.at("sample_preview");
        const auto exact = std::find_if(previews.begin(), previews.end(), [&](const Json& sample) {
            return sample.at("timeline_frame").get<std::uint64_t>() == impulseFrame;
        });
        require(exact != previews.end(), "A06 exact tap preview omitted the chosen preview-aligned impulse sample");
        requireNear(exact->at("value").at(0).get<double>(), asset->second.samples[impulseFrame].l, 1e-7,
                    "A06 exact device probe versus decoded source left sample");
        requireNear(exact->at("value").at(1).get<double>(), asset->second.samples[impulseFrame].r, 1e-7,
                    "A06 exact device probe versus decoded source right sample");
        requireNear(exact->at("value").at(0).get<double>(), rendered[impulseFrame].l, 1e-5,
                    "A06 device probe versus rendered audio left sample");
        requireNear(exact->at("value").at(1).get<double>(), rendered[impulseFrame].r, 1e-5,
                    "A06 device probe versus rendered audio right sample");
    }
    const Json& envelopeTap = tapById(result, kEnvelopeProbe);
    require(envelopeTap.value("kind", std::string{}) == "scalar" &&
            envelopeTap.value("frame_start", std::numeric_limits<std::uint64_t>::max()) == startFrame &&
            envelopeTap.value("frame_end", std::numeric_limits<std::uint64_t>::max()) == endFrame,
            "A06 envelope tap is not an exact scalar probe on the common window");

    const Json& waveformView = viewByName(result, "waveform");
    require(waveformView.value("mime_type", std::string{}) == "image/png" &&
            waveformView.contains("coordinate_transform") && waveformView.contains("hotspots"),
            "A06 waveform PNG omitted coordinate transform/hotspots metadata");
    const auto imageFile = fetchArtifact(*session, user, jobId, waveformView,
                                         workspaceRoot / "a06-artifacts" / "waveform.png", "A06 waveform PNG");
    const PngPixels pixels(imageFile.bytes, waveformView.at("width").get<std::uint32_t>(),
                           waveformView.at("height").get<std::uint32_t>());
    const Json& transform = waveformView.at("coordinate_transform");
    require(transform.value("frame_start", std::numeric_limits<std::uint64_t>::max()) == startFrame &&
            transform.value("frame_end", std::numeric_limits<std::uint64_t>::max()) == endFrame,
            "A06 waveform coordinate transform uses a different frame interval");
    const Json& leftLane = transform.at("lanes").at(0);
    require(leftLane.at("peak_frame").get<std::uint64_t>() == impulseFrame,
            "A06 waveform transform does not point at the actual off-grid impulse");
    const int x = static_cast<int>(std::floor(transform.at("x_origin").get<double>() +
        (impulseFrame - startFrame) * transform.at("pixels_per_frame").get<double>()));
    const int y = static_cast<int>(std::round(leftLane.at("y_origin").get<double>() +
        rendered[impulseFrame].l * leftLane.at("pixels_per_fs").get<double>()));
    require(pixels.at(x, y) == 0x78d8c5U,
            "A06 PNG pixel at the transformed off-grid impulse is not the waveform transient color");
    require(pixels.at(x - 1, y) != 0x78d8c5U && pixels.at(x + 1, y) != 0x78d8c5U,
            "A06 PNG waveform mapped the transient to an adjacent time column");
    const Json& chainView = viewByName(result, "device_chain");
    require(chainView.contains("hotspots") && chainView.at("hotspots").is_array() &&
            std::any_of(chainView.at("hotspots").begin(), chainView.at("hotspots").end(), [](const Json& hot) {
                return hot.value("device_id", std::string{}) == kImpulseGainId &&
                       hot.value("track_id", std::string{}) == kImpulseTrackId;
            }), "A06 device-chain hotspot failed to identify the actual gain node/track");

    // Device pre/post capture is optional only when the renderer explicitly says
    // that a stage is unavailable; accepted stages must both contain audio.
    std::array<bool, 2> deviceStages{};
    const std::array<std::string_view, 2> stages{"before", "after"};
    for (std::size_t i = 0; i < stages.size(); ++i) {
        const std::string label = "a06-device-" + std::string(stages[i]);
        const Json stageResponse = dispatch(*session, "analyze", {
            {"idempotency_key", label + "-idempotency"},
            {"branch", "main"}, {"revision", sourceRevision},
            {"start_frame", startFrame}, {"end_frame", endFrame},
            {"signal", {{"kind", "device"}, {"device_id", std::string(kImpulseGainId)},
                        {"stage", std::string(stages[i])}, {"solo", false}}},
            {"sample_rate", kRate}, {"outputs", Json::array({"audio", "metrics"})},
        }, user, label + "-submit");
        if (stageResponse.contains("error")) {
            const Json error = stageResponse.at("error");
            const std::string code = error.value("data", Json::object()).value("code", std::string{});
            if (code == "UNSUPPORTED_TAP" || code == "CAPABILITY_MISSING") continue;
            fail(label + " was rejected unexpectedly: " + stageResponse.dump());
        }
        require(stageResponse.contains("result"), label + " response has no result object");
        const Json stageSubmit = stageResponse.at("result");
        if (stageSubmit.contains("error") || !stageSubmit.value("accepted", false)) {
            const Json error = stageSubmit.value("error", Json::object());
            const std::string code = error.value("code", stageSubmit.value("code", std::string{}));
            if (code == "UNSUPPORTED_TAP" || code == "CAPABILITY_MISSING") continue;
            fail(label + " was rejected unexpectedly: " + stageSubmit.dump());
        }
        deviceStages[i] = true;
        const std::string stageJob = stageSubmit.at("observation_id").get<std::string>();
        const Json stageResult = waitForJob(*session, user, stageJob, label);
        const auto stageFile = fetchArtifact(*session, user, stageJob,
            stageResult.at("artifacts").at(0), workspaceRoot / "a06-artifacts" /
                (std::string(stages[i]) + ".wav"), label + " WAV");
        const auto stagePcm = decodeWav(stageFile.path, kWindowFrames);
        const double stagePeak = std::max(std::abs(stagePcm[impulseFrame].l),
                                          std::abs(stagePcm[impulseFrame].r));
        require(stagePeak > 0.1, label + " returned silent device-side PCM despite the impulse");
        requireNear(stagePcm[impulseFrame].l, 0.8, 1e-5, label + " impulse sample");
    }

    // Re-read artifacts through the same authorized job after a project edit.
    // The result JSON and actual bytes must remain pinned to the original revision.
    const Json reFetched = rpcResult(*session, "observation.get", {{"observation_id", jobId}},
                                     user, "a06-refetch-pinned").at("result");
    require(reFetched == result, "A06 result changed after a later project commit");
    const auto audioAgain = fetchArtifact(*session, user, jobId, audioDescriptor,
                                         workspaceRoot / "a06-artifacts" / "master-after-edit.wav",
                                         "A06 pinned audio after edit");
    const auto imageAgain = fetchArtifact(*session, user, jobId, waveformView,
                                         workspaceRoot / "a06-artifacts" / "waveform-after-edit.png",
                                         "A06 pinned waveform after edit");
    require(audioAgain.bytes == audioFile.bytes && imageAgain.bytes == imageFile.bytes,
            "A06 old WAV/PNG bytes changed when the current project was edited");
    std::cout << "A06 passed: revision " << sourceRevision << " pinned after " << changedRevision
              << "; impulse frame " << impulseFrame << ", WAV peak " << wavPeak
              << ", device stages=" << (deviceStages[0] ? "before" : "before-unavailable")
              << "/" << (deviceStages[1] ? "after" : "after-unavailable") << '\n';
}

[[nodiscard]] std::filesystem::path exportMix(divisi::Session& session,
                                               const divisi::ClientContext& user,
                                               std::string_view branch,
                                               std::string_view revision,
                                               const std::filesystem::path& exportParent,
                                               std::string_view name) {
    const auto project = session.snapshot(user, branch, revision);
    divisi::ExportPlan plan;
    plan.startFrame = 0;
    plan.endFrame = kWindowFrames;
    plan.sampleRate = kRate;
    plan.seed = kA10Seed;
    plan.blockFrames = 128;
    plan.destination = exportParent / std::string(name);
    plan.groupName = std::string(name);
    plan.tail = {};
    const auto exported = divisi::export_snapshot(project, session.projectRoot(), plan);
    require(exported.has_value(), "delivery export failed: " +
            (exported.has_value() ? std::string{} : exported.error().message));
    require(exported->manifest.revisionId == revision && exported->manifest.startFrame == 0 &&
            exported->manifest.endFrame == kWindowFrames && exported->manifest.tailFrames == 0,
            "raw export manifest does not match the immutable compare revision/window");
    const auto artifact = std::find_if(exported->manifest.artifacts.begin(), exported->manifest.artifacts.end(),
        [](const divisi::ExportArtifact& entry) {
            return entry.kind == divisi::ExportArtifactKind::stereoMix;
        });
    require(artifact != exported->manifest.artifacts.end(), "delivery export omitted the raw stereo mix");
    const auto path = exported->directory / artifact->fileName;
    require(std::filesystem::exists(path), "delivery mix WAV is missing");
    const auto decoded = divisi::decode_audio_file(path);
    require(decoded.has_value() && decoded->sampleRate == kRate && decoded->samples.size() == kWindowFrames,
            "raw export WAV does not decode to the selected source PCM window");
    return path;
}

void waitForLiveGraphReady(divisi::LiveRuntime& live) {
    std::array<float, 128> left{};
    std::array<float, 128> right{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    for (;;) {
        (void)live.process(left.data(), right.data(), 128, kRate);
        const auto status = live.graph_status();
        if (!status.activeRevision.empty() && !status.compiling &&
            status.activeRequest != 0 && status.activeRequest == status.request) {
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("LiveRuntime did not adopt an offline graph before audition: active=" +
                 status.activeRevision + " requested=" + status.requestedRevision +
                 " error=" + status.error);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

[[nodiscard]] std::vector<Stereo> captureAudition(divisi::LiveRuntime& live,
                                                   std::string_view groupId,
                                                   std::shared_ptr<const divisi::AuditionGroup> group,
                                                   std::size_t member, bool matching) {
    require(group != nullptr && group->member_count() == 3 && group->frame_count() == kWindowFrames &&
            group->sample_rate() == kRate, "Live audition group is not the trusted Original/A/B window");
    require(live.start_audition({std::string(groupId), group}, 0, member, true, 0),
            "LiveRuntime refused the provider-owned audition group");
    require(live.set_audition_matching(matching), "LiveRuntime refused the requested match mode");
    std::vector<Stereo> captured(static_cast<std::size_t>(group->frame_count()));
    std::array<float, 128> left{};
    std::array<float, 128> right{};
    std::uint64_t done{};
    while (done < group->frame_count()) {
        const auto frames = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(left.size(), group->frame_count() - done));
        require(live.process(left.data(), right.data(), frames, kRate),
                "LiveRuntime::process rejected the isolated audition block");
        for (std::uint32_t index = 0; index < frames; ++index)
            captured[static_cast<std::size_t>(done + index)] = {left[index], right[index]};
        done += frames;
    }
    const auto status = live.audition_status();
    require(status.groupId == groupId && status.report.selectedMember == static_cast<std::int32_t>(member),
            "LiveRuntime audition status lost the provider group/member identity");
    require(status.report.matchingEnabled == matching,
            "LiveRuntime report does not reflect the requested matching mode");
    requireNear(status.report.appliedGain,
                matching ? group->member(member).matchGain : 1.0F, 1e-6,
                "LiveRuntime applied gain differs from the provider match plan");
    require(status.report.cursor == 0, "repeating Live audition did not wrap the shared cursor exactly");
    return captured;
}

[[nodiscard]] double integratedLufs(std::span<const Stereo> samples) {
    const auto measured = divisi::analysis::analyze({samples, kRate});
    require(measured.has_value(), "analysis::analyze rejected captured Live monitor audio");
    require(measured->integratedLufs.has_value(), "captured Live monitor audio has no integrated LUFS result");
    return *measured->integratedLufs;
}

void verifyMonitorSamples(std::span<const Stereo> actual,
                          const divisi::AuditionGroup& group,
                          std::size_t member, bool matching) {
    require(actual.size() == group.frame_count(), "Live monitor sample count differs from group window");
    const auto& source = group.member(member);
    const double gain = matching ? source.matchGain : 1.0;
    for (std::size_t frame = 0; frame < actual.size(); ++frame) {
        const double expectedL = static_cast<double>(source.samples[frame].l) * gain;
        const double expectedR = static_cast<double>(source.samples[frame].r) * gain;
        if (std::abs(actual[frame].l - expectedL) > 2e-6 ||
            std::abs(actual[frame].r - expectedR) > 2e-6) {
            fail("Live.process monitor output differs from the actual trusted group PCM at frame " +
                 std::to_string(frame));
        }
    }
}

[[nodiscard]] Json submitCompare(divisi::Session& session,
                                 const divisi::ClientContext& user,
                                 const Json& members, std::uint64_t startFrame,
                                 std::uint64_t endFrame, std::string_view label,
                                 bool auditionGroup) {
    return submitJob(session, "compare", {
        {"members", members}, {"start_frame", startFrame}, {"end_frame", endFrame},
        {"signal", {{"kind", "track"}, {"track_id", std::string(kImpulseTrackId)}, {"solo", false}}},
        {"sample_rate", kRate}, {"seed", kA10Seed}, {"format", "float32"}, {"outputs", Json::array({"audio", "metrics"})},
        {"match", {{"enabled", true}, {"true_peak_ceiling_dbtp", -1.0},
                    {"silence_gate_lufs", -70.0}, {"minimum_window_ms", 400}}},
        {"audition_group", auditionGroup},
    }, user, label);
}

void runA10(const std::filesystem::path& workspaceRoot) {
    const auto repositoryRoot = workspaceRoot / "a10-project.divisi";
    const auto sourcePath = workspaceRoot / "a10-source.wav";
    auto provider = std::make_shared<divisi::IndependentObservationProvider>();
    divisi::LiveRuntime live;
    divisi::SessionOptions options;
    options.observations = provider;
    options.live = &live;
    auto session = divisi::Session::createNew(repositoryRoot, acceptanceProject(-12.0), options);
    require(session != nullptr, "could not create A10 Session");
    const auto user = divisi::ClientContext::trustedStudio();
    std::vector<Stereo> source(static_cast<std::size_t>(kWindowFrames));
    for (std::size_t frame = 0; frame < source.size(); ++frame) {
        const float sample = 0.25F * static_cast<float>(std::sin(
            2.0 * std::numbers::pi * 997.0 * static_cast<double>(frame) / kRate));
        source[frame] = {sample, sample * -0.72F};
    }
    const std::string baseRevision = addAssetSession(*session, user, sourcePath, source);

    // All three committed revisions reference exactly the same managed WAV and
    // differ only by one stable audio-track fader, preserving source phase.
    createBranch(*session, user, "a10-a", baseRevision);
    createBranch(*session, user, "a10-b", baseRevision);
    const std::string aRevision = commitFader(*session, user, "a10-a", baseRevision,
                                              -6.0, "a10-a-minus-six");
    const std::string bRevision = commitFader(*session, user, "a10-b", baseRevision,
                                               0.0, "a10-b-zero");
    const Json members = Json::array({
        {{"branch", "main"}, {"revision", baseRevision}},
        {{"branch", "a10-a"}, {"revision", aRevision}},
        {{"branch", "a10-b"}, {"revision", bRevision}},
    });
    const auto mainHeadBefore = session->state(user).headRevision;
    require(mainHeadBefore == baseRevision, "creating A/B variants mutated the original main revision");

    const Json accepted = submitCompare(*session, user, members, 0, kWindowFrames,
                                        "a10-matched-tones", true);
    const std::string jobId = accepted.at("observation_id").get<std::string>();
    const std::string groupId = accepted.at("group_id").get<std::string>();
    const Json result = waitForJob(*session, user, jobId, "a10-matched-tones");
    require(result.value("group_id", std::string{}) == groupId &&
            result.value("heard", true) == false && result.at("members").size() == 3,
            "A10 comparison result does not preserve the trusted ordered group/provenance");
    for (std::size_t index = 0; index < 3; ++index) {
        const Json& actual = result.at("members").at(index);
        const std::string expectedBranch = index == 0 ? "main" : (index == 1 ? "a10-a" : "a10-b");
        const std::string expectedRevision = index == 0 ? baseRevision : (index == 1 ? aRevision : bRevision);
        require(actual.value("branch", std::string{}) == expectedBranch &&
                actual.value("revision", std::string{}) == expectedRevision &&
                actual.value("signal_point", std::string{}) == kImpulseTrackId &&
                actual.value("sample_rate", 0U) == kRate &&
                actual.value("seed", 0ULL) == kA10Seed &&
                actual.value("frame_start", std::numeric_limits<std::uint64_t>::max()) == 0 &&
                actual.value("frame_end", std::numeric_limits<std::uint64_t>::max()) == kWindowFrames &&
                actual.value("frame_count", std::numeric_limits<std::uint64_t>::max()) == kWindowFrames &&
                actual.value("committed", false) && !actual.value("preview", true),
                "A10 comparison member order or immutable revision/window/signal provenance is wrong");
    }
    const auto& metricsA = result.at("members").at(1).at("metrics");
    const auto& metricsB = result.at("members").at(2).at("metrics");
    require(metricsA.at("integrated_lufs").is_number() && metricsB.at("integrated_lufs").is_number(),
            "A10 source-window metrics did not produce integrated loudness");
    requireNear(metricsB.at("integrated_lufs").get<double>() - metricsA.at("integrated_lufs").get<double>(),
                6.0, 0.08, "A10 original A/B raw LUFS delta");
    requireNear(metricsB.at("peak_dbfs").get<double>() - metricsA.at("peak_dbfs").get<double>(),
                6.0, 0.08, "A10 original A/B raw peak delta");

    auto groupResult = session->auditionGroup(jobId, user);
    require(groupResult.has_value(), "trusted Session caller could not retrieve its provider compare group");
    const auto group = *groupResult;
    divisi::ClientContext untrusted;
    untrusted.clientId = "a10-untrusted-auditioner";
    const auto deniedGroup = session->auditionGroup(jobId, untrusted);
    require(!deniedGroup && deniedGroup.error().code == "FORBIDDEN",
            "Session did not deny typed audition-group access to an untrusted caller");
    require(group->member_count() == 3 && group->frame_count() == kWindowFrames &&
            group->sample_rate() == kRate, "Session returned a malformed Original/A/B audition group");
    require(group->member(1).matchGain > 0.0F && group->member(2).matchGain > 0.0F,
            "provider compare group did not carry valid monitor-only coefficients");
    waitForLiveGraphReady(live);

    const auto exportParent = repositoryRoot / "exports";
    std::filesystem::create_directories(exportParent);
    const auto rawAPath = exportMix(*session, user, "a10-a", aRevision, exportParent, "before-a");
    const auto rawBPath = exportMix(*session, user, "a10-b", bRevision, exportParent, "before-b");
    const auto rawABefore = readBytes(rawAPath);
    const auto rawBBefore = readBytes(rawBPath);
    require(rawABefore.size() > 44 && rawBBefore.size() > 44,
            "A10 raw export PCM is missing WAV payload");

    // The tap cursor is shared across candidate skips; selected PCM at the
    // cursor position is the corresponding member, not a restarted phase.
    require(live.start_audition({groupId, group}, 0, 0, true, 0),
            "LiveRuntime could not start the trusted provider compare group");
    std::array<float, 128> left{};
    std::array<float, 128> right{};
    require(live.process(left.data(), right.data(), 128, kRate), "Live.process rejected the initial comparison block");
    auto status = live.audition_status();
    require(status.groupId == groupId && status.report.selectedMember == 0 && status.report.cursor == 128,
            "Live audition did not begin Original at the exact sample cursor");
    require(live.select_next_audition_member(), "Live audition could not skip to candidate A");
    require(live.process(left.data(), right.data(), 128, kRate), "Live.process rejected candidate-A block");
    status = live.audition_status();
    require(status.report.selectedMember == 1 && status.report.cursor == 256,
            "switching to candidate A reset or advanced the shared cursor incorrectly");
    for (std::size_t i = 0; i < 128; ++i) {
        const auto& pcm = group->member(1).samples[128 + i];
        requireNear(left[i], static_cast<double>(pcm.l) * group->member(1).matchGain, 2e-6,
                    "A10 Live candidate A sample at shared phase");
        requireNear(right[i], static_cast<double>(pcm.r) * group->member(1).matchGain, 2e-6,
                    "A10 Live candidate A right sample at shared phase");
    }
    require(live.select_next_audition_member(), "Live audition could not skip to candidate B");
    require(live.process(left.data(), right.data(), 128, kRate), "Live.process rejected candidate-B block");
    status = live.audition_status();
    require(status.report.selectedMember == 2 && status.report.cursor == 384,
            "switching to candidate B reset or advanced the shared cursor incorrectly");
    for (std::size_t i = 0; i < 128; ++i) {
        const auto& pcm = group->member(2).samples[256 + i];
        requireNear(left[i], static_cast<double>(pcm.l) * group->member(2).matchGain, 2e-6,
                    "A10 Live candidate B sample at shared phase");
        requireNear(right[i], static_cast<double>(pcm.r) * group->member(2).matchGain, 2e-6,
                    "A10 Live candidate B right sample at shared phase");
    }
    require(live.transport().state == divisi::LiveTransportSnapshot::State::stopped &&
            live.transport().timelineFrame == 0,
            "A10 isolated audition seized or moved the stopped main transport");

    // Measure the actual post-monitor Live.process output. This is not a
    // comparison of provider coefficients: all 48,000 monitored samples are re-read.
    const auto matchedA = captureAudition(live, groupId, group, 1, true);
    const auto matchedB = captureAudition(live, groupId, group, 2, true);
    verifyMonitorSamples(matchedA, *group, 1, true);
    verifyMonitorSamples(matchedB, *group, 2, true);
    const double matchedLufsA = integratedLufs(matchedA);
    const double matchedLufsB = integratedLufs(matchedB);
    requireNear(matchedLufsB - matchedLufsA, 0.0, 0.2,
                "A10 remeasured matched Live.process LUFS difference");

    const auto unmatchedB = captureAudition(live, groupId, group, 2, false);
    verifyMonitorSamples(unmatchedB, *group, 2, false);
    requireNear(integratedLufs(unmatchedB) - matchedLufsB,
                -20.0 * std::log10(group->member(2).matchGain), 0.12,
                "A10 disabled monitor matching restored the provider's raw gain delta");
    status = live.audition_status();
    require(!status.report.matchingEnabled && status.report.appliedGain == 1.0F,
            "A10 disabled matching did not fall back to untouched candidate PCM");


    // The empty tail of the same committed asset is a real quiet fallback case:
    // matching stays requested, but no gain is invented below the loudness gate.
    const Json quietAccepted = submitCompare(*session, user, members, kWindowFrames,
        kWindowFrames * 2, "a10-quiet-fallback", true);
    const std::string quietJob = quietAccepted.at("observation_id").get<std::string>();
    const Json quietResult = waitForJob(*session, user, quietJob, "a10-quiet-fallback");
    require(quietResult.at("match").value("enabled", true) == false,
            "A10 below-gate comparison incorrectly enabled loudness matching");
    const std::string disabledReason = quietResult.at("match").value("disable_reason", std::string{});
    require(disabledReason == "silence_or_below_gate" || disabledReason == "silence_or_below_gate_lufs",
            "A10 quiet fallback did not report a silence/below-gate reason");
    const auto quietGroupResult = session->auditionGroup(quietJob, user);
    require(quietGroupResult.has_value(), "Session refused the trusted quiet fallback group");
    const auto quietGroup = *quietGroupResult;
    require(quietGroup->member_count() == 3 && quietGroup->frame_count() == kWindowFrames,
            "A10 quiet fallback group does not preserve the common window");
    for (std::size_t member = 0; member < quietGroup->member_count(); ++member) {
        requireNear(quietGroup->member(member).matchGain, 1.0, 1e-6,
                    "A10 quiet fallback must retain unity monitor gain");
        require(std::all_of(quietGroup->member(member).samples.begin(), quietGroup->member(member).samples.end(),
                    [](Stereo sample) { return sample.l == 0.0F && sample.r == 0.0F; }),
                "A10 quiet fallback group is not actually silent");
    }
    require(live.start_audition({quietAccepted.at("group_id").get<std::string>(), quietGroup},
                                0, 2, true, 0), "LiveRuntime rejected quiet fallback group");
    require(live.process(left.data(), right.data(), 128, kRate), "Live.process rejected quiet fallback block");
    status = live.audition_status();
    require(status.report.selectedMember == 2 && status.report.matchGain == 1.0F &&
            status.report.appliedGain == 1.0F,
            "LiveRuntime invented loudness compensation for a below-gate quiet group");
    require(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.0F; }) &&
            std::all_of(right.begin(), right.end(), [](float sample) { return sample == 0.0F; }),
            "quiet fallback monitor output is not silent");

    const auto rawAAfterPath = exportMix(*session, user, "a10-a", aRevision, exportParent, "after-a");
    const auto rawBAfterPath = exportMix(*session, user, "a10-b", bRevision, exportParent, "after-b");
    require(readBytes(rawAAfterPath) == rawABefore && readBytes(rawBAfterPath) == rawBBefore,
            "A10 monitor-only matching altered raw export PCM");
    require(session->state(user).headRevision == mainHeadBefore &&
            session->snapshot(user, "main", baseRevision).revisionId == baseRevision &&
            session->snapshot(user, "a10-a", aRevision).revisionId == aRevision &&
            session->snapshot(user, "a10-b", bRevision).revisionId == bRevision,
            "A10 audition/matching changed an immutable revision or branch head");
    std::cout << "A10 passed: raw A/B delta "
              << metricsB.at("integrated_lufs").get<double>() - metricsA.at("integrated_lufs").get<double>()
              << " LU; monitor gains A/B " << group->member(1).matchGain << "/" << group->member(2).matchGain
              << "; remeasured matched Live output delta " << matchedLufsB - matchedLufsA
              << " LU; raw exports unchanged; quiet fallback=" << disabledReason << '\n';
}

} // namespace

int main() {
    try {
        Workspace workspace("observations");
        runA06(workspace.root);
        runA10(workspace.root);
        std::cout << "A06/A10 production observations integration passed; artifacts: "
                  << workspace.root << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "A06/A10 production observations integration failed: " << error.what() << '\n';
        return 1;
    }
}
