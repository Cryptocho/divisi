#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace divisi {

/// Explicit offline-only Faust experiment result. This API is never invoked by project loading.
enum class FaustLabStatus : std::uint8_t {
    ok,
    notAuthorized,
    invalidSource,
    invalidAudio,
    invalidPreset,
    stateMismatch,
    missingDependency,
    isolationUnavailable,
    compileFailed,
    launchFailed,
    timedOut,
    cancelled,
    resourceLimit,
    nonFiniteOutput,
    cpuBudgetExceeded,
};

struct FaustLabLimits {
    std::size_t maxSourceBytes{4096};
    std::size_t maxFrames{4096};
    std::chrono::milliseconds wallTime{5000};
    std::chrono::microseconds cpuBudget{100000};
};

struct FaustStereoSample {
    float left{};
    float right{};
};

struct FaustParameterValue {
    std::string id;
    double value{};
};

/// Public, verified description returned only after Faust compilation and worker validation.
struct FaustParameterDescription {
    std::string id;
    double defaultValue{};
    double minimum{};
    double maximum{};
    double step{};
    double value{};
};

struct FaustLabPreset {
    std::uint32_t formatVersion{1};
    std::string sourceSha256;
    std::vector<FaustParameterValue> parameters;
};

struct FaustLabRequest {
    std::string_view source;
    std::span<const FaustStereoSample> input;
    std::uint32_t sampleRate{48000};
    /// This operation is denied unless the caller opts in for this request.
    bool explicitlyAuthorized{false};
    std::vector<FaustParameterValue> controls;
    std::optional<FaustLabPreset> preset;
    FaustLabLimits limits{};
};

struct FaustLabResult {
    FaustLabStatus status{FaustLabStatus::invalidSource};
    std::string message;
    std::string sourceSha256;
    std::string faustVersion;
    std::string cxxVersion;
    std::string bubblewrapVersion;
    std::chrono::microseconds cpuTime{};
    std::chrono::microseconds cpuBudget{};
    std::vector<FaustParameterDescription> parameters;
    std::vector<FaustStereoSample> output;
    std::optional<FaustLabPreset> preset;

    [[nodiscard]] bool ok() const noexcept { return status == FaustLabStatus::ok; }
    explicit operator bool() const noexcept { return ok(); }
};

struct FaustLabDependencyStatus {
    bool faustCompiler{false};
    bool cxxCompiler{false};
    bool bubblewrap{false};
    bool userNamespaces{false};
    [[nodiscard]] bool ready() const noexcept {
        return faustCompiler && cxxCompiler && bubblewrap && userNamespaces;
    }
};

/// Read-only diagnostic. The paths are inspected, never executed or used as runtime overrides.
[[nodiscard]] FaustLabDependencyStatus inspectFaustLabDependencies(
    std::string_view faustPath = "/usr/bin/faust",
    std::string_view cxxPath = "/usr/bin/c++",
    std::string_view bubblewrapPath = "/usr/bin/bwrap") noexcept;

/// Faust's -single UI zones are float32; returns the stable double representation used by presets.
/// Non-finite values and finite doubles outside float32 range return nullopt.
[[nodiscard]] std::optional<double> canonicalFaustLabValue(double value) noexcept;

/// Only one-four hslider declarations and `process = left, right;` are accepted. Each expression
/// is finite decimal constants, `_`, declared slider IDs, parentheses, unary +/- and +, -, *;
/// each output has one or two `_` inputs (same count on both sides), without signal×signal.
/// Imports, Faust composition/functions, state/delay, foreign code, and other widgets are denied.
/// Project loading never invokes this API; the caller must opt in on each request.
[[nodiscard]] FaustLabResult runFaustLab(
    const FaustLabRequest& request,
    std::stop_token stop = {});

/// Preset persistence is data-only. Deserialization is bounded and rejects malformed/nonfinite data.
[[nodiscard]] std::string serializeFaustLabPreset(const FaustLabPreset& preset);
[[nodiscard]] std::optional<FaustLabPreset> deserializeFaustLabPreset(std::string_view json);

} // namespace divisi
