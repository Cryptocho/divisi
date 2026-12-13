#include "options.hpp"
#include "playback.hpp"
#include "project.hpp"

#include <exception>
#include <iostream>
#include <vector>

namespace divisi::cli {
int audio_command(const Options& options);
int launch_agent_tool(Command command, std::span<char*> args);
int export_group(const Options& options);
int pack_repository(const Options& options);
int unpack_repository(const Options& options);
} // namespace divisi::cli

int main(int argc, char** argv) {
    using namespace divisi::cli;
    try {
        std::vector<std::string_view> args;
        if (argc > 0) args.reserve(static_cast<std::size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        const auto parsed = parse_options(args);
        if (!parsed) {
            std::cerr << "divisi-cli: " << parsed.error() << "\nRun divisi-cli --help for usage.\n";
            return 2;
        }
        const auto& options = *parsed;
        if (options.help) {
            print_help(std::cout, options.command);
            return 0;
        }
        switch (options.command) {
        case Command::fixture:
            save_demo_project(options);
            std::cout << "Saved editable project to " << *options.output << '\n';
            return 0;
        case Command::snapshot:
            std::cout << divisi::encodeProject(open_project_source(options).project, 2) << '\n';
            return std::cout ? 0 : 1;
        case Command::render:
        case Command::play:
            return audio_command(options);
        case Command::devices:
            list_pipewire_devices();
            return 0;
        case Command::exportGroup:
            return export_group(options);
        case Command::pack:
            return pack_repository(options);
        case Command::unpack:
            return unpack_repository(options);
        case Command::agent:
        case Command::mcp:
            return launch_agent_tool(options.command, {argv + 2, static_cast<std::size_t>(argc - 2)});
        case Command::none:
            std::cerr << "divisi-cli: command required\n";
            return 2;
        }
    } catch (const std::exception& error) {
        std::cerr << "divisi-cli: " << error.what() << '\n';
        return 1;
    }
    return 1;
}
