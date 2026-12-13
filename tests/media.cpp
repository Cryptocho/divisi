#include <divisi/demo.hpp>
#include <divisi/media.hpp>

#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>
#include <fstream>
#include <iterator>

#include <cmath>
#include <memory>
#include <span>
#include <utility>

namespace {
using namespace divisi;

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("divisi-media-" + std::to_string(stamp));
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

[[nodiscard]] std::vector<Stereo> source_samples() {
    return {{0.0F, 0.5F}, {1.0F, -1.0F}, {0.25F, -0.25F}, {-0.5F, 0.5F}};
}

[[nodiscard]] std::vector<char> file_bytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::unique_ptr<Engine> compile_demo() {
    const Project project = make_demo_project(DemoVariant::dry, false);
    EngineConfig config{48'000.0, 64, 0x12345678ULL};
    std::string error;
    return Engine::compile(project, config, {}, &error);
}
} // namespace

TEST_CASE("audio decoding applies source-frame trim before deterministic rate conversion") {
    TemporaryDirectory directory;
    const auto path = directory.path() / "source.wav";
    const auto source = source_samples();
    const auto written = write_wav(path, source, 4'000);
    REQUIRE(written);

    DecodeOptions options;
    options.sourceStartFrame = 1;
    options.sourceEndFrame = 3;
    options.targetSampleRate = 8'000;
    const auto decoded = decode_audio_file(path, options);
    REQUIRE(decoded);
    CHECK(decoded->sampleRate == 8'000);
    REQUIRE(decoded->samples.size() == 4);
    CHECK(decoded->samples[0].l == doctest::Approx(1.0F));
    CHECK(decoded->samples[1].l == doctest::Approx(0.625F));
    CHECK(decoded->samples[2].l == doctest::Approx(0.25F));
    CHECK(decoded->samples[3].l == doctest::Approx(-0.125F));
    CHECK(decoded->samples[1].r == doctest::Approx(-0.625F));

    options.maxFrames = 3;
    const auto limited = decode_audio_file(path, options);
    CHECK_FALSE(limited);
    CHECK(limited.error().code == MediaError::Code::frame_limit);

    options.maxFrames = 16;
    options.sourceEndFrame = 99;
    const auto invalidTrim = decode_audio_file(path, options);
    CHECK_FALSE(invalidTrim);
    CHECK(invalidTrim.error().code == MediaError::Code::invalid_argument);
}

TEST_CASE("WAV output is stereo, metered, bounded, and exclusive by default") {
    TemporaryDirectory directory;
    const auto path = directory.path() / "render.wav";
    const std::vector<Stereo> samples{{0.5F, -0.5F}, {1.0F, -1.0F}};

    const auto written = write_wav(path, samples, 48'000);
    REQUIRE(written);
    CHECK(written->frames == 2);
    CHECK(written->peak == doctest::Approx(1.0));
    CHECK(written->rms == doctest::Approx(std::sqrt(0.625)));

    const auto decoded = decode_audio_file(path);
    REQUIRE(decoded);
    CHECK(decoded->sampleRate == 48'000);
    REQUIRE(decoded->samples.size() == 2);
    CHECK(decoded->samples[0].l == doctest::Approx(0.5F));
    CHECK(decoded->samples[0].r == doctest::Approx(-0.5F));

    const auto duplicate = write_wav(path, std::vector<Stereo>{{0.0F, 0.0F}}, 48'000);
    CHECK_FALSE(duplicate);
    CHECK(duplicate.error().code == MediaError::Code::already_exists);
    const auto stillOriginal = decode_audio_file(path);
    REQUIRE(stillOriginal);
    CHECK(stillOriginal->samples.size() == 2);

    const auto boundedPath = directory.path() / "bounded.wav";
    auto opened = WavWriter::open(boundedPath, WavOptions{48'000, WavEncoding::float32, 1});
    REQUIRE(opened);
    WavWriter writer = std::move(*opened);
    REQUIRE(writer.write(std::span<const Stereo>(samples.data(), 1)));
    const auto overLimit = writer.write(std::span<const Stereo>(samples.data() + 1, 1));
    CHECK_FALSE(overLimit);
    CHECK(overLimit.error().code == MediaError::Code::write_limit);
    REQUIRE(writer.close());
    CHECK(writer.frames_written() == 1);
}

TEST_CASE("project assets resolve against an explicit root and expose stable engine views") {
    TemporaryDirectory directory;
    const auto source = source_samples();
    REQUIRE(write_wav(directory.path() / "source.wav", source, 48'000));

    Project project;
    Asset second;
    second.id = "asset.b";
    second.mediaType = "audio/wav";
    second.uri = "source.wav";
    Asset first;
    first.id = "asset.a";
    first.mediaType = "audio/wav";
    first.uri = "source.wav";
    project.assets = {second, first};

    const auto loaded = load_project_assets(project, directory.path());
    REQUIRE(loaded);
    REQUIRE(loaded->size() == 2);
    const auto views = make_audio_asset_views(*loaded);
    REQUIRE(views.size() == 2);
    CHECK(views[0].assetId == "asset.a");
    CHECK(views[1].assetId == "asset.b");
    CHECK(views[0].frames == source.size());
    CHECK(views[0].samples == loaded->at("asset.a").samples.data());

    const auto relativeRoot = load_project_assets(project, ".");
    CHECK_FALSE(relativeRoot);
    CHECK(relativeRoot.error().code == MediaError::Code::invalid_argument);
}

TEST_CASE("project asset loading rejects traversal and symlink escapes unless explicitly authorized") {
    TemporaryDirectory directory;
    const auto projectRoot = directory.path() / "project";
    std::filesystem::create_directories(projectRoot);
    const auto externalPath = directory.path() / "outside.wav";
    REQUIRE(write_wav(externalPath, source_samples(), 48'000));

    Project project;
    Asset asset;
    asset.id = "external";
    asset.mediaType = "audio/wav";
    asset.uri = "../outside.wav";
    project.assets = {asset};
    const auto traversal = load_project_assets(project, projectRoot);
    CHECK_FALSE(traversal);
    CHECK(traversal.error().code == MediaError::Code::invalid_argument);

    asset.uri = externalPath.string();
    project.assets = {asset};
    const auto externalDenied = load_project_assets(project, projectRoot);
    CHECK_FALSE(externalDenied);
    CHECK(externalDenied.error().code == MediaError::Code::invalid_argument);

    std::error_code symlinkError;
    std::filesystem::create_symlink(externalPath, projectRoot / "escape.wav", symlinkError);
    REQUIRE_FALSE(symlinkError);
    asset.uri = "escape.wav";
    project.assets = {asset};
    const auto symlinkDenied = load_project_assets(project, projectRoot);
    CHECK_FALSE(symlinkDenied);
    CHECK(symlinkDenied.error().code == MediaError::Code::invalid_argument);

    asset.uri = externalPath.string();
    project.assets = {asset};
    AssetLoadOptions authorized;
    authorized.allowExternalAssets = true;
    const auto externalAllowed = load_project_assets(project, projectRoot, authorized);
    REQUIRE(externalAllowed);
    CHECK(externalAllowed->contains("external"));
}

TEST_CASE("offline rendering reconstructs exact pre-roll, captures taps, and writes bounded WAV") {
    const Project project = make_demo_project(DemoVariant::dry, false);
    const EngineConfig config{48'000.0, 64, 0x12345678ULL};
    std::string error;
    auto fullEngine = Engine::compile(project, config, {}, &error);
    REQUIRE(fullEngine != nullptr);
    auto selectedEngine = Engine::compile(project, config, {}, &error);
    REQUIRE(selectedEngine != nullptr);

    OfflineRenderOptions fullOptions;
    fullOptions.endFrame = 256;
    fullOptions.blockFrames = 64;
    fullOptions.captureSamples = true;
    fullOptions.captureTaps = {"demo.master"};
    const auto full = render_offline(*fullEngine, fullOptions);
    REQUIRE(full);
    REQUIRE(full->samples.size() == 256);
    REQUIRE(full->taps.at("demo.master").size() == 256);

    OfflineRenderOptions selectedOptions = fullOptions;
    selectedOptions.startFrame = 96;
    selectedOptions.endFrame = 256;
    const auto selected = render_offline(*selectedEngine, selectedOptions);
    REQUIRE(selected);
    CHECK(selected->preRollFrames == 96);
    CHECK(selected->stats.frames == 160);
    REQUIRE(selected->samples.size() == 160);
    REQUIRE(selected->taps.at("demo.master").size() == 160);
    for (std::size_t i = 0; i < selected->samples.size(); ++i) {
        CHECK(selected->samples[i].l == full->samples[i + 96].l);
        CHECK(selected->samples[i].r == full->samples[i + 96].r);
        CHECK(selected->taps.at("demo.master")[i].l == full->taps.at("demo.master")[i + 96].l);
        CHECK(selected->taps.at("demo.master")[i].r == full->taps.at("demo.master")[i + 96].r);
    }

    auto wavEngine = Engine::compile(project, config, {}, &error);
    REQUIRE(wavEngine != nullptr);
    TemporaryDirectory directory;
    const auto wavPath = directory.path() / "offline.wav";
    const auto exported = render_to_wav(*wavEngine, selectedOptions, wavPath);
    REQUIRE(exported);
    CHECK(exported->stats.frames == 160);
    const auto file = decode_audio_file(wavPath);
    REQUIRE(file);
    CHECK(file->samples.size() == 160);
    const auto originalBytes = file_bytes(wavPath);

    const auto duplicate = render_to_wav(*wavEngine, selectedOptions, wavPath);
    CHECK_FALSE(duplicate);
    CHECK(duplicate.error().code == MediaError::Code::already_exists);
    CHECK(file_bytes(wavPath) == originalBytes);
    std::size_t temporaryCount = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory.path())) {
        if (entry.path().filename().string().find(".divisi-tmp-") != std::string::npos) {
            ++temporaryCount;
        }
    }
    CHECK(temporaryCount == 0);
}

TEST_CASE("offline cancellation returns a safe partial result without rendering") {
    auto engine = compile_demo();
    REQUIRE(engine != nullptr);
    std::stop_source stop;
    stop.request_stop();
    OfflineRenderOptions options;
    options.startFrame = 1'000'000;
    options.endFrame = 1'000'256;
    options.stopToken = stop.get_token();

    const auto result = render_offline(*engine, options);
    REQUIRE(result);
    CHECK(result->cancelled);
    TemporaryDirectory directory;
    const auto cancelledPath = directory.path() / "cancelled.wav";
    const auto cancelledWav = render_to_wav(*engine, options, cancelledPath);
    REQUIRE(cancelledWav);
    CHECK(cancelledWav->cancelled);
    CHECK_FALSE(std::filesystem::exists(cancelledPath));
    CHECK(std::filesystem::is_empty(directory.path()));

    const auto protectedPath = directory.path() / "protected.wav";
    {
        std::ofstream protectedFile(protectedPath, std::ios::binary);
        protectedFile << "user-owned bytes";
    }
    const auto protectedBytes = file_bytes(protectedPath);
    const auto cancelledOverExisting = render_to_wav(*engine, options, protectedPath);
    REQUIRE(cancelledOverExisting);
    CHECK(cancelledOverExisting->cancelled);
    CHECK(file_bytes(protectedPath) == protectedBytes);
    CHECK(result->stats.frames == 0);
    CHECK(result->preRollFrames == 0);
}
