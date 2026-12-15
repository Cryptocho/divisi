#pragma once

#include <divisi/faust_lab.hpp>
#include <divisi/reference_match.hpp>
#include <divisi/session.hpp>

#include <cstdint>
#include <optional>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace divisi {

enum class TrialLabErrorCode : std::uint8_t {
    invalidRequest,
    unsupportedSelection,
    missingAsset,
    staleSnapshot,
    notAuthorized,
    faustFailure,
    referenceFailure,
    cancelled,
    resourceLimit,
    artifactFailure,
};

struct TrialLabError {
    TrialLabErrorCode code{TrialLabErrorCode::invalidRequest};
    std::string message;
};

enum class TrialProgressPhase : std::uint8_t {
    validatingSelection,
    loadingAudio,
    runningFaust,
    verifyingStateRoundTrip,
    rankingReference,
    complete,
};

/// Coarse monotonic progress only; completed/total are meaningful only when
/// total is nonzero. Callbacks execute on the calling worker thread.
struct TrialProgress {
    TrialProgressPhase phase{TrialProgressPhase::validatingSelection};
    std::uint64_t completed{};
    std::uint64_t total{};
};
using TrialProgressCallback = std::function<void(const TrialProgress&)>;

struct FaustTrialRequest {
    std::string branch;
    std::string expectedHead;
    std::string trackId;
    std::string clipId;
    /// Literal, bounded Faust source; no path, include or project RPC authority.
    std::string source;
    bool explicitlyAuthorized{false};
    std::vector<FaustParameterValue> controls;
    std::optional<FaustLabPreset> preset;
    FaustLabLimits limits{};
};

struct FaustTrialRecipe {
    std::uint32_t schemaVersion{1};
    std::string branch;
    std::string sourceRevision;
    std::string source;
    std::string sourceSha256;
    std::string dependencyHash;
    std::string faustVersion;
    std::string cxxVersion;
    std::string bubblewrapVersion;
    std::string frozenAssetSha256;
    std::string originalAssetId;
    FaustLabPreset preset;
    FaustLabDependencyStatus dependencies;
    bool stateRoundTripVerified{false};
};

/// Read inert recipe data retained on a printed Clip. Parsing never executes
/// source; malformed/unknown recipes return nullopt and remain untouched.
[[nodiscard]] std::optional<FaustTrialRecipe> read_faust_trial_recipe(
    const Clip& clip) noexcept;

struct FaustTrialReport {
    std::string branch;
    std::string expectedHead;
    std::string trackId;
    std::string clipId;
    std::string sourceSha256;
    std::string dependencyHash;
    std::string faustVersion;
    std::string cxxVersion;
    std::string bubblewrapVersion;
    std::uint32_t sampleRate{};
    std::uint64_t frames{};
    FaustLabDependencyStatus dependencies;
    bool stateRoundTripVerified{false};
    std::vector<FaustParameterDescription> parameters;
    FaustLabPreset preset;
};

/// Opaque single-use authority created only by prepare_faust_trial after the
/// selected PCM, source, worker output, state round-trip and provenance validate.
class PreparedFaustTrial final {
public:
    PreparedFaustTrial() noexcept = default;
    ~PreparedFaustTrial();
    PreparedFaustTrial(PreparedFaustTrial&&) noexcept;
    PreparedFaustTrial& operator=(PreparedFaustTrial&&) noexcept;
    PreparedFaustTrial(const PreparedFaustTrial&) = delete;
    PreparedFaustTrial& operator=(const PreparedFaustTrial&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept;
    [[nodiscard]] const FaustTrialReport& report() const noexcept;
    /// Bounded preview of the verified stereo output; empty after move/invalid.
    [[nodiscard]] std::span<const FaustStereoSample> preview() const noexcept;

private:
    struct Impl;
    explicit PreparedFaustTrial(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
    friend std::expected<PreparedFaustTrial, TrialLabError> prepare_faust_trial(
        const Project&, const std::filesystem::path&, const FaustTrialRequest&,
        std::stop_token, TrialProgressCallback);
    friend class Session;
};

/// Runs only on a worker. The supplied Project must be an immutable exact
/// branch-head snapshot; no Session/UI/engine thread or arbitrary filesystem
/// path is consulted except the canonical project root's already managed assets.
[[nodiscard]] std::expected<PreparedFaustTrial, TrialLabError> prepare_faust_trial(
    const Project& snapshot, const std::filesystem::path& projectRoot,
    const FaustTrialRequest& request, std::stop_token stop = {},
    TrialProgressCallback progress = {});

struct ReferenceClipAlignment {
    std::optional<std::uint64_t> firstDownbeatFrame;
    std::optional<analysis::BeatRange> beatRange;
    /// Signed frame adjustment from the best automatic/anchored alignment;
    /// positive moves this candidate later. Limited to ±60 seconds.
    std::optional<std::int64_t> alignmentAdjustmentFrames;
};

struct ReferenceTrialRequest {
    std::string branch;
    std::string expectedHead;
    std::string referenceClipId;
    /// Exactly the explicit candidate clips to rank; never discovers candidates.
    std::vector<std::string> candidateClipIds;
    /// Frame coordinates are relative to each selected clip's source slice.
    std::optional<std::uint64_t> referenceFirstDownbeatFrame;
    std::optional<analysis::BeatRange> referenceBeatRange;
    /// Optional controls keyed only by candidateClipIds.
    std::map<std::string, ReferenceClipAlignment, std::less<>> candidateAlignments;
    analysis::ReferenceMatchOptions options{};
};

struct ReferenceTrialReport {
    std::string branch;
    std::string expectedHead;
    std::string referenceClipId;
    std::vector<std::string> candidateClipIds;
    analysis::ReferenceSearchResult search;
};

/// Opaque single-use proposal token. It carries only a validated exact-head
/// selection and analyzer output; applying it is a separate explicit action.
class PreparedReferenceTrial final {
public:
    PreparedReferenceTrial() noexcept = default;
    ~PreparedReferenceTrial();
    PreparedReferenceTrial(PreparedReferenceTrial&&) noexcept;
    PreparedReferenceTrial& operator=(PreparedReferenceTrial&&) noexcept;
    PreparedReferenceTrial(const PreparedReferenceTrial&) = delete;
    PreparedReferenceTrial& operator=(const PreparedReferenceTrial&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept;
    [[nodiscard]] const ReferenceTrialReport& report() const noexcept;

private:
    struct Impl;
    explicit PreparedReferenceTrial(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
    friend std::expected<PreparedReferenceTrial, TrialLabError> prepare_reference_trial(
        const Project&, const std::filesystem::path&, const ReferenceTrialRequest&,
        std::stop_token, TrialProgressCallback);
    friend class Session;
};

/// Worker-only, local analysis of the explicitly selected existing audio clips.
/// Static finite clip gains in [0,64] are included; loops, offsets, masks, and
/// transpose remain rejected because this service does not render clip playback.
/// Verifies managed PCM provenance and treats alignment frames as slice-relative.
[[nodiscard]] std::expected<PreparedReferenceTrial, TrialLabError> prepare_reference_trial(
    const Project& snapshot, const std::filesystem::path& projectRoot,
    const ReferenceTrialRequest& request, std::stop_token stop = {},
    TrialProgressCallback progress = {});

} // namespace divisi
