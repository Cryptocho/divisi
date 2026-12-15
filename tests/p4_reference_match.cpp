#include <divisi/reference_match.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <stop_token>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace divisi;
using namespace divisi::analysis;

namespace {

constexpr std::uint32_t kRate = 48'000;

std::vector<Stereo> make_program(std::uint32_t sampleRate, double seconds,
                                 double highWeight = 0.12) {
    const auto frames = static_cast<std::size_t>(std::llround(seconds * sampleRate));
    std::vector<Stereo> samples(frames);
    constexpr std::array<double, 16> pulse{
        0.18, 0.85, 0.36, 0.72, 0.24, 1.0, 0.42, 0.66,
        0.30, 0.90, 0.20, 0.58, 0.40, 0.78, 0.26, 0.95};
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const double time = static_cast<double>(frame) / sampleRate;
        const std::size_t beat = static_cast<std::size_t>(time / 0.15) % pulse.size();
        const double envelope = 0.08 + pulse[beat] * 0.72;
        const double low = std::sin(2.0 * std::numbers::pi * 110.0 * time);
        const double mid = std::sin(2.0 * std::numbers::pi * 660.0 * time + 0.27);
        const double high = std::sin(2.0 * std::numbers::pi * 5'200.0 * time + 0.91);
        const double left = envelope * (0.56 * low + 0.24 * mid + highWeight * high);
        const double right = envelope * (0.43 * low - 0.18 * mid + 0.72 * highWeight * high);
        samples[frame] = {static_cast<float>(left), static_cast<float>(right)};
    }
    return samples;
}

ReferenceSegment selected(std::string id, std::span<const Stereo> samples,
                          std::uint32_t sampleRate,
                          std::optional<std::uint64_t> firstDownbeat = std::nullopt,
                          std::optional<BeatRange> beatRange = std::nullopt,
                          std::optional<std::int64_t> alignmentAdjustment = std::nullopt,
                          double gain = 1.0) {
    return ReferenceSegment{std::move(id), AudioView{samples, sampleRate},
                            firstDownbeat, beatRange, alignmentAdjustment, gain};
}

std::vector<Stereo> scaled(std::span<const Stereo> input, double gain) {
    std::vector<Stereo> output(input.size());
    for (std::size_t index = 0; index < input.size(); ++index) {
        output[index] = {static_cast<float>(input[index].l * gain),
                         static_cast<float>(input[index].r * gain)};
    }
    return output;
}

bool has_uncertainty(const ReferenceCandidateMatch& match, ReferenceUncertainty value) {
    return std::find(match.uncertainty.begin(), match.uncertainty.end(), value) !=
           match.uncertainty.end();
}

} // namespace

TEST_CASE("Reference search normalizes gain and ranks equal timbre first") {
    const auto referenceSamples = make_program(kRate, 2.4);
    const auto gainShifted = scaled(referenceSamples, 0.27);
    auto different = make_program(kRate, 2.4, 1.2);
    const ReferenceSegment reference = selected("ref", referenceSamples, kRate);
    const std::array candidates{
        selected("different-spectrum", different, kRate),
        selected("equal-quiet", gainShifted, kRate)};

    const auto result = match_reference(reference, candidates);
    REQUIRE(result);
    CHECK(result->algorithmVersion == 2);
    REQUIRE(result->rankedCandidates.size() == 2);
    CHECK(result->rankedCandidates.front().candidateId == "equal-quiet");
    CHECK(result->rankedCandidates.front().score > 0.95);
    CHECK(result->rankedCandidates.front().confidence > 0.0);
    CHECK(result->rankedCandidates.front().confidence <= 1.0);
    CHECK(result->rankedCandidates.front().components.frequencyEnvelope > 0.98);
    CHECK(result->rankedCandidates.front().usableForTimbreProposal);
    CHECK_FALSE(has_uncertainty(result->rankedCandidates.front(),
                                ReferenceUncertainty::ambiguousAlignment));
    CHECK(result->rankedCandidates.front().timbreProposal.proposalOnly);
    CHECK_FALSE(result->rankedCandidates.front().timbreProposal.automaticallyApplied);
    CHECK(result->rankedCandidates.front().timbreProposal.bands.size() <= 3);
    CHECK(result->rankedCandidates.back().components.frequencyEnvelope < 0.8);
}

TEST_CASE("Reference search aligns explicit first-downbeat anchors") {
    constexpr std::size_t offsetFrames = kRate * 48 / 100;
    const auto referenceSamples = make_program(kRate, 2.4);
    std::vector<Stereo> shifted(offsetFrames, Stereo{});
    shifted.insert(shifted.end(), referenceSamples.begin(), referenceSamples.end());
    const ReferenceSegment reference = selected("ref", referenceSamples, kRate, 0);
    const auto candidate = selected("shifted", shifted, kRate, offsetFrames);
    const std::array candidates{candidate};

    const auto result = match_reference(reference, candidates);
    REQUIRE(result);
    REQUIRE(result->rankedCandidates.size() == 1);
    const auto& match = result->rankedCandidates.front();
    REQUIRE(match.alignment);
    CHECK(match.alignment->downbeatAnchored);
    CHECK(match.alignment->referenceStartFrame == 0);
    CHECK(std::abs(static_cast<std::int64_t>(match.alignment->candidateStartFrame) -
                   static_cast<std::int64_t>(offsetFrames)) <=
          static_cast<std::int64_t>(result->featureHopFrames));
    CHECK(match.score > 0.95);
}

TEST_CASE("Reference beat ranges confine analysis to explicit downbeat selections") {
    const auto referencePcm = make_program(kRate, 2.0);
    auto candidatePcm = referencePcm;
    for (std::size_t frame = kRate; frame < candidatePcm.size(); ++frame) {
        const double time = static_cast<double>(frame) / kRate;
        const float replacement = static_cast<float>(0.5 * std::sin(
            2.0 * std::numbers::pi * 7'000.0 * time));
        candidatePcm[frame] = {replacement, -replacement};
    }
    const BeatRange selectedBeats{0.0, 2.0, static_cast<double>(kRate) / 2.0};
    const ReferenceSegment reference = selected("ref", referencePcm, kRate, 0, selectedBeats);
    const std::array candidates{
        selected("selected-match", candidatePcm, kRate, 0, selectedBeats)};

    const auto result = match_reference(reference, candidates);
    REQUIRE(result);
    REQUIRE(result->rankedCandidates.size() == 1);
    const auto& match = result->rankedCandidates.front();
    REQUIRE(match.alignment);
    CHECK(match.alignment->overlapFrames == kRate);
    CHECK(match.score > 0.99);
}

TEST_CASE("Reference search returns bounded, interpretable EQ proposals for spectral mismatch") {
    const auto referenceSamples = make_program(kRate, 2.4, 0.0);
    std::vector<Stereo> bassHeavy(referenceSamples.size());
    for (std::size_t index = 0; index < bassHeavy.size(); ++index) {
        const double time = static_cast<double>(index) / kRate;
        const float tone = static_cast<float>(0.5 * std::sin(
            2.0 * std::numbers::pi * 180.0 * time));
        bassHeavy[index] = {tone, tone};
    }
    const ReferenceSegment reference = selected("ref", referenceSamples, kRate, 0);
    const std::array candidates{
        selected("bass-heavy", bassHeavy, kRate, 0)};
    const auto result = match_reference(reference, candidates);
    REQUIRE(result);
    REQUIRE(result->rankedCandidates.size() == 1);
    const auto& match = result->rankedCandidates.front();
    CHECK(match.components.frequencyEnvelope < 0.7);
    REQUIRE(match.usableForTimbreProposal);
    REQUIRE(match.timbreProposal.bands.size() <= 3);
    for (const TimbreBandSuggestion& band : match.timbreProposal.bands) {
        CHECK(band.centerHz >= 20.0);
        CHECK(band.centerHz <= 20'000.0);
        CHECK(band.gainDb >= -6.0);
        CHECK(band.gainDb <= 6.0);
        CHECK(band.q >= 0.25);
        CHECK(band.q <= 4.0);
        CHECK(std::isfinite(band.referenceRelativePower));
        CHECK(std::isfinite(band.candidateRelativePower));
    }
}

TEST_CASE("Reference ties are deterministically ranked by candidate ID") {
    const auto pcm = make_program(kRate, 2.4);
    const ReferenceSegment reference = selected("ref", pcm, kRate, 0);
    const std::array candidates{
        selected("zeta", pcm, kRate, 0),
        selected("alpha", pcm, kRate, 0)};
    const auto result = match_reference(reference, candidates);
    REQUIRE(result);
    REQUIRE(result->rankedCandidates.size() == 2);
    CHECK(result->rankedCandidates[0].candidateId == "alpha");
    CHECK(result->rankedCandidates[1].candidateId == "zeta");
    CHECK(result->rankedCandidates[0].score == result->rankedCandidates[1].score);
}

TEST_CASE("Reference loop-period aliases are flagged despite small floating-point score drift") {
    const auto repeated = make_program(kRate, 14.4);
    const ReferenceSegment reference = selected("ref", repeated, kRate);
    const std::array candidates{selected("looping", repeated, kRate)};
    ReferenceMatchOptions options;
    options.maximumAlignmentOffsetMs = 3'000;

    const auto result = match_reference(reference, candidates, options);
    REQUIRE(result);
    REQUIRE(result->rankedCandidates.size() == 1);
    const auto& match = result->rankedCandidates.front();
    CHECK(has_uncertainty(match, ReferenceUncertainty::ambiguousAlignment));
    CHECK_FALSE(match.usableForTimbreProposal);
    CHECK(match.confidence <= 0.1);
}

TEST_CASE("Manual reference alignment shifts the final reported candidate offset") {
    const auto pcm = make_program(kRate, 2.4);
    const ReferenceSegment reference = selected("ref", pcm, kRate);
    const std::array candidates{
        selected("adjusted", pcm, kRate, std::nullopt, std::nullopt,
                 static_cast<std::int64_t>(kRate / 10))};

    const auto result = match_reference(reference, candidates);
    REQUIRE(result);
    REQUIRE(result->rankedCandidates.size() == 1);
    const auto& match = result->rankedCandidates.front();
    REQUIRE(match.alignment);
    CHECK(match.alignment->candidateMinusReferenceFrames ==
          static_cast<std::int64_t>(kRate / 10));
}

TEST_CASE("Explicit and sub-hop zero adjustments reuse the best alignment") {
    const auto pcm = make_program(kRate, 1.2);
    ReferenceMatchOptions options;
    options.maximumAlignmentOffsetMs = 0;
    options.maxPairEvaluations = 60;

    for (const std::int64_t adjustment : {0, 100}) {
        const std::array candidates{
            selected(adjustment == 0 ? "zero" : "sub-hop", pcm, kRate,
                     std::nullopt, std::nullopt, adjustment)};
        const auto result = match_reference(selected("ref", pcm, kRate),
                                            candidates, options);
        REQUIRE(result);
        REQUIRE(result->rankedCandidates.size() == 1);
        REQUIRE(result->rankedCandidates.front().alignment);
        CHECK(result->rankedCandidates.front().alignment->candidateMinusReferenceFrames == 0);
    }
}

TEST_CASE("Silence and short selections are retained with explicit uncertainty") {
    const std::vector<Stereo> silence(kRate, Stereo{});
    const auto full = make_program(kRate, 1.2);
    const auto shortPcm = make_program(kRate, 0.20);
    const ReferenceSegment silentReference = selected("silent-ref", silence, kRate);
    const std::array silentCandidates{
        selected("silent-b", silence, kRate)};
    ReferenceMatchOptions silentOptions;
    silentOptions.maxPairEvaluations = 1;
    const auto silentResult = match_reference(silentReference, silentCandidates, silentOptions);
    REQUIRE(silentResult);
    REQUIRE(silentResult->rankedCandidates.size() == 1);
    CHECK(silentResult->rankedCandidates[0].score == 0.0);
    CHECK_FALSE(silentResult->rankedCandidates[0].usableForTimbreProposal);
    CHECK(has_uncertainty(silentResult->rankedCandidates[0], ReferenceUncertainty::lowSignal));
    CHECK(silentResult->rankedCandidates[0].timbreProposal.bands.empty());

    const ReferenceSegment mutedCandidate = selected("muted", full, kRate,
        std::nullopt, std::nullopt, std::nullopt, 0.0);
    const ReferenceSegment audibleReference = selected("audible-ref", full, kRate);
    const std::array mutedCandidates{mutedCandidate};
    const auto mutedResult = match_reference(audibleReference, mutedCandidates, silentOptions);
    REQUIRE(mutedResult);
    CHECK(has_uncertainty(mutedResult->rankedCandidates.front(), ReferenceUncertainty::lowSignal));
    CHECK(mutedResult->rankedCandidates.front().confidence == 0.0);

    const ReferenceSegment fullReference = selected("full-ref", full, kRate);
    const std::array shortCandidates{
        selected("short", shortPcm, kRate)};
    const auto shortResult = match_reference(fullReference, shortCandidates);
    REQUIRE(shortResult);
    const auto& shortMatch = shortResult->rankedCandidates[0];
    CHECK_FALSE(shortMatch.alignment.has_value());
    CHECK_FALSE(shortMatch.usableForTimbreProposal);
    CHECK(has_uncertainty(shortMatch, ReferenceUncertainty::shortOverlap));
    CHECK_FALSE(has_uncertainty(shortMatch, ReferenceUncertainty::lowSignal));
}

TEST_CASE("Nonzero PCM outside every FFT window is marked low signal") {
    std::vector<Stereo> windowGaps(static_cast<std::size_t>(kRate) * 6U / 5U);
    for (std::size_t frame = 3'000; frame < windowGaps.size(); frame += kRate / 10U) {
        windowGaps[frame] = {0.5F, -0.25F};
    }
    const auto active = make_program(kRate, 1.2);
    ReferenceMatchOptions options;
    options.fftSize = 2048;
    options.featureHopMs = 100;
    options.maximumAlignmentOffsetMs = 0;

    const ReferenceSegment sparseReference = selected("sparse-ref", windowGaps, kRate);
    const std::array activeCandidates{selected("active", active, kRate)};
    const auto silentReferenceResult = match_reference(
        sparseReference, activeCandidates, options);
    REQUIRE(silentReferenceResult);
    const auto& silentReferenceMatch = silentReferenceResult->rankedCandidates.front();
    CHECK(has_uncertainty(silentReferenceMatch, ReferenceUncertainty::lowSignal));
    CHECK(silentReferenceMatch.score == 0.0);
    CHECK(silentReferenceMatch.confidence == 0.0);
    CHECK_FALSE(silentReferenceMatch.alignment);

    const ReferenceSegment activeReference = selected("active-ref", active, kRate);
    const std::array sparseCandidates{selected("sparse", windowGaps, kRate)};
    const auto silentCandidateResult = match_reference(
        activeReference, sparseCandidates, options);
    REQUIRE(silentCandidateResult);
    const auto& silentCandidateMatch = silentCandidateResult->rankedCandidates.front();
    CHECK(has_uncertainty(silentCandidateMatch, ReferenceUncertainty::lowSignal));
    CHECK(silentCandidateMatch.score == 0.0);
    CHECK(silentCandidateMatch.confidence == 0.0);
    CHECK_FALSE(silentCandidateMatch.alignment);
}

TEST_CASE("Reference search rejects unsupported rate conversion and bounds requests") {
    const auto referenceSamples = make_program(kRate, 1.2);
    const auto otherRateSamples = make_program(44'100, 1.2);
    const ReferenceSegment reference = selected("ref", referenceSamples, kRate);
    const std::array mismatched{
        selected("other-rate", otherRateSamples, 44'100)};
    auto result = match_reference(reference, mismatched);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == Error::Code::invalid_argument);

    const std::array sameRate{
        selected("candidate", referenceSamples, kRate)};
    ReferenceMatchOptions capped;
    capped.maxFramesPerSegment = 100;
    result = match_reference(reference, sameRate, capped);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == Error::Code::resource_limit);

    std::stop_source stop;
    stop.request_stop();
    ReferenceMatchOptions cancelled;
    cancelled.stopToken = stop.get_token();
    result = match_reference(reference, sameRate, cancelled);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == Error::Code::cancelled);
}
