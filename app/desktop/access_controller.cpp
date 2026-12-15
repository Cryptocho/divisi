#include "access_controller.hpp"
#include "timeline/project_clock.hpp"
#include <divisi/authorized_jobs.hpp>
#include <divisi/script.hpp>

#include <QCoreApplication>
#include <QDateTime>
#include <QMetaObject>
#include <QPointer>
#include <QThread>
#include <QStandardPaths>
#include <QUuid>
#include <QSet>

#include <algorithm>
#include <atomic>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <cmath>
#include <mutex>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace divisi::desktop {
namespace {
using Json = nlohmann::json;

constexpr std::size_t maxGrantFileBytes = 16U * 1024U;
constexpr qsizetype maxActivityEvents = 100;
constexpr std::size_t maxPendingActivityEvents = 512;

void scrub(std::string& secret) noexcept {
    volatile char* bytes = secret.empty() ? nullptr : secret.data();
    for (std::size_t i = 0; i < secret.size(); ++i) bytes[i] = '\0';
    secret.clear();
}

std::string utf8(const QString& value) {
    const QByteArray bytes = value.toUtf8();
    return std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

QString fromUtf8(std::string_view value) {
    return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

std::filesystem::path fsPath(const QString& value) {
    return std::filesystem::path(utf8(value));
}

bool isWithin(const std::filesystem::path& parent, const std::filesystem::path& child) {
    auto parentIt = parent.begin();
    auto childIt = child.begin();
    for (; parentIt != parent.end(); ++parentIt, ++childIt) {
        if (childIt == child.end() || *parentIt != *childIt) return false;
    }
    return true;
}
bool pathsOverlap(const std::filesystem::path& left, const std::filesystem::path& right) {
    return isWithin(left, right) || isWithin(right, left);
}

std::filesystem::path canonicalTrustedExportDirectory(
    const std::filesystem::path& requestedDirectory,
    const std::filesystem::path& projectRoot,
    const std::filesystem::path& requestedGrantFile,
    const std::filesystem::path& runtimeDirectory) {
    const auto& native = requestedDirectory.native();
    if (native.find('\0') != std::string::npos || !requestedDirectory.is_absolute())
        throw std::invalid_argument("导出目录必须是绝对路径");

    std::error_code ec;
    const auto status = std::filesystem::symlink_status(requestedDirectory, ec);
    if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status))
        throw std::invalid_argument("导出目录必须是已存在的真实目录");
    const auto exportDirectory = std::filesystem::canonical(requestedDirectory, ec);
    if (ec || !exportDirectory.is_absolute() || exportDirectory == exportDirectory.root_path())
        throw std::invalid_argument("导出目录未通过安全校验");
    std::filesystem::path ancestor = exportDirectory.root_path();
    for (const auto& component : exportDirectory.relative_path()) {
        ancestor /= component;
        if (ancestor == exportDirectory) break;
        struct stat ancestorStatus {};
        if (::stat(ancestor.c_str(), &ancestorStatus) != 0 || !S_ISDIR(ancestorStatus.st_mode))
            throw std::invalid_argument("导出目录父路径未通过安全校验");
        const bool protectedStickyDirectory =
            ancestorStatus.st_uid == 0 && (ancestorStatus.st_mode & S_ISVTX) != 0;
        if ((ancestorStatus.st_uid != 0 && ancestorStatus.st_uid != ::getuid()) ||
            ((ancestorStatus.st_mode & 0022) != 0 && !protectedStickyDirectory)) {
            throw std::invalid_argument("导出目录父路径不可被不可信用户修改");
        }
    }

    struct stat directoryStatus {};
    if (::stat(exportDirectory.c_str(), &directoryStatus) != 0 ||
        !S_ISDIR(directoryStatus.st_mode) || directoryStatus.st_uid != ::getuid() ||
        (directoryStatus.st_mode & 0022) != 0 ||
        ::access(exportDirectory.c_str(), W_OK | X_OK) != 0) {
        throw std::invalid_argument("导出目录必须由当前用户拥有且可安全写入");
    }

    const auto canonicalProject = std::filesystem::canonical(projectRoot, ec);
    if (ec || canonicalProject.empty())
        throw std::runtime_error("无法确认当前工程目录");
    if (pathsOverlap(canonicalProject, exportDirectory))
        throw std::invalid_argument("导出目录不得与当前工程重叠");

    const auto& grantFileNative = requestedGrantFile.native();
    if (grantFileNative.find('\0') != std::string::npos || !requestedGrantFile.is_absolute() ||
        requestedGrantFile.filename().empty()) {
        throw std::invalid_argument("授权文件路径未通过安全校验");
    }
    const auto credentialDirectory =
        std::filesystem::canonical(requestedGrantFile.parent_path(), ec);
    if (ec || credentialDirectory.empty())
        throw std::invalid_argument("授权文件目录未通过安全校验");
    if (pathsOverlap(credentialDirectory, exportDirectory))
        throw std::invalid_argument("导出目录不得与授权凭据目录重叠");

    const auto canonicalRuntime = std::filesystem::canonical(runtimeDirectory, ec);
    if (ec || canonicalRuntime.empty())
        throw std::runtime_error("无法确认本地运行时目录");
    if (pathsOverlap(canonicalRuntime, exportDirectory))
        throw std::invalid_argument("导出目录不得与本地运行时目录重叠");

    const QString homeText = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    if (!homeText.isEmpty()) {
        const auto home = std::filesystem::weakly_canonical(fsPath(homeText), ec);
        if (ec || !home.is_absolute())
            throw std::invalid_argument("无法安全确认用户目录");
        if (exportDirectory == home || isWithin(exportDirectory, home))
            throw std::invalid_argument("导出目录不得是用户主目录或其父目录");
    }

    constexpr std::array protectedLocations{
        QStandardPaths::GenericConfigLocation,
        QStandardPaths::GenericDataLocation,
        QStandardPaths::AppConfigLocation,
        QStandardPaths::AppDataLocation,
        QStandardPaths::RuntimeLocation,
        QStandardPaths::GenericCacheLocation,
        QStandardPaths::CacheLocation,
    };
    for (const auto location : protectedLocations) {
        const QString protectedText = QStandardPaths::writableLocation(location);
        if (protectedText.isEmpty()) continue;
        const auto protectedPath = std::filesystem::weakly_canonical(fsPath(protectedText), ec);
        if (ec || !protectedPath.is_absolute())
            throw std::invalid_argument("无法安全确认应用私有目录");
        if (pathsOverlap(protectedPath, exportDirectory))
            throw std::invalid_argument("导出目录不得与应用私有数据或运行时目录重叠");
    }
    return exportDirectory;
}

template <typename Value>
bool hasInlineMedia(const Value& value) {
    if constexpr (requires { value.inlineMedia; }) return value.inlineMedia;
    else if constexpr (requires { value.media.inlineMedia; }) return value.media.inlineMedia;
    return false;
}

template <typename Value>
void setInlineMedia(Value& value, bool enabled) {
    if constexpr (requires { value.inlineMedia = enabled; }) value.inlineMedia = enabled;
    else if constexpr (requires { value.media.inlineMedia = enabled; }) value.media.inlineMedia = enabled;
    else if (enabled) throw std::invalid_argument("inline media grants are not supported by this gateway build");
}

template <typename Options>
bool setRequireGrant(Options& options, bool required) {
    if constexpr (requires { options.requireGrant = required; }) {
        options.requireGrant = required;
        return true;
    }
    return false;
}

template <typename Options>
bool setDefaultScope(Options& options, std::optional<divisi::GatewayScope> scope) {
    if constexpr (requires { options.defaultScope = scope; }) {
        options.defaultScope = std::move(scope);
        return true;
    }
    return false;
}
template <typename Options, typename Handler>
bool setClientConnectionHandler(Options& options, Handler handler) {
    if constexpr (requires { options.clientConnectionHandler = handler; }) {
        options.clientConnectionHandler = std::move(handler);
        return true;
    }
    return false;
}

template <typename Options, typename Handler>
bool setClientTerminalHandler(Options& options, Handler handler) {
    if constexpr (requires { options.clientTerminalHandler = handler; }) {
        options.clientTerminalHandler = std::move(handler);
        return true;
    }
    return false;
}

template <typename Options, typename Handler>
bool setClientConnectionAdmissionHandler(Options& options, Handler handler) {
    if constexpr (requires { options.clientConnectionAdmissionHandler = handler; }) {
        options.clientConnectionAdmissionHandler = std::move(handler);
        return true;
    }
    return false;
}

template <typename Options>
void setRuntimeEpoch(Options& options, std::uint64_t epoch) {
    if constexpr (requires { options.runtimeEpoch = epoch; }) options.runtimeEpoch = epoch;
}

template <typename Runtime>
bool invalidateRuntimeProject(Runtime& runtime, std::uint64_t epoch) {
    if constexpr (requires { runtime.invalidateProject(epoch); })
        return runtime.invalidateProject(epoch);
    return false;
}



std::string permissionName(divisi::Permission permission) {
    switch (permission) {
    case divisi::Permission::readProject: return "readProject";
    case divisi::Permission::createBranch: return "createBranch";
    case divisi::Permission::writeBranch: return "writeBranch";
    case divisi::Permission::writeMain: return "writeMain";
    case divisi::Permission::merge: return "merge";
    case divisi::Permission::rewind: return "rewind";
    case divisi::Permission::importAssets: return "importAssets";
    case divisi::Permission::observe: return "observe";
    case divisi::Permission::render: return "render";
    case divisi::Permission::execute: return "execute";
    }
    return "unknown";
}

divisi::MusicalTime parseMusicalTime(const QJsonValue& value, const QString& field) {
    if (!value.isObject())
        throw std::invalid_argument((field + QStringLiteral(" 必须是精确 QN 分数")).toStdString());
    const QJsonObject object = value.toObject();
    if (object.size() != 2 || !object.contains(QStringLiteral("numerator")) ||
        !object.contains(QStringLiteral("denominator")))
        throw std::invalid_argument((field + QStringLiteral(" 字段不完整或含有未知字段")).toStdString());
    const auto numeratorValue = object.value(QStringLiteral("numerator"));
    const auto denominatorValue = object.value(QStringLiteral("denominator"));
    if (!numeratorValue.isDouble() || !denominatorValue.isDouble())
        throw std::invalid_argument((field + QStringLiteral(" 分子/分母必须是整数")).toStdString());
    const double numerator = numeratorValue.toDouble();
    const double denominator = denominatorValue.toDouble();
    constexpr double maxExactInteger = 9007199254740991.0;
    if (!std::isfinite(numerator) || !std::isfinite(denominator) ||
        std::trunc(numerator) != numerator || std::trunc(denominator) != denominator ||
        std::abs(numerator) > maxExactInteger || denominator <= 0.0 ||
        denominator > maxExactInteger) {
        throw std::invalid_argument((field + QStringLiteral(" 分数超出安全整数范围")).toStdString());
    }
    return divisi::MusicalTime(static_cast<std::int64_t>(numerator),
                               static_cast<std::int64_t>(denominator));
}

QJsonObject projectMusicalTime(const divisi::MusicalTime& time) {
    return {{QStringLiteral("numerator"), static_cast<double>(time.numerator)},
            {QStringLiteral("denominator"), static_cast<double>(time.denominator)}};
}

QString liveOperationProjection(divisi::LiveEditOperation operation) {
    switch (operation) {
    case divisi::LiveEditOperation::parameterSet: return QStringLiteral("parameter.set");
    case divisi::LiveEditOperation::automationPoints: return QStringLiteral("automation.points");
    case divisi::LiveEditOperation::trackNotes: return QStringLiteral("track.notes");
    }
    return QStringLiteral("unknown");
}

QJsonArray projectLiveOperations(const std::set<divisi::LiveEditOperation>& operations) {
    QJsonArray projected;
    for (const auto operation : operations) projected.append(liveOperationProjection(operation));
    return projected;
}

Json staleEpochResponse(const Json& request) {
    Json id = nullptr;
    if (request.is_object() && request.contains("id")) id = request["id"];
    return {{"jsonrpc", "2.0"}, {"id", std::move(id)},
            {"error", {{"code", -32007}, {"message", "project epoch changed"},
                       {"data", {{"code", "STALE_PROJECT_EPOCH"}}}}}};
}

Json cancelledResponse(const Json& request) {
    Json id = nullptr;
    if (request.is_object() && request.contains("id")) id = request["id"];
    return {{"jsonrpc", "2.0"}, {"id", std::move(id)},
            {"error", {{"code", -32800}, {"message", "request cancelled"},
                       {"data", {{"code", "CANCELLED"}}}}}};
}

QString policyLabel(const QString& policy) {
    if (policy == QStringLiteral("readOnlyMain"))
        return QStringLiteral("无凭据：只读 main（仅结构化数据；无媒体、观测或写入）");
    if (policy == QStringLiteral("privateCandidates"))
        return QStringLiteral("无凭据：main + 私有候选（不开放媒体或观测）");
    if (policy == QStringLiteral("legacyCandidates"))
        return QStringLiteral("CLI P1 兼容：main + 自有候选；保留旧观测/媒体协商，撤销单个授权不关闭匿名访问");
    return QStringLiteral("仅授权凭据（默认）");
}


bool boolField(const QJsonObject& object, const QString& key, bool defaultValue = false) {
    if (!object.contains(key)) return defaultValue;
    const auto value = object.value(key);
    if (!value.isBool()) throw std::invalid_argument((key + QStringLiteral(" 必须是布尔值")).toStdString());
    return value.toBool();
}

QStringList branchArray(const QJsonObject& object, const QString& key) {
    QStringList result;
    if (!object.contains(key)) return result;
    const auto value = object.value(key);
    if (!value.isArray()) throw std::invalid_argument((key + QStringLiteral(" 必须是数组")).toStdString());
    for (const auto& item : value.toArray()) {
        if (!item.isString() || item.toString().trimmed().isEmpty())
            throw std::invalid_argument((key + QStringLiteral(" 必须只包含分支 ID")).toStdString());
        const QString branch = item.toString();
        if (result.contains(branch)) throw std::invalid_argument((key + QStringLiteral(" 包含重复分支")).toStdString());
        result.append(branch);
    }
    return result;
}

QStringList objectKeys(const QJsonObject& object) {
    QStringList result;
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) result.append(it.key());
    return result;
}

void writeAll(int fd, std::string_view bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto written = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (written > 0) {
            offset += static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) continue;
        throw std::runtime_error("无法安全写入授权文件");
    }
}

void writeNewGrantFile(const std::filesystem::path& requestedFile,
                       const std::filesystem::path& projectRoot,
                       std::string_view token) {
    const auto& requestedNative = requestedFile.native();
    if (requestedNative.find('\0') != std::string::npos)
        throw std::invalid_argument("授权文件路径包含无效字符");
    if (!requestedFile.is_absolute() || requestedFile.filename().empty() ||
        requestedFile.filename() == "." || requestedFile.filename() == "..") {
        throw std::invalid_argument("授权文件必须是工程外的新绝对文件路径");
    }
    std::error_code ec;
    const auto parentPath = std::filesystem::canonical(requestedFile.parent_path(), ec);
    if (ec || parentPath.empty()) throw std::invalid_argument("授权文件所在目录必须已存在且可访问");
    const auto canonicalRoot = std::filesystem::canonical(projectRoot, ec);
    if (ec || canonicalRoot.empty()) throw std::runtime_error("无法确认当前工程目录");
    const auto targetPath = parentPath / requestedFile.filename();
    if (isWithin(canonicalRoot, targetPath))
        throw std::invalid_argument("授权文件必须保存在当前工程目录之外");

    const int directoryFd = ::open(parentPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directoryFd < 0) throw std::runtime_error("无法安全打开授权文件目录");
    int fileFd = -1;
    dev_t createdDevice{};
    ino_t createdInode{};
    bool created = false;
    bool createdIdentityKnown = false;
    std::string serialized;
    try {
        struct stat directoryStatus{};
        if (::fstat(directoryFd, &directoryStatus) != 0 || !S_ISDIR(directoryStatus.st_mode) ||
            directoryStatus.st_uid != ::getuid() || (directoryStatus.st_mode & 0022) != 0) {
            throw std::invalid_argument("授权文件目录必须由当前用户拥有且不可被组或其他用户写入");
        }
        const auto filename = requestedFile.filename().native();
        fileFd = ::openat(directoryFd, filename.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fileFd < 0) {
            if (errno == EEXIST) throw std::invalid_argument("授权文件必须是尚不存在的新文件");
            throw std::runtime_error("无法以独占方式创建授权文件");
        }
        created = true;
        if (::fchmod(fileFd, 0600) != 0) throw std::runtime_error("无法设置授权文件权限为 0600");
        struct stat fileStatus{};
        if (::fstat(fileFd, &fileStatus) != 0)
            throw std::runtime_error("无法校验授权文件");
        createdDevice = fileStatus.st_dev;
        createdInode = fileStatus.st_ino;
        createdIdentityKnown = true;
        if (!S_ISREG(fileStatus.st_mode) || fileStatus.st_uid != ::getuid() ||
            (fileStatus.st_mode & 0777) != 0600 || fileStatus.st_nlink != 1) {
            throw std::runtime_error("授权文件未通过单用户文件安全检查");
        }
        serialized.assign(token);
        serialized.push_back('\n');
        if (serialized.size() > maxGrantFileBytes) throw std::runtime_error("授权文件超出大小限制");
        writeAll(fileFd, serialized);
        scrub(serialized);
        if (::fsync(fileFd) != 0) throw std::runtime_error("无法同步授权文件");
        if (::close(fileFd) != 0) {
            fileFd = -1;
            throw std::runtime_error("无法关闭授权文件");
        }
        fileFd = -1;
        (void)::fsync(directoryFd);
    } catch (...) {
        scrub(serialized);
        if (fileFd >= 0) {
            (void)::close(fileFd);
            fileFd = -1;
        }
        if (created && createdIdentityKnown) {
            struct stat current{};
            const auto filename = requestedFile.filename().native();
            if (::fstatat(directoryFd, filename.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISREG(current.st_mode) && current.st_dev == createdDevice && current.st_ino == createdInode) {
                (void)::unlinkat(directoryFd, filename.c_str(), 0);
            }
        }
        (void)::close(directoryFd);
        throw;
    }
    (void)::close(directoryFd);
}

std::filesystem::path makePrivateRuntimeDirectory() {
    const QString runtimeBase = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtimeBase.isEmpty()) throw std::runtime_error("当前用户没有可用的 XDG runtime 目录");
    const auto basePath = fsPath(runtimeBase);
    struct stat baseStatus{};
    if (::lstat(basePath.c_str(), &baseStatus) != 0 || !S_ISDIR(baseStatus.st_mode) ||
        S_ISLNK(baseStatus.st_mode) || baseStatus.st_uid != ::getuid() ||
        (baseStatus.st_mode & 0077) != 0) {
        throw std::runtime_error("XDG runtime 目录必须由当前用户拥有并为私有目录");
    }
    const auto directory = basePath / "divisi";
    if (::mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST)
        throw std::runtime_error("无法创建 Divisi 私有运行时目录");
    struct stat status{};
    if (::lstat(directory.c_str(), &status) != 0 || !S_ISDIR(status.st_mode) ||
        S_ISLNK(status.st_mode) || status.st_uid != ::getuid() ||
        (status.st_mode & 0077) != 0 || (status.st_mode & 0700) != 0700) {
        throw std::runtime_error("Divisi 运行时目录权限不安全（需要当前用户私有 0700）");
    }
    return directory;
}
std::optional<double> frameToQuarterNotes(std::uint64_t frames, const QJsonObject& project) {
    const auto clock = clockFromJson(project);
    if (!clock) return std::nullopt;
    const auto time = clock->time_at_frame(frames);
    if (!time) return std::nullopt;
    const long double qn = static_cast<long double>(time->numerator) /
                           static_cast<long double>(time->denominator);
    if (!std::isfinite(qn) || qn > std::numeric_limits<double>::max()) return std::nullopt;
    const double result = static_cast<double>(qn);
    return std::isfinite(result) ? std::optional<double>{result} : std::nullopt;
}

QJsonValue frameJson(std::uint64_t frame) {
    constexpr std::uint64_t maxExactJsonInteger = 9007199254740991ULL;
    if (frame <= maxExactJsonInteger) return static_cast<double>(frame);
    return QString::number(static_cast<qulonglong>(frame));
}

QString deliveryName(divisi::GatewayModalityDelivery delivery) {
    using Delivery = divisi::GatewayModalityDelivery;
    switch (delivery) {
    case Delivery::notRequested: return QStringLiteral("not_requested");
    case Delivery::metricsOnly: return QStringLiteral("metrics_only");
    case Delivery::generatedNotDelivered: return QStringLiteral("generated_not_delivered");
    case Delivery::localReferenceProvided: return QStringLiteral("local_reference_provided");
    case Delivery::chunksDelivered: return QStringLiteral("chunks_delivered");
    }
    return QStringLiteral("not_requested");
}

QString safeMethodName(std::string_view method) {
    static const std::set<std::string_view, std::less<>> allowed{
        "inspect", "find", "listen", "observe", "analyze", "edit", "branch",
        "history", "rewind", "commit", "merge", "compare", "render", "execute",
        "tap", "gateway.focus", "gateway.monitor.poll", "media.chunk", "observation.status",
        "observation.cancel", "observation.get"};
    if (allowed.contains(method)) return fromUtf8(method);
    return QStringLiteral("其他请求");
}

QString eventKindName(divisi::GatewayActivityKind kind) {
    using Kind = divisi::GatewayActivityKind;
    switch (kind) {
    case Kind::connected: return QStringLiteral("已连接");
    case Kind::rpcResponse: return QStringLiteral("RPC 响应");
    case Kind::focusUpdated: return QStringLiteral("关注位置已更新");
    case Kind::focusCleared: return QStringLiteral("关注位置已清除");
    case Kind::disconnected: return QStringLiteral("连接已断开");
    }
    return QStringLiteral("活动");
}
QString activityStageName(divisi::GatewayActivityStage stage) {
    using Stage = divisi::GatewayActivityStage;
    switch (stage) {
    case Stage::rpcResponse: return QStringLiteral("rpcResponse");
    case Stage::jobAccepted: return QStringLiteral("jobAccepted");
    case Stage::jobStatus: return QStringLiteral("jobStatus");
    case Stage::resultDelivered: return QStringLiteral("resultDelivered");
    }
    return QStringLiteral("rpcResponse");
}


QJsonObject eventCapabilities(const divisi::GatewayActivityEvent& event) {
    return {
        {QStringLiteral("audio"), event.capabilities.audio},
        {QStringLiteral("image"), event.capabilities.image},
        {QStringLiteral("structuredData"), event.capabilities.structuredData},
        {QStringLiteral("localFileRefs"), event.capabilities.localFileRefs},
        {QStringLiteral("inlineMedia"), event.capabilities.inlineMedia},
        {QStringLiteral("observe"), event.permissions.contains(divisi::Permission::observe)},
        {QStringLiteral("sharedMonitor"), event.sharedMonitor},
    };
}

QJsonArray eventModalities(const divisi::GatewayActivityEvent& event) {
    QJsonArray result;
    if (event.modalityActivity.metricsDelivered) result.append(QStringLiteral("metrics"));
    const auto append = [&result](const QString& modality) {
        if (!result.contains(modality)) result.append(modality);
    };
    const auto audio = event.modalityActivity.audioDelivery;
    const auto image = event.modalityActivity.imageDelivery;
    if (audio != divisi::GatewayModalityDelivery::notRequested &&
        audio != divisi::GatewayModalityDelivery::metricsOnly) append(QStringLiteral("audio"));
    if (image != divisi::GatewayModalityDelivery::notRequested &&
        image != divisi::GatewayModalityDelivery::metricsOnly) append(QStringLiteral("image"));
    if (audio == divisi::GatewayModalityDelivery::localReferenceProvided ||
        image == divisi::GatewayModalityDelivery::localReferenceProvided)
        append(QStringLiteral("local_reference"));
    return result;
}

} // namespace

struct AccessController::GrantRecord {
    QString id;
    QString clientIdentity;
    std::string clientId;
    std::string token;
    divisi::GatewayScope scope;
    std::uint64_t epoch{};
};

struct AccessController::SharedState {
    QPointer<AccessController> controller;
    std::atomic<std::uint64_t> epoch{0};
    std::atomic<std::uint64_t> runtimeGeneration{0};
    std::atomic<std::uint64_t> focusGeneration{0};
    std::mutex releaseClientMutex;
    struct ClientConnectionState {
        std::uint64_t generation{};
        std::size_t activeConnections{};
        bool reconnectable{};
        bool cleanupPending{};
        bool cleanupInProgress{};
    };
    using ClientKey = std::pair<std::uint64_t, std::string>;
    std::map<ClientKey, ClientConnectionState> clientConnectionStates;
    std::map<ClientKey, bool> pendingProjectReleases;
    std::map<ClientKey, bool> pendingTerminalClientCleanups;
    std::size_t activeClientConnections{};
    std::size_t pendingDisconnectCleanups{};
    std::size_t queuedLifecycleCallbacks{};
    std::size_t maxPendingDisconnectCleanups{32};
    std::atomic<bool> projectReplacementInProgress{false};
    struct QueuedActivity {
        divisi::GatewayActivityEvent event;
        std::uint64_t focusGeneration{};
    };
    std::mutex activityMutex;
    std::set<std::string, std::less<>> revokedClientIds;
    std::deque<QueuedActivity> activityQueue;
    bool activityDrainScheduled{};
    bool activityOverflowed{};
    std::atomic<bool> alive{true};
};

AccessController::AccessController(QObject* parent)
    : QObject(parent), shared_(std::make_shared<SharedState>()) {
    shared_->controller = this;
    capabilities_ = makeCapabilitiesProjection();
    statusText_ = QStringLiteral("本地网关已关闭；默认仅授权凭据可访问");
    monitorSnapshotClock_.start();
    monitorSnapshotChangeTimer_.setSingleShot(true);
    QObject::connect(&monitorSnapshotChangeTimer_, &QTimer::timeout, this,
                     [this] { publishCurrentMonitorSnapshot(false); });
    monitorSnapshotHeartbeatTimer_.setInterval(1000);
    QObject::connect(&monitorSnapshotHeartbeatTimer_, &QTimer::timeout, this,
                     [this] { publishCurrentMonitorSnapshot(true); });
}

AccessController::~AccessController() {
    clearStudioSnapshot();
    shared_->alive.store(false, std::memory_order_release);
    shutdownRuntime(true);
    shared_->controller.clear();
}

void AccessController::setDispatcher(AccessHostDispatch dispatch) {
    dispatcher_ = std::move(dispatch);
    if (enabledRequested_ && !projectRoot_.isEmpty() && !running_) startRuntime();
}

void AccessController::configureLaunch(const QString& runtimeDirectory, bool explicitlyEnabled) {
    runtimeDirectoryOverride_ = runtimeDirectory;
    explicitlyEnabled_ = explicitlyEnabled && !runtimeDirectory.isEmpty();
    if (explicitlyEnabled_) {
        anonymousPolicy_ = QStringLiteral("legacyCandidates");
        enabledRequested_ = true;
        if (!projectRoot_.isEmpty()) startRuntime();
        else setStatus(QStringLiteral("已按 --socket 请求启用；等待工程服务就绪"));
    }
    emit changed();
}

void AccessController::setHostCapabilities(const divisi::GatewayCapabilities& capabilities,
                                            bool observationsAvailable,
                                            bool mediaChunkAvailable,
                                            bool tapAvailable,
                                            bool compareAvailable) {
    const bool newRenderAvailable = observationsAvailable;
    const bool newScriptAvailable =
        newRenderAvailable && divisi::scriptSandboxConfigured();
    const bool changedCapabilities = hostCapabilities_.audio != capabilities.audio ||
        hostCapabilities_.image != capabilities.image ||
        hostCapabilities_.structuredData != capabilities.structuredData ||
        hostCapabilities_.localFileRefs != capabilities.localFileRefs ||
        hasInlineMedia(hostCapabilities_) != hasInlineMedia(capabilities) ||
        observationsAvailable_ != observationsAvailable ||
        mediaChunkAvailable_ != mediaChunkAvailable || tapAvailable_ != tapAvailable ||
        compareAvailable_ != compareAvailable || renderAvailable_ != newRenderAvailable ||
        scriptAvailable_ != newScriptAvailable;
    hostCapabilities_ = capabilities;
    observationsAvailable_ = observationsAvailable;
    mediaChunkAvailable_ = mediaChunkAvailable;
    tapAvailable_ = tapAvailable;
    compareAvailable_ = compareAvailable;
    renderAvailable_ = newRenderAvailable;
    scriptAvailable_ = newScriptAvailable;
    capabilities_ = makeCapabilitiesProjection();
    if (changedCapabilities && running_) {
        const bool restart = enabledRequested_;
        shutdownRuntime(true);
        if (restart) {
            startRuntime();
            if (running_)
                statusText_ = QStringLiteral("宿主能力或脚本预检状态已变化；旧授权全部撤销，请按需重新签发");
        }
        emit draftDiscarded();
    }
    emit changed();
}

std::vector<std::pair<QString, bool>> AccessController::projectAboutToBeReplaced(
    quint64 nextEpoch) {
    shared_->projectReplacementInProgress.store(true, std::memory_order_release);
    if (nextEpoch <= epoch_) {
        clearStudioSnapshot();
        setError(QStringLiteral("工程 epoch 必须严格递增；拒绝保留网关授权"));
        shutdownRuntime(true);
        enabledRequested_ = false;
        projectRoot_.clear();
        branches_.clear();
        emit draftDiscarded();
        emit changed();
        return takePendingReleaseClientIds();
    }
    clearStudioSnapshot();
    const bool invalidated = !gateway_ || invalidateRuntimeProject(*gateway_, nextEpoch);
    shared_->epoch.store(nextEpoch, std::memory_order_release);
    epoch_ = nextEpoch;
    shutdownRuntime(true);
    projectRoot_.clear();
    branches_.clear();
    if (invalidated) {
        statusText_ = QStringLiteral("工程正在切换；旧连接和授权已关闭");
        errorText_.clear();
    } else {
        enabledRequested_ = false;
        setError(QStringLiteral("Gateway 拒绝新的工程 epoch；网关已关闭"));
    }
    emit draftDiscarded();
    emit changed();
    return takePendingReleaseClientIds();
}

std::vector<std::pair<QString, bool>> AccessController::takePendingReleaseClientIds() {
    std::vector<std::pair<QString, bool>> result;
    std::lock_guard lock(shared_->releaseClientMutex);
    for (const auto& [key, reconnectable] : shared_->pendingTerminalClientCleanups)
        shared_->pendingProjectReleases.try_emplace(key, reconnectable);
    shared_->pendingTerminalClientCleanups.clear();
    for (const auto& [key, connection] : shared_->clientConnectionStates) {
        shared_->pendingProjectReleases.try_emplace(key, connection.reconnectable);
        shared_->activeClientConnections -= std::min(
            shared_->activeClientConnections, connection.activeConnections);
        if (connection.cleanupPending && shared_->pendingDisconnectCleanups != 0)
            --shared_->pendingDisconnectCleanups;
    }
    result.reserve(shared_->pendingProjectReleases.size());
    for (const auto& [key, reconnectable] : shared_->pendingProjectReleases) {
        const auto& clientId = key.second;
        if (clientId.empty() || clientId.size() > 128 ||
            clientId.find_first_of("\r\n\0", 0, 3) != std::string::npos) continue;
        result.emplace_back(fromUtf8(clientId), reconnectable);
    }
    shared_->pendingProjectReleases.clear();
    shared_->clientConnectionStates.clear();
    shared_->pendingDisconnectCleanups = 0;
    shared_->projectReplacementInProgress.store(false, std::memory_order_release);
    return result;
}

bool AccessController::releaseDisconnectedClientIfCurrent(
    std::string_view clientId, std::uint64_t epoch, std::uint64_t generation,
    bool reconnectable,
    const std::function<void()>& cleanup) {
    return disconnectedClientCleanupGuard()(
        clientId, epoch, generation, reconnectable, cleanup);
}

ClientDisconnectCleanupGuard AccessController::disconnectedClientCleanupGuard() const {
    const std::weak_ptr<SharedState> weak = shared_;
    return [weak](std::string_view clientId, std::uint64_t epoch,
                  std::uint64_t generation, bool reconnectable,
                  const std::function<void()>& cleanup) {
        const auto shared = weak.lock();
        if (!shared || clientId.empty() || clientId.size() > 128 ||
            generation == 0 || !cleanup ||
            !shared->alive.load(std::memory_order_acquire) ||
            shared->epoch.load(std::memory_order_acquire) != epoch) {
            return false;
        }
        {
            std::lock_guard activityLock(shared->activityMutex);
            if (reconnectable &&
                shared->revokedClientIds.contains(std::string(clientId))) return false;
        }
        const auto key = std::pair{epoch, std::string(clientId)};
        {
            std::lock_guard stateLock(shared->releaseClientMutex);
            const auto found = shared->clientConnectionStates.find(key);
            if (found == shared->clientConnectionStates.end() ||
                found->second.generation != generation ||
                found->second.activeConnections != 0 ||
                found->second.reconnectable != reconnectable ||
                !found->second.cleanupPending || found->second.cleanupInProgress) {
                return false;
            }
            found->second.cleanupInProgress = true;
        }
        bool cleaned = true;
        try {
            cleanup();
        } catch (...) {
            cleaned = false;
        }
        if (!cleaned) {
            std::lock_guard stateLock(shared->releaseClientMutex);
            const auto found = shared->clientConnectionStates.find(key);
            if (found != shared->clientConnectionStates.end() &&
                found->second.generation == generation) {
                found->second.cleanupInProgress = false;
            }
            return false;
        }
        {
            std::lock_guard stateLock(shared->releaseClientMutex);
            const auto found = shared->clientConnectionStates.find(key);
            if (found != shared->clientConnectionStates.end() &&
                found->second.generation == generation && found->second.cleanupInProgress) {
                if (found->second.cleanupPending && shared->pendingDisconnectCleanups != 0)
                    --shared->pendingDisconnectCleanups;
                shared->clientConnectionStates.erase(found);
            }
        }
        return true;
    };
}

void AccessController::completeTerminalClientCleanup(
    std::string_view clientId, std::uint64_t epoch) {
    terminalClientCleanupCompleter()(clientId, epoch);
}

TerminalClientCleanupCompleter AccessController::terminalClientCleanupCompleter() const {
    const std::weak_ptr<SharedState> weak = shared_;
    return [weak](std::string_view clientId, std::uint64_t epoch) {
        const auto shared = weak.lock();
        if (!shared || clientId.empty() || clientId.size() > 128) return;
        std::lock_guard lock(shared->releaseClientMutex);
        shared->pendingTerminalClientCleanups.erase({epoch, std::string(clientId)});
    };
}

void AccessController::projectReplaced(const QString& root, quint64 newEpoch,
                                       const QStringList& branches) {
    if (newEpoch != epoch_) {
        clearStudioSnapshot();
        setError(QStringLiteral("工程服务 epoch 与 Access 网关不一致；保持关闭"));
        shutdownRuntime(true);
        enabledRequested_ = false;
        emit changed();
        return;
    }
    if (!projectRoot_.isEmpty() && projectRoot_ != root) {
        clearStudioSnapshot();
        setError(QStringLiteral("工程根目录改变但未先失效旧 epoch；拒绝启动网关"));
        shutdownRuntime(true);
        enabledRequested_ = false;
        emit changed();
        return;
    }
    if (root.isEmpty()) {
        clearStudioSnapshot();
        setError(QStringLiteral("工程根目录为空；网关保持关闭"));
        shutdownRuntime(true);
        enabledRequested_ = false;
        emit changed();
        return;
    }
    shared_->epoch.store(newEpoch, std::memory_order_release);
    projectRoot_ = root;
    branches_ = branches;
    std::sort(branches_.begin(), branches_.end());
    branches_.removeDuplicates();
    errorText_.clear();
    capabilities_ = makeCapabilitiesProjection();
    if (enabledRequested_) {
        startRuntime();
    } else {
        setStatus(QStringLiteral("工程已就绪；网关默认关闭"));
    }
    emit changed();
}

void AccessController::setAnonymousPolicy(const QString& policy) {
    if (running_ || enabledRequested_) {
        setError(QStringLiteral("请先停止网关，再更改无凭据访问策略"));
        return;
    }
    if (policy != QStringLiteral("grantsOnly") && policy != QStringLiteral("readOnlyMain") &&
        policy != QStringLiteral("privateCandidates")) {
        setError(QStringLiteral("不支持的无凭据访问策略"));
        return;
    }
    anonymousPolicy_ = policy;
    errorText_.clear();
    statusText_ = QStringLiteral("下次启动策略：%1").arg(policyLabel(policy));
    emit changed();
}

void AccessController::start() {
    if (running_) return;
    enabledRequested_ = true;
    errorText_.clear();
    if (projectRoot_.isEmpty()) {
        setStatus(QStringLiteral("已请求启用；等待工程服务就绪，尚未开放套接字"));
        emit changed();
        return;
    }
    startRuntime();
}

void AccessController::stop() {
    enabledRequested_ = false;
    explicitlyEnabled_ = false;
    shutdownRuntime(true);
    anonymousPolicy_ = QStringLiteral("grantsOnly");
    errorText_.clear();
    statusText_ = QStringLiteral("本地网关已停止；所有授权已撤销，策略恢复为仅授权凭据");
    emit draftDiscarded();
    emit changed();
}

void AccessController::startRuntime() {
    if (running_ || !enabledRequested_) return;
    if (projectRoot_.isEmpty()) {
        setStatus(QStringLiteral("等待工程服务就绪；尚未开放套接字"));
        return;
    }
    if (!dispatcher_) {
        setError(QStringLiteral("Studio 尚未安装安全的 Session dispatcher；网关保持关闭"));
        return;
    }
    const bool newRenderAvailable = observationsAvailable_;
    const bool newScriptAvailable =
        newRenderAvailable && divisi::scriptSandboxConfigured();
    if (renderAvailable_ != newRenderAvailable || scriptAvailable_ != newScriptAvailable) {
        renderAvailable_ = newRenderAvailable;
        scriptAvailable_ = newScriptAvailable;
        emit changed();
    }
    try {
        divisi::GatewayOptions options;
        options.runtimeDirectory = selectedRuntimeDirectory();
        options.allowedPeerUid = static_cast<std::uint32_t>(::getuid());
        options.capabilities = hostCapabilities_;
        setInlineMedia(options.capabilities,
                       hasInlineMedia(hostCapabilities_) && mediaChunkAvailable_);
        if (!hostCapabilities_.structuredData)
            throw std::runtime_error("structuredData is required for local JSON-RPC");
        options.findAvailable = true;
        options.observationsAvailable = observationsAvailable_;
        options.analyzeAvailable = observationsAvailable_;
        options.tapAvailable = tapAvailable_;
        options.compareAvailable = compareAvailable_;
        options.monitorEventCapacity = 256;
        options.renderAvailable = renderAvailable_;
        options.executeAvailable = scriptAvailable_;
        options.mediaChunkAvailable = mediaChunkAvailable_;
        setRuntimeEpoch(options, static_cast<std::uint64_t>(epoch_));
        if (anonymousPolicy_ != QStringLiteral("grantsOnly") &&
            !branches_.contains(QStringLiteral("main")))
            throw std::runtime_error("selected anonymous profile requires an existing main branch");

        const bool cliLegacy = explicitlyEnabled_ &&
                               anonymousPolicy_ == QStringLiteral("legacyCandidates");
        const bool grantRequired = anonymousPolicy_ == QStringLiteral("grantsOnly");
        if (!setRequireGrant(options, grantRequired))
            throw std::runtime_error("gateway runtime lacks the required grant policy support");
        if (cliLegacy || grantRequired) {
            if (!setDefaultScope(options, std::nullopt))
                throw std::runtime_error("gateway runtime lacks the required default policy support");
        } else {
            divisi::GatewayScope anonymousScope;
            anonymousScope.media = divisi::GatewayCapabilities{false, false, true, false, false};
            anonymousScope.readableBranches.insert("main");
            anonymousScope.permissions.insert(divisi::Permission::readProject);
            if (anonymousPolicy_ == QStringLiteral("privateCandidates")) {
                anonymousScope.permissions.insert(divisi::Permission::createBranch);
                anonymousScope.permissions.insert(divisi::Permission::writeBranch);
                anonymousScope.permissions.insert(divisi::Permission::rewind);
            }
            setInlineMedia(anonymousScope, false);
            if (!setDefaultScope(options, std::move(anonymousScope)))
                throw std::runtime_error("gateway runtime lacks explicit anonymous-scope support");
        }

        const auto dispatch = dispatcher_;
        const std::weak_ptr<SharedState> weak(shared_);
        const std::uint64_t runtimeEpoch = epoch_;
        const std::uint64_t runtimeGeneration =
            shared_->runtimeGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        {
            std::lock_guard lock(shared_->releaseClientMutex);
            shared_->maxPendingDisconnectCleanups = options.maxConnections;
        }
        auto clientTerminalHandler = [weak](std::string clientId, std::string reason,
                                            std::uint64_t releasedEpoch,
                                            bool reconnectable) {
            const auto state = weak.lock();
            if (!state || !state->alive.load(std::memory_order_acquire) ||
                clientId.empty() || clientId.size() > 128 ||
                (reason != "GRANT_REVOKED" && reason != "PROJECT_REPLACED" &&
                 reason != "SERVICE_STOPPED")) return;
            const bool projectBarrier = reason == "PROJECT_REPLACED" ||
                state->projectReplacementInProgress.load(std::memory_order_acquire);
            {
                std::lock_guard lock(state->releaseClientMutex);
                const auto key = std::pair{releasedEpoch, clientId};
                const auto found = state->clientConnectionStates.find(key);
                if (found != state->clientConnectionStates.end()) {
                    state->activeClientConnections -= std::min(
                        state->activeClientConnections, found->second.activeConnections);
                    if (found->second.cleanupPending && state->pendingDisconnectCleanups != 0)
                        --state->pendingDisconnectCleanups;
                    state->clientConnectionStates.erase(found);
                }
                if (projectBarrier)
                    state->pendingProjectReleases[key] = reconnectable;
                else
                    state->pendingTerminalClientCleanups[key] = reconnectable;
            }
            if (reconnectable) {
                std::lock_guard lock(state->activityMutex);
                state->revokedClientIds.insert(clientId);
            }
            if (projectBarrier) return;
            auto* application = QCoreApplication::instance();
            if (!application) return;
            QMetaObject::invokeMethod(application,
                [weak, clientId = std::move(clientId), reason = std::move(reason),
                 releasedEpoch, reconnectable]() mutable {
                    const auto current = weak.lock();
                    if (!current || !current->alive.load(std::memory_order_acquire) ||
                        !current->controller) return;
                    emit current->controller->releaseClientRequested(
                        fromUtf8(clientId), fromUtf8(reason), static_cast<quint64>(releasedEpoch),
                        reconnectable);
                }, Qt::QueuedConnection);
        };
        if (!setClientTerminalHandler(options, std::move(clientTerminalHandler)))
            throw std::runtime_error("gateway runtime lacks the typed Session release lifecycle callback");

        auto clientConnectionAdmissionHandler = [weak](
            std::string_view clientId, std::uint64_t projectEpoch, bool reconnectable) {
            (void)reconnectable;
            const auto state = weak.lock();
            if (!state || !state->alive.load(std::memory_order_acquire) ||
                clientId.empty() || clientId.size() > 128 ||
                state->epoch.load(std::memory_order_acquire) != projectEpoch) return false;
            const auto key = std::pair{projectEpoch, std::string(clientId)};
            std::lock_guard lock(state->releaseClientMutex);
            const auto capacity = state->maxPendingDisconnectCleanups;
            const auto active = state->activeClientConnections;
            const auto pending = state->pendingDisconnectCleanups;
            const auto queued = state->queuedLifecycleCallbacks;
            const auto terminal = state->pendingTerminalClientCleanups.size();
            if (active >= capacity || pending >= capacity - active ||
                queued >= capacity - active - pending ||
                terminal >= capacity - active - pending - queued)
                return false;
            const auto found = state->clientConnectionStates.find(key);
            return found == state->clientConnectionStates.end() ||
                   (!found->second.cleanupPending && !found->second.cleanupInProgress);
        };
        if (!setClientConnectionAdmissionHandler(options,
                                                  std::move(clientConnectionAdmissionHandler)))
            throw std::runtime_error("gateway runtime lacks bounded client lifecycle admission");

        auto clientConnectionHandler = [weak, runtimeGeneration](
            divisi::GatewayClientConnectionEvent event) mutable {
            const auto state = weak.lock();
            if (!state || !state->alive.load(std::memory_order_acquire) ||
                (event.reconnectable &&
                 state->runtimeGeneration.load(std::memory_order_acquire) != runtimeGeneration) ||
                event.clientId.empty() || event.clientId.size() > 128 ||
                event.generation == 0) return;
            if (event.reconnectable) {
                std::lock_guard lock(state->activityMutex);
                if (state->revokedClientIds.contains(event.clientId)) return;
            }
            const auto key = std::pair{event.projectEpoch, event.clientId};
            auto* application = event.activeConnections == 0
                ? QCoreApplication::instance() : nullptr;
            {
                std::lock_guard lock(state->releaseClientMutex);
                const auto found = state->clientConnectionStates.find(key);
                if (found != state->clientConnectionStates.end() &&
                    found->second.generation >= event.generation) return;
                const std::size_t previousActive = found == state->clientConnectionStates.end()
                    ? 0 : found->second.activeConnections;
                const bool previousCleanupPending = found != state->clientConnectionStates.end() &&
                    found->second.cleanupPending;
                if (event.activeConnections >= previousActive) {
                    state->activeClientConnections += event.activeConnections - previousActive;
                } else {
                    state->activeClientConnections -= std::min(
                        state->activeClientConnections, previousActive - event.activeConnections);
                }
                if (previousCleanupPending && event.activeConnections != 0 &&
                    state->pendingDisconnectCleanups != 0) --state->pendingDisconnectCleanups;
                SharedState::ClientConnectionState next;
                next.generation = event.generation;
                next.activeConnections = event.activeConnections;
                next.reconnectable = event.reconnectable;
                next.cleanupPending = event.activeConnections == 0;
                if (next.cleanupPending && !previousCleanupPending)
                    ++state->pendingDisconnectCleanups;
                if (next.cleanupPending && application)
                    ++state->queuedLifecycleCallbacks;
                state->clientConnectionStates[key] = next;
            }
            if (event.activeConnections != 0) return;
            if (!application) return;
            const bool queued = QMetaObject::invokeMethod(application,
                [weak, runtimeGeneration, event = std::move(event)]() mutable {
                    const auto current = weak.lock();
                    if (!current) return;
                    {
                        std::lock_guard lock(current->releaseClientMutex);
                        if (current->queuedLifecycleCallbacks != 0)
                            --current->queuedLifecycleCallbacks;
                    }
                    if (!current->alive.load(std::memory_order_acquire) ||
                        (event.reconnectable &&
                         current->runtimeGeneration.load(std::memory_order_acquire) != runtimeGeneration))
                        return;
                    const auto key = std::pair{event.projectEpoch, event.clientId};
                    {
                        std::lock_guard lock(current->releaseClientMutex);
                        const auto found = current->clientConnectionStates.find(key);
                        if (found == current->clientConnectionStates.end() ||
                            found->second.generation != event.generation ||
                            found->second.activeConnections != 0 ||
                            !found->second.cleanupPending) return;
                    }
                    auto* controller = current->controller.data();
                    if (!controller) return;
                    emit controller->disconnectClientRequested(
                        fromUtf8(event.clientId), static_cast<quint64>(event.projectEpoch),
                        static_cast<quint64>(event.generation), event.reconnectable);
                }, Qt::QueuedConnection);
            if (!queued) {
                std::lock_guard lock(state->releaseClientMutex);
                if (state->queuedLifecycleCallbacks != 0)
                    --state->queuedLifecycleCallbacks;
            }
        };
        if (!setClientConnectionHandler(options, std::move(clientConnectionHandler)))
            throw std::runtime_error("gateway runtime lacks the transient client lifecycle callback");

        auto activityHandler = [weak, runtimeGeneration](divisi::GatewayActivityEvent event) mutable {
            const auto state = weak.lock();
            if (!state || !state->alive.load(std::memory_order_acquire) ||
                state->runtimeGeneration.load(std::memory_order_acquire) != runtimeGeneration) return;
            const auto focusGeneration = state->focusGeneration.load(std::memory_order_acquire);
            auto* application = QCoreApplication::instance();
            if (!application) return;
            bool scheduleDrain = false;
            {
                std::lock_guard lock(state->activityMutex);
                if (state->runtimeGeneration.load(std::memory_order_acquire) != runtimeGeneration) return;
                if (state->revokedClientIds.contains(event.clientId)) return;
                if (state->activityQueue.size() >= maxPendingActivityEvents) {
                    auto oldest = std::find_if(state->activityQueue.begin(), state->activityQueue.end(),
                        [](const auto& queued) {
                            return queued.event.kind == divisi::GatewayActivityKind::rpcResponse;
                        });
                    if (oldest == state->activityQueue.end()) {
                        oldest = std::find_if(state->activityQueue.begin(), state->activityQueue.end(),
                            [](const auto& queued) {
                                return queued.event.kind == divisi::GatewayActivityKind::focusUpdated;
                            });
                    }
                    if (oldest == state->activityQueue.end()) oldest = state->activityQueue.begin();
                    if (oldest != state->activityQueue.end()) state->activityQueue.erase(oldest);
                    state->activityOverflowed = true;
                }
                state->activityQueue.push_back({std::move(event), focusGeneration});
                if (!state->activityDrainScheduled) {
                    state->activityDrainScheduled = true;
                    scheduleDrain = true;
                }
            }
            if (!scheduleDrain) return;
            QMetaObject::invokeMethod(application,
                [weak, runtimeGeneration] {
                    const auto current = weak.lock();
                    if (!current || !current->alive.load(std::memory_order_acquire) ||
                        current->runtimeGeneration.load(std::memory_order_acquire) != runtimeGeneration ||
                        !current->controller) return;
                    current->controller->drainGatewayActivity(runtimeGeneration);
                }, Qt::QueuedConnection);
        };
        options.activityHandler = std::move(activityHandler);

        gateway_ = divisi::LocalGateway::start(std::move(options),
            [weak, dispatch, runtimeEpoch, runtimeGeneration](
                nlohmann::json request, divisi::ClientContext client,
                std::stop_token stopToken, divisi::GatewayCompletion completion) mutable {
                const auto state = weak.lock();
                if (!state || !state->alive.load(std::memory_order_acquire)) {
                    completion(staleEpochResponse(request));
                    return;
                }
                if (state->epoch.load(std::memory_order_acquire) != runtimeEpoch ||
                    state->runtimeGeneration.load(std::memory_order_acquire) != runtimeGeneration) {
                    completion(staleEpochResponse(request));
                    return;
                }
                if (stopToken.stop_requested()) {
                    completion(cancelledResponse(request));
                    return;
                }
                auto checkedCompletion = [weak, runtimeEpoch, runtimeGeneration, request,
                                          completion = std::move(completion)](nlohmann::json response) mutable {
                    const auto current = weak.lock();
                    if (!current || !current->alive.load(std::memory_order_acquire) ||
                        current->epoch.load(std::memory_order_acquire) != runtimeEpoch ||
                        current->runtimeGeneration.load(std::memory_order_acquire) != runtimeGeneration) {
                        completion(staleEpochResponse(request));
                        return;
                    }
                    completion(std::move(response));
                };
                dispatch(std::move(request), std::move(client), runtimeEpoch,
                         std::move(stopToken), std::move(checkedCompletion));
            });
        const auto socket = gateway_->socketPath();
        socketPath_ = fromUtf8(socket.string());
        running_ = true;
        busy_ = false;
        errorText_.clear();
        statusText_ = QStringLiteral("本地网关已启动：%1；策略：%2")
                          .arg(socketPath_, policyLabel(anonymousPolicy_));
        capabilities_ = makeCapabilitiesProjection();
        emit changed();
    } catch (const std::exception& exception) {
        gateway_.reset();
        running_ = false;
        socketPath_.clear();
        setError(QStringLiteral("无法安全启动本地网关：%1").arg(QString::fromUtf8(exception.what())));
    }
}

void AccessController::shutdownRuntime(bool clearActivity) {
    advanceAuthorityEpoch();
    shared_->runtimeGeneration.fetch_add(1, std::memory_order_acq_rel);
    shared_->focusGeneration.fetch_add(1, std::memory_order_acq_rel);
    monitorSnapshotChangeTimer_.stop();
    monitorSnapshotHeartbeatTimer_.stop();
    {
        std::lock_guard lock(shared_->activityMutex);
        shared_->activityQueue.clear();
        shared_->revokedClientIds.clear();
        shared_->activityDrainScheduled = false;
        shared_->activityOverflowed = false;
    }
    if (gateway_) {
        gateway_->stop();
        gateway_.reset();
    }
    for (auto& grant : grantRecords_) scrub(grant.token);
    grantRecords_.clear();
    grants_ = {};
    presenters_ = {};
    focusSequences_.clear();
    focusRecords_.clear();
    focusSequenceOrder_.clear();
    activeSessions_.clear();
    sessionClientIds_.clear();
    revokedClientIds_.clear();
    if (clearActivity) activity_ = {};
    socketPath_.clear();
    running_ = false;
    busy_ = false;
    capabilities_ = makeCapabilitiesProjection();
}

void AccessController::advanceAuthorityEpoch() noexcept {
    if (authorityEpoch_ >= std::numeric_limits<quint64>::max()) return;
    ++authorityEpoch_;
    emit authorityEpochChanged();
}
void AccessController::clearStudioSnapshot() {
    monitorSnapshotChangeTimer_.stop();
    monitorSnapshotHeartbeatTimer_.stop();
    latestStudioSnapshot_ = {};
    lastPublishedStudioSnapshot_ = {};
    referenceTrackCacheProjectId_.clear();
    referenceTrackCacheRevision_.clear();
    referenceTrackIds_.clear();
    lastMonitorSnapshotPublishMs_ = -1;
}

bool AccessController::hasSharedMonitorGrantForBranch(const QString& branch) const {
    if (branch.isEmpty()) return false;
    const std::string branchName = utf8(branch);
    return std::any_of(grantRecords_.begin(), grantRecords_.end(),
        [this, &branchName](const GrantRecord& grant) {
            return grant.epoch == epoch_ && grant.scope.sharedMonitor &&
                   grant.scope.readableBranches.contains(branchName);
        });
}

void AccessController::configureMonitorSnapshotPublishing() {
    const QString branch = latestStudioSnapshot_.value(QStringLiteral("branch")).toString();
    if (!running_ || !gateway_ || latestStudioSnapshot_.isEmpty() ||
        !hasSharedMonitorGrantForBranch(branch)) {
        monitorSnapshotChangeTimer_.stop();
        monitorSnapshotHeartbeatTimer_.stop();
        return;
    }
    if (!monitorSnapshotHeartbeatTimer_.isActive())
        monitorSnapshotHeartbeatTimer_.start();
}

void AccessController::publishCurrentMonitorSnapshot(bool force) {
    if (!running_ || !gateway_ || latestStudioSnapshot_.isEmpty()) return;
    QObject* studio = parent();
    if (!studio) {
        clearStudioSnapshot();
        return;
    }
    const QJsonObject project = studio->property("project").value<QJsonObject>();
    QObject* review = studio->property("review").value<QObject*>();
    if (!review || review->property("blind").toBool()) {
        clearStudioSnapshot();
        return;
    }

    const QString branch = studio->property("branchName").toString();
    const QString revision = studio->property("revisionId").toString();
    const QString projectId = project.value(QStringLiteral("id")).toString();
    const double sampleRate = project.value(QStringLiteral("sample_rate")).toDouble();
    const auto snapshotEpoch = latestStudioSnapshot_.value(QStringLiteral("project_epoch")).toDouble(-1);
    if (projectRoot_.isEmpty() || branch.isEmpty() || revision.isEmpty() ||
        !branches_.contains(branch) || snapshotEpoch != static_cast<double>(epoch_) ||
        studio->property("projectEpoch").toULongLong() != epoch_ ||
        latestStudioSnapshot_.value(QStringLiteral("branch")).toString() != branch ||
        latestStudioSnapshot_.value(QStringLiteral("revision")).toString() != revision ||
        latestStudioSnapshot_.value(QStringLiteral("project_id")).toString() != projectId ||
        latestStudioSnapshot_.value(QStringLiteral("sample_rate")).toDouble(-1) != sampleRate) {
        clearStudioSnapshot();
        return;
    }
    if (!hasSharedMonitorGrantForBranch(branch)) {
        configureMonitorSnapshotPublishing();
        return;
    }

    QJsonObject snapshot = latestStudioSnapshot_;
    const bool otherMonitoring = review->property("monitorActive").toBool() ||
        review->property("tapBusy").toBool() || review->property("analysisBusy").toBool();
    if (otherMonitoring) {
        snapshot.remove(QStringLiteral("selected_track_id"));
        snapshot.remove(QStringLiteral("selected_clip_id"));
        snapshot.remove(QStringLiteral("reference_context"));
        snapshot.remove(QStringLiteral("transport"));
        snapshot.remove(QStringLiteral("meters"));
    }
    if (!otherMonitoring && snapshot.contains(QStringLiteral("reference_context"))) {
        QJsonObject context = snapshot.value(QStringLiteral("reference_context")).toObject();
        if (context.contains(QStringLiteral("marker_frame"))) {
            const auto safeExactInteger = [](const QJsonValue& value, double minimum,
                                             double maximum, double& result) {
                if (!value.isDouble()) return false;
                result = value.toDouble();
                return std::isfinite(result) && result >= minimum && result <= maximum &&
                    std::floor(result) == result;
            };
            const QJsonObject analysis = review->property("analysis").value<QJsonObject>();
            const QJsonObject provenance =
                review->property("analysisProvenance").value<QJsonObject>();
            const QJsonObject requested =
                provenance.value(QStringLiteral("requestedContext")).toObject();
            const QJsonObject signal = analysis.value(QStringLiteral("signal")).toObject();
            double markerFrame = 0.0;
            double resultStart = 0.0;
            double resultEnd = 0.0;
            double resultRate = 0.0;
            constexpr double maxExactInteger = 9007199254740991.0;
            const QString trackId = context.value(QStringLiteral("track_id")).toString();
            const bool currentReferenceTap =
                safeExactInteger(context.value(QStringLiteral("marker_frame")), 0.0,
                                 maxExactInteger, markerFrame) &&
                referenceTrackCacheProjectId_ == projectId &&
                referenceTrackCacheRevision_ == revision &&
                referenceTrackIds_.contains(utf8(trackId)) &&
                !review->property("analysisStale").toBool() &&
                analysis.value(QStringLiteral("state")).toString() == QStringLiteral("completed") &&
                analysis.value(QStringLiteral("branch")).toString() == branch &&
                analysis.value(QStringLiteral("revision")).toString() == revision &&
                analysis.value(QStringLiteral("project_id")).toString() == projectId &&
                analysis.value(QStringLiteral("projectEpoch")).toDouble(-1.0) ==
                    static_cast<double>(epoch_) &&
                requested.value(QStringLiteral("context")).toString() ==
                    QStringLiteral("reference") &&
                signal.value(QStringLiteral("kind")).toString() == QStringLiteral("track") &&
                signal.value(QStringLiteral("track_id")).toString() == trackId &&
                safeExactInteger(analysis.value(QStringLiteral("frame_start")), 0.0,
                                 maxExactInteger, resultStart) &&
                safeExactInteger(analysis.value(QStringLiteral("frame_end")), 1.0,
                                 maxExactInteger, resultEnd) &&
                safeExactInteger(analysis.value(QStringLiteral("sample_rate")), 8000.0,
                                 768000.0, resultRate) &&
                resultRate == sampleRate && resultEnd > resultStart &&
                markerFrame >= resultStart && markerFrame < resultEnd;
            if (!currentReferenceTap) {
                context.remove(QStringLiteral("marker_frame"));
                snapshot.insert(QStringLiteral("reference_context"), context);
            }
        }
    }
    const qint64 now = monitorSnapshotClock_.elapsed();
    if (!force && lastMonitorSnapshotPublishMs_ >= 0 &&
        now - lastMonitorSnapshotPublishMs_ < 250) {
        if (!monitorSnapshotChangeTimer_.isActive())
            monitorSnapshotChangeTimer_.start(
                static_cast<int>(250 - (now - lastMonitorSnapshotPublishMs_)));
        return;
    }
    if (!force && snapshot == lastPublishedStudioSnapshot_) return;

    Json event{
        {"kind", "studio_snapshot"},
        {"project_epoch", static_cast<std::uint64_t>(epoch_)},
        {"branch", utf8(branch)},
        {"revision", utf8(revision)},
        {"project_id", utf8(projectId)},
        {"sample_rate", static_cast<std::uint64_t>(sampleRate)},
        {"loop_enabled", studio->property("loopEnabled").toBool()},
    };

    if (const auto clock = clockFromJson(project)) {
        const double loopStart = studio->property("loopStartQuarterNotes").toDouble();
        const double loopEnd = studio->property("loopEndQuarterNotes").toDouble();
        if (std::isfinite(loopStart) && std::isfinite(loopEnd) &&
            loopStart >= 0.0 && loopEnd > loopStart) {
            try {
                const std::uint64_t frameStart =
                    clock->frame_at_qn(static_cast<long double>(loopStart));
                const std::uint64_t frameEnd =
                    clock->frame_at_qn(static_cast<long double>(loopEnd));
                constexpr std::uint64_t maxSafeInteger = 9007199254740991ULL;
                if (frameEnd > frameStart && frameEnd <= maxSafeInteger) {
                    event["frame_start"] = frameStart;
                    event["frame_end"] = frameEnd;
                }
            } catch (const std::exception&) {
                // A malformed or unrepresentable loop stays absent from the snapshot.
            }
        }
    }
    if (snapshot.contains(QStringLiteral("review_window"))) {
        const QJsonObject window = snapshot.value(QStringLiteral("review_window")).toObject();
        const auto exactInteger = [](const QJsonValue& value, double minimum,
                                     double maximum, double& result) {
            if (!value.isDouble()) return false;
            result = value.toDouble();
            return std::isfinite(result) && result >= minimum && result <= maximum &&
                   std::floor(result) == result;
        };
        constexpr double maxSafeInteger = 9007199254740991.0;
        double frameStart = 0.0;
        double frameEnd = 0.0;
        double reviewRate = 0.0;
        if (exactInteger(window.value(QStringLiteral("frame_start")), 0.0,
                         maxSafeInteger, frameStart) &&
            exactInteger(window.value(QStringLiteral("frame_end")), 1.0,
                         maxSafeInteger, frameEnd) &&
            exactInteger(window.value(QStringLiteral("sample_rate")), 8000.0,
                         768000.0, reviewRate) &&
            reviewRate == sampleRate && frameEnd > frameStart) {
            event["review_window"] = {
                {"frame_start", static_cast<std::uint64_t>(frameStart)},
                {"frame_end", static_cast<std::uint64_t>(frameEnd)},
                {"sample_rate", static_cast<std::uint64_t>(reviewRate)},
            };
        }
    }
    if (snapshot.contains(QStringLiteral("selected_track_id"))) {
        const QString selected = studio->property("selectedTrackId").toString();
        if (!selected.isEmpty() &&
            snapshot.value(QStringLiteral("selected_track_id")).toString() == selected)
            event["selected_track_id"] = utf8(selected);
    }
    if (snapshot.contains(QStringLiteral("selected_clip_id"))) {
        const QString selected = studio->property("selectedClipId").toString();
        if (!selected.isEmpty() &&
            snapshot.value(QStringLiteral("selected_clip_id")).toString() == selected)
            event["selected_clip_id"] = utf8(selected);
    }
    if (snapshot.contains(QStringLiteral("reference_context"))) {
        const QJsonObject context = snapshot.value(QStringLiteral("reference_context")).toObject();
        Json reference{
            {"track_id", utf8(context.value(QStringLiteral("track_id")).toString())},
            {"work_frame", static_cast<std::int64_t>(context.value(QStringLiteral("work_frame")).toDouble())},
            {"reference_frame", static_cast<std::int64_t>(context.value(QStringLiteral("reference_frame")).toDouble())},
            {"offset_frames", static_cast<std::int64_t>(context.value(QStringLiteral("offset_frames")).toDouble())},
        };
        if (context.contains(QStringLiteral("clip_id")))
            reference["clip_id"] = utf8(context.value(QStringLiteral("clip_id")).toString());
        if (context.contains(QStringLiteral("marker_frame")))
            reference["marker_frame"] =
                static_cast<std::uint64_t>(context.value(QStringLiteral("marker_frame")).toDouble());
        event["reference_context"] = std::move(reference);
    }
    if (snapshot.contains(QStringLiteral("transport"))) {
        event["transport"] = {
            {"playing", studio->property("playing").toBool()},
            {"playhead_qn", studio->property("playheadQuarterNotes").toDouble()},
        };
    }
    if (snapshot.contains(QStringLiteral("meters"))) {
        const double left = studio->property("masterPeakLeft").toDouble();
        const double right = studio->property("masterPeakRight").toDouble();
        if (studio->property("capabilities").toJsonObject()
                .value(QStringLiteral("meters_available")).toBool() &&
            std::isfinite(left) && std::isfinite(right) && left >= 0.0 && right >= 0.0 &&
            left <= 64.0 && right <= 64.0) {
            event["meters"] = {{"master_peak_left", left}, {"master_peak_right", right}};
        }
    }

    gateway_->publishMonitorEvent(std::move(event));
    lastPublishedStudioSnapshot_ = std::move(snapshot);
    lastMonitorSnapshotPublishMs_ = now;
    monitorSnapshotChangeTimer_.stop();
}

void AccessController::publishStudioSnapshot(const QJsonObject& input) {
    if (QThread::currentThread() != thread()) {
        (void)QMetaObject::invokeMethod(this,
            [this, input] { publishStudioSnapshot(input); }, Qt::QueuedConnection);
        return;
    }
    QObject* studio = parent();
    if (!studio || projectRoot_.isEmpty()) {
        clearStudioSnapshot();
        return;
    }
    QObject* review = studio->property("review").value<QObject*>();
    if (!review || review->property("blind").toBool()) {
        clearStudioSnapshot();
        return;
    }
    static const QSet<QString> allowedKeys{
        QStringLiteral("kind"), QStringLiteral("project_epoch"), QStringLiteral("branch"),
        QStringLiteral("revision"), QStringLiteral("loop_enabled"),
        QStringLiteral("loop_start_qn"),
        QStringLiteral("loop_end_qn"), QStringLiteral("selected_track_id"),
        QStringLiteral("selected_clip_id"), QStringLiteral("review_window"),
        QStringLiteral("reference_context"), QStringLiteral("transport"),
        QStringLiteral("meters")};
    const auto reject = [this] { clearStudioSnapshot(); };
    for (const auto& key : objectKeys(input)) {
        if (!allowedKeys.contains(key)) {
            reject();
            return;
        }
    }
    if (input.value(QStringLiteral("kind")).toString() != QStringLiteral("studio_snapshot")) {
        reject();
        return;
    }

    const auto safeText = [](const QJsonValue& value, QString& result) {
        if (!value.isString()) return false;
        result = value.toString();
        if (result.isEmpty() || result.size() > 128 || utf8(result).size() > 128) return false;
        for (const QChar character : result) {
            const ushort code = character.unicode();
            if (code <= 0x1f || (code >= 0x7f && code <= 0x9f) ||
                (code >= 0x2028 && code <= 0x202e) ||
                (code >= 0x2066 && code <= 0x2069)) return false;
        }
        return true;
    };
    const auto safeNumber = [](const QJsonValue& value, double minimum, double maximum,
                               double& result) {
        if (!value.isDouble()) return false;
        result = value.toDouble();
        return std::isfinite(result) && result >= minimum && result <= maximum;
    };
    const auto safeInteger = [&safeNumber](const QJsonValue& value, qint64 minimum,
                                           qint64 maximum, qint64& result) {
        double number = 0.0;
        constexpr double maxExactInteger = 9007199254740991.0;
        if (!safeNumber(value, static_cast<double>(minimum),
                        std::min(static_cast<double>(maximum), maxExactInteger), number) ||
            std::floor(number) != number) return false;
        result = static_cast<qint64>(number);
        return true;
    };
    const auto closeEnough = [](double left, double right) {
        return std::isfinite(left) && std::isfinite(right) &&
            std::abs(left - right) <= 1e-9 *
                std::max({1.0, std::abs(left), std::abs(right)});
    };

    double suppliedEpoch = 0.0;
    if (!safeNumber(input.value(QStringLiteral("project_epoch")), 0.0,
                    9007199254740991.0, suppliedEpoch) ||
        std::floor(suppliedEpoch) != suppliedEpoch ||
        static_cast<quint64>(suppliedEpoch) != epoch_ ||
        studio->property("projectEpoch").toULongLong() != epoch_) {
        clearStudioSnapshot();
        return;
    }

    const QJsonObject project = studio->property("project").value<QJsonObject>();
    QString branch;
    QString revision;
    QString projectId;
    double sampleRate = 0.0;
    double loopStart = 0.0;
    double loopEnd = 0.0;
    const double projectSampleRate = project.value(QStringLiteral("sample_rate")).toDouble(-1.0);
    const QString currentBranch = studio->property("branchName").toString();
    const QString currentRevision = studio->property("revisionId").toString();
    const QString currentProjectId = project.value(QStringLiteral("id")).toString();
    if (project.isEmpty() || currentBranch.isEmpty() || currentRevision.isEmpty() ||
        !safeText(QJsonValue(currentProjectId), projectId) || !branches_.contains(currentBranch) ||
        !safeText(input.value(QStringLiteral("branch")), branch) ||
        !safeText(input.value(QStringLiteral("revision")), revision) ||
        !safeNumber(QJsonValue(projectSampleRate), 8000.0, 768000.0, sampleRate) ||
        std::floor(projectSampleRate) != projectSampleRate ||
        std::floor(sampleRate) != sampleRate || branch != currentBranch ||
        revision != currentRevision || !input.value(QStringLiteral("loop_enabled")).isBool() ||
        input.value(QStringLiteral("loop_enabled")).toBool() != studio->property("loopEnabled").toBool() ||
        !safeNumber(input.value(QStringLiteral("loop_start_qn")), 0.0, 1.0e9, loopStart) ||
        !safeNumber(input.value(QStringLiteral("loop_end_qn")), 0.0, 1.0e9, loopEnd) ||
        !closeEnough(loopStart, studio->property("loopStartQuarterNotes").toDouble()) ||
        !closeEnough(loopEnd, studio->property("loopEndQuarterNotes").toDouble())) {
        reject();
        return;
    }

    const bool otherMonitoring = review->property("monitorActive").toBool() ||
        review->property("tapBusy").toBool() || review->property("analysisBusy").toBool();
    QJsonObject normalized{
        {QStringLiteral("kind"), QStringLiteral("studio_snapshot")},
        {QStringLiteral("project_epoch"), static_cast<double>(epoch_)},
        {QStringLiteral("branch"), branch},
        {QStringLiteral("revision"), revision},
        {QStringLiteral("project_id"), projectId},
        {QStringLiteral("sample_rate"), sampleRate},
        {QStringLiteral("loop_enabled"), input.value(QStringLiteral("loop_enabled")).toBool()},
        {QStringLiteral("loop_start_qn"), loopStart},
        {QStringLiteral("loop_end_qn"), loopEnd},
    };

    if (input.contains(QStringLiteral("review_window"))) {
        const QJsonValue windowValue = input.value(QStringLiteral("review_window"));
        static const QSet<QString> windowKeys{
            QStringLiteral("frame_start"), QStringLiteral("frame_end"),
            QStringLiteral("sample_rate")};
        if (!windowValue.isObject()) {
            reject();
            return;
        }
        const QJsonObject window = windowValue.toObject();
        for (const auto& key : objectKeys(window)) {
            if (!windowKeys.contains(key)) {
                reject();
                return;
            }
        }
        qint64 start = 0;
        qint64 end = 0;
        qint64 windowRate = 0;
        const double maxFrames = 9007199254740991.0;
        if (safeInteger(window.value(QStringLiteral("frame_start")), 0,
                        static_cast<qint64>(maxFrames), start) &&
            safeInteger(window.value(QStringLiteral("frame_end")), 1,
                        static_cast<qint64>(maxFrames), end) &&
            safeInteger(window.value(QStringLiteral("sample_rate")), 8000, 768000, windowRate) &&
            end > start && end - start <= windowRate * 3600 &&
            windowRate == static_cast<qint64>(sampleRate)) {
            normalized.insert(QStringLiteral("review_window"), QJsonObject{
                {QStringLiteral("frame_start"), static_cast<double>(start)},
                {QStringLiteral("frame_end"), static_cast<double>(end)},
                {QStringLiteral("sample_rate"), static_cast<double>(windowRate)},
            });
        }
    }

    if (!otherMonitoring) {
        const auto addSelectedId = [&](QStringView key, QStringView studioProperty) {
            if (!input.contains(key.toString())) return true;
            QString supplied;
            if (!safeText(input.value(key.toString()), supplied)) return false;
            const QString current = studio->property(studioProperty.toString().toUtf8().constData()).toString();
            if (!current.isEmpty() && supplied == current)
                normalized.insert(key.toString(), supplied);
            return true;
        };
        if (!addSelectedId(u"selected_track_id", u"selectedTrackId") ||
            !addSelectedId(u"selected_clip_id", u"selectedClipId")) {
            reject();
            return;
        }

        if (input.contains(QStringLiteral("reference_context"))) {
            const QJsonValue referenceValue = input.value(QStringLiteral("reference_context"));
            static const QSet<QString> referenceKeys{
                QStringLiteral("track_id"), QStringLiteral("clip_id"),
                QStringLiteral("marker_frame"), QStringLiteral("work_frame"),
                QStringLiteral("reference_frame"), QStringLiteral("offset_frames")};
            if (!referenceValue.isObject()) {
                reject();
                return;
            }
            const QJsonObject reference = referenceValue.toObject();
            for (const auto& key : objectKeys(reference)) {
                if (!referenceKeys.contains(key)) {
                    reject();
                    return;
                }
            }
            QString trackId;
            QString clipId;
            qint64 workFrame = 0;
            qint64 referenceFrame = 0;
            qint64 offsetFrames = 0;
            constexpr qint64 maxExactInteger = 9007199254740991LL;
            if (safeText(reference.value(QStringLiteral("track_id")), trackId) &&
                safeInteger(reference.value(QStringLiteral("work_frame")), 0,
                            maxExactInteger, workFrame) &&
                safeInteger(reference.value(QStringLiteral("reference_frame")), 0,
                            maxExactInteger, referenceFrame) &&
                safeInteger(reference.value(QStringLiteral("offset_frames")), -maxExactInteger,
                            maxExactInteger, offsetFrames) &&
                referenceFrame - workFrame == offsetFrames) {
                QJsonObject safeReference{
                    {QStringLiteral("track_id"), trackId},
                    {QStringLiteral("work_frame"), static_cast<double>(workFrame)},
                    {QStringLiteral("reference_frame"), static_cast<double>(referenceFrame)},
                    {QStringLiteral("offset_frames"), static_cast<double>(offsetFrames)},
                };
                if (referenceTrackCacheProjectId_ != projectId ||
                    referenceTrackCacheRevision_ != revision) {
                    referenceTrackCacheProjectId_ = projectId;
                    referenceTrackCacheRevision_ = revision;
                    referenceTrackIds_.clear();
                    for (const auto& trackValue :
                         project.value(QStringLiteral("tracks")).toArray()) {
                        const QJsonObject track = trackValue.toObject();
                        if (track.value(QStringLiteral("kind")).toString() ==
                            QStringLiteral("reference")) {
                            const QString id = track.value(QStringLiteral("id")).toString();
                            if (!id.isEmpty() && id.size() <= 128)
                                referenceTrackIds_.insert(utf8(id));
                        }
                    }
                }
                const bool isReferenceTrack = referenceTrackIds_.contains(utf8(trackId));
                if (!isReferenceTrack) {
                    reject();
                    return;
                }
                if (reference.contains(QStringLiteral("clip_id"))) {
                    const QString selectedTrack = studio->property("selectedTrackId").toString();
                    const QString selectedClip = studio->property("selectedClipId").toString();
                    if (!safeText(reference.value(QStringLiteral("clip_id")), clipId) ||
                        clipId != selectedClip || selectedTrack != trackId) {
                        reject();
                        return;
                    }
                    safeReference.insert(QStringLiteral("clip_id"), clipId);
                }
                if (reference.contains(QStringLiteral("marker_frame"))) {
                    qint64 markerFrame = 0;
                    if (safeInteger(reference.value(QStringLiteral("marker_frame")), 0,
                                    maxExactInteger, markerFrame)) {
                        const QJsonObject analysis = review->property("analysis").value<QJsonObject>();
                        const QJsonObject provenance =
                            review->property("analysisProvenance").value<QJsonObject>();
                        const QJsonObject requested =
                            provenance.value(QStringLiteral("requestedContext")).toObject();
                        const QJsonObject signal = analysis.value(QStringLiteral("signal")).toObject();
                        qint64 resultStart = -1;
                        qint64 resultEnd = -1;
                        qint64 resultRate = -1;
                        const bool currentReferenceTap =
                            !review->property("analysisStale").toBool() &&
                            analysis.value(QStringLiteral("state")).toString() ==
                                QStringLiteral("completed") &&
                            analysis.value(QStringLiteral("branch")).toString() == branch &&
                            analysis.value(QStringLiteral("revision")).toString() == revision &&
                            analysis.value(QStringLiteral("project_id")).toString() == projectId &&
                            analysis.value(QStringLiteral("projectEpoch")).toDouble(-1.0) ==
                                static_cast<double>(epoch_) &&
                            requested.value(QStringLiteral("context")).toString() ==
                                QStringLiteral("reference") &&
                            signal.value(QStringLiteral("kind")).toString() == QStringLiteral("track") &&
                            signal.value(QStringLiteral("track_id")).toString() == trackId &&
                            safeInteger(analysis.value(QStringLiteral("frame_start")), 0,
                                        maxExactInteger, resultStart) &&
                            safeInteger(analysis.value(QStringLiteral("frame_end")), 1,
                                        maxExactInteger, resultEnd) &&
                            safeInteger(analysis.value(QStringLiteral("sample_rate")), 8000,
                                        768000, resultRate) &&
                            resultRate == static_cast<qint64>(sampleRate) &&
                            resultEnd > resultStart && markerFrame >= resultStart &&
                            markerFrame < resultEnd;
                        if (currentReferenceTap)
                            safeReference.insert(QStringLiteral("marker_frame"),
                                                 static_cast<double>(markerFrame));
                    }
                }
                normalized.insert(QStringLiteral("reference_context"), safeReference);
            }
        }

        if (input.contains(QStringLiteral("transport"))) {
            const QJsonValue transportValue = input.value(QStringLiteral("transport"));
            static const QSet<QString> transportKeys{
                QStringLiteral("playing"), QStringLiteral("playhead_qn")};
            if (!transportValue.isObject()) {
                reject();
                return;
            }
            const QJsonObject transport = transportValue.toObject();
            for (const auto& key : objectKeys(transport)) {
                if (!transportKeys.contains(key)) {
                    reject();
                    return;
                }
            }
            double playhead = 0.0;
            if (transport.value(QStringLiteral("playing")).isBool() &&
                safeNumber(transport.value(QStringLiteral("playhead_qn")), 0.0, 1.0e9, playhead) &&
                transport.value(QStringLiteral("playing")).toBool() ==
                    studio->property("playing").toBool() &&
                closeEnough(playhead, studio->property("playheadQuarterNotes").toDouble())) {
                normalized.insert(QStringLiteral("transport"), QJsonObject{
                    {QStringLiteral("playing"), transport.value(QStringLiteral("playing")).toBool()},
                    {QStringLiteral("playhead_qn"), playhead},
                });
            }
        }

        if (input.contains(QStringLiteral("meters"))) {
            const QJsonValue metersValue = input.value(QStringLiteral("meters"));
            static const QSet<QString> meterKeys{
                QStringLiteral("master_peak_left"), QStringLiteral("master_peak_right")};
            if (!metersValue.isObject()) {
                reject();
                return;
            }
            const QJsonObject meters = metersValue.toObject();
            for (const auto& key : objectKeys(meters)) {
                if (!meterKeys.contains(key)) {
                    reject();
                    return;
                }
            }
            double left = 0.0;
            double right = 0.0;
            if (safeNumber(meters.value(QStringLiteral("master_peak_left")), 0.0, 64.0, left) &&
                safeNumber(meters.value(QStringLiteral("master_peak_right")), 0.0, 64.0, right) &&
                closeEnough(left, studio->property("masterPeakLeft").toDouble()) &&
                closeEnough(right, studio->property("masterPeakRight").toDouble())) {
                normalized.insert(QStringLiteral("meters"), QJsonObject{
                    {QStringLiteral("master_peak_left"), left},
                    {QStringLiteral("master_peak_right"), right},
                });
            }
        }
    }

    if (normalized == latestStudioSnapshot_) {
        configureMonitorSnapshotPublishing();
        return;
    }
    latestStudioSnapshot_ = std::move(normalized);
    configureMonitorSnapshotPublishing();
    publishCurrentMonitorSnapshot(false);
}
void AccessController::issue(const QJsonObject& input, const QString& absoluteFile) {
    if (QThread::currentThread() != thread()) {
        (void)QMetaObject::invokeMethod(this,
            [this, input, absoluteFile] { issue(input, absoluteFile); },
            Qt::QueuedConnection);
        return;
    }
    if (busy_) {
        setError(QStringLiteral("授权操作正在进行"));
        return;
    }
    if (!running_ || !gateway_) {
        setError(QStringLiteral("请先显式启用本地网关"));
        return;
    }
    busy_ = true;
    emit changed();
    std::string token;
    QString pendingGrantId;
    std::shared_ptr<divisi::JobRevocation> pendingJobRevocation;
    std::optional<divisi::LiveEditScope> pendingLiveEditScope;
    try {
        static const QSet<QString> allowedKeys{
            QStringLiteral("clientIdentity"), QStringLiteral("readableBranches"),
            QStringLiteral("writableBranches"), QStringLiteral("mergeTargets"),
            QStringLiteral("createBranch"), QStringLiteral("rewind"),
            QStringLiteral("observe"), QStringLiteral("sharedMonitor"), QStringLiteral("media"),
            QStringLiteral("exportDirectory"), QStringLiteral("execute"),
            QStringLiteral("liveEditScope")};
        for (const auto& key : objectKeys(input)) {
            if (!allowedKeys.contains(key))
                throw std::invalid_argument((QStringLiteral("不支持或未启用的授权字段：") + key).toStdString());
        }
        const auto identityValue = input.value(QStringLiteral("clientIdentity"));
        if (!identityValue.isString()) throw std::invalid_argument("clientIdentity 必须是显式标识");
        const QString rawIdentity = identityValue.toString();
        const QString identity = rawIdentity.trimmed();
        if (identity.isEmpty() || identity != rawIdentity)
            throw std::invalid_argument("clientIdentity 不能为空或包含首尾空白");
        for (const QChar character : identity) {
            const ushort value = character.unicode();
            if (value <= 0x1f || (value >= 0x7f && value <= 0x9f) ||
                (value >= 0x2028 && value <= 0x202e) ||
                (value >= 0x2066 && value <= 0x2069))
                throw std::invalid_argument("clientIdentity 包含控制字符");
        }
        const std::string identityUtf8 = utf8(identity);
        if (identityUtf8.size() > 128 ||
            identityUtf8.find_first_of("\r\n\0", 0, 3) != std::string::npos)
            throw std::invalid_argument("clientIdentity 超过 128 UTF-8 字节或包含无效字符");

        const QStringList readable = branchArray(input, QStringLiteral("readableBranches"));
        const QStringList writable = branchArray(input, QStringLiteral("writableBranches"));
        const QStringList mergeTargets = branchArray(input, QStringLiteral("mergeTargets"));
        const auto validateBranches = [this](const QStringList& values, const QString& label) {
            for (const auto& branch : values) {
                if (!branches_.contains(branch))
                    throw std::invalid_argument((label + QStringLiteral("包含当前工程中不存在的分支：") + branch).toStdString());
            }
        };
        validateBranches(readable, QStringLiteral("readableBranches"));
        validateBranches(writable, QStringLiteral("writableBranches"));
        validateBranches(mergeTargets, QStringLiteral("mergeTargets"));

        for (const auto& branch : writable) {
            if (branch == QStringLiteral("main"))
                throw std::invalid_argument("不支持直接写入 main；请显式授予 mergeTargets 中的 main");
            if (!readable.contains(branch))
                throw std::invalid_argument("每个可写分支必须同时列入 readableBranches");
        }
        for (const auto& branch : mergeTargets) {
            if (!readable.contains(branch))
                throw std::invalid_argument("每个合并目标必须同时列入 readableBranches");
        }

        const bool createBranch = boolField(input, QStringLiteral("createBranch"));
        const bool rewind = boolField(input, QStringLiteral("rewind"));
        const bool observe = boolField(input, QStringLiteral("observe"));
        const bool sharedMonitor = boolField(input, QStringLiteral("sharedMonitor"));
        if (input.contains(QStringLiteral("liveEditScope"))) {
            const auto value = input.value(QStringLiteral("liveEditScope"));
            if (!value.isObject())
                throw std::invalid_argument("liveEditScope 必须是由宿主 UI 选择生成的对象");
            const QJsonObject object = value.toObject();
            static const QSet<QString> liveKeys{
                QStringLiteral("branch"), QStringLiteral("trackId"),
                QStringLiteral("deviceId"), QStringLiteral("parameterId"),
                QStringLiteral("startQn"), QStringLiteral("endQn"),
                QStringLiteral("operations"), QStringLiteral("mainWriteOptIn"),
                QStringLiteral("confirmedMainWrite")};
            for (const auto& key : objectKeys(object)) {
                if (!liveKeys.contains(key))
                    throw std::invalid_argument("liveEditScope 含有未知字段");
            }
            const auto requiredId = [](const QJsonObject& source, const QString& key) {
                const auto field = source.value(key);
                if (!field.isString())
                    throw std::invalid_argument((key + QStringLiteral(" 必须是已选对象 ID")).toStdString());
                const QString text = field.toString();
                const std::string bytes = utf8(text);
                if (text.isEmpty() || text != text.trimmed() || bytes.size() > 128)
                    throw std::invalid_argument((key + QStringLiteral(" 未通过 ID 校验")).toStdString());
                for (const QChar character : text) {
                    const ushort code = character.unicode();
                    if (code <= 0x1f || (code >= 0x7f && code <= 0x9f) ||
                        (code >= 0x2028 && code <= 0x202e) ||
                        (code >= 0x2066 && code <= 0x2069))
                        throw std::invalid_argument((key + QStringLiteral(" 含有控制字符")).toStdString());
                }
                return text;
            };
            divisi::LiveEditScope liveScope;
            const QString liveBranch = requiredId(object, QStringLiteral("branch"));
            const QString trackId = requiredId(object, QStringLiteral("trackId"));
            if (!branches_.contains(liveBranch) || !readable.contains(liveBranch))
                throw std::invalid_argument("现场编辑分支必须是当前工程中明确可读的分支");
            QObject* studio = parent();
            if (!studio || studio->property("branchName").toString() != liveBranch ||
                studio->property("selectedTrackId").toString() != trackId)
                throw std::invalid_argument("现场范围必须绑定当前 Studio 分支和实际选中轨道");
            const QJsonObject project = studio->property("project").toJsonObject();
            const QJsonArray tracks = project.value(QStringLiteral("tracks")).toArray();
            const auto selectedTrack = std::find_if(tracks.cbegin(), tracks.cend(),
                [&trackId](const QJsonValue& item) {
                    return item.isObject() &&
                        item.toObject().value(QStringLiteral("id")).toString() == trackId;
                });
            if (selectedTrack == tracks.cend())
                throw std::invalid_argument("选中轨道已不在当前工程中");

            liveScope.branch = utf8(liveBranch);
            liveScope.trackId = utf8(trackId);
            const bool hasDevice = object.contains(QStringLiteral("deviceId"));
            const bool hasParameter = object.contains(QStringLiteral("parameterId"));
            if (hasDevice != hasParameter)
                throw std::invalid_argument("设备 ID 和参数 ID 必须同时限定");
            if (hasDevice) {
                const QString deviceId = requiredId(object, QStringLiteral("deviceId"));
                const QString parameterId = requiredId(object, QStringLiteral("parameterId"));
                const QJsonObject track = selectedTrack->toObject();
                bool deviceOnTrack = false;
                for (const auto& item : track.value(QStringLiteral("device_ids")).toArray()) {
                    if (item.isString() && item.toString() == deviceId) deviceOnTrack = true;
                }
                const QJsonArray devices = project.value(QStringLiteral("devices")).toArray();
                const auto device = std::find_if(devices.cbegin(), devices.cend(),
                    [&deviceId](const QJsonValue& item) {
                        return item.isObject() &&
                            item.toObject().value(QStringLiteral("id")).toString() == deviceId;
                    });
                if (!deviceOnTrack || device == devices.cend())
                    throw std::invalid_argument("所选设备不属于现场授权轨道");
                const QString kind = device->toObject().value(QStringLiteral("kind")).toString();
                const QJsonArray specs = studio->property("deviceCatalog").toJsonObject()
                    .value(kind).toArray();
                const bool knownParameter = std::any_of(specs.cbegin(), specs.cend(),
                    [&parameterId](const QJsonValue& item) {
                        if (!item.isObject()) return false;
                        const QJsonObject spec = item.toObject();
                        return spec.value(QStringLiteral("key")).toString() == parameterId &&
                            !spec.value(QStringLiteral("read_only")).toBool() &&
                            !spec.value(QStringLiteral("readOnly")).toBool();
                    });
                if (!knownParameter)
                    throw std::invalid_argument("所选参数不是该设备可写的真实参数");
                liveScope.deviceId = utf8(deviceId);
                liveScope.parameterId = utf8(parameterId);
            }

            const bool hasStart = object.contains(QStringLiteral("startQn"));
            const bool hasEnd = object.contains(QStringLiteral("endQn"));
            if (hasStart != hasEnd)
                throw std::invalid_argument("QN 范围必须同时包含起点和终点");
            if (hasStart) {
                const auto start = parseMusicalTime(object.value(QStringLiteral("startQn")),
                                                    QStringLiteral("startQn"));
                const auto end = parseMusicalTime(object.value(QStringLiteral("endQn")),
                                                  QStringLiteral("endQn"));
                if (start.numerator < 0 || end <= start)
                    throw std::invalid_argument("QN 范围必须是非负且非空的半开区间");
                liveScope.startQn = start;
                liveScope.endQn = end;
                bool matchesSelection = false;
                if (studio->property("loopEnabled").toBool()) {
                    const double loopStart = studio->property("loopStartQuarterNotes").toDouble();
                    const double loopEnd = studio->property("loopEndQuarterNotes").toDouble();
                    matchesSelection = std::isfinite(loopStart) && std::isfinite(loopEnd) &&
                        std::abs(start.quarterNotes() - loopStart) <= 5.0e-10 &&
                        std::abs(end.quarterNotes() - loopEnd) <= 5.0e-10;
                }
                if (!matchesSelection) {
                    const QString clipId = studio->property("selectedClipId").toString();
                    const QJsonArray clips = project.value(QStringLiteral("clips")).toArray();
                    const auto clip = std::find_if(clips.cbegin(), clips.cend(),
                        [&clipId, &trackId](const QJsonValue& item) {
                            return item.isObject() && item.toObject().value(QStringLiteral("id")).toString() == clipId &&
                                item.toObject().value(QStringLiteral("track_id")).toString() == trackId;
                        });
                    if (clip != clips.cend()) {
                        const QJsonObject clipObject = clip->toObject();
                        const auto clipStart = parseMusicalTime(clipObject.value(QStringLiteral("start")),
                                                                QStringLiteral("clip.start"));
                        const auto clipLength = parseMusicalTime(clipObject.value(QStringLiteral("length")),
                                                                 QStringLiteral("clip.length"));
                        matchesSelection = clipLength.numerator > 0 && start == clipStart &&
                            end == clipStart + clipLength;
                    }
                }
                if (!matchesSelection)
                    throw std::invalid_argument("QN 范围必须来自当前活动循环或当前所选片段");
            }

            const auto operations = object.value(QStringLiteral("operations"));
            if (!operations.isArray() || operations.toArray().isEmpty())
                throw std::invalid_argument("现场编辑至少需要一项明确操作");
            for (const auto& item : operations.toArray()) {
                if (!item.isString())
                    throw std::invalid_argument("现场操作名称必须是字符串");
                const QString operation = item.toString();
                if (operation == QStringLiteral("parameter.set"))
                    liveScope.operations.insert(divisi::LiveEditOperation::parameterSet);
                else if (operation == QStringLiteral("automation.points"))
                    liveScope.operations.insert(divisi::LiveEditOperation::automationPoints);
                else if (operation == QStringLiteral("track.notes"))
                    liveScope.operations.insert(divisi::LiveEditOperation::trackNotes);
                else
                    throw std::invalid_argument("现场编辑操作不受支持");
            }
            if (liveScope.operations.size() != static_cast<std::size_t>(operations.toArray().size()))
                throw std::invalid_argument("现场编辑操作不能重复");
            if (hasStart && liveScope.operations.contains(divisi::LiveEditOperation::parameterSet))
                throw std::invalid_argument("限时授权不能允许无时间边界的基础参数写入");
            if (hasDevice && liveScope.operations.contains(divisi::LiveEditOperation::trackNotes))
                throw std::invalid_argument("音符编辑不能与单一设备参数范围混用");
            if (!object.contains(QStringLiteral("mainWriteOptIn")) ||
                !object.contains(QStringLiteral("confirmedMainWrite")))
                throw std::invalid_argument("现场范围必须明确记录主线授权选项");
            liveScope.mainWriteOptIn = boolField(object, QStringLiteral("mainWriteOptIn"));
            liveScope.confirmedMainWrite = boolField(object, QStringLiteral("confirmedMainWrite"));
            if (liveBranch == QStringLiteral("main")) {
                if (!liveScope.mainWriteOptIn || !liveScope.confirmedMainWrite)
                    throw std::invalid_argument("main 现场写入需要单独高风险选择和核对页确认");
            } else if (liveScope.mainWriteOptIn || liveScope.confirmedMainWrite) {
                throw std::invalid_argument("非 main 分支不能申请主线写入授权");
            }
            pendingLiveEditScope = std::move(liveScope);
        }
        bool execute = false;
        if (input.contains(QStringLiteral("execute"))) {
            const auto executeValue = input.value(QStringLiteral("execute"));
            if (!executeValue.isBool() || !executeValue.toBool())
                throw std::invalid_argument("execute 仅接受显式 true；未勾选时必须省略");
            execute = true;
        }
        std::optional<std::filesystem::path> exportDirectory;
        if (input.contains(QStringLiteral("exportDirectory"))) {
            const auto directoryValue = input.value(QStringLiteral("exportDirectory"));
            if (!directoryValue.isString())
                throw std::invalid_argument("exportDirectory 必须是用户明确选择的绝对目录");
            const QString directoryText = directoryValue.toString();
            if (directoryText.isEmpty() || directoryText != directoryText.trimmed())
                throw std::invalid_argument("exportDirectory 未通过安全校验");
            if (!renderAvailable_)
                throw std::invalid_argument("当前工程没有可用的真实渲染提供者");
            exportDirectory = canonicalTrustedExportDirectory(
                fsPath(directoryText), fsPath(projectRoot_), fsPath(absoluteFile),
                selectedRuntimeDirectory());
        }
        if (pendingLiveEditScope &&
            (!writable.isEmpty() || !mergeTargets.isEmpty() || createBranch || rewind ||
             execute || exportDirectory)) {
            throw std::invalid_argument("现场授权不能与通用写入、候选、合并、导出或脚本能力混用");
        }
        if (execute && !scriptAvailable_)
            throw std::invalid_argument("可信脚本隔离环境预检不可用");
        if (execute && !createBranch && writable.isEmpty())
            throw std::invalid_argument("脚本执行需要创建私有候选或明确可写的非 main 分支");
        if (exportDirectory && readable.isEmpty())
            throw std::invalid_argument("导出任务需要明确可读的工程分支");
        if (rewind && !createBranch)
            throw std::invalid_argument("rewind 需要同时显式授予 createBranch");
        if ((createBranch || observe || sharedMonitor) && readable.isEmpty())
            throw std::invalid_argument("创建候选、观测或共享焦点需要明确可读分支");
        if (readable.isEmpty() && writable.isEmpty() && mergeTargets.isEmpty())
            throw std::invalid_argument("至少选择一个明确分支权限");
        if (observe && !observationsAvailable_)
            throw std::invalid_argument("当前工程没有可用的真实观测提供者");

        const auto mediaValue = input.value(QStringLiteral("media"));
        if (!mediaValue.isObject()) throw std::invalid_argument("media 必须逐项明确选择");
        const QJsonObject mediaObject = mediaValue.toObject();
        static const QSet<QString> mediaKeys{
            QStringLiteral("audio"), QStringLiteral("image"), QStringLiteral("structuredData"),
            QStringLiteral("localFileRefs"), QStringLiteral("inlineMedia")};
        for (const auto& key : objectKeys(mediaObject)) {
            if (!mediaKeys.contains(key))
                throw std::invalid_argument((QStringLiteral("不支持的 media 字段：") + key).toStdString());
        }
        divisi::GatewayCapabilities media{};
        media.audio = boolField(mediaObject, QStringLiteral("audio"));
        media.image = boolField(mediaObject, QStringLiteral("image"));
        media.structuredData = boolField(mediaObject, QStringLiteral("structuredData"));
        media.localFileRefs = boolField(mediaObject, QStringLiteral("localFileRefs"));
        const bool inlineMedia = boolField(mediaObject, QStringLiteral("inlineMedia"));
        setInlineMedia(media, inlineMedia);
        if (!media.structuredData)
            throw std::invalid_argument("JSON-RPC 必须显式允许 structuredData");
        if (!hostCapabilities_.structuredData)
            throw std::invalid_argument("主机不支持结构化 JSON-RPC 响应");
        if (media.audio && !hostCapabilities_.audio)
            throw std::invalid_argument("主机没有真实音频媒体传出能力");
        if (media.image && !hostCapabilities_.image)
            throw std::invalid_argument("主机没有真实图像媒体传出能力");
        if (media.localFileRefs && !hostCapabilities_.localFileRefs)
            throw std::invalid_argument("主机不支持本地媒体引用");
        if (inlineMedia && (!hasInlineMedia(hostCapabilities_) || !mediaChunkAvailable_))
            throw std::invalid_argument("主机不支持有界内联媒体交付");
        if ((media.localFileRefs || inlineMedia) && !(media.audio || media.image))
            throw std::invalid_argument("媒体引用或分块权限需要至少一种明确媒体模态");
        if ((media.audio || media.image || media.localFileRefs || inlineMedia) && !observe)
            throw std::invalid_argument("媒体权限需要显式授予 observe");
        if ((media.audio || media.image) && !media.localFileRefs && !inlineMedia)
            throw std::invalid_argument("音频/图像交付必须选择本地引用或已支持的内联媒体");

        divisi::GatewayScope scope;
        scope.media = media;
        scope.sharedMonitor = sharedMonitor;
        for (const auto& branch : readable) scope.readableBranches.insert(utf8(branch));
        for (const auto& branch : writable) scope.writableBranches.insert(utf8(branch));
        for (const auto& branch : mergeTargets) scope.mergeTargets.insert(utf8(branch));
        if (!readable.isEmpty()) scope.permissions.insert(divisi::Permission::readProject);
        if (pendingLiveEditScope) {
            if (pendingLiveEditScope->branch == "main")
                scope.permissions.insert(divisi::Permission::writeMain);
            else
                scope.permissions.insert(divisi::Permission::writeBranch);
            scope.liveEditScope =
                std::make_shared<const divisi::LiveEditScope>(std::move(*pendingLiveEditScope));
        } else if (!writable.isEmpty() || createBranch) {
            scope.permissions.insert(divisi::Permission::writeBranch);
        }
        if (createBranch) scope.permissions.insert(divisi::Permission::createBranch);
        if (rewind) scope.permissions.insert(divisi::Permission::rewind);
        if (!mergeTargets.isEmpty()) scope.permissions.insert(divisi::Permission::merge);
        if (observe) scope.permissions.insert(divisi::Permission::observe);
        if (exportDirectory) scope.permissions.insert(divisi::Permission::render);
        if (execute) scope.permissions.insert(divisi::Permission::execute);
        if (exportDirectory || execute) {
            pendingJobRevocation = std::make_shared<divisi::JobRevocation>();
            auto authority = divisi::JobAuthority::issueForTrustedGate(
                std::move(exportDirectory), execute, pendingJobRevocation);
            if (!authority) throw std::invalid_argument(authority.error().message);
            scope.jobAuthority = std::move(*authority);
            scope.jobRevocation = pendingJobRevocation;
        }

        if (scope.permissions.empty())
            throw std::invalid_argument("授权范围没有可用的权限");
        const divisi::GatewayScope projectionScope = scope;
        GrantRecord record;
        record.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        record.clientIdentity = identity;
        record.scope = projectionScope;
        record.epoch = epoch_;
        const QString id = record.id;
        grantRecords_.reserve(grantRecords_.size() + 1);

        auto issued = gateway_->issueGrant(identityUtf8, std::move(scope));
        token = std::move(issued.token);
        record.clientId = issued.clientId;
        if (record.clientId.empty() || record.clientId.size() > 128)
            throw std::runtime_error("gateway did not return a valid stable grant client ID");
        writeNewGrantFile(fsPath(absoluteFile), fsPath(projectRoot_), token);

        pendingGrantId = id;
        record.token = token;
        try {
            grantRecords_.push_back(std::move(record));
        } catch (...) {
            scrub(record.token);
            throw;
        }
        refreshGrantProjection();
        pendingJobRevocation.reset();
        scrub(token);
        pendingGrantId.clear();
        busy_ = false;
        errorText_.clear();
        statusText_ = QStringLiteral("授权凭据已安全写入用户选择的 0600 新文件");
        advanceAuthorityEpoch();
        emit changed();
        configureMonitorSnapshotPublishing();
        publishCurrentMonitorSnapshot(true);
        emit grantIssued(id);
    } catch (const std::exception& exception) {
        if (pendingJobRevocation) pendingJobRevocation->revoke();
        if (!token.empty() && gateway_) (void)gateway_->revokeGrant(token);
        scrub(token);
        if (!pendingGrantId.isEmpty()) {
            const auto failed = std::find_if(grantRecords_.begin(), grantRecords_.end(),
                [&pendingGrantId](const GrantRecord& grant) { return grant.id == pendingGrantId; });
            if (failed != grantRecords_.end()) {
                scrub(failed->token);
                grantRecords_.erase(failed);
                try {
                    refreshGrantProjection();
                } catch (...) {
                    grants_ = {};
                }
            }
        }
        busy_ = false;
        setError(QString::fromUtf8(exception.what()));
    }
    catch (...) {
        if (pendingJobRevocation) pendingJobRevocation->revoke();
        if (!token.empty() && gateway_) (void)gateway_->revokeGrant(token);
        scrub(token);
        if (!pendingGrantId.isEmpty()) {
            const auto failed = std::find_if(grantRecords_.begin(), grantRecords_.end(),
                [&pendingGrantId](const GrantRecord& grant) { return grant.id == pendingGrantId; });
            if (failed != grantRecords_.end()) {
                scrub(failed->token);
                grantRecords_.erase(failed);
                try {
                    refreshGrantProjection();
                } catch (...) {
                    grants_ = {};
                }
            }
        }
        busy_ = false;
        setError(QStringLiteral("签发授权时发生未知错误；凭据已撤销"));
    }
}

void AccessController::revoke(const QString& id) {
    const auto found = std::find_if(grantRecords_.begin(), grantRecords_.end(),
        [&id](const GrantRecord& grant) { return grant.id == id; });
    if (found == grantRecords_.end()) {
        setError(QStringLiteral("授权已不存在或已撤销"));
        return;
    }

    const std::string revokedClientId = found->clientId;
    if (!revokedClientId.empty()) {
        revokedClientIds_.insert(revokedClientId);
        {
            std::lock_guard lock(shared_->activityMutex);
            shared_->revokedClientIds.insert(revokedClientId);
            for (auto queued = shared_->activityQueue.begin();
                 queued != shared_->activityQueue.end();) {
                if (queued->event.clientId == revokedClientId)
                    queued = shared_->activityQueue.erase(queued);
                else
                    ++queued;
            }
        }

        std::set<std::string, std::less<>> revokedSessions;
        for (auto session = sessionClientIds_.begin(); session != sessionClientIds_.end();) {
            if (session->second == revokedClientId) {
                revokedSessions.insert(session->first);
                session = sessionClientIds_.erase(session);
            } else {
                ++session;
            }
        }
        for (const auto& session : revokedSessions) {
            activeSessions_.erase(session);
            focusRecords_.erase(session);
            focusSequences_.erase(session);
        }
        for (auto session = focusSequenceOrder_.begin();
             session != focusSequenceOrder_.end();) {
            if (revokedSessions.contains(*session))
                session = focusSequenceOrder_.erase(session);
            else
                ++session;
        }
        presenters_ = {};
        for (const auto& [session, presenter] : focusRecords_) {
            (void)session;
            presenters_.append(presenter);
        }
    }

    if (gateway_) (void)gateway_->revokeGrant(found->token);
    scrub(found->token);
    grantRecords_.erase(found);
    refreshGrantProjection();
    configureMonitorSnapshotPublishing();
    errorText_.clear();
    advanceAuthorityEpoch();
    statusText_ = QStringLiteral("授权已撤销；活动连接和进行中的请求已关闭");
    emit changed();
}

void AccessController::refreshGrantProjection() {
    grants_ = {};
    for (const auto& grant : grantRecords_) {
        QJsonArray permissions;
        for (const auto permission : grant.scope.permissions)
            permissions.append(QString::fromStdString(permissionName(permission)));
        QJsonArray readable;
        for (const auto& branch : grant.scope.readableBranches)
            readable.append(fromUtf8(branch));
        QJsonArray writable;
        for (const auto& branch : grant.scope.writableBranches)
            writable.append(fromUtf8(branch));
        QJsonArray mergeTargets;
        for (const auto& branch : grant.scope.mergeTargets)
            mergeTargets.append(fromUtf8(branch));
        QJsonObject media{
            {QStringLiteral("audio"), grant.scope.media.audio},
            {QStringLiteral("image"), grant.scope.media.image},
            {QStringLiteral("structuredData"), grant.scope.media.structuredData},
            {QStringLiteral("localFileRefs"), grant.scope.media.localFileRefs},
            {QStringLiteral("inlineMedia"), hasInlineMedia(grant.scope)}};
        QJsonObject projection{
            {QStringLiteral("id"), grant.id},
            {QStringLiteral("clientIdentity"), grant.clientIdentity},
            {QStringLiteral("readableBranches"), readable},
            {QStringLiteral("writableBranches"), writable},
            {QStringLiteral("mergeTargets"), mergeTargets},
            {QStringLiteral("permissions"), permissions},
            {QStringLiteral("media"), media},
            {QStringLiteral("sharedMonitor"), grant.scope.sharedMonitor},
            {QStringLiteral("epoch"), static_cast<qint64>(grant.epoch)},
        };
        if (grant.scope.liveEditScope) {
            const auto& live = *grant.scope.liveEditScope;
            QJsonObject liveProjection{
                {QStringLiteral("branch"), fromUtf8(live.branch)},
                {QStringLiteral("trackId"), fromUtf8(live.trackId)},
                {QStringLiteral("operations"), projectLiveOperations(live.operations)},
                {QStringLiteral("mainWriteOptIn"), live.mainWriteOptIn},
                {QStringLiteral("confirmedMainWrite"), live.confirmedMainWrite},
            };
            if (live.deviceId) liveProjection.insert(QStringLiteral("deviceId"), fromUtf8(*live.deviceId));
            if (live.parameterId) liveProjection.insert(QStringLiteral("parameterId"), fromUtf8(*live.parameterId));
            if (live.startQn) liveProjection.insert(QStringLiteral("startQn"), projectMusicalTime(*live.startQn));
            if (live.endQn) liveProjection.insert(QStringLiteral("endQn"), projectMusicalTime(*live.endQn));
            projection.insert(QStringLiteral("liveEditScope"), liveProjection);
        }
        grants_.append(projection);

    }
}

void AccessController::setError(QString error) {
    errorText_ = std::move(error);
    statusText_ = QStringLiteral("网关操作失败");
    emit changed();
}

void AccessController::setStatus(QString status) {
    statusText_ = std::move(status);
    emit changed();
}

QJsonObject AccessController::makeCapabilitiesProjection() const {
    return {
        {QStringLiteral("audio"), hostCapabilities_.audio},
        {QStringLiteral("image"), hostCapabilities_.image},
        {QStringLiteral("structuredData"), hostCapabilities_.structuredData},
        {QStringLiteral("localFileRefs"), hostCapabilities_.localFileRefs},
        {QStringLiteral("inlineMedia"), hasInlineMedia(hostCapabilities_) && mediaChunkAvailable_},
        {QStringLiteral("observe"), observationsAvailable_},
        {QStringLiteral("sharedMonitor"), true},
    };
}

std::filesystem::path AccessController::selectedRuntimeDirectory() const {
    if (!runtimeDirectoryOverride_.isEmpty()) {
        const auto path = fsPath(runtimeDirectoryOverride_);
        if (!path.is_absolute()) throw std::invalid_argument("运行时目录必须是绝对路径");
        return path;
    }
    return makePrivateRuntimeDirectory();
}

void AccessController::handleGatewayActivity(const divisi::GatewayActivityEvent& event,
                                            quint64 runtimeGeneration,
                                            quint64 focusGeneration) {
    if (event.projectEpoch != static_cast<std::uint64_t>(epoch_) ||
        shared_->runtimeGeneration.load(std::memory_order_acquire) != runtimeGeneration) return;
    if (event.kind == divisi::GatewayActivityKind::disconnected && event.hostGrant)
        advanceAuthorityEpoch();
    appendActivity(event);
    if (event.kind == divisi::GatewayActivityKind::connected &&
        event.hostGrant && event.sharedMonitor)
        publishCurrentMonitorSnapshot(true);
    if (shared_->focusGeneration.load(std::memory_order_acquire) == focusGeneration)
        applyFocusEvent(event);
}
void AccessController::drainGatewayActivity(quint64 runtimeGeneration) {
    std::deque<SharedState::QueuedActivity> events;
    bool overflowed = false;
    {
        std::lock_guard lock(shared_->activityMutex);
        if (shared_->runtimeGeneration.load(std::memory_order_acquire) != runtimeGeneration) return;
        events.swap(shared_->activityQueue);
        overflowed = shared_->activityOverflowed;
        shared_->activityOverflowed = false;
        shared_->activityDrainScheduled = false;
    }
    for (auto& queued : events)
        handleGatewayActivity(queued.event, runtimeGeneration, queued.focusGeneration);
    if (overflowed) {
        focusSequences_.clear();
        focusRecords_.clear();
        focusSequenceOrder_.clear();
        activeSessions_.clear();
        sessionClientIds_.clear();
        presenters_ = {};
    }
    if (!events.empty() || overflowed) emit changed();
}

void AccessController::appendActivity(const divisi::GatewayActivityEvent& event) {
    QString identity = QStringLiteral("匿名客户端");
    if (event.hostGrant && !event.activityIdentity.empty() &&
        event.activityIdentity != "anonymous") {
        identity = fromUtf8(event.activityIdentity);
        if (identity.size() > 128) identity = QStringLiteral("已授权客户端");
    }

    QString method;
    switch (event.kind) {
    case divisi::GatewayActivityKind::connected:
        method = QStringLiteral("客户端连接");
        break;
    case divisi::GatewayActivityKind::disconnected:
        method = QStringLiteral("客户端断开");
        break;
    case divisi::GatewayActivityKind::focusUpdated:
    case divisi::GatewayActivityKind::focusCleared:
        method = QStringLiteral("gateway.focus");
        break;
    case divisi::GatewayActivityKind::rpcResponse:
        method = safeMethodName(event.method);
        break;
    }

    QString outcome = eventKindName(event.kind);
    if (event.kind == divisi::GatewayActivityKind::rpcResponse) {
        if (event.success) {
            outcome = QStringLiteral("成功");
        } else {
            QString code = fromUtf8(event.code);
            const bool safeCode = !code.isEmpty() && code.size() <= 64 &&
                std::all_of(code.cbegin(), code.cend(), [](QChar character) {
                    const ushort value = character.unicode();
                    return (value >= 'A' && value <= 'Z') ||
                           (value >= 'a' && value <= 'z') ||
                           (value >= '0' && value <= '9') || value == '_';
                });
            if (!safeCode) code = QStringLiteral("ERROR");
            outcome = code.isEmpty() ? QStringLiteral("失败") : QStringLiteral("失败 · %1").arg(code);
        }
    }

    QString timestamp;
    if (event.timestampUnixMs != 0 &&
        event.timestampUnixMs <= static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())) {
        timestamp = QDateTime::fromMSecsSinceEpoch(
            static_cast<qint64>(event.timestampUnixMs)).toUTC().toString(Qt::ISODateWithMs);
    }

    const QJsonObject delivery{
        {QStringLiteral("audio"), deliveryName(event.modalityActivity.audioDelivery)},
        {QStringLiteral("image"), deliveryName(event.modalityActivity.imageDelivery)},
    };
    QJsonObject activity{
        {QStringLiteral("connectionId"), fromUtf8(event.sessionId)},
        {QStringLiteral("clientIdentity"), identity},
        {QStringLiteral("time"), timestamp},
        {QStringLiteral("method"), method},
        {QStringLiteral("outcome"), outcome},
        {QStringLiteral("kind"), eventKindName(event.kind)},
        {QStringLiteral("modalities"), eventModalities(event)},
        {QStringLiteral("delivery"), delivery},
        {QStringLiteral("capabilities"), eventCapabilities(event)},
        {QStringLiteral("heard"), false},
        {QStringLiteral("epoch"), static_cast<qint64>(event.projectEpoch)},
        {QStringLiteral("sequence"), static_cast<double>(event.sequence)},
    };
    if (event.hostGrant && event.success &&
        event.kind == divisi::GatewayActivityKind::rpcResponse &&
        event.method == "commit" && event.liveEditChange &&
        event.branch == event.liveEditChange->branch) {
        QObject* review = parent() ? parent()->property("review").value<QObject*>() : nullptr;
        const bool blind = !review || review->property("blind").toBool();
        const bool authorizedWrite = event.liveEditChange->branch == "main"
            ? event.permissions.contains(divisi::Permission::writeMain)
            : event.permissions.contains(divisi::Permission::writeBranch);
        const auto safeLabel = [](const std::string& raw) -> QString {
            if (raw.empty() || raw.size() > 128) return {};
            const QString text = fromUtf8(raw);
            if (utf8(text) != raw) return {};
            for (const QChar character : text) {
                const ushort code = character.unicode();
                if (code <= 0x1f || (code >= 0x7f && code <= 0x9f) ||
                    (code >= 0x2028 && code <= 0x202e) ||
                    (code >= 0x2066 && code <= 0x2069)) return {};
            }
            return text;
        };
        const auto& change = *event.liveEditChange;
        const QString branch = safeLabel(change.branch);
        const QString trackId = safeLabel(change.trackId);
        const QString revision = safeLabel(event.revision);
        const bool validOperations = !change.operations.empty() &&
            std::all_of(change.operations.cbegin(), change.operations.cend(),
                [](divisi::LiveEditOperation operation) {
                    return operation == divisi::LiveEditOperation::parameterSet ||
                        operation == divisi::LiveEditOperation::automationPoints ||
                        operation == divisi::LiveEditOperation::trackNotes;
                });
        const bool pairedParameter = change.deviceId.has_value() == change.parameterId.has_value();
        const bool pairedRange = change.startQn.has_value() == change.endQn.has_value();
        if (!blind && authorizedWrite && !branch.isEmpty() && !trackId.isEmpty() &&
            !revision.isEmpty() && validOperations && pairedParameter && pairedRange) {
            QJsonObject projected{
                {QStringLiteral("branch"), branch},
                {QStringLiteral("revision"), revision},
                {QStringLiteral("trackId"), trackId},
                {QStringLiteral("operations"), projectLiveOperations(change.operations)},
            };
            if (change.deviceId) {
                const QString deviceId = safeLabel(*change.deviceId);
                const QString parameterId = safeLabel(*change.parameterId);
                if (!deviceId.isEmpty() && !parameterId.isEmpty()) {
                    projected.insert(QStringLiteral("deviceId"), deviceId);
                    projected.insert(QStringLiteral("parameterId"), parameterId);
                } else {
                    projected = {};
                }
            }
            if (change.startQn && change.endQn && *change.endQn > *change.startQn) {
                projected.insert(QStringLiteral("startQn"), projectMusicalTime(*change.startQn));
                projected.insert(QStringLiteral("endQn"), projectMusicalTime(*change.endQn));
            } else if (change.startQn) {
                projected = {};
            }
            if (!projected.isEmpty())
                activity.insert(QStringLiteral("liveEditChange"), projected);
        }
    }
    if (event.sourceMethod)
        activity.insert(QStringLiteral("sourceMethod"), safeMethodName(*event.sourceMethod));
    if (event.kind == divisi::GatewayActivityKind::rpcResponse)
        activity.insert(QStringLiteral("stage"), activityStageName(event.stage));
    activity_.append(activity);
    while (activity_.size() > maxActivityEvents) activity_.removeAt(0);
}

void AccessController::applyFocusEvent(const divisi::GatewayActivityEvent& event) {
    if (event.sessionId.empty()) return;
    const std::string& sessionId = event.sessionId;
    if (!event.clientId.empty() && revokedClientIds_.contains(event.clientId)) return;
    if (!event.clientId.empty()) sessionClientIds_[sessionId] = event.clientId;

    if (event.kind == divisi::GatewayActivityKind::connected)
        activeSessions_.insert(sessionId);

    const auto previous = focusSequences_.find(sessionId);
    if (previous != focusSequences_.end() && event.sequence <= previous->second) return;
    const bool firstForSession = previous == focusSequences_.end();
    focusSequences_[sessionId] = event.sequence;
    if (firstForSession) {
        focusSequenceOrder_.push_back(sessionId);
        while (focusSequenceOrder_.size() > 512) {
            const std::string oldest = std::move(focusSequenceOrder_.front());
            focusSequenceOrder_.pop_front();
            if (!activeSessions_.contains(oldest)) {
                focusSequences_.erase(oldest);
                focusRecords_.erase(oldest);
                sessionClientIds_.erase(oldest);
            }
        }
    }

    bool presentersChanged = false;
    if (event.kind == divisi::GatewayActivityKind::disconnected) {
        activeSessions_.erase(sessionId);
        sessionClientIds_.erase(sessionId);
        presentersChanged = focusRecords_.erase(sessionId) > 0;
    } else if (event.kind == divisi::GatewayActivityKind::focusCleared) {
        presentersChanged = focusRecords_.erase(sessionId) > 0;
    } else if (event.kind == divisi::GatewayActivityKind::focusUpdated) {
        const auto& focus = event.focus;
        activeSessions_.insert(sessionId);
        QJsonObject visibleProject;
        bool visibleRevision = false;
        QString trackId;
        bool validTrack = true;
        if (focus && parent()) {
            visibleRevision =
                parent()->property("branchName").toString() == fromUtf8(focus->branch) &&
                parent()->property("revisionId").toString() == fromUtf8(focus->revision);
            if (visibleRevision) {
                visibleProject = parent()->property("project").value<QJsonObject>();
                if (focus->trackId) {
                    trackId = fromUtf8(*focus->trackId);
                    validTrack = false;
                    for (const auto& item : visibleProject.value(QStringLiteral("tracks")).toArray()) {
                        if (item.toObject().value(QStringLiteral("id")).toString() == trackId) {
                            validTrack = true;
                            break;
                        }
                    }
                }
            }
        }
        const bool authorized = event.hostGrant && event.sharedMonitor && focus &&
            !focus->branch.empty() && !focus->revision.empty() &&
            focus->endFrame > focus->startFrame && validTrack &&
            event.readableBranches.contains(focus->branch) &&
            branches_.contains(fromUtf8(focus->branch));
        if (!authorized) {
            presentersChanged = focusRecords_.erase(sessionId) > 0;
        } else {
            QString label = event.activityIdentity == "anonymous"
                ? QStringLiteral("已授权客户端") : fromUtf8(event.activityIdentity);
            if (label.size() > 128) label = QStringLiteral("已授权客户端");
            QJsonValue startQn(QJsonValue::Null);
            QJsonValue endQn(QJsonValue::Null);
            if (visibleRevision && visibleProject.contains(QStringLiteral("sample_rate"))) {
                if (const auto converted = frameToQuarterNotes(focus->startFrame, visibleProject))
                    startQn = *converted;
                if (const auto converted = frameToQuarterNotes(focus->endFrame, visibleProject))
                    endQn = *converted;
            }
            const QJsonObject presenter{
                {QStringLiteral("id"), fromUtf8(event.sessionId)},
                {QStringLiteral("label"), label},
                {QStringLiteral("branch"), fromUtf8(focus->branch)},
                {QStringLiteral("revision"), fromUtf8(focus->revision)},
                {QStringLiteral("trackId"), trackId},
                {QStringLiteral("startFrame"), frameJson(focus->startFrame)},
                {QStringLiteral("endFrame"), frameJson(focus->endFrame)},
                {QStringLiteral("startQN"), startQn},
                {QStringLiteral("endQN"), endQn},
                {QStringLiteral("sequence"), static_cast<double>(event.sequence)},
                {QStringLiteral("epoch"), static_cast<qint64>(event.projectEpoch)},
            };
            focusRecords_[sessionId] = presenter;
            presentersChanged = true;
        }
    }

    if (presentersChanged) {
        presenters_ = {};
        for (const auto& [id, presenter] : focusRecords_) {
            (void)id;
            presenters_.append(presenter);
        }
    }
}

} // namespace divisi::desktop
