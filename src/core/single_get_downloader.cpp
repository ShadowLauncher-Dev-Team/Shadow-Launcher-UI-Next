// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#include "single_get_downloader.h"
#include "../utils/content_cache.h"
#include "utils/logger.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttp1Configuration>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRunnable>
#include <QSaveFile>
#include <QCryptographicHash>
#include <QUrl>
#include <QtMath>
#include <algorithm>
#include <functional>

Q_LOGGING_CATEGORY(logSingleGet, "ShadowDownloader.SingleGet")

namespace ShadowLauncher {
namespace {

constexpr int kAttemptsPerSource = 2;
constexpr int kRetryBackoffMs = 200;
constexpr int kProgressTickMs = 100;
constexpr int kWatchdogTickMs = 250;
constexpr int kFileProgressEmitMs = 150;
constexpr qint64 kThrottleChunkBytes = 64 * 1024;

class SingleGetFunctionRunnable : public QRunnable {
public:
    explicit SingleGetFunctionRunnable(std::function<void()> fn) : m_fn(std::move(fn)) {}
    void run() override { if (m_fn) m_fn(); }
private:
    std::function<void()> m_fn;
};

QString normalizedSha1(const QByteArray& raw)
{
    return QString::fromLatin1(raw).trimmed().toLower();
}

bool fileMatches(const QString& path, const QString& expectedSha1, qint64 expectedSize)
{
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile() || fi.size() <= 0) return false;
    if (expectedSize > 0 && fi.size() != expectedSize) return false;
    if (expectedSha1.isEmpty()) return true;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QCryptographicHash hash(QCryptographicHash::Sha1);
    if (!hash.addData(&f)) return false;
    f.close();
    return QString::fromLatin1(hash.result().toHex()) == expectedSha1;
}

int retryAfterMs(QNetworkReply* reply)
{
    bool ok = false;
    const int sec = reply->rawHeader("Retry-After").trimmed().toInt(&ok);
    if (!ok || sec <= 0) return 0;
    return qBound(1, sec, 10) * 1000;
}

} // namespace

SingleGetDownloader::SingleGetDownloader(QObject* parent)
    : QObject(parent)
{
    m_prePool.setMaxThreadCount(8);
    m_writePool.setMaxThreadCount(8);
    m_cachePool.setMaxThreadCount(8);
    m_runClock.start();
    for (int i = 0; i < 4; ++i) {
        m_nam[i] = new QNetworkAccessManager(this);
    }

    m_progressTimer = new QTimer(this);
    m_progressTimer->setInterval(kProgressTickMs);
    connect(m_progressTimer, &QTimer::timeout, this, [this]() {
        if (m_state != Running && m_state != Paused) return;
        const qint64 now = m_runClock.elapsed();
        if (m_downloadedBytes > m_lastSpeedBytes) {
            const qint64 dt = qMax<qint64>(1, now - m_lastSpeedMs);
            m_currentSpeedBps = (m_downloadedBytes - m_lastSpeedBytes) * 1000 / dt;
            m_lastSpeedBytes = m_downloadedBytes;
            m_lastSpeedMs = now;
            m_lastBytesAdvanceMs = now;
        } else if (now - m_lastBytesAdvanceMs >= 1500) {
            m_currentSpeedBps = 0;
        }
        static qint64 s_lastLogMs = 0;   // 仅诊断节流；实例无关，避免每实例重置刷屏
        if (now - s_lastLogMs >= 5000) {
            s_lastLogMs = now;
            qCInfo(logSingleGet) << QStringLiteral("进度 %1/%2 在途=%3 待发=%4 预检=%5 重试=%6 缓存写=%7 已下=%8MB 速度=%9MB/s")
                .arg(m_completedFiles).arg(m_totalFiles).arg(m_inFlight.size())
                .arg(m_pending.size()).arg(m_precheckPending).arg(m_retryPending)
                .arg(m_cacheWritesPending).arg(m_downloadedBytes / 1048576.0, 0, 'f', 1)
                .arg(m_currentSpeedBps / 1048576.0, 0, 'f', 1);
        }
        emitProgress(false);
    });

    m_watchdogTimer = new QTimer(this);
    m_watchdogTimer->setInterval(kWatchdogTickMs);
    connect(m_watchdogTimer, &QTimer::timeout, this, [this]() {
        if (m_state != Running || m_speedLimitBps > 0) return;
        const qint64 now = m_runClock.elapsed();
        // 尾程（队列空、只剩少数在途）没有带宽/队列竞争，仍超过 8 秒未完的非大文件
        // 基本是慢连接/坏边缘；直接中止换连接/换源，避免 3 个文件拖出 10+ 秒尾巴。
        // 大文件（client.jar 等 >16MB）给 30 秒，避免误杀正常单连接下载。
        const bool tail = m_pending.isEmpty() && m_retryPending == 0
            && m_inFlight.size() <= 24;
        QList<QNetworkReply*> toAbort;
        for (auto it = m_inFlight.begin(); it != m_inFlight.end(); ++it) {
            Flight* f = it.value();
            if (!f || f->abortByWatchdog) continue;
            qint64 limit = f->wallMs;
            if (tail) {
            // 大文件（client.jar）同一条连接在并发期只分到 ~1MB/s，尾程换一条新连接
            // 实测能到 10MB+/s；尾程超过 15s 仍未完成就换连接，避免 30s 被单个 jar 拖住。
            const qint64 tailLimit = (f->item->task.size > 1LL * 1024 * 1024) ? 15000 : 8000;
                limit = qMin(limit, tailLimit);
            }
            if (now - f->attemptStartMs >= limit) {
                f->abortByWatchdog = true;
                qCWarning(logSingleGet) << "attempt wall timeout" << f->item->task.name
                                         << "bytes=" << f->received << "wall=" << limit
                                         << (tail ? "tail" : "");
                if (f->reply) toAbort.append(f->reply);
            }
        }
        // abort() 可能同步发 finished → onFinished 会删除该 Flight 并改 m_inFlight；
        // 必须先收集、离开迭代器后再 abort（否则迭代器失效/UAF）。
        for (QNetworkReply* r : toAbort) {
            if (r) r->abort();
        }
    });
}

SingleGetDownloader::~SingleGetDownloader()
{
    if (m_state == Running || m_state == Paused) {
        const int oldState = m_state;
        Q_UNUSED(oldState);
        // Avoid emitting signals from a partially destroyed object.
        ++m_runId;
        m_state = Cancelled;
        if (m_progressTimer) m_progressTimer->stop();
        if (m_watchdogTimer) m_watchdogTimer->stop();
        abortAllFlights(false);
        m_pending.clear();
        if (m_abortToken) m_abortToken->storeRelaxed(1);
    }
    m_prePool.waitForDone(5000);
    m_writePool.waitForDone(5000);
    m_cachePool.waitForDone(5000);
}

void SingleGetDownloader::setMaxConcurrent(int n)
{
    m_maxConcurrent = qBound(1, n, 1024);
    dispatch();
}

void SingleGetDownloader::setSpeedLimitMB(double mbps)
{
    m_speedLimitBps = (mbps > 0.0) ? mbps * 1024.0 * 1024.0 : 0.0;
    if (m_speedLimitBps > 0) {
        const double burst = qMax<qint64>(16 * 1024, static_cast<qint64>(m_speedLimitBps * 0.25));
        m_limitTokens = burst;
        m_limitLastRefillMs = m_runClock.elapsed();
    } else {
        m_limitTokens = 0;
    }
}

int SingleGetDownloader::completedFiles() const { return m_completedFiles; }
int SingleGetDownloader::totalFiles() const { return m_totalFiles; }
qint64 SingleGetDownloader::downloadedBytes() const { return qMax<qint64>(0, m_downloadedBytes); }
qint64 SingleGetDownloader::totalBytes() const { return m_totalBytes; }
qint64 SingleGetDownloader::cachedBytes() const { return m_cacheBytes; }

qint64 SingleGetDownloader::wallLimitMs(qint64 size) const
{
    if (m_attemptWallOverrideMs > 0) return m_attemptWallOverrideMs;
    return (size > 16LL * 1024 * 1024) ? 45000 : 20000;
}

void SingleGetDownloader::start(const QVector<Task>& tasks, bool holdFinish)
{
    if (m_state == Running || m_state == Paused) {
        qCWarning(logSingleGet) << "start() ignored: engine already running";
        return;
    }

    ++m_runId;
    const quint64 runId = m_runId;
    m_state = Running;
    m_items.clear();
    m_pending.clear();
    m_inFlight.clear();
    m_completedFiles = 0;
    m_failedFiles = 0;
    m_totalFiles = 0;
    m_cacheHits = 0;
    m_totalBytes = 0;
    m_downloadedBytes = 0;
    m_cacheBytes = 0;
    m_precheckPending = 0;
    m_retryPending = 0;
    m_cacheWritesPending = 0;
    m_writePending = 0;
    m_abortToken = std::make_shared<QAtomicInt>(0);
    m_finishedEmitted = false;
    m_holdFinish = holdFinish;
    m_failedFilesList.clear();
    m_currentSpeedBps = 0;
    m_lastSpeedBytes = 0;
    m_lastSpeedMs = m_runClock.elapsed();
    m_lastBytesAdvanceMs = m_lastSpeedMs;
    m_lastProgressEmitMs = 0;
    if (m_speedLimitBps > 0) {
        m_limitTokens = qMax<qint64>(16 * 1024, static_cast<qint64>(m_speedLimitBps * 0.25));
        m_limitLastRefillMs = m_runClock.elapsed();
    }

    m_items.reserve(tasks.size());
    for (const Task& t : tasks) {
        auto item = std::make_shared<Item>();
        item->task = t;
        item->task.sha1 = t.sha1.trimmed().toLower();
        QStringList unique;
        for (const QString& s : t.sources) {
            if (!s.isEmpty() && !unique.contains(s)) unique.append(s);
        }
        item->task.sources = unique;
        m_items.append(item);
        m_totalFiles++;
        if (t.size > 0) m_totalBytes += t.size;
    }
    // 大文件先发（旧山海经实测经验：按 JSON 顺序会把几 MB 资源拖到尾部）。
    // 这样 5~15MB 的 ogg/大对象在前面与其它下载并行，尾部只剩小文件。
    std::stable_sort(m_items.begin(), m_items.end(),
                     [](const std::shared_ptr<Item>& a, const std::shared_ptr<Item>& b) {
                         return a->task.size > b->task.size;
                     });

    qCInfo(logSingleGet) << QStringLiteral("启动 文件数=%1 并发=%2 缓存目录=%3")
        .arg(m_totalFiles).arg(m_maxConcurrent).arg(m_contentCacheDir);
    emit logMessage(QStringLiteral("[统一下载] 启动 文件数=%1 并发=%2").arg(m_totalFiles).arg(m_maxConcurrent));
    emitProgress(true);

    m_progressTimer->start();
    m_watchdogTimer->start();
    if (m_items.isEmpty()) {
        checkAllFinished();
        return;
    }
    for (const auto& item : m_items) {
        ++m_precheckPending;
        enqueuePrecheck(item, runId);
    }
}

void SingleGetDownloader::appendTasks(const QVector<Task>& tasks)
{
    if (tasks.isEmpty()) return;
    if (m_state != Running && m_state != Paused) {
        start(tasks);
        return;
    }
    const quint64 runId = m_runId;
    QVector<std::shared_ptr<Item>> added;
    for (const Task& t : tasks) {
        auto item = std::make_shared<Item>();
        item->task = t;
        item->task.sha1 = t.sha1.trimmed().toLower();
        QStringList unique;
        for (const QString& s : t.sources) {
            if (!s.isEmpty() && !unique.contains(s)) unique.append(s);
        }
        item->task.sources = unique;
        added.append(item);
        m_totalFiles++;
        if (t.size > 0) m_totalBytes += t.size;
    }
    std::stable_sort(added.begin(), added.end(),
                     [](const std::shared_ptr<Item>& a, const std::shared_ptr<Item>& b) {
                         return a->task.size > b->task.size;
                     });
    for (const auto& item : added) {
        m_items.append(item);
        ++m_precheckPending;
        enqueuePrecheck(item, runId);
    }
    qCInfo(logSingleGet) << QStringLiteral("追加任务 %1 个（总 %2）").arg(tasks.size()).arg(m_totalFiles);
    if (!m_progressTimer->isActive()) m_progressTimer->start();
    if (!m_watchdogTimer->isActive()) m_watchdogTimer->start();
    emitProgress(true);
}

void SingleGetDownloader::finishAppending()
{
    m_holdFinish = false;
    if (m_state == Running) dispatch();
    checkAllFinished();
}

void SingleGetDownloader::enqueuePrecheck(const std::shared_ptr<Item>& item, quint64 runId)
{
    QPointer<SingleGetDownloader> self(this);
    const Task task = item->task;
    const QString minecraftDir = m_minecraftDir;
    const QString fallbackDir = m_fallbackCacheDir;
    const QString contentCacheDir = m_contentCacheDir;
    auto* runnable = new SingleGetFunctionRunnable([self, item, task, minecraftDir, fallbackDir,
                                                     contentCacheDir, runId]() {
        const QString expectedSha1 = normalizedSha1(task.sha1);
        bool hit = false;
        qint64 actualSize = 0;

        auto check = [&](const QString& path) -> bool {
            if (!fileMatches(path, expectedSha1, task.size)) return false;
            actualSize = QFileInfo(path).size();
            return true;
        };

        if (check(task.savePath)) {
            hit = true;
            if (!contentCacheDir.isEmpty() && !expectedSha1.isEmpty())
                ContentCache::store(contentCacheDir, expectedSha1, task.savePath);
        }

        if (!hit && !fallbackDir.isEmpty() && !minecraftDir.isEmpty()
            && task.savePath.startsWith(minecraftDir)) {
            const QString fbPath = fallbackDir + task.savePath.mid(minecraftDir.length());
            if (check(fbPath)) {
                QDir().mkpath(QFileInfo(task.savePath).absolutePath());
                if (QFileInfo::exists(task.savePath)) QFile::remove(task.savePath);
                if (QFile::copy(fbPath, task.savePath)) {
                    hit = true;
                    if (!contentCacheDir.isEmpty() && !expectedSha1.isEmpty())
                        ContentCache::store(contentCacheDir, expectedSha1, fbPath);
                }
            }
        }

        if (!hit && !contentCacheDir.isEmpty() && !expectedSha1.isEmpty()) {
            if (ContentCache::restoreTo(contentCacheDir, expectedSha1, task.size, task.savePath)) {
                hit = true;
                actualSize = QFileInfo(task.savePath).size();
            }
        }

        if (self) {
            QMetaObject::invokeMethod(self, [self, item, hit, actualSize, runId]() {
                if (self) self->onPrecheckResult(item, hit, actualSize, runId);
            }, Qt::QueuedConnection);
        }
    });
    m_prePool.start(runnable);
}

void SingleGetDownloader::onPrecheckResult(const std::shared_ptr<Item>& item, bool hit,
                                            qint64 actualSize, quint64 runId)
{
    if (runId != m_runId || m_state == Cancelled || m_state == Done) return;
    if (!item || item->finished) return;
    if (m_precheckPending > 0) --m_precheckPending;
    item->cacheChecked = true;
    if (hit) {
        item->finished = true;
        const qint64 sz = actualSize > 0 ? actualSize : qMax<qint64>(0, item->task.size);
        m_completedFiles++;
        m_cacheHits++;
        m_cacheBytes += sz;
        m_downloadedBytes += sz;
        m_lastBytesAdvanceMs = m_runClock.elapsed();
        emit fileProgress(item->task.sources.value(0), item->task.name, sz, qMax(sz, item->task.size),
                          item->task.savePath);
        emit fileFinished(item->task.savePath, true);
        emitProgress(true);
        checkAllFinished();
        return;
    }
    enqueuePendingBySize(item);
    dispatch();
    checkAllFinished();
}

void SingleGetDownloader::enqueuePendingBySize(const std::shared_ptr<Item>& item)
{
    int lo = 0, hi = m_pending.size();
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (m_pending.at(mid)->task.size >= item->task.size) lo = mid + 1;
        else hi = mid;
    }
    m_pending.insert(lo, item);
}

void SingleGetDownloader::dispatch()
{
    if (m_state != Running) return;
    while (m_inFlight.size() < m_maxConcurrent && !m_pending.isEmpty()) {
        const auto item = m_pending.takeFirst();
        if (!item || item->finished) continue;
        if (item->task.sources.isEmpty() || item->mirrorIndex >= item->task.sources.size()) {
            finishItemFailed(item, QStringLiteral("没有可用下载源"));
            continue;
        }
        startAttempt(item);
    }
}

bool SingleGetDownloader::startAttempt(const std::shared_ptr<Item>& item)
{
    const QString url = item->task.sources.value(item->mirrorIndex);
    if (url.isEmpty()) {
        item->mirrorIndex = item->task.sources.size();
        finishItemFailed(item, QStringLiteral("下载源为空"));
        return false;
    }

    auto* f = new Flight();
    f->item = item;
    f->url = url;
    f->attemptStartMs = m_runClock.elapsed();
    f->wallMs = static_cast<int>(wallLimitMs(item->task.size));
    if (!item->task.sha1.isEmpty())
        f->hash = std::make_unique<QCryptographicHash>(QCryptographicHash::Sha1);
    if (!item->resumeData.isEmpty() && item->task.size > item->resumeData.size()) {
        f->data = std::move(item->resumeData);
        item->resumeData.clear();
        f->received = f->data.size();
        f->resuming = true;
        if (f->hash) f->hash->addData(f->data);
    } else if (!item->resumeData.isEmpty()) {
        item->resumeData.clear();
    }

    QNetworkRequest req{QUrl(url)};
    req.setRawHeader("User-Agent", "ShadowLauncher/1.0");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    {
        QHttp1Configuration h1cfg;
        h1cfg.setNumberOfConnectionsPerHost(255);
        req.setHttp1Configuration(h1cfg);
    }
    if (m_speedLimitBps > 0) {
        req.setTransferTimeout(0);
    } else {
        req.setTransferTimeout(m_requestTimeoutMs);
    }
    if (f->resuming) {
        req.setRawHeader("Range", "bytes=" + QByteArray::number(f->received) + "-");
        qCInfo(logSingleGet) << "resume" << item->task.name << "from" << f->received
                             << "/" << item->task.size << "src=" << item->mirrorIndex;
    }

    const int namIdx = m_namRoundRobin;
    m_namRoundRobin = (m_namRoundRobin + 1) % 4;
    QNetworkReply* reply = m_nam[namIdx]->get(req);
    if (m_speedLimitBps > 0) reply->setReadBufferSize(kThrottleChunkBytes);
    f->reply = reply;
    m_inFlight.insert(reply, f);
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() { onReadyRead(reply); });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() { onFinished(reply); });
    return true;
}

void SingleGetDownloader::onReadyRead(QNetworkReply* reply)
{
    auto it = m_inFlight.find(reply);
    if (it == m_inFlight.end()) return;
    Flight* f = it.value();
    if (!f || m_state != Running) return;
    if (m_speedLimitBps > 0) pumpThrottled(f);
    else processChunk(f, reply->readAll());
}

void SingleGetDownloader::processChunk(Flight* f, const QByteArray& chunk)
{
    if (!f || chunk.isEmpty()) return;
    if (f->resuming) {
        // 首包确认服务器是否接受 Range：206 保留前缀续写；200 表示忽略 Range，丢弃旧前缀重算。
        const int status = f->reply ? f->reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
        if (status == 200) {
            qCInfo(logSingleGet) << "range ignored, restart from zero" << f->item->task.name;
            if (f->item->countedBytes > 0) {
                m_downloadedBytes -= f->item->countedBytes;
                f->item->countedBytes = 0;
            }
            f->data.clear();
            f->received = 0;
            if (f->hash) f->hash = std::make_unique<QCryptographicHash>(QCryptographicHash::Sha1);
        }
        f->resuming = false;
    }
    // 主线程只收包 + 增量 SHA-1；写盘/原子提交交给 IO 池，避免 5480 次文件写/改名
    // 阻塞 QNAM 事件循环（实测在主线程写使统一引擎冷装从 ~20s 退化到 ~32s）。
    f->data.append(chunk);
    const qint64 n = chunk.size();
    if (f->hash) f->hash->addData(chunk);
    f->received += n;
    f->item->countedBytes += n;
    m_downloadedBytes += n;
    const qint64 now = m_runClock.elapsed();
    m_lastBytesAdvanceMs = now;
    if (now - f->lastEmitMs >= kFileProgressEmitMs) {
        f->lastEmitMs = now;
        qint64 total = f->item->task.size;
        if (total <= 0 && f->reply)
            total = f->reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
        emit fileProgress(f->url, f->item->task.name, f->received,
                          total > 0 ? total : f->received, f->item->task.savePath);
    }
}

void SingleGetDownloader::pumpThrottled(Flight* f)
{
    if (!f || !f->reply || m_state != Running) return;
    if (!m_inFlight.contains(f->reply)) return;
    QNetworkReply* reply = f->reply;
    while (reply->bytesAvailable() > 0) {
        const qint64 now = m_runClock.elapsed();
        if (m_limitLastRefillMs == 0) m_limitLastRefillMs = now;
        const qint64 dt = qMax<qint64>(0, now - m_limitLastRefillMs);
        m_limitLastRefillMs = now;
        const double burst = qMax<qint64>(16 * 1024, static_cast<qint64>(m_speedLimitBps * 0.25));
        m_limitTokens = qMin(burst, m_limitTokens + dt * m_speedLimitBps / 1000.0);
        if (m_limitTokens < 1.0) {
            if (f->throttleWaiting) return;
            f->throttleWaiting = true;
            const int waitMs = qBound(5, static_cast<int>(qCeil((1.0 - m_limitTokens) * 1000.0 / m_speedLimitBps)), 200);
            QTimer::singleShot(waitMs, reply, [this, reply]() {
                auto it = m_inFlight.find(reply);
                if (it == m_inFlight.end() || !it.value()) return;
                it.value()->throttleWaiting = false;
                if (m_state == Running) pumpThrottled(it.value());
            });
            return;
        }
        const qint64 maxRead = qMin<qint64>(reply->bytesAvailable(),
            qMin<qint64>(static_cast<qint64>(m_limitTokens), kThrottleChunkBytes));
        if (maxRead < 1) break;
        const QByteArray chunk = reply->read(maxRead);
        m_limitTokens -= chunk.size();
        processChunk(f, chunk);
        if (f->ioFailed) return;
    }
    if (f->finishPending && reply->bytesAvailable() == 0)
        completeSuccess(f);
}

void SingleGetDownloader::onFinished(QNetworkReply* reply)
{
    auto it = m_inFlight.find(reply);
    if (it == m_inFlight.end()) return;
    Flight* f = it.value();
    if (!f) return;
    if (m_state == Paused || m_state == Cancelled || m_state == Done) {
        releaseFlight(f, true);
        return;
    }
    if (m_state != Running) {
        releaseFlight(f, true);
        return;
    }

    const QNetworkReply::NetworkError err = reply->error();
    if (err != QNetworkReply::NoError || f->ioFailed) {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QString why = f->ioFailed ? QStringLiteral("写入失败")
            : QStringLiteral("%1(HTTP %2, %3B)").arg(reply->errorString()).arg(status).arg(f->received);
        qCInfo(logSingleGet) << "attempt failed" << f->item->task.name << why
                             << "src=" << f->item->mirrorIndex << "attempt=" << f->item->attempt;
        if (f->ioFailed) {
            auto item = f->item;
            if (item->countedBytes > 0) { m_downloadedBytes -= item->countedBytes; item->countedBytes = 0; }
            releaseFlight(f, true);
            item->mirrorIndex = item->task.sources.size();
            finishItemFailed(item, why);
            return;
        }
        const bool nextCandidate = (status == 404 || status == 403 || status == 400
                                    || status == 410 || status == 401 || status == 451)
            || (f->item->attempt + 1 >= kAttemptsPerSource);
        int delay = kRetryBackoffMs * (f->item->attempt + 1);
        if (status == 429 || status == 503) {
            const int ra = retryAfterMs(reply);
            if (ra > 0) delay = ra;
        }
        const bool keepPartial = f->received > 0 && f->item->task.size > f->received
            && (status == 200 || status == 206);
        retryOrFail(f, why, nextCandidate, delay, keepPartial);
        return;
    }

    // Success path: drain any buffered bytes first (throttled mode may still have bytes).
    if (m_speedLimitBps > 0) {
        f->finishPending = true;
        if (reply->bytesAvailable() > 0) {
            pumpThrottled(f);
            return;
        }
        completeSuccess(f);
        return;
    }
    processChunk(f, reply->readAll());
    if (f->ioFailed) {
        auto item = f->item;
        if (item->countedBytes > 0) { m_downloadedBytes -= item->countedBytes; item->countedBytes = 0; }
        releaseFlight(f, true);
        item->mirrorIndex = item->task.sources.size();
        finishItemFailed(item, QStringLiteral("写入失败"));
        return;
    }
    completeSuccess(f);
}

void SingleGetDownloader::completeSuccess(Flight* f)
{
    if (!f || !f->item || !f->reply) return;
    auto item = f->item;
    QNetworkReply* reply = f->reply;
    const QString url = f->url;
    const qint64 received = f->received;
    const QByteArray expectedSha1 = item->task.sha1;

    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const qint64 contentLen = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
    if (httpStatus == 206) {
        // Range 续传：206 的 Content-Length 只是剩余段；总长看 Content-Range 的 /total。
        const QString cr = QString::fromLatin1(reply->rawHeader("Content-Range")).trimmed();
        const qint64 total = cr.section('/', 1, 1).trimmed().toLongLong();
        if (total > 0 && received != total) {
            retryOrFail(f, QStringLiteral("续传总长度不符 %1/%2").arg(received).arg(total), false, kRetryBackoffMs);
            return;
        }
    } else if (contentLen > 0 && received != contentLen) {
        retryOrFail(f, QStringLiteral("响应长度不符 %1/%2").arg(received).arg(contentLen), false, kRetryBackoffMs);
        return;
    }
    if (item->task.size > 0 && received != item->task.size) {
        retryOrFail(f, QStringLiteral("文件大小不符 %1/%2").arg(received).arg(item->task.size), true, 0);
        return;
    }
    if (!expectedSha1.isEmpty()) {
        const QString actual = QString::fromLatin1(f->hash ? f->hash->result().toHex() : QByteArray());
        if (actual != QString::fromLatin1(expectedSha1)) {
            retryOrFail(f, QStringLiteral("SHA1 不符"), true, 0);
            return;
        }
    }
    // 网络/哈希通过后，把内存缓冲交给 IO 池：QSaveFile 写临时文件 + 校验写长 + commit
    // 原子改名都在 worker 线程；主线程立刻释放连接槽继续下一个请求。
    QByteArray payload = std::move(f->data);
    const QString savePath = item->task.savePath;
    const quint64 runId = m_runId;
    auto abortToken = m_abortToken;
    releaseFlight(f, true);
    ++m_writePending;
    QPointer<SingleGetDownloader> self(this);
    m_writePool.start(new SingleGetFunctionRunnable(
        [self, item, payload = std::move(payload), savePath, url, runId, abortToken]() {
        bool ok = false;
        if (abortToken && abortToken->loadRelaxed() == 0) {
            const QString parent = QFileInfo(savePath).absolutePath();
            QDir().mkpath(parent);
            QSaveFile out(savePath);
            if (out.open(QIODevice::WriteOnly)) {
                const qint64 n = out.write(payload);
                if (n == payload.size() && abortToken->loadRelaxed() == 0 && out.commit()) {
                    ok = true;
                } else {
                    out.cancelWriting();
                }
            }
        }
        if (!self) return;
        QMetaObject::invokeMethod(self, [self, item, ok, url, runId]() {
            if (self) self->onWriteFinished(item, ok, url, runId);
        }, Qt::QueuedConnection);
    }));
}

void SingleGetDownloader::onWriteFinished(const std::shared_ptr<Item>& item, bool ok,
                                           const QString& url, quint64 runId)
{
    if (runId != m_runId || m_state == Cancelled || m_state == Done) return;
    if (m_writePending > 0) --m_writePending;
    if (!item || item->finished) { checkAllFinished(); return; }
    if (!ok) {
        finishItemFailed(item, QStringLiteral("写入或提交目标文件失败"));
        return;
    }

    item->finished = true;
    m_completedFiles++;
    const qint64 sz = item->countedBytes;
    m_lastBytesAdvanceMs = m_runClock.elapsed();
    const QString savePath = item->task.savePath;
    const QString name = item->task.name;

    emit fileProgress(url, name, sz, item->task.size > 0 ? item->task.size : sz, savePath);
    emit fileFinished(savePath, true);

    if (!m_contentCacheDir.isEmpty() && !item->task.sha1.isEmpty()) {
        ++m_cacheWritesPending;
        const QString cacheDir = m_contentCacheDir;
        const QString sha = QString::fromLatin1(item->task.sha1);
        QPointer<SingleGetDownloader> self(this);
        m_cachePool.start(new SingleGetFunctionRunnable([self, cacheDir, sha, savePath, runId]() {
            ContentCache::store(cacheDir, sha, savePath);
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, runId]() {
                if (!self || runId != self->m_runId) return;
                if (self->m_cacheWritesPending > 0) --self->m_cacheWritesPending;
                self->checkAllFinished();
            }, Qt::QueuedConnection);
        }));
    }

    emitProgress(true);
    dispatch();
    checkAllFinished();
}

void SingleGetDownloader::retryOrFail(Flight* f, const QString& why, bool nextCandidate, int delayMs,
                                       bool keepPartial)
{
    if (!f) return;
    auto item = f->item;
    const int srcIndex = item->mirrorIndex;
    const int attempt = item->attempt;
    if (keepPartial && f->received > 0 && f->received < item->task.size && !f->data.isEmpty()) {
        // 保留已收前缀与进度计数；下一条连接用 Range: bytes=N- 续传（不重复下载、不归零进度）。
        item->resumeData = std::move(f->data);
    } else {
        if (item->countedBytes > 0) {
            m_downloadedBytes -= item->countedBytes;
            item->countedBytes = 0;
        }
        item->resumeData.clear();
    }
    releaseFlight(f, true);

    if (nextCandidate) {
        item->mirrorIndex++;
        item->attempt = 0;
    } else {
        item->attempt++;
        if (item->attempt >= kAttemptsPerSource) {
            item->mirrorIndex++;
            item->attempt = 0;
        }
    }
    if (item->mirrorIndex >= item->task.sources.size()) {
        finishItemFailed(item, why);
        return;
    }
    qCInfo(logSingleGet) << "retry" << item->task.name << why
                         << "from src" << srcIndex << "attempt" << attempt
                         << "-> src" << item->mirrorIndex << "attempt" << item->attempt
                         << "delayMs=" << delayMs;
    scheduleRetry(item, delayMs);
}

void SingleGetDownloader::finishItemFailed(const std::shared_ptr<Item>& item, const QString& why)
{
    if (!item || item->finished) return;
    if (item->countedBytes > 0) {
        m_downloadedBytes -= item->countedBytes;
        item->countedBytes = 0;
    }
    item->resumeData.clear();
    item->finished = true;
    m_failedFiles++;
    m_failedFilesList.append(item->task.sha1.isEmpty() ? item->task.savePath
                                                       : QString::fromLatin1(item->task.sha1));
    qCWarning(logSingleGet) << "failed" << item->task.name << why;
    emit logMessage(QStringLiteral("[统一下载] 失败 %1：%2").arg(item->task.name, why));
    emit fileFinished(item->task.savePath, false);
    emitProgress(true);
    dispatch();
    checkAllFinished();
}

void SingleGetDownloader::scheduleRetry(const std::shared_ptr<Item>& item, int delayMs)
{
    ++m_retryPending;
    const quint64 runId = m_runId;
    QTimer::singleShot(qMax(0, delayMs), this, [this, item, runId]() {
        if (runId != m_runId || m_state == Cancelled || m_state == Done) return;
        if (m_retryPending > 0) --m_retryPending;
        if (item->finished) { checkAllFinished(); return; }
        m_pending.prepend(item);
        dispatch();
        checkAllFinished();
    });
}

void SingleGetDownloader::releaseFlight(Flight* f, bool removeReply)
{
    if (!f) return;
    QNetworkReply* reply = f->reply;
    if (reply) {
        m_inFlight.remove(reply);
        if (removeReply) {
            reply->disconnect(this);
            reply->deleteLater();
        }
    }
    delete f;
}

void SingleGetDownloader::abortAllFlights(bool requeue)
{
    const auto flights = m_inFlight;
    m_inFlight.clear();
    for (auto it = flights.begin(); it != flights.end(); ++it) {
        Flight* f = it.value();
        if (!f) continue;
        auto item = f->item;
        if (item && item->countedBytes > 0) {
            m_downloadedBytes -= item->countedBytes;
            item->countedBytes = 0;
        }
        if (f->reply) {
            f->reply->disconnect(this);
            f->reply->abort();
            f->reply->deleteLater();
        }
        if (requeue && item && !item->finished) {
            item->attempt = 0;
            m_pending.prepend(item);
        }
        delete f;
    }
}

void SingleGetDownloader::pause()
{
    if (m_state != Running) return;
    m_state = Paused;
    abortAllFlights(true);
    m_currentSpeedBps = 0;
    emit logMessage(QStringLiteral("[统一下载] 已暂停"));
    emitProgress(true);
}

void SingleGetDownloader::resume()
{
    if (m_state != Paused) return;
    m_state = Running;
    m_lastSpeedBytes = m_downloadedBytes;
    m_lastSpeedMs = m_runClock.elapsed();
    m_lastBytesAdvanceMs = m_lastSpeedMs;
    if (m_speedLimitBps > 0) m_limitLastRefillMs = m_lastSpeedMs;
    emit logMessage(QStringLiteral("[统一下载] 已恢复"));
    dispatch();
    checkAllFinished();
}

void SingleGetDownloader::cancel()
{
    if (m_state == Idle || m_state == Done || m_state == Cancelled) return;
    ++m_runId;   // 作废预检/缓存写入等旧回调
    m_state = Cancelled;
    m_progressTimer->stop();
    m_watchdogTimer->stop();
    if (m_abortToken) m_abortToken->storeRelaxed(1);
    abortAllFlights(false);
    m_pending.clear();
    m_precheckPending = 0;
    m_retryPending = 0;
    m_cacheWritesPending = 0;
    m_writePending = 0;
    m_currentSpeedBps = 0;
    qCInfo(logSingleGet) << "cancelled";
    emit logMessage(QStringLiteral("[统一下载] 已取消"));
    if (!m_finishedEmitted) {
        m_finishedEmitted = true;
        emit allFinished(false, m_failedFiles, m_failedFilesList);
    }
}

void SingleGetDownloader::checkAllFinished()
{
    if (m_finishedEmitted) return;
    if (m_holdFinish) return;
    if (m_state != Running) return;
    if (m_precheckPending > 0 || !m_pending.isEmpty() || !m_inFlight.isEmpty()
        || m_retryPending > 0 || m_cacheWritesPending > 0 || m_writePending > 0) return;
    if (m_completedFiles + m_failedFiles < m_totalFiles) return;

    m_finishedEmitted = true;
    m_state = Done;
    m_progressTimer->stop();
    m_watchdogTimer->stop();
    m_currentSpeedBps = 0;
    emitProgress(true);
    const bool ok = (m_failedFiles == 0);
    qCInfo(logSingleGet) << QStringLiteral("all done ok=%1 files=%2/%3 cached=%4 failed=%5")
        .arg(ok ? 1 : 0).arg(m_completedFiles).arg(m_totalFiles).arg(m_cacheHits).arg(m_failedFiles);
    emit logMessage(QStringLiteral("[统一下载] 全部结束 成功=%1 失败=%2 缓存命中=%3")
                        .arg(m_completedFiles).arg(m_failedFiles).arg(m_cacheHits));
    emit allFinished(ok, m_failedFiles, m_failedFilesList);
}

void SingleGetDownloader::emitProgress(bool force)
{
    const qint64 now = m_runClock.elapsed();
    if (!force && m_lastProgressEmitMs > 0 && now - m_lastProgressEmitMs < kProgressTickMs) return;
    m_lastProgressEmitMs = now;
    emit progressChanged(m_completedFiles, m_totalFiles,
                         qMax<qint64>(0, m_downloadedBytes), m_totalBytes);
}

} // namespace ShadowLauncher
