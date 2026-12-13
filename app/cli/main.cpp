#include "options.hpp"
#include "playback.hpp"
#include "project.hpp"

#include <exception>
#include <iostream>
#include <vector>

namespace divisi::cli {
int audio_command(const Options& options);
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
        case Command::render:
        case Command::play:
            return audio_command(options);
        case Command::devices:
            list_pipewire_devices();
            return 0;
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
