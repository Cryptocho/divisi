#include <divisi/analysis.hpp>

#include <pocketfft_hdronly.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

namespace divisi::analysis {
namespace {

constexpr double kSilenceDb = -160.0;
constexpr double kLoudnessOffset = -0.691;
constexpr std::size_t kTruePeakTaps = 64;
constexpr std::array<double, 12> kBandEdges{
    20.0, 40.0, 80.0, 160.0, 315.0, 630.0,
    1250.0, 2500.0, 5000.0, 10000.0, 16000.0, 20000.0};
constexpr std::size_t kMaximumMatchSignals = 16;

Error make_error(Error::Code code, std::string message) {
    return Error{code, std::move(message)};
}

double amp_db(double value) noexcept {
    if (!(value > 0.0)) return kSilenceDb;
    return std::max(kSilenceDb, 20.0 * std::log10(value));
}

double power_db(double value) noexcept {
    if (!(value > 0.0)) return kSilenceDb;
    return std::max(kSilenceDb, 10.0 * std::log10(value));
}
double ratio_db(double numerator, double denominator) noexcept {
    if (numerator == 0.0 && denominator == 0.0) return 0.0;
    if (!(denominator > 0.0)) return 160.0;
    if (!(numerator > 0.0)) return kSilenceDb;
    return std::clamp(20.0 * std::log10(numerator / denominator),
                     kSilenceDb, 160.0);
}

std::optional<double> to_lufs(double energy) noexcept {
    if (!(energy > 0.0) || !std::isfinite(energy)) return std::nullopt;
    const double value = kLoudnessOffset + 10.0 * std::log10(energy);
    if (!std::isfinite(value)) return std::nullopt;
    return std::max(kSilenceDb, value);
}

std::uint64_t ceil_div(std::uint64_t a, std::uint64_t b) noexcept {
    return a / b + (a % b != 0 ? 1U : 0U);
}

struct BiquadCoefficients {
    double b0{};
    double b1{};
    double b2{};
    double a1{};
    double a2{};
};

BiquadCoefficients high_shelf(double sampleRate) {
    constexpr double frequency = 1681.974450955533;
    constexpr double gainDb = 3.999843853973347;
    constexpr double q = 0.7071752369554196;
    const double k = std::tan(std::numbers::pi * frequency / sampleRate);
    const double highGain = std::pow(10.0, gainDb / 20.0);
    const double shelfGain = std::pow(highGain, 0.4996667741545416);
    const double a0 = 1.0 + k / q + k * k;
    return {
        (highGain + shelfGain * k / q + k * k) / a0,
        2.0 * (k * k - highGain) / a0,
        (highGain - shelfGain * k / q + k * k) / a0,
        2.0 * (k * k - 1.0) / a0,
        (1.0 - k / q + k * k) / a0,
    };
}

BiquadCoefficients high_pass(double sampleRate) {
    constexpr double frequency = 38.13547087602444;
    constexpr double q = 0.5003270373238773;
    const double w0 = 2.0 * std::numbers::pi * frequency / sampleRate;
    const double cosine = std::cos(w0);
    const double alpha = std::sin(w0) / (2.0 * q);
    const double a0 = 1.0 + alpha;
    return {
        (1.0 + cosine) / (2.0 * a0),
        -(1.0 + cosine) / a0,
        (1.0 + cosine) / (2.0 * a0),
        -2.0 * cosine / a0,
        (1.0 - alpha) / a0,
    };
}

struct Biquad {
    BiquadCoefficients coefficients;
    double z1{};
    double z2{};

    double process(double input) noexcept {
        const double output = coefficients.b0 * input + z1;
        z1 = coefficients.b1 * input - coefficients.a1 * output + z2;
        z2 = coefficients.b2 * input - coefficients.a2 * output;
        return output;
    }
};

struct KWeighting {
    std::array<Biquad, 2> shelf;
    std::array<Biquad, 2> highPass;

    explicit KWeighting(double sampleRate)
        : shelf{{Biquad{high_shelf(sampleRate)}, Biquad{high_shelf(sampleRate)}}},
          highPass{{Biquad{high_pass(sampleRate)}, Biquad{high_pass(sampleRate)}}} {}

    double process(const Stereo& sample) noexcept {
        const double left = highPass[0].process(shelf[0].process(sample.l));
        const double right = highPass[1].process(shelf[1].process(sample.r));
        return left * left + right * right;
    }
};

using PhaseCoefficients = std::array<std::array<double, kTruePeakTaps>, 3>;

const PhaseCoefficients& true_peak_coefficients() {
    static const PhaseCoefficients coefficients = [] {
        PhaseCoefficients result{};
        constexpr double half = static_cast<double>(kTruePeakTaps) / 2.0;
        for (std::size_t phase = 1; phase <= 3; ++phase) {
            const double fraction = static_cast<double>(phase) / 4.0;
            double sum = 0.0;
            for (std::size_t tap = 0; tap < kTruePeakTaps; ++tap) {
                const double offset = static_cast<double>(tap) - 31.0;
                const double distance = fraction - offset;
                const double sinc = std::abs(distance) < 1e-14
                    ? 1.0
                    : std::sin(std::numbers::pi * distance) /
                        (std::numbers::pi * distance);
                const double x = distance / half;
                const double window = std::abs(x) >= 1.0
                    ? 0.0
                    : 0.42 + 0.5 * std::cos(std::numbers::pi * x) +
                        0.08 * std::cos(2.0 * std::numbers::pi * x);
                result[phase - 1][tap] = sinc * window;
                sum += result[phase - 1][tap];
            }
            for (double& coefficient : result[phase - 1]) coefficient /= sum;
        }
        return result;
    }();
    return coefficients;
}

double sample_at(std::span<const Stereo> samples, std::int64_t frame,
                 bool right) noexcept {
    if (frame < 0 || static_cast<std::uint64_t>(frame) >= samples.size()) return 0.0;
    return right ? samples[static_cast<std::size_t>(frame)].r
                 : samples[static_cast<std::size_t>(frame)].l;
}

double reconstructed_sample(std::span<const Stereo> samples, std::int64_t center,
                            std::size_t phaseIndex, bool right) noexcept {
    const auto& coefficients = true_peak_coefficients()[phaseIndex];
    double value = 0.0;
    for (std::size_t tap = 0; tap < kTruePeakTaps; ++tap) {
        const std::int64_t offset = static_cast<std::int64_t>(tap) - 31;
        value += sample_at(samples, center + offset, right) * coefficients[tap];
    }
    return value;
}

double measure_true_peak_channel(std::span<const Stereo> samples, std::size_t frame,
                                 double currentPeak, bool right) noexcept {
    double peak = currentPeak;
    for (std::size_t phase = 0; phase < 3; ++phase) {
        peak = std::max(peak, std::abs(reconstructed_sample(
            samples, static_cast<std::int64_t>(frame), phase, right)));
    }
    return peak;
}

struct EnergyRing {
    std::vector<double> values;
    std::size_t position{};
    std::size_t filled{};
    double sum{};

    explicit EnergyRing(std::size_t size) : values(size) {}

    void push(double value) noexcept {
        if (filled == values.size()) {
            sum -= values[position];
        } else {
            ++filled;
        }
        values[position] = value;
        sum += value;
        position = (position + 1) % values.size();
    }
};

std::vector<std::pair<double, double>> make_bands(double nyquist) {
    std::vector<std::pair<double, double>> bands;
    for (std::size_t i = 0; i + 1 < kBandEdges.size(); ++i) {
        const double low = kBandEdges[i];
        const double high = std::min(kBandEdges[i + 1], nyquist);
        if (high > low) bands.emplace_back(low, high);
        if (high >= nyquist) break;
    }
    return bands;
}

bool valid_audio(AudioView audio) noexcept {
    return audio.sampleRate >= 8'000 && audio.sampleRate <= 384'000 &&
           !audio.samples.empty();
}

std::string disabled_reason(MatchDisableReason reason) {
    switch (reason) {
    case MatchDisableReason::none: return {};
    case MatchDisableReason::invalid_input: return "at least two valid signals are required";
    case MatchDisableReason::too_short: return "signal is shorter than the configured loudness window";
    case MatchDisableReason::silence_or_below_gate: return "signal is silent or below the BS.1770 absolute gate";
    case MatchDisableReason::invalid_loudness: return "integrated loudness or true-peak measurement is unavailable";
    }
    return "matching is unavailable";
}

GroupMatchPlan disabled_plan(MatchDisableReason reason, double ceiling,
                            std::size_t inputCount) {
    GroupMatchPlan plan;
    plan.disableReason = reason;
    plan.reason = disabled_reason(reason);
    plan.truePeakCeilingDbtp = ceiling;
    plan.inputs.resize(inputCount);
    return plan;
}

Result<GroupMatchPlan> match_analyses(std::span<const Analysis> analyses,
                                     const MatchOptions& options) {
    if (!std::isfinite(options.truePeakCeilingDbtp) ||
        !std::isfinite(options.silenceGateLufs) || options.minimumWindowMs == 0) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "match ceiling/gate must be finite and minimum window nonzero"));
    }
    if (analyses.size() < 2) {
        return disabled_plan(MatchDisableReason::invalid_input,
                             options.truePeakCeilingDbtp, analyses.size());
    }
    if (analyses.size() > kMaximumMatchSignals) {
        return std::unexpected(make_error(Error::Code::resource_limit,
            "common monitor matching is bounded to 16 signals"));
    }
    GroupMatchPlan plan;
    plan.inputs.reserve(analyses.size());
    plan.truePeakCeilingDbtp = options.truePeakCeilingDbtp;
    double target = std::numeric_limits<double>::infinity();
    for (const Analysis& analysis : analyses) {
        if (analysis.sampleRate < 8'000 || analysis.sampleRate > 384'000 ||
            analysis.frameCount == 0) {
            return disabled_plan(MatchDisableReason::invalid_input,
                                 options.truePeakCeilingDbtp, analyses.size());
        }
        const std::uint64_t minimumFrames = ceil_div(
            static_cast<std::uint64_t>(analysis.sampleRate) * options.minimumWindowMs,
            1000);
        if (analysis.frameCount < minimumFrames) {
            return disabled_plan(MatchDisableReason::too_short,
                                 options.truePeakCeilingDbtp, analyses.size());
        }
        if (!analysis.integratedLufs ||
            *analysis.integratedLufs < options.silenceGateLufs) {
            return disabled_plan(MatchDisableReason::silence_or_below_gate,
                                 options.truePeakCeilingDbtp, analyses.size());
        }
        if (!std::isfinite(*analysis.integratedLufs) ||
            !std::isfinite(analysis.truePeakDbtp)) {
            return disabled_plan(MatchDisableReason::invalid_loudness,
                                 options.truePeakCeilingDbtp, analyses.size());
        }
        const double loudness = *analysis.integratedLufs;
        const double peakSafeLoudness = loudness +
            options.truePeakCeilingDbtp - analysis.truePeakDbtp;
        target = std::min({target, loudness, peakSafeLoudness});
        plan.inputs.push_back(MonitorCoefficient{
            loudness, analysis.truePeakDbtp, 1.0, 0.0});
    }
    if (!std::isfinite(target)) {
        return disabled_plan(MatchDisableReason::invalid_loudness,
                             options.truePeakCeilingDbtp, analyses.size());
    }
    plan.enabled = true;
    plan.disableReason = MatchDisableReason::none;
    plan.targetLufs = target;
    plan.reason = "matched to one common target within every signal's true-peak ceiling";
    for (MonitorCoefficient& input : plan.inputs) {
        input.gainDb = target - input.inputLufs;
        input.gain = std::pow(10.0, input.gainDb / 20.0);
    }
    return plan;
}

} // namespace

Result<Analysis> analyze(AudioView audio, const AnalysisOptions& options) {
    if (!valid_audio(audio)) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "audio must contain stereo frames at a sample rate from 8 kHz to 384 kHz"));
    }
    const std::uint64_t frameCount = audio.samples.size();
    constexpr std::uint64_t absoluteFrameLimit = 250'000'000;
    if (options.maxInputFrames == 0 || frameCount > options.maxInputFrames ||
        frameCount > absoluteFrameLimit) {
        return std::unexpected(make_error(Error::Code::resource_limit,
            "input exceeds the configured or absolute analysis frame limit"));
    }
    if (options.fftSize < 16 || options.fftSize > 32768 ||
        (options.fftSize & (options.fftSize - 1U)) != 0 ||
        options.fftHopSize == 0 || options.fftHopSize > options.fftSize ||
        options.levelWindowMs == 0 || options.processingBlockFrames == 0 ||
        options.maxSpectrumFrames > 1'000'000 ||
        options.maxLoudnessPoints > 1'000'000 || options.maxLevelPoints > 1'000'000) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "analysis window, hop, or bounded result limits are invalid"));
    }
    const std::size_t binCount = static_cast<std::size_t>(options.fftSize / 2U) + 1U;
    constexpr std::size_t maxSpectrumBytes = 128U * 1024U * 1024U;
    constexpr std::size_t maxSeriesBytes = 64U * 1024U * 1024U;
    const std::size_t spectrumBytes = options.maxSpectrumFrames *
        binCount * 2U * sizeof(float);
    const std::size_t seriesBytes = options.maxLevelPoints * sizeof(LevelPoint) +
        2U * options.maxLoudnessPoints * sizeof(LoudnessPoint);
    if ((options.includeSpectrum && spectrumBytes > maxSpectrumBytes) ||
        seriesBytes > maxSeriesBytes) {
        return std::unexpected(make_error(Error::Code::resource_limit,
            "requested analysis series exceed the bounded output-memory budget"));
    }
    if (options.maxSpectrumBins < binCount) {
        return std::unexpected(make_error(Error::Code::resource_limit,
            "FFT bin count exceeds the configured spectrum bin limit"));
    }
    if (options.stopToken.stop_requested()) {
        return std::unexpected(make_error(Error::Code::cancelled, "analysis cancelled"));
    }

    // Validate finite PCM before reconstruction/filtering can propagate a NaN.
    for (std::size_t start = 0; start < audio.samples.size();
         start += options.processingBlockFrames) {
        if (options.stopToken.stop_requested()) {
            return std::unexpected(make_error(Error::Code::cancelled, "analysis cancelled"));
        }
        const std::size_t end = std::min(audio.samples.size(),
            start + static_cast<std::size_t>(options.processingBlockFrames));
        for (std::size_t i = start; i < end; ++i) {
            if (!std::isfinite(audio.samples[i].l) || !std::isfinite(audio.samples[i].r)) {
                return std::unexpected(make_error(Error::Code::invalid_argument,
                    "PCM contains a non-finite sample"));
            }
        }
    }

    Analysis result;
    result.sampleRate = audio.sampleRate;
    result.frameCount = frameCount;
    KWeighting weighting(static_cast<double>(audio.sampleRate));
    const std::size_t momentaryFrames = std::max<std::size_t>(1,
        static_cast<std::size_t>(std::llround(audio.sampleRate * 0.400)));
    const std::size_t shortTermFrames = std::max<std::size_t>(momentaryFrames,
        static_cast<std::size_t>(std::llround(audio.sampleRate * 3.0)));
    EnergyRing momentary(momentaryFrames);
    EnergyRing shortTerm(shortTermFrames);
    const std::size_t momentaryHop = std::max<std::size_t>(1,
        static_cast<std::size_t>(std::llround(audio.sampleRate * 0.100)));
    const std::size_t shortTermHop = std::max<std::size_t>(1,
        static_cast<std::size_t>(std::llround(audio.sampleRate * 1.0)));
    const std::size_t momentaryStride = options.maxLoudnessPoints == 0 ?
        std::numeric_limits<std::size_t>::max() : std::max<std::size_t>(1,
            static_cast<std::size_t>(ceil_div(ceil_div(frameCount, momentaryHop),
                                               options.maxLoudnessPoints)));
    const std::size_t shortTermStride = options.maxLoudnessPoints == 0 ?
        std::numeric_limits<std::size_t>::max() : std::max<std::size_t>(1,
            static_cast<std::size_t>(ceil_div(ceil_div(frameCount, shortTermHop),
                                               options.maxLoudnessPoints)));
    const std::uint64_t loudnessHop = momentaryHop;
    std::vector<double> integratedBlockEnergy;
    integratedBlockEnergy.reserve(static_cast<std::size_t>(
        ceil_div(frameCount, loudnessHop)));

    const std::uint64_t baseLevelWindow = std::max<std::uint64_t>(1,
        static_cast<std::uint64_t>(std::llround(
            static_cast<double>(audio.sampleRate) * options.levelWindowMs / 1000.0)));
    const std::uint64_t levelWindow = std::max(baseLevelWindow,
        options.maxLevelPoints == 0 ? frameCount : ceil_div(frameCount, options.maxLevelPoints));
    double levelPeak = 0.0;
    double levelSquares = 0.0;
    std::uint64_t levelStart = 0;

    double leftPeak = 0.0;
    double rightPeak = 0.0;
    double truePeakLeft = 0.0;
    double truePeakRight = 0.0;
    double leftSquares = 0.0;
    double rightSquares = 0.0;
    double midSquares = 0.0;
    double sideSquares = 0.0;
    double sumLeft = 0.0;
    double sumRight = 0.0;
    double sumLeftSquare = 0.0;
    double sumRightSquare = 0.0;
    double sumCross = 0.0;
    double totalPeak = 0.0;
    double levelCount = 0.0;

    for (std::size_t blockStart = 0; blockStart < audio.samples.size();
         blockStart += options.processingBlockFrames) {
        if (options.stopToken.stop_requested()) {
            return std::unexpected(make_error(Error::Code::cancelled, "analysis cancelled"));
        }
        const std::size_t blockEnd = std::min(audio.samples.size(),
            blockStart + static_cast<std::size_t>(options.processingBlockFrames));
        for (std::size_t i = blockStart; i < blockEnd; ++i) {
            const Stereo sample = audio.samples[i];
            const double left = sample.l;
            const double right = sample.r;
            const double leftAbs = std::abs(left);
            const double rightAbs = std::abs(right);
            leftPeak = std::max(leftPeak, leftAbs);
            rightPeak = std::max(rightPeak, rightAbs);
            truePeakLeft = measure_true_peak_channel(audio.samples, i,
                std::max(truePeakLeft, leftAbs), false);
            truePeakRight = measure_true_peak_channel(audio.samples, i,
                std::max(truePeakRight, rightAbs), true);
            leftSquares += left * left;
            rightSquares += right * right;
            sumLeft += left;
            sumRight += right;
            sumLeftSquare += left * left;
            sumRightSquare += right * right;
            sumCross += left * right;
            const double mid = (left + right) * 0.5;
            const double side = (left - right) * 0.5;
            midSquares += mid * mid;
            sideSquares += side * side;
            totalPeak = std::max({totalPeak, leftAbs, rightAbs});
            levelPeak = std::max({levelPeak, leftAbs, rightAbs});
            levelSquares += (left * left + right * right) * 0.5;
            levelCount += 1.0;
            const double weightedPower = weighting.process(sample);
            momentary.push(weightedPower);
            shortTerm.push(weightedPower);
            const std::uint64_t endFrame = static_cast<std::uint64_t>(i) + 1;
            if (momentary.filled == momentaryFrames &&
                (endFrame - momentaryFrames) % momentaryHop == 0) {
                const double energy = momentary.sum / static_cast<double>(momentaryFrames);
                integratedBlockEnergy.push_back(energy);
                if (result.momentaryLoudness.size() < options.maxLoudnessPoints &&
                    (integratedBlockEnergy.size() - 1U) % momentaryStride == 0) {
                    if (const auto lufs = to_lufs(energy)) {
                        result.momentaryLoudness.push_back({
                            endFrame - momentaryFrames, endFrame, *lufs});
                    }
                }
            }
            if (shortTerm.filled == shortTermFrames &&
                (endFrame - shortTermFrames) % shortTermHop == 0 &&
                result.shortTermLoudness.size() < options.maxLoudnessPoints &&
                ((endFrame - shortTermFrames) / shortTermHop) % shortTermStride == 0) {
                const double energy = shortTerm.sum / static_cast<double>(shortTermFrames);
                if (const auto lufs = to_lufs(energy)) {
                    result.shortTermLoudness.push_back({
                        endFrame - shortTermFrames, endFrame, *lufs});
                }
            }
            if (endFrame - levelStart == levelWindow || endFrame == frameCount) {
                const double rms = std::sqrt(levelSquares / levelCount);
                if (result.levels.size() < options.maxLevelPoints) {
                    result.levels.push_back({levelStart, endFrame, amp_db(levelPeak),
                        amp_db(rms), amp_db(rms) < kSilenceDb ? 0.0 :
                            amp_db(levelPeak) - amp_db(rms)});
                }
                levelStart = endFrame;
                levelPeak = 0.0;
                levelSquares = 0.0;
                levelCount = 0.0;
            }
        }
    }

    const double truePeak = std::max(truePeakLeft, truePeakRight);
    result.channels[0] = {leftPeak, amp_db(leftPeak),
        std::sqrt(leftSquares / static_cast<double>(frameCount)),
        amp_db(std::sqrt(leftSquares / static_cast<double>(frameCount))),
        truePeakLeft, amp_db(truePeakLeft)};
    result.channels[1] = {rightPeak, amp_db(rightPeak),
        std::sqrt(rightSquares / static_cast<double>(frameCount)),
        amp_db(std::sqrt(rightSquares / static_cast<double>(frameCount))),
        truePeakRight, amp_db(truePeakRight)};
    result.peak = totalPeak;
    result.peakDbfs = amp_db(totalPeak);
    result.rms = std::sqrt((leftSquares + rightSquares) /
                           (2.0 * static_cast<double>(frameCount)));
    result.rmsDbfs = amp_db(result.rms);
    result.truePeak = truePeak;
    result.truePeakDbtp = amp_db(truePeak);
    result.midRms = std::sqrt(midSquares / static_cast<double>(frameCount));
    result.sideRms = std::sqrt(sideSquares / static_cast<double>(frameCount));
    result.sideToMidDb = ratio_db(result.sideRms, result.midRms);
    const double count = static_cast<double>(frameCount);
    const double centeredLeft = sumLeftSquare - sumLeft * sumLeft / count;
    const double centeredRight = sumRightSquare - sumRight * sumRight / count;
    const double centeredCross = sumCross - sumLeft * sumRight / count;
    if (centeredLeft > 0.0 && centeredRight > 0.0) {
        result.leftRightCorrelation = std::clamp(
            centeredCross / std::sqrt(centeredLeft * centeredRight), -1.0, 1.0);
    }

    if (!integratedBlockEnergy.empty()) {
        double absoluteGateEnergy = 0.0;
        std::size_t absoluteGateCount = 0;
        for (const double energy : integratedBlockEnergy) {
            const auto lufs = to_lufs(energy);
            if (lufs && *lufs >= -70.0) {
                absoluteGateEnergy += energy;
                ++absoluteGateCount;
            }
        }
        if (absoluteGateCount != 0) {
            const double ungatedLufs = *to_lufs(
                absoluteGateEnergy / static_cast<double>(absoluteGateCount));
            const double relativeThreshold = ungatedLufs - 10.0;
            double gatedEnergy = 0.0;
            std::size_t gatedCount = 0;
            for (const double energy : integratedBlockEnergy) {
                const auto lufs = to_lufs(energy);
                if (lufs && *lufs >= -70.0 && *lufs >= relativeThreshold) {
                    gatedEnergy += energy;
                    ++gatedCount;
                }
            }
            if (gatedCount != 0) {
                result.integratedLufs = to_lufs(
                    gatedEnergy / static_cast<double>(gatedCount));
            }
        }
    }

    // Calibrated, bounded one-sided Hann STFT. FFT frames are processed one at
    // a time; only the requested, capped display frames are retained.
    result.spectrum.fftSize = options.fftSize;
    result.spectrum.hopSize = options.fftHopSize;
    const std::uint64_t stftCount = ceil_div(frameCount, options.fftHopSize);
    const std::uint64_t spectrumStride = options.maxSpectrumFrames == 0 ?
        std::numeric_limits<std::uint64_t>::max() : std::max<std::uint64_t>(1,
            ceil_div(stftCount, options.maxSpectrumFrames));
    if (options.includeSpectrum) {
        result.spectrum.frequenciesHz.reserve(binCount);
        for (std::size_t bin = 0; bin < binCount; ++bin) {
            result.spectrum.frequenciesHz.push_back(
                static_cast<double>(bin) * audio.sampleRate / options.fftSize);
        }
    }
    const auto bandRanges = make_bands(static_cast<double>(audio.sampleRate) * 0.5);
    std::vector<double> leftBandPower(bandRanges.size());
    std::vector<double> rightBandPower(bandRanges.size());
    std::vector<std::size_t> bandBinCount(bandRanges.size());
    for (std::size_t bin = 0; bin < binCount; ++bin) {
        const double frequency = static_cast<double>(bin) * audio.sampleRate / options.fftSize;
        for (std::size_t band = 0; band < bandRanges.size(); ++band) {
            if (frequency >= bandRanges[band].first && frequency < bandRanges[band].second) {
                ++bandBinCount[band];
            }
        }
    }
    std::vector<double> window(options.fftSize);
    double windowPower = 0.0;
    for (std::size_t i = 0; i < window.size(); ++i) {
        window[i] = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * i /
            static_cast<double>(window.size() - 1U));
        windowPower += window[i] * window[i];
    }
    std::vector<double> fftLeft(options.fftSize);
    std::vector<double> fftRight(options.fftSize);
    std::vector<std::complex<double>> binsLeft(binCount);
    std::vector<std::complex<double>> binsRight(binCount);
    const pocketfft::shape_t shape{options.fftSize};
    const pocketfft::stride_t inputStride{static_cast<std::ptrdiff_t>(sizeof(double))};
    const pocketfft::stride_t outputStride{
        static_cast<std::ptrdiff_t>(sizeof(std::complex<double>))};
    for (std::uint64_t frameIndex = 0, start = 0; start < frameCount;
         ++frameIndex, start += options.fftHopSize) {
        if (frameIndex % std::max<std::uint32_t>(1, options.processingBlockFrames /
                options.fftHopSize) == 0 && options.stopToken.stop_requested()) {
            return std::unexpected(make_error(Error::Code::cancelled, "analysis cancelled"));
        }
        std::fill(fftLeft.begin(), fftLeft.end(), 0.0);
        std::fill(fftRight.begin(), fftRight.end(), 0.0);
        const std::uint64_t available = std::min<std::uint64_t>(
            options.fftSize, frameCount - start);
        for (std::size_t i = 0; i < available; ++i) {
            fftLeft[i] = static_cast<double>(audio.samples[
                static_cast<std::size_t>(start + i)].l) * window[i];
            fftRight[i] = static_cast<double>(audio.samples[
                static_cast<std::size_t>(start + i)].r) * window[i];
        }
        pocketfft::r2c(shape, inputStride, outputStride, 0, true,
            fftLeft.data(), binsLeft.data(), 1.0);
        pocketfft::r2c(shape, inputStride, outputStride, 0, true,
            fftRight.data(), binsRight.data(), 1.0);
        const bool retainFrame = options.includeSpectrum && options.maxSpectrumFrames != 0 &&
            frameIndex % spectrumStride == 0;
        SpectrumFrame spectrumFrame;
        if (retainFrame) {
            spectrumFrame.centerFrame = std::min<std::uint64_t>(
                frameCount, start + options.fftSize / 2U);
            spectrumFrame.leftPower.resize(binCount);
            spectrumFrame.rightPower.resize(binCount);
        }
        for (std::size_t bin = 0; bin < binCount; ++bin) {
            const double oneSided = bin == 0 || bin + 1 == binCount ? 1.0 : 2.0;
            const double scale = oneSided / (options.fftSize * windowPower);
            const double leftPower = std::norm(binsLeft[bin]) * scale;
            const double rightPower = std::norm(binsRight[bin]) * scale;
            const double frequency = static_cast<double>(bin) * audio.sampleRate /
                                     options.fftSize;
            for (std::size_t band = 0; band < bandRanges.size(); ++band) {
                if (frequency >= bandRanges[band].first && frequency < bandRanges[band].second) {
                    leftBandPower[band] += leftPower;
                    rightBandPower[band] += rightPower;
                }
            }
            if (retainFrame) {
                spectrumFrame.leftPower[bin] = static_cast<float>(leftPower);
                spectrumFrame.rightPower[bin] = static_cast<float>(rightPower);
            }
        }
        if (retainFrame) result.spectrum.frames.push_back(std::move(spectrumFrame));
    }
    for (std::size_t band = 0; band < bandRanges.size(); ++band) {
        if (bandBinCount[band] == 0 || stftCount == 0) continue;
        const double leftPower = leftBandPower[band] / static_cast<double>(stftCount);
        const double rightPower = rightBandPower[band] / static_cast<double>(stftCount);
        result.bands.push_back({bandRanges[band].first, bandRanges[band].second,
            leftPower, rightPower, power_db(leftPower), power_db(rightPower)});
    }
    return result;
}

Result<Difference> aligned_difference(AudioView reference, AudioView candidate,
                                      const DifferenceOptions& options) {
    if (!valid_audio(reference) || !valid_audio(candidate) ||
        reference.sampleRate != candidate.sampleRate ||
        !std::isfinite(options.candidateGain) || options.candidateGain < 0.0 ||
        options.windowMs == 0 || options.maxTimePoints == 0 ||
        options.maxTimePoints > 1'000'000) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "difference needs valid equal-rate stereo inputs and finite nonnegative gain"));
    }
    if (options.referenceStartFrame >= reference.samples.size() ||
        options.candidateStartFrame >= candidate.samples.size()) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "difference alignment offset is outside an input"));
    }
    const std::uint64_t available = std::min<std::uint64_t>(
        reference.samples.size() - options.referenceStartFrame,
        candidate.samples.size() - options.candidateStartFrame);
    const std::uint64_t count = options.frameCount == 0 ? available : options.frameCount;
    if (count == 0 || count > available) {
        return std::unexpected(make_error(Error::Code::invalid_argument,
            "difference frame count exceeds the aligned overlap"));
    }
    if (count > 250'000'000) {
        return std::unexpected(make_error(Error::Code::resource_limit,
            "difference exceeds the absolute frame limit"));
    }
    Difference result;
    result.frameCount = count;
    result.referenceStartFrame = options.referenceStartFrame;
    result.candidateStartFrame = options.candidateStartFrame;
    result.candidateGain = options.candidateGain;
    result.sign = options.sign;
    const std::uint64_t baseWindow = std::max<std::uint64_t>(1,
        static_cast<std::uint64_t>(std::llround(
            static_cast<double>(reference.sampleRate) * options.windowMs / 1000.0)));
    const std::uint64_t windowFrames = std::max(baseWindow,
        ceil_div(count, options.maxTimePoints));
    double leftSquares = 0.0;
    double rightSquares = 0.0;
    double peak = 0.0;
    double windowSquares = 0.0;
    double windowPeak = 0.0;
    std::uint64_t windowStart = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        if (i % 4096U == 0 && options.stopToken.stop_requested()) {
            return std::unexpected(make_error(Error::Code::cancelled,
                "difference analysis cancelled"));
        }
        const Stereo a = reference.samples[static_cast<std::size_t>(
            options.referenceStartFrame + i)];
        const Stereo b = candidate.samples[static_cast<std::size_t>(
            options.candidateStartFrame + i)];
        if (!std::isfinite(a.l) || !std::isfinite(a.r) ||
            !std::isfinite(b.l) || !std::isfinite(b.r)) {
            return std::unexpected(make_error(Error::Code::invalid_argument,
                "difference input contains a non-finite sample"));
        }
        const double sign = options.sign == DifferenceSign::referenceMinusCandidate
            ? 1.0 : -1.0;
        const double left = sign * (static_cast<double>(a.l) -
            options.candidateGain * static_cast<double>(b.l));
        const double right = sign * (static_cast<double>(a.r) -
            options.candidateGain * static_cast<double>(b.r));
        if (!std::isfinite(left) || !std::isfinite(right)) {
            return std::unexpected(make_error(Error::Code::invalid_argument,
                "difference gain overflows the finite analysis range"));
        }
        const double framePeak = std::max(std::abs(left), std::abs(right));
        const double framePower = (left * left + right * right) * 0.5;
        peak = std::max(peak, framePeak);
        leftSquares += left * left;
        rightSquares += right * right;
        windowPeak = std::max(windowPeak, framePeak);
        windowSquares += framePower;
        if (i + 1U - windowStart == windowFrames || i + 1U == count) {
            const double windowRms = std::sqrt(windowSquares /
                static_cast<double>(i + 1U - windowStart));
            result.timeSeries.push_back({windowStart, i + 1U,
                amp_db(windowPeak), amp_db(windowRms)});
            windowStart = i + 1U;
            windowPeak = 0.0;
            windowSquares = 0.0;
        }
    }
    result.peak = peak;
    result.peakDbfs = amp_db(peak);
    result.rms = std::sqrt((leftSquares + rightSquares) /
                           (2.0 * static_cast<double>(count)));
    result.rmsDbfs = amp_db(result.rms);
    return result;
}

Result<GroupMatchPlan> common_monitor_match(std::span<const Analysis> analyses,
                                            const MatchOptions& options) {
    return match_analyses(analyses, options);
}

Result<GroupMatchPlan> common_monitor_match(std::span<const AudioView> audio,
                                            const MatchOptions& options) {
    if (audio.size() < 2) {
        return disabled_plan(MatchDisableReason::invalid_input,
                             options.truePeakCeilingDbtp, audio.size());
    }
    if (audio.size() > kMaximumMatchSignals) {
        return std::unexpected(make_error(Error::Code::resource_limit,
            "common monitor matching is bounded to 16 signals"));
    }
    const std::uint64_t minimumMs = options.minimumWindowMs;
    for (const AudioView view : audio) {
        if (!valid_audio(view)) {
            return disabled_plan(MatchDisableReason::invalid_input,
                                 options.truePeakCeilingDbtp, audio.size());
        }
        const std::uint64_t minimumFrames = ceil_div(
            static_cast<std::uint64_t>(view.sampleRate) * minimumMs, 1000);
        if (view.samples.size() < minimumFrames) {
            return disabled_plan(MatchDisableReason::too_short,
                                 options.truePeakCeilingDbtp, audio.size());
        }
    }
    std::vector<Analysis> analyses;
    analyses.reserve(audio.size());
    for (const AudioView view : audio) {
        AnalysisOptions analysisOptions = options.analysisOptions;
        analysisOptions.includeSpectrum = false;
        analysisOptions.maxLevelPoints = 0;
        analysisOptions.maxLoudnessPoints = 0;
        auto measured = analyze(view, analysisOptions);
        if (!measured) return std::unexpected(measured.error());
        analyses.push_back(std::move(*measured));
    }
    return match_analyses(analyses, options);
}

Result<MatchPlan> common_monitor_match(AudioView reference, AudioView candidate,
                                       const MatchOptions& options) {
    const std::array<AudioView, 2> inputs{reference, candidate};
    auto group = common_monitor_match(inputs, options);
    if (!group) return std::unexpected(group.error());
    MatchPlan result;
    result.enabled = group->enabled;
    result.disableReason = group->disableReason;
    result.reason = group->reason;
    result.truePeakCeilingDbtp = group->truePeakCeilingDbtp;
    if (group->inputs.size() == 2) {
        result.referenceLufs = group->inputs[0].inputLufs;
        result.candidateLufs = group->inputs[1].inputLufs;
        result.referenceGain = group->inputs[0].gain;
        result.candidateGain = group->inputs[1].gain;
        result.referenceGainDb = group->inputs[0].gainDb;
        result.candidateGainDb = group->inputs[1].gainDb;
        result.targetLufs = group->targetLufs;
    }
    return result;
}

} // namespace divisi::analysis
