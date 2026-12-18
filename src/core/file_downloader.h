// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
//
// Per-file download engine v9 — thread-pool based, phased acceleration.
//
// Key improvements over v8:
//   - QThreadPool instead of QThread::create (avoids OS thread thrash)
//   - Per-worker thread-local QNAM with per-request HTTP/1.1 config (QNAM is not thread-safe)
//   - DNS pre-resolution + IP reliability scoring
//   - Per-host health tracking (consecutive failures, degraded hosts)
//   - Phased acceleration: first-thread-for-all → speed-floor-thread-split
//   - Removed QThread::msleep(50) BMCLAPI serial bottleneck
//   - Removed static s_lastProgressEmitMs race condition

#pragma once
#include <QObject>
#include <QNetworkAccessManager>
#include <QElapsedTimer>
#include <QAtomicInt>
#include <QAtomicInteger>
#include <QMutex>
#include <QList>
#include <QString>
#include <QMap>
#include <QSet>
#include <QThreadPool>
#include <memory>
#include <QTimer>
#include <QNetworkReply>

class QHostInfo;

namespace ShadowDownloader {

// ── Per-thread download state ──
struct DownloadThread {
    // 单次请求最多覆盖多少字节。给「切分」留出安全的未请求尾部：
    // 请求越窄，能安全切给新线程的区间越多，且永不与在途请求重叠。
    static constexpr qint64 kRequestWindowBytes = 8LL * 1024 * 1024;
    int uuid = 0;
    qint64 downloadStart = 0;
    qint64 downloadEnd = 0;
    qint64 downloadDone = 0;
    QString sourceUrl;
    QString tempPath;
    qint64 lastReceiveTime = 0;
    int state = 0;  // 0=waiting,1=connecting,2=downloading,3=finished,4=failed
    bool retried = false;   // 分片失败已重试（保留旧字段，兼容既有判断）
    int  retryCount = 0;    // 2026-11-20：分片重下次数（最多 kMaxShardRetries）
    qint64 segDone() const { return downloadDone; }
    bool isFullFile = false;  // 服务器返回全文件（忽略 Range）→ 整文件数据，合并优先用

    // ── 尾程慢速检测（2026-08-05）──
    qint64 slowBaseMs = 0;       // 慢速观测基线（getElapsedMs 时间戳）
    qint64 slowBaseBytes = 0;    // 慢速观测基线字节
    int    slowStreak = 0;       // 连续慢速采样计数（≥ kSlowStreakLimit → 切分）
    QAtomicInt watchdogAbort{0}; // 主线程请求中止当前连接（worker 轮询消费后清零）
    // 主线程 tryAddThread 切分本线程时置 1：worker 收到后立刻 abort 在途请求，
    // 用缩小后的 Range 重发（已收字节保留，零重复下载）。2026-11-17
    QAtomicInt rangeShrunk{0};
    // 已发出的 Range 终点（独占）。切分只允许落在它之后 —— 因为已经发出去的请求
    // 改不了，只有「还没请求」的区间才能安全分给别人。2026-11-17
    QAtomicInteger<qint64> requestedEnd{0};
    int    watchdogAbortCount = 0; // 已中止次数（预算，主线程锁内读写）

    qint64 downloadUndone() const { return downloadEnd - downloadStart - downloadDone; }
};

// ── Per-file download state ──
struct FileDownload {
    QString localPath;
    QString localName;
    qint64 fileSize = -2;      // -2=unknown, -1=cannot determine
    /// addFile 声明的原始大小（D12）：运行中 fileSize 会被 10MB 占位值 / Content-Length
    /// 改写，二次 start() 只能回到这个基线，不能沿用上一轮的残留值。
    qint64 declaredSize = -2;
    bool isUnknownSize = false;
    /// fileSize 是占位值（如未知大小时的 10MB 假值）：不能拿它做完整性判定。
    bool sizeIsPlaceholder = false;
    /// 本次下载是否已经往最终路径写过字节（取消时要删除——否则留下满尺寸/半截文件）
    bool targetWritten = false;
    /// 已通过校验/合并并成功收尾（取消时不得删除）
    bool committed = false;
    bool isNoSplit = false;
    // 2026-11-20：分片覆盖不连续时的一次「整文件单连接」兜底（已用过 = true，防无限循环）
    bool singleFallbackUsed = false;    // files < 50MB, single range
    int state = 0;             // 0=waiting,1=connecting,2=downloading,3=merging,4=finished,5=failed
    QStringList orderedSources;
    QVector<int> sourceFailCounts;   // per-source 失败计数（主流启动器 NetSource.FailCount 语义）
    bool retriedOnce = false;        // 全源失败后已重置重试一轮（主流启动器 Retried 标志）
    QList<std::shared_ptr<DownloadThread>> threads;
    QByteArray expectedSha1;
    bool needsJarStrip = false;

    qint64 totalDone() const {
        qint64 sum = 0;
        for (auto& t : threads) sum += t->downloadDone;
        return sum;
    }
};

// ── Main downloader ──
// Forward declaration for QRunnable friend
class DownloadWorker;

class FileDownloader : public QObject {
    Q_OBJECT
    friend class DownloadWorker;
public:
    explicit FileDownloader(QObject* parent = nullptr);
    ~FileDownloader() override;

    void addFile(const QString& localPath, const QString& localName,
                 const QStringList& sources, qint64 expectedSize = -1,
                 const QByteArray& sha1 = QByteArray(),
                 bool jarStrip = false,
                 bool skipCacheCheck = false);
    /// 调用方已后台预检确认文件 SHA1 命中：直接计入完成，不读盘不排队。
    void notifyCacheHit(const QString& localPath, qint64 size);
    void start();
    void pause();
    void resume();
    void cancel();
    void addInFlightReply(QNetworkReply* reply);
    void removeInFlightReply(QNetworkReply* reply);

    // 2026-11-19 修正：这里原本夹到 **24**，而调用方（version_downloader）
    // 传进来的是设置里的并发（默认 192，夹到 512）。结果「并发 192」只对山海经生效，
    // 夸父（库/jar）一直被钉在 24 —— 76 个库文件只能 24 路并行。
    // 与 per-host 上限的关系也塌了：hostCanAccept 里 qBound(8, m_maxThreads, 64)
    // 在 m_maxThreads=24 时恒等于 24，"单主机 64 上限"的保护根本不可能生效。
    void setMaxThreads(int n) { m_maxThreads = qBound(1, n, 256); }
    int maxThreads() const { return m_maxThreads; }
    void setSpeedLimitMB(double mb) { m_speedLimitBps.storeRelaxed(static_cast<qint64>(mb * 1024 * 1024)); }
    /// 模组下载专项模式（ModpackDownloader 实例开启；MC 下载实例保持默认关闭）：
    /// 1) 禁用 HTTP/2（MCIM 镜像 H2 连接不稳，Connection closed 断连）
    /// 2) 分片阈值 50MB → 1MB（PCL 同款，突破单连接限速）
    /// 3) 空闲无数据超时（30s 无数据才断，慢速大文件不被整体超时误杀）
    /// 4) 网络错误立即换源，全部源耗尽后重置源列表整体重试一轮（PCL 失败策略）
    /// 5) Accept-Encoding: identity（Qt 无自动解压，防服务器 gzip 导致 SHA1 不符）
    /// 默认关闭 ⇒ MC 下载行为与既有完全一致。
    void setModpackMode(bool on) { m_modpackMode = on; }
    bool modpackMode() const { return m_modpackMode; }
    /// Set the working Minecraft directory (used for cache fallback path computation).
    void setMinecraftDir(const QString& dir) { m_minecraftDir = dir; }
    /// If a file is not found in the working dir, check this fallback dir for
    /// a matching SHA1 and copy locally instead of re-downloading.
    void setCacheFallbackDir(const QString& dir) { m_cacheFallbackDir = dir; }
    /// 跨版本/跨游戏目录共享的 SHA-1 内容缓存根目录（见 utils/content_cache.h）
    void setContentCacheDir(const QString& dir) { m_contentCacheDir = dir; }

    int completedFiles() const { return m_completedFiles.loadRelaxed(); }
    int totalFiles() const { return m_totalFiles.loadRelaxed(); }
    int failedFiles() const { return m_failedFiles.loadRelaxed(); }
    qint64 downloadedBytes() const { return m_downloadedBytes.loadRelaxed(); }
    qint64 totalBytes() const { return m_totalBytes.loadRelaxed(); }
    /// Bytes from cache hits. 缓存命中分支不再累加（保持 0），仅供上层口径兼容。
    qint64 cachedBytes() const { return m_cacheBytes.loadRelaxed(); }
    /// Network-only bytes：m_downloadedBytes 已只含真实网络字节。
    qint64 networkBytes() const { return m_downloadedBytes.loadRelaxed(); }
    int activeThreads() const { return m_activeThreads.loadRelaxed(); }

    double currentSpeedMBps() const;
    /// 进程内已创建的 QNAM 数量（验收用：应为"线程数量级"，不是"文件数量级"）
    static int qnamCreatedTotal();
    /// 引擎当前速度（bytes/s）。单一来源：本引擎的窗口加权值（speedTick 计算）。
    /// 上层只允许格式化显示，**不得再做二次平滑/相加/减半**（DOWNLOAD_CONTRACT §4）。
    qint64 currentSpeedBps() const;
    bool isRunning() const { return m_state == Running; }

signals:
    void progressChanged(int completedFiles, int totalFiles,
                          qint64 downloadedBytes, qint64 totalBytes);
    void fileProgress(const QString& url, const QString& fileName,
                      qint64 received, qint64 total,
                      const QString& savePath = QString());
    void fileFinished(const QString& localPath, bool success);
    void allFinished();
    void logMessage(const QString& msg);

private:
    enum State { Idle, Running, Paused, Cancelled };
    State m_state = Idle;
    QAtomicInt m_cancelled{0};
    /// 暂停标志：worker 轮询它（50ms 粒度）并在暂停期间原地等待；
    /// pause() 同时 abort 在途 reply，真正停表（契约 §5：取消/暂停必须中止在途请求）。
    QAtomicInt m_paused{0};

    // ── Config ──
    int m_maxThreads = 12;
    QAtomicInteger<qint64> m_speedLimitBps{-1};
    bool m_modpackMode = false;   // 模组下载专项模式（默认关，MC 下载不受影响）

    // ── Cache fallback (gameDir cache for tempDir downloads) ──
    QString m_minecraftDir;       // working dir where files are downloaded to (tempDir for merged)
    QString m_cacheFallbackDir;   // real gameDir cache to check before downloading
    QString m_contentCacheDir;    // shared SHA-1 cache root (app data dir)

    // ── Thread pool (replaces QThread::create) ──
    QThreadPool m_threadPool;

    // (Per-worker QNAM in runWorker — no shared QNAM to avoid thread-safety issues)

    // ── File tracking ──
    QList<std::shared_ptr<FileDownload>> m_files;
    QMutex m_filesMutex;
    QAtomicInt m_totalFiles{0};
    QAtomicInt m_completedFiles{0};
    QAtomicInt m_failedFiles{0};
    QAtomicInt m_cacheHits{0};   // 缓存命中数（addFile 阶段累计，start 时统一入账）
    int m_cacheHitLogCtr = 0;    // 命中日志节流计数（2026-08-05）
    QAtomicInteger<qint64> m_downloadedBytes{0};  // 仅真实网络收发字节（缓存命中不累加）
    QAtomicInteger<qint64> m_cacheBytes{0};
    // 2026-11-19：start() 会把 m_cacheHits 取出清零（入账到 completed），
    // 而收尾汇总又去读这个计数 → 汇总里「缓存命中」恒为 0（日志实测 3 次命中 0）。
    // 这里留一份基数，收尾时用它报告真实命中数。
    int m_cacheHitBase = 0;  // 保留字段：缓存命中分支已不累加，恒为 0（不参与速度）
    QAtomicInteger<qint64> m_totalBytes{0};
    QAtomicInt m_activeThreads{0};
    QAtomicInt m_nextUuid{0};

    // ── In-flight reply tracking (for immediate abort on cancel) ──
    mutable QMutex m_inflightMutex;
    QList<QNetworkReply*> m_inflightReplies;

    // ── 分阶段调度 ──
    enum Phase { PhaseFirstThread, PhaseAccelerate, PhaseSteady };
    Phase m_phase = PhaseFirstThread;

    // ── Per-host health ──
    struct HostStats {
        int  activeRequests = 0;
        int  consecutiveFails = 0;
        int  totalFails = 0;
        int  totalSuccess = 0;
        bool degraded = false;
        // ── 2026-11-19：降级必须有时限 ──
        // 旧逻辑：degraded 后 hostCanAccept 直接拒发新请求，而解除条件写的是
        // 「成功 3 次」——被拒发就永远成功不了 → **降级 = 本进程内永久拉黑**。
        // 官方 host 一旦被拉黑，后续所有库文件只能落到 BMCLAPI 慢节点上
        //（实测 32~40 请求/秒），表现就是「下载游戏库 0.2MB/s」。
        // 现在：降级只封锁降级窗口，到期自动放行一次重试。
        qint64 degradedUntilMs = 0;
    };
    mutable QMutex m_hostMutex;
    QMap<QString, HostStats> m_hostStats;

    static QString extractHost(const QString& url);
    static bool isMirrorUrl(const QString& url);
    bool hostCanAccept(const QString& host) const;
    void recordHostResult(const QString& host, bool ok);

    // ── DNS + IP reliability ──
    struct IPInfo {
        QStringList addresses;
        QMap<QString, double> reliability;
        qint64 lastResolveMs = 0;
    };
    mutable QMutex m_dnsMutex;
    QMap<QString, IPInfo> m_dnsCache;
    static constexpr qint64 kDnsCacheMs = 300000;
    static constexpr qint64 kDnsFailureBackoffMs = 60000;

    // ── Worker management ──
    std::shared_ptr<DownloadThread> tryStartFirstThread(std::shared_ptr<FileDownload> file);
    std::shared_ptr<DownloadThread> tryAddThread(std::shared_ptr<FileDownload> file);
    /// 尾程加速：慢速分片一分为二，新开连接并跑（老分片保留进度）
    std::shared_ptr<DownloadThread> trySplitSlowThread(std::shared_ptr<FileDownload> file,
                                                       std::shared_ptr<DownloadThread> th,
                                                       bool tailOnly = false);
    void launchWorker(std::shared_ptr<DownloadThread> th, std::shared_ptr<FileDownload> file);
    void runWorker(std::shared_ptr<DownloadThread> th, std::shared_ptr<FileDownload> file);
    bool mergeFile(std::shared_ptr<FileDownload> file);
    void onWorkerDone(std::shared_ptr<FileDownload> file);
    void updateStats();
    /// D12：把 m_files[*] 与全部运行态计数复位到「刚 addFile 完」的基线。
    /// 只由 start() 调用；首次 start() 时是恒等变换（行为不变）。
    void resetRunState();

    /// 对全部在途 reply 排队 abort（abort 必须在 reply 所属 worker 线程执行）。
    void abortInFlightReplies();
    /// 全局令牌桶限速：worker 每收到一块数据调用一次；超出部分按差额分片 sleep。
    // abortFlag 非空时：睡眠期间若被置位（线程范围被切分缩小）立即返回，
    // 避免"限速 sleep 期间继续堆数据 → 一次回调跳几 MB"（2026-11-17）
    void applySpeedLimit(qint64 deltaBytes, const QAtomicInt* abortFlag = nullptr);
    /// 暂停等待：worker 以 kPausePollMs 粒度轮询，可被 cancel 打断。
    void waitWhilePaused();

    // ── Speed tracking ──
    static constexpr int kMaxSpeedRecords = 30;
    // 主流启动器 速度门限（NetTaskSpeedLimitLow=256KB/s）——但 主流启动器 默认走镜像
    //（单连接快），官方源单连接仅 ~300KB/s 时 256KB/s 门限永远不触发分片
    // → 大文件单连接龟速（用户实测中期 <1MB/s）。调高到 4MB/s：
    // 低于期望速度就分片（官方多连接补偿单连接慢），速度到 4MB/s 自然停
    //（per-host/线程上限仍防爆）。
    static constexpr qint64 kSpeedLimitLowBps = 4LL * 1024 * 1024;
    // 链路「闲着」的判据：整机瞬时速度低于此值才允许给单个文件多开连接（2026-11-20）
    static constexpr qint64 kLinkIdleBps = 8LL * 1024 * 1024;
    // 单次尝试的最低吞吐兜底（2026-11-20）：解决「滴字节」连接永不超时的问题
    static constexpr qint64 kSlowAttemptWindowMs = 20000;
    static constexpr qint64 kSlowAttemptMinBps    = 24LL * 1024;
    static constexpr int    kMaxSlowAborts       = 2;
    // 单次连接尝试的墙钟上限（2026-11-20）：有续传，重来不亏；杜绝 141 秒的尝试
    static constexpr qint64 kMaxAttemptWallMs    = 45000;
    // 单线程总时限（2026-11-20）：慢连接可以换连接重试，但总时长要有个尽头
    static constexpr qint64 kMaxThreadTotalMs    = 180000;
    // 降级封锁的时长（2026-11-19）。到期自动放行一次试探性重连，
    // 否则「降级后不允许发请求 → 永远无法成功 3 次 → 永远降级」= 进程内永久拉黑。
    static constexpr qint64 kDegradeHoldMs = 30 * 1000;
    QList<qint64> m_speedRecords;
    QElapsedTimer m_speedTimer;
    qint64 m_lastSpeedBytes = 0;
    /// 本轮墙钟起点（D13：收尾打印「平均 MB/s」= 网络字节 / 本轮耗时）。
    qint64 m_runStartMs = 0;
    mutable QMutex m_speedMutex;
    double m_emaMbps = 0.0;
    qint64 m_instantBps = 0;   // 最近一次差分速度（主流启动器 Speed 语义，200ms 采样）——速度门限用
    // 连续「零字节」采样计数：用于契约 §4 的空闲归零（1.5s 无新字节 → 速度 0）
    int m_speedIdleTicks = 0;
    qint64 m_lastBytesWallMs = 0;   // 上一次真实新增字节的墙钟（空闲归零按它算，避免定时器抖动拖慢）
    static constexpr int kSpeedIdleZeroMs = 1500;
    QAtomicInteger<qint64> m_currentSpeedBps{0};  // 对外速度单值（bytes/s，speedTick 写入；禁止上层二次平滑）
    QAtomicInteger<qint64> m_speedFloorBps{256 * 1024};
    qint64 m_lastFloorIncreaseMs = 0;
    // ── 限速（DOWNLOAD_CONTRACT §11：限速必须真正作用于传输层）──
    // 全局虚拟时钟（不是每 worker 各自限速——否则 N 个 worker 会让实际吞吐变成 N 倍）。
    // 每个 worker 的 delta 在锁内串行预约“允许完成时刻”，聚合吞吐收敛到 m_speedLimitBps。
    static constexpr qint64 kSpeedLimitSleepSliceUs = 50 * 1000;  // 单次 sleep 上限（50ms，可被取消/暂停打断）
static constexpr qint64 kSpeedLimitMinSleepUs   = 4 * 1000;   // 欠账小于 4ms 不睡，先攒着（见 applySpeedLimit 注释）
    static constexpr int    kPausePollMs = 50;                    // 暂停轮询粒度
    mutable QMutex m_limitMutex;
    qint64 m_limitNextSlotUs = 0;   // 下一次允许完成数据的时刻（µs，0 = 未初始化）

    static constexpr qint64 kMinSpeedFloorBps = 256 * 1024;
    static constexpr double kFloorRatio = 0.85;        // 速度下限 = 加权均值 × kFloorRatio
    static constexpr qint64 kFloorDecayMs = 5000;      // 下限无增长衰减周期
    static constexpr int kManagerTickMs = 20;          // 调度轮询节拍（同主流启动器 20ms）
    static constexpr int kSpeedTickMs = 100;           // 速度采样节拍
    static constexpr int kMaxChunkAttempts = 5;        // 分片最大尝试次数（含首试）
    static constexpr int kRetryBackoffMs = 500;        // 分片重试退避
    // ── 尾程慢速切分（2026-08-05）──
    static constexpr qint64 kSlowScanMs = 500;             // 慢速扫描节拍
    static constexpr int    kSlowStreakLimit = 4;          // 连续 4 次（≈2s）确认慢速
    static constexpr qint64 kSlowSegBps = 128 * 1024;      // 单分片 <128KB/s 视为慢速
    static constexpr int    kMaxWatchdogAborts = 2;        // 每线程看门狗中止预算（防 attempt 耗尽）
    static constexpr qint64 kMinSplitPieceBytes = 32 * 1024; // 尾程切分最小粒度（32KB）
    static constexpr int kFirstAttemptTimeoutMs = 60000; // 分片首试超时
    // 2026-11-18（尾部卡死修复）：分片/片内空闲超时 30s → 12s。
    // 实测：一次冷装里 libraries.minecraft.net 首字节均 30 秒，5 个分片全部挂在
    // 30s 空闲超时上，于是「资源 18.3 秒就下完了，安装却还要再等 21 秒」。
    // setTransferTimeout 是「无数据流动」超时，正常在传的片不受影响；
    // 12s 足够宽松（官方 CDN 首字节 p90 仅 160ms），又能让死连接尽快换源。
    static constexpr int kChunkTimeoutMs = 12000;      // 分片重试超时
    static constexpr int kProgressEmitThrottleMs = 150;  // 进度发射节流

    // ── Timers ──
    QTimer* m_managerTimer = nullptr;
    QTimer* m_speedTimer2 = nullptr;
    void managerTick();
    void speedTick();
    qint64 m_lastSlowScanMs = 0;   // 尾程慢速扫描上次执行时间

    static QString formatSize(qint64 bytes);
    static qint64 getElapsedMs();
};

} // namespace ShadowDownloader
