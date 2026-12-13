#include "options.hpp"

#include <cerrno>
#include <iostream>
#include <stdexcept>
#include <system_error>
#include <vector>

#include <unistd.h>

namespace divisi::cli {

int launch_agent_tool(Command command, std::span<char*> args) {
    if (command != Command::agent && command != Command::mcp) {
        throw std::logic_error("invalid Agent tool command");
    }
#if defined(DIVISI_AGENT_PYTHON) && defined(DIVISI_AGENT_PACKAGE_ROOT)
    const char* module = command == Command::agent ? "divisi.cli" : "divisi.mcp";
    // -I ignores Python environment/user site overrides. The only extra import
    // root is the build's own SDK. Use an argv vector, never a shell string.
    const char* launcher = "import runpy,sys; sys.path.insert(0,sys.argv.pop(1)); "
                           "runpy.run_module(sys.argv.pop(1),run_name='__main__',alter_sys=True)";
    std::vector<char*> arguments;
    arguments.reserve(args.size() + 8);
    for (const char* argument : {DIVISI_AGENT_PYTHON, "-I", "-B", "-c", launcher,
                                 DIVISI_AGENT_PACKAGE_ROOT, module}) {
        arguments.push_back(const_cast<char*>(argument)); // execv does not write argument bytes.
    }
    arguments.insert(arguments.end(), args.begin(), args.end());
    arguments.push_back(nullptr);
    ::execv(DIVISI_AGENT_PYTHON, arguments.data());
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
