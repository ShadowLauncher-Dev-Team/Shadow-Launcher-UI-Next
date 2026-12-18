// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once

#include <QByteArray>
#include <QAtomicInt>
#include <QElapsedTimer>
#include <QMap>
#include <QObject>
#include <QQueue>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>
#include <QVector>

#include <memory>

class QNetworkAccessManager;
class QNetworkReply;
class QCryptographicHash;

namespace ShadowLauncher {

/// MC 本体统一文件下载器（单 GET + 流式 SHA-1 + 原子落盘 + 确定性尾部）。
///
/// 一个缺失文件 = 一个任务 = 一次普通 GET（不做多连接 Range 分片）：
///   - 全局在途上限（m_maxConcurrent），所有库/资源/client.jar 同一队列；
///   - readyRead 直接流式写 QSaveFile 并增量 SHA-1，校验通过才 commit 原子改名；
///   - 候选源顺序失败切换；每源最多 2 次尝试；无数据超时 + 绝对墙钟兜底；
///   - 异步预检本地/回退/共享 SHA-1 缓存；下载成功后回写共享缓存；
///   - 真正暂停（中止在途并丢弃半成品，恢复后重下该文件）、取消即清理临时文件。
class SingleGetDownloader : public QObject {
    Q_OBJECT
public:
    struct Task {
        QString name;
        QString savePath;
        QStringList sources;     // ordered unique candidates
        QByteArray sha1;         // lowercase hex, empty = no expected hash
        qint64 size = 0;         // expected bytes, <=0 unknown
    };

    explicit SingleGetDownloader(QObject* parent = nullptr);
    ~SingleGetDownloader() override;

    void setMaxConcurrent(int n);
    void setSpeedLimitMB(double mbps);
    void setMinecraftDir(const QString& dir) { m_minecraftDir = dir; }
    void setFallbackCacheDir(const QString& dir) { m_fallbackCacheDir = dir; }
    void setContentCacheDir(const QString& dir) { m_contentCacheDir = dir; }
    /// 测试/诊断可调：无数据超时与单次尝试绝对墙钟（生产默认 10s / 20s 小文件、45s 大文件）
    void setRequestTimeoutMs(int ms) { m_requestTimeoutMs = qMax(100, ms); }
    void setAttemptWallMs(int ms) { m_attemptWallOverrideMs = qMax(200, ms); }

    void start(const QVector<Task>& tasks, bool holdFinish = false);
    void appendTasks(const QVector<Task>& tasks);
    /// 结束 holdFinish 状态：追加任务阶段完成后再允许 allFinished（避免库先完成就提前收尾）。
    void finishAppending();
    void pause();
    void resume();
    void cancel();

    int completedFiles() const;
    int totalFiles() const;
    int failedFiles() const { return m_failedFiles; }
    qint64 downloadedBytes() const;
    qint64 totalBytes() const;
    qint64 cachedBytes() const;
    qint64 networkBytes() const { return downloadedBytes() - cachedBytes(); }
    qint64 currentSpeedBps() const { return m_currentSpeedBps; }
    bool isRunning() const { return m_state == Running; }

signals:
    void progressChanged(int completedFiles, int totalFiles,
                         qint64 downloadedBytes, qint64 totalBytes);
    void fileProgress(const QString& url, const QString& fileName,
                      qint64 received, qint64 total, const QString& savePath);
    void fileFinished(const QString& localPath, bool success);
    void allFinished(bool success, int failedCount, const QStringList& failedFiles);
    void logMessage(const QString& msg);

private:
    enum State { Idle, Running, Paused, Cancelled, Done };

    struct Item {
        Task task;
        int mirrorIndex = 0;
        int attempt = 0;
        qint64 countedBytes = 0;   // bytes currently included in m_downloadedBytes for this item
        QByteArray resumeData;     // 已收前缀：断连续传（Range: bytes=N-）用，不重复下已收字节
        bool cacheChecked = false;
        bool finished = false;
    };

    struct Flight {
        std::shared_ptr<Item> item;
        QNetworkReply* reply = nullptr;
        std::unique_ptr<QCryptographicHash> hash;
        QByteArray data;          // 网络数据缓冲（主线程只收包+增量 SHA1；落盘交给 IO 池）
        QString url;
        qint64 received = 0;
        qint64 attemptStartMs = 0;
        int wallMs = 20000;
        bool finishPending = false;
        bool resuming = false;     // 本次请求带 Range；首包确认服务器 206 后清标志
        bool abortByWatchdog = false;
        bool ioFailed = false;
        bool throttleWaiting = false;
        qint64 lastEmitMs = 0;
    };

    void enqueuePrecheck(const std::shared_ptr<Item>& item, quint64 runId);
    void enqueuePendingBySize(const std::shared_ptr<Item>& item);
    void onPrecheckResult(const std::shared_ptr<Item>& item, bool hit, qint64 actualSize,
                          quint64 runId);
    void dispatch();
    bool startAttempt(const std::shared_ptr<Item>& item);
    void onReadyRead(QNetworkReply* reply);
    void onFinished(QNetworkReply* reply);
    void pumpThrottled(Flight* f);
    void processChunk(Flight* f, const QByteArray& chunk);
    void completeSuccess(Flight* f);
    void onWriteFinished(const std::shared_ptr<Item>& item, bool ok, const QString& url,
                         quint64 runId);
    void retryOrFail(Flight* f, const QString& why, bool nextCandidate, int delayMs,
                     bool keepPartial = false);
    void finishItemFailed(const std::shared_ptr<Item>& item, const QString& why);
    void scheduleRetry(const std::shared_ptr<Item>& item, int delayMs);
    void checkAllFinished();
    void emitProgress(bool force = false);
    void abortAllFlights(bool requeue);
    void releaseFlight(Flight* f, bool removeReply);
    qint64 wallLimitMs(qint64 size) const;
    QString prefix() const { return QStringLiteral("[SingleGet]"); }

    State m_state = Idle;
    quint64 m_runId = 0;
    int m_maxConcurrent = 64;
    double m_speedLimitBps = 0;
    int m_requestTimeoutMs = 10000;
    int m_attemptWallOverrideMs = 0;
    QString m_minecraftDir;
    QString m_fallbackCacheDir;
    QString m_contentCacheDir;

    QNetworkAccessManager* m_nam[4] = {};
    int m_namRoundRobin = 0;
    QVector<std::shared_ptr<Item>> m_items;
    QList<std::shared_ptr<Item>> m_pending;
    QMap<QNetworkReply*, Flight*> m_inFlight;
    QThreadPool m_prePool;
    QThreadPool m_writePool;
    QThreadPool m_cachePool;
    QTimer* m_progressTimer = nullptr;
    QTimer* m_watchdogTimer = nullptr;
    QElapsedTimer m_runClock;

    int m_completedFiles = 0;
    int m_failedFiles = 0;
    int m_totalFiles = 0;
    int m_cacheHits = 0;
    qint64 m_totalBytes = 0;
    qint64 m_downloadedBytes = 0;   // network bytes currently buffered/written + cache-hit bytes
    qint64 m_cacheBytes = 0;
    int m_precheckPending = 0;
    int m_retryPending = 0;
    int m_cacheWritesPending = 0;
    int m_writePending = 0;
    std::shared_ptr<QAtomicInt> m_abortToken;
    bool m_finishedEmitted = false;
    bool m_holdFinish = false;
    QStringList m_failedFilesList;

    qint64 m_currentSpeedBps = 0;
    qint64 m_lastSpeedBytes = 0;
    qint64 m_lastSpeedMs = 0;
    qint64 m_lastBytesAdvanceMs = 0;
    qint64 m_lastProgressEmitMs = 0;

    // Token bucket for optional speed limit (async throttling; never blocks GUI thread).
    double m_limitTokens = 0;
    qint64 m_limitLastRefillMs = 0;
};

} // namespace ShadowLauncher
