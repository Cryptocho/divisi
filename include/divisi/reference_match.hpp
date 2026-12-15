#pragma once

#include <divisi/analysis.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace divisi::analysis {

/// Increment when ranking, uncertainty, or confidence semantics change.
inline constexpr std::uint32_t kReferenceMatchAlgorithmVersion = 2;

/// Explicit beat-coordinate window inside a selected segment. Frame positions
/// are derived from that segment's first-downbeat anchor and framesPerBeat.
struct BeatRange {
    double firstBeat{};
    double endBeat{}; ///< Exclusive; must be greater than firstBeat.
    double framesPerBeat{};
};

/// A caller-selected, project-rate stereo excerpt. Audio is borrowed only for
/// the duration of the call; no project traversal, file access, or PCM retention
/// occurs here. Anchor and beat-range frame positions are relative to audio.
struct ReferenceSegment {
    std::string id;
    AudioView audio;
    std::optional<std::uint64_t> firstDownbeatFrame;
    std::optional<BeatRange> beatRange;
    /// Manual candidate-only displacement from the automatic/anchored alignment.
    /// Positive values move the candidate later; quantized to featureHopFrames
    /// and bounded to ±60 seconds.
    std::optional<std::int64_t> alignmentAdjustmentFrames;
    /// Linear clip gain [0,64]. Uniform gain is normalized by the similarity
    /// features, but zero gain is still silence and must not be treated as a match.
    double gain{1.0};
};

struct ReferenceMatchOptions {
    std::uint32_t fftSize{2048};
    std::uint32_t featureHopMs{20};
    std::uint32_t maximumAlignmentOffsetMs{4000};
    std::uint32_t minimumOverlapMs{400};
    std::size_t maxCandidates{16};
    std::uint64_t maxFramesPerSegment{12'000'000};
    std::uint64_t maxTotalFrames{64'000'000};
    std::size_t maxFeatureFrames{4096};
    std::uint64_t maxPairEvaluations{8'000'000};
    std::stop_token stopToken{};
};

/// Components are deterministic similarities in [0,1], calculated over the
/// selected best temporal alignment. Spectral profiles are normalized per frame,
/// so overall gain does not dominate the match.
struct ReferenceMatchComponents {
    double frequencyEnvelope{};
    double temporalBrightness{};
    double pulseShape{};
    double transients{};
    double stereoSpread{};
};

struct ReferenceAlignment {
    std::uint64_t referenceStartFrame{};
    std::uint64_t candidateStartFrame{};
    std::uint64_t overlapFrames{};
    std::int64_t candidateMinusReferenceFrames{};
    bool downbeatAnchored{};
};

enum class ReferenceUncertainty : std::uint8_t {
    shortOverlap,
    lowSignal,
    ambiguousAlignment,
    possibleMixedMaterialInterference,
};

/// A broad-band EQ proposal for a disposable trial branch, not an instruction
/// to mutate a project. gainDb is bounded to [-6,+6] dB and q is dimensionless.
struct TimbreBandSuggestion {
    double centerHz{};
    double q{0.8};
    double gainDb{};
    double referenceRelativePower{};
    double candidateRelativePower{};
};

struct TimbreFitProposal {
    bool proposalOnly{true};
    bool automaticallyApplied{false};
    std::vector<TimbreBandSuggestion> bands;
};

struct ReferenceCandidateMatch {
    std::string candidateId;
    double score{}; ///< Weighted component similarity in [0,1].
    /// Heuristic evidence confidence in [0,1], not a calibrated probability.
    double confidence{};
    std::optional<ReferenceAlignment> alignment;
    ReferenceMatchComponents components;
    std::vector<ReferenceUncertainty> uncertainty;
    bool usableForTimbreProposal{};
    TimbreFitProposal timbreProposal;
};

struct ReferenceSearchResult {
    std::uint32_t algorithmVersion{kReferenceMatchAlgorithmVersion};
    std::string referenceId;
    std::uint32_t sampleRate{};
    std::uint64_t featureHopFrames{};
    std::vector<ReferenceCandidateMatch> rankedCandidates;
};

/// Rank only the caller-supplied selections and suggest bounded, measurable
/// spectral corrections for a trial branch. Inputs must share one project rate;
/// resampling, automatic application, preference inference, and raw-PCM
/// persistence are deliberately outside this pure routine.
[[nodiscard]] Result<ReferenceSearchResult> match_reference(
    const ReferenceSegment& reference,
    std::span<const ReferenceSegment> candidates,
    const ReferenceMatchOptions& options = {});

} // namespace divisi::analysis
