// SPDX-License-Identifier: AGPL-3.0-or-later

// Copyright (C) 2025-2026 影 / Shadow / xiaole1173

// Shadow Launcher — VersionBackend

// QML-facing backend for version list, installation, and lifecycle management.

// Bridges VersionManager (fetch/cache) and VersionDownloader (install pipeline).



#include "version_backend.h"

#include <QtConcurrent>
#include <QThreadPool>

#include "../core/step_keys.h"
#include "../core/source_policy.h"
#include "../core/cleanup_guard.h"
#include "../core/loader_plan.h"
#include "../core/loader_events.h"
#include "../utils/hash_utils.h"

#include "shadow_backend.h"
#include "settings_backend.h"   // attachJavaFinder 要 SettingsBackend 的完整定义
#include <QCoreApplication>

#include "userdata_backend.h"

#include "../utils/logger.h"
#include "../utils/temp_tracker.h"

#include "../core/version_manager.h"

#include "../core/version_downloader.h"

#include "../core/version_isolation.h"

#include "../core/mod_loader_installer.h"

#include "../core/step_pipeline.h"

#include "../core/mc_language.h"



#include <QDir>
#include <QDirIterator>
#include <QStandardPaths>
#include <QNetworkProxy>
#include <QNetworkProxyFactory>
#include <QFileInfo>

#include <QDateTime>

#include <QUuid>

#include <QJsonDocument>

#include <QJsonObject>

#include <QJsonArray>

#include <QNetworkAccessManager>

#include <QTimer>

#include <QNetworkReply>

#include <QNetworkRequest>

#include <QtCore/private/qzipreader_p.h>

#include <QtCore/private/qzipwriter_p.h>

#include <QUrl>

#include <QCryptographicHash>

#include <QJsonDocument>

#include <QJsonArray>

#include <QSet>

#include <QMutex>

#include <QMutexLocker>

#include <QSharedPointer>

#include <QDebug>



// Tracing tag

#define LOG_CARDS() if(qEnvironmentVariableIsSet("SHADOW_DEBUG_CARDS")) qDebug() << "[CARDS]"

#ifdef Q_OS_WIN

#include <QClipboard>

#include <QApplication>

#ifndef NOMINMAX

#define NOMINMAX

#endif

#include <windows.h>

#endif



// 版本目录条目是否应跳过：junction/符号链接（Qt 的 isSymLink() 在 Windows 对
// junction(mount point) 返回 false，需直接查 reparse point——2026-08-19 实测）
static bool isVersionEntryLink(const QFileInfo& fi)
{
#ifdef Q_OS_WIN
    const QString p = fi.absoluteFilePath();
    const DWORD attr = GetFileAttributesW(reinterpret_cast<LPCWSTR>(p.utf16()));
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return true;
    return false;
#else
    return fi.isSymLink();
#endif
}



namespace ShadowLauncher {



// ============================================================

// Construction / Destruction

// ============================================================



VersionBackend::VersionBackend(QObject* parent)

    : QObject(parent)

{

    qCInfo(logVersion) << QStringLiteral("版本后端已初始化");



    m_installCardsModel = new InstallCardModel(this);

    // ── 2026-08-15：速度"抓取式"改造 ──
    // QML 每 200ms 轮询 cardData() 时，现场读实时会话状态聚合速度
    // （MC 引擎 EMA + loader mlSpeed + Fabric API），速度不再依赖
    // byteProgress→throttle→updateCardFromSession 回调刷新链。
    // 聚合条件与 updateCardFromSession 合并分支严格一致。
    m_installCardsModel->setLiveSpeedProvider([this](int row) -> qint64 {
        const InstallCard* c = m_installCardsModel->cardAt(row);
        if (!c) return 0;
        // 整合包任务卡片（iid == m_modpackCardId）：走 taskCardToInstallCard
        // 通道自己的聚合（含 mlPending/ctx 门控），不做现场覆盖
        if (!m_modpackCardId.isEmpty() && c->iid == m_modpackCardId)
            return c->speed;
        auto* ds = dlSession(c->iid);
        if (!ds) return c->speed;
        if (ds->isMerged()) {
            qint64 s = 0;
            if (m_dlStates.contains(ds->mcVersion) && !ds->mcDownloadDone)
                s += m_dlStates[ds->mcVersion].speed;
            if (ds->loaderDownloadActive && ds->mlSpeed > 0)
                s += ds->mlSpeed;
            if (ds->fabricApiPending && ds->fabSpeed > 0)
                s += ds->fabSpeed;
            return s;
        }
        if (m_dlStates.contains(c->iid))
            return m_dlStates[c->iid].speed;
        return c->speed;
    });








    // Throttle incremental card updates (100ms — avoid UI freeze from rapid progress signals)
    m_cardUpdateThrottle.setSingleShot(false);
    m_cardUpdateThrottle.setInterval(200);
    connect(&m_cardUpdateThrottle, &QTimer::timeout, this, [this]() {
        for (const auto& id : m_pendingCardUpdates)
            updateCardFromSession(id);  // 全量（内部已优化：steps 未变时仅发射 progress+speed）
        m_pendingCardUpdates.clear();
        m_cardUpdateThrottle.stop();
    });


    // ── VersionManager: fetch + cache version manifest ──

    m_versionMgr = new VersionManager(this);
    // 版本清单跟随「版本列表源」（listSource），不再跟着「文件下载源」——
    // 之前 listSource 完全没人读，用户在设置里改它毫无效果（契约 §11 审计结论）。
    m_versionMgr->setPreferOfficial(listPreferOfficial());

    

    // Manifest ready → populate m_versionIds → notify QML

    connect(m_versionMgr, &VersionManager::versionsReady, this,

            [this](const QVector<McVersion>& versions) {

                m_versionIds.clear();

                for (const auto& v : versions) {

                    m_versionIds.append(v.id);

                }

                emit logMessage(

                    tr("版本列表已加载 (%1 个版本)")

                        .arg(m_versionIds.size()));

                emit versionListReady();
                emit versionRefreshFinished(true, QString(), m_versionIds.size());

            });



    // Manifest fetch error

    connect(m_versionMgr, &VersionManager::fetchError, this,

            [this](const QString& err) {

                emit logMessage(

                    tr("获取版本列表失败: %1").arg(err));
                emit versionRefreshFinished(false, err, 0);

            });



    // ModLoaderInstaller init

    // ModLoaderInstaller instances are created per-task via createLoaderInstaller()

    // Defer initial fetch until setGameDir() sets m_dataDir

    // (refreshVersionList needs data dir for cache, refreshInstalled needs game dir)

    m_initialFetchDone = false;



    // ── Auto-repair: 下载失败后分两阶段修复 ──

    // 阶段1：verifyVersion 找出损坏文件 → 阶段2：repairVersion 修复

    connect(this, &VersionBackend::verifyFinished, this, [this](bool allPassed) {

        if (m_autoRepairVersionId.isEmpty())

            return;

        if (!m_autoRepairVerifyDone) {

            // 阶段1：verify 完成

            m_autoRepairVerifyDone = true;

            if (allPassed) {

                // 没坏文件，直接成功

                // 先取值再清：以前先 clear 后读，ver 恒为空串，
                // driveMergedAfterRepair("") 匹配不到任何 ctx → merged 安装停在半装态（挂死）。
                QString ver = m_autoRepairVersionId;
                m_autoRepairVersionId.clear();
                qCInfo(logVersion) << QStringLiteral("自动修复无需修复 版本=%1").arg(ver);

                bool hadMerged = false;
                for (auto it = m_mergedContexts.constBegin(); it != m_mergedContexts.constEnd(); ++it)
                    if (it.value() && it.value()->mcVersion == ver && !it.value()->mcDownloadDone) { hadMerged = true; break; }
                driveMergedAfterRepair(ver);   // merged：驱动继续（loader 流程）
                if (!hadMerged) emit installFinished(true);

            } else if (!m_failedPathsCache.isEmpty()) {

                // 有损坏文件，进入阶段2：实际修复

                qCInfo(logVersion) << QStringLiteral("自动修复开始下载修复 版本=%1").arg(m_autoRepairVersionId);

                repairVersion(m_autoRepairVersionId);

                // 等 repairVersion 完成后再发射 verifyFinished

            } else {

                QString ver = m_autoRepairVersionId;
                m_autoRepairVersionId.clear();
                qCInfo(logVersion) << QStringLiteral("自动修复verify失败但缓存为空 版本=%1").arg(ver);

                for (auto it = m_mergedContexts.begin(); it != m_mergedContexts.end(); ++it) {
                    auto* ctx = it.value();
                    if (ctx->mcVersion == ver && !ctx->mcDownloadDone) {
                        ctx->failed = true;
                        ctx->mcDownloadDone = true;
                        finishInstall(ctx->installId);   // 失败收尾（不卡死）
                    }
                }
                emit installFinished(false);

            }

        } else {

            // 阶段2：repairVersion 完成

            QString ver = m_autoRepairVersionId;

            m_autoRepairVersionId.clear();

            qCInfo(logVersion) << QStringLiteral("自动修复%1 版本=%2").arg(allPassed ? QStringLiteral("成功") : QStringLiteral("失败"), ver);

                bool hadMerged = false;
                for (auto it = m_mergedContexts.constBegin(); it != m_mergedContexts.constEnd(); ++it)
                    if (it.value() && it.value()->mcVersion == ver && !it.value()->mcDownloadDone) { hadMerged = true; break; }
                if (allPassed)
                    driveMergedAfterRepair(ver);   // merged：修复成功 → 驱动继续
                else {
                    // 修复仍失败：merged 失败收尾（不卡死）
                    for (auto it = m_mergedContexts.begin(); it != m_mergedContexts.end(); ++it) {
                        auto* ctx = it.value();
                        if (ctx->mcVersion == ver && !ctx->mcDownloadDone) {
                            ctx->failed = true;
                            ctx->mcDownloadDone = true;
                            finishInstall(ctx->installId);
                        }
                    }
                }
            if (!hadMerged) emit installFinished(allPassed);

        }

    });

}



VersionBackend::~VersionBackend()
{
    if (m_verifyWorker) m_verifyWorker->cancel();
    if (m_verifyThread) m_verifyThread->quit();
}



// ============================================================

// Slots — version selection

// ============================================================



void VersionBackend::setGameDir(const QString& dir)

{

    if (m_gameDir != dir) {

        m_gameDir = dir;

        // 版本清单缓存的落点 = 应用数据目录（与 AppBackend::dataDir() 同一套规则）。
        // 旧实现是 dir + "/.."（游戏目录的上级）：游戏目录指到 D:\Minecraft\.minecraft 时，
        // 清单缓存被写成 D:\Minecraft\versions.json —— 落在游戏目录之外、会随游戏目录一起
        // 被导出/迁走；游戏目录只读（如装在 Program Files）时写入静默失败，缓存形同虚设。
        const QString manifestDataDir =
            QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
            + QStringLiteral("/shadow");
        QDir().mkpath(manifestDataDir);
        m_versionMgr->setDataDir(manifestDataDir);

        m_versionMgr->setGameDir(dir);

        // Defer disk I/O to event loop — avoid blocking construction

        QTimer::singleShot(0, this, [this]() {

            refreshInstalled();

            // Initial version list fetch: now that data dir is set, cache works

            if (!m_initialFetchDone) {

                m_initialFetchDone = true;

                refreshVersionList();

            }

        });

    }

}



void VersionBackend::setSelectedVersion(const QString& versionId)

{

    if (m_selectedVersion != versionId) {

        m_selectedVersion = versionId;

        emit selectedVersionChanged();

        prefetchVersionJson(versionId);  // background prefetch for install latency

    }

}

bool VersionBackend::ensureSelectedVersionValid()

{

    const QString cur = m_selectedVersion;

    if (!cur.isEmpty() && m_installedIds.contains(cur))

        return false;   // 当前选中有效

    // 自愈：选第一个已安装版本；无已安装版本则清空

    const QString fallback = m_installedIds.isEmpty() ? QString() : m_installedIds.first();

    if (fallback == cur)

        return false;

    setSelectedVersion(fallback);

    qCInfo(logMod) << QStringLiteral("[版本] 选中版本自愈: %1 → %2")

                          .arg(cur.isEmpty() ? QStringLiteral("(空)") : cur,
                               fallback.isEmpty() ? QStringLiteral("(空)") : fallback);

    return true;

}



// ============================================================

// Slots — version list

// ============================================================



QVariantList VersionBackend::versionInfoList() const

{

    QVariantList list;

    QVector<McVersion> versions = m_versionMgr->cachedVersions();

    for (const auto& v : versions) {

        QVariantMap m;

        m[QStringLiteral("id")] = v.id;

        m[QStringLiteral("type")] = v.type;

        // 发布日期：列表页要显示，避免 QML 再逐版本拉 meta
        if (v.releaseTime.isValid()) {
            m[QStringLiteral("releaseTime")] = v.releaseTime.toUTC().toString(Qt::ISODate);
            m[QStringLiteral("date")] = v.releaseTime.toLocalTime().date().toString(QStringLiteral("yyyy-MM-dd"));
        } else {
            m[QStringLiteral("releaseTime")] = QString();
            m[QStringLiteral("date")] = QString();
        }

        list.append(m);

    }

    return list;

}



QVector<McVersion> VersionBackend::cachedMcVersions() const

{

    return m_versionMgr->cachedVersions();

}



void VersionBackend::refreshVersionList()

{

    qCInfo(logVersion) << QStringLiteral("开始刷新版本列表");

    emit logMessage(tr("正在获取版本列表..."));

    // SET-04：主源策略每次刷新都重新读一次设置。旧实现只在构造时 setPreferOfficial 一次，
    // 改「版本列表源」后必须重启启动器才生效（设置页也没有任何"重启生效"的提示）。
    // 这里即时同步，UI 改完点刷新即可看到主源变化。
    m_versionMgr->setPreferOfficial(listPreferOfficial());

    // Re-scan local versions directory so installed status reflects reality

    // (user may have manually deleted version folders)

    refreshInstalled();

    m_versionMgr->fetchVersions();

}



void VersionBackend::refreshInstalled()

{

    // ── 异步刷新：扫盘在 worker 线程，避免点击/改名等高频调用阻塞主线程 UI ──
    if (m_refreshInstalledBusy)
        return;
    m_refreshInstalledBusy = true;

    const QString gameDir = m_gameDir;
    // 扫描开始时的选中项：删除路径的顺序是「先 refreshInstalled()（异步扫盘）→ 紧接着清空
    // selectedVersion」，等扫描落地时已经看不到"被删掉的那个 id"，只能靠这份快照判断
    // "原来选中的版本在这次扫描后消失了"。
    const QString selectedAtStart = m_selectedVersion;
    QtConcurrent::run([this, gameDir, selectedAtStart]() {
        // 纯读扫描（线程安全）：遍历 versions 目录，fast path 只 stat jar/json
        QStringList found;
        if (!gameDir.isEmpty()) {
            const QString versionsDir = gameDir + QStringLiteral("/versions");
            QDir dir(versionsDir);
            if (dir.exists()) {
                // 跳过 symlink/junction（如 pre-1.6 APPDATA 辅助 junction versions/.minecraft），
                // 否则会被误识别为独立版本条目（2026-08-19 用户报告）
                const QFileInfoList subInfo = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
                for (const QFileInfo& subFi : subInfo) {
                    if (isVersionEntryLink(subFi)) continue;
                    const QString subDir = subFi.fileName();
                    const QString verPath = versionsDir + QStringLiteral("/") + subDir;
                    const QString fastJar = verPath + QStringLiteral("/") + subDir + QStringLiteral(".jar");
                    const QString fastJson = verPath + QStringLiteral("/") + subDir + QStringLiteral(".json");
                    if (QFileInfo::exists(fastJar) || QFileInfo::exists(fastJson)) {
                        found.append(subDir);
                        continue;
                    }
                    if (!findVersionJson(verPath, subDir).isEmpty())
                        found.append(subDir);
                }
            }
        }

        QMetaObject::invokeMethod(this, [this, found, selectedAtStart]() {
            m_installedIds = found;
            m_refreshInstalledBusy = false;
            // 原本选中的版本在本次扫描后不存在了（删除 / 目录被手动删掉）→ 自愈到第一个可用版本。
            // 不自愈就会停在"selectedVersion 为空"：版本列表页仍把首行画成选中态
            // （VersionPage.sel 的兜底），点「启动」却拿空 id 去解析版本 → 启动失败。
            if (!selectedAtStart.isEmpty()
                && (m_selectedVersion.isEmpty() || !m_installedIds.contains(m_selectedVersion)))
                ensureSelectedVersionValid();
            emit installedVersionsChanged();
        });
    });

}



// ============================================================

// Slots — install lifecycle

// ============================================================



void VersionBackend::installVersion(const QString& versionId)

{

    // ── 清理上次取消残留 ──
    // 版本 JSON 下载阶段取消时下载器未创建，onVersionDownloadFinished 不会触发
    // → m_activeIds/m_userCancelledIds 残留 → 重新下载被 contains 检查卡死。
    // 仅清理「activeIds 有但下载器/队列都没有」的真残留，不误伤正在下载的任务。
    if (m_activeIds.contains(versionId) && !m_downloaders.contains(versionId)
        && !m_installQueue.contains(versionId)) {
        m_activeIds.removeOne(versionId);
        if (m_activeCount > 0) m_activeCount--;
    }
    m_userCancelledIds.remove(versionId);

    // ── Check if already active ──

    if (m_activeIds.contains(versionId)) {

        emit logMessage(tr("[警告] %1 正在下载中").arg(versionId));

        return;

    }



    // ── Check queue for duplicates ──

    for (const auto& entry : m_installQueue) {

        if (entry == versionId) {

            emit logMessage(tr("[等待] %1 已在下载队列中").arg(versionId));

            return;

        }

    }



    // ── Full: reject instead of queuing ──

    if (m_activeCount >= MAX_CONCURRENT) {

        qCDebug(logLaunch) << "[DOWNLOAD] rejected=" << versionId << "active=" << m_activeCount;

        emit downloadQueueFull(versionId);
        failMergedContextsForMc(versionId, tr("下载队列已满（%1 个任务进行中），无法开始安装").arg(MAX_CONCURRENT));

        return;

    }



    qCDebug(logLaunch) << "[DOWNLOAD] starting=" << versionId << "active=" << m_activeCount << "/" << MAX_CONCURRENT;



    // ── Check for resume checkpoint files in version dir ──

    const QString versionDir = m_versionMgr->gameDir()

                               + QStringLiteral("/versions/")

                               + versionId;

    // 登记"本次安装新建了版本目录"：取消清理（cleanupCanceledVersion）只允许删这类目录，
    // 用户已有的版本目录一律不动（2026-11-25 数据丢失事故的根因就是没有这层区分）。
    if (!QDir(versionDir).exists())
        m_installCreatedDirs.insert(QDir::cleanPath(versionDir));

    const QString progressMarker = versionDir

                                   + QStringLiteral("/.download_progress.json");

    if (QFileInfo::exists(progressMarker)) {

        emit logMessage(tr("[下载] 发现断点续传文件: %1").arg(versionId));

    }



    // Check for individual chunk .checkpoint.json files

    QDir vDir(versionDir);

    const QStringList checkpointFiles = vDir.entryList(

        {QStringLiteral("*.checkpoint.json")},

        QDir::Files | QDir::NoDotAndDotDot);

    if (!checkpointFiles.isEmpty()) {

        emit logMessage(tr("[下载] 发现 %1 个断点续传块文件")

                            .arg(checkpointFiles.size()));

    }



    // ── Resolve mirror（按全局源策略：官方源优先时选 Mojang，否则 BMCLAPI 加速）──
    // 修复：此前无条件 bmclapi() → collectTasks 的 primaryUrl/源数组永远 BMCLAPI 在前，
    // "尽量使用官方源"配置在下载调度层完全失效（日志"调度首源"永久固定镜像）。
    MirrorSource mirror = downloadPreferOfficial()
        ? MirrorSource::mojang()
        : MirrorSource::bmclapi();


    // ── Find version metadata in cached list ──

    QVector<McVersion> versions = m_versionMgr->cachedVersions();

    McVersion targetVersion;

    bool found = false;

    for (const auto& v : versions) {

        if (v.id == versionId) {

            targetVersion = v;

            found = true;

            break;

        }

    }



    if (!found) {

        emit logMessage(

            tr("未找到版本: %1").arg(versionId));

        failMergedContextsForMc(versionId, tr("未找到版本 %1（版本列表可能尚未加载或该版本已下架）").arg(versionId));
        return;

    }



    // ── Set installing state BEFORE async version JSON fetch ──

    // Critical: the UI must react immediately on click, not wait 500ms+ network RTT

    m_activeCount++;

    m_activeIds.append(versionId);

    setInstallPhase(tr("正在获取 %1 版本信息...").arg(versionId));

    setInstalling(true);

    emit logMessage(tr("正在获取 %1 版本信息...").arg(versionId));

    // Sync pure-MC card phase so it shows progress (not stuck at "处理本地文件")

    m_dlStates[versionId].phase = tr("正在获取 %1 版本信息...").arg(versionId);
    // Reset per-file dedup set for a fresh download
    m_dlStates[versionId].catBytesCountedPaths.clear();


    // ── Build step pipeline for pure MC download (skipped if part of merged install) ──
    {
        // ── 2026-11-19 修「下载卡片异常丢失」──
        // 旧逻辑：只要 m_downloadSessions 里存在一个 mcVersion 相同的合并会话，就认为
        // 「本次是整合包的 MC 部分」，于是跳过建卡片。
        // 但**已结束的**整合包会话不会被清出这张表（它只在下一次 dismissCard 时才清），
        // 所以紧接着安装同版本原版 MC 时（整合包基础版本恰好也是 26.2），
        // 新任务被误判成合并子任务 → 卡片从不创建；下载器本身照跑，用户看到的就是
        // 「下载在正常进行，卡片却不见了」。
        // 只有**仍在进行中**的合并会话才配当当前这次安装的父任务。
        bool isMergedMc = false;
        for (auto mit = m_downloadSessions.constBegin(); mit != m_downloadSessions.constEnd(); ++mit) {
            auto* mds = mit.value();
            if (!mds || !mds->isMerged() || mds->mcVersion != versionId) continue;
            if (mds->isFailed() || mds->mcDownloadDone || mds->totalProgress() >= 0.999) continue;
            isMergedMc = true;
            break;
        }
        if (!isMergedMc) {
            auto* ds = ensureSession(versionId);
            if (ds) {
                // 同名会话可能是上一次安装（或整合包 MC 部分）遗留的已完成会话。
                // 直接复用会让新卡片一出生就是 100%，被进度页当成终态收起 →
                // 同样是「下载在跑、卡片不见」。新装必须从干净状态开始。
                if (ds->mcDownloadDone || ds->isFailed() || ds->totalProgress() >= 0.999) {
                    ds->reset();
                }
                // 整合包任务底层 MC 会话：绝不作为独立版本卡片展示
                if (isModpackSessionSuppressed(versionId)) {
                    ds->suppressStandaloneCard = true;
                    ds->modpackCardOwner = m_modpackCardId;
                }
                {
                    const auto plan = ShadowLauncher::LoaderPlan::make(QStringLiteral("vanilla"));
                    rebuildStepsByKeys(versionId, plan.keys, plan.weights, plan.shows);
                }
                // Show card immediately — don't wait for first HTTP byte (progressUpdated signal)
                updateCardFromSession(versionId, versionId, QStringLiteral("version"));
            }
        }
    }

    qCDebug(logLaunch) << "[DOWNLOAD] state-set=" << versionId

                        << "active=" << m_activeCount << "/" << MAX_CONCURRENT;



    // ── Fetch version JSON — try local cache first ──

    const QString cachedJsonPath = m_gameDir

        + QStringLiteral("/versions/") + versionId

        + QStringLiteral("/") + versionId + QStringLiteral(".json");

    QFile cachedFile(cachedJsonPath);

    QByteArray cachedData;

    if (cachedFile.exists() && cachedFile.open(QIODevice::ReadOnly)) {

        cachedData = cachedFile.readAll();

        cachedFile.close();

    }



    // ── Race: fetch from BMCLAPI + two Mojang CDN endpoints simultaneously ──

    struct RaceCtx {

        QMutex mtx;

        bool hasWinner = false;

        bool bmclapiDone  = false;

        bool mojangDone   = false;

        bool launchermetaDone = false;
        int roundId = 0;   // 当前竞速轮次（多层重试轮次隔离）

    };

    auto raceCtx = QSharedPointer<RaceCtx>::create();



    // ── Common post-fetch processing (parse JSON → create downloader) ──

    auto processVersionJson = [this, versionId, mirror, targetVersion]

        (const QByteArray& jsonData, const QString& sourceName) {

            qCInfo(logVersion) << QStringLiteral("版本JSON获取成功 源=%1").arg(sourceName);

            emit logMessage(QStringLiteral("[版本] 版本JSON获取成功 %1 %2").arg(sourceName, versionId));



            QJsonParseError parseErr;

            QJsonDocument doc = QJsonDocument::fromJson(jsonData, &parseErr);



            if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {

                emit logMessage(

                    tr("版本信息格式错误: %1").arg(parseErr.errorString()));

                cancelActiveDownload(versionId);

                return;

            }



            QJsonObject versionJson = doc.object();

            // ── Check if this MC version was cancelled (async JSON fetch completed after cancel) ──
            if (m_userCancelledIds.contains(versionId)) {
                qCInfo(logVersion).noquote() << "[cancel] version" << versionId << "was cancelled, aborting downloader creation";
                cancelActiveDownload(versionId);
                return;
            }

            // ── Notify that MC version JSON is ready ──

            emit mcJsonReady(versionId);



            // ── Cancel any existing downloader ──
            // take() prevents re-entrancy; let natural signal chain handle cleanup.
            if (m_downloaders.contains(versionId)) {

                auto* oldDl = m_downloaders.take(versionId);

                oldDl->cancel();

            }



            // ── Create & configure downloader ──

            auto* downloader = new VersionDownloader(this);

            downloader->setMirror(mirror);

            // ── If this MC download is for a merged install, redirect to temp dir ──
            QString mcDir = m_versionMgr->gameDir();
            for (auto cIt = m_mergedContexts.constBegin(); cIt != m_mergedContexts.constEnd(); ++cIt) {
                auto* cctx = cIt.value();
                // 只重定向给「确实在等这次 MC 下载」的合并会话。旧实现只看 mcVersion：
                // 残留的失败会话，或 MC 已下完但加载器还在装的会话，都会把**纯原版安装**
                // 的下载吸进 tempDir；完成后纯原版分支认领不了（ctx->mcDownloadDone 已真）
                // 却照样发 installComplete → gameDir 下根本没有核心 jar，tempDir 随后被删。
                if (cctx && cctx->mcVersion == versionId && !cctx->mcDownloadDone
                    && !cctx->failed && !cctx->installFailed && !cctx->tempDir.isEmpty()) {
                    mcDir = cctx->tempDir;
                    qDebug() << "[install] Merged MC download redirected to temp:" << mcDir;
                    break;
                }
            }
            downloader->setMinecraftDir(mcDir);

            // For merged installs (mcDir is a tempDir), set the real gameDir
            // as cache fallback so already-downloaded files are reused.
            downloader->setCacheFallbackDir(m_versionMgr->gameDir());
            // 跨版本/跨游戏目录的共享 SHA-1 内容缓存（应用数据目录，与游戏目录解耦）。
            // 参考 HMCL Common Cache：清空/切换游戏文件夹后，同哈希资源仍可直接复用。
            downloader->setContentCacheDir(
                QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                + QStringLiteral("/shadow/cache/mc/SHA-1"));


            // Sync download settings from parent ShadowBackend

            auto* sb = qobject_cast<ShadowBackend*>(parent());

            if (sb) {

                DownloadConfig cfg;

                cfg.fileSource = static_cast<DownloadSourcePolicy>(sb->fileDownloadSource());

                cfg.listSource = static_cast<DownloadSourcePolicy>(sb->listDownloadSource());

                cfg.maxWorkers = sb->maxDownloadThreads();

                cfg.speedLimitMB = sb->downloadSpeedLimitMB();

                downloader->setDownloadConfig(cfg);

            }





            // ── Connect downloader signals ──

            connect(downloader,

                    &VersionDownloader::progressChanged, this,

                    [this, versionId, downloader](int cf, int tf, qint64 db, qint64 tb) {

                        // Set per-category totals (update when downloader discovers more files).

                        // The downloader may discover additional files after initial task planning

                        // (especially for assets/indices), so totals can grow over time.

                        auto& st = m_dlStates[versionId];

                        for (int ci = 0; ci < 3; ci++) {

                            qint64 ct = downloader->categoryTotalBytes(ci);

                            if (ct > st.catBytesTotal[ci])

                                st.catBytesTotal[ci] = ct;

                        }

                        bool firstPulse = (st.bytesDl == 0 && db > 0);

                        if (firstPulse) {
                            // Activate steps 1-2 immediately so they show as downloading
                            // (even at 0% — avoids gray/pending while waiting for first file of each category)
                            // Pure MC version
                            auto* pureDs = dlSession(versionId);
                            if (pureDs && !pureDs->isMerged() && pureDs->steps.size() >= 3) {
                                updateStep(versionId, 1, QStringLiteral("active"), 0, 0, 0);
                                updateStep(versionId, 2, QStringLiteral("active"), 0, 0, 0);
                            }
                        }

                        // Also inject into session for merged install mod_loader card

                        for (auto sit = m_downloadSessions.begin(); sit != m_downloadSessions.end(); ++sit) {

                            auto* d = dlSession(sit.key());

                            if (d && d->isMerged() && d->mcVersion == versionId) {

                                // Update step totals when downloader discovers more files

                                for (int ci = 0; ci < 3; ci++) {

                                    qint64 ct = downloader->categoryTotalBytes(ci);

                                    if (ct > d->mcStepTotal[ci])

                                        d->mcStepTotal[ci] = ct;

                                }

                                if (firstPulse) {

                                    updateStep(sit.key(), 1, QStringLiteral("active"), 0, 0, 0);

                                    updateStep(sit.key(), 2, QStringLiteral("active"), 0, 0, 0);

                                }

                                break;

                            }

                        }

                        updateDownloadProgress(versionId, cf, tf, db, tb);

                    });



            connect(downloader,

                    &VersionDownloader::fileProgress, this,

                    [this, versionId](const QString& url,

                           const QString& fileName,

                           qint64 received,

                           qint64 total,

                           const QString& savePath) {

                        updateDownloadFile(versionId, url, fileName, received, total, savePath);

                    });



            // ── 2026-11-20：修复阶段的进度 ──
            // 校验判坏后（镜像回退重下）原本步骤冻结在 99% 长达 105 秒（实测
            // 10:52:24→10:54:11），用户以为卡死。这里把修复进度投到同一步骤上：
            // 先把步骤退回 pending（updateStep 对 active 的百分比有防回退契约，
            // 不回退就永远显示 99%），再用 done/total 推进到 99 封顶。
            connect(downloader, &VersionDownloader::repairProgress, this,
                    [this, versionId](int done, int total) {
                if (total <= 0) return;
                int verifyIdx = -1;
                auto* d = dlSession(versionId);
                if (d && d->isMerged()) {
                    for (auto sit = m_downloadSessions.begin(); sit != m_downloadSessions.end(); ++sit) {
                        auto* dm = dlSession(sit.key());
                        if (dm && dm->isMerged() && dm->mcVersion == versionId) {
                            verifyIdx = stepIndexByKey(sit.key(), StepKeys::baseVerify());
                            if (verifyIdx >= 0) {
                                if (done <= 0) updateStep(sit.key(), verifyIdx, QStringLiteral("pending"), 0);
                                updateStep(sit.key(), verifyIdx, QStringLiteral("active"),
                                           qMin(99, done * 99 / qMax(1, total)));
                            }
                            break;
                        }
                    }
                    return;
                }
                if (!d || d->isMerged() || d->steps.size() < 4) return;
                verifyIdx = 3;
                if (done <= 0) updateStep(versionId, verifyIdx, QStringLiteral("pending"), 0);
                updateStep(versionId, verifyIdx, QStringLiteral("active"),
                           qMin(99, done * 99 / qMax(1, total)));
                qCInfo(logVersion) << QStringLiteral("[校验] 修复进度 %1/%2 版本=%3")
                                          .arg(done).arg(total).arg(versionId);
            });

            connect(downloader,

                    &VersionDownloader::verifyProgressChanged, this,

                    [this, versionId](int checked, int total) {

                        // Update per-download state

                        auto& st = m_dlStates[versionId];

                        st.phase = tr("校验中...");

                        st.verifyChecked = checked;

                        st.verifyTotal = total;

                        st.speed = 0;  // No download speed during verify

                        st.downloadsDone = true;  // sticky: downloads are complete

                        // ── Activate MC verify step for merged installs ──

                        for (auto sit = m_downloadSessions.begin(); sit != m_downloadSessions.end(); ++sit) {

                            auto* d = dlSession(sit.key());

                            if (d && d->isMerged() && d->mcVersion == versionId) {

                                // MC download is done — mark steps 0-2 as completed

                                for (int i = 0; i < 3 && i < d->steps.size(); i++) {

                                    updateStep(sit.key(), i, QStringLiteral("completed"), 100);

                                }

                                // 验证步骤"已启动"日志只打一次（verify 进度回调每次都会进这里）

                                if (!st.verifyStartLogged) {

                                    st.verifyStartLogged = true;

                                    qCInfo(logVersion) << QStringLiteral("MC下载完成 验证步骤已启动");

                                }

                                // Show MC verify step (按 key 找，不再假设 index 3)

                                int verifyIdx = stepIndexByKey(sit.key(), StepKeys::baseVerify());

                                if (verifyIdx >= 0 && verifyIdx < d->steps.size()) {

                                    showStep(sit.key(), verifyIdx);

                                    int pct = total > 0 ? (checked * 100 / total) : 0;

                                    updateStep(sit.key(), verifyIdx, QStringLiteral("active"), pct, checked, total);

                                }

                                break;

                            }

                        }

                        // ── Pure MC: route verify progress into ds->steps ──

                        auto* pureVerifyDs = dlSession(versionId);

                        if (pureVerifyDs && !pureVerifyDs->isMerged() && pureVerifyDs->steps.size() >= 4) {

                            // Mark download steps (0-2) as completed

                            for (int i = 0; i < 3 && i < pureVerifyDs->steps.size(); i++) {

                                updateStep(versionId, i, QStringLiteral("completed"), 100);

                            }

                            // Show and update verify step (index 3)

                            int verifyIdx = 3;

                            if (verifyIdx < pureVerifyDs->steps.size()) {

                                showStep(versionId, verifyIdx);

                                int pct = total > 0 ? (checked * 100 / total) : 0;

                                updateStep(versionId, verifyIdx, QStringLiteral("active"), pct, checked, total);

                            }

                            if (!st.verifyStartLogged) {

                                st.verifyStartLogged = true;

                                qCInfo(logVersion) << QStringLiteral("纯MC下载 验证步骤已启动 版本=%1").arg(versionId);

                            }

                        }

                        // 验证步骤"已完成"日志只打一次

                        if (total > 0 && checked >= total && !st.verifyDoneLogged) {

                            st.verifyDoneLogged = true;

                            qCInfo(logVersion) << QStringLiteral("MC下载完成 验证步骤已完成 版本=%1").arg(versionId);

                        }

                        // Sync primary progress for the download page indicator

                        // (cards already updated via showStep/updateStep → updateCardFromSession above)

                        syncPrimaryProgress();

                    });



            connect(downloader,

                    &VersionDownloader::logMessage, this,

                    &VersionBackend::onVersionDownloadLog);



            connect(downloader,

                    &VersionDownloader::downloadFinished, this,

                    &VersionBackend::onVersionDownloadFinished);



            // ── Create download progress marker for resume detection ──

            const QString markerPath = m_versionMgr->gameDir()

                + QStringLiteral("/versions/") + versionId

                + QStringLiteral("/.download_progress.json");

            QDir().mkpath(QFileInfo(markerPath).absolutePath());

            {

                QFile marker(markerPath);

                if (marker.open(QIODevice::WriteOnly)) {

                    QJsonObject root;

                    root[QStringLiteral("versionId")] = versionId;

                    root[QStringLiteral("timestamp")]

                        = QDateTime::currentDateTime()

                          .toString(Qt::ISODate);

                    root[QStringLiteral("status")]

                        = QStringLiteral("downloading");

                    marker.write(

                        QJsonDocument(root).toJson());

                    marker.close();

                }

            }



            // ── Install started (state already set synchronously above) ──

            qCInfo(logVersion) << QStringLiteral("开始安装 版本=%1 活跃=%2/%3").arg(versionId).arg(m_activeCount).arg(MAX_CONCURRENT);



            // ── Track downloader in map ──

            m_downloaders[versionId] = downloader;



            m_installStartEpoch = QDateTime::currentMSecsSinceEpoch();

            emit logMessage(QStringLiteral("[下载] 开始下载版本 %1").arg(versionId));

            downloader->downloadVersion(versionJson, versionId);

        };



    // ── Check prefetch cache (populated by setSelectedVersion background fetch) ──

    if (m_prefetchedJson.contains(versionId)) {

        QByteArray prefetched = m_prefetchedJson.take(versionId);

        qCInfo(logVersion) << QStringLiteral("使用预缓存JSON 版本=%1 大小=%2KB").arg(versionId).arg(prefetched.size() / 1024);

        emit logMessage(tr("[完成] 版本信息已就绪 (预取)"));

        processVersionJson(prefetched, QStringLiteral("prefetch"));

        return;

    }



    // ── Per-source network request helper ──

    // 多层重试：全部源失败后整体重试（阶梯超时递增），最多 kJsonFetchMaxRounds 轮
    static constexpr int kJsonFetchMaxRounds = 3;
    // 2026-08-11 修复（内测崩溃 0xc0000005 @ 0x1b9712）：原实现为栈上 std::function 且闭包按引用捕获
    // （&startRound/&launchRequest），fetchVersionJson 返回后即悬空；网络差（三源全失败）触发重试时
    // use-after-free 崩溃。改为堆上 shared_ptr，闭包按值捕获；launchRequest 侧持 weak_ptr 防循环引用。
    auto startRound    = std::make_shared<std::function<void(int)>>();
    auto launchRequest = std::make_shared<std::function<void(const QString&, const QString&, int)>>();
    const std::weak_ptr<std::function<void(int)>> startRoundWeak = startRound;

    *launchRequest = [this, versionId, raceCtx, processVersionJson, cachedData, cachedJsonPath, startRoundWeak]

        (const QString& url, const QString& sourceName, int round) {



            auto* nam = new QNetworkAccessManager(this);

            auto req = QNetworkRequest(QUrl(url));

            req.setRawHeader("User-Agent", "ShadowLauncher/1.0");

            req.setTransferTimeout(8000 + round * 4000);   // 阶梯超时 8s→12s→16s（多层重试）

            QNetworkReply* reply = nam->get(req);
            m_pendingJsonReplies[versionId].append(reply);   // 供取消时 abort（防取消后旧响应竞态）



            // ── Progress feedback ──

            connect(reply, &QNetworkReply::downloadProgress, this,

                    [this, versionId, raceCtx](qint64 recv, qint64 total) {

                        // Race already decided — don't interfere with started downloader

                        {

                        }

                        // Cancel check: if version was cancelled during JSON fetch, skip progress update
                        if (m_userCancelledIds.contains(versionId)) return;

                        int pct = total > 0 ? (int)(recv * 100 / total) : 0;

                        QString phaseText = tr("获取 %1 版本信息: %2%").arg(versionId).arg(pct);

                        setInstallPhase(phaseText);

                        if (m_dlStates.contains(versionId))

                            m_dlStates[versionId].phase = phaseText;

                        for (auto it = m_downloadSessions.begin(); it != m_downloadSessions.end(); ++it) {

                            auto* d = dlSession(it.key());

                            if (d && d->mcVersion == versionId && !d->steps.isEmpty())

                                updateStep(it.key(), 0, QStringLiteral("active"), pct, recv, total);

                        }

                        if (auto* ds2 = dlSession(versionId); m_downloadSessions.contains(versionId) && ds2 && !ds2->steps.isEmpty())

                            updateStep(versionId, 0, QStringLiteral("active"), pct, recv, total);

                    });



            // ── Finished handler with race logic ──

            // launchRequest 由 startRound 强持有（闭包链），此处 lock 必然成功；防御性短路
            auto startRoundStrong = startRoundWeak.lock();
            if (!startRoundStrong) {
                nam->deleteLater();
                reply->abort();
                reply->deleteLater();
                return;
            }

            connect(reply, &QNetworkReply::finished, this,

                    [this, reply, nam, versionId, raceCtx, processVersionJson, cachedData, cachedJsonPath, sourceName, round, startRoundStrong]() {

                        reply->deleteLater();

                        nam->deleteLater();

                        m_pendingJsonReplies[versionId].removeOne(reply);

                        // 轮次隔离：仅当前轮的源参与竞速判定（旧轮慢请求不干扰新轮）
                        if (raceCtx->roundId != round) return;



                        QByteArray jsonData;

                        bool iAmWinner = false;

                        {

                            QMutexLocker lock(&raceCtx->mtx);

                            if (raceCtx->hasWinner)

                                return;  // already decided




                                // Cancel check: don't declare winner if version was cancelled
                                if (m_userCancelledIds.contains(versionId))
                                    return;

                            if (reply->error() == QNetworkReply::NoError) {

                                raceCtx->hasWinner = true;

                                iAmWinner = true;

                                jsonData = reply->readAll();

                            } else {

                                qCWarning(logVersion) << QStringLiteral("JSON获取失败 源=%1 版本=%2 错误=%3").arg(sourceName, versionId, reply->errorString());

                                if (sourceName == QStringLiteral("BMCLAPI"))

                                    raceCtx->bmclapiDone = true;

                                else if (sourceName == QStringLiteral("LauncherMeta"))

                                    raceCtx->launchermetaDone = true;

                                else

                                    raceCtx->mojangDone = true;

                            }

                        }



                        if (iAmWinner) {

                            qCInfo(logVersion) << QStringLiteral("双源竞速胜出 源=%1").arg(sourceName);

                            processVersionJson(jsonData, sourceName);

                            return;

                        }



                        // Check if all sources failed → next retry round / cache / fail

                        {

                            QMutexLocker lock(&raceCtx->mtx);

                            if (raceCtx->bmclapiDone && raceCtx->mojangDone && raceCtx->launchermetaDone && !raceCtx->hasWinner) {

                                lock.unlock();

                                // 多层重试：全部源失败 → 整体重试下一轮（阶梯超时递增），直至轮次上限
                                if (round + 1 < kJsonFetchMaxRounds) {
                                    qCWarning(logVersion) << QStringLiteral("版本JSON全部源失败 第%1轮 发起第%2轮重试").arg(round + 1).arg(round + 2);
                                    emit logMessage(tr("[版本] 版本信息拉取失败（第 %1 轮），稍后整体重试…").arg(round + 1));
                                    QTimer::singleShot(500, this, [startRoundStrong, round]() { (*startRoundStrong)(round + 1); });
                                    return;
                                }

                                qCWarning(logVersion) << QStringLiteral("全部轮次失败 回退到本地缓存");

                                if (!cachedData.isEmpty()) {

                                    qCWarning(logVersion) << QStringLiteral("使用本地缓存版本JSON 版本=%1 路径=%2").arg(versionId, cachedJsonPath);

                                    processVersionJson(cachedData, QStringLiteral("cache"));

                                } else {

                                    emit logMessage(

                                        tr("获取版本信息失败（已重试 %1 轮，全部源不可用）: %2")

                                            .arg(kJsonFetchMaxRounds).arg(reply->errorString()));

                                    cancelActiveDownload(versionId);
                                    // 2026-12-17：此时下载器尚未创建 → cancelActiveDownload 清不到
                                    // activeIds/activeCount/installing，旧实现留下永久的“安装中”。
                                    if (m_activeIds.removeOne(versionId) && m_activeCount > 0)
                                        m_activeCount--;
                                    failMergedContextsForMc(versionId, tr("获取版本信息失败（全部源不可用）"));
                                    setInstalling(false);
                                    setInstallPhase(tr("空闲"));
                                    emit installFinished(false);

                                }

                            }

                        }

                    });

        };



    // ── 多层重试调度：每轮三源并发竞速，全部失败后整体重试（阶梯超时 8s→12s→16s）──

    QString bmclapiUrl =

        QStringLiteral("https://bmclapi2.bangbang93.com/version/%1/json")

            .arg(versionId);



    // targetVersion.url 形如 https://piston-meta.mojang.com/v1/packages/HASH/VERSION.json

    // 构造替代 CDN: https://launchermeta.mojang.com/v1/packages/HASH/VERSION.json

    QString lmUrl = targetVersion.url;

    lmUrl.replace(QStringLiteral("piston-meta.mojang.com"),

                  QStringLiteral("launchermeta.mojang.com"));



    *startRound = [this, versionId, raceCtx, processVersionJson, cachedData, cachedJsonPath,

                   bmclapiUrl, targetVersion, lmUrl, launchRequest](int round) {

        raceCtx->roundId = round;

        raceCtx->hasWinner = false;

        raceCtx->bmclapiDone = false;

        raceCtx->mojangDone = false;

        raceCtx->launchermetaDone = false;

        emit logMessage(tr("[版本] 拉取版本信息 第 %1/%2 轮（超时 %3s）")

                            .arg(round + 1).arg(kJsonFetchMaxRounds).arg(8 + round * 4));

        (*launchRequest)(bmclapiUrl, QStringLiteral("BMCLAPI"), round);

        (*launchRequest)(targetVersion.url, QStringLiteral("Mojang"), round);

        if (lmUrl != targetVersion.url) {

            (*launchRequest)(lmUrl, QStringLiteral("LauncherMeta"), round);

        } else {

            raceCtx->launchermetaDone = true;   // 无替代地址，立即视为完成

        }

    };

    (*startRound)(0);

}



void VersionBackend::cancelActiveDownload(const QString& versionId)

{
    qCDebug(logVersion).noquote() << "[cancelDbg] cancelActiveDownload ENTER versionId=" << versionId << " inMap=" << m_downloaders.contains(versionId);

    // Rollback an active download that has no downloader yet
    // (used when version JSON fetch fails before downloader is created)
    // NOTE: We do NOT take() from m_downloaders here — the natural signal chain
    // (FileDownloader -> VersionDownloader -> onVersionDownloadFinished) handles
    // all state cleanup (m_dlStates, m_activeIds, m_activeCount). take() causes
    // onVersionDownloadFinished to not find the sender in m_downloaders → return
    // early → userCancelledIds never cleaned, cancellation silently lost.
    //
    // All signal connections are Qt::QueuedConnection, so cancel() does not
    // synchronously trigger onVersionDownloadFinished → no re-entrancy risk.
    if (m_downloaders.contains(versionId)) {
        m_downloaders[versionId]->cancel();
    }

    if (m_activeCount == 0) {

        // Don't close the UI if a loader install is still in progress

        bool loaderRunning = isModLoaderInstalling();

        bool anyMergedPending = false;

        for (auto it = m_downloadSessions.begin(); it != m_downloadSessions.end(); ++it) {

            auto* ds = dlSession(it.key());

            if (ds && ds->isMerged() && !ds->mcDownloadDone) {

                anyMergedPending = true;

                break;

            }

        }

        if (!loaderRunning && !anyMergedPending) {

            setInstalling(false);

            setInstallPhase(tr("空闲"));

        }

    }

    emit installStateChanged();

}



/// 把会话里仍停在 active/pending 的步骤收尾（已完成/已失败/已跳过的步骤不动）。
/// 用途：取消安装后，卡片的步骤列表不能还有步骤在转圈 —— 旧实现只 markFailed 卡片，
/// 纯原版路径一个步骤都不收尾，ProgressPage 上就是「已取消 + 下载游戏库 18% active」（dl-ui 实测 10/10）。
/// 百分比保留取消那一刻的值（归零会让用户以为"什么都没做"）。
void VersionBackend::finishStepsAsTerminal(const QString& installId, const QString& status)
{
    auto* ds = dlSession(installId);
    if (!ds) return;
    for (int i = 0; i < ds->steps.size(); ++i) {
        const QVariantMap s = ds->steps[i].toMap();
        const QString cur = s.value(QStringLiteral("status")).toString();
        if (cur == QStringLiteral("completed") || cur == QStringLiteral("failed")
            || cur == QStringLiteral("skipped"))
            continue;
        updateStep(installId, i, status, s.value(QStringLiteral("percentage")).toInt());
    }
}

void VersionBackend::cancelVersionInstall(const QString& versionId, bool notifyUser)

{

    qCDebug(logVersion).noquote() << "[cancelInstall] ENTER versionId=" << versionId;
    // 诊断（临时）：确认 merged 上下文是否存在、键是什么。取消后 670MB 残留就卡在这里。
    qCWarning(logVersion).noquote()
        << QStringLiteral("[追踪] cancelVersionInstall id=%1 mergedKeys=[%2] mergedCount=%3")
               .arg(versionId, QStringList(m_mergedContexts.keys()).join(QLatin1Char(',')).left(200))
               .arg(m_mergedContexts.size());



    // ── Abort in-flight version-JSON race replies for this id ──
    // abort() 使旧请求 finished 必走 error 分支 → 永不进入 processVersionJson →
    // 取消后重新下载时旧响应不会 take()/cancel 新下载器。
    auto abortPendingJson = [this](const QString& vid) {
        auto it = m_pendingJsonReplies.find(vid);
        if (it == m_pendingJsonReplies.end()) return;
        for (auto* r : it.value()) { if (r) r->abort(); }
        m_pendingJsonReplies.remove(vid);
    };



    // ── 整合包任务卡片：原生取消控件转发到任务（任务自行回滚/收尾）──
    if (versionId == m_modpackCardId && m_modpackCancelHandler) {
        // 拷贝一份：任务 cancel() 会立即 removeTaskCard 并清空 m_modpackCancelHandler，
        // 不能在本帧销毁正在执行的 std::function。
        auto handler = m_modpackCancelHandler;
        handler();
        return;
    }

    // ── 2026-08-15：已完成安装拒绝取消（防误点 X 破坏已装好的加载器）──
    // UI 完成态已隐藏 X（updateCardFromSession 置 canCancel=false），但卡片
    // 绿色定格 3s 后自动消失，期间快速点击仍有窗口。此处兜底：已完成且
    // 未失败的会话直接忽略取消请求，不执行任何销毁/回滚；失败态不受影响
    // （失败残留需要清理，保留取消能力）。
    {
        auto* dsGuard = dlSession(versionId);
        if (dsGuard && !dsGuard->isFailed() && dsGuard->totalProgress() >= 1.0) {
            qCInfo(logVersion).noquote()
                << "[cancelInstall] 忽略取消：安装已完成 id=" << versionId;
            int gRow = m_installCardsModel ? m_installCardsModel->findRowByIid(versionId) : -1;
            if (gRow >= 0) {
                const InstallCard* gCur = m_installCardsModel->cardAt(gRow);
                if (gCur && gCur->canCancel != false) {
                    InstallCard gFull = *gCur;
                    gFull.canCancel = false;
                    m_installCardsModel->updateRow(gRow, gFull);
                }
            }
            return;
        }
    }



    // ── Merged install card: clean only this task's resources ──
    // MC downloads to a shared temp dir (shared across contexts with same mcVersion).
    // destroyMergedContext deletes temp dir only when last user goes.
    if (m_mergedContexts.contains(versionId)) {
        // 整合包任务取消：底层合并会话立即永久打标，稍后换新任务也不得复活卡片
        if (auto* mcCancelDs = dlSession(versionId);
            mcCancelDs && (mcCancelDs->suppressStandaloneCard || isModpackSessionSuppressed(versionId))) {
            mcCancelDs->suppressStandaloneCard = true;
            if (mcCancelDs->modpackCardOwner.isEmpty())
                mcCancelDs->modpackCardOwner = m_modpackCardId;
        }
        QString mcVer;
        QString ctxTempDir;   // 先把目录抄出来：installer->cancel() 可能同步触发 finished 销毁 ctx
        auto* ctx = m_mergedContexts.value(versionId, nullptr);
        if (ctx) {
            mcVer = ctx->mcVersion;
            ctxTempDir = ctx->tempDir;
            qCWarning(logVersion).noquote()
                << QStringLiteral("[追踪] merged 取消前 ctx=%1 tempDir=%2")
                       .arg(versionId, ctxTempDir);
            if (ctx->installer) ctx->installer->cancel();
            qCWarning(logVersion).noquote()
                << QStringLiteral("[追踪] installer->cancel() 返回后 ctx 仍存在=%1")
                       .arg(m_mergedContexts.contains(versionId) ? QStringLiteral("yes") : QStringLiteral("no"));
            if (!mcVer.isEmpty()) abortPendingJson(mcVer);
            // ── Abort in-flight loader/API downloads BEFORE any destroy ──
            // 它们的完成回调 capture 裸 ctx*，ctx 一旦 delete 即悬垂崩溃。
            // abort 同步触发 finished（排队）→ 回调在 destroy 前执行（ctx 存活）→
            // 回调内检查 ctx->failed（本分支已置 true）提前返回。
            if (ctx->loaderDlHandle) {
                ctx->loaderDlHandle->abort();
                ctx->loaderDlHandle = nullptr;
            }
            if (ctx->fabricApiReply) {
                ctx->fabricApiReply->abort();
            }
            // OptiFine JAR 竞速下载（BMCLAPI+官方）
            for (auto* r : qAsConst(ctx->optifineJarReplies)) {
                if (r) r->abort();
            }
            ctx->optifineJarReplies.clear();
            // ── 清理 Fabric API 临时文件（系统 temp 下载残留）──
            auto* dsTmp = dlSession(versionId);
            if (dsTmp && !dsTmp->fabricApiSavePath.isEmpty()) {
                QFile::remove(dsTmp->fabricApiSavePath);
                QDir tempParent = QFileInfo(dsTmp->fabricApiSavePath).dir();
                tempParent.rmdir(QFileInfo(dsTmp->fabricApiSavePath).fileName());
                QDir tempRoot(QDir::tempPath() + QStringLiteral("/shadow-fabric-api"));
                if (tempRoot.exists() && tempRoot.isEmpty())
                    tempRoot.rmdir(QDir::tempPath() + QStringLiteral("/shadow-fabric-api"));
            }
        }

        // CRITICAL: Cancel MC download BEFORE destroying temp dir.
        // FileDownloader may be writing to {tempDir}/versions/, and removing
        // the directory while files are open causes access violation (0xc0000005).
        //
        // BUGFIX: Exclude the current context itself from the "still needed" check.
        // The context hasn't been removed from m_mergedContexts yet, so the old loop
        // always found itself and never cancelled the MC download.
        ctx->failed = true;
        ctx->failReason = tr("已取消");

        bool mcStillNeeded = false;
        bool mcDownloadInProgress = false;
        if (!mcVer.isEmpty()) {
            int otherUsers = 0;
            for (auto it = m_mergedContexts.constBegin(); it != m_mergedContexts.constEnd(); ++it) {
                if (it.key() != versionId && it.value() && it.value()->mcVersion == mcVer) {
                    otherUsers++;
                }
            }
            mcStillNeeded = (otherUsers > 0);
            mcDownloadInProgress = m_downloaders.contains(mcVer);
        }

        if (!mcStillNeeded) {
            // ── 取消后临时目录兜底清理（覆盖本块所有分支：下载中 / 同步安装 / 已装完）──
            // 旧逻辑只在某些分支里销毁上下文，实测整合包取消会留下 ~670MB。
            // 这里不依赖 ctx（可能已被销毁），只用抄出来的路径；800ms 一轮，最多 40 轮。
            if (!ctxTempDir.isEmpty()) {
                const QString id = versionId;
                const QString dir = ctxTempDir;
                auto tries = std::make_shared<int>(0);
                auto* t = new QTimer(this);
                t->setInterval(800);
                connect(t, &QTimer::timeout, this, [this, t, id, dir, mcVer, tries]() {
                    ++(*tries);
                    // MC 下载器如果一直不退出（实测整合包取消后会永远留在 m_downloaders 里），
                    // 上下文就永远不敢销毁，目录也删不掉。这里做强制收敛：
                    //   第 6 轮（≈4.8s）再 cancel 一次；第 12 轮（≈9.6s）直接摘掉并 deleteLater。
                    if (!mcVer.isEmpty() && m_downloaders.contains(mcVer)) {
                        if (*tries == 6) {
                            if (auto* d = m_downloaders.value(mcVer, nullptr)) d->cancel();
                        } else if (*tries >= 12) {
                            if (auto* d = m_downloaders.take(mcVer)) {
                                d->disconnect();
                                d->deleteLater();
                                qCWarning(logVersion)
                                    << QStringLiteral("[追踪] 强制摘除未退出的 MC 下载器: %1").arg(mcVer);
                            }
                        }
                    }
                    const bool mcBusy = !mcVer.isEmpty() && m_downloaders.contains(mcVer);
                    auto* curCtx = m_mergedContexts.value(id, nullptr);
                    const bool copyBusy = curCtx && curCtx->finalizeCopyRunning;
                    if (!mcBusy && m_mergedContexts.contains(id) && !copyBusy)
                        destroyMergedContext(id);
                    if (!copyBusy && !m_mergedContexts.contains(id) && QDir(dir).exists()) {
                        QDir d(dir);
                        if (d.removeRecursively() && !QDir(dir).exists()) {
                            TempTracker::forget(dir);
                            qCInfo(logVersion) << QStringLiteral("[追踪] 取消后临时目录已清理: %1").arg(dir);
                        }
                    }
                    const bool done = !m_mergedContexts.contains(id) && !QDir(dir).exists();
                    if (done || *tries > 40) {
                        if (!done)
                            qCWarning(logVersion)
                                << QStringLiteral("[追踪] 取消后临时目录未清干净（留给下次启动）: %1").arg(dir);
                        t->stop();
                        t->deleteLater();
                    }
                });
                t->start();
            }

            // ── This is the last context using this MC version — stop the download ──
            if (!mcVer.isEmpty())
                m_userCancelledIds.insert(mcVer);

            // 清理 installVersion(mcVer) append 的 activeIds/count（下载器未创建时
            // onVersionDownloadFinished 不会触发，残留会导致重装卡死）
            if (!mcVer.isEmpty() && m_activeIds.removeOne(mcVer))
                if (m_activeCount > 0) m_activeCount--;

            if (mcDownloadInProgress) {
                // MC download is in progress: cancelActiveDownload queues abort to
                // worker threads via QueuedConnection. Workers may still be writing to
                // tempDir — defer cleanup to onVersionDownloadFinished (which fires after
                // all workers have actually stopped).
                if (!mcVer.isEmpty())
                    cancelActiveDownload(mcVer);

                // ── 取消后临时目录兜底清理（2026-11-05 实测：这里留下 ~670MB）──
                // 旧逻辑把清理完全交给 onVersionDownloadFinished 的延迟销毁；整合包取消
                // 路径上这条链没有跑完（mergedKeys 里有 id，但 destroyMergedContext 从未执行），
                // 结果 %TEMP%/shadow-merged-* 一直留到下次启动。
                // 现在：每 800ms 检查一次，MC 下载器停了就正常销毁；上下文没了但目录还在就直接删。
                {
                    const QString dir = ctx->tempDir;
                    const QString id = versionId;
                    auto tries = std::make_shared<int>(0);
                    auto* t = new QTimer(this);
                    t->setInterval(800);
                    connect(t, &QTimer::timeout, this, [this, t, id, dir, mcVer, tries]() {
                        ++(*tries);
                        const bool mcBusy = !mcVer.isEmpty() && m_downloaders.contains(mcVer);
                        if (!mcBusy && m_mergedContexts.contains(id))
                            destroyMergedContext(id);
                        if (!dir.isEmpty() && !m_mergedContexts.contains(id) && QDir(dir).exists()) {
                            QDir d(dir);
                            if (d.removeRecursively() && !QDir(dir).exists()) {
                                TempTracker::forget(dir);
                                qCInfo(logVersion)
                                    << QStringLiteral("[追踪] 取消后临时目录已清理: %1").arg(dir);
                            }
                        }
                        const bool done = !m_mergedContexts.contains(id)
                            && (dir.isEmpty() || !QDir(dir).exists());
                        if (done || *tries > 40) {
                            if (!done)
                                qCWarning(logVersion)
                                    << QStringLiteral("[追踪] 取消后临时目录未清干净（留给下次启动）: %1").arg(dir);
                            t->stop();
                            t->deleteLater();
                        }
                    });
                    t->start();
                }
            } else if (ctx->installer && ctx->installer->syncInstallRunning()) {
                // installLegacy2/1 正在主线程同步执行（QEventLoop 等驿道下载）：
                // 不能立即 destroy——installer 的 finished 信号还连着，取消后它会
                // emit finished(false) → finished handler 检测 ctx->failed → 统一销毁
                // （那时 syncInstallRunning 已复位，tempDir 可安全删除，不产生孤儿目录）
                qCInfo(logVersion) << QStringLiteral("[取消] 同步安装执行中，等待 installer finished 后统一销毁 id=%1")
                    .arg(versionId);
                // 不动 m_mergedContexts，等 finished handler 销毁
            } else if (ctx && ctx->finalizeCopyRunning) {
                // 最终产物正在后台从 tempDir 拷到 gameDir：不能立刻删 tempDir/目标目录。
                // 置取消标记让 worker 在文件间尽快退出，finalizeMergedCopyResult 负责清理。
                qCInfo(logVersion) << QStringLiteral("[取消] 最终拷贝后台执行中，等待拷贝停止后统一销毁 id=%1").arg(versionId);
                if (ctx->finalizeCopyCancel) ctx->finalizeCopyCancel->storeRelease(1);
            } else {
                // MC download is already done (e.g. Forge installer running), or no
                // MC version to download. No worker threads writing to tempDir —
                // safe to destroy the merged context immediately.
                destroyMergedContext(versionId);
                if (!m_gameDir.isEmpty())
                    cleanupCanceledVersion(versionId, m_gameDir);
            }
        }
        // else: MC still needed by other contexts. Keep context alive (shared tempDir).
        // No cleanup needed. The installer was cancelled above.

        auto* ds = dlSession(versionId);
        if (ds) {
            ds->markFailed(tr("已取消"));
            ds->resetSpeed();
            ds->mlSpeed = 0;
            // Mark all steps as failed so the card shows proper state
            for (int i = 0; i < ds->steps.size(); i++)
                updateStep(versionId, i, QStringLiteral("failed"), 0);
        }

        // Bypass throttle: force immediate card rebuild so QML poll picks up the failed state
        m_cardsRebuildPending = false;
        m_cardsTimer.restart();
        doRebuildInstallCards();

        // Also queue a throttled update for safety (covers deferred/throttled paths)
        rebuildInstallCards();

        qDebug() << "[cancelVersionInstall] Merged card cancelled:" << versionId;
        // Do NOT emit installComplete here — that would trigger "下载完成" toast in QML.
        // cancelNotification already shows the correct cancel toast.
        if (notifyUser)
            emit cancelNotification(versionId, tr("已取消 %1 的安装").arg(versionId));
        emit logMessage(tr("已取消 %1 的安装").arg(versionId));
        setInstalling(false);
        emit installStateChanged();
        startNextFromQueue();
        return;
    }


    // ── Pure MC version card (existing logic) ──

    QString resolvedId = versionId;

    if (!m_downloaders.contains(versionId) && m_downloadSessions.contains(versionId)) {
        auto* d = dlSession(versionId);
        const QString mcVer = d ? d->mcVersion : QString{};
        if (!mcVer.isEmpty() && m_downloaders.contains(mcVer)) {
            resolvedId = mcVer;
            qCDebug(logVersion).noquote() << "[cancelInstall] resolved " << versionId << " -> mc=" << mcVer;
        }
    }

    if (!m_downloaders.contains(resolvedId)) {
        for (int i = 0; i < m_installQueue.size(); ++i) {
            if (m_installQueue[i] == versionId || m_installQueue[i] == resolvedId) {
                m_installQueue.removeAt(i);
                if (notifyUser)
                    emit cancelNotification(versionId, tr("已取消 %1 的安装").arg(versionId));
                emit logMessage(tr("已取消队列中的 %1").arg(versionId));
                emit installStateChanged();
                emit downloadQueueChanged();
                return;
            }
        }
        // 卡片已经移除的迟到取消请求不再进入 JSON 阶段的取消分支。
        if (!m_activeIds.contains(versionId) && !m_activeIds.contains(resolvedId)
            && !m_pendingJsonReplies.contains(resolvedId)) return;

        // ── 下载器未创建（版本 JSON 下载阶段）的取消：
        // 标记取消（JSON 回来后 processVersionJson 会 abort 不创建下载器）+
        // 清理 activeIds/count —— 否则取消无效且 activeIds 残留导致重装卡死
        m_userCancelledIds.insert(resolvedId);
        abortPendingJson(resolvedId);
        if (m_activeIds.removeOne(resolvedId))
            if (m_activeCount > 0) m_activeCount--;
        if (m_activeIds.isEmpty()) setInstalling(false);

        auto* jsonDs = dlSession(resolvedId);
        if (jsonDs && !jsonDs->isMerged()) {
            if (jsonDs->suppressStandaloneCard || isModpackSessionSuppressed(resolvedId)) {
                jsonDs->suppressStandaloneCard = true;
                if (jsonDs->modpackCardOwner.isEmpty())
                    jsonDs->modpackCardOwner = m_modpackCardId;
            }
            jsonDs->markFailed(tr("已取消"));
            jsonDs->resetSpeed();
            finishStepsAsTerminal(resolvedId, QStringLiteral("failed"));
            updateCardFromSession(resolvedId, versionId, QStringLiteral("version"));
        }
        if (notifyUser)
            emit cancelNotification(versionId, tr("已取消 %1 的安装").arg(versionId));
        emit logMessage(tr("已取消 %1 的安装").arg(versionId));
        emit installStateChanged();
        return;
    }


    m_userCancelledIds.insert(resolvedId);
    abortPendingJson(resolvedId);
    auto dl = m_downloaders.value(resolvedId, nullptr);
    if (dl) dl->cancel();

    if (notifyUser)
        emit cancelNotification(versionId, tr("已取消 %1 的安装").arg(versionId));
    emit logMessage(tr("已取消 %1 的安装").arg(versionId));

    m_activeIds.removeOne(resolvedId);
    if (m_activeIds.isEmpty()) setInstalling(false);

    syncPrimaryProgress();
    if (!m_gameDir.isEmpty())
        cleanupCanceledVersion(resolvedId, m_gameDir);

    auto* cancelDs = dlSession(resolvedId);
    if (cancelDs && !cancelDs->isMerged()) {
        if (cancelDs->suppressStandaloneCard || isModpackSessionSuppressed(resolvedId)) {
            cancelDs->suppressStandaloneCard = true;
            if (cancelDs->modpackCardOwner.isEmpty())
                cancelDs->modpackCardOwner = m_modpackCardId;
        }
        cancelDs->markFailed(tr("已取消"));
        cancelDs->resetSpeed();
        // 取消后步骤必须一起收尾，否则卡片写「已取消」、步骤还在 18%/active 转圈
        finishStepsAsTerminal(resolvedId, QStringLiteral("failed"));
        updateCardFromSession(resolvedId, versionId, QStringLiteral("version"));
    }

    startNextFromQueue();
}



void VersionBackend::cleanupCanceledVersion(const QString& versionId, const QString& gameDir)

{

    // On cancel/fail: delete the version folder — 但只允许删"本次安装新建、且没有任何用户数据"的目录。
    //
    // 2026-11-25 数据丢失事故（launch 实测）：OptiFine 安装**成功**后走到这里，
    // 目标是 ds->mcVersion（用户原本就有的原版版本目录），唯一保护是"有 saves/ 才跳过"，
    // 于是 1.21.4 被整目录递归删除；同一次会话里 26.2 仅因为有 saves/ 才幸存。
    // 结论：取消清理不能靠启发式保护，必须先证明"这个目录是我这次建的空壳"。
    const QString versionDir = gameDir + QStringLiteral("/versions/") + versionId;

    {
        const QString cleanDir = QDir::cleanPath(versionDir);

        // 守卫 1：只有本次安装新建的目录才允许清理（installVersion / merged 拷贝处登记）
        if (!m_installCreatedDirs.contains(cleanDir)) {
            qCInfo(logVersion).noquote()
                << QStringLiteral("[cancel-cleanup] %1: 不是本次安装新建的目录, 拒绝清理").arg(versionId);
            return;
        }

        // 守卫 2：隔离标记 = 启动器已经把这个目录当用户数据在用（game/ 里有存档/配置）
        if (QFileInfo::exists(cleanDir + QStringLiteral("/.isolated"))) {
            qCInfo(logVersion).noquote()
                << QStringLiteral("[cancel-cleanup] %1: 存在 .isolated 标记, 拒绝清理").arg(versionId);
            return;
        }

        // 守卫 3：已经放进了用户的模组/配置（哪怕只是几 KB）就不当半成品处理
        for (const QString& sub : { QStringLiteral("/mods"), QStringLiteral("/config"),
                                    QStringLiteral("/game"), QStringLiteral("/saves") }) {
            const QDir d(cleanDir + sub);
            if (d.exists() && !d.entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot).isEmpty()) {
                qCInfo(logVersion).noquote()
                    << QStringLiteral("[cancel-cleanup] %1: %2 非空, 拒绝清理").arg(versionId, sub);
                return;
            }
        }

        // 守卫 4：上次游玩记录里出现过的版本一律不删（用户真的玩过）
        const QString lastPlayedPath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                                       + QStringLiteral("/shadow/last-played.json");
        QFile lp(lastPlayedPath);
        if (lp.open(QIODevice::ReadOnly)) {
            const QJsonObject obj = QJsonDocument::fromJson(lp.readAll()).object();
            lp.close();
            if (obj.contains(versionId)) {
                qCInfo(logVersion).noquote()
                    << QStringLiteral("[cancel-cleanup] %1: 有上次游玩记录, 拒绝清理").arg(versionId);
                return;
            }
        }
    }

    // Safety guard: if saves/ already exists, the version has been played — don't touch it.
    // 2026-11-05 修：原来只看 versions/<id>/saves，但本仓存在两种别的布局：
    //   隔离布局  versions/<id>/game/saves
    //   共享根    <gameDir>/saves
    // 只认一种会把"能玩的整版"连存档一起删掉（取消一次重装/修复即触发）。
    if (ShadowLauncher::CleanupGuard::dirHasUserSaves(versionDir, gameDir)) {

        qCInfo(logVersion).noquote()

            << QStringLiteral("[cancel-cleanup] %1: 版本已独立启动, 不清理 (saves/ 存在)")

                   .arg(versionId);

        return;

    }



    qCInfo(logVersion).noquote()

        << QStringLiteral("[cancel-cleanup] %1: 清理版本文件夹 → %2")

               .arg(versionId, versionDir);



    QDir dir(versionDir);

    if (dir.exists()) {

        // 删成功后清掉登记：同一个目录不做第二次"本次新建"声明
        m_installCreatedDirs.remove(QDir::cleanPath(versionDir));

        if (!dir.removeRecursively()) {

            qCWarning(logVersion).noquote()

                << QStringLiteral("[cancel-cleanup] %1: 清理失败 (部分文件可能被占用)")

                       .arg(versionId);

        }

    }

}



// ============================================================

// Version isolation

// ============================================================



QString VersionBackend::getVersionGameDir(const QString& versionId) const

{

    if (m_isolation) {

        return m_isolation->getVersionGameDir(versionId);

    }

    return m_gameDir;

}



// ============================================================

// Private slots — signal forwarding

// ============================================================





void VersionBackend::onVersionDownloadLog(const QString& msg)

{

    emit logMessage(msg);

}



void VersionBackend::onVersionDownloadFinished(bool success,

                                               const QString& error)

{

    // ── Identify which downloader finished ──

    auto* finishedDl = qobject_cast<VersionDownloader*>(sender());

    if (!finishedDl) {

        qCWarning(logVersion) << QStringLiteral("下载完成回调收到未知发送者");

        return;

    }



    // Find version ID for this downloader

    QString finishedId;

    for (auto it = m_downloaders.begin(); it != m_downloaders.end(); ++it) {

        if (it.value() == finishedDl) {

            finishedId = it.key();

            break;

        }

    }



    if (finishedId.isEmpty()) {

        qCWarning(logVersion) << QStringLiteral("下载完成回调找不到对应下载器");

        return;

    }



    // ── Cleanup this downloader ──

    finishedDl->disconnect();

    finishedDl->deleteLater();

    m_downloaders.remove(finishedId);

    m_dlStates.remove(finishedId);

    // removeOne returns true if item was present → guard against double-decrement
    if (m_activeIds.removeOne(finishedId))
        m_activeCount--;



    // ── Handle result ──

    if (success) {

        // Clean up download progress marker on success

        const QString markerPath = m_versionMgr->gameDir()

            + QStringLiteral("/versions/") + finishedId

            + QStringLiteral("/.download_progress.json");

        QFile::remove(markerPath);



        qCInfo(logVersion) << QStringLiteral("安装完成 版本=%1").arg(finishedId);

        emit logMessage(

            tr("[完成] %1 安装完成")

                .arg(finishedId));



        // ── Auto-language: IP region mode — write options.txt after install ──

        if (m_autoLangMode == 2 && !m_detectedRegion.isEmpty()) {

            QString gameDirPath = m_isolation

                ? m_isolation->getVersionGameDir(finishedId)

                : (m_versionMgr->gameDir()

                   + QStringLiteral("/versions/") + finishedId

                   + QStringLiteral("/game"));

            QString mcLang = mc_language::regionToMinecraftLang(m_detectedRegion);

            mc_language::writeOptionsTxt(gameDirPath, mcLang);

            qCInfo(logVersion) << QStringLiteral("安装后语言调整 区域=%1 lang=%2 版本=%3")

                .arg(m_detectedRegion, mcLang, finishedId);

        }




        // ── Pure MC: mark verify step as completed ──
        auto* pureFinishDs = dlSession(finishedId);
        if (pureFinishDs && !pureFinishDs->isMerged()) {
            int verifyIdx = stepIndexByKey(finishedId, StepKeys::baseVerify());
            if (verifyIdx >= 0 && verifyIdx < pureFinishDs->steps.size())
                updateStep(finishedId, verifyIdx, QStringLiteral("completed"), 100);
        }



        refreshInstalled();
    } else if (m_userCancelledIds.remove(finishedId)) {

        // User cancelled — delete entire version folder, skip installFinished to avoid "失败" toast

        qCInfo(logVersion).noquote() << "onVersionDownloadFinished: user cancelled" << finishedId;

        // ── Deferred merged context cleanup ──
        // cancelVersionInstall defers destroyMergedContext because the worker threads
        // may still be writing to the temp dir. Now that the download is fully stopped
        // (all workers done, allFinished emitted), it's safe to delete temp dirs.
        // Find any merged contexts that were waiting on this MC version download.
        {
            auto contextKeys = m_mergedContexts.keys();
            for (const auto& installId : contextKeys) {
                auto* mergeCtx = m_mergedContexts.value(installId);
                if (mergeCtx && mergeCtx->failed && mergeCtx->mcVersion == finishedId) {
                    // mcDownloader inside ctx is the same object as finishedDl —
                    // already disconnected and deleteLater'd in the cleanup block above.
                    // destroyMergedContext handles this gracefully (extra disconnect/deleteLater is harmless).
                    destroyMergedContext(installId);
                    if (!m_gameDir.isEmpty())
                        cleanupCanceledVersion(installId, m_gameDir);
                }
            }
        }

        // Also clean up the MC version folder from gameDir (it was downloaded to tempDir,
        // so this is a no-op if never copied; safety cleanup if partially copied).
        // NOTE: Use m_versionMgr->gameDir() for the pure-MC version folder (tempDir is same path).
        cleanupCanceledVersion(finishedId, m_versionMgr->gameDir());

        setInstallPhase(tr("取消"));

        // 取消后步骤必须一起收尾：卡片写「已取消」而步骤还停在 active 是同一类用户可见缺陷
        // （ProgressPage 上「下载游戏库 18% active」一直转圈）。这条路径覆盖不经 UI 取消按钮的取消。
        {
            auto* cancelCs = dlSession(finishedId);
            if (cancelCs && !cancelCs->isMerged()) {
                cancelCs->markFailed(tr("已取消"));
                finishStepsAsTerminal(finishedId, QStringLiteral("failed"));
                updateCardFromSession(finishedId, finishedId, QStringLiteral("version"));
            }
        }

        refreshInstalled();

        return;

    } else if (!m_autoRepairVersionId.isEmpty()) {

        // ── Auto-repair 完成后的回调 ──

        // 此时 finishedId 来自 repairVersion 的后续操作，不是原始下载

        qCInfo(logVersion) << QStringLiteral("自动修复完成 版本=%1").arg(finishedId);

    } else {

        const auto& st = m_dlStates.value(finishedId);

        bool wasVerifying = (st.phase == tr("校验中..."));

        if (wasVerifying) {

            QString errDetail = error.isEmpty()

                                    ? tr("校验失败")

                                    : error;

            qCCritical(logVersion) << QStringLiteral("校验失败 版本=%1 详情=%2").arg(finishedId, errDetail);

            emit logMessage(

                tr("[失败] %1 校验失败: %2")

                    .arg(finishedId, errDetail));

        } else {

            QString errDetail = error.isEmpty()

                                    ? tr("未知错误")

                                    : error;

            // 自动修复（verify/repair 感知 merged tempDir，见 repairRootFor）
            qCInfo(logVersion) << QStringLiteral("安装失败，启动自动修复 版本=%1 详情=%2").arg(finishedId, errDetail);
            emit logMessage(
                tr("[重试] %1 安装失败 (%2)，正在尝试自动修复损坏文件...")
                    .arg(finishedId, errDetail));
            m_autoRepairVersionId = finishedId;
            // 两阶段标记必须在这里复位：m_autoRepairVerifyDone 只在阶段1收尾时置 true 且从不清零，
            // 于是同一次进程里第二次安装失败时，阶段1 的 verifyFinished 会被当成
            // "阶段2（修复完成）"直接收尾 → 自动修复从此不再下载任何文件。
            m_autoRepairVerifyDone = false;
            repairVersion(finishedId);
            return;  // repairVersion 完成后会通过 verifyFinished -> installFinished 发射结果


        }

    }



    // ── Update overall state ──

    // Snapshot whether this download belongs to a merged install BEFORE

    // proceedToLoaderInstall can trigger onModLoaderFinished which clears

    // isMerged + mcVersion in a re-entrant call (Fabric finalize is synchronous).

    bool isMergedInstall = false;
    bool anyMergedLaunched = false;


    qCDebug(logVersion).noquote() << QStringLiteral("[TRACE] Phase1 ENTER: finishedId=%1 activeCount=%2 sessions=%3")
        .arg(finishedId).arg(m_activeCount).arg(m_downloadSessions.size());

    // ── Process merged sessions waiting for this MC version ──
    const auto mergedKeys = m_mergedContexts.keys();
    for (const QString& mk : mergedKeys) {
        auto* ctx = m_mergedContexts.value(mk, nullptr);
        if (!ctx || ctx->mcVersion != finishedId) continue;
        if (ctx->installFailed || ctx->abandoned) {
            // 已经失败收尾的会话：这次 MC 下载不再属于它，同时要阻止走「纯原版 installComplete」分支
            ctx->mcDownloadDone = true;
            isMergedInstall = true;
            continue;
        }
        if (!ctx->mcDownloadDone) {
            ctx->mcDownloadDone = true;
            isMergedInstall = true;
            qDebug() << "[install] Merged: MC complete for" << ctx->installId;
            // ── 确保临时目录里确实有本次下载的 MC 版本文件 ──
            // 若同版本 MC 下载器实际写到了 gameDir（例如下载先于 merged ctx 启动/正在被
            // 别的任务使用），tempDir/versions/<mc> 会缺失 → 加载器收尾找不到原版核心。
            // 这里从 gameDir 补拷 jar + json（均为刚下载并校验过的文件）。
            if (success && !ctx->tempDir.isEmpty()) {
                const QString rel = QStringLiteral("/versions/") + finishedId + QStringLiteral("/");
                const QString tJar = ctx->tempDir + rel + finishedId + QStringLiteral(".jar");
                const QString gJar = m_versionMgr->gameDir() + rel + finishedId + QStringLiteral(".jar");
                const QString gJson = m_versionMgr->gameDir() + rel + finishedId + QStringLiteral(".json");
                if (!QFileInfo::exists(tJar) || QFileInfo(tJar).size() <= 0) {
                    if (QFileInfo::exists(gJar) && QFileInfo(gJar).size() > 0
                        && QFileInfo::exists(gJson)) {
                        QDir().mkpath(QFileInfo(tJar).absolutePath());
                        QFile::remove(tJar);
                        if (!QFile::copy(gJar, tJar)) {
                            qCWarning(logVersion) << QStringLiteral("[安装] 补拷原版核心 JAR 失败: %1 → %2").arg(gJar, tJar);
                        }
                        const QString tJson = ctx->tempDir + rel + finishedId + QStringLiteral(".json");
                        if (!QFileInfo::exists(tJson)) QFile::copy(gJson, tJson);
                        qCInfo(logVersion) << QStringLiteral("[安装] 已把原版核心文件补拷进合并临时目录: %1").arg(tJar);
                    } else {
                        qCWarning(logVersion) << QStringLiteral("[安装] 合并会话 %1 的临时目录缺少原版核心且 gameDir 也没有: %2")
                                                     .arg(ctx->installId, gJar);
                    }
                }
            }
            // Update session steps
            auto* sessionDs = dlSession(ctx->installId);
            if (sessionDs) {
                sessionDs->mcBytesDl = sessionDs->mcBytesAll;
                for (int i = 0; i < 3 && i < sessionDs->steps.size(); i++)
                    updateStep(ctx->installId, i, QStringLiteral("completed"), 100);
                // OptiFine 这一路根本没有 base.verify 步骤 —— 旧代码硬编码 idx=3 会把
                // "下载 OptiFine 主文件"当校验步骤标完成，本次改成按 key 查（查不到就跳过）。
                int verifyIdx = stepIndexByKey(ctx->installId, StepKeys::baseVerify());
                if (verifyIdx >= 0 && verifyIdx < sessionDs->steps.size() && !sessionDs->optifineJarParallel)
                    updateStep(ctx->installId, verifyIdx, QStringLiteral("completed"), 100);
            }

            // Check if loader is ready
            if (ctx->loaderJarReady) {
                if (ctx->failed) {
                    qDebug() << "[install] MC done, loader previously failed — finalizing as failed (retryable)" << ctx->installId;
                    finalizeMergedFailure(ctx->installId, ctx->errorMessage);
                } else {
                    qDebug() << "[install] MC done, loader ready — proceeding to install";
                    proceedToLoaderInstall(ctx->installId);
                }
            } else if (ctx->failed) {
                // MC 下载失败且 loader 未就绪：也必须失败收尾（否则卡片卡死无响应）
                qDebug() << "[install] MC failed, loader not ready, finalizing as failed" << ctx->installId;
                finalizeMergedFailure(ctx->installId, ctx->errorMessage);
            }
        }
    }

    // ── Emit installFinished (per-download) ──
    // 2026-12-17：合并安装（整合包/手动装加载器）里这次「完成」只是 MC 部分下完，
    // 加载器还在装、版本 JAR 还没生成。旧实现在此之前就 emit installFinished(true)，
    // 整合包任务把它当整条链路完成 → 立刻写纯原版 JSON 兜底 / 报导入完成，造成
    // 「核心 jar 没下/版本 JSON 错」。合并安装的 installFinished 只由 finishInstall
    // （整条链路完成）或 finalizeMergedFailure（失败）发出。
    if (!isMergedInstall) {
        emit installFinished(success);
    }

    // Emit installComplete for non-merged installs ONLY.

    // Uses isMergedInstall captured above — not re-checked after

    // proceedToLoaderInstall may have cleared session state.

    if (success && !isMergedInstall) {

        // Check for pending user data import (pure MC install)

        if (m_pendingImports.contains(finishedId)) {

            QString archivePath = m_pendingImports.take(finishedId);

            // Run import synchronously

            emit logMessage(tr("正在导入用户数据..."));

            QZipReader zip(archivePath);

            if (zip.status() == QZipReader::NoError) {

                // 2026-08-19：目标 = 版本实际游戏目录（布局感知，散装=versions/<id>）。
                // 旧代码写死 versions/<id>/game → 散装布局下游戏读版本目录根 → 数据错位。
                QString targetGame = m_isolation
                    ? m_isolation->getVersionGameDir(finishedId)
                    : (m_gameDir + QStringLiteral("/versions/") + finishedId);

                QDir().mkpath(targetGame);

                auto allFiles = zip.fileInfoList();

                for (const auto& fi : allFiles) {

                    if (!fi.filePath.startsWith("game/")) continue;

                    if (fi.isDir) continue;

                    QString relPath = fi.filePath.mid(5);

                    QString dstPath = targetGame + "/" + relPath;

                    QDir().mkpath(QFileInfo(dstPath).absolutePath());

                    if (QFileInfo::exists(dstPath)) {

                        QString fn = QFileInfo(dstPath).fileName();

                        if (fn == "options.txt" || fn == "servers.dat") continue;

                    }

                    QFile out(dstPath);

                    if (out.open(QIODevice::WriteOnly)) {

                        out.write(zip.fileData(fi.filePath));

                        out.close();

                    }

                }

                zip.close();

                emit logMessage(tr("用户数据导入完成"));

            } else {

                emit logMessage(tr("用户数据导入失败：ZIP文件读取失败"));

            }

        }

        // 2026-08-19：外部目录新装版本 → 强制隔离（纯 MC 下载路径，非 merged 不走
        // finishInstall）。已有共享版本（安装前 json 已存在）保持共享，不标记。
        if (m_isolation && m_isolation->isForeignFolder()) {
            auto* pds = dlSession(finishedId);
            if (pds && !pds->versionExistedBeforeInstall)
                m_isolation->markForeignIsolated(finishedId);
        }

        emit installComplete(finishedId);

    }



    // ── Try to start next from queue ──

    startNextFromQueue();

    // ── 纯 MC 收尾：清理 installing 标志（2026-08-05 修复）──
    // 旧代码只在取消/merged 路径 setInstalling(false)，纯 MC 下载完成后
    // m_installing 永久 true → isInstalling() 恒 true → 整合包导入被拒
    // 「已有版本安装任务正在进行」，且后续重复失败被 fail() 的 phase 守卫静默吞掉。
    // merged 场景 m_activeIds 空但 mergedContexts 非空 → isInstalling 仍 true，安全。
    if (m_activeIds.isEmpty())

        setInstalling(false);

    qCDebug(logLaunch) << "[DOWNLOAD] finished=" << finishedId << " active=" << m_activeCount << "/" << MAX_CONCURRENT << " queue=" << m_installQueue.size();

}



void VersionBackend::cancelQueuedDownload(const QString& versionId)

{

    // Remove from queue

    for (int i = 0; i < m_installQueue.size(); ++i) {

        if (m_installQueue[i] == versionId) {

            m_installQueue.removeAt(i);

            emit logMessage(tr("已取消队列中的 %1").arg(versionId));

            emit installStateChanged();

            emit downloadQueueChanged();

            return;

        }

    }

    // If it's currently installing, cancel that specific one

    if (m_activeIds.contains(versionId)) {

        cancelVersionInstall(versionId);

    }

}



QVariantList VersionBackend::downloadQueue() const

{

    QVariantList list;

    for (int i = 0; i < m_installQueue.size(); ++i) {

        QVariantMap entry;

        entry[QStringLiteral("versionId")] = m_installQueue[i];

        entry[QStringLiteral("position")] = i + 1;

        list.append(entry);

    }

    return list;

}



QVariantList VersionBackend::activeDownloads() const

{

    QVariantList list;

    for (const auto& id : m_activeIds) {

        QVariantMap entry;

        entry[QStringLiteral("versionId")] = id;

        const auto& st = m_dlStates.value(id);

        entry[QStringLiteral("progress")] = st.progress;

        entry[QStringLiteral("total")] = st.total;

        entry[QStringLiteral("bytesDownloaded")] = st.bytesDl;

        entry[QStringLiteral("bytesTotal")] = st.bytesTotal;

        entry[QStringLiteral("speed")] = st.speed;

        entry[QStringLiteral("phase")] = st.phase;

        entry[QStringLiteral("file")] = st.file;

        list.append(entry);

    }

    return list;

}



// ============================================================

// Private helpers

// ============================================================



// ── 静态工具：在版本目录中查找有效的版本 JSON ──

QString VersionBackend::findVersionJson(const QString& verDir, const QString& dirName)

{

    // Fast path: {dirName}/{dirName}.json — 只做存在性检查，不做 parse

    // 避免每次打开版本选择界面都解析所有 JSON（旧代码同样只检查 exists）

    QString path = verDir + QStringLiteral("/") + dirName + QStringLiteral(".json");

    if (QFileInfo::exists(path)) return path;



    // Slow path: scan all .json files for valid version descriptors

    // 此处需要 parse 验证以区分版本 JSON 和辅助配置（如 authlib-injector）

    QDir vdir(verDir);

    const QStringList jsons = vdir.entryList(QStringList() << QStringLiteral("*.json"), QDir::Files);

    for (const QString& jf : jsons) {

        if (jf == dirName + QStringLiteral(".json")) continue;

        // Skip known auxiliary configs

        if (jf == QStringLiteral("authlib-injector.json")

            || jf == QStringLiteral("fabric-installer.json"))

            continue;

        path = verDir + QStringLiteral("/") + jf;

        QFile jf2(path);

        if (jf2.open(QIODevice::ReadOnly)) {

            QJsonParseError err;

            QJsonDocument doc = QJsonDocument::fromJson(jf2.readAll(), &err);

            jf2.close();

            if (err.error == QJsonParseError::NoError && doc.isObject()) {

                QJsonObject obj = doc.object();

                if (obj.contains(QStringLiteral("mainClass"))

                    && obj.contains(QStringLiteral("type"))

                    && obj.contains(QStringLiteral("id")))

                    return path;

            }

        }

    }

    return QString();

}



// ── 静态工具：在版本目录中查找主 JAR ──

QString VersionBackend::findVersionJar(const QString& verDir, const QString& dirName)

{

    // 1. Try {dir}/{dir}.jar

    QString jarPath = verDir + QStringLiteral("/") + dirName + QStringLiteral(".jar");

    if (QFileInfo::exists(jarPath)) return jarPath;



    // 2. Try JSON's "jar" field (requires parsing version.json)

    const QString json = findVersionJson(verDir, dirName);

    if (!json.isEmpty()) {

        QFile jf(json);

        if (jf.open(QIODevice::ReadOnly)) {

            QJsonDocument doc = QJsonDocument::fromJson(jf.readAll());

            jf.close();

            if (doc.isObject()) {

                QJsonObject obj = doc.object();

                if (obj.contains(QStringLiteral("jar"))) {

                    QString jarName = obj.value(QStringLiteral("jar")).toString();

                    if (!jarName.isEmpty() && jarName != dirName) {

                        QString alt = verDir + QStringLiteral("/") + jarName + QStringLiteral(".jar");

                        if (QFileInfo::exists(alt)) return alt;

                    }

                }

            }

        }

    }



    // 3. Scan any .jar files in the directory (skip non-version jars)

    QDir vd(verDir);

    const QStringList jars = vd.entryList(QStringList() << QStringLiteral("*.jar"), QDir::Files);

    for (const QString& jfile : jars) {

        if (jfile.contains(QStringLiteral("authlib-injector"))

            || jfile.contains(QStringLiteral("nide8auth")))

            continue;

        QString candPath = verDir + QStringLiteral("/") + jfile;

        // Skip files < 1MB — too small to be MC main jar

        QFileInfo fi(candPath);

        if (fi.size() < 1024 * 1024) continue;

        return candPath;

    }



    return QString();  // Not found—loader versions inherit from vanilla

}



void VersionBackend::updateInstalledList()

{

    m_installedIds.clear();

    if (m_gameDir.isEmpty()) return;



    const QString versionsDir = m_gameDir + QStringLiteral("/versions");

    QDir dir(versionsDir);



    if (!dir.exists()) return;



    // 跳过 symlink/junction（pre-1.6 versions/.minecraft 辅助 junction 误识别为版本条目）
    const QFileInfoList subInfos = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);

    QStringList subDirs;

    for (const QFileInfo& subFi : subInfos) {
        if (isVersionEntryLink(subFi)) continue;
        subDirs << subFi.fileName();
    }



    for (const QString& subDir : subDirs) {

        const QString verPath = versionsDir + QStringLiteral("/") + subDir;



        // Fast path: standard {name}/{name}.jar or {name}/{name}.json

        const QString fastJar = verPath + QStringLiteral("/") + subDir + QStringLiteral(".jar");

        const QString fastJson = verPath + QStringLiteral("/") + subDir + QStringLiteral(".json");

        if (QFileInfo::exists(fastJar) || QFileInfo::exists(fastJson)) {

            m_installedIds.append(subDir);

            continue;

        }



        // Flexible path: use static helper

        if (!findVersionJson(verPath, subDir).isEmpty()) {

            m_installedIds.append(subDir);

        }

    }

}



void VersionBackend::failMergedContextsForMc(const QString& mcVersion, const QString& reason)
{
    const auto keys = m_mergedContexts.keys();
    for (const QString& id : keys) {
        auto* ctx = m_mergedContexts.value(id, nullptr);
        if (!ctx || ctx->mcVersion != mcVersion) continue;
        if (ctx->mcDownloadDone || ctx->installFailed || ctx->failed) continue;
        qCWarning(logVersion) << QStringLiteral("[安装] MC %1 无法开始下载（%2），合并会话 %3 失败收尾")
                                     .arg(mcVersion, reason, id);
        ctx->failed = true;
        ctx->errorMessage = reason;
        finalizeMergedFailure(id, reason);
    }
}

void VersionBackend::drainPendingLoaderInstalls(const QString& tempDir)
{
    if (tempDir.isEmpty()) return;
    const auto keys = m_mergedContexts.keys();
    for (const QString& id : keys) {
        auto* ctx = m_mergedContexts.value(id, nullptr);
        if (!ctx || ctx->tempDir != tempDir || !ctx->pendingLoaderProceed) continue;
        if (ctx->installFailed || ctx->failed || ctx->abandoned) { ctx->pendingLoaderProceed = false; continue; }
        if (!ctx->mcDownloadDone || !ctx->loaderJarReady) continue;
        ctx->pendingLoaderProceed = false;
        qCInfo(logVersion) << QStringLiteral("[安装] 临时目录已空闲，继续排队中的加载器安装: %1").arg(id);
        proceedToLoaderInstall(id);
        return;   // proceed 可能又启动一个安装占住 tempDir；后续等它收尾再唤醒下一个
    }
}

void VersionBackend::proceedToLoaderInstall(const QString& installId) {

    if (!m_downloadSessions.contains(installId)) return;

    ensureSession(installId);

    auto* ds = dlSession(installId);

    qCDebug(logVersion).noquote() << QStringLiteral("[TRACE] proceedToLoaderInstall: id=%1 type=%2 merged=%3")
        .arg(installId).arg(ds->loaderType).arg(ds->isMerged() ? 1 : 0);

    qDebug() << "[install] Both downloads complete, starting" << ds->loaderType << "verify/install";

    emit logMessage(tr("MC 和 %1 下载完成，开始安装...").arg(ds->loaderType));

    // Use merged context installer if available (new architecture),
    // otherwise fall back to m_mlInstallers (legacy optifine path).
    auto* ml = m_mlInstallers.value(installId, nullptr);
    auto* ctx = m_mergedContexts.value(installId, nullptr);
    // 2026-12-17：同一 mcVersion 的多个合并会话共享 tempDir/libraries/versions/<mc>。
    // 若另一个会话的安装器正在这个 tempDir 上跑（Forge bootstrapper 写 processors/库），
    // 同时启动第二个会互相覆盖/抢文件。这里串行化：别人在装 → 排队，等它收尾后由
    // finishInstall / finalizeMergedFailure 里的 drainPendingLoaderInstalls 唤醒。
    if (ctx && !ctx->tempDir.isEmpty()) {
        for (auto cit = m_mergedContexts.constBegin(); cit != m_mergedContexts.constEnd(); ++cit) {
            auto* other = cit.value();
            if (!other || other == ctx) continue;
            if (other->tempDir == ctx->tempDir && other->installer && other->installer->isRunning()
                && !other->installFailed && !other->failed && !other->abandoned) {
                if (!ctx->pendingLoaderProceed) {
                    ctx->pendingLoaderProceed = true;
                    emit logMessage(tr("另一个加载器正在使用同一临时目录，%1 安装排队等待").arg(installId));
                }
                return;
            }
        }
    }
    if (ctx) ctx->pendingLoaderProceed = false;
    if (ctx && ctx->installer) {
        ml = ctx->installer;
        ml->setGameDir(ctx->tempDir);
    } else if (!ml) {
        ml = createLoaderInstaller(installId);
    } else {
        ml->setGameDir(m_gameDir);
    }

    if (ds->loaderType == QStringLiteral("forge")) {

        ml->forgeContinueInstall();

    } else if (ds->loaderType == QStringLiteral("neoforge")) {

        ml->neoForgeContinueInstall();

    } else if (ds->loaderType == QStringLiteral("fabric")) {

        ml->fabricFinalize();

    } else if (ds->loaderType == QStringLiteral("optifine")) {

        // ── OptiFine：jar 先于 MC 完成（jar 小、下载快，通常必先完成）──
        // MC 完成后经 onVersionDownloadFinished merged 分支走到这里；
        // 原来无 optifine 分支 → 安装永不启动（挂起）。
        // 走 delegateOptifineInstall（内部选 ctx->installer + tempDir，与 Fabric 一致）。
        QByteArray jarData = ds->optifineJarData;
        if (jarData.isEmpty()) {
            qCWarning(logVersion) << QStringLiteral("[install] OptiFine jar 数据缺失（proceed 时），无法安装");
            // 2026-12-17：旧实现只 markFailed，不置 ctx 终态 → 任务永久 busy。
            finalizeMergedFailure(installId, tr("OptiFine jar 数据缺失"));
            return;
        }
        delegateOptifineInstall(ds->mcVersion, installId, jarData);
    }

}



void VersionBackend::finishInstall(const QString& installName)

{

    qCInfo(logVersion) << QStringLiteral("安装完成 版本=%1").arg(installName);
    qCInfo(logVersion).noquote() << QStringLiteral("[TRACE] finishInstall called: installName=%1 merged=%2 mlInstalling=%3")
        .arg(installName)
        .arg(dlSession(installName) ? (dlSession(installName)->isMerged() ? 1 : 0) : -1)
        .arg(isModLoaderInstalling() ? 1 : 0);

    if (installName.isEmpty()) {

        emit installComplete(QString());

        emit installFinished(true);

        setInstalling(false);

        return;

    }

    ensureSession(installName);

    auto* ds = dlSession(installName);

    // Check for pending user data import

    if (ds->hasImportPending && !ds->importArchivePath.isEmpty()) {

        // Start user data import before completing

        startUserDataImport(installName);

        return;  // installComplete will be emitted by startUserDataImport after import finishes

    }



    // Move Fabric API from temp to mods/ (on any completion path)

    if (!ds->fabricApiSavePath.isEmpty() && !ds->fabricApiFinalPath.isEmpty()) {

        if (QFile::exists(ds->fabricApiSavePath)) {

            QDir().mkpath(QFileInfo(ds->fabricApiFinalPath).absolutePath());

            if (QFile::exists(ds->fabricApiFinalPath)) QFile::remove(ds->fabricApiFinalPath);

            if (QFile::rename(ds->fabricApiSavePath, ds->fabricApiFinalPath)) {

                qDebug() << "[install] Fabric API moved to mods/:" << ds->fabricApiFinalPath;

            } else {

                // 跨盘（系统 temp C: → 游戏目录 D:）rename 失败 → copy + remove 兜底

                qWarning() << "[install] Fabric API rename failed (cross-volume?), fallback copy:"

                           << ds->fabricApiSavePath << "->" << ds->fabricApiFinalPath;

                if (QFile::copy(ds->fabricApiSavePath, ds->fabricApiFinalPath))

                    QFile::remove(ds->fabricApiSavePath);

            }

        } else {

            qWarning() << "[install] Fabric API temp file missing:" << ds->fabricApiSavePath;

        }

        // Clean up temp directory

        QDir tempParent = QFileInfo(ds->fabricApiSavePath).dir();

        tempParent.rmdir(QFileInfo(ds->fabricApiSavePath).fileName());

        QDir tempRoot(QDir::tempPath() + QStringLiteral("/shadow-fabric-api"));

        if (tempRoot.exists() && tempRoot.isEmpty()) tempRoot.rmdir(QStringLiteral("."));

    }



    // Fabric API 步骤收尾（2026-08-10）：恒为最后一步；失败时保持 error 显示不覆盖
    if (ds && ds->steps.size() > 1) {
        auto* apiNode = ds->pipeline() ? ds->pipeline()->stepNode(ds->steps.size() - 1) : nullptr;
        if (!apiNode || apiNode->status() != StepStatus::Failed)
            updateStep(installName, ds->steps.size() - 1, QStringLiteral("completed"), 100);
    }

    // 2026-12-17：整合包任务卡片的底层合并会话打标 —— 任务卡收尾后它不得再以
    // 「独立版本卡片」身份被 doRebuildInstallCards 重建出来。
    if (ds && ds->isMerged() && !m_modpackTargetVersion.isEmpty() && installName == m_modpackTargetVersion)
        ds->suppressStandaloneCard = true;

    // Clear merged flag so the card can retire after installComplete signal

    if (ds->isMerged()) {

        ds->setMerged(false);

        ds->mcVersion.clear();

        ds->loaderType.clear();

        ds->loaderVer.clear();

    }

    // Emit complete BEFORE setInstalling(false) so QML can show final state

    // 2026-08-19：外部目录新装版本 → 强制隔离（用户设计：共享形态的外部文件夹里，
    // 已有共享版本保持共享；从本启动器新下载/安装的版本一律走隔离）。
    // 用 ensureSession 时快照的 versionExistedBeforeInstall 区分"新建"与"重装已有"，
    // 避免把已有共享版本（如给它装加载器）误翻成隔离。
    if (m_isolation && m_isolation->isForeignFolder()
        && ds && !ds->versionExistedBeforeInstall) {
        m_isolation->markForeignIsolated(installName);
    }

    qCInfo(logVersion) << QStringLiteral("[追踪] finishInstall 发射 installComplete/installFinished, receivers=%1")
        .arg(receivers(SIGNAL(installFinished(bool))));

    emit installComplete(installName);

    emit installFinished(true);

    // 同 tempDir 上排队等待的其它合并会话：在本 ctx 销毁前记下目录，销毁后唤醒。
    QString finishedTempDir;
    if (auto* fctx = m_mergedContexts.value(installName, nullptr)) finishedTempDir = fctx->tempDir;

    // Clean up merged context (temp dir + children) if this was a merged install
    destroyMergedContext(installName);
    if (!finishedTempDir.isEmpty()) drainPendingLoaderInstalls(finishedTempDir);

    // Defer hiding install card so installComplete signal reaches QML first

    QTimer::singleShot(0, this, [this]() {

        setInstalling(false);

    });

}



void VersionBackend::setInstalling(bool v)

{

    bool wasInstalling = m_installing || (m_activeCount > 0) || hasActiveMergedContexts();

    m_installing = v;

    bool isNowInstalling = m_installing || (m_activeCount > 0) || hasActiveMergedContexts();

    qCInfo(logVersion) << QStringLiteral("安装状态变更 安装中=%1 活跃任务=%2 合并上下文=%3").arg(v ? QStringLiteral("是") : QStringLiteral("否")).arg(m_activeCount).arg(m_mergedContexts.size());

    if (wasInstalling != isNowInstalling) {

        emit installStateChanged();

    }

    // 不再调用 rebuildInstallCards()——安装状态变化不需要重建卡片列表
    // (卡片 phase 由 setInstallPhase 独立精准更新, 进度/速度由节流器处理)

}



// ── 合并安装失败：重试/终态收尾（2026-08-30）──────────────────────────
// 背景：merged finished(false) 此前只管标步骤红 + installFinished(false)，
// 既不 emit installComplete 也不销毁/复位 merged context → isInstalling 恒 true
// （m_mergedContexts 非空）+ 卡片无终态、无重试 → 卡死。以下补齐统一终态与重试。

bool VersionBackend::hasActiveMergedContexts() const
{
    for (auto it = m_mergedContexts.constBegin(); it != m_mergedContexts.constEnd(); ++it) {
        if (it.value() && !it.value()->installFailed) return true;
    }
    return false;
}

bool VersionBackend::isRetryableLoaderError(const QString& errMsg)
{
    if (errMsg.isEmpty()) return false;
    // 只对网络/超时类错误自动重试；配置/完整性/Java 配置类是确定失败，重试无意义。
    const QString e = errMsg.toLower();
    // ── 确定性失败优先判定（2026-11-05 实测：forge-999.0.0 这种不存在的版本 → 404）──
    // 旧逻辑只看"下载失败"等关键词就判可重试，于是 404 被当成网络抖动：
    // 进入"手动重试加载器"模式，任务 busy 不会结束（实测卡死 5 分钟）。
    // "所有源均不可用" 也归确定性：两源都耗尽后再重试通常无效（404 时必然无效），
    // 保留任务 forever-busy 的代价大于"网络全断时直接失败回滚"。
    if (e.contains(QStringLiteral("404")) || e.contains(QStringLiteral("not found"))
        || e.contains(QStringLiteral("不存在")) || e.contains(QStringLiteral("http 4"))
        || e.contains(QStringLiteral("校验失败")) || e.contains(QStringLiteral("sha1"))
        || e.contains(QStringLiteral("所有源均不可用")))
        return false;
    if (e.contains(QStringLiteral("超时")) || e.contains(QStringLiteral("timeout"))
        || e.contains(QStringLiteral("下载失败")) || e.contains(QStringLiteral("所有源均不可用"))
        || e.contains(QStringLiteral("无法连接")) || e.contains(QStringLiteral("网络")))
        return true;
    return false;
}

void VersionBackend::finalizeMergedFailure(const QString& installId, const QString& errMsg)
{
    auto* ds = dlSession(installId);
    auto* ctx = mergedContext(installId);
    // 先置 installFailed：markFailed → updateCardFromSession 的 failed patch 才能读到 canRetry=true
    if (ctx) { ctx->installFailed = true; ctx->pendingLoaderProceed = false; }
    if (ds) ds->markFailed(errMsg.isEmpty() ? tr("模组加载器安装失败") : errMsg);
    // 本 ctx 计入何 hasActiveMergedContexts 判定为 false → isInstalling 变 false → 解除卡死
    setInstalling(false);
    startNextFromQueue();
    emit installFinished(false);
    updateCardFromSession(installId);   // 卡片 failed/canRetry 落地
    // ── 2026-12-17：失败上下文不再无限滞留 ──
    // 保留 15 分钟供「重试加载器」复用已下载的 MC/主文件；超时仍未被重试就销毁 ctx 并
    // 清理 tempDir（旧实现只 markFailed，tempDir 一直占盘）。
    if (ctx && !ctx->tempDir.isEmpty()) {
        const QString dir = ctx->tempDir;
        QTimer::singleShot(15 * 60 * 1000, this, [this, installId, dir]() {
            auto* cur = m_mergedContexts.value(installId, nullptr);
            if (cur && cur->tempDir == dir && cur->installFailed) {
                qCInfo(logVersion) << QStringLiteral("[追踪] 失败上下文超时未重试，清理合并临时目录: %1").arg(dir);
                destroyMergedContext(installId);
            }
        });
        // 若还有共享同一 tempDir 的排队会话，继续驱动它们（失败方不再占用）
        drainPendingLoaderInstalls(dir);
    }
}

void VersionBackend::resetLoaderStepsForRetry(const QString& installId)
{
    auto* ds = dlSession(installId);
    if (!ds) return;
    auto* ctx = mergedContext(installId);
    auto* pipe = ds->pipeline();

    // updateStep 的守卫禁止 terminal(failed)→pending/active 降级，故这里直接操作
    // StepNode + ds->steps，绕过守卫（重试语义必须允许 failed→pending 复位）。
    for (int i = 0; i < ds->steps.size(); ++i) {
        QVariantMap s = ds->steps[i].toMap();
        if (s.value(QStringLiteral("status")).toString() != QStringLiteral("failed"))
            continue;
        const QString nm = s.value(QStringLiteral("name")).toString();
        const bool mcStep = (i < 4)
                            || nm.contains(QStringLiteral("原版"))
                            || (nm.contains(QStringLiteral("校验")) && nm.contains(QStringLiteral("资源")));
        auto* node = pipe ? pipe->stepNode(i) : nullptr;
        if (mcStep) {
            if (node) node->setCompleted();
            s[QStringLiteral("status")] = QStringLiteral("completed");
            s[QStringLiteral("percentage")] = 100;
        } else {
            if (node) node->forceStatus(StepStatus::Pending);
            s[QStringLiteral("status")] = QStringLiteral("pending");
            s[QStringLiteral("percentage")] = 0;
        }
        ds->steps[i] = s;
    }

    // 主文件已缓存（安装阶段失败）→ 主文件/校验/库保持完成，安装步骤重新激活
    if (ctx && ctx->loaderJarReady) {
        int mi = stepIndexByKeys(installId, {StepKeys::loaderInstaller(),
                                             StepKeys::optifineJar(),
                                             StepKeys::fabricConfig()});
        if (mi >= 0) updateStep(installId, mi, QStringLiteral("completed"), 100);
        int vi = stepIndexByKey(installId, StepKeys::loaderVerify());
        if (vi >= 0) updateStep(installId, vi, QStringLiteral("completed"), 100);
        int li = stepIndexByKeys(installId, {StepKeys::loaderLibs(), StepKeys::fabricLibs()});
        if (li >= 0) updateStep(installId, li, QStringLiteral("completed"), 100);
    }
    const int ii = stepIndexByKeys(installId, {StepKeys::loaderInstall(),
                                                StepKeys::fabricInstall(),
                                                StepKeys::optifineInstall()});
    if (ii >= 0 && pipe && pipe->stepNode(ii)) {
        // 直接置 active（updateStep 会因 failed→active 降级而忽略）
        auto* node = pipe->stepNode(ii);
        node->setActive();
        node->setPercentage(0);
        QVariantMap s = ds->steps[ii].toMap();
        s[QStringLiteral("status")] = QStringLiteral("active");
        s[QStringLiteral("percentage")] = 0;
        ds->steps[ii] = s;
    }

    ds->clearFailure();
    updateCardFromSession(installId);
}

void VersionBackend::retryVersionInstall(const QString& installId)
{
    auto* ds = dlSession(installId);
    auto* ctx = mergedContext(installId);

    if (!ds) {
        emit toastMessage(tr("该任务已关闭，无法重试，请重新安装"));
        return;
    }
    // 只有失败态合并安装卡片支持重试（卡片侧已经按 canRetry 显示按钮）
    if (!ds->isFailed() && (!ctx || !ctx->installFailed)) return;

    // ── 智能复用：主文件已就绪（安装阶段失败）→ 只重跑安装（MC + jar 已缓存）──
    if (ctx && ctx->loaderJarReady && ctx->installer) {
        qCInfo(logVersion) << QStringLiteral("[retry] smart retry id=%1 loader=%2 (MC + 主文件已缓存)")
                              .arg(installId, ds->loaderType);
        ctx->installFailed = false;
        ctx->failed = false;
        ctx->errorMessage.clear();
        ctx->loaderAutoRetryCount = 0;
        resetLoaderStepsForRetry(installId);
        setInstalling(true);
        emit logMessage(tr("已重启 %1 安装（复用已下载的原版与主文件）").arg(ds->loaderType));
        proceedToLoaderInstall(installId);
        return;
    }

    // ── 主文件未就绪（下载阶段失败）或上下文已清理 → 完整重装（重建上下文 + 重下 MC）──
    // 保守策略：加载器下载失败时整装重来最干净；「MC 跳过」优化仅作用于主文件已就绪场景。
    const QString mcVersion = ds->mcVersion;
    const QString loaderType = ds->loaderType;
    const QString loaderVer   = ds->loaderVer;
    if (mcVersion.isEmpty() || loaderType.isEmpty() || loaderVer.isEmpty()) {
        emit toastMessage(tr("缺少任务信息，无法重试，请重新安装"));
        return;
    }
    if (loaderType != QStringLiteral("forge") && loaderType != QStringLiteral("neoforge")
        && loaderType != QStringLiteral("fabric")) {
        emit toastMessage(tr("该加载器暂不支持重试，请关闭后重新安装"));
        return;
    }
    qCInfo(logVersion) << QStringLiteral("[retry] full reinstall id=%1 loader=%2")
                          .arg(installId, loaderType);
    // installModLoader 内部会 destroyMergedContext（清理保留的失败上下文）并复用同 installId 会话
    installModLoader(mcVersion, loaderType, loaderVer, installId,
                     ds->fabricApiVersion, ds->fabricApiUrl, ds->fabricApiFinalPath,
                     ds->forgeInstallerSha1, ctx ? ctx->forgeInstallerBranch : QString());
}

void VersionBackend::setInstallPhase(const QString& phase)

{

    if (m_installPhase == phase) return;

    m_installPhase = phase;

    emit installPhaseChanged(phase);

    // ── 精准更新: 仅更新活跃 mod_loader 卡片的 PhaseRole ──
    if (m_installCardsModel && m_installCardsModel->count() > 0) {
        bool updated = false;
        // 查找第一个活跃的 installer session key
        if (!m_mlInstallers.isEmpty()) {
            QString firstId = m_mlInstallers.keys().first();
            int row = m_installCardsModel->findRowByIid(firstId);
            if (row >= 0) {
                auto idx = m_installCardsModel->index(row, 0);
                QString t = m_installCardsModel->data(idx, InstallCardModel::TypeRole).toString();
                if (t == QStringLiteral("mod_loader")) {
                    m_installCardsModel->updatePhase(row, phase);
                    updated = true;
                }
            }
        }
        // 兜底: 遍历所有卡片, 更新非失败非等待的 mod_loader 类型
        if (!updated) {
            for (int i = 0; i < m_installCardsModel->count(); ++i) {
                auto idx = m_installCardsModel->index(i);
                QString t = m_installCardsModel->data(idx, InstallCardModel::TypeRole).toString();
                bool failed = m_installCardsModel->data(idx, InstallCardModel::FailedRole).toBool();
                if (t == QStringLiteral("mod_loader") && !failed) {
                    QString ph = m_installCardsModel->data(idx, InstallCardModel::PhaseRole).toString();
                    if (!ph.startsWith(QStringLiteral("等待原版")))
                        m_installCardsModel->updatePhase(i, phase);
                }
            }
        }
    } else {
        // 首次调用: 卡片尚未创建 → 全量重建以创建初始卡片
        rebuildInstallCards();
    }
}



// ============================================================

// Multi-downloader helpers

// ============================================================



QString VersionBackend::primaryVersionId() const

{

    return m_activeIds.isEmpty() ? QString() : m_activeIds.first();

}



void VersionBackend::syncPrimaryProgress()

{

    const QString pid = primaryVersionId();

    if (pid.isEmpty() || !m_dlStates.contains(pid)) {

        // No active download

        m_installBytesDl = 0;

        m_installBytesTotal = 0;

        setInstallPhase(tr("空闲"));

                                emit installStateChanged();

        return;

    }



    const auto& st = m_dlStates[pid];

    // ── 两段式主进度（2026-08-05 修正）──
    // 旧实现：下载段用字节爬到 100%，校验段直接换成 verifyChecked/verifyTotal
    // （文件数）从 0 开始 → 进度条 100%→0%→100% 回跳。
    // 现在统一折算为 0-100 进度刻度：下载 ×0.9 + 校验 ×0.1（注释宣称的两段式）。
    // 注：卡片进度由步骤管线加权（totalProgress）驱动，本字段无 QML 消费者，
    // 仅保留主进度语义供未来接入（syncPrimaryProgress 仍由进度变化触发）。
    bool verifying = (st.phase == QStringLiteral("\u6821\u9a8c\u4e2d..."));
    qreal segP = 0.0;
    if (verifying) {
        if (st.verifyTotal > 0)
            segP = 0.9 + 0.1 * (qreal)st.verifyChecked / st.verifyTotal;
        else
            segP = 0.9;
    } else if (st.bytesTotal > 0) {
        segP = 0.9 * (qreal)st.bytesDl / st.bytesTotal;
    }
    m_installBytesDl = static_cast<qint64>(segP * 100.0);
    m_installBytesTotal = 100;

    setInstallPhase(st.phase);



                    }



void VersionBackend::updateDownloadProgress(const QString& versionId,

                                            int cf, int tf,

                                            qint64 db, qint64 tb)

{

    // Silently ignore stale queued signals from a cancelled download.
    if (m_userCancelledIds.contains(versionId)) return;

    // ── Update per-download state ──

    auto& st = m_dlStates[versionId];

    st.progress = cf;

    st.total = tf;

    // ── Speed: 网络字节（排除 cache）的固定窗口指数平滑 ──
    //    注意：progressChanged 在文件写入完成时也会触发（每秒可达数百次），
    //    不能按每次调用衰减——否则同一窗口会被重复乘衰减，速度会掉到 KB/s。
    //    现在只在 dt >= 0.2s 的采样点做一次衰减 + 平滑，窗口内其余调用不碰速度。
    qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

    // Query network bytes from the downloader (excludes cached bytes)
    auto* dl = m_downloaders.value(versionId);
    qint64 cacheBytes = dl ? dl->cachedBytes() : 0;
    qint64 netDb = db - cacheBytes;
    qint64 netDelta = netDb - st.networkBytesDl;

    // ── 采样窗口下限（2026-11-18 修「速度乱飙 / 冻结不动」）──
    // 旧代码只判 dtSec > 0：两次更新相隔 5ms、增量 1MB，直接算出 200MB/s。
    // 现场用新加的 [速度] 心跳抓到实锤：
    //     卡片=20.94MB/s 模组=0.02MB/s MC=20.92MB/s  2s 字节增量=65536
    // 真实速度只有 0.03MB/s，卡片却报 20.9MB/s；另一次飙到 247MB/s。
    // 速度本质是「窗口统计」，窗口太短必然是噪声：
    // 不足 kMinSampleSec 不采样、不衰减，增量留给下一个够长的窗口。
    constexpr double kTau = 1.5;          // 时间常数 1.5s：停流后平滑回落
    constexpr double kMinSampleSec = 0.2; // 采样窗口下限（本地文件 IO 也够用）
    if (st.speedLastTimeMs <= 0) {
        st.speedLastTimeMs = nowMs;
        st.networkBytesDl = netDb;
        st.smoothSpeed = 0.0;
        st.speed = 0;
    } else {
        const double dtSec = double(nowMs - st.speedLastTimeMs) / 1000.0;
        if (dtSec >= kMinSampleSec) {
            const double instantBps = netDelta > 0 ? double(netDelta) / dtSec : 0.0;
            const double alpha = 1.0 - std::exp(-dtSec / kTau);
            st.smoothSpeed += alpha * (instantBps - st.smoothSpeed);
            st.speed = (st.smoothSpeed <= 1.0) ? 0 : static_cast<qint64>(st.smoothSpeed);
            st.speedLastTimeMs = nowMs;
            st.networkBytesDl = netDb;
        }
    }

    // 1s 诊断日志：UI 卡片速度与引擎日志可交叉核对（非每个 progressChanged 刷屏）
    {
        static qint64 s_lastSpeedLogMs = 0;
        if (nowMs - s_lastSpeedLogMs >= 1000) {
            s_lastSpeedLogMs = nowMs;
            qCInfo(logVersion) << QStringLiteral("[速度] MC=%1MB/s db=%2 cache=%3")
                .arg(st.speed / 1048576.0, 0, 'f', 1).arg(db).arg(cacheBytes);
        }
    }
    st.bytesDl = db;

    st.bytesTotal = tb;

    // 剩余时间就地算：速度与字节都在这一刻是最新的
    if (st.speed > 0 && st.bytesTotal > st.bytesDl)
        st.etaSeconds = (st.bytesTotal - st.bytesDl) / st.speed;
    else
        st.etaSeconds = 0;

    // ── 会话速度同步：DownloadSession 不再自算（recordBytes 已去速度），
    //    统一由本处推送引擎 EMA，保证所有 toCard 路径取值一致 ──
    if (auto* ds = dlSession(versionId)) {
        ds->setSpeed(st.speed);
        ds->recordBytes(db, tb);
    }
    // Route speed to ALL merged sessions sharing this MC version
    for (auto it = m_downloadSessions.begin(); it != m_downloadSessions.end(); ++it) {
        auto* d = dlSession(it.key());
        if (d && d->isMerged() && d->mcVersion == versionId) {
            d->setSpeed(st.speed);
            d->recordBytes(db, tb);
        }
    }

    if (st.phase != tr("校验中...")) {

        st.phase = tr("下载中...");

    }



    // ── Merged install: accumulate MC phase bytes ──

    // Find session whose merged MC version matches this download

    QString mergedSessionId;

    for (auto it = m_downloadSessions.begin(); it != m_downloadSessions.end(); ++it) {

        auto* d = dlSession(it.key());

        if (d && d->isMerged() && d->mcVersion == versionId) {

            mergedSessionId = it.key();

            break;

        }

    }

    if (!mergedSessionId.isEmpty()) {

        auto* mSes = m_downloadSessions[mergedSessionId];
        auto* ds = dlSession(mergedSessionId);

        // Both numerator and denominator come from per-category accounting,

        // not the downloader's global db/tb (which may include uncategorized files

        // like Mojang fallback URLs that don't match /version/, /libraries/, /assets/).

        qint64 catSum = st.catBytesTotal[0] + st.catBytesTotal[1] + st.catBytesTotal[2];

        qint64 catDl = st.catBytesDl[0] + st.catBytesDl[1] + st.catBytesDl[2];

        ds->mcBytesDl = catDl;

        if (catSum > 0) {

            ds->mcBytesAll = catSum;

        }

        // Push real per-category byte progress to all 3 MC download steps

        // Only during download phase — during verify, steps are already marked completed

        if (st.phase != tr("校验中...")) {

            // 步骤 0（下载版本JSON）：经 HTTP race 下载、不走分类统计（cat0 total=0），
            // 下载一旦有字节流即完成——否则 JSON 步骤(权重 3.0)永远 pending 拖低总进度
            if (st.bytesDl > 0 && ds->steps.size() > 0) {
                QVariantMap s0map = ds->steps[0].toMap();
                if (s0map.value("status").toString() != QStringLiteral("completed"))
                    updateStep(mergedSessionId, 0, QStringLiteral("completed"), 100,
                               st.catBytesDl[0], st.catBytesTotal[0]);
            }

            bool allDone = true;

            for (int ci = 0; ci < 3; ci++) {

                if (ds->mcStepTotal[ci] > 0) {

                    // Cap at 100% — mcStepDone (from per-file accounting) may exceed
                    // mcStepTotal (from downloader category totals) when asset counts
                    // differ (discovered after initial task planning).
                    int pct = qMin((int)(ds->mcStepDone[ci] * 100 / ds->mcStepTotal[ci]), 100);

                    QString st = (pct >= 100) ? QStringLiteral("completed") : QStringLiteral("active");

                    updateStep(mergedSessionId, ci, st, pct,

                               ds->mcStepDone[ci], ds->mcStepTotal[ci]);

                    if (pct < 100) allDone = false;

                } else {

                    // mcStepTotal is 0 — this category may be genuinely empty, or the
                    // downloader hasn't populated it yet (MC still in early download).
                    // Either way, don't assume all downloads are done — let
                    // verifyProgressChanged / activateVerifyOnDownloadsDone activate
                    // the verify step when the downloader genuinely enters that phase.
                    allDone = false;

                }

            }

            // When all 3 download steps reach 100%, proactively show verify step (index 3)

            // to avoid a blank gap before the downloader enters the verify phase.

            if (allDone) {

                int verifyIdx = 3;

                QVariantMap vstep = ds->steps.value(verifyIdx).toMap();

                if (verifyIdx < ds->steps.size() && !vstep.value("show").toBool()) {

                    showStep(mergedSessionId, verifyIdx);

                    updateStep(mergedSessionId, verifyIdx, QStringLiteral("active"), 0,

                               0, ds->mcBytesAll);

                    qCInfo(logVersion) << QStringLiteral("提前显示MC验证步骤 session=%1").arg(mergedSessionId);

                }

            }

        }

        // ── merged 卡片进度统一走步骤管线加权（2026-08-05）──

        // 旧实现（已废弃）：mcRaw = 0.5×支持库 + 0.5×资源、mlRaw 加载器进度，

        // raw = (mcRaw+mlRaw)/2 写 smoothProgress——与下方 primaryVersionId 段的

        // grandTotal 公式（含 cat0、无加载器时 0.5 封顶）互相覆盖，两套口径打架，

        // 主版本与其他版本进度算法不一致。现 merged 卡片 progress = totalProgress()

        // （步骤管线加权，与纯 MC 同构；步骤 1 支持库含 client.jar，天然计入）。



    }




    // ── Pure MC: route category progress into ds->steps via updateStep ──
    if (mergedSessionId.isEmpty()) {
        auto* pureDs = dlSession(versionId);
        if (pureDs && !pureDs->isMerged() && pureDs->steps.size() >= 4) {
            auto& st2 = m_dlStates[versionId];
            bool verifying = (st2.phase == tr("校验中..."));
            if (!verifying) {
                // Step 0 (JSON): mark completed once any bytes flow
                if (st2.bytesDl > 0) {
                    QVariantMap step0 = pureDs->steps[0].toMap();
                    if (step0["status"].toString() != QStringLiteral("completed")) {
                        updateStep(versionId, 0, QStringLiteral("completed"), 100, st2.catBytesDl[0], st2.catBytesTotal[0]);
                    }
                }
                // Step 1 (libraries): category index 1
                {
                    QString st1;
                    if (st2.catBytesTotal[1] <= 0) {
                        // 总量未统计（阶段 A 未完成）→ pending 0%，不臆断完成
                        //（旧逻辑 bytesDl>0 就显示 completed/100%——bytesDl 是全局
                        // 下载字节，其他步骤在下载也会 >0 → 步骤创建瞬间误显 100%）
                        st1 = QStringLiteral("pending");
                    } else {
                        st1 = (st2.catBytesDl[1] >= st2.catBytesTotal[1]) ? QStringLiteral("completed") : QStringLiteral("active");
                    }
                    int raw1 = st2.catBytesTotal[1] > 0 ? (int)(st2.catBytesDl[1] * 100 / st2.catBytesTotal[1]) : 0;
                    if (raw1 > 100)
                        qCWarning(logVersion) << QStringLiteral("[pctOverflow] ver=%1 step=1 rawPct=%2 dl=%3KB total=%4KB")
                            .arg(versionId).arg(raw1).arg(st2.catBytesDl[1]/1024).arg(st2.catBytesTotal[1]/1024);
                    int pct1 = qMin(raw1, 100);
                    updateStep(versionId, 1, st1, pct1, st2.catBytesDl[1], st2.catBytesTotal[1]);
                }
                // Step 2 (assets): category index 2
                {
                    QString st2s;
                    if (st2.catBytesTotal[2] <= 0) {
                        st2s = QStringLiteral("pending");
                    } else {
                        st2s = (st2.catBytesDl[2] >= st2.catBytesTotal[2]) ? QStringLiteral("completed") : QStringLiteral("active");
                    }
                    int raw2 = st2.catBytesTotal[2] > 0 ? (int)(st2.catBytesDl[2] * 100 / st2.catBytesTotal[2]) : 0;
                    if (raw2 > 100)
                        qCWarning(logVersion) << QStringLiteral("[pctOverflow] ver=%1 step=2 rawPct=%2 dl=%3KB total=%4KB")
                            .arg(versionId).arg(raw2).arg(st2.catBytesDl[2]/1024).arg(st2.catBytesTotal[2]/1024);
                    int pct2 = qMin(raw2, 100);
                    updateStep(versionId, 2, st2s, pct2, st2.catBytesDl[2], st2.catBytesTotal[2]);
                }
            }
        }
    }



    if (versionId == primaryVersionId()) {

        // speed comes from DownloadSession

        // （m_installBytesDl/Total 由 syncPrimaryProgress 统一两段式折算，2026-08-05）




        // ── 卡片总进度统一（2026-08-05）──

        // 旧公式 B（grandTotal 字节加权 + 无加载器 0.5 封顶）已废弃：与公式 A

        // 双写覆盖 smoothProgress，主版本/次版本口径不一致。merged 卡片进度

        // 由步骤管线加权（totalProgress）驱动，见 updateCardFromSession。




        // ── Route MC step progress to ALL merged session pipelines ──
        for (auto sit = m_downloadSessions.begin(); sit != m_downloadSessions.end(); ++sit) {
            auto* mDs = dlSession(sit.key());
            if (!mDs || !mDs->isMerged() || mDs->mcVersion != versionId) continue;

            auto& mst = m_dlStates[versionId];
            bool mVerifying = (mst.phase == tr("校验中..."));
            if (!mVerifying && !mDs->isFailed() && mDs->steps.size() >= 4) {
                if (mst.bytesDl > 0) {
                    auto step0map = mDs->steps[0].toMap();
                    if (step0map["status"].toString() != QStringLiteral("completed")) {
                        updateStep(sit.key(), 0, QStringLiteral("completed"), 100,
                                   mst.catBytesDl[0], mst.catBytesTotal[0]);
                    }
                }
                {
                    QString s1 = (mst.catBytesTotal[1] <= 0)
                        ? QStringLiteral("pending")
                        : ((mst.catBytesDl[1] >= mst.catBytesTotal[1]) ? QStringLiteral("completed") : QStringLiteral("active"));
                    int mraw1 = mst.catBytesTotal[1] > 0 ? (int)(mst.catBytesDl[1] * 100 / mst.catBytesTotal[1]) : 0;
                    if (mraw1 > 100)
                        qCWarning(logVersion) << QStringLiteral("[pctOverflow:M] ver=%1 step=1 rawPct=%2 dl=%3KB total=%4KB")
                            .arg(sit.key()).arg(mraw1).arg(mst.catBytesDl[1]/1024).arg(mst.catBytesTotal[1]/1024);
                    updateStep(sit.key(), 1, s1, qMin(mraw1, 100),
                        mst.catBytesDl[1], mst.catBytesTotal[1]);
                }
                {
                    QString s2 = (mst.catBytesTotal[2] <= 0)
                        ? QStringLiteral("pending")
                        : ((mst.catBytesDl[2] >= mst.catBytesTotal[2]) ? QStringLiteral("completed") : QStringLiteral("active"));
                    int mraw2 = mst.catBytesTotal[2] > 0 ? (int)(mst.catBytesDl[2] * 100 / mst.catBytesTotal[2]) : 0;
                    if (mraw2 > 100)
                        qCWarning(logVersion) << QStringLiteral("[pctOverflow:M] ver=%1 step=2 rawPct=%2 dl=%3KB total=%4KB")
                            .arg(sit.key()).arg(mraw2).arg(mst.catBytesDl[2]/1024).arg(mst.catBytesTotal[2]/1024);
                    updateStep(sit.key(), 2, s2, qMin(mraw2, 100),
                        mst.catBytesDl[2], mst.catBytesTotal[2]);
                }
            }

            // ── 卡片进度统一（2026-08-05）──
            // merged 卡片 progress 改由步骤管线加权驱动（totalProgress），
            // 此处不再写 smoothProgress（旧的字节 EMA 口径已废弃）。
        }



        if (m_installPhase != tr("校验中...")) {

            setInstallPhase(tr("下载中..."));

        }


    }

}



void VersionBackend::updateDownloadFile(const QString& versionId,

                                        const QString& url,

                                        const QString& fileName,

                                        qint64 received,

                                        qint64 total,

                                        const QString& savePath)

{

    // Silently ignore stale queued signals from a cancelled download.
    // Qt QueuedConnection delivers already-queued events even after disconnect().
    if (m_userCancelledIds.contains(versionId)) return;

    auto& st = m_dlStates[versionId];

    st.file = fileName;



    // ── Determine category from downloader's task-group mapping ──
    //    VersionDownloader::collectTasks() populates m_fileCategory[savePath] = cat
    //    for every file in the download task list. Files downloaded outside the task
    //    list (e.g. asset index via HttpClient) have no mapping → cat=-1 → ignored.
    //    This ensures numerator and denominator come from the same task grouping.

    int cat = -1;
    if (auto* dl = m_downloaders.value(versionId))
        cat = dl->fileCategory(savePath);
    if (cat < 0)
        qCInfo(logVersion) << QStringLiteral("[catNoMap] ver=%1 path=%2").arg(versionId).arg(savePath);


    if (versionId == primaryVersionId()) {

            }



    // ── Per-category done-byte tracking for DlState (version cards) ──

    // Denominator (catBytesTotal) comes from progressChanged->categoryTotalBytes()

    if (cat >= 0 && cat <= 2) {

        // ── Ensure catBytesTotal is set (from downloader task-group totals) ──
        //    progressChanged may fire later; set it here ASAP so numerator/denominator match.
        if (st.catBytesTotal[cat] <= 0) {
            if (auto* dl = m_downloaders.value(versionId)) {
                qint64 ct = dl->categoryTotalBytes(cat);
                if (ct > 0)
                    st.catBytesTotal[cat] = ct;
            }
        }

        qint64 catDone = st.catBytesDoneBase[cat] + received;

        if (received >= total && total > 0) {

            // ── Dedup: only count each file once ──
            //    The downloader may emit fileProgress with received==total multiple times
            //    for the same file (chunked downloads, retries). Track by savePath.
            bool firstTime = !st.catBytesCountedPaths.contains(savePath);

            if (firstTime) {
                st.catBytesDoneBase[cat] += total;
                st.catBytesCountedPaths.insert(savePath);
            }

            catDone = st.catBytesDoneBase[cat];

            // Log completed file (throttled: only every 20th file or files > 1MB)
            // Avoids flooding the UI thread with 5000+ QML binding updates from DebugLogger
            if (total > 1024 * 1024 || (st.logFileCounter++ % 20) == 0)
                emit logMessage(QStringLiteral("[下载] ") + fileName + QStringLiteral(" (%1 KB)").arg(total/1024));



        }

        // Use max() so in-flight progress during download completion doesn't get
        // overwritten by a later fileProgress with smaller received (DEDUP or stale signal).
        // Clamp at catBytesTotal to prevent >100% overflow, with WARN when mismatch.
        if (st.catBytesTotal[cat] > 0 && catDone > st.catBytesTotal[cat]) {
            qCWarning(logVersion) << QStringLiteral("[catOverflow] ver=%1 cat=%2 dl=%3KB > total=%4KB file=%5 dedup=%6")
                .arg(versionId).arg(cat).arg(catDone/1024).arg(st.catBytesTotal[cat]/1024).arg(fileName)
                .arg(st.catBytesCountedPaths.contains(savePath));
            catDone = st.catBytesTotal[cat];
        }
        st.catBytesDl[cat] = qMax(st.catBytesDl[cat], catDone);



        qCDebug(logVersion).noquote()

            << QString("[catDl] version=%1 cat=%2 dl=%3/%4KB (%5%) file=%6")

               .arg(versionId).arg(cat)

               .arg(catDone/1024).arg(st.catBytesTotal[cat]/1024)

               .arg(st.catBytesTotal[cat] > 0 ? catDone * 100 / st.catBytesTotal[cat] : 0)

               .arg(fileName);

    }



    // ── Merged install: route MC download phase to steps 0-2 ──

    QString mergedSessionId;

    for (auto it = m_downloadSessions.begin(); it != m_downloadSessions.end(); ++it) {

        auto* d = dlSession(it.key());

        if (d && d->isMerged() && d->mcVersion == versionId) {

            mergedSessionId = it.key();

            break;

        }

    }



    if (!mergedSessionId.isEmpty()) {

        if (cat >= 0 && cat <= 2) {

            ensureSession(mergedSessionId);

            auto* ds = dlSession(mergedSessionId);            // Use per-category partial-progress accounting (includes in-flight file),

            // same as total progress numerator, so sub-steps and total bar stay in lockstep.

            ds->mcStepDone[cat] = st.catBytesDl[cat];

            qint64 after = ds->mcStepDone[cat];

            qint64 ct = ds->mcStepTotal[cat];

            if (ct > 0) {

                // Per-category step progress: debug-only (fires on every file progress update)
                qCDebug(logVersion) << QStringLiteral("下载步骤 cat=%1 文件=%2 总计=%3KB 已下载=%4/%5KB (%6%)")

                       .arg(cat).arg(fileName).arg(total/1024)

                       .arg(after/1024).arg(ct/1024)

                       .arg(after * 100 / ct);

            }

        }

    }



    // Unified: check whether all 3 download categories are done

    activateVerifyOnDownloadsDone(versionId);

}



void VersionBackend::startNextFromQueue()

{

    while (m_activeCount < MAX_CONCURRENT && !m_installQueue.isEmpty()) {

        QString nextId = m_installQueue.dequeue();

        qCDebug(logLaunch) << "[DOWNLOAD] dequeue=" << nextId << " remaining=" << m_installQueue.size();

        emit downloadQueueChanged();

        emit logMessage(tr("▶ 开始队列中下一个版本: %1").arg(nextId));

        // Direct recursive call — installVersion will enqueue again if still full

        QTimer::singleShot(200, this, [this, nextId]() {

            installVersion(nextId);

        });

    }

}



// ============================================================

// VerifyWorker — background SHA1 verification

// ============================================================



QString VersionBackend::VerifyWorker::sha1FileFast(const QString& filePath) {

    QFile f(filePath);

    if (!f.open(QIODevice::ReadOnly)) return {};

    QCryptographicHash hash(QCryptographicHash::Sha1);

    // Read in 64KB chunks to avoid memory spikes on large files

    while (!f.atEnd()) {

        hash.addData(f.read(65536));

    }

    return QString::fromLatin1(hash.result().toHex());

}



void VersionBackend::VerifyWorker::process() {

    const int REPORT_EVERY = 5;  // report every 5 files for smooth progress

    m_failed = 0;

    m_failedFiles.clear();

    m_failedPaths.clear();



    for (int i = 0; i < m_items.size(); ++i) {

        // Check cancellation

        if (m_cancelled.loadAcquire()) {

            emit cancelled(i + 1, m_items.size());

            emit finished(false, m_failedFiles, m_failedPaths);

            return;

        }



        const auto& item = m_items[i];



        const QFileInfo fi(item.path);

        if (!fi.exists() || !fi.isFile()) {

            m_failed++;

            m_failedFiles.append(item.name + tr(" (缺失)"));

            m_failedPaths.append(item.path);

        } else if (!item.sha1.isEmpty()) {

            QString actual = sha1FileFast(item.path);

            if (actual.compare(item.sha1, Qt::CaseInsensitive) != 0) {

                m_failed++;

                m_failedFiles.append(item.name + tr(" (校验失败)"));

                m_failedPaths.append(item.path);

            }

        } else if (item.size > 0 && fi.size() != item.size) {

            // 版本 JSON 没给 sha1 时，至少比对大小，避免"只判存在"的假通过
            m_failed++;

            m_failedFiles.append(item.name + tr(" (大小不符)"));

            m_failedPaths.append(item.path);

        }



        // Report every N items OR on the last item

        if ((i + 1) % REPORT_EVERY == 0 || (i + 1) == m_items.size()) {

            emit progressChecked(i + 1, m_items.size());

        }

    }



    bool allPassed = (m_failed == 0);

    emit finished(allPassed, m_failedFiles, m_failedPaths);

}




// ============================================================
// Verify / repair root (merged-aware)
// ============================================================

QString VersionBackend::repairRootFor(const QString& versionId) const
{
    for (auto it = m_mergedContexts.begin(); it != m_mergedContexts.end(); ++it) {
        const auto* ctx = it.value();
        if (ctx->mcVersion == versionId && !ctx->mcDownloadDone && !ctx->tempDir.isEmpty())
            return ctx->tempDir;
    }
    return m_gameDir;
}

void VersionBackend::driveMergedAfterRepair(const QString& versionId)
{
    for (auto it = m_mergedContexts.begin(); it != m_mergedContexts.end(); ++it) {
        auto* ctx = it.value();
        if (ctx->mcVersion != versionId || ctx->mcDownloadDone)
            continue;
        ctx->mcDownloadDone = true;
        // 会话步骤：MC 下载三步 + 校验步骤标记完成
        auto* ds = dlSession(ctx->installId);
        if (ds) {
            ds->mcDownloadDone = true;   // 对齐 ds 标志（fabric 回调检查它）
            ds->mcBytesDl = ds->mcBytesAll;
            for (int i = 0; i < 3 && i < ds->steps.size(); i++)
                updateStep(ctx->installId, i, QStringLiteral("completed"), 100);
            int verifyIdx = 3;
            if (verifyIdx < ds->steps.size() && !ds->optifineJarParallel)
                updateStep(ctx->installId, verifyIdx, QStringLiteral("completed"), 100);
        }
        if (ctx->loaderJarReady)
            proceedToLoaderInstall(ctx->installId);
            // loader 未就绪：不 finishInstall（merged 必有 loader），
            // 等 loader 下载完成回调（检查 ctx->mcDownloadDone → proceedToLoaderInstall）
    }
}

void VersionBackend::verifyVersion(const QString& versionId)
{


    // merged 安装：MC 版本在 tempDir，校验/修复须在该根上进行
    const QString rootDir = repairRootFor(versionId);

    // 记下"这次校验/修复针对哪个版本"：校验报告由 ShadowBackend 落盘，它只拿得到
    // selectedVersion（可能是别的版本），必须能问到这里（verifyTargetId()）。
    m_verifyTargetId = versionId;

    // Guard: 修复进行中不得并发校验（修复会先删文件再下载，边删边读会得到随机结果）
    if (m_repairRunning.loadRelaxed()) {
        m_pendingVerifyId = versionId;
        emit logMessage(tr("正在修复文件，校验已排队，修复完成后自动继续"));
        return;
    }

    // Guard: don't allow concurrent verify

    if (m_verifyThread && m_verifyThread->isRunning()) {

        // 不能静默 return：调用方在等 verifyFinished，会永久挂住。
        // 记下这次请求，等当前校验结束后自动补跑（见校验完成处的排空逻辑）。
        m_pendingVerifyId = versionId;
        emit logMessage(tr("校验已在运行，本次校验排队，完成后自动继续"));

        return;

    }



    // 必须先置 running 再改阶段：installPhaseChanged 是前端 verifyRunningChanged 的唯一来源，
    // 晚置位会让 QML 收到"开始"通知时 isVerifyRunning() 仍为 false，界面进不到校验中。
    m_verifyRunning.storeRelease(1);

    setInstallPhase(tr("校验中"));

    m_repairCancelRequested.storeRelease(0);

    m_verifyCancelled.storeRelease(0);

    m_verifyChecked = 0;

    m_verifyTotal = 0;

    emit verifyStarted();

    qCInfo(logVersion) << QStringLiteral("校验开始 版本=%1").arg(versionId);

    emit logMessage(tr("正在校验版本 %1...").arg(versionId));



    const QString versionDir = rootDir + QStringLiteral("/versions/") + versionId;

    const QString jsonPath = versionDir + QStringLiteral("/") + versionId + QStringLiteral(".json");



    // Load version JSON

    QFile jsonFile(jsonPath);

    if (!jsonFile.open(QIODevice::ReadOnly)) {

        emit logMessage(tr("[失败] 无法读取版本配置: %1").arg(jsonPath));

        setInstallPhase(tr("空闲"));

        emit verifyFinished(false);

        return;

    }



    QJsonParseError parseErr;

    QJsonDocument doc = QJsonDocument::fromJson(jsonFile.readAll(), &parseErr);

    jsonFile.close();



    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {

        emit logMessage(tr("[失败] 版本配置解析失败: %1").arg(parseErr.errorString()));

        setInstallPhase(tr("空闲"));

        emit verifyFinished(false);

        return;

    }



    QJsonObject versionJson = doc.object();



    // ── Phase A: Collect SHA1 expected values, emit progress 0→40% ──

    emit verifyProgress(0, 100);

    emit logMessage(tr("正在收集文件校验信息..."));



    // Count items first for progress estimation

    int estTotal = 2; // client.jar + libraries

    QJsonArray libraries = versionJson.value(QStringLiteral("libraries")).toArray();

    estTotal += libraries.size();

    QJsonObject assetIdx2 = versionJson.value(QStringLiteral("assetIndex")).toObject();

    if (!assetIdx2.isEmpty()) {

        QString idxId2 = assetIdx2.value(QStringLiteral("id")).toString(QStringLiteral("legacy"));

        QString idxPath2 = rootDir + QStringLiteral("/assets/indexes/") + idxId2 + QStringLiteral(".json");

        if (QFileInfo::exists(idxPath2)) {

            QFile idxFile2(idxPath2);

            if (idxFile2.open(QIODevice::ReadOnly)) {

                QJsonDocument idxDoc2 = QJsonDocument::fromJson(idxFile2.readAll());

                idxFile2.close();

                estTotal += idxDoc2.object().value(QStringLiteral("objects")).toObject().size();

            }

        }

    }



    // Collect all expected files and their SHA1 hashes

    QVector<VerifyItem> items;



    // --- client.jar ---

    {

        QJsonObject client = versionJson.value(QStringLiteral("downloads"))

                                     .toObject()

                                     .value(QStringLiteral("client"))

                                     .toObject();

        if (!client.isEmpty()) {

            VerifyItem item;

            item.path = versionDir + QStringLiteral("/") + versionId + QStringLiteral(".jar");

            item.sha1 = client.value(QStringLiteral("sha1")).toString();

            item.size = client.value(QStringLiteral("size")).toInteger(0);

            item.name = versionId + QStringLiteral(".jar");

            items.append(item);

        }

    }



    // --- Libraries ---

    QString libsDir = rootDir + QStringLiteral("/libraries");

    QJsonArray libraries2 = versionJson.value(QStringLiteral("libraries")).toArray();

    for (const QJsonValue& libVal : libraries2) {

        QJsonObject lib = libVal.toObject();



        // Check platform rules — skip if not applicable to Windows

        QJsonArray rules = lib.value(QStringLiteral("rules")).toArray();

        bool allowWindows = true;

        for (const QJsonValue& ruleVal : rules) {

            QJsonObject rule = ruleVal.toObject();

            QString action = rule.value(QStringLiteral("action")).toString();

            QJsonObject os = rule.value(QStringLiteral("os")).toObject();

            QString osName = os.value(QStringLiteral("name")).toString().toLower();
            const QString osArch = os.value(QStringLiteral("arch")).toString().toLower();
            const QJsonObject ruleFeatures = rule.value(QStringLiteral("features")).toObject();

            // allow 规则若限定了 arch 或 features，本机不一定满足 → 保守跳过，避免"缺失"假阳性
            if (action == QStringLiteral("allow") && !osArch.isEmpty() && osArch != QStringLiteral("x86_64")) {

                allowWindows = false;

                break;

            }

            if (action == QStringLiteral("allow") && !ruleFeatures.isEmpty()) {

                allowWindows = false;

                break;

            }

            if (action == QStringLiteral("allow") && !osName.isEmpty() && osName != QStringLiteral("windows")) {

                allowWindows = false;

                break;

            }

            if (action == QStringLiteral("disallow") && (osName.isEmpty() || osName == QStringLiteral("windows"))) {

                allowWindows = false;

                break;

            }

        }

        if (!allowWindows) continue;



        QJsonObject downloads = lib.value(QStringLiteral("downloads")).toObject();



        // Main artifact

        QJsonObject artifact = downloads.value(QStringLiteral("artifact")).toObject();

        if (!artifact.isEmpty()) {

            QString path = artifact.value(QStringLiteral("path")).toString();

            VerifyItem item;

            item.path = libsDir + QStringLiteral("/") + path;

            item.sha1 = artifact.value(QStringLiteral("sha1")).toString();

            item.size = artifact.value(QStringLiteral("size")).toInteger(0);

            item.name = QStringLiteral("libraries/%1").arg(path);

            items.append(item);

        }



        // Native classifiers (Windows)

        QJsonObject classifiers = downloads.value(QStringLiteral("classifiers")).toObject();

        for (auto it = classifiers.begin(); it != classifiers.end(); ++it) {

            if (it.key().toLower().contains(QStringLiteral("natives-windows"))) {

                QJsonObject clsArt = it.value().toObject();

                QString path = clsArt.value(QStringLiteral("path")).toString();

                VerifyItem item;

                item.path = libsDir + QStringLiteral("/") + path;

                item.sha1 = clsArt.value(QStringLiteral("sha1")).toString();

                item.size = clsArt.value(QStringLiteral("size")).toInteger(0);

                item.name = QStringLiteral("libraries/%1").arg(path);

                items.append(item);

            }

        }

    }



    // Progress: libraries collected (~10%)

    emit verifyProgress(10, 100);



    // --- Asset index file itself ---
    // 索引缺失/损坏时，下面的 assets 循环会被静默跳过，用户会看到"全部通过"但资源根本没校验。
    // 先把索引本身作为校验项，让它成为一条明确的失败。
    {
        QJsonObject assetIdxInfo = versionJson.value(QStringLiteral("assetIndex")).toObject();
        if (!assetIdxInfo.isEmpty()) {
            const QString idxIdSelf = assetIdxInfo.value(QStringLiteral("id")).toString(QStringLiteral("legacy"));
            VerifyItem idxItem;
            idxItem.path = rootDir + QStringLiteral("/assets/indexes/") + idxIdSelf + QStringLiteral(".json");
            idxItem.sha1 = assetIdxInfo.value(QStringLiteral("sha1")).toString();
            idxItem.size = assetIdxInfo.value(QStringLiteral("size")).toInteger(0);
            idxItem.name = QStringLiteral("assets/indexes/%1.json").arg(idxIdSelf);
            items.append(idxItem);
        }
    }

    // --- Asset objects (from asset index) ---

    QJsonObject assetIdx = versionJson.value(QStringLiteral("assetIndex")).toObject();

    if (!assetIdx.isEmpty()) {

        QString idxId = assetIdx.value(QStringLiteral("id")).toString(QStringLiteral("legacy"));

        QString idxPath = rootDir + QStringLiteral("/assets/indexes/") + idxId + QStringLiteral(".json");

        if (QFileInfo::exists(idxPath)) {

            QFile idxFile(idxPath);

            if (idxFile.open(QIODevice::ReadOnly)) {

                QJsonDocument idxDoc = QJsonDocument::fromJson(idxFile.readAll());

                idxFile.close();

                QJsonObject objects = idxDoc.object().value(QStringLiteral("objects")).toObject();

                QString objectsDir = rootDir + QStringLiteral("/assets/objects");

                int assetCount = 0;

                int totalAssets = objects.size();

                for (auto it = objects.begin(); it != objects.end(); ++it) {

                    QJsonObject obj = it.value().toObject();

                    QString sha1 = obj.value(QStringLiteral("hash")).toString();

                    QString prefix = sha1.left(2);

                    VerifyItem item;

                    item.path = objectsDir + QStringLiteral("/") + prefix + QStringLiteral("/") + sha1;

                    item.sha1 = sha1;

                    item.size = obj.value(QStringLiteral("size")).toInteger(0);

                    item.name = QStringLiteral("assets/%1").arg(it.key());

                    items.append(item);

                    assetCount++;

                    // Progress during asset collection: 10→40%

                    if (assetCount % 500 == 0 || assetCount == totalAssets) {

                        int pct = 10 + (assetCount * 30 / totalAssets);

                        emit verifyProgress(pct, 100);

                    }

                }

            }

        }

    }



    const int total = items.size();

    m_verifyTotal = total;

    emit logMessage(tr("校验 %1 个文件...").arg(total));



    // ── Phase A complete: emit 40% (collection done, verification about to start) ──

    emit verifyProgress(40, 100);



    // ── Create worker + thread ──

    m_verifyThread = new QThread;

    m_verifyWorker = new VerifyWorker;

    m_verifyWorker->setItems(items);

    m_verifyWorker->moveToThread(m_verifyThread);



    // Progress: forward to QML — Phase B: map 0..total → 40..100%

    connect(m_verifyWorker, &VerifyWorker::progressChecked, this,

            [this](int checked, int total) {

                m_verifyChecked = checked;

                m_verifyTotal = total;

                // Map to 40-100% range

                int pct = total > 0 ? (40 + checked * 60 / total) : 40;

                emit verifyProgress(pct, 100);

            }, Qt::QueuedConnection);



    // Cancelled

    connect(m_verifyWorker, &VerifyWorker::cancelled, this,

            [this](int checked, int total) {

                m_verifyChecked = checked;

                m_verifyTotal = total;

                int pct = total > 0 ? (40 + checked * 60 / total) : 40;

                emit verifyProgress(pct, 100);

                emit logMessage(tr("[警告] 校验已取消"));

                m_verifyRunning.storeRelease(0);

                setInstallPhase(tr("空闲"));

                emit verifyCancelled();

            }, Qt::QueuedConnection);



    // Finished

    connect(m_verifyWorker, &VerifyWorker::finished, this,

            [this](bool allPassed, const QStringList& failedFiles,

                   const QStringList& failedPaths) {

                // ── 取消的校验没有结论 ──
                // worker 取消后仍会补发 finished(false)，旧实现把它当失败走完整失败分支：
                // critical「校验完成 失败=0/5225」、verifyFailedFiles([])（生成一份空报告）、
                // 后端 verifyResultText 被写成"存在损坏/缺失文件"，而面板因为 failedFiles 为空
                // 显示绿色"未发现异常" —— 同一次取消给出两个互相矛盾的状态。
                const bool wasCancelled = (m_verifyCancelled.loadRelaxed() != 0);
                m_verifyCancelled.storeRelease(0);
                // 安装失败后的自动修复正等着这次校验的终态信号（onVersionDownloadFinished →
                // repairVersion 之后靠 verifyFinished 收尾）。那种情况下即使取消也必须发一次，
                // 否则安装卡片永久停在"处理中"。用户手动校验被取消时不发，避免把
                // "存在损坏/缺失文件"写进后端结论。
                const bool pipelineWaiting = !m_autoRepairVersionId.isEmpty();

                if (wasCancelled) {

                    qCInfo(logVersion) << QStringLiteral("校验已取消，不产生结论 版本数=%1").arg(m_verifyTotal);

                    emit logMessage(tr("[警告] 校验已取消，本次没有产生校验结论"));

                } else if (allPassed) {

                    qCInfo(logVersion) << QStringLiteral("校验完成 文件全部通过 数量=%1").arg(m_verifyTotal);

                    emit logMessage(tr("[完成] 校验完成: %1 个文件全部通过").arg(m_verifyTotal));

                } else {

                    int failed = failedFiles.size();

                    qCCritical(logVersion) << QStringLiteral("校验完成 失败=%1/%2").arg(failed).arg(m_verifyTotal);



                    QString detail = failedFiles.join(QStringLiteral(", "));

                    if (detail.length() > 250) {

                        detail = detail.left(250) + QStringLiteral("...");

                    }

                    emit logMessage(tr("[失败] 校验完成: %1/%2 个文件失败").arg(failed).arg(m_verifyTotal));

                    emit logMessage(tr("   失败文件: %1").arg(detail));

                    emit verifyFailedFiles(failedFiles);



                    // Store failed paths for later cleanup

                    m_failedPathsCache = failedPaths;

                }



                // 先交还线程所有权，终态信号的同步接收者可能马上发起下一次校验。
                QThread* thread = m_verifyThread;
                m_verifyThread = nullptr;
                m_verifyWorker = nullptr;
                if (thread) thread->quit();

                // 顺序同理：先清 running 再改阶段，前端才会收到 running=false
                m_verifyRunning.storeRelease(0);

                setInstallPhase(tr("空闲"));

                // 用户取消且没有管线在等：不写 verifyFinished（否则后端结论被写成"存在损坏文件"）；
                // 其余情况（含取消但自动修复在等）必须发，管线终态只能发一次。
                if (!wasCancelled || pipelineWaiting)
                    emit verifyFinished(allPassed);



                // 排空待校验请求（并发守卫期间进来的那个）：不排空就永久挂着
                drainPendingVerify();

            }, Qt::QueuedConnection);



    // Start worker

    connect(m_verifyThread, &QThread::started,

            m_verifyWorker, &VerifyWorker::process);

    connect(m_verifyThread, &QThread::finished,

            m_verifyWorker, &QObject::deleteLater);

    connect(m_verifyThread, &QThread::finished,
            m_verifyThread, &QObject::deleteLater);

    m_verifyThread->start();

}



/// 补发并发守卫期间排队的那次校验（不排空就永远挂在那里）
void VersionBackend::drainPendingVerify()
{
    if (m_pendingVerifyId.isEmpty())
        return;
    const QString pending = m_pendingVerifyId;
    m_pendingVerifyId.clear();
    qCInfo(logVersion) << QStringLiteral("补跑排队的校验 版本=%1").arg(pending);
    QTimer::singleShot(0, this, [this, pending]() { verifyVersion(pending); });
}

void VersionBackend::cancelVerify()

{

    if (m_verifyWorker) {

        m_verifyWorker->cancel();

        // 标记"本次是取消"：worker 取消后仍会补发一次 finished(false)，
        // 不标记就会被当成"校验失败"上报（见 verifyVersion 的 finished 处理）。
        m_verifyCancelled.storeRelease(1);

        m_verifyRunning.storeRelease(0);

        emit logMessage(tr("正在取消校验..."));

    }

    // 主动取消 = 用户不想再校验了：并发守卫排队进来的"补跑"请求必须一起丢掉。
    // 否则取消后后端会立刻补跑一遍完整校验（实测日志：取消 → 校验完成 → 补跑排队的校验 →
    // 校验开始），用户看到的是"点了取消却又跑了一遍"。
    if (!m_pendingVerifyId.isEmpty()) {
        qCInfo(logVersion) << QStringLiteral("取消校验: 丢弃排队的校验 版本=%1").arg(m_pendingVerifyId);
        m_pendingVerifyId.clear();
    }

    if (m_repairRunning.loadRelaxed()) {
        // 真取消：置标志 + abort 当前请求。pipeline 在 finished 回调里检测到标志后统一收尾，
        // 不再像旧实现那样"界面已取消、后台还在下载并删文件"。
        m_repairCancelRequested.storeRelease(1);
        if (m_repairReply) {
            m_repairReply->abort();
        }
        emit logMessage(tr("正在取消修复..."));
    }

}



// ============================================================

// Version management: clean corrupt files

// ============================================================



void VersionBackend::cleanCorruptVersion(const QString& versionId)

{

    if (m_failedPathsCache.isEmpty()) {

        emit logMessage(tr("没有可清理的校验结果，先执行校验识别损坏文件..."));

        verifyVersion(versionId);

        return;

    }



    int cleaned = 0;

    int removed = 0;



    for (const QString& path : m_failedPathsCache) {

        if (QFileInfo::exists(path)) {

            if (QFile::remove(path)) {

                removed++;

            }

        } else {

            cleaned++; // already gone

        }

    }



    m_failedPathsCache.clear();

    emit logMessage(tr("[清理] 清理完成: 删除 %1 个损坏文件, %2 个文件已不存在")

                        .arg(removed).arg(cleaned));

    emit logMessage(tr("[提示] 请重新下载版本 %1 以恢复缺失文件").arg(versionId));

}



// ============================================================

// Inline repair pipeline: download & verify each failed file

// ============================================================

void VersionBackend::repairVersion(const QString& versionId)
{

    // merged 安装：MC 版本在 tempDir，校验/修复须在该根上进行
    const QString rootDir = repairRootFor(versionId);
    m_verifyTargetId = versionId;   // 修复报告同样要能查到"修的是哪个版本"


    if (m_failedPathsCache.isEmpty()) {

        emit logMessage(tr("没有待修复的文件缓存，正在重新校验..."));

        verifyVersion(versionId);

        return;

    }



    // ── Read version JSON to build file → {sha1, url} lookup ──

    QString jsonPath = rootDir + QStringLiteral("/versions/") + versionId

                       + QStringLiteral("/") + versionId + QStringLiteral(".json");

    QFile jsonFile(jsonPath);

    if (!jsonFile.open(QIODevice::ReadOnly)) {

        emit logMessage(tr("[失败] 无法读取版本 JSON: %1").arg(jsonPath));

        emit verifyFinished(false);

        return;

    }

    QJsonParseError parseErr;

    QJsonDocument doc = QJsonDocument::fromJson(jsonFile.readAll(), &parseErr);

    jsonFile.close();

    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {

        emit logMessage(tr("[失败] 版本 JSON 解析失败: %1").arg(parseErr.errorString()));

        emit verifyFinished(false);

        return;

    }

    QJsonObject versionJson = doc.object();



    // Build a struct for each repair target

    struct RepairTarget {

        QString filePath;      // absolute filesystem path to write

        QString primaryUrl;    // BMCLAPI (or preferred mirror)

        QString fallbackUrl;   // Mojang official

        QString sha1;          // expected SHA-1 hash (empty for client.jar without sha1)

        qint64 size = 0;       // 期望字节数（用于字节级进度，0 = 未知）

    };

    QList<RepairTarget> targets;



    // Helper: get DownloadSourcePolicy from parent (ShadowBackend)

    DownloadSourcePolicy fileSource = DownloadSourcePolicy::PreferMirror;

    auto* sb = qobject_cast<ShadowBackend*>(parent());

    if (sb)

        fileSource = static_cast<DownloadSourcePolicy>(sb->fileDownloadSource());



    // Mirror base URLs

    const QString bmclapiLibBase  = QStringLiteral("https://bmclapi2.bangbang93.com/maven");

    const QString mojangLibBase   = QStringLiteral("https://libraries.minecraft.net");

    const QString bmclapiResBase  = QStringLiteral("https://bmclapi2.bangbang93.com/assets");

    const QString mojangResBase   = QStringLiteral("https://resources.download.minecraft.net");

    const QString bmclapiJarHost  = QStringLiteral("bmclapi2.bangbang93.com");



    const QString libsDir    = rootDir + QStringLiteral("/libraries");

    const QString objectsDir = rootDir + QStringLiteral("/assets/objects");

    const QString versionDir = rootDir + QStringLiteral("/versions/") + versionId;



    // 1) client.jar

    {

        QJsonObject client = versionJson.value(QStringLiteral("downloads")).toObject()

                                        .value(QStringLiteral("client")).toObject();

        QString jarPath = versionDir + QStringLiteral("/") + versionId + QStringLiteral(".jar");

        if (m_failedPathsCache.contains(jarPath)) {

            QString sha1 = client.value(QStringLiteral("sha1")).toString();

            QString origUrl = client.value(QStringLiteral("url")).toString();

            QString primary, fallback;

            if (fileSource == DownloadSourcePolicy::PreferOfficial) {

                primary = origUrl;

                fallback = QStringLiteral("https://%1/version/%2/%2.jar").arg(bmclapiJarHost, versionId);

            } else {

                primary = QStringLiteral("https://%1/version/%2/%2.jar").arg(bmclapiJarHost, versionId);

                fallback = origUrl;

            }

            targets.append({jarPath, primary, fallback, sha1,
                            client.value(QStringLiteral("size")).toInteger(0)});

        }

    }



    // 2) Libraries

    {

        QJsonArray libs = versionJson.value(QStringLiteral("libraries")).toArray();

        for (const QJsonValue& libVal : libs) {

            QJsonObject lib = libVal.toObject();

            QJsonObject artifact = lib.value(QStringLiteral("downloads")).toObject()

                                     .value(QStringLiteral("artifact")).toObject();

            if (artifact.isEmpty()) continue;

            QString relPath = artifact.value(QStringLiteral("path")).toString();

            if (relPath.isEmpty()) continue;

            QString fullPath = libsDir + QStringLiteral("/") + relPath;

            if (!m_failedPathsCache.contains(fullPath)) continue;



            QString sha1 = artifact.value(QStringLiteral("sha1")).toString();

            QString mojangUrl = artifact.value(QStringLiteral("url")).toString();

            QString bmclapiUrl = bmclapiLibBase + QStringLiteral("/") + relPath;



            QString primary, fallback;

            if (fileSource == DownloadSourcePolicy::PreferOfficial) {

                primary = mojangUrl;

                fallback = bmclapiUrl;

            } else {

                primary = bmclapiUrl;

                fallback = mojangUrl.isEmpty() ? bmclapiUrl : mojangUrl;

            }

            targets.append({fullPath, primary, fallback, sha1,
                            artifact.value(QStringLiteral("size")).toInteger(0)});

        }

        // ── natives classifiers ──
        // 校验阶段会检查 natives-windows*，修复阶段也必须能补；否则失败项永远匹配不到下载目标，
        // 会落入下面的 targets.isEmpty() 分支反复重校验（死循环）。
        for (const QJsonValue& libVal2 : libs) {
            QJsonObject lib2 = libVal2.toObject();
            QJsonObject cls = lib2.value(QStringLiteral("downloads")).toObject()
                                 .value(QStringLiteral("classifiers")).toObject();
            if (cls.isEmpty()) continue;

            for (auto it2 = cls.constBegin(); it2 != cls.constEnd(); ++it2) {
                if (!it2.key().toLower().contains(QStringLiteral("natives-windows"))) continue;

                QJsonObject cArt = it2.value().toObject();
                QString cPath = cArt.value(QStringLiteral("path")).toString();
                if (cPath.isEmpty()) continue;

                QString cFull = libsDir + QStringLiteral("/") + cPath;
                if (!m_failedPathsCache.contains(cFull)) continue;

                QString cSha1 = cArt.value(QStringLiteral("sha1")).toString();
                QString cMojang = cArt.value(QStringLiteral("url")).toString();
                QString cBmcl = bmclapiLibBase + QStringLiteral("/") + cPath;
                QString cPri;
                QString cFb;
                if (fileSource == DownloadSourcePolicy::PreferOfficial) {
                    cPri = cMojang;
                    cFb  = cBmcl;
                } else {
                    cPri = cBmcl;
                    cFb  = cMojang.isEmpty() ? cBmcl : cMojang;
                }
                targets.append({cFull, cPri, cFb, cSha1,
                                cArt.value(QStringLiteral("size")).toInteger(0)});
            }
        }

    }



    // 2.5) Asset index file itself
    // 索引丢了 → 资源清单也就没了，下面 assets 循环根本无法展开。
    // 但 version.json 的 assetIndex 节点自带 url/sha1，所以索引是可自愈的：
    // 先把它补回来，再重新校验即可拿到完整清单。
    {
        QJsonObject assetIdxMeta = versionJson.value(QStringLiteral("assetIndex")).toObject();
        if (!assetIdxMeta.isEmpty()) {
            const QString idxIdMeta = assetIdxMeta.value(QStringLiteral("id")).toString(QStringLiteral("legacy"));
            QString idxFilePath = rootDir + QStringLiteral("/assets/indexes/") + idxIdMeta + QStringLiteral(".json");
            if (m_failedPathsCache.contains(idxFilePath)) {
                QString idxSha1 = assetIdxMeta.value(QStringLiteral("sha1")).toString();
                QString idxOfficial = assetIdxMeta.value(QStringLiteral("url")).toString();
                // piston-meta 的 TLS 在部分网络下握手失败，官方等价主机 launchermeta 更稳
                idxOfficial.replace(QStringLiteral("piston-meta.mojang.com"),
                                    QStringLiteral("launchermeta.mojang.com"));
                // BMCLAPI 的索引路径是 /v1/packages/<sha1>/<id>.json（不是 /assets/indexes/，实测 404）
                QString idxMirror = idxSha1.isEmpty()
                        ? QString()
                        : QStringLiteral("https://bmclapi2.bangbang93.com/v1/packages/%1/%2.json")
                              .arg(idxSha1, idxIdMeta);
                QString iPri, iFb;
                if (fileSource == DownloadSourcePolicy::PreferOfficial) {
                    iPri = idxOfficial;
                    iFb  = idxMirror;
                } else {
                    iPri = idxMirror;
                    iFb  = idxOfficial.isEmpty() ? idxMirror : idxOfficial;
                }
                if (!iPri.isEmpty()) {
                    targets.append({idxFilePath, iPri, iFb, idxSha1,
                                    assetIdxMeta.value(QStringLiteral("size")).toInteger(0)});
                }
            }
        }
    }

    // 3) Assets (from the asset index)

    {

        QJsonObject assetIdx = versionJson.value(QStringLiteral("assetIndex")).toObject();

        QString idxId = assetIdx.value(QStringLiteral("id")).toString(QStringLiteral("legacy"));

        if (!idxId.isEmpty()) {

            QString idxPath = rootDir + QStringLiteral("/assets/indexes/") + idxId + QStringLiteral(".json");

            QFile idxFile(idxPath);

            if (idxFile.open(QIODevice::ReadOnly)) {

                QJsonDocument idxDoc = QJsonDocument::fromJson(idxFile.readAll());

                idxFile.close();

                if (idxDoc.isObject()) {

                    QJsonObject objects = idxDoc.object().value(QStringLiteral("objects")).toObject();

                    for (auto it = objects.begin(); it != objects.end(); ++it) {

                        QJsonObject obj = it.value().toObject();

                        QString sha1 = obj.value(QStringLiteral("hash")).toString();

                        if (sha1.isEmpty()) continue;

                        QString prefix = sha1.left(2);

                        QString assetPath = objectsDir + QStringLiteral("/") + prefix + QStringLiteral("/") + sha1;

                        if (!m_failedPathsCache.contains(assetPath)) continue;



                        QString primary, fallback;

                        if (fileSource == DownloadSourcePolicy::PreferOfficial) {

                            primary = mojangResBase + QStringLiteral("/") + prefix + QStringLiteral("/") + sha1;

                            fallback = bmclapiResBase + QStringLiteral("/") + prefix + QStringLiteral("/") + sha1;

                        } else {

                            primary = bmclapiResBase + QStringLiteral("/") + prefix + QStringLiteral("/") + sha1;

                            fallback = mojangResBase + QStringLiteral("/") + prefix + QStringLiteral("/") + sha1;

                        }

                        targets.append({assetPath, primary, fallback, sha1,
                                        obj.value(QStringLiteral("size")).toInteger(0)});

                    }

                }

            }

        }

    }



    // If targets are empty (paths don't match version JSON), fallback to verify

    if (targets.isEmpty()) {
        // 旧实现直接 re-verify，会与同一批失败文件形成死循环（校验失败 → 修复 → 又校验失败）。
        // 现在把"修不了的文件"逐条报出来，让界面能显示原因而不是无限转圈。
        const int unmatched = m_failedPathsCache.size();
        emit logMessage(tr("[失败] %1 个文件在版本元数据中找不到下载地址，无法自动修复").arg(unmatched));
        for (const QString& fp : m_failedPathsCache) {
            emit logMessage(tr("   无法修复: %1").arg(fp));
        }
        m_repairRunning.storeRelease(0);
        emit repairRunningChanged();
        setInstallPhase(tr("空闲"));
        emit verifyFinished(false);
        return;
    }



    // ── 不预先删除损坏文件 ──
    // 旧实现"先删再下"，一旦下载全失败文件就彻底没了，且无法回退。
    // 新实现下载到 <path>.part，SHA1 通过后才原子替换（见下载完成处）。
    emit logMessage(tr("[修复] 开始修复 %1 个文件").arg(targets.size()));



    // ── Inline download pipeline ──

    m_verifyRunning.storeRelease(1);

    m_repairCancelRequested.storeRelease(0);

    m_repairRunning.storeRelease(1);

    emit repairRunningChanged();

    setInstallPhase(tr("修复中..."));

    m_verifyChecked = 0;

    m_verifyTotal = targets.size();

    emit verifyStarted();

    emit verifyProgress(m_verifyChecked, m_verifyTotal);



    // ── Sequential download pipeline（带超时/重试/真取消/字节进度/原子落盘）──

    struct RepairState : public QObject {
        int index = 0;
        int failCount = 0;
        int attempt = 0;              // 当前文件已尝试次数（前 2 次主源，后 2 次备源）
        bool finishing = false;
        qint64 bytesTotal = 0;
        qint64 bytesDone = 0;
        QStringList remainingFailed;
        VersionBackend* self = nullptr;
        QNetworkAccessManager* nam = nullptr;
        QPointer<QNetworkReply> reply;
        QList<RepairTarget> targets;
        std::function<void()> downloadNext;
        std::function<void()> finishAll;
    };

    auto* state = new RepairState();
    state->self = this;
    state->targets = targets;
    for (const auto& t : targets) {
        state->remainingFailed.append(t.filePath);
        state->bytesTotal += qMax<qint64>(0, t.size);
    }
    state->nam = new QNetworkAccessManager(this);
    // 注：未强制使用系统代理。
    // 实测本机系统代理（127.0.0.1:7897）对 mojang/BMCLAPI 不通（curl --proxy 超时），
    // 而直连可通；强行套系统代理只会让修复更糟。下载失败时下面会输出逐源错误码，
    // 便于判断是网络阻断还是源地址问题。

    // 收尾（只执行一次）
    state->finishAll = [state]() {
        if (state->finishing) return;
        state->finishing = true;

        VersionBackend* self = state->self;
        if (state->reply) {
            state->reply->disconnect();
            state->reply = nullptr;
        }
        if (state->nam) {
            state->nam->deleteLater();
            state->nam = nullptr;
        }

        const bool allPassed = (state->failCount == 0);
        self->m_failedPathsCache = state->remainingFailed;
        self->m_verifyRunning.storeRelease(0);
        self->m_repairRunning.storeRelease(0);
        emit self->repairRunningChanged();
        self->setInstallPhase(tr("空闲"));

        if (allPassed) {
            self->m_failedPathsCache.clear();
            emit self->logMessage(tr("[完成] 修复完成: 全部 %1 个文件已恢复").arg(state->targets.size()));
            emit self->verifyFailedFiles({});
        } else {
            emit self->logMessage(tr("[失败] %1 个文件修复失败，请检查网络后重试")
                                  .arg(state->remainingFailed.size()));
            emit self->verifyFailedFiles(state->remainingFailed);
        }
        emit self->verifyFinished(allPassed);

        // 修复期间排队进来的校验请求（repairRunning 守卫把它记在 m_pendingVerifyId 里）：
        // 只有这里能补发。旧实现只在"校验完成"分支排空，修复路径永不排空 ——
        // 界面提示"修复完成后自动继续"，实际那个校验永远不会再跑。
        self->drainPendingVerify();

        state->deleteLater();
    };

    // 单个文件失败/成功后推进到下一个
    auto advance = [state](bool ok, const QString& msg) {
        VersionBackend* self = state->self;
        if (!ok) {
            state->failCount++;
            emit self->logMessage(msg);
        } else {
            state->remainingFailed.removeOne(state->targets[state->index].filePath);
            emit self->logMessage(msg);
        }
        state->index++;
        state->attempt = 0;
        self->m_verifyChecked = qMin(self->m_verifyChecked + 1, self->m_verifyTotal);
        emit self->verifyProgress(self->m_verifyChecked, self->m_verifyTotal);
        state->downloadNext();
    };

    state->downloadNext = [state, advance]() {
        VersionBackend* self = state->self;

        // 取消：真正停下，不再继续下载/删文件
        if (self->m_repairCancelRequested.loadRelaxed()) {
            if (state->reply) {
                state->reply->disconnect();
                state->reply->abort();
                state->reply = nullptr;
            }
            if (state->nam) {
                state->nam->deleteLater();
                state->nam = nullptr;
            }
            self->m_verifyRunning.storeRelease(0);
            self->m_repairRunning.storeRelease(0);
            emit self->repairRunningChanged();
            self->setInstallPhase(tr("空闲"));
            emit self->logMessage(tr("[警告] 修复已取消"));
            emit self->verifyCancelled();
            emit self->verifyFinished(false);
            state->deleteLater();
            return;
        }

        while (state->index < static_cast<int>(state->targets.size())) {
            const RepairTarget target = state->targets[state->index];
            const QString fileName = QFileInfo(target.filePath).fileName();

            // 每个文件最多 4 次：主源 2 次 + 备源 2 次
            if (state->attempt >= 4) {
                advance(false, tr("[失败] 下载失败: %1").arg(fileName));
                return;
            }

            const bool useFallback = (state->attempt >= 2);
            const QString urlToTry = useFallback ? target.fallbackUrl : target.primaryUrl;

            if (urlToTry.isEmpty()) {
                if (!useFallback) {
                    state->attempt = 2;      // 主源为空，直接跳备源
                    continue;
                }
                advance(false, tr("[失败] 下载失败: %1 (无可用源)").arg(fileName));
                return;
            }

            state->attempt++;
            QDir().mkpath(QFileInfo(target.filePath).absolutePath());

            QNetworkRequest req{QUrl(urlToTry)};
            req.setTransferTimeout(20000);   // 20s 无响应即失败，避免永久挂住
            // Qt6 默认不跟随重定向，BMCLAPI 的索引是 302 跳转 → 显式开启
            req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::NoLessSafeRedirectPolicy);

            auto* reply = state->nam->get(req);
            state->reply = reply;

            // 字节进度（按文件下载进度累加）
            connect(reply, &QNetworkReply::downloadProgress, self,
                    [state](qint64 recv, qint64) {
                emit state->self->repairProgress(state->bytesDone + recv, state->bytesTotal);
            });

            connect(reply, &QNetworkReply::finished, self, [state, reply, target, urlToTry, advance]() {
                VersionBackend* self = state->self;
                reply->deleteLater();
                if (state->reply == reply) state->reply = nullptr;

                if (self->m_repairCancelRequested.loadRelaxed()) {
                    state->downloadNext();
                    return;
                }

                const QString fileName = QFileInfo(target.filePath).fileName();

                if (reply->error() != QNetworkReply::NoError) {
                    emit self->logMessage(tr("[调试] %1 失败: %2 (code=%3)")
                                          .arg(urlToTry, reply->errorString())
                                          .arg(int(reply->error())));
                    // 主源失败 → 下次自动走备源（attempt 已自增）
                    state->downloadNext();
                    return;
                }

                QByteArray data = reply->readAll();

                if (!target.sha1.isEmpty()) {
                    const QString hash = sha1Hex(data);
                    if (hash.compare(target.sha1, Qt::CaseInsensitive) != 0) {
                        state->downloadNext();   // 换源/重试
                        return;
                    }
                } else if (target.size > 0 && data.size() != target.size) {
                    state->downloadNext();
                    return;
                }

                // 原子落盘：先写 .part，成功后再替换，失败不会毁掉原文件
                const QString partPath = target.filePath + QStringLiteral(".part");
                QFile part(partPath);
                bool ok = false;
                if (part.open(QIODevice::WriteOnly)) {
                    ok = (part.write(data) == data.size());
                    part.close();
                }
                if (!ok) {
                    QFile::remove(partPath);
                    advance(false, tr("[失败] 写入文件失败: %1").arg(target.filePath));
                    return;
                }
                QFile::remove(target.filePath);
                if (!QFile::rename(partPath, target.filePath)) {
                    QFile::remove(partPath);
                    advance(false, tr("[失败] 无法写入: %1").arg(target.filePath));
                    return;
                }

                state->bytesDone += qMax<qint64>(0, target.size > 0 ? target.size : data.size());
                emit self->repairProgress(state->bytesDone, state->bytesTotal);
                advance(true, tr("[完成] 已修复: %1").arg(fileName));
            });

            return;   // 等异步完成
        }

        // 全部处理完
        state->finishAll();
    };

    // Kick off

    state->downloadNext();

}



// ============================================================

// Version management: rename

// ============================================================



// 版本 id 会直接拼成 <gameDir>/versions/<id>，只允许单段目录名。
// 与 settings_backend.cpp 的 isSafeVersionId 同源，另加 Windows 非法字符、结尾空格/点
// （Windows 会静默裁掉结尾空格与点，导致真实目录名和函数认为的名字不一致）与长度上限。
bool VersionBackend::isValidVersionName(const QString& id)
{
    if (id.isEmpty() || id.size() > 128) return false;
    if (id == QLatin1String(".") || id == QLatin1String("..")) return false;
    if (id.contains(QLatin1String(".."))) return false;
    static const QString kIllegal = QStringLiteral("\\/:*?\"<>|");
    for (const QChar c : id) {
        if (c.unicode() < 0x20) return false;
        if (kIllegal.contains(c)) return false;
    }
    if (id.endsWith(QLatin1Char(' ')) || id.endsWith(QLatin1Char('.'))) return false;
#ifdef Q_OS_WIN
    // 设备名即使带扩展名也不能作为 Windows 版本目录名。
    static const QRegularExpression reserved(QStringLiteral(R"(^(CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|COM[1-9¹²³]|LPT[1-9¹²³])$)"),
                                             QRegularExpression::CaseInsensitiveOption);
    if (reserved.match(id.section(QLatin1Char('.'), 0, 0).trimmed()).hasMatch()) return false;
#endif
    return true;
}

// 把版本目录里的 <from>.json/.jar 改成 <to>.*，并改写 JSON 的 id 字段。
// 用途：OptiFine 的 QProcess 安装器只按自己的名字产物命名（1.21.4-OptiFine_HD_U_J3），
// 而用户填的安装名才是版本列表/启动要用的名字。旧实现按安装器名复制 → 用户填的名字只剩空壳。
static bool rewireVersionDirToId(const QString& verDir, const QString& fromId, const QString& toId)
{
    if (fromId == toId) return true;
    const QString fromJson = verDir + QLatin1Char('/') + fromId + QStringLiteral(".json");
    const QString toJson = verDir + QLatin1Char('/') + toId + QStringLiteral(".json");
    if (!QFileInfo::exists(fromJson) || QFileInfo::exists(toJson))
        return false;
    QFile jf(fromJson);
    if (!jf.open(QIODevice::ReadOnly)) return false;
    QJsonObject obj = QJsonDocument::fromJson(jf.readAll()).object();
    jf.close();
    if (obj.isEmpty()) return false;
    obj[QStringLiteral("id")] = toId;
    QFile out(toJson);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    const bool wrote = out.write(QJsonDocument(obj).toJson()) > 0;
    out.close();
    if (!wrote) { QFile::remove(toJson); return false; }
    QFile::remove(fromJson);
    const QString fromJar = verDir + QLatin1Char('/') + fromId + QStringLiteral(".jar");
    const QString toJar = verDir + QLatin1Char('/') + toId + QStringLiteral(".jar");
    if (QFileInfo::exists(fromJar) && !QFileInfo::exists(toJar))
        QFile::rename(fromJar, toJar);
    return true;
}

bool VersionBackend::renameVersion(const QString& oldId, const QString& newId)

{

    if (oldId.isEmpty() || newId.isEmpty()) {

        emit logMessage(tr("重命名失败: ID不能为空"));

        return false;

    }



    // 实测（审计 R1）：newId 传 "../zz-audit-version-out" 会把整个版本目录搬到 versions/ 之外，
    // 列表里那个版本凭空消失、文件却留在游戏目录根部 —— 必须先做单段目录名校验。
    if (!isValidVersionName(newId)) {

        emit logMessage(tr("重命名失败: 版本 ID 非法（不能含 \\ / : * ? \" < > | 或 ..，不能以空格/点结尾，最长 128 字符）"));

        return false;

    }



    const QString versionsDir = m_gameDir + QStringLiteral("/versions");

    const QString oldDir = versionsDir + QStringLiteral("/") + oldId;

    const QString newDir = versionsDir + QStringLiteral("/") + newId;



    // 兜底：清理路径后仍必须落在 versions/ 内（防 ".."、盘符、绝对路径）
    if (!QDir::cleanPath(newDir).startsWith(QDir::cleanPath(versionsDir) + QLatin1Char('/'))) {

        emit logMessage(tr("重命名失败: 目标路径越界"));

        return false;

    }



    if (!QDir(oldDir).exists()) {

        emit logMessage(tr("重命名失败: 版本 %1 不存在").arg(oldId));

        return false;

    }



    if (QDir(newDir).exists()) {

        emit logMessage(tr("重命名失败: 目标 %1 已存在").arg(newId));

        return false;

    }



    // Rename directory

    if (!QDir().rename(oldDir, newDir)) {

        emit logMessage(tr("重命名失败: 无法重命名目录"));

        return false;

    }



    // Rename JAR / JSON file inside
    // 旧实现不检查这两次改名的返回值：目录改名成功、文件改名失败时函数仍返回 true，
    // 留下一个"列表里有、启动时找不到配置"的版本。失败就整体回滚。
    bool innerOk = true;

    const QString oldJar = newDir + QStringLiteral("/") + oldId + QStringLiteral(".jar");

    const QString newJar = newDir + QStringLiteral("/") + newId + QStringLiteral(".jar");

    if (QFileInfo::exists(oldJar) && !QFile::rename(oldJar, newJar))

        innerOk = false;



    const QString oldJson = newDir + QStringLiteral("/") + oldId + QStringLiteral(".json");

    const QString newJson = newDir + QStringLiteral("/") + newId + QStringLiteral(".json");

    if (innerOk && QFileInfo::exists(oldJson) && !QFile::rename(oldJson, newJson))

        innerOk = false;



    if (!innerOk) {

        QDir().rename(newDir, oldDir);

        emit logMessage(tr("重命名失败: 无法重命名版本文件，已回滚"));

        return false;

    }



    // 选中项跟着改名：selectedVersion 仍指旧 id 的话，回主页点启动会解析不到版本。
    const bool wasSelected = (m_selectedVersion == oldId);

    if (wasSelected)

        setSelectedVersion(newId);



    emit logMessage(tr("版本已重命名: %1 → %2").arg(oldId, newId));

    refreshInstalled();

    return true;

}



// ============================================================

// Version management: clone

// ============================================================



static bool copyDirRecursive(const QString& srcPath, const QString& dstPath)

{

    QDir srcDir(srcPath);

    if (!srcDir.exists()) return false;



    QDir().mkpath(dstPath);



    for (const QString& entry : srcDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {

        if (!copyDirRecursive(srcPath + QStringLiteral("/") + entry,

                               dstPath + QStringLiteral("/") + entry))

            return false;

    }



    for (const QString& entry : srcDir.entryList(QDir::Files)) {

        QString srcFile = srcPath + QStringLiteral("/") + entry;

        QString dstFile = dstPath + QStringLiteral("/") + entry;

        if (!QFile::copy(srcFile, dstFile)) return false;

    }



    return true;

}



bool VersionBackend::cloneVersion(const QString& sourceId, const QString& newId)

{

    if (sourceId.isEmpty() || newId.isEmpty()) {

        emit logMessage(tr("克隆失败: ID不能为空"));

        return false;

    }



    // 同 renameVersion：newId 直接拼进 versions/<id>，必须先做单段目录名校验
    if (!isValidVersionName(newId)) {

        emit logMessage(tr("克隆失败: 版本 ID 非法（不能含 \\ / : * ? \" < > | 或 ..，不能以空格/点结尾，最长 128 字符）"));

        return false;

    }



    const QString versionsDir = m_gameDir + QStringLiteral("/versions");

    const QString srcDir = versionsDir + QStringLiteral("/") + sourceId;

    const QString dstDir = versionsDir + QStringLiteral("/") + newId;



    if (!QDir(srcDir).exists()) {

        emit logMessage(tr("克隆失败: 源版本 %1 不存在").arg(sourceId));

        return false;

    }



    if (QDir(dstDir).exists()) {

        emit logMessage(tr("克隆失败: 目标 %1 已存在").arg(newId));

        return false;

    }



    // Recursively copy

    if (!copyDirRecursive(srcDir, dstDir)) {

        // 半截目录会被列表当成一个可启动版本（缺 jar/库），必须删掉
        QDir(dstDir).removeRecursively();

        emit logMessage(tr("克隆失败: 复制过程中出错"));

        return false;

    }



    // Rename JAR and JSON inside clone

    const QString oldJar = dstDir + QStringLiteral("/") + sourceId + QStringLiteral(".jar");

    const QString newJar = dstDir + QStringLiteral("/") + newId + QStringLiteral(".jar");

    if (QFileInfo::exists(oldJar)) {

        QFile::rename(oldJar, newJar);

    }



    const QString oldJson = dstDir + QStringLiteral("/") + sourceId + QStringLiteral(".json");

    const QString newJson = dstDir + QStringLiteral("/") + newId + QStringLiteral(".json");

    if (QFileInfo::exists(oldJson)) {

        QFile::rename(oldJson, newJson);

    }



    emit logMessage(tr("版本已克隆: %1 → %2").arg(sourceId, newId));

    refreshInstalled();

    return true;

}



// ============================================================

// Version management: copy version path

// ============================================================



QString VersionBackend::copyVersionPath(const QString& versionId)

{

    const QString path = m_gameDir + QStringLiteral("/versions/") + versionId;



#ifdef Q_OS_WIN

    QClipboard* clipboard = QApplication::clipboard();

    if (clipboard) {

        clipboard->setText(QDir::toNativeSeparators(path));

    }

#endif



    emit logMessage(tr("已复制路径: %1").arg(QDir::toNativeSeparators(path)));

    return QDir::toNativeSeparators(path);

}



// ============================================================

// Mod Loader Installation

// ============================================================



void VersionBackend::installModLoader(const QString& mcVersion, const QString& loaderType,
                                       const QString& loaderVersion, const QString& installName,
                                       const QString& fabricApiVersion,
                                       const QString& fabricApiUrl,
                                       const QString& fabricApiSavePath,
                                       const QString& forgeInstallerSha1,
                                       const QString& forgeInstallerBranch) {
    // Forge Maven 完整版本 ID：整合包依赖里 loaderVersion 已是完整 ID
    // （如 "26.2-65.1.0"，mrpack dependencies.forge 规范）；手动安装传纯版本
    // （如 "65.1.0"）——此时才需要拼 MC 前缀。原实现无条件拼接导致
    // 完整 ID 变成 "26.2-26.2-65.1.0" → forge 下载 404
    QString m_forgeMavenVer = loaderVersion;
    if (!loaderVersion.startsWith(mcVersion + QLatin1Char('-')))
        m_forgeMavenVer = mcVersion + QStringLiteral("-") + loaderVersion;
    if (!forgeInstallerBranch.isEmpty())
        m_forgeMavenVer += QStringLiteral("-") + forgeInstallerBranch;

    // Create MergedInstallContext for this install
    auto* ctx = createMergedContext(installName, mcVersion, loaderType, loaderVersion);
    if (!ctx) return;
    ctx->forgeInstallerBranch = forgeInstallerBranch;

    // ── Merged install: always MC + loader ──
    qDebug() << "[install] Merged install: MC" << mcVersion << "+" << loaderType << loaderVersion;
    // 步骤时序（2026-08-15 现网确认）：主文件(4) → 校验(5) → 安装器库(6) → 安装(7)，
    // 由 LoaderPlan 保证顺序；起步动作统一走 beginLoaderInstall。
    const auto plan = ShadowLauncher::LoaderPlan::make(
        loaderType, loaderType == QStringLiteral("fabric") && !fabricApiUrl.isEmpty());
    auto* ds = beginLoaderInstall(installName, mcVersion, loaderType, loaderVersion, plan);
    if (!ds) return;

    // ── Start MC download ──
    installVersion(mcVersion);
    
    // ── Record ctx under mcVersion for onVersionDownloadFinished routing ──
    // (m_activeIds already checked inside installVersion)

    // ── 先启动 Fabric API 并行下载（2026-08-10 修）──
    // 原实现放在 installFabric() 之后：installFabric 同步阻塞（内部等 finished 信号）→
    // finished handler 执行时 fabricApiPending 还是 false → 步骤 7 被提前标 completed →
    // 加权 1.0 → 卡片变绿一瞬间（实测 17:40:49.023 completed → 49.392 才恢复）；
    // 且 API 下载白白晚启动（未与 Fabric 并行）。提前启动 → 真并行 + 时序正确。
    if (loaderType == QStringLiteral("fabric") && !fabricApiUrl.isEmpty()) {
        auto* ds2 = ensureSession(installName);
        ds2->fabricApiPending = true;
        ds2->fabricApiFinalPath = fabricApiSavePath;
        QString tempDir = QDir::tempPath() + QStringLiteral("/shadow-fabric-api");
        QDir().mkpath(tempDir);
        QString tempApiPath = tempDir + QStringLiteral("/") + QFileInfo(fabricApiSavePath).fileName();
        ds2->fabricApiSavePath = tempApiPath;

        const int apiStepIdx = ds2->steps.size() - 1;   // Fabric API 恒为最后一步
        showStep(installName, apiStepIdx);
        updateStep(installName, apiStepIdx, QStringLiteral("active"), 0);

        auto* apiNam = new QNetworkAccessManager(this);
        QUrl apiUrlObj(fabricApiUrl);
        QNetworkRequest apiReq(apiUrlObj);
        QNetworkReply* apiReply = apiNam->get(apiReq);
        if (auto* actx = m_mergedContexts.value(installName, nullptr))
            actx->fabricApiReply = apiReply;   // 供取消时 abort（回调 capture 裸指针）

        connect(apiReply, &QNetworkReply::downloadProgress, this,
                [this, installName](qint64 recv, qint64 total) {
            int pct = total > 0 ? (int)(recv * 100 / total) : 0;
            auto* dsP = dlSession(installName);
            const int idxP = dsP ? dsP->steps.size() - 1 : 7;
            updateStep(installName, idxP, QStringLiteral("active"), pct);
            if (dsP) {
                qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
                qint64 delta = recv - dsP->fabSpeedLastBytes;
                qint64 timeDelta = nowMs - dsP->fabSpeedLastMs;
                if (delta > 0 && timeDelta >= 200) {
                    dsP->fabSpeed = delta * 1000 / timeDelta;
                    dsP->fabSpeedLastBytes = recv;
                    dsP->fabSpeedLastMs = nowMs;
                }
            }
        });

        connect(apiReply, &QNetworkReply::finished, this, [this, apiReply, apiNam, installName, tempApiPath]() {
            apiReply->deleteLater();
            apiNam->deleteLater();
            if (auto* actx = m_mergedContexts.value(installName, nullptr))
                actx->fabricApiReply = nullptr;
            ensureSession(installName);
            auto* ds = dlSession(installName);
            ds->fabricApiPending = false;
            const int apiIdx = ds->steps.size() - 1;
            if (apiReply->error() != QNetworkReply::NoError) {
                if (auto* actx = mergedContext(installName); actx && actx->failed) {
                    // 取消中：清理临时文件，不再收尾（取消分支已处理卡片与通知）
                    QFile::remove(tempApiPath);
                    return;
                }
                qWarning() << "[install] Fabric API download failed:" << apiReply->errorString();
                updateStep(installName, apiIdx, QStringLiteral("error"), 0);
                setInstallPhase(tr("Fabric API 下载失败"));
                // API 失败也收尾（不带 API），避免封装完成等 API 死等
                auto* mcCtx = mergedContext(installName);
                if (mcCtx && mcCtx->mcDownloadDone && mcCtx->bootstrapperDone) {
                    qCInfo(logVersion) << QStringLiteral("[TRACE-f] API 下载失败，封装已就绪，收尾（不带 API）");
                    finishInstall(installName);
                }
            } else {
                QByteArray data = apiReply->readAll();
                QFile f(tempApiPath);
                if (f.open(QIODevice::WriteOnly)) { f.write(data); f.close(); }
                qDebug() << "[install] Fabric API downloaded to temp:" << tempApiPath << data.size() << "bytes";
                updateStep(installName, apiIdx, QStringLiteral("completed"), 100);
                // 收尾条件：封装完成（bootstrapperDone，installer finished 已跑 copy）才 finishInstall；
                // 封装未完成 → 等 installer finished 路径收尾（那里已检查 fabricApiPending）
                auto* mcCtx = mergedContext(installName);
                qCInfo(logVersion) << QStringLiteral("[TRACE-f] API 完成回调: ctx=%1 mcDone=%2 bootstrapperDone=%3")
                    .arg(mcCtx ? QStringLiteral("yes") : QStringLiteral("NULL"))
                    .arg(mcCtx ? (mcCtx->mcDownloadDone ? 1 : 0) : -1)
                    .arg(mcCtx ? (mcCtx->bootstrapperDone ? 1 : 0) : -1);
                if (mcCtx && mcCtx->mcDownloadDone && mcCtx->bootstrapperDone) {
                    qCInfo(logVersion) << QStringLiteral("[TRACE-f] Fabric API 完成，封装已就绪，收尾");
                    finishInstall(installName);
                } else {
                    qCInfo(logVersion) << QStringLiteral("[TRACE-f] Fabric API 完成，封装未就绪，等待 installer finished 收尾");
                }
            }
        });
    }

    // ── Start loader in parallel ──
    if (loaderType == QStringLiteral("fabric")) {
        ctx->installer->setGameDir(ctx->tempDir);
        ctx->installer->setParallelMode(true);
        ctx->installer->installFabric(mcVersion, loaderVersion, installName);
        return;
    }


    // ── Forge/NeoForge: download installer JAR（按下载源策略选主源，失败走下方 fallback 列表）──
    QString fmv = m_forgeMavenVer;
    QString loaderDlUrl;
    // ── 2026-08-15：加载器主文件下载默认镜像源优先（BMCLAPI）──
    // 不跟随全局 fileSource（那是 MC 下载的源策略，改它会波及夸父/山海经）。
    // 加载器独立策略：镜像先试，失败 fallback 官方——国内网络下官方 maven
    // （maven.neoforged.net / maven.minecraftforge.net）显著拖慢安装。
    // 若后续要开放加载器源设置，在此接入即可（当前固定镜像优先）。
    const bool preferOfficial = false;
    if (loaderType == QStringLiteral("forge")) {
        loaderDlUrl = preferOfficial
            ? QStringLiteral("https://maven.minecraftforge.net/net/minecraftforge/forge/%1/forge-%1-installer.jar").arg(fmv)
            : QStringLiteral("https://bmclapi2.bangbang93.com/maven/net/minecraftforge/forge/%1/forge-%1-installer.jar").arg(fmv);
    } else if (loaderType == QStringLiteral("neoforge")) {
        loaderDlUrl = preferOfficial
            ? QStringLiteral("https://maven.neoforged.net/releases/net/neoforged/neoforge/%1/neoforge-%1-installer.jar").arg(loaderVersion)
            : QStringLiteral("https://bmclapi2.bangbang93.com/maven/net/neoforged/neoforge/%1/neoforge-%1-installer.jar").arg(loaderVersion);
    }

if (!loaderDlUrl.isEmpty()) {
        int loaderDlStepIdx = 4;

        qDebug() << "[Coordinator] Loader download:" << loaderDlUrl;

        // ── 驿道下载（2026-08-07：merged 主文件从裸 QNAM 整合到驿道）──
        // downloadWithReply 下载到临时文件（>4MB 自动分片，驿道内建停滞检测/重试）；
        // 完成回调读入内存 → handleLoaderData（原语义完整保留：进度/100KB 校验/fallback/取消）。
        auto handleLoaderData = [this, installName, loaderType, mcVersion, loaderVersion, forgeInstallerBranch, loaderDlStepIdx, ctx](const QByteArray& data) {
            if (!ctx || ctx->abandoned || ctx->failed) {
                qCInfo(logVersion) << QStringLiteral("[Coordinator] Loader 回调到达时任务已取消，忽略: %1").arg(installName);
                return;
            }
            if (data.size() < 102400) {
                qWarning() << "[Coordinator] Loader download too small:" << data.size();
                updateStep(installName, loaderDlStepIdx, QStringLiteral("failed"), 0, data.size(), 0);
                ctx->failed = true;
                ctx->errorMessage = tr("下载文件异常");
                if (ctx->mcDownloadDone) finalizeMergedFailure(installName, ctx->errorMessage);
                return;
            }
            if (!m_downloadSessions.contains(installName)) {
                // 会话已被取消/销毁：以前静默 return，MC 完成分支会永远等 loader 回调（挂死）。
                qWarning() << "[Coordinator] Loader 回调时会话已失效:" << installName;
                updateStep(installName, loaderDlStepIdx, QStringLiteral("failed"), 0, 0, 0);
                ctx->failed = true;
                ctx->errorMessage = tr("安装会话已失效（可能已取消）");
                ctx->mcDownloadDone = true;
                finishInstall(installName);
                return;
            }

            ensureSession(installName);
            auto* ds = dlSession(installName);
            ds->loaderDownloadData = data;

            updateStep(installName, loaderDlStepIdx, QStringLiteral("completed"), 100, data.size(), data.size());
            // ── 校验步骤按 key 找，不依赖 loaderDlStepIdx+1 ──
            // 当前顺序（LoaderPlan）：主文件(4) → 校验(5) → 安装器库(6) → 安装(7)，
            // 硬编码 +1 一旦顺序调整就会指错步骤。
            // ── 2026-11-06：按 key 找加载器校验步骤，禁止按中文名模糊匹配 ──
            // 旧实现 nm.contains("校验") && !nm.contains("资源")——步骤显示名统一后
            // 基础校验叫"校验游戏文件"（不含"资源"），于是这里误命中 MC 校验(idx=3)：
            // 加载器主文件一下完就把"校验游戏文件"点亮，MC 还在下载，用户看到
            // "MC 未下完但校验已激活"（实测 Forge/NeoForge 必现）。
            const int verifyStep = stepIndexByKey(installName, StepKeys::loaderVerify());
            if (verifyStep >= 0 && ds->steps.size() > verifyStep) {
                showStep(installName, verifyStep);
                updateStep(installName, verifyStep, QStringLiteral("active"), 0);
            }

            ctx->installer->setGameDir(ctx->tempDir);
            ctx->installer->setForgeBranch(forgeInstallerBranch);

            // CRITICAL: feed JAR data to installer BEFORE marking ready
            if (loaderType == QStringLiteral("neoforge")) {
                ctx->installer->installNeoForgeFromData(data, ds->mcVersion, ds->loaderVer, installName);
            } else {
                ctx->installer->installForgeFromData(data, ds->mcVersion, ds->loaderVer, installName);
            }

            // ⚠ 不在此时设 loaderJarReady / 触发 proceedToLoaderInstall：
            // Forge/NeoForge 的 installXxxFromData 是异步的（SHA1 校验走网络 fallback），
            // verify 完成才发 waitingForMC → 那里统一设 loaderJarReady + proceed。
            // 提前设会竞态：MC 已完成时立即 forgeContinueInstall → m_cachedJar 还没缓存 →
            // "没有缓存的 Forge 安装程序，无法继续" → 安装停摆（盘古并行化后 MC 更快，竞态必现）。
        };

        // 单源下载封装（驿道）：临时文件 → 读内存 → done(data) 或 fail
        auto downloadViaYidao = [this, installName, loaderDlStepIdx, ctx](const QString& url,
                                    std::function<void(const QByteArray&)> onData,
                                    std::function<void()> onFail) {
            const QString tmpPath = QDir::tempPath() + QStringLiteral("/sl_loader_")
                + QString::number(QRandomGenerator::global()->generate() % 1000000) + QStringLiteral(".jar");
            auto speedState = QSharedPointer<QPair<qint64,qint64>>::create(0, 0);
            // ── 2026-08-15：主文件下载进行中 → 速度计入卡片 ──
            // 此前聚合条件用 isModLoaderInstalling()，但驿道下载主文件阶段
            // installer 未 running（verify-only 模式）→ 主文件速度恒 0。
            // 显式标志驱动：开始 active，完成/失败回调复位。
            if (auto* ds = dlSession(installName))
                ds->loaderDownloadActive = true;
            // 看门狗必须先于 downloadWithReply 创建，完成回调里立刻停掉它：
            // downloadWithReply 完成后会自动 deleteLater 句柄，若看门狗还活着，
            // 下一个 tick 再解引用 h 就是 UAF（实测整合包完成后 60s 卡死）。
            auto* loaderWatchdog = new QTimer(this);
            loaderWatchdog->setInterval(10000);
            auto wdStopped = QSharedPointer<bool>::create(false);
            auto stopWatchdog = [loaderWatchdog, wdStopped]() {
                if (*wdStopped) return;
                *wdStopped = true;
                loaderWatchdog->stop();
                loaderWatchdog->deleteLater();
            };
            auto downloadFinishedSync = QSharedPointer<bool>::create(false);
            HttpClient::DownloadHandle* h = HttpClient::instance().downloadWithReply(url, tmpPath,
                [this, installName, loaderDlStepIdx, speedState](qint64 recv, qint64 total) {
                    // ── 2026-08-14 修复：进度真实反映下载状态，不提前到 100% ──
                    // 驿道分片下载 recvBytes 是各片累计已收（只增不减），可能因
                    // 分片超额接收（服务器 206 每片略多）超过 total；且完成回调
                    // 触发前下载仍在进行。
                    // 旧实现 qMin(recv*100/total, 100) 会提前显示 100%，但实际
                    // 下载未完成 → UI"100% 迟迟不进下一步"（掩盖而非解决）。
                    // 正确做法：进度按真实比例推进，完成前上限 99%；真正的 100%
                    // 由 handleLoaderData 完成回调置 completed 时触发。
                    qint64 pct = (total > 0) ? qMin(recv * 100 / total, qint64(99)) : 0;
                    if (pct < 0) pct = 0;
                    // ── 2026-08-15：不再传 bytesRecv/bytesTotal ──
                    // StepNode::setByteProgress 会用 recv*100/total 覆盖 percentage，
                    // 驿道分片超额接收时 recv≥total → 显式 pct(99) 被覆盖成 100，
                    // 而 status 仍是 active → UI 显示"100% + 蓝点"永不转完成态
                    // （用户实测"主文件 100% 不转为完成态"）。
                    // 只传显式 pct（完成前上限 99），真正的 100%+completed 由
                    // handleLoaderData 完成回调置位，杜绝"100% 但 active"。
                    updateStep(installName, loaderDlStepIdx, QStringLiteral("active"),
                               static_cast<int>(pct));
                    qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
                    // ── 2026-08-15：累计窗口（同安装器库 rawProgress 修复）──
                    // 原实现每次回调都重置 speedState 锚点 → 驿道进度回调
                    // 频繁（几十 ms 一次），timeDelta 永远 <200ms → instant 恒 0，
                    // mlSpeed 保持旧值 → 主文件速度同样"下载中恒 0"。
                    // 只在算出速度时推进锚点，delta 跨回调累计，每 200ms 出真值。
                    qint64 instant = 0;
                    if (speedState->second > 0) {
                        qint64 delta = recv - speedState->first;
                        qint64 timeDelta = nowMs - speedState->second;
                        if (timeDelta >= 200 && delta > 0) {
                            instant = delta * 1000 / timeDelta;
                            speedState->first = recv;
                            speedState->second = nowMs;
                        }
                    } else {
                        speedState->first = recv;
                        speedState->second = nowMs;
                    }
                    if (auto* ds = dlSession(installName)) {
                        ds->mlBytesDl = recv;
                        ds->mlBytesAll = total;
                        if (instant > 0) ds->mlSpeed = instant;   // 窗口间保持旧值，不写 0
                    }
                },
                [this, installName, tmpPath, ctx, onData, onFail, stopWatchdog, downloadFinishedSync](bool ok, const QString& err) {
                    *downloadFinishedSync = true;
                    stopWatchdog();
                    if (ctx) ctx->loaderDlHandle = nullptr;
                    if (auto* ds = dlSession(installName))
                        ds->loaderDownloadActive = false;   // 2026-08-15 复位
                    // 取消/失败后上下文已废弃：丢弃结果，绝不再触发验证/安装回调
                    // （ctx 与 installer 已标记 abandoned，继续调用会落到悬垂对象上崩溃）
                    if (!ctx || ctx->abandoned || ctx->failed) {
                        QFile::remove(tmpPath);
                        return;
                    }
                    if (!ok) {
                        qWarning() << "[Coordinator] Loader download failed (驿道):" << err;
                        QFile::remove(tmpPath);
                        onFail();
                        return;
                    }
                    QFile f(tmpPath);
                    QByteArray data;
                    if (f.open(QIODevice::ReadOnly)) { data = f.readAll(); f.close(); }
                    QFile::remove(tmpPath);
                    if (data.size() < 102400) { onFail(); return; }
                    onData(data);
                });
            if (ctx) ctx->loaderDlHandle = h;   // 供取消时 abort
            if (*downloadFinishedSync) {
                if (ctx) ctx->loaderDlHandle = nullptr;   // 同步完成时 h 已不再可引用
                return;
            }

            // ── 安装器下载看门狗（2026-11-05 实测卡死修复）──
            // 实测：真实整合包的 Forge 安装器在 8% 后 7 分钟零进展、无 done 回调、
            // 任务永久 busy=true。内层（驿道）虽有分片停滞检测，但探测/首包阶段或回调
            // 链路异常时可能永不返回。编排层兜底：每 10s 看一次已收字节，
            // 连续 6 次（60s）不变 → abort，交给既有 done(false) 链路换源/失败；
            // 总时长 600s 再兜底 abort 一次（避免无限等待）。
            {
                QPointer<HttpClient::DownloadHandle> hGuard(h);
                auto lastBytes = std::make_shared<qint64>(-1);
                auto idle = std::make_shared<int>(0);
                auto ticks = std::make_shared<int>(0);
                connect(loaderWatchdog, &QTimer::timeout, this,
                        [this, hGuard, installName, lastBytes, idle, ticks, stopWatchdog]() {
                    if (hGuard.isNull() || !hGuard->isActive()) { stopWatchdog(); return; }
                    ++(*ticks);
                    qint64 cur = 0;
                    if (auto* ds = dlSession(installName)) cur = ds->mlBytesDl;
                    if (cur == *lastBytes) {
                        if (++(*idle) >= 6 || *ticks >= 60) {
                            qCWarning(logVersion)
                                << QStringLiteral("[追踪] 安装器下载无进展 %1s，abort 并换源: %2")
                                       .arg(*idle * 10).arg(installName);
                            if (!hGuard.isNull()) hGuard->abort();
                            stopWatchdog();
                        }
                    } else {
                        *lastBytes = cur;
                        *idle = 0;
                    }
                });
                loaderWatchdog->start();
            }
        };

        // 主 URL（下载源策略决定官方/镜像）
        downloadViaYidao(loaderDlUrl,
            [handleLoaderData](const QByteArray& data) { handleLoaderData(data); },
            [this, installName, loaderType, loaderVersion, mcVersion, forgeInstallerBranch, loaderDlStepIdx, ctx, downloadViaYidao, handleLoaderData, loaderDlUrl]() {
                // 主 URL 失败 → fallback 链（与主 URL 同一套版本 ID 语义）
                QStringList fallbackUrls;
                if (loaderType == QStringLiteral("forge")) {
                    QString baseVer = loaderVersion;
                    if (!baseVer.startsWith(mcVersion + QLatin1Char('-')))
                        baseVer = mcVersion + QStringLiteral("-") + loaderVersion;
                    // 1.5.2 及更早版本已全部屏蔽（列表层过滤）→ 只需 installer.jar 类别
                    auto addFb = [&](const QString& base, const QString& ver) {
                        fallbackUrls << QStringLiteral("%1/net/minecraftforge/forge/%2/forge-%2-installer.jar").arg(base, ver);
                    };
                    QString branchVer = baseVer;
                    if (!forgeInstallerBranch.isEmpty()) branchVer += QStringLiteral("-") + forgeInstallerBranch;
                    addFb(QStringLiteral("https://bmclapi2.bangbang93.com/maven"), baseVer);
                    addFb(QStringLiteral("https://maven.minecraftforge.net"), branchVer);
                    addFb(QStringLiteral("https://maven.minecraftforge.net"), baseVer);
                } else if (loaderType == QStringLiteral("neoforge")) {
                    // ── 2026-08-15：fallback 补 BMCLAPI 镜像 ──
                    // 此前 NeoForge 主文件 fallback 只有官方 maven.neoforged.net——
                    // 官方源失败时无镜像可退（BMCLAPI 镜像 neoForge 主文件，
                    // 路径同官方）。若主源已走镜像则 fallback 官方；否则镜像先行。
                    const QString rel = QStringLiteral("net/neoforged/neoforge/%1/neoforge-%1-installer.jar").arg(loaderVersion);
                    if (loaderDlUrl.contains(QStringLiteral("bmclapi")))
                        fallbackUrls << QStringLiteral("https://maven.neoforged.net/releases/") + rel;
                    else {
                        fallbackUrls << QStringLiteral("https://bmclapi2.bangbang93.com/maven/") + rel;
                        fallbackUrls << QStringLiteral("https://maven.neoforged.net/releases/") + rel;
                    }
                }

                auto fbIdx = QSharedPointer<int>::create(0);
                auto tryFb = QSharedPointer<std::function<void()>>::create();
                *tryFb = [=]() {
                    if (!ctx || ctx->abandoned || ctx->failed) return;
                    if (*fbIdx >= fallbackUrls.size()) {
                        if (ctx->failed) {
                            // 取消中：不再 fallback / 不再收尾（取消分支已处理卡片与通知）
                            updateStep(installName, loaderDlStepIdx, QStringLiteral("failed"), 0, 0, 0);
                            return;
                        }
                        // ── URL 候选链整体重试 1 轮（对齐夸父「最终兜底重试一轮」语义）──
                        if (ctx->loaderUrlChainRetries < 1) {
                            ctx->loaderUrlChainRetries++;
                            qWarning() << "[Coordinator] Loader download all sources failed, whole-chain retry round" << ctx->loaderUrlChainRetries;
                            emit logMessage(tr("%1 下载失败，正在重试（第 %2 轮）...").arg(loaderType).arg(ctx->loaderUrlChainRetries + 1));
                            updateStep(installName, loaderDlStepIdx, QStringLiteral("active"), 0);
                            *fbIdx = 0;
                            (*tryFb)();
                            return;
                        }
                        qWarning() << "[Coordinator] Loader download FAILED (all fallbacks, retries exhausted)";
                        emit logMessage(QStringLiteral(" %1 下载失败: 所有源均不可用").arg(loaderType));
                        updateStep(installName, loaderDlStepIdx, QStringLiteral("failed"), 0, 0, 0);
                        ctx->failed = true;
                        ctx->errorMessage = tr("所有源均不可用");
                        if (ctx->mcDownloadDone) finalizeMergedFailure(installName, ctx->errorMessage);
                        return;
                    }
                    const QString url = fallbackUrls[(*fbIdx)++];
                    qWarning() << "[Coordinator] Trying fallback:" << url;
                    downloadViaYidao(url,
                        [handleLoaderData](const QByteArray& data) { handleLoaderData(data); },
                        [tryFb]() { (*tryFb)(); });
                };
                (*tryFb)();
            });
    }
}
void VersionBackend::installOptifine(const QString& mcVersion, const QString& optifineVersion,

        const QString& forgeVersion, const QString& installName,

        const QString& bmclType, const QString& bmclPatch) {

    // Create MergedInstallContext
    auto* ctx = createMergedContext(installName, mcVersion, "optifine", optifineVersion);
    if (!ctx) return;

    ctx->installer->setGameDir(ctx->tempDir);
    if (m_isolation && m_isolation->isVersionIsolated(installName)) {
        ctx->installer->setModsDir(m_isolation->getVersionGameDir(installName) + "/mods");
    } else {
        ctx->installer->setModsDir(QString());
    }

    // 公共起步（C 项）：会话复位 + 按 plan 建步骤 + 激活首步 + 进入安装态
    const auto plan = ShadowLauncher::LoaderPlan::make(QStringLiteral("optifine"));
    auto* ds = beginLoaderInstall(installName, mcVersion, QStringLiteral("optifine"), optifineVersion, plan);
    if (!ds) return;
    ds->bmclType = bmclType;
    ds->bmclPatch = bmclPatch;

    ds->optifineJarParallel = true;
    installVersion(mcVersion);
    startOptifineJarParallel(installName, mcVersion, optifineVersion, bmclType, bmclPatch);
}


void VersionBackend::delegateOptifineInstall(const QString& mcVersion, const QString& installName,

                                              const QByteArray& jarData) {

    ensureSession(installName);

    auto* ds = dlSession(installName);
    if (ds) ds->optifineInstallTriggered = true;

    showStep(installName, 4);

    updateStep(installName, 4, QStringLiteral("active"), 0);

    setInstallPhase(tr("安装 OptiFine..."));

    auto* optCtx = mergedContext(installName);

    // ── 临时目录适配：优先用 merged ctx 的 installer（已 setGameDir(tempDir)）──
    // 原实现 createLoaderInstaller + setGameDir(m_gameDir) 绕开了临时目录设计：
    // MC 下载在 tempDir，安装器却在真实 gameDir 找 MC → 找不到 → 安装不进行/产物错位。
    // 用 ctx->installer 后安装产物写 tempDir → createMergedContext 的 finished
    // 连接负责 copy 到真实目录 + finishInstall（与 Fabric 同一收尾链）。
    ModLoaderInstaller* ml = (optCtx && optCtx->installer) ? optCtx->installer
                                                           : createLoaderInstaller(installName);
    if (!ml) return;

    ml->setGameDir(optCtx ? optCtx->tempDir : m_gameDir);

    if (m_isolation && m_isolation->isVersionIsolated(installName)) {

        ml->setModsDir(m_isolation->getVersionGameDir(installName) + "/mods");

    } else {

        ml->setModsDir(QString());

    }



    // Connect BEFORE calling installOptifineFromJar so our callback fires first

    // and updates installName before the main handler emits installComplete

    QMetaObject::Connection* conn = new QMetaObject::Connection;

    *conn = connect(ml, &ModLoaderInstaller::finished, this,

        [this, conn, mcVersion, installName](bool success, const QString&) {

            disconnect(*conn);

            delete conn;

            if (!success) return;

            // flattenOptifineVersion has already deleted the inherited MC version folder.
            // Clear the session's merged state NOW (before the main queued handler runs)
            // so it won't attempt redundant cleanup or trigger a re-download.
            if (auto* ds = dlSession(installName)) {
                ds->setMerged(false);
                ds->mcVersion.clear();
                ds->loaderType.clear();
                ds->loaderVer.clear();
            }

            // ── 扫实际版本文件夹名 + 版本隔离迁移：延后到 Queued copy 之后 ──
            // tempDir 模式下 createMergedContext 的 finished（Queued）先执行 copy
            // （版本文件夹此时才落到真实目录），singleShot(0) 在其后执行才扫得到。
            QTimer::singleShot(0, this, [this, mcVersion, installName]() {
                // Scan versions dir for the actual OptiFine folder name (Problem 3 fix)
                QDir verDir(m_gameDir + "/versions");
                QStringList filters; filters << ("*OptiFine*");
                QStringList found = verDir.entryList(filters, QDir::Dirs | QDir::NoDotAndDotDot);
                QString actualId;
                for (const QString& f : found) {
                    if (f != mcVersion) { actualId = f; break; }
                }
                if (!actualId.isEmpty() && actualId != installName) {
                    emit logMessage(tr("[完成] OptiFine 版本 ID: %1").arg(actualId));
                }
                // Ensure version isolation is properly set up for the new OptiFine version
                if (m_isolation) {
                    m_isolation->migrateToIsolated(actualId.isEmpty() ? installName : actualId);
                }
            });

        }, Qt::DirectConnection);  // DirectConnection ensures we fire before queued handlers



    ml->installOptifineFromJar(jarData, mcVersion, installName, ds->bmclType, ds->bmclPatch);

}



void VersionBackend::startOptifineJarParallel(const QString& installName, const QString& mcVersion,

                                                const QString& optifineVersion,

                                                const QString& bmclType, const QString& bmclPatch) {

    // Download OptiFine JAR in parallel with MC download
    // TrueRace: try BMCLAPI + official concurrently

    ensureSession(installName);


    // Build BMCLAPI URL — normalize type/patch from optifineVersion if needed
    QString filename;
    QString bmclUrl;
    {
        QString t = bmclType;
        QString p = bmclPatch;
        if (t.isEmpty() || p.isEmpty()) {
            if (optifineVersion.startsWith(QStringLiteral("HD_U_"))) {
                t = QStringLiteral("HD_U");
                p = optifineVersion.mid(5);
            } else {
                t = QStringLiteral("HD_U");
                p = optifineVersion;
            }
        }
        bmclUrl = QStringLiteral("https://bmclapi2.bangbang93.com/optifine/%1/%2/%3").arg(mcVersion, t, p);
        filename = QStringLiteral("OptiFine_%1_%2_%3.jar").arg(mcVersion, t, p);
    }

    const QString offUrl = ModLoaderInstaller::resolveOptifineOfficialUrl(filename);

    emit logMessage(tr("并行下载 OptiFine: %1").arg(filename));

    // Shared TrueRace state
    auto won = std::make_shared<bool>(false);
    auto pendingCount = std::make_shared<int>(2);

    auto fireUrl = [this, installName, won, pendingCount](const QString& url, const QString& label) {
        auto* nam = new QNetworkAccessManager(this);
        auto* reply = nam->get(QNetworkRequest(QUrl(url)));
        // 供取消时 abort（取消在 destroy 前 abort → 回调先跑且 ctx 存活）
        if (auto* actx = m_mergedContexts.value(installName, nullptr))
            actx->optifineJarReplies.append(reply);

        connect(reply, &QNetworkReply::downloadProgress, this,
            [this, installName, label](qint64 received, qint64 total) {
                if (total > 0) {
                    int pct = (int)(received * 100 / total);
                    updateStep(installName, 3, QStringLiteral("active"), pct, received, total);
                }
                // ── 2026-08-15：OptiFine JAR 下载速度接入卡片 ──
                // 此前 OptiFine 下载完全没算速度（只 updateStep 进度）。
                // 双源竞速只取胜者速度；delta/500ms 计算，更新 fabSpeed
                // 通道（Fabric API 同款），并置 loaderDownloadActive。
                auto* ds = dlSession(installName);
                if (!ds) return;
                ds->loaderDownloadActive = true;
                if (label == QStringLiteral("BMCLAPI") || label == QStringLiteral("官方")) {
                    qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
                    // ── 2026-08-15：累计窗口（同驿道/安装器库修复）──
                    // 原实现每次回调都重置 fabSpeedLastBytes/Ms → 回调频繁时
                    // timeDelta 恒 <200ms → mlSpeed 永不更新（OptiFine 速度恒 0）。
                    qint64 delta = 0, timeDelta = 0;
                    if (ds->fabSpeedLastMs > 0) {
                        delta = received - ds->fabSpeedLastBytes;
                        timeDelta = nowMs - ds->fabSpeedLastMs;
                        if (timeDelta >= 200 && delta > 0) {
                            ds->mlSpeed = delta * 1000 / timeDelta;
                            ds->fabSpeedLastBytes = received;
                            ds->fabSpeedLastMs = nowMs;
                        }
                    } else {
                        ds->fabSpeedLastBytes = received;
                        ds->fabSpeedLastMs = nowMs;
                    }
                }
            });

        connect(reply, &QNetworkReply::finished, this,
            [this, reply, nam, installName, won, pendingCount, label]() {
                if (auto* actx = m_mergedContexts.value(installName, nullptr))
                    actx->optifineJarReplies.removeOne(reply);
                reply->deleteLater();
                nam->deleteLater();

                if (*won) {
                    // 败者源：速度已被胜者接管；若这是唯一活动下载则复位
                    auto* ds = dlSession(installName);
                    if (ds && !ds->optifineJarDone) {
                        // 另一源可能仍在下载，暂不复位；由胜者 finished 复位
                    }
                    return;
                }

                if (reply->error() != QNetworkReply::NoError) {
                    qCInfo(logApp) << QStringLiteral("OptiFine %1 下载失败: %2").arg(label, reply->errorString());
                    (*pendingCount)--;
                    if (*pendingCount <= 0) {
                        *won = true;
                        if (auto* ds = dlSession(installName))
                            ds->loaderDownloadActive = false;   // 2026-08-15
                        emit logMessage(tr("OptiFine 下载失败（BMCLAPI 和官方源均失败）"));
                        updateStep(installName, 3, QStringLiteral("failed"), 0);
                        // 2026-12-17：必须走统一失败收尾（置 ctx->installFailed、发 installFinished(false)），
                        // 只 markFailed + setInstalling(false) 会让等待 MC 的会话永远不结束。
                        finalizeMergedFailure(installName, tr("OptiFine 下载失败（BMCLAPI 和官方源均失败）"));
                    }
                    return;
                }

                QByteArray jarData = reply->readAll();
                // Validate: BMCLAPI may return HTTP 200 with non-JAR body ("File not found." etc.)
                if (!ModLoaderInstaller::isValidZip(jarData)) {
                    qCWarning(logApp) << QStringLiteral("OptiFine %1 返回无效数据: 大小=%2, 不是有效 ZIP")
                        .arg(label).arg(jarData.size());
                    (*pendingCount)--;
                    if (*pendingCount <= 0) {
                        *won = true;
                        if (auto* ds = dlSession(installName))
                            ds->loaderDownloadActive = false;   // 2026-08-15
                        emit logMessage(tr("OptiFine 下载失败（所有源返回无效数据）"));
                        updateStep(installName, 3, QStringLiteral("failed"), 0);
                        finalizeMergedFailure(installName, tr("OptiFine 下载失败（所有源返回无效数据）"));
                    }
                    return;
                }
                *won = true;
                updateStep(installName, 3, QStringLiteral("completed"), 100, jarData.size(), jarData.size());
                onParallelOptifineDone(installName, jarData);
            });
    };

    fireUrl(bmclUrl, QStringLiteral("BMCLAPI"));
    fireUrl(offUrl, QStringLiteral("官方"));
}



void VersionBackend::onParallelOptifineDone(const QString& installName, const QByteArray& jarData) {

    ensureSession(installName);
    auto* ds = dlSession(installName);

    // Guard against double invocation
    if (ds->optifineInstallTriggered) return;
    ds->optifineInstallTriggered = true;
    ds->optifineJarDone = true;
    ds->loaderDownloadActive = false;   // 2026-08-15：OptiFine JAR 下载结束
    if (!jarData.isEmpty()) ds->optifineJarData = jarData;

    // Use merged context for coordination
    auto* ctx = mergedContext(installName);
    if (ctx) {
        ctx->loaderJarReady = true;
        if (!ctx->mcDownloadDone) {
            emit logMessage(tr("OptiFine JAR 下载完成，等待 MC 下载..."));
            return;
        }
    } else if (!ds->mcDownloadDone) {
        emit logMessage(tr("OptiFine JAR 下载完成，等待 MC 下载..."));
        return;
    }

    emit logMessage(tr("[完成] MC 和 OptiFine 均下载完成，开始安装..."));
    QByteArray data = ds->optifineJarData.isEmpty() ? jarData : ds->optifineJarData;
    delegateOptifineInstall(ds->mcVersion, installName, data);
}



void VersionBackend::installOptifineJar(const QString& mcVersion, const QString& optifineVersion,

                                          const QString& bmclType, const QString& bmclPatch,
                                          const QString& installName) {

    // Lightweight: download OptiFine JAR to version's mods/ — no blocking, no installer process

    QString url;
    QString filename;
    {
        QString t = bmclType;
        QString p = bmclPatch;
        if (t.isEmpty() || p.isEmpty()) {
            if (optifineVersion.startsWith(QStringLiteral("HD_U_"))) {
                t = QStringLiteral("HD_U");
                p = optifineVersion.mid(5);
            } else {
                t = QStringLiteral("HD_U");
                p = optifineVersion;
            }
        }
        url = QString("https://bmclapi2.bangbang93.com/optifine/%1/%2/%3").arg(mcVersion, t, p);
        filename = QString("OptiFine_%1_%2_%3.jar").arg(mcVersion, t, p);
    }



    QString targetDir = m_gameDir + "/mods";

    if (m_isolation && m_isolation->isVersionIsolated(installName)) {

        targetDir = m_isolation->getVersionGameDir(installName) + "/mods";

    }

    QDir().mkpath(targetDir);

    QString savePath = targetDir + "/" + filename;



    emit logMessage(tr("下载 OptiFine (mods/): %1").arg(filename));



    auto* nam = new QNetworkAccessManager(this);

    auto* reply = nam->get(QNetworkRequest(url));

    connect(reply, &QNetworkReply::finished, this, [this, nam, reply, filename, savePath]() {

        reply->deleteLater();

        bool saved = false;

        if (reply->error() == QNetworkReply::NoError) {

            QByteArray data = reply->readAll();

            QFile f(savePath);

            if (f.open(QIODevice::WriteOnly)) { f.write(data); f.close(); saved = true; }

        }

        if (!saved) {

            // Fallback to official

            qDebug() << "[OptiFineJar] BMCLAPI failed, trying official...";

            QString offUrl = ModLoaderInstaller::resolveOptifineOfficialUrl(filename);

            auto* r2 = nam->get(QNetworkRequest(offUrl));

            connect(r2, &QNetworkReply::finished, this, [this, nam, r2, filename, savePath]() {

                nam->deleteLater();

                r2->deleteLater();

                if (r2->error() == QNetworkReply::NoError) {

                    QByteArray data = r2->readAll();

                    QFile f(savePath);

                    if (f.open(QIODevice::WriteOnly)) { f.write(data); f.close(); }

                    emit logMessage(tr("[完成] OptiFine 已保存到 mods/ (%1)").arg(filename));

                } else {

                    emit logMessage(tr("[失败] OptiFine 下载失败 — 网络问题"));

                }

            });

            return;

        }

        nam->deleteLater();

        emit logMessage(tr("[完成] OptiFine 已保存到 mods/ (%1)").arg(filename));

    });

}



bool VersionBackend::listPreferOfficial() const
{
    auto* sb = qobject_cast<ShadowBackend*>(parent());
    if (!sb) return SourcePolicy::preferOfficial(DownloadSourcePolicy::PreferOfficial);
    return SourcePolicy::preferOfficial(
        static_cast<DownloadSourcePolicy>(sb->listDownloadSource()));
}

bool VersionBackend::downloadPreferOfficial() const
{
    auto* sb = qobject_cast<const ShadowBackend*>(parent());
    const int s = sb ? sb->fileDownloadSource() : 1;
    // PreferOfficial(1) / AutoSwitch(2) → 官方源优先；PreferMirror(0) → 镜像优先
    return (s == 1 || s == 2);
}

// ── 多 Java（2026-12-03）：把「用户在设置里选中的 Java」注入加载器安装器 ──
// 加载器安装（Forge / NeoForge / OptiFine）以前只认 PATH / java_cache / 常见目录，
// 用户在「设置 → Java」里手动加的外部 JDK 根本用不上 —— 那是单 Java 时代留下的
// 隐藏约束。这里接一个只读钩子；找不到（或版本不够）时安装器仍走自己的探测链。
static void attachJavaFinder(ModLoaderInstaller* ml, QObject* owner)
{
    // owner 是 VersionBackend 自己（不是 ShadowBackend）—— ShadowBackend 是它的 parent。
    // 写成 qobject_cast<ShadowBackend*>(owner) 会永远返回 nullptr，钩子静默失效。
    ShadowBackend* sb = qobject_cast<ShadowBackend*>(owner ? owner->parent() : nullptr);
    if (!sb && QCoreApplication::instance()) {
        // 兜底：parent 链被改动时（测试构造 / 未来重构）不静默失效 ——
        // 全局只应有一个 ShadowBackend，按类型在根对象下找一次。
        for (QObject* o : QCoreApplication::instance()->children())
            if ((sb = qobject_cast<ShadowBackend*>(o))) break;
    }
    if (!sb) return;
    SettingsBackend* st = sb->settings();
    if (!st) return;
    ml->setJavaFinder([st](int minMajor) -> QString {
        return st->findJavaForMajorThreadSafe(minMajor);
    });
}

ModLoaderInstaller* VersionBackend::createLoaderInstaller(const QString& installId)
{
    destroyLoaderInstaller(installId);

    auto* ml = new ModLoaderInstaller(this);
    m_mlInstallers[installId] = ml;

    ml->setGameDir(m_gameDir);
    ml->setLibraryCacheDirs({}, QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                                + QStringLiteral("/shadow/cache/mc/SHA-1"));
    // 2026-08-15：加载器安装器库/依赖库下载默认镜像优先（不跟随全局 fileSource）
    // 加载器安装器/依赖库 = LoaderArtifact 类：routeFor 对该类固定镜像优先、忽略全局
    // fileSource（MC 文件与加载器 Maven 是两个宿主集合，见 source_policy.h）。
    ml->setPreferOfficial(SourcePolicy::routeFor(
        SourcePolicy::RequestClass::LoaderArtifact,
        DownloadSourcePolicy::PreferOfficial,
        DownloadSourcePolicy::PreferOfficial).preferOfficial);
    attachJavaFinder(ml, this);

    // --- progressChanged: step-level progress ---
    connect(ml, &ModLoaderInstaller::progressChanged, this,
            [this, installId](int step, int totalSteps, const QString& desc) {

                setInstallPhase(tr("\u6a21\u7ec4\u52a0\u8f7d\u5668: ") + desc);

        auto* ds = dlSession(installId);
        if (!ds) return;

        int stepIdx = ds->isMerged() ? (step - 1 + 4) : (step - 1);

        if (step > 1) {
            int prevIdx = ds->isMerged() ? (step - 2 + 4) : (step - 2);
            updateStep(installId, prevIdx, QStringLiteral("completed"), 100);
        }

        QVariantMap curStep = (stepIdx >= 0 && stepIdx < ds->steps.size()) ? ds->steps[stepIdx].toMap() : QVariantMap{};
        QString curStatus = curStep.value(QStringLiteral("status")).toString();
        if (curStatus != QStringLiteral("active") && curStatus != QStringLiteral("completed")) {
            if (!curStep.value(QStringLiteral("show")).toBool()) {
                showStep(installId, stepIdx);
            }
            updateStep(installId, stepIdx, QStringLiteral("active"), 0);
            ds->loaderStepIdx = stepIdx;
        }
    });

    // --- stepProgress: step-level percentage ---
    connect(ml, &ModLoaderInstaller::stepProgress, this,
            [this, installId](int step, int percentage) {

        auto* ds = dlSession(installId);
        if (!ds) return;

        int stepIdx = ds->isMerged() ? (step - 1 + 4) : (step - 1);
        QString st = (percentage >= 100) ? QStringLiteral("completed") : QStringLiteral("active");
        qCDebug(logVersion).noquote()
            << QString("[stepProg] mlStep=%1 mapped=%2 pct=%3 status=%4 merged=%5")
               .arg(step).arg(stepIdx).arg(percentage).arg(st).arg(ds->isMerged() ? 1 : 0);
        updateStep(installId, stepIdx, st, percentage);

        if (!ds->isMerged()) {
            int totalSteps = qMax(ds->steps.size(), 1);
            int completedSteps = qMin(stepIdx, totalSteps - 1);
            qreal raw = (completedSteps + percentage / 100.0) / totalSteps;
            ds->m_rawTotalProgress = raw;
            if (ds->smoothProgress <= 0.0)
                ds->smoothProgress = raw * 0.7;
            else
                ds->smoothProgress = ds->smoothProgress * 0.3 + raw * 0.7;
        }
    });

    // --- finished: loader install complete ---
    connect(ml, &ModLoaderInstaller::finished, this,
            [this, installId](bool success, const QString& errMsg) {

        auto* ds = dlSession(installId);
        if (!ds || !m_downloadSessions.contains(installId)) {
            qCDebug(logVersion).noquote() << QStringLiteral("[TRACE] finished handler: session gone, destroying installer. id=%1 success=%2 err=%3")
                .arg(installId).arg(success ? 1 : 0).arg(errMsg);
            destroyLoaderInstaller(installId);
            return;
        }

        qCDebug(logVersion).noquote() << QStringLiteral("[TRACE] finished handler ENTER: id=%1 success=%2 err=%3 merged=%4 mcDone=%5 fbPending=%6")
            .arg(installId).arg(success ? 1 : 0).arg(errMsg)
            .arg(ds->isMerged() ? 1 : 0).arg(ds->mcDownloadDone ? 1 : 0).arg(ds->fabricApiPending ? 1 : 0);

        if (success) {
            for (int i = 0; i < ds->steps.size(); i++) {
                // Fabric API 恒为最后一步；pending 时保持 active（否则提前 completed → 卡绿）
                if (i == ds->steps.size() - 1 && ds->fabricApiPending) continue;
                updateStep(installId, i, QStringLiteral("completed"), 100);
            }
            ds->m_rawTotalProgress = 1.0;
            ds->smoothProgress = 1.0;
            emit logMessage(tr("[ModLoader] \u5b89\u88c5\u5b8c\u6210"));
            setInstallPhase(tr("\u5b8c\u6210"));
            refreshInstalled();

            bool allDone = true;
            for (auto it = m_downloadSessions.begin(); it != m_downloadSessions.end(); ++it) {
                auto* ds2 = dlSession(it.key());
                if (ds2->hasPendingLoader || (ds->optifineJarParallel && ds2->isMerged())) {
                    allDone = false; break;
                }
            }
            if (allDone) {
                emit logMessage(tr("[\u5b8c\u6210] \u6240\u6709\u7248\u672c\u5b89\u88c5\u5b8c\u6210\uff01"));
            }

            if (ds->fabricApiPending) {
                qDebug() << "[install] Fabric loader done, waiting for parallel API download";
                return;
            }
            if (ds->isMerged() && !ds->mcDownloadDone) {
                qDebug() << "[install] Loader done, waiting for MC download to complete";
                ds->loaderFinishedWaitingMC = true;
                return;
            }
        } else {
            for (int i = 0; i < ds->steps.size(); i++)
                updateStep(installId, i, QStringLiteral("failed"), 0);
            ds->markFailed(errMsg.isEmpty() ? tr("\u6a21\u7ec4\u52a0\u8f7d\u5668\u5b89\u88c5\u5931\u8d25") : errMsg);
            emit logMessage(tr("[\u5931\u8d25] \u6a21\u7ec4\u52a0\u8f7d\u5668\u5b89\u88c5\u5931\u8d25: %1").arg(errMsg));
        }

        // MC version folder cleanup —— 已删除（P0 数据丢失，2026-11-25）
        // 安装成功路径绝不调用 cleanupCanceledVersion：那里的目标是 ds->mcVersion，
        // 也就是用户原本就有的原版版本目录。原来的唯一保护是"有 saves/ 才跳过"，
        // 实测装一次 OptiFine 就把 1.21.4 整目录删了（26.2 仅因有 saves/ 幸存）。
        // 取消/失败路径的清理见 cleanupCanceledVersion 自身的"本次新建目录"守卫。
        if (success && ds && !ds->mcVersion.isEmpty())
            refreshInstalled();   // 列表仍需对账，但不再删任何目录

        // finishInstall must be called for the success fall-through path
        // (Timeline B: MC finished before loader, so finishInstall wasn't
        //  called from onVersionDownloadFinished). Timeline A is handled by
        //  onVersionDownloadFinished calling finishInstall directly.
        if (success) {
            finishInstall(installId);
        }

        destroyLoaderInstaller(installId);
        setInstalling(false);
        startNextFromQueue();
        emit installFinished(success);
    });

    // --- waitingForMC ---
    connect(ml, &ModLoaderInstaller::waitingForMC, this, [this, installId]() {
        setInstallPhase(tr("\u7b49\u5f85MC\u4e0b\u8f7d\u5b8c\u6210..."));
        auto* ds = dlSession(installId);
        qCDebug(logVersion).noquote() << QStringLiteral("[TRACE] waitingForMC fired: id=%1 dsFound=%2 merged=%3 mcDone=%4 ldrReady=%5")
            .arg(installId)
            .arg(ds ? 1 : 0)
            .arg(ds ? (ds->isMerged() ? 1 : 0) : -1)
            .arg(ds ? (ds->mcDownloadDone ? 1 : 0) : -1)
            .arg(ds ? (ds->loaderDownloadReady ? 1 : 0) : -1);
        // Only affect the session associated with this installer
        if (ds && ds->isMerged()) {
            qCInfo(logVersion) << QStringLiteral("[TRACE-f] waitingForMC ds=%1 mcDone=%2").arg(installId).arg(ds->mcDownloadDone ? 1 : 0);
            // Mark verify step as completed (mirrors old constructor handler)
            int verifyStep = ds->loaderVerifyStep;
            if (verifyStep >= 0 && verifyStep < ds->steps.size()) {
                updateStep(installId, verifyStep, QStringLiteral("completed"), 100);
            }
            ds->loaderDownloadReady = true;
            // Fabric 路径关键修复：waitingForMC = profile+依赖库已就绪（loader 相当于已备好），
            // 必须同步标记 merged context 的 loaderJarReady —— 否则 onVersionDownloadFinished
            // 检查 ctx->loaderJarReady 永远 false → MC 下载完成后不调 proceedToLoaderInstall →
            // 安装卡死（版本文件夹不写 JSON/不复制 jar）。Forge 在 handleLoaderData 已设置，Fabric 漏了。
            if (auto* ctx = m_mergedContexts.value(installId, nullptr))
                ctx->loaderJarReady = true;
            // Do NOT set loaderFinishedWaitingMC here — that flag means "the installer
            // has already finished its work (emit finished), just waiting for MC".
            // waitingForMC means the installer is PAUSED at verify and needs
            // proceedToLoaderInstall → forgeContinueInstall to continue.
            // If MC already finished, proceed to loader install immediately
            if (ds->mcDownloadDone) {
                proceedToLoaderInstall(installId);
            }
        }
    });

    // --- byteProgress ---
    connect(ml, &ModLoaderInstaller::byteProgress, this,
            [this, installId](const QString& file, qint64 received, qint64 total, qint64 speed) {

        auto* ds = dlSession(installId);
        if (!ds) return;

        int stepIdx = ds->loaderStepIdx;
        if (stepIdx < 0) {
            for (int i = 0; i < ds->steps.size(); i++) {
                auto st = ds->steps[i].toMap();
                QString name = st.value(QStringLiteral("name")).toString();
                if (name.contains(QStringLiteral("\u5b89\u88c5\u5668\u5e93")) ||   // 安装器库
                    name.contains(QStringLiteral("\u4f9d\u8d56\u5e93")) ||         // 依赖库(fabric)
                    name.contains(QStringLiteral("loader"), Qt::CaseInsensitive) ||
                    name.contains(QStringLiteral("\u52a0\u8f7d\u5668"), Qt::CaseInsensitive) ||
                    name.contains(QStringLiteral("\u4e3b\u6587\u4ef6"), Qt::CaseInsensitive) ) {
                    stepIdx = i;
                    break;
                }
            }
        }
        qint64 pct = (total > 0) ? qMin((received * 100) / total, qint64(100)) : 0;
        if (stepIdx < 0) return;
        updateStep(installId, stepIdx, QStringLiteral("active"), static_cast<int>(pct));
        ds->mlBytesDl = received;
        ds->mlBytesAll = total;
        ds->mlSpeed = speed;
        if (total > 0 && received >= total) {
            if (!ds->loaderDownloadReady) {
                ds->loaderDownloadReady = true;
            }
        }
    });

    // --- verifyStarted ---
    connect(ml, &ModLoaderInstaller::verifyStarted, this,
            [this, installId]() {

        setInstallPhase(tr("\u6821\u9a8c\u4e2d"));
        auto* ds = dlSession(installId);
        if (!ds) return;

        int loaderStepIdx = ds->loaderStepIdx;
        if (loaderStepIdx < 0) {
            // 2026-11-06：按 key 找加载器校验步骤（旧实现按 "verify" 英文子串，永远找不到）
            const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
            if (!evMap.verifyKey.isEmpty())
                loaderStepIdx = stepIndexByKey(installId, evMap.verifyKey);
        }
        if (loaderStepIdx >= 0) {
            updateStep(installId, loaderStepIdx, QStringLiteral("active"), 0);
            ds->loaderStepIdx = loaderStepIdx;
        }
    });

    // --- verifyFinished ---
    connect(ml, &ModLoaderInstaller::verifyFinished, this,
            [this, installId](bool ok) {

        auto* ds = dlSession(installId);
        if (!ds) return;
        // ── 2026-08-14：不用 ds->loaderStepIdx（可能已被改为安装器库步骤）──
        // ── 2026-11-06：按 key 精确找加载器校验步骤 ──
        // 旧实现按中文名"校验"模糊匹配并只排除含"资源"的步骤：显示名统一成
        // "校验游戏文件"后，MC 校验会被误命中并标 completed/failed。
        const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
        if (!evMap.verifyKey.isEmpty()) {
            const int verifyIdx = stepIndexByKey(installId, evMap.verifyKey);
            if (verifyIdx >= 0)
                updateStep(installId, verifyIdx, ok ? QStringLiteral("completed")
                                                    : QStringLiteral("failed"), ok ? 100 : 0);
        }
    });

    // --- logMessage ---
    connect(ml, &ModLoaderInstaller::logMessage, this, &VersionBackend::logMessage);

    // --- toastMessage (e.g. auto Java download during loader install) ---
    connect(ml, &ModLoaderInstaller::toastMessage, this, &VersionBackend::toastMessage);

    // --- javaAutoInstalled: forward (Java 列表刷新用，不弹 toast) ---
    connect(ml, &ModLoaderInstaller::javaAutoInstalled, this, &VersionBackend::javaAutoInstalled);

    return ml;
}

void VersionBackend::destroyLoaderInstaller(const QString& installId)
{
    auto* ml = m_mlInstallers.take(installId);
    if (ml) {
        ml->disconnect();
        ml->deleteLater();
    }
}



bool VersionBackend::isModLoaderInstalling() const {

    for (auto it = m_mlInstallers.constBegin(); it != m_mlInstallers.constEnd(); ++it) {
        if (it.value() && it.value()->isRunning()) return true;
    }
    for (auto it = m_mergedContexts.constBegin(); it != m_mergedContexts.constEnd(); ++it) {
        if (it.value() && it.value()->installer) {
            // ── 2026-08-15：安装器库下载阶段也算"安装中" ──
            // verify-only 模式（installNeoForgeFromData）m_running=false，
            // 但 forgeStepLibs 下载安装器库仍在进行（m_installerLibsRunning=true）。
            // 此前 isModLoaderInstalling()=false → ds->mlSpeed 不计入速度显示
            // → UI 速度恒 0（用户实测"下载安装器库时速度是0但下载确实在进行"）。
            if (it.value()->installer->isRunning()
                || it.value()->installer->installerLibsActive())
                return true;
        }
    }
    return false;

}



// ============================================================

// Unified Step Model

// ============================================================



// ═══════════ Session helpers ═══════════



DownloadSession* VersionBackend::ensureSession(const QString& installId) {
    if (m_downloadSessions.contains(installId))
        return m_downloadSessions[installId];
    auto* ds = new DownloadSession(installId, this);
    // 整合包任务进行中创建/复用的目标会话永久打标：任务卡消失后也不允许独立复活成版本卡片
    if (isModpackSessionSuppressed(installId)) {
        ds->suppressStandaloneCard = true;
        ds->modpackCardOwner = m_modpackCardId;
    }
    // 2026-08-19：快照"安装前该版本是否已存在"——外部共享目录新装版本强制隔离判定用。
    // 版本 JSON 尚不存在 = 本次是新建版本 → finishInstall 时打 .isolated 标记。
    ds->versionExistedBeforeInstall = QFileInfo::exists(
        m_gameDir + QStringLiteral("/versions/") + installId
        + QStringLiteral("/") + installId + QStringLiteral(".json"));
    m_downloadSessions[installId] = ds;
    QObject::connect(ds, &DownloadSession::progressUpdated, this, [this, installId]() {
        // Deferred update via throttle to avoid hammering QML at 60+ updates/sec
        if (!m_pendingCardUpdates.contains(installId))
            m_pendingCardUpdates.append(installId);
        if (!m_cardUpdateThrottle.isActive())
            m_cardUpdateThrottle.start();
    });
    return ds;
}







DownloadSession* VersionBackend::dlSession(const QString& installId) const {

    return m_downloadSessions.value(installId, nullptr);

}



// ── 轻量更新：仅取 progress + speed，不改 steps/name/phase ──
// 用于下载进度热路径（每 200ms），避免触发 QML 全部绑定重新评估
void VersionBackend::updateCardFromSession(const QString& installId, const QString& name, const QString& type) {

    auto* ds = dlSession(installId);

    if (!ds || !m_installCardsModel) return;

    // 整合包运行期间：MC/加载器会话不生成独立卡片（进度并入任务卡片子步骤）
    if (isModpackSessionSuppressed(installId)) return;
    // 整合包任务已收尾：底层合并会话永不再生成独立卡片（防卡片复活）
    if (ds->suppressStandaloneCard) return;

    // ── Shared: build step list from pipeline (real-time status/percentage) ──
    // Pipeline 是实时数据源 (所有 setPercentage/setActive 都写入 pipeline)
    // ds->steps 是陈旧 copy, 仅通过 updateStep 刷新, 不是所有下载路径都用 updateStep
    // 所以直接从 pipeline 构建步骤列表, 确保 QML poll 到最新状态
    auto buildPipelineSteps = [](DownloadSession* ds) -> QVariantList {
        QVariantList steps;
        auto* pipeline = ds ? ds->pipeline() : nullptr;
        if (!pipeline) return steps;
        for (int i = 0; i < pipeline->totalSteps(); ++i) {
            auto* node = pipeline->stepNode(i);
            if (!node) continue;
            QVariantMap s;
            s["name"] = node->name();
            switch (node->status()) {
                case StepStatus::Pending:   s["status"] = QStringLiteral("pending"); break;
                case StepStatus::Active:    s["status"] = QStringLiteral("active"); break;
                case StepStatus::Completed: s["status"] = QStringLiteral("completed"); break;
                case StepStatus::Failed:    s["status"] = QStringLiteral("failed"); break;
                case StepStatus::Skipped:   s["status"] = QStringLiteral("skipped"); break;
            }
            s["percentage"] = node->percentage();
            s["detail"] = node->detail();
            s["show"] = !node->isHidden();
            steps.append(s);
        }
        return steps;
    };

    // ── Helper: derive phase string from pipeline steps ──
    auto derivePhase = [](const QVariantList& steps) -> QString {
        bool allDone = true, anyActive = false, anyFailed = false;
        QString activeName;
        for (const QVariant& vs : steps) {
            QVariantMap s = vs.toMap();
            QString st = s.value("status").toString();
            if (st == "active") { if (!anyActive) activeName = s.value("name").toString(); anyActive = true; allDone = false; }
            else if (st == "pending" || st == "skipped") { allDone = false; }
            else if (st == "failed") { anyFailed = true; }
        }
        if (anyFailed) return QStringLiteral("失败");
        else if (allDone) return QStringLiteral("已完成");
        else if (anyActive) return activeName;
        return QString();
    };

    // Merged installs: in-place update with m_dlStates network speed
    if (ds->isMerged()) {
        int mrow = m_installCardsModel->findRowByIid(installId);
        if (mrow < 0) {
            QString effectiveName = name.isEmpty() ? installId : name;
            QString effectiveType = type.isEmpty() ? QStringLiteral("mod_loader") : type;
            InstallCard mergedCard = ds->toCard(installId, effectiveName, effectiveType);
            // Override steps with pipeline data (more up-to-date)
            mergedCard.steps = buildPipelineSteps(ds);
            mergedCard.type = effectiveType;
            qint64 ts = 0;
            if (m_dlStates.contains(ds->mcVersion) && !ds->mcDownloadDone)
                ts += m_dlStates[ds->mcVersion].speed;
            if (ds->loaderDownloadActive && ds->mlSpeed > 0)
                ts += ds->mlSpeed;
            if (ds->fabricApiPending && ds->fabSpeed > 0)
                ts += ds->fabSpeed;
            mergedCard.speed = ts;
            mergedCard.progress = qBound(0.0, ds->totalProgress(), 1.0);
            mergedCard.phase = derivePhase(mergedCard.steps);
            m_installCardsModel->appendRow(mergedCard);
        } else {
            // Existing merged card: update steps from pipeline + progress/speed
            QVariantList pipelineSteps = buildPipelineSteps(ds);
            const InstallCard* existing = m_installCardsModel->cardAt(mrow);
            bool stepsChanged = false;
            if (existing) {
                stepsChanged = (existing->steps.size() != pipelineSteps.size());
                if (!stepsChanged) {
                    for (int i = 0; i < pipelineSteps.size(); ++i) {
                        QVariantMap oldS = existing->steps[i].toMap();
                        QVariantMap newS = pipelineSteps[i].toMap();
                        if (oldS.value("status") != newS.value("status") ||
                            oldS.value("percentage").toInt() != newS.value("percentage").toInt() ||
                            oldS.value("show").toBool() != newS.value("show").toBool()) {
                            stepsChanged = true;
                            break;
                        }
                    }
                }
            }
            if (stepsChanged) {
                m_installCardsModel->updateStepList(mrow, pipelineSteps);
                // Update phase from new steps
                QString newPhase = derivePhase(pipelineSteps);
                if (!newPhase.isEmpty() && existing && existing->phase != newPhase)
                    m_installCardsModel->updatePhase(mrow, newPhase);
            }

            qreal p = qBound(0.0, ds->totalProgress(), 1.0);
            qint64 s = 0;
            if (m_dlStates.contains(ds->mcVersion) && !ds->mcDownloadDone)
                s += m_dlStates[ds->mcVersion].speed;
            if (ds->loaderDownloadActive && ds->mlSpeed > 0)
                s += ds->mlSpeed;
            if (ds->fabricApiPending && ds->fabSpeed > 0)
                s += ds->fabSpeed;
            m_installCardsModel->updateProgressAndSpeed(mrow, p, s);

            // ── 2026-08-15：完成态隐藏取消按钮（对齐非合并分支 6457-6459）──
            // merged 分支此前从不更新 canCancel → 安装完成绿格定格后右上角 X
            // 仍显示，误点触发 cancelVersionInstall 对已完成安装执行销毁/回滚
            // （用户实测易触发 bug）。失败态保留 canCancel=true：QML 因
            // _meta.failed 仍显示 X，用于清理失败残留（failResourceCard 同款语义）。
            if (existing && existing->canCancel != false && !ds->isFailed()
                    && ds->totalProgress() >= 1.0) {
                InstallCard full = *existing;
                full.canCancel = false;
                m_installCardsModel->updateRow(mrow, full);
            }

            // ── 加载器失败态：写卡片 failed/error/canRetry（对齐纯 MC 分支 6554）──
            // merged 分支此前从不 patch failed → 卡片只有红色子步骤、没有整体失败态
            // + 保留重试按钮，QML 据此取消自动消失（dismissTimer）
            if (existing && ds->isFailed() && !existing->failed) {
                InstallCard full = *existing;
                full.failed = true;
                full.error = ds->errorMessage();
                auto* mctx = mergedContext(installId);
                full.canRetry = mctx ? mctx->installFailed : false;
                m_installCardsModel->updateRow(mrow, full);
            }
            // ── 重试开始：清除失败态（failed/error/canRetry），卡片回到进行中 ──
            if (existing && existing->failed && !ds->isFailed()) {
                InstallCard full = *existing;
                full.failed = false;
                full.error.clear();
                full.canRetry = false;
                m_installCardsModel->updateRow(mrow, full);
            }
        }
        return;
    }

    int row = m_installCardsModel->findRowByIid(installId);

    if (row < 0) {
        // New card — create full card via toCard
        InstallCard card = ds->toCard(installId,
            name.isEmpty() ? installId : name,
            type.isEmpty() ? QStringLiteral("version") : type);
        if (!ds->isMerged() && m_dlStates.contains(installId))
            card.speed = m_dlStates[installId].speed;
        m_installCardsModel->appendRow(card);
        return;
    }

    QVariantList pipelineSteps = buildPipelineSteps(ds);

    // 检查步骤是否与 card 中一致 (检测变化)
    const InstallCard* existing = m_installCardsModel->cardAt(row);
    bool stepsChanged = false;
    if (existing) {
        stepsChanged = (existing->steps.size() != pipelineSteps.size());
        if (!stepsChanged) {
            for (int i = 0; i < pipelineSteps.size(); ++i) {
                QVariantMap oldS = existing->steps[i].toMap();
                QVariantMap newS = pipelineSteps[i].toMap();
                if (oldS.value("status") != newS.value("status") ||
                    oldS.value("percentage").toInt() != newS.value("percentage").toInt() ||
                    oldS.value("show").toBool() != newS.value("show").toBool()) {
                    stepsChanged = true;
                    break;
                }
            }
        }
    } else {
        stepsChanged = true;
    }

    // ── 用 pipeline 数据更新 card 的 steps ──
    // (无信号发射, QML 端通过 Timer+_stepsJson 控制 Repeater 重建)
    m_installCardsModel->updateStepList(row, pipelineSteps);

    // ── 从 pipeline 推导 phase ──
    QString newPhase = derivePhase(pipelineSteps);

    // 更新 progress + speed (每 200ms 都会跑, cheap)
    // 卡片进度统一：merged/纯 MC 均走步骤管线加权 totalProgress（2026-08-05）
    qreal newP = qBound(0.0, ds->totalProgress(), 1.0);  // 2026-08-05 统一：merged/纯MC 均走步骤加权
    qint64 newS = 0;
    if (!ds->isMerged() && m_dlStates.contains(installId))
        newS = m_dlStates[installId].speed;
    // ETA：进度线性外推（在更新路径算，避免被后续 updateRow 覆盖成 0）
    qint64 newEta = 0;
    if (newS > 0 && newP > 0.02 && newP < 0.999) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        auto& anchor = m_etaAnchors[installId];
        if (anchor.first <= 0 || anchor.second > newP + 0.05) {
            anchor = qMakePair(nowMs, newP);
        } else if (newP > anchor.second + 0.002) {
            const qint64 dt = nowMs - anchor.first;
            const qreal dp = newP - anchor.second;
            if (dt >= 1200 && dp > 0)
                newEta = static_cast<qint64>(dt / 1000.0 * (1.0 - newP) / dp);
        }
    } else if (newP <= 0.02 || newP >= 0.999) {
        m_etaAnchors.remove(installId);
    }
    m_installCardsModel->updateProgressAndSpeed(row, newP, newS, newEta);

    // 更新 phase / failed / completed
    const InstallCard* cur = m_installCardsModel->cardAt(row);
    InstallCard patch;
    bool needPatch = false;

    if (cur) {
        if (!newPhase.isEmpty() && cur->phase != newPhase) {
            patch.phase = newPhase;
            needPatch = true;
        }
        if (ds->isFailed() && !cur->failed) {
            patch.failed = true;
            patch.error = ds->errorMessage();
            patch.canCancel = false;
            needPatch = true;
        }
        if (ds->totalProgress() >= 1.0 && cur->progress < 1.0) {  // 2026-08-05 统一口径
            patch.canCancel = false;
            needPatch = true;
        }
    }

    if (needPatch) {
        InstallCard fullPatch = *cur;
        if (!patch.phase.isEmpty()) fullPatch.phase = patch.phase;
        if (patch.failed) {
            fullPatch.failed = true;
            fullPatch.error = patch.error;
            fullPatch.canCancel = false;
        }
        if (patch.canCancel == false && cur->canCancel != false)
            fullPatch.canCancel = false;
        m_installCardsModel->updateRow(row, fullPatch);
    }

}







void VersionBackend::rebuildSteps(const QString& installId, const QStringList& names,
                                   const QVector<qreal>& weights,
                                   const QVector<bool>& showFlags) {
    // 兼容入口：没有 key 的调用点沿用"数字 key"
    QStringList keys;
    keys.reserve(names.size());
    for (int i = 0; i < names.size(); i++) keys.append(QString::number(i));
    rebuildSteps(installId, keys, names, weights, showFlags);
}

void VersionBackend::rebuildStepsByKeys(const QString& installId, const QStringList& keys,
                                          const QVector<qreal>& weights,
                                          const QVector<bool>& showFlags,
                                          const QString& loaderLabel)
{
    QStringList names;
    names.reserve(keys.size());
    for (const QString& k : keys)
        names << StepKeys::displayName(k, loaderLabel);
    rebuildSteps(installId, keys, names, weights, showFlags);
}

int VersionBackend::stepIndexByKey(const QString& installId, const QString& key)
{
    auto* ds = dlSession(installId);
    if (!ds || !ds->pipeline()) return -1;
    return ds->pipeline()->indexOf(key);
}

int VersionBackend::stepIndexByKeys(const QString& installId, const QStringList& keys)
{
    for (const auto& k : keys) {
        const int idx = stepIndexByKey(installId, k);
        if (idx >= 0) return idx;
    }
    return -1;
}

void VersionBackend::rebuildSteps(const QString& installId, const QStringList& keys,
                                   const QStringList& names, const QVector<qreal>& weights,
                                   const QVector<bool>& showFlags) {

    auto* ds = ensureSession(installId);

    ds->steps.clear();
    ds->pipeline()->clearSteps();

    for (int i = 0; i < names.size(); i++) {

        qreal w = (i < weights.size()) ? weights[i] : 1.0;
        bool show = (i < showFlags.size()) ? showFlags[i] : true;

        // ── Create StepNode via pipeline ──
        // key 来自契约词表（base.json / base.libraries / …），业务逻辑按 key 找步骤
        const QString stepKey = (i < keys.size() && !keys[i].isEmpty())
                                    ? keys[i] : QString::number(i);
        auto* node = ds->pipeline()->addStep(
            stepKey, names[i], w
        );
        if (node) node->setHidden(!show);

        // ── Sync back to old QVariantList ──
        QVariantMap step;
        step["name"] = names[i];
        step["status"] = QStringLiteral("pending");
        step["percentage"] = 0;
        step["bytesReceived"] = QVariant::fromValue<qint64>(0);
        step["bytesTotal"] = QVariant::fromValue<qint64>(0);
        step["weight"] = w;
        step["show"] = show;
        ds->steps.append(step);

    }

    ds->m_rawTotalProgress = 0.0;
    ds->smoothProgress = 0.0;


    // If this session has a pending user data import, append the import step
    // (only if not already present to avoid duplicates on rebuild)
    if (ds->hasImportPending) {

        bool alreadyHasImport = false;
        for (const auto& st : ds->steps) {
            if (st.toMap().value("name").toString().contains("导入用户数据")) {
                alreadyHasImport = true;
                break;
            }
        }
        if (!alreadyHasImport) {

            // ── Create import StepNode ──
            int idx = ds->steps.size();
            auto* node = ds->pipeline()->addStep(
                QString::number(idx), tr("导入用户数据"), 0.03
            );
            if (node) node->setHidden(false);

            QVariantMap importStep;
            importStep["name"] = tr("导入用户数据");
            importStep["status"] = QStringLiteral("pending");
            importStep["percentage"] = 0;
            importStep["bytesReceived"] = QVariant::fromValue<qint64>(0);
            importStep["bytesTotal"] = QVariant::fromValue<qint64>(0);
            importStep["weight"] = 0.03;
            importStep["show"] = true;
            ds->steps.append(importStep);

        }

    }

    // 首次启动 pipeline（同一 session 多次 rebuild 不会重复 start）
    if (ds->pipeline() && ds->pipeline()->currentStepIndex() < 0)
        ds->pipeline()->start();

}



void VersionBackend::showStep(const QString& installId, int index) {

    auto* ds = ensureSession(installId);

    if (index < 0 || index >= ds->steps.size()) return;

    // ── 2026-08-15：状态机保护——showStep 不得把已完成/失败步骤打回 active ──
    // showStep 原本无条件 setActive + 写 ds->steps["status"]="active"，
    // 绕过 updateStep 的状态机保护（completed 不被降级）。
    // 若 verifyFinished 已把校验步骤标 completed，而后续又有路径（如
    // handleLoaderData 的 showStep(verifyStep) / verifyStarted）对同一索引
    // 调 showStep，会把 completed 打回 active → UI "100% 但冒三点/进行态"
    // 永不转完成（用户实测"校验Neoforge完整性 100% 不转完成态"）。
    // 规则与 updateStep 一致：terminal 状态不允许被 active/pending 覆盖。
    {
        QString curStatus = ds->steps[index].toMap().value(QStringLiteral("status")).toString();
        if (curStatus == QStringLiteral("completed")
            || curStatus == QStringLiteral("failed")
            || curStatus == QStringLiteral("skipped"))
            return;
    }

    // ── Update StepNode: unhide + activate ──
    if (auto* node = ds->pipeline()->stepNode(index)) {
        node->setHidden(false);
        node->setActive();
    }

    // ── Sync to old QVariantList ──
    QVariantMap step = ds->steps[index].toMap();
    step["show"] = true;
    step["status"] = QStringLiteral("active");
    step["percentage"] = 0;
    ds->steps[index] = step;

    updateCardFromSession(installId);

}



// 按步骤名（子串匹配）查找步骤索引；未找到返回 -1（2026-08-14）
// 用于 progressChanged 的语义映射——merged 步骤数组插入"安装器库"后，
// step-1+4 硬编码偏移会错位（step3 安装 → 误标校验/安装器库）。
int VersionBackend::findStepByName(const QString& installId, const QString& namePart)
{
    auto* ds = dlSession(installId);
    if (!ds) return -1;
    for (int i = 0; i < ds->steps.size(); ++i) {
        const QString nm = ds->steps[i].toMap().value(QStringLiteral("name")).toString();
        if (nm.contains(namePart)) return i;
    }
    return -1;
}

// ── 2026-08-15：精确语义查找 ──
// findStepByName 是模糊子串匹配：步骤数组同时存在
//   idx=3 "校验游戏资源完整性"   （MC 下载校验）
//   idx=6 "校验 NeoForge 完整性"（loader 安装器校验）
// 两者都包含"完整性"，从头遍历必然误命中 idx=3 →
// verifyStarted/verifyFinished 驱动错步骤：MC 校验被提前标 active/completed，
// 而 loader 校验永不更新（用户实测"安装都开始了校验还在冒三点"）。
// 同理"安装 NeoForge"含"安装"，但"下载 NeoForge 安装器库"也含"安装"，
// findStepByName("安装") 会误命中安装器库步骤。以下三个函数用
// 包含+排除组合精确定位，杜绝歧义。
int VersionBackend::findLoaderVerifyStep(const QString& installId)
{
    auto* ds = dlSession(installId);
    if (!ds) return -1;
    for (int i = 0; i < ds->steps.size(); ++i) {
        const QString nm = ds->steps[i].toMap().value(QStringLiteral("name")).toString();
        if (nm.contains(QStringLiteral("完整性")) && !nm.contains(QStringLiteral("资源")))
            return i;   // "校验 X 完整性" ✓；"校验游戏资源完整性"被排除
    }
    return -1;
}

int VersionBackend::findLoaderInstallStep(const QString& installId)
{
    auto* ds = dlSession(installId);
    if (!ds) return -1;
    for (int i = 0; i < ds->steps.size(); ++i) {
        const QString nm = ds->steps[i].toMap().value(QStringLiteral("name")).toString();
        if (nm.contains(QStringLiteral("安装")) && !nm.contains(QStringLiteral("安装器库")))
            return i;   // "安装 X" ✓；"下载 X 安装器库"被排除
    }
    return -1;
}

int VersionBackend::findLoaderLibsStep(const QString& installId)
{
    auto* ds = dlSession(installId);
    if (!ds) return -1;
    for (int i = 0; i < ds->steps.size(); ++i) {
        const QString nm = ds->steps[i].toMap().value(QStringLiteral("name")).toString();
        if (nm.contains(QStringLiteral("安装器库")))
            return i;
    }
    return -1;
}

void VersionBackend::updateStep(const QString& installId, int index, const QString& status, int percentage,

                                 qint64 bytesRecv, qint64 bytesTotal) {
    auto* ds = ensureSession(installId);

    if (index < 0 || index >= ds->steps.size()) return;

    // ── 状态机保护（2026-08-14 修复问题3：主文件 100% 不变完成）──
    // 背景：MC 下载与 forge/neoforge 下载并行，多个进度信号（byteProgress /
    // downloadViaYidao progress / installerLibsFileProgress）各自更新不同子步骤，
    // 但 loaderStepIdx 可能被多处指向；下载完成回调置 completed 后，若有迟到
    // 的 active 进度（如驿道 recv==total 的最后一跳）落到同一步骤，会把
    // completed 覆盖回 active → 步骤 100% 却永不"完成"。
    // 规则：非 completed/failed 状态不得降级已完成的步骤（active/pending 迟到更新
    // 一律忽略；显式重新激活由调用方先置 pending 再 active）。
    {
        QString curStatus = ds->steps[index].toMap().value(QStringLiteral("status")).toString();
        const bool terminal = (curStatus == QStringLiteral("completed")
                            || curStatus == QStringLiteral("failed")
                            || curStatus == QStringLiteral("skipped"));
        const bool downgrade = (status == QStringLiteral("active")
                             || status == QStringLiteral("pending"));
        if (terminal && downgrade) {
            // 迟到的 active/pending 更新忽略——不覆盖已完成状态
            return;
        }
    }

    // ── Update StepNode ──
    // 2026-08-14：统一钳制 percentage 到 [0,100]——驿道下载 recv 可能超过 total
    // （分片/206/合并场景），多处调用路径（显式 pct、bytesRecv/bytesTotal 自动计算）
    // 若某一路径未钳制，进度会突破 100%（实测主文件 110%）。
    if (percentage < 0) percentage = 0;
    if (percentage > 100) percentage = 100;

    // ── 进度单调（契约 §3）：active 步骤的百分比不得回退 ──
    // 旧实现把 percentage 原样写进 ds->steps（UI 读的是这份镜像），
    // 多路信号抢同一步骤时（如 loader 安装器库 → 安装阶段切换）百分比会往回跳。
    {
        const QVariantMap cur = ds->steps[index].toMap();
        const QString curStatus = cur.value(QStringLiteral("status")).toString();
        const int curPct = cur.value(QStringLiteral("percentage")).toInt();
        if (status == QStringLiteral("completed")) {
            percentage = 100;
        } else if (status == QStringLiteral("active") && curStatus == QStringLiteral("active")
                   && percentage < curPct) {
            percentage = curPct;
        }
    }

    auto* node = ds->pipeline()->stepNode(index);
    if (node) {
        if (status == "active") {
            node->setActive();
        } else if (status == "completed") {
            node->setCompleted();
        } else if (status == "failed") {
            node->setFailed();
        } else if (status == "pending") {
            node->forceStatus(StepStatus::Pending);
        } else if (status == "error") {
            node->setFailed();
        } else if (status == "skipped") {
            node->setSkipped();
        }
        if (bytesRecv > 0 && bytesTotal > 0)
            node->setByteProgress(bytesRecv, bytesTotal);
        // ── 2026-08-15：显式 percentage 必须在 setByteProgress 之后设置 ──
        // StepNode::setByteProgress 内部用 recv*100/total 重算并覆盖 m_percentage。
        // 原顺序（先 setPercentage 再 setByteProgress）会让字节口径覆盖显式 pct：
        // 驿道分片 recv 超额时 recv≥total → 显式 pct(99) 被覆盖成 100，而 status
        // 仍是 active → UI "100% 蓝点"永不转完成态。显式 pct 应优先。
        if (percentage > 0)
            node->setPercentage(percentage);
    }

    // ── Sync to old QVariantList ──
    QVariantMap step = ds->steps[index].toMap();

    // Auto-compute percentage from bytes if provided and no explicit percentage given
    if (percentage == 0 && bytesRecv > 0 && bytesTotal > 0) {
        percentage = (int)((bytesRecv * 100) / bytesTotal);
        if (percentage > 100) percentage = 100;   // 2026-08-14 钳制
    }

    QString oldStatus = step["status"].toString();
    step["status"] = status;
    step["percentage"] = percentage;
    step["bytesReceived"] = QVariant::fromValue<qint64>(bytesRecv);
    step["bytesTotal"] = QVariant::fromValue<qint64>(bytesTotal);
    ds->steps[index] = step;

    // Only log on actual state transitions (pending→active→completed→failed)
    // to avoid repeating identical completed-step info hundreds of times per second
    if (oldStatus != status) {
        qCInfo(logVersion).noquote()
            << QStringLiteral("步骤 id=%1 idx=%2 名称=%3 状态=%4 进度=%5% 字节=%6/%7KB")
               .arg(installId).arg(index)
               .arg(step["name"].toString())
               .arg(status)
               .arg(percentage)
               .arg(bytesRecv / 1024).arg(bytesTotal / 1024);
    }



    // Use throttled card update — direct updateCardFromSession on every progress event
    // would flood the main thread (QNetworkReply fires 60+ events/sec during downloads).
    if (!m_pendingCardUpdates.contains(installId))
        m_pendingCardUpdates.append(installId);
    if (!m_cardUpdateThrottle.isActive())
        m_cardUpdateThrottle.start();

    }







int VersionBackend::installRemainingSteps(const QString& sessionId) const {

    if (sessionId.isEmpty() || !m_downloadSessions.contains(sessionId)) return 0;

    int n = 0;

    auto* ds3 = dlSession(sessionId);
    if (!ds3) return n;

    for (const QVariant& v : ds3->steps) {

        QString s = v.toMap().value(QStringLiteral("status")).toString();

        if (s == QStringLiteral("pending") || s == QStringLiteral("active")) n++;

    }

    return n;

}



InstallCard VersionBackend::resourceCardToInstallCard(const QString& cardId) const
{
    InstallCard c;
    c.iid = cardId;
    const QVariantMap cm = m_extraCards.value(cardId);
    c.type = cm.value(QStringLiteral("type"), QStringLiteral("resource")).toString();
    c.name = cm.value(QStringLiteral("displayName"), cardId).toString();
    c.iconUrl = cm.value(QStringLiteral("iconUrl")).toString();
    c.progress = qBound(0.0, cm.value(QStringLiteral("totalProgress"), 0.0).toReal(), 1.0);
    c.speed = cm.value(QStringLiteral("speed"), QVariant::fromValue<qint64>(0)).value<qint64>();
    c.phase = cm.value(QStringLiteral("installPhase"), QString()).toString();
    c.remaining = 0;
    c.steps = QVariantList{};
    c.failed = cm.value(QStringLiteral("failed"), false).toBool();
    c.error = cm.value(QStringLiteral("error"), QString()).toString();
    c.canCancel = cm.value(QStringLiteral("canCancel"), true).toBool();
    return c;
}

void VersionBackend::addResourceCard(const QString& cardId, const QString& displayName, const QString& iconUrl) {

    QVariantMap c;
    c["installId"] = cardId;
    c["installType"] = QStringLiteral("resource");
    c["displayName"] = displayName;
    c["iconUrl"] = iconUrl;
    c["totalProgress"] = 0.0;
    c["speed"] = QVariant::fromValue<qint64>(0);
    c["installPhase"] = QString();
    c["remainingSteps"] = 0;
    c["steps"] = QVariantList{};
    c["failed"] = false;
    c["error"] = QString();
    c["canCancel"] = true;
    m_extraCards[cardId] = c;

    // ── 精准插入而非全量重建 ──
    if (m_installCardsModel && m_installCardsModel->findRowByIid(cardId) < 0) {
        InstallCard card;
        card.iid = cardId;
        card.name = displayName;
        card.iconUrl = iconUrl;
        card.type = QStringLiteral("resource");
        m_installCardsModel->appendRow(card);
    }
}



void VersionBackend::updateResourceCard(const QString& cardId, qreal progress, const QString& status, qint64 speed) {

    if (!m_extraCards.contains(cardId)) return;

    QVariantMap c = m_extraCards[cardId];
    c["totalProgress"] = progress;
    c["speed"] = QVariant::fromValue<qint64>(speed);
    if (!status.isEmpty()) c["installPhase"] = status;
    m_extraCards[cardId] = c;

    // ── 精准更新进度+速度+阶段 ──
    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(cardId);
        if (row >= 0) {
            m_installCardsModel->updateProgressAndSpeed(row, progress, speed);
            if (!status.isEmpty())
                m_installCardsModel->updatePhase(row, status);
        }
    }
}



void VersionBackend::failResourceCard(const QString& cardId, const QString& error) {

    if (!m_extraCards.contains(cardId)) return;

    QVariantMap c = m_extraCards[cardId];
    c["failed"] = true;
    c["error"] = error;
    c["canCancel"] = true;   // 失败态保留关闭按钮（手动关闭）
    m_extraCards[cardId] = c;

    // ── 全量刷新该行（failed/error/canCancel 各角色一起更新）──
    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(cardId);
        if (row >= 0)
            m_installCardsModel->updateRow(row, resourceCardToInstallCard(cardId));
    }
    // 独立文件任务即使在进度页未打开时也要收尾，避免日后切页出现历史失败卡。
    if (cardId.startsWith(QStringLiteral("mod:"))) {
        QTimer::singleShot(3500, this, [this, cardId]() {
            if (m_extraCards.value(cardId).value(QStringLiteral("failed")).toBool())
                removeResourceCard(cardId);
        });
    }
}



void VersionBackend::completeResourceCard(const QString& cardId) {

    if (!m_extraCards.contains(cardId)) return;

    QVariantMap c = m_extraCards[cardId];
    c["totalProgress"] = 1.0;
    c["installPhase"] = tr("已完成");
    c["speed"] = QVariant::fromValue<qint64>(0);
    c["failed"] = false;
    c["error"] = QString();
    c["canCancel"] = false;   // 完成态隐藏取消/关闭按钮（绿色定格）
    m_extraCards[cardId] = c;

    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(cardId);
        if (row >= 0)
            m_installCardsModel->updateRow(row, resourceCardToInstallCard(cardId));
    }
    if (cardId.startsWith(QStringLiteral("mod:"))) {
        QTimer::singleShot(3000, this, [this, cardId]() {
            const auto card = m_extraCards.value(cardId);
            if (!card.isEmpty() && !card.value(QStringLiteral("failed")).toBool()
                && !card.value(QStringLiteral("canCancel"), true).toBool())
                removeResourceCard(cardId);
        });
    }
}



void VersionBackend::removeResourceCard(const QString& cardId) {

    m_extraCards.remove(cardId);

    // ── 精准移除而非全量重建 ──
    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(cardId);
        if (row >= 0)
            m_installCardsModel->removeRow(row);
    }
}



// ═══════════════════════════════════════════════════════════
// 整合包任务卡片（原生卡片通道）
// 卡片生命周期：addTaskCard → updateTaskCard/Steps/Attachments →
//   完成/失败后由 DownloadQueueCard 自动收拢或手动关闭触发 dismissCard
//   → removeTaskCard。步骤格式与普通下载卡片一致（{name,status,percentage,show}），
//   QML 点阵/呼吸动画天然生效。
// ═══════════════════════════════════════════════════════════

InstallCard VersionBackend::taskCardToInstallCard(const QString& cardId) const
{
    InstallCard c;
    c.iid = cardId;
    const QVariantMap m = m_taskCards.value(cardId);
    c.name = m.value(QStringLiteral("displayName"), cardId).toString();
    c.type = QStringLiteral("modpack");
    c.iconUrl = m.value(QStringLiteral("iconUrl")).toString();
    c.progress = qBound(0.0, m.value(QStringLiteral("totalProgress"), 0.0).toReal(), 1.0);
    c.speed = m.value(QStringLiteral("speed"), QVariant::fromValue<qint64>(0)).value<qint64>();
    c.phase = m.value(QStringLiteral("installPhase"), QString()).toString();
    c.steps = m.value(QStringLiteral("steps")).toList();
    c.mods = m.value(QStringLiteral("mods")).toList();
    c.logs = m.value(QStringLiteral("logs")).toList();
    c.info = m.value(QStringLiteral("info")).toMap();
    c.failed = m.value(QStringLiteral("failed"), false).toBool();
    c.error = m.value(QStringLiteral("error"), QString()).toString();
    c.canCancel = m.value(QStringLiteral("canCancel"), true).toBool();
    c.canRetry = m.value(QStringLiteral("canRetry"), false).toBool();
    return c;
}

void VersionBackend::addTaskCard(const QString& cardId, const QString& displayName, const QString& iconUrl)
{
    if (cardId.isEmpty()) return;
    QVariantMap m;
    m[QStringLiteral("displayName")] = displayName;
    m[QStringLiteral("iconUrl")] = iconUrl;
    m[QStringLiteral("totalProgress")] = 0.0;
    m[QStringLiteral("speed")] = QVariant::fromValue<qint64>(0);
    m[QStringLiteral("installPhase")] = QString();
    m[QStringLiteral("steps")] = QVariantList{};
    m[QStringLiteral("mods")] = QVariantList{};
    m[QStringLiteral("logs")] = QVariantList{};
    m[QStringLiteral("info")] = QVariantMap{};
    m[QStringLiteral("failed")] = false;
    m[QStringLiteral("error")] = QString();
    m[QStringLiteral("canCancel")] = true;
    m[QStringLiteral("canRetry")] = false;
    m_taskCards.insert(cardId, m);

    if (m_installCardsModel && m_installCardsModel->findRowByIid(cardId) < 0)
        m_installCardsModel->appendRow(taskCardToInstallCard(cardId));
}

void VersionBackend::updateTaskCard(const QString& cardId, qreal progress, const QString& phase,
                                    bool failed, const QString& error, qint64 speed,
                                    bool canCancel, const QString& name)
{
    if (!m_taskCards.contains(cardId)) return;
    QVariantMap m = m_taskCards.value(cardId);
    m[QStringLiteral("totalProgress")] = qBound(0.0, progress, 1.0);
    if (!phase.isEmpty()) m[QStringLiteral("installPhase")] = phase;
    m[QStringLiteral("failed")] = failed;
    m[QStringLiteral("error")] = error;
    m[QStringLiteral("speed")] = QVariant::fromValue<qint64>(speed);
    m[QStringLiteral("canCancel")] = canCancel;
    if (!name.isEmpty()) m[QStringLiteral("displayName")] = name;
    m_taskCards.insert(cardId, m);

    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(cardId);
        if (row >= 0)
            m_installCardsModel->updateRow(row, taskCardToInstallCard(cardId));
    }
}

void VersionBackend::updateTaskCardSteps(const QString& cardId, const QVariantList& steps)
{
    if (!m_taskCards.contains(cardId)) return;
    QVariantMap m = m_taskCards.value(cardId);
    m[QStringLiteral("steps")] = steps;
    m_taskCards.insert(cardId, m);

    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(cardId);
        if (row >= 0)
            m_installCardsModel->updateRow(row, taskCardToInstallCard(cardId));
    }
}

void VersionBackend::updateTaskCardAttachments(const QString& cardId, const QVariantList& mods,
                                               const QVariantList& logs, const QVariantMap& info)
{
    if (!m_taskCards.contains(cardId)) return;
    QVariantMap m = m_taskCards.value(cardId);
    if (!mods.isEmpty()) m[QStringLiteral("mods")] = mods;
    if (!logs.isEmpty()) m[QStringLiteral("logs")] = logs;
    if (!info.isEmpty()) m[QStringLiteral("info")] = info;
    m_taskCards.insert(cardId, m);

    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(cardId);
        if (row >= 0)
            m_installCardsModel->updateRow(row, taskCardToInstallCard(cardId));
    }
}

void VersionBackend::removeTaskCard(const QString& cardId)
{
    const QVariantMap cardData = m_taskCards.value(cardId);
    QString modpackTarget = cardData.value(QStringLiteral("modpackTarget")).toString();
    QString modpackMc = cardData.value(QStringLiteral("modpackMc")).toString();
    const bool isModpackCard = cardData.contains(QStringLiteral("modpackTarget"))
                               || cardId.startsWith(QStringLiteral("modpack-"))
                               || cardId == m_modpackCardId;
    if (cardId == m_modpackCardId) {
        if (modpackTarget.isEmpty()) modpackTarget = m_modpackTargetVersion;
        if (modpackMc.isEmpty()) modpackMc = m_modpackMcVersion;
    }
    m_taskCards.remove(cardId);
    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(cardId);
        if (row >= 0)
            m_installCardsModel->removeRow(row);
    }
    if (isModpackCard) {
        // 任务卡消失后，它底下的 MC/合并会话永久脱离独立卡片展示；
        // 不依赖「当前 m_modpackCardId」——新旧任务重叠时旧卡也必须正确清理自己的会话。
        for (const QString& sid : {modpackTarget, modpackMc}) {
            if (sid.isEmpty()) continue;
            if (auto* ds = dlSession(sid)) {
                if (ds->modpackCardOwner.isEmpty() || ds->modpackCardOwner == cardId) {
                    ds->suppressStandaloneCard = true;
                    ds->modpackCardOwner = cardId;
                }
            }
            if (m_installCardsModel && sid != cardId) {
                const int row = m_installCardsModel->findRowByIid(sid);
                if (row >= 0) m_installCardsModel->removeRow(row);
            }
        }
        if (!modpackTarget.isEmpty() || !modpackMc.isEmpty())
            schedulePurgeModpackSessions(cardId, modpackTarget, modpackMc);
    }
    if (cardId == m_modpackCardId) {
        m_modpackCardId.clear();
        m_modpackTargetVersion.clear();
        m_modpackMcVersion.clear();
        m_modpackCancelHandler = nullptr;
    }
}

void VersionBackend::markSessionAsModpackChild(const QString& installId)
{
    if (installId.isEmpty() || m_modpackCardId.isEmpty()) return;
    if (auto* ds = dlSession(installId)) {
        ds->suppressStandaloneCard = true;
        ds->modpackCardOwner = m_modpackCardId;
    }
}

void VersionBackend::schedulePurgeModpackSessions(const QString& cardId,
                                                   const QString& targetVersion,
                                                   const QString& mcVersion)
{
    if (targetVersion.isEmpty() && mcVersion.isEmpty()) return;
    QPointer<VersionBackend> self(this);
    auto tries = std::make_shared<int>(0);
    auto purge = std::make_shared<std::function<void()>>();
    *purge = [self, cardId, targetVersion, mcVersion,
              wp = std::weak_ptr<std::function<void()>>(purge), tries]() {
        if (!self) return;
        bool waiting = false;
        for (const QString& sid : {targetVersion, mcVersion}) {
            if (sid.isEmpty()) continue;
            auto* sds = self->dlSession(sid);
            if (!sds) continue;
            // 会话已被新任务/手动安装接管（归属换了或抑制标记被 reset 清掉）→ 不归本次清理
            if (!sds->modpackCardOwner.isEmpty() && sds->modpackCardOwner != cardId)
                continue;
            if (!sds->suppressStandaloneCard && sds->modpackCardOwner.isEmpty())
                continue;
            const bool busy = self->m_mergedContexts.contains(sid)
                              || self->m_activeIds.contains(sid);
            if (busy && *tries < 60) { waiting = true; continue; }
            sds->suppressStandaloneCard = true;
            self->m_downloadSessions.remove(sid);
            sds->deleteLater();
            self->m_dlStates.remove(sid);
            self->m_pendingImports.remove(sid);
            if (self->m_installCardsModel) {
                const int row = self->m_installCardsModel->findRowByIid(sid);
                if (row >= 0) self->m_installCardsModel->removeRow(row);
            }
            self->destroyMergedContext(sid);
            qCInfo(logVersion) << QStringLiteral("[卡片] 已清理整合包任务底层会话: %1").arg(sid);
        }
        if (waiting) {
            ++(*tries);
            if (auto keep = wp.lock())
                QTimer::singleShot(1000, self.data(), [keep]() { (*keep)(); });
        }
    };
    // 旧会话可能仍有取消后迟到的网络/安装回调；等任务收尾窗口过去再摘除，
    // 期间会话已永久抑制为独立卡片，不会在进度页复活。
    QTimer::singleShot(60000, this, [purge]() { (*purge)(); });
}

void VersionBackend::setTaskCardRetry(const QString& cardId, bool canRetry, const QString& error)
{
    if (!m_taskCards.contains(cardId)) return;
    QVariantMap m = m_taskCards.value(cardId);
    m[QStringLiteral("canRetry")] = canRetry;
    if (!error.isEmpty() || canRetry == false)
        m[QStringLiteral("error")] = error;
    m_taskCards.insert(cardId, m);
    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(cardId);
        if (row >= 0)
            m_installCardsModel->updateRow(row, taskCardToInstallCard(cardId));
    }
}

bool VersionBackend::isLoaderFailure(const QString& installId) const
{
    auto* ds = dlSession(installId);
    auto* ctx = mergedContext(installId);
    // 加载器终态失败：MC 已下载完成（mcDownloadDone）且 ctx 已标记 installFailed
    return ds && ds->isFailed() && ctx && ctx->installFailed && ctx->mcDownloadDone;
}

bool VersionBackend::isLoaderFailureRetryable(const QString& installId) const
{
    if (!isLoaderFailure(installId)) return false;
    auto* ds = dlSession(installId);
    return isRetryableLoaderError(ds ? ds->errorMessage() : QString());
}

bool VersionBackend::canRetryLoaderInstall(const QString& installId) const
{
    auto* ds = dlSession(installId);
    if (!ds) return false;
    const QString t = ds->loaderType;
    return (t == QStringLiteral("forge") || t == QStringLiteral("neoforge")
            || t == QStringLiteral("fabric"));
}

// ── 整合包任务注册 / 会话卡片抑制 ──

void VersionBackend::setModpackCard(const QString& cardId, std::function<void()> cancelHandler)
{
    m_modpackCardId = cardId;
    m_modpackCancelHandler = std::move(cancelHandler);
}

void VersionBackend::updateModpackCardTargets(const QString& targetVersion, const QString& mcVersion)
{
    m_modpackTargetVersion = targetVersion;
    m_modpackMcVersion = mcVersion;
    if (!m_modpackCardId.isEmpty() && m_taskCards.contains(m_modpackCardId)) {
        QVariantMap m = m_taskCards.value(m_modpackCardId);
        m[QStringLiteral("modpackTarget")] = targetVersion;
        m[QStringLiteral("modpackMc")] = mcVersion;
        m_taskCards.insert(m_modpackCardId, m);
    }
    markSessionAsModpackChild(targetVersion);
    markSessionAsModpackChild(mcVersion);
}

bool VersionBackend::isModpackSessionSuppressed(const QString& installId) const
{
    if (m_modpackCardId.isEmpty()) return false;
    return installId == m_modpackTargetVersion || installId == m_modpackMcVersion;
}

qreal VersionBackend::installProgressOf(const QString& installId) const
{
    auto* ds = dlSession(installId);
    return ds ? qBound(0.0, ds->totalProgress(), 1.0) : 0.0;  // 2026-08-05 统一口径
}

qint64 VersionBackend::installSpeedOf(const QString& installId) const
{
    auto* ds = dlSession(installId);
    if (!ds) return 0;
    if (m_dlStates.contains(ds->mcVersion) && !ds->mcDownloadDone)
        return m_dlStates.value(ds->mcVersion).speed;
    // ── 2026-11-18 修「明明还在下载，速度却冻结不动」──
    // 上面那段过了之后（MC 下载已完成），旧代码无条件返回 ds->mlSpeed。
    // 但 mlSpeed 在两次速度窗口之间**刻意保留旧值、不写 0**（见 5814 行），
    // 加载器下载结束或卡住之后，这个陈旧值就会被永远当成「当前速度」返回：
    // 卡片速度从此钉在 1.x MB/s 不动，而模组下载那一路的真实速度被它一起加成，
    // 用户看到的就是「进度在走、速度不动」。
    // 只有加载器下载确实还在进行时才采信 mlSpeed；否则归零，
    // 让模组路（ModpackInstallTask 里读精卫引擎的窗口值）成为唯一的来源。
    if (ds->loaderDownloadActive)
        return ds->mlSpeed > 0 ? ds->mlSpeed : 0;
    return 0;
}

QVariantList VersionBackend::sessionSteps(const QString& installId) const
{
    // 整合包任务卡片透传：从会话 pipeline 取实时原子步骤（与 updateCardFromSession
    // 内部 buildPipelineSteps 同源；ds->steps 是陈旧 copy，pipeline 才是实时数据源）
    QVariantList steps;
    auto* ds = dlSession(installId);
    auto* pipeline = ds ? ds->pipeline() : nullptr;
    if (!pipeline) return steps;
    for (int i = 0; i < pipeline->totalSteps(); ++i) {
        auto* node = pipeline->stepNode(i);
        if (!node) continue;
        QVariantMap s;
        s[QStringLiteral("name")] = node->name();
        switch (node->status()) {
            case StepStatus::Pending:   s[QStringLiteral("status")] = QStringLiteral("pending"); break;
            case StepStatus::Active:    s[QStringLiteral("status")] = QStringLiteral("active"); break;
            case StepStatus::Completed: s[QStringLiteral("status")] = QStringLiteral("completed"); break;
            case StepStatus::Failed:    s[QStringLiteral("status")] = QStringLiteral("failed"); break;
            case StepStatus::Skipped:   s[QStringLiteral("status")] = QStringLiteral("skipped"); break;
        }
        s[QStringLiteral("percentage")] = node->percentage();
        s[QStringLiteral("show")] = !node->isHidden();
        steps.append(s);
    }
    return steps;
}



// ============================================================

// InstallCardModel  implementation

// ============================================================



InstallCardModel::InstallCardModel(QObject* parent)

    : QAbstractListModel(parent) {

    LOG_CARDS() << "InstallCardModel created";

}



int InstallCardModel::rowCount(const QModelIndex& parent) const {

    int c = parent.isValid() ? 0 : m_cards.size();

    LOG_CARDS() << "rowCount() =>" << c << " parent.valid=" << parent.isValid();

    return c;

}



QVariant InstallCardModel::data(const QModelIndex& index, int role) const {

    if (!index.isValid() || index.row() < 0 || index.row() >= m_cards.size()) {

        LOG_CARDS() << "data() SKIP idx=" << index.row() << " valid=" << index.isValid() << " size=" << m_cards.size();

        return QVariant();

    }

    const InstallCard& c = m_cards[index.row()];

    LOG_CARDS() << "data() row=" << index.row() << " role=" << role << " name=" << c.name;

    switch (role) {

    case IconUrlRole:   return c.iconUrl;
    case IidRole:       return c.iid;

    case NameRole:      return c.name;

    case TypeRole:      return c.type;

    case ProgressRole:  return c.progress;

    case SpeedRole:     return QVariant::fromValue<qint64>(c.speed);

    case PhaseRole:     return c.phase;

    case RemainingRole: return c.remaining;

        case EtaRole: return c.etaSeconds;

    case StepsRole:     return QVariant::fromValue(c.steps);  // QVariantList → JS array directly

    case FailedRole:    return c.failed;

    case ErrorRole:                return c.error;

    case TotalProgressVisibleRole: return c.totalProgressVisible;

    case HasUserDataImportRole:    return c.hasUserDataImport;

    case CanCancelRole:            return c.canCancel;

    case CanRetryRole:             return c.canRetry;

    case ImportFailedAtMsRole:     return QVariant::fromValue<qint64>(c.importFailedAtMs);

    default:                       return QVariant();

    }

}



QVariantMap InstallCardModel::cardDataAt(int row) const {

    QVariantMap out;

    if (row < 0 || row >= rowCount()) return out;

    const QModelIndex idx = index(row, 0);

    const auto names = roleNames();

    for (auto it = names.constBegin(); it != names.constEnd(); ++it)

        out.insert(QString::fromUtf8(it.value()), data(idx, it.key()));

    return out;

}

QHash<int, QByteArray> InstallCardModel::roleNames() const {

    return {

        {IconUrlRole, "iconUrl"},
        {IidRole, "iid"},

        {NameRole, "name"},

        {TypeRole, "type"},

        {ProgressRole, "progress"},

        {SpeedRole, "speed"},

        {PhaseRole, "phase"},

        {RemainingRole, "remaining"},

        {EtaRole, "eta"},

        {StepsRole, "steps"},

        {FailedRole, "failed"},

        {ErrorRole, "error"},

        {TotalProgressVisibleRole, "totalProgressVisible"},

        {HasUserDataImportRole, "hasUserDataImport"},

        {CanCancelRole, "canCancel"},

        {CanRetryRole, "canRetry"},

        {ImportFailedAtMsRole, "importFailedAtMs"}

    };

}



void InstallCardModel::updateProgressAndSpeed(int row, qreal progress, qint64 speed, qint64 etaSeconds) {
    if (row < 0 || row >= m_cards.size()) return;
    // Poll 模式下只更新内部字段，不发射 dataChanged
    // QML 端通过 Timer 轮询 cardData() 获取最新值
    const bool completionChanged = (m_cards[row].progress >= 1.0) != (progress >= 1.0);
    m_cards[row].progress = progress;
    m_cards[row].speed = speed;
    if (etaSeconds >= 0) m_cards[row].etaSeconds = etaSeconds;
    if (completionChanged) emit taskStateChanged();
}

const InstallCard* InstallCardModel::cardAt(int row) const {
    if (row < 0 || row >= m_cards.size()) return nullptr;
    return &m_cards[row];
}

void InstallCardModel::setLiveSpeedProvider(std::function<qint64(int row)> provider) {
    m_liveSpeed = std::move(provider);
}

void InstallCardModel::updateRow(int row, const InstallCard& card) {
    if (row < 0 || row >= m_cards.size()) return;
    // Poll 模式：只更新字段，不发射 dataChanged
    const auto& old = m_cards[row];
    const bool stateChanged = old.failed != card.failed || old.canCancel != card.canCancel
        || ((old.progress >= 1.0) != (card.progress >= 1.0));
    m_cards[row] = card;
    if (stateChanged) emit taskStateChanged();
}

// ── 原地更新步骤列表，保持 QVariantList 身份不变 ──
// QML Repeater 不会重建 delegate（因为 model 引用未变）
// 返回是否实际修改了任何字段
bool InstallCardModel::updateStepList(int row, const QVariantList& newSteps) {
    if (row < 0 || row >= m_cards.size()) return false;
    // Poll 模式：整体替换 steps，不发射 dataChanged
    // QML 端通过 cardData() 获取最新值，步骤 Repeater 会重建
    // （步骤变化频率低，重建开销可接受）
    m_cards[row].steps = newSteps;
    return true;
}

void InstallCardModel::updatePhase(int row, const QString& phase) {
    if (row < 0 || row >= m_cards.size()) return;
    // Poll 模式：只写字段，不发射 dataChanged
    m_cards[row].phase = phase;
}

void InstallCardModel::insertRow(int row, const InstallCard& card) {

    if (row < 0 || row > m_cards.size()) return;

    beginInsertRows(QModelIndex(), row, row);

    m_cards.insert(row, card);

    endInsertRows();

    emit generationChanged();

}



void InstallCardModel::appendRow(const InstallCard& card) {

    insertRow(m_cards.size(), card);

}



void InstallCardModel::removeRow(int row) {

    if (row < 0 || row >= m_cards.size()) return;

    beginRemoveRows(QModelIndex(), row, row);

    m_cards.removeAt(row);

    endRemoveRows();

    emit generationChanged();

}



int InstallCardModel::findRowByIid(const QString& iid) const {
    for (int i = 0; i < m_cards.size(); ++i) {
        if (m_cards[i].iid == iid) return i;
    }
    return -1;
}

QVariantMap InstallCardModel::cardData(int row) const {
    QVariantMap map;
    if (row < 0 || row >= m_cards.size()) return map;
    const auto& c = m_cards[row];
    map["iconUrl"] = c.iconUrl;
    map["iid"] = c.iid;
    map["name"] = c.name;
    map["type"] = c.type;
    map["progress"] = c.progress;
    // ── 2026-08-15：速度"抓取式"改造 ──
    // 缓存里的 speed 由 throttle 链每 200ms 写入；若轮询时现场聚合（provider），
    // 速度永远是最新实时值，不再依赖 byteProgress 回调排队刷新。
    // provider 返回 -1 表示该行不走现场聚合（保持缓存值）。
    map["speed"] = (m_liveSpeed ? m_liveSpeed(row) : static_cast<qint64>(c.speed));
    map["phase"] = c.phase;
    map["remaining"] = c.remaining;
    map["steps"] = c.steps;
    map["failed"] = c.failed;
    map["error"] = c.error;
    map["totalProgressVisible"] = c.totalProgressVisible;
    map["hasUserDataImport"] = c.hasUserDataImport;
    map["canCancel"] = c.canCancel;
    map["canRetry"] = c.canRetry;
    map["importFailedAtMs"] = c.importFailedAtMs;
    // 整合包任务卡片附属数据（QML 轮询消费；普通卡片为空，不影响既有逻辑）
    map["mods"] = c.mods;
    map["logs"] = c.logs;
    map["info"] = c.info;
    return map;
}



void InstallCardModel::rebuild(const QVector<InstallCard>& cards) {

    LOG_CARDS() << "rebuild() START oldSize=" << m_cards.size() << " newSize=" << cards.size()

                 << "gen=" << m_generation;

    for (int i = 0; i < cards.size(); ++i) {

        LOG_CARDS() << "  card[" << i << "] iid=" << cards[i].iid << " name=" << cards[i].name

                     << " progress=" << cards[i].progress << " steps=" << cards[i].steps.size();

    }



    // Poll 模式：同尺寸原地更新字段（不发 dataChanged，QML 靠 Timer 轮询）
    // 不同尺寸：full reset（必须，否则 ListView 计数不同步）
    if (cards.size() == m_cards.size()) {
        for (int i = 0; i < cards.size(); ++i) {
            m_cards[i] = cards[i];
        }
    } else {
        beginResetModel();
        m_cards = cards;
        endResetModel();
    }



    m_generation++;

    LOG_CARDS() << "rebuild() END rowCount=" << m_cards.size() << " gen=" << m_generation;

    emit generationChanged();

    LOG_CARDS() << "rebuild() emitted generationChanged";

}



// ============================================================

// rebuildInstallCards  -- unified card construction

// ============================================================



void VersionBackend::rebuildInstallCards() {

    // Batch + throttle: no more than every 200ms to avoid UI churn

    static constexpr qint64 kMinIntervalMs = 200;

    qint64 elapsed = m_cardsTimer.isValid() ? m_cardsTimer.elapsed() : kMinIntervalMs;

    

    if (!m_cardsRebuildPending) {

        if (elapsed < kMinIntervalMs) {

            // Still within cooldown — defer

            m_cardsRebuildPending = true;

            QTimer::singleShot(kMinIntervalMs - elapsed, this, [this]() {

                m_cardsRebuildPending = false;

                m_cardsTimer.restart();

                doRebuildInstallCards();

            });

        } else {

            m_cardsRebuildPending = true;

            m_cardsTimer.restart();

            QTimer::singleShot(0, this, [this]() {

                m_cardsRebuildPending = false;

                doRebuildInstallCards();

            });

        }

    }

}



void VersionBackend::activateVerifyOnDownloadsDone(const QString& versionId)

{

    // Check merged install sessions

    for (auto it = m_downloadSessions.begin(); it != m_downloadSessions.end(); ++it) {

        auto* d = dlSession(it.key());

        if (d && d->isMerged() && d->mcVersion == versionId) {

            qCDebug(logVersion).noquote() << QStringLiteral("[verify-scan]  merged session=%1").arg(it.key())
                << QStringLiteral("mcStepTotal=[%1,%2,%3]")
                    .arg(d->mcStepTotal[0]).arg(d->mcStepTotal[1]).arg(d->mcStepTotal[2])
                << QStringLiteral("mcStepDone=[%1,%2,%3]")
                    .arg(d->mcStepDone[0]).arg(d->mcStepDone[1]).arg(d->mcStepDone[2]);

            bool allDone = true;

            bool anyCategory = false;

            for (int ci = 0; ci < 3; ci++) {

                if (d->mcStepTotal[ci] <= 0) {

                    allDone = false;

                    continue;

                }

                anyCategory = true;

                if (d->mcStepDone[ci] < d->mcStepTotal[ci])

                    allDone = false;

            }

            if (allDone && anyCategory) {

                int verifyIdx = 3;

                if (verifyIdx < d->steps.size()) {

                    QVariantMap vstep = d->steps[verifyIdx].toMap();

                    qCDebug(logVersion) << QStringLiteral("[verify-scan]  allDone=true step.show=%1").arg(vstep.value("show").toBool() ? "true" : "false");

                    if (!vstep.value("show").toBool()) {

                        showStep(it.key(), verifyIdx);

                        updateStep(it.key(), verifyIdx, QStringLiteral("active"), 0);

                    } else {

                        // Step already visible — no action needed
                        qCDebug(logVersion) << QStringLiteral("[verify-scan]  步骤已可见(show=true) 跳过激活");

                    }

                }

            } else {

                // Not yet all done — will re-check on next progress update
                qCDebug(logVersion) << QStringLiteral("[verify-scan]  未满足条件 allDone=%1 anyCategory=%2").arg(allDone).arg(anyCategory);

            }

            return;

        }

    }

    // Pure MC (non-merged): set flag + immediate card rebuild

    if (m_dlStates.contains(versionId)) {

        auto& st = m_dlStates[versionId];

        bool allDone = true;

        bool anyCategory = false;

        for (int ci = 0; ci < 3; ci++) {

            if (st.catBytesTotal[ci] <= 0) {

                allDone = false;

                continue;

            }

            anyCategory = true;

            if (st.catBytesDl[ci] < st.catBytesTotal[ci])

                allDone = false;

        }

        if (allDone && anyCategory && !st.catsFullyDone) {

            st.catsFullyDone = true;

            doRebuildInstallCards();

        }

    }

}



void VersionBackend::doRebuildInstallCards() {

    // Build cards silently (no per-call logging — was drowning the log)

    if (!m_installCardsModel) {

        LOG_CARDS() << "  ABORT: m_installCardsModel is null!";

        return;

    }

    LOG_CARDS() << "  model qobject_cast<QAbstractItemModel>:"

                 << (qobject_cast<QAbstractItemModel*>(m_installCardsModel) ? "OK" : "FAIL")

                 << "qobject_cast<QAbstractListModel>:"

                 << (qobject_cast<QAbstractListModel*>(m_installCardsModel) ? "OK" : "FAIL");





    for (auto it = m_downloadSessions.begin(); it != m_downloadSessions.end(); ++it) {

        auto& ses = it.value();
auto* ds = dlSession(it.key());

    }



    QVector<InstallCard> cards;

    QSet<QString> seen;



    // 1. Iterate sessions: build mod_loader cards from session state

    for (auto sit = m_downloadSessions.constBegin(); sit != m_downloadSessions.constEnd(); ++sit) {

        const QString& sid = sit.key();

        // 整合包运行期间：MC/加载器会话并入任务卡片子步骤，不生成独立卡片（杜绝双卡）
        if (isModpackSessionSuppressed(sid)) continue;
        if (auto* sds = dlSession(sid); sds && sds->suppressStandaloneCard) continue;

        auto* ds = dlSession(sid);

        bool mlPending = ds->hasPendingLoader && !ds->pendingLoaderName.isEmpty();

        bool mlActive = m_mlInstallers.contains(sid) && m_mlInstallers.value(sid)->isRunning();

        bool mlMerged = ds->isMerged();

        bool mlFailed = ds ? ds->isFailed() : false;

        if (!mlActive && !mlFailed && !mlPending && !mlMerged) continue;



        QString cardId = mlPending ? ds->pendingLoaderName : sid;

        InstallCard c;

        c.iid = cardId;

        c.type = QStringLiteral("mod_loader");

        c.name = cardId;

        c.progress = qBound(0.0, ds->totalProgress(), 1.0); // Show real progress even while MC downloads

        // Speed: aggregate MC + ML installer + Fabric API

        {

            qint64 s = 0;

            if (!mlPending) {

                // Check both session flag (legacy) and merged context for mc-download-done
                bool mcDoneOnSession = ds->mcDownloadDone;
                bool mcDoneOnCtx = false;
                if (auto* mctx = mergedContext(sid)) mcDoneOnCtx = mctx->mcDownloadDone;
                bool mcActive = m_dlStates.contains(ds->mcVersion) && !mcDoneOnSession && !mcDoneOnCtx;

                if (mcActive)  s += m_dlStates[ds->mcVersion].speed;

            }

            // Add ML installer download speed (while actively running)
            // ── 2026-08-15：用显式 loaderDownloadActive 标志 ──
            // isModLoaderInstalling() 覆盖不到驿道下载主文件阶段（verify-only
            // 模式 m_running=false）→ 主文件速度恒 0。显式标志在
            // downloadViaYidao 开始时置位、完成/失败复位，主文件/安装器库
            // 下载阶段都能计入速度。
            if (ds->loaderDownloadActive && ds->mlSpeed > 0)

                s += ds->mlSpeed;

            // Add Fabric API download speed (while pending)

            if (ds->fabricApiPending && ds->fabSpeed > 0)

                s += ds->fabSpeed;

            c.speed = s;

        }

        // Per-task phase from session's own step state (not shared m_installPhase)
        if (mlFailed) {
            c.phase = QStringLiteral("失败");
        } else if (mlPending) {
            c.phase = tr("等待原版 %1 下载完成").arg(ds->pendingLoaderMc);
        } else if (ds) {
            // Find the first active or pending step
            QString computedPhase;
            bool hasActive = false;
            for (int si = 0; si < ds->steps.size(); si++) {
                auto st = ds->steps[si].toMap();
                QString stStatus = st.value("status").toString();
                if (stStatus == QStringLiteral("active")) {
                    computedPhase = st.value("name").toString();
                    hasActive = true;
                    break;
                }
                if (stStatus == QStringLiteral("pending") && computedPhase.isEmpty()) {
                    computedPhase = st.value("name").toString();
                }
            }
            if (hasActive) {
                c.phase = computedPhase;
            } else {
                // Fall back to global phase (for non-step-based status like "校验中" / "连通性测试中")
                c.phase = m_installPhase;
            }
        } else {
            c.phase = m_installPhase;
        }

        c.remaining = mlPending ? 0 : installRemainingSteps(sid);

        c.steps = ds->steps; // ds->steps is populated by rebuildSteps() for merged installs

        c.failed = mlFailed;

        c.error = ds ? ds->errorMessage() : QString{};

        c.hasUserDataImport = ds->hasImportPending;

        c.canCancel = !(ds->hasImportPending && ds->steps.size() > 0 &&

            ds->steps.last().toMap().value("status").toString() == "active");

        // 加载器终态失败卡片提供「重试」入口（MC 已就绪，重试只重跑加载器）
        c.canRetry = mlFailed;
        if (auto* mctx = mergedContext(sid)) c.canRetry = mctx->installFailed;

        c.importFailedAtMs = ds->importFailedAtMs;

        // Total progress bar: visible during download AND install (colors differ in QML)

        {

            bool hasActiveStep = false;

            if (!mlPending && !mlFailed) {

                for (const QVariant& vs : ds->steps) {

                    QVariantMap step = vs.toMap();

                    if (step.value(QStringLiteral("status")).toString() == QStringLiteral("active")) {

                        hasActiveStep = true;

                        break;

                    }

                }

            }

            c.totalProgressVisible = hasActiveStep;

        }

        cards.append(c);

        seen.insert(cardId);

        if (ds->isMerged() && !ds->mcVersion.isEmpty()) seen.insert(ds->mcVersion);

    }



    // 2. Version cards — from DownloadSession for pure MC installs

    for (auto sit = m_downloadSessions.constBegin(); sit != m_downloadSessions.constEnd(); ++sit) {

        const QString& sid = sit.key();

        if (seen.contains(sid)) continue;

        // 整合包运行期间：纯原版会话卡片抑制（并入任务卡片子步骤）
        if (isModpackSessionSuppressed(sid)) { seen.insert(sid); continue; }

        auto* ds = dlSession(sid);

        if (!ds) continue;
        if (ds->suppressStandaloneCard) { seen.insert(sid); continue; }   // 整合包任务底层会话：不复活独立卡片

        // Skip merged sessions (already built by Section 1)

        if (ds->isMerged()) continue;

        // Skip sessions with pending loader (shown as loader card in Section 1)

        if (ds->hasPendingLoader && !ds->pendingLoaderName.isEmpty()) continue;



        seen.insert(sid);



        // Build card from DownloadSession data

        // 字节统计在本类的 DlState 上（非合并会话），传给 toCard 才能算 ETA
        const DlState st = m_dlStates.value(sid);

        // ETA：进度线性外推（bytesTotal 在这条路径上拿不到，不能靠字节算）
        const qreal p = qBound<qreal>(0.0, ds->totalProgress(), 1.0);
        const qint64 spd = ds->currentSpeed();
        qint64 eta = 0;
        if (spd > 0 && p > 0.02 && p < 0.999) {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            auto& anchor = m_etaAnchors[sid];
            if (anchor.first <= 0 || anchor.second > p + 0.05) {
                anchor = qMakePair(now, p);   // 新建锚点 / 进度回退则重置
            } else if (p > anchor.second + 0.002) {
                const qint64 dt = now - anchor.first;
                const qreal dp = p - anchor.second;
                if (dt >= 1200 && dp > 0)
                    eta = static_cast<qint64>(dt / 1000.0 * (1.0 - p) / dp);
            }
        } else if (p <= 0.02 || p >= 0.999) {
            m_etaAnchors.remove(sid);
        }

        InstallCard c = ds->toCard(sid, sid, QStringLiteral("version"),
                                    st.bytesDl, st.bytesTotal, eta);

        // Ensure consistent name/type

        c.name = sid;

        c.type = QStringLiteral("version");

        cards.append(c);

    }


    // 3. Resource cards (from m_extraCards)

    for (auto it = m_extraCards.begin(); it != m_extraCards.end(); ++it) {

        const QString& cardId = it.key();

        if (seen.contains(cardId)) continue;

        cards.append(resourceCardToInstallCard(cardId));

    }

    // 4. 整合包任务卡片（from m_taskCards，全量字段：steps/mods/logs/info）

    for (auto it = m_taskCards.constBegin(); it != m_taskCards.constEnd(); ++it) {

        if (seen.contains(it.key())) continue;

        cards.append(taskCardToInstallCard(it.key()));

        seen.insert(it.key());

    }



    LOG_CARDS() << "  total cards built:" << cards.size() << " (incremental)";

    // Incremental update: avoid full rebuild which causes QML flicker
    // 1. Remove cards no longer present
    for (int i = m_installCardsModel->count() - 1; i >= 0; --i) {
        QModelIndex mi = m_installCardsModel->index(i, 0);
        QVariant existingIid = m_installCardsModel->data(mi, InstallCardModel::IidRole);
        bool found = false;
        for (const auto& c : cards) {
            if (c.iid == existingIid.toString()) { found = true; break; }
        }
        if (!found) {
            m_installCardsModel->removeRow(i);
        }
    }
    // 2. Add or update cards
    for (const auto& c : cards) {
        int row = m_installCardsModel->findRowByIid(c.iid);
        if (row >= 0) {
            m_installCardsModel->updateRow(row, c);
        } else {
            m_installCardsModel->appendRow(c);
        }
    }
    // Cards rebuilt silently (incremental, no flicker)

}



void VersionBackend::prefetchVersionJson(const QString& versionId)

{

    // Already cached or has pending prefetch

    if (m_prefetchedJson.contains(versionId)) return;

    

    // Check local cache first (fast path)

    const QString cachedJsonPath = m_gameDir

        + QStringLiteral("/versions/") + versionId

        + QStringLiteral("/") + versionId + QStringLiteral(".json");

    QFile cachedFile(cachedJsonPath);

    if (cachedFile.exists() && cachedFile.open(QIODevice::ReadOnly)) {

        QByteArray data = cachedFile.readAll();

        cachedFile.close();

        if (!data.isEmpty()) {

            m_prefetchedJson[versionId] = data;

            qCInfo(logVersion) << QStringLiteral("从本地缓存预取版本JSON 版本=%1").arg(versionId);

            return;

        }

    }



    // Fire BMCLAPI request in background (fire-and-forget)

    auto* nam = new QNetworkAccessManager(this);

    QString url = QStringLiteral("https://bmclapi2.bangbang93.com/version/%1/json")

                      .arg(versionId);

    QNetworkRequest req{QUrl(url)};

    req.setRawHeader("User-Agent", "ShadowLauncher/1.0");

    req.setTransferTimeout(10000);



    QNetworkReply* reply = nam->get(req);

    qCInfo(logVersion) << QStringLiteral("从BMCLAPI预取版本JSON 版本=%1").arg(versionId);



    connect(reply, &QNetworkReply::finished, this,

            [this, nam, reply, versionId]() {

                reply->deleteLater();

                nam->deleteLater();



                if (reply->error() == QNetworkReply::NoError) {

                    QByteArray data = reply->readAll();

                    if (!data.isEmpty()) {

                        m_prefetchedJson[versionId] = data;

                        qCInfo(logVersion) << QStringLiteral("预缓存版本JSON 版本=%1 大小=%2KB").arg(versionId).arg(data.size() / 1024);

                    }

                } else {

                    qCDebug(logVersion)

                        << "Prefetch failed for" << versionId

                        << ":" << reply->errorString();

                    // Silently ignore — installVersion will do its own three-source race

                }

            });

}



// ─── User data import ─────────────────────────────────────────────



void VersionBackend::setPendingUserDataImport(const QString& installId, const QString& archivePath)

{

    m_pendingImports[installId] = archivePath;



    // Also set on existing session if it exists

    if (m_downloadSessions.contains(installId)) {

        ensureSession(installId);

        auto* ds = dlSession(installId);

        ds->hasImportPending = true;

        ds->importArchivePath = archivePath;



        // Append "导入用户数据" step to existing steps (only if not already there)

        bool alreadyHasImport = false;

        for (const auto& st : ds->steps) {

            if (st.toMap().value("name").toString().contains("导入用户数据")) {

                alreadyHasImport = true;

                break;

            }

        }

        if (!alreadyHasImport) {

            QVariantMap importStep;

            importStep["name"] = tr("导入用户数据");

            importStep["status"] = QStringLiteral("pending");

            importStep["percentage"] = 0;

            importStep["bytesReceived"] = QVariant::fromValue<qint64>(0);

            importStep["bytesTotal"] = QVariant::fromValue<qint64>(0);

            importStep["weight"] = 0.03;

            importStep["show"] = true;

            ds->steps.append(importStep);

        }

    }

    qCInfo(logVersion) << QStringLiteral("用户数据导入已标记 版本=%1 归档=%2").arg(installId, archivePath);

    // ── 精准更新卡片 (导入步骤已追加到 ds->steps) ──
    updateCardFromSession(installId);

}



void VersionBackend::cancelPendingUserDataImport(const QString& installId)

{

    m_pendingImports.remove(installId);

    if (m_downloadSessions.contains(installId)) {

        ensureSession(installId);

        auto* ds = dlSession(installId);

        ds->hasImportPending = false;

        ds->importArchivePath.clear();

        ds->importFailedAtMs = 0;

        // Remove the last step if it's the import step

        if (!ds->steps.isEmpty()) {

            QVariantMap last = ds->steps.last().toMap();

            if (last.value("name").toString().contains("导入用户数据")) {

                ds->steps.removeLast();

            }

        }

    }

    qCInfo(logVersion) << QStringLiteral("用户数据导入已取消 版本=%1").arg(installId);

    // ── 精准更新卡片 (导入步骤已从 ds->steps 移除) ──
    updateCardFromSession(installId);

}



void VersionBackend::dismissCard(const QString& installId)

{

    // ── 资源卡片（模组/光影/资源包文件下载）：关闭即移除卡片并清注册 ──
    if (m_extraCards.contains(installId)) {
        removeResourceCard(installId);
        return;
    }

    // ── 整合包任务卡片：关闭即移除卡片并清注册 ──
    // 若任务仍注册（进行中/待重试加载器）：先触发任务取消（放弃=回滚清理），再移除卡片
    if (m_taskCards.contains(installId)) {
        if (installId == m_modpackCardId && m_modpackCancelHandler) {
            qCInfo(logVersion) << QStringLiteral("[卡片] 关闭整合包任务卡片，触发取消/清理 card=%1").arg(installId);
            auto handler = m_modpackCancelHandler;
            handler();
        }
        removeTaskCard(installId);
        return;
    }

    m_downloadSessions.remove(installId);

    m_pendingImports.remove(installId);

    // Clean up DownloadSession if present

    if (auto* ds = m_downloadSessions.take(installId)) {

        ds->deleteLater();

    }

    // Remove from active ids if present

    m_activeIds.removeAll(installId);

    if (m_activeCount > 0) m_activeCount--;

    // ── 精准移除卡片而非全量重建 ──
    if (m_installCardsModel) {
        int row = m_installCardsModel->findRowByIid(installId);
        if (row >= 0)
            m_installCardsModel->removeRow(row);
    }

    // Clean up merged context if present
    destroyMergedContext(installId);

}

void VersionBackend::dismissAllCompleted()

{

    QStringList toDismiss;

    for (auto it = m_downloadSessions.begin(); it != m_downloadSessions.end(); ++it) {

        const auto& ses = it.value();

        auto* ds = dlSession(it.key());

        if (ds && (ds->isFailed() || (ds->totalProgress() >= 1.0 && !ds->hasPendingLoader))) {

            toDismiss.append(it.key());

        }

    }

    // 资源卡片：已失败或已完成（totalProgress>=1.0）的才清
    for (auto it = m_extraCards.constBegin(); it != m_extraCards.constEnd(); ++it) {
        const QVariantMap& cm = it.value();
        if (cm.value(QStringLiteral("failed"), false).toBool()
            || cm.value(QStringLiteral("totalProgress"), 0.0).toReal() >= 1.0)
            toDismiss.append(it.key());
    }
    // 整合包任务卡片：已失败或已完成（totalProgress>=1.0）的才清
    for (auto it = m_taskCards.constBegin(); it != m_taskCards.constEnd(); ++it) {
        const QVariantMap& cm = it.value();
        if (cm.value(QStringLiteral("failed"), false).toBool()
            || cm.value(QStringLiteral("totalProgress"), 0.0).toReal() >= 1.0)
            toDismiss.append(it.key());
    }

    for (const auto& id : toDismiss) {

        dismissCard(id);

    }

}





void VersionBackend::startUserDataImport(const QString& installId)

{

    if (!m_downloadSessions.contains(installId)) return;

    ensureSession(installId);

    auto* ds = dlSession(installId);



    qCInfo(logVersion) << QStringLiteral("开始导入用户数据 版本=%1").arg(installId);

    emit logMessage(tr("正在导入用户数据..."));



    // Show and activate the import step (step 6 for merged installs)

    int importStepIdx = ds->steps.size() - 1;

    updateStep(installId, importStepIdx, QStringLiteral("active"), 0);



    // Run import synchronously (it's just unzipping and copying)

    UserDataBackend importer;

    QString gameDir = m_gameDir;

    QString versionId = installId;



    // The import executes, then we emit finish/complete

    bool ok = false;

    QString error;

    {

        QZipReader zip(ds->importArchivePath);

        if (zip.status() != QZipReader::NoError) {

            error = QStringLiteral("ZIP文件读取失败");

        } else {

            // 2026-08-19：目标 = 版本实际游戏目录（布局感知，散装=versions/<id>）。
            // 旧代码写死 versions/<id>/game → 散装布局下游戏读版本目录根 → 数据错位。
            QString targetGame = m_isolation
                ? m_isolation->getVersionGameDir(versionId)
                : (gameDir + QStringLiteral("/versions/") + versionId);

            QDir().mkpath(targetGame);



            QList<QZipReader::FileInfo> allFiles = zip.fileInfoList();

            int totalItems = 0, doneItems = 0;

            for (const auto& fi : allFiles) {

                if (fi.filePath.startsWith("game/") && !fi.isDir) totalItems++;

            }



            bool anyFailed = false;

            for (const auto& fi : allFiles) {

                if (!fi.filePath.startsWith("game/")) continue;

                if (fi.isDir) continue;

                QString relPath = fi.filePath.mid(5);

                QString dstPath = targetGame + "/" + relPath;

                QDir().mkpath(QFileInfo(dstPath).absolutePath());



                if (QFileInfo::exists(dstPath)) {

                    QString fn = QFileInfo(dstPath).fileName();

                    if (fn == "options.txt") { doneItems++; continue; }

                    if (fn == "servers.dat") { doneItems++; continue; }

                }



                QFile out(dstPath);

                if (out.open(QIODevice::WriteOnly)) {

                    QByteArray data = zip.fileData(fi.filePath);

                    out.write(data);

                    out.close();

                } else {

                    anyFailed = true;

                }

                doneItems++;

                if (totalItems > 0 && doneItems % 20 == 0) {

                    int pct = 5 + (doneItems * 90 / totalItems);

                    updateStep(installId, importStepIdx, QStringLiteral("active"), pct);

                }

            }

            zip.close();



            if (anyFailed) {

                error = QStringLiteral("部分文件写入失败，用户数据可能不完整");

                ok = false;

            } else {

                ok = true;

            }

        }

    }



    if (ok) {

        updateStep(installId, importStepIdx, QStringLiteral("completed"), 100);

        emit logMessage(tr("用户数据导入完成"));

    } else {

        // Mark step as failed with error

        updateStep(installId, importStepIdx, QStringLiteral("failed"), 0);

        if (ds) ds->markFailed(tr("用户数据导入失败：%1\n版本已成功安装，但用户数据未能导入。\n可手动从压缩包恢复数据。卡片将在60秒后关闭。")

                        .arg(error));

        ds->importFailedAtMs = QDateTime::currentMSecsSinceEpoch();

        emit logMessage(tr("用户数据导入失败: %1").arg(error));

    }



    ds->hasImportPending = false;

    ds->importArchivePath.clear();



    // Emit final completion

    emit installComplete(installId);

    emit installFinished(ds ? !ds->isFailed() : true);

    setInstalling(false);  // always reset, even on failure

}

// ── Helper: recursive copy skipping existing files ──
// 每个文件复制后校验目标大小与源一致；不一致则删除目标残缺文件并返回 false（调用方应终止安装）。
static bool copyRecursiveMissing(const QString& srcDir, const QString& dstDir, QAtomicInt* cancel = nullptr)
{
    QDirIterator it(srcDir, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    QDir sDir(srcDir);
    while (it.hasNext()) {
        if (cancel && cancel->loadAcquire()) return false;
        it.next();
        const QString relPath = sDir.relativeFilePath(it.filePath());
        const QString dstPath = dstDir + QStringLiteral("/") + relPath;
        if (it.fileInfo().isDir()) {
            QDir().mkpath(dstPath);
        } else if (QFileInfo::exists(dstPath) && !it.fileInfo().isDir()) {
            // 目标已存在：大小一致视为已就绪；大小不一致说明是上次中断留下的
            // 空/半截产物（例如 0 字节核心 jar）→ 删掉用本次已验证的源文件覆盖。
            const qint64 srcSize = it.fileInfo().size();
            const qint64 dstSize = QFileInfo(dstPath).size();
            if (srcSize == dstSize) continue;
            qCWarning(logVersion) << QStringLiteral("[安装] 目标已存在但大小不符，替换: %1 (源 %2 B / 现有 %3 B)")
                .arg(dstPath).arg(srcSize).arg(dstSize);
            if (!QFile::remove(dstPath)) continue;
            QDir().mkpath(QFileInfo(dstPath).absolutePath());
            if (!QFile::copy(it.filePath(), dstPath)) {
                qCWarning(logVersion) << QStringLiteral("[安装] 文件覆盖失败: %1").arg(it.filePath());
                return false;
            }
            if (QFileInfo(dstPath).size() != srcSize) {
                qCCritical(logVersion) << QStringLiteral("[安装] 文件复制校验失败: %1 源 %2 字节 ≠ 目标 %3 字节，删除残缺文件")
                    .arg(dstPath).arg(srcSize).arg(QFileInfo(dstPath).size());
                QFile::remove(dstPath);
                return false;
            }
        } else if (!QFileInfo::exists(dstPath)) {
            QDir().mkpath(QFileInfo(dstPath).absolutePath());
            const qint64 srcSize = it.fileInfo().size();
            if (!QFile::copy(it.filePath(), dstPath)) {
                qCWarning(logVersion) << QStringLiteral("[安装] 文件复制失败: %1").arg(it.filePath());
                return false;
            }
            const qint64 dstSize = QFileInfo(dstPath).size();
            if (srcSize != dstSize) {
                qCCritical(logVersion) << QStringLiteral("[安装] 文件复制校验失败: %1 源 %2 字节 ≠ 目标 %3 字节，删除残缺文件")
                    .arg(dstPath).arg(srcSize).arg(dstSize);
                QFile::remove(dstPath);
                return false;
            }
            // 大文件（JAR）打印实际字节数便于排查残缺小包问题
            if (srcSize >= 1024 * 1024)
                qCInfo(logVersion) << QStringLiteral("[安装] 已复制: %1 (%2 字节)").arg(dstPath).arg(dstSize);
        }
    }
    return true;
}



// 后台最终拷贝完成后的主线程收尾：断言产物 → 成功 finishInstall / 失败清理 / 取消收尾。
void VersionBackend::finalizeMergedCopyResult(const QString& installId, const QString& tempDir,
                                              bool copyOk, bool cancelled)
{
    Q_UNUSED(tempDir);
    auto* ctx = m_mergedContexts.value(installId, nullptr);
    if (ctx) {
        ctx->finalizeCopyRunning = false;
        ctx->finalizeCopyCancel.reset();
    }
    const bool aborted = cancelled || !ctx || ctx->failed || ctx->abandoned;
    auto* ds = dlSession(installId);
    if (aborted) {
        qCInfo(logVersion) << QStringLiteral("[取消] 最终拷贝后台任务已中止: id=%1 (%2)").arg(installId)
                                  .arg(cancelled ? QStringLiteral("copy cancelled") : QStringLiteral("context gone/failed"));
        destroyMergedContext(installId);
        if (!m_gameDir.isEmpty())
            cleanupCanceledVersion(installId, m_gameDir);
        return;
    }

    const QString dstVer = m_gameDir + QStringLiteral("/versions/") + installId;
    // ── 产物断言（2026-12-17）：成功前必须确认核心 JAR 与版本 JSON 都在 ──
    // 加载器安装器各路径旧实现会在「没找到原版核心 / 复制失败」时只打 warning
    // 仍 emit finished(true)。这里做最后一道闸：缺任一关键产物 → 走失败分支，
    // 绝不允许「安装完成」后启动才报「核心 Jar 未找到」。
    if (copyOk && QDir(dstVer).exists()) {
        const QFileInfo jarFi(dstVer + QStringLiteral("/") + installId + QStringLiteral(".jar"));
        const QFileInfo jsonFi(dstVer + QStringLiteral("/") + installId + QStringLiteral(".json"));
        if (!jarFi.exists() || !jarFi.isFile() || jarFi.size() <= 0
            || !jsonFi.exists() || !jsonFi.isFile() || jsonFi.size() <= 0) {
            copyOk = false;
            qCCritical(logVersion) << QStringLiteral("[安装] 安装产物不完整: jar=%1(%2B) json=%3(%4B)")
                .arg(jarFi.exists() ? 1 : 0).arg(jarFi.size())
                .arg(jsonFi.exists() ? 1 : 0).arg(jsonFi.size());
        }
    }
    if (!copyOk) {
        // 残缺拷贝：删除目标版本文件夹并抛出安装失败
        emit logMessage(tr("[失败] 安装文件拷贝校验失败，已清理残缺产物"));
        if (ds) {
            for (int i = 0; i < ds->steps.size(); i++)
                updateStep(installId, i, QStringLiteral("failed"), 0);
            ds->markFailed(tr("安装文件拷贝校验失败（文件不完整）"));
        }
        if (!m_gameDir.isEmpty())
            cleanupCanceledVersion(installId, m_gameDir);
        destroyMergedContext(installId);
        setInstalling(false);
        startNextFromQueue();
        emit installFinished(false);
        return;
    }

    // 拷贝真正完成后才把步骤标 completed / 进度置 1.0，避免后台拷贝期间 QML 误报完成。
    if (ds) {
        for (int i = 0; i < ds->steps.size(); i++)
            updateStep(installId, i, QStringLiteral("completed"), 100);
        ds->m_rawTotalProgress = 1.0;
        ds->smoothProgress = 1.0;
    }

    // ── 清理原版 MC 版本文件夹 —— 已删除（P0 数据丢失，2026-11-25）──
    // 成功路径不允许删除任何用户已存在的目录（见 cleanupCanceledVersion 的"本次新建"守卫）。
    if (ds && !ds->mcVersion.isEmpty())
        refreshInstalled();   // 列表对账，但不删任何目录

    emit logMessage(tr("安装完成"));
    setInstallPhase(tr("完成"));
    refreshInstalled();
    refreshInstalled();
    // ── Fabric API 未下载完：标记封装完成但暂不收尾，等 API 完成后统一 finishInstall ──
    if (ds && ds->fabricApiPending) {
        auto* ctx2 = m_mergedContexts.value(installId, nullptr);
        if (ctx2) ctx2->bootstrapperDone = true;
        qCInfo(logVersion) << QStringLiteral("[TRACE-f] 封装+copy 完成 ctx2=%1 等待 Fabric API 后收尾")
            .arg(ctx2 ? QStringLiteral("yes") : QStringLiteral("NULL"));
        // 等 API：不 finishInstall、不复位安装状态、不发 installFinished（避免 QML 提前收尾）
        return;
    }
    finishInstall(installId);
    setInstalling(false);
    startNextFromQueue();
    emit installFinished(true);
}

// ── MergedInstallContext lifecycle ──

MergedInstallContext* VersionBackend::createMergedContext(const QString& installId,
                                                          const QString& mcVersion,
                                                          const QString& loaderType,
                                                          const QString& loaderVersion)
{
    destroyMergedContext(installId);

    auto* ctx = new MergedInstallContext;
    ctx->installId = installId;
    ctx->mcVersion = mcVersion;
    ctx->loaderType = loaderType;
    ctx->loaderVersion = loaderVersion;

    // Create or share temp directory with another context using the same MC version
    QString uuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    ctx->tempDir = QDir::tempPath() + QStringLiteral("/shadow-merged-") + uuid;
    for (auto cIt = m_mergedContexts.constBegin(); cIt != m_mergedContexts.constEnd(); ++cIt) {
        if (cIt.value() && cIt.value()->mcVersion == mcVersion && !cIt.value()->tempDir.isEmpty()
            && !cIt.value()->installFailed && !cIt.value()->failed) {
            ctx->tempDir = cIt.value()->tempDir;
            qDebug() << "[install] Shared temp dir" << ctx->tempDir << "for MC" << mcVersion;
            break;
        }
    }
    bool isNewTempDir = !QDir(ctx->tempDir).exists();
    if (isNewTempDir) {
        QDir().mkpath(ctx->tempDir);
        TempTracker::record(ctx->tempDir);
        qCInfo(logVersion) << QStringLiteral("[追踪] 新建临时目录: %1").arg(ctx->tempDir);
    }

    // Create ModLoaderInstaller (redirected to temp dir)
    ctx->installer = new ModLoaderInstaller(this);
    ctx->installer->setGameDir(ctx->tempDir);
    ctx->installer->setLibraryCacheDirs(m_gameDir, QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                                            + QStringLiteral("/shadow/cache/mc/SHA-1"));
    // 2026-08-15：加载器安装器库/依赖库下载默认镜像优先（不跟随全局 fileSource）
    ctx->installer->setPreferOfficial(SourcePolicy::routeFor(
        SourcePolicy::RequestClass::LoaderArtifact,
        DownloadSourcePolicy::PreferOfficial,
        DownloadSourcePolicy::PreferOfficial).preferOfficial);
    attachJavaFinder(ctx->installer, this);

    // ── Signal connections for merged context installers ──

    // finished: bootstrapper done → copy results to game dir
    // The installer writes everything to tempDir; we copy version + libs + assets on success.
    // Cancel = just destroy tempDir, no orphaned files in game dir.
    connect(ctx->installer, &ModLoaderInstaller::finished, this,
        [this, installId, tempDir = ctx->tempDir](bool success, const QString& errMsg) {
            auto* ds = dlSession(installId);
            // 用户已取消（cancelVersionInstall 置 ctx->failed）：不复制产物，
            // 直接销毁 merged context + 清理版本残留（installer 同步安装已停止）
            if (auto* cctx = m_mergedContexts.value(installId, nullptr); cctx && cctx->failed) {
                qCInfo(logVersion) << QStringLiteral("[取消] merged installer finished after cancel, cleanup id=%1")
                    .arg(installId);
                destroyMergedContext(installId);
                if (!m_gameDir.isEmpty())
                    cleanupCanceledVersion(installId, m_gameDir);
                return;
            }
            if (success) {
                // 最终产物从临时目录拷贝到真实游戏目录（版本文件夹 + libraries + assets，
                // 5000+ 文件/几百 MB）。旧实现在主线程同步 copyRecursiveMissing，校验刚结束
                // 就冻结 UI 约 1~1.7s；现在整段放后台线程，主线程只接收结果做收尾。
                // 步骤完成态/进度 1.0 也等拷贝完成后再置，避免 QML 在拷贝期间误报完成。
                const QString srcVer = tempDir + QStringLiteral("/versions/") + installId;
                const QString dstVer = m_gameDir + QStringLiteral("/versions/") + installId;
                const bool dstVerExisted = QDir(dstVer).exists();
                if (!dstVerExisted)
                    m_installCreatedDirs.insert(QDir::cleanPath(dstVer));
                qCInfo(logVersion) << QStringLiteral("[TRACE-f] copy: srcVer=%1 exists=%2 dstVer=%3")
                    .arg(srcVer).arg(QDir(srcVer).exists() ? 1 : 0).arg(dstVer);
                const QString gameDir = m_gameDir;
                const QString mcVerForScan = ds ? ds->mcVersion : QString();
                auto copyToken = std::make_shared<QAtomicInt>(0);
                if (auto* cctx = m_mergedContexts.value(installId, nullptr)) {
                    cctx->finalizeCopyRunning = true;
                    cctx->finalizeCopyCancel = copyToken;
                }
                QPointer<VersionBackend> self(this);
                QThreadPool::globalInstance()->start(
                    [installId, tempDir, srcVer, dstVer, gameDir, mcVerForScan, dstVerExisted, copyToken, self]() {
                    bool copyOk = copyToken->loadAcquire() == 0;
                    if (copyOk && QDir(srcVer).exists()) {
                        QDir().mkpath(dstVer);
                        if (!copyRecursiveMissing(srcVer, dstVer, copyToken.get())) {
                            copyOk = false;
                            if (!copyToken->loadAcquire())
                                qCWarning(logVersion) << QStringLiteral("[安装] 版本文件夹拷贝校验失败: %1").arg(srcVer);
                        } else {
                            qCInfo(logVersion) << QStringLiteral("[TRACE-f] copy done, dstVer files: %1")
                                .arg(QDir(dstVer).entryList(QDir::Files).join(QLatin1Char(',')));
                        }
                    } else if (copyOk) {
                        // ── OptiFine（QProcess 安装器模式）：安装器自己决定产物文件夹名，
                        //    它不等于用户填的安装名（如 1.21.4-OptiFine_HD_U_J3）。
                        //    新实现：产物落进 dstVer(=installName)，再把里面的 <producer>.json/.jar
                        //    改名成 <installName>.* 并改写 JSON 的 id 字段。
                        QDir tvDir(tempDir + QStringLiteral("/versions"));
                        const QStringList extraDirs = tvDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
                        QString producerDir;
                        for (const QString& d : extraDirs) {
                            if (d == mcVerForScan || d == installId) continue;
                            const QString cand = tempDir + QStringLiteral("/versions/") + d;
                            if (QFileInfo::exists(cand + QStringLiteral("/") + d + QStringLiteral(".json"))) {
                                producerDir = d;
                                break;
                            }
                        }
                        if (producerDir.isEmpty()) {
                            if (!dstVerExisted) QDir(dstVer).removeRecursively();
                            copyOk = false;
                            qCWarning(logVersion) << QStringLiteral("[TRACE-f] srcVer 不存在且安装器无产物，版本文件夹拷贝失败: %1").arg(srcVer);
                        } else {
                            QDir().mkpath(dstVer);
                            const QString producerPath = tempDir + QStringLiteral("/versions/") + producerDir;
                            if (!copyRecursiveMissing(producerPath, dstVer, copyToken.get())) {
                                copyOk = false;
                                if (!copyToken->loadAcquire())
                                    qCWarning(logVersion) << QStringLiteral("[安装] OptiFine 版本文件夹拷贝校验失败: %1").arg(producerPath);
                            } else if (!rewireVersionDirToId(dstVer, producerDir, installId)) {
                                copyOk = false;
                                qCWarning(logVersion) << QStringLiteral("[安装] OptiFine 产物改名失败(期望 %1): %2")
                                    .arg(installId, producerDir);
                            } else {
                                qCInfo(logVersion) << QStringLiteral("[安装] OptiFine 产物已落到用户安装名: %1 (安装器原名 %2)")
                                    .arg(installId, producerDir);
                            }
                        }
                    }

                    // 2. Copy libraries (skip existing)
                    const QString srcLib = tempDir + QStringLiteral("/libraries");
                    const QString dstLib = gameDir + QStringLiteral("/libraries");
                    if (copyOk && QDir(srcLib).exists()) {
                        QDir().mkpath(dstLib);
                        if (!copyRecursiveMissing(srcLib, dstLib, copyToken.get())) {
                            copyOk = false;
                            if (!copyToken->loadAcquire())
                                qCWarning(logVersion) << QStringLiteral("[安装] 库文件拷贝校验失败: %1").arg(srcLib);
                        } else {
                            qCInfo(logVersion) << QStringLiteral("[安装] 库文件拷贝完成: %1").arg(srcLib);
                        }
                    }

                    // 3. Copy assets (skip existing)
                    const QString srcAssets = tempDir + QStringLiteral("/assets");
                    const QString dstAssets = gameDir + QStringLiteral("/assets");
                    if (copyOk && QDir(srcAssets).exists()) {
                        QDir().mkpath(dstAssets);
                        if (!copyRecursiveMissing(srcAssets, dstAssets, copyToken.get())) {
                            copyOk = false;
                            if (!copyToken->loadAcquire())
                                qCWarning(logVersion) << QStringLiteral("[安装] 资源文件拷贝校验失败: %1").arg(srcAssets);
                        } else {
                            qCInfo(logVersion) << QStringLiteral("[安装] 资源文件拷贝完成: %1").arg(srcAssets);
                        }
                    }

                    const bool cancelled = copyToken->loadAcquire() != 0;
                    if (auto* app = QCoreApplication::instance()) {
                        QMetaObject::invokeMethod(app, [self, installId, tempDir, copyOk, cancelled]() {
                            if (self) self->finalizeMergedCopyResult(installId, tempDir, copyOk, cancelled);
                        }, Qt::QueuedConnection);
                    }
                });
                return;
            } else {
                const QString failErr = errMsg.isEmpty() ? tr("模组加载器安装失败") : errMsg;
                // ── 可重试型安装失败自动重装 1 次（网络/超时类；配置/校验类直接终态）──
                // 整合包会话（isModpackSessionSuppressed）不在此自动重试——由任务层
                // ModpackInstallTask 统一自动重试 1 次，避免与手动安装场景叠加成 2 次。
                auto* cctx = m_mergedContexts.value(installId, nullptr);
                if (cctx && !cctx->failed && !isModpackSessionSuppressed(installId)
                    && isRetryableLoaderError(failErr) && cctx->loaderAutoRetryCount < 1) {
                    cctx->loaderAutoRetryCount++;
                    emit logMessage(tr("%1 安装失败: %2，正在自动重装（第 %3 次）...")
                                        .arg(ds ? ds->loaderType : QString(), failErr)
                                        .arg(cctx->loaderAutoRetryCount + 1));
                    // 保持安装态（不终态收尾）；复位加载器步骤后重跑安装
                    QTimer::singleShot(800, this, [this, installId]() {
                        resetLoaderStepsForRetry(installId);
                        proceedToLoaderInstall(installId);
                    });
                    return;
                }
                if (ds) {
                    for (int i = 0; i < ds->steps.size(); i++)
                        updateStep(installId, i, QStringLiteral("failed"), 0);
                }
                emit logMessage(tr("[失败] 模组加载器安装失败: %1").arg(failErr));
                finalizeMergedFailure(installId, failErr);
                return;
            }
            setInstalling(false);
            startNextFromQueue();
            emit installFinished(success);
        });

    // ── waitingForMC：Fabric 库下载完（parallelMode）→ 标记 loader 就绪 ──
    // Fabric 路径关键：merged 的 ctx->installer 必须接上 waitingForMC，否则
    // ctx->loaderJarReady 永远 false → MC 下载完成后 onVersionDownloadFinished 不调
    // proceedToLoaderInstall → fabricFinalize/step3 封装从不执行 → 版本文件夹残缺。
    connect(ctx->installer, &ModLoaderInstaller::waitingForMC, this,
        [this, installId]() {
            auto* ds = dlSession(installId);
            auto* ctx = m_mergedContexts.value(installId, nullptr);
            qCInfo(logVersion) << QStringLiteral("[TRACE-f] waitingForMC(merged) id=%1 dsFound=%2 mcDone=%3")
                .arg(installId).arg(ds ? 1 : 0).arg(ctx ? (ctx->mcDownloadDone ? 1 : 0) : -1);
            if (ds && ds->isMerged()) {
                ds->loaderDownloadReady = true;
                if (ctx)
                    ctx->loaderJarReady = true;
                // ⚠ MC 完成标志必须读 ctx->mcDownloadDone（onVersionDownloadFinished 的
                // merged 汇合处只置 ctx 标志，ds->mcDownloadDone 从未被置位）：
                // MC 先完成（Timeline B）时若读 ds 标志恒为 false → 永不 proceed → 导入永不完成。
                if (ctx && ctx->mcDownloadDone)
                    proceedToLoaderInstall(installId);
            }
        });

    // stepProgress: update step percentage (skip if already completed)
    connect(ctx->installer, &ModLoaderInstaller::stepProgress, this,
        [this, installId](int step, int percentage) {
            auto* ds = dlSession(installId);
            if (!ds) return;
            // ── 2026-11-06：语义映射，不再用 step-1+4 ──
            // 安装器语义固定为 1=主文件/配置、2=校验（Fabric 无校验，2=依赖库）、3=安装，
            // 但 Fabric 的步骤序列是 配置/依赖库/安装（没有校验），算术偏移会把
            // stepProgress(2) 之后的分步进度对错位置；Forge 的 stepProgress(3) 会被
            // 算到依赖库而不是"安装 Forge"。
            int stepIdx = step - 1;
            if (ds->isMerged()) {
                const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
                if (step <= 1)
                    stepIdx = stepIndexByKey(installId, evMap.artifactKey);
                else if (step == 2)
                    stepIdx = stepIndexByKey(installId,
                        evMap.verifyKey.isEmpty() ? evMap.libsKey : evMap.verifyKey);
                else
                    stepIdx = stepIndexByKey(installId, evMap.installKey);
            }
            // 2026-11-20：index 找不到时按名字兜底。合并安装的版本是自定义 id，
            // stepIndexByKey(installKey) 可能返回 -1，于是安装器报上来的百分比被
            // 静默丢弃 —— 这就是「安装 Forge 恒 0%」的另一半原因（前半是回调恒 nullptr）。
            if (stepIdx < 0) {
                for (int i = ds->steps.size() - 1; i >= 0; --i) {
                    const QString n = ds->steps[i].toMap().value(QStringLiteral("name")).toString();
                    if (n.startsWith(QStringLiteral("安装 "))) { stepIdx = i; break; }
                }
                qCInfo(logVersion) << QStringLiteral("[安装] stepProgress 索引缺失，按名称兜底到 idx=%1（step=%2 pct=%3）")
                                          .arg(stepIdx).arg(step).arg(percentage);
            }
            // Don't overwrite already-completed steps (e.g. forgeStep1_verify maps to download step 4)
            if (stepIdx >= 0 && stepIdx < ds->steps.size()) {
                auto curStep = ds->steps[stepIdx].toMap();
                if (curStep.value(QStringLiteral("status")).toString() == QStringLiteral("completed"))
                    return;
            }
            qCInfo(logVersion) << QStringLiteral("[安装] 安装器进度 step=%1 pct=%2 → idx=%3")
                                      .arg(step).arg(percentage).arg(stepIdx);
            updateStep(installId, stepIdx, (percentage >= 100) ? QStringLiteral("completed") : QStringLiteral("active"), percentage);
            if (!ds->isMerged()) {
                int totalSteps = qMax(ds->steps.size(), 1);
                qreal raw = (qMin(stepIdx, totalSteps - 1) + percentage / 100.0) / totalSteps;
                ds->m_rawTotalProgress = raw;
                ds->smoothProgress = ds->smoothProgress <= 0.0 ? raw * 0.7 : ds->smoothProgress * 0.3 + raw * 0.7;
            }
        });

    // progressChanged: update step display (compute idx from installer step)
    connect(ctx->installer, &ModLoaderInstaller::progressChanged, this,
        [this, installId](int step, int /*totalSteps*/, const QString& desc) {
            setInstallPhase(tr("模组加载器: ") + desc);
            auto* ds = dlSession(installId);
            if (!ds) return;
            // ── 2026-08-15 重写：merged 步骤映射全用精确语义查找 ──
            // Forge/NeoForge 的 progressChanged step 语义：1=下载主文件、2=校验、3=安装。
            // 步骤数组：主文件(4) → 安装器库(5) → 校验(6) → 安装(7)。
            // ⚠ findStepByName("完整性") 会误命中"校验游戏资源完整性"(idx=3)——
            // 它包含"完整性"三字且排在 idx=6 之前！verify 信号若驱动 idx=3，
            // MC 资源校验被提前标 active/completed，而 loader 校验永不更新
            // （实测"安装都开始了校验还在冒三点"）。必须用排除"资源"的精确查找。
            // ⚠ findStepByName("安装") 会误命中"下载 X 安装器库"（也含"安装"）。
            int stepIdx = -1;
            if (ds->isMerged()) {
                // 安装器语义 → 步骤 key：由 LoaderEvents 表决定（C 项：事件与步骤解耦）
                const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
                // ── 2026-11-06：进入下一步 = 上一步已完成 ──
                // 旧实现漏了这步：Fabric 配置步（step1）只被置 active，永远没人标 completed，
                // 步骤一直显示"下载 Fabric 配置 0%"直到安装器整体结束被兜底标绿
                // （用户看到的"Fabric 进度恒为 0、等 MC 下完瞬间 100%"）。
                if (step > 1) {
                    int prevIdx = -1;
                    if (step == 2)
                        prevIdx = stepIndexByKey(installId, evMap.artifactKey);
                    else if (step == 3)
                        prevIdx = stepIndexByKey(installId,
                            evMap.verifyKey.isEmpty() ? evMap.libsKey : evMap.verifyKey);
                    if (prevIdx >= 0)
                        updateStep(installId, prevIdx, QStringLiteral("completed"), 100);
                }
                if (step <= 1)      stepIdx = stepIndexByKey(installId, evMap.artifactKey);
                else if (step == 2) stepIdx = evMap.verifyKey.isEmpty()
                                                 ? -1 : stepIndexByKey(installId, evMap.verifyKey);
                else if (step >= 3) stepIdx = stepIndexByKey(installId, evMap.installKey);
                if (stepIdx < 0) stepIdx = (step - 1 + 4);  // fallback 旧逻辑
            } else {
                stepIdx = step - 1;
            }
            if (stepIdx >= 0 && stepIdx < ds->steps.size()) {
                // Only show as active if not already completed
                auto curStep = ds->steps[stepIdx].toMap();
                if (curStep.value(QStringLiteral("status")).toString() != QStringLiteral("completed")) {
                    if (!curStep.value(QStringLiteral("show")).toBool())
                        showStep(installId, stepIdx);
                    updateStep(installId, stepIdx, QStringLiteral("active"), 0);
                    ds->loaderStepIdx = stepIdx;
                }
            }
        });

    // byteProgress: download speed display
    // ── 2026-08-15：速度改"抓取式"后此 handler 只负责写速度源头 ──
    // ds->mlSpeed 由 QML 轮询 cardData() → liveSpeed provider 现场读取聚合，
    // 不再需要在此排队 throttle 刷新（8ac3cc8 的排队已移除）。
    connect(ctx->installer, &ModLoaderInstaller::byteProgress, this,
        [this, installId](const QString& /*file*/, qint64 received, qint64 total, qint64 speed) {
            auto* ds = dlSession(installId);
            if (!ds) return;
            ds->mlBytesDl = received;
            ds->mlBytesAll = total;
            ds->mlSpeed = speed;
        });

    // ── verifyStarted / verifyFinished（2026-08-15 重写：精确驱动 loader 校验步骤）──
    // ⚠ 2026-08-14 版本用 findStepByName("完整性")——模糊子串匹配误命中
    // "校验游戏资源完整性"(idx=3)，把 MC 资源校验提前标 active/completed，
    // 而 loader 校验步骤(idx=6)从未被驱动 → 一直 active 冒三点，直到安装完成
    // 被兜底循环标绿（实测 23:11:56.589 idx=6/idx=7 同一毫秒 completed）。
    // 现在用 findLoaderVerifyStep()：只匹配"校验 X 完整性"（排除含"资源"的步骤）。
    connect(ctx->installer, &ModLoaderInstaller::verifyStarted, this,
        [this, installId]() {
            auto* ds = dlSession(installId);
            if (!ds) return;
            const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
            int vi = evMap.verifyKey.isEmpty() ? -1 : stepIndexByKey(installId, evMap.verifyKey);
            if (vi >= 0) {
                showStep(installId, vi);
                updateStep(installId, vi, QStringLiteral("active"), 0);
            }
        });
    connect(ctx->installer, &ModLoaderInstaller::verifyFinished, this,
        [this, installId](bool ok) {
            auto* ds = dlSession(installId);
            if (!ds) return;
            const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
            int vi = evMap.verifyKey.isEmpty() ? -1 : stepIndexByKey(installId, evMap.verifyKey);
            if (vi >= 0)
                updateStep(installId, vi, ok ? QStringLiteral("completed")
                                             : QStringLiteral("failed"), ok ? 100 : 0);
        });

    // 安装器库下载步骤联动（forge/neoforge：与 MC 下载并行）
    connect(ctx->installer, &ModLoaderInstaller::installerLibsStarted, this,
        [this, installId]() {
            auto* ds = dlSession(installId);
            if (!ds) return;
            ds->loaderDownloadActive = true;   // 2026-08-15：安装器库下载计入速度
            // ── 2026-11-06：按 key 找步骤，不再按中文名"安装器库" ──
            // 步骤显示名早已统一为"下载 <Loader> 依赖库"（StepKeys::displayName），
            // 名称里没有"安装器库"三字 → 旧匹配永远失败：步骤既不 active 也没进度，
            // 只在安装器整体结束时被兜底标绿（Forge/NeoForge 实测）。
            const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
            const int libsIdx = stepIndexByKey(installId, evMap.libsKey);
            if (libsIdx >= 0) {
                ds->loaderStepIdx = libsIdx;   // byteProgress 落到依赖库步骤（不再污染主文件步骤）
                updateStep(installId, libsIdx, QStringLiteral("active"), 0);
            }
        });
    connect(ctx->installer, &ModLoaderInstaller::installerLibsFailed, this,
        [this, installId](const QString& err) {
            auto* ds = dlSession(installId);
            if (!ds) return;
            // ── 2026-08-15：安装器库下载失败 → 步骤标 failed（不再"失败也标绿"）──
            // 原实现 installerLibsDone 无条件标 completed，srgutils 所有源失败也
            // 显示 100% 完成（日志铁证 23:08:29.872）。失败应如实显示。
            qCWarning(logVersion) << QStringLiteral("[安装] 安装器库下载失败，安装器库步骤标 failed: %1").arg(err);
            const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
            const int libsIdx = stepIndexByKey(installId, evMap.libsKey);
            if (libsIdx >= 0)
                updateStep(installId, libsIdx, QStringLiteral("failed"), 0);
        });
    connect(ctx->installer, &ModLoaderInstaller::installerLibsDone, this,
        [this, installId]() {
            auto* ds = dlSession(installId);
            if (!ds) return;
            ds->loaderDownloadActive = false;   // 2026-08-15：安装器库下载结束
            // 按 key 找依赖库步骤（显示名是"下载 <Loader> 依赖库"，不含"安装器库"）
            const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
            const int libsIdx = stepIndexByKey(installId, evMap.libsKey);
            if (libsIdx >= 0) {
                // ── 2026-08-15：若 installerLibsFailed 已把本步骤标 failed，
                // 不得再用 completed 覆盖（否则"失败也标绿"）──
                QString curStatus = ds->steps[libsIdx].toMap()
                                        .value(QStringLiteral("status")).toString();
                if (curStatus != QStringLiteral("failed"))
                    updateStep(installId, libsIdx, QStringLiteral("completed"), 100);
                // ── 2026-08-14：完成后清空 detail（否则"100% + 剩余 N"自相矛盾）──
                if (auto* node = ds->pipeline()->stepNode(libsIdx))
                    node->setDetail(QString());
            }
            // ── 2026-08-15：loaderStepIdx 复位到安装步骤 ──
            // 依赖库完成后的 byteProgress（安装阶段）不应再写依赖库步骤。
            int installIdx = stepIndexByKey(installId, evMap.installKey);
            if (installIdx >= 0)
                ds->loaderStepIdx = installIdx;
        });
    connect(ctx->installer, &ModLoaderInstaller::installerLibsFileProgress, this,
        [this, installId](int done, int total) {
            auto* ds = dlSession(installId);
            if (!ds) return;
            const int remain = qMax(0, total - done);
            // 按 key 找依赖库步骤（2026-11-06：旧实现按名称"安装器库"匹配，
            // 步骤显示名早已改成"下载 <Loader> 依赖库"，于是这里永远不命中 →
            // Forge/NeoForge 的依赖库步骤全程没有百分比）。
            const auto evMap = ShadowLauncher::LoaderEvents::forLoader(ds->loaderType);
            const int libsIdx = stepIndexByKey(installId, evMap.libsKey);
            if (libsIdx < 0) return;
            // ── 2026-08-14：改走 updateStep（统一钳制 + 状态机保护）──
            // 原实现直接 node->setDetail/setPercentage，绕过 percentage 钳制与
            // completed 状态保护（done 超 total 时破 100%；完成步骤被迟到回调改 detail）。
            int pct = (total > 0) ? qBound(0, done * 100 / total, 100) : 0;
            updateStep(installId, libsIdx, QStringLiteral("active"), pct, 0, 0);
            // detail：仅未完成时更新（已完成步骤不再显示"剩余 X"）
            if (auto* node = ds->pipeline()->stepNode(libsIdx)) {
                QString curStatus = ds->steps[libsIdx].toMap()
                                        .value(QStringLiteral("status")).toString();
                bool terminal = (curStatus == QStringLiteral("completed")
                              || curStatus == QStringLiteral("failed")
                              || curStatus == QStringLiteral("skipped"));
                if (!terminal) {
                    node->setDetail(remain > 0
                        ? QStringLiteral("剩余 %1 个文件").arg(remain)
                        : QString());
                }
            }
        });

    // logMessage: forward
    connect(ctx->installer, &ModLoaderInstaller::logMessage, this, &VersionBackend::logMessage);

    // toastMessage: forward (e.g. auto Java download during loader install)
    connect(ctx->installer, &ModLoaderInstaller::toastMessage, this, &VersionBackend::toastMessage);

    // javaAutoInstalled: forward (Java 列表刷新用，不弹 toast)
    connect(ctx->installer, &ModLoaderInstaller::javaAutoInstalled, this, &VersionBackend::javaAutoInstalled);

    m_mergedContexts[installId] = ctx;
    return ctx;
}

DownloadSession* VersionBackend::prepareMergedSession(const QString& installName,
                                                       const QString& mcVersion,
                                                       const QString& loaderType,
                                                       const QString& loaderVersion)
{
    auto* ds = ensureSession(installName);
    if (!ds) return nullptr;
    if (isModpackSessionSuppressed(installName)) {
        ds->suppressStandaloneCard = true;
        if (ds->modpackCardOwner.isEmpty())
            ds->modpackCardOwner = m_modpackCardId;
    }
    ds->clearFailure();
    ds->setMerged(true);
    ds->mcVersion = mcVersion;
    ds->loaderType = loaderType;
    ds->loaderVer = loaderVersion;
    ds->mcBytesDl = 0;
    ds->mcBytesAll = 0;
    ds->mlBytesDl = 0;
    ds->mlBytesAll = 0;
    ds->mlBytesDone = 0;
    ds->mlFileTotal = 0;
    for (int i = 0; i < 3; i++) { ds->mcStepDone[i] = 0; ds->mcStepTotal[i] = 0; }
    ds->mcFileAdded.clear();
    return ds;
}

DownloadSession* VersionBackend::beginLoaderInstall(const QString& installName,
                                                   const QString& mcVersion,
                                                   const QString& loaderType,
                                                   const QString& loaderVersion,
                                                   const ShadowLauncher::LoaderPlan::Plan& plan)
{
    auto* ds = prepareMergedSession(installName, mcVersion, loaderType, loaderVersion);
    if (!ds) return nullptr;
    rebuildStepsByKeys(installName, plan.keys, plan.weights, plan.shows, plan.loaderLabel);
    updateStep(installName, 0, QStringLiteral("active"), 0);
    updateCardFromSession(installName, installName, QStringLiteral("mod_loader"));
    ds->loadedStep = 1;
    setInstalling(true);
    setInstallPhase(tr("下载中..."));
    return ds;
}

int VersionBackend::cleanupOrphanTempDirsIfIdle()
{
    // 危险边界：还有活跃合并上下文 / 正在安装 / 下载器在跑 → 一律不动
    if (!m_mergedContexts.isEmpty()) return 0;
    if (isInstalling()) return 0;
    for (auto* d : m_downloaders) {
        if (d && d->isRunning()) return 0;
    }

    const QString trackerDir = TempTracker::trackerDir();
    const int before = QDir(trackerDir).entryList({ QStringLiteral("*.track") }, QDir::Files).size();
    if (before == 0) return 0;
    TempTracker::cleanupOrphans();
    const int after = QDir(trackerDir).entryList({ QStringLiteral("*.track") }, QDir::Files).size();
    const int removed = qMax(0, before - after);
    if (removed > 0)
        qCInfo(logVersion) << QStringLiteral("[追踪] 取消后清扫遗留临时目录: %1 个").arg(removed);
    return removed;
}

void VersionBackend::destroyMergedContext(const QString& installId)
{
    if (auto* c = m_mergedContexts.value(installId, nullptr); c && c->finalizeCopyRunning) {
        // 最终拷贝仍读 tempDir：只发取消，真正销毁等 finalizeMergedCopyResult。
        c->failed = true;
        if (c->finalizeCopyCancel) c->finalizeCopyCancel->storeRelease(1);
        qCInfo(logVersion) << QStringLiteral("[取消] destroyMergedContext 延后到最终拷贝结束: %1").arg(installId);
        return;
    }
    auto* ctx = m_mergedContexts.take(installId);
    if (!ctx) return;

    // Only delete temp dir if no other context uses it (shared when same mcVersion)
    bool lastUser = true;
    for (auto cIt = m_mergedContexts.constBegin(); cIt != m_mergedContexts.constEnd(); ++cIt) {
        if (cIt.value() && cIt.value()->tempDir == ctx->tempDir) {
            lastUser = false; break;
        }
    }
    // 安装 worker/bootstrapper/同步安装（installLegacy2/1 主线程跑）仍在写 tempDir
    // （解压/复制/java 安装器）时不能删目录，否则访问冲突崩溃（0xc0000005）
    const bool workerBusy = ctx->installer
        && (ctx->installer->installWorkerBusy() || ctx->installer->bootstrapperRunning()
            || ctx->installer->syncInstallRunning() || ctx->installer->installerLibsCleanupPending());
    if (!ctx->tempDir.isEmpty() && lastUser && !workerBusy) {
        // ── 2026-11-14：删除搬到后台线程 ──
        // 原实现在主线程 d.removeRecursively() 删整个合并临时目录
        // （解压出来的几千个 MC 文件 / 几百 MB）。实测 Forge 安装收尾
        // 固定卡 667ms / 695ms，大整合包更久 —— 用户看到的就是「装完了却卡一下」。
        // 现在主线程只登记，删除交给线程池；删成功才 forget，
        // 失败则留着 .track 让 TempTracker::cleanupOrphans() 下次兜底。
        const QString dir = ctx->tempDir;
        qCInfo(logVersion) << QStringLiteral("[追踪] 临时目录转入后台清理: %1").arg(dir);
        // 用 QThreadPool 直接投递（Qt 6 对丢弃 QFuture 的 QtConcurrent::run 报 C4858）
        QThreadPool::globalInstance()->start([dir]() {
            bool gone = true;
            if (QDir(dir).exists()) {
                QDir d(dir);
                gone = d.removeRecursively();
            }
            if (gone) {
                TempTracker::forget(dir);
            } else {
                qCWarning(logVersion) << QStringLiteral("[追踪] 后台清理未完成，留待孤儿清扫: %1").arg(dir);
            }
        });
    } else if (!ctx->tempDir.isEmpty() && lastUser && workerBusy) {
        // ── 取消后临时目录必须清干净（2026-11-05 实测：取消一次留下 673MB / 4048 文件）──
        // 旧实现只是"跳过"，把清理甩给下次启动的 TempTracker::cleanupOrphans()。
        // 用户取消后看到的是"磁盘上还压着半个游戏"，这就是没清干净。
        // 现在改成延迟重试：worker 结束（或文件句柄释放）后 500ms 一轮，最多 60 轮（30s）。
        const QString dir = ctx->tempDir;
        qCWarning(logVersion) << QStringLiteral("[追踪] 取消时安装 worker 仍在运行，改为延迟清理: %1")
            .arg(dir);
        auto tries = std::make_shared<int>(0);
        auto* timer = new QTimer(this);
        timer->setInterval(500);
        connect(timer, &QTimer::timeout, this, [this, timer, dir, tries]() {
            ++(*tries);
            if (QDir(dir).exists()) {
                QDir d(dir);
                // removeRecursively 返回 false 时说明还有句柄/子目录在写，下一轮再试
                if (d.removeRecursively() && !QDir(dir).exists()) {
                    TempTracker::forget(dir);
                    qCInfo(logVersion) << QStringLiteral("[追踪] 临时目录延迟清理完成: %1").arg(dir);
                    timer->stop();
                    timer->deleteLater();
                }
            } else {
                TempTracker::forget(dir);
                timer->stop();
                timer->deleteLater();
            }
            if (*tries >= 60 && timer->isActive()) {
                qCWarning(logVersion) << QStringLiteral("[追踪] 临时目录延迟清理超时，留给下次启动: %1").arg(dir);
                timer->stop();
                timer->deleteLater();
            }
        });
        timer->start();
    }

    // ── 延迟销毁（2026-11-05 取消崩溃修复）──
    // 实测：cancel 后 ctx 在 0.9s 被 delete，而驿道安装器分片下载在 1.4s 后才重新启动，
    // 其完成回调解引用已释放的 ctx → 0xFFFFFFFFFFFFFFFF 读冲突崩溃。
    // 所有下载路径的超时上限是 20s（kRaceTimeoutMs），这里先标记 abandoned 让回调早退，
    // 再把 delete 推迟 30s，覆盖所有在途请求与重试定时器。
    ctx->failed = true;
    ctx->abandoned = true;

    // Delete owned children
    if (ctx->mcDownloader) {
        ctx->mcDownloader->disconnect();
        ctx->mcDownloader->deleteLater();
    }
    // installer 必须与 ctx 同寿命延迟释放：取消发生在加载器主文件下载中时，
    // 驿道完成回调可能晚于取消到达并调用 ctx->installer->installForgeFromData；
    // 旧实现立即 deleteLater(installer) → 回调落到已释放对象（悬垂 this）→ 崩溃。
    if (auto* install = ctx->installer) {
        install->disconnect();
        QTimer::singleShot(30000, this, [install]() {
            if (install) install->deleteLater();
        });
    }
    QTimer::singleShot(30000, this, [ctx]() {
        delete ctx;
    });

    // If this was the last merged context, update installing state
    if (m_mergedContexts.isEmpty()) {
        bool wasInstalling = true;
        bool isNowInstalling = m_installing || (m_activeCount > 0);
        if (wasInstalling != isNowInstalling) {
            emit installStateChanged();
        }
    }
}

} // namespace ShadowLauncher
