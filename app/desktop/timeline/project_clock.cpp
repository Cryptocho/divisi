#include "project_clock.hpp"

#include <QJsonArray>
#include <QJsonValue>
#include <QVariant>

#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>

namespace divisi::desktop {
namespace {

bool signedInteger(const QJsonValue& value, std::int64_t& result) {
    if (!value.isDouble()) return false;
    const double number = value.toDouble();
    if (!std::isfinite(number) || std::trunc(number) != number ||
        number < static_cast<double>(std::numeric_limits<std::int64_t>::min()) ||
        number >= -static_cast<double>(std::numeric_limits<std::int64_t>::min())) return false;
    result = static_cast<std::int64_t>(number);
    return true;
}

bool positiveInteger(const QJsonValue& value, std::uint64_t& result) {
    if (!value.isDouble()) return false;
    const double number = value.toDouble();
    if (!std::isfinite(number) || std::trunc(number) != number || number <= 0.0 ||
        static_cast<long double>(number) >= std::ldexp(1.0L, 64)) return false;
    result = static_cast<std::uint64_t>(number);
    return result != 0;
}

bool musicalTimeFromJson(const QJsonValue& value, divisi::MusicalTime& result) {
    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        std::int64_t numerator = 0;
        std::uint64_t denominator = 0;
        if (!signedInteger(object.value(QStringLiteral("numerator")), numerator) ||
            !positiveInteger(object.value(QStringLiteral("denominator")), denominator) ||
            denominator > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return false;
        result = divisi::MusicalTime{numerator, static_cast<std::int64_t>(denominator)};
        return true;
    }
    if (!value.isDouble()) return false;
    const double qn = value.toDouble();
    if (!std::isfinite(qn)) return false;
    constexpr std::int64_t denominator = 1'000'000'000;
    const long double scaled = static_cast<long double>(qn) * denominator;
    if (scaled < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
        scaled > static_cast<long double>(std::numeric_limits<std::int64_t>::max())) return false;
    result = divisi::MusicalTime{static_cast<std::int64_t>(std::llround(scaled)), denominator};
    return true;
}

bool readSampleRate(const QJsonObject& project, std::uint32_t& rate) {
    const QJsonValue value = project.value(QStringLiteral("sample_rate"));
    if (value.isUndefined()) {
        rate = 48'000;
        return true;
    }
    std::uint64_t parsed = 0;
    if (!positiveInteger(value, parsed) || parsed > std::numeric_limits<std::uint32_t>::max()) return false;
    rate = static_cast<std::uint32_t>(parsed);
    return true;
}

bool readMaps(const QJsonObject& source, divisi::Project& project) {
    const QJsonValue tempoValue = source.value(QStringLiteral("tempo_map"));
    if (!tempoValue.isUndefined()) {
        if (!tempoValue.isArray()) return false;
        const QJsonArray values = tempoValue.toArray();
        if (values.isEmpty()) return false;
        std::vector<divisi::TempoPoint> points;
        points.reserve(static_cast<std::size_t>(values.size()));
        for (const QJsonValue& value : values) {
            if (!value.isObject()) return false;
            const QJsonObject object = value.toObject();
            divisi::MusicalTime at;
            const QJsonValue bpmValue = object.value(QStringLiteral("bpm"));
            if (!musicalTimeFromJson(object.value(QStringLiteral("at")), at) || !bpmValue.isDouble()) return false;
            const double bpm = bpmValue.toDouble();
            if (!std::isfinite(bpm) || bpm <= 0.0) return false;
            points.push_back({at, bpm, {}});
        }
        project.tempoMap = std::move(points);
    }

    const QJsonValue meterValue = source.value(QStringLiteral("time_signature_map"));
    if (!meterValue.isUndefined()) {
        if (!meterValue.isArray()) return false;
        const QJsonArray values = meterValue.toArray();
        if (values.isEmpty()) return false;
        std::vector<divisi::TimeSignaturePoint> points;
        points.reserve(static_cast<std::size_t>(values.size()));
        for (const QJsonValue& value : values) {
            if (!value.isObject()) return false;
            const QJsonObject object = value.toObject();
            divisi::MusicalTime at;
            std::uint64_t numerator = 0;
            std::uint64_t denominator = 0;
            if (!musicalTimeFromJson(object.value(QStringLiteral("at")), at) ||
                !positiveInteger(object.value(QStringLiteral("numerator")), numerator) ||
                !positiveInteger(object.value(QStringLiteral("denominator")), denominator) ||
                numerator > std::numeric_limits<std::uint16_t>::max() ||
                denominator > std::numeric_limits<std::uint16_t>::max()) return false;
            points.push_back({at, static_cast<std::uint16_t>(numerator),
                              static_cast<std::uint16_t>(denominator), {}});
        }
        project.timeSignatureMap = std::move(points);
    }
    return true;
}

bool variantTime(const QVariant& value, divisi::MusicalTime& result) {
    if (value.canConvert<QVariantMap>()) {
        const QVariantMap object = value.toMap();
        bool numeratorOk = false;
        bool denominatorOk = false;
        const qlonglong numerator = object.value(QStringLiteral("numerator")).toLongLong(&numeratorOk);
        const qlonglong denominator = object.value(QStringLiteral("denominator")).toLongLong(&denominatorOk);
        if (!numeratorOk || !denominatorOk || denominator <= 0) return false;
        result = divisi::MusicalTime{numerator, denominator};
        return true;
    }
    bool ok = false;
    const double qn = value.toDouble(&ok);
    if (!ok || !std::isfinite(qn)) return false;
    constexpr std::int64_t denominator = 1'000'000'000;
    const long double scaled = static_cast<long double>(qn) * denominator;
    if (scaled < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
        scaled > static_cast<long double>(std::numeric_limits<std::int64_t>::max())) return false;
    result = divisi::MusicalTime{static_cast<std::int64_t>(std::llround(scaled)), denominator};
    return true;
}

bool unsignedFrame(const QVariant& value, std::uint64_t& result) {
    if (value.metaType().id() == QMetaType::Double) {
        bool ok = false;
        const double number = value.toDouble(&ok);
        if (!ok || !std::isfinite(number) || number < 0.0 || std::trunc(number) != number ||
            static_cast<long double>(number) > static_cast<long double>(std::numeric_limits<std::uint64_t>::max())) return false;
        result = static_cast<std::uint64_t>(number);
        return true;
    }
    bool ok = false;
    const qulonglong number = value.toULongLong(&ok);
    if (!ok) return false;
    result = static_cast<std::uint64_t>(number);
    return true;
}

} // namespace

std::optional<divisi::TimelineClock> clockFromJson(const QJsonObject& source, std::uint32_t rate) {
    try {
        const bool realProject = source.contains(QStringLiteral("schema_version"));
        if (realProject &&
            (!source.contains(QStringLiteral("sample_rate")) ||
             !source.contains(QStringLiteral("tempo_map")) ||
             !source.contains(QStringLiteral("time_signature_map")))) return std::nullopt;
        divisi::Project project;
        if (!readSampleRate(source, project.sampleRate) || !readMaps(source, project)) return std::nullopt;
        return divisi::TimelineClock(project, rate);
    } catch (...) {
        return std::nullopt;
    }
}

ProjectMusicTime::ProjectMusicTime(QObject* parent) : QObject(parent) {}

void ProjectMusicTime::setProject(QJsonObject project) {
    project_ = std::move(project);
    clocks_.clear();
    std::uint32_t rate = 0;
    if (readSampleRate(project_, rate))
        clocks_.emplace(rate, clockFromJson(project_));
}

const divisi::TimelineClock* ProjectMusicTime::clockForRate(int sampleRate) const {
    if (sampleRate < 0) return nullptr;
    std::uint32_t projectRate = 0;
    if (!readSampleRate(project_, projectRate)) return nullptr;
    const std::uint32_t effectiveRate = sampleRate == 0 ? projectRate : static_cast<std::uint32_t>(sampleRate);
    auto found = clocks_.find(effectiveRate);
    if (found == clocks_.end())
        found = clocks_.emplace(effectiveRate, clockFromJson(project_, effectiveRate)).first;
    return found->second ? &*found->second : nullptr;
}

QVariantMap ProjectMusicTime::positionAt(double quarterNotes) const {
    const auto invalid = [] { return QVariantMap{{QStringLiteral("valid"), false}}; };
    if (!std::isfinite(quarterNotes)) return invalid();
    const auto* clock = clockForRate(0);
    if (!clock) return invalid();
    try {
        const auto position = clock->bar_at_qn(static_cast<long double>(quarterNotes));
        return {
            {QStringLiteral("valid"), true},
            {QStringLiteral("bar"), QVariant::fromValue<qulonglong>(position.bar)},
            {QStringLiteral("beat"), static_cast<int>(position.beat)},
            {QStringLiteral("fraction"), static_cast<double>(position.fraction)},
            {QStringLiteral("barStart"), static_cast<double>(position.barStart)},
            {QStringLiteral("barEnd"), static_cast<double>(position.barEnd)},
            {QStringLiteral("numerator"), static_cast<int>(position.numerator)},
            {QStringLiteral("denominator"), static_cast<int>(position.denominator)},
            {QStringLiteral("bpm"), clock->bpm_at_qn(static_cast<long double>(quarterNotes))},
        };
    } catch (...) {
        return invalid();
    }
}

double ProjectMusicTime::quarterNotesAtBar(double oneBasedBar) const {
    if (!std::isfinite(oneBasedBar)) return -1.0;
    const auto* clock = clockForRate(0);
    if (!clock) return -1.0;
    try {
        const long double qn = clock->qn_at_bar(static_cast<long double>(oneBasedBar));
        return std::isfinite(qn) ? static_cast<double>(qn) : -1.0;
    } catch (...) {
        return -1.0;
    }
}

QString ProjectMusicTime::frameAtQuarterNotes(double quarterNotes, int sampleRate) const {
    if (!std::isfinite(quarterNotes)) return {};
    const auto* clock = clockForRate(sampleRate);
    if (!clock) return {};
    try {
        return QString::number(static_cast<qulonglong>(clock->frame_at_qn(static_cast<long double>(quarterNotes))));
    } catch (...) {
        return {};
    }
}

double ProjectMusicTime::quarterNotesAtFrame(const QString& frame, int sampleRate) const {
    if (frame.isEmpty()) return -1.0;
    for (const QChar ch : frame) if (ch < QLatin1Char('0') || ch > QLatin1Char('9')) return -1.0;
    bool ok = false;
    const qulonglong parsed = frame.toULongLong(&ok, 10);
    if (!ok) return -1.0;
    const auto* clock = clockForRate(sampleRate);
    if (!clock) return -1.0;
    const long double qn = clock->at_frame(static_cast<std::uint64_t>(parsed)).qn;
    const double result = static_cast<double>(qn);
    return std::isfinite(result) ? result : -1.0;
}

QVariantMap ProjectMusicTime::clipRange(const QVariant& clip) const {
    const auto invalid = [] { return QVariantMap{{QStringLiteral("valid"), false}}; };
    try {
        QVariantMap object = clip.toMap();
        if (object.isEmpty()) {
            const QJsonObject json = clip.value<QJsonObject>();
            for (auto it = json.begin(); it != json.end(); ++it)
                object.insert(it.key(), it.value().toVariant());
        }
        if (object.isEmpty()) return invalid();
        const auto* clock = clockForRate(0);
        if (!clock) return invalid();
        const QString timebase = object.value(QStringLiteral("timebase")).toString();
        long double start = 0.0L;
        long double end = 0.0L;
        if (timebase == QStringLiteral("absolute")) {
            std::uint64_t anchor = 0;
            std::uint64_t duration = 0;
            if (!unsignedFrame(object.value(QStringLiteral("absolute_frame_anchor")), anchor) ||
                !unsignedFrame(object.value(QStringLiteral("absolute_duration_frames")), duration) ||
                duration == 0 || duration > std::numeric_limits<std::uint64_t>::max() - anchor)
                return invalid();
            const auto startTime = clock->time_at_frame(anchor);
            const auto endTime = clock->time_at_frame(anchor + duration);
            if (!startTime || !endTime) return invalid();
            start = static_cast<long double>(startTime->quarterNotes());
            end = static_cast<long double>(endTime->quarterNotes());
        } else {
            divisi::MusicalTime musicalStart;
            divisi::MusicalTime musicalLength;
            if (!variantTime(object.value(QStringLiteral("start")), musicalStart) ||
                !variantTime(object.value(QStringLiteral("length")), musicalLength)) return invalid();
            start = static_cast<long double>(musicalStart.quarterNotes());
            end = start + static_cast<long double>(musicalLength.quarterNotes());
        }
        if (!std::isfinite(start) || !std::isfinite(end) || start < 0.0L || end <= start)
            return invalid();
        return {{QStringLiteral("valid"), true},
                {QStringLiteral("start"), static_cast<double>(start)},
                {QStringLiteral("end"), static_cast<double>(end)}};
    } catch (...) {
        return invalid();
    }
}

} // namespace divisi::desktop
