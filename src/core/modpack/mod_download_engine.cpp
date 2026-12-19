// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173

#include "mod_download_engine.h"
#include "../engine_identity.h"

#include <QNetworkRequest>
#include <QNetworkReply>
#include <QHttp1Configuration>
#include <QDir>
#include <QFileInfo>
#include <QCryptographicHash>
#include <QDateTime>
#include <QUuid>
#include <QUrl>
#include <QDebug>
#include <algorithm>

#include "../../utils/logger.h"

namespace ShadowDownloader {
using namespace ShadowLauncher;

ModDownloadEngine::ModDownloadEngine(QObject* parent)
    : QObject(parent)
{
    m_pumpTimer.setInterval(50);
    m_pumpTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_pumpTimer, &QTimer::timeout, this, &ModDownloadEngine::pump);

    m_speedTimer.setInterval(100);
    m_speedTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_speedTimer, &QTimer::timeout, this, &ModDownloadEngine::speedTick);

    // 慢速看门狗：500ms 扫描低速文件 → 换源（治尾程龟速）
    m_watchTimer.setInterval(500);
    m_watchTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_watchTimer, &QTimer::timeout, this, &ModDownloadEngine::watchTick);

    m_speedClock.start();
}

ModDownloadEngine::~ModDownloadEngine()
{
    // 取消所有在途请求并清理临时文件
    for (auto& it : m_items) {
        if (it->reply) it->reply->abort();
        if (it->outFile && it->outFile->isOpen()) it->outFile->close();
        if (!it->tmpPath.isEmpty()) QFile::remove(it->tmpPath);
        for (auto& sg : it->segs) {
            if (sg.reply) sg.reply->abort();
            if (sg.outFile && sg.outFile->isOpen()) sg.outFile->close();
            if (!sg.partPath.isEmpty()) QFile::remove(sg.partPath);
        }
    }
}

void ModDownloadEngine::addFile(const QString& localPath, const QString& localName,
                                const QStringList& sources, qint64 expectedSize,
                                const QByteArray& sha1, bool jarStrip)
{
    auto it = std::make_shared<Item>();
    it->localPath = localPath;
    it->localName = localName;
    it->sources = sources;
    it->fileSize = expectedSize;
    it->expectedSha1 = sha1;
    it->total = expectedSize > 0 ? expectedSize : 0;
    m_items.append(it);
    m_totalFiles++;
    if (expectedSize > 0) m_totalBytes += expectedSize;
}

void ModDownloadEngine::start()
{
    if (m_state == Running) return;
    // 2026-12-17：复用同一实例再次 start() 必须把上一轮的运行态与统计全部复位。
    // 旧实现不清 m_completedFiles/m_failedFiles/m_downloadedBytes/m_largeActive/
    // item.resumeFrom/tmpPath/rangeChecked/enoughBytes… → 第二轮计数从旧值继续，
    // 旧临时文件/续传起点残留可能拼出带零洞的坏文件。先中止上一轮残留的请求与文件。
    for (auto& it : m_items) {
        if (it->reply) { it->reply->abort(); it->reply->deleteLater(); it->reply = nullptr; }
        if (it->idleTimer) { it->idleTimer->stop(); it->idleTimer->deleteLater(); it->idleTimer = nullptr; }
        if (it->outFile) { it->outFile->close(); it->outFile->deleteLater(); it->outFile = nullptr; }
        for (auto& sg : it->segs) {
            if (sg.reply) { sg.reply->abort(); sg.reply->deleteLater(); sg.reply = nullptr; }
            if (sg.idleTimer) { sg.idleTimer->stop(); sg.idleTimer->deleteLater(); sg.idleTimer = nullptr; }
            if (sg.outFile) { sg.outFile->close(); sg.outFile->deleteLater(); sg.outFile = nullptr; }
            if (!sg.partPath.isEmpty()) QFile::remove(sg.partPath);
        }
        it->segs.clear();
        if (!it->tmpPath.isEmpty()) QFile::remove(it->tmpPath);
        it->tmpPath.clear();
    }
    m_state = Running;
    m_cancelled = false;
    m_round = 0;
    m_active = 0;
    m_completedFiles = 0;
    m_failedFiles = 0;
    m_downloadedBytes = 0;
    m_totalBytes = 0;
    m_largeActive = 0;
    m_wastedBytes = 0;
    m_emaMbps = 0.0;
    m_speedRecords.clear();
    m_pending.clear();
    m_largePending.clear();
    m_totalFiles = m_items.size();

    // 任务大小降序（对齐夸父/山海经）：大文件先下，尾程只剩小文件，
    // 避免最后几个大文件单连接硬啃导致“越下越慢”的观感
    std::stable_sort(m_items.begin(), m_items.end(),
        [](const std::shared_ptr<Item>& a, const std::shared_ptr<Item>& b) {
            return a->fileSize > b->fileSize;   // 未知大小(-1)自然沉底
        });

    for (auto& it : m_items) {
        it->state = 0;
        it->sourceIdx = 0;
        it->failCount = 0;
        it->fallbackPassDone = false;
        it->received = 0;
        it->resumeFrom = 0;
        it->rangeChecked = false;
        it->enoughBytes = false;
        it->error.clear();
        it->slowSinceMs = 0;
        it->lastWatchBytes = 0;
        it->slowSwitchCount = 0;
        it->retried = 0;
        it->failedAtMs = 0;
        it->isLarge = (it->fileSize >= kLargeFileBytes);
        it->segFailedOnce = false;
        it->segmented = false;
        it->segAborting = false;
        it->upgrading = false;
        it->segPrefix = 0;
        it->segBytes = 0;
        if (it->fileSize > 0) m_totalBytes += it->fileSize;
        if (it->isLarge) {
            // 2026-12-17：≥50MB 大文件先走独占的大文件通道（pump 里同一时刻只跑一个、
            // 普通并发减半）。旧实现在这里对 idleDriven 场景也调用 prepareSegments →
            // 大文件开局就分片、m_largePending 恒空，独占语义与并发让频全部失效；
            // 尾程有空槽时仍由 watchTick 的运行中升级把它切成多段（按需提速）。
            m_largePending.append(it);
        } else {
            prepareSegments(it);            // ≥8MB 小文件按空闲槽分片
            if (it->segmented) continue;    // 分片自己调度，不进普通队列
            m_pending.append(it);
        }
    }
    m_lastSpeedBytes = m_downloadedBytes;
    m_speedClock.restart();
    m_pumpTimer.start();
    m_speedTimer.start();
    m_watchTimer.start();
    emit progressChanged(m_completedFiles, m_totalFiles, m_downloadedBytes, m_totalBytes);
    emit logMessage(engineBanner("jingwei"));
    emit logMessage(QStringLiteral("[精卫] 模组下载引擎启动 文件数=%1 最大并发=%2 大文件=%3")
                        .arg(m_totalFiles).arg(m_maxThreads).arg(m_largePending.size()));
    pump();
}

void ModDownloadEngine::cancel()
{
    if (m_state != Running) return;
    m_state = Cancelled;
    m_cancelled = true;
    m_pumpTimer.stop();
    m_speedTimer.stop();
    m_watchTimer.stop();
    for (auto& it : m_items) {
        if (it->state == 1 && it->reply) it->reply->abort();
        for (auto& sg : it->segs)
            if (sg.reply) sg.reply->abort();   // 取消后绝不能继续偷流量
    }
    emit logMessage(QStringLiteral("[精卫] 模组下载已取消"));
    // 注意：不 emit allFinished —— 上层 ModpackDownloader::cancel 自行收尾
}

// ═════════════════════════════════════════════════════════════════════════
// 调度
// ═════════════════════════════════════════════════════════════════════════

void ModDownloadEngine::pump()
{
    if (m_state != Running) return;
    pumpSegments();

    // ── 大文件单独通道（2026-11-14 实测）──
    // 281MB 的模组与 400 个小文件抢 12 路并发时只分到 143KB/s，
    // 需要 33 分钟，期间任何停顿都会被换源重来。
    // 所以大文件不进普通队列：同一时刻只跑 1 个，且它跑时普通并发减半。
    if (m_largeActive == 0 && !m_largePending.isEmpty()) {
        auto big = m_largePending.takeFirst();
        if (big->state == 0) {
            big->state = 1;
            m_active++;
            m_largeActive++;
            emit logMessage(QStringLiteral("[精卫] [大文件通道] 开始独占 %1（%2 MB），普通并发临时降至 %3")
                                .arg(big->localName)
                                .arg(big->fileSize / (1024.0 * 1024.0), 0, 'f', 1)
                                .arg(qMax(2, m_maxThreads / 2)));
            launchRequest(big);
        }
    }

    // 普通槽位：大文件在跑时让出一半带宽
    const int normalSlots = (m_largeActive > 0) ? qMax(2, m_maxThreads / 2) : m_maxThreads;
    while (m_active - m_largeActive < normalSlots) {
        if (m_pending.isEmpty()) {
            // ── 失败文件补位重试（核心调度改进）──
            // 整合包不容放过任何模组：正常队列已空且有并发空槽时，把失败的
            // 文件重新入队重试——不干等整轮结束（旧逻辑要 active==0 才重试，
            // 失败发生在早期时其他几百个文件全下完才轮到它）。
            // 2026-08-12 修复：重试预算从「全局轮次」改为「每文件独立」——
            // 旧实现 5 轮全局预算会被一波集中失败（网络抖动）快速耗尽，抖动结束后
            // 晚失败的文件不再有重试额度 → 成片失败、只能取消重导。现在每个文件
            // 独立计重试次数（至多 kMaxRounds-1 次，含首次共 5 轮），且重试间隔
            // 随次数线性放大（5s/10s/15s/20s）：短暂抖动期间消耗的尝试在抖动结束后
            // 仍有补位机会，重试也不会整批同时打爆源。
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            int requeued = 0;
            for (auto& it : m_items) {
                if (it->state != 3) continue;
                if (it->retried >= kMaxRounds - 1) continue;                       // 每文件重试上限
                if (now - it->failedAtMs < m_retryGapMs * (it->retried + 1)) continue;  // 重试间隔
                it->retried++;
                m_failedFiles--;
                if (it->isLarge) {
                    // 大文件绝不能走 resetForRetry：它会删掉临时文件、
                    // resumeFrom 归零，281MB 从零重来。只复位连接态，断点原封保留。
                    it->state = 0;
                    it->failCount = 0;
                    it->fallbackPassDone = false;
                    it->slowSinceMs = 0;
                    it->slowSwitchCount = 0;
                    it->enoughBytes = false;
                    it->rangeChecked = false;
                    m_largePending.append(it);
                } else {
                    resetForRetry(it);
                    m_pending.append(it);
                }
                requeued++;
            }
            if (requeued == 0) break;   // 无到期可重试文件（间隔中/已达上限），等 50ms 定时器再查
            m_round++;
            emit logMessage(QStringLiteral("[精卫] [补位重试] 第 %1 批：%2 个失败文件重新入队（每文件上限 %3 次）")
                                .arg(m_round + 1).arg(requeued).arg(kMaxRounds));
            continue;   // 继续填槽
        }
        auto it = m_pending.takeFirst();
        if (it->state != 0) continue;
        if (it->segmented) continue;   // 防御：分片项不该出现在普通队列
        it->state = 1;
        m_active++;
        launchRequest(it);
    }
}

bool ModDownloadEngine::isMirrorHost(const QString& url) const
{
    const QString host = QUrl(url).host().toLower();
    return host.contains(QStringLiteral("mcimirror"))
        || host.contains(QStringLiteral("bmclapi"));
}

QString ModDownloadEngine::hostOfUrl(const QString& url)
{
    const QString u = url.trimmed();
    if (u.isEmpty()) return QString();
    return QUrl(u).host();
}

// 探测某个 URL 所在 host 是否认 Range（只读响应头，零 body）
void ModDownloadEngine::probeRangeSupport(const QString& url)
{
    const QString host = hostOfUrl(url);
    if (host.isEmpty() || m_rangeSupport.contains(host)) return;
    m_rangeSupport.insert(host, -1);            // -1 = 探测中

    QNetworkRequest req{QUrl(url)};
    req.setRawHeader("User-Agent", "ShadowLauncher/1.0");
    // 2026-11-19 修：官方 edge CDN 自 2026-07-16 起强制 x-api-key，探测却不带 →
    // 收到 401，被下一行分支记成「该源不认 Range」，整台 host 从此永久单连接。
    if (!m_cfApiKey.isEmpty()) req.setRawHeader("x-api-key", m_cfApiKey.toUtf8());
    req.setRawHeader("Range", "bytes=0-0");     // 只要 1 个字节
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(8000);
    QNetworkReply* r = m_nam.get(req);
    QObject::connect(r, &QNetworkReply::metaDataChanged, this, [this, r, host]() {
        if (m_rangeSupport.value(host) != -1) return;
        const int code = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code >= 300 && code < 400) return;      // 中间跳转，等最终响应
        if (code == 206) {
            m_rangeSupport.insert(host, 1);
        } else if (code == 200 || code == 404 || code == 403
                   || code == 405 || code == 416) {
            // 200 = 服务器忽略了 Range（真不支持）；404/403/405/416 = 该 URL/资源层面
            // 不适用分段。这些是「这台 host 不认 Range」的确定证据。
            m_rangeSupport.insert(host, 0);
            emit logMessage(QStringLiteral("[精卫] [分片] %1 不认 Range（HTTP %2），该源后续文件一律单连接")
                                .arg(host).arg(code));
        } else {
            // 2026-11-19 修：401/429/5xx 是「鉴权/限流/服务端故障」，跟 Range 能力无关。
            // 旧代码把它们也记成 0，等于因为一次限流就永久关掉该 host 的分片。
            // 这里撤销探测记录，等下次真正需要时重新探测。
            m_rangeSupport.remove(host);
            emit logMessage(QStringLiteral("[精卫] [分片] %1 Range 探测无结论（HTTP %2），稍后重探")
                                .arg(host).arg(code));
        }
        r->abort();                                  // 只要响应头，一个字节 body 都不收
    });
    QObject::connect(r, &QNetworkReply::finished, this, [this, r, host]() {
        if (m_rangeSupport.value(host) == -1) {
            // 没拿到任何响应头就结束了（断连/超时）——同样不能据此判定不支持分段。
            m_rangeSupport.remove(host);
        }
        r->deleteLater();
    });
}

QString ModDownloadEngine::pickSource(std::shared_ptr<Item> it, bool* exhausted)
{
    *exhausted = false;
    const qint64 badNow = QDateTime::currentMSecsSinceEpoch();
    constexpr qint64 kBadWindowMs = 90 * 1000;   // 判慢后 90s 内其它文件别再碰它
    if (m_hostBadMs.size() > 64) {
        // 只保留仍在窗口内的，避免无限增长
        for (auto itm = m_hostBadMs.begin(); itm != m_hostBadMs.end(); ) {
            if (badNow - itm.value() >= kBadWindowMs) itm = m_hostBadMs.erase(itm);
            else ++itm;
        }
    }
    auto isBad = [this, badNow](const QString& u) {
        const QString hh = hostOfUrl(u);
        if (hh.isEmpty()) return false;
        const auto f = m_hostBadMs.constFind(hh);
        return f != m_hostBadMs.constEnd() && badNow - f.value() < kBadWindowMs;
    };
    if (it->sourceIdx < it->sources.size()) {
        // 顺序里挑第一个「主机近期没被判慢」的；全坏才按原顺序走（宁可慢也别下不了）
        for (int i = it->sourceIdx; i < it->sources.size(); ++i) {
            if (!isBad(it->sources[i])) { it->sourceIdx = i; return it->sources[i]; }
        }
        return it->sources[it->sourceIdx];
    }
    if (!it->fallbackPassDone && !it->sources.isEmpty()) {
        // 全部源失败 → SourcesOnce 式：单线程逐源整体兜底一遍
        it->fallbackPassDone = true;
        it->sourceIdx = 0;
        return it->sources[0];
    }
    *exhausted = true;
    return QString();
}

void ModDownloadEngine::launchRequest(std::shared_ptr<Item> it)
{
    bool exhausted = false;
    const QString url = pickSource(it, &exhausted);
    if (exhausted) {
        finishItem(it, false, it->error.isEmpty()
                                ? QStringLiteral("所有下载源均失败")
                                : it->error);
        return;
    }
    if (url.isEmpty()) {
        finishItem(it, false, QStringLiteral("无可用下载地址"));
        return;
    }

    // 镜像限频：MCIM/BMCLAPI 每启一线程间隔 ≥ m_mirrorRateLimitMs（2026-08-12 移到
    // launchRequest 统一出口——原实现在 pump 里按 sources.first() 判断（当前源已是
    // 镜像时漏判），且 sourceFailed 就地换源直连完全绕过限频：CF 包批量切镜像时
    // 12 路并发打爆镜像限流 → 429 → 成片失败自激。现在按实际请求 URL 限频，
    // 覆盖新启动与换源两条路径）。
    if (isMirrorHost(url)) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const qint64 wait = m_lastMirrorLaunchMs + m_mirrorRateLimitMs - now;
        if (wait > 0) {
            QTimer::singleShot(wait, this, [this, it]() {
                if (m_state == Running && it->state == 1 && !it->reply)
                    launchRequest(it);
            });
            return;   // 槽已占用，等限频后启动
        }
        m_lastMirrorLaunchMs = now;
    }

    // 临时文件（成功后原子改名到最终路径；失败/取消清理）
    // 2026-08-10：断点续传时保留旧 tmpPath（含已下字节），仅首次/失败换源新建
    if (it->tmpPath.isEmpty()) {
        it->tmpPath = it->localPath + QStringLiteral(".tmp-")
            + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    }
    QDir().mkpath(QFileInfo(it->localPath).absolutePath());
    auto* f = new QFile(it->tmpPath, this);
    if (it->resumeFrom > 0) {
        // 断点续传：ReadWrite + seek 到已下字节末尾（保留旧数据 append）
        if (!f->open(QIODevice::ReadWrite)) {
            delete f;
            finishItem(it, false, QStringLiteral("无法写入: %1").arg(it->tmpPath));
            return;
        }
        f->seek(it->resumeFrom);
    } else if (!f->open(QIODevice::WriteOnly)) {
        delete f;
        finishItem(it, false, QStringLiteral("无法写入: %1").arg(it->tmpPath));
        return;
    }
    it->outFile = f;
    it->received = it->resumeFrom;   // 续传起点（新连接 recv 从 0 起，绝对进度 = resumeFrom + recv）
    it->enoughBytes = false;   // 新请求重置（2026-08-10）
    it->rangeChecked = false;
    it->firstByteMs = 0;

    QNetworkRequest req{QUrl(url)};
    req.setRawHeader("User-Agent", "ShadowLauncher/1.0");
    // 官方 edge CDN 自 2026-07-16 起强制要求 API key（x-api-key header），否则 401
    if (!m_cfApiKey.isEmpty() && url.contains(QLatin1String("edge.forgecdn.net")))
        req.setRawHeader("x-api-key", m_cfApiKey.toUtf8());
    // 断点续传（2026-08-10）：慢速换源保留的已下字节 → Range 续传；
    // 服务器不支持（200 全量）时 onReadyRead 里截断从头
    if (it->resumeFrom > 0) {
        req.setRawHeader("Range",
                         QByteArray("bytes=") + QByteArray::number(it->resumeFrom) + "-");
    }
    // 2026-08-10：HTTP/1.1 每 host 连接数放开到 128（对齐山海经）——
    // Qt 默认每 host 仅 6 连接：12 并发时 6 个慢速连接（大文件 ~96KB/s）占满池，
    // 其余 6 个排队 15s 无数据 → idleTimer 超时失败 → 批量挂掉（实测 283 模组全灭）。
    {
        QHttp1Configuration h1cfg;
        h1cfg.setNumberOfConnectionsPerHost(128);
        req.setHttp1Configuration(h1cfg);
    }
    // 禁用 HTTP/2（镜像 H2 连接不稳定）+ identity 编码（防 gzip 致 SHA1 不符）
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    req.setRawHeader("Accept-Encoding", "identity");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply* reply = m_nam.get(req);
    it->reply = reply;
    it->launchMs = QDateTime::currentMSecsSinceEpoch();

    // 动态超时：Min(Max(ConnectAvg,30s)*(1+FailCount),45s)（PCL 同款；大文件另放宽到 3 分钟）
    const qint64 connectAvg = m_connectCount > 0 ? m_connectTotalMs / m_connectCount : 15000;
    // 下限从 15s 提到 30s：整合包里有 281MB 的模组，
    // TCP 一次拖尾就可能超 15 秒，15s 会把正常下载当卡死砍掉。
    qint64 timeoutMs = qMin(qMax(connectAvg, qint64(30000)) * (1 + it->failCount), qint64(45000));
    // 大文件超时单独放宽到 3 分钟：281MB 的传输里一次 TCP 拖尾很常见，
    // 而它一旦被 abort，前面下的字节虽然留着断点，但每次都重走源轮转
    // → 实测 6 分钟、十几分钟也下不完。它走的是独占通道，
    // 不占别人带宽，所以放宽超时不会拖慢其他文件。
    if (it->isLarge) timeoutMs = qMax(timeoutMs, qint64(180000));
    auto* idle = new QTimer(this);
    idle->setSingleShot(true);
    idle->setInterval(static_cast<int>(timeoutMs));
    connect(idle, &QTimer::timeout, this, [this, it]() {
        if (it->reply) it->reply->abort();
    });
    idle->start();
    it->idleTimer = idle;

    connect(reply, &QNetworkReply::downloadProgress, this,
            [this, it](qint64 recv, qint64 total) { onReplyProgress(it, recv, total); });
    connect(reply, &QNetworkReply::readyRead, this,
            [this, it]() { onReadyRead(it); });
    connect(reply, &QNetworkReply::finished, this,
            [this, it]() { onReplyFinished(it); });

    // URL 里带 %2B（加号转义），而**链式** .arg() 会把上一次插入文本里的 %2
    // 再当成占位符解析一次，日志于是打印出
    // reactivemusic-forge-1.3.0%15000b1.20.1.jar 这种根本不存在的 URL（我下载失败就是上当了它）。
    // 用多参数 arg：一次性替换全部占位符，不会二次解析。
    emit logMessage(QStringLiteral("[精卫] 启动 文件=%1 源=%2 超时=%3ms")
                        .arg(it->localName, url, QString::number(timeoutMs)));
}

void ModDownloadEngine::onReplyProgress(std::shared_ptr<Item> it, qint64 recv, qint64 total)
{
    // 2026-12-17：只接受当前 item 绑定的那个 reply 的信号。复用实例重启后，
    // 旧 reply（已 abort）迟到的 progress/finished 不得污染新一轮的 it->reply / 计数。
    if (QNetworkReply* r = qobject_cast<QNetworkReply*>(sender()); !r || it->reply != r) return;
    if (m_cancelled || it->state != 1) return;
    // 206 续传：新连接 recv 从 0 起，绝对进度 = resumeFrom + recv；total 为剩余部分
    const qint64 absRecv = it->resumeFrom + recv;
    if (total > 0) it->total = it->resumeFrom + total;
    const qint64 delta = absRecv - it->received;
    if (delta > 0) {
        it->received = absRecv;
        m_downloadedBytes += delta;
    } else if (delta < 0) {
        // 续传/换源后 absRecv 可能回退（服务端返回 200 全量、
        // 或 resumeFrom 被清零）。旧实现只在 delta>0 时写回，
        // 于是 received 一旦超前就**永久卡住**：慢速看门狗每次读到
        // 的 delta 都是 0，把实测 1111KB/s 的文件判成「慢速」反复换源
        // —— 实测日志铁证。这里强制跟随实际值。
        // 2026-12-17：回退的里程同时从 m_downloadedBytes 吐回（旧实现只改 received，
        // 先前加进总字节的数值不回吐 → 进度可超过总量）。
        m_downloadedBytes = qMax<qint64>(0, m_downloadedBytes + delta);
        it->received = absRecv;
    }
    // 有字节进展就算活跃：超时计时器原来只在 readyRead 重置，
    // 而 QNAM 可能先把数据缓冲在内部、只发 downloadProgress。
    // 实测：281MB 的模组每次都在 15~130 秒后被 idle 超时 abort，
    // 然后换源重来，永远下不完。
    if (delta > 0 && it->idleTimer) it->idleTimer->start();
    // 150ms 节流，避免高频跨对象信号
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - m_lastProgressEmitMs >= kProgressEmitThrottleMs) {
        m_lastProgressEmitMs = now;
        emit progressChanged(m_completedFiles, m_totalFiles, m_downloadedBytes, m_totalBytes);
        emit fileProgress(it->reply ? it->reply->url().toString() : QString(),
                          it->localName, it->received, it->total, it->localPath);
    }
}

void ModDownloadEngine::onReadyRead(std::shared_ptr<Item> it)
{
    if (QNetworkReply* r = qobject_cast<QNetworkReply*>(sender()); !r || it->reply != r) return;
    if (m_cancelled || !it->reply || !it->outFile || it->state != 1) return;
    if (it->firstByteMs == 0) {
        it->firstByteMs = QDateTime::currentMSecsSinceEpoch();
        // 连接耗时统计（动态超时基线）：首包时刻 - 发起时刻
        const qint64 connMs = qMax<qint64>(0, qMin<qint64>(it->firstByteMs - it->launchMs, 60000));
        m_connectTotalMs += connMs;
        m_connectCount++;
    }
    // 空闲超时重置：收到数据即视为活跃
    if (it->idleTimer) it->idleTimer->start();
    // 2026-08-10：续传请求首包时确认服务器是否支持 Range（206）；
    // 返回 200 全量（忽略 Range）→ 截断旧数据从头重下，避免新旧数据拼接损坏
    if (it->resumeFrom > 0 && !it->rangeChecked) {
        it->rangeChecked = true;
        const int code = it->reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code != 206) {
            // 服务器忽略 Range 回 200 全量：已计入的续传前缀里程先吐回（否则进度虚高）
            if (it->received > 0)
                m_downloadedBytes = qMax<qint64>(0, m_downloadedBytes - it->received);
            it->resumeFrom = 0;
            it->received = 0;
            if (it->outFile) { it->outFile->resize(0); it->outFile->seek(0); }
        }
    }
    const QByteArray data = it->reply->readAll();
    if (!data.isEmpty()) {
        it->outFile->write(data);
    }
    // 2026-08-10：服务器 Content-Length 异常（> 实际数据，连接挂起不关闭）时
    // reply 永不 finished → 空闲超时被数据活动重置 → 无限下载（实测整合包最后
    // 2 个模组"速度在跳永不完成"，18:19:35 后无任何完成/失败/超时日志）。
    // 已收字节达到 manifest 预期大小即主动收尾：abort → finished → 校验路径
    // （大小/SHA1 定真伪，不符则换源重试，不再无限下载）。
    if (it->fileSize > 0 && it->received >= it->fileSize && !it->enoughBytes) {
        it->enoughBytes = true;
        if (it->reply) it->reply->abort();
    }
}

void ModDownloadEngine::onReplyFinished(std::shared_ptr<Item> it)
{
    if (!it->reply) return;
    QNetworkReply* reply = qobject_cast<QNetworkReply*>(sender());
    if (!reply || reply != it->reply) return;   // 旧 reply 的迟到信号
    it->reply = nullptr;
    if (it->idleTimer) { it->idleTimer->stop(); it->idleTimer->deleteLater(); it->idleTimer = nullptr; }

    if (m_cancelled) {
        // 取消路径：不计数、不 emit fileFinished，上层自行收尾
        if (it->outFile) { it->outFile->close(); it->outFile->deleteLater(); it->outFile = nullptr; }
        QFile::remove(it->tmpPath);
        it->tmpPath.clear();
        m_active--;
        if (it->isLarge) m_largeActive = qMax(0, m_largeActive - 1);
        it->state = 0;
        reply->deleteLater();
        return;
    }

    const QNetworkReply::NetworkError err = reply->error();
    const bool httpOk = err == QNetworkReply::NoError;
    if (!httpOk) {
        reply->deleteLater();
        // 2026-08-10：主动收尾（已收字节达到预期大小，服务器 CL 异常）→ 走校验路径
        // （大小/SHA1 定真伪；而不是当作失败换源，更不是无限等 finished）
        if (!it->enoughBytes) {
            // 看门狗换源的 abort：用准确文案（避免 “Operation canceled” 误导最终失败原因）
            QString why = reply->errorString();
            if (err == QNetworkReply::OperationCanceledError && it->slowSwitchCount > 0)
                why = QStringLiteral("慢速源已切换");
            sourceFailed(it, why);
            return;
        }
    }

    // 关闭输出文件
    if (it->outFile) {
        it->outFile->close();
        it->outFile->deleteLater();
        it->outFile = nullptr;
    }

    // 校验：SHA1 优先；无 SHA1 时校验大小
    if (!verifyFile(it)) {
        reply->deleteLater();
        sourceFailed(it, QStringLiteral("校验失败（SHA1/大小不符）"));
        return;
    }

    reply->deleteLater();
    finishItem(it, true, QString());
}

bool ModDownloadEngine::verifyFile(const std::shared_ptr<Item>& it) const
{
    QFileInfo fi(it->tmpPath);
    if (!fi.exists() || fi.size() <= 0) return false;
    if (!it->expectedSha1.isEmpty()) {
        QFile f(it->tmpPath);
        if (!f.open(QIODevice::ReadOnly)) return false;
        QCryptographicHash h(QCryptographicHash::Sha1);
        h.addData(&f);
        f.close();
        return h.result().toHex() == it->expectedSha1;
    }
    if (it->fileSize > 0) return fi.size() == it->fileSize;
    // 既无 SHA1 也无预期大小 → 无法证明文件完整，不得判成功
    // （DOWNLOAD_CONTRACT §6：大小未知不得直接判定成功；宁可记失败留给「补下」入口，
    //   也不能把可能损坏/半截的文件当成功落盘——落盘后上层无法再发现）
    return false;
}

void ModDownloadEngine::sourceFailed(std::shared_ptr<Item> it, const QString& why)
{
    it->failCount++;
    it->sourceIdx++;
    // 2026-08-10：慢速换源（watchdog abort，slowSinceMs==-1 标记）保留已下字节断点续传——
    // 原实现一律删除 tmpPath + received=0 从头重下 → 慢速源上的大文件每次只下 ~200KB
    // 就被换走重来 → 永远下不完（实测 283 个模组 2.5 分钟零完成）。
    // 失败换源（超时/校验失败/无首包）才重置从头下载。
    const bool resume = (it->slowSinceMs == -1);
    if (it->outFile) { it->outFile->close(); it->outFile->deleteLater(); it->outFile = nullptr; }
    if (resume) {
        it->resumeFrom = it->received;   // 保留 tmpPath 与已下字节，launchRequest 以 Range 续传
    } else {
        it->received = 0;
        it->resumeFrom = 0;
        if (!it->tmpPath.isEmpty()) { QFile::remove(it->tmpPath); it->tmpPath.clear(); }
    }
    it->slowSinceMs = 0;
    it->error = why;

    bool exhausted = false;
    const QString next = pickSource(it, &exhausted);
    if (exhausted) {
        finishItem(it, false, why);
        return;
    }
    emit logMessage(QStringLiteral("[精卫] 源失败 %1 文件=%2 错误=%3 → 切换 %4")
                        .arg(QString::number(it->sourceIdx), it->localName, why, next));
    launchRequest(it);   // 槽位保持占用，就地换源重试
}

void ModDownloadEngine::finishItem(std::shared_ptr<Item> it, bool ok, const QString& err)
{
    if (it->state == 2 || it->state == 3) return;
    if (it->outFile) { it->outFile->close(); it->outFile->deleteLater(); it->outFile = nullptr; }
    if (it->idleTimer) { it->idleTimer->stop(); it->idleTimer->deleteLater(); it->idleTimer = nullptr; }

    if (ok) {
        // 原子落盘：临时文件 → 最终路径
        QFile::remove(it->localPath);
        if (!QFile::rename(it->tmpPath, it->localPath)) {
            QFile::remove(it->tmpPath);
            it->tmpPath.clear();
            ok = false;
        } else {
            it->tmpPath.clear();
        }
    }

    if (ok) {
        it->state = 2;
        m_completedFiles++;
        emit logMessage(QStringLiteral("[精卫] [完成] %1").arg(it->localName));
    } else {
        if (!it->tmpPath.isEmpty()) { QFile::remove(it->tmpPath); it->tmpPath.clear(); }
        it->state = 3;
        m_failedFiles++;
        it->failedAtMs = QDateTime::currentMSecsSinceEpoch();   // 重试间隔计时起点（2026-08-12）
        it->error = err.isEmpty() ? QStringLiteral("文件落盘失败: %1").arg(it->localPath) : err;
        emit logMessage(QStringLiteral("[精卫] [失败] %1: %2").arg(it->localName, it->error));
    }
    emit fileFinished(it->localPath, ok);
    if (!it->segmented) m_active--;
    if (it->isLarge && !it->segmented) m_largeActive = qMax(0, m_largeActive - 1);

    emit progressChanged(m_completedFiles, m_totalFiles, m_downloadedBytes, m_totalBytes);

    if (m_active == 0 && m_pending.isEmpty() && m_largePending.isEmpty()) {
        if (m_state == Running) tryStartNextRound();
        else finishAll();
    } else {
        pump();
    }
}

void ModDownloadEngine::tryStartNextRound()
{
    if (m_cancelled || m_state != Running) return;

    // 2026-08-12：与 pump 补位重试同一套「每文件预算 + 重试间隔」规则。
    // 有文件在间隔等待中（预算未耗尽）时不能收尾——交给 50ms pump 定时器
    // 到点后自动补位；全部耗尽/无失败才 finishAll。
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    int requeued = 0;
    bool anyRetryable = false;
    for (auto& it : m_items) {
        if (it->state != 3) continue;
        if (it->retried >= kMaxRounds - 1) continue;
        anyRetryable = true;
        if (now - it->failedAtMs < m_retryGapMs * (it->retried + 1)) continue;
        it->retried++;
        m_failedFiles--;
        if (it->isLarge) {
            it->state = 0;
            it->failCount = 0;
            it->fallbackPassDone = false;
            it->slowSinceMs = 0;
            it->slowSwitchCount = 0;
            it->enoughBytes = false;
            it->rangeChecked = false;
            m_largePending.append(it);
        } else {
            resetForRetry(it);
            m_pending.append(it);
        }
        requeued++;
    }
    if (requeued == 0) {
        if (anyRetryable) return;   // 间隔中：等 pump 定时器到点补位，不提前收尾
        finishAll();
        return;
    }

    m_round++;
    emit logMessage(QStringLiteral("[精卫] [重试] 第 %1 批：%2 个失败文件整体重试（每文件上限 %3 次）")
                        .arg(m_round + 1).arg(requeued).arg(kMaxRounds));
    pump();
}

void ModDownloadEngine::resetForRetry(const std::shared_ptr<Item>& it)
{
    // 分片态一并复位：残片必须删，否则重试会拼进旧数据（= 下载多余数据）
    for (auto& sg : it->segs) {
        if (sg.reply) sg.reply->abort();
        if (sg.outFile) { sg.outFile->close(); sg.outFile->deleteLater(); sg.outFile = nullptr; }
        if (sg.idleTimer) { sg.idleTimer->stop(); sg.idleTimer->deleteLater(); sg.idleTimer = nullptr; }
        if (!sg.partPath.isEmpty()) QFile::remove(sg.partPath);
    }
    it->segs.clear();
    it->segmented = false;
    it->segAborting = false;
    it->upgrading = false;
    it->segPrefix = 0;
    // 重试 = 从头来：段字节会被重新下载，先吐回总量（否则进度虚高）
    if (it->segBytes > 0) {
        m_downloadedBytes = qMax<qint64>(0, m_downloadedBytes - it->segBytes);
        it->segBytes = 0;
    }
    // 重试 = 全新一轮：运行态全部复位（2026-08-12 补全——旧实现漏了
    // resumeFrom/rangeChecked/enoughBytes/slow*，重试时带残留断点续传状态：
    // 空文件 seek(resumeFrom)+Range 续传 → 前段零填充 → SHA1 必失败；
    // 无 SHA1 的 CF 文件则大小校验误通过 → 静默落盘损坏文件）
    it->state = 0;
    it->sourceIdx = 0;
    it->failCount = 0;
    it->fallbackPassDone = false;
    it->received = 0;
    it->resumeFrom = 0;
    it->rangeChecked = false;
    it->enoughBytes = false;
    it->slowSinceMs = 0;
    it->lastWatchBytes = 0;
    it->slowSwitchCount = 0;
    it->total = it->fileSize > 0 ? it->fileSize : 0;
    it->error.clear();
    if (it->outFile) { it->outFile->close(); it->outFile->deleteLater(); it->outFile = nullptr; }
    if (!it->tmpPath.isEmpty()) { QFile::remove(it->tmpPath); it->tmpPath.clear(); }
}

void ModDownloadEngine::finishAll()
{
    if (m_state != Running) return;
    m_state = Idle;
    m_pumpTimer.stop();
    m_speedTimer.stop();
    m_watchTimer.stop();
    emit progressChanged(m_completedFiles, m_totalFiles, m_downloadedBytes, m_totalBytes);
    emit logMessage(QStringLiteral("[精卫] [完成] 模组下载引擎结束 成功=%1 失败=%2 共%3")
                        .arg(m_completedFiles).arg(m_failedFiles).arg(m_totalFiles));
    emit allFinished();
}

// ═════════════════════════════════════════════════════════════════════════
// SpeedMeter — 与 FileDownloader 同款：100ms 采样 + 30 条线性加权窗口
// ═════════════════════════════════════════════════════════════════════════

double ModDownloadEngine::partialFraction() const
{
    double sum = 0.0;
    for (const auto& it : m_items) {
        if (it->state != 1) continue;   // 只算正在传的
        const qint64 denom = it->fileSize > 0 ? it->fileSize : it->total;
        if (denom <= 0) continue;
        const double f = double(it->received) / double(denom);
        sum += f < 0.0 ? 0.0 : (f > 1.0 ? 1.0 : f);
    }
    return sum;
}

void ModDownloadEngine::speedTick()
{
    if (m_state != Running) return;

    const qint64 elapsed = m_speedClock.restart();
    if (elapsed <= 0) return;

    const qint64 now = m_downloadedBytes;
    qint64 bytes = now - m_lastSpeedBytes;
    if (bytes < 0) bytes = 0;
    m_lastSpeedBytes = now;

    const qint64 actualBps = bytes * 1000 / elapsed;
    m_speedRecords.prepend(actualBps);
    if (m_speedRecords.size() > 30) m_speedRecords.removeLast();

    qint64 weightedSum = 0;
    int weightDiv = 0;
    int w = m_speedRecords.size();
    for (qint64 rec : m_speedRecords) { weightedSum += rec * w; weightDiv += w; w--; }
    const qint64 currentBps = weightDiv > 0 ? weightedSum / weightDiv : actualBps;
    m_emaMbps = currentBps / (1024.0 * 1024.0);   // 窗口值直接作为展示值（停流自然归零）

    emit progressChanged(m_completedFiles, m_totalFiles, m_downloadedBytes, m_totalBytes);
}

// ═════════════════════════════════════════════════════════════════════════
// 慢速看门狗 — 每 500ms 扫描活动文件，低速持续 2s 则换源（治尾程龟速）
// ═════════════════════════════════════════════════════════════════════════

void ModDownloadEngine::watchTick()
{
    if (m_state != Running) return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    // ── 尾程识别（2026-11-14）──
    // 还有空槽 = 没有别的文件在分摊带宽，此时「单文件慢」就是这条连接本身慢，
    // 不能再用「全局 EMA 高说明是带宽被分摊」豁免换源（旧逻辑正是这样漏掉了尾程）。
    // 实测：剩 2 个模组、空槽 10 个，单连接卡 44KB/s 达 10 分钟；
    // 换源后同一台 CDN 15 秒下完 29MB。所以尾程要更严的阈值 + 不受全局门控。
    const int normalSlots = (m_largeActive > 0) ? qMax(2, m_maxThreads / 2) : m_maxThreads;
    const bool idleSlots = (m_active - m_largeActive) < normalSlots;
    const qint64 slowTick = idleSlots ? kSlowBytesPerTickIdleSlots : kSlowBytesPerTick;

    // ── 运行中升级（2026-11-14）──
    // 只在**尾程有空槽**时才升级：此时多开连接不会抢任何人的带宽。
    // 每个 tick 至多升级 1 个，避免一次把空槽全吃光又立刻饥饿。
    if (idleSlots) {
        for (auto& it : m_items) {
            if (it->segmented || it->state != 1 || !it->reply) continue;
            if (tryUpgradeToSegments(it)) break;
        }
    }

    // ── 分片段的看门狗（2026-11-14 补，实测缺口）──
    // 分片项没有 it->reply，下面的主循环会整条 continue 跳过，
    // 于是段被慢源挂着时**永远不会换源**：实测尾程 2 个文件 5 条段各 ~20KB/s，
    // 合计 0.1MB/s 挂十几分钟。这里按段算速率 + ETA，超限就 abort 该段换源。
    for (auto& it : m_items) {
        if (!it->segmented) continue;
        for (int si = 0; si < it->segs.size(); ++si) {
            Segment& sg = it->segs[si];
            if (sg.state != 1 || !sg.reply) continue;
            if (sg.slowSinceMs < 0) continue;                 // 换源中
            if (sg.firstByteMs == 0 || now - sg.launchMs < 3000) {
                sg.lastWatchBytes = sg.received;
                sg.slowSinceMs = 0;
                continue;
            }
            const qint64 got = sg.received;
            if (got < sg.lastWatchBytes) { sg.lastWatchBytes = got; sg.slowSinceMs = 0; continue; }
            const qint64 d = got - sg.lastWatchBytes;
            sg.lastWatchBytes = got;

            bool slow = (d < slowTick);
            if (!slow) {
                // 这一拍够快，但按总量算还来不来得及？
                const qint64 el = qMax<qint64>(1, now - sg.launchMs);
                const qint64 remain = (sg.end - sg.start) - got;
                if (got > 0 && remain > 0 && el >= 5000 && (got * 1000 / el) > 0
                    && (remain * 1000 / (got * 1000 / el)) > kMaxEtaMs)
                    slow = true;
            }
            if (!slow) { sg.slowSinceMs = 0; continue; }
            if (sg.slowSinceMs == 0) { sg.slowSinceMs = now; continue; }
            if (now - sg.slowSinceMs < kSlowTriggerMs) continue;
            if (sg.slowSwitchCount >= kMaxSlowSwitches) { sg.slowSinceMs = 0; continue; }
            sg.slowSwitchCount++;
            sg.slowSinceMs = -1;
            emit logMessage(QStringLiteral("[精卫] [分片] %1 第%2段慢速换源（%3KB/s）")
                                .arg(it->localName).arg(si + 1)
                                .arg(got * 1000 / qMax<qint64>(1, now - sg.launchMs) / 1024));
            if (sg.reply) sg.reply->abort();
        }
    }

    for (auto& it : m_items) {
        if (it->state != 1 || !it->reply) continue;

        // 换源中（abort 已发出，等 onReplyFinished → sourceFailed → launchRequest 重置）
        if (it->slowSinceMs < 0) continue;

        // 首包前不检测（连接建立期由 idle 超时兜底）
        if (it->firstByteMs == 0) {
            it->lastWatchBytes = it->received;
            it->slowSinceMs = 0;
            continue;
        }
        // 换源/启动后 3s 冷却（新连接提速期，避免误伤）
        if (now - it->launchMs < 3000) {
            it->lastWatchBytes = it->received;
            it->slowSinceMs = 0;
            continue;
        }

        // received 回退 => 计数器本身被修正过，这一拍不能算「慢」
        if (it->received < it->lastWatchBytes) {
            it->lastWatchBytes = it->received;
            it->slowSinceMs = 0;
            continue;
        }
        const qint64 delta = it->received - it->lastWatchBytes;
        it->lastWatchBytes = it->received;

        if (delta >= slowTick) {
            // 这一拍够快：先看「总量上还来不来得及」，来不及照样要换
            const qint64 elapsedMs = qMax<qint64>(1, now - it->launchMs);
            const qint64 got = qMax<qint64>(0, it->received - it->resumeFrom);
            const qint64 remainBytes = (it->fileSize > 0) ? (it->fileSize - it->received) : 0;
            const bool tooSlowEta = (got > 0 && remainBytes > 0 && elapsedMs >= 5000
                && (got * 1000 / elapsedMs) > 0
                && (remainBytes * 1000 / (got * 1000 / elapsedMs)) > kMaxEtaMs);
            if (!tooSlowEta) {
                it->slowSinceMs = 0;
                continue;
            }
            // 落到下面统一的「换源」收尾
        }

        // 低速 tick
        if (it->slowSinceMs == 0) {
            it->slowSinceMs = now;
            continue;
        }
        if (now - it->slowSinceMs < kSlowTriggerMs)
            continue;

        // ── 2026-08-10 用户反馈：慢速看门狗按单任务算速度，多并发分摊带宽时
        //    每任务只分到聚合/并发，全员 <128KB/s 被判慢速 → 全员换源循环
        //    （实测 283 模组永不开始/快慢诡异交替，聚合 500KB/s 仍被误判）。
        //    门控：全局 EMA 正常（>= kGlobalSlowGateMbps）→ 单任务慢是带宽分摊，
        //    换源无意义（换了也白换）→ 不换源；全局也低 → 网络整体慢 → 才允许换源。
        //    2026-08-10 二修：阈值 0.25→1.0——mirror 限流时（单任务 30KB/s×12≈360KB/s）
        //    聚合仍 >0.25 → 门控锁死换源 → 大文件慢爬小文件排队（实测第三次导入
        //    4 分钟 1 个）。1MB/s 下限流场景可换源逃逸到 edge。
        // 尾程（有空槽）不受全局门控：全局 EMA 低恰恰就是这条慢连接造成的
        if (!idleSlots && m_emaMbps >= kGlobalSlowGateMbps) {
            it->slowSinceMs = 0;
            continue;
        }

        // 连续低速 ≥2s：换源（有限次）
        // 单源无意义（重下同源大概率还是慢），直接放弃看门狗
        if (it->sources.size() <= 1) {
            it->slowSinceMs = 0;
            continue;
        }
        // 还有源可换吗？（正常下一个源 或 触发兜底回绕第一个源）
        const bool hasNext = it->sourceIdx + 1 < it->sources.size()
                          || (!it->fallbackPassDone && !it->sources.isEmpty());
        if (!hasNext) {
            // 全部源都已试过：放弃看门狗，宁可慢爬也不误判失败
            it->slowSinceMs = 0;
            continue;
        }
        if (it->slowSwitchCount >= kMaxSlowSwitches) {
            it->slowSinceMs = 0;
            continue;
        }

        it->slowSwitchCount++;
        it->slowSinceMs = -1;   // 换源中标记：onReplyFinished 到达前不再触发（abort 异步窗口）
        it->lastWatchBytes = it->received;
        // 全局记账：这个主机现在很慢，后面的文件别再优先选它
        if (it->sourceIdx < it->sources.size())
            m_hostBadMs[hostOfUrl(it->sources[it->sourceIdx])] = now;
        // 把实测速率一并打出来：下次看日志就能区分
        // 「真的慢」与「误判」（外部 curl 测该文件可达 574~1022KB/s，
        // 而网关阈值只有 128KB/s）。不打这个数字就永远是猜。
        const qint64 elapsedMs = qMax<qint64>(1, now - it->launchMs);
        // 只算**本次连接新收**的字节：received 含 resumeFrom（断点续传的旧字节），
        // 直接用它除以本次用时会严重虚高（上一版打出的 579KB/s 就是这么来的）。
        const qint64 gotBytes = qMax<qint64>(0, it->received - it->resumeFrom);
        const qint64 kbps = gotBytes * 1000 / elapsedMs / 1024;
        emit logMessage(QStringLiteral("[精卫] [慢速换源] 文件=%1 第%2次 当前源速度过慢 → 切换（实测 %3KB/s，%4ms 共 %5 字节）")
                            .arg(it->localName).arg(it->slowSwitchCount)
                            .arg(kbps).arg(elapsedMs).arg(gotBytes));
        // abort 触发 onReplyFinished(OperationCanceled) → sourceFailed → pickSource 换下一个源
        if (it->reply) it->reply->abort();
    }
}


// ═════════════════════════════════════════════════════════════════════════
// 大文件分片通道（2026-11-14）
//   纯增量：小文件一行不改，仍走单连接 Item 路径。
//   安全网：分片模式一旦失败 → 该文件永久降级回单连接重下（segFailedOnce）。
// ═════════════════════════════════════════════════════════════════════════

int ModDownloadEngine::plannedSegCount(qint64 fileSize)
{
    // ① 有空闲槽：优先把槽用满，小文件也切（2026-11-14 影的决定）
    const int idle = qMax(0, m_maxThreads - m_active);
    if (idle >= 2) {
        const qint64 bySlice = fileSize / kSegMinSliceBytesIdle;
        int n = qMin(1 + idle, kSegMaxIdle);
        n = qMin<qint64>(n, qMax<qint64>(1, bySlice));
        return qMax(1, n);
    }
    // ② 没空槽：保持原规则，只切大文件，别抢小文件的口粮（总量不会因此变多）
    if (fileSize < kSegMinBytes) return 1;
    if (fileSize < 32LL * 1024 * 1024) return 2;
    if (fileSize < 96LL * 1024 * 1024) return 3;
    return 4;
}

void ModDownloadEngine::prepareSegments(std::shared_ptr<Item> it)
{
    it->segs.clear();
    it->segAborting = false;
    const int idleNow = qMax(0, m_maxThreads - m_active);
    const bool idleDriven = idleNow >= 2;
    const qint64 minTotal = idleDriven ? kSegMinSliceBytesIdle : kSegMinBytes;
    if (it->segFailedOnce || it->fileSize < minTotal) { it->segmented = false; return; }

    // 已知该源不认 Range：别浪费一次分段尝试（2026-11-18，见 probeRangeSupport）
    {
        const int si = qBound(0, it->sourceIdx, qMax(0, it->sources.size() - 1));
        const QString segHost = it->sources.isEmpty() ? QString() : hostOfUrl(it->sources.at(si));
        if (!segHost.isEmpty()) {
            const int rs = m_rangeSupport.value(segHost, -1);
            if (rs == 0) { it->segmented = false; return; }
            if (rs == -1) probeRangeSupport(it->sources.at(si));   // 顺手探测，下个文件起生效
        }
    }

    int n = plannedSegCount(it->fileSize);
    const qint64 minSlice = idleDriven ? kSegMinSliceBytesIdle : kSegMinSliceBytes;
    n = qMin<qint64>(n, qMax<qint64>(1, it->fileSize / minSlice));
    n = qMin(n, idleDriven ? kSegMaxIdle : 4);
    if (n <= 1) { it->segmented = false; return; }

    it->segPrefix = 0;      // 首次分片：没有前缀，从 0 开始拼
    it->segBytes = 0;
    setupSegments(it, 0, n);
    it->segmented = true;
    emit logMessage(QStringLiteral("[精卫] [分片] %1（%2 MB）分 %3 段并行%4")
                        .arg(it->localName)
                        .arg(it->fileSize / (1024.0 * 1024.0), 0, 'f', 1)
                        .arg(n)
                        .arg(idleDriven ? QStringLiteral("（空闲槽驱动，空 %1 槽）").arg(idleNow)
                                        : QString()));
}

// 按 [from, fileSize) 均匀切 n 段。运行中升级与首次分片共用同一套切片规则，
// 避免两处各写一份、其中一处算错 end 造成重叠（重叠 = 下载多余数据）。
void ModDownloadEngine::setupSegments(std::shared_ptr<Item> it, qint64 from, int n)
{
    it->segs.clear();
    const qint64 total = it->fileSize - from;
    if (n <= 0 || total <= 0) return;
    const qint64 base = total / n;
    for (int i = 0; i < n; ++i) {
        Segment s;
        s.start = from + i * base;
        s.end = (i == n - 1) ? it->fileSize : (from + (i + 1) * base);
        s.partPath = it->localPath + QStringLiteral(".part%1").arg(i);
        s.state = 0;
        it->segs.append(s);
    }
}

// ── 运行中升级（2026-11-14 影的决定：不管限速模型如何，先把空闲连接用满）──
// 之前的「空闲槽驱动」只在文件**开始那一刻**决策：早就开始单连接慢爬的文件，
// 等别的文件都下完了、10 个槽空着，也不会中途升级 —— 尾程照样龟速。
// 这里补上就地升级：保留已落盘的连续前缀，只把**剩余区间**切成 N 段并行。
//   · 前缀不重下（不浪费流量）
//   · 剩余区间各段写自己的 .partN，拼装时从 segPrefix 偏移续写
//   · 任何一步失败 → fallbackToSingle，截断回前缀后断点续传，绝不从头来过
bool ModDownloadEngine::tryUpgradeToSegments(std::shared_ptr<Item> it)
{
    if (!it || it->segmented || it->segFailedOnce || it->upgrading) return false;
    if (it->state != 1 || !it->reply || !it->outFile) return false;
    if (it->fileSize <= 0 || it->tmpPath.isEmpty()) return false;   // 不知道总大小，无从切分

    const int idle = m_maxThreads - m_active;    // 本项自己已占 1 槽
    if (idle < 2) return false;

    // 已落盘的连续前缀：以磁盘实际长度为准（received 是协议层计数，可能超前于写盘）
    it->outFile->flush();
    const qint64 onDisk = it->outFile->size();
    const qint64 prefix = qMin(it->received, onDisk);
    if (prefix <= 0) return false;
    const qint64 remain = it->fileSize - prefix;
    if (remain < kSegMinSliceBytesIdle) return false;   // 剩余太少，切了也赚不回握手

    // 已知该源不认 Range：不做就地升级（否则要先把几 MB 下完才发现，纯浪费）
    {
        const int si = qBound(0, it->sourceIdx, qMax(0, it->sources.size() - 1));
        const QString segHost = it->sources.isEmpty() ? QString() : hostOfUrl(it->sources.at(si));
        if (!segHost.isEmpty() && m_rangeSupport.value(segHost, -1) == 0) return false;
    }

    int n = qMin(1 + idle, kSegMaxIdle);
    n = static_cast<int>(qMin<qint64>(n, remain / kSegMinSliceBytesIdle));
    if (n <= 1) return false;

    it->upgrading = true;

    // 1) 掐断单连接：先摘指针，让 readyRead/finished 回调直接返回（不会重复记账）
    if (it->idleTimer) { it->idleTimer->stop(); it->idleTimer->deleteLater(); it->idleTimer = nullptr; }
    QNetworkReply* old = it->reply;
    it->reply = nullptr;
    if (old) { old->abort(); old->deleteLater(); }

    // 2) 关输出文件，内容留在 tmpPath 作为前缀
    if (it->outFile) {
        it->outFile->flush();
        it->outFile->close();
        it->outFile->deleteLater();
        it->outFile = nullptr;
    }

    // 3) 槽位账：本项原来占 1 槽，改由各段重新占用
    m_active = qMax(0, m_active - 1);
    if (it->isLarge && m_largeActive > 0) m_largeActive = qMax(0, m_largeActive - 1);

    // 协议层已收但还没写盘的字节（QNAM 在途缓冲）不属于最终文件：段会重下这一小段，
    // 这里把它们从总量里扣掉，否则进度会永久虚高一点点。
    const qint64 inflight = qMax<qint64>(0, it->received - prefix);
    if (inflight > 0) m_downloadedBytes = qMax<qint64>(0, m_downloadedBytes - inflight);
    it->received = prefix;
    it->segPrefix = prefix;
    it->segBytes = 0;
    it->slowSinceMs = 0;
    it->lastWatchBytes = 0;
    setupSegments(it, prefix, n);
    if (it->segs.isEmpty()) {       // 理论上不会发生；兜底别把文件卡死
        it->segPrefix = 0;
        it->upgrading = false;
        it->resumeFrom = prefix;    // 保住前缀：launchRequest 会以 Range 续传而不是从头重下
        m_pending.append(it);
        pump();
        return false;
    }
    // 段从单连接**当前所在的那个源**起跑：它已经排除了前面几个失败的源，
    // 从 0 重来等于把已知慢/已知失败的源再踩一遍。
    if (!it->sources.isEmpty()) {
        const int from = qBound(0, it->sourceIdx, static_cast<int>(it->sources.size()) - 1);
        for (auto& sg : it->segs) sg.sourceIdx = from;
    }
    it->segmented = true;
    it->upgrading = false;

    emit logMessage(QStringLiteral("[精卫] [分片] %1 运行中升级：已下 %2 MB，剩余 %3 MB 切 %4 段（空 %5 槽）")
                        .arg(it->localName)
                        .arg(prefix / (1024.0 * 1024.0), 0, 'f', 1)
                        .arg(remain / (1024.0 * 1024.0), 0, 'f', 1)
                        .arg(n).arg(idle));
    pumpSegments();
    return true;
}

void ModDownloadEngine::pumpSegments()
{
    if (m_state != Running) return;
    for (auto& it : m_items) {
        if (!it->segmented || it->state == 2 || it->state == 3) continue;
        for (int i = 0; i < it->segs.size(); ++i) {
            if (m_active >= m_maxThreads) return;
            if (it->segs[i].state == 0) launchSegment(it, i);
        }
    }
}

void ModDownloadEngine::launchSegment(std::shared_ptr<Item> it, int si)
{
    if (m_state != Running || si < 0 || si >= it->segs.size()) return;
    Segment& sg = it->segs[si];
    if (sg.state != 0) return;
    if (sg.sourceIdx >= it->sources.size()) {
        fallbackToSingle(it, QStringLiteral("该段所有下载源均失败"));
        return;
    }
    const QString url = it->sources.at(sg.sourceIdx);
    if (url.isEmpty()) { sg.sourceIdx++; launchSegment(it, si); return; }

    // 镜像限频（与单连接路径同一套规则）
    if (isMirrorHost(url)) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const qint64 wait = m_lastMirrorLaunchMs + m_mirrorRateLimitMs - now;
        if (wait > 0) {
            QTimer::singleShot(wait, this, [this, it, si]() {
                // 延迟窗口内这一项可能已 fallbackToSingle → clearSegments 把 segs 清空，
                // 直接 it->segs[si] 是越界 UB（同函数下方的 idle 定时器早就有这层守卫）。
                // si 本身在入队时已校验，这里只防"延迟期间 segs 缩短"。
                if (m_state != Running || si < 0 || si >= it->segs.size()) return;
                if (it->segs[si].state == 0 && !it->segs[si].reply)
                    launchSegment(it, si);
            });
            return;
        }
        m_lastMirrorLaunchMs = now;
    }

    QDir().mkpath(QFileInfo(it->localPath).absolutePath());
    auto* f = new QFile(sg.partPath, this);
    if (!f->open(QIODevice::WriteOnly)) {
        delete f;
        sg.sourceIdx++;
        launchSegment(it, si);
        return;
    }
    sg.outFile = f;
    sg.received = 0;

    QNetworkRequest req{QUrl(url)};
    req.setRawHeader("User-Agent", "ShadowLauncher/1.0");
    if (!m_cfApiKey.isEmpty() && url.contains(QLatin1String("edge.forgecdn.net")))
        req.setRawHeader("x-api-key", m_cfApiKey.toUtf8());
    req.setRawHeader("Range", QByteArray("bytes=") + QByteArray::number(sg.start)
                     + QByteArray("-") + QByteArray::number(sg.end - 1));
    {
        QHttp1Configuration h1cfg;
        h1cfg.setNumberOfConnectionsPerHost(128);
        req.setHttp1Configuration(h1cfg);
    }
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    req.setRawHeader("Accept-Encoding", "identity");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply* reply = m_nam.get(req);
    sg.reply = reply;
    sg.state = 1;
    sg.launchMs = QDateTime::currentMSecsSinceEpoch();
    sg.firstByteMs = 0;
    m_active++;

    const qint64 connectAvg = m_connectCount > 0 ? m_connectTotalMs / m_connectCount : 15000;
    const qint64 timeoutMs = qMin(qMax(connectAvg, qint64(30000)), qint64(60000));
    auto* idle = new QTimer(this);
    idle->setSingleShot(true);
    idle->setInterval(static_cast<int>(timeoutMs));
    connect(idle, &QTimer::timeout, this, [this, it, si]() {
        if (si < it->segs.size() && it->segs[si].reply) it->segs[si].reply->abort();
    });
    idle->start();
    sg.idleTimer = idle;

    // ── 防「下载多余数据」第一道闸（2026-11-14 用户明确的历史坑）──
    // 旧多线程版本浪费大量流量，就是因为源不认 Range 时每条连接都把**整个文件**下了一遍。
    // 这里在**响应头到达**（metaDataChanged）就校验，不等 body：
    //   1) 必须是 206（部分内容），200 = 服务器忽略 Range → 立刻 abort，一个字节都不收；
    //   2) Content-Range 的起点必须等于我们请求的起点，否则拿到的是错位数据。
    connect(reply, &QNetworkReply::metaDataChanged, this, [this, it, si]() {
        if (si >= it->segs.size()) return;
        Segment& s = it->segs[si];
        if (!s.reply) return;
        const int code = s.reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        // 3xx 是**中间跳转**，Qt 会自己跟（本请求已设 NoLessSafeRedirectPolicy）。
        // 绝不能把它判成「源不支持分段」：2026-11-14 实测 mod.mcimirror.top 先回 302，
        // 这里误判后安全网把整个文件永久降级回单连接 —— 等于分片对那批源全军覆没，
        // 尾程又退回单连接龟速。metaDataChanged 每一跳都会发一次，必须放过 3xx。
        if (code >= 300 && code < 400) return;
        if (code != 206) {
            // 404/403 是「这个源没有这个文件」，不是「不支持分段」（2026-11-18 修）：
            // 以前一律写成「源不支持分段」，日志里两种完全不同的故障长得一样，
            // 而且会把好源误标成不可分段。
            s.pendingReason = (code == 404 || code == 403)
                ? QStringLiteral("源不可用（HTTP %1）").arg(code)
                : QStringLiteral("源不支持分段（HTTP %1）").arg(code);
            if (code != 404 && code != 403) {
                // 明确「不认 Range」才写表；404/403 是源的问题，不污染这张表
                const QString h = hostOfUrl(it->sources.value(s.sourceIdx));
                if (!h.isEmpty()) m_rangeSupport.insert(h, 0);
            }
            s.reply->abort();
            return;
        }
        const QByteArray cr = s.reply->rawHeader("Content-Range");   // bytes START-END/TOTAL
        const int sp = cr.indexOf(' ');
        const int dash = cr.indexOf('-');
        if (sp >= 0 && dash > sp) {
            const qint64 startGot = cr.mid(sp + 1, dash - sp - 1).toLongLong();
            if (startGot != s.start) {
                s.pendingReason = QStringLiteral("源返回错误区间（期望 %1 实际 %2）")
                                      .arg(s.start).arg(startGot);
                s.reply->abort();
            }
        }
    });
    connect(reply, &QNetworkReply::readyRead, this, [this, it, si]() { onSegReadyRead(it, si); });
    connect(reply, &QNetworkReply::finished, this, [this, it, si]() { onSegFinished(it, si); });
}

void ModDownloadEngine::onSegReadyRead(std::shared_ptr<Item> it, int si)
{
    if (m_cancelled || si < 0 || si >= it->segs.size()) return;
    if (it->segAborting) return;
    Segment& sg = it->segs[si];
    if (!sg.reply || !sg.outFile || sg.state != 1) return;
    if (sg.idleTimer) sg.idleTimer->start();

    if (sg.firstByteMs == 0) {
        sg.firstByteMs = QDateTime::currentMSecsSinceEpoch();
        const int code = sg.reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code != 206) {
            // 服务器不支持 Range（回 200 全量）：这条连接拿到的不是我们要的区间，作废
            sg.reply->abort();
            sg.pendingReason = QStringLiteral("源不支持分段（HTTP %1）").arg(code);
            return;
        }
    }
    const QByteArray data = sg.reply->readAll();
    if (data.isEmpty()) return;
    if (sg.outFile) sg.outFile->write(data);
    sg.received += data.size();
    it->segBytes += data.size();
    m_downloadedBytes += data.size();
}

void ModDownloadEngine::onSegFinished(std::shared_ptr<Item> it, int si)
{
    if (si < 0 || si >= it->segs.size()) return;
    Segment& sg = it->segs[si];
    QNetworkReply* reply = sg.reply;
    sg.reply = nullptr;
    if (sg.idleTimer) { sg.idleTimer->stop(); sg.idleTimer->deleteLater(); sg.idleTimer = nullptr; }
    if (sg.outFile) { sg.outFile->close(); sg.outFile->deleteLater(); sg.outFile = nullptr; }

    if (m_cancelled || it->segAborting) {
        if (reply) reply->deleteLater();
        if (sg.state == 1) { sg.state = 0; m_active = qMax(0, m_active - 1); }
        return;
    }

    const qint64 want = sg.end - sg.start;
    const bool okLen = (sg.received == want);
    const bool netOk = reply && reply->error() == QNetworkReply::NoError;
    if (reply) reply->deleteLater();

    if (netOk && okLen) {
        sg.state = 2;
        m_active = qMax(0, m_active - 1);
        emit progressChanged(m_completedFiles, m_totalFiles, m_downloadedBytes, m_totalBytes);

        for (int i = 0; i < it->segs.size(); ++i)
            if (it->segs[i].state != 2) { pumpSegments(); return; }

        assembleSegments(it);
        return;
    }

    // 本段失败：这几 MB 是真的浪费了，记账（可观测，不靠感觉）
    m_wastedBytes += sg.received;
    sg.state = 0;
    sg.received = 0;
    m_active = qMax(0, m_active - 1);
    if (!sg.partPath.isEmpty()) QFile::remove(sg.partPath);
    sg.sourceIdx++;
    if (sg.sourceIdx >= it->sources.size()) {
        fallbackToSingle(it, QStringLiteral("分段下载失败（%1）").arg(sg.pendingReason.isEmpty()
                                     ? QStringLiteral("源全部不可用") : sg.pendingReason));
        return;
    }
    emit logMessage(QStringLiteral("[精卫] [分片] %1 第%2段换源").arg(it->localName).arg(si + 1));
    pumpSegments();
}

void ModDownloadEngine::clearSegments(std::shared_ptr<Item> it, bool removeParts)
{
    for (auto& sg : it->segs) {
        if (sg.reply) sg.reply->abort();
        if (sg.outFile) { sg.outFile->close(); sg.outFile->deleteLater(); sg.outFile = nullptr; }
        if (sg.idleTimer) { sg.idleTimer->stop(); sg.idleTimer->deleteLater(); sg.idleTimer = nullptr; }
        if (removeParts && !sg.partPath.isEmpty()) QFile::remove(sg.partPath);
    }
    it->segs.clear();
}

// 分片失败 → 永久降级回单连接（安全网：绝不因为分片把整包判死）
void ModDownloadEngine::fallbackToSingle(std::shared_ptr<Item> it, const QString& why)
{
    if (!it->segmented) return;
    emit logMessage(QStringLiteral("[精卫] [分片] %1 回退单连接：%2（累计浪费 %3 KB）")
                        .arg(it->localName, why)
                        .arg(m_wastedBytes / 1024));
    it->segAborting = true;
    for (auto& sg : it->segs) {
        if (sg.state == 1) m_active = qMax(0, m_active - 1);
        sg.state = 0;
    }
    clearSegments(it, true);
    it->segAborting = false;
    // 段下载的字节没有进入最终文件 → 从总量里吐回去，进度不能虚高
    if (it->segBytes > 0) {
        m_downloadedBytes = qMax<qint64>(0, m_downloadedBytes - it->segBytes);
        it->segBytes = 0;
    }
    it->segmented = false;
    it->segFailedOnce = true;
    it->state = 0;
    it->upgrading = false;

    // 运行中升级的文件：前缀是真数据（拼接过的一半可能已写坏，一并截掉），
    // 截断回前缀后断点续传 —— 绝不重下已经下好的那几个 MB。
    const qint64 keep = it->segPrefix;
    it->segPrefix = 0;
    if (keep > 0 && !it->tmpPath.isEmpty() && QFile::exists(it->tmpPath)) {
        QFile::resize(it->tmpPath, keep);
        it->resumeFrom = keep;
        it->received = keep;
    } else {
        it->resumeFrom = 0;
        it->received = 0;
        if (!it->tmpPath.isEmpty()) { QFile::remove(it->tmpPath); it->tmpPath.clear(); }
    }
    // 2026-12-17：大文件分片失败回退后仍走大文件通道（旧实现塞进普通队列，finishItem
    // 却对 isLarge 减 m_largeActive —— 未加过却减，独占计数归零/错乱）。
    if (it->isLarge) m_largePending.append(it);
    else m_pending.append(it);
    pump();
}

void ModDownloadEngine::assembleSegments(std::shared_ptr<Item> it)
{
    if (it->tmpPath.isEmpty())
        it->tmpPath = it->localPath + QStringLiteral(".tmp-")
            + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);

    QFile out(it->tmpPath);
    // 运行中升级：tmpPath 里已有 segPrefix 字节的有效前缀，必须 ReadWrite + seek 续写，
    // 用 WriteOnly 会把它们直接截断（= 把已经下好的部分白扔掉）。
    const QIODevice::OpenMode om = (it->segPrefix > 0) ? QIODevice::ReadWrite : QIODevice::WriteOnly;
    if (!out.open(om)) { fallbackToSingle(it, QStringLiteral("无法写入拼接文件")); return; }
    if (it->segPrefix > 0) {
        if (out.size() < it->segPrefix) {
            out.close();
            fallbackToSingle(it, QStringLiteral("前缀长度不足"));
            return;
        }
        out.seek(it->segPrefix);
    }
    for (const auto& sg : it->segs) {
        QFile pf(sg.partPath);
        if (!pf.open(QIODevice::ReadOnly)) {
            out.close();
            // 不在这里删 tmpPath：fallbackToSingle 会把文件截断回 segPrefix（运行中升级的前缀），
            // 删了就只能从头重下 —— 白扔掉已经下好的那几个 MB。
            fallbackToSingle(it, QStringLiteral("分段文件缺失"));
            return;
        }
        while (!pf.atEnd()) {
            const QByteArray chunk = pf.read(1 << 20);
            if (chunk.isEmpty()) break;
            if (out.write(chunk) != chunk.size()) {
                pf.close(); out.close();
                fallbackToSingle(it, QStringLiteral("拼接写入失败"));
                return;
            }
        }
        pf.close();
    }
    out.close();

    const qint64 got = QFileInfo(it->tmpPath).size();
    if (it->fileSize > 0 && got != it->fileSize) {
        fallbackToSingle(it, QStringLiteral("拼接后大小不符（%1/%2）").arg(got).arg(it->fileSize));
        return;
    }
    if (!verifyFile(it)) {
        fallbackToSingle(it, QStringLiteral("拼接后校验失败"));
        return;
    }
    for (const auto& sg : it->segs) QFile::remove(sg.partPath);
    it->segs.clear();
    it->segmented = false;
    it->segPrefix = 0;
    it->segBytes = 0;
    QFile::remove(it->localPath);
    if (!QFile::rename(it->tmpPath, it->localPath)) {
        QFile::remove(it->tmpPath);
        finishItem(it, false, QStringLiteral("文件落盘失败: %1").arg(it->localPath));
        return;
    }
    it->tmpPath.clear();
    // 不走 finishItem：各段已完成、m_active 已逐个扣过，再走会多减一次。
    it->state = 2;
    m_completedFiles++;
    emit logMessage(QStringLiteral("[精卫] [完成] %1").arg(it->localName));
    emit fileFinished(it->localPath, true);
    emit progressChanged(m_completedFiles, m_totalFiles, m_downloadedBytes, m_totalBytes);
    if (m_active == 0 && m_pending.isEmpty() && m_largePending.isEmpty()) {
        if (m_state == Running) tryStartNextRound();
        else finishAll();
    } else {
        pump();
    }
}

} // namespace ShadowDownloader
