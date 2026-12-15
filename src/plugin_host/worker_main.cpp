#include "protocol.hpp"
#include <cstring>
#include <unistd.h>


int main(int argc, char** argv) {
    using divisi::plugin_host::detail::run_worker;
    ::close(198); // fexecve descriptor; the worker never needs an executable loader handle.
    if (argc != 6 || std::strcmp(argv[1], "--divisi-plugin-worker-v1") != 0 ||
        std::strcmp(argv[2], "--control-fd=196") != 0 ||
        std::strcmp(argv[3], "--shared-fd=197") != 0 ||
        std::strcmp(argv[4], "--parent-pidfd=199") != 0) return 64;
    if (std::strcmp(argv[5], "--mode=scan") == 0) return run_worker(196, 197, 199, true);
    if (std::strcmp(argv[5], "--mode=runtime") == 0) return run_worker(196, 197, 199, false);
    return 64;
}
