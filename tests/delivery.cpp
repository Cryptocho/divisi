#include <divisi/delivery.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numbers>
#include <memory>
#include <string>
#include <stdexcept>
#include <limits>
#include <vector>

namespace {
using namespace divisi;

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("divisi-delivery-" + std::to_string(stamp));
        root_ = path_ / "工程 🎛";
        std::filesystem::create_directories(root_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
private:
    std::filesystem::path path_;
    std::filesystem::path root_;
};

[[nodiscard]] std::vector<Stereo> tone(std::uint32_t sampleRate, std::uint64_t frames,
                                       double frequency, float amplitude = 0.4F) {
    std::vector<Stereo> samples(static_cast<std::size_t>(frames));
    for (std::uint64_t i = 0; i < frames; ++i) {
        const float sample = amplitude * static_cast<float>(std::sin(
            2.0 * std::numbers::pi * frequency * static_cast<double>(i) / sampleRate));
        samples[static_cast<std::size_t>(i)] = {sample, sample};
    }
    return samples;
}

[[nodiscard]] std::string sha256_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not open managed test asset for hashing");
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
        EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("could not initialize SHA-256 for test asset");
    }
    std::array<char, 8'192> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0 && EVP_DigestUpdate(context.get(), buffer.data(),
                                           static_cast<std::size_t>(count)) != 1) {
            throw std::runtime_error("could not hash managed test asset");
        }
    }
    if (!input.eof()) throw std::runtime_error("could not read managed test asset");
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digestLength = 0;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digestLength) != 1 || digestLength != 32) {
        throw std::runtime_error("could not finish SHA-256 for test asset");
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(digestLength * 2U);
    for (unsigned int i = 0; i < digestLength; ++i) {
        result.push_back(hex[digest[i] >> 4U]);
        result.push_back(hex[digest[i] & 0x0fU]);
    }
    return result;
}

[[nodiscard]] Asset make_managed_asset(const std::filesystem::path& root,
                                       std::string_view temporaryName,
                                       std::string id,
                                       const std::vector<Stereo>& samples,
                                       std::uint32_t sampleRate) {
    const auto temporaryPath = root / temporaryName;
    if (!write_wav(temporaryPath, samples, sampleRate)) {
        throw std::runtime_error("could not create delivery test source WAV");
    }
    const std::string hash = sha256_file(temporaryPath);
    const auto assetsDirectory = root / "assets";
    std::filesystem::create_directories(assetsDirectory);
    std::filesystem::rename(temporaryPath, assetsDirectory / hash);

    Asset asset;
    asset.id = std::move(id);
    asset.contentHash = hash;
    asset.mediaType = "audio/wav";
    asset.uri = (std::filesystem::path("assets") / hash).generic_string();
    asset.sampleRate = sampleRate;
    asset.channels = 2;
    asset.frames = samples.size();
    return asset;
}

[[nodiscard]] Project audio_project(const std::filesystem::path& root,
                                    std::uint32_t projectRate = 48'000,
                                    std::uint32_t assetRate = 48'000) {
    Project project;
    project.id = "delivery.project";
    project.name = "交付验证";
    project.revisionId = "rev.delivery.1";
    project.sampleRate = projectRate;
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}};
    project.timeSignatureMap = {{MusicalTime{0}, 4, 4, {}}};

    const auto mainSamples = tone(assetRate, assetRate, 220.0);
    const auto referenceSamples = tone(assetRate, assetRate, 880.0);
    const Asset mainAsset = make_managed_asset(root, "main-source.wav", "asset.main",
                                               mainSamples, assetRate);
    const Asset referenceAsset = make_managed_asset(root, "reference-source.wav",
                                                     "asset.reference", referenceSamples, assetRate);
    project.assets = {mainAsset, referenceAsset};

    Track mainTrack;
    mainTrack.id = "track.main";
    mainTrack.name = "主轨 · 220 Hz";
    mainTrack.kind = TrackKind::audio;
    mainTrack.order = 0;
    Track referenceTrack;
    referenceTrack.id = "track.reference";
    referenceTrack.name = "参考轨 · 880 Hz";
    referenceTrack.kind = TrackKind::reference;
    referenceTrack.order = 1;
    Track master;
    master.id = "delivery.master";
    master.name = "主输出";
    master.kind = TrackKind::master;
    master.order = 2;
    project.tracks = {mainTrack, referenceTrack, master};

    Clip mainClip;
    mainClip.id = "clip.main";
    mainClip.trackId = mainTrack.id;
    mainClip.length = MusicalTime{2};
    mainClip.assetId = mainAsset.id;
    Clip referenceClip;
    referenceClip.id = "clip.reference";
    referenceClip.trackId = referenceTrack.id;
    referenceClip.length = MusicalTime{2};
    referenceClip.assetId = referenceAsset.id;
    project.clips = {mainClip, referenceClip};
    return project;
}

[[nodiscard]] std::vector<std::uint8_t> read_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::uint64_t frame_at_beat(long double beat, std::uint32_t sampleRate,
                                          double bpm) {
    const long double exact = beat * (60.0L / static_cast<long double>(bpm)) * sampleRate;
    return static_cast<std::uint64_t>(std::floor(exact + 0.5L));
}

struct MidiEvent {
    std::uint64_t tick{};
    std::uint8_t status{};
    std::uint8_t data1{};
    std::uint8_t data2{};
};
struct MidiReadback {
    std::uint16_t ppqn{};
    std::uint32_t tempoMicros{};
    bool hasFourFour{};
    std::vector<MidiEvent> notes;
    std::vector<std::uint64_t> endTicks;
};

[[nodiscard]] std::uint32_t read_be32(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    return (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 8U) |
           static_cast<std::uint32_t>(bytes[offset + 3]);
}

[[nodiscard]] std::uint64_t read_varlen(const std::vector<std::uint8_t>& bytes, std::size_t& cursor,
                                        std::size_t end) {
    std::uint64_t value = 0;
    for (unsigned count = 0; count < 4; ++count) {
        if (cursor >= end) throw std::runtime_error("truncated SMF variable-length quantity");
        const std::uint8_t byte = bytes[cursor++];
        value = (value << 7U) | (byte & 0x7fU);
        if ((byte & 0x80U) == 0) return value;
    }
    throw std::runtime_error("SMF variable-length quantity exceeded four bytes");
}

[[nodiscard]] MidiReadback read_midi(const std::filesystem::path& path) {
    const auto bytes = read_bytes(path);
    if (bytes.size() < 14 || std::string(bytes.begin(), bytes.begin() + 4) != "MThd" ||
        read_be32(bytes, 4) != 6) {
        throw std::runtime_error("invalid SMF header");
    }
    if (bytes[8] != 0 || bytes[9] != 1) throw std::runtime_error("expected SMF format 1");
    MidiReadback result;
    result.ppqn = static_cast<std::uint16_t>((bytes[12] << 8U) | bytes[13]);
    std::size_t cursor = 14;
    std::size_t trackNumber = 0;
    while (cursor + 8 <= bytes.size()) {
        if (std::string(bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                        bytes.begin() + static_cast<std::ptrdiff_t>(cursor + 4)) != "MTrk") {
            throw std::runtime_error("invalid SMF track chunk");
        }
        const std::uint32_t length = read_be32(bytes, cursor + 4);
        cursor += 8;
        const std::size_t trackEnd = cursor + length;
        if (trackEnd > bytes.size()) throw std::runtime_error("truncated SMF track chunk");
        std::uint64_t tick = 0;
        while (cursor < trackEnd) {
            tick += read_varlen(bytes, cursor, trackEnd);
            if (cursor >= trackEnd) throw std::runtime_error("truncated SMF event");
            const std::uint8_t status = bytes[cursor++];
            if (status == 0xffU) {
                if (cursor >= trackEnd) throw std::runtime_error("truncated SMF meta event");
                const std::uint8_t type = bytes[cursor++];
                const auto payloadLength = read_varlen(bytes, cursor, trackEnd);
                if (cursor + payloadLength > trackEnd) throw std::runtime_error("truncated SMF meta payload");
                if (trackNumber == 0 && type == 0x51U && payloadLength == 3) {
                    result.tempoMicros = (static_cast<std::uint32_t>(bytes[cursor]) << 16U) |
                                         (static_cast<std::uint32_t>(bytes[cursor + 1]) << 8U) |
                                         static_cast<std::uint32_t>(bytes[cursor + 2]);
                }
                if (trackNumber == 0 && type == 0x58U && payloadLength == 4) {
                    result.hasFourFour = bytes[cursor] == 4 && bytes[cursor + 1] == 2;
                }
                const bool endOfTrack = type == 0x2fU;
                cursor += static_cast<std::size_t>(payloadLength);
                if (endOfTrack) {
                    result.endTicks.push_back(tick);
                    break;
                }
            } else {
                if ((status & 0x80U) == 0 || cursor + 2 > trackEnd) {
                    throw std::runtime_error("unsupported or truncated SMF channel event");
                }
                const std::uint8_t data1 = bytes[cursor++];
                const std::uint8_t data2 = bytes[cursor++];
                if (trackNumber > 0 && ((status & 0xf0U) == 0x80U ||
                                        (status & 0xf0U) == 0x90U)) {
                    result.notes.push_back({tick, status, data1, data2});
                }
            }
        }
        cursor = trackEnd;
        ++trackNumber;
    }
    if (cursor != bytes.size()) throw std::runtime_error("trailing SMF bytes");
    return result;
}

} // namespace

TEST_CASE("delivery streams same-graph stereo, dry, and wet WAVs atomically without reference leakage") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    ExportPlan plan;
    plan.destination = directory.root() / "交付 🎹";
    plan.startFrame = 0;
    plan.endFrame = 768'000;
    plan.blockFrames = 256;
    plan.dryStems = true;
    plan.wetStems = true;

    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE(exported);
    CHECK(exported->manifest.startFrame == 0);
    CHECK(exported->manifest.endFrame == 768'000);
    CHECK(exported->manifest.tailFrames == 0);
    CHECK(exported->manifest.sampleRate == 48'000);
    CHECK(exported->manifest.referenceTracksIncluded == false);
    REQUIRE(exported->manifest.assets.size() == 1);
    CHECK(exported->manifest.assets[0].id == "asset.main");
    CHECK(project.assets.front().contentHash.size() == 64);
    CHECK(project.assets.front().uri == "assets/" + project.assets.front().contentHash);
    CHECK(exported->manifest.assets[0].contentHash == project.assets.front().contentHash);
    CHECK(std::all_of(project.assets.front().contentHash.begin(),
                      project.assets.front().contentHash.end(),
                      [](unsigned char byte) {
                          return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
                      }));
    CHECK(exported->manifest.stemsReconstructMix);
    CHECK(exported->manifest.nonAdditiveReasons.empty());
    REQUIRE(exported->manifest.artifacts.size() == 3);
    CHECK(std::filesystem::exists(exported->directory / "manifest.json"));
    CHECK(std::filesystem::exists(exported->directory / "mix.wav"));
    std::size_t files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(exported->directory)) {
        ++files;
        const auto name = entry.path().filename().string();
        CHECK(name.find("track.reference") == std::string::npos);
        CHECK(name.find("主轨") == std::string::npos);
    }
    CHECK(files == 4);

    const auto mix = decode_audio_file(exported->directory / "mix.wav");
    REQUIRE(mix);
    CHECK(mix->sampleRate == 48'000);
    REQUIRE(mix->samples.size() == 768'000);
    std::vector<const ExportArtifact*> dryAndWet;
    for (const auto& artifact : exported->manifest.artifacts) {
        if (artifact.kind == ExportArtifactKind::dryStem || artifact.kind == ExportArtifactKind::wetStem) {
            CHECK(artifact.frames == mix->samples.size());
            CHECK(artifact.sampleRate == mix->sampleRate);
            if (artifact.kind == ExportArtifactKind::dryStem) CHECK_FALSE(artifact.additiveToMix);
            if (artifact.kind == ExportArtifactKind::wetStem) CHECK(artifact.additiveToMix);
            dryAndWet.push_back(&artifact);
        }
    }
    REQUIRE(dryAndWet.size() == 2);
    for (const ExportArtifact* artifact : dryAndWet) {
        const auto stem = decode_audio_file(exported->directory / artifact->fileName);
        REQUIRE(stem);
        CHECK(stem->samples.size() == mix->samples.size());
        CHECK(stem->sampleRate == mix->sampleRate);
        for (std::size_t i = 0; i < 2'048; ++i) {
            CHECK(stem->samples[i].l == doctest::Approx(mix->samples[i].l).epsilon(1e-6));
            CHECK(stem->samples[i].r == doctest::Approx(mix->samples[i].r).epsilon(1e-6));
        }
    }
    const auto mainSource = decode_audio_file(directory.root() / project.assets.front().uri);
    REQUIRE(mainSource);
    double mainError = 0.0;
    for (std::size_t i = 0; i < 2'048; ++i) {
        mainError = std::max(mainError, std::abs(static_cast<double>(mix->samples[i].l - mainSource->samples[i].l)));
    }
    CHECK(mainError < 1e-6);

    std::ifstream manifestFile(exported->directory / "manifest.json");
    const nlohmann::json manifest = nlohmann::json::parse(manifestFile);
    CHECK(manifest.at("format_version") == 1);
    CHECK(manifest.at("revision_id") == "rev.delivery.1");
    CHECK(manifest.at("start_frame") == 0);
    CHECK(manifest.at("end_frame") == 768'000);
    CHECK(manifest.at("artifacts").size() == 3);

    const auto original = read_bytes(exported->directory / "mix.wav");
    const auto duplicate = export_snapshot(project, directory.root(), plan);
    REQUIRE_FALSE(duplicate);
    CHECK(duplicate.error().code == DeliveryError::Code::alreadyExists);
    CHECK(read_bytes(exported->directory / "mix.wav") == original);
}

TEST_CASE("delivery ignores a missing asset used only by an excluded reference clip") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    std::filesystem::remove(directory.root() / project.assets[1].uri);

    ExportPlan plan;
    plan.destination = directory.root() / "missing-reference-clip";
    plan.endFrame = 2'048;
    plan.blockFrames = 128;
    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE(exported);
    REQUIRE(exported->manifest.assets.size() == 1);
    CHECK(exported->manifest.assets.front().id == "asset.main");
    CHECK(exported->manifest.referenceTracksIncluded == false);
    CHECK(std::filesystem::exists(exported->directory / "mix.wav"));
    for (const auto& entry : std::filesystem::directory_iterator(directory.root())) {
        CHECK(entry.path().filename().string().find(".divisi-export-tmp-") == std::string::npos);
    }
}

TEST_CASE("delivery manifest excludes reference-track solo from additive stem reasons") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    Track* reference = findTrack(project, "track.reference");
    REQUIRE(reference != nullptr);
    reference->solo = true;

    ExportPlan plan;
    plan.destination = directory.root() / "reference-solo";
    plan.endFrame = 2'048;
    plan.blockFrames = 128;
    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE(exported);
    CHECK(std::find(exported->manifest.nonAdditiveReasons.begin(),
                    exported->manifest.nonAdditiveReasons.end(),
                    "solo_isolation") == exported->manifest.nonAdditiveReasons.end());
}

TEST_CASE("delivery ignores corrupt media used only by an excluded reference clip") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    {
        std::ofstream corrupted(directory.root() / project.assets[1].uri,
                                std::ios::binary | std::ios::trunc);
        REQUIRE(corrupted);
        corrupted << "not an audio file";
    }

    ExportPlan plan;
    plan.destination = directory.root() / "corrupt-reference-clip";
    plan.endFrame = 2'048;
    plan.blockFrames = 128;
    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE(exported);
    REQUIRE(exported->manifest.assets.size() == 1);
    CHECK(exported->manifest.assets.front().id == "asset.main");
}

TEST_CASE("delivery ignores a missing asset used only by an excluded reference device") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    const std::string referenceAssetId = project.assets[1].id;
    const std::string mainAssetId = project.assets[0].id;
    Clip* referenceClip = findClip(project, "clip.reference");
    REQUIRE(referenceClip != nullptr);
    referenceClip->assetId = mainAssetId;

    Track* referenceTrack = findTrack(project, "track.reference");
    REQUIRE(referenceTrack != nullptr);
    referenceTrack->deviceIds = {"device.reference.sampler"};
    Device sampler;
    sampler.id = "device.reference.sampler";
    sampler.kind = "sampler";
    sampler.assetIds = {referenceAssetId};
    SamplePad pad;
    pad.id = "pad.reference";
    pad.assetId = referenceAssetId;
    pad.endFrame = project.assets[1].frames;
    sampler.pads.push_back(pad);
    project.devices.push_back(sampler);
    std::filesystem::remove(directory.root() / project.assets[1].uri);

    ExportPlan plan;
    plan.destination = directory.root() / "missing-reference-device";
    plan.endFrame = 2'048;
    plan.blockFrames = 128;
    const auto exported = export_snapshot(project, directory.root(), plan);
    INFO((exported ? "" : exported.error().message));
    REQUIRE(exported);
    REQUIRE(exported->manifest.assets.size() == 1);
    CHECK(exported->manifest.assets.front().id == mainAssetId);
    CHECK(exported->manifest.devices.empty());
    for (const auto& entry : std::filesystem::directory_iterator(directory.root())) {
        CHECK(entry.path().filename().string().find(".divisi-export-tmp-") == std::string::npos);
    }
}

TEST_CASE("delivery fails atomically when a required mix asset is missing") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    std::filesystem::remove(directory.root() / project.assets[0].uri);

    ExportPlan plan;
    plan.destination = directory.root() / "missing-required-asset";
    plan.endFrame = 2'048;
    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE_FALSE(exported);
    CHECK(exported.error().code == DeliveryError::Code::mediaError);
    CHECK_FALSE(std::filesystem::exists(plan.destination));
    for (const auto& entry : std::filesystem::directory_iterator(directory.root())) {
        CHECK(entry.path().filename().string().find(".divisi-export-tmp-") == std::string::npos);
    }
}

TEST_CASE("delivery ignores missing unreferenced asset metadata without reference tracks") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    std::filesystem::remove(directory.root() / project.assets[1].uri);
    project.clips.erase(std::remove_if(project.clips.begin(), project.clips.end(),
        [](const Clip& clip) { return clip.id == "clip.reference"; }), project.clips.end());
    project.tracks.erase(std::remove_if(project.tracks.begin(), project.tracks.end(),
        [](const Track& track) { return track.id == "track.reference"; }), project.tracks.end());

    ExportPlan plan;
    plan.destination = directory.root() / "unreferenced-stale-asset";
    plan.endFrame = 2'048;
    plan.blockFrames = 128;
    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE(exported);
    REQUIRE(exported->manifest.assets.size() == 1);
    CHECK(exported->manifest.assets.front().id == "asset.main");
}

TEST_CASE("delivery retains an asset shared by eligible and excluded reference clips") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    Clip* referenceClip = findClip(project, "clip.reference");
    REQUIRE(referenceClip != nullptr);
    referenceClip->assetId = project.assets[0].id;

    ExportPlan plan;
    plan.destination = directory.root() / "shared-reference-asset";
    plan.endFrame = 2'048;
    plan.blockFrames = 128;
    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE(exported);
    REQUIRE(exported->manifest.assets.size() == 1);
    CHECK(exported->manifest.assets.front().id == "asset.main");
    const auto mix = decode_audio_file(exported->directory / "mix.wav");
    REQUIRE(mix);
    CHECK(mix->samples[512].l != doctest::Approx(0.0F));
}

TEST_CASE("excluded reference solo does not mute eligible export audio") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    Track* referenceTrack = findTrack(project, "track.reference");
    REQUIRE(referenceTrack != nullptr);
    referenceTrack->solo = true;

    ExportPlan plan;
    plan.destination = directory.root() / "reference-solo";
    plan.endFrame = 2'048;
    plan.blockFrames = 128;
    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE(exported);
    const auto mix = decode_audio_file(exported->directory / "mix.wav");
    REQUIRE(mix);
    CHECK(mix->samples[512].l != doctest::Approx(0.0F));
}

TEST_CASE("delivery preserves native source frame offsets at 48k to 44.1k and 44.1k to 48k") {
    TemporaryDirectory directory;
    struct RateCase {
        std::uint32_t projectRate;
        std::uint32_t assetRate;
        std::uint32_t renderRate;
    };
    const std::array<RateCase, 2> cases{{
        {48'000, 48'000, 44'100},
        {44'100, 44'100, 48'000},
    }};
    for (const RateCase& rates : cases) {
        const auto caseRoot = directory.root() /
            (std::to_string(rates.assetRate) + "-to-" + std::to_string(rates.renderRate));
        std::filesystem::create_directories(caseRoot);
        Project project = audio_project(caseRoot, rates.projectRate, rates.assetRate);
        Clip* clip = findClip(project, "clip.main");
        REQUIRE(clip != nullptr);
        clip->sourceStartFrame = rates.assetRate / 2U;
        clip->sourceEndFrame = rates.assetRate;
        clip->length = MusicalTime{1};

        ExportPlan plan;
        plan.destination = caseRoot / "rendered";
        plan.startFrame = 0;
        plan.endFrame = rates.renderRate / 2U;
        plan.sampleRate = rates.renderRate;
        plan.blockFrames = 256;
        const auto exported = export_snapshot(project, caseRoot, plan);
        REQUIRE(exported);
        const auto wav = decode_audio_file(exported->directory / "mix.wav");
        REQUIRE(wav);
        CHECK(wav->sampleRate == rates.renderRate);
        REQUIRE(wav->samples.size() == rates.renderRate / 2U);

        for (std::size_t i = 0; i < wav->samples.size(); ++i) {
            const long double sourcePosition = static_cast<long double>(rates.assetRate) / 2.0L +
                static_cast<long double>(i) * static_cast<long double>(rates.assetRate) /
                    static_cast<long double>(rates.renderRate);
            const auto first = static_cast<std::uint64_t>(std::floor(sourcePosition));
            const auto second = std::min<std::uint64_t>(first + 1U, rates.assetRate - 1U);
            const float fraction = static_cast<float>(sourcePosition - std::floor(sourcePosition));
            const auto sourceSample = [rate = rates.assetRate](std::uint64_t frame) {
                return 0.4F * static_cast<float>(std::sin(
                    2.0 * std::numbers::pi * 220.0 * static_cast<double>(frame) / rate));
            };
            const float a = sourceSample(first);
            const float b = sourceSample(second);
            const float expected = a + (b - a) * fraction;
            CHECK(wav->samples[i].l == doctest::Approx(expected).epsilon(1e-5));
            CHECK(wav->samples[i].r == doctest::Approx(expected).epsilon(1e-5));
        }
    }
}

TEST_CASE("delivery maps absolute project-frame audio anchors to each output sample rate") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root(), 48'000, 48'000);
    std::vector<Stereo> impulse(48'000, Stereo{});
    impulse[1'000] = {1.0F, 1.0F};
    impulse[1'999] = {0.5F, 0.5F};
    project.assets[0] = make_managed_asset(directory.root(), "absolute-impulse.wav",
                                           "asset.main", impulse, 48'000);
    Clip* source = findClip(project, "clip.main");
    REQUIRE(source != nullptr);
    source->timebase = ClipTimebase::absolute;
    source->sourceStartFrame = 1'000;
    source->sourceEndFrame = 2'000;
    source->absoluteFrameAnchor = 48'000;
    source->absoluteDurationFrames = 1'000;

    for (const std::uint32_t outputRate : {44'100U, 96'000U, 48'000U}) {
        const auto scaleFrame = [outputRate](std::uint64_t projectFrame) {
            const long double exact = static_cast<long double>(projectFrame) * outputRate / 48'000.0L;
            return static_cast<std::uint64_t>(std::floor(exact + 0.5L));
        };
        const std::uint64_t anchorFrame = scaleFrame(48'000);
        CHECK(anchorFrame == outputRate);
        const std::uint64_t clipEndFrame = scaleFrame(49'000);
        ExportPlan plan;
        plan.destination = directory.root() / ("absolute-" + std::to_string(outputRate));
        plan.sampleRate = outputRate;
        plan.startFrame = anchorFrame - 64;
        plan.endFrame = clipEndFrame + 64;
        plan.blockFrames = 128;
        plan.dryStems = true;
        plan.wetStems = true;

        const auto exported = export_snapshot(project, directory.root(), plan);
        REQUIRE(exported);
        CHECK(exported->manifest.startFrame == plan.startFrame);
        CHECK(exported->manifest.endFrame == plan.endFrame);
        CHECK(exported->manifest.sampleRate == outputRate);
        REQUIRE(exported->manifest.artifacts.size() == 3);
        std::ifstream manifestFile(exported->directory / "manifest.json");
        const nlohmann::json manifest = nlohmann::json::parse(manifestFile);
        CHECK(manifest.at("start_frame") == plan.startFrame);
        CHECK(manifest.at("end_frame") == plan.endFrame);
        CHECK(manifest.at("sample_rate") == outputRate);
        CHECK(exported->manifest.stemsReconstructMix);
        CHECK(exported->manifest.nonAdditiveReasons.empty());

        const auto mix = decode_audio_file(exported->directory / "mix.wav");
        REQUIRE(mix);
        CHECK(mix->sampleRate == outputRate);
        REQUIRE(mix->samples.size() == plan.endFrame - plan.startFrame);
        const std::size_t anchorOffset = static_cast<std::size_t>(anchorFrame - plan.startFrame);
        const std::size_t endOffset = static_cast<std::size_t>(clipEndFrame - plan.startFrame);
        REQUIRE(anchorOffset == 64);
        REQUIRE(endOffset < mix->samples.size());
        CHECK(mix->samples[anchorOffset - 1].l == doctest::Approx(0.0F));
        CHECK(mix->samples[anchorOffset].l == doctest::Approx(1.0F));
        CHECK(mix->samples[endOffset - 1].l == doctest::Approx(0.5F));
        CHECK(mix->samples[endOffset].l == doctest::Approx(0.0F));
        for (const auto& artifact : exported->manifest.artifacts) {
            CHECK(artifact.startFrame == plan.startFrame);
            CHECK(artifact.frames == mix->samples.size());
            CHECK(artifact.sampleRate == outputRate);
            const auto stem = decode_audio_file(exported->directory / artifact.fileName);
            REQUIRE(stem);
            CHECK(stem->samples.size() == mix->samples.size());
            for (std::size_t i = 0; i < mix->samples.size(); ++i) {
                CHECK(stem->samples[i].l == doctest::Approx(mix->samples[i].l).epsilon(1e-6));
                CHECK(stem->samples[i].r == doctest::Approx(mix->samples[i].r).epsilon(1e-6));
            }
            CHECK(stem->samples[anchorOffset].l == doctest::Approx(1.0F));
            CHECK(stem->samples[endOffset].l == doctest::Approx(0.0F));
            CHECK(stem->samples[endOffset - 1].l == doctest::Approx(0.5F));
        }
    }
}

TEST_CASE("delivery rejects unknown builtin algorithm versions without publishing partial groups") {
    TemporaryDirectory directory;
    for (const std::string& kind : {std::string("synth"), std::string("saturation")}) {
        Project project;
        project.id = "algorithm.project." + kind;
        project.name = "Unknown algorithm";
        project.revisionId = "algorithm.unknown";
        project.sampleRate = 48'000;
        project.tempoMap = {{MusicalTime{0}, 120.0, {}}};
        project.timeSignatureMap = {{MusicalTime{0}, 4, 4, {}}};

        Track instrument;
        instrument.id = "track.algorithm";
        instrument.kind = TrackKind::instrument;
        instrument.deviceIds = {"device.unknown"};
        Track master;
        master.id = "algorithm.master";
        master.kind = TrackKind::master;
        project.tracks = {instrument, master};

        Device device;
        device.id = "device.unknown";
        device.kind = kind;
        device.algorithmVersion = 999;
        project.devices = {device};

        ExportPlan plan;
        plan.destination = directory.root() / ("unknown-" + kind);
        plan.endFrame = 256;
        const auto exported = export_snapshot(project, directory.root(), plan);
        REQUIRE_FALSE(exported);
        CHECK(exported.error().code == DeliveryError::Code::graphError);
        CHECK(exported.error().message.find("device.unknown") != std::string::npos);
        CHECK(exported.error().message.find("999") != std::string::npos);
        CHECK_FALSE(std::filesystem::exists(plan.destination));
        CHECK_FALSE(std::filesystem::exists(plan.destination / "manifest.json"));
    }
    for (const auto& entry : std::filesystem::directory_iterator(directory.root())) {
        CHECK(entry.path().filename().string().find(".divisi-export-tmp-") == std::string::npos);
    }
}

TEST_CASE("delivery exports aligned bus and processed FX-return taps as distinct non-additive artifacts") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    Track* source = findTrack(project, "track.main");
    REQUIRE(source != nullptr);
    source->outputId = "bus.group";
    source->sends.push_back(Send{"send.reverb", "return.fx", 0.5, false, {}, false});

    Track group;
    group.id = "bus.group";
    group.name = "分组总线";
    group.kind = TrackKind::bus;
    group.order = 1;
    group.outputId = "delivery.master";
    Track returnBus;
    returnBus.id = "return.fx";
    returnBus.name = "共享混响返回";
    returnBus.kind = TrackKind::bus;
    returnBus.order = 2;
    returnBus.outputId = "delivery.master";
    returnBus.deviceIds = {"fx.reverb"};
    project.tracks.insert(project.tracks.begin() + 1, group);
    project.tracks.insert(project.tracks.begin() + 2, returnBus);

    Device reverb;
    reverb.id = "fx.reverb";
    reverb.kind = "reverb";
    project.devices.push_back(reverb);

    ExportPlan plan;
    plan.destination = directory.root() / "分轨与返回";
    plan.startFrame = 0;
    plan.endFrame = 4'096;
    plan.blockFrames = 128;
    plan.dryStems = true;
    plan.wetStems = true;
    plan.buses = true;
    plan.effectReturns = true;
    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE(exported);
    REQUIRE(exported->manifest.artifacts.size() == 7);
    CHECK_FALSE(exported->manifest.stemsReconstructMix);
    CHECK(std::find(exported->manifest.nonAdditiveReasons.begin(),
                    exported->manifest.nonAdditiveReasons.end(),
                    "shared_fx_return_output") != exported->manifest.nonAdditiveReasons.end());
    CHECK(std::find(exported->manifest.nonAdditiveReasons.begin(),
                    exported->manifest.nonAdditiveReasons.end(),
                    "parallel_send_route") != exported->manifest.nonAdditiveReasons.end());
    std::size_t dryCount = 0;
    std::size_t busCount = 0;
    std::size_t returnCount = 0;
    std::size_t wetCount = 0;
    for (const auto& artifact : exported->manifest.artifacts) {
        CHECK_FALSE(artifact.additiveToMix);
        CHECK(artifact.frames == 4'096);
        CHECK(artifact.sampleRate == 48'000);
        if (artifact.kind == ExportArtifactKind::dryStem) ++dryCount;
        if (artifact.kind == ExportArtifactKind::bus) {
            ++busCount;
            CHECK(artifact.trackId == "bus.group");
        }
        if (artifact.kind == ExportArtifactKind::effectReturn) {
            ++returnCount;
            CHECK(artifact.trackId == "return.fx");
        }
        if (artifact.kind == ExportArtifactKind::wetStem) {
            ++wetCount;
            CHECK(artifact.trackId == "track.main");
        }
        const auto wav = decode_audio_file(exported->directory / artifact.fileName);
        REQUIRE(wav);
        CHECK(wav->sampleRate == 48'000);
        CHECK(wav->samples.size() == artifact.frames);
    }
    CHECK(dryCount == 3);
    CHECK(busCount == 1);
    CHECK(returnCount == 1);
    CHECK(wetCount == 1);
}

TEST_CASE("delivery fixed and threshold tails are aligned and bounded") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    ExportPlan fixed;
    fixed.destination = directory.root() / "fixed-tail";
    fixed.endFrame = 512;
    fixed.blockFrames = 16;
    fixed.tail.mode = ExportTailMode::fixedFrames;
    fixed.tail.frames = 96;
    const auto fixedResult = export_snapshot(project, directory.root(), fixed);
    REQUIRE(fixedResult);
    CHECK(fixedResult->manifest.tailFrames == 96);
    REQUIRE(fixedResult->manifest.artifacts.size() == 1);
    CHECK(fixedResult->manifest.artifacts[0].frames == 608);

    ExportPlan threshold;
    threshold.destination = directory.root() / "threshold-cap";
    threshold.endFrame = 512;
    threshold.blockFrames = 16;
    threshold.tail.mode = ExportTailMode::belowThreshold;
    threshold.tail.thresholdDb = -90.0;
    threshold.tail.quietFrames = 256;
    threshold.tail.maxFrames = 64;
    const auto thresholdResult = export_snapshot(project, directory.root(), threshold);
    REQUIRE(thresholdResult);
    CHECK(thresholdResult->manifest.tailFrames == 64);
    CHECK(thresholdResult->manifest.tailLimitReached);
    REQUIRE(thresholdResult->manifest.artifacts.size() == 1);
    CHECK(thresholdResult->manifest.artifacts[0].frames == 576);
}

TEST_CASE("delivery cancellation removes the entire unpublished artifact group") {
    TemporaryDirectory directory;
    Project project = audio_project(directory.root());
    ExportPlan plan;
    plan.destination = directory.root() / "cancelled-group";
    plan.endFrame = 768'000;
    plan.blockFrames = 64;
    std::stop_source stop;
    const auto cancelled = export_snapshot(project, directory.root(), plan, stop.get_token(),
        [&stop](const ExportProgress& progress) {
            if (progress.phase == ExportProgress::Phase::rendering && progress.completedFrames != 0) {
                stop.request_stop();
            }
        });
    REQUIRE_FALSE(cancelled);
    CHECK(cancelled.error().code == DeliveryError::Code::cancelled);
    CHECK_FALSE(std::filesystem::exists(plan.destination));
    for (const auto& entry : std::filesystem::directory_iterator(directory.root())) {
        CHECK(entry.path().filename().string().find(".divisi-export-tmp-") == std::string::npos);
    }
}

TEST_CASE("SMF exports scheduled looped, transposed, trimmed notes with tempo and meter at PPQN") {
    TemporaryDirectory directory;
    Project project;
    project.id = "midi.project";
    project.name = "MIDI 导出";
    project.revisionId = "rev.midi.127";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0}, 127.0, {}}};
    project.timeSignatureMap = {{MusicalTime{0}, 4, 4, {}}};

    Track instrument;
    instrument.id = "track.piano";
    instrument.name = "../音轨 🎹";
    instrument.kind = TrackKind::instrument;
    instrument.order = 0;
    Track emptyTrack;
    emptyTrack.id = "track.empty";
    emptyTrack.name = "空轨";
    emptyTrack.kind = TrackKind::instrument;
    emptyTrack.order = 1;
    Track master;
    master.id = "midi.master";
    master.kind = TrackKind::master;
    master.order = 2;
    project.tracks = {instrument, emptyTrack, master};

    Note cross;
    cross.id = "note.cross";
    cross.start = MusicalTime{0};
    cross.length = MusicalTime{4};
    cross.pitch = 60;
    cross.channel = 2;
    cross.velocity = 0.75;
    Note tied;
    tied.id = "note.tie";
    tied.start = MusicalTime{4};
    tied.length = MusicalTime{1};
    tied.pitch = 60;
    tied.channel = 2;
    tied.velocity = 1.0;
    Pattern pattern;
    pattern.id = "pattern.loop";
    pattern.name = "Loop";
    pattern.loopDuration = MusicalTime{6};
    pattern.notes = {cross, tied};
    project.patterns = {pattern};
    Clip clip;
    clip.id = "clip.loop";
    clip.trackId = instrument.id;
    clip.start = MusicalTime{0};
    clip.length = MusicalTime{10};
    clip.patternId = pattern.id;
    clip.loop = true;
    clip.transpose = 7;
    clip.gain = 0.5;
    clip.sourceOffset = MusicalTime{1};
    project.clips = {clip};

    ExportPlan plan;
    plan.destination = directory.root() / "MIDI 输出";
    plan.startFrame = frame_at_beat(1.0L, 48'000, 127.0);
    plan.endFrame = frame_at_beat(12.0L, 48'000, 127.0);
    plan.stereoMix = false;
    plan.midi = true;
    plan.midiPpqn = 960;
    const auto exported = export_snapshot(project, directory.root(), plan);
    REQUIRE(exported);
    REQUIRE(exported->manifest.artifacts.size() == 1);
    const auto& artifact = exported->manifest.artifacts.front();
    CHECK(artifact.kind == ExportArtifactKind::midi);
    CHECK(artifact.fileName == "arrangement.mid");
    CHECK(std::filesystem::exists(exported->directory / artifact.fileName));

    const MidiReadback midi = read_midi(exported->directory / artifact.fileName);
    CHECK(midi.ppqn == 960);
    CHECK(midi.tempoMicros == 472'441);
    CHECK(midi.hasFourFour);
    REQUIRE(midi.notes.size() == 8);
    CHECK(midi.notes[0].tick == 0);
    CHECK(midi.notes[0].status == 0x92);
    CHECK(midi.notes[0].data1 == 67);
    CHECK(midi.notes[0].data2 == 48);
    CHECK(midi.notes[1].tick == 1'920);
    CHECK(midi.notes[1].status == 0x82);
    CHECK(midi.notes[1].data1 == 67);
    CHECK(midi.notes[2].tick == 1'920);
    CHECK(midi.notes[2].status == 0x92);
    CHECK(midi.notes[2].data2 == 64);
    CHECK(midi.notes[3].tick == 2'880);
    CHECK(midi.notes[3].status == 0x82);
    CHECK(midi.notes[4].tick == 3'840);
    CHECK(midi.notes[4].status == 0x92);
    CHECK(midi.notes[4].data2 == 48);
    CHECK(midi.notes[5].tick == 7'680);
    CHECK(midi.notes[5].status == 0x82);
    CHECK(midi.notes[6].tick == 7'680);
    CHECK(midi.notes[6].status == 0x92);
    CHECK(midi.notes[6].data2 == 64);
    CHECK(midi.notes[7].tick == 8'640);
    CHECK(midi.notes[7].status == 0x82);
    CHECK(midi.endTicks.size() == 3);
    for (const std::uint64_t endTick : midi.endTicks) CHECK(endTick == 10'560);

    for (const auto& entry : std::filesystem::directory_iterator(exported->directory)) {
        CHECK(entry.path().filename().string().find("track.piano") == std::string::npos);
        CHECK(entry.path().filename().string().find("音轨") == std::string::npos);
    }
    std::ifstream manifestFile(exported->directory / "manifest.json");
    const nlohmann::json manifest = nlohmann::json::parse(manifestFile);
    CHECK(manifest.at("midi_ppqn") == 960);
    CHECK(manifest.at("reference_tracks_included") == false);
}
TEST_CASE("delivery export rejects a later DSP fault without publishing its partial group") {
    TemporaryDirectory directory;
    const std::vector<Stereo> samples(
        2'048, Stereo{std::numeric_limits<float>::max(),
                      std::numeric_limits<float>::max()});
    Project project;
    project.id = "delivery.fault.project";
    project.name = "Delivery DSP fault";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    const Asset asset = make_managed_asset(
        directory.root(), "fault-source.wav", "delivery.fault.asset", samples, 48'000);
    project.assets.push_back(asset);
    Track master;
    master.id = "delivery.fault.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track voice;
    voice.id = "delivery.fault.voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"delivery.fault.rack"};
    project.tracks = {master, voice};
    Device rack;
    rack.id = "delivery.fault.rack";
    rack.kind = "drums";
    rack.assetIds = {asset.id};
    SamplePad pad;
    pad.id = "delivery.fault.pad";
    pad.key = 60;
    pad.assetId = asset.id;
    pad.endFrame = samples.size();
    pad.rootKey = 60;
    pad.gain = 4.0;
    rack.pads.push_back(pad);
    project.devices.push_back(rack);
    Pattern pattern;
    pattern.id = "delivery.fault.pattern";
    pattern.loopDuration = MusicalTime{8, 1};
    Note note;
    note.id = "delivery.fault.note";
    note.start = MusicalTime{1, 1};
    note.length = MusicalTime{8, 1};
    note.pitch = 60;
    note.velocity = 1.0;
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "delivery.fault.clip";
    clip.trackId = voice.id;
    clip.length = MusicalTime{8, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);

    ExportPlan plan;
    plan.destination = directory.root() / "faulted-export";
    plan.endFrame = 24'512;
    plan.blockFrames = 512;
    std::uint64_t renderedBeforeFault{};
    const auto rejected = export_snapshot(
        project, directory.root(), plan, {},
        [&](const ExportProgress& progress) {
            if (progress.phase == ExportProgress::Phase::rendering)
                renderedBeforeFault = std::max(renderedBeforeFault, progress.completedFrames);
        });
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == DeliveryError::Code::mediaError);
    CHECK(rejected.error().message.find("DSP fault") != std::string::npos);
    CHECK(renderedBeforeFault > 0);
    CHECK_FALSE(std::filesystem::exists(plan.destination));
    std::size_t rootChildren = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory.root())) {
        ++rootChildren;
        CHECK(entry.path().filename() == "assets");
    }
    CHECK(rootChildren == 1);
}
