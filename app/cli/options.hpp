#pragma once

#include <cstdint>
#include <expected>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace divisi::cli {

enum class Command { none, fixture, render, play, devices };
enum class DemoVariant { dry, volume, filter };

struct Options {
    Command command{Command::none};
    bool help{};
    std::optional<DemoVariant> variant;
    std::optional<std::string_view> project;
    std::optional<std::string_view> output;
    std::optional<std::string_view> device;
    std::optional<std::int64_t> startFrame;
    std::optional<std::int64_t> frameCount;
    std::optional<std::uint32_t> quantum;
    bool loop{};
};

// Views borrow the command-line strings for the duration of the command.
std::expected<Options, std::string> parse_options(std::span<const std::string_view> args);
void print_help(std::ostream& out, Command command = Command::none);

} // namespace divisi::cli
