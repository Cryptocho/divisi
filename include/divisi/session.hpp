#pragma once

#include <divisi/model.hpp>
#include <divisi/audio_recording.hpp>

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <utility>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <span>
#include <vector>
#include <expected>

namespace divisi {
class PreparedFaustTrial;
class PreparedReferenceTrial;
struct PreparedElasticEdit;
struct RestoreElasticEditRequest;


/// Coarse capabilities are further constrained by the branch sets below.
enum class Permission {
    readProject,
    createBranch,
    writeBranch,
    writeMain,
    merge,
    rewind,
    importAssets,
    observe,
    render,
    execute,
};

class JobAuthority;
class AuditionGroup;
struct ObservationAccessError {
    std::string code;
    std::string message;
};

/// Typed live edits granted by trusted host code. RPC params can never create
/// or widen this immutable scope.
enum class LiveEditOperation : std::uint8_t {
    parameterSet,
    automationPoints,
    trackNotes,
};

struct LiveEditScope {
    std::string branch;
    std::string trackId;
    std::optional<std::string> deviceId;
    std::optional<std::string> parameterId;
    std::optional<MusicalTime> startQn;
    std::optional<MusicalTime> endQn;
    std::set<LiveEditOperation> operations;
    bool mainWriteOptIn{false};
    bool confirmedMainWrite{false};
};

/// Host-validated description of a committed scoped change, safe for UI activity.
struct LiveEditChange {
    std::string branch;
    std::string trackId;
    std::optional<std::string> deviceId;
    std::optional<std::string> parameterId;
    std::optional<MusicalTime> startQn;
    std::optional<MusicalTime> endQn;
    std::set<LiveEditOperation> operations;
};

struct LiveEditValidationResult {
    bool allowed{false};
    std::string reason;
    std::optional<LiveEditChange> change;
};

/// Checks the full project delta, including semantic dependencies.
[[nodiscard]] LiveEditValidationResult validateLiveEditCandidate(
    const LiveEditScope& scope, std::string_view branch,
    const Project& before, const Project& after);

/// Supplied by an in-process caller or trusted transport adapter; Session never
/// authenticates a socket itself. Untrusted clients must receive explicit scope.
struct ClientContext {
    std::string clientId;
    bool trustedUser{false};
    /// Narrow host-issued authorization for explicit recovery of unresolved
    /// external-device dependencies; never sourced from RPC parameters.
    bool externalRecoveryAllowed{false};
    bool sharedMonitor{false};
    bool audioMediaAllowed{false};
    bool imageMediaAllowed{false};
    bool inlineMediaAllowed{false};
    bool localFileRefsAllowed{false};
    std::set<Permission> permissions;
    std::set<std::string, std::less<>> readableBranches;
    std::set<std::string, std::less<>> writableBranches;
    std::set<std::string, std::less<>> mergeTargets;
    std::shared_ptr<const JobAuthority> jobAuthority;
    std::shared_ptr<const LiveEditScope> liveEditScope;

    [[nodiscard]] static ClientContext trustedStudio();
};


struct SessionOptions;
class ObservationProvider;
class PreparedTrackFreeze;

struct SessionState {
    std::filesystem::path projectRoot;
    std::filesystem::path assetRoot;
    std::string projectId;
    std::string projectName;
    std::string activeBranch;
    std::string headRevision;
    std::string currentRevision;
    bool dirty{false}; // commits are durable immediately; true only for a gesture preview
};

/// Trusted local file import; never accepted by JSON-RPC. Zero sourceEndFrame
/// selects source end; empty trackId creates audio or requested reference track.
struct AudioClipImportRequest {
    std::filesystem::path sourcePath;
    std::string branch;
    std::string expectedHead;
    std::string trackId;
    bool referenceTrack{false}; // imports into a non-audible reference track when true
    MusicalTime start{};
    std::uint64_t sourceStartFrame{};
    std::uint64_t sourceEndFrame{};
    std::string label{"Import audio clip"};
};

/// Trusted arbitrary PCM sample import. Empty deviceId creates a sampler/drums
/// device on trackId (or creates an instrument track when trackId is empty).
struct SamplerPadImportRequest {
    std::filesystem::path sourcePath;
    std::string branch;
    std::string expectedHead;
    std::string deviceId;
    std::string trackId;
    std::string deviceKind{"sampler"};
    std::uint8_t key{60};
    std::uint8_t rootKey{60};
    std::uint64_t sourceStartFrame{};
    std::uint64_t sourceEndFrame{};
    double gain{1.0};
    std::string chokeGroup;
    std::string label{"Import sampler pad"};
};

/// Trusted one-cycle audio import for a synth wavetable slot. Device asset order
/// is the stable slot order consumed by Graph; omitted index appends.
struct WavetableImportRequest {
    std::filesystem::path sourcePath;
    std::string branch;
    std::string expectedHead;
    std::string deviceId;
    std::optional<std::size_t> assetIndex;
    std::string label{"Import wavetable"};
};

/// Original PCM is generated by Session from the built-in kit catalog.
struct BuiltInKitRequest {
    std::string kitId{"builtin.drop"};
    std::string branch;
    std::string expectedHead;
    std::string trackId;
    std::uint64_t seed{}; // zero selects the deterministic built-in default
    std::string label{"Instantiate built-in kit"};
};

/// Same-hash relink only: a source path is trusted local input, not RPC data.
struct AssetRelinkRequest {
    std::string assetId;
    std::filesystem::path sourcePath;
    std::string expectedSha256;
    std::string branch;
    std::string expectedHead;
    std::string label{"Relink audio asset"};
};

/// A different hash is accepted only after the trusted user confirms replacement.
struct AssetReplacementRequest {
    std::string assetId;
    std::filesystem::path sourcePath;
    bool confirmed{false};
    std::string branch;
    std::string expectedHead;
    std::string label{"Replace audio asset"};
};

/// Filesystem paths are intentionally omitted from status responses.
struct AssetStatus {
    std::string assetId;
    std::string sha256;
    std::string mediaType;
    std::uint32_t sampleRate{};
    std::uint16_t channels{};
    std::uint64_t frames{};
    /// Stable values: available, missing, mismatch, error.
    std::string status;
    std::string message;
};

struct BranchSnapshot {
    std::string name;
    std::string headRevision;
    std::string author;
    std::int64_t createdAtUnixMs{};
};

struct SessionResult {
    bool ok{false};
    std::string code;
    std::string message;
    std::string branch;
    std::string revisionId;
    std::string transactionId;
    std::string target;
    std::string gestureToken;
    std::uint64_t generation{};
    std::string assetId;
    std::string clipId;
    std::string trackId;
    std::string deviceId;
    std::string contentHash;
    std::vector<std::string> assetIds;
    std::vector<std::string> padIds;
    std::optional<std::size_t> assetIndex;
    std::optional<LiveEditChange> liveEditChange;
};

/// A timed value captured by an explicitly armed parameter gesture. Positions
/// are absolute quarter notes; capture remains bounded by the session.
struct GestureAutomationSample {
    double quarterNotes{};
    double value{};
    std::uint64_t sampleFrame{};
};

struct GestureToken {
    std::string value;
    std::uint64_t generation{};
    [[nodiscard]] explicit operator bool() const noexcept { return !value.empty(); }
};

enum class SessionEventKind {
    projectOpened,
    branchChanged,
    revisionCommitted,
    gestureBegan,
    gestureChanged,
    gestureEnded,
    gestureCancelled,
    requestFailed,
};

struct SessionEvent {
    SessionEventKind kind{SessionEventKind::revisionCommitted};
    std::string clientId;
    std::string branch;
    std::string revisionId;
    std::string transactionId;
    std::string target;
    std::uint64_t generation{};
    std::string code;
    std::string message;
};

using SessionObserver = std::function<void(const SessionEvent&)>;
using SubscriptionId = std::uint64_t;
class LiveSink;
class LiveInspector;

/// Session delegates long observations to an injected provider; it must return
/// promptly with a completed result or a task-id response, never block dispatch
/// on an offline render. The provider owns cancellation/progress of its jobs.
class ObservationProvider {
public:
    virtual ~ObservationProvider() = default;
    [[nodiscard]] virtual nlohmann::json submit(std::string_view method,
                                                const nlohmann::json& params,
                                                const Project& immutableSnapshot,
                                                const std::filesystem::path& projectRoot,
                                                const ClientContext& client) = 0;
    /// Group-aware provider seam. The default fails closed for providers that
    /// have not implemented multi-snapshot comparison.
    [[nodiscard]] virtual nlohmann::json submitGroup(
        std::string_view method, const nlohmann::json& params,
        std::span<const Project> immutableSnapshots,
        const std::filesystem::path& projectRoot,
        const ClientContext& client);
    /// Trusted host-only accessor for a completed compare audition group.
    [[nodiscard]] virtual std::expected<std::shared_ptr<const AuditionGroup>, ObservationAccessError>
    auditionGroup(std::string_view jobId, const ClientContext& client,
                  const std::filesystem::path& projectRoot) const;
    /// Terminal host lifecycle hook; ordinary disconnects must not revoke jobs.
    virtual void revokeClient(std::string_view clientId);
};

struct SessionOptions {
    std::shared_ptr<ObservationProvider> observations;
    LiveSink* live{}; // non-owning; must outlive Session
    LiveInspector* liveInspector{}; // optional, non-owning; must outlive Session
    /// Optional compiler hook for test/integration injection. Returning an error
    /// rejects candidate before any staged or durable state changes; absent uses Engine::compile.
    std::function<std::optional<std::string>(const Project&)> compileCandidate;
    /// Host handoff controls. Preferences are honored only by open() when both
    /// project ID and existing branch match; deferred publication never changes history.
    bool deferInitialLivePublication{false};
    std::string preferredBranch;
    std::string preferredProjectId;
    /// Host-only staged-transaction resource policy. The clock defaults to
    /// steady_clock; injectable time is for deterministic tests and trusted
    /// embedding integrations, never transport input.
    std::function<std::chrono::steady_clock::time_point()> transactionClock;
    std::chrono::steady_clock::duration stagedTransactionIdleTtl{std::chrono::minutes(30)};
    std::size_t maxStagedTransactionsPerClient{32};
    std::size_t maxStagedTransactions{256};
};


/// Single serialized control service. Create/open and all methods must run on
/// the owning control thread; transport adapters enqueue requests onto it.
class Session final {
public:
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) noexcept;
    Session& operator=(Session&&) noexcept;
    ~Session();

    [[nodiscard]] static std::unique_ptr<Session> createNew(
        const std::filesystem::path& root, Project initialProject,
        SessionOptions options = {});
    [[nodiscard]] static std::unique_ptr<Session> createDemo(
        const std::filesystem::path& root, SessionOptions options = {});
    /// Reopen a durable repository at root; no project JSON is independently written.
    [[nodiscard]] static std::unique_ptr<Session> open(
        const std::filesystem::path& root, SessionOptions options = {});

    /// Versioned JSON-RPC 2.0 method subset; transport framing/authentication are outside Session.
    [[nodiscard]] nlohmann::json dispatch(const nlohmann::json& request,
                                          const ClientContext& client);

    /// Immutable-at-call-time value snapshot; no mutable reference into Session escapes.
    [[nodiscard]] Project snapshot(const ClientContext& client,
                                  std::string_view branch = {},
                                  std::string_view revision = {}) const;
    [[nodiscard]] std::string snapshotJson(const ClientContext& client,
                                           std::string_view branch = {},
                                           std::string_view revision = {}) const;
    [[nodiscard]] SessionState state(const ClientContext& client) const;
    [[nodiscard]] std::filesystem::path projectRoot() const;
    [[nodiscard]] std::filesystem::path assetRoot() const;
    /// Publish the active branch's current head after a trusted host handoff.
    /// This is an owner-thread C++ operation, not a JSON-RPC method.
    [[nodiscard]] SessionResult activateDeferredLivePublication(const ClientContext& client);
    /// True when the optional typed Live inspector is installed for this Session.
    [[nodiscard]] bool hasLiveTapInspector() const noexcept;
    /// Host-only typed accessor; untrusted callers receive a FORBIDDEN error.
    [[nodiscard]] std::expected<std::shared_ptr<const AuditionGroup>, ObservationAccessError>
    auditionGroup(std::string_view jobId, const ClientContext& client) const;
    [[nodiscard]] std::vector<BranchSnapshot> branches(const ClientContext& client) const;
    [[nodiscard]] nlohmann::json diff(const ClientContext& client, std::string_view branch,
                                      std::string_view baseRevision,
                                      std::string_view candidateRevision,
                                      std::size_t offset = 0, std::size_t limit = 100) const;
    [[nodiscard]] std::vector<AssetStatus> assetStatuses(
        const ClientContext& client, std::string_view branch = {},
        std::string_view revision = {}) const;
    [[nodiscard]] bool canUndo(const ClientContext& client, std::string_view branch = {}) const;
    [[nodiscard]] bool canRedo(const ClientContext& client, std::string_view branch = {}) const;
    /// Trusted Studio-only transient lease used by timeline object drags.
    /// A note lease pins selected note IDs and their parent clip mapping;
    /// track IDs protect mixer faders and automation IDs protect a whole lane.
    [[nodiscard]] std::pair<std::string, SessionResult> beginTimelineObjectLease(
        const ClientContext& client, std::string_view branch, std::string_view expectedHead,
        const std::vector<std::string>& clipIds,
        std::string_view noteClipId = {}, std::string_view notePatternId = {},
        const std::vector<std::string>& noteIds = {},
        const std::vector<std::string>& trackIds = {},
        const std::vector<std::string>& automationIds = {});
    [[nodiscard]] SessionResult endTimelineObjectLease(
        const ClientContext& client, std::string_view token);

    /// Owner-thread commit of a privately prepared and validated offline freeze.
    /// The prepared record pins its branch/head, project root and dependency hash.
    [[nodiscard]] SessionResult commitTrackFreeze(
        const ClientContext& client, PreparedTrackFreeze&& prepared);
    /// Owner-thread commit of an opaque, verified offline Faust print. The
    /// expected head must equal the prepared snapshot; only non-main trial
    /// branches are eligible. Replaces exactly the selected clip's asset.
    [[nodiscard]] SessionResult commitFaustTrial(
        const ClientContext& client, PreparedFaustTrial&& prepared,
        std::string_view expectedHead);
    /// Explicitly applies a chosen reference proposal as an ordinary mastering
    /// device.create operation on targetTrackId, at the same prepared head.
    [[nodiscard]] SessionResult applyReferenceTrial(
        const ClientContext& client, PreparedReferenceTrial&& prepared,
        std::string_view candidateClipId, std::string_view targetTrackId,
        std::string_view expectedHead);
    /// Explicitly restore the editable source. Only the current-track freeze
    /// binding and its now-unreferenced manifest entry are removed; old files
    /// and historical snapshots are never deleted.
    [[nodiscard]] SessionResult unfreezeTrack(
        const ClientContext& client, std::string_view branch,
        std::string_view expectedHead, std::string_view trackId,
        std::string label = "Unfreeze track");
    /// Trusted local filesystem operations; no source path is exposed in dispatch().
    [[nodiscard]] SessionResult importAudioClip(const ClientContext& client,
                                                const AudioClipImportRequest& request);
    [[nodiscard]] SessionResult instantiateBuiltInKit(const ClientContext& client,
                                                      const BuiltInKitRequest& request);
    [[nodiscard]] SessionResult importSamplerPad(const ClientContext& client,
                                                 const SamplerPadImportRequest& request);
    [[nodiscard]] SessionResult importWavetableAsset(const ClientContext& client,
                                                      const WavetableImportRequest& request);
    [[nodiscard]] SessionResult relinkAssetSource(const ClientContext& client,
                                                  const AssetRelinkRequest& request);
    [[nodiscard]] SessionResult replaceAsset(const ClientContext& client,
                                             const AssetReplacementRequest& request);

    /// Trusted Studio-only recovery from the project's private audio take store.
    /// Listing is path-free; acceptance/discard identity must match current state.
    [[nodiscard]] AudioTakeListResult listRecoverableAudioTakes(
        const ClientContext& client, std::string_view branch = {}) const;
    [[nodiscard]] SessionResult discardAudioTake(
        const ClientContext& client, const AudioTakeDiscard& request);
    [[nodiscard]] SessionResult acceptAudioTake(
        const ClientContext& client, const AudioTakeAcceptance& request);

    /// ElasticEdit owns these definitions and implementations.
    [[nodiscard]] SessionResult commitElasticEdit(
        const ClientContext& client, const PreparedElasticEdit& request);
    [[nodiscard]] SessionResult restoreElasticSource(
        const ClientContext& client, const RestoreElasticEditRequest& request);
    /// Selects the trusted Studio view branch; it does not change any repository head.
    [[nodiscard]] SessionResult selectBranch(std::string_view branch,
                                             const ClientContext& client);
    /// Commits are durable immediately; save() reports the current durable head.
    [[nodiscard]] SessionResult save(const ClientContext& client);

    /// Confirmed trusted Save As copies verified history/assets and switches the writer.
    [[nodiscard]] SessionResult saveAs(const std::filesystem::path& destination,
                                      const ClientContext& client,
                                      bool confirmed = false);
    /// Undo/redo append reverse/forward commits; published history is never removed.
    [[nodiscard]] SessionResult undo(const ClientContext& client,
                                    std::string_view branch = {});
    [[nodiscard]] SessionResult redo(const ClientContext& client,
                                    std::string_view branch = {});

    /// Gesture begin claims a target generation immediately. Previews are live-only;
    /// end rebases over unrelated commits and writes one transaction when non-no-op.
    /// An optional lane enables bounded timed automation capture without changing
    /// the parameter's immutable base value.
    [[nodiscard]] std::pair<GestureToken, SessionResult> beginGesture(
        const ClientContext& client, std::string_view branch,
        const ParameterAddress& target, double initialValue,
        std::string_view automationLaneId = {},
        std::optional<double> automationAtQuarterNotes = std::nullopt,
        std::uint32_t automationSampleRate = 0);
    [[nodiscard]] SessionResult changeGesture(const ClientContext& client,
                                              std::string_view token, double value,
                                              std::optional<double> automationAtQuarterNotes = std::nullopt);
    [[nodiscard]] SessionResult cancelGesture(const ClientContext& client,
                                              std::string_view token);
    [[nodiscard]] SessionResult endGesture(const ClientContext& client,
                                           std::string_view token,
                                           std::string label = "Manual parameter gesture",
                                           std::optional<double> automationAtQuarterNotes = std::nullopt);

    [[nodiscard]] SubscriptionId subscribe(SessionObserver observer);
    void unsubscribe(SubscriptionId id);
    /// A reconnectable transport disconnect clears transient gestures, leases, and
    /// taps without changing bounded idempotency replay or staged transactions.
    [[nodiscard]] SessionResult disconnectClient(std::string_view clientId);
    /// Terminal anonymous disconnect: discard ephemeral staged/replay/provider state
    /// without retaining a revoked-client tombstone.
    [[nodiscard]] SessionResult discardClient(std::string_view clientId);
    /// Explicit release retires active replay entries and clears transient controls;
    /// already-retired keys remain protected from accidental duplicate execution.
    [[nodiscard]] SessionResult releaseClient(std::string_view clientId);
    /// Terminal host grant lifecycle; removes staged/transient state, purges replay,
    /// revokes provider jobs, and keeps a tombstone against queued stale dispatches.
    [[nodiscard]] SessionResult revokeClient(std::string_view clientId);

private:
    struct Impl;
    explicit Session(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
