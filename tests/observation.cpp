#include <divisi/demo.hpp>
#include <divisi/media.hpp>
#include <openssl/evp.h>
#include <cairo/cairo.h>
#include <divisi/observation.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sstream>
#include "p5_fixture.hpp"
namespace {
using namespace divisi;
using Json = nlohmann::json;

class TemporaryRepository {
public:
    TemporaryRepository() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("divisi-observation-" + std::to_string(stamp) + ".divisi");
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

[[nodiscard]] ClientContext observer(std::string id) {
    ClientContext client;
    client.clientId = std::move(id);
    client.permissions.insert(Permission::observe);
    client.audioMediaAllowed = true;
    client.imageMediaAllowed = true;
    client.inlineMediaAllowed = true;
    client.localFileRefsAllowed = true;
    return client;
}

[[nodiscard]] Json waitFor(IndependentObservationProvider& provider, const Json& accepted,
                           const Project& project, const std::filesystem::path& root,
                           const ClientContext& client,
                           std::chrono::seconds timeout = std::chrono::seconds{10}) {
    const std::string id = accepted.at("observation_id").get<std::string>();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const Json status = provider.submit("observation.status", {{"observation_id", id}},
                                            project, root, client);
        const std::string state = status.value("state", "failed");
        if (state == "completed") {
            return provider.submit("observation.get", {{"observation_id", id}}, project, root, client)
                .at("result");
        }
        if (state == "failed" || state == "cancelled") {
            throw std::runtime_error(status.dump());
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("observation did not complete before test deadline");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

[[nodiscard]] Json waitForFailure(IndependentObservationProvider& provider, const Json& accepted,
                                  const Project& project, const std::filesystem::path& root,
                                  const ClientContext& client,
                                  std::chrono::seconds timeout = std::chrono::seconds{10}) {
    const std::string id = accepted.at("observation_id").get<std::string>();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const Json status = provider.submit("observation.status", {{"observation_id", id}},
                                            project, root, client);
        const std::string state = status.value("state", "failed");
        if (state == "failed") return status.at("error");
        if (state == "completed") throw std::runtime_error("observation unexpectedly completed");
        if (state == "cancelled") throw std::runtime_error("observation was unexpectedly cancelled");
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("observation did not fail before test deadline");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

[[nodiscard]] std::vector<unsigned char> readBytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
[[nodiscard]] std::string sha256Hex(const std::vector<unsigned char>& bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &length, EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("could not hash test audio asset");
    }
    std::ostringstream value;
    value << std::hex << std::setfill('0');
    for (unsigned int index = 0; index < length; ++index) {
        value << std::setw(2) << static_cast<unsigned int>(digest[index]);
    }
    return value.str();
}
[[nodiscard]] Asset make_observation_asset(const std::filesystem::path& root,
                                           std::string id, double frequency) {
    constexpr std::uint32_t sampleRate = 8'000;
    constexpr std::size_t frames = 8'192;
    std::vector<Stereo> samples(frames);
    for (std::size_t index = 0; index < samples.size(); ++index) {
        const float sample = 0.4F * static_cast<float>(std::sin(
            2.0 * std::numbers::pi * frequency * static_cast<double>(index) / sampleRate));
        samples[index] = {sample, sample};
    }
    const auto staged = root / (id + ".wav");
    const auto written = write_wav(staged, samples, sampleRate, WavEncoding::float32);
    if (!written) throw std::runtime_error("could not write observation test audio");
    const std::string hash = sha256Hex(readBytes(staged));
    const auto assets = root / "assets";
    std::filesystem::create_directories(assets);
    std::filesystem::rename(staged, assets / hash);
    return Asset{std::move(id), hash, "audio/wav", "assets/" + hash,
                 sampleRate, 2, frames, {}};
}

[[nodiscard]] Project referenceAudioProject(const std::filesystem::path& root) {
    Project project;
    project.id = "observation.reference-audio";
    project.name = "Reference-media projection";
    project.revisionId = "observation-reference-media-v1";
    project.sampleRate = 8'000;

    Track main;
    main.id = "observation.main";
    main.kind = TrackKind::audio;
    main.order = 0;
    main.outputId = "observation.master";
    Track reference;
    reference.id = "observation.reference";
    reference.kind = TrackKind::reference;
    reference.order = 1;
    reference.deviceIds = {"observation.reference.sampler"};
    Track master;
    master.id = "observation.master";
    master.kind = TrackKind::master;
    master.order = 2;
    project.tracks = {main, reference, master};

    const Asset mainAsset = make_observation_asset(root, "main-source", 440.0);
    const Asset referenceAsset = make_observation_asset(root, "reference-source", 880.0);
    project.assets = {mainAsset, referenceAsset};
    Device referenceSampler;
    referenceSampler.id = "observation.reference.sampler";
    referenceSampler.kind = "sampler";
    referenceSampler.assetIds = {referenceAsset.id};
    SamplePad referencePad;
    referencePad.id = "observation.reference.pad";
    referencePad.assetId = referenceAsset.id;
    referencePad.endFrame = referenceAsset.frames;
    referenceSampler.pads.push_back(referencePad);
    project.devices.push_back(referenceSampler);
    Clip mainClip;
    mainClip.id = "observation.main-clip";
    mainClip.trackId = main.id;
    mainClip.length = MusicalTime{2, 1};
    mainClip.assetId = mainAsset.id;
    Clip referenceClip;
    referenceClip.id = "observation.reference-clip";
    referenceClip.trackId = reference.id;
    referenceClip.length = MusicalTime{2, 1};
    referenceClip.assetId = referenceAsset.id;
    project.clips = {mainClip, referenceClip};
    return project;
}
[[nodiscard]] std::vector<unsigned char> decodeBase64(std::string_view text) {
    if (text.empty() || text.size() % 4 != 0) throw std::runtime_error("invalid base64 test chunk");
    std::vector<unsigned char> bytes((text.size() / 4) * 3);
    const int decoded = EVP_DecodeBlock(bytes.data(),
        reinterpret_cast<const unsigned char*>(text.data()), static_cast<int>(text.size()));
    if (decoded < 0) throw std::runtime_error("could not decode base64 test chunk");
    std::size_t length = static_cast<std::size_t>(decoded);
    if (text.back() == '=') --length;
    if (text.size() >= 2 && text[text.size() - 2] == '=') --length;
    bytes.resize(length);
    return bytes;
}

[[nodiscard]] std::vector<unsigned char> fetchArtifact(
    IndependentObservationProvider& provider, const Json& accepted,
    const Json& descriptor, const Project& project, const std::filesystem::path& root,
    const ClientContext& client) {
    const std::string jobId = accepted.at("job_id").get<std::string>();
    const std::string artifactId = descriptor.at("artifact_id").get<std::string>();
    const std::uint64_t total = descriptor.at("bytes").get<std::uint64_t>();
    std::vector<unsigned char> bytes;
    bytes.reserve(static_cast<std::size_t>(total));
    std::uint64_t offset = 0;
    while (offset < total) {
        const Json chunk = provider.submit("media.chunk",
            {{"job_id", jobId}, {"artifact_id", artifactId}, {"offset", offset},
             {"max_bytes", 512U * 1024U}}, project, root, client);
        if (chunk.contains("error")) throw std::runtime_error(chunk.dump());
        REQUIRE(chunk.at("sha256") == descriptor.at("sha256"));
        const auto decoded = decodeBase64(chunk.at("data_base64").get<std::string>());
        REQUIRE(decoded.size() == chunk.at("chunk_bytes").get<std::size_t>());
        bytes.insert(bytes.end(), decoded.begin(), decoded.end());
        const auto next = chunk.at("next_offset").get<std::uint64_t>();
        if (next <= offset) throw std::runtime_error("media chunk did not advance");
        offset = next;
        if (chunk.at("done").get<bool>()) break;
    }
    if (bytes.size() != total) throw std::runtime_error("media chunk stream ended before total_bytes");
    return bytes;
}
} // namespace

TEST_CASE("offline listen publishes a bounded WAV with immutable revision provenance") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = make_demo_project(DemoVariant::dry, false);
    project.revisionId = "candidate-revision-17";
    const ClientContext client = observer("listen-client");

    const auto rogueOutput = repository.path() / "caller-output.wav";
    const Json rogue = provider.submit(
        "listen", {{"signal", "master"}, {"duration_seconds", 0.12},
                   {"sample_rate", 48'000}, {"format", "float32"}, {"gain_db", -3.0},
                   {"output_path", rogueOutput.string()}},
        project, repository.path(), client);
    CHECK(rogue.at("error").at("code") == "INVALID_PARAMS");
    const Json accepted = provider.submit(
        "listen", {{"signal", "master"}, {"duration_seconds", 0.12},
                   {"sample_rate", 48'000}, {"format", "float32"}, {"gain_db", -3.0}},
        project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    CHECK(accepted.at("observation_id") == accepted.at("job_id"));

    const Json result = waitFor(provider, accepted, project, repository.path(), client);
    CHECK(result.at("revision") == "candidate-revision-17");
    CHECK(result.at("candidate_revision") == "candidate-revision-17");
    CHECK(result.at("render_mode") == "offline");
    CHECK(result.at("sample_rate") == 48'000);
    CHECK(result.at("frame_count") == 5'760);
    CHECK(result.at("signal_point") == "master");
    CHECK(result.at("format") == "float32");
    CHECK(result.at("gain_db") == doctest::Approx(-3.0));
    CHECK_FALSE(result.at("listening_claim").get<bool>());

    const auto mediaPath = std::filesystem::path(result.at("media").at("path").get<std::string>());
    CHECK(mediaPath.parent_path() == repository.path() / ".observation-cache");
    const auto bytes = readBytes(mediaPath);
    REQUIRE(bytes.size() > 44);
    CHECK(std::string(bytes.begin(), bytes.begin() + 4) == "RIFF");
    CHECK(std::string(bytes.begin() + 8, bytes.begin() + 12) == "WAVE");
    CHECK(result.at("media").at("mime_type") == "audio/wav");
    const auto decoded = decode_audio_file(mediaPath);
    REQUIRE(decoded);
    double decodedPeak = 0.0;
    for (const auto& sample : decoded->samples) {
        decodedPeak = std::max(decodedPeak,
                               std::max(std::abs(static_cast<double>(sample.l)),
                                        std::abs(static_cast<double>(sample.r))));
    }
    CHECK(decodedPeak > 0.001);
    CHECK_FALSE(std::filesystem::exists(rogueOutput));
}

TEST_CASE("non-reference observation workflows ignore missing and corrupt reference-only media") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = referenceAudioProject(repository.path());
    const std::filesystem::path referencePath = repository.path() / project.assets[1].uri;
    const std::vector<unsigned char> originalReferenceBytes = readBytes(referencePath);
    REQUIRE(originalReferenceBytes.size() > 44);
    std::filesystem::remove(referencePath);
    const ClientContext client = observer("reference-media-projection-client");

    const Json listenAccepted = provider.submit("listen",
        {{"signal", "master"}, {"duration_seconds", 0.256}, {"sample_rate", 8'000}},
        project, repository.path(), client);
    REQUIRE(listenAccepted.value("accepted", false));
    const Json listenResult = waitFor(provider, listenAccepted, project, repository.path(), client);
    const auto listenWav = decode_audio_file(listenResult.at("media").at("path").get<std::string>());
    REQUIRE(listenWav);
    REQUIRE_FALSE(listenWav->samples.empty());
    CHECK(listenWav->samples[1].l != doctest::Approx(0.0F));

    const Json observeAccepted = provider.submit("observe", {{"width", 320}, {"height", 200}},
                                                 project, repository.path(), client);
    REQUIRE(observeAccepted.value("accepted", false));
    CHECK(waitFor(provider, observeAccepted, project, repository.path(), client)
              .at("media").at("mime_type") == "image/png");

    const Json analyzeParams{
        {"idempotency_key", "reference-media-analyze-missing"},
        {"branch", "main"}, {"revision", project.revisionId},
        {"start_frame", 0}, {"end_frame", 4'096}, {"sample_rate", 8'000},
        {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"metrics"})},
    };
    const Json analyzeAccepted = provider.submit("analyze", analyzeParams, project,
                                                  repository.path(), client);
    REQUIRE(analyzeAccepted.value("accepted", false));
    const Json analyzeResult = waitFor(provider, analyzeAccepted, project, repository.path(), client);
    CHECK(analyzeResult.at("metrics").at("peak").get<double>() > 0.0);

    Project candidate = project;
    candidate.revisionId = "observation-reference-media-v2";
    const std::array<Project, 2> snapshots{project, candidate};
    const Json compareParams{
        {"idempotency_key", "reference-media-compare"},
        {"members", Json::array({
            Json{{"member_id", "reference"}, {"branch", "main"},
                 {"revision", project.revisionId}, {"preview", false}, {"committed", true}},
            Json{{"member_id", "candidate"}, {"branch", "main"},
                 {"revision", candidate.revisionId}, {"preview", false}, {"committed", true}},
        })},
        {"start_frame", 0}, {"end_frame", 4'096}, {"sample_rate", 8'000},
        {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"metrics"})},
    };
    const Json compareAccepted = provider.submitGroup("compare", compareParams, snapshots,
                                                       repository.path(), client);
    REQUIRE(compareAccepted.value("accepted", false));
    CHECK(waitFor(provider, compareAccepted, project, repository.path(), client)
              .at("members").size() == 2);

    const Json includeReferencesAccepted = provider.submit("listen",
        {{"signal", "master"}, {"duration_seconds", 0.256}, {"sample_rate", 8'000},
         {"include_reference", true}},
        project, repository.path(), client);
    REQUIRE(includeReferencesAccepted.value("accepted", false));
    CHECK_THROWS((void)waitFor(provider, includeReferencesAccepted, project, repository.path(), client));

    {
        std::ofstream corrupted(referencePath, std::ios::binary | std::ios::trunc);
        REQUIRE(corrupted);
        corrupted << "corrupt reference media";
    }
    const Json analyzeCorruptAccepted = provider.submit("analyze",
        Json{{"idempotency_key", "reference-media-analyze-corrupt"},
             {"branch", "main"}, {"revision", project.revisionId},
             {"start_frame", 0}, {"end_frame", 4'096}, {"sample_rate", 8'000},
             {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"metrics"})}},
        project, repository.path(), client);
    REQUIRE(analyzeCorruptAccepted.value("accepted", false));
    CHECK(waitFor(provider, analyzeCorruptAccepted, project, repository.path(), client)
              .at("metrics").at("peak").get<double>() > 0.0);

    const Json explicitReferenceTrack = provider.submit("listen",
        {{"signal", "track"}, {"track_id", "observation.reference"}, {"solo", false},
         {"duration_seconds", 0.256}, {"sample_rate", 8'000}},
        project, repository.path(), client);
    CHECK(explicitReferenceTrack.at("error").at("code") == "INVALID_PARAMS");
    const Json explicitReferenceDevice = provider.submit("listen",
        {{"signal", "device"}, {"device_id", "observation.reference.sampler"},
         {"duration_seconds", 0.256}, {"sample_rate", 8'000}},
        project, repository.path(), client);
    CHECK(explicitReferenceDevice.at("error").at("code") == "INVALID_PARAMS");
    const Json explicitReferenceTap = provider.submit("listen",
        {{"signal", "tap"}, {"tap_id", "observation.reference"},
         {"duration_seconds", 0.256}, {"sample_rate", 8'000}},
        project, repository.path(), client);
    CHECK(explicitReferenceTap.at("error").at("code") == "INVALID_PARAMS");
    const Json explicitReferenceProbe = provider.submit("analyze",
        Json{{"idempotency_key", "reference-media-explicit-probe"},
             {"branch", "main"}, {"revision", project.revisionId},
             {"start_frame", 0}, {"end_frame", 4'096}, {"sample_rate", 8'000},
             {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"metrics"})},
             {"taps", Json::array({"observation.reference.sampler/out"})}},
        project, repository.path(), client);
    CHECK(explicitReferenceProbe.at("error").at("code") == "INVALID_PARAMS");

    {
        std::ofstream restored(referencePath, std::ios::binary | std::ios::trunc);
        REQUIRE(restored);
        restored.write(reinterpret_cast<const char*>(originalReferenceBytes.data()),
                       static_cast<std::streamsize>(originalReferenceBytes.size()));
    }
    Project shared = project;
    Clip* referenceClip = findClip(shared, "observation.reference-clip");
    REQUIRE(referenceClip != nullptr);
    referenceClip->assetId = shared.assets[0].id;
    const Json sharedAccepted = provider.submit("listen",
        {{"signal", "master"}, {"duration_seconds", 0.256}, {"sample_rate", 8'000}},
        shared, repository.path(), client);
    REQUIRE(sharedAccepted.value("accepted", false));
    CHECK(waitFor(provider, sharedAccepted, shared, repository.path(), client)
              .at("frame_count") == 2'048);

    Project isolatedSolo = project;
    Track* referenceTrack = findTrack(isolatedSolo, "observation.reference");
    REQUIRE(referenceTrack != nullptr);
    referenceTrack->solo = true;
    const Json soloAnalyzeAccepted = provider.submit("analyze",
        Json{{"idempotency_key", "reference-media-solo-isolation"},
             {"branch", "main"}, {"revision", isolatedSolo.revisionId},
             {"start_frame", 0}, {"end_frame", 4'096}, {"sample_rate", 8'000},
             {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"metrics"})}},
        isolatedSolo, repository.path(), client);
    REQUIRE(soloAnalyzeAccepted.value("accepted", false));
    CHECK(waitFor(provider, soloAnalyzeAccepted, isolatedSolo, repository.path(), client)
              .at("metrics").at("peak").get<double>() > 0.0);

    std::filesystem::remove(repository.path() / project.assets[0].uri);
    const Json requiredAssetAccepted = provider.submit("listen",
        {{"signal", "master"}, {"duration_seconds", 0.256}, {"sample_rate", 8'000}},
        project, repository.path(), client);
    REQUIRE(requiredAssetAccepted.value("accepted", false));
    CHECK_THROWS((void)waitFor(provider, requiredAssetAccepted, project, repository.path(), client));
}

TEST_CASE("headless arrangement observation writes an inspectable Cairo PNG") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = make_demo_project(DemoVariant::dry, false);
    project.revisionId = "arrangement-candidate";
    const ClientContext client = observer("image-client");

    const Json accepted = provider.submit(
        "observe", {{"view", "arrangement"}, {"width", 960}, {"height", 540},
                    {"start_beat", 0.0}, {"duration_beats", 32.0}},
        project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json result = waitFor(provider, accepted, project, repository.path(), client);

    CHECK(result.at("revision") == "arrangement-candidate");
    CHECK(result.at("view") == "arrangement");
    CHECK(result.at("coordinate_transform").at("space") == "quarter_notes");
    CHECK(result.at("coordinate_transform").at("lanes").size() == project.tracks.size());
    const auto imagePath = std::filesystem::path(result.at("media").at("path").get<std::string>());
    const auto bytes = readBytes(imagePath);
    REQUIRE(bytes.size() > 100);
    const std::array<unsigned char, 8> pngSignature{137, 80, 78, 71, 13, 10, 26, 10};
    REQUIRE(bytes.size() >= pngSignature.size());
    CHECK(std::equal(pngSignature.begin(), pngSignature.end(), bytes.begin()));
    CHECK(result.at("media").at("mime_type") == "image/png");
}

TEST_CASE("arrangement absolute frame anchors use project rate above the render rate") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project;
    project.id = "absolute-clip-rate";
    project.name = "Absolute clip rate";
    project.revisionId = "absolute-clip-rate-r1";
    project.sampleRate = 192'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};

    Track track;
    track.id = "absolute-track";
    track.name = "Absolute audio";
    track.kind = TrackKind::audio;
    track.color = "#00ff00";
    project.tracks.push_back(track);
    Clip clip;
    clip.id = "two-beat-clip";
    clip.trackId = track.id;
    clip.timebase = ClipTimebase::absolute;
    clip.absoluteFrameAnchor = 192'000; // 2 beats at the project's 192 kHz rate.
    clip.absoluteDurationFrames = 192'000; // One second / two beats; always positive.
    project.clips.push_back(clip);

    const ClientContext client = observer("absolute-clip-rate-client");
    const Json accepted = provider.submit("observe",
        {{"view", "arrangement"}, {"width", 960}, {"height", 540},
         {"start_beat", 0.0}, {"duration_beats", 8.0}},
        project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json result = waitFor(provider, accepted, project, repository.path(), client);
    CHECK(result.at("sample_rate") == 96'000);
    CHECK(result.at("frame_start") == 0);
    CHECK(result.at("frame_end") == 384'000);

    const auto imagePath = std::filesystem::path(result.at("media").at("path").get<std::string>());
    cairo_surface_t* surface = cairo_image_surface_create_from_png(imagePath.c_str());
    REQUIRE(cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS);
    CHECK(cairo_image_surface_get_width(surface) == 960);
    CHECK(cairo_image_surface_get_height(surface) == 540);
    const auto& transform = result.at("coordinate_transform");
    const auto& lane = transform.at("lanes").at(0);
    const double pixelsPerBeat = transform.at("pixels_per_quarter").get<double>();
    const int sampleX = static_cast<int>(std::lround(transform.at("x_origin").get<double>() +
                                                     2.0 * pixelsPerBeat + 2.0));
    const int sampleY = static_cast<int>(std::lround(lane.at("y").get<double>() +
                                                     (lane.at("height").get<double>() - 22.0) / 2.0 + 11.0));
    const int stride = cairo_image_surface_get_stride(surface);
    const unsigned char* pixels = cairo_image_surface_get_data(surface);
    std::uint32_t pixel = 0;
    std::memcpy(&pixel, pixels + sampleY * stride + sampleX * 4, sizeof(pixel));
    CHECK(((pixel >> 8) & 0xff) > 180); // Expected project-rate clip fill at beat 2.
    CHECK(((pixel >> 16) & 0xff) < 80);
    CHECK((pixel & 0xff) < 80);
    cairo_surface_destroy(surface);
}

TEST_CASE("observation jobs and cached media references are client scoped") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = make_demo_project(DemoVariant::dry, false);
    const ClientContext owner = observer("owner-client");
    const ClientContext other = observer("other-client");
    const Json accepted = provider.submit("observe", {{"width", 640}, {"height", 360}},
                                          project, repository.path(), owner);
    REQUIRE(accepted.value("accepted", false));
    const auto id = accepted.at("observation_id").get<std::string>();
    const Json denied = provider.submit("observation.get", {{"observation_id", id}},
                                        project, repository.path(), other);
    CHECK(denied.at("error").at("code") == "NOT_FOUND");
    TemporaryRepository otherRepository;
    const Json wrongProject = provider.submit(
        "observation.get", {{"observation_id", id}}, project, otherRepository.path(), owner);
    CHECK(wrongProject.at("error").at("code") == "NOT_FOUND");


    ClientContext unprivileged;
    unprivileged.clientId = "unprivileged-client";
    const Json forbidden = provider.submit("listen", {{"duration_seconds", 0.1}}, project,
                                           repository.path(), unprivileged);
    CHECK(forbidden.at("error").at("code") == "FORBIDDEN");
}

TEST_CASE("listen validates signal taps and safe render controls") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const Project project = make_demo_project(DemoVariant::dry, false);
    const ClientContext client = observer("validation-client");

    const Json invalidRate = provider.submit("listen", {{"sample_rate", 384'000}}, project,
                                             repository.path(), client);
    CHECK(invalidRate.at("error").at("code") == "INVALID_PARAMS");
    const Json invalidDuration = provider.submit("listen", {{"duration_seconds", 31.0}}, project,
                                                 repository.path(), client);
    CHECK(invalidDuration.at("error").at("code") == "INVALID_PARAMS");
    const Json invalidPathTap = provider.submit("listen", {{"signal", "tap"}, {"tap_id", "/tmp/x"}},
                                                project, repository.path(), client);
    CHECK(invalidPathTap.at("error").at("code") == "INVALID_PARAMS");
    const Json missingKey = provider.submit("analyze", Json::object(), project,
                                             repository.path(), client);
    CHECK(missingKey.at("error").at("code") == "INVALID_PARAMS");
    CHECK(missingKey.at("error").at("message").get<std::string>().find("idempotency_key") !=
          std::string::npos);
}

TEST_CASE("listen and observe reject unknown fields and contradictory selectors") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const Project project = make_demo_project(DemoVariant::dry, false);
    const ClientContext client = observer("strict-fields-client");

    const Json unknownObserve = provider.submit(
        "observe", {{"view", "arrangement"}, {"output_path", "/tmp/not-a-control"}},
        project, repository.path(), client);
    CHECK(unknownObserve.at("error").at("code") == "INVALID_PARAMS");
    const Json contradictoryMaster = provider.submit(
        "listen", {{"signal", "master"}, {"track_id", kDemoMidSawTrackId}},
        project, repository.path(), client);
    CHECK(contradictoryMaster.at("error").at("code") == "INVALID_PARAMS");
    const Json contradictoryTrack = provider.submit(
        "listen", {{"signal", "track"}, {"track_id", kDemoMidSawTrackId},
                   {"bus_id", kDemoChordBusTrackId}},
        project, repository.path(), client);
    CHECK(contradictoryTrack.at("error").at("code") == "INVALID_PARAMS");
    const Json unsupportedChannel = provider.submit(
        "listen", {{"signal", "master"}, {"channel", "surround"}},
        project, repository.path(), client);
    CHECK(unsupportedChannel.at("error").at("code") == "INVALID_PARAMS");
    const Json staleRevision = provider.submit(
        "observe", {{"view", "arrangement"}, {"revision", "stale"}},
        project, repository.path(), client);
    CHECK(staleRevision.at("error").at("code") == "INVALID_PARAMS");
}

TEST_CASE("listen mono is a dual-mono fold-down of the selected stereo tap") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const Project project = make_demo_project(DemoVariant::dry, false);
    const ClientContext client = observer("mono-listen-client");
    const Json stereoAccepted = provider.submit(
        "listen", {{"signal", "master"}, {"duration_seconds", 0.1},
                   {"sample_rate", 48'000}, {"format", "float32"}, {"channel", "stereo"}},
        project, repository.path(), client);
    REQUIRE(stereoAccepted.value("accepted", false));
    const Json monoAccepted = provider.submit(
        "listen", {{"signal", "master"}, {"duration_seconds", 0.1},
                   {"sample_rate", 48'000}, {"format", "float32"}, {"channel", "mono"}},
        project, repository.path(), client);
    REQUIRE(monoAccepted.value("accepted", false));
    const Json stereoResult = waitFor(provider, stereoAccepted, project, repository.path(), client);
    const Json monoResult = waitFor(provider, monoAccepted, project, repository.path(), client);
    CHECK(monoResult.at("channel") == "mono");
    CHECK(monoResult.at("channel_layout") == "dual_mono");
    const auto stereo = decode_audio_file(stereoResult.at("media").at("path").get<std::string>());
    const auto mono = decode_audio_file(monoResult.at("media").at("path").get<std::string>());
    REQUIRE(stereo);
    REQUIRE(mono);
    REQUIRE(stereo->samples.size() == mono->samples.size());
    for (std::size_t index = 0; index < stereo->samples.size(); ++index) {
        const float expected = (stereo->samples[index].l + stereo->samples[index].r) * 0.5F;
        CHECK(mono->samples[index].l == doctest::Approx(expected).epsilon(1e-6));
        CHECK(mono->samples[index].r == doctest::Approx(expected).epsilon(1e-6));
    }
}

TEST_CASE("image and audio chunks require their own negotiated modalities and never leak inline paths") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const Project project = make_demo_project(DemoVariant::dry, false);

    ClientContext imageInline = observer("image-inline-only");
    imageInline.audioMediaAllowed = false;
    imageInline.localFileRefsAllowed = false;
    const Json imageAccepted = provider.submit(
        "observe", {{"view", "arrangement"}, {"width", 640}, {"height", 360}},
        project, repository.path(), imageInline);
    REQUIRE(imageAccepted.value("accepted", false));
    const Json imageResult = waitFor(provider, imageAccepted, project, repository.path(), imageInline);
    CHECK_FALSE(imageResult.at("media").contains("path"));
    REQUIRE(imageResult.at("media").contains("artifact_id"));
    const auto png = fetchArtifact(provider, imageAccepted, imageResult.at("media"),
                                   project, repository.path(), imageInline);
    REQUIRE(png.size() > 8);
    CHECK(png[0] == 137);
    CHECK(png[1] == 80);

    ClientContext audioInline = observer("audio-inline-only");
    audioInline.imageMediaAllowed = false;
    audioInline.localFileRefsAllowed = false;
    const Json audioAccepted = provider.submit(
        "listen", {{"signal", "master"}, {"duration_seconds", 0.05}},
        project, repository.path(), audioInline);
    REQUIRE(audioAccepted.value("accepted", false));
    const Json audioResult = waitFor(provider, audioAccepted, project, repository.path(), audioInline);
    CHECK_FALSE(audioResult.at("media").contains("path"));
    REQUIRE(audioResult.at("media").contains("artifact_id"));
    const auto wav = fetchArtifact(provider, audioAccepted, audioResult.at("media"),
                                   project, repository.path(), audioInline);
    REQUIRE(wav.size() > 44);
    CHECK(std::string(wav.begin(), wav.begin() + 4) == "RIFF");

    ClientContext noRepresentation = observer("no-media-representation");
    noRepresentation.audioMediaAllowed = false;
    noRepresentation.imageMediaAllowed = false;
    noRepresentation.inlineMediaAllowed = false;
    noRepresentation.localFileRefsAllowed = false;
    CHECK(provider.submit("listen", Json::object(), project, repository.path(), noRepresentation)
              .at("error").at("code") == "FORBIDDEN");
    CHECK(provider.submit("observe", Json::object(), project, repository.path(), noRepresentation)
              .at("error").at("code") == "FORBIDDEN");
}

TEST_CASE("local-reference-only analyze and compare expose paths while inline reads stay denied") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project reference = make_demo_project(DemoVariant::dry, false);
    reference.revisionId = "reference-only-rev-1";
    Project candidate = reference;
    candidate.revisionId = "reference-only-rev-2";
    ClientContext client = observer("local-reference-only");
    client.inlineMediaAllowed = false;

    const Json analyzeParams{
        {"idempotency_key", "local-reference-analyze"},
        {"branch", "main"}, {"revision", reference.revisionId},
        {"start_frame", 0}, {"end_frame", 4'800}, {"sample_rate", 48'000},
        {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"audio"})},
        {"views", Json::array({"waveform"})}, {"width", 320}, {"height", 200},
    };
    const Json analyzeAccepted = provider.submit(
        "analyze", analyzeParams, reference, repository.path(), client);
    REQUIRE(analyzeAccepted.value("accepted", false));
    const Json analyzeResult = waitFor(provider, analyzeAccepted, reference, repository.path(), client);
    CHECK(analyzeResult.at("modality_activity").at("audio") == "generated");
    CHECK(analyzeResult.at("modality_activity").at("image") == "generated");
    CHECK_FALSE(analyzeResult.at("heard").get<bool>());
    REQUIRE(analyzeResult.at("artifacts").size() == 2);
    for (const auto& artifact : analyzeResult.at("artifacts")) {
        CHECK(artifact.contains("artifact_id"));
        REQUIRE(artifact.contains("path"));
        CHECK(std::filesystem::is_regular_file(artifact.at("path").get<std::string>()));
    }
    CHECK(analyzeResult.at("views").at(0).contains("path"));
    const auto audio = std::find_if(analyzeResult.at("artifacts").begin(),
        analyzeResult.at("artifacts").end(), [](const Json& item) {
            return item.at("mime_type") == "audio/wav";
        });
    REQUIRE(audio != analyzeResult.at("artifacts").end());
    const Json inlineDenied = provider.submit("media.chunk",
        {{"job_id", analyzeAccepted.at("job_id")}, {"artifact_id", audio->at("artifact_id")},
         {"offset", 0}, {"max_bytes", 64}},
        reference, repository.path(), client);
    CHECK(inlineDenied.at("error").at("code") == "FORBIDDEN");

    const std::array<Project, 2> snapshots{reference, candidate};
    const Json compareParams{
        {"idempotency_key", "local-reference-compare"},
        {"members", Json::array({
            Json{{"member_id", "reference"}, {"branch", "main"},
                 {"revision", reference.revisionId}, {"preview", false}, {"committed", true}},
            Json{{"member_id", "candidate"}, {"branch", "main"},
                 {"revision", candidate.revisionId}, {"preview", false}, {"committed", true}},
        })},
        {"start_frame", 0}, {"end_frame", 4'800}, {"sample_rate", 48'000},
        {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"audio"})},
    };
    const Json compareAccepted = provider.submitGroup(
        "compare", compareParams, snapshots, repository.path(), client);
    REQUIRE(compareAccepted.value("accepted", false));
    const Json compareResult = waitFor(provider, compareAccepted, reference, repository.path(), client);
    CHECK(compareResult.at("modality_activity").at("audio") == "generated");
    CHECK_FALSE(compareResult.at("heard").get<bool>());
    REQUIRE(compareResult.at("members").size() == 2);
    for (const auto& member : compareResult.at("members")) {
        REQUIRE(member.at("artifacts").size() == 1);
        const auto& artifact = member.at("artifacts").at(0);
        CHECK(artifact.contains("artifact_id"));
        REQUIRE(artifact.contains("path"));
        CHECK(std::filesystem::is_regular_file(artifact.at("path").get<std::string>()));
    }
}

TEST_CASE("observation reports unresolved external dependencies with only affected IDs") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = test::p5::makeProject(true, false);
    project.revisionId = "observation-missing-external";
    constexpr std::string_view deviceId = "device.p5.synthetic.effect";
    constexpr std::string_view trackId = "track.p5.synthetic.audio";
    const ClientContext client = observer("missing-external-observer");

    const Json accepted = provider.submit("analyze",
        Json{{"idempotency_key", "missing-external-analysis"},
             {"branch", "main"}, {"revision", project.revisionId},
             {"start_frame", 0}, {"end_frame", 512}, {"sample_rate", 48'000},
             {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"metrics"})}},
        project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json error = waitForFailure(provider, accepted, project, repository.path(), client);
    CHECK(error.at("code") == "UNRESOLVED_DEPENDENCY");
    CHECK(error.at("message").get<std::string>().find(deviceId) != std::string::npos);
    CHECK(error.at("message").get<std::string>().find(trackId) != std::string::npos);
    CHECK(error.at("affected_device_ids") == Json::array({std::string(deviceId)}));
    CHECK(error.at("affected_track_ids") == Json::array({std::string(trackId)}));
}

TEST_CASE("compare attributes unresolved dependencies to the failing member snapshot") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project clean = test::p5::makeProject(false, false);
    clean.revisionId = "compare-clean-member";
    clean.devices.clear();
    clean.tracks.front().deviceIds.clear();
    Project missing = test::p5::makeProject(true, false);
    missing.revisionId = "compare-missing-external-member";
    constexpr std::string_view deviceId = "device.p5.synthetic.effect";
    constexpr std::string_view trackId = "track.p5.synthetic.audio";
    const std::array<Project, 2> snapshots{clean, missing};
    const ClientContext client = observer("compare-missing-external-observer");

    const Json accepted = provider.submitGroup("compare",
        Json{{"idempotency_key", "compare-missing-external"},
             {"members", Json::array({
                 Json{{"member_id", "clean"}, {"branch", "main"},
                      {"revision", clean.revisionId}, {"preview", false}, {"committed", true}},
                 Json{{"member_id", "missing"}, {"branch", "main"},
                      {"revision", missing.revisionId}, {"preview", false}, {"committed", true}},
             })},
             {"start_frame", 0}, {"end_frame", 512}, {"sample_rate", 48'000},
             {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"metrics"})}},
        snapshots, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json error = waitForFailure(provider, accepted, missing, repository.path(), client);
    CHECK(error.at("code") == "UNRESOLVED_DEPENDENCY");
    CHECK(error.at("affected_device_ids") == Json::array({std::string(deviceId)}));
    CHECK(error.at("affected_track_ids") == Json::array({std::string(trackId)}));
}

TEST_CASE("short external IDs do not match unrelated observation errors") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = make_demo_project(DemoVariant::dry, false);
    project.revisionId = "short-external-id-unrelated-error";
    Device external;
    external.id = "a";
    external.kind = "external";
    ExternalBinding binding;
    binding.format = "clap";
    binding.classId = "org.example.unlinked";
    binding.version = "1";
    binding.moduleFingerprint = std::string(64, 'a');
    external.external = std::move(binding);
    project.devices.push_back(std::move(external)); // Valid but unlinked external instance.
    const ClientContext client = observer("short-external-id-observer");

    const Json accepted = provider.submit("analyze",
        Json{{"idempotency_key", "short-external-id-envelope-error"},
             {"branch", "main"}, {"revision", project.revisionId},
             {"start_frame", 0}, {"end_frame", 512}, {"sample_rate", 48'000},
             {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"envelope"})}},
        project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json error = waitForFailure(provider, accepted, project, repository.path(), client);
    INFO(error.dump());
    CHECK(error.at("code") == "OBSERVATION_FAILED");
    CHECK(error.at("message").get<std::string>().find("unattached device is not executable: a") !=
          std::string::npos);
    CHECK_FALSE(error.contains("affected_device_ids"));
    const ExternalDependencyDiagnostic envelopeError = inspectExternalDependencyDiagnostic(
        project, "outputs.envelope requires a requested supported scalar envelope probe");
    CHECK_FALSE(envelopeError.unresolved);
    CHECK(envelopeError.affected.empty());
}

TEST_CASE("spectral preflight and renderer share the 8192-window and 64 MiB STFT limits") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const Project project = make_demo_project(DemoVariant::dry, false);
    const ClientContext client = observer("stft-boundary-client");

    Json over = {
        {"idempotency_key", "stft-over-window-cap"}, {"branch", "main"},
        {"start_frame", 0}, {"end_frame", 237'569}, {"sample_rate", 8'000},
        {"signal", {{"kind", "master"}}}, {"views", Json::array({"spectrum"})},
        {"analysis", {{"fft_size", 256}, {"fft_hop_size", 29}}},
        {"width", 320}, {"height", 200},
    };
    const Json overLimit = provider.submit("analyze", over, project, repository.path(), client);
    CHECK(overLimit.at("error").at("code") == "RESOURCE_LIMIT"); // ceil(237569 / 29) = 8193.

    Json overMatrix = over;
    overMatrix["idempotency_key"] = "stft-over-matrix-cap";
    overMatrix["end_frame"] = 240'000;
    overMatrix["analysis"] = {{"fft_size", 32'768}, {"fft_hop_size", 469}};
    const Json matrixRejected = provider.submit(
        "analyze", overMatrix, project, repository.path(), client);
    CHECK(matrixRejected.at("error").at("code") == "RESOURCE_LIMIT"); // 512 * 16385 > 8388608.

    Json fourK = over;
    fourK["idempotency_key"] = "stft-4097-window";
    fourK["end_frame"] = 237'626;
    fourK["analysis"] = {{"fft_size", 256}, {"fft_hop_size", 58}};
    const Json fourKAccepted = provider.submit("analyze", fourK, project, repository.path(), client);
    REQUIRE(fourKAccepted.value("accepted", false));
    const Json fourKResult = waitFor(provider, fourKAccepted, project, repository.path(), client,
                                     std::chrono::seconds{30});
    CHECK(fourKResult.at("views").at(0).at("coordinate_transform").at("stft").at("retained") == 4097);

    Json sixteenSeconds = fourK;
    sixteenSeconds["idempotency_key"] = "stft-6000-window-16s";
    sixteenSeconds["sample_rate"] = 48'000;
    sixteenSeconds["end_frame"] = 768'000;
    sixteenSeconds["analysis"] = {{"fft_size", 1024}, {"fft_hop_size", 128}};
    const Json retained = provider.submit("analyze", sixteenSeconds, project, repository.path(), client);
    REQUIRE(retained.value("accepted", false));
    const Json retainedResult = waitFor(provider, retained, project, repository.path(), client,
                                        std::chrono::seconds{60});
    CHECK(retainedResult.at("views").at(0).at("coordinate_transform").at("stft").at("retained") == 6000);

    Json phaseOnly = fourK;
    phaseOnly["idempotency_key"] = "stft-phase-only";
    phaseOnly["sample_rate"] = 8'000;
    phaseOnly["end_frame"] = 8'500;
    phaseOnly["analysis"] = {{"fft_size", 256}, {"fft_hop_size", 1}};
    phaseOnly["views"] = Json::array({"phase"});
    const Json phaseAccepted = provider.submit("analyze", phaseOnly, project, repository.path(), client);
    REQUIRE(phaseAccepted.value("accepted", false));
    const Json phaseResult = waitFor(provider, phaseAccepted, project, repository.path(), client,
                                     std::chrono::seconds{30});
    CHECK(phaseResult.at("views").at(0).at("coordinate_transform").contains("phase"));
}

TEST_CASE("terminal client revocation cancels owned work and retires artifacts without harming peers") {
    TemporaryRepository repository;
    ObservationProviderOptions options;
    options.workerCount = 1;
    IndependentObservationProvider provider(options);
    const Project project = make_demo_project(DemoVariant::dry, false);
    const ClientContext revoked = observer("revoked-client");
    const ClientContext survivor = observer("surviving-client");

    const Json completed = provider.submit(
        "observe", {{"width", 640}, {"height", 360}},
        project, repository.path(), revoked);
    REQUIRE(completed.value("accepted", false));
    const Json completedResult = waitFor(provider, completed, project, repository.path(), revoked);
    const auto retiredPath = std::filesystem::path(
        completedResult.at("media").at("path").get<std::string>());
    const std::string retiredArtifact = completedResult.at("media").at("artifact_id").get<std::string>();
    REQUIRE(std::filesystem::exists(retiredPath));

    const Json running = provider.submit(
        "listen", {{"start_seconds", 600.0}, {"duration_seconds", 0.1}},
        project, repository.path(), revoked);
    REQUIRE(running.value("accepted", false));
    const auto activeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (provider.stats().activeJobs == 0 && std::chrono::steady_clock::now() < activeDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(provider.stats().activeJobs == 1);
    const Json queued = provider.submit(
        "observe", {{"width", 640}, {"height", 360}},
        project, repository.path(), revoked);
    REQUIRE(queued.value("accepted", false));
    const Json peerJob = provider.submit(
        "listen", {{"duration_seconds", 0.01}},
        project, repository.path(), survivor);
    REQUIRE(peerJob.value("accepted", false));

    provider.revokeClient(revoked.clientId);
    for (const Json* accepted : {&completed, &running, &queued}) {
        const Json status = provider.submit(
            "observation.status", {{"job_id", accepted->at("job_id")}},
            project, repository.path(), revoked);
        CHECK(status.value("state", "") == "cancelled");
    }
    CHECK_FALSE(std::filesystem::exists(retiredPath));
    const Json deniedChunk = provider.submit("media.chunk",
        {{"job_id", completed.at("job_id")}, {"artifact_id", retiredArtifact},
         {"offset", 0}, {"max_bytes", 64}},
        project, repository.path(), revoked);
    CHECK(deniedChunk.at("error").at("code") == "NOT_FOUND");

    const Json peerResult = waitFor(provider, peerJob, project, repository.path(), survivor);
    CHECK(peerResult.at("frame_count") == 480);
    CHECK(std::filesystem::exists(peerResult.at("media").at("path").get<std::string>()));
    const auto idleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (provider.stats().activeJobs != 0 && std::chrono::steady_clock::now() < idleDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(provider.stats().activeJobs == 0);
    const Json lateStatus = provider.submit("observation.status",
        {{"job_id", running.at("job_id")}}, project, repository.path(), revoked);
    CHECK(lateStatus.value("state", "") == "cancelled");
    std::size_t retainedFiles = 0;
    for (const auto& entry : std::filesystem::directory_iterator(repository.path() / ".observation-cache")) {
        if (entry.is_regular_file()) ++retainedFiles;
    }
    CHECK(retainedFiles == 1); // Only the surviving client's WAV remains.
}

TEST_CASE("bus solo keeps a sidechain-only source active while isolating its audio") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = make_demo_project(DemoVariant::filter, true);
    project.revisionId = "sidechain-observation";
    const ClientContext client = observer("sidechain-client");
    const Json fullContext = provider.submit(
        "listen", {{"signal", "bus"}, {"bus_id", kDemoChordBusTrackId},
                   {"duration_seconds", 0.8}, {"sample_rate", 48'000}, {"format", "float32"}},
        project, repository.path(), client);
    REQUIRE(fullContext.value("accepted", false));
    const Json fullResult = waitFor(provider, fullContext, project, repository.path(), client);

    const Json soloBus = provider.submit(
        "listen", {{"signal", "bus"}, {"bus_id", kDemoChordBusTrackId}, {"solo", true},
                   {"duration_seconds", 0.8}, {"sample_rate", 48'000}, {"format", "float32"}},
        project, repository.path(), client);
    REQUIRE(soloBus.value("accepted", false));
    const Json soloResult = waitFor(provider, soloBus, project, repository.path(), client);
    CHECK(soloResult.at("signal_point").get<std::string>() == std::string(kDemoChordBusTrackId));
    std::vector<std::string> selectedTracks = soloResult.at("selected_tracks").get<std::vector<std::string>>();
    CHECK(std::find(selectedTracks.begin(), selectedTracks.end(), std::string(kDemoKickTrackId)) ==
          selectedTracks.end());
    CHECK(std::find(selectedTracks.begin(), selectedTracks.end(), std::string(kDemoChordBusTrackId)) !=
          selectedTracks.end());
    CHECK(readBytes(fullResult.at("media").at("path").get<std::string>()) ==
          readBytes(soloResult.at("media").at("path").get<std::string>()));

    const Json deviceTap = provider.submit(
        "listen", {{"signal", "device"}, {"device_id", "demo.chord_bus.filter"},
                   {"stage", "after"}, {"duration_seconds", 0.05}},
        project, repository.path(), client);
    REQUIRE(deviceTap.value("accepted", false));
    const Json deviceResult = waitFor(provider, deviceTap, project, repository.path(), client);
    CHECK(deviceResult.at("signal_point") == "demo.chord_bus.filter");
    CHECK(deviceResult.at("media").at("mime_type") == "audio/wav");
}

TEST_CASE("listen work can be cancelled without publishing a partial artifact") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const Project project = make_demo_project(DemoVariant::dry, false);
    const ClientContext client = observer("cancel-client");
    const Json accepted = provider.submit(
        "listen", {{"start_seconds", 600.0}, {"duration_seconds", 0.1}},
        project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const auto id = accepted.at("observation_id").get<std::string>();
    const Json cancellation = provider.submit("observation.cancel", {{"observation_id", id}},
                                              project, repository.path(), client);
    CHECK(cancellation.value("cancelled", false));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        const Json status = provider.submit("observation.status", {{"observation_id", id}},
                                            project, repository.path(), client);
        if (status.value("state", "") == "cancelled") break;
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK_FALSE(std::filesystem::exists(repository.path() / ".observation-cache" / (id + ".wav")));
}

TEST_CASE("completed observation artifacts expire and become unavailable") {
    TemporaryRepository repository;
    ObservationProviderOptions options;
    options.artifactLifetime = std::chrono::seconds(1);
    IndependentObservationProvider provider(options);
    const Project project = make_demo_project(DemoVariant::dry, false);
    const ClientContext client = observer("expiry-client");
    const Json accepted = provider.submit("observe", {{"width", 640}, {"height", 360}},
                                          project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json result = waitFor(provider, accepted, project, repository.path(), client);
    const auto imagePath = std::filesystem::path(result.at("media").at("path").get<std::string>());
    REQUIRE(std::filesystem::exists(imagePath));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (;;) {
        const Json status = provider.submit("observation.status",
                                            {{"observation_id", accepted.at("observation_id")}},
                                            project, repository.path(), client);
        if (status.contains("error")) {
            CHECK(status.at("error").at("code") == "NOT_FOUND");
            break;
        }
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    while (std::filesystem::exists(imagePath) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_FALSE(std::filesystem::exists(imagePath));
}

TEST_CASE("listen preserves native-rate managed asset source cuts at a different project rate") {
    TemporaryRepository repository;
    const std::uint32_t sourceRate = 44'100;
    const std::uint32_t projectRate = 48'000;
    std::vector<Stereo> source(sourceRate);
    for (std::size_t index = 0; index < source.size(); ++index) {
        const double sample = std::sin(static_cast<double>(index) * 0.017) * 0.55 +
                              std::cos(static_cast<double>(index) * 0.0031) * 0.2;
        source[index] = {static_cast<float>(sample), static_cast<float>(sample * -0.73)};
    }

    const auto stagedPath = repository.path() / "native-44100.wav";
    const auto written = write_wav(stagedPath, source, sourceRate, WavEncoding::float32);
    REQUIRE(written);
    const std::string contentHash = sha256Hex(readBytes(stagedPath));
    const auto assetDirectory = repository.path() / "assets";
    std::filesystem::create_directories(assetDirectory);
    std::filesystem::rename(stagedPath, assetDirectory / contentHash);

    Project project;
    project.id = "observation.native-rate-project";
    project.name = "Native-rate source-cut regression";
    project.sampleRate = projectRate;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    Track master;
    master.id = "observation.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 1;
    Track audio;
    audio.id = "observation.audio";
    audio.name = "44.1 kHz source";
    audio.kind = TrackKind::audio;
    audio.outputId = master.id;
    audio.order = 0;
    project.tracks = {master, audio};
    Asset asset;
    asset.id = "observation.managed-audio";
    asset.contentHash = contentHash;
    asset.mediaType = "audio/wav";
    asset.uri = "assets/" + contentHash;
    asset.sampleRate = sourceRate;
    asset.channels = 2;
    asset.frames = source.size();
    project.assets.push_back(asset);
    Clip clip;
    clip.id = "observation.cut-clip";
    clip.trackId = audio.id;
    clip.start = MusicalTime{2, 1};
    clip.length = MusicalTime{1, 1};
    clip.assetId = asset.id;
    clip.sourceStartFrame = 11'025;
    clip.sourceEndFrame = 33'075;
    project.clips.push_back(clip);

    const std::uint64_t selectedStart = 48'000;
    const std::uint64_t selectedFrames = 24'000;
    auto nativeAssets = load_project_assets(
        project, repository.path(), AssetLoadOptions{0U, 100'000, 100'000, false});
    REQUIRE(nativeAssets);
    REQUIRE(nativeAssets->at(asset.id).sampleRate == sourceRate);
    auto views = make_audio_asset_views(*nativeAssets);
    EngineCompileOptions compileOptions;
    compileOptions.assets = std::span<const AudioAssetView>(views);
    EngineConfig engineConfig;
    engineConfig.sampleRate = projectRate;
    engineConfig.maxFrames = 512;
    std::string compileError;
    auto engine = Engine::compile(project, engineConfig, compileOptions, &compileError);
    REQUIRE_MESSAGE(engine != nullptr, compileError);

    std::vector<float> left(engineConfig.maxFrames);
    std::vector<float> right(engineConfig.maxFrames);
    std::uint64_t remaining = selectedStart;
    while (remaining > 0) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(remaining, engineConfig.maxFrames));
        REQUIRE(engine->render(left.data(), right.data(), count));
        remaining -= count;
    }
    std::vector<Stereo> expected;
    expected.reserve(static_cast<std::size_t>(selectedFrames));
    remaining = selectedFrames;
    while (remaining > 0) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(remaining, engineConfig.maxFrames));
        REQUIRE(engine->render(left.data(), right.data(), count));
        for (std::uint32_t index = 0; index < count; ++index) {
            expected.push_back({left[index], right[index]});
        }
        remaining -= count;
    }

    IndependentObservationProvider provider;
    const ClientContext client = observer("native-rate-client");
    const Json accepted = provider.submit(
        "listen", {{"signal", "master"}, {"start_frame", selectedStart},
                   {"duration_seconds", 0.5}, {"sample_rate", projectRate}, {"format", "float32"}},
        project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json result = waitFor(provider, accepted, project, repository.path(), client);
    CHECK(result.at("frame_start") == selectedStart);
    CHECK(result.at("frame_end") == selectedStart + selectedFrames);
    CHECK(result.at("pre_roll_frames") == selectedStart);
    const auto observed = decode_audio_file(result.at("media").at("path").get<std::string>());
    REQUIRE(observed);
    REQUIRE(observed->sampleRate == projectRate);
    REQUIRE(observed->samples.size() == expected.size());

    CHECK(expected.front().l != doctest::Approx(0.0));
    CHECK(expected.back().r != doctest::Approx(0.0));
    CHECK(observed->samples.front().l == doctest::Approx(expected.front().l).epsilon(1e-6));
    CHECK(observed->samples.front().r == doctest::Approx(expected.front().r).epsilon(1e-6));
    CHECK(observed->samples.back().l == doctest::Approx(expected.back().l).epsilon(1e-6));
    CHECK(observed->samples.back().r == doctest::Approx(expected.back().r).epsilon(1e-6));
    double maximumError = 0.0;
    for (std::size_t index = 0; index < expected.size(); ++index) {
        maximumError = std::max(maximumError,
            std::max(std::abs(static_cast<double>(observed->samples[index].l) - expected[index].l),
                     std::abs(static_cast<double>(observed->samples[index].r) - expected[index].r)));
    }
    CHECK(maximumError < 1e-6);
}
TEST_CASE("analyze returns same-window PCM metrics and inspectable pathless WAV/PNG chunks") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = make_demo_project(DemoVariant::dry, false);
    project.revisionId = "analysis-candidate";
    ClientContext client = observer("analysis-client");
    client.audioMediaAllowed = true;
    client.localFileRefsAllowed = false;
    Json params{
        {"idempotency_key", "analysis-submit-01"},
        {"branch", "main"}, {"revision", project.revisionId},
        {"start_frame", 0}, {"end_frame", 24'000},
        {"signal", {{"kind", "master"}}},
        {"sample_rate", 48'000}, {"gain_db", -3.0}, {"format", "float32"},
        {"channel", "mid"},
        {"outputs", Json::array({"audio", "metrics", "routing", "envelope", "midi", "automation"})},
        {"views", Json::array({"waveform", "spectrum"})}, {"width", 640}, {"height", 360},
        {"taps", Json::array({"demo.mid_saw.synth/voice/0/out", "demo.chord_bus.envelope/out"})},
        {"tap_preview_points", 2},
    };

    const Json accepted = provider.submit("analyze", params, project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json replay = provider.submit("analyze", params, project, repository.path(), client);
    CHECK(replay.at("job_id") == accepted.at("job_id"));
    Json changed = params;
    changed["seed"] = 123;
    const Json conflict = provider.submit("analyze", changed, project, repository.path(), client);
    REQUIRE(conflict.contains("error"));
    CHECK(conflict.at("error").at("code") == "IDEMPOTENCY_KEY_REUSED");

    const Json result = waitFor(provider, accepted, project, repository.path(), client);
    CHECK(result.at("heard") == false);
    CHECK(result.at("revision") == project.revisionId);
    CHECK(result.at("seed") == EngineConfig{}.seed);
    CHECK(result.at("frame_start") == 0);
    CHECK(result.at("frame_end") == 24'000);
    CHECK(result.at("metrics").at("sample_rate") == 48'000);
    CHECK(result.at("channel") == "mid");
    CHECK(result.at("metrics").at("frame_count") == 24'000);
    CHECK(result.at("metrics").at("peak").get<double>() > 0.0);
    CHECK(result.at("outputs").at("routing").contains("nodes"));
    CHECK(result.at("outputs").at("midi").contains("notes"));
    CHECK(result.at("outputs").at("envelope").at("probes").size() == 1);
    CHECK(result.at("outputs").at("envelope").at("probes").at(0).at("gain_applied") == false);
    REQUIRE(result.at("taps").size() == 2);
    CHECK(result.at("taps").at(0).at("sample_preview").size() == 2);
    CHECK(result.at("taps").at(0).at("sample_preview").at(0).contains("voice_token"));
    CHECK(result.at("taps").at(0).at("gain_applied") == false);
    REQUIRE(result.at("views").size() == 2);
    REQUIRE(result.at("artifacts").size() == 3);
    for (const auto& view : result.at("views")) {
        const auto& axes = view.at("coordinate_transform");
        CHECK(axes.at("channel") == "mid");
        CHECK(axes.at("signal") == "master");
        CHECK(axes.at("view") == view.at("view"));
    }
    for (const auto& artifact : result.at("artifacts")) {
        CHECK_FALSE(artifact.contains("path"));
    }
    CHECK(result.at("modality_activity").at("audio") == "generated");
    CHECK(result.at("modality_activity").at("image") == "generated");

    Json audio;
    Json image;
    for (const auto& artifact : result.at("artifacts")) {
        if (artifact.at("mime_type") == "audio/wav") audio = artifact;
        if (artifact.at("mime_type") == "image/png") image = artifact;
    }
    REQUIRE_FALSE(audio.is_null());
    REQUIRE_FALSE(image.is_null());
    const auto wavBytes = fetchArtifact(provider, accepted, audio, project, repository.path(), client);
    REQUIRE(wavBytes.size() > 44);
    CHECK(std::string(wavBytes.begin(), wavBytes.begin() + 4) == "RIFF");
    CHECK(std::string(wavBytes.begin() + 8, wavBytes.begin() + 12) == "WAVE");
    CHECK(sha256Hex(wavBytes) == audio.at("sha256").get<std::string>());

    const auto pngBytes = fetchArtifact(provider, accepted, image, project, repository.path(), client);
    const std::array<unsigned char, 8> signature{137, 80, 78, 71, 13, 10, 26, 10};
    REQUIRE(pngBytes.size() > 24);
    CHECK(std::equal(signature.begin(), signature.end(), pngBytes.begin()));
    CHECK(sha256Hex(pngBytes) == image.at("sha256").get<std::string>());
    const ClientContext other = observer("analysis-other-client");
    const Json denied = provider.submit("media.chunk",
        {{"job_id", accepted.at("job_id")}, {"artifact_id", audio.at("artifact_id")},
         {"offset", 0}, {"max_bytes", 1024}}, project, repository.path(), other);
    REQUIRE(denied.contains("error"));
    CHECK(denied.at("error").at("code") == "NOT_FOUND");
}

TEST_CASE("analyze voice probe drains preroll and preserves requested window samples") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = make_demo_project(DemoVariant::dry, false);
    project.revisionId = "voice-probe-preroll";
    const ClientContext client = observer("voice-probe-preroll-client");
    constexpr std::uint64_t startFrame = 1'536'000; // 17:1 at 48 kHz / 120 BPM.
    constexpr std::uint64_t endFrame = 1'920'000; // 21:1.
    const std::string probeId = "demo.mid_saw.synth/voice/0/out";
    const Json params{
        {"idempotency_key", "voice-probe-preroll-01"},
        {"branch", "main"}, {"revision", project.revisionId},
        {"start_frame", startFrame}, {"end_frame", endFrame},
        {"signal", {{"kind", "probe"}, {"probe_id", probeId}}},
        {"outputs", Json::array({"metrics"})},
        {"taps", Json::array({probeId})}, {"tap_preview_points", 256},
    };
    const Json accepted = provider.submit("analyze", params, project, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json result = waitFor(provider, accepted, project, repository.path(), client,
                                std::chrono::seconds{120});
    CHECK(result.at("frame_start") == startFrame);
    CHECK(result.at("frame_end") == endFrame);
    CHECK(result.at("frame_count") == endFrame - startFrame);
    REQUIRE(result.at("taps").size() == 1); // Primary probe and taps share one capture.
    const Json& tap = result.at("taps").at(0);
    CHECK(tap.at("probe_id") == probeId);
    CHECK(tap.at("kind") == "stereo");
    CHECK(tap.at("frame_start") == startFrame);
    CHECK(tap.at("frame_end") == endFrame);
    CHECK(tap.at("frame_count") == endFrame - startFrame);
    CHECK(tap.at("dropped_frames") == 0);
    REQUIRE(tap.at("sample_preview").size() == 256);
    const auto& preview = tap.at("sample_preview");
    CHECK(preview.front().at("timeline_frame") == startFrame);
    CHECK(preview.front().at("monotonic_frame") == startFrame);
    CHECK(preview.front().contains("voice_token"));
    CHECK(preview.back().at("timeline_frame") == endFrame - 1);
    CHECK(preview.back().at("monotonic_frame") == endFrame - 1);
    CHECK(std::any_of(preview.begin(), preview.end(),
        [](const Json& sample) { return sample.value("active", false); }));
}

TEST_CASE("analyze and compare metric time series use absolute nonzero window frames") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project reference = make_demo_project(DemoVariant::dry, false);
    reference.revisionId = "metric-window-reference";
    reference.sampleRate = 8'000;
    Project candidate = reference;
    candidate.revisionId = "metric-window-candidate";
    const ClientContext client = observer("metric-window-client");
    constexpr std::uint64_t startFrame = 256'000; // 17:1 at 8 kHz / 120 BPM.
    constexpr std::uint64_t endFrame = 320'000; // 21:1.
    constexpr std::uint64_t frameCount = endFrame - startFrame;
    const std::array<std::string_view, 3> seriesNames{
        "levels", "momentary_loudness", "short_term_loudness"};
    auto checkSeries = [&](const Json& metrics) {
        for (const std::string_view name : seriesNames) {
            const Json& series = metrics.at(std::string(name));
            CHECK_FALSE(series.empty());
            if (series.empty()) continue;
            CHECK(series.front().at("start_frame") == startFrame);
            CHECK(series.front().at("offset_start_frame") == 0);
            CHECK(series.back().at("end_frame") == endFrame);
            CHECK(series.back().at("offset_end_frame") == frameCount);
            for (const auto& point : series) {
                const auto offsetStart = point.at("offset_start_frame").get<std::uint64_t>();
                const auto offsetEnd = point.at("offset_end_frame").get<std::uint64_t>();
                CHECK(point.at("start_frame") == startFrame + offsetStart);
                CHECK(point.at("end_frame") == startFrame + offsetEnd);
                CHECK(point.at("start_frame").get<std::uint64_t>() >= startFrame);
                CHECK(point.at("end_frame").get<std::uint64_t>() <= endFrame);
                CHECK(offsetEnd > offsetStart);
            }
        }
    };

    const Json analyzeParams{
        {"idempotency_key", "metric-window-analyze"},
        {"branch", "main"}, {"revision", reference.revisionId},
        {"start_frame", startFrame}, {"end_frame", endFrame},
        {"sample_rate", 8'000}, {"signal", {{"kind", "master"}}},
        {"outputs", Json::array({"metrics"})},
    };
    const Json analyzeAccepted = provider.submit(
        "analyze", analyzeParams, reference, repository.path(), client);
    REQUIRE(analyzeAccepted.value("accepted", false));
    const Json analyzeResult = waitFor(
        provider, analyzeAccepted, reference, repository.path(), client,
        std::chrono::seconds{120});
    CHECK(analyzeResult.at("frame_start") == startFrame);
    CHECK(analyzeResult.at("frame_end") == endFrame);
    checkSeries(analyzeResult.at("metrics"));

    const std::array<Project, 2> snapshots{reference, candidate};
    const ClientContext studio = ClientContext::trustedStudio();
    const Json compareParams{
        {"idempotency_key", "metric-window-compare"},
        {"members", Json::array({
            Json{{"member_id", "reference"}, {"branch", "main"},
                 {"revision", reference.revisionId}, {"preview", false}, {"committed", true}},
            Json{{"member_id", "candidate"}, {"branch", "main"},
                 {"revision", candidate.revisionId}, {"preview", false}, {"committed", true}},
        })},
        {"start_frame", startFrame}, {"end_frame", endFrame},
        {"sample_rate", 8'000}, {"signal", {{"kind", "master"}}},
        {"outputs", Json::array({"metrics"})},
    };
    const Json compareAccepted = provider.submitGroup(
        "compare", compareParams, snapshots, repository.path(), studio);
    REQUIRE(compareAccepted.value("accepted", false));
    const Json compareResult = waitFor(
        provider, compareAccepted, reference, repository.path(), studio,
        std::chrono::seconds{120});
    REQUIRE(compareResult.at("members").size() == 2);
    for (const auto& member : compareResult.at("members")) {
        CHECK(member.at("frame_start") == startFrame);
        CHECK(member.at("frame_end") == endFrame);
        checkSeries(member.at("metrics"));
    }
}

TEST_CASE("compare keeps immutable member provenance and exposes audition PCM only through trusted accessor") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project original = make_demo_project(DemoVariant::dry, false);
    original.revisionId = "compare-original";
    Project candidate = original;
    candidate.revisionId = original.revisionId;
    const auto midSaw = std::find_if(candidate.tracks.begin(), candidate.tracks.end(),
        [](const Track& track) { return track.id == kDemoMidSawTrackId; });
    REQUIRE(midSaw != candidate.tracks.end());
    midSaw->faderDb -= 3.0;
    const std::array<Project, 2> snapshots{original, candidate};
    const ClientContext client = ClientContext::trustedStudio();
    Json params{
        {"idempotency_key", "compare-submit-01"},
        {"seed", 17},
        {"members", Json::array({
            Json{{"member_id", "original"}, {"branch", "main"}, {"revision", original.revisionId},
                 {"preview", false}, {"committed", true}},
            Json{{"member_id", "candidate"}, {"branch", "review"},
                 {"revision", original.revisionId}, {"base_revision", original.revisionId},
                 {"transaction_id", "transaction-compare-1"}, {"preview", true}, {"committed", false}},
        })},
        {"start_frame", 0}, {"end_frame", 24'000}, {"signal", {{"kind", "master"}}},
        {"outputs", Json::array({"metrics"})},
        {"match", {{"enabled", true}, {"true_peak_ceiling_dbtp", -1.0},
                   {"silence_gate_lufs", -70.0}, {"minimum_window_ms", 400}}},
        {"difference", {{"reference_index", 0}, {"candidate_index", 1},
                        {"reference_start_frame", 0}, {"candidate_start_frame", 0},
                        {"frame_count", 24'000}, {"candidate_gain", 1.0},
                        {"sign", "reference_minus_candidate"}}},
        {"audition_group", true},
    };
    const Json accepted = provider.submitGroup("compare", params, snapshots, repository.path(), client);
    REQUIRE(accepted.value("accepted", false));
    const Json replay = provider.submitGroup("compare", params, snapshots, repository.path(), client);
    CHECK(replay.at("job_id") == accepted.at("job_id"));
    Json changed = params;
    changed["seed"] = 18;
    const Json conflict = provider.submitGroup("compare", changed, snapshots, repository.path(), client);
    REQUIRE(conflict.contains("error"));
    CHECK(conflict.at("error").at("code") == "IDEMPOTENCY_KEY_REUSED");

    const Json result = waitFor(provider, accepted, original, repository.path(), client);
    CHECK(result.at("group_id") == accepted.at("group_id"));
    CHECK(result.at("observation_id") == result.at("job_id"));
    REQUIRE(result.at("members").size() == 2);
    CHECK(result.at("seed") == 17);
    CHECK(result.at("members").at(0).at("member_id") == "original");
    CHECK(result.at("members").at(0).at("revision") == original.revisionId);
    CHECK(result.at("members").at(0).at("committed") == true);
    CHECK(result.at("members").at(0).at("seed") == 17);
    CHECK(result.at("members").at(1).at("member_id") == "candidate");
    CHECK(result.at("members").at(1).at("revision") == original.revisionId);
    CHECK(result.at("members").at(1).at("preview") == true);
    CHECK(result.at("members").at(1).at("seed") == 17);
    CHECK(result.at("members").at(1).at("base_revision") == original.revisionId);
    CHECK(result.at("members").at(1).at("transaction_id") == "transaction-compare-1");
    CHECK(result.at("members").at(1).at("committed") == false);
    CHECK(result.at("difference").at("frame_count") == 24'000);
    CHECK(result.at("difference").at("candidate_gain") == doctest::Approx(1.0));
    CHECK(result.at("match").at("coefficients").size() == 2);
    CHECK(result.at("heard") == false);

    const auto audition = provider.auditionGroup(accepted.at("job_id").get<std::string>(),
                                                 client, repository.path());
    REQUIRE(audition);
    CHECK((*audition)->member_count() == 2);
    CHECK((*audition)->sample_rate() == 48'000);
    CHECK((*audition)->frame_count() == 24'000);
    const ClientContext untrusted = observer("compare-untrusted");
    CHECK_FALSE(provider.auditionGroup(accepted.at("job_id").get<std::string>(),
                                      untrusted, repository.path()));
}

TEST_CASE("analyze seed is applied to Engine renders, reproducible, and strictly typed") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = make_demo_project(DemoVariant::dry, false);
    project.revisionId = "seeded-analysis";
    const auto snarePattern = std::find_if(project.patterns.begin(), project.patterns.end(),
        [](const Pattern& pattern) { return pattern.id == "demo.snare.pattern"; });
    REQUIRE(snarePattern != project.patterns.end());
    REQUIRE(!snarePattern->notes.empty());
    snarePattern->notes.front().start = MusicalTime{0, 1};
    for (Device& device : project.devices) {
        if (device.kind == "synth") device.seed = 0;
    }
    ClientContext client = observer("seed-client");
    client.audioMediaAllowed = true;
    const Json baseParams{
        {"branch", "main"}, {"revision", project.revisionId},
        {"start_frame", 4'800}, {"end_frame", 16'800},
        {"signal", {{"kind", "master"}}}, {"sample_rate", 48'000},
        {"format", "float32"}, {"outputs", Json::array({"audio"})},
    };
    std::size_t invalidIndex = 0;
    auto rejected = [&](const Json& extra) {
        Json params = baseParams;
        params["idempotency_key"] = "invalid-seed-" + std::to_string(++invalidIndex);
        for (auto it = extra.begin(); it != extra.end(); ++it) params[it.key()] = it.value();
        const Json response = provider.submit("analyze", params, project, repository.path(), client);
        return response.contains("error") && response.at("error").at("code") == "INVALID_PARAMS";
    };
    CHECK(rejected(Json{{"seed", nullptr}}));
    CHECK(rejected(Json{{"seed", -1}}));
    CHECK(rejected(Json{{"seed", "1"}}));
    CHECK(rejected(Json{{"seed", Json::parse("18446744073709551616")}}));
    CHECK(rejected(Json{{"sample_rate", nullptr}}));
    CHECK(rejected(Json{{"sample_rate", "48000"}}));
    CHECK(rejected(Json{{"sample_rate", -1}}));
    CHECK(rejected(Json{{"sample_rate", 48'000.0}}));
    CHECK(rejected(Json{{"sample_rate", 4'294'967'296ULL}}));

    auto render = [&](std::uint64_t seed, std::string key) {
        Json params = baseParams;
        params["idempotency_key"] = std::move(key);
        params["seed"] = seed;
        const Json accepted = provider.submit("analyze", params, project, repository.path(), client);
        REQUIRE(accepted.value("accepted", false));
        const Json result = waitFor(provider, accepted, project, repository.path(), client);
        CHECK(result.at("seed") == seed);
        CHECK(result.at("pre_roll_frames") == 4'800);
        REQUIRE(result.at("artifacts").size() == 1);
        return fetchArtifact(provider, accepted, result.at("artifacts").at(0),
                             project, repository.path(), client);
    };
    const auto zeroSeed = render(0, "seed-zero-a");
    const auto repeatedZeroSeed = render(0, "seed-zero-b");
    const auto nonzeroSeed = render(7, "seed-seven");
    CHECK(zeroSeed == repeatedZeroSeed);
    CHECK(zeroSeed != nonzeroSeed);
}

TEST_CASE("realtime pressure bounds active observations and saturated queue recovers after cancellation") {
    TemporaryRepository repository;
    ObservationProviderOptions options;
    options.workerCount = 2;
    options.maxQueuedJobs = 1;
    IndependentObservationProvider provider(options);
    const Project project = make_demo_project(DemoVariant::dry, false);
    const ClientContext client = observer("pressure-client");
    const Json longParams{{"start_seconds", 600.0}, {"duration_seconds", 0.01},
                          {"sample_rate", 96'000}, {"format", "float32"}};
    const Json first = provider.submit("listen", longParams, project, repository.path(), client);
    REQUIRE(first.value("accepted", false));
    const auto firstActiveDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (provider.stats().activeJobs < 1 &&
           std::chrono::steady_clock::now() < firstActiveDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(provider.stats().activeJobs == 1);
    const Json second = provider.submit("listen", longParams, project, repository.path(), client);
    REQUIRE(second.value("accepted", false));
    const auto activeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (provider.stats().activeJobs < 2 && std::chrono::steady_clock::now() < activeDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(provider.stats().activeJobs == 2);

    const Json queued = provider.submit("listen", longParams, project, repository.path(), client);
    REQUIRE(queued.value("accepted", false));
    CHECK(provider.stats().queuedJobs == 1);
    const Json saturated = provider.submit("listen", longParams, project, repository.path(), client);
    REQUIRE(saturated.contains("error"));
    CHECK(saturated.at("error").at("code") == "BUSY");

    provider.setRealtimePressure(true);
    const auto pressureDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (provider.stats().pressureWaiters == 0 &&
           std::chrono::steady_clock::now() < pressureDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const auto pressured = provider.stats();
    CHECK(pressured.realtimePressure);
    CHECK(pressured.effectiveConcurrency == 1);
    CHECK(pressured.pressureWaiters >= 1);
    CHECK(pressured.pressureWaits >= 1);
    CHECK(pressured.pressureLimitedJobs >= 1);

    for (const Json* accepted : {&first, &second, &queued}) {
        const Json cancelled = provider.submit("observation.cancel",
            {{"observation_id", accepted->at("observation_id")}}, project, repository.path(), client);
        CHECK(cancelled.value("cancelled", false));
    }
    provider.setRealtimePressure(false);
    const auto recoveryDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((provider.stats().activeJobs != 0 || provider.stats().queuedJobs != 0) &&
           std::chrono::steady_clock::now() < recoveryDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(provider.stats().activeJobs == 0);
    CHECK(provider.stats().queuedJobs == 0);
    CHECK(provider.stats().effectiveConcurrency == 2);

    const Json recovery = provider.submit("listen",
        {{"duration_seconds", 0.01}, {"sample_rate", 48'000}},
        project, repository.path(), client);
    REQUIRE(recovery.value("accepted", false));
    const Json recovered = waitFor(provider, recovery, project, repository.path(), client);
    CHECK(recovered.at("frame_count") == 480);
}
TEST_CASE("offline observation listen and analysis reject later DSP faults without exposing device IDs") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    const std::vector<Stereo> sourceSamples(
        2'048, Stereo{std::numeric_limits<float>::max(),
                      std::numeric_limits<float>::max()});
    const auto stagingPath = repository.path() / "fault-source.wav";
    auto sourceWriter = WavWriter::open(
        stagingPath, WavOptions{48'000, WavEncoding::float32, sourceSamples.size(), false});
    REQUIRE(sourceWriter);
    REQUIRE(sourceWriter->write(sourceSamples));
    REQUIRE(sourceWriter->close());
    const std::string contentHash = sha256Hex(readBytes(stagingPath));
    const auto assetsDirectory = repository.path() / "assets";
    std::filesystem::create_directories(assetsDirectory);
    const auto sourcePath = assetsDirectory / contentHash;
    std::filesystem::rename(stagingPath, sourcePath);

    Project project;
    project.id = "observation.fault.project";
    project.name = "Observation DSP fault";
    project.revisionId = "observation.fault.revision";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    Asset asset;
    asset.id = "observation.fault.asset";
    asset.contentHash = contentHash;
    asset.mediaType = "audio/wav";
    asset.uri = (std::filesystem::path("assets") / contentHash).generic_string();
    asset.sampleRate = 48'000;
    asset.channels = 2;
    asset.frames = sourceSamples.size();
    project.assets.push_back(asset);
    Track master;
    master.id = "observation.fault.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track voice;
    voice.id = "observation.fault.voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"observation.fault.rack.a", "observation.fault.rack.b"};
    project.tracks = {master, voice};
    for (const std::string_view suffix : {"a", "b"}) {
        Device rack;
        rack.id = "observation.fault.rack." + std::string(suffix);
        rack.kind = "drums";
        rack.assetIds = {asset.id};
        SamplePad pad;
        pad.id = "observation.fault.pad." + std::string(suffix);
        pad.key = 60;
        pad.assetId = asset.id;
        pad.endFrame = sourceSamples.size();
        pad.rootKey = 60;
        pad.gain = 4.0;
        rack.pads.push_back(pad);
        project.devices.push_back(rack);
    }
    Pattern pattern;
    pattern.id = "observation.fault.pattern";
    pattern.loopDuration = MusicalTime{8, 1};
    Note note;
    note.id = "observation.fault.note";
    note.start = MusicalTime{1, 1};
    note.length = MusicalTime{8, 1};
    note.pitch = 60;
    note.velocity = 1.0;
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "observation.fault.clip";
    clip.trackId = voice.id;
    clip.length = MusicalTime{8, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);
    const ClientContext client = observer("observation-fault-client");

    const auto waitForFailure = [&](const Json& accepted) {
        const std::string id = accepted.at("observation_id").get<std::string>();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (;;) {
            const Json status = provider.submit(
                "observation.status", {{"observation_id", id}},
                project, repository.path(), client);
            const std::string state = status.value("state", "failed");
            if (state == "failed" || state == "completed" || state == "cancelled")
                return status;
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("faulted observation did not reach a terminal state");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };
    const auto checkFailure = [](const Json& status) {
        CHECK(status.at("state") == "failed");
        CHECK(status.at("error").at("code") == "OBSERVATION_FAILED");
        const std::string errorMessage =
            status.at("error").at("message").get<std::string>();
        INFO("observation failure message: " << errorMessage);
        CHECK(errorMessage.find("DSP fault") != std::string::npos);
        CHECK(errorMessage.find("observation.fault.rack") == std::string::npos);
    };

    const Json listen = provider.submit("listen",
        {{"signal", "master"}, {"duration_seconds", 0.52}, {"sample_rate", 48'000}},
        project, repository.path(), client);
    REQUIRE(listen.value("accepted", false));
    const Json listenStatus = waitForFailure(listen);
    checkFailure(listenStatus);
    CHECK(listenStatus.value("progress", 0.0) > 0.3);

    const Json analysis = provider.submit("analyze",
        {{"idempotency_key", "observation-fault-analysis"},
         {"branch", "main"}, {"revision", project.revisionId},
         {"start_frame", 0}, {"end_frame", 24'512}, {"sample_rate", 48'000},
         {"signal", {{"kind", "master"}}}, {"outputs", Json::array({"audio"})}},
        project, repository.path(), client);
    REQUIRE(analysis.value("accepted", false));
    const Json analysisStatus = waitForFailure(analysis);
    checkFailure(analysisStatus);
    CHECK(analysisStatus.value("progress", 0.0) > 0.2);

    const auto artifactRoot = repository.path() / ".observation-cache";
    if (std::filesystem::exists(artifactRoot))
        CHECK(std::filesystem::is_empty(artifactRoot));
}
