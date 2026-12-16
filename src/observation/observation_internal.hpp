#pragma once

#include <divisi/media.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

namespace divisi::observation::detail {

using Json = nlohmann::json;

inline constexpr std::uint64_t kMaximumStartSeconds = 600;

[[nodiscard]] inline std::optional<double> number(const Json& json, std::string_view key) {
    const auto found = json.find(std::string(key));
    if (found == json.end() || !found->is_number()) return std::nullopt;
    const double value = found->get<double>();
    if (!std::isfinite(value)) return std::nullopt;
    return value;
}

[[nodiscard]] inline std::optional<std::uint64_t> unsignedInteger(
    const Json& json, std::string_view key) {
    const auto found = json.find(std::string(key));
    if (found == json.end()) return std::nullopt;
    if (found->is_number_unsigned()) return found->get<std::uint64_t>();
    if (found->is_number_integer()) {
        const auto value = found->get<std::int64_t>();
        if (value >= 0) return static_cast<std::uint64_t>(value);
    }
    return std::nullopt;
}

[[nodiscard]] inline bool boolean(const Json& json, std::string_view key, bool fallback) {
    const auto found = json.find(std::string(key));
    return found != json.end() && found->is_boolean() ? found->get<bool>() : fallback;
}

[[nodiscard]] inline std::string stringValue(
    const Json& json, std::string_view key, std::string fallback = {}) {
    const auto found = json.find(std::string(key));
    return found != json.end() && found->is_string()
        ? found->get<std::string>() : std::move(fallback);
}

[[nodiscard]] inline WavEncoding parseEncoding(std::string_view format) {
    if (format == "pcm16") return WavEncoding::pcm16;
    if (format == "pcm24") return WavEncoding::pcm24;
    if (format == "pcm32") return WavEncoding::pcm32;
    if (format == "float32") return WavEncoding::float32;
    throw std::invalid_argument("format must be float32, pcm16, pcm24, or pcm32");
}

[[nodiscard]] inline bool isWithin(const std::filesystem::path& parent,
                                   const std::filesystem::path& child) {
    auto p = parent.begin();
    auto c = child.begin();
    for (; p != parent.end(); ++p, ++c) {
        if (c == child.end() || *p != *c) return false;
    }
    return true;
}

[[nodiscard]] inline bool arrayContains(const Json& object, std::string_view key,
                                        std::string_view value,
                                        std::string_view defaultValue = {}) {
    if (!object.contains(std::string(key))) return defaultValue == value;
    if (!object.at(std::string(key)).is_array()) return false;
    return std::any_of(object.at(std::string(key)).begin(), object.at(std::string(key)).end(),
        [value](const Json& item) {
            return item.is_string() && item.get<std::string>() == value;
        });
}

[[nodiscard]] inline bool isReferenceSourceId(const Project& project, std::string_view id) {
    const std::size_t slash = id.find('/');
    const std::string_view base = id.substr(0, slash);
    const Track* track = findTrack(project, base);
    if (track != nullptr && track->kind == TrackKind::reference) return true;
    for (const Track& candidate : project.tracks) {
        if (candidate.kind == TrackKind::reference &&
            std::find(candidate.deviceIds.begin(), candidate.deviceIds.end(), base) !=
                candidate.deviceIds.end()) {
            return true;
        }
    }
    return false;
}

} // namespace divisi::observation::detail
