#pragma once

#include <QJsonObject>
#include <QString>

#include <divisi/live.hpp>
#include <divisi/session.hpp>

#include <cstdint>
#include <memory>
#include <string>

namespace divisi::desktop {

/// Current worker-owned services and lifecycle guards. This value is refreshed by
/// the Studio worker before dispatch/tick; it is never read from an audio callback.
struct AudioWorkspaceHostContext {
    Session* session{};
    LiveRuntime* live{};
    ClientContext client{ClientContext::trustedStudio()};
    std::uint64_t epoch{};
    /// Opaque identity for this open Session; must not be a path or user-facing data.
    std::string sessionIdentity;
    bool audioAvailable{false};
    bool activeMidiTake{false};
    bool gestureActive{false};
    bool auditionOrBlind{false};
    bool transportPending{false};
    bool replacingOrShuttingDown{false};
};

struct AudioWorkspaceResult {
    bool accepted{false};
    bool projectChanged{false};
    bool userVisibleChanged{false};
    QString error;
};

/// Synchronous owner-thread orchestration for private Studio audio controls.
/// Only the bake preparation thread is concurrent; it receives an immutable Project,
/// managed root and typed request, and never sees Session, LiveRuntime or Qt objects.
class AudioWorkspace final {
public:
    AudioWorkspace();
    ~AudioWorkspace();
    AudioWorkspace(const AudioWorkspace&) = delete;
    AudioWorkspace& operator=(const AudioWorkspace&) = delete;
    AudioWorkspace(AudioWorkspace&&) = delete;
    AudioWorkspace& operator=(AudioWorkspace&&) = delete;

    /// Attach after a Session/LiveRuntime is mounted. This performs one path-free
    /// take recovery listing, but never enumerates or opens audio inputs.
    void attach(AudioWorkspaceHostContext host);
    /// Replaces the mounted project state, draining/cancelling work before reset.
    void reset(AudioWorkspaceHostContext host);
    /// Refresh lifecycle guards from the Studio worker. Identity changes reset stale
    /// status and prevent any prepared edit from being published.
    void updateHostContext(AudioWorkspaceHostContext host);

    /// Trusted local Studio actions only; no RPC, gateway or script entry point.
    [[nodiscard]] AudioWorkspaceResult dispatch(const QString& action,
                                                const QJsonObject& options);
    /// Poll capture and async bake completion on the Session owner thread.
    [[nodiscard]] AudioWorkspaceResult tick();
    /// Terminal hook: interrupt/drain capture and cancel/join bake before shutdown.
    void close();

    [[nodiscard]] QJsonObject audioRecording() const;
    [[nodiscard]] QJsonObject audioBake() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi::desktop
