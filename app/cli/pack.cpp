#include "project.hpp"

#include <divisi/pack.hpp>

#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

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
              << (report.portable ? "; portable\n" : "; non-portable\n");
    if (!report.unbundledAssets.empty()) {
        std::cout << "Unbundled asset references: " << report.unbundledAssets.size() << '\n';
        std::set<std::pair<std::string_view, std::string_view>> omitted;
        for (const auto& dependency : report.unbundledAssets) {
            // Only print canonical hashes and known reasons. Asset IDs, URIs and
            // unrecognized manifest text need not be safe or useful on a terminal.
            const std::string_view hash = dependency.contentHash.empty()
                ? std::string_view{"(no SHA-256)"} : std::string_view{dependency.contentHash};
            const std::string_view reason = dependency.reason;
            omitted.emplace(hash, reason == "excluded-reference-only" ||
                                  reason == "missing-or-sha256-mismatch" ||
                                  reason == "external-or-unhashed-reference"
                ? reason : std::string_view{"unavailable-reference"});
        }
        for (const auto& [hash, reason] : omitted) {
            std::cout << "  " << hash << ": " << reason << '\n';
        }
    }
    if (!report.unbundledFiles.empty()) {
        std::cout << "Omitted project files (names redacted):\n";
        for (const PackFileOmission& omission : report.unbundledFiles) {
            const std::string_view reason =
                omission.reason == "private-or-credential" ||
                omission.reason == "plugin-binary" ||
                omission.reason == "project-files-not-included"
                    ? std::string_view{omission.reason}
                    : std::string_view{"unavailable-project-content"};
            std::cout << "  " << reason << ": " << omission.count << '\n';
        }
    }
    return std::cout ? 0 : 1;
}

} // namespace

int pack_repository(const Options& options) {
    const auto root = repository_path(options.project.value());
    const auto path = std::filesystem::absolute(std::filesystem::path(options.output.value()));
    PackOptions plan;
    if (!options.packBranches.empty()) {
        for (const auto branch : options.packBranches) plan.branches.emplace_back(branch);
    } else if (options.branch) {
        plan.branches.emplace_back(*options.branch);
    }
    if (options.revision) plan.revisions.emplace_back(*options.revision);
    plan.includeHistory = options.withHistory;
    plan.allowMissingAssets = options.allowNonportable;
    for (const auto hash : options.excludedAssetHashes) plan.excludedAssetHashes.emplace_back(hash);
    try {
        return print_report("Created package", createPack(root, path, plan));
    } catch (const JournalError& error) {
        throw std::runtime_error(std::string("pack: ") + error.what());
    }
}

int unpack_repository(const Options& options) {
    const auto path = std::filesystem::absolute(std::filesystem::path(options.packFile.value()));
    const auto root = repository_path(options.output.value());
    UnpackOptions plan;
    plan.allowMissingAssets = options.allowNonportable;
    try {
        return print_report("Restored project", unpackPack(path, root, plan));
    } catch (const JournalError& error) {
        if (!plan.allowMissingAssets &&
            std::string_view(error.what()) == "non-portable pack requires explicit allowMissingAssets") {
            throw std::runtime_error("unpack: non-portable package requires --allow-nonportable");
        }
        throw std::runtime_error(std::string("unpack: ") + error.what());
    }
}

} // namespace divisi::cli
