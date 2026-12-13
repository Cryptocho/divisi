#pragma once

#include <divisi/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace divisi::analysis {

/// Immutable view of interleaved stereo PCM. The analyzer never modifies or
/// retains the caller's PCM; sample-rate conversion and file access are caller-owned.
struct AudioView {
    std::span<const Stereo> samples;
    std::uint32_t sampleRate{};
};

struct Error {
    enum class Code { invalid_argument, cancelled, resource_limit, internal_error }
        code{Code::invalid_argument};
    std::string message;
};

template <class T>
using Result = std::expected<T, Error>;

/// dBFS/dBTP values use a finite -160 dB floor for exact digital silence.
struct ChannelMetrics {
    double peak{};         ///< Absolute sample peak in linear full scale.
    double peakDbfs{};
    double rms{};          ///< Linear amplitude sqrt(mean(sample^2)).
    double rmsDbfs{};
    double truePeak{};     ///< 4x band-limited reconstruction estimate, linear full scale.
    double truePeakDbtp{};
};

struct LevelPoint {
    std::uint64_t startFrame{};
    std::uint64_t endFrame{}; ///< Exclusive.
    double peakDbfs{};
    double rmsDbfs{};
    double crestFactorDb{};
};

struct LoudnessPoint {
    std::uint64_t startFrame{};
    std::uint64_t endFrame{}; ///< Exclusive.
    double lufs{};
};

struct FrequencyBand {
    double lowHz{};
    double highHz{};
    /// Mean-square spectral energy per channel, full-scale squared.
    double leftPower{};
    double rightPower{};
    double leftDbfs{};
    double rightDbfs{};
};

struct SpectrumFrame {
    std::uint64_t centerFrame{};
    /// One-sided bin power contributions. Summing all bins approximates
    /// windowed frame mean-square (Parseval calibrated, not arbitrary FFT units).
    std::vector<float> leftPower;
    std::vector<float> rightPower;
};

struct Spectrum {
    std::uint32_t fftSize{};
    std::uint32_t hopSize{};
    std::vector<double> frequenciesHz; ///< Includes DC and Nyquist when present.
    std::vector<SpectrumFrame> frames;
};

struct AnalysisOptions {
    std::uint32_t fftSize{2048};
    std::uint32_t fftHopSize{512};
    std::uint32_t levelWindowMs{100};
    std::size_t maxLevelPoints{8192};
    std::size_t maxLoudnessPoints{4096};
    std::size_t maxSpectrumFrames{256};
    std::size_t maxSpectrumBins{16385};
    std::uint32_t processingBlockFrames{4096};
    std::uint64_t maxInputFrames{250'000'000};
    bool includeSpectrum{true};
    std::stop_token stopToken{};
};

struct Analysis {
    std::uint32_t sampleRate{};
    std::uint64_t frameCount{};
    std::array<ChannelMetrics, 2> channels{};
    double peak{};
    double peakDbfs{};
    double rms{}; ///< Stereo amplitude RMS sqrt(mean((L^2 + R^2)/2)).
    double rmsDbfs{};
    double truePeak{};
    double truePeakDbtp{};
    std::optional<double> integratedLufs; ///< BS.1770/EBU R128 gated stereo integrated loudness.
    std::optional<double> leftRightCorrelation; ///< Pearson correlation of L and R.
    double midRms{};  ///< Linear amplitude RMS of M=(L+R)/2.
    double sideRms{}; ///< Linear amplitude RMS of S=(L-R)/2.
    double sideToMidDb{};
    std::vector<LevelPoint> levels;
    std::vector<LoudnessPoint> momentaryLoudness;  ///< 400 ms window, 100 ms base hop.
    std::vector<LoudnessPoint> shortTermLoudness; ///< 3 s window, 1 s base hop.
    std::vector<FrequencyBand> bands;
    Spectrum spectrum;
};

/// Analyze stereo PCM without modifying it. Uses sample peaks/RMS, BS.1770
/// stereo K-weighting and gating, 4x windowed-sinc true-peak reconstruction,
/// calibrated Hann STFT bands/spectra, correlation, M/S, and dynamic level windows.
/// Returned vectors are capped by AnalysisOptions; cancellation is checked while
/// scanning. Loudness/series requiring unavailable durations stay empty.
[[nodiscard]] Result<Analysis> analyze(
    AudioView audio, const AnalysisOptions& options = {});

enum class DifferenceSign { referenceMinusCandidate, candidateMinusReference };

struct DifferenceOptions {
    std::uint64_t referenceStartFrame{};
    std::uint64_t candidateStartFrame{};
    std::uint64_t frameCount{}; ///< Zero selects the common remaining duration.
    double candidateGain{1.0}; ///< Explicit linear coefficient applied before subtraction.
    DifferenceSign sign{DifferenceSign::referenceMinusCandidate};
    std::uint32_t windowMs{100};
    std::size_t maxTimePoints{8192};
    std::stop_token stopToken{};
};

struct DifferencePoint {
    std::uint64_t startFrame{}; ///< Relative to the aligned comparison interval.
    std::uint64_t endFrame{};
    double peakDbfs{};
    double rmsDbfs{};
};

struct Difference {
    std::uint64_t frameCount{};
    std::uint64_t referenceStartFrame{};
    std::uint64_t candidateStartFrame{};
    double candidateGain{};
    DifferenceSign sign{};
    double peak{};
    double peakDbfs{};
    double rms{};
    double rmsDbfs{};
    std::vector<DifferencePoint> timeSeries;
};

/// Compare already aligned sample ranges. No implicit delay search, gain fit,
/// resampling, or source mutation occurs; offsets, gain and subtraction order
/// are returned verbatim so residuals are interpretable.
[[nodiscard]] Result<Difference> aligned_difference(
    AudioView reference, AudioView candidate, const DifferenceOptions& options = {});

enum class MatchDisableReason {
    none,
    invalid_input,
    too_short,
    silence_or_below_gate,
    invalid_loudness,
};

struct MatchOptions {
    double truePeakCeilingDbtp{-1.0};
    double silenceGateLufs{-70.0};
    std::uint32_t minimumWindowMs{400};
    AnalysisOptions analysisOptions{};
};

struct MonitorCoefficient {
    double inputLufs{};
    double inputTruePeakDbtp{};
    double gain{1.0};
    double gainDb{};
};

struct GroupMatchPlan {
    bool enabled{};
    MatchDisableReason disableReason{MatchDisableReason::none};
    std::string reason;
    double targetLufs{};
    double truePeakCeilingDbtp{};
    std::vector<MonitorCoefficient> inputs; ///< Same order as caller input.
};

struct MatchPlan {
    bool enabled{};
    MatchDisableReason disableReason{MatchDisableReason::none};
    std::string reason;
    double referenceLufs{};
    double candidateLufs{};
    double targetLufs{};
    double referenceGain{1.0};
    double candidateGain{1.0};
    double referenceGainDb{};
    double candidateGainDb{};
    double truePeakCeilingDbtp{};
};

/// Match up to 16 Original/A/B signals to one common, peak-safe monitor
/// target. The precomputed overload avoids redundant scans.
[[nodiscard]] Result<GroupMatchPlan> common_monitor_match(
    std::span<const Analysis> analyses, const MatchOptions& options = {});
[[nodiscard]] Result<GroupMatchPlan> common_monitor_match(
    std::span<const AudioView> audio, const MatchOptions& options = {});

/// Pair convenience wrapper; both gains target the same level.
[[nodiscard]] Result<MatchPlan> common_monitor_match(
    AudioView reference, AudioView candidate,
    const MatchOptions& options = {});

} // namespace divisi::analysis
