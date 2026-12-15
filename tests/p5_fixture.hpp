#pragma once

#include <divisi/freeze.hpp>
#include <divisi/model.hpp>

#include <openssl/evp.h>

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

namespace divisi::test::p5 {

inline std::string sha256(std::string_view bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int size = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &size, EVP_sha256(), nullptr) != 1 || size != 32U)
        throw std::runtime_error("synthetic P5 fixture SHA-256 failed");
    static constexpr char hex[] = "0123456789abcdef";
    std::string result(64, '0');
    for (std::size_t i = 0; i < 32; ++i) {
        result[i * 2] = hex[digest[i] >> 4U];
        result[i * 2 + 1] = hex[digest[i] & 0x0fU];
    }
    return result;
}

struct SyntheticPcm {
    static constexpr std::uint32_t sampleRate = 48'000;
    static constexpr std::uint16_t channels = 2;
    std::vector<float> interleaved;
    std::string bytes;
    std::string contentHash;
    [[nodiscard]] std::uint64_t frames() const noexcept { return interleaved.size() / channels; }
};

/// Deterministic float32 stereo samples encoded as canonical little-endian PCM
/// bytes; every sample and identity is explicitly synthetic.
inline SyntheticPcm syntheticPcm() {
    SyntheticPcm result;
    result.interleaved = {0.125F, -0.125F, 0.25F, -0.25F,
                          0.375F, -0.375F, 0.5F, -0.5F,
                          0.625F, -0.625F, 0.75F, -0.75F,
                          0.875F, -0.875F, 0.0625F, -0.0625F};
    result.bytes.reserve(result.interleaved.size() * sizeof(float));
    for (const float sample : result.interleaved) {
        const std::uint32_t bits = std::bit_cast<std::uint32_t>(sample);
        for (unsigned int shift = 0; shift < 32; shift += 8)
            result.bytes.push_back(static_cast<char>((bits >> shift) & 0xffU));
    }
    result.contentHash = sha256(result.bytes);
    return result;
}

inline Project makeProject(bool includeState = true, bool withCurrentFreeze = false) {
    const SyntheticPcm pcm = syntheticPcm();
    Project project;
    project.id = "project.p5.synthetic";
    project.name = "Synthetic External Binding Fixture";
    project.sampleRate = SyntheticPcm::sampleRate;

    Track audio;
    audio.id = "track.p5.synthetic.audio";
    audio.name = "Synthetic Missing Device";
    audio.kind = TrackKind::audio;
    audio.order = 0;
    audio.outputId = "track.p5.synthetic.master";
    audio.deviceIds = {"device.p5.synthetic.effect"};
    project.tracks.push_back(audio);

    Track master;
    master.id = "track.p5.synthetic.master";
    master.name = "Synthetic Master";
    master.kind = TrackKind::master;
    master.order = 1;
    project.tracks.push_back(master);

    Device device;
    device.id = "device.p5.synthetic.effect";
    device.kind = "external";
    device.algorithmVersion = 1;
    device.parameters.emplace("wet", 0.5);
    ExternalBinding binding;
    binding.format = "synthetic";
    binding.classId = "divisi.p5.synthetic-effect";
    binding.version = "fixture-1";
    binding.moduleFingerprint = sha256("synthetic module fingerprint; no module exists");
    binding.role = ExternalDeviceRole::effect;
    binding.parameters.push_back({"wet", "Synthetic Wet", 0.0, 1.0, 0.5, "ratio", true});
    if (includeState) binding.stateHash = sha256("synthetic saved state bytes; no state is loaded");
    binding.latencyFrames = 0;
    binding.fallbackPolicy = ExternalFallbackPolicy::refuse;
    device.external = std::move(binding);
    project.devices.push_back(std::move(device));

    if (withCurrentFreeze) {
        const FreezeCandidateInputs inputs = computeFreezeCandidateInputs(
            project, audio.id, 1, 0);
        if (!inputs.closure.supported || inputs.dependencyHash.empty())
            throw std::runtime_error("synthetic external freeze fixture has unsupported dependencies");
        Asset asset;
        asset.id = "asset.p5.synthetic.freeze";
        asset.contentHash = pcm.contentHash;
        asset.mediaType = "audio/pcm;format=float32le";
        asset.uri = "assets/p5.synthetic.freeze";
        asset.sampleRate = SyntheticPcm::sampleRate;
        asset.channels = SyntheticPcm::channels;
        asset.frames = pcm.frames();
        project.assets.push_back(std::move(asset));

        TrackFreeze freeze;
        freeze.schemaVersion = currentTrackFreezeSchemaVersion;
        freeze.assetId = "asset.p5.synthetic.freeze";
        freeze.contentHash = pcm.contentHash;
        freeze.sourceRevision = "revision.p5.synthetic";
        freeze.dependencyHash = inputs.dependencyHash;
        freeze.sampleRate = SyntheticPcm::sampleRate;
        freeze.seed = 0;
        freeze.programEndFrame = pcm.frames();
        findTrack(project, audio.id)->preFaderFreeze = std::move(freeze);
    }
    return project;
}

} // namespace divisi::test::p5
