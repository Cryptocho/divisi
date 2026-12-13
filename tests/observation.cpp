#include <divisi/demo.hpp>
#include <divisi/media.hpp>
#include <openssl/evp.h>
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
#include <iomanip>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sstream>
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
    return client;
}

[[nodiscard]] Json waitFor(IndependentObservationProvider& provider, const Json& accepted,
                           const Project& project, const std::filesystem::path& root,
                           const ClientContext& client) {
    const std::string id = accepted.at("observation_id").get<std::string>();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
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
} // namespace

TEST_CASE("offline listen publishes a bounded WAV with immutable revision provenance") {
    TemporaryRepository repository;
    IndependentObservationProvider provider;
    Project project = make_demo_project(DemoVariant::dry, false);
    project.revisionId = "candidate-revision-17";
    const ClientContext client = observer("listen-client");

    const auto rogueOutput = repository.path() / "caller-output.wav";
    const Json accepted = provider.submit(
        "listen", {{"signal", "master"}, {"duration_seconds", 0.12},
                   {"sample_rate", 48'000}, {"format", "float32"}, {"gain_db", -3.0},
                   {"output_path", rogueOutput.string()}},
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
    const Json unsupported = provider.submit("analyze", Json::object(), project,
                                             repository.path(), client);
    CHECK(unsupported.at("error").at("code") == "UNSUPPORTED_METHOD");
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
