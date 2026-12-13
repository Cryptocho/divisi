#include "options.hpp"

#include <charconv>
#include <limits>
#include <ostream>
#include <system_error>

namespace divisi::cli {
namespace {

using namespace std::literals;

Command parse_command(std::string_view name) {
    if (name == "fixture") return Command::fixture;
    if (name == "render") return Command::render;
    if (name == "play") return Command::play;
    if (name == "devices") return Command::devices;
    return Command::none;
}

bool is_help(std::string_view arg) {
    return arg == "--help" || arg == "-h";
}

template<class Int>
std::optional<Int> number(std::string_view value, Int minimum, Int maximum) {
    Int parsed{};
    const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (ec != std::errc{} || end != value.data() + value.size() || parsed < minimum || parsed > maximum) {
        return std::nullopt;
    }
    return parsed;
}

std::unexpected<std::string> error_at(std::string_view flag, std::string_view message) {
    return std::unexpected(std::string(flag) + ": " + std::string(message));
}

} // namespace

std::expected<Options, std::string> parse_options(std::span<const std::string_view> args) {
    Options options;
    if (args.empty() || (args.size() == 1 && is_help(args.front()))) {
        options.help = true;
        return options;
    }
    options.command = parse_command(args.front());
    if (options.command == Command::none) return error_at(args.front(), "unknown command");
    args = args.subspan(1);
    if (args.size() == 1 && is_help(args.front())) {
        options.help = true;
        return options;
    }

    const bool selectingAudio = options.command == Command::render || options.command == Command::play;
    const bool writingFile = options.command == Command::render || options.command == Command::fixture;
    while (!args.empty()) {
        const auto flag = args.front() == "-o" ? "--out"sv : args.front();
        args = args.subspan(1);
        if (options.command == Command::play && flag == "--loop") {
            if (options.loop) return error_at(flag, "specified more than once");
            options.loop = true;
            continue;
        }
        const bool valid =
            (flag == "--variant" && (selectingAudio || options.command == Command::fixture)) ||
            (flag == "--out" && writingFile) ||
            ((flag == "--project" || flag == "--start-frame" || flag == "--frames") && selectingAudio) ||
            ((flag == "--device" || flag == "--quantum") && options.command == Command::play);
        if (!valid) return error_at(flag, "unknown option for this command");
        if (args.empty() || args.front().empty() || args.front().starts_with("--") ||
            args.front() == "-o" || args.front() == "-h") {
            return error_at(flag, "expected a value");
        }
        const auto value = args.front();
        args = args.subspan(1);

        if (flag == "--variant") {
            if (options.variant) return error_at(flag, "specified more than once");
            if (value == "dry") options.variant = DemoVariant::dry;
            else if (value == "volume") options.variant = DemoVariant::volume;
            else if (value == "filter") options.variant = DemoVariant::filter;
            else return error_at(flag, "expected dry, volume or filter");
        } else if (flag == "--out") {
            if (options.output) return error_at(flag, "specified more than once");
            if (value == "-") return error_at(flag, "a file path is required; stdout is not supported");
            options.output = value;
        } else if (flag == "--project") {
            if (options.project) return error_at(flag, "specified more than once");
            if (value == "-") return error_at(flag, "a file path is required; stdin is not supported");
            options.project = value;
        } else if (flag == "--device") {
            if (options.device) return error_at(flag, "specified more than once");
            options.device = value;
        } else if (flag == "--quantum") {
            if (options.quantum) return error_at(flag, "specified more than once");
            options.quantum = number<std::uint32_t>(value, 1, 8192);
            if (!options.quantum) return error_at(flag, "expected an integer in [1, 8192]");
        } else if (flag == "--start-frame") {
            if (options.startFrame) return error_at(flag, "specified more than once");
            options.startFrame = number<std::int64_t>(value, 0, std::numeric_limits<std::int64_t>::max());
            if (!options.startFrame) return error_at(flag, "expected a non-negative 64-bit integer");
        } else if (flag == "--frames") {
            if (options.frameCount) return error_at(flag, "specified more than once");
            options.frameCount = number<std::int64_t>(value, 1, std::numeric_limits<std::int64_t>::max());
            if (!options.frameCount) return error_at(flag, "expected a positive 64-bit integer");
        }
    }
    if (writingFile && !options.output) return std::unexpected("--out is required");
    if (options.variant && options.project) return std::unexpected("choose either --project or --variant, not both");
    if (options.project && !options.frameCount) return std::unexpected("--frames is required with --project");
    if (options.startFrame && options.frameCount &&
        *options.startFrame > std::numeric_limits<std::int64_t>::max() - *options.frameCount) {
        return std::unexpected("--start-frame + --frames exceeds the project frame range");
    }
    return options;
}

void print_help(std::ostream& out, Command command) {
    switch (command) {
    case Command::none:
        out << "Usage: divisi-cli <command> [options]\n"
               "\n"
               "  fixture   Save an editable example project\n"
               "  render    Render the example or a saved project to a stereo WAV file\n"
               "  play      Play the same project through PipeWire\n"
               "  devices   List PipeWire playback devices\n"
               "\n"
               "Run divisi-cli <command> --help for command options.\n";
        break;
    case Command::fixture:
        out << "Usage: divisi-cli fixture --out PROJECT.json [--variant dry|volume|filter]\n"
               "\n"
               "The default variant is filter (Kick controls low-pass cutoff).\n"
               "An existing project file is not overwritten.\n";
        break;
    case Command::render:
        out << "Usage: divisi-cli render --out MIX.wav [--variant dry|volume|filter | --project PROJECT.json]\n"
               "                         [--start-frame N] [--frames N]\n"
               "\n"
               "The default source is the filter example, bars 17 through 24, with no added tail.\n"
               "--start-frame overrides the default start (saved projects default to 0).\n"
               "--frames overrides the example length and is required for a saved project.\n"
               "The project is pre-rolled to the start frame. The stereo float WAV is saved to a new file.\n";
        break;
    case Command::play:
        out << "Usage: divisi-cli play [--variant dry|volume|filter | --project PROJECT.json]\n"
               "                       [--start-frame N] [--frames N] [--loop]\n"
               "                       [--device NODE] [--quantum N]\n"
               "\n"
               "The default source is the filter example, bars 17 through 24.\n"
               "--start-frame overrides the default start (saved projects default to 0).\n"
               "--frames overrides the example length and is required for a saved project.\n"
               "--loop repeats the selected interval from its pre-rolled state; Ctrl+C stops playback.\n"
               "--device selects a node from divisi-cli devices; otherwise use the default device.\n"
               "--quantum requests a period in frames; the server can negotiate another period.\n";
        break;
    case Command::devices:
        out << "Usage: divisi-cli devices\n\nList available playback devices on the connected PipeWire daemon.\n";
        break;
    }
}

} // namespace divisi::cli
