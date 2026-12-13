#include "project.hpp"

#include <divisi/pack.hpp>

#include <iostream>
#include <stdexcept>

namespace divisi::cli {
namespace {

int print_report(std::string_view action, const PackReport& report) {
    std::cout << action << ' ' << report.artifact.string() << '\n';
    if (report.sourceRevisions.size() == 1) {
        std::cout << "Source revision " << report.sourceRevisions.front() << '\n';
    } else {
        std::cout << report.sourceRevisions.size() << " source revisions\n";
    }
    std::cout << report.includedRevisions.size() << " revisions, " << report.includedAssets.size()
              << " bundled assets; " << (report.includesHistory ? "history included" : "snapshot only")
              << (report.portable ? "; portable\n" : "; not portable\n");
    if (!report.unbundledAssets.empty()) {
        std::cerr << "divisi-cli: " << report.unbundledAssets.size() << " assets are not bundled\n";
    }
    return std::cout ? 0 : 1;
}

} // namespace

int pack_repository(const Options& options) {
    const auto root = repository_path(options.project.value());
    const auto path = std::filesystem::absolute(std::filesystem::path(options.output.value()));
    PackOptions plan;
    if (options.branch) plan.branches.emplace_back(*options.branch);
    if (options.revision) plan.revisions.emplace_back(*options.revision);
    plan.includeHistory = options.withHistory;
    try {
        return print_report("Created package", createPack(root, path, plan));
    } catch (const JournalError& error) {
        throw std::runtime_error("pack " + root.string() + ": " + error.what());
    }
}

int unpack_repository(const Options& options) {
    const auto path = std::filesystem::absolute(std::filesystem::path(options.packFile.value()));
    const auto root = repository_path(options.output.value());
    try {
        return print_report("Restored project", unpackPack(path, root));
    } catch (const JournalError& error) {
        throw std::runtime_error("unpack " + path.string() + ": " + error.what());
    }
}

} // namespace divisi::cli
