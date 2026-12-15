#pragma once

#include <divisi/media.hpp>
#include <divisi/model.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace divisi {

enum class ExportArtifactKind : std::uint8_t {
    stereoMix,
    dryStem,
    wetStem,
    bus,
    effectReturn,
    midi,
};

enum class ExportTailMode : std::uint8_t { none, fixedFrames, belowThreshold };

struct ExportTail {
    ExportTailMode mode{ExportTailMode::none};
    /// Used by fixedFrames; also a lower bound before threshold detection.
    std::uint64_t frames{0};
    /// Peak threshold in dBFS, evaluated on the stereo master mix.
    double thresholdDb{-80.0};
    /// Consecutive quiet frames needed to finish threshold mode.
    std::uint64_t quietFrames{48'000};
    /// Hard cap for every non-none mode; zero selects the built-in safe cap.
    std::uint64_t maxFrames{0};
};

/// Immutable rendering request. startFrame/endFrame select a half-open frame
/// range at the selected sample rate; an optional shared tail follows endFrame.
/// Track IDs filter all per-track audio and MIDI artifacts. Empty means every
/// eligible non-reference track. Reference tracks are always excluded.
struct ExportPlan {
    /// Frame window [startFrame,endFrame) at the selected sample rate.
    std::uint64_t startFrame{0};
    std::uint64_t endFrame{0};
    /// Zero uses Project::sampleRate.
    std::uint32_t sampleRate{0};
    std::uint64_t seed{0xD1A1515EEDULL};
    std::uint32_t blockFrames{512};
    WavEncoding wavEncoding{WavEncoding::float32};
    std::uint16_t midiPpqn{960};
    /// Optional final output directory used by CLI/desktop. Relative paths are
    /// resolved against projectRoot. It must not already exist; its parent must.
    /// Empty uses projectRoot/exports/groupName.
    std::filesystem::path destination;
    /// Used only when destination is empty. One component under projectRoot/exports.
    std::string groupName{"export"};
    bool stereoMix{true};
    bool dryStems{false};
    bool wetStems{false};
    bool buses{false};
    bool effectReturns{false};
    bool midi{false};
    std::vector<std::string> trackIds;
    ExportTail tail{};
    /// Explicit user consent to render only validated current frozen PCM for
    /// unresolved external devices. Never authorizes source execution or bypass.
    bool useFrozenExternalSources{false};
};

struct ExportArtifact {
    ExportArtifactKind kind{ExportArtifactKind::stereoMix};
    /// Generated ASCII basename. Model IDs/names are never used as path parts.
    std::string fileName;
    std::string trackId;
    std::string trackName;
    std::uint64_t startFrame{0};
    std::uint64_t frames{0};
    std::uint32_t sampleRate{0};
    double rms{0.0};
    double peak{0.0};
    bool additiveToMix{false};
    std::string additiveNote;
};

struct ExportDeviceTrace {
    std::string id;
    std::string kind;
    std::uint32_t algorithmVersion{0};
    std::uint64_t seed{0};
};

struct ExportAssetTrace {
    std::string id;
    std::string contentHash;
    std::string mediaType;
    std::uint32_t sampleRate{0};
    std::uint16_t channels{0};
    std::uint64_t frames{0};
};

struct ExportManifest {
    std::uint32_t formatVersion{1};
    std::uint32_t deliveryAlgorithmVersion{1};
    std::string projectId;
    std::string revisionId;
    std::uint32_t projectSchemaVersion{0};
    std::uint64_t renderSeed{0};
    std::uint64_t startFrame{0};
    std::uint64_t endFrame{0};
    std::uint64_t tailFrames{0};
    bool tailLimitReached{false};
    AudioStats tailStats{};
    ExportTail tail{};
    std::uint32_t sampleRate{0};
    std::uint16_t midiPpqn{960};
    std::string wavEncoding{"float32"};
    std::vector<ExportDeviceTrace> devices;
    std::vector<ExportAssetTrace> assets;
    std::vector<ExportArtifact> artifacts;
    bool stemsReconstructMix{false};
    std::string reconstructionNote;
    /// Machine-readable causes when the selected WAV set cannot sum to the mix.
    std::vector<std::string> nonAdditiveReasons;
    bool referenceTracksIncluded{false};
    /// True only when an audio artifact was rendered from original frozen-track sources.
    bool audioRenderedFromOriginalSources{false};
    /// Actual intrinsic graph delay already compensated in rendered audio; zero without audio.
    std::uint32_t delayCompensationFrames{0};
};

struct ExportProgress {
    enum class Phase : std::uint8_t { loadingAssets, rendering, finalizing, publishing };
    Phase phase{Phase::loadingAssets};
    std::uint64_t completedFrames{0};
    std::uint64_t totalFrames{0};
};

struct DeliveryError {
    enum class Code : std::uint8_t {
        invalidArgument,
        invalidProjectRoot,
        graphError,
        mediaError,
        midiError,
        alreadyExists,
        cancelled,
        ioError,
    } code{Code::ioError};
    std::string message;
};

/// Read-only preflight for the opt-in control. `ready` is true only after the
/// selected external devices' current freeze metadata and managed PCM have been
/// validated by the normal asset loader and Engine compiler.
struct ExportExternalSourceReadiness {
    bool hasUnresolvedExternalDevices{};
    bool ready{};
    std::vector<std::string> affectedDeviceIds;
    std::vector<std::string> affectedTrackIds;
    std::string reason;
};

[[nodiscard]] ExportExternalSourceReadiness inspect_external_frozen_source_readiness(
    const Project& project, const std::filesystem::path& projectRoot,
    std::uint32_t sampleRate, std::uint64_t seed,
    std::optional<std::uint64_t> exclusiveEnd,
    bool forceOriginalSources = false);

struct ExportResult {
    std::filesystem::path directory;
    ExportManifest manifest;
};

using ExportResultValue = std::expected<ExportResult, DeliveryError>;
using ExportProgressCallback = std::function<void(const ExportProgress&)>;

/// Render a complete export group from an immutable project snapshot. All files
/// are staged together and atomically published without replacing existing data.
[[nodiscard]] ExportResultValue export_snapshot(
    const Project& project, const std::filesystem::path& projectRoot,
    const ExportPlan& plan, const std::stop_token& stopToken = {},
    ExportProgressCallback progress = {});

} // namespace divisi
