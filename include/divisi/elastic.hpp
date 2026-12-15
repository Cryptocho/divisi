#pragma once

#include <divisi/types.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace divisi::elastic {

/// A mapping knot in absolute source and target project/asset frame coordinates.
struct FrameKnot {
    std::uint64_t sourceFrame{};
    std::uint64_t targetFrame{};
    friend bool operator==(const FrameKnot&, const FrameKnot&) = default;
};

/// The source span is [sourceStartFrame, sourceEndFrame); knots are interior only.
/// Output is [targetStartFrame, targetEndFrame), with one output sample per target frame.
struct StretchRequest {
    std::uint64_t sourceStartFrame{};
    std::uint64_t sourceEndFrame{};
    std::uint64_t targetStartFrame{};
    std::uint64_t targetEndFrame{};
    std::span<const FrameKnot> knots{};
};

enum class ErrorCode {
    invalid_argument,
    unavailable,
    resource_limit,
    cancelled,
    deadline_exceeded,
    process_failed,
    invalid_output,
    io_error,
};

struct Error {
    ErrorCode code{ErrorCode::io_error};
    std::string message;
};

template <class T>
using Result = std::expected<T, Error>;

/// Offline resource limits. Zero contextFrames selects 500 ms, clipped to the
/// available source around each knot. Crossfades are centered on internal knots.
struct Options {
    std::uint64_t maxSourceFrames{10'000'000};
    std::uint64_t maxTargetFrames{10'000'000};
    std::uint64_t maxIntermediateFrames{20'000'000};
    std::uint32_t maxKnots{64};
    std::uint64_t contextFrames{0};
    std::uint32_t crossfadeMilliseconds{10};
    std::chrono::milliseconds timeout{120'000};
};

/// Durable provenance sufficient to describe how these samples were produced.
struct Recipe {
    std::uint32_t schemaVersion{1};
    std::string processor{"rubberband-cli"};
    std::string processorVersion;
    std::string algorithm{"R3-piecewise-constant"};
    std::uint32_t sampleRate{};
    std::uint64_t sourceStartFrame{};
    std::uint64_t sourceEndFrame{};
    std::uint64_t targetStartFrame{};
    std::uint64_t targetEndFrame{};
    std::uint64_t contextFrames{};
    std::uint32_t crossfadeFrames{}; // Actual centered half-width after support clipping.
    float headroomTargetPeak{0.8F};
    std::vector<std::string> processorOptions{"-3", "--no-threads", "--quiet"};
    bool identity{};
    std::vector<FrameKnot> knots;
};

struct StretchResult {
    /// Samples correspond exactly to [targetStartFrame, targetEndFrame).
    std::uint64_t targetStartFrame{};
    std::uint64_t targetEndFrame{};
    std::vector<Stereo> samples;
    Recipe recipe;
};

/// Pitch-preserving, offline stereo stretch. Requires the trusted system
/// /usr/bin/rubberband CLI and /usr/bin/prlimit launcher for non-identity
/// requests; it never loads the library.
/// R3 is run per piecewise-constant knot segment, with clipped source context and
/// centered overlap crossfades. Missing/failed processing is an error, never a
/// rate-conversion fallback. No realtime use is supported.
[[nodiscard]] Result<StretchResult> stretch_stereo(
    std::span<const Stereo> source, std::uint32_t sampleRate,
    const StretchRequest& request, const Options& options = {},
    std::stop_token stop = {});

} // namespace divisi::elastic
