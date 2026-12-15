#include <divisi/reference_match.hpp>

#include <pocketfft_hdronly.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace divisi::analysis {
namespace {

constexpr std::size_t kBandCount = 9;
constexpr std::size_t kMaximumCandidates = 32;
constexpr std::uint64_t kMaximumFramesPerSegment = 12'000'000;
constexpr std::uint64_t kMaximumTotalFrames = 64'000'000;
constexpr std::size_t kMaximumFeatureFrames = 8192;
constexpr std::uint64_t kMaximumPairEvaluations = 20'000'000;
constexpr double kSilenceRms = 1e-8;
constexpr double kSilencePower = kSilenceRms * kSilenceRms;
// Distinct temporal peaks this close in normalized score are not trustworthy
// enough to nominate a unique alignment, especially for repeated loop material.
constexpr double kAmbiguousAlignmentScoreDelta = 0.015;
constexpr std::uint32_t kAmbiguousAlignmentSeparationMs = 250;
constexpr std::uint64_t kMinimumAlternativeOverlapPercent = 80;
constexpr std::size_t kMaximumAlignmentPeaks = 25'000;
constexpr std::array<double, kBandCount + 1> kBandEdges{
    20.0, 60.0, 120.0, 250.0, 500.0, 1'000.0, 2'000.0, 4'000.0, 8'000.0, 24'000.0};

Error make_error(Error::Code code, std::string message) {
    return Error{code, std::move(message)};
}

struct SelectedRange {
    std::uint64_t start{};
    std::uint64_t end{};
};

struct FeatureFrame {
    std::array<double, kBandCount> bands{};
    double brightness{};
    double rms{};
    double logRms{};
    double transient{};
    double stereoSpread{};
    double spectralPower{};
};

struct FeatureSet {
    std::vector<FeatureFrame> frames;
    SelectedRange range;
    double rms{};
};

bool has_signal_features(const FeatureSet& features) noexcept {
    return std::any_of(features.frames.begin(), features.frames.end(),
        [](const FeatureFrame& frame) { return frame.spectralPower > kSilencePower; });
}

struct ComponentsAccumulator {
    double frequency{};
    double brightness{};
    double spread{};
    double logSumRef{};
    double logSumCand{};
    double logSqRef{};
    double logSqCand{};
    double logCross{};
    double transientSumRef{};
    double transientSumCand{};
    double transientSqRef{};
    double transientSqCand{};
    double transientCross{};
    std::array<double, kBandCount> referenceBands{};
    std::array<double, kBandCount> candidateBands{};
    std::size_t spectralPairs{};
};

struct AlignmentEvaluation {
    ReferenceAlignment alignment;
    ReferenceMatchComponents components;
    double score{};
    std::int64_t lag{};
    ComponentsAccumulator totals;
};

bool valid_rate(std::uint32_t rate) noexcept {
    return rate >= 8'000 && rate <= 384'000;
}

bool valid_segment(const ReferenceSegment& segment) noexcept {
    return !segment.id.empty() && valid_rate(segment.audio.sampleRate) &&
           !segment.audio.samples.empty() && std::isfinite(segment.gain) &&
           segment.gain >= 0.0 && segment.gain <= 64.0 &&
           (!segment.firstDownbeatFrame ||
            *segment.firstDownbeatFrame < segment.audio.samples.size());
}

bool cancelled(const ReferenceMatchOptions& options) noexcept {
    return options.stopToken.stop_requested();
}

Result<SelectedRange> selected_range(const ReferenceSegment& segment) {
    const std::uint64_t size = segment.audio.samples.size();
    if (!segment.beatRange) return SelectedRange{0, size};
    if (!segment.firstDownbeatFrame) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "a beat-range selection requires its first-downbeat anchor"));
    }
    const BeatRange& beat = *segment.beatRange;
    if (!std::isfinite(beat.firstBeat) || !std::isfinite(beat.endBeat) ||
        !std::isfinite(beat.framesPerBeat) || beat.endBeat <= beat.firstBeat ||
        beat.framesPerBeat <= 0.0) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "beat-range coordinates and frames-per-beat must be finite and ordered"));
    }
    const long double first = static_cast<long double>(*segment.firstDownbeatFrame) +
        static_cast<long double>(beat.firstBeat) * beat.framesPerBeat;
    const long double last = static_cast<long double>(*segment.firstDownbeatFrame) +
        static_cast<long double>(beat.endBeat) * beat.framesPerBeat;
    if (!std::isfinite(first) || !std::isfinite(last) || first < 0.0L ||
        last > static_cast<long double>(size) ||
        last > static_cast<long double>(std::numeric_limits<std::uint64_t>::max())) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "beat-range selection falls outside the explicitly selected audio segment"));
    }
    const auto start = static_cast<std::uint64_t>(std::llround(first));
    const auto end = static_cast<std::uint64_t>(std::llround(last));
    if (end <= start) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "beat-range selection is shorter than one sample"));
    }
    return SelectedRange{start, end};
}

Result<double> selected_rms(const ReferenceSegment& segment, SelectedRange range,
                            const ReferenceMatchOptions& options) {
    long double squares = 0.0L;
    for (std::uint64_t frame = range.start; frame < range.end; ++frame) {
        if (((frame - range.start) & 4095U) == 0U && cancelled(options)) {
            return std::unexpected(make_error(Error::Code::cancelled,
                "reference matching cancelled during silence check"));
        }
        const Stereo sample = segment.audio.samples[static_cast<std::size_t>(frame)];
        const long double left = static_cast<long double>(sample.l) * segment.gain;
        const long double right = static_cast<long double>(sample.r) * segment.gain;
        squares += (left * left + right * right) * 0.5L;
    }
    const std::uint64_t count = range.end - range.start;
    return count == 0 ? 0.0 : std::sqrt(static_cast<double>(squares / count));
}

bool finite_audio(AudioView audio, const ReferenceMatchOptions& options) {
    constexpr std::size_t blockSize = 4096;
    for (std::size_t start = 0; start < audio.samples.size(); start += blockSize) {
        if (cancelled(options)) return false;
        const std::size_t end = std::min(audio.samples.size(), start + blockSize);
        for (std::size_t frame = start; frame < end; ++frame) {
            const Stereo sample = audio.samples[frame];
            if (!std::isfinite(sample.l) || !std::isfinite(sample.r)) return false;
        }
    }
    return true;
}

std::size_t band_for_frequency(double frequency, double nyquist) noexcept {
    for (std::size_t index = 0; index < kBandCount; ++index) {
        const double upper = std::min(kBandEdges[index + 1], nyquist);
        if (upper > kBandEdges[index] && frequency >= kBandEdges[index] &&
            (frequency < upper || (index + 1 == kBandCount && frequency <= upper))) {
            return index;
        }
    }
    return kBandCount;
}

Result<FeatureSet> extract_features(const ReferenceSegment& segment,
                                   SelectedRange range, std::uint64_t hopFrames,
                                   const ReferenceMatchOptions& options) {
    const std::uint64_t length = range.end - range.start;
    const std::uint64_t frameCount64 = (length + hopFrames - 1U) / hopFrames;
    if (frameCount64 == 0 || frameCount64 > options.maxFeatureFrames) {
        return std::unexpected(make_error(Error::Code::resource_limit,
            "selected segment exceeds the bounded feature-frame limit"));
    }
    const std::size_t frameCount = static_cast<std::size_t>(frameCount64);
    const std::size_t fftSize = options.fftSize;
    const std::size_t binCount = fftSize / 2U + 1U;
    const double nyquist = static_cast<double>(segment.audio.sampleRate) * 0.5;
    std::vector<double> window(fftSize);
    for (std::size_t index = 0; index < fftSize; ++index) {
        window[index] = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi *
            static_cast<double>(index) / static_cast<double>(fftSize - 1U));
    }
    std::vector<double> left(fftSize), right(fftSize);
    std::vector<std::complex<double>> leftBins(binCount), rightBins(binCount);
    const pocketfft::shape_t shape{fftSize};
    const pocketfft::stride_t inputStride{static_cast<std::ptrdiff_t>(sizeof(double))};
    const pocketfft::stride_t outputStride{
        static_cast<std::ptrdiff_t>(sizeof(std::complex<double>))};
    FeatureSet result;
    result.range = range;
    result.frames.reserve(frameCount);
    double totalSquares = 0.0;
    std::uint64_t totalSampleCount = 0;
    for (std::size_t frameIndex = 0; frameIndex < frameCount; ++frameIndex) {
        if ((frameIndex & 31U) == 0U && cancelled(options)) {
            return std::unexpected(make_error(Error::Code::cancelled,
                "reference matching cancelled during feature extraction"));
        }
        std::fill(left.begin(), left.end(), 0.0);
        std::fill(right.begin(), right.end(), 0.0);
        const std::uint64_t frameStart = range.start +
            static_cast<std::uint64_t>(frameIndex) * hopFrames;
        const std::uint64_t available = std::min<std::uint64_t>(
            fftSize, range.end - frameStart);
        double weightedMidSquares = 0.0;
        double weightedSideSquares = 0.0;
        double rawSquares = 0.0;
        double usedWindowPower = 0.0;
        for (std::uint64_t sampleIndex = 0; sampleIndex < available; ++sampleIndex) {
            const Stereo sample = segment.audio.samples[
                static_cast<std::size_t>(frameStart + sampleIndex)];
            const double l = static_cast<double>(sample.l) * segment.gain;
            const double r = static_cast<double>(sample.r) * segment.gain;
            const double win = window[static_cast<std::size_t>(sampleIndex)];
            left[static_cast<std::size_t>(sampleIndex)] = l * win;
            right[static_cast<std::size_t>(sampleIndex)] = r * win;
            usedWindowPower += win * win;
            const double mid = (l + r) * 0.5;
            const double side = (l - r) * 0.5;
            weightedMidSquares += mid * mid * win * win;
            weightedSideSquares += side * side * win * win;
            rawSquares += (l * l + r * r) * 0.5;
        }
        totalSquares += rawSquares;
        totalSampleCount += available;
        pocketfft::r2c(shape, inputStride, outputStride, 0, true,
            left.data(), leftBins.data(), 1.0);
        pocketfft::r2c(shape, inputStride, outputStride, 0, true,
            right.data(), rightBins.data(), 1.0);
        FeatureFrame feature;
        double centroidNumerator = 0.0;
        double totalPower = 0.0;
        const double powerScale = 1.0 / (static_cast<double>(fftSize) *
                                          std::max(usedWindowPower, 1e-30));
        for (std::size_t bin = 0; bin < binCount; ++bin) {
            const double frequency = static_cast<double>(bin) * segment.audio.sampleRate /
                                     static_cast<double>(fftSize);
            const double oneSided = (bin == 0 || bin + 1U == binCount) ? 1.0 : 2.0;
            const double power = (std::norm(leftBins[bin]) +
                                  std::norm(rightBins[bin])) * 0.5 *
                                 oneSided * powerScale;
            totalPower += power;
            centroidNumerator += frequency * power;
            const std::size_t band = band_for_frequency(frequency, nyquist);
            if (band < kBandCount) feature.bands[band] += power;
        }
        feature.spectralPower = totalPower;
        feature.brightness = totalPower > 0.0
            ? std::clamp(centroidNumerator / totalPower / nyquist, 0.0, 1.0) : 0.0;
        const double assignedPower = std::accumulate(feature.bands.begin(),
                                                      feature.bands.end(), 0.0);
        if (assignedPower > 0.0) {
            for (double& value : feature.bands) value /= assignedPower;
        }
        feature.rms = std::sqrt(std::max(0.0, totalPower));
        feature.logRms = std::log(std::max(feature.rms, 1e-15));
        const double stereoPower = weightedMidSquares + weightedSideSquares;
        feature.stereoSpread = stereoPower > 1e-30
            ? std::clamp(weightedSideSquares / stereoPower, 0.0, 1.0) : 0.0;
        result.frames.push_back(feature);
    }
    result.rms = totalSampleCount > 0
        ? std::sqrt(totalSquares / static_cast<double>(totalSampleCount)) : 0.0;
    for (std::size_t index = 0; index < result.frames.size(); ++index) {
        const double previous = index == 0 ? result.frames[index].logRms
                                            : result.frames[index - 1].logRms;
        result.frames[index].transient = std::max(0.0,
            result.frames[index].logRms - previous);
    }
    return result;
}

double correlation_score(double sumA, double sumB, double sumAA,
                         double sumBB, double sumAB, std::size_t count) noexcept {
    if (count < 2U) return 0.5;
    const double n = static_cast<double>(count);
    const double varianceA = std::max(0.0, sumAA - sumA * sumA / n);
    const double varianceB = std::max(0.0, sumBB - sumB * sumB / n);
    if (varianceA < 1e-12 && varianceB < 1e-12) return 1.0;
    if (varianceA < 1e-12 || varianceB < 1e-12) return 0.5;
    const double covariance = sumAB - sumA * sumB / n;
    const double correlation = std::clamp(covariance / std::sqrt(varianceA * varianceB), -1.0, 1.0);
    return (correlation + 1.0) * 0.5;
}

AlignmentEvaluation evaluate_alignment(const FeatureSet& reference,
                                       const FeatureSet& candidate,
                                       std::int64_t lag, std::uint64_t hopFrames) {
    const std::size_t referenceStart = lag < 0
        ? static_cast<std::size_t>(-lag) : 0U;
    const std::size_t candidateStart = lag > 0
        ? static_cast<std::size_t>(lag) : 0U;
    const std::size_t overlap = std::min(reference.frames.size() - referenceStart,
                                         candidate.frames.size() - candidateStart);
    ComponentsAccumulator totals;
    for (std::size_t index = 0; index < overlap; ++index) {
        const FeatureFrame& a = reference.frames[referenceStart + index];
        const FeatureFrame& b = candidate.frames[candidateStart + index];
        if (a.spectralPower > 1e-30 && b.spectralPower > 1e-30) {
            double tv = 0.0;
            for (std::size_t band = 0; band < kBandCount; ++band) {
                tv += std::abs(a.bands[band] - b.bands[band]);
                totals.referenceBands[band] += a.bands[band];
                totals.candidateBands[band] += b.bands[band];
            }
            totals.frequency += 1.0 - 0.5 * tv;
            ++totals.spectralPairs;
        }
        totals.brightness += 1.0 - std::abs(a.brightness - b.brightness);
        totals.spread += 1.0 - std::abs(a.stereoSpread - b.stereoSpread);
        totals.logSumRef += a.logRms;
        totals.logSumCand += b.logRms;
        totals.logSqRef += a.logRms * a.logRms;
        totals.logSqCand += b.logRms * b.logRms;
        totals.logCross += a.logRms * b.logRms;
        totals.transientSumRef += a.transient;
        totals.transientSumCand += b.transient;
        totals.transientSqRef += a.transient * a.transient;
        totals.transientSqCand += b.transient * b.transient;
        totals.transientCross += a.transient * b.transient;
    }
    ReferenceMatchComponents components;
    const double n = static_cast<double>(std::max<std::size_t>(1U, overlap));
    components.frequencyEnvelope = totals.spectralPairs > 0
        ? std::clamp(totals.frequency / static_cast<double>(totals.spectralPairs), 0.0, 1.0)
        : 0.0;
    components.temporalBrightness = std::clamp(totals.brightness / n, 0.0, 1.0);
    components.pulseShape = correlation_score(totals.logSumRef, totals.logSumCand,
        totals.logSqRef, totals.logSqCand, totals.logCross, overlap);
    components.transients = correlation_score(totals.transientSumRef,
        totals.transientSumCand, totals.transientSqRef, totals.transientSqCand,
        totals.transientCross, overlap);
    components.stereoSpread = std::clamp(totals.spread / n, 0.0, 1.0);
    const double score = 0.40 * components.frequencyEnvelope +
        0.20 * components.temporalBrightness + 0.20 * components.pulseShape +
        0.10 * components.transients + 0.10 * components.stereoSpread;
    const std::uint64_t referenceOffset = static_cast<std::uint64_t>(referenceStart) * hopFrames;
    const std::uint64_t candidateOffset = static_cast<std::uint64_t>(candidateStart) * hopFrames;
    const std::uint64_t availableReference = reference.range.end -
        (reference.range.start + referenceOffset);
    const std::uint64_t availableCandidate = candidate.range.end -
        (candidate.range.start + candidateOffset);
    const std::uint64_t overlapFrames = std::min(availableReference, availableCandidate);
    const std::uint64_t referenceFrame = reference.range.start + referenceOffset;
    const std::uint64_t candidateFrame = candidate.range.start + candidateOffset;
    const std::int64_t difference = static_cast<std::int64_t>(candidateFrame) -
                                    static_cast<std::int64_t>(referenceFrame);
    return AlignmentEvaluation{
        ReferenceAlignment{referenceFrame, candidateFrame, overlapFrames,
                           difference, false},
        components, score, lag, std::move(totals)};
}

bool better_alignment(const AlignmentEvaluation& left,
                      const AlignmentEvaluation& right) noexcept {
    if (left.score != right.score) return left.score > right.score;
    const auto leftAbs = std::llabs(left.lag);
    const auto rightAbs = std::llabs(right.lag);
    if (leftAbs != rightAbs) return leftAbs < rightAbs;
    return left.lag < right.lag;
}

std::vector<TimbreBandSuggestion> make_suggestions(const AlignmentEvaluation& best,
                                                    bool usable,
                                                    std::uint32_t sampleRate) {
    std::vector<TimbreBandSuggestion> result;
    if (!usable || best.totals.spectralPairs == 0U) return result;
    std::array<double, 3> referencePower{};
    std::array<double, 3> candidatePower{};
    for (std::size_t index = 0; index < kBandCount; ++index) {
        const std::size_t broadBand = index < 4U ? 0U : (index < 7U ? 1U : 2U);
        referencePower[broadBand] += best.totals.referenceBands[index];
        candidatePower[broadBand] += best.totals.candidateBands[index];
    }
    const double pairs = static_cast<double>(best.totals.spectralPairs);
    const double nyquist = static_cast<double>(sampleRate) * 0.5;
    constexpr std::array<double, 3> centers{100.0, 1'000.0, 8'000.0};
    constexpr double floorPower = 1e-6;
    for (std::size_t index = 0; index < centers.size(); ++index) {
        if (centers[index] >= nyquist) continue;
        const double ref = referencePower[index] / pairs;
        const double cand = candidatePower[index] / pairs;
        if (ref < floorPower && cand < floorPower) continue;
        const double delta = std::clamp(10.0 * std::log10(
            std::max(ref, floorPower) / std::max(cand, floorPower)), -6.0, 6.0);
        if (std::abs(delta) < 0.25) continue;
        result.push_back(TimbreBandSuggestion{centers[index], 0.707, delta, ref, cand});
    }
    return result;
}

void add_uncertainty(std::vector<ReferenceUncertainty>& values,
                     ReferenceUncertainty value) {
    if (std::find(values.begin(), values.end(), value) == values.end()) values.push_back(value);
}

struct AlignmentPeak {
    std::int64_t lag{};
    double score{};
    std::uint64_t overlapFrames{}; ///< Sample frames, matching ReferenceAlignment.
};

std::uint64_t lag_distance(std::int64_t left, std::int64_t right) noexcept {
    return left >= right ? static_cast<std::uint64_t>(left - right)
                         : static_cast<std::uint64_t>(right - left);
}

} // namespace

Result<ReferenceSearchResult> match_reference(
    const ReferenceSegment& reference,
    std::span<const ReferenceSegment> candidates,
    const ReferenceMatchOptions& options) {
    if (cancelled(options)) {
        return std::unexpected(make_error(Error::Code::cancelled,
            "reference matching cancelled before analysis"));
    }
    if (!valid_segment(reference) || candidates.empty() ||
        options.maxCandidates == 0 || options.maxCandidates > kMaximumCandidates ||
        candidates.size() > options.maxCandidates || options.fftSize < 64 ||
        options.fftSize > 8192 || (options.fftSize & (options.fftSize - 1U)) != 0U ||
        options.featureHopMs < 5 || options.featureHopMs > 250 ||
        options.maximumAlignmentOffsetMs > 60'000 || options.minimumOverlapMs == 0 ||
        options.minimumOverlapMs > 10'000 || options.maxFeatureFrames < 8 ||
        options.maxFeatureFrames > kMaximumFeatureFrames || options.maxPairEvaluations == 0 ||
        options.maxPairEvaluations > kMaximumPairEvaluations ||
        options.maxFramesPerSegment == 0 ||
        options.maxFramesPerSegment > kMaximumFramesPerSegment ||
        options.maxTotalFrames == 0 || options.maxTotalFrames > kMaximumTotalFrames) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "reference search inputs or bounded analysis options are invalid"));
    }
    const std::uint32_t sampleRate = reference.audio.sampleRate;
    if (std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
            return !valid_segment(candidate) || candidate.audio.sampleRate != sampleRate;
        })) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "all selected candidates must be valid and use the reference project rate"));
    }
    const long double maximumManualAdjustment =
        static_cast<long double>(sampleRate) * 60.0L;
    if (std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
            return candidate.alignmentAdjustmentFrames &&
                std::abs(static_cast<long double>(*candidate.alignmentAdjustmentFrames)) >
                    maximumManualAdjustment;
        })) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "manual alignment adjustment exceeds the 60-second bound"));
    }
    if (std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
            return candidate.id == reference.id;
        })) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "candidate IDs must be distinct from the explicit reference selection"));
    }
    for (std::size_t index = 0; index < candidates.size(); ++index) {
        for (std::size_t other = index + 1U; other < candidates.size(); ++other) {
            if (candidates[index].id == candidates[other].id) {
                return std::unexpected(make_error(Error::Code::invalid_argument,
                    "candidate IDs must be unique for deterministic ranking"));
            }
        }
    }
    const std::uint64_t referenceFrames = reference.audio.samples.size();
    if (referenceFrames > options.maxFramesPerSegment ||
        referenceFrames > options.maxTotalFrames) {
        return std::unexpected(make_error(Error::Code::resource_limit,
            "reference selection exceeds the configured frame cap"));
    }
    std::uint64_t totalFrames = referenceFrames;
    for (const ReferenceSegment& candidate : candidates) {
        const std::uint64_t frames = candidate.audio.samples.size();
        if (frames > options.maxFramesPerSegment ||
            frames > options.maxTotalFrames - totalFrames) {
            return std::unexpected(make_error(Error::Code::resource_limit,
                "selected segments exceed the configured frame cap"));
        }
        totalFrames += frames;
    }
    if (auto range = selected_range(reference); !range) return std::unexpected(range.error());
    for (const ReferenceSegment& candidate : candidates) {
        if (auto range = selected_range(candidate); !range) return std::unexpected(range.error());
    }
    if (!finite_audio(reference.audio, options)) {
        return std::unexpected(make_error(cancelled(options) ? Error::Code::cancelled
                                                             : Error::Code::invalid_argument,
            cancelled(options) ? "reference matching cancelled during input validation"
                               : "selected PCM contains a non-finite sample"));
    }
    for (const ReferenceSegment& candidate : candidates) {
        if (!finite_audio(candidate.audio, options)) {
            return std::unexpected(make_error(cancelled(options) ? Error::Code::cancelled
                                                                 : Error::Code::invalid_argument,
                cancelled(options) ? "reference matching cancelled during input validation"
                                   : "selected PCM contains a non-finite sample"));
        }
    }
    auto referenceSelection = selected_range(reference);
    if (!referenceSelection) return std::unexpected(referenceSelection.error());
    std::vector<SelectedRange> candidateRanges;
    candidateRanges.reserve(candidates.size());
    for (const ReferenceSegment& candidate : candidates) {
        auto range = selected_range(candidate);
        if (!range) return std::unexpected(range.error());
        candidateRanges.push_back(*range);
    }
    std::uint64_t maximumSelectedFrames = referenceSelection->end - referenceSelection->start;
    for (const SelectedRange& range : candidateRanges) {
        maximumSelectedFrames = std::max(maximumSelectedFrames, range.end - range.start);
    }
    const std::uint64_t nominalHop = std::max<std::uint64_t>(1,
        static_cast<std::uint64_t>(std::llround(
            static_cast<double>(sampleRate) * options.featureHopMs / 1000.0)));
    const std::uint64_t maximumHop = (maximumSelectedFrames +
        static_cast<std::uint64_t>(options.maxFeatureFrames) - 2U) /
        (static_cast<std::uint64_t>(options.maxFeatureFrames) - 1U);
    const std::uint64_t featureHop = std::max(nominalHop, maximumHop);
    const auto referenceLevel = selected_rms(reference, *referenceSelection, options);
    if (!referenceLevel) return std::unexpected(referenceLevel.error());
    std::optional<FeatureSet> referenceFeatures;
    if (*referenceLevel > kSilenceRms) {
        auto extracted = extract_features(reference, *referenceSelection, featureHop, options);
        if (!extracted) return std::unexpected(extracted.error());
        referenceFeatures = std::move(*extracted);
    }
    const bool referenceFeatureSignal = referenceFeatures &&
        has_signal_features(*referenceFeatures);

    ReferenceSearchResult result;
    result.algorithmVersion = kReferenceMatchAlgorithmVersion;
    result.referenceId = reference.id;
    result.sampleRate = sampleRate;
    result.featureHopFrames = featureHop;
    result.rankedCandidates.reserve(candidates.size());
    std::uint64_t pairEvaluations = 0;
    const std::uint64_t minimumOverlapFrames = std::max<std::uint64_t>(2,
        (static_cast<std::uint64_t>(sampleRate) * options.minimumOverlapMs + 999U) / 1000U);
    const std::uint64_t minimumFeatureOverlap = std::max<std::uint64_t>(2,
        (minimumOverlapFrames + featureHop - 1U) / featureHop);
    const std::int64_t maximumLag = static_cast<std::int64_t>(
        (static_cast<std::uint64_t>(sampleRate) * options.maximumAlignmentOffsetMs / 1000U) /
        featureHop);
    for (std::size_t candidateIndex = 0; candidateIndex < candidates.size(); ++candidateIndex) {
        if (cancelled(options)) {
            return std::unexpected(make_error(Error::Code::cancelled,
                "reference matching cancelled between candidate selections"));
        }
        const ReferenceSegment& candidate = candidates[candidateIndex];
        ReferenceCandidateMatch match;
        match.candidateId = candidate.id;
        const auto candidateLevel = selected_rms(candidate, candidateRanges[candidateIndex], options);
        if (!candidateLevel) return std::unexpected(candidateLevel.error());
        const bool silent = !referenceFeatureSignal || *candidateLevel <= kSilenceRms;
        if (silent) {
            match.score = 0.0;
            match.confidence = 0.0;
            add_uncertainty(match.uncertainty, ReferenceUncertainty::lowSignal);
            add_uncertainty(match.uncertainty, ReferenceUncertainty::shortOverlap);
            add_uncertainty(match.uncertainty,
                            ReferenceUncertainty::possibleMixedMaterialInterference);
            result.rankedCandidates.push_back(std::move(match));
            continue;
        }
        auto candidateFeatureResult = extract_features(candidate, candidateRanges[candidateIndex],
                                                       featureHop, options);
        if (!candidateFeatureResult) return std::unexpected(candidateFeatureResult.error());
        FeatureSet candidateFeatures = std::move(*candidateFeatureResult);
        if (!has_signal_features(candidateFeatures)) {
            match.score = 0.0;
            match.confidence = 0.0;
            add_uncertainty(match.uncertainty, ReferenceUncertainty::lowSignal);
            add_uncertainty(match.uncertainty, ReferenceUncertainty::shortOverlap);
            add_uncertainty(match.uncertainty,
                            ReferenceUncertainty::possibleMixedMaterialInterference);
            result.rankedCandidates.push_back(std::move(match));
            continue;
        }
        std::optional<AlignmentEvaluation> best;
        bool anchored = reference.firstDownbeatFrame.has_value() &&
                        candidate.firstDownbeatFrame.has_value();
        std::int64_t anchoredLag = 0;
        std::int64_t manualAdjustmentHops = 0;
        if (candidate.alignmentAdjustmentFrames) {
            manualAdjustmentHops = static_cast<std::int64_t>(std::llround(
                static_cast<long double>(*candidate.alignmentAdjustmentFrames) / featureHop));
        }
        if (anchored) {
            const long double referenceAnchor =
                static_cast<long double>(*reference.firstDownbeatFrame) -
                static_cast<long double>(referenceSelection->start);
            const long double candidateAnchor =
                static_cast<long double>(*candidate.firstDownbeatFrame) -
                static_cast<long double>(candidateRanges[candidateIndex].start);
            const long double value = (candidateAnchor - referenceAnchor) / featureHop;
            if (value < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
                value > static_cast<long double>(std::numeric_limits<std::int64_t>::max())) {
                return std::unexpected(make_error(Error::Code::invalid_argument,
                    "downbeat alignment offset is outside the supported range"));
            }
            anchoredLag = static_cast<std::int64_t>(std::llround(value));
        }
        if (anchored) anchoredLag += manualAdjustmentHops;
        const std::int64_t firstLag = anchored ? anchoredLag : -maximumLag;
        const std::int64_t lastLag = anchored ? anchoredLag : maximumLag;
        const std::uint64_t peakSeparation = std::max<std::uint64_t>(1,
            (static_cast<std::uint64_t>(sampleRate) * kAmbiguousAlignmentSeparationMs +
             999U) / (1000U * featureHop));
        const std::uint64_t lagCount = static_cast<std::uint64_t>(lastLag - firstLag) + 1U;
        if (!anchored && lagCount > kMaximumAlignmentPeaks) {
            return std::unexpected(make_error(Error::Code::resource_limit,
                "alignment peak storage exceeds its bounded lag limit"));
        }
        std::vector<AlignmentPeak> localPeaks;
        if (!anchored) localPeaks.reserve(static_cast<std::size_t>(lagCount));
        std::optional<AlignmentPeak> previousPeak;
        std::optional<AlignmentPeak> beforePreviousPeak;
        for (std::int64_t lag = firstLag; lag <= lastLag; ++lag) {
            if (((static_cast<std::uint64_t>(lag - firstLag)) & 31U) == 0U && cancelled(options)) {
                return std::unexpected(make_error(Error::Code::cancelled,
                    "reference matching cancelled during alignment search"));
            }
            const std::uint64_t refStart = lag < 0 ? static_cast<std::uint64_t>(-lag) : 0U;
            const std::uint64_t candStart = lag > 0 ? static_cast<std::uint64_t>(lag) : 0U;
            if (refStart >= referenceFeatures->frames.size() ||
                candStart >= candidateFeatures.frames.size()) continue;
            const std::uint64_t overlap = std::min<std::uint64_t>(
                referenceFeatures->frames.size() - refStart,
                candidateFeatures.frames.size() - candStart);
            if (overlap < minimumFeatureOverlap) continue;
            if (overlap > options.maxPairEvaluations - pairEvaluations) {
                return std::unexpected(make_error(Error::Code::resource_limit,
                    "candidate alignment search exceeds the bounded comparison budget"));
            }
            pairEvaluations += overlap;
            AlignmentEvaluation evaluation = evaluate_alignment(
                *referenceFeatures, candidateFeatures, lag, featureHop);
            evaluation.alignment.downbeatAnchored = anchored;
            if (!anchored) {
                const AlignmentPeak current{
                    lag, evaluation.score, evaluation.alignment.overlapFrames};
                if (!previousPeak) {
                    previousPeak = current;
                } else if (!beforePreviousPeak) {
                    if (previousPeak->score >= current.score) {
                        localPeaks.push_back(*previousPeak);
                    }
                    beforePreviousPeak = previousPeak;
                    previousPeak = current;
                } else {
                    if (previousPeak->score >= beforePreviousPeak->score &&
                        previousPeak->score >= current.score) {
                        localPeaks.push_back(*previousPeak);
                    }
                    beforePreviousPeak = previousPeak;
                    previousPeak = current;
                }
            }
            if (!best || better_alignment(evaluation, *best)) {
                best = std::move(evaluation);
            }
            if (anchored) break;
        }
        if (!anchored && previousPeak &&
            (!beforePreviousPeak || previousPeak->score >= beforePreviousPeak->score)) {
            localPeaks.push_back(*previousPeak);
        }
        std::optional<AlignmentPeak> independentRunnerUp;
        if (!anchored && best) {
            for (const AlignmentPeak& peak : localPeaks) {
                if (lag_distance(peak.lag, best->lag) < peakSeparation) continue;
                // A short crop can coincidentally resemble a full selection.
                // Only compare alternatives with substantial evidence against
                // the final winner, not against an earlier provisional peak.
                if (peak.overlapFrames * 100U <
                    best->alignment.overlapFrames * kMinimumAlternativeOverlapPercent)
                    continue;
                if (!independentRunnerUp || peak.score > independentRunnerUp->score)
                    independentRunnerUp = peak;
            }
        }
        const bool ambiguous = !anchored && best && independentRunnerUp &&
            best->score - independentRunnerUp->score <= kAmbiguousAlignmentScoreDelta;
        if (best && candidate.alignmentAdjustmentFrames && !anchored &&
            manualAdjustmentHops != 0) {
            const std::int64_t adjustedLag = best->lag + manualAdjustmentHops;
            const std::uint64_t refStart = adjustedLag < 0
                ? static_cast<std::uint64_t>(-adjustedLag) : 0U;
            const std::uint64_t candStart = adjustedLag > 0
                ? static_cast<std::uint64_t>(adjustedLag) : 0U;
            if (refStart < referenceFeatures->frames.size() &&
                candStart < candidateFeatures.frames.size()) {
                const std::uint64_t overlap = std::min<std::uint64_t>(
                    referenceFeatures->frames.size() - refStart,
                    candidateFeatures.frames.size() - candStart);
                if (overlap > options.maxPairEvaluations - pairEvaluations) {
                    return std::unexpected(make_error(Error::Code::resource_limit,
                        "manual alignment exceeds the bounded comparison budget"));
                }
                pairEvaluations += overlap;
                if (overlap >= 2U) {
                    AlignmentEvaluation adjusted = evaluate_alignment(
                        *referenceFeatures, candidateFeatures, adjustedLag, featureHop);
                    adjusted.alignment.downbeatAnchored = anchored;
                    best = adjusted;
                } else {
                    best.reset();
                }
            } else {
                best.reset();
            }
        }
        if (best) {
            match.score = best->score;
            match.components = best->components;
            match.alignment = best->alignment;
            if (ambiguous) add_uncertainty(match.uncertainty,
                                            ReferenceUncertainty::ambiguousAlignment);
        } else {
            match.score = 0.0;
            if (silent) {
                add_uncertainty(match.uncertainty, ReferenceUncertainty::lowSignal);
            }
        }
        const bool enoughOverlap = best && best->alignment.overlapFrames >= minimumOverlapFrames;
        if (!enoughOverlap) {
            add_uncertainty(match.uncertainty, ReferenceUncertainty::shortOverlap);
        }
        // The routine cannot separate stems or infer the role of full-mix material.
        add_uncertainty(match.uncertainty,
                        ReferenceUncertainty::possibleMixedMaterialInterference);
        match.usableForTimbreProposal = !ambiguous && enoughOverlap && best.has_value();
        if (best) {
            const double overlapEvidence = std::clamp(
                static_cast<double>(best->alignment.overlapFrames) /
                    (2.0 * static_cast<double>(minimumOverlapFrames)),
                0.0, 1.0);
            match.confidence = std::clamp(match.score * overlapEvidence *
                (ambiguous ? 0.1 : 1.0), 0.0, 1.0);
        }
        if (best) {
            match.timbreProposal.bands = make_suggestions(*best,
                match.usableForTimbreProposal, sampleRate);
        }
        result.rankedCandidates.push_back(std::move(match));
    }
    std::stable_sort(result.rankedCandidates.begin(), result.rankedCandidates.end(),
        [](const ReferenceCandidateMatch& left, const ReferenceCandidateMatch& right) {
            if (left.score != right.score) return left.score > right.score;
            return left.candidateId < right.candidateId;
        });
    return result;
}

} // namespace divisi::analysis
