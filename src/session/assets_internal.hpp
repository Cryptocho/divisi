#pragma once

#include <divisi/journal.hpp>
#include <divisi/commands.hpp>
#include <divisi/model.hpp>
#include <divisi/session.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <exception>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace divisi::session_detail {

struct AudioMetadata {
    std::uint32_t sampleRate{};
    std::uint16_t channels{};
    std::uint64_t frames{};
};

struct TempoSegment {
    long double beat{};
    long double seconds{};
    long double bpm{120.0L};
};

struct KitPadInfo {
    std::string name;
    std::string assetId;
    std::uint8_t key{};
    std::uint8_t rootKey{};
    std::uint8_t chokeGroup{};
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    double gain{1.0};
    std::string padId;
};

struct FrameInterval {
    std::uint64_t start{};
    std::uint64_t duration{};
};

[[nodiscard]] SessionResult failed(std::string code, std::string message);
[[nodiscard]] std::string managedAssetUri(std::string_view hash);
[[nodiscard]] std::string mediaTypeFor(const std::filesystem::path& path);
[[nodiscard]] AudioMetadata decodeMetadata(const std::filesystem::path& path);
[[nodiscard]] Asset makeAsset(std::string id, std::string hash,
                              std::string mediaType, const AudioMetadata& metadata);
[[nodiscard]] bool sameAssetData(const Asset& a, const Asset& b) noexcept;
void collectIds(const Project& project, std::set<std::string, std::less<>>& ids);
[[nodiscard]] std::string commandFailure(const OperationResult& operation);
[[nodiscard]] std::vector<TempoSegment> tempoSegments(const Project& project);
[[nodiscard]] long double beatValue(const MusicalTime& time);
[[nodiscard]] std::uint64_t frameAtBeat(const std::vector<TempoSegment>& segments,
                                        const MusicalTime& time, std::uint32_t sampleRate);
[[nodiscard]] MusicalTime musicalLengthForFrames(const std::vector<TempoSegment>& segments,
                                                 FrameInterval interval,
                                                 std::uint32_t sampleRate);
[[nodiscard]] std::uint64_t outputDurationFrames(std::uint64_t sourceFrames,
                                                std::uint32_t sourceRate,
                                                std::uint32_t outputRate);
[[nodiscard]] std::int32_t nextTrackOrder(const Project& project);
[[nodiscard]] std::string sourceTrackName(const std::filesystem::path& path,
                                         std::string_view fallback);
[[nodiscard]] std::filesystem::path checkedCacheDirectory(const std::filesystem::path& root);
[[nodiscard]] AssetStatus statusForAsset(const Repository& repository, const Asset& asset);
[[nodiscard]] std::string addOrReuseAsset(Project& project, const Asset& incoming,
                                           const std::function<std::string()>& makeId,
                                           std::string* error);
[[nodiscard]] std::string importFailureMessage(const std::exception& error);

} // namespace divisi::session_detail
