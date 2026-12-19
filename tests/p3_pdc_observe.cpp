#include <divisi/demo.hpp>
#include <divisi/media.hpp>
#include <divisi/observation.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace divisi;
using Json = nlohmann::json;

constexpr std::uint64_t kBoundaryFrame = 24'000; // quarter note 1 at 48 kHz / 120 BPM
constexpr std::uint64_t kCropFrames = 128;
constexpr std::uint64_t kShortCropFrames = 16; // shorter than L=37
constexpr std::uint64_t kCropStart = kBoundaryFrame - kCropFrames;
constexpr std::uint32_t kLookahead = 37;
constexpr std::string_view kEnvelopeProbe = "demo.chord_bus.envelope/out";
constexpr std::string_view kLookaheadDevice = "demo.chord_bus.pdc_limiter";

class TemporaryRepository {
public:
    TemporaryRepository() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
            ("divisi-p3-pdc-observe-" + std::to_string(stamp) + ".divisi");
        std::filesystem::create_directories(path_);
    }
    ~TemporaryRepository() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
};

[[nodiscard]] ClientContext observer() {
    ClientContext client;
    client.clientId = "p3-pdc-observe";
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
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    for (;;) {
        const Json status = provider.submit("observation.status", {{"observation_id", id}},
                                            project, root, client);
        const std::string state = status.value("state", "failed");
        if (state == "completed") {
            return provider.submit("observation.get", {{"observation_id", id}},
                                   project, root, client).at("result");
        }
        if (state == "failed" || state == "cancelled") throw std::runtime_error(status.dump());
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("PDC observation exceeded the test deadline");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
}

struct CompletedJob {
    Json accepted;
    Json result;
};

[[nodiscard]] CompletedJob analyze(IndependentObservationProvider& provider,
                                   const Project& project, const std::filesystem::path& root,
                                   const ClientContext& client, Json params) {
    const Json accepted = provider.submit("analyze", params, project, root, client);
    if (!accepted.value("accepted", false)) throw std::runtime_error(accepted.dump());
    return {accepted, waitFor(provider, accepted, project, root, client)};
}

[[nodiscard]] Project observationProject(std::uint32_t lookahead, std::string revision) {
    Project project = make_demo_project(DemoVariant::dry, false);
    project.id = "divisi.p3.pdc.observation";
    project.revisionId = std::move(revision);

    Device limiter;
    limiter.id = "demo.chord_bus.pdc_limiter";
    limiter.kind = "limiter";
    limiter.parameters["lookahead_frames"] = static_cast<double>(lookahead);
    limiter.parameters["ceiling_db"] = -24.0;
    project.devices.push_back(limiter);
    Track* chordBus = findTrack(project, kDemoChordBusTrackId);
    if (!chordBus) throw std::runtime_error("demo chord bus missing from PDC fixture");
    chordBus->deviceIds.push_back(limiter.id);

    Pattern* midPattern = findPattern(project, "demo.mid_saw.pattern");
    Pattern* referencePattern = findPattern(project, "demo.reference.pattern");
    if (!midPattern || !referencePattern) throw std::runtime_error("demo pattern missing from PDC fixture");
    Note boundaryOnset;
    boundaryOnset.id = "p3.pdc.boundary_onset";
    boundaryOnset.start = MusicalTime{1, 1};
    boundaryOnset.length = MusicalTime{2, 1};
    boundaryOnset.pitch = 36;
    boundaryOnset.velocity = 1.0;
    midPattern->notes.push_back(boundaryOnset);

    // This audible reference-only marker starts exactly at E. It must not enter
    // the finite [S,E) capture, even when the reference is explicitly included.
    referencePattern->notes.clear();
    Note referenceOnset;
    referenceOnset.id = "p3.pdc.reference_boundary";
    referenceOnset.start = MusicalTime{1, 1};
    referenceOnset.length = MusicalTime{2, 1};
    referenceOnset.pitch = 81;
    referenceOnset.velocity = 1.0;
    referencePattern->notes.push_back(referenceOnset);
    return project;
}

[[nodiscard]] Project withoutBoundaryOnsets(Project project, std::string revision) {
    for (Pattern& pattern : project.patterns) {
        std::erase_if(pattern.notes, [](const Note& note) {
            return note.start.numerator == 1 && note.start.denominator == 1;
        });
    }
    project.revisionId = std::move(revision);
    return project;
}

[[nodiscard]] Project withoutReferenceTrack(Project project, std::string revision) {
    const std::string referenceId{kDemoReferenceTrackId};
    std::vector<std::string> deviceIds;
    std::vector<std::string> patternIds;
    if (const Track* reference = findTrack(project, referenceId)) {
        deviceIds = reference->deviceIds;
    }
    for (const Clip& clip : project.clips) {
        if (clip.trackId == referenceId && !clip.patternId.empty()) patternIds.push_back(clip.patternId);
    }
    std::erase_if(project.tracks, [&](const Track& track) { return track.id == referenceId; });
    std::erase_if(project.devices, [&](const Device& device) {
        return std::find(deviceIds.begin(), deviceIds.end(), device.id) != deviceIds.end();
    });
    std::erase_if(project.clips, [&](const Clip& clip) { return clip.trackId == referenceId; });
    std::erase_if(project.patterns, [&](const Pattern& pattern) {
        return std::find(patternIds.begin(), patternIds.end(), pattern.id) != patternIds.end();
    });
    project.revisionId = std::move(revision);
    return project;
}

[[nodiscard]] Json analyzeParams(const Project& project, std::string key,
                                 std::uint64_t start, std::uint64_t end,
                                 bool includeReference, bool detailed) {
    Json params{{"idempotency_key", std::move(key)}, {"branch", "main"},
                {"revision", project.revisionId}, {"start_frame", start}, {"end_frame", end},
                {"sample_rate", kDemoSampleRate}, {"signal", {{"kind", "master"}}},
                {"channel", "mid"}, {"outputs", Json::array({"audio"})},
                {"include_reference", includeReference}};
    if (detailed) {
        params["outputs"] = Json::array({"audio", "metrics", "envelope"});
        params["views"] = Json::array({"waveform"});
        params["width"] = 320;
        params["height"] = 200;
        params["taps"] = Json::array({std::string{kEnvelopeProbe}});
        params["tap_preview_points"] = 4;
    }
    return params;
}

[[nodiscard]] std::vector<unsigned char> decodeBase64(std::string_view encoded) {
    if (encoded.empty() || encoded.size() % 4 != 0) throw std::runtime_error("invalid chunk base64");
    std::vector<unsigned char> decoded((encoded.size() / 4) * 3);
    const int count = EVP_DecodeBlock(decoded.data(),
        reinterpret_cast<const unsigned char*>(encoded.data()), static_cast<int>(encoded.size()));
    if (count < 0) throw std::runtime_error("could not decode observation media chunk");
    std::size_t length = static_cast<std::size_t>(count);
    if (encoded.back() == '=') --length;
    if (encoded.size() >= 2 && encoded[encoded.size() - 2] == '=') --length;
    decoded.resize(length);
    return decoded;
}

[[nodiscard]] Json wavArtifact(const Json& result) {
    for (const Json& artifact : result.at("artifacts")) {
        if (artifact.value("mime_type", "") == "audio/wav") return artifact;
    }
    throw std::runtime_error("analysis did not return its requested WAV artifact");
}

[[nodiscard]] std::vector<unsigned char> fetchArtifact(
    IndependentObservationProvider& provider, const Json& accepted, const Json& descriptor,
    const Project& project, const std::filesystem::path& root, const ClientContext& client) {
    const std::uint64_t total = descriptor.at("bytes").get<std::uint64_t>();
    std::vector<unsigned char> result;
    result.reserve(static_cast<std::size_t>(total));
    std::uint64_t offset = 0;
    while (offset < total) {
        const Json chunk = provider.submit("media.chunk",
            {{"job_id", accepted.at("job_id")}, {"artifact_id", descriptor.at("artifact_id")},
             {"offset", offset}, {"max_bytes", 512U * 1024U}}, project, root, client);
        if (chunk.contains("error")) throw std::runtime_error(chunk.dump());
        const auto bytes = decodeBase64(chunk.at("data_base64").get<std::string>());
        if (bytes.size() != chunk.at("chunk_bytes").get<std::size_t>()) {
            throw std::runtime_error("observation chunk length mismatch");
        }
        result.insert(result.end(), bytes.begin(), bytes.end());
        const auto next = chunk.at("next_offset").get<std::uint64_t>();
        if (next <= offset) throw std::runtime_error("observation chunk offset did not advance");
        offset = next;
    }
    if (result.size() != total) throw std::runtime_error("incomplete observation artifact");
    return result;
}

[[nodiscard]] std::vector<unsigned char> fetchWav(
    IndependentObservationProvider& provider, const CompletedJob& job, const Project& project,
    const std::filesystem::path& root, const ClientContext& client) {
    return fetchArtifact(provider, job.accepted, wavArtifact(job.result), project, root, client);
}

struct WavLayout {
    std::uint32_t sampleRate{};
    std::uint16_t channels{};
    std::uint16_t bitsPerSample{};
    std::uint64_t dataBytes{};
};

[[nodiscard]] std::uint16_t readU16LE(const std::vector<unsigned char>& bytes,
                                      std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 2) {
        throw std::runtime_error("truncated WAV 16-bit field");
    }
    return static_cast<std::uint16_t>(
        static_cast<std::uint32_t>(bytes[offset]) |
        (static_cast<std::uint32_t>(bytes[offset + 1]) << 8U));
}

[[nodiscard]] std::uint32_t readU32LE(const std::vector<unsigned char>& bytes,
                                      std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 4) {
        throw std::runtime_error("truncated WAV 32-bit field");
    }
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8U) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24U);
}

[[nodiscard]] WavLayout wavLayout(const std::vector<unsigned char>& bytes) {
    if (bytes.size() < 12 || std::string(bytes.begin(), bytes.begin() + 4) != "RIFF" ||
        std::string(bytes.begin() + 8, bytes.begin() + 12) != "WAVE") {
        throw std::runtime_error("observation artifact is not a RIFF/WAVE file");
    }
    WavLayout result;
    bool haveFormat = false;
    bool haveData = false;
    for (std::size_t offset = 12; offset + 8 <= bytes.size();) {
        const std::string chunkId(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                                  bytes.begin() + static_cast<std::ptrdiff_t>(offset + 4));
        const std::uint32_t chunkSize = readU32LE(bytes, offset + 4);
        const std::size_t chunkData = offset + 8;
        if (chunkSize > bytes.size() - chunkData) {
            throw std::runtime_error("WAV chunk extends beyond the artifact");
        }
        if (chunkId == "fmt " && chunkSize >= 16) {
            result.channels = readU16LE(bytes, chunkData + 2);
            result.sampleRate = readU32LE(bytes, chunkData + 4);
            result.bitsPerSample = readU16LE(bytes, chunkData + 14);
            haveFormat = true;
        } else if (chunkId == "data") {
            result.dataBytes = chunkSize;
            haveData = true;
        }
        const std::size_t next = chunkData + chunkSize + (chunkSize & 1U);
        if (next > bytes.size()) throw std::runtime_error("WAV chunk padding is truncated");
        offset = next;
    }
    if (!haveFormat || !haveData) throw std::runtime_error("WAV format or data chunk is missing");
    return result;
}

[[nodiscard]] AudioBuffer decodeWav(const std::vector<unsigned char>& bytes,
                                    const std::filesystem::path& path) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) throw std::runtime_error("could not stage WAV bytes for PCM inspection");
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!file) throw std::runtime_error("could not write staged WAV bytes");
    file.close();
    const auto decoded = decode_audio_file(path);
    if (!decoded) throw std::runtime_error(decoded.error().message);
    return std::move(*decoded);
}

[[nodiscard]] bool samePcm(const AudioBuffer& left, const AudioBuffer& right) {
    return left.sampleRate == right.sampleRate && left.samples.size() == right.samples.size() &&
        std::equal(left.samples.begin(), left.samples.end(), right.samples.begin(),
            [](Stereo a, Stereo b) { return a.l == b.l && a.r == b.r; });
}

} // namespace

TEST_CASE("finite PDC observation fences the E onset and reports each graph's actual latency") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const ClientContext client = observer();
    const Project withBoundary = observationProject(kLookahead, "pdc-observe-fence-with-E");
    const Project withoutBoundary = withoutBoundaryOnsets(withBoundary, "pdc-observe-fence-no-E");
    const Json withParams = analyzeParams(withBoundary, "pdc-observe-fence-with-E",
        kCropStart, kBoundaryFrame, true, true);
    const Json withoutParams = analyzeParams(withoutBoundary, "pdc-observe-fence-no-E",
        kCropStart, kBoundaryFrame, true, false);

    const CompletedJob withCrop = analyze(provider, withBoundary, repository.path(), client, withParams);
    const Json& result = withCrop.result;
    CHECK(result.at("delay_compensation_frames") == kLookahead);
    CHECK(result.at("rendering_original_sources") == false);
    CHECK(result.at("original_sources_reason").is_null());
    CHECK(result.at("sample_rate") == kDemoSampleRate);
    CHECK(result.at("frame_start") == kCropStart);
    CHECK(result.at("frame_end") == kBoundaryFrame);
    CHECK(result.at("pre_roll_frames") == kCropStart);
    CHECK(result.at("frame_count") == kCropFrames);
    CHECK(result.at("channel") == "mid");
    CHECK(result.at("channel_layout") == "dual_mono");
    CHECK(result.at("channels") == 2);

    const Json audio = wavArtifact(result);
    CHECK(audio.at("frame_start") == kCropStart);
    CHECK(audio.at("frame_end") == kBoundaryFrame);
    CHECK(audio.at("frame_count") == kCropFrames);
    CHECK(audio.at("sample_rate") == kDemoSampleRate);
    CHECK(audio.at("delay_compensation_frames") == kLookahead);
    CHECK(audio.at("rendering_original_sources") == false);
    REQUIRE(result.at("views").size() == 1);
    CHECK(result.at("views").at(0).at("delay_compensation_frames") == kLookahead);
    CHECK(result.at("views").at(0).at("rendering_original_sources") == false);
    REQUIRE(result.at("taps").size() == 1);
    CHECK(result.at("taps").at(0).at("probe_id") == std::string{kEnvelopeProbe});
    CHECK(result.at("taps").at(0).at("frame_start") == kCropStart);
    CHECK(result.at("taps").at(0).at("frame_end") == kBoundaryFrame);
    CHECK(result.at("taps").at(0).at("frame_count") == kCropFrames);
    CHECK(result.at("taps").at(0).at("delay_compensation_frames") == kLookahead);
    REQUIRE(result.at("outputs").at("envelope").at("probes").size() == 1);
    CHECK(result.at("outputs").at("envelope").at("probes").at(0)
              .at("delay_compensation_frames") == kLookahead);

    const auto wavBytes = fetchWav(provider, withCrop, withBoundary, repository.path(), client);
    const WavLayout layout = wavLayout(wavBytes);
    CHECK(layout.sampleRate == kDemoSampleRate);
    CHECK(layout.channels == 2);
    CHECK(layout.bitsPerSample == 32);
    CHECK(layout.dataBytes == kCropFrames * 2 * sizeof(float));
    const AudioBuffer cropPcm = decodeWav(wavBytes, repository.path() / "finite-with-E.wav");
    REQUIRE(cropPcm.samples.size() == kCropFrames);
    CHECK(cropPcm.sampleRate == kDemoSampleRate);

    const CompletedJob noBoundaryCrop = analyze(provider, withoutBoundary, repository.path(), client,
                                                 withoutParams);
    CHECK(noBoundaryCrop.result.at("delay_compensation_frames") == kLookahead);
    const auto noBoundaryBytes = fetchWav(provider, noBoundaryCrop, withoutBoundary,
                                         repository.path(), client);
    const AudioBuffer noBoundaryPcm = decodeWav(noBoundaryBytes,
                                                 repository.path() / "finite-no-E.wav");
    CHECK(samePcm(cropPcm, noBoundaryPcm));

    const std::uint64_t shortStart = kBoundaryFrame - kShortCropFrames;
    const CompletedJob shortWithBoundary = analyze(provider, withBoundary, repository.path(), client,
        analyzeParams(withBoundary, "pdc-observe-short-with-E", shortStart, kBoundaryFrame, true, false));
    const CompletedJob shortWithoutBoundary = analyze(provider, withoutBoundary, repository.path(), client,
        analyzeParams(withoutBoundary, "pdc-observe-short-no-E", shortStart, kBoundaryFrame, true, false));
    CHECK(shortWithBoundary.result.at("frame_start") == shortStart);
    CHECK(shortWithBoundary.result.at("frame_end") == kBoundaryFrame);
    CHECK(shortWithBoundary.result.at("frame_count") == kShortCropFrames);
    CHECK(shortWithBoundary.result.at("pre_roll_frames") == shortStart);
    CHECK(shortWithBoundary.result.at("delay_compensation_frames") == kLookahead);
    const auto shortWithBytes = fetchWav(provider, shortWithBoundary, withBoundary,
                                        repository.path(), client);
    const auto shortWithoutBytes = fetchWav(provider, shortWithoutBoundary, withoutBoundary,
                                            repository.path(), client);
    const WavLayout shortLayout = wavLayout(shortWithBytes);
    CHECK(shortLayout.dataBytes == kShortCropFrames * 2 * sizeof(float));
    const AudioBuffer shortWithPcm = decodeWav(shortWithBytes,
                                                repository.path() / "short-with-E.wav");
    const AudioBuffer shortWithoutPcm = decodeWav(shortWithoutBytes,
                                                   repository.path() / "short-no-E.wav");
    CHECK(samePcm(shortWithPcm, shortWithoutPcm));

    Project zeroLatency = observationProject(0, "pdc-observe-compare-zero");
    const std::array<Project, 2> members{withBoundary, zeroLatency};
    const Json compareParams{
        {"idempotency_key", "pdc-observe-compare-latency"},
        {"members", Json::array({
            Json{{"member_id", "lookahead-37"}, {"branch", "main"},
                 {"revision", withBoundary.revisionId}, {"preview", false}, {"committed", true}},
            Json{{"member_id", "lookahead-0"}, {"branch", "main"},
                 {"revision", zeroLatency.revisionId}, {"preview", false}, {"committed", true}},
        })},
        {"start_frame", kCropStart}, {"end_frame", kBoundaryFrame},
        {"sample_rate", kDemoSampleRate}, {"signal", {{"kind", "master"}}},
        {"channel", "mid"}, {"outputs", Json::array({"metrics"})},
    };
    const Json compareAccepted = provider.submitGroup("compare", compareParams, members,
                                                       repository.path(), client);
    REQUIRE_MESSAGE(compareAccepted.value("accepted", false), compareAccepted.dump());
    const Json comparison = waitFor(provider, compareAccepted, withBoundary,
                                    repository.path(), client);
    REQUIRE(comparison.at("members").size() == 2);
    CHECK(comparison.at("members").at(0).at("delay_compensation_frames") == kLookahead);
    CHECK(comparison.at("members").at(1).at("delay_compensation_frames") == 0);
    CHECK(comparison.at("members").at(0).at("frame_count") == kCropFrames);
    CHECK(comparison.at("members").at(1).at("pre_roll_frames") == kCropStart);

    const Json listenAccepted = provider.submit("listen",
        {{"signal", "master"}, {"start_frame", kCropStart},
         {"duration_seconds", static_cast<double>(kCropFrames) / kDemoSampleRate},
         {"sample_rate", kDemoSampleRate}, {"format", "float32"}, {"channel", "mono"},
         {"include_reference", true}},
        withBoundary, repository.path(), client);
    REQUIRE(listenAccepted.value("accepted", false));
    const Json listen = waitFor(provider, listenAccepted, withBoundary, repository.path(), client);
    CHECK(listen.at("delay_compensation_frames") == kLookahead);
    CHECK(listen.at("pre_roll_frames") == kCropStart);
    CHECK(listen.at("frame_count") == kCropFrames);
    CHECK(listen.at("channel") == "mono");
    CHECK(listen.at("channel_layout") == "dual_mono");
    CHECK(listen.at("media").at("delay_compensation_frames") == kLookahead);
    const auto listenWav = decode_audio_file(listen.at("media").at("path").get<std::string>());
    REQUIRE(listenWav);
    REQUIRE(listenWav->samples.size() == kCropFrames);
    for (const Stereo sample : listenWav->samples) CHECK(sample.l == doctest::Approx(sample.r));
}

TEST_CASE("offline observation excludes reference audio unless explicitly requested") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const ClientContext client = observer();
    const Project withReference = observationProject(kLookahead, "pdc-observe-reference-present");
    const Project noReference = withoutReferenceTrack(withReference, "pdc-observe-reference-removed");
    const std::uint64_t end = kBoundaryFrame + kCropFrames;

    const CompletedJob excluded = analyze(provider, withReference, repository.path(), client,
        analyzeParams(withReference, "pdc-observe-reference-excluded", kBoundaryFrame, end, false, false));
    const CompletedJob referenceRemoved = analyze(provider, noReference, repository.path(), client,
        analyzeParams(noReference, "pdc-observe-reference-removed", kBoundaryFrame, end, false, false));
    const CompletedJob included = analyze(provider, withReference, repository.path(), client,
        analyzeParams(withReference, "pdc-observe-reference-included", kBoundaryFrame, end, true, false));

    CHECK(excluded.result.at("delay_compensation_frames") == kLookahead);
    CHECK(included.result.at("delay_compensation_frames") == kLookahead);
    const auto excludedBytes = fetchWav(provider, excluded, withReference,
                                        repository.path(), client);
    const auto noReferenceBytes = fetchWav(provider, referenceRemoved, noReference,
                                           repository.path(), client);
    const auto includedBytes = fetchWav(provider, included, withReference,
                                        repository.path(), client);
    const AudioBuffer excludedPcm = decodeWav(excludedBytes,
                                               repository.path() / "reference-excluded.wav");
    const AudioBuffer noReferencePcm = decodeWav(noReferenceBytes,
                                                  repository.path() / "reference-removed.wav");
    const AudioBuffer includedPcm = decodeWav(includedBytes,
                                                repository.path() / "reference-included.wav");
    CHECK(samePcm(excludedPcm, noReferencePcm));
    CHECK_FALSE(samePcm(includedPcm, noReferencePcm));
}

TEST_CASE("explicit observations retain alignment for a muted track on demand") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const ClientContext client = observer();
    Project muted = observationProject(kLookahead, "pdc-observe-muted-track");
    Project audible = observationProject(kLookahead, "pdc-observe-audible-track");
    Track* mutedBus = findTrack(muted, kDemoChordBusTrackId);
    REQUIRE(mutedBus != nullptr);
    mutedBus->muted = true;

    const CompletedJob master = analyze(provider, muted, repository.path(), client,
        analyzeParams(muted, "pdc-observe-muted-master", kBoundaryFrame,
                      kBoundaryFrame + kCropFrames, true, false));
    CHECK(master.result.at("delay_compensation_frames") == 0);

    const auto deviceParams = [](const Project& project, std::string key) {
        Json params = analyzeParams(project, std::move(key), kBoundaryFrame,
                                    kBoundaryFrame + kCropFrames, true, false);
        params["signal"] = {{"kind", "device"},
                            {"device_id", std::string{kLookaheadDevice}},
                            {"stage", "after"}, {"solo", false}};
        return params;
    };
    const CompletedJob mutedDevice = analyze(provider, muted, repository.path(), client,
        deviceParams(muted, "pdc-observe-muted-device"));
    const CompletedJob audibleDevice = analyze(provider, audible, repository.path(), client,
        deviceParams(audible, "pdc-observe-audible-device"));
    CHECK(mutedDevice.result.at("delay_compensation_frames") == kLookahead);
    CHECK(audibleDevice.result.at("delay_compensation_frames") == kLookahead);
    const AudioBuffer mutedDevicePcm = decodeWav(fetchWav(
        provider, mutedDevice, muted, repository.path(), client),
        repository.path() / "muted-device.wav");
    const AudioBuffer audibleDevicePcm = decodeWav(fetchWav(
        provider, audibleDevice, audible, repository.path(), client),
        repository.path() / "audible-device.wav");
    REQUIRE(mutedDevicePcm.samples.size() == kCropFrames);
    CHECK(samePcm(mutedDevicePcm, audibleDevicePcm));
    CHECK(std::any_of(mutedDevicePcm.samples.begin(), mutedDevicePcm.samples.end(),
        [](Stereo sample) { return sample.l != 0.0F || sample.r != 0.0F; }));

    const auto listenParams = [](const Project& project) {
        return Json{{"branch", "main"}, {"revision", project.revisionId},
                    {"signal", "device"},
                    {"device_id", std::string{kLookaheadDevice}}, {"stage", "after"},
                    {"start_frame", kBoundaryFrame},
                    {"duration_seconds", static_cast<double>(kCropFrames) / kDemoSampleRate},
                    {"sample_rate", kDemoSampleRate}, {"format", "float32"},
                    {"channel", "stereo"}, {"include_reference", true}};
    };
    const Json mutedListenAccepted = provider.submit("listen",
        listenParams(muted),
        muted, repository.path(), client);
    REQUIRE(mutedListenAccepted.value("accepted", false));
    const Json mutedListen = waitFor(provider, mutedListenAccepted, muted,
                                     repository.path(), client);
    const Json audibleListenAccepted = provider.submit("listen",
        listenParams(audible),
        audible, repository.path(), client);
    REQUIRE(audibleListenAccepted.value("accepted", false));
    const Json audibleListen = waitFor(provider, audibleListenAccepted, audible,
                                       repository.path(), client);
    CHECK(mutedListen.at("delay_compensation_frames") == kLookahead);
    CHECK(audibleListen.at("delay_compensation_frames") == kLookahead);
    const auto mutedListenPcm = decode_audio_file(
        mutedListen.at("media").at("path").get<std::string>());
    const auto audibleListenPcm = decode_audio_file(
        audibleListen.at("media").at("path").get<std::string>());
    REQUIRE(mutedListenPcm);
    REQUIRE(audibleListenPcm);
    CHECK(samePcm(*mutedListenPcm, *audibleListenPcm));
}
