#include "session_internal.hpp"
#include "assets_internal.hpp"

#include <divisi/pack.hpp>

#include <algorithm>
#include <exception>
#include <string>
#include <thread>

namespace divisi {

SessionResult Session::saveAs(const std::filesystem::path& destination,
                              const ClientContext& client, bool confirmed) {
    using namespace session_detail;
    impl_->requireOwnerThread();
    if (!client.trustedUser) return failed("PERMISSION_DENIED", "Save As requires trusted Studio");
    if (!confirmed) return failed("CONFIRMATION_REQUIRED", "Save As needs explicit user confirmation");
    if (destination.empty()) return failed("INVALID_REQUEST", "Save As destination is required");

    const auto sourceRoot = impl_->repository->root();
    std::exception_ptr cloneError;
    try {
        std::thread worker([sourceRoot, destination, &cloneError] {
            try {
                cloneRepository(sourceRoot, destination);
            } catch (...) {
                cloneError = std::current_exception();
            }
        });
        worker.join();
    } catch (const std::exception& error) {
        return failed("SAVE_AS_FAILED", importFailureMessage(error));
    }
    if (cloneError) {
        try {
            std::rethrow_exception(cloneError);
        } catch (const std::exception& error) {
            return failed("SAVE_AS_FAILED", importFailureMessage(error));
        } catch (...) {
            return failed("SAVE_AS_FAILED", "repository clone failed");
        }
    }

    try {
        auto cloned = std::make_unique<Repository>(Repository::open(destination));
        const auto sourceMetadata = impl_->repository->projectMetadata();
        const auto clonedMetadata = cloned->projectMetadata();
        if (sourceMetadata.projectId != clonedMetadata.projectId ||
            sourceMetadata.schemaVersion != clonedMetadata.schemaVersion) {
            return failed("SAVE_AS_FAILED", "cloned repository metadata did not match the source project");
        }
        const auto sourceBranches = impl_->repository->branches();
        const auto clonedBranches = cloned->branches();
        if (sourceBranches.size() != clonedBranches.size()) {
            return failed("SAVE_AS_FAILED", "cloned repository did not preserve every branch");
        }
        for (const auto& source : sourceBranches) {
            const auto copy = std::find_if(clonedBranches.begin(), clonedBranches.end(), [&](const BranchInfo& item) {
                return item.name == source.name && item.headRevision == source.headRevision;
            });
            if (copy == clonedBranches.end()) {
                return failed("SAVE_AS_FAILED", "cloned repository did not preserve branch heads");
            }
        }
        const auto current = std::find_if(clonedBranches.begin(), clonedBranches.end(), [&](const BranchInfo& item) {
            return item.name == impl_->activeBranch;
        });
        if (current == clonedBranches.end()) return failed("SAVE_AS_FAILED", "active branch is missing from the clone");
        const std::string branch = impl_->activeBranch;
        const std::string revision = current->headRevision;
        impl_->repository = std::move(cloned);
        impl_->decodedAssetCache.clear();
        impl_->queueEvent({SessionEventKind::projectOpened, client.clientId, branch,
                           revision, {}, {}, 0, {}, "Save As completed"});
        impl_->notifyPending();
        SessionResult result;
        result.ok = true;
        result.branch = branch;
        result.revisionId = revision;
        result.message = "verified full-history Save As completed";
        return result;
    } catch (const std::exception& error) {
        return failed("SAVE_AS_FAILED", importFailureMessage(error));
    }
}

} // namespace divisi
