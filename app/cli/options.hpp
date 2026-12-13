#pragma once

#include <cstdint>
#include <expected>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace divisi::cli {

enum class Command { none, fixture, snapshot, render, play, devices, pack, unpack, exportGroup, agent, mcp };
enum class DemoVariant { dry, volume, filter };
enum class StemSelection { dry, wet, both };

struct ExportOptions {
    std::optional<StemSelection> stems;
    std::vector<std::string_view> tracks;
    bool buses{};
    bool returns{};
    bool midi{};
    bool noMix{};
    std::optional<std::uint64_t> tailFrames;
    std::optional<double> tailThresholdDb;
    std::optional<std::uint64_t> tailMaxFrames;
    std::optional<std::uint64_t> tailQuietFrames;
};

struct Options {
    Command command{Command::none};
    bool help{};
    std::optional<DemoVariant> variant;
    std::optional<std::string_view> project;
    // The first selected pack branch is also exposed through branch for source compatibility.
    std::optional<std::string_view> branch;
    std::vector<std::string_view> packBranches;
    std::optional<std::string_view> revision;
    std::optional<std::string_view> output;
    std::optional<std::string_view> device;
    std::optional<std::int64_t> startFrame;
    std::optional<std::int64_t> frameCount;
    std::optional<std::uint32_t> quantum;
    bool loop{};
    std::optional<std::string_view> packFile;
    bool withHistory{};
    bool allowNonportable{};
    std::vector<std::string_view> excludedAssetHashes;
    ExportOptions delivery;
};

// Views borrow the command-line strings for the duration of the command.
std::expected<Options, std::string> parse_options(std::span<const std::string_view> args);
void print_help(std::ostream& out, Command command = Command::none);
[[nodiscard]] bool is_repository_path(std::string_view path) noexcept;

} // namespace divisi::cli
