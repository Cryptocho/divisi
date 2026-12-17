#include "options.hpp"
#include "runtime_paths.hpp"

#include <cerrno>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

namespace divisi::cli {

int launch_agent_tool(Command command, std::span<char*> args) {
    if (command != Command::agent && command != Command::mcp) {
        throw std::logic_error("invalid Agent tool command");
    }
#if defined(DIVISI_AGENT_RUNTIME_ENABLED)
    const auto locations = divisi::runtime::locate();
    if (!locations) {
        throw std::runtime_error(
            "could not locate the Agent Python runtime, pyvenv.cfg, or SDK beside this executable; "
            "keep the build-tree python/ and python-runtime/ directories, or reinstall the "
            "complete Divisi package");
    }
    const char* module = command == Command::agent ? "divisi.cli" : "divisi.mcp";
    // -I ignores Python environment/user site overrides. The only extra import
    // root is the adjacent Divisi SDK. Use an argv vector, never a shell string.
    const char* launcher = "import runpy,sys; sys.path.insert(0,sys.argv.pop(1)); "
                           "runpy.run_module(sys.argv.pop(1),run_name='__main__',alter_sys=True)";
    std::vector<char*> arguments;
    arguments.reserve(args.size() + 8);
    const std::string python = locations->python.string();
    const std::string sdkRoot = locations->sdkRoot.string();
    for (const char* argument : {python.c_str(), "-I", "-B", "-c", launcher,
                                 sdkRoot.c_str(), module}) {
        arguments.push_back(const_cast<char*>(argument)); // execv does not write argument bytes.
    }
    arguments.insert(arguments.end(), args.begin(), args.end());
    arguments.push_back(nullptr);
    ::execv(python.c_str(), arguments.data());
    throw std::system_error(errno, std::generic_category(), "could not start the project's Agent Python runtime");
#else
    if (args.size() == 1) {
        const std::string_view flag(args.front());
        if (flag == "--help" || flag == "-h") {
            print_help(std::cout, command);
            return 0;
        }
    }
    throw std::runtime_error("the Agent tools require the full build preset");
#endif
}

} // namespace divisi::cli
