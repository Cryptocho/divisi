#include <divisi/demo.hpp>
#include <divisi/media.hpp>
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
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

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
