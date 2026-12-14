#pragma once

#include "audio_workspace.hpp"

#include <QJsonObject>
#include <QString>

#include <memory>

namespace divisi::desktop {

/// Owner-thread orchestration for trusted local track freeze controls. Only the
/// immutable snapshot render runs concurrently; Session and LiveRuntime remain
/// on the Studio worker thread.
class TrackFreezeWorkspace final {
public:
    TrackFreezeWorkspace();
    ~TrackFreezeWorkspace();
    TrackFreezeWorkspace(const TrackFreezeWorkspace&) = delete;
    TrackFreezeWorkspace& operator=(const TrackFreezeWorkspace&) = delete;
    TrackFreezeWorkspace(TrackFreezeWorkspace&&) = delete;
    TrackFreezeWorkspace& operator=(TrackFreezeWorkspace&&) = delete;

    /// Attach after a Session/LiveRuntime is mounted. The first attach pins the
    /// calling Studio worker as the only thread allowed to use this instance.
    void attach(AudioWorkspaceHostContext host);
    /// Cancel and drain any prior task before replacing the mounted session.
    void reset(AudioWorkspaceHostContext host);
    /// Refresh lifecycle guards; changed mount identity resets stale work.
    void updateHostContext(AudioWorkspaceHostContext host);

    /// Trusted local Studio actions only: freeze, unfreeze, or cancel.
    [[nodiscard]] AudioWorkspaceResult dispatch(const QString& action,
                                                const QJsonObject& options);
    /// Poll and, only on the owning Studio worker, commit a prepared freeze.
    [[nodiscard]] AudioWorkspaceResult tick();
    /// Cancel/join background preparation and discard any uncommitted artifact.
    void close();

    /// UI projection. A negative progress value means indeterminate.
    [[nodiscard]] QJsonObject trackFreeze() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi::desktop
