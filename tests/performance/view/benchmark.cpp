#include "timeline_canvas.hpp"

#include <QCommandLineParser>
#include <QDateTime>
#include <QCryptographicHash>
#include <QFile>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QProcess>
#include <QQuickWindow>
#include <QScreen>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGNode>
#include <QSGRendererInterface>
#include <QSurfaceFormat>
#include <QSysInfo>
#include <QTimer>
#include <QVersionNumber>
#include <QColor>
#include <QDebug>
#include <QDir>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

using divisi::desktop::PianoRollCanvas;
using Clock = std::chrono::steady_clock;

namespace {
constexpr int defaultWidth = 2560;
constexpr int defaultHeight = 1440;
constexpr int defaultNoteCount = 100'000;
constexpr double patternDuration = 25'000.0;
constexpr double noteStep = 0.25;
constexpr double noteLength = 0.125;

QString defaultOutputPath(const QString& filename) {
    const auto outputDir = qEnvironmentVariable("DIVISI_TEST_OUTPUT_DIR");
    if (!outputDir.isEmpty()) {
        if (!QDir::isAbsolutePath(outputDir)) return {};
        return QDir(outputDir).filePath(QStringLiteral("performance/view/") + filename);
    }
    const auto buildDir = qEnvironmentVariable("DIVISI_BUILD_DIR");
    if (!buildDir.isEmpty()) {
        if (!QDir::isAbsolutePath(buildDir)) return {};
        return QDir(buildDir).filePath(QStringLiteral("Testing/divisi/performance/view/") + filename);
    }
    return QDir(QCoreApplication::applicationDirPath()).filePath(filename);
}

qint64 nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

QJsonObject rational(int numerator, int denominator = 1) {
    return {{QStringLiteral("numerator"), numerator}, {QStringLiteral("denominator"), denominator}};
}

QJsonObject makeProject(int noteCount) {
    QJsonArray notes;
    for (int index = 0; index < noteCount; ++index) {
        notes.append(QJsonObject{
            {QStringLiteral("id"), QStringLiteral("bench.note.%1").arg(index, 6, 10, QLatin1Char('0'))},
            {QStringLiteral("start"), rational(index, 4)},
            {QStringLiteral("length"), rational(1, 8)},
            {QStringLiteral("pitch"), 48 + (index % 25)},
            {QStringLiteral("velocity"), 0.2 + 0.8 * (index % 100) / 99.0},
        });
    }
    const QJsonObject track{
        {QStringLiteral("id"), QStringLiteral("bench.track")},
        {QStringLiteral("name"), QStringLiteral("Deterministic 100k-note benchmark")},
        {QStringLiteral("kind"), QStringLiteral("instrument")},
        {QStringLiteral("order"), 0},
        {QStringLiteral("color"), QStringLiteral("#65a8df")},
    };
    const QJsonObject pattern{
        {QStringLiteral("id"), QStringLiteral("bench.pattern")},
        {QStringLiteral("name"), QStringLiteral("100,000 deterministic notes")},
        {QStringLiteral("loop_duration"), rational(noteCount, 4)},
        {QStringLiteral("notes"), notes},
    };
    const QJsonObject clip{
        {QStringLiteral("id"), QStringLiteral("bench.clip")},
        {QStringLiteral("track_id"), QStringLiteral("bench.track")},
        {QStringLiteral("pattern_id"), QStringLiteral("bench.pattern")},
        {QStringLiteral("start"), rational(0)},
        {QStringLiteral("length"), rational(noteCount, 4)},
        {QStringLiteral("source_offset"), rational(0)},
        {QStringLiteral("transpose"), 0},
        {QStringLiteral("gain"), 1.0},
        {QStringLiteral("loop"), false},
    };
    return {
        {QStringLiteral("id"), QStringLiteral("bench.project")},
        {QStringLiteral("name"), QStringLiteral("Deterministic Timeline View Benchmark")},
        {QStringLiteral("tracks"), QJsonArray{track}},
        {QStringLiteral("patterns"), QJsonArray{pattern}},
        {QStringLiteral("clips"), QJsonArray{clip}},
        {QStringLiteral("time_signature_map"), QJsonArray{QJsonObject{
             {QStringLiteral("at"), rational(0)},
             {QStringLiteral("numerator"), 4},
             {QStringLiteral("denominator"), 4},
        }}},
    };
}

QString graphicsApiName(QSGRendererInterface::GraphicsApi api) {
    switch (api) {
    case QSGRendererInterface::OpenGL: return QStringLiteral("OpenGL");
    case QSGRendererInterface::Vulkan: return QStringLiteral("Vulkan");
    case QSGRendererInterface::Software: return QStringLiteral("Software");
    case QSGRendererInterface::Direct3D11: return QStringLiteral("Direct3D11");
    case QSGRendererInterface::Metal: return QStringLiteral("Metal");
    case QSGRendererInterface::OpenVG: return QStringLiteral("OpenVG");
    case QSGRendererInterface::Unknown: return QStringLiteral("Unknown");
    default: return QStringLiteral("Unknown");
    }
    return QStringLiteral("Unknown");
}

QString glString(QOpenGLFunctions* functions, GLenum name) {
    if (!functions) return {};
    const auto* value = functions->glGetString(name);
    return value ? QString::fromLatin1(reinterpret_cast<const char*>(value)) : QString{};
}

QString cpuModel() {
    QFile cpuInfo(QStringLiteral("/proc/cpuinfo"));
    if (!cpuInfo.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    const auto lines = QString::fromUtf8(cpuInfo.readAll()).split(QLatin1Char('\n'));
    for (const auto& line : lines) {
        const auto separator = line.indexOf(QLatin1Char(':'));
        if (separator < 0) continue;
        const auto key = line.left(separator).trimmed();
        if (key == QStringLiteral("model name") || key == QStringLiteral("Hardware"))
            return line.mid(separator + 1).trimmed();
    }
    return {};
}

QJsonObject distribution(const std::vector<double>& samples) {
    if (samples.empty()) return {{QStringLiteral("sample_count"), 0}};
    auto sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    const auto percentile = [&sorted](double p) {
        const auto index = static_cast<std::size_t>(std::ceil(p * sorted.size())) - 1;
        return sorted[std::min(index, sorted.size() - 1)];
    };
    double sum = 0.0;
    for (const auto value : samples) sum += value;
    return {
        {QStringLiteral("sample_count"), static_cast<qint64>(samples.size())},
        {QStringLiteral("mean_ms"), sum / samples.size()},
        {QStringLiteral("p50_ms"), percentile(0.50)},
        {QStringLiteral("p95_ms"), percentile(0.95)},
        {QStringLiteral("p99_ms"), percentile(0.99)},
        {QStringLiteral("max_ms"), sorted.back()},
    };
}

struct FixtureNotes {
    std::vector<double> starts;
    std::vector<double> prefixEnds;
    std::vector<int> pitches;

    explicit FixtureNotes(int count) {
        starts.reserve(static_cast<std::size_t>(count));
        prefixEnds.reserve(static_cast<std::size_t>(count));
        pitches.reserve(static_cast<std::size_t>(count));
        double prefix = -std::numeric_limits<double>::infinity();
        for (int index = 0; index < count; ++index) {
            const double start = index * noteStep;
            starts.push_back(start);
            prefix = std::max(prefix, start + noteLength);
            prefixEnds.push_back(prefix);
            pitches.push_back(48 + index % 25);
        }
    }

    int visibleCount(double visibleStart, double visibleEnd, int minPitch, int topPitch) const {
        const auto first = std::upper_bound(prefixEnds.cbegin(), prefixEnds.cend(), visibleStart);
        const auto last = std::lower_bound(starts.cbegin(), starts.cend(), visibleEnd);
        const auto beginIndex = static_cast<std::size_t>(std::distance(prefixEnds.cbegin(), first));
        const auto endIndex = static_cast<std::size_t>(std::distance(starts.cbegin(), last));
        int count = 0;
        for (auto index = beginIndex; index < endIndex; ++index) {
            if (pitches[index] >= minPitch && pitches[index] <= topPitch) ++count;
        }
        return count;
    }
};

class FrameStats final {
public:
    void begin() {
        std::lock_guard lock(mutex_);
        measurementBeginNs_ = nowNs();
        measurementEndNs_ = 0;
        frameIntervalsMs_.clear();
        inputToSwapMs_.clear();
        collecting_ = true;
        lastSwapNs_ = 0;
        inputCount_ = 0;
        coalescedInputCount_ = 0;
        frameCount_ = 0;
        visibleSamples_ = 0;
        visibleMismatchCount_ = 0;
        minMismatchNoteDelta_ = std::numeric_limits<int>::max();
        maxMismatchNoteDelta_ = std::numeric_limits<int>::lowest();
        firstMismatch_ = {};
        minVisibleNotes_ = std::numeric_limits<int>::max();
        maxVisibleNotes_ = 0;
        minExpectedNotes_ = std::numeric_limits<int>::max();
        maxExpectedNotes_ = 0;
        actualVerticesMin_ = std::numeric_limits<int>::max();
        actualVerticesMax_ = 0;
        lastInputNs_.store(0, std::memory_order_relaxed);
        lastRenderedRevision_.store(0, std::memory_order_relaxed);
        lastPresentedRevision_ = 0;
        lastRenderedInputNs_.store(0, std::memory_order_relaxed);
        lastRenderedNotes_.store(0, std::memory_order_relaxed);
        lastExpectedNotes_.store(0, std::memory_order_relaxed);
        lastContentVertices_.store(0, std::memory_order_relaxed);
        lastVisibleStart_.store(0.0, std::memory_order_relaxed);
        lastVisibleEnd_.store(0.0, std::memory_order_relaxed);
        lastPixelsPerQuarter_.store(0.0, std::memory_order_relaxed);
    }

    void end() {
        std::lock_guard lock(mutex_);
        if (!collecting_) return;
        measurementEndNs_ = nowNs();
        collecting_ = false;
    }

    qint64 measurementElapsedNs() const {
        std::lock_guard lock(mutex_);
        if (measurementBeginNs_ == 0) return 0;
        const qint64 endNs = measurementEndNs_ == 0 ? nowNs() : measurementEndNs_;
        return std::max<qint64>(0, endNs - measurementBeginNs_);
    }

    void inputUpdated() {
        lastInputNs_.store(nowNs(), std::memory_order_relaxed);
        inputCount_.fetch_add(1, std::memory_order_release);
    }

    void reportPaint(int actualNotes, int expectedNotes, int contentVertices,
                     double visibleStart, double visibleEnd, double pixelsPerQuarter) {
        const auto inputRevision = inputCount_.load(std::memory_order_acquire);
        const auto inputTimestamp = lastInputNs_.load(std::memory_order_relaxed);
        lastRenderedNotes_.store(actualNotes, std::memory_order_relaxed);
        lastExpectedNotes_.store(expectedNotes, std::memory_order_relaxed);
        lastContentVertices_.store(contentVertices, std::memory_order_relaxed);
        lastVisibleStart_.store(visibleStart, std::memory_order_relaxed);
        lastVisibleEnd_.store(visibleEnd, std::memory_order_relaxed);
        lastPixelsPerQuarter_.store(pixelsPerQuarter, std::memory_order_relaxed);
        lastRenderedInputNs_.store(inputTimestamp, std::memory_order_relaxed);
        lastRenderedRevision_.store(inputRevision, std::memory_order_release);
    }

    void frameSwapped() {
        const auto timestamp = nowNs();
        const auto renderedRevision = lastRenderedRevision_.load(std::memory_order_acquire);
        const auto renderedInputTimestamp = lastRenderedInputNs_.load(std::memory_order_acquire);
        const auto actualNotes = lastRenderedNotes_.load(std::memory_order_acquire);
        const auto expectedNotes = lastExpectedNotes_.load(std::memory_order_acquire);
        const auto vertices = lastContentVertices_.load(std::memory_order_acquire);
        const auto visibleStart = lastVisibleStart_.load(std::memory_order_acquire);
        const auto visibleEnd = lastVisibleEnd_.load(std::memory_order_acquire);
        const auto pixelsPerQuarter = lastPixelsPerQuarter_.load(std::memory_order_acquire);
        std::lock_guard lock(mutex_);
        if (!collecting_) return;
        if (lastSwapNs_ != 0) frameIntervalsMs_.push_back((timestamp - lastSwapNs_) / 1'000'000.0);
        lastSwapNs_ = timestamp;
        ++frameCount_;
        if (renderedRevision > lastPresentedRevision_) {
            if (renderedInputTimestamp > 0)
                inputToSwapMs_.push_back((timestamp - renderedInputTimestamp) / 1'000'000.0);
            if (renderedRevision - lastPresentedRevision_ > 1)
                coalescedInputCount_ += renderedRevision - lastPresentedRevision_ - 1;
            lastPresentedRevision_ = renderedRevision;
        }
        ++visibleSamples_;
        minVisibleNotes_ = std::min(minVisibleNotes_, actualNotes);
        maxVisibleNotes_ = std::max(maxVisibleNotes_, actualNotes);
        minExpectedNotes_ = std::min(minExpectedNotes_, expectedNotes);
        maxExpectedNotes_ = std::max(maxExpectedNotes_, expectedNotes);
        actualVerticesMin_ = std::min(actualVerticesMin_, vertices);
        actualVerticesMax_ = std::max(actualVerticesMax_, vertices);
        minVisibleStart_ = std::min(minVisibleStart_, visibleStart);
        maxVisibleStart_ = std::max(maxVisibleStart_, visibleStart);
        minVisibleEnd_ = std::min(minVisibleEnd_, visibleEnd);
        maxVisibleEnd_ = std::max(maxVisibleEnd_, visibleEnd);
        minPixelsPerQuarter_ = std::min(minPixelsPerQuarter_, pixelsPerQuarter);
        maxPixelsPerQuarter_ = std::max(maxPixelsPerQuarter_, pixelsPerQuarter);
        const int noteDelta = actualNotes - expectedNotes;
        if (noteDelta != 0) {
            ++visibleMismatchCount_;
            minMismatchNoteDelta_ = std::min(minMismatchNoteDelta_, noteDelta);
            maxMismatchNoteDelta_ = std::max(maxMismatchNoteDelta_, noteDelta);
            if (firstMismatch_.isEmpty()) {
                firstMismatch_ = QJsonObject{
                    {QStringLiteral("actual_notes"), actualNotes},
                    {QStringLiteral("expected_notes"), expectedNotes},
                    {QStringLiteral("content_vertices"), vertices},
                    {QStringLiteral("note_count_delta"), noteDelta},
                    {QStringLiteral("visible_start"), visibleStart},
                    {QStringLiteral("visible_end"), visibleEnd},
                    {QStringLiteral("pixels_per_quarter"), pixelsPerQuarter},
                };
            }
        }
    }

    QJsonObject toJson() const {
        std::lock_guard lock(mutex_);
        const auto inputCount = inputCount_.load(std::memory_order_relaxed);
        const qint64 elapsedNs = measurementBeginNs_ > 0
            ? std::max<qint64>(0, (measurementEndNs_ == 0 ? nowNs() : measurementEndNs_) - measurementBeginNs_)
            : 0;
        return {
            {QStringLiteral("frame_swapped_count"), static_cast<qint64>(frameCount_)},
            {QStringLiteral("measurement_begin_monotonic_ns"), measurementBeginNs_},
            {QStringLiteral("measurement_end_monotonic_ns"), measurementEndNs_},
            {QStringLiteral("measurement_elapsed_seconds"), elapsedNs / 1'000'000'000.0},
            {QStringLiteral("frame_interval_ms"), distribution(frameIntervalsMs_)},
            {QStringLiteral("gui_viewport_update_to_frame_swapped_ms"), distribution(inputToSwapMs_)},
            {QStringLiteral("gui_viewport_update_count"), static_cast<qint64>(inputCount)},
            {QStringLiteral("coalesced_updates_before_swap"), static_cast<qint64>(coalescedInputCount_)},
            {QStringLiteral("visible_note_samples"), static_cast<qint64>(visibleSamples_)},
            {QStringLiteral("actual_visible_notes_min"), visibleSamples_ ? minVisibleNotes_ : 0},
            {QStringLiteral("actual_visible_notes_max"), visibleSamples_ ? maxVisibleNotes_ : 0},
            {QStringLiteral("expected_visible_notes_min"), visibleSamples_ ? minExpectedNotes_ : 0},
            {QStringLiteral("expected_visible_notes_max"), visibleSamples_ ? maxExpectedNotes_ : 0},
            {QStringLiteral("content_vertices_min"), visibleSamples_ ? actualVerticesMin_ : 0},
            {QStringLiteral("content_vertices_max"), visibleSamples_ ? actualVerticesMax_ : 0},
            {QStringLiteral("visible_note_count_mismatch_frames"), static_cast<qint64>(visibleMismatchCount_)},
            {QStringLiteral("visible_note_count_mismatch_delta_min"),
             visibleMismatchCount_ ? minMismatchNoteDelta_ : 0},
            {QStringLiteral("visible_note_count_mismatch_delta_max"),
             visibleMismatchCount_ ? maxMismatchNoteDelta_ : 0},
            {QStringLiteral("first_visible_note_mismatch"), firstMismatch_},
            {QStringLiteral("visible_start_quarter_notes_min"), visibleSamples_ ? minVisibleStart_ : 0.0},
            {QStringLiteral("visible_start_quarter_notes_max"), visibleSamples_ ? maxVisibleStart_ : 0.0},
            {QStringLiteral("visible_end_quarter_notes_min"), visibleSamples_ ? minVisibleEnd_ : 0.0},
            {QStringLiteral("visible_end_quarter_notes_max"), visibleSamples_ ? maxVisibleEnd_ : 0.0},
            {QStringLiteral("pixels_per_quarter_min"), visibleSamples_ ? minPixelsPerQuarter_ : 0.0},
            {QStringLiteral("pixels_per_quarter_max"), visibleSamples_ ? maxPixelsPerQuarter_ : 0.0},
        };
    }

private:
    mutable std::mutex mutex_;
    std::vector<double> frameIntervalsMs_;
    std::vector<double> inputToSwapMs_;
    bool collecting_{};
    qint64 measurementBeginNs_{};
    qint64 measurementEndNs_{};
    qint64 lastSwapNs_{};
    std::uint64_t coalescedInputCount_{};
    std::uint64_t frameCount_{};
    std::uint64_t visibleSamples_{};
    std::uint64_t visibleMismatchCount_{};
    int minVisibleNotes_{std::numeric_limits<int>::max()};
    int maxVisibleNotes_{};
    int minExpectedNotes_{std::numeric_limits<int>::max()};
    int maxExpectedNotes_{};
    int actualVerticesMin_{std::numeric_limits<int>::max()};
    int minMismatchNoteDelta_{std::numeric_limits<int>::max()};
    int maxMismatchNoteDelta_{std::numeric_limits<int>::lowest()};
    QJsonObject firstMismatch_;
    int actualVerticesMax_{};
    double minVisibleStart_{std::numeric_limits<double>::max()};
    double maxVisibleStart_{std::numeric_limits<double>::lowest()};
    double minVisibleEnd_{std::numeric_limits<double>::max()};
    double maxVisibleEnd_{std::numeric_limits<double>::lowest()};
    double minPixelsPerQuarter_{std::numeric_limits<double>::max()};
    double maxPixelsPerQuarter_{std::numeric_limits<double>::lowest()};
    std::atomic<std::uint64_t> inputCount_{};
    std::atomic<qint64> lastInputNs_{};
    std::atomic<std::uint64_t> lastRenderedRevision_{};
    std::atomic<qint64> lastRenderedInputNs_{};
    std::uint64_t lastPresentedRevision_{};
    std::atomic<int> lastRenderedNotes_{};
    std::atomic<int> lastExpectedNotes_{};
    std::atomic<int> lastContentVertices_{};
    std::atomic<double> lastVisibleStart_{};
    std::atomic<double> lastVisibleEnd_{};
    std::atomic<double> lastPixelsPerQuarter_{};
};

class BenchPianoRollCanvas final : public PianoRollCanvas {
public:
    explicit BenchPianoRollCanvas(const FixtureNotes& notes, QQuickItem* parent = nullptr)
        : PianoRollCanvas(parent), notes_(notes) {}

    void setStats(FrameStats* stats) { stats_ = stats; }

protected:
    QSGNode* updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData* data) override {
        QSGNode* root = PianoRollCanvas::updatePaintNode(oldNode, data);
        auto* grid = root ? root->firstChild() : nullptr;
        auto* content = grid ? grid->nextSibling() : nullptr;
        auto* contentGeometry = dynamic_cast<QSGGeometryNode*>(content);
        const int vertices = contentGeometry && contentGeometry->geometry()
            ? contentGeometry->geometry()->vertexCount() : 0;
        int actual = 0;
        if (contentGeometry && contentGeometry->geometry()) {
            const auto* points = contentGeometry->geometry()->vertexDataAsColoredPoint2D();
            const double ruler = rulerHeight();
            const double bottom = height() - velocityLaneHeight();
            for (int index = 0; index + 5 < vertices; index += 6) {
                const double centerY = (points[index].y + points[index + 2].y) / 2.0;
                if (centerY >= ruler && centerY < bottom) ++actual;
            }
        }
        const double start = visibleStartQuarterNotes();
        const double scale = pixelsPerQuarter();
        const double keyboard = keyboardWidth();
        const double end = start + std::max(0.0, width() - keyboard) / std::max(1.0, scale);
        const double bottom = height() - velocityLaneHeight();
        const int minPitch = std::max(0, static_cast<int>(std::ceil(
            topPitch() - (bottom - rulerHeight()) / std::max(1.0, noteHeight()))));
        const int expected = notes_.visibleCount(start, end, minPitch, topPitch());
        if (stats_) stats_->reportPaint(actual, expected, vertices, start, end, scale);
        return root;
    }

private:
    const FixtureNotes& notes_;
    FrameStats* stats_{};
};

struct RendererInfo {
    std::mutex mutex;
    QString api;
    QString glVendor;
    QString glRenderer;
    QString glVersion;
    bool sceneGraphInitialized{};
    QString sceneGraphError;
};

QJsonObject screenInfo(const QQuickWindow& window) {
    const auto* screen = window.screen();
    const QRect geometry = screen ? screen->geometry() : QRect{};
    const QRect available = screen ? screen->availableGeometry() : QRect{};
    const bool matchesBenchmarkResolution = screen && screen == QGuiApplication::primaryScreen() &&
        geometry == QRect(0, 0, defaultWidth, defaultHeight) &&
        window.width() == defaultWidth && window.height() == defaultHeight;
    return {
        {QStringLiteral("platform"), QGuiApplication::platformName()},
        {QStringLiteral("screen_name"), screen ? screen->name() : QString{}},
        {QStringLiteral("primary_screen"), screen == QGuiApplication::primaryScreen()},
        {QStringLiteral("matches_benchmark_resolution"), matchesBenchmarkResolution},
        {QStringLiteral("screen_geometry"), QJsonObject{
             {QStringLiteral("x"), geometry.x()}, {QStringLiteral("y"), geometry.y()},
             {QStringLiteral("width"), geometry.width()}, {QStringLiteral("height"), geometry.height()}}},
        {QStringLiteral("available_geometry"), QJsonObject{
             {QStringLiteral("x"), available.x()}, {QStringLiteral("y"), available.y()},
             {QStringLiteral("width"), available.width()}, {QStringLiteral("height"), available.height()}}},
        {QStringLiteral("window_geometry"), QJsonObject{
             {QStringLiteral("width"), window.width()}, {QStringLiteral("height"), window.height()}}},
        {QStringLiteral("refresh_rate_hz"), screen ? screen->refreshRate() : 0.0},
        {QStringLiteral("device_pixel_ratio"), window.effectiveDevicePixelRatio()},
        {QStringLiteral("logical_dpi_x"), screen ? screen->logicalDotsPerInchX() : 0.0},
        {QStringLiteral("logical_dpi_y"), screen ? screen->logicalDotsPerInchY() : 0.0},
        {QStringLiteral("physical_dpi_x"), screen ? screen->physicalDotsPerInchX() : 0.0},
        {QStringLiteral("physical_dpi_y"), screen ? screen->physicalDotsPerInchY() : 0.0},
    };
}

QString vulkanInfoSummary() {
    QProcess process;
    process.start(QStringLiteral("vulkaninfo"), {QStringLiteral("--summary")});
    if (!process.waitForStarted(500)) return QStringLiteral("vulkaninfo executable unavailable");
    if (!process.waitForFinished(5000)) {
        process.kill();
        process.waitForFinished(1000);
        return QStringLiteral("vulkaninfo timed out");
    }
    return QString::fromUtf8(process.readAllStandardOutput() + process.readAllStandardError()).left(12'000);
}

QJsonObject systemInfo(QQuickWindow& window, int swapInterval) {
    const auto count = std::thread::hardware_concurrency();
    QJsonObject result{
        {QStringLiteral("qt_version"), QString::fromLatin1(qVersion())},
        {QStringLiteral("os_pretty_name"), QSysInfo::prettyProductName()},
        {QStringLiteral("kernel_version"), QSysInfo::kernelVersion()},
        {QStringLiteral("cpu_architecture"), QSysInfo::currentCpuArchitecture()},
        {QStringLiteral("cpu_model"), cpuModel()},
        {QStringLiteral("logical_cpu_count"), static_cast<int>(count)},
        {QStringLiteral("screen"), screenInfo(window)},
        {QStringLiteral("vsync_requested_swap_interval"), swapInterval},
        {QStringLiteral("qsg_rhi_backend_environment"), qEnvironmentVariable("QSG_RHI_BACKEND")},
        {QStringLiteral("qt_quick_backend_environment"), qEnvironmentVariable("QT_QUICK_BACKEND", "<unset>")},
        {QStringLiteral("libgl_always_software"), qEnvironmentVariable("LIBGL_ALWAYS_SOFTWARE", "<unset>")},
        {QStringLiteral("vk_icd_filenames"), qEnvironmentVariable("VK_ICD_FILENAMES", "<unset>")},
        {QStringLiteral("vk_driver_files"), qEnvironmentVariable("VK_DRIVER_FILES", "<unset>")},
        {QStringLiteral("vk_add_driver_files"), qEnvironmentVariable("VK_ADD_DRIVER_FILES", "<unset>")},
        {QStringLiteral("vulkan_driver_selection"), QJsonObject{
            {QStringLiteral("origin"), qEnvironmentVariable("DIVISI_VIEW_VK_DRIVER_ORIGIN", "<unset>")},
            {QStringLiteral("selected_driver_files"),
             qEnvironmentVariable("DIVISI_VIEW_VK_SELECTED_DRIVER_FILES", "<unset>")},
            {QStringLiteral("vk_driver_files"), qEnvironmentVariable("VK_DRIVER_FILES", "<unset>")},
            {QStringLiteral("vk_icd_filenames"), qEnvironmentVariable("VK_ICD_FILENAMES", "<unset>")},
            {QStringLiteral("vk_add_driver_files"), qEnvironmentVariable("VK_ADD_DRIVER_FILES", "<unset>")},
        }},
    };
    if (qEnvironmentVariable("QSG_RHI_BACKEND").compare(QStringLiteral("vulkan"), Qt::CaseInsensitive) == 0)
        result.insert(QStringLiteral("vulkaninfo_summary"), vulkanInfoSummary());
    return result;
}

QJsonObject parseViewport(const PianoRollCanvas& canvas) {
    return {
        {QStringLiteral("visible_start_quarter_notes"), canvas.visibleStartQuarterNotes()},
        {QStringLiteral("pixels_per_quarter"), canvas.pixelsPerQuarter()},
        {QStringLiteral("visible_end_quarter_notes"), canvas.visibleStartQuarterNotes() +
            std::max(0.0, canvas.width() - canvas.keyboardWidth()) / canvas.pixelsPerQuarter()},
        {QStringLiteral("keyboard_width"), canvas.keyboardWidth()},
        {QStringLiteral("ruler_height"), canvas.rulerHeight()},
        {QStringLiteral("velocity_lane_height"), canvas.velocityLaneHeight()},
        {QStringLiteral("note_height"), canvas.noteHeight()},
        {QStringLiteral("top_pitch"), canvas.topPitch()},
    };
}

bool writeJson(const QString& path, const QJsonObject& json, QString* error) {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error) *error = file.errorString();
        return false;
    }
    const auto bytes = QJsonDocument(json).toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size()) {
        if (error) *error = file.errorString();
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    QSurfaceFormat format = QSurfaceFormat::defaultFormat();
    format.setSwapInterval(1);
    QSurfaceFormat::setDefaultFormat(format);

    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("divisi_view_bench"));
    app.setQuitOnLastWindowClosed(false);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Production TimelineCanvas scene-graph benchmark"));
    parser.addHelpOption();
    parser.addOption({QStringLiteral("duration-seconds"), QStringLiteral("Timed measurement duration"),
                      QStringLiteral("seconds"), QStringLiteral("60")});
    parser.addOption({QStringLiteral("note-count"), QStringLiteral("Deterministic note count"),
                      QStringLiteral("count"), QString::number(defaultNoteCount)});
    parser.addOption({QStringLiteral("result-json"), QStringLiteral("Output benchmark report"),
                      QStringLiteral("path"), defaultOutputPath(QStringLiteral("result.json"))});
    parser.addOption({QStringLiteral("project-json"), QStringLiteral("Saved deterministic project input"),
                      QStringLiteral("path"), defaultOutputPath(QStringLiteral("project-100k.json"))});
    parser.process(app);

    bool durationOk = false;
    bool notesOk = false;
    const int durationSeconds = parser.value(QStringLiteral("duration-seconds")).toInt(&durationOk);
    const int noteCount = parser.value(QStringLiteral("note-count")).toInt(&notesOk);
    const QString resultPath = parser.value(QStringLiteral("result-json"));
    const QString projectPath = parser.value(QStringLiteral("project-json"));
    if (resultPath.isEmpty() || projectPath.isEmpty()) {
        qCritical("Set absolute DIVISI_TEST_OUTPUT_DIR or DIVISI_BUILD_DIR, or provide both output paths explicitly");
        return 2;
    }
    if (!durationOk || durationSeconds < 1 || !notesOk || noteCount < 1) {
        qCritical("duration-seconds and note-count must be positive integers");
        return 2;
    }
    if (!QFileInfo(resultPath).dir().exists()) QDir().mkpath(QFileInfo(resultPath).dir().absolutePath());
    if (!QFileInfo(projectPath).dir().exists()) QDir().mkpath(QFileInfo(projectPath).dir().absolutePath());

    const FixtureNotes fixture(noteCount);
    const QJsonObject deterministicProject = makeProject(noteCount);
    QString ioError;
    if (!writeJson(projectPath, deterministicProject, &ioError)) {
        qCritical("could not write deterministic project JSON: %s", qPrintable(ioError));
        return 2;
    }
    QFile input(projectPath);
    if (!input.open(QIODevice::ReadOnly)) {
        qCritical("could not re-open deterministic project JSON: %s", qPrintable(input.errorString()));
        return 2;
    }
    const QByteArray projectJsonBytes = input.readAll();
    QJsonParseError parseError{};
    const auto document = QJsonDocument::fromJson(projectJsonBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        qCritical("deterministic project JSON did not parse: %s", qPrintable(parseError.errorString()));
        return 2;
    }
    const QJsonObject project = document.object();

    FrameStats stats;
    RendererInfo renderer;
    QQuickWindow window;
    if (auto* primary = QGuiApplication::primaryScreen()) window.setScreen(primary);
    window.setGeometry(0, 0, defaultWidth, defaultHeight);
    window.setColor(QColor(QStringLiteral("#181b20")));
    auto* canvas = new BenchPianoRollCanvas(fixture);
    canvas->setParentItem(window.contentItem());
    canvas->setObjectName(QStringLiteral("pianoRollCanvas"));
    canvas->setWidth(defaultWidth);
    canvas->setHeight(defaultHeight);
    canvas->setClip(true);
    canvas->setProject(project);
    canvas->setClipId(QStringLiteral("bench.clip"));
    canvas->setVisibleStartQuarterNotes(0.0);
    canvas->setPixelsPerQuarter(56.0);
    canvas->setTextScale(1.0);
    canvas->setDensityScale(1.0);
    canvas->setStats(&stats);

    QObject::connect(&window, &QQuickWindow::sceneGraphInitialized, &window, [&window, &renderer] {
        auto* interface = window.rendererInterface();
        if (!interface) return;
        const auto api = interface->graphicsApi();
        std::lock_guard lock(renderer.mutex);
        renderer.api = graphicsApiName(api);
        renderer.sceneGraphInitialized = true;
        if (api == QSGRendererInterface::OpenGL) {
            if (auto* context = QOpenGLContext::currentContext()) {
                auto* functions = context->functions();
                renderer.glVendor = glString(functions, GL_VENDOR);
                renderer.glRenderer = glString(functions, GL_RENDERER);
                renderer.glVersion = glString(functions, GL_VERSION);
            }
        }
    }, Qt::DirectConnection);
    QObject::connect(&window, &QQuickWindow::sceneGraphError, &window,
        [&renderer](QQuickWindow::SceneGraphError, const QString& message) {
            std::lock_guard lock(renderer.mutex);
            renderer.sceneGraphError = message;
        });

    QObject::connect(&window, &QQuickWindow::frameSwapped, &window,
                     [&stats] { stats.frameSwapped(); }, Qt::DirectConnection);

    const int swapInterval = window.format().swapInterval();
    QElapsedTimer warmupTimer;
    warmupTimer.start();
    QTimer inputTimer;
    inputTimer.setTimerType(Qt::PreciseTimer);
    inputTimer.setInterval(8);
    QObject::connect(&inputTimer, &QTimer::timeout, &window, [&] {
        const double seconds = warmupTimer.elapsed() / 1000.0;
        const double maxStart = patternDuration - 400.0;
        const double panStart = std::fmod(std::max(0.0, seconds * 220.0), maxStart);
        const double oscillation = (std::sin(seconds * 1.7) + 1.0) * 0.5;
        const double targetPixelsPerQuarter = 8.0 + oscillation * 248.0;
        canvas->setVisibleStartQuarterNotes(panStart);
        const double oldScale = canvas->pixelsPerQuarter();
        canvas->zoomAt(targetPixelsPerQuarter / std::max(1.0, oldScale), canvas->width() * 0.5);
        stats.inputUpdated();
    });

    QJsonObject result{
        {QStringLiteral("schema_version"), 2},
        {QStringLiteral("status"), QStringLiteral("initializing")},
        {QStringLiteral("generated_utc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
        {QStringLiteral("requested_backend"), qEnvironmentVariable("QSG_RHI_BACKEND", "<unset>")},
        {QStringLiteral("target_duration_seconds"), durationSeconds},
        {QStringLiteral("total_project_notes"), noteCount},
        {QStringLiteral("note_step_quarter_notes"), noteStep},
        {QStringLiteral("note_length_quarter_notes"), noteLength},
        {QStringLiteral("project_json"), QFileInfo(projectPath).absoluteFilePath()},
        {QStringLiteral("project_json_bytes"), QFileInfo(projectPath).size()},
        {QStringLiteral("project_json_sha256"),
         QString::fromLatin1(QCryptographicHash::hash(projectJsonBytes, QCryptographicHash::Sha256).toHex())},
        {QStringLiteral("project_schema"), QStringLiteral("tracks/patterns/clips with rational numerator/denominator note timing")},
        {QStringLiteral("renderer_coverage"), QStringLiteral("Production PianoRollCanvas::updatePaintNode/QSG layers in a visible QQuickWindow; no per-note QML items")},
        {QStringLiteral("visible_note_count_method"), QStringLiteral("Count clipped production content-layer body quads by vertical position above the velocity lane; cross-check against deterministic note intervals and pitch window")},
        {QStringLiteral("input_latency_method"), QStringLiteral("GUI-thread viewport property update to the next QQuickWindow::frameSwapped timestamp; timer-driven synthetic pan+zoom, not physical mouse input")},
        {QStringLiteral("system"), systemInfo(window, swapInterval)},
    };

    bool measurementStarted = false;
    bool backendAvailable = false;
    QDateTime measurementStartedUtc;
    QDateTime measurementFinishedUtc;
    QTimer watchdog;
    watchdog.setSingleShot(true);
    watchdog.setInterval(12'000);
    QObject::connect(&watchdog, &QTimer::timeout, &app, [&] {
        if (measurementStarted) return;
        QString error;
        {
            std::lock_guard lock(renderer.mutex);
            error = renderer.sceneGraphError;
        }
        result.insert(QStringLiteral("status"), QStringLiteral("renderer_unavailable"));
        result.insert(QStringLiteral("renderer_error"), error.isEmpty()
            ? QStringLiteral("scene graph did not initialize within 12 seconds") : error);
        writeJson(resultPath, result, nullptr);
        app.exit(3);
    });

    QTimer durationTimer;
    durationTimer.setSingleShot(true);
    durationTimer.setTimerType(Qt::PreciseTimer);
    QObject::connect(&durationTimer, &QTimer::timeout, &app, [&] {
        const qint64 targetNs = static_cast<qint64>(durationSeconds) * 1'000'000'000;
        const qint64 remainingNs = targetNs - stats.measurementElapsedNs();
        if (remainingNs > 0) {
            const qint64 remainingMs = (remainingNs + 999'999) / 1'000'000;
            durationTimer.start(static_cast<int>(std::max<qint64>(1, remainingMs)));
            return;
        }
        inputTimer.stop();
        stats.end();
        measurementFinishedUtc = QDateTime::currentDateTimeUtc();
        QTimer::singleShot(100, &app, [&] { window.hide(); app.quit(); });
    });

    QTimer startMeasurementTimer;
    startMeasurementTimer.setInterval(50);
    QObject::connect(&startMeasurementTimer, &QTimer::timeout, &app, [&] {
        if (measurementStarted || warmupTimer.elapsed() < 2'000) return;
        bool rendererReady = false;
        {
            std::lock_guard lock(renderer.mutex);
            rendererReady = renderer.sceneGraphInitialized;
        }
        if (!rendererReady) return;
        startMeasurementTimer.stop();
        watchdog.stop();
        {
            std::lock_guard lock(renderer.mutex);
            backendAvailable = renderer.api.compare(
                qEnvironmentVariable("QSG_RHI_BACKEND"), Qt::CaseInsensitive) == 0;
            result.insert(QStringLiteral("actual_graphics_api"), renderer.api);
            result.insert(QStringLiteral("backend_available"), backendAvailable);
            result.insert(QStringLiteral("opengl_device"), QJsonObject{
                {QStringLiteral("vendor"), renderer.glVendor},
                {QStringLiteral("renderer"), renderer.glRenderer},
                {QStringLiteral("version"), renderer.glVersion},
            });
            result.insert(QStringLiteral("renderer_error"), renderer.sceneGraphError);
        }
        if (!backendAvailable) {
            result.insert(QStringLiteral("status"), QStringLiteral("backend_unavailable"));
            result.insert(QStringLiteral("backend_unavailable_reason"),
                          QStringLiteral("requested scene-graph backend was not active"));
            QTimer::singleShot(100, &app, [&] { window.hide(); app.quit(); });
            return;
        }
        measurementStarted = true;
        stats.begin();
        measurementStartedUtc = QDateTime::currentDateTimeUtc();
        result.insert(QStringLiteral("status"), QStringLiteral("running"));
        result.insert(QStringLiteral("measurement_started_utc"),
                      measurementStartedUtc.toString(Qt::ISODateWithMs));
        inputTimer.start();
        durationTimer.start(durationSeconds * 1'000);
    });

    QObject::connect(&window, &QQuickWindow::sceneGraphError, &app,
        [&watchdog, &renderer](QQuickWindow::SceneGraphError, const QString& message) {
            std::lock_guard lock(renderer.mutex);
            renderer.sceneGraphError = message;
            watchdog.start();
        });

    window.show();
    watchdog.start();
    startMeasurementTimer.start();
    const int exitCode = app.exec();
    stats.end();
    if (measurementStarted && !measurementFinishedUtc.isValid())
        measurementFinishedUtc = QDateTime::currentDateTimeUtc();

    {
        std::lock_guard lock(renderer.mutex);
        result.insert(QStringLiteral("actual_graphics_api"), renderer.api);
        result.insert(QStringLiteral("backend_available"), backendAvailable);
        result.insert(QStringLiteral("opengl_device"), QJsonObject{
            {QStringLiteral("vendor"), renderer.glVendor},
            {QStringLiteral("renderer"), renderer.glRenderer},
            {QStringLiteral("version"), renderer.glVersion},
        });
        result.insert(QStringLiteral("renderer_error"), renderer.sceneGraphError);
    }
    const QString priorStatus = result.value(QStringLiteral("status")).toString();
    const QJsonObject timing = stats.toJson();
    const double measuredDurationSeconds =
        timing.value(QStringLiteral("measurement_elapsed_seconds")).toDouble();
    const bool durationTargetMet =
        measurementStarted && measuredDurationSeconds >= static_cast<double>(durationSeconds);
    const QJsonObject frameInterval = timing.value(QStringLiteral("frame_interval_ms")).toObject();
    const bool hasFrameP95 = frameInterval.value(QStringLiteral("sample_count")).toInt() > 0 &&
        frameInterval.contains(QStringLiteral("p95_ms"));
    const double frameP95Ms = frameInterval.value(QStringLiteral("p95_ms")).toDouble();
    const bool frameP95WithinTarget = hasFrameP95 && frameP95Ms <= 16.7;
    const double frameCount = timing.value(QStringLiteral("frame_swapped_count")).toDouble();
    const double visibleNotesMax = timing.value(QStringLiteral("actual_visible_notes_max")).toDouble();
    const double mismatchFrames = timing.value(QStringLiteral("visible_note_count_mismatch_frames")).toDouble();
    const double visibleStartMin = timing.value(QStringLiteral("visible_start_quarter_notes_min")).toDouble();
    const double visibleStartMax = timing.value(QStringLiteral("visible_start_quarter_notes_max")).toDouble();
    const double zoomMin = timing.value(QStringLiteral("pixels_per_quarter_min")).toDouble();
    const double zoomMax = timing.value(QStringLiteral("pixels_per_quarter_max")).toDouble();
    const QJsonObject system = result.value(QStringLiteral("system")).toObject();
    const bool screenVerified = system.value(QStringLiteral("screen")).toObject()
        .value(QStringLiteral("matches_benchmark_resolution")).toBool();
    const bool frameCoverage = frameCount > 1.0;
    const bool noteCoverage = visibleNotesMax > 0.0;
    const bool noteCountsConsistent = mismatchFrames == 0.0;
    const bool panCoverage = visibleStartMax > visibleStartMin;
    const bool zoomCoverage = zoomMax > zoomMin;
    const bool coveragePassed = screenVerified && frameCoverage && noteCoverage &&
                                noteCountsConsistent && panCoverage && zoomCoverage;
    result.insert(QStringLiteral("coverage_checks"), QJsonObject{
        {QStringLiteral("primary_qhd_screen_verified"), screenVerified},
        {QStringLiteral("multiple_real_frame_swaps"), frameCoverage},
        {QStringLiteral("visible_notes_rendered"), noteCoverage},
        {QStringLiteral("visible_note_geometry_matches_project"), noteCountsConsistent},
        {QStringLiteral("pan_changed_visible_start"), panCoverage},
        {QStringLiteral("zoom_changed_pixels_per_quarter"), zoomCoverage},
    });
    result.insert(QStringLiteral("coverage_status"),
                  coveragePassed ? QStringLiteral("passed") : QStringLiteral("failed"));
    result.insert(QStringLiteral("measurement_window"), QJsonObject{
        {QStringLiteral("target_seconds"), durationSeconds},
        {QStringLiteral("measured_seconds"), measuredDurationSeconds},
        {QStringLiteral("target_met"), durationTargetMet},
    });
    result.insert(QStringLiteral("performance_checks"), QJsonObject{
        {QStringLiteral("frame_interval_p95_target_ms"), 16.7},
        {QStringLiteral("frame_interval_p95_ms"), hasFrameP95 ? QJsonValue(frameP95Ms) : QJsonValue(QJsonValue::Null)},
        {QStringLiteral("frame_p95_at_or_below_16_7_ms"), frameP95WithinTarget},
    });
    if (measurementStartedUtc.isValid())
        result.insert(QStringLiteral("measurement_started_utc"),
                      measurementStartedUtc.toString(Qt::ISODateWithMs));
    if (measurementFinishedUtc.isValid())
        result.insert(QStringLiteral("measurement_finished_utc"),
                      measurementFinishedUtc.toString(Qt::ISODateWithMs));
    if (priorStatus != QStringLiteral("backend_unavailable") &&
        priorStatus != QStringLiteral("renderer_unavailable")) {
        const bool measurementComplete = exitCode == 0 && measurementStarted &&
            backendAvailable && coveragePassed && durationTargetMet;
        result.insert(QStringLiteral("status"),
                      measurementComplete ? QStringLiteral("measurement_complete")
                                         : QStringLiteral("measurement_incomplete"));
    }
    result.insert(QStringLiteral("final_viewport"), parseViewport(*canvas));
    result.insert(QStringLiteral("timing"), timing);
    QString writeError;
    if (!writeJson(resultPath, result, &writeError)) {
        qCritical("could not write benchmark report: %s", qPrintable(writeError));
        return 4;
    }
    qInfo("view benchmark %s: %s", qPrintable(result.value(QStringLiteral("status")).toString()),
          qPrintable(QFileInfo(resultPath).absoluteFilePath()));
    return result.value(QStringLiteral("status")).toString() == QStringLiteral("measurement_complete") ? 0 : 3;
}
