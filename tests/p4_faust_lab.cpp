#include <divisi/faust_lab.hpp>

#include "../src/faust_lab/internal.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace divisi;

constexpr std::string_view kGainSource =
    "gain = hslider(\"gain\", 1, 0, 2, 0.01);\n"
    "process = _ * gain, _ * gain;\n";
constexpr std::string_view kCrossfeedSource =
    "gain = hslider(\"gain\", 0.75, 0, 2, 0.01);\n"
    "crossfeed = hslider(\"crossfeed\", 0.2, 0, 0.5, 0.01);\n"
    "process = _ * gain + _ * crossfeed, _ * crossfeed + _ * gain;\n";

[[nodiscard]] bool sandboxReady() {
    const auto dependencies = inspectFaustLabDependencies();
    if (dependencies.ready()) return true;
    MESSAGE("Faust lab runtime unavailable; scoped sandbox assertions skipped fail-closed.");
    return false;
}

[[nodiscard]] FaustLabRequest requestFor(std::string_view source,
                                         const std::vector<FaustStereoSample>& audio) {
    FaustLabRequest request;
    request.source = source;
    request.input = std::span<const FaustStereoSample>(audio);
    request.sampleRate = 48000;
    request.explicitlyAuthorized = true;
    return request;
}

} // namespace

TEST_CASE("P4 Faust lab: per-UID process budget includes existing threads without raising limits") {
    const auto highTaskBudget = faust_lab_detail::nprocLimitForTaskCount(
        1'151U, 63'316U, 63'316U);
    REQUIRE(highTaskBudget.has_value());
    CHECK(*highTaskBudget == 1'167U);
    CHECK(*highTaskBudget < 63'316U);

    CHECK_FALSE(faust_lab_detail::nprocLimitForTaskCount(1'151U, 1'024U, 1'024U).has_value());
    CHECK_FALSE(faust_lab_detail::nprocLimitForTaskCount(4'081U, 63'316U, 63'316U).has_value());
    CHECK_FALSE(faust_lab_detail::nprocLimitForTaskCount(
        UINT64_MAX - 4U, 63'316U, 63'316U).has_value());
}

TEST_CASE("P4 Faust lab: explicit authorization and missing dependencies fail closed") {
    const std::vector<FaustStereoSample> audio{{0.25F, -0.25F}};
    auto request = requestFor(kGainSource, audio);
    request.explicitlyAuthorized = false;
    const auto denied = runFaustLab(request);
    CHECK(denied.status == FaustLabStatus::notAuthorized);
    CHECK(denied.output.empty());
    CHECK(denied.sourceSha256.empty());
    CHECK_FALSE(denied.preset.has_value());

    const auto missing = inspectFaustLabDependencies(
        "/definitely/missing/faust", "/usr/bin/c++", "/usr/bin/bwrap");
    CHECK_FALSE(missing.faustCompiler);
    CHECK_FALSE(missing.ready());
}

TEST_CASE("P4 Faust lab: safe source compiles and processes two seconds of synthetic stereo") {
    if (!sandboxReady()) return;
    std::vector<FaustStereoSample> audio(96'000U);
    for (std::size_t i = 0; i < audio.size(); ++i) {
        const float phase = static_cast<float>(i % 96U) / 96.0F;
        audio[i] = {0.25F * std::sin(phase * 6.2831853F),
                    0.2F * std::cos(phase * 6.2831853F)};
    }
    auto request = requestFor(kGainSource, audio);
    constexpr double requestedGain = 1.2;
    const auto canonicalGain = canonicalFaustLabValue(requestedGain);
    REQUIRE(canonicalGain.has_value());
    CHECK(*canonicalGain == static_cast<double>(static_cast<float>(requestedGain)));
    CHECK_FALSE(canonicalFaustLabValue(std::numeric_limits<double>::infinity()).has_value());
    request.controls = {{"gain", requestedGain}};
    request.limits.maxFrames = audio.size();
    const auto result = runFaustLab(request);
    REQUIRE(result.status == FaustLabStatus::ok);
    REQUIRE(result.output.size() == audio.size());
    REQUIRE(result.parameters.size() == 1U);
    CHECK(result.parameters[0].id == "gain");
    CHECK(result.parameters[0].defaultValue == doctest::Approx(1.0));
    CHECK(result.parameters[0].minimum == doctest::Approx(0.0));
    CHECK(result.parameters[0].maximum == doctest::Approx(2.0));
    CHECK(result.parameters[0].step == doctest::Approx(0.01));
    CHECK(result.parameters[0].value == *canonicalGain);
    CHECK(result.faustVersion == "2.95.5");
    CHECK_FALSE(result.cxxVersion.empty());
    CHECK(result.cpuTime.count() <= result.cpuBudget.count());
    CHECK(result.sourceSha256.size() == 64U);
    for (std::size_t i = 0; i < audio.size(); ++i) {
        CHECK(result.output[i].left == doctest::Approx(audio[i].left * static_cast<float>(requestedGain)).epsilon(1e-6));
        CHECK(result.output[i].right == doctest::Approx(audio[i].right * static_cast<float>(requestedGain)).epsilon(1e-6));
    }

    REQUIRE(result.preset.has_value());
    const std::string encoded = serializeFaustLabPreset(*result.preset);
    const auto decoded = deserializeFaustLabPreset(encoded);
    REQUIRE(decoded.has_value());
    CHECK(decoded->formatVersion == result.preset->formatVersion);
    CHECK(decoded->sourceSha256 == result.sourceSha256);
    REQUIRE(decoded->parameters.size() == 1U);
    CHECK(decoded->parameters[0].id == "gain");
    CHECK(decoded->parameters[0].value == *canonicalGain);

    auto roundTripRequest = requestFor(kGainSource, audio);
    roundTripRequest.limits.maxFrames = audio.size();
    roundTripRequest.preset = *decoded;
    const auto restored = runFaustLab(roundTripRequest);
    REQUIRE(restored.status == FaustLabStatus::ok);
    CHECK(restored.parameters[0].value == *canonicalGain);
    CHECK(restored.output.front().left == doctest::Approx(result.output.front().left));
}

TEST_CASE("P4 Faust lab: two-control crossfeed matrix is sample-dependent and finite") {
    if (!sandboxReady()) return;
    const std::vector<FaustStereoSample> impulse{{1.0F, 0.0F}, {0.0F, 1.0F}, {-0.5F, 0.25F}};
    auto request = requestFor(kCrossfeedSource, impulse);
    request.controls = {{"gain", 1.0}, {"crossfeed", 0.25}};
    const auto result = runFaustLab(request);
    REQUIRE(result.status == FaustLabStatus::ok);
    REQUIRE(result.parameters.size() == 2U);
    REQUIRE(result.output.size() == impulse.size());
    CHECK(result.output[0].left == doctest::Approx(1.0F));
    CHECK(result.output[0].right == doctest::Approx(0.25F));
    CHECK(result.output[1].left == doctest::Approx(0.25F));
    CHECK(result.output[1].right == doctest::Approx(1.0F));
    CHECK(std::all_of(result.output.begin(), result.output.end(), [](const auto& sample) {
        return std::isfinite(sample.left) && std::isfinite(sample.right);
    }));
}

TEST_CASE("P4 Faust lab: imports, invalid controls, and Faust compile failures publish no audio") {
    if (!sandboxReady()) return;
    const std::vector<FaustStereoSample> audio{{0.5F, -0.5F}};
    auto rejected = requestFor("import(\"stdfaust.lib\");\nprocess = _,_;", audio);
    CHECK(runFaustLab(rejected).status == FaustLabStatus::invalidSource);

    auto invalidControl = requestFor(kGainSource, audio);
    invalidControl.controls = {{"gain", 9.0}};
    CHECK(runFaustLab(invalidControl).status == FaustLabStatus::invalidPreset);

    constexpr std::string_view unresolved =
        "gain = hslider(\"gain\", 1, 0, 2, 0.01);\n"
        "process = _ * missing_gain, _ * gain;\n";
    auto compileFailure = requestFor(unresolved, audio);
    const auto failed = runFaustLab(compileFailure);
    CHECK(failed.status == FaustLabStatus::compileFailed);
    CHECK(failed.output.empty());
    CHECK_FALSE(failed.preset.has_value());
}

TEST_CASE("P4 Faust lab: non-finite DSP output is rejected and preset source mismatch is explicit") {
    if (!sandboxReady()) return;
    std::string overflow = "gain = hslider(\"gain\", 1, 0, 16, 0.01); process = _ * gain";
    for (int i = 0; i < 30; ++i) overflow += " * 16";
    overflow += ", _;\n";
    const std::vector<FaustStereoSample> hot{{16.0F, 0.0F}};
    auto overflowRequest = requestFor(overflow, hot);
    overflowRequest.controls = {{"gain", 16.0}};
    const auto nonFinite = runFaustLab(overflowRequest);
    CHECK(nonFinite.status == FaustLabStatus::nonFiniteOutput);
    CHECK(nonFinite.output.empty());

    FaustLabPreset preset;
    preset.sourceSha256 = std::string(64U, '0');
    preset.parameters = {{"gain", 1.0}};
    auto mismatchRequest = requestFor(kGainSource, hot);
    mismatchRequest.preset = preset;
    const auto mismatch = runFaustLab(mismatchRequest);
    CHECK(mismatch.status == FaustLabStatus::stateMismatch);
    CHECK(mismatch.output.empty());
}

TEST_CASE("P4 Faust lab: timeout and cancellation terminate isolated work") {
    if (!sandboxReady()) return;
    const std::vector<FaustStereoSample> audio(8U, FaustStereoSample{0.25F, -0.25F});
    auto timeoutRequest = requestFor(kGainSource, audio);
    timeoutRequest.limits.wallTime = std::chrono::milliseconds(1);
    const auto timedOut = runFaustLab(timeoutRequest);
    CHECK(timedOut.status == FaustLabStatus::timedOut);
    CHECK(timedOut.output.empty());

    std::stop_source cancellation;
    std::jthread cancelSoon([&cancellation] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        cancellation.request_stop();
    });
    auto cancelRequest = requestFor(kGainSource, audio);
    const auto cancelled = runFaustLab(cancelRequest, cancellation.get_token());
    CHECK(cancelled.status == FaustLabStatus::cancelled);
    CHECK(cancelled.output.empty());
}
