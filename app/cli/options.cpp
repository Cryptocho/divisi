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
    if (name == "snapshot") return Command::snapshot;
    if (name == "render") return Command::render;
    if (name == "play") return Command::play;
    if (name == "devices") return Command::devices;
    if (name == "agent") return Command::agent;
    if (name == "mcp") return Command::mcp;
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

bool is_repository_path(std::string_view path) noexcept {
    const auto last = path.find_last_not_of('/');
    if (last == std::string_view::npos) return false;
    path = path.substr(0, last + 1);
    const auto slash = path.rfind('/');
    const auto name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    return name.size() > ".divisi"sv.size() && name.ends_with(".divisi");
}

std::expected<Options, std::string> parse_options(std::span<const std::string_view> args) {
    Options options;
    if (args.empty() || (args.size() == 1 && is_help(args.front()))) {
        options.help = true;
        return options;
    }
    options.command = parse_command(args.front());
    if (options.command == Command::none) return error_at(args.front(), "unknown command");
    // The SDK CLI owns its flag syntax; pass process arguments unchanged.
    if (options.command == Command::agent || options.command == Command::mcp) return options;
    args = args.subspan(1);
    if (args.size() == 1 && is_help(args.front())) {
        options.help = true;
        return options;
    }

    const bool selectingAudio = options.command == Command::render || options.command == Command::play;
    const bool selectingProject = selectingAudio || options.command == Command::snapshot;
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
            ((flag == "--start-frame" || flag == "--frames") && selectingAudio) ||
            ((flag == "--project" || flag == "--branch" || flag == "--revision") && selectingProject) ||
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
            if (value == "-") return error_at(flag, "a project path is required; stdin is not supported");
            options.project = value;
        } else if (flag == "--branch") {
            if (options.branch) return error_at(flag, "specified more than once");
            options.branch = value;
        } else if (flag == "--revision") {
            if (options.revision) return error_at(flag, "specified more than once");
            options.revision = value;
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
    if (options.command == Command::snapshot && !options.project) return std::unexpected("--project is required");
    if (selectingAudio && options.project && !options.frameCount) {
        return std::unexpected("--frames is required with --project");
    }
    if (options.branch && options.revision) return std::unexpected("choose either --branch or --revision, not both");
    if ((options.branch || options.revision) && (!options.project || !is_repository_path(*options.project))) {
        return std::unexpected("--branch and --revision require a .divisi project directory");
    }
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
               "  snapshot  Print committed project JSON without acquiring a writer lock\n"
               "  render    Render the example or a saved project to a stereo WAV file\n"
               "  play      Play the same project through PipeWire\n"
               "  devices   List PipeWire playback devices\n"
               "  agent     Connect to a running project service using the SDK (full preset)\n"
               "  mcp       Expose that service as an MCP stdio tool (full preset)\n"
               "\n"
               "Run divisi-cli <command> --help for command options.\n";
        break;
    case Command::fixture:
        out << "Usage: divisi-cli fixture --out PROJECT.json|SONG.divisi [--variant dry|volume|filter]\n"
               "\n"
               "The default variant is filter (Kick controls low-pass cutoff).\n"
               "Use .divisi for a new editable repository, or .json for a standalone snapshot.\n"
               "Existing paths are not overwritten.\n";
        break;
    case Command::snapshot:
        out << "Usage: divisi-cli snapshot --project PROJECT.json|SONG.divisi [--branch NAME | --revision ID]\n"
               "\n"
               "Print the immutable project snapshot to stdout as JSON. For a .divisi directory,\n"
               "this defaults to the main branch head and does not acquire the writer lock.\n";
        break;
    case Command::render:
        out << "Usage: divisi-cli render --out MIX.wav [--variant dry|volume|filter | --project PATH]\n"
               "                         [--branch NAME | --revision ID] [--start-frame N] [--frames N]\n"
               "\n"
               "The default source is the filter example, bars 17 through 24, with no added tail.\n"
               "--start-frame overrides the default start (saved projects default to 0).\n"
               "--frames overrides the example length and is required for a saved project.\n"
               "--project accepts a JSON snapshot or a .divisi directory; branch/revision requires .divisi.\n"
               "The project is pre-rolled to the start frame. The stereo float WAV is saved to a new file.\n";
        break;
    case Command::play:
        out << "Usage: divisi-cli play [--variant dry|volume|filter | --project PATH]\n"
               "                       [--branch NAME | --revision ID] [--start-frame N] [--frames N] [--loop]\n"
               "                       [--device NODE] [--quantum N]\n"
               "\n"
               "The default source is the filter example, bars 17 through 24.\n"
               "--start-frame overrides the default start (saved projects default to 0).\n"
               "--frames overrides the example length and is required for a saved project.\n"
               "--project accepts a JSON snapshot or a .divisi directory; branch/revision requires .divisi.\n"
               "--loop repeats the selected interval from its pre-rolled state; Ctrl+C stops playback.\n"
               "--device selects a node from divisi-cli devices; otherwise use the default device.\n"
               "--quantum requests a period in frames; the server can negotiate another period.\n";
        break;
    case Command::devices:
        out << "Usage: divisi-cli devices\n\nList available playback devices on the connected PipeWire daemon.\n";
        break;
    case Command::agent:
        out << "Usage: divisi-cli agent --socket PATH request METHOD [--params JSON|@FILE|-]\n"
               "       divisi-cli agent --socket PATH shell\n"
               "Use the full preset for the embedded SDK launcher. See also DIVISI_SOCKET and DIVISI_GRANT.\n";
        break;
    case Command::mcp:
        out << "Usage: divisi-cli mcp --socket PATH\n"
               "Run the MCP stdio adapter with the full preset.\n";
        break;
    }
}

} // namespace divisi::cli
