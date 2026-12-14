#pragma once

#include <divisi/analysis.hpp>
#include <divisi/engine.hpp>

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

namespace divisi::views {
inline constexpr std::size_t maximumSpectrumFrames = 8192;
inline constexpr std::uint64_t maximumSpectrumValues = 8'388'608;

/// Borrowed, worker-thread inputs. The caller selects the tap and channel(s)
/// before analysis. All frame numbers except Analysis offsets are absolute.
struct Request {
    std::string_view view;
    std::uint32_t width{1280};
    std::uint32_t height{720};
    std::uint32_t sampleRate{48000};
    std::uint64_t startFrame{};
    std::uint64_t endFrame{}; // exclusive
    std::string_view signal{"master"};
    std::string_view channel{"stereo"};
    std::span<const Stereo> pcm{};
    const analysis::Analysis* analysis{};
    const Engine* engine{}; // piano_roll and automation: schedule and frame_at only
    std::stop_token stopToken{};
};

struct Image {
    std::vector<std::uint8_t> png;
    nlohmann::json coordinateTransform;
    nlohmann::json hotspots = nlohmann::json::array();
};

/// Synchronous, offscreen and filesystem independent. Never renders audio,
/// advances transport, retains inputs, or falls back to a different view.
[[nodiscard]] analysis::Result<Image> render(const Project& project, const Request& request);

} // namespace divisi::views
