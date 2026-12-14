#pragma once

#include <divisi/timeline_clock.hpp>

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVariant>
#include <QVariantMap>

#include <cstdint>
#include <map>
#include <optional>

namespace divisi::desktop {

/// Parse only the project sample rate and musical maps into an immutable clock.
/// Missing maps are tolerated for synthetic Qt fixtures; malformed maps fail closed.
[[nodiscard]] std::optional<divisi::TimelineClock> clockFromJson(
    const QJsonObject& project, std::uint32_t rate = 0);

/// Cached Qt/QML adapter for project musical time. The immutable project map is
/// replaced only when Studio publishes a new project snapshot, never per paint.
class ProjectMusicTime final : public QObject {
    Q_OBJECT
public:
    explicit ProjectMusicTime(QObject* parent = nullptr);

    void setProject(QJsonObject project);

    Q_INVOKABLE QVariantMap positionAt(double quarterNotes) const;
    Q_INVOKABLE double quarterNotesAtBar(double oneBasedBar) const;
    Q_INVOKABLE QString frameAtQuarterNotes(double quarterNotes, int sampleRate = 0) const;
    Q_INVOKABLE double quarterNotesAtFrame(const QString& frame, int sampleRate = 0) const;
    Q_INVOKABLE QVariantMap clipRange(const QVariant& clip) const;

private:
    [[nodiscard]] const divisi::TimelineClock* clockForRate(int sampleRate) const;

    QJsonObject project_;
    mutable std::map<std::uint32_t, std::optional<divisi::TimelineClock>> clocks_;
};

} // namespace divisi::desktop
