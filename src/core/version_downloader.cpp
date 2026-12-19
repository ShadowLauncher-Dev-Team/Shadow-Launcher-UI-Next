// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
// Shadow Launcher — VersionDownloader
// Minecraft version installation pipeline: client.jar + libraries + assets.
// 单一下载引擎 SingleGetDownloader：统一队列 + 单 GET + 原子落盘 + 共享 SHA-1 缓存。

#include "version_downloader.h"
#include "source_policy.h"
#include "cleanup_guard.h"
#include "engine_identity.h"
#include "http_client.h"
#include "../utils/logger.h"

#include <QDir>
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QCryptographicHash>
#include <QUrl>
#include <QNetworkRequest>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>
#include <QAtomicInt>
#include <QUrl>

namespace ShadowLauncher {

namespace {

bool isOfficialSourceUrl(const QString& url)
{
    return url.contains(QStringLiteral("mojang.com")) || url.contains(QStringLiteral("minecraft.net"));
}

QStringList orderedSourcesForTask(const DownloadTask& t, bool preferOfficial)
{
    QStringList out;
    auto add = [&out](const QString& u) {
        if (!u.isEmpty() && !out.contains(u)) out.append(u);
    };
    if (preferOfficial) {
        bool officialAdded = false;
        for (const QString& m : t.mirrors) {
            if (!officialAdded && isOfficialSourceUrl(m)) { add(m); officialAdded = true; }
        }
        if (isOfficialSourceUrl(t.url)) add(t.url);
        for (const QString& m : t.mirrors)
            if (!isOfficialSourceUrl(m)) add(m);
        if (!isOfficialSourceUrl(t.url)) add(t.url);
    } else {
        if (!isOfficialSourceUrl(t.url)) add(t.url);
        for (const QString& m : t.mirrors)
            if (!isOfficialSourceUrl(m)) add(m);
        if (isOfficialSourceUrl(t.url)) add(t.url);
        for (const QString& m : t.mirrors)
            if (isOfficialSourceUrl(m)) add(m);
    }
    return out;
}

SingleGetDownloader::Task toSingleGetTask(const DownloadTask& t, bool preferOfficial)
{
    SingleGetDownloader::Task st;
    st.name = t.name;
    st.savePath = t.savePath;
    st.sha1 = t.sha1.toUtf8().trimmed().toLower();
    st.size = t.totalBytes;
    st.sources = orderedSourcesForTask(t, preferOfficial);
    return st;
}

} // namespace

// ═══════════════════════════════════════════════════════════
// MirrorSource — predefined mirrors
// ═══════════════════════════════════════════════════════════

MirrorSource MirrorSource::bmclapi()
{
    MirrorSource m;
    m.name           = QStringLiteral("BMCLAPI");
    m.desc           = QStringLiteral("国内高速 · 默认推荐");
    m.manifestUrl    = QStringLiteral("https://bmclapi2.bangbang93.com/mc/game/version_manifest.json");
    m.versionMetaHost = QStringLiteral("bmclapi2.bangbang93.com");
    m.resourceBase   = QStringLiteral("https://bmclapi2.bangbang93.com/assets");
    m.libraryBase    = QStringLiteral("https://bmclapi2.bangbang93.com/maven");
    m.jarHost        = QStringLiteral("bmclapi2.bangbang93.com");
    m.isDefault      = true;
    m.healthCheckUrl = QStringLiteral("https://bmclapi2.bangbang93.com/");
    m.attribution    = QStringLiteral("资源由 BMCLAPI 镜像加速 | 文件归源站点所有");
    return m;
}

MirrorSource MirrorSource::mojang()
{
    MirrorSource m;
    m.name           = QStringLiteral("Mojang 官方");
    m.desc           = QStringLiteral("官方源 · 较慢但权威");
    m.manifestUrl    = QStringLiteral("https://launchermeta.mojang.com/mc/game/version_manifest.json");
    m.versionMetaHost = QStringLiteral("launchermeta.mojang.com");
    m.resourceBase   = QStringLiteral("https://resources.download.minecraft.net");
    m.libraryBase    = QStringLiteral("https://libraries.minecraft.net");
    m.jarHost        = QStringLiteral("launcher.mojang.com");
    m.official       = true;
    m.healthCheckUrl = QStringLiteral("https://launchermeta.mojang.com/");
    // Mojang 官方源不需要标注
    return m;
}

QVector<MirrorSource> MirrorSource::allMirrors()
{
    return { bmclapi(), mojang() };
}

// ═══════════════════════════════════════════════════════════
// Construction / Destruction
// ═══════════════════════════════════════════════════════════

VersionDownloader::VersionDownloader(QObject* parent)
    : QObject(parent)
    , m_mirror(MirrorSource::bmclapi())
    , m_minecraftDir(QDir::homePath() + QStringLiteral("/.shadow/minecraft"))
{
    m_downloadCfg.maxWorkers = m_maxWorkers;
    m_singleDownloader = new SingleGetDownloader(this);
    m_singleDownloader->setMaxConcurrent(m_maxWorkers);
    m_singleDownloader->setSpeedLimitMB(m_downloadCfg.speedLimitMB);
    connect(m_singleDownloader, &SingleGetDownloader::progressChanged,
            this, &VersionDownloader::publishProgress);
    connect(m_singleDownloader, &SingleGetDownloader::fileProgress,
            this, &VersionDownloader::fileProgress);
    connect(m_singleDownloader, &SingleGetDownloader::logMessage,
            this, &VersionDownloader::logMessage);
    connect(m_singleDownloader, &SingleGetDownloader::allFinished,
            this, &VersionDownloader::onUnifiedFinished);
}

VersionDownloader::~VersionDownloader() = default;

// ═══════════════════════════════════════════════════════════
// Configuration
// ═══════════════════════════════════════════════════════════

void VersionDownloader::setMirror(const MirrorSource& mirror)
{
    m_mirror = mirror;
}

void VersionDownloader::setMinecraftDir(const QString& dir)
{
    m_minecraftDir = dir;
    m_singleDownloader->setMinecraftDir(dir);
}

void VersionDownloader::setCacheFallbackDir(const QString& dir)
{
    m_cacheFallbackDir = dir;
    m_singleDownloader->setFallbackCacheDir(dir);
}

void VersionDownloader::setContentCacheDir(const QString& dir)
{
    m_contentCacheDir = dir;
    m_singleDownloader->setContentCacheDir(dir);
}

void VersionDownloader::setDownloadConfig(const DownloadConfig& config)
{
    m_downloadCfg = config;
    m_maxWorkers = qBound(1, config.maxWorkers, kMaxDownloadConcurrency);
    m_singleDownloader->setMaxConcurrent(m_maxWorkers);
    m_singleDownloader->setSpeedLimitMB(config.speedLimitMB > 0 ? config.speedLimitMB : 0.0);
}

// ═══════════════════════════════════════════════════════════
// Main pipeline: downloadVersion
// ═══════════════════════════════════════════════════════════

void VersionDownloader::downloadVersion(const QJsonObject& versionJson,
                                         const QString& versionId)
{
    if (m_state == Running || m_state == Paused) {
        emit logMessage(QStringLiteral("[盘古] [警告] 已有下载任务进行中"));
        return;
    }

    m_state = Running;
    m_currentVersionId = versionId;
    m_currentVersionJson = versionJson;
    m_assetObjects.clear();
    m_fileCategory.clear();

    m_completedFiles.storeRelaxed(0);
    m_totalFiles.storeRelaxed(0);
    m_totalBytes.storeRelaxed(0);
    m_downloadedBytes.storeRelaxed(0);

    m_fallbackIndex = 0;
    m_fallbackChain.clear();
    m_fallbackChain.append(m_mirror);
    const auto all = MirrorSource::allMirrors();
    for (const auto& m : all) {
        if (m.name != m_mirror.name)
            m_fallbackChain.append(m);
    }

    emit stateChanged();
    qCInfo(logDownload) << engineBanner("pangu");
    emit logMessage(engineBanner("pangu"));
    emit logMessage(QStringLiteral("[盘古] 开始下载版本 %1").arg(versionId));
    // 2026-11-19：把「设置页 -> 引擎」的生效值打在下载起点。
    // 设置里写 192、引擎实际跑 24 这类事只能靠这一行看出来（本次审计踩过）。
    qCInfo(logDownload) << QStringLiteral("[盘古] 生效配置: 并发=%1 限速=%2 源策略=%3")
                        .arg(m_maxWorkers)
                        .arg(m_downloadCfg.speedLimitMB > 0
                                 ? QStringLiteral("%1 MB/s").arg(m_downloadCfg.speedLimitMB)
                                 : QStringLiteral("不限"))
                        .arg(static_cast<int>(m_downloadCfg.fileSource));
    emit logMessage(QStringLiteral("[盘古] 生效配置: 并发=%1 限速=%2 源策略=%3")
                        .arg(m_maxWorkers)
                        .arg(m_downloadCfg.speedLimitMB > 0
                                 ? QStringLiteral("%1 MB/s").arg(m_downloadCfg.speedLimitMB)
                                 : QStringLiteral("不限"))
                        .arg(static_cast<int>(m_downloadCfg.fileSource)));

    // --- Step 1: Save version JSON to disk ---
    const QString versionDir = m_minecraftDir + QStringLiteral("/versions/") + versionId;
    QDir().mkpath(versionDir);

    const QString jsonPath = versionDir + QStringLiteral("/") + versionId + QStringLiteral(".json");
    QJsonDocument doc(versionJson);
    QFile jsonFile(jsonPath);
    if (jsonFile.open(QIODevice::WriteOnly)) {
        jsonFile.write(doc.toJson(QJsonDocument::Indented));
        jsonFile.close();
        emit logMessage(QStringLiteral("[盘古] 版本 JSON 下载完成 %1").arg(jsonPath));
    } else {
        emit logMessage(QStringLiteral("[盘古] [警告] 无法保存版本清单: %1").arg(jsonPath));
    }

    startDownloadTasks(versionJson, versionId);
}

// ═══════════════════════════════════════════════════════════
// Unified single-GET path (HMCL-style file queue)
// ═══════════════════════════════════════════════════════════

void VersionDownloader::startDownloadTasks(const QJsonObject& versionJson,
                                           const QString& versionId)
{
    Q_UNUSED(versionId);
    emit logMessage(QStringLiteral("[盘古] 文件传输引擎=统一单 GET（SingleGet）"));
    m_singleDownloader->setMinecraftDir(m_minecraftDir);
    m_singleDownloader->setFallbackCacheDir(m_cacheFallbackDir);
    m_singleDownloader->setContentCacheDir(m_contentCacheDir);
    m_singleDownloader->setMaxConcurrent(m_maxWorkers);
    m_singleDownloader->setSpeedLimitMB(m_downloadCfg.speedLimitMB > 0 ? m_downloadCfg.speedLimitMB : 0.0);

    m_assetObjects.clear();
    const QJsonObject assetIdx = versionJson.value(QStringLiteral("assetIndex")).toObject();
    if (assetIdx.isEmpty()) {
        startCollectedDownload();
        return;
    }
    const QString idxUrl = assetIdx.value(QStringLiteral("url")).toString();
    const QString idxId = assetIdx.value(QStringLiteral("id")).toString(QStringLiteral("legacy"));
    const QString idxPath = m_minecraftDir + QStringLiteral("/assets/indexes/")
                          + idxId + QStringLiteral(".json");
    if (idxUrl.isEmpty() || QFileInfo::exists(idxPath)) {
        startCollectedDownload();
        return;
    }
    emit logMessage(QStringLiteral("[盘古] 正在下载资源索引（双源竞速）..."));
    QDir().mkpath(QFileInfo(idxPath).absolutePath());
    downloadAssetIndexRace(idxUrl, idxPath, [this]() {
        QMetaObject::invokeMethod(this, [this]() {
            if (m_state != Cancelled) startCollectedDownload();
        }, Qt::QueuedConnection);
    });
}

void VersionDownloader::startCollectedDownload()
{
    if (m_state == Cancelled) return;
    const QJsonObject assetIdx = m_currentVersionJson.value(QStringLiteral("assetIndex")).toObject();
    if (!assetIdx.isEmpty()) m_assetObjects = parseAssetIndex(assetIdx);
    QVector<DownloadTask> tasks;
    collectTasks(m_currentVersionJson, m_currentVersionId, m_assetObjects, tasks);
    const bool preferOfficial = (m_downloadCfg.fileSource == DownloadSourcePolicy::PreferOfficial
                                 || m_downloadCfg.fileSource == DownloadSourcePolicy::AutoSwitch);
    QVector<SingleGetDownloader::Task> out;
    out.reserve(tasks.size());
    for (const DownloadTask& t : tasks) out.append(toSingleGetTask(t, preferOfficial));
    if (out.isEmpty()) {
        onUnifiedFinished(true, 0, QStringList());
        return;
    }
    m_singleDownloader->start(out);
}

void VersionDownloader::onUnifiedFinished(bool success, int failedCount,
                                           const QStringList& failedFiles)
{
    Q_UNUSED(success);
    if (m_state == Cancelled) {
        finishTransferPhase();
        return;
    }
    if (failedCount > 0) {
        emit logMessage(QStringLiteral("[盘古] [警告] 统一下载: %1 个文件下载失败").arg(failedCount));
        if (!failedFiles.isEmpty()) emit downloadFailedFiles(failedFiles);
    }
    finishTransferPhase();
}

// ═══════════════════════════════════════════════════════════
// assets index 双源竞速（镜像 BMCLAPI + 官方 piston-meta 同时发，先成功者赢）
// ═══════════════════════════════════════════════════════════

void VersionDownloader::downloadAssetIndexRace(const QString& idxUrl, const QString& idxPath,
                                               std::function<void()> done)
{
    QString official = idxUrl;
    QString mirror = idxUrl;
    mirror.replace(QStringLiteral("piston-meta.mojang.com"),
                   QStringLiteral("bmclapi2.bangbang93.com"));

    m_indexFinalPath = idxPath;
    m_indexCommitted = false;
    m_indexTempFiles.clear();

    auto won = std::make_shared<bool>(false);
    auto pending = std::make_shared<int>(mirror == official ? 1 : 2);

    // 双源均败 → 继续流程（assets 任务为空）
    auto failBoth = [this, won, pending, done]() {
        if (--(*pending) <= 0) {
            *won = true;
            emit logMessage(QStringLiteral("[盘古] 资源索引下载失败（双源均失败），按无资源继续"));
            done();
        }
    };
    // 胜出收尾（幂等）
    auto win = [this, won, done, idxPath](const QString& label) {
        if (*won) return;
        *won = true;
        m_indexCommitted = true;
        m_indexTempFiles.clear();   // 成功路径已自行删除分片，清账即可
        // ── 清理"输掉那一方"留下的分片（2026-11-05 验收 P2-F）──
        // 镜像胜出时分片回调用 *won 早退，官方已落盘的 .part.N 永不被清理
        // （正常成功路径也会中）。这里按目录 glob 兜底扫一遍。
        {
            const QFileInfo fi(idxPath);
            const int removed = ShadowLauncher::CleanupGuard::removeStaleIndexParts(
                fi.absolutePath(), fi.fileName());
            if (removed > 0)
                qCInfo(logDownload) << QStringLiteral("[盘古] 资源索引清理残留分片 %1 个").arg(removed);
        }
        emit logMessage(QStringLiteral("[盘古] 资源索引竞速胜出 源=%1").arg(label));
        done();
    };

    // ── 资源索引的源优先级（契约「三个域」：版本列表源管 MC 清单域）──
    // 以前两个源**同时**发，谁先回谁赢 → 用户选"官方优先"时镜像照样可能先赢，
    // 设置形同虚设。现在：官方优先时镜像延迟 800ms 进场（官方正常就独占，
    // 官方慢/失败才由镜像兜底）；镜像优先时保持同时发（镜像本来就在国内更快）。
    auto launchMirror = [this, mirror, won, failBoth, win, idxPath, official]() {
        if (*won) return;
        auto* nam = new QNetworkAccessManager(this);
        const QUrl reqUrl(mirror);
        QNetworkRequest req(reqUrl);
        req.setRawHeader("User-Agent", "ShadowLauncher/1.0");
        req.setTransferTimeout(kRaceTimeoutMs);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
        QNetworkReply* reply = nam->get(req);
        connect(reply, &QNetworkReply::finished, this,
                [this, won, failBoth, win, idxPath, reply, nam]() {
            reply->deleteLater();
            nam->deleteLater();
            if (*won) return;   // 官方已胜出
            const bool ok = (reply->error() == QNetworkReply::NoError)
                && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
            if (ok) {
                const QByteArray data = reply->readAll();
                if (!data.isEmpty() && !*won) {
                    QDir().mkpath(QFileInfo(idxPath).absolutePath());
                    QFile f(idxPath);
                    if (f.open(QIODevice::WriteOnly)) {
                        f.write(data);
                        f.close();
                        win(QStringLiteral("镜像"));
                        return;
                    }
                }
            } else {
                qCWarning(logDownload) << QStringLiteral("[盘古] 资源索引镜像源失败: %1")
                    .arg(reply->errorString());
            }
            failBoth();
        });
    };
    if (mirror != official) {
        const bool preferOfficial =
            SourcePolicy::preferOfficial(m_downloadCfg.listSource);
        if (preferOfficial) {
            QTimer::singleShot(800, this, [launchMirror]() { launchMirror(); });
        } else {
            launchMirror();
        }
    }

    // ── 官方路：探测 total → 分片并行（2026-08-05 新增）──
    // 旧实现单连接赌官方；index 600KB~2MB，官方单连接慢时（国内抖动）拖死 assets 启动。
    // 现在 Range 0-0 探测拿总大小 → 按 ≤256KB/片拆最多 4 片并行 → 完成后拼接。
    auto* nam = new QNetworkAccessManager(this);

    auto launchShards = [this, won, failBoth, win, idxPath, official, nam](qint64 total) {
        const QString partPrefix = idxPath + QStringLiteral(".part");
        QDir().mkpath(QFileInfo(idxPath).absolutePath());
        const int n = qBound(1, static_cast<int>(total / (256 * 1024)) + 1, 4);
        auto shardOk = std::make_shared<QVector<bool>>(n, false);
        auto doneCount = std::make_shared<int>(0);
        const qint64 shardSize = (total + n - 1) / n;

        for (int i = 0; i < n; ++i) {
            const qint64 start = i * shardSize;
            const qint64 end = qMin(total - 1, start + shardSize - 1);
            const QUrl shardUrl(official);
            QNetworkRequest req(shardUrl);
            req.setRawHeader("User-Agent", "ShadowLauncher/1.0");
            req.setRawHeader("Range", QString("bytes=%1-%2").arg(start).arg(end).toUtf8());
            req.setTransferTimeout(kRaceTimeoutMs);
            QNetworkReply* r = nam->get(req);
            connect(r, &QNetworkReply::finished, this,
                    [this, won, failBoth, win, partPrefix, idxPath, n, i, start, end,
                     r, doneCount, shardOk]() {
                r->deleteLater();
                if (*won) return;   // 镜像已胜出
                bool ok = (r->error() == QNetworkReply::NoError)
                    && r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 206;
                if (ok) {
                    const QByteArray data = r->readAll();
                    if (data.size() == (end - start + 1)) {
                        const QString partPath = partPrefix + QStringLiteral(".") + QString::number(i);
                        if (!m_indexTempFiles.contains(partPath)) m_indexTempFiles.append(partPath);
                        QFile pf(partPath);
                        if (pf.open(QIODevice::WriteOnly)) {
                            pf.write(data);
                            pf.close();
                            (*shardOk)[i] = true;
                        } else {
                            ok = false;
                        }
                    } else {
                        ok = false;
                    }
                }
                if (!ok)
                    qCWarning(logDownload) << QStringLiteral("[盘古] 资源索引官方分片 %1/%2 失败: %3")
                        .arg(i + 1).arg(n).arg(r->errorString());
                if (++(*doneCount) >= n) {
                    // 全部分片完成：校验 → 拼接
                    bool allOk = true;
                    for (bool s : *shardOk) if (!s) { allOk = false; break; }
                    if (allOk && !*won) {
                        QFile out(idxPath);
                        bool joinOk = out.open(QIODevice::WriteOnly);
                        for (int j = 0; joinOk && j < n; ++j) {
                            QFile in(partPrefix + QStringLiteral(".") + QString::number(j));
                            if (in.open(QIODevice::ReadOnly)) {
                                joinOk = (out.write(in.readAll()) > 0);
                                in.close();
                            } else {
                                joinOk = false;
                            }
                        }
                        out.close();
                        // 清理分片临时文件
                        for (int j = 0; j < n; ++j)
                            QFile::remove(partPrefix + QStringLiteral(".") + QString::number(j));
                        if (joinOk) {
                            win(QStringLiteral("官方"));
                            return;
                        }
                        allOk = false;
                    }
                    if (!allOk) {
                        for (int j = 0; j < n; ++j)
                            QFile::remove(partPrefix + QStringLiteral(".") + QString::number(j));
                        QFile::remove(idxPath);
                        m_indexTempFiles.clear();
                        failBoth();
                    }
                }
            });
        }
    };

    // 探测请求：Range 0-0 → 206 + Content-Range 拿 total；服务器忽略 Range → 200 全量直接用
    {
        const QUrl probeUrl(official);
        QNetworkRequest req(probeUrl);
        req.setRawHeader("User-Agent", "ShadowLauncher/1.0");
        req.setRawHeader("Range", "bytes=0-0");
        req.setTransferTimeout(kRaceTimeoutMs);
        QNetworkReply* probe = nam->get(req);
        connect(probe, &QNetworkReply::finished, this,
                [this, won, failBoth, win, idxPath, probe, launchShards]() {
            probe->deleteLater();
            if (*won) return;   // 镜像已胜出
            const int status = probe->attribute(
                QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (probe->error() == QNetworkReply::NoError && status == 206) {
                const QByteArray cr = probe->rawHeader("Content-Range");
                qint64 total = -1;
                const int slash = cr.lastIndexOf('/');
                if (slash >= 0)
                    total = cr.mid(slash + 1).toLongLong();
                if (total > 0) {
                    launchShards(total);
                    return;
                }
                qCWarning(logDownload) << QStringLiteral("[盘古] 资源索引探测无法解析大小: %1")
                    .arg(QString::fromUtf8(cr));
            } else if (probe->error() == QNetworkReply::NoError && status == 200) {
                // 服务器忽略 Range 返回全量：探测数据即整个文件
                const QByteArray data = probe->readAll();
                if (!data.isEmpty() && !*won) {
                    QDir().mkpath(QFileInfo(idxPath).absolutePath());
                    QFile f(idxPath);
                    if (f.open(QIODevice::WriteOnly)) {
                        f.write(data);
                        f.close();
                        win(QStringLiteral("官方"));
                        return;
                    }
                }
            } else {
                qCWarning(logDownload) << QStringLiteral("[盘古] 资源索引官方源失败: %1")
                    .arg(probe->errorString());
            }
            failBoth();
        });
    }
}

// ═══════════════════════════════════════════════════════════
// Lifecycle: pause / resume / cancel
// ═══════════════════════════════════════════════════════════

void VersionDownloader::pause()
{
    if (m_state != Running) return;
    m_state = Paused;
    m_singleDownloader->pause();
    emit stateChanged();
}

void VersionDownloader::resume()
{
    if (m_state != Paused) return;
    m_state = Running;
    m_singleDownloader->resume();
    emit stateChanged();
}

void VersionDownloader::cancel()
{
    if (m_state == Idle || m_state == Done || m_state == Failed) return;
    const bool engineActive = m_singleDownloader && m_singleDownloader->isRunning();
    const bool verifying = (m_state == Verifying);
    m_state = Cancelled;

    // ── 资源索引残片清理（契约 §5：取消必须清干净）──
    // 资产索引是"分片下载 + 拼接"：取消时 .part.* 分片与半截 json 都可能是残留。
    // 延迟 300ms 删：给在途分片回调收尾时间，避免刚删完又被写完。
    if (!m_indexCommitted) {
        const QStringList temps = m_indexTempFiles;
        const QString finalPath = m_indexFinalPath;
        const QString partDir = finalPath.isEmpty() ? QString()
                                                    : QFileInfo(finalPath).absolutePath();
        const QString finalName = finalPath.isEmpty() ? QString() : QFileInfo(finalPath).fileName();
        QTimer::singleShot(300, this, [temps, finalPath, partDir, finalName]() {
            for (const QString& t : temps) QFile::remove(t);
            if (!finalPath.isEmpty()) QFile::remove(finalPath);
            // 兜底：同目录下同名的 .part.* 一律清掉（覆盖"取消时分片还没登记"的窗口）
            if (!partDir.isEmpty() && !finalName.isEmpty()) {
                QDir d(partDir);
                for (const QString& f : d.entryList({ finalName + QStringLiteral(".part.*") }, QDir::Files))
                    QFile::remove(d.absoluteFilePath(f));
            }
        });
    }
    m_indexTempFiles.clear();
    m_singleDownloader->cancel();
    if (m_verifyWorkerObj) {
        m_verifyWorkerObj->cancel();
        if (m_verifyThread) {
            m_verifyThread->quit();
            m_verifyThread->wait(3000);
        }
    }
    emit stateChanged();
    if (!engineActive && !verifying)
        emit downloadFinished(false, tr("下载已取消"));
}

// ═══════════════════════════════════════════════════════════
// State queries
// ═══════════════════════════════════════════════════════════

int VersionDownloader::completedFiles() const
{
    return m_completedFiles.loadRelaxed();
}

int VersionDownloader::totalFiles() const
{
    return m_totalFiles.loadRelaxed();
}

qint64 VersionDownloader::downloadedBytes() const
{
    return m_downloadedBytes.loadRelaxed();
}

qint64 VersionDownloader::totalBytes() const
{
    return m_totalBytes.loadRelaxed();
}

qint64 VersionDownloader::cachedBytes() const
{
    return m_singleDownloader ? m_singleDownloader->cachedBytes() : 0;
}

QString VersionDownloader::stateStr() const
{
    switch (m_state) {
    case Idle:       return QStringLiteral("idle");
    case Running:    return QStringLiteral("running");
    case Paused:     return QStringLiteral("paused");
    case Cancelled:  return QStringLiteral("cancelled");
    case Verifying:  return QStringLiteral("verifying");
    case Done:       return QStringLiteral("done");
    case Failed:     return QStringLiteral("failed");
    }
    return QStringLiteral("idle");
}

bool VersionDownloader::isRunning() const
{
    return m_state == Running;
}

// ═══════════════════════════════════════════════════════════
// 下载阶段收尾：失败率过高先换镜像重下，否则进入完整性校验。
// ═══════════════════════════════════════════════════════════

// ── 单调进度出口（契约 §2/§3）──
// 镜像回退会重新调用 start（引擎计数从 0 起算）；契约要求任务内总进度只增不减，
// 所以这里做一次性钳制：四个值都只允许上调。
// 注意 downloadVersion() 会在任务开始时把它们清零，这是唯一的复位点。
void VersionDownloader::publishProgress(int completed, int total,
                                        qint64 bytes, qint64 totalBytes)
{
    const int c    = qMax(m_completedFiles.loadRelaxed(), completed);
    const int t    = qMax(m_totalFiles.loadRelaxed(), total);
    const qint64 b = qMax(m_downloadedBytes.loadRelaxed(), bytes);
    const qint64 tb = qMax(m_totalBytes.loadRelaxed(), totalBytes);
    m_completedFiles.storeRelaxed(c);
    m_totalFiles.storeRelaxed(t);
    m_downloadedBytes.storeRelaxed(b);
    m_totalBytes.storeRelaxed(tb);
    emit progressChanged(c, t, b, tb);
}

void VersionDownloader::finishTransferPhase()
{
    if (m_state == Cancelled) {
        emit downloadFinished(false, tr("下载已取消"));
        return;
    }
    const int failedCount = m_singleDownloader ? m_singleDownloader->failedFiles() : 0;
    const int totalFiles = m_singleDownloader ? m_singleDownloader->totalFiles() : 0;
    if (failedCount > 0)
        emit logMessage(QStringLiteral("[盘古] [警告] 文件下载: %1 个文件失败").arg(failedCount));

    const double failRate = totalFiles > 0 ? static_cast<double>(failedCount) / totalFiles : 0.0;
    if (failedCount > 0 && m_fallbackIndex + 1 < m_fallbackChain.size()
        && failRate >= kFallbackThreshold) {
        const auto& next = m_fallbackChain[m_fallbackIndex + 1];
        emit logMessage(QStringLiteral("[盘古] [重试] %1%% 文件下载失败, 切换到 %2 重试...")
                            .arg(static_cast<int>(failRate * 100)).arg(next.name));
        retryWithNextMirror();
        return;
    }

    m_state = Verifying;
    m_downloadFailedCount = failedCount;
    emit stateChanged();
    emit logMessage(QStringLiteral("[盘古] 正在进行完整性校验..."));
    startAsyncVerify(collectVerifyItems(m_currentVersionJson, m_currentVersionId));
}

// ═══════════════════════════════════════════════════════════
// allFinished → verify → emit downloadFinished
// ═══════════════════════════════════════════════════════════

// Asset index download (single-file, blocking via QEventLoop)
// ═══════════════════════════════════════════════════════════

// ═══════════════════════════════════════════════════════════
// Parse local asset index JSON → objects map
// ═══════════════════════════════════════════════════════════

QMap<QString, QJsonObject> VersionDownloader::parseAssetIndex(const QJsonObject& assetIdx)
{
    const QString idxId = assetIdx.value(QStringLiteral("id")).toString(QStringLiteral("legacy"));
    const QString idxPath = m_minecraftDir + QStringLiteral("/assets/indexes/")
                            + idxId + QStringLiteral(".json");

    QFile f(idxPath);
    if (!f.open(QIODevice::ReadOnly)) return {};

    QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    f.close();

    if (!doc.isObject()) return {};

    QJsonObject objects = doc.object().value(QStringLiteral("objects")).toObject();
    QMap<QString, QJsonObject> result;
    for (auto it = objects.begin(); it != objects.end(); ++it)
        result.insert(it.key(), it.value().toObject());

    return result;
}

// ═══════════════════════════════════════════════════════════
// Task collection: client.jar + libraries + assets
// ═══════════════════════════════════════════════════════════

void VersionDownloader::collectTasks(const QJsonObject& versionJson,
                                      const QString& versionId,
                                      const QMap<QString, QJsonObject>& assetObjects,
                                      QVector<DownloadTask>& tasks)
{
    const QString versionDir = m_minecraftDir + QStringLiteral("/versions/") + versionId;

    // --- client.jar ---
    QJsonObject client = versionJson.value(QStringLiteral("downloads"))
                                 .toObject()
                                 .value(QStringLiteral("client"))
                                 .toObject();
    if (!client.value(QStringLiteral("url")).toString().isEmpty()) {
        const QString origUrl = client.value(QStringLiteral("url")).toString();
        const int lastSlash = origUrl.lastIndexOf(QLatin1Char('/'));
        const QString origFileName = (lastSlash >= 0) ? origUrl.mid(lastSlash + 1) : versionId + QStringLiteral(".jar");

        // Unified: always use BMCLAPI /version/ endpoint (works for both launcher
        // and piston-data origins). The old buildMirrorUrl path kept /v1/objects/<sha1>/
        // which contains neither /version/ nor /versions/, causing client.jar to be
        // excluded from sub-step byte counting (cat=-1).
        const QString jarUrl = QStringLiteral("https://%1/version/%2/%3")
                                   .arg(m_mirror.jarHost, versionId, origFileName);

        // ── Primary URL ──
        // BMCLAPI etc: use /version/ endpoint (works via mirror jarHost)
        // Mojang 官方: launcher.mojang.com is DEAD (2023 retired), use origUrl (piston-data) instead
        const QString primaryUrl = (m_mirror.official)
            ? origUrl
            : jarUrl;

        DownloadTask jarTask;
        jarTask.name      = versionId + QStringLiteral(".jar");
        jarTask.url       = primaryUrl;
        jarTask.savePath  = versionDir + QStringLiteral("/") + versionId + QStringLiteral(".jar");
        jarTask.sha1      = client.value(QStringLiteral("sha1")).toString();
        jarTask.totalBytes = static_cast<qint64>(client.value(QStringLiteral("size")).toDouble());

        // Build fallback mirrors: BMCLAPI /version/ first, Mojang direct as last resort
        QStringList jarMirrors;
        // For non-Mojang mirrors: primary is BMCLAPI /version/, add dead launcher.mojang as 3rd+ resort only
        // For Mojang mirror: primary is piston-data, skip jarUrl (launcher.mojang is dead)
        if (!m_mirror.official) {
            jarMirrors << jarUrl;
        }
        if (!jarMirrors.contains(origUrl))
            jarMirrors << origUrl;
        // Also add any alternate mirror /version/ endpoints
        for (const MirrorSource& m : MirrorSource::allMirrors()) {
            if (m.name != m_mirror.name && !m.official) {
                QString altUrl = QStringLiteral("https://%1/version/%2/%3")
                                     .arg(m.jarHost, versionId, origFileName);
                if (!jarMirrors.contains(altUrl))
                    jarMirrors << altUrl;
            }
        }
        jarTask.mirrors = jarMirrors;

        tasks.append(jarTask);
    }

    // --- libraries ---
    QJsonArray libraries = versionJson.value(QStringLiteral("libraries")).toArray();
    for (const QJsonValue& libVal : libraries) {
        QJsonObject lib = libVal.toObject();
        if (shouldDownloadLibrary(lib))
            addLibraryTasks(lib, tasks);
    }

    // --- asset objects ---
    const QString objectsDir = m_minecraftDir + QStringLiteral("/assets/objects");

    // Build ordered mirror base URL list for assets.
    // Each base includes the full path prefix (e.g. /assets/) — no host-only construction.
    QStringList assetMirrorBases;
    // Primary mirror (selected by user)
    assetMirrorBases << m_mirror.resourceBase;
    // Alternate mirrors, excluding Mojang official
    for (const MirrorSource& m : MirrorSource::allMirrors()) {
        if (m.name != m_mirror.name && !m.official) {
            if (!assetMirrorBases.contains(m.resourceBase))
                assetMirrorBases << m.resourceBase;
        }
    }
    // Mojang official always as final fallback
    const QString mojangAssetBase = QStringLiteral("https://resources.download.minecraft.net");

    for (auto it = assetObjects.begin(); it != assetObjects.end(); ++it) {
        const QJsonObject& obj = it.value();
        const QString sha1 = obj.value(QStringLiteral("hash")).toString();
        const QString prefix = sha1.left(2);
        const QString dest = objectsDir + QStringLiteral("/") + prefix
                             + QStringLiteral("/") + sha1;

        QStringList mirrors;
        // All mirror bases: they all use <base>/<prefix>/<hash> pattern
        for (const QString& base : assetMirrorBases) {
            mirrors << QStringLiteral("%1/%2/%3").arg(base, prefix, sha1);
        }
        // Mojang official always as final fallback
        mirrors << QStringLiteral("%1/%2/%3").arg(mojangAssetBase, prefix, sha1);

        DownloadTask assetTask;
        assetTask.name       = sha1;   // assets identified by hash
        assetTask.url        = mirrors.first();
        assetTask.savePath   = dest;
        assetTask.sha1       = sha1;
        assetTask.totalBytes = static_cast<qint64>(obj.value(QStringLiteral("size")).toDouble());
        assetTask.mirrors    = mirrors;

        tasks.append(assetTask);
    }

    // ── Log task breakdown ──
    // 依赖库分析统计已在前面输出
    // ── Pre-compute category totals (for concurrent step display) ──
    m_categoryTotalBytes[0] = 0;
    m_categoryTotalBytes[1] = 0;
    m_categoryTotalBytes[2] = 0;
    for (const auto& t : tasks) {
        // Category 0: version JSON (downloaded via HTTP race in installVersion, not by downloader)
        // Category 1: client.jar + libraries (/version/, /versions/, /libraries/, /maven/)
        // Category 2: assets (/assets/)
        // NOTE: Must NOT use t.name.endsWith(".jar") — library files also end with .jar!
        // Classify by savePath (stable regardless of mirror), not by URL (mirror-dependent)
        int cat = -1;
        if (t.savePath.contains(QStringLiteral("/versions/")) || t.savePath.contains(QStringLiteral("/libraries/"))
            || t.savePath.contains(QStringLiteral("/maven/")))
            cat = 1;
        else if (t.savePath.contains(QStringLiteral("/assets/")))
            cat = 2;
        if (cat >= 0) {
            m_categoryTotalBytes[cat] += t.totalBytes;
            m_fileCategory[t.savePath] = cat;
        }
    }
}

// ═══════════════════════════════════════════════════════════
// Mirror fallback: switch to next mirror and retry
// ═══════════════════════════════════════════════════════════

void VersionDownloader::retryWithNextMirror(const QStringList& badPaths)
{
    if (m_fallbackIndex + 1 >= m_fallbackChain.size())
        return;

    m_fallbackIndex++;
    const auto& next = m_fallbackChain[m_fallbackIndex];
    setMirror(next);
    for (const QString& p : badPaths) {
        if (QFileInfo::exists(p) && !QFile::remove(p))
            emit logMessage(QStringLiteral("[盘古] 警告: 无法删除校验失败文件 %1").arg(p));
    }

    QVector<DownloadTask> tasks;
    collectTasks(m_currentVersionJson, m_currentVersionId, m_assetObjects, tasks);
    QVector<SingleGetDownloader::Task> all;
    all.reserve(tasks.size());
    for (const DownloadTask& t : tasks) all.append(toSingleGetTask(t, m_mirror.official));

    m_state = Running;
    emit stateChanged();
    emit logMessage(QStringLiteral("[盘古] 已切换到 %1 (%2/%3)，统一下载 %4 个文件")
                        .arg(next.name).arg(m_fallbackIndex + 1)
                        .arg(m_fallbackChain.size()).arg(all.size()));
    if (!all.isEmpty()) m_singleDownloader->start(all);
    else onUnifiedFinished(true, 0, QStringList());
}

// ═══════════════════════════════════════════════════════════
// OS rule filtering for libraries
// ═══════════════════════════════════════════════════════════

bool VersionDownloader::shouldDownloadLibrary(const QJsonObject& lib) const
{
    QJsonArray rules = lib.value(QStringLiteral("rules")).toArray();
    if (rules.isEmpty())
        return true;    // no rules → always download

    for (const QJsonValue& ruleVal : rules) {
        QJsonObject rule = ruleVal.toObject();
        QJsonObject osCond = rule.value(QStringLiteral("os")).toObject();
        QString action = rule.value(QStringLiteral("action")).toString(QStringLiteral("allow"));

        if (osCond.isEmpty()) {
            // No OS condition → rule always matches
            return action == QStringLiteral("allow");
        }

        QString osName = osCond.value(QStringLiteral("name")).toString().toLower();
        bool isMatch = false;

#ifdef Q_OS_WIN
        isMatch = osName.contains(QStringLiteral("windows"));
#elif defined(Q_OS_LINUX)
        isMatch = osName.contains(QStringLiteral("linux"));
#elif defined(Q_OS_MACOS)
        isMatch = (osName.contains(QStringLiteral("osx"))
                   || osName.contains(QStringLiteral("macos")));
#endif

        if (isMatch)
            return action == QStringLiteral("allow");
    }

    return false;
}

// ═══════════════════════════════════════════════════════════
// Library task creation (artifact + native classifiers)
// ═══════════════════════════════════════════════════════════

void VersionDownloader::addLibraryTasks(const QJsonObject& lib,
                                         QVector<DownloadTask>& tasks)
{
    QJsonObject downloads = lib.value(QStringLiteral("downloads")).toObject();

    auto addArtifact = [&](const QJsonObject& art) {
        QString url  = art.value(QStringLiteral("url")).toString();
        QString path = art.value(QStringLiteral("path")).toString();
        if (url.isEmpty() || path.isEmpty()) return;

        DownloadTask task;
        task.name      = QFileInfo(path).fileName();
        task.url       = buildMirrorUrl(url, QStringLiteral("library"));
        task.savePath  = m_minecraftDir + QStringLiteral("/libraries/") + path;
        task.sha1      = art.value(QStringLiteral("sha1")).toString();
        task.totalBytes = static_cast<qint64>(art.value(QStringLiteral("size")).toDouble());

        // Build fallback mirrors for resilience:
        //   mirror[0]: primary (already set as task.url via buildMirrorUrl)
        //   mirror[1..]: alternate mirrors
        //   mirror[last]: Mojang direct (final fallback)
        QStringList libMirrors;
        libMirrors << url;  // Mojang direct (original URL)
        for (const MirrorSource& m : MirrorSource::allMirrors()) {
            if (m.name != m_mirror.name && !m.official) {
                // Replace the Mojang library host with the alternate mirror's libraryBase
                QString altUrl = QString(url).replace(
                    QStringLiteral("https://libraries.minecraft.net"),
                    m.libraryBase);
                if (altUrl != task.url && !libMirrors.contains(altUrl))
                    libMirrors << altUrl;
            }
        }
        task.mirrors = libMirrors;

        tasks.append(task);
    };

    // Main artifact
    QJsonObject artifact = downloads.value(QStringLiteral("artifact")).toObject();
    if (!artifact.isEmpty())
        addArtifact(artifact);

    // Native classifiers (platform-dependent)
    QJsonObject classifiers = downloads.value(QStringLiteral("classifiers")).toObject();
    if (!classifiers.isEmpty()) {
        for (auto it = classifiers.begin(); it != classifiers.end(); ++it) {
            const QString clsName = it.key().toLower();
            bool match = false;
#ifdef Q_OS_WIN
            match = clsName.contains(QStringLiteral("natives-windows"));
#elif defined(Q_OS_LINUX)
            match = clsName.contains(QStringLiteral("natives-linux"));
#elif defined(Q_OS_MACOS)
            match = (clsName.contains(QStringLiteral("natives-osx"))
                     || clsName.contains(QStringLiteral("natives-macos")));
#endif
            if (match)
                addArtifact(it.value().toObject());
        }
    }
}

// ═══════════════════════════════════════════════════════════
// Mirror URL building
// ═══════════════════════════════════════════════════════════

QString VersionDownloader::buildMirrorUrl(const QString& originalUrl,
                                           const QString& kind) const
{
    if (originalUrl.isEmpty() || m_mirror.official)
        return originalUrl;

    // Replace the full Mojang URL prefix (scheme+host) with the mirror's base URL.
    // Uses startsWith + mid() to preserve trailing paths and avoid double-scheme bugs
    // that occur with plain .replace() on host-only substrings.

    // Jar downloads: launcher.mojang.com → mirror jar host
    const QString mojangJar = QStringLiteral("https://launcher.mojang.com");
    if (originalUrl.startsWith(mojangJar))
        return QStringLiteral("https://%1").arg(m_mirror.jarHost)
               + originalUrl.mid(mojangJar.length());

    // Version metadata: launchermeta.mojang.com → mirror versionMeta host
    const QString mojangMeta = QStringLiteral("https://launchermeta.mojang.com");
    if (originalUrl.startsWith(mojangMeta))
        return QStringLiteral("https://%1").arg(m_mirror.versionMetaHost)
               + originalUrl.mid(mojangMeta.length());

    // Libraries: libraries.minecraft.net → mirror libraryBase (includes /maven/ path)
    const QString mojangLib = QStringLiteral("https://libraries.minecraft.net");
    if (originalUrl.startsWith(mojangLib))
        return m_mirror.libraryBase + originalUrl.mid(mojangLib.length());

    // Resource assets: resources.download.minecraft.net → mirror resourceBase (includes /assets/ path)
    const QString mojangRes = QStringLiteral("https://resources.download.minecraft.net");
    if (originalUrl.startsWith(mojangRes))
        return m_mirror.resourceBase + originalUrl.mid(mojangRes.length());

    return originalUrl;
}

// ═══════════════════════════════════════════════════════════
// Integrity verification (post-download SHA1 scan)
// ═══════════════════════════════════════════════════════════

// ═══════════════════════════════════════════════════════════
// Phase A: Collect verify items (sync, fast — just JSON iteration)
// ═══════════════════════════════════════════════════════════

QVector<VersionDownloader::VerifyItem>
VersionDownloader::collectVerifyItems(const QJsonObject& versionJson,
                                       const QString& versionId)
{
    QVector<VerifyItem> items;
    const QString versionDir = m_minecraftDir + QStringLiteral("/versions/") + versionId;

    // Estimate total for progress bar (won't be exact but gives visual feedback)
    int approxTotal = 1;  // client.jar

    // 1. client.jar
    // 2026-12-17：核心 jar 以前只查「存在」不校验 SHA1/大小 —— 下载失败后
    // 旧的 0 字节/半截 jar 还在原地，完整性校验照样通过 → 安装报成功但核心 jar 是坏的
    // （启动时才报「核心 Jar 缺失/损坏」）。这里把 downloads.client 的 sha1/size 带进来。
    {
        const QJsonObject client = versionJson.value(QStringLiteral("downloads")).toObject()
                                               .value(QStringLiteral("client")).toObject();
        items.append({versionDir + QStringLiteral("/") + versionId + QStringLiteral(".jar"),
                      client.value(QStringLiteral("sha1")).toString(),
                      QStringLiteral("versions/%1/%1.jar").arg(versionId),
                      static_cast<qint64>(client.value(QStringLiteral("size")).toDouble())});
    }

    // 2. Libraries
    QJsonArray libraries = versionJson.value(QStringLiteral("libraries")).toArray();
    approxTotal += libraries.size();
    int collected = items.size();
    for (const QJsonValue& lv : libraries) {
        QJsonObject lib = lv.toObject();
        if (!shouldDownloadLibrary(lib)) continue;

        QJsonObject dl = lib.value(QStringLiteral("downloads")).toObject();
        auto addArtifact = [&](const QJsonObject& art) {
            if (!art.isEmpty()) {
                QString path = art.value(QStringLiteral("path")).toString();
                items.append({m_minecraftDir + QStringLiteral("/libraries/") + path,
                              art.value(QStringLiteral("sha1")).toString(),
                              QStringLiteral("libraries/%1").arg(path),
                              static_cast<qint64>(art.value(QStringLiteral("size")).toDouble())});
                collected++;
            }
        };
        addArtifact(dl.value(QStringLiteral("artifact")).toObject());

        QJsonObject classifiers = dl.value(QStringLiteral("classifiers")).toObject();
        for (auto it = classifiers.begin(); it != classifiers.end(); ++it) {
            QString clsName = it.key().toLower();
#ifdef Q_OS_WIN
            if (clsName.contains(QStringLiteral("natives-windows")))
#elif defined(Q_OS_LINUX)
            if (clsName.contains(QStringLiteral("natives-linux")))
#elif defined(Q_OS_MACOS)
            if (clsName.contains(QStringLiteral("natives-osx"))
                || clsName.contains(QStringLiteral("natives-macos")))
#endif
                addArtifact(it.value().toObject());
        }
    }
    // 不发进度：这里只是「清点文件」，不是校验。
    // （2026-11-14 实测小结：这里发过估算百分比，而 updateStep 对 active
    // 步骤强制百分比单调不回退，会把后面真实校验的 0% 吞掉。）

    // 3. Assets from the already-downloaded index
    const QString objectsDir = m_minecraftDir + QStringLiteral("/assets/objects");
    QJsonObject assetIdx = versionJson.value(QStringLiteral("assetIndex")).toObject();
    QString idxId = assetIdx.value(QStringLiteral("id")).toString(QStringLiteral("legacy"));
    QString idxPath = m_minecraftDir + QStringLiteral("/assets/indexes/")
                      + idxId + QStringLiteral(".json");

    if (!assetIdx.isEmpty() && QFileInfo::exists(idxPath)) {
        QFile f(idxPath);
        if (f.open(QIODevice::ReadOnly)) {
            QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
            f.close();
            QJsonObject objs = doc.object().value(QStringLiteral("objects")).toObject();
            approxTotal += objs.size();
            for (auto it = objs.begin(); it != objs.end(); ++it) {
                QJsonObject obj = it.value().toObject();
                QString sha1 = obj.value(QStringLiteral("hash")).toString();
                QString prefix = sha1.left(2);
                items.append({objectsDir + QStringLiteral("/") + prefix + QStringLiteral("/") + sha1,
                              sha1,
                              QStringLiteral("assets/%1").arg(it.key())});
                collected++;
                if (collected % 500 == 0)
                    QCoreApplication::processEvents();   // 应答消息，不报进度
            }
        }
    }

    int totalItems = items.size();
        qCInfo(logVersion) << QStringLiteral("[盘古] 收集到 %1 个文件待校验").arg(totalItems);
    // ── 真实校验的 0 起点 ──
    // 旧实现在这里先发一次 (totalItems, totalItems) 假装「Phase A 完成 = 100%」，
    // 但 VersionBackend::updateStep 对 active 步骤有「百分比不得回退」的契约，
    // 紧跟着的真实 0% 会被钳成 100%，于是用户只看到
    // 「校验游戏文件 100%」一直转圈（影反馈）。
    // 清点文件不是校验工作，不该占用这条进度。
    emit verifyProgressChanged(0, totalItems);
    QCoreApplication::processEvents();

    return items;
}

// ═══════════════════════════════════════════════════════════
// Phase B: Start async SHA1 verification on worker thread
// ═══════════════════════════════════════════════════════════

void VersionDownloader::startAsyncVerify(const QVector<VerifyItem>& items)
{
    // ── 回收上一个校验线程（2026-11-14 实测修复）──
    // 旧实现：cancel 后 wait(3000)，**超时也照样 delete m_verifyThread**。
    // 3665 个文件的校验不可能 3 秒内退出，于是运行中的 QThread 被析构
    // → Qt 报 "QThread: Destroyed while thread is still running" → 启动器直接卡死。
    // 实测时间戳：01:17:06.978 第二次收集完成 → 01:17:09.994 就是那个 3 秒。
    //
    // 正确做法：不阻塞 UI，也不强删运行中的线程。cancel 后断开信号，
    // 让它跑完自己 deleteLater（Qt 官方做法）。
    if (m_verifyThread) {
        if (m_verifyWorkerObj) m_verifyWorkerObj->cancel();
        m_verifyThread->quit();
        m_verifyThread->disconnect();          // 旧 worker 的进度不能再污染新任务
        if (m_verifyWorkerObj) {
            m_verifyWorkerObj->disconnect();
            // worker 位于子线程，只能线程结束后由事件循环删
            QObject::connect(m_verifyThread, &QThread::finished,
                             m_verifyWorkerObj, &QObject::deleteLater);
            m_verifyWorkerObj = nullptr;
        }
        QObject::connect(m_verifyThread, &QThread::finished,
                         m_verifyThread, &QObject::deleteLater);
        m_verifyThread = nullptr;
    }

    m_verifyThread = new QThread(this);
    m_verifyWorkerObj = new AsyncVerifyWorker;
    m_verifyWorkerObj->setItems(items);
    m_verifyWorkerObj->moveToThread(m_verifyThread);

    // Forward progress from worker thread
    QPointer<VersionDownloader> self(this);
    connect(m_verifyWorkerObj, &AsyncVerifyWorker::progressChecked, this,
            [self](int checked, int total) {
                if (!self) return;
                emit self->verifyProgressChanged(checked, total);
            }, Qt::QueuedConnection);

    // Handle cancellation
    connect(m_verifyWorkerObj, &AsyncVerifyWorker::cancelled, this,
            [self](int checked, int total) {
                if (!self) return;
                emit self->verifyProgressChanged(checked, total);
            }, Qt::QueuedConnection);

    // Handle completion
    connect(m_verifyWorkerObj, &AsyncVerifyWorker::finished, this,
            [self](bool allPassed, const QStringList& missedLabels,
                   const QStringList& missedPaths) {
                if (!self) return;
                self->onVerifyFinished(allPassed, missedLabels, missedPaths);
            }, Qt::QueuedConnection);

    // Start worker
    connect(m_verifyThread, &QThread::started,
            m_verifyWorkerObj, &AsyncVerifyWorker::process);
    m_verifyThread->start();
}

// ═══════════════════════════════════════════════════════════
// onVerifyFinished — handle async verify result
// ═══════════════════════════════════════════════════════════

void VersionDownloader::onVerifyFinished(bool allPassed,
                                          const QStringList& missedLabels,
                                          const QStringList& missedPaths)
{
    // Cleanup thread — direct delete is safe because quit() + wait()
    // guarantees the thread event loop has stopped before we proceed.
    if (m_verifyThread) {
        m_verifyThread->quit();
        m_verifyThread->wait(3000);
        delete m_verifyThread;
        m_verifyThread = nullptr;
    }
    if (m_verifyWorkerObj) {
        delete m_verifyWorkerObj;
        m_verifyWorkerObj = nullptr;
    }

    if (m_state == Cancelled) {
        emit downloadFinished(false, tr("下载已取消"));
        return;
    }

    // Restore completedFiles so UI shows 100% after verify
    m_completedFiles.storeRelaxed(m_totalFiles.loadRelaxed());

    if (!allPassed) {
        emit logMessage(QStringLiteral("[盘古] [警告] 完整性检查: %1 个文件缺失").arg(missedLabels.size()));
        for (int i = 0; i < qMin(missedLabels.size(), 10); ++i)
            emit logMessage(QStringLiteral("[盘古]   缺失: %1").arg(missedLabels[i]));
        if (missedLabels.size() > 10)
            emit logMessage(QStringLiteral("[盘古]   ... 共 %1 个").arg(missedLabels.size()));

        emit downloadFailedFiles(missedLabels);

        // ── Mirror fallback: missing files → retry with next mirror ──
        if (m_fallbackIndex + 1 < m_fallbackChain.size()) {
            const auto& next = m_fallbackChain[m_fallbackIndex + 1];
            emit logMessage(QStringLiteral("[盘古] [重试] 完整性校验未通过 (%1 缺失), 切换到 %2 重试...")
                                .arg(missedLabels.size())
                                .arg(next.name));
            retryWithNextMirror(missedPaths);
            return;
        }

        m_state = Failed;
        emit stateChanged();
        emit downloadFinished(false,
            tr("%1 个文件缺失或校验失败").arg(missedLabels.size()));
        return;
    }

    // Final progress emit
    int totalItems = m_totalFiles.loadRelaxed() > 0
                     ? m_totalFiles.loadRelaxed() : m_completedFiles.loadRelaxed();
    emit verifyProgressChanged(totalItems, totalItems);
    // 修复轮跑通：把「修复中」的进度收尾，避免步骤停在 99%
    if (m_fallbackIndex > 0) emit repairProgress(1, 1);

    if (m_downloadFailedCount > 0) {
        emit logMessage(QStringLiteral("[盘古] [警告] %1 个文件下载失败，但已通过完整性校验").arg(m_downloadFailedCount));
    }

    m_state = Done;
    emit stateChanged();
    emit logMessage(QStringLiteral("[盘古] 版本下载完成 %1").arg(m_currentVersionId));
    emit downloadFinished(true, QString());
}

// ═══════════════════════════════════════════════════════════
// Helpers
// ═══════════════════════════════════════════════════════════

bool VersionDownloader::verifySha1(const QString& filePath, const QString& expected)
{
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) return false;

    QCryptographicHash hash(QCryptographicHash::Sha1);
    hash.addData(&f);
    f.close();

    return QString::fromLatin1(hash.result().toHex())
        .compare(expected, Qt::CaseInsensitive) == 0;
}

QString VersionDownloader::formatSize(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024 * 1024)
        return QStringLiteral("%1 KB").arg(bytes / 1024.0, 0, 'f', 1);
    return QStringLiteral("%1 MB").arg(bytes / (1024.0 * 1024.0), 0, 'f', 1);
}

// ═══════════════════════════════════════════════════════════
// AsyncVerifyWorker implementation
// ═══════════════════════════════════════════════════════════

QString VersionDownloader::AsyncVerifyWorker::sha1FileFast(const QString& filePath) {
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha1);
    while (!f.atEnd()) {
        hash.addData(f.read(65536));
    }
    f.close();
    return QString::fromLatin1(hash.result().toHex());
}

void VersionDownloader::AsyncVerifyWorker::process() {
    m_failed = 0;
    m_failedLabels.clear();
    m_failedPaths.clear();

    const int n = m_items.size();
    if (n <= 0) {
        emit finished(true, m_failedLabels, m_failedPaths);
        return;
    }

    // ── 2026-11-19：整文件 SHA1 校验改为多线程 ──
    // 现场：5148 个文件（约 700MB）单线程校验实测 **34.4 秒**
    //（21:00:32.721 → 21:01:07.129）。而同一份数据裸测：
    //   462MB / 5148 个 → 单线程 1.8 秒（253MB/s，每文件 0.42ms）
    // 说明慢的不是 SHA1 也不是磁盘带宽，而是**每个文件约 5ms 的固定延迟**
    //（刚写完的回写压力 / 杀软逐个扫描 / 冷页缓存），单线程把它串行化了。
    // 多线程让这些延迟重叠：N 路并行近似 N 倍，且 SHA1 本身是 CPU 计算，
    // 与 IO 等待天然可以重叠。
    QElapsedTimer total;
    total.start();

    const int nThreads = qBound(1, QThread::idealThreadCount(), 8);
    QVector<QString> badLabels(n);
    QVector<QString> badPaths(n);
    QAtomicInt nextIdx(0);
    QAtomicInt doneCount(0);

    struct VerifyJob : public QRunnable {
        const QVector<VersionDownloader::VerifyItem>* items = nullptr;
        QVector<QString>* badLabels = nullptr;
        QVector<QString>* badPaths = nullptr;
        QAtomicInt* nextIdx = nullptr;
        QAtomicInt* doneCount = nullptr;
        QAtomicInt* cancelled = nullptr;
        int total = 0;

        void run() override {
            for (;;) {
                if (cancelled->loadAcquire()) return;
                const int i = nextIdx->fetchAndAddRelaxed(1);
                if (i >= total) return;
                const auto& item = items->at(i);
                QString label, path;
                const QFileInfo fi(item.fullPath);
                if (!fi.exists() || !fi.isFile()) {
                    label = item.label;
                    path = item.fullPath;
                } else if (fi.size() <= 0
                           || (item.expectedSize > 0 && fi.size() != item.expectedSize)) {
                    // 0 字节 / 大小不符：半截文件不得算通过（sha1 为空时这是唯一判据）
                    label = item.label + QStringLiteral(" (大小)");
                    path = item.fullPath;
                } else if (!item.expectedSha1.isEmpty()) {
                    const QString actual = VersionDownloader::AsyncVerifyWorker::sha1FileFast(item.fullPath);
                    if (actual.compare(item.expectedSha1, Qt::CaseInsensitive) != 0) {
                        label = item.label + QStringLiteral(" (SHA1)");
                        path = item.fullPath;
                    }
                }
                if (!label.isEmpty()) {
                    // 每个下标只被一个线程写，无需加锁
                    (*badLabels)[i] = label;
                    (*badPaths)[i] = path;
                }
                doneCount->fetchAndAddRelaxed(1);
            }
        }
    };

    {
        QThreadPool pool;
        pool.setMaxThreadCount(nThreads);
        for (int t = 0; t < nThreads; ++t) {
            auto* job = new VerifyJob;
            job->items = &m_items;
            job->badLabels = &badLabels;
            job->badPaths = &badPaths;
            job->nextIdx = &nextIdx;
            job->doneCount = &doneCount;
            job->cancelled = &m_cancelled;
            job->total = n;
            pool.start(job);
        }
        // 主循环只负责报进度（每 100ms 一次），不参与校验本身
        while (!pool.waitForDone(100)) {
            // 2026-11-20：进度封顶 99%。100% 只在 finished 到来时由步骤态给出。
            // 旧实现直接报 n/n：用户看到「校验游戏文件 100%」却还在转圈（步骤要等
            // finished 才标绿），反直觉。现在最多 99%，跳绿那一刻才是真 100%。
            const int shown = qMin(doneCount.loadRelaxed(), n > 0 ? n - 1 : 0);
            emit progressChecked(shown, n);
            if (m_cancelled.loadAcquire()) break;
        }
        pool.waitForDone();
    }

    if (m_cancelled.loadAcquire()) {
        emit cancelled(doneCount.loadRelaxed(), n);
        emit finished(false, m_failedLabels, m_failedPaths);
        return;
    }

    for (int i = 0; i < n; ++i) {
        if (!badLabels[i].isEmpty()) {
            m_failed++;
            m_failedLabels.append(badLabels[i]);
            m_failedPaths.append(badPaths[i]);
        }
    }
    // 同上：不在这里报 100%，避免「100% 还转圈」
    emit progressChecked(n > 0 ? n - 1 : 0, n);
    qCInfo(logDownload) << QStringLiteral("[校验] %1 个文件 %2 线程耗时 %3ms，失败 %4")
                               .arg(n).arg(nThreads).arg(total.elapsed()).arg(m_failed);

    emit finished(m_failed == 0, m_failedLabels, m_failedPaths);
}

} // namespace ShadowLauncher
 
