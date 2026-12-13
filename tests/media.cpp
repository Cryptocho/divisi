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

#include <array>
#include <openssl/evp.h>
#include <limits>
#include <algorithm>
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

[[nodiscard]] bool has_riff_chunk(std::span<const char> bytes, std::string_view wanted) {
    if (bytes.size() < 12 || wanted.size() != 4 ||
        std::string_view(bytes.data(), 4) != "RIFF" ||
        std::string_view(bytes.data() + 8, 4) != "WAVE") {
        return false;
    }
    std::uint64_t offset = 12;
    while (offset + 8 <= bytes.size()) {
        const std::string_view id(bytes.data() + offset, 4);
        const auto byte = [&](std::uint64_t index) {
            return static_cast<std::uint8_t>(static_cast<unsigned char>(bytes[index]));
        };
        const std::uint32_t chunkSize = static_cast<std::uint32_t>(byte(offset + 4)) |
                                        (static_cast<std::uint32_t>(byte(offset + 5)) << 8) |
                                        (static_cast<std::uint32_t>(byte(offset + 6)) << 16) |
                                        (static_cast<std::uint32_t>(byte(offset + 7)) << 24);
        if (id == wanted) return true;
        const std::uint64_t next = offset + 8 + chunkSize + (chunkSize & 1U);
        if (next <= offset || next > bytes.size()) return false;
        offset = next;
    }
    return false;
}

[[nodiscard]] std::string sha256_hex(std::span<const char> bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digestSize = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digestSize,
                   EVP_sha256(), nullptr) != 1 || digestSize != 32) {
        return {};
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (unsigned int i = 0; i < digestSize; ++i) {
        result.push_back(digits[digest[i] >> 4]);
        result.push_back(digits[digest[i] & 0x0f]);
    }
    return result;
}

struct BlockSinkState {
    WavWriter* trackWriter{};
    std::string trackTapId;
    std::vector<Stereo> masterSamples;
    std::vector<Stereo> trackSamples;
    std::vector<std::string> tapIds;
    std::vector<std::uint64_t> outputFrames;
    std::vector<std::uint64_t> projectFrames;
    std::vector<bool> tailBlocks;
    std::uint64_t progressCalls{};
    OfflineProgress lastProgress{};
};

MediaResult<void> record_offline_block(void* context, const OfflineBlockView& block) {
    auto& state = *static_cast<BlockSinkState*>(context);
    state.masterSamples.insert(state.masterSamples.end(), block.master.begin(), block.master.end());
    state.outputFrames.push_back(block.outputFrame);
    state.projectFrames.push_back(block.projectFrame);
    state.tailBlocks.push_back(block.tail);
    for (const OfflineTapBlock& tap : block.taps) {
        if (std::find(state.tapIds.begin(), state.tapIds.end(), tap.id) == state.tapIds.end()) {
            state.tapIds.emplace_back(tap.id);
        }
        if (tap.id == state.trackTapId) {
            state.trackSamples.insert(state.trackSamples.end(), tap.samples.begin(), tap.samples.end());
            if (state.trackWriter != nullptr) {
                auto written = state.trackWriter->write(tap.samples);
                if (!written) return std::unexpected(written.error());
            }
        }
    }
    return {};
}

void record_offline_progress(void* context, const OfflineProgress& progress) {
    auto& state = *static_cast<BlockSinkState*>(context);
    ++state.progressCalls;
    state.lastProgress = progress;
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
    CHECK(decoded->sourceSampleRate == 4'000);
    CHECK(decoded->sourceStartFrame == 1);
    CHECK(decoded->sourceEndFrame == 3);
    CHECK(decoded->sourceFrames == 4);

    const auto source441Path = directory.path() / "source-44100.wav";
    REQUIRE(write_wav(source441Path, source, 44'100));
    DecodeOptions projectRate;
    projectRate.targetSampleRate = 48'000;
    const auto atProjectRate = decode_audio_file(source441Path, projectRate);
    REQUIRE(atProjectRate);
    CHECK(atProjectRate->sourceSampleRate == 44'100);
    CHECK(atProjectRate->sampleRate == 48'000);
    CHECK(atProjectRate->sourceStartFrame == 0);
    CHECK(atProjectRate->sourceEndFrame == 4);
    CHECK(atProjectRate->samples.size() == 4);
    CHECK(atProjectRate->samples[1].l == doctest::Approx(0.91875F));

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

TEST_CASE("float WAV byte output is deterministic without volatile PEAK metadata") {
    TemporaryDirectory directory;
    const std::vector<Stereo> samples{{-0.75F, 0.125F}, {0.25F, 0.875F},
                                      {0.0F, -0.5F}, {0.33F, 0.66F}};
    const auto firstPath = directory.path() / "first.wav";
    const auto secondPath = directory.path() / "second.wav";
    REQUIRE(write_wav(firstPath, samples, 48'000));
    REQUIRE(write_wav(secondPath, samples, 48'000));

    const auto firstBytes = file_bytes(firstPath);
    const auto secondBytes = file_bytes(secondPath);
    REQUIRE_FALSE(firstBytes.empty());
    CHECK(firstBytes == secondBytes);
    CHECK_FALSE(has_riff_chunk(firstBytes, "PEAK"));

    const auto decoded = decode_audio_file(firstPath);
    REQUIRE(decoded);
    REQUIRE(decoded->samples.size() == samples.size());
    for (std::size_t i = 0; i < samples.size(); ++i) {
        CHECK(decoded->samples[i].l == samples[i].l);
        CHECK(decoded->samples[i].r == samples[i].r);
    }
}

TEST_CASE("waveform pyramid preserves per-channel extrema and partial bucket lengths") {
    const auto source = source_samples();
    const auto pyramid = make_waveform_pyramid(source, 2);
    REQUIRE(pyramid);
    REQUIRE(pyramid->levels.size() == 2);
    CHECK(pyramid->levels[0].framesPerBucket == 2);
    REQUIRE(pyramid->levels[0].buckets.size() == 2);
    const auto& first = pyramid->levels[0].buckets[0];
    CHECK(first.startFrame == 0);
    CHECK(first.frames == 2);
    CHECK(first.minLeft == doctest::Approx(0.0F));
    CHECK(first.maxLeft == doctest::Approx(1.0F));
    CHECK(first.minRight == doctest::Approx(-1.0F));
    CHECK(first.maxRight == doctest::Approx(0.5F));
    const auto& last = pyramid->levels[0].buckets[1];
    CHECK(last.startFrame == 2);
    CHECK(last.frames == 2);
    CHECK(last.minLeft == doctest::Approx(-0.5F));
    CHECK(last.maxLeft == doctest::Approx(0.25F));

    REQUIRE(pyramid->levels[1].buckets.size() == 1);
    CHECK(pyramid->levels[1].buckets[0].frames == 4);
    CHECK(pyramid->levels[1].buckets[0].minLeft == doctest::Approx(-0.5F));
    CHECK(pyramid->levels[1].buckets[0].maxLeft == doctest::Approx(1.0F));
    CHECK(make_waveform_pyramid(source, 2, 1)->levels.size() == 1);
    CHECK(make_waveform_pyramid({}, 2)->levels.empty());
    const auto invalidSize = make_waveform_pyramid(source, 0);
    CHECK_FALSE(invalidSize);

    std::vector<Stereo> nonFinite{{std::numeric_limits<float>::quiet_NaN(), 0.0F}};
    const auto invalidSignal = make_waveform_pyramid(nonFinite, 1);
    CHECK_FALSE(invalidSignal);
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

TEST_CASE("managed asset SHA-256 rejects same-length corruption with the asset ID") {
    TemporaryDirectory directory;
    const auto projectRoot = directory.path() / "project";
    const auto managedDir = projectRoot / "assets";
    std::filesystem::create_directories(managedDir);
    const auto stagedPath = directory.path() / "source.wav";
    const auto source = source_samples();
    REQUIRE(write_wav(stagedPath, source, 44'100));
    const std::vector<char> originalBytes = file_bytes(stagedPath);
    const std::string hash = sha256_hex(originalBytes);
    REQUIRE(hash.size() == 64);
    const auto assetPath = managedDir / hash;
    std::filesystem::rename(stagedPath, assetPath);

    Project project;
    Asset asset;
    asset.id = "managed.same-length";
    asset.contentHash = hash;
    asset.mediaType = "audio/wav";
    asset.uri = (std::filesystem::path("assets") / hash).string();
    asset.sampleRate = 44'100;
    asset.channels = 2;
    asset.frames = source.size();
    project.assets = {asset};

    const auto decoded = load_project_assets(project, projectRoot);
    REQUIRE(decoded);
    CHECK(decoded->at(asset.id).sampleRate == 44'100);
    CHECK(decoded->at(asset.id).sourceSampleRate == 44'100);
    CHECK(decoded->at(asset.id).samples.size() == source.size());

    std::vector<char> corrupted = originalBytes;
    REQUIRE_FALSE(corrupted.empty());
    corrupted.back() = static_cast<char>(corrupted.back() ^ 0x01);
    {
        std::ofstream output(assetPath, std::ios::binary | std::ios::trunc);
        REQUIRE(output.is_open());
        output.write(corrupted.data(), static_cast<std::streamsize>(corrupted.size()));
        REQUIRE(output.good());
    }
    CHECK(file_bytes(assetPath).size() == originalBytes.size());
    const auto rejected = load_project_assets(project, projectRoot);
    CHECK_FALSE(rejected);
    CHECK(rejected.error().code == MediaError::Code::corrupt_file);
    CHECK(rejected.error().message.find(asset.id) != std::string::npos);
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

TEST_CASE("offline block sink streams aligned track taps through a shared fixed-tail render") {
    const Project project = make_demo_project(DemoVariant::dry, false);
    const EngineConfig config{48'000.0, 64, 0x12345678ULL};
    std::string error;
    auto engine = Engine::compile(project, config, {}, &error);
    REQUIRE(engine != nullptr);

    const std::string trackTapId(kDemoMidSawTrackId);
    OfflineRenderOptions options;
    options.startFrame = 96;
    options.endFrame = 256;
    options.blockFrames = 64;
    options.streamTaps = {"master", trackTapId};
    options.tail.mode = TailMode::fixed;
    options.tail.fixedFrames = 64;

    TemporaryDirectory directory;
    const auto masterPath = directory.path() / "master.wav";
    const auto trackPath = directory.path() / "track.wav";
    auto masterOpened = WavWriter::open(
        masterPath, WavOptions{48'000, WavEncoding::float32, 224});
    auto trackOpened = WavWriter::open(
        trackPath, WavOptions{48'000, WavEncoding::float32, 224});
    REQUIRE(masterOpened);
    REQUIRE(trackOpened);
    WavWriter masterWriter = std::move(*masterOpened);
    WavWriter trackWriter = std::move(*trackOpened);

    BlockSinkState state;
    state.trackWriter = &trackWriter;
    state.trackTapId = trackTapId;
    const OfflineRenderCallbacks callbacks{
        &state, &record_offline_block, &record_offline_progress};
    const auto rendered = render_offline(*engine, options, &masterWriter, callbacks);
    REQUIRE(rendered);
    REQUIRE(masterWriter.close());
    REQUIRE(trackWriter.close());

    CHECK_FALSE(rendered->cancelled);
    CHECK(rendered->preRollFrames == 96);
    CHECK(rendered->selectedFrames == 160);
    CHECK(rendered->tailFrames == 64);
    CHECK(rendered->stats.frames == 224);
    CHECK(rendered->tailStats.frames == 64);
    CHECK_FALSE(rendered->tailLimitReached);
    CHECK(rendered->samples.empty());
    CHECK(rendered->taps.empty());

    REQUIRE(state.masterSamples.size() == 224);
    REQUIRE(state.trackSamples.size() == 224);
    CHECK(state.tapIds.size() == 2);
    CHECK(state.tapIds[0] == "master");
    CHECK(state.tapIds[1] == trackTapId);
    const std::vector<std::uint64_t> expectedOutputFrames{0, 64, 128, 160};
    const std::vector<std::uint64_t> expectedProjectFrames{96, 160, 224, 256};
    CHECK(state.outputFrames == expectedOutputFrames);
    CHECK(state.projectFrames == expectedProjectFrames);
    REQUIRE(state.tailBlocks.size() == 4);
    CHECK_FALSE(state.tailBlocks[0]);
    CHECK_FALSE(state.tailBlocks[1]);
    CHECK_FALSE(state.tailBlocks[2]);
    CHECK(state.tailBlocks[3]);
    CHECK(state.progressCalls == 6);
    CHECK(state.lastProgress.preRollFrames == 96);
    CHECK(state.lastProgress.renderedFrames == 224);
    CHECK(state.lastProgress.totalFrames == 224);
    CHECK(state.lastProgress.tail);

    const auto masterFile = decode_audio_file(masterPath);
    const auto trackFile = decode_audio_file(trackPath);
    REQUIRE(masterFile);
    REQUIRE(trackFile);
    CHECK(masterFile->samples.size() == 224);
    CHECK(trackFile->samples.size() == 224);

    auto thresholdEngine = Engine::compile(project, config, {}, &error);
    REQUIRE(thresholdEngine != nullptr);
    OfflineRenderOptions capped;
    capped.endFrame = 32;
    capped.blockFrames = 64;
    capped.tail.mode = TailMode::threshold;
    capped.tail.thresholdDbfs = -200.0;
    capped.tail.quietFrames = 1'000;
    capped.tail.maxFrames = 64;
    const auto limitedTail = render_offline(*thresholdEngine, capped);
    REQUIRE(limitedTail);
    CHECK(limitedTail->selectedFrames == 32);
    CHECK(limitedTail->tailFrames == 64);
    CHECK(limitedTail->tailLimitReached);
}

TEST_CASE("threshold tails honor minimum quiet duration and reject zero or inconsistent bounds") {
    auto engine = compile_demo();
    REQUIRE(engine != nullptr);
    OfflineRenderOptions options;
    options.blockFrames = 64;
    options.tail.mode = TailMode::threshold;
    options.tail.thresholdDbfs = 0.0;
    options.tail.quietFrames = 480;
    options.tail.maxFrames = 6'000;
    options.tail.minimumFrames = 4'800;

    const auto minimum = render_offline(*engine, options);
    REQUIRE(minimum);
    CHECK(minimum->selectedFrames == 0);
    CHECK(minimum->tailFrames == 4'800);
    CHECK_FALSE(minimum->tailLimitReached);

    options.tail.minimumFrames = 0;
    options.tail.quietFrames = 480;
    const auto zeroMinimum = render_offline(*engine, options);
    REQUIRE(zeroMinimum);
    CHECK(zeroMinimum->tailFrames == 480);

    options.tail.fixedFrames = 1'024;
    options.tail.maxFrames = 2'000;
    const auto legacyMinimum = render_offline(*engine, options);
    REQUIRE(legacyMinimum);
    CHECK(legacyMinimum->tailFrames == 1'024);

    options.tail.mode = TailMode::fixed;
    options.tail.fixedFrames = 0;
    options.tail.maxFrames = 0;
    const auto zeroFixed = render_offline(*engine, options);
    REQUIRE(zeroFixed);
    CHECK(zeroFixed->tailFrames == 0);

    const auto invalidBounds = [](Engine& renderEngine, OfflineRenderOptions invalid) {
        const auto result = render_offline(renderEngine, invalid);
        CHECK_FALSE(result);
        CHECK(result.error().code == MediaError::Code::invalid_argument);
    };
    options.tail.mode = TailMode::threshold;
    options.tail.fixedFrames = 0;
    options.tail.minimumFrames = 0;
    options.tail.maxFrames = 0;
    invalidBounds(*engine, options);
    options.tail.maxFrames = 100;
    options.tail.minimumFrames = 101;
    invalidBounds(*engine, options);
    options.tail.minimumFrames = 10;
    options.tail.fixedFrames = 11;
    options.tail.maxFrames = 100;
    invalidBounds(*engine, options);
    options.tail.minimumFrames = 0;
    options.tail.fixedFrames = 0;
    options.tail.quietFrames = 0;
    invalidBounds(*engine, options);

    options.tail.mode = TailMode::fixed;
    options.tail.fixedFrames = 5;
    options.tail.maxFrames = 4;
    invalidBounds(*engine, options);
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
