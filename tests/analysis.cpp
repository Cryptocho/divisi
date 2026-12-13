#include <divisi/analysis.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <stop_token>
#include <vector>

using namespace divisi;
using namespace divisi::analysis;

namespace {

std::vector<Stereo> make_tone(std::uint32_t sampleRate, std::size_t frames,
                              double frequency, double amplitude,
                              double rightScale = 1.0, double phase = 0.0) {
    std::vector<Stereo> samples(frames);
    for (std::size_t i = 0; i < frames; ++i) {
        const double value = amplitude * std::sin(2.0 * std::numbers::pi * frequency *
            static_cast<double>(i) / sampleRate + phase);
        samples[i] = {static_cast<float>(value), static_cast<float>(value * rightScale)};
    }
    return samples;
}

} // namespace

TEST_CASE("analysis reports real stereo peaks RMS, phase and M/S") {
    constexpr std::uint32_t rate = 48'000;
    auto samples = make_tone(rate, rate, 997.0, 0.5, -1.0);
    const Stereo original = samples[321];
    AnalysisOptions options;
    options.includeSpectrum = false;
    auto measured = analyze({samples, rate}, options);
    REQUIRE(measured);
    CHECK(measured->peak == doctest::Approx(0.5).epsilon(0.003));
    CHECK(measured->rms == doctest::Approx(0.5 / std::sqrt(2.0)).epsilon(0.003));
    REQUIRE(measured->leftRightCorrelation);
    CHECK(*measured->leftRightCorrelation == doctest::Approx(-1.0).epsilon(1e-8));
    CHECK(measured->midRms < 1e-7);
    CHECK(measured->sideRms == doctest::Approx(measured->rms).epsilon(1e-8));
    CHECK(measured->sideToMidDb > 100.0);
    CHECK(measured->channels[0].rms == doctest::Approx(measured->rms).epsilon(1e-8));
    CHECK(measured->channels[0].truePeakDbtp >= measured->channels[0].peakDbfs);
    CHECK(samples[321].l == original.l);
    CHECK(samples[321].r == original.r);
}

TEST_CASE("four-times reconstruction catches a measurable inter-sample true peak") {
    constexpr std::uint32_t rate = 48'000;
    auto highTone = make_tone(rate, rate, 19'000.0, 0.8, 0.0, 0.3);
    AnalysisOptions options;
    options.includeSpectrum = false;
    auto measured = analyze({highTone, rate}, options);
    REQUIRE(measured);
    CHECK(measured->truePeakDbtp > measured->peakDbfs + 0.3);
    // ffmpeg ebur128=peak=true reports -1.3 dBTP for this exact float PCM;
    // its displayed summary is rounded to one decimal.
    CHECK(std::abs(measured->truePeakDbtp + 1.3) < 0.25);
    CHECK(measured->channels[1].truePeakDbtp == doctest::Approx(-160.0));
}

TEST_CASE("BS.1770 LUFS is calibrated against a known stereo tone and A10 gain delta") {
    constexpr std::uint32_t rate = 48'000;
    constexpr std::size_t frames = rate * 5;
    auto reference = make_tone(rate, frames, 1'000.0, 0.1);
    auto quieter = make_tone(rate, frames, 1'000.0, 0.1 * std::pow(10.0, -6.0 / 20.0));
    AnalysisOptions options;
    options.includeSpectrum = false;
    auto a = analyze({reference, rate}, options);
    auto b = analyze({quieter, rate}, options);
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(a->integratedLufs);
    REQUIRE(b->integratedLufs);
    // ffmpeg ebur128 reference for 5 s, 48 kHz, stereo 1 kHz, 0.1 peak:
    // ffmpeg ebur128 summary reports -20.0 LUFS (0.1 LU display rounding).
    CHECK(std::abs(*a->integratedLufs + 20.0) < 0.15);
    CHECK(std::abs((*a->integratedLufs - *b->integratedLufs) - 6.0) < 0.2);
    CHECK(a->momentaryLoudness.size() <= options.maxLoudnessPoints);
    CHECK(a->shortTermLoudness.size() <= options.maxLoudnessPoints);
    REQUIRE_FALSE(a->levels.empty());
    REQUIRE_FALSE(a->momentaryLoudness.empty());
    REQUIRE_FALSE(a->shortTermLoudness.empty());

    AnalysisOptions summaryOptions = options;
    summaryOptions.maxLevelPoints = 0;
    summaryOptions.maxLoudnessPoints = 0;
    auto summary = analyze({reference, rate}, summaryOptions);
    REQUIRE(summary);
    CHECK(summary->integratedLufs == a->integratedLufs);
    CHECK(summary->levels.empty());
    CHECK(summary->momentaryLoudness.empty());
    CHECK(summary->shortTermLoudness.empty());

    const std::array<AudioView, 3> group{
        AudioView{reference, rate}, AudioView{quieter, rate}, AudioView{reference, rate}};
    MatchOptions matchOptions;
    matchOptions.analysisOptions.includeSpectrum = false;
    auto plan = common_monitor_match(group, matchOptions);
    REQUIRE(plan);
    REQUIRE(plan->enabled);
    REQUIRE(plan->inputs.size() == 3);
    CHECK(plan->inputs[0].gain == doctest::Approx(plan->inputs[2].gain).epsilon(1e-12));
    CHECK(std::abs(plan->targetLufs - *b->integratedLufs) < 0.2);
    CHECK(std::abs(plan->inputs[0].gainDb + 6.0) < 0.2);
    CHECK(std::abs(plan->inputs[1].gainDb) < 0.2);
}

TEST_CASE("A/B match disables short and gated-silent material with explicit reasons") {
    constexpr std::uint32_t rate = 48'000;
    auto shortTone = make_tone(rate, rate / 10, 1'000.0, 0.1);
    auto longSilence = std::vector<Stereo>(rate, Stereo{});
    auto quiet = make_tone(rate, rate, 1'000.0, 1e-5);
    MatchOptions options;
    options.analysisOptions.includeSpectrum = false;
    auto shortPlan = common_monitor_match({shortTone, rate}, {shortTone, rate}, options);
    REQUIRE(shortPlan);
    CHECK_FALSE(shortPlan->enabled);
    CHECK(shortPlan->disableReason == MatchDisableReason::too_short);
    CHECK_FALSE(shortPlan->reason.empty());
    auto silentPlan = common_monitor_match({longSilence, rate}, {quiet, rate}, options);
    REQUIRE(silentPlan);
    CHECK_FALSE(silentPlan->enabled);
    CHECK(silentPlan->disableReason == MatchDisableReason::silence_or_below_gate);
    CHECK_FALSE(silentPlan->reason.empty());
}

TEST_CASE("common A/B target respects all true-peak ceilings") {
    constexpr std::uint32_t rate = 48'000;
    auto lowPeak = make_tone(rate, rate * 2, 997.0, 0.05);
    auto highPeak = make_tone(rate, rate * 2, 997.0, 0.8);
    auto middle = make_tone(rate, rate * 2, 997.0, 0.2);
    const std::array<AudioView, 3> group{
        AudioView{lowPeak, rate}, AudioView{highPeak, rate}, AudioView{middle, rate}};
    MatchOptions options;
    options.truePeakCeilingDbtp = -6.0;
    options.analysisOptions.includeSpectrum = false;
    auto plan = common_monitor_match(group, options);
    REQUIRE(plan);
    REQUIRE(plan->enabled);
    for (const auto& item : plan->inputs) {
        CHECK(item.gainDb <= 0.0);
        CHECK(item.inputTruePeakDbtp + item.gainDb <= options.truePeakCeilingDbtp + 1e-9);
        CHECK(item.inputLufs + item.gainDb == doctest::Approx(plan->targetLufs).epsilon(1e-10));
    }
}

TEST_CASE("calibrated Hann STFT preserves sine power and band location") {
    constexpr std::uint32_t rate = 16'384;
    constexpr std::size_t fftSize = 1'024;
    auto samples = make_tone(rate, fftSize * 8, 512.0, 1.0);
    AnalysisOptions options;
    options.fftSize = fftSize;
    options.fftHopSize = fftSize / 2;
    options.maxSpectrumFrames = 8;
    auto measured = analyze({samples, rate}, options);
    REQUIRE(measured);
    REQUIRE(measured->spectrum.frames.size() == 8);
    const auto& frame = measured->spectrum.frames.front();
    REQUIRE(frame.leftPower.size() == fftSize / 2 + 1);
    double integratedPower = 0.0;
    for (const float power : frame.leftPower) integratedPower += power;
    CHECK(integratedPower == doctest::Approx(0.5).epsilon(0.01));
    REQUIRE(measured->bands.size() > 5);
    const auto band = std::find_if(measured->bands.begin(), measured->bands.end(),
        [](const FrequencyBand& value) { return value.lowHz <= 512.0 && value.highHz > 512.0; });
    REQUIRE(band != measured->bands.end());
    CHECK(band->leftPower > 0.45);
}

TEST_CASE("aligned difference records explicit offsets sign gain and transient frame") {
    constexpr std::uint32_t rate = 8'000;
    std::vector<Stereo> reference(2'000);
    std::vector<Stereo> candidate(2'004);
    reference[777] = {0.5F, -0.25F};
    candidate[781] = {1.0F, -0.5F};
    DifferenceOptions options;
    options.referenceStartFrame = 700;
    options.candidateStartFrame = 704;
    options.frameCount = 100;
    options.candidateGain = 0.5;
    auto zero = aligned_difference({reference, rate}, {candidate, rate}, options);
    REQUIRE(zero);
    CHECK(zero->referenceStartFrame == 700);
    CHECK(zero->candidateStartFrame == 704);
    CHECK(zero->frameCount == 100);
    CHECK(zero->candidateGain == doctest::Approx(0.5));
    CHECK(zero->peak == doctest::Approx(0.0));
    options.candidateGain = 1.0;
    auto difference = aligned_difference({reference, rate}, {candidate, rate}, options);
    REQUIRE(difference);
    CHECK(difference->peak == doctest::Approx(0.5));
    options.sign = DifferenceSign::candidateMinusReference;
    auto reversed = aligned_difference({reference, rate}, {candidate, rate}, options);
    REQUIRE(reversed);
    CHECK(reversed->peak == doctest::Approx(difference->peak));
    CHECK(reversed->rms == doctest::Approx(difference->rms));
    CHECK(reversed->sign == DifferenceSign::candidateMinusReference);
}

TEST_CASE("analysis rejects non-finite samples, honors frame bounds and cancellation") {
    constexpr std::uint32_t rate = 48'000;
    std::vector<Stereo> samples(2'000, Stereo{0.1F, 0.1F});
    AnalysisOptions options;
    options.includeSpectrum = false;
    options.maxInputFrames = 1'000;
    auto tooLong = analyze({samples, rate}, options);
    REQUIRE_FALSE(tooLong);
    CHECK(tooLong.error().code == Error::Code::resource_limit);
    options.maxInputFrames = samples.size();
    std::stop_source stop;
    stop.request_stop();
    options.stopToken = stop.get_token();
    auto cancelled = analyze({samples, rate}, options);
    REQUIRE_FALSE(cancelled);
    CHECK(cancelled.error().code == Error::Code::cancelled);
    options.stopToken = {};
    samples[11].l = std::numeric_limits<float>::quiet_NaN();
    auto nonFinite = analyze({samples, rate}, options);
    REQUIRE_FALSE(nonFinite);
    CHECK(nonFinite.error().code == Error::Code::invalid_argument);
}
