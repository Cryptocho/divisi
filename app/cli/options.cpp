#include "options.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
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
    if (name == "pack") return Command::pack;
    if (name == "unpack") return Command::unpack;
    if (name == "export") return Command::exportGroup;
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

std::optional<double> decibels(std::string_view value) {
    double parsed{};
    const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (ec != std::errc{} || end != value.data() + value.size() || !std::isfinite(parsed) || parsed > 0.0) {
        return std::nullopt;
    }
    return parsed;
}

bool is_pack_path(std::string_view path) noexcept {
    const auto slash = path.rfind('/');
    const auto name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    return name.size() > ".divisipack"sv.size() && name.ends_with(".divisipack");
}

bool is_asset_hash(std::string_view hash) noexcept {
    return hash.size() == 64 && std::ranges::all_of(hash, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool is_branch_name(std::string_view name) noexcept {
    const auto alphanumeric = [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    if (name.empty() || name.size() > 128 ||
        !alphanumeric(static_cast<unsigned char>(name.front()))) {
        return false;
    }
    return std::ranges::all_of(name, [&](unsigned char c) {
        return alphanumeric(c) || c == '.' || c == '_' || c == '-';
    });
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

    constexpr auto frameLimit = std::numeric_limits<std::int64_t>::max();
    const bool selectingAudio = options.command == Command::render || options.command == Command::play;
    const bool packing = options.command == Command::pack;
    const bool unpacking = options.command == Command::unpack;
    const bool exporting = options.command == Command::exportGroup;
    const bool selectingProject = selectingAudio || packing || exporting || options.command == Command::snapshot;
    const bool writing = packing || unpacking || exporting ||
                         options.command == Command::render || options.command == Command::fixture;
    auto& delivery = options.delivery;
    while (!args.empty()) {
        const auto flag = args.front() == "-o" ? "--out"sv : args.front();
        args = args.subspan(1);
        bool* toggle = nullptr;
        if (options.command == Command::play && flag == "--loop") toggle = &options.loop;
        if (packing && flag == "--with-history") toggle = &options.withHistory;
        if ((packing || unpacking) && flag == "--allow-nonportable") toggle = &options.allowNonportable;
        if (exporting) {
            if (flag == "--midi") toggle = &delivery.midi;
            if (flag == "--no-mix") toggle = &delivery.noMix;
            if (flag == "--buses") toggle = &delivery.buses;
            if (flag == "--returns") toggle = &delivery.returns;
        }
        if (toggle != nullptr) {
            if (*toggle) return error_at(flag, "specified more than once");
            *toggle = true;
            continue;
        }
        const bool valid =
            (flag == "--variant" && (selectingAudio || options.command == Command::fixture)) ||
            (flag == "--out" && writing) ||
            (flag == "--pack" && unpacking) ||
            (flag == "--exclude-asset" && packing) ||
            ((flag == "--start-frame" || flag == "--frames") && (selectingAudio || exporting)) ||
            ((flag == "--project" || flag == "--branch" || flag == "--revision") && selectingProject) ||
            ((flag == "--device" || flag == "--quantum") && options.command == Command::play) ||
            (exporting && (flag == "--stems" || flag == "--track" || flag == "--tail-threshold-dbfs" ||
                           flag == "--tail-frames" || flag == "--tail-max-frames" || flag == "--tail-quiet-frames"));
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
            if (value == "-") return error_at(flag, "an output path is required; stdout is not supported");
            options.output = value;
        } else if (flag == "--pack") {
            if (options.packFile) return error_at(flag, "specified more than once");
            if (!is_pack_path(value)) return error_at(flag, "expected a .divisipack file path");
            options.packFile = value;
        } else if (flag == "--exclude-asset") {
            if (!is_asset_hash(value)) return error_at(flag, "expected a bare lowercase 64-character SHA-256 hash");
            if (std::ranges::find(options.excludedAssetHashes, value) != options.excludedAssetHashes.end()) {
                return error_at(flag, "SHA-256 hash specified more than once");
            }
            options.excludedAssetHashes.push_back(value);
        } else if (flag == "--project") {
            if (options.project) return error_at(flag, "specified more than once");
            if (value == "-") return error_at(flag, "a project path is required; stdin is not supported");
            options.project = value;
        } else if (flag == "--branch") {
            if (packing) {
                if (!is_branch_name(value)) return error_at(flag, "invalid branch name");
                if (std::ranges::find(options.packBranches, value) != options.packBranches.end()) {
                    return error_at(flag, "specified more than once");
                }
                options.packBranches.push_back(value);
                if (!options.branch) options.branch = value;
            } else {
                if (options.branch) return error_at(flag, "specified more than once");
                options.branch = value;
            }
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
            options.startFrame = number<std::int64_t>(value, 0, frameLimit);
            if (!options.startFrame) return error_at(flag, "expected a non-negative 64-bit integer");
        } else if (flag == "--frames") {
            if (options.frameCount) return error_at(flag, "specified more than once");
            options.frameCount = number<std::int64_t>(value, 1, frameLimit);
            if (!options.frameCount) return error_at(flag, "expected a positive 64-bit integer");
        } else if (flag == "--stems") {
            if (delivery.stems) return error_at(flag, "specified more than once");
            if (value == "dry") delivery.stems = StemSelection::dry;
            else if (value == "wet") delivery.stems = StemSelection::wet;
            else if (value == "both") delivery.stems = StemSelection::both;
            else return error_at(flag, "expected dry, wet or both");
        } else if (flag == "--track") {
            if (std::ranges::find(delivery.tracks, value) != delivery.tracks.end()) {
                return error_at(flag, "track ID specified more than once");
            }
            delivery.tracks.push_back(value);
        } else if (flag == "--tail-threshold-dbfs") {
            if (delivery.tailThresholdDb) return error_at(flag, "specified more than once");
            delivery.tailThresholdDb = decibels(value);
            if (!delivery.tailThresholdDb) return error_at(flag, "expected finite dBFS at or below 0");
        } else if (flag == "--tail-frames" || flag == "--tail-max-frames" || flag == "--tail-quiet-frames") {
            const bool allowZero = flag == "--tail-frames";
            auto& target = allowZero ? delivery.tailFrames :
                flag == "--tail-max-frames" ? delivery.tailMaxFrames : delivery.tailQuietFrames;
            if (target) return error_at(flag, "specified more than once");
            target = number<std::uint64_t>(value, allowZero ? 0 : 1, frameLimit);
            if (!target) return error_at(flag, allowZero ? "expected a non-negative frame count" :
                                                             "expected a positive frame count");
        }
    }
    if (writing && !options.output) return std::unexpected("--out is required");
    if (options.variant && options.project) return std::unexpected("choose either --project or --variant, not both");
    if (options.command == Command::snapshot && !options.project) return std::unexpected("--project is required");
    if ((packing || exporting) && (!options.project || !is_repository_path(*options.project))) {
        return std::unexpected("--project must name an existing .divisi project directory");
    }
    if (packing && !is_pack_path(*options.output)) return std::unexpected("--out must name a .divisipack file");
    if (packing && !options.excludedAssetHashes.empty() && !options.allowNonportable) {
        return std::unexpected("--exclude-asset requires --allow-nonportable; the archive will not contain all media");
    }
    if (unpacking && !options.packFile) return std::unexpected("--pack is required");
    if (unpacking && !is_repository_path(*options.output)) {
        return std::unexpected("--out must name a new .divisi directory");
    }
    if (exporting && !options.frameCount) return std::unexpected("--frames is required for export");
    if (selectingAudio && options.project && !options.frameCount) {
        return std::unexpected("--frames is required with --project");
    }
    if (options.branch && options.revision) return std::unexpected("choose either --branch or --revision, not both");
    if (packing && options.packBranches.size() > 1 && !options.withHistory) {
        return std::unexpected("multiple --branch selections require --with-history");
    }
    if ((options.branch || options.revision) && (!options.project || !is_repository_path(*options.project))) {
        return std::unexpected("--branch and --revision require a .divisi project directory");
    }
    if (options.startFrame && options.frameCount &&
        *options.startFrame > frameLimit - *options.frameCount) {
        return std::unexpected("--start-frame + --frames exceeds the project frame range");
    }
    if (exporting) {
        const bool trackArtifacts = delivery.stems || delivery.buses || delivery.returns || delivery.midi;
        if (!trackArtifacts && (delivery.noMix || !delivery.tracks.empty())) {
            return std::unexpected("--no-mix and --track need stems, buses, returns, or MIDI to export");
        }
        if (delivery.tailThresholdDb && !delivery.tailMaxFrames) {
            return std::unexpected("--tail-threshold-dbfs requires --tail-max-frames");
        }
        if (!delivery.tailThresholdDb && (delivery.tailMaxFrames || delivery.tailQuietFrames)) {
            return std::unexpected("--tail-max-frames and --tail-quiet-frames require --tail-threshold-dbfs");
        }
        if (delivery.tailMaxFrames && (delivery.tailFrames.value_or(0) > *delivery.tailMaxFrames ||
                                      delivery.tailQuietFrames.value_or(0) > *delivery.tailMaxFrames)) {
            return std::unexpected("tail minimum or quiet duration exceeds --tail-max-frames");
        }
        const auto end = options.startFrame.value_or(0) + *options.frameCount;
        if (delivery.tailMaxFrames.value_or(delivery.tailFrames.value_or(0)) >
            static_cast<std::uint64_t>(frameLimit - end)) {
            return std::unexpected("selection and tail exceed the project frame range");
        }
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
               "  export    Export a committed selection as WAV stems, a mix, and/or MIDI\n"
               "  pack      Copy a committed project to a .divisipack file (portable by default)\n"
               "  unpack    Restore a .divisipack to a new project directory\n"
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
    case Command::pack:
        out << "Usage: divisi-cli pack --project SONG.divisi --out SONG.divisipack\n"
               "                       [--branch NAME ... | --revision ID] [--with-history]\n"
               "                       [--exclude-asset SHA256 ... --allow-nonportable]\n"
               "\n"
               "Package the selected committed snapshot without opening the project for writing.\n"
               "Defaults to the main branch. --with-history includes the selected revision's ancestry.\n"
               "Repeat --branch with --with-history to include ordered branch heads and their histories.\n"
               "If main is selected, its head remains the package default; otherwise the first\n"
               "selected branch is aliased as main.\n"
               "Use --revision to distribute an exact, previously reviewed snapshot.\n"
               "notes/, scripts/, and plugin-states/ include eligible ordinary files; cache/ and exports/ are not shared.\n"
               "Private/credential files and plugin binaries are omitted by default; if present, pack creation requires\n"
               "--allow-nonportable. The package records omission reasons/counts only, never paths or contents.\n"
               "Repeat --exclude-asset with bare SHA-256 hashes to keep only references, omitting those bytes.\n"
               "--allow-nonportable acknowledges omitted files or missing/unverifiable media; the pack is non-portable.\n"
               "By default, the package must be complete. The destination file must not exist.\n";
        break;
    case Command::unpack:
        out << "Usage: divisi-cli unpack --pack SONG.divisipack --out RESTORED.divisi [--allow-nonportable]\n"
               "\n"
               "Verify the package and restore it into a new editable directory. Does not overwrite.\n"
               "--allow-nonportable acknowledges media references and user-owned files deliberately omitted from sharing.\n";
        break;
    case Command::exportGroup:
        out << "Usage: divisi-cli export --project SONG.divisi --out NEW_DIR --frames N\n"
               "                        [--branch NAME | --revision ID] [--start-frame N]\n"
               "                        [--stems dry|wet|both] [--buses] [--returns] [--midi]\n"
               "                        [--no-mix] [--track ID ...] [--tail-frames N]\n"
               "                        [--tail-threshold-dbfs DB --tail-max-frames N [--tail-quiet-frames N]]\n"
               "\n"
               "Export a pinned committed snapshot; defaults to main, frame 0, stereo mix and no tail.\n"
               "The end frame is exclusive. Repeat --track for each desired per-track export.\n"
               "Set --tail-frames for a fixed audio tail, or as a minimum when using a dBFS threshold.\n"
               "Output is a new directory containing media and a versioned manifest.\n";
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
