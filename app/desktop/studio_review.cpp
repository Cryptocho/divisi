#include "studio_review.hpp"
#include "review_controller.hpp"
#include "studio_controller.hpp"

#include <QBuffer>
#include <QCryptographicHash>
#include <QIODevice>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMetaObject>
#include <QPointer>

#include <algorithm>
#include <bit>
#include <cmath>
#include <filesystem>
#include <limits>
#include <thread>
#include <utility>

namespace divisi::desktop {
namespace {
using Json = nlohmann::json;

QString qString(const std::string& text) {
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

QJsonObject toQJsonObject(const Json& json) {
    const QByteArray bytes = QByteArray::fromStdString(json.dump());
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    return error.error == QJsonParseError::NoError && document.isObject() ? document.object()
                                                                          : QJsonObject{};
}

Json fromQJsonObject(const QJsonObject& object) {
    const QByteArray bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
    return Json::parse(bytes.constData(), bytes.constData() + bytes.size());
}

QString rpcErrorText(const Json& response) {
    if (!response.is_object() || !response.contains("error"))
        return {};
    const auto& error = response.at("error");
    QString message = qString(error.value("message", std::string("Session 请求失败")));
    if (error.contains("data") && error.at("data").is_object()) {
        const QString code = qString(error.at("data").value("code", std::string{}));
        if (!code.isEmpty())
            message = QStringLiteral("%1：%2").arg(code, message);
    }
    return message;
}

QString pathString(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return QString::fromUtf8(reinterpret_cast<const char*>(text.data()),
                             static_cast<qsizetype>(text.size()));
}
} // namespace

void StudioReview::setOwner(StudioController* owner) noexcept { owner_ = owner; }

bool StudioReview::hasAuditionLease() const noexcept { return auditionLease_.has_value(); }

void StudioReview::cancelJobs(const Host& host) {
    for (const auto& [key, job] : jobs_) {
        (void)key;
        if (job.completed || job.observationId.isEmpty())
            continue;
        cancelObservation(host, job.observationId);
    }
    jobs_.clear();
    imageCache_.clear();
    imageCacheBytes_ = 0;
}

void StudioReview::resetAuditionLease() noexcept { auditionLease_.reset(); }

void StudioReview::cancelObservation(const Host& host, const QString& observationId) const {
    if (!host.session || !host.dispatch || observationId.isEmpty())
        return;
    try {
        (void)host.dispatch(QStringLiteral("observation.cancel"),
                            Json{{"observation_id", observationId.toStdString()}});
    } catch (...) {
    }
}

void StudioReview::postReviewProgress(const QString& method, const QString& requestId,
                                      std::uint64_t epoch, double progress, const QString& status) {
    if (!owner_ || owner_->shuttingDown_.load(std::memory_order_acquire))
        return;
    const QPointer<StudioController> guard(owner_);
    QMetaObject::invokeMethod(
        owner_,
        [guard, method, requestId, epoch, progress, status] {
            if (!guard || !guard->review_)
                return;
            if (method == QStringLiteral("analyze"))
                guard->review_->deliverAnalysisProgress(requestId, epoch, progress, status);
            else
                guard->review_->deliverComparisonProgress(requestId, epoch, progress, status);
        },
        Qt::QueuedConnection);
}

void StudioReview::postReviewResult(const QString& method, const QString& requestId,
                                    std::uint64_t epoch, const QJsonObject& result) {
    if (!owner_ || owner_->shuttingDown_.load(std::memory_order_acquire))
        return;
    const QPointer<StudioController> guard(owner_);
    QMetaObject::invokeMethod(
        owner_,
        [guard, method, requestId, epoch, result] {
            if (!guard || !guard->review_)
                return;
            if (method == QStringLiteral("analyze"))
                guard->review_->deliverAnalysisResult(requestId, epoch, result);
            else
                guard->review_->deliverComparisonResult(requestId, epoch, result);
        },
        Qt::QueuedConnection);
}

void StudioReview::postReviewError(const QString& method, const QString& requestId,
                                   std::uint64_t epoch, const QString& error) {
    if (!owner_ || owner_->shuttingDown_.load(std::memory_order_acquire))
        return;
    const QPointer<StudioController> guard(owner_);
    QMetaObject::invokeMethod(
        owner_,
        [guard, method, requestId, epoch, error] {
            if (!guard || !guard->review_)
                return;
            if (method == QStringLiteral("analyze"))
                guard->review_->deliverAnalysisError(requestId, epoch, error);
            else
                guard->review_->deliverComparisonError(requestId, epoch, error);
        },
        Qt::QueuedConnection);
}

void StudioReview::postReviewCancelled(const QString& method, const QString& requestId,
                                       std::uint64_t epoch) {
    if (!owner_ || owner_->shuttingDown_.load(std::memory_order_acquire))
        return;
    const QPointer<StudioController> guard(owner_);
    QMetaObject::invokeMethod(
        owner_,
        [guard, method, requestId, epoch] {
            if (!guard || !guard->review_)
                return;
            if (method == QStringLiteral("analyze"))
                guard->review_->deliverAnalysisCancelled(requestId, epoch);
            else
                guard->review_->deliverComparisonCancelled(requestId, epoch);
        },
        Qt::QueuedConnection);
}

void StudioReview::postMonitorReport(const QString& groupId, std::uint64_t epoch,
                                     const QJsonObject& report) {
    if (!owner_ || owner_->shuttingDown_.load(std::memory_order_acquire))
        return;
    const QPointer<StudioController> guard(owner_);
    QMetaObject::invokeMethod(
        owner_,
        [guard, groupId, epoch, report] {
            if (guard && guard->review_)
                guard->review_->deliverMonitorReport(groupId, epoch, report);
        },
        Qt::QueuedConnection);
}

void StudioReview::postMonitorPending(const QString& groupId, std::uint64_t epoch,
                                      const QString& kind) {
    if (!owner_ || owner_->shuttingDown_.load(std::memory_order_acquire))
        return;
    const QPointer<StudioController> guard(owner_);
    QMetaObject::invokeMethod(
        owner_,
        [guard, groupId, epoch, kind] {
            if (guard && guard->review_)
                guard->review_->deliverMonitorPending(groupId, epoch, kind);
        },
        Qt::QueuedConnection);
}

void StudioReview::postMonitorTerminalUnavailable(const QString& groupId, std::uint64_t epoch,
                                                  const QString& reason) {
    postMonitorReport(groupId, epoch,
                      QJsonObject{
                          {QStringLiteral("terminal"), true},
                          {QStringLiteral("terminationReason"), reason},
                          {QStringLiteral("requested"), false},
                          {QStringLiteral("audible"), false},
                      });
}

void StudioReview::postMonitorError(const QString& groupId, std::uint64_t epoch,
                                    const QString& error) {
    if (!owner_ || owner_->shuttingDown_.load(std::memory_order_acquire))
        return;
    const QPointer<StudioController> guard(owner_);
    QMetaObject::invokeMethod(
        owner_,
        [guard, groupId, epoch, error] {
            if (guard && guard->review_)
                guard->review_->deliverMonitorError(groupId, epoch, error);
        },
        Qt::QueuedConnection);
}

void StudioReview::postAudibleIdentity(const QString& branch, const QString& revision,
                                       std::uint64_t epoch) {
    if (!owner_ || owner_->shuttingDown_.load(std::memory_order_acquire))
        return;
    const QPointer<StudioController> guard(owner_);
    QMetaObject::invokeMethod(
        owner_,
        [guard, branch, revision, epoch] {
            if (guard && guard->review_)
                guard->review_->deliverAudibleIdentity(branch, revision, epoch);
        },
        Qt::QueuedConnection);
}

void StudioReview::submitJob(const Host& host, const QString& method, const QString& requestId,
                             std::uint64_t epoch, const QJsonObject& input) {
    if (epoch != host.projectEpoch)
        return;
    if (!host.session) {
        postReviewError(method, requestId, epoch, QStringLiteral("工程服务当前不可用"));
        return;
    }
    if (method != QStringLiteral("analyze") && method != QStringLiteral("compare")) {
        postReviewError(method, requestId, epoch, QStringLiteral("不支持此观察任务"));
        return;
    }
    if (!owner_)
        return;
    if (owner_->reviewBlind_.load(std::memory_order_acquire) &&
        method != QStringLiteral("compare")) {
        postReviewError(method, requestId, epoch, QStringLiteral("盲听期间此观察任务不可用"));
        return;
    }
    try {
        Json params = fromQJsonObject(input);
        if (!params.is_object())
            throw std::invalid_argument("invalid review request");
        if (method == QStringLiteral("compare")) {
            const auto signal = params.value("signal", Json::object());
            const std::string kind = signal.value("kind", std::string{});
            const auto outputs = params.value("outputs", Json::array());
            const bool audioRequested =
                outputs.is_array() &&
                std::find(outputs.begin(), outputs.end(), Json("audio")) != outputs.end();
            if (kind != "probe" || audioRequested)
                params["audition_group"] = true;
        }
        const QString root = pathString(host.session->projectRoot());
        const auto service = host.session->state(*host.client);
        Json response = host.dispatch(method, params);
        const QString errorText = rpcErrorText(response);
        if (!errorText.isEmpty()) {
            postReviewError(method, requestId, epoch,
                            host.safeError(response, QStringLiteral("观察请求未能提交")));
            return;
        }
        const Json result = response.value("result", Json::object());
        const std::string providerJob = result.value("job_id", std::string{});
        const std::string observation = result.value("observation_id", providerJob);
        if (!result.is_object() || !result.value("accepted", false) || providerJob.empty() ||
            observation.empty()) {
            postReviewError(method, requestId, epoch, QStringLiteral("观察服务未接受该任务"));
            return;
        }
        ReviewJob job;
        job.requestId = requestId;
        job.method = method;
        job.providerJobId = qString(providerJob);
        job.observationId = qString(observation);
        job.groupId = qString(result.value("group_id", std::string{}));
        job.branch = qString(params.value("branch", service.activeBranch));
        job.revision = qString(params.value("revision", service.headRevision));
        job.projectRoot = root;
        job.epoch = epoch;
        job.frozenRequest = toQJsonObject(params);
        const auto now = std::chrono::steady_clock::now();
        job.deadline = now + std::chrono::minutes(5);
        job.nextPoll = now + std::chrono::milliseconds(80);
        jobs_.insert_or_assign(requestId.toStdString(), std::move(job));
        postReviewProgress(method, requestId, epoch, 0.0, QStringLiteral("queued"));
    } catch (const std::exception& error) {
        postReviewError(
            method, requestId, epoch,
            QStringLiteral("无法提交观察任务：%1").arg(QString::fromUtf8(error.what())));
    }
}

void StudioReview::cancelJob(const Host& host, const QString& method, const QString& requestId,
                             std::uint64_t epoch) {
    const auto found = jobs_.find(requestId.toStdString());
    if (found == jobs_.end() || found->second.epoch != epoch || found->second.method != method)
        return;
    cancelObservation(host, found->second.observationId);
    jobs_.erase(found);
}

void StudioReview::rememberArtifacts(ReviewJob& job, const QJsonObject& result) {
    const auto remember = [&](const QJsonArray& artifacts) {
        for (const auto& value : artifacts) {
            if (!value.isObject())
                continue;
            const QJsonObject descriptor = value.toObject();
            const QString artifactId = descriptor.value(QStringLiteral("artifact_id")).toString();
            const QString mime = descriptor.value(QStringLiteral("mime_type")).toString();
            const qint64 byteCount =
                descriptor.value(QStringLiteral("bytes")).toVariant().toLongLong();
            const QString sha = descriptor.value(QStringLiteral("sha256")).toString();
            if (artifactId.isEmpty() || !mime.contains(QLatin1Char('/')) || byteCount <= 0 ||
                static_cast<std::uint64_t>(byteCount) > 256ULL * 1024ULL * 1024ULL ||
                sha.size() != 64)
                continue;
            ReviewArtifact artifact;
            artifact.mimeType = mime;
            artifact.sha256 = sha;
            artifact.byteCount = static_cast<std::uint64_t>(byteCount);
            artifact.width = descriptor.value(QStringLiteral("width")).toInt();
            artifact.height = descriptor.value(QStringLiteral("height")).toInt();
            job.artifacts.insert_or_assign(artifactId.toStdString(), std::move(artifact));
        }
    };
    if (job.method == QStringLiteral("analyze")) {
        remember(result.value(QStringLiteral("artifacts")).toArray());
        return;
    }
    for (const QJsonValue memberValue : result.value(QStringLiteral("members")).toArray()) {
        remember(memberValue.toObject().value(QStringLiteral("artifacts")).toArray());
    }
}

void StudioReview::pollJobs(const Host& host) {
    if (!host.session || jobs_.empty())
        return;
    const auto now = std::chrono::steady_clock::now();
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        ReviewJob& job = it->second;
        if (job.epoch != host.projectEpoch) {
            ++it;
            continue;
        }
        if (job.completed) {
            if (now >= job.artifactExpiry) {
                if (auditionLease_ && auditionLease_->providerJobId == job.providerJobId)
                    (void)stopAuditionLease(host, false);
                it = jobs_.erase(it);
            } else {
                ++it;
            }
            continue;
        }
        if (now >= job.deadline) {
            cancelObservation(host, job.observationId);
            postReviewError(job.method, job.requestId, job.epoch,
                            QStringLiteral("观察任务超时，已请求取消"));
            it = jobs_.erase(it);
            continue;
        }
        if (now < job.nextPoll) {
            ++it;
            continue;
        }
        job.nextPoll = now + std::chrono::milliseconds(120);
        Json statusResponse;
        try {
            statusResponse =
                host.dispatch(QStringLiteral("observation.status"),
                              Json{{"observation_id", job.observationId.toStdString()}});
        } catch (const std::exception&) {
            postReviewError(job.method, job.requestId, job.epoch,
                            QStringLiteral("无法读取观察任务状态"));
            it = jobs_.erase(it);
            continue;
        }
        const QString statusError = rpcErrorText(statusResponse);
        if (!statusError.isEmpty()) {
            postReviewError(
                job.method, job.requestId, job.epoch,
                host.safeError(statusResponse, QStringLiteral("观察任务已过期或不可用")));
            it = jobs_.erase(it);
            continue;
        }
        const Json status = statusResponse.value("result", Json::object());
        const std::string state = status.value("state", std::string{});
        const double progress = status.value("progress", 0.0);
        if (std::isfinite(progress) && progress != job.lastProgress) {
            job.lastProgress = progress;
            postReviewProgress(job.method, job.requestId, job.epoch, progress,
                               QString::fromStdString(state));
        }
        if (state == "failed") {
            const Json error = status.value("error", Json::object());
            QString message = QString::fromStdString(error.value("message", std::string{}));
            if (message.isEmpty() || message.contains(QLatin1Char('/')) ||
                message.contains(QStringLiteral("file:"), Qt::CaseInsensitive))
                message = QStringLiteral("观察任务执行失败，请检查素材状态与请求参数");
            postReviewError(job.method, job.requestId, job.epoch, message.left(512));
            it = jobs_.erase(it);
            continue;
        }
        if (state == "cancelled") {
            postReviewCancelled(job.method, job.requestId, job.epoch);
            it = jobs_.erase(it);
            continue;
        }
        if (state != "completed") {
            ++it;
            continue;
        }
        Json getResponse;
        try {
            getResponse = host.dispatch(QStringLiteral("observation.get"),
                                        Json{{"observation_id", job.observationId.toStdString()}});
        } catch (...) {
            postReviewError(job.method, job.requestId, job.epoch,
                            QStringLiteral("无法读取已完成的观察结果"));
            it = jobs_.erase(it);
            continue;
        }
        const QString getError = rpcErrorText(getResponse);
        if (!getError.isEmpty()) {
            postReviewError(job.method, job.requestId, job.epoch,
                            host.safeError(getResponse, QStringLiteral("观察结果不可用")));
            it = jobs_.erase(it);
            continue;
        }
        const Json envelope = getResponse.value("result", Json::object());
        const Json output = envelope.value("result", Json::object());
        if (!output.is_object()) {
            postReviewError(job.method, job.requestId, job.epoch,
                            QStringLiteral("观察服务返回了无效结果"));
            it = jobs_.erase(it);
            continue;
        }
        job.result = toQJsonObject(output);
        rememberArtifacts(job, job.result);
        job.completed = true;
        job.artifactExpiry = now + std::chrono::minutes(15);
        job.deadline = job.artifactExpiry;
        job.nextPoll = {};
        postReviewResult(job.method, job.requestId, job.epoch, toQJsonObject(envelope));
        ++it;
    }
}

void StudioReview::postReviewImage(std::function<void(QImage, QString)> completion, QImage image,
                                   QString error, std::uint64_t expectedEpoch,
                                   const QString& expectedRoot) {
    if (!owner_ || owner_->shuttingDown_.load(std::memory_order_acquire) || !completion)
        return;
    const QPointer<StudioController> guard(owner_);
    QMetaObject::invokeMethod(
        owner_,
        [guard, completion = std::move(completion), image = std::move(image),
         error = std::move(error), expectedEpoch, root = expectedRoot]() mutable {
            if (!guard || guard->shuttingDown_.load(std::memory_order_acquire) || !completion)
                return;
            if (guard->projectEpoch() != expectedEpoch ||
                (!root.isEmpty() && guard->projectPath() != root)) {
                completion({}, QStringLiteral("图像请求已过期"));
                return;
            }
            if (guard->reviewBlind_.load(std::memory_order_acquire)) {
                completion({}, QStringLiteral("盲听期间图像不可用"));
                return;
            }
            completion(std::move(image), std::move(error));
        },
        Qt::QueuedConnection);
}

void StudioReview::fetchImage(const Host& host, const QString& jobId, const QString& artifactId,
                              std::uint64_t requestEpoch,
                              std::function<void(QImage, QString)> completion) {
    if (!completion)
        return;
    const QString requestRoot = host.session ? pathString(host.session->projectRoot()) : QString{};
    const auto failImage = [&](QString message) {
        postReviewImage(std::move(completion), {}, std::move(message), requestEpoch, requestRoot);
    };
    if (requestEpoch != host.projectEpoch) {
        failImage(QStringLiteral("图像请求已过期"));
        return;
    }
    if (!host.session || !owner_ || owner_->reviewBlind_.load(std::memory_order_acquire)) {
        failImage(QStringLiteral("当前状态不允许读取分析图像"));
        return;
    }
    ReviewJob* job = nullptr;
    for (auto& [requestId, candidate] : jobs_) {
        (void)requestId;
        if (candidate.providerJobId == jobId) {
            job = &candidate;
            break;
        }
    }
    if (!job || !job->completed || job->epoch != host.projectEpoch ||
        std::chrono::steady_clock::now() >= job->artifactExpiry ||
        job->projectRoot != pathString(host.session->projectRoot())) {
        failImage(QStringLiteral("分析图像已过期或不再属于当前工程"));
        return;
    }
    const auto descriptor = job->artifacts.find(artifactId.toStdString());
    if (descriptor == job->artifacts.end() ||
        !descriptor->second.mimeType.startsWith(QStringLiteral("image/"))) {
        failImage(QStringLiteral("图像工件未登记于此分析任务"));
        return;
    }
    const QString cacheKey = jobId + QLatin1Char('|') + artifactId;
    const auto cached = imageCache_.find(cacheKey.toStdString());
    if (cached != imageCache_.end() && cached->second.projectRoot == job->projectRoot &&
        cached->second.expires > std::chrono::steady_clock::now()) {
        postReviewImage(std::move(completion), cached->second.image, {}, job->epoch,
                        job->projectRoot);
        return;
    }
    const ReviewArtifact artifact = descriptor->second;
    if (artifact.byteCount == 0 || artifact.byteCount > 64ULL * 1024ULL * 1024ULL ||
        artifact.width < 0 || artifact.height < 0 || artifact.width > 4096 ||
        artifact.height > 4096 ||
        (artifact.width > 0 && artifact.height > 0 &&
         static_cast<std::uint64_t>(artifact.width) * static_cast<std::uint64_t>(artifact.height) >
             16'000'000ULL)) {
        failImage(QStringLiteral("图像工件超过宿主安全读取范围"));
        return;
    }
    QByteArray bytes;
    bytes.reserve(static_cast<qsizetype>(artifact.byteCount));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::uint64_t offset = 0;
    while (offset < artifact.byteCount) {
        const std::uint64_t wanted =
            std::min<std::uint64_t>(524288ULL, artifact.byteCount - offset);
        Json response;
        try {
            response = host.dispatch(QStringLiteral("media.chunk"),
                                     Json{
                                         {"job_id", job->providerJobId.toStdString()},
                                         {"artifact_id", artifactId.toStdString()},
                                         {"offset", offset},
                                         {"max_bytes", wanted},
                                     });
        } catch (...) {
            failImage(QStringLiteral("无法读取已授权图像数据"));
            return;
        }
        if (!rpcErrorText(response).isEmpty()) {
            failImage(host.safeError(response, QStringLiteral("图像工件读取失败或已过期")));
            return;
        }
        const Json chunk = response.value("result", Json::object());
        if (chunk.value("job_id", std::string{}) != job->providerJobId.toStdString() ||
            chunk.value("artifact_id", std::string{}) != artifactId.toStdString() ||
            chunk.value("offset", std::uint64_t{}) != offset ||
            chunk.value("total_bytes", std::uint64_t{}) != artifact.byteCount ||
            chunk.value("sha256", std::string{}) != artifact.sha256.toStdString() ||
            chunk.value("mime_type", std::string{}) != artifact.mimeType.toStdString()) {
            failImage(QStringLiteral("图像分块元数据与登记工件不匹配"));
            return;
        }
        const std::string encodedText = chunk.value("data_base64", std::string{});
        if (encodedText.size() > 700000U) {
            failImage(QStringLiteral("图像分块编码超过安全范围"));
            return;
        }
        const QByteArray encoded(encodedText.data(), static_cast<qsizetype>(encodedText.size()));
        const auto decoded =
            QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
        if (!decoded) {
            failImage(QStringLiteral("图像分块不是有效的Base64数据"));
            return;
        }
        const QByteArray part = decoded.decoded;
        if (part.isEmpty() || static_cast<std::uint64_t>(part.size()) > wanted ||
            bytes.size() > static_cast<qsizetype>(artifact.byteCount) - part.size()) {
            failImage(QStringLiteral("图像分块长度超出登记范围"));
            return;
        }
        hash.addData(part);
        bytes.append(part);
        const std::uint64_t nextOffset = chunk.value("next_offset", offset);
        const bool done = chunk.value("done", false);
        if (nextOffset != offset + static_cast<std::uint64_t>(part.size()) ||
            nextOffset <= offset || nextOffset > artifact.byteCount ||
            (done && nextOffset != artifact.byteCount)) {
            failImage(QStringLiteral("图像分块游标无效"));
            return;
        }
        offset = nextOffset;
    }
    if (static_cast<std::uint64_t>(bytes.size()) != artifact.byteCount ||
        QString::fromLatin1(hash.result().toHex()) != artifact.sha256.toLower()) {
        failImage(QStringLiteral("图像工件SHA-256校验失败"));
        return;
    }
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::ReadOnly)) {
        failImage(QStringLiteral("无法打开图像解码缓冲区"));
        return;
    }
    QImageReader reader(&buffer);
    reader.setDecideFormatFromContent(true);
    const QSize size = reader.size();
    if (!size.isValid() || size.width() <= 0 || size.height() <= 0 || size.width() > 4096 ||
        size.height() > 4096 ||
        static_cast<std::uint64_t>(size.width()) * static_cast<std::uint64_t>(size.height()) >
            16'000'000ULL ||
        (artifact.width > 0 && artifact.width != size.width()) ||
        (artifact.height > 0 && artifact.height != size.height())) {
        failImage(QStringLiteral("图像尺寸与安全限制或工件元数据不匹配"));
        return;
    }
    QImage image = reader.read();
    if (image.isNull()) {
        failImage(QStringLiteral("无法解码已授权图像工件"));
        return;
    }
    if (owner_->reviewBlind_.load(std::memory_order_acquire)) {
        failImage(QStringLiteral("盲听期间图像不可用"));
        return;
    }
    const std::size_t imageBytes = static_cast<std::size_t>(image.sizeInBytes());
    const auto previousCache = imageCache_.find(cacheKey.toStdString());
    if (previousCache != imageCache_.end()) {
        imageCacheBytes_ = imageCacheBytes_ > previousCache->second.bytes
                               ? imageCacheBytes_ - previousCache->second.bytes
                               : 0;
    }
    imageCacheBytes_ += imageBytes;
    imageCache_.insert_or_assign(
        cacheKey.toStdString(),
        ImageCacheEntry{image, job->projectRoot, job->artifactExpiry, imageBytes});
    while (imageCache_.size() > 32U || imageCacheBytes_ > 128ULL * 1024ULL * 1024ULL) {
        auto oldest = imageCache_.begin();
        if (oldest == imageCache_.end())
            break;
        imageCacheBytes_ =
            imageCacheBytes_ > oldest->second.bytes ? imageCacheBytes_ - oldest->second.bytes : 0;
        imageCache_.erase(oldest);
    }
    postReviewImage(std::move(completion), std::move(image), {}, job->epoch, job->projectRoot);
}

void StudioReview::fetchImageSafely(const Host& host, const QString& jobId,
                                    const QString& artifactId, std::uint64_t requestEpoch,
                                    std::function<void(QImage, QString)> completion) {
    if (!completion)
        return;
    const QString requestRoot = host.session ? pathString(host.session->projectRoot()) : QString{};
    auto callback = std::make_shared<std::function<void(QImage, QString)>>(std::move(completion));
    try {
        fetchImage(host, jobId, artifactId, requestEpoch,
                   [callback](QImage image, QString error) mutable {
                       if (!*callback)
                           return;
                       auto deliver = std::move(*callback);
                       deliver(std::move(image), std::move(error));
                   });
    } catch (...) {
        if (*callback) {
            auto deliver = std::move(*callback);
            postReviewImage(std::move(deliver), {}, QStringLiteral("读取授权图像失败"),
                            requestEpoch, requestRoot);
        }
    }
}

QJsonObject StudioReview::auditionReportProjection(const divisi::AuditionReport& report) const {
    return {
        {QStringLiteral("requested"), report.requested},
        {QStringLiteral("transportPlaying"), report.transportPlaying},
        {QStringLiteral("audible"), report.audible},
        {QStringLiteral("matchingEnabled"), report.matchingEnabled},
        {QStringLiteral("repeating"), report.repeating},
        {QStringLiteral("selectedMember"), report.selectedMember},
        {QStringLiteral("sampleRate"), static_cast<int>(report.sampleRate)},
        {QStringLiteral("cursor"),
         static_cast<qint64>(std::min<std::uint64_t>(
             report.cursor, static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())))},
        {QStringLiteral("appliedGain"), report.appliedGain},
        {QStringLiteral("matchGain"), report.matchGain},
        {QStringLiteral("candidatePeak"), report.candidatePeak},
        {QStringLiteral("peakAfterGain"), report.peakAfterGain},
        {QStringLiteral("additionalHeadroomDb"), report.additionalHeadroomDb},
        {QStringLiteral("remainingHeadroomDb"), report.remainingHeadroomDb},
        {QStringLiteral("fadeProgress"), report.fadeProgress},
    };
}

QJsonObject
StudioReview::terminalAuditionReportProjection(const divisi::LiveAuditionStatus& status) const {
    QJsonObject report = auditionReportProjection(status.report);
    report.insert(QStringLiteral("terminal"), true);
    report.insert(QStringLiteral("reportSequence"),
                  static_cast<qint64>(std::min<std::uint64_t>(
                      status.reportSequence,
                      static_cast<std::uint64_t>(std::numeric_limits<qint64>::max()))));
    return report;
}

StudioReview::ReviewJob* StudioReview::jobForProviderId(const QString& providerJobId) {
    for (auto& [requestId, job] : jobs_) {
        (void)requestId;
        if (job.providerJobId == providerJobId)
            return &job;
    }
    return nullptr;
}

StudioReview::ReviewJob* StudioReview::jobForGroupId(const QString& groupId) {
    for (auto& [requestId, job] : jobs_) {
        (void)requestId;
        if (job.method == QStringLiteral("compare") && job.groupId == groupId && job.completed)
            return &job;
    }
    return nullptr;
}

void StudioReview::publishMainAudibleIdentity(const Host& host) {
    if (!host.live || !host.session || !host.audioAvailable ||
        host.live->stats().pipewire.state != divisi::PipeWireState::streaming ||
        host.live->transport().state != divisi::LiveTransportSnapshot::State::playing) {
        postAudibleIdentity({}, {}, host.projectEpoch);
        return;
    }
    const divisi::LiveGraphStatus graph = host.live->graph_status();
    const auto service = host.session->state(*host.client);
    if (graph.activeProjectId != service.projectId || graph.activeBranch.empty() ||
        graph.activeRevision.empty()) {
        postAudibleIdentity({}, {}, host.projectEpoch);
        return;
    }
    postAudibleIdentity(qString(graph.activeBranch), qString(graph.activeRevision),
                        host.projectEpoch);
}

void StudioReview::pollAuditionStatus(const Host& host) {
    if (!host.live) {
        postAudibleIdentity({}, {}, host.projectEpoch);
        return;
    }
    const divisi::LiveAuditionStatus status = host.live->audition_status();
    if (!auditionLease_) {
        publishMainAudibleIdentity(host);
        return;
    }
    AuditionLease& lease = *auditionLease_;
    const bool oldForProject = lease.epoch != host.projectEpoch;
    if (oldForProject && status.groupId.empty() && !lease.stopRequested) {
        lease.stopRequested = true;
        lease.stopFenceSequence = lease.startFenceSequence;
    }
    const bool groupMatches = status.groupId == lease.groupId.toStdString();
    const bool clearedByProjectStop =
        oldForProject && status.groupId.empty() && lease.stopRequested;
    const auto& report = status.report;
    const bool freshLeaseReport = groupMatches && status.reportSequence > lease.startFenceSequence;
    const bool terminalAfterStop = (groupMatches || clearedByProjectStop) && lease.stopRequested &&
                                   status.reportSequence > lease.stopFenceSequence &&
                                   !report.requested && !report.audible &&
                                   report.fadeProgress >= 1.0F;
    const bool naturalCompletion = freshLeaseReport && !lease.stopRequested && !report.repeating &&
                                   !report.requested && !report.audible &&
                                   report.fadeProgress >= 1.0F;
    if (terminalAfterStop || naturalCompletion) {
        postMonitorReport(lease.groupId, lease.epoch, terminalAuditionReportProjection(status));
        const bool retiringLease = lease.epoch != host.projectEpoch;
        auditionLease_.reset();
        postAudibleIdentity({}, {}, host.projectEpoch);
        if (!retiringLease)
            publishMainAudibleIdentity(host);
        return;
    }
    if (freshLeaseReport && lease.epoch == host.projectEpoch)
        postMonitorReport(lease.groupId, lease.epoch, auditionReportProjection(report));
    if (!freshLeaseReport || lease.epoch != host.projectEpoch || !report.audible ||
        report.fadeProgress < 1.0F || report.selectedMember < 0 ||
        static_cast<std::size_t>(report.selectedMember) >= lease.members.size()) {
        postAudibleIdentity({}, {}, host.projectEpoch);
        return;
    }
    const AudibleMember& member = lease.members[static_cast<std::size_t>(report.selectedMember)];
    if (member.branch.isEmpty() || member.revision.isEmpty())
        postAudibleIdentity({}, {}, host.projectEpoch);
    else
        postAudibleIdentity(member.branch, member.revision, host.projectEpoch);
}

bool StudioReview::startComparisonAudition(const Host& host, const QString& groupId,
                                           std::uint64_t epoch, int memberIndex, qint64 startFrame,
                                           bool matching, bool repeat) {
    if (epoch != host.projectEpoch)
        return false;
    if (host.audioRecordingActive) {
        postMonitorError(groupId, epoch, QStringLiteral("音频录制期间不能开始 Compare 试听"));
        return false;
    }
    if (!owner_) {
        postMonitorError(groupId, epoch, QStringLiteral("比较试听宿主不可用"));
        return false;
    }
    if (!host.session || !host.live || !host.audioAvailable ||
        host.live->stats().pipewire.state != divisi::PipeWireState::streaming) {
        postMonitorError(groupId, epoch, QStringLiteral("PipeWire输出当前不可用"));
        return false;
    }
    if (auditionLease_) {
        postMonitorError(groupId, epoch, QStringLiteral("上一段试听仍在安全淡出"));
        return false;
    }
    ReviewJob* job = jobForGroupId(groupId);
    if (!job || job->epoch != epoch ||
        job->projectRoot != pathString(host.session->projectRoot()) ||
        job->providerJobId.isEmpty() ||
        !job->result.value(QStringLiteral("audition_group_available")).toBool(false)) {
        postMonitorError(groupId, epoch, QStringLiteral("比较音频组已过期或不可用"));
        return false;
    }
    const auto typedGroup =
        host.session->auditionGroup(job->providerJobId.toStdString(), *host.client);
    if (!typedGroup) {
        postMonitorError(groupId, epoch, qString(typedGroup.error().message));
        return false;
    }
    const auto& group = *typedGroup;
    if (!group || group->member_count() == 0 ||
        static_cast<std::size_t>(memberIndex) >= group->member_count() || startFrame < 0 ||
        static_cast<std::uint64_t>(startFrame) >= group->frame_count()) {
        postMonitorError(groupId, epoch, QStringLiteral("比较成员或片段起点超出有效范围"));
        return false;
    }
    const auto stats = host.live->stats();
    if (group->sample_rate() != stats.pipewire.sample_rate) {
        postMonitorError(groupId, epoch, QStringLiteral("比较音频采样率与当前输出不匹配"));
        return false;
    }
    AuditionLease lease;
    lease.groupId = groupId;
    lease.providerJobId = job->providerJobId;
    lease.projectRoot = job->projectRoot;
    lease.kind = QStringLiteral("comparison");
    lease.epoch = epoch;
    lease.group = group;
    const QJsonArray memberMetadata = job->result.value(QStringLiteral("members")).toArray();
    lease.members.reserve(group->member_count());
    for (std::size_t index = 0; index < group->member_count(); ++index) {
        AudibleMember identity;
        if (index < static_cast<std::size_t>(memberMetadata.size())) {
            const QJsonObject item = memberMetadata.at(static_cast<qsizetype>(index)).toObject();
            identity.branch = item.value(QStringLiteral("branch")).toString();
            identity.revision = item.value(QStringLiteral("revision")).toString();
            identity.baseRevision = item.value(QStringLiteral("base_revision")).toString();
            identity.transactionId = item.value(QStringLiteral("transaction_id")).toString();
            identity.preview = item.value(QStringLiteral("preview")).toBool(false);
        }
        lease.members.push_back(std::move(identity));
    }
    lease.startFenceSequence = host.live->audition_status().reportSequence;
    divisi::LiveAuditionGroup liveGroup{groupId.toStdString(), group};
    if (!host.live->start_audition(std::move(liveGroup), static_cast<std::uint64_t>(startFrame),
                                   static_cast<std::size_t>(memberIndex), repeat, 5U)) {
        postMonitorError(groupId, epoch, QStringLiteral("Live拒绝开始试听；请确认主音频图已就绪"));
        return false;
    }
    auditionLease_ = std::move(lease);
    postMonitorPending(groupId, epoch, QStringLiteral("comparison"));
    if (!host.live->set_audition_matching(matching)) {
        const auto status = host.live->audition_status();
        auditionLease_->stopFenceSequence = status.reportSequence;
        auditionLease_->stopRequested = true;
        (void)host.live->stop_audition();
        postMonitorError(groupId, epoch, QStringLiteral("无法应用响度匹配设置，已请求停止试听"));
        return false;
    }
    return true;
}

void StudioReview::selectComparisonMember(const Host& host, const QString& groupId,
                                          std::uint64_t epoch, int member) {
    if (epoch != host.projectEpoch || !auditionLease_ || auditionLease_->epoch != epoch ||
        auditionLease_->groupId != groupId || !host.live || member < 0 ||
        static_cast<std::size_t>(member) >= auditionLease_->members.size())
        return;
    if (!host.live->select_audition_member(static_cast<std::size_t>(member)))
        postMonitorError(groupId, epoch, QStringLiteral("Live无法切换到该比较成员"));
}

void StudioReview::setComparisonMatching(const Host& host, const QString& groupId,
                                         std::uint64_t epoch, bool enabled) {
    if (epoch != host.projectEpoch || !auditionLease_ || auditionLease_->epoch != epoch ||
        auditionLease_->groupId != groupId || !host.live)
        return;
    if (!host.live->set_audition_matching(enabled))
        postMonitorError(groupId, epoch, QStringLiteral("Live无法更改响度匹配设置"));
}

void StudioReview::setComparisonRepeating(const Host& host, const QString& groupId,
                                          std::uint64_t epoch, bool enabled) {
    if (epoch != host.projectEpoch || !auditionLease_ || auditionLease_->epoch != epoch ||
        auditionLease_->groupId != groupId || !host.live)
        return;
    if (!host.live->set_audition_repeat(enabled))
        postMonitorError(groupId, epoch, QStringLiteral("Live无法更改循环试听设置"));
}

void StudioReview::stopComparisonAudition(const Host& host, const QString& groupId,
                                          std::uint64_t epoch) {
    if (epoch != host.projectEpoch || !auditionLease_ || auditionLease_->epoch != epoch ||
        auditionLease_->groupId != groupId)
        return;
    if (!stopAuditionLease(host, false))
        postMonitorError(groupId, epoch, QStringLiteral("Live尚未接受停止试听命令"));
}

void StudioReview::setAuditionPaused(const Host& host, const QString& groupId, std::uint64_t epoch,
                                     bool paused) {
    if (epoch != host.projectEpoch || !auditionLease_ || auditionLease_->epoch != epoch ||
        auditionLease_->groupId != groupId || !host.live)
        return;
    if (!host.live->set_audition_paused(paused))
        postMonitorError(groupId, epoch, QStringLiteral("Live无法更改试听暂停状态"));
}

bool StudioReview::readReviewAudioArtifact(const Host& host, ReviewJob& job,
                                           const QString& artifactId, QByteArray& bytes,
                                           QString& error) {
    const auto descriptor = job.artifacts.find(artifactId.toStdString());
    if (descriptor == job.artifacts.end() ||
        !descriptor->second.mimeType.startsWith(QStringLiteral("audio/")) ||
        descriptor->second.byteCount == 0 ||
        descriptor->second.byteCount > 64ULL * 1024ULL * 1024ULL) {
        error = QStringLiteral("分析任务没有可安全读取的音频试听工件");
        return false;
    }
    const ReviewArtifact artifact = descriptor->second;
    bytes.clear();
    bytes.reserve(static_cast<qsizetype>(artifact.byteCount));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::uint64_t offset = 0;
    while (offset < artifact.byteCount) {
        const std::uint64_t wanted =
            std::min<std::uint64_t>(524288ULL, artifact.byteCount - offset);
        Json response;
        try {
            response = host.dispatch(QStringLiteral("media.chunk"),
                                     Json{
                                         {"job_id", job.providerJobId.toStdString()},
                                         {"artifact_id", artifactId.toStdString()},
                                         {"offset", offset},
                                         {"max_bytes", wanted},
                                     });
        } catch (...) {
            error = QStringLiteral("无法读取已授权音频数据");
            return false;
        }
        if (!rpcErrorText(response).isEmpty()) {
            error = host.safeError(response, QStringLiteral("音频工件读取失败或已过期"));
            return false;
        }
        const Json chunk = response.value("result", Json::object());
        if (chunk.value("job_id", std::string{}) != job.providerJobId.toStdString() ||
            chunk.value("artifact_id", std::string{}) != artifactId.toStdString() ||
            chunk.value("offset", std::uint64_t{}) != offset ||
            chunk.value("total_bytes", std::uint64_t{}) != artifact.byteCount ||
            chunk.value("sha256", std::string{}) != artifact.sha256.toStdString() ||
            chunk.value("mime_type", std::string{}) != artifact.mimeType.toStdString()) {
            error = QStringLiteral("音频分块元数据与登记工件不匹配");
            return false;
        }
        const std::string encodedText = chunk.value("data_base64", std::string{});
        if (encodedText.size() > 700000U) {
            error = QStringLiteral("音频分块编码超过安全范围");
            return false;
        }
        const QByteArray encoded(encodedText.data(), static_cast<qsizetype>(encodedText.size()));
        const auto decoded =
            QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
        if (!decoded) {
            error = QStringLiteral("音频分块不是有效的Base64数据");
            return false;
        }
        const QByteArray part = decoded.decoded;
        if (part.isEmpty() || static_cast<std::uint64_t>(part.size()) > wanted ||
            bytes.size() > static_cast<qsizetype>(artifact.byteCount) - part.size()) {
            error = QStringLiteral("音频分块长度超出登记范围");
            return false;
        }
        hash.addData(part);
        bytes.append(part);
        const std::uint64_t nextOffset = chunk.value("next_offset", offset);
        const bool done = chunk.value("done", false);
        if (nextOffset != offset + static_cast<std::uint64_t>(part.size()) ||
            nextOffset <= offset || nextOffset > artifact.byteCount ||
            (done && nextOffset != artifact.byteCount)) {
            error = QStringLiteral("音频分块游标无效");
            return false;
        }
        offset = nextOffset;
    }
    if (static_cast<std::uint64_t>(bytes.size()) != artifact.byteCount ||
        QString::fromLatin1(hash.result().toHex()) != artifact.sha256.toLower()) {
        error = QStringLiteral("音频工件SHA-256校验失败");
        return false;
    }
    return true;
}

bool StudioReview::decodeAuditionWav(const QByteArray& bytes, std::uint32_t& sampleRate,
                                     std::vector<divisi::Stereo>& samples, QString& error) {
    const auto u8 = [&bytes](std::size_t offset) {
        return static_cast<std::uint8_t>(bytes.at(static_cast<qsizetype>(offset)));
    };
    const auto u16 = [&u8](std::size_t offset) {
        return static_cast<std::uint16_t>(u8(offset)) |
               static_cast<std::uint16_t>(u8(offset + 1U) << 8U);
    };
    const auto u32 = [&u8](std::size_t offset) {
        return static_cast<std::uint32_t>(u8(offset)) |
               (static_cast<std::uint32_t>(u8(offset + 1U)) << 8U) |
               (static_cast<std::uint32_t>(u8(offset + 2U)) << 16U) |
               (static_cast<std::uint32_t>(u8(offset + 3U)) << 24U);
    };
    const auto tag = [&bytes](std::size_t offset, const char* value) {
        return bytes.mid(static_cast<qsizetype>(offset), 4) == QByteArray(value, 4);
    };
    if (bytes.size() < 44 || !tag(0, "RIFF") || !tag(8, "WAVE")) {
        error = QStringLiteral("试听工件不是受支持的WAV音频");
        return false;
    }
    std::uint16_t format = 0, channels = 0, bitsPerSample = 0, blockAlign = 0;
    std::uint32_t rate = 0;
    std::size_t dataOffset = 0;
    std::uint32_t dataSize = 0;
    bool haveFormat = false, haveData = false;
    const std::size_t total = static_cast<std::size_t>(bytes.size());
    for (std::size_t offset = 12; offset + 8U <= total;) {
        const std::uint32_t chunkSize = u32(offset + 4U);
        const std::size_t content = offset + 8U;
        if (chunkSize > total - content)
            break;
        if (tag(offset, "fmt ") && chunkSize >= 16U) {
            format = u16(content);
            channels = u16(content + 2U);
            rate = u32(content + 4U);
            blockAlign = u16(content + 12U);
            bitsPerSample = u16(content + 14U);
            haveFormat = true;
        } else if (tag(offset, "data")) {
            dataOffset = content;
            dataSize = chunkSize;
            haveData = true;
        }
        const std::size_t advance =
            static_cast<std::size_t>(chunkSize) + static_cast<std::size_t>(chunkSize & 1U);
        if (advance > total - content)
            break;
        offset = content + advance;
    }
    const bool supportedSamples =
        (format == 1U && (bitsPerSample == 16U || bitsPerSample == 24U || bitsPerSample == 32U)) ||
        (format == 3U && bitsPerSample == 32U);
    if (!haveFormat || !haveData || channels != 2U || rate < 8000U || rate > 96000U ||
        !supportedSamples || blockAlign != channels * (bitsPerSample / 8U) || dataSize == 0U ||
        dataSize % blockAlign != 0U) {
        error = QStringLiteral("试听WAV格式必须为双声道、8–96 kHz的PCM或float32");
        return false;
    }
    const std::uint64_t frames = dataSize / blockAlign;
    if (frames == 0 || frames > static_cast<std::uint64_t>(rate) * 30ULL ||
        dataOffset + dataSize > total) {
        error = QStringLiteral("试听WAV帧数超出30秒安全范围");
        return false;
    }
    samples.clear();
    samples.reserve(static_cast<std::size_t>(frames));
    const std::size_t bytesPerSample = bitsPerSample / 8U;
    const auto readSample = [&](std::size_t offset) -> float {
        if (format == 3U) {
            const std::uint32_t bits = u32(offset);
            return std::bit_cast<float>(bits);
        }
        if (bitsPerSample == 16U) {
            const auto value = static_cast<std::int16_t>(u16(offset));
            return static_cast<float>(value) / 32768.0F;
        }
        if (bitsPerSample == 24U) {
            std::int32_t value = static_cast<std::int32_t>(u8(offset)) |
                                 (static_cast<std::int32_t>(u8(offset + 1U)) << 8U) |
                                 (static_cast<std::int32_t>(u8(offset + 2U)) << 16U);
            if ((value & 0x00800000) != 0)
                value |= static_cast<std::int32_t>(0xff000000U);
            return static_cast<float>(value) / 8388608.0F;
        }
        const auto value = static_cast<std::int32_t>(u32(offset));
        return static_cast<float>(static_cast<double>(value) / 2147483648.0);
    };
    for (std::uint64_t frame = 0; frame < frames; ++frame) {
        const std::size_t base = dataOffset + static_cast<std::size_t>(frame) * blockAlign;
        const float left = readSample(base);
        const float right = readSample(base + bytesPerSample);
        if (!std::isfinite(left) || !std::isfinite(right)) {
            samples.clear();
            error = QStringLiteral("试听WAV包含非有限采样");
            return false;
        }
        samples.push_back({left, right});
    }
    sampleRate = rate;
    return true;
}

void StudioReview::startAnalysisAudition(const Host& host, const QString& providerJobId,
                                         const QString& observationId, std::uint64_t epoch) {
    if (epoch != host.projectEpoch)
        return;
    if (host.audioRecordingActive) {
        postMonitorError(providerJobId, epoch,
                         QStringLiteral("音频录制期间不能开始 Analysis 试听"));
        return;
    }
    if (!owner_) {
        postMonitorError(providerJobId, epoch, QStringLiteral("分析试听宿主不可用"));
        return;
    }
    if (owner_->reviewBlind_.load(std::memory_order_acquire)) {
        postMonitorError(providerJobId, epoch, QStringLiteral("盲听期间分析试听不可用"));
        return;
    }
    if (!host.session || !host.live || !host.audioAvailable ||
        host.live->stats().pipewire.state != divisi::PipeWireState::streaming) {
        postMonitorError(providerJobId, epoch, QStringLiteral("PipeWire输出当前不可用"));
        return;
    }
    if (auditionLease_) {
        postMonitorError(providerJobId, epoch, QStringLiteral("上一段试听仍在安全淡出"));
        return;
    }
    ReviewJob* job = jobForProviderId(providerJobId);
    if (!job || !job->completed || job->epoch != epoch ||
        job->method != QStringLiteral("analyze") ||
        (!observationId.isEmpty() && job->observationId != observationId) ||
        job->projectRoot != pathString(host.session->projectRoot())) {
        postMonitorError(providerJobId, epoch,
                         QStringLiteral("分析试听工件已过期或不属于当前工程"));
        return;
    }
    if (job->branch.isEmpty() || job->revision.isEmpty()) {
        postMonitorError(providerJobId, epoch, QStringLiteral("分析任务缺少固定的分支或版本身份"));
        return;
    }
    QString audioArtifactId;
    for (const auto& [artifactId, artifact] : job->artifacts) {
        if (artifact.mimeType.startsWith(QStringLiteral("audio/"))) {
            audioArtifactId = QString::fromStdString(artifactId);
            break;
        }
    }
    if (audioArtifactId.isEmpty()) {
        postMonitorError(providerJobId, epoch, QStringLiteral("分析结果没有可试听的授权音频工件"));
        return;
    }
    QByteArray encodedAudio;
    QString readError;
    if (!readReviewAudioArtifact(host, *job, audioArtifactId, encodedAudio, readError)) {
        postMonitorError(providerJobId, epoch, readError);
        return;
    }
    std::uint32_t sampleRate = 0;
    std::vector<divisi::Stereo> pcm;
    if (!decodeAuditionWav(encodedAudio, sampleRate, pcm, readError)) {
        postMonitorError(providerJobId, epoch, readError);
        return;
    }
    if (sampleRate != host.live->stats().pipewire.sample_rate) {
        postMonitorError(providerJobId, epoch, QStringLiteral("试听音频采样率与当前输出不匹配"));
        return;
    }
    std::vector<divisi::AuditionMember> members;
    members.push_back({std::move(pcm), 1.0F});
    auto audioGroup = divisi::make_audition_group(sampleRate, std::move(members));
    if (!audioGroup) {
        postMonitorError(providerJobId, epoch, qString(audioGroup.error().message));
        return;
    }
    const QString& groupId = providerJobId;
    AuditionLease lease;
    lease.groupId = groupId;
    lease.providerJobId = providerJobId;
    lease.projectRoot = job->projectRoot;
    lease.kind = QStringLiteral("analysis");
    lease.epoch = epoch;
    lease.group = *audioGroup;
    // ReviewJob pins these at submission; do not substitute the current project
    // head.
    AudibleMember audibleMember;
    audibleMember.branch = job->branch;
    audibleMember.revision = job->revision;
    lease.members.push_back(std::move(audibleMember));
    lease.startFenceSequence = host.live->audition_status().reportSequence;
    divisi::LiveAuditionGroup liveGroup{groupId.toStdString(), *audioGroup};
    const std::uint64_t startFrame = 0;
    if (startFrame >= (*audioGroup)->frame_count() ||
        !host.live->start_audition(std::move(liveGroup), startFrame, 0U, true, 5U)) {
        postMonitorError(providerJobId, epoch, QStringLiteral("Live无法开始分析结果试听"));
        return;
    }
    auditionLease_ = std::move(lease);
    postMonitorPending(groupId, epoch, QStringLiteral("analysis"));
    postAudibleIdentity({}, {}, host.projectEpoch);
}

void StudioReview::stopAnalysisAudition(const Host& host, const QString& providerJobId,
                                        std::uint64_t epoch) {
    if (epoch != host.projectEpoch || !auditionLease_ || auditionLease_->epoch != epoch ||
        auditionLease_->kind != QStringLiteral("analysis") ||
        auditionLease_->providerJobId != providerJobId)
        return;
    if (!stopAuditionLease(host, false))
        postMonitorError(providerJobId, epoch, QStringLiteral("Live尚未接受停止试听命令"));
}

bool StudioReview::stopAuditionLease(const Host& host, bool waitForFade) {
    if (!auditionLease_)
        return true;
    if (!host.live) {
        const QString groupId = auditionLease_->groupId;
        const std::uint64_t epoch = auditionLease_->epoch;
        postMonitorTerminalUnavailable(groupId, epoch, QStringLiteral("host_shutdown"));
        auditionLease_.reset();
        return true;
    }

    const auto outputStreaming = [&host] {
        return host.audioAvailable &&
               host.live->stats().pipewire.state == divisi::PipeWireState::streaming;
    };
    LiveAuditionStatus status = host.live->audition_status();
    const QString groupId = auditionLease_->groupId;
    const std::uint64_t epoch = auditionLease_->epoch;
    const bool oldForProject = epoch != host.projectEpoch;
    bool groupMatches = status.groupId == groupId.toStdString();
    bool groupClearedForProject = oldForProject && status.groupId.empty();
    if (!auditionLease_->stopRequested) {
        if (!groupMatches && !groupClearedForProject && outputStreaming())
            return false;
        if (groupClearedForProject) {
            // Live already queued its project-change stop and cleared the public
            // group id.
            auditionLease_->stopFenceSequence = auditionLease_->startFenceSequence;
            auditionLease_->stopRequested = true;
        } else {
            auditionLease_->stopFenceSequence = status.reportSequence;
            auditionLease_->stopRequested = true;
            if (groupMatches && !host.live->stop_audition()) {
                status = host.live->audition_status();
                groupMatches = status.groupId == groupId.toStdString();
                groupClearedForProject = oldForProject && status.groupId.empty();
                const bool terminalNow =
                    (groupMatches || groupClearedForProject) &&
                    status.reportSequence > auditionLease_->stopFenceSequence &&
                    !status.report.requested && !status.report.audible &&
                    status.report.fadeProgress >= 1.0F;
                if (terminalNow) {
                    postMonitorReport(groupId, epoch, terminalAuditionReportProjection(status));
                    auditionLease_.reset();
                    postAudibleIdentity({}, {}, host.projectEpoch);
                    return true;
                }
                if (outputStreaming())
                    return false;
            }
        }
    }
    if (!outputStreaming()) {
        postMonitorTerminalUnavailable(groupId, epoch, QStringLiteral("output_unavailable"));
        auditionLease_.reset();
        postAudibleIdentity({}, {}, host.projectEpoch);
        return true;
    }
    if (!waitForFade)
        return true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < deadline) {
        status = host.live->audition_status();
        groupMatches = status.groupId == groupId.toStdString();
        groupClearedForProject = oldForProject && status.groupId.empty();
        if ((groupMatches || groupClearedForProject) &&
            status.reportSequence > auditionLease_->stopFenceSequence && !status.report.requested &&
            !status.report.audible && status.report.fadeProgress >= 1.0F) {
            postMonitorReport(groupId, epoch, terminalAuditionReportProjection(status));
            auditionLease_.reset();
            postAudibleIdentity({}, {}, host.projectEpoch);
            return true;
        }
        if (!outputStreaming()) {
            postMonitorTerminalUnavailable(groupId, epoch, QStringLiteral("output_unavailable"));
            auditionLease_.reset();
            postAudibleIdentity({}, {}, host.projectEpoch);
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

} // namespace divisi::desktop
