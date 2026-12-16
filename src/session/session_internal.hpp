#pragma once

#include <divisi/session.hpp>
#include <divisi/timeline_clock.hpp>
#include <divisi/journal.hpp>
#include <divisi/media.hpp>
#include <divisi/history.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace divisi {
struct LiveTapContext;

struct SnapshotChoice {
    Project project;
    std::string branch;
    std::string revision;
    std::string baseRevision;
    std::string transactionId;
    bool preview{false};
};

/// Private commit authority. Transport data/labels cannot construct this enum;
/// callers must validate the corresponding typed operation before use.
enum class VerifiedMutationCapability : std::uint8_t {
    none,
    verifiedFreeze,
    verifiedRecording,
    verifiedHistory,
};


struct Session::Impl {
    struct SourcePin {
        std::string branch;
        std::string revision;
    };

    struct StagedTransaction {
        std::string id;
        std::string clientId;
        std::string branch;
        std::string baseRevision;
        std::string label;
        Project before;
        Project candidate;
        std::vector<std::pair<std::string, std::uint64_t>> generations;
        std::vector<std::string> additionalParents;
        std::vector<SourcePin> sourcePins;
        std::vector<std::string> dependencyDevices;
        bool mergePreview{false};
        nlohmann::json changes;
        std::chrono::steady_clock::time_point lastActivity{}; // monotonic idle-expiry anchor
    };

    struct TapCapture {
        std::string id;
        std::string clientId;
        std::string projectId;
        std::string projectRoot;
        std::string branch;
        std::string revision;
        std::string sourceId;
        std::uint64_t liveCaptureId{};
        std::uint64_t setupRequest{};
        std::uint64_t setupActiveRequest{};
        bool cancelRequested{false};
        bool cancelAccepted{false};
        bool ownerReleased{false};
        bool terminalReleased{false};
        std::optional<nlohmann::json> initialPage{};
        std::optional<nlohmann::json> lastStatusPage{};
    };
    struct TimelineLeasePin {
        bool note{};
        std::string id;
        std::string patternId;
        nlohmann::json snapshot;
        std::string collection{"clips"};
    };

    struct TimelineObjectLease {
        std::string token;
        std::string clientId;
        std::string branch;
        std::vector<TimelineLeasePin> pins;
    };


    struct Gesture {
        std::string token;
        std::string clientId;
        std::string branch;
        ParameterAddress target;
        std::string formattedTarget;
        std::uint64_t generation{};
        double startValue{};
        double value{};
        std::string unit;
        double minimum{};
        double maximum{};
        std::string valueType;
        std::string baseRevision;
        std::string automationLaneId;
        std::optional<Automation> automationLaneSnapshot;
        double automationInitialValue{};
        std::uint32_t automationSampleRate{};
        std::optional<TimelineClock> automationClock;
        std::vector<GestureAutomationSample> automationSamples;
        bool automationCaptureInvalid{};
    };


    struct IdempotencyEntry {
        std::string method;
        std::string fingerprint;
        nlohmann::json response;
        std::size_t bytes{};
        std::uint64_t sequence{};
        bool trustedUser{};
    };

    struct RetiredIdempotencyEntry {
        std::pair<std::uint64_t, std::uint64_t> fingerprintDigest{};
        bool trustedUser{};
    };

    struct DispatchRequest {
        const nlohmann::json& id;
        std::string_view method;
        const nlohmann::json& params;
        const ClientContext& client;
        std::chrono::steady_clock::time_point now;
        bool& cacheMutationResponse;
    };

    std::unique_ptr<Repository> repository;
    SessionOptions options;
    bool initialLivePublicationActivated{true};
    bool initialLivePublicationAttemptInProgress{false};
    std::thread::id ownerThread;
    std::string activeBranch{"main"};
    std::uint64_t nextId{1};
    std::uint64_t nextSubscription{1};
    std::uint64_t nextGeneration{1};
    std::map<std::string, std::string, std::less<>> branchOwners;
    std::map<std::string, StagedTransaction, std::less<>> transactions;
    std::map<std::string, TapCapture, std::less<>> tapCaptures;
    std::map<std::string, TimelineObjectLease, std::less<>> timelineLeases;
    std::map<std::string, Gesture, std::less<>> gestures;
    std::map<std::pair<std::string, std::string>, std::uint64_t> generations;
    std::map<std::pair<std::string, std::string>, IdempotencyEntry> idempotency;
    std::map<std::pair<std::string, std::string>, RetiredIdempotencyEntry> idempotencyRetired;
    std::set<std::string, std::less<>> revokedClients;
    std::map<std::pair<std::string, bool>, std::size_t> idempotencyClientKeyCounts;
    // Separate lifetime quotas keep trusted Studio activity isolated from
    // untrusted identities while bounding multiple trusted identities too.
    std::size_t idempotencyKeyCount{};
    std::size_t trustedIdempotencyKeyCount{};
    std::size_t idempotencyBytes{};
    std::uint64_t idempotencySequence{};
    std::map<std::string, std::vector<std::string>, std::less<>> undoStacks;
    std::map<std::string, std::vector<std::string>, std::less<>> redoStacks;
    std::map<std::string, std::weak_ptr<const DecodedAssets>, std::less<>> decodedAssetCache;
    std::map<SubscriptionId, SessionObserver> observers;
    std::vector<SessionEvent> pendingEvents;
    mutable std::mutex mutex;

    Impl(Repository repo, SessionOptions sessionOptions);
    ~Impl();

    void requireOwnerThread() const;
    [[nodiscard]] bool permitted(const ClientContext& client, Permission permission) const;
    [[nodiscard]] bool canRead(const ClientContext& client, std::string_view branch) const;
    [[nodiscard]] bool canWrite(const ClientContext& client, std::string_view branch) const;
    [[nodiscard]] bool canMerge(const ClientContext& client, std::string_view branch) const;
    [[nodiscard]] std::string resolveBranch(std::string_view branch,
                                            const ClientContext& client) const;
    [[nodiscard]] Project loadAuthorized(const ClientContext& client,
                                         std::string_view branch,
                                         std::string_view revision = {}) const;
    [[nodiscard]] std::shared_ptr<const DecodedAssets> loadAssets(
        const Project& project, std::string* error);
    [[nodiscard]] std::optional<std::string> compile(const Project& project);
    [[nodiscard]] std::string newId(std::string_view prefix);
    [[nodiscard]] std::string author(const ClientContext& client) const;
    [[nodiscard]] bool canReadRevision(const ClientContext& client,
                                       std::string_view revision) const;
    [[nodiscard]] bool canReadRevisionFromBranch(const ClientContext& client,
                                                 std::string_view branch,
                                                 std::string_view revision) const;
    [[nodiscard]] bool branchContainsRevision(std::string_view branch,
                                              std::string_view revision) const;
    [[nodiscard]] SessionResult commitCandidate(const ClientContext& client,
                                                std::string_view branch,
                                                std::string_view expectedHead,
                                                Project candidate,
                                                const Project& before,
                                                std::string label,
                                                std::vector<std::string> additionalParents = {},
                                                bool recordUndo = true,
                                                bool allowMerge = false,
                                                std::string_view completingGesture = {},
                                                std::string historyAction = "edit",
                                                std::string historyTarget = {},
                                                VerifiedMutationCapability capability =
                                                    VerifiedMutationCapability::none);
    [[nodiscard]] std::set<ParameterAddress> semanticallyChangedTargets(
        const Project& before, const Project& after) const;
    [[nodiscard]] std::pair<std::string, std::uint64_t> generationFor(
        std::string_view branch, const ParameterAddress& target) const;
    [[nodiscard]] bool generationsMatch(const StagedTransaction& transaction,
                                        std::string* conflictTarget = nullptr) const;
    [[nodiscard]] std::optional<std::string> timelineLeaseConflict(
        std::string_view branch, const Project& before, const Project& candidate) const;
    void queueEvent(SessionEvent event);
    void notifyPending();
    bool publish(std::string_view branch, std::string_view revision,
                 const Project& project, bool allowDeferredActivation = false,
                 std::string* failureCode = nullptr,
                 std::string* failureMessage = nullptr);
    void retireIdempotencyKey(std::string_view clientId, std::string_view key,
                              std::string_view fingerprint = {},
                              bool trustedUser = false);
    void retireIdempotencyForClient(std::string_view clientId);
    void forgetIdempotencyForClient(std::string_view clientId);
    void retireTransactionReplay(std::string_view transactionId);
    void retireTapReplay(std::string_view clientId, std::string_view tapId);
    void retireTapStartReplaysForClient(std::string_view clientId);
    [[nodiscard]] std::chrono::steady_clock::time_point transactionNow() const noexcept;
    [[nodiscard]] std::chrono::steady_clock::duration transactionIdleTtl() const noexcept;
    [[nodiscard]] std::size_t transactionLimitPerClient() const noexcept;
    [[nodiscard]] std::size_t transactionLimitGlobal() const noexcept;
    void expireStagedTransactions(std::chrono::steady_clock::time_point now);
    [[nodiscard]] std::string requestedBranch(const DispatchRequest& request,
                                              std::string_view key) const;
    [[nodiscard]] SnapshotChoice chooseSnapshot(const DispatchRequest& request,
                                                const nlohmann::json& selection);
    [[nodiscard]] LiveTapContext requireLiveTapContext(
        const DispatchRequest& request, const SnapshotChoice& chosen) const;
    [[nodiscard]] bool dispatchEdit(const DispatchRequest& request,
                                   nlohmann::json& response);
    [[nodiscard]] bool dispatchHistory(const DispatchRequest& request,
                                      nlohmann::json& response);
    [[nodiscard]] bool dispatchTap(const DispatchRequest& request,
                                  nlohmann::json& response);
    [[nodiscard]] bool dispatchObservation(const DispatchRequest& request,
                                          nlohmann::json& response);
    [[nodiscard]] nlohmann::json dispatch(const nlohmann::json& request,
                                          const ClientContext& client);
    [[nodiscard]] SessionResult undoOrRedo(const ClientContext& client,
                                           std::string_view branch, bool isRedo);
};
[[nodiscard]] std::optional<std::string> frozenSourceMutationConflict(
    const Project& before, const Project& after);
[[nodiscard]] std::optional<std::string> frozenParameterMutationConflict(
    const Project& project, const ParameterAddress& target);
[[nodiscard]] std::optional<std::string> playbackMaskMutationConflict(
    const Project& before, const Project& after);
[[nodiscard]] bool verifiedProtectedHistoryMerge(
    const Repository& repository, const Project& before, const Project& after,
    const std::vector<std::string>& additionalParents);

} // namespace divisi
