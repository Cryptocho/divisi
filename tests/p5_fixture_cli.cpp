#include <divisi/external.hpp>
#include <divisi/freeze.hpp>
#include <divisi/journal.hpp>
#include <divisi/media.hpp>
#include <divisi/model.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr std::uint32_t kSampleRate = 48'000;
constexpr std::uint64_t kFreezeSeed = 0xD1A1515EEDULL;
constexpr std::uint64_t kFreezeFrames = kSampleRate;

[[noreturn]] void usage() {
    throw std::invalid_argument(
        "usage: divisi-p5-fixture-cli --output-dir DIR (DIR must be an empty/new fixture directory)");
}

divisi::Project emptyProject(std::string id, std::string name) {
    divisi::Project project;
    project.id = std::move(id);
    project.name = std::move(name);
    project.schemaVersion = divisi::currentSchemaVersion;
    project.sampleRate = kSampleRate;
    divisi::Track master;
    master.id = "track.master";
    master.name = "主控";
    master.kind = divisi::TrackKind::master;
    master.order = 1;
    project.tracks.push_back(std::move(master));
    return project;
}

std::vector<divisi::Stereo> syntheticFreezePcm() {
    std::vector<divisi::Stereo> frames(static_cast<std::size_t>(kFreezeFrames));
    // Deterministic, low-level tone with a short attack and release; this is a
    // pre-rendered synthetic fixture, never output from a plugin or hardware.
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const double time = static_cast<double>(i) / static_cast<double>(kSampleRate);
        const double attack = std::min(1.0, time / 0.015);
        const double release = std::min(1.0, (1.0 - time) / 0.08);
        const float sample =
            static_cast<float>(0.12 * attack * release * std::sin(2.0 * 3.141592653589793 * 220.0 * time));
        frames[i] = {sample, sample * 0.9F};
    }
    return frames;
}

std::string makeExternalProject(const std::filesystem::path& root, const std::filesystem::path& wavPath,
                                std::string projectId, std::string projectName, bool withFreeze, bool retainState,
                                std::string stateHash) {
    divisi::Repository repository =
        divisi::Repository::create(root, emptyProject(std::move(projectId), std::move(projectName)),
                                   "P5 synthetic fixture", "Create inert missing-device fixture");
    if (retainState) {
        constexpr char bytes[] = "Divisi P5 synthetic state v1\0opaque-only";
        const std::string_view stateBytes(bytes, sizeof(bytes) - 1);
        divisi::PluginStateInfo stored;
        try {
            stored = repository.storePluginState(stateBytes);
        } catch (const std::exception& error) {
            throw std::runtime_error("storing synthetic opaque state failed: " + std::string(error.what()));
        }
        if (!stateHash.empty() && stateHash != stored.sha256)
            throw std::runtime_error("fixture state hash unexpectedly changed");
        stateHash = stored.sha256;
    }
    divisi::Project project = repository.loadRevision(repository.head().headRevision);
    divisi::Track lead;
    lead.id = "track.external";
    lead.name = "合成器轨（离线）";
    lead.kind = divisi::TrackKind::instrument;
    lead.order = 0;
    lead.deviceIds = {"device.external", "device.filter", "device.gain"};
    project.tracks.insert(project.tracks.begin(), std::move(lead));

    divisi::Device device;
    device.id = "device.external";
    device.kind = "external";
    device.algorithmVersion = 1;
    device.parameters.emplace("gain", 0.375);
    divisi::ExternalBinding binding;
    binding.format = "clap";
    binding.classId = "org.divisi.synthetic.missing-fixture";
    binding.version = "1.0-fixture";
    binding.moduleFingerprint = std::string(64, 'a');
    binding.role = divisi::ExternalDeviceRole::instrument;
    binding.parameters.push_back({"gain", "输出电平", 0.0, 1.0, 0.5, "%", true});
    if (!stateHash.empty()) binding.stateHash = stateHash;
    binding.fallbackPolicy = divisi::ExternalFallbackPolicy::frozenOnly;
    device.external = std::move(binding);
    project.devices.push_back(std::move(device));

    divisi::Device filter;
    filter.id = "device.filter";
    filter.kind = "filter";
    filter.parameters.emplace("cutoff_hz", 7'500.0);
    project.devices.push_back(std::move(filter));

    divisi::Device gain;
    gain.id = "device.gain";
    gain.kind = "gain";
    gain.parameters.emplace("gain_db", -2.0);
    project.devices.push_back(std::move(gain));

    divisi::Pattern pattern;
    pattern.id = "pattern.external";
    pattern.name = "冻结夹具音符";
    divisi::Note note;
    note.id = "note.external";
    note.start = divisi::MusicalTime{0, 1};
    note.length = divisi::MusicalTime{1, 1};
    note.pitch = 57;
    note.velocity = 0.7;
    pattern.notes.push_back(std::move(note));
    pattern.loopDuration = divisi::MusicalTime{2, 1};
    project.patterns.push_back(std::move(pattern));

    divisi::Clip clip;
    clip.id = "clip.external";
    clip.trackId = "track.external";
    clip.patternId = "pattern.external";
    clip.start = divisi::MusicalTime{0, 1};
    clip.length = divisi::MusicalTime{2, 1};
    project.clips.push_back(std::move(clip));

    if (withFreeze) {
        divisi::AssetInfo imported;
        try {
            imported = repository.importAsset(wavPath);
        } catch (const std::exception& error) {
            throw std::runtime_error("importing synthetic WAV failed: " + std::string(error.what()));
        }
        divisi::Asset frozenAsset;
        frozenAsset.id = "asset.external.freeze";
        frozenAsset.contentHash = imported.sha256;
        frozenAsset.mediaType = "audio/wav";
        frozenAsset.uri = "assets/" + imported.sha256;
        frozenAsset.sampleRate = kSampleRate;
        frozenAsset.channels = 2;
        frozenAsset.frames = kFreezeFrames;
        project.assets.push_back(std::move(frozenAsset));

        const divisi::FreezeCandidateInputs inputs =
            divisi::computeFreezeCandidateInputs(project, "track.external", 1, kFreezeSeed);
        if (!inputs.closure.supported || inputs.dependencyHash.empty()) {
            throw std::runtime_error("synthetic external freeze dependencies are not eligible: " +
                                     inputs.closure.failureReason);
        }
        divisi::TrackFreeze freeze;
        freeze.schemaVersion = divisi::currentTrackFreezeSchemaVersion;
        freeze.algorithmVersion = 1;
        freeze.assetId = "asset.external.freeze";
        freeze.contentHash = imported.sha256;
        freeze.dependencyHash = inputs.dependencyHash;
        freeze.sourceRevision = "revision.p5.synthetic";
        freeze.sampleRate = kSampleRate;
        freeze.seed = kFreezeSeed;
        freeze.programEndFrame = kFreezeFrames;
        project.tracks.front().preFaderFreeze = std::move(freeze);
    }

    try {
        (void)repository.commit("main", repository.head().headRevision, std::move(project),
                                divisi::CommitInfo{"P5 synthetic fixture", "Commit inert missing-device fixture", {}});
    } catch (const std::exception& error) {
        throw std::runtime_error("committing synthetic missing-device project failed: " + std::string(error.what()));
    }
    if (withFreeze) {
        try {
            divisi::Project historyProject =
                repository.loadRevision(repository.head().headRevision);
            auto historyTrack = std::find_if(
                historyProject.tracks.begin(), historyProject.tracks.end(),
                [](const divisi::Track& item) { return item.id == "track.external"; });
            if (historyTrack == historyProject.tracks.end())
                throw std::runtime_error("history fixture track is missing");
            auto freeze = historyTrack->preFaderFreeze;
            historyTrack->preFaderFreeze.reset();
            historyTrack->name = "合成器轨（离线）·快照核对";
            if (freeze) {
                const divisi::FreezeCandidateInputs inputs =
                    divisi::computeFreezeCandidateInputs(
                        historyProject, historyTrack->id, freeze->algorithmVersion, freeze->seed);
                if (!inputs.closure.supported || inputs.dependencyHash.empty())
                    throw std::runtime_error("history fixture freeze became ineligible: " +
                                             inputs.closure.failureReason);
                freeze->dependencyHash = inputs.dependencyHash;
                historyTrack->preFaderFreeze = std::move(freeze);
            }
            (void)repository.commit(
                "main", repository.head().headRevision, std::move(historyProject),
                divisi::CommitInfo{"P5 synthetic fixture",
                                   "Set a stable history-inspection change", {}});
        } catch (const std::exception& error) {
            throw std::runtime_error("committing history-inspection fixture change failed: " +
                                     std::string(error.what()));
        }
    }
    return stateHash;
}

void createCleanProject(const std::filesystem::path& root) {
    auto repository = divisi::Repository::create(root, emptyProject("p5-fixture-clean", "无外部设备的切换目标"),
                                                 "P5 synthetic fixture", "Create clean project switch target");
    (void)repository;
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc != 3 || std::string_view(argv[1]) != "--output-dir") usage();
        const std::filesystem::path output = std::filesystem::absolute(argv[2]);
        std::filesystem::create_directories(output);
        for (const auto& entry : std::filesystem::directory_iterator(output)) {
            (void)entry;
            throw std::runtime_error("fixture output directory must be empty: " + output.string());
        }

        const std::filesystem::path wavPath = output / ".synthetic-freeze.wav";
        const std::vector<divisi::Stereo> pcm = syntheticFreezePcm();
        const auto written = divisi::write_wav(wavPath, pcm, kSampleRate, divisi::WavEncoding::float32);
        if (!written) throw std::runtime_error("could not write synthetic freeze PCM: " + written.error().message);

        const std::string stateHash =
            makeExternalProject(output / "valid-freeze.divisi", wavPath, "p5-fixture-valid-freeze",
                                "冻结可用的缺失设备工程", true, true, {});
        {
            divisi::SnapshotReader reader = divisi::SnapshotReader::open(output / "valid-freeze.divisi");
            divisi::PluginStateRead read;
            try {
                read = reader.readPluginState(stateHash);
            } catch (const std::exception& error) {
                throw std::runtime_error("reading synthetic state back failed: " + std::string(error.what()));
            }
            if (read.status != divisi::PluginStateStatus::available)
                throw std::runtime_error("valid fixture must retain and verify its opaque state blob");
        }

        (void)makeExternalProject(output / "unavailable-freeze.divisi", wavPath, "p5-fixture-unavailable-freeze",
                                  "未冻结的缺失设备工程", false, false, stateHash);

        createCleanProject(output / "clean.divisi");
        std::filesystem::remove(wavPath);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "divisi-p5-fixture-cli: " << error.what() << '\n';
        return 2;
    }
}
