// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173

#include "modpack_install_task.h"
#include "../version_java.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QTimer>
#include <QtConcurrent>
#include <QDateTime>
#include <QUuid>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QImage>
#include <webp/decode.h>

#include "modpack_parser.h"
#include "modpack_downloader.h"
#include "zip_archive.h"
#include "../http_client.h"
#include "../../backend/version_backend.h"
#include "../version_isolation.h"
#include "../version_manager.h"
#include "../../utils/logger.h"

#include <algorithm>
#include <functional>

using namespace ShadowLauncher;

namespace {

// 进度权重（主流启动器 ProgressWeight 思路）：解析 5% / 解压 10% / 下载 55% / MC安装 25%；收尾直接跳 100%（kFinalizeWeight 未参与合成）
constexpr qreal kParseWeight = 0.05;
constexpr qreal kExtractWeight = 0.10;
constexpr qreal kDownloadWeight = 0.55;
constexpr qreal kMcInstallWeight = 0.25;
// 模组路悬挂兜底：MC 路已完成后，若模组路连续 4 分钟速度归零、
// 且 allFinished 迟迟不来，就不能再等下去。实测：单个失败文件在
// 多源切换 + 重试间隔下能连续折腾六分钟，界面上就是「剩 1 个文件」不动。
// 2026-11-19：120s 小于精卫自身的最坏自愈预算（单文件 5 轮重试 × (50s 退避 + 多源
// 30~45s 超时) ≈ 230s）。也就是说引擎还在正常重试、上层已经判死了 —— 表现是
// 大文件尾部被判失败、整包回滚。download.h 里同类判据已论证取 240s，这里对齐。
constexpr qint64 kModStallMs = 240000;
constexpr qreal kFinalizeWeight = 0.05;

} // namespace

// ── 构造 / 析构 ──

ModpackInstallTask::ModpackInstallTask(QObject* parent)
    : QObject(parent)
    , m_downloader(new ModpackDownloader(this))
{
    // MC 阶段 300ms 轮询会话进度/速度/原子步骤 → 卡片（并行期同时做模组 EMA 衰减）
    m_mcPollTimer = new QTimer(this);
    m_mcPollTimer->setInterval(300);
    connect(m_mcPollTimer, &QTimer::timeout, this, [this]() {
        if (m_cardDone) return;   // 已收尾（finishCard 后不再覆盖完成态）
        if (!m_vb || m_cardId.isEmpty() || m_mcSessionId.isEmpty()) return;
        const qreal p = m_vb->installProgressOf(m_mcSessionId);
        m_mcSpeed = m_vb->installSpeedOf(m_mcSessionId);
        // ── MC+加载器完成轮询兜底（installFinished 信号连接曾失效，改用主动查询）──
        // 进度到 1.0 且安装状态已退出 → 视为 MC 路完成（幂等，信号路径命中后不再触发）
        if (!m_mcDone && m_installingMc && p >= 0.99 && !m_vb->isInstalling()) {
            m_installingMc = false;
            onMcInstallFinished(true);
            return;
        }
        // ── 安装停摆检测（2026-11-05 实测修复）──
        // 场景：加载器版本不存在 → Forge 安装器失败 → 后端安装收尾但**从不发
        // installFinished(本会话 id)**；任务侧等不到信号、进度又只有 0.87，
        // 上面的"p>=0.99"兜底永远不满足 → 永久 busy（实测卡死 5 分钟直到手动取消）。
        // 规则：后端已不在安装 + 进度 30s 没变化 → 按失败收口（不依赖信号）。
        if (!m_mcDone && m_installingMc && !m_vb->isInstalling()) {
            if (qAbs(p - m_lastMcProgress) < 0.0001) {
                if (++m_mcStallTicks >= 100) {   // 300ms × 100 = 30s
                    emit logLine(tr("[追踪] MC/加载器安装停摆 30s（进度 %1），按失败收口").arg(p));
                    m_installingMc = false;
                    onMcInstallFinished(false);
                    return;
                }
            } else {
                m_lastMcProgress = p;
                m_mcStallTicks = 0;
            }
        }
        // 速度单一来源（契约 §4）：直接读引擎的窗口值。
        // 旧实现这里还有一层"800ms 无字节 → 减半"的平滑 —— 引擎窗口（30×100ms≈3s）本身
        // 停流就会滑落归零，再加一层就会让速度出现"突然砍半"的假跳变（用户看到的"速度乱跳"之一）。
        m_modEma = m_downloader ? qMax<qint64>(0, m_downloader->currentSpeedBps()) : 0;
        m_cardSpeed = m_modEma + m_mcSpeed;
        // ── 速度心跳：每 2s 一行，三种来源同框（2026-11-18）──
        {
            const qint64 nowBeat = QDateTime::currentMSecsSinceEpoch();
            if (m_lastSpeedBeatMs == 0) m_lastSpeedBeatMs = nowBeat;
            if (nowBeat - m_lastSpeedBeatMs >= 2000 && !m_modsDone) {
                const qint64 totalBytes = m_downloader ? m_downloader->downloadedBytes() : 0;
                const qint64 deltaBytes = totalBytes - m_lastBeatBytes;
                m_lastBeatBytes = totalBytes;
                m_lastSpeedBeatMs = nowBeat;
                emit logLine(tr("[速度] 卡片=%1MB/s 模组=%2MB/s MC=%3MB/s 2s字节增量=%4 已完成=%5/%6")
                                 .arg(m_cardSpeed / 1048576.0, 0, 'f', 2)
                                 .arg(m_modEma / 1048576.0, 0, 'f', 2)
                                 .arg(m_mcSpeed / 1048576.0, 0, 'f', 2)
                                 .arg(deltaBytes)
                                 .arg(m_modDoneCount).arg(m_modTotalCount));
            }
        }
        // ── 模组路悬挂兜底（2026-11-14 实测）──
        // MC 路已经完成、模组路却迟迟不收口：速度持续为 0 超过阈值就强制收口，
        // 否则 allFinished 一旦永远不来，任务就永远 busy，用户只能杀进程。
        // 注意只在 MC 完成后才判：并行期间 MC 路自己的停摆由上面的 30s 检测负责。
        if (m_mcDone && !m_modsDone) {
            const qint64 spd = m_downloader ? m_downloader->currentSpeedBps() : 0;
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            if (spd > 0) {
                m_modStallSinceMs = 0;
            } else if (m_modStallSinceMs == 0) {
                m_modStallSinceMs = nowMs;
            } else if (nowMs - m_modStallSinceMs > kModStallMs) {
                m_modStallSinceMs = 0;
                emit logLine(tr("[追踪] 模组下载 %1 秒无任何进展，按部分失败收口")
                                 .arg(kModStallMs / 1000));
                if (m_downloader && m_downloader->isRunning())
                    m_downloader->cancel();
                const int total = m_modTotalCount;
                failPartial(tr("模组下载停滞 %1 秒（%2/%3 已完成），已中止；已完成文件保留")
                                .arg(kModStallMs / 1000).arg(m_modDoneCount).arg(total));
                return;
            }
        }

        // 全量同步 MC 原子步骤（PCL 同款细分：JSON/库/资源/校验/loader 主文件/校验/安装）
        syncMcSteps();
        // 总进度/文案交给唯一出口（原地写文案会与模组路互相覆盖）
        recomposeProgress();
    });
    // 下载阶段 500ms 同步模组明细/日志附件（避免高频推送卡模型）
    m_attachSyncTimer = new QTimer(this);
    m_attachSyncTimer->setInterval(500);
    connect(m_attachSyncTimer, &QTimer::timeout, this, [this]() {
        if (m_downloader && m_downloader->isRunning()) syncCardAttachments();
    });
}

ModpackInstallTask::~ModpackInstallTask() = default;

void ModpackInstallTask::configure(VersionBackend* vb, VersionIsolation* iso,
                                   const QString& gameDir, const QString& cfApiKey)
{
    m_vb = vb;
    m_iso = iso;
    m_gameDir = gameDir;
    m_cfApiKey = cfApiKey;
    m_downloader->setApiKey(cfApiKey);
}

// ── 启动 ──

void ModpackInstallTask::start(const QString& zipPath, const QString& versionName, bool includeOptional,
                               const QString& iconUrl, bool promptOptional)
{
    if (m_busy) return;
    // 任务复用：先重置 phase（2026-08-05）——否则上次失败残留 Error/Done 时，
    // 下面 isInstalling 命中再调 fail() 会被 fail() 的 phase 守卫静默吞掉（无日志无动作）
    m_phase = Phase::Idle;
    if (!m_vb || m_vb->isInstalling()) {
        const QString error = tr("已有版本安装任务正在进行，请等待完成后再导入整合包");
        m_phase = Phase::Error;
        emit progressChanged(0.0, error, {});
        emit finished(false, {}, error);
        return;
    }

    m_busy = true;
    m_cancel = false;
    ++m_epoch;               // 新任务代次：旧线程/定时器/HTTP 回调的迟到回调自动失效
    m_phase = Phase::Idle;   // ⚠ 必须重置：任务对象复用，上次导入结束时为 Done，不重置会卡死在 tryFinalize 守卫
    m_packIcon = iconUrl;    // ⚠ 必须重置：上次导入的图标会残留到本次导入卡片/标记
    m_zipPath = zipPath;
    m_startGameDir = QDir::cleanPath(m_gameDir);
    m_userVersionName = versionName;
    m_includeOptional = includeOptional;
    m_promptOptional = promptOptional;
    m_selectedOptionalIndexes.clear();
    m_meta = ModpackMeta{};
    m_targetName.clear();
    m_versionDir.clear();
    m_resourceDir.clear();
    m_versionDirCreated = false;
    m_createdFiles.clear();
    m_overwriteBackup.clear();
    m_installingMc = false;
    m_installedVanillaId.clear();
    m_vanillaPreinstalled = false;
    // 并行汇合状态复位
    m_modsDone = false;
    m_mcDone = false;
    m_pendingFailSet = false;
    m_pendingFailKeepFiles = false;
    m_pendingFail.clear();
    m_failedModFiles.clear();
    m_finalizing = false;   // 新一轮任务：允许再次进入终态
    m_lastMcProgress = -1.0;
    m_mcStallTicks = 0;
    // 加载器重试状态复位
    m_loaderAutoRetryCount = 0;
    m_loaderRetryMode = false;
    m_modEma = 0;
    m_mcSpeed = 0;
    m_lastBytes = 0;
    m_lastBytesMs = 0;
    m_lastFileProgMs = 0;
    m_modFrac = 0.0;
    m_modPctShown = 0;

    if (!m_backupDir.isEmpty()) {
        QDir(m_backupDir).removeRecursively();
        m_backupDir.clear();
    }

    initTaskCard();

    runParse();
}

// ── 解析（工作线程）──

void ModpackInstallTask::runParse()
{
    m_phase = Phase::Parse;
    setStep(tr("解析整合包"));
    setCardStep(0, QStringLiteral("active"), 0);
    setProgress(kParseWeight * 0.2, tr("正在识别整合包格式…"), QFileInfo(m_zipPath).fileName());

    const quint64 epoch = m_epoch;
    const QString zipPath = m_zipPath;
    QtConcurrent::run([this, epoch, zipPath]() {
        bool ok = false;
        QString error;
        // 工作线程只写局部对象：旧实现在工作线程直接写 m_meta/m_targetName/m_versionDir，
        // 任务被取消后立刻重新 start() 时，旧线程会把这些成员覆写成旧整合包的值。
        ModpackMeta meta;
        const ModpackFormat fmt = ModpackParser::detectFormat(zipPath);
        if (fmt == ModpackFormat::Unknown) {
            error = tr("无法识别整合包格式，请确认文件是有效的 CurseForge (.zip) 或 Modrinth (.mrpack) 压缩包");
        } else if (!ModpackParser::parse(zipPath, fmt, meta, error)) {
            // error 已填充
        } else {
            ok = true;
        }

        QMetaObject::invokeMethod(this, [this, ok, error, meta, epoch]() {
            if (epoch != m_epoch || !m_busy) return;   // 旧任务迟到回调
            if (m_cancel) { finishCancelled(); return; }
            if (!ok) {
                onParsed(false, error);
                return;
            }
            m_meta = meta;
            prepareComponentSelection();
        }, Qt::QueuedConnection);
    });
}

void ModpackInstallTask::prepareComponentSelection()
{
    bool hasOptional = false;
    for (const auto& file : m_meta.files) {
        if (file.required) continue;
        hasOptional = true;
        if (m_includeOptional) m_selectedOptionalIndexes.insert(file.index);
    }
    if (!m_promptOptional || !hasOptional) {
        beginInstall();
        return;
    }
    // 此时尚未创建实例目录，取消选择只会结束任务，下载的压缩包保留。
    m_phase = Phase::PrepareSelection;
    setStep(tr("读取整合包组件"));
    setProgress(kParseWeight * 0.5, tr("正在读取组件信息…"), {});
    if (m_vb) m_vb->updateTaskCard(m_cardId, m_progress, m_statusText, false, {}, 0, true,
                                    tr("导入整合包：%1").arg(m_meta.name));
    m_downloader->setFiles(&m_meta.files);
    // 每轮 runDownload 会清理旧下载信号，因此选择阶段按本次任务重新接线。
    connect(m_downloader, &ModpackDownloader::selectionMetadataReady,
            this, &ModpackInstallTask::onSelectionMetadataReady, Qt::UniqueConnection);
    m_downloader->prepareSelectionMetadata();
}

void ModpackInstallTask::onSelectionMetadataReady()
{
    if (!m_busy || m_cancel || m_phase != Phase::PrepareSelection) return;
    m_phase = Phase::AwaitSelection;
    setStep(tr("等待选择可选组件"));
    setProgress(kParseWeight * 0.8, tr("等待选择可选组件"), QString());
    emit componentSelectionChanged();
}

QVariantMap ModpackInstallTask::componentSelection() const
{
    if (!m_busy || m_phase != Phase::AwaitSelection) return {};
    QVariantList required, optional;
    for (const auto& file : m_meta.files) {
        QString name = file.displayName.isEmpty() ? file.fileName : file.displayName;
        if (name.isEmpty()) name = QStringLiteral("CF: %1/%2").arg(file.projectId).arg(file.fileId);
        QString category = file.category;
        if (category.isEmpty() && file.source == QLatin1String("modrinth"))
            category = file.relPath.section(QLatin1Char('/'), 0, 0);
        QVariantMap item{{QStringLiteral("index"), file.index}, {QStringLiteral("name"), name},
                         {QStringLiteral("fileName"), file.fileName}, {QStringLiteral("category"), category},
                         {QStringLiteral("size"), file.size},
                         {QStringLiteral("metadataMissing"), file.fileName.isEmpty()}};
        (file.required ? required : optional).append(item);
    }
    return {{QStringLiteral("token"), QString::number(m_epoch)},
            {QStringLiteral("cardId"), m_cardId}, {QStringLiteral("name"), m_meta.name},
            {QStringLiteral("version"), m_meta.versionId}, {QStringLiteral("required"), required},
            {QStringLiteral("optional"), optional}};
}

bool ModpackInstallTask::confirmComponentSelection(const QString& token, const QVariantList& selectedIndexes)
{
    if (!m_busy || m_cancel || m_phase != Phase::AwaitSelection || token != QString::number(m_epoch)) return false;
    QSet<int> permitted;
    for (const auto& file : m_meta.files)
        if (!file.required) permitted.insert(file.index);
    QSet<int> selected;
    for (const QVariant& value : selectedIndexes) {
        bool ok = false;
        const int index = value.toInt(&ok);
        if (!ok || !permitted.contains(index)) return false;
        selected.insert(index);
    }
    m_selectedOptionalIndexes = selected;
    beginInstall();
    return true;
}

void ModpackInstallTask::beginInstall()
{
    const bool wasSelecting = m_phase == Phase::AwaitSelection;
    m_phase = Phase::Extract;
    if (wasSelecting) emit componentSelectionChanged();
    if (m_cancel) { finishCancelled(); return; }
    if (QDir::cleanPath(m_gameDir) != m_startGameDir) {
        fail(tr("游戏文件夹已切换，请重新导入整合包"));
        return;
    }
    if (!m_vb || m_vb->isInstalling()) {
        fail(tr("已有版本安装任务正在进行，请等待完成后再导入整合包"));
        return;
    }
    const QString base = m_userVersionName.isEmpty()
        ? sanitizeVersionName(m_meta.name + QLatin1Char('-') + m_meta.versionId)
        : (VersionBackend::isValidVersionName(m_userVersionName)
            ? m_userVersionName : sanitizeVersionName(m_userVersionName));
    const QDir versionsDir(m_gameDir + QStringLiteral("/versions"));
    m_targetName = findFreeVersionName(base);
    m_versionDir = versionsDir.absoluteFilePath(m_targetName);
    if (!QDir().mkpath(versionsDir.absolutePath()) || !versionsDir.mkdir(m_targetName)) {
        fail(tr("无法创建整合包版本目录"));
        return;
    }
    m_versionDirCreated = true;
    QFile marker(m_versionDir + QStringLiteral("/.shadow_modpack"));
    if (marker.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        const QJsonObject info{{QStringLiteral("name"), m_meta.name}, {QStringLiteral("icon"), m_packIcon}};
        marker.write(QJsonDocument(info).toJson());
        marker.close();
    }
    if (m_iso && m_iso->isForeignFolder()) m_iso->markForeignIsolated(m_targetName);
    if (!m_packIcon.isEmpty())
        QMetaObject::invokeMethod(this, &ModpackInstallTask::downloadPackIconToVersionDir, Qt::QueuedConnection);
    m_resourceDir = m_iso ? m_iso->getVersionGameDir(m_targetName) : m_versionDir;
    if (m_resourceDir.isEmpty()) m_resourceDir = m_versionDir;
    QDir().mkpath(m_resourceDir);
    onParsed(true, {});
}

void ModpackInstallTask::onParsed(bool ok, const QString& error)
{
    if (!ok) {
        fail(error);
        return;
    }
    if (m_cancel) {
        rollback();
        finishCancelled();
        return;
    }

    emit logLine(tr("整合包「%1」 版本 %2  MC %3  加载器 %4 %5")
        .arg(m_meta.name, m_meta.versionId, m_meta.mcVersion,
             m_meta.loaderType.isEmpty() ? tr("无") : m_meta.loaderType,
             m_meta.loaderVersion));
    if (!m_meta.summary.isEmpty())
        emit logLine(tr("注意：%1").arg(m_meta.summary));
    emit logLine(tr("目标版本目录: %1").arg(m_versionDir));
    emit logLine(tr("资源写入目录（版本隔离%1）: %2")
        .arg(m_iso && m_iso->isVersionIsolated(m_targetName) ? tr("开启") : tr("关闭"), m_resourceDir));

    // 纯原版 + 本机已装该 vanilla：复制路径会把源版本目录（含可能的 game/）整体复制到目标。
    // 此时目标 game/ 的存在性取决于源目录结构——预判并重定向资源目录，
    // 避免「mods 写在版本根目录、启动器却读 game/」的结构错位。
    if (m_meta.loaderType.isEmpty() && m_iso && m_iso->isVersionIsolated(m_targetName)
        && m_vb && m_vb->versionManager()
        && m_vb->versionManager()->isInstalled(m_meta.mcVersion)) {
        const QString src = m_vb->versionManager()->getVersionPath(m_meta.mcVersion);
        const QString srcGame = src + QStringLiteral("/game");
        if (QDir(srcGame).exists() && !QDir(srcGame).isEmpty()) {
            m_resourceDir = m_versionDir + QStringLiteral("/game");
            QDir().mkpath(m_resourceDir);
            emit logLine(tr("检测到预装版本含 game 目录，资源写入调整为: %1").arg(m_resourceDir));
        }
    }

    // 卡片：解析完成 → 步骤 0 完成；注册 MC 会话抑制目标（杜绝双卡）
    setCardStep(0, QStringLiteral("completed"), 100);
    if (m_vb) {
        m_vb->updateModpackCardTargets(m_targetName, m_meta.mcVersion);
        m_vb->updateTaskCard(m_cardId, m_progress, m_statusText, false, {}, 0, true,
                             tr("导入整合包：%1").arg(m_meta.name));
    }
    m_cardInfo[QStringLiteral("name")] = m_meta.name;
    m_cardInfo[QStringLiteral("version")] = m_meta.versionId;
    m_cardInfo[QStringLiteral("mc")] = m_meta.mcVersion;
    m_cardInfo[QStringLiteral("loader")] = m_meta.loaderType;
    m_cardInfo[QStringLiteral("format")] =
        m_meta.format == ModpackFormat::Modrinth ? QStringLiteral("Modrinth") : QStringLiteral("CurseForge");
    m_cardInfo[QStringLiteral("targetName")] = m_targetName;
    refreshCardMods();

    // 通知 UI 模组列表
    emit modItemsChanged();

    runExtract();
}

// ── 解压 overrides（工作线程）──

void ModpackInstallTask::runExtract()
{
    setStep(tr("解压整合包资源"));
    setCardStep(1, QStringLiteral("active"), 0);
    emit logLine(tr("开始解压覆写目录…"));

    const QStringList dirs = m_meta.overrideDirs;
    const QString resourceDir = m_resourceDir;
    const quint64 epoch = m_epoch;
    // 2026-12-17：CF overrides="." 归一为空串，同样是一条有效的覆写指令（整包根目录）。
    // 旧实现把空串当「没有覆写」直接跳过 → config/scripts 等根覆写整包没解压却报成功。
    const bool hasAny = !dirs.isEmpty();

    if (!hasAny) {
        // 无覆写目录也要确保资源目录存在（后续模组下载落盘）
        QDir().mkpath(resourceDir);
        onExtracted(0);
        return;
    }

    QtConcurrent::run([this, dirs, resourceDir, versionDir = m_versionDir, epoch]() {
        ZipArchive zip;
        int totalExtracted = 0;
        bool fatal = false;
        QString fatalError;

        if (!zip.open(m_zipPath)) {
            fatal = true;
            fatalError = zip.error();
        } else {
            for (const QString& dir : dirs) {
                if (m_cancel) break;
                // 空串 = CF overrides="."（整包根）：extractPrefixTo("") 走 extractAll
                const QString prefix = dir.isEmpty() ? QString() : sanitizeRelPath(dir);
                const int n = zip.extractPrefixTo(
                    prefix, resourceDir, &m_cancel,
                    [this](int done, int total) {
                        if (total > 0) {
                            setProgress(kParseWeight + kExtractWeight * (0.2 + 0.8 * (qreal)done / total),
                                        tr("正在解压资源 (%1/%2)…").arg(done).arg(total));
                            setCardStep(1, QStringLiteral("active"), qRound(100.0 * done / total));
                        }
                    },
                    [this](const QString& destPath, bool existed) {
                        if (existed) {
                            registerOverwrite(destPath);
                        } else {
                            registerCreatedFile(destPath);
                        }
                    },
                    [resourceDir, versionDir](const QString& relative) {
                        // 包内 Java 只属于目标版本（兼容外部目录的原布局）。
                        const auto slash = relative.indexOf(QLatin1Char('/'));
                        const bool javaDir = slash > 0 && VersionJava::isRuntimeFolder(relative.left(slash));
                        return javaDir ? versionDir : resourceDir;
                    });
                if (n == -1) {
                    fatal = true;
                    fatalError = tr("解压整合包失败（文件损坏或磁盘错误）");
                    break;
                }
                if (n == -3) {
                    // 致命写盘错误（磁盘满/权限拒绝）：必须中止导入，不能当作取消静默继续
                    fatal = true;
                    fatalError = tr("解压失败：磁盘空间不足或文件写入被拒绝");
                    break;
                }
                if (n == -4) {
                    // 体积预算/压缩比超限（zip bomb 防护，2026-11-25 审计 + 复验）：
                    // 必须中止整包，不能只跳过该条目——否则界面报「导入完成」而实例缺文件。
                    fatal = true;
                    const QString zipErr = zip.error();
                    fatalError = zipErr.isEmpty()
                        ? tr("解压体积超出安全上限（疑似恶意压缩包），已中止导入")
                        : tr("整合包被安全策略拒绝：%1").arg(zipErr);
                    break;
                }
                if (n == -2) break;  // 取消
                totalExtracted += qMax(0, n);
            }
        }

        QMetaObject::invokeMethod(this, [this, fatal, fatalError, totalExtracted, epoch]() {
            if (epoch != m_epoch || !m_busy) return;   // 旧任务迟到回调
            if (m_cancel) {
                rollback();
                finishCancelled();
                return;
            }
            if (fatal) {
                fail(fatalError);
                return;
            }
            onExtracted(totalExtracted);
        }, Qt::QueuedConnection);
    });
}

void ModpackInstallTask::onExtracted(int fileCount)
{
    emit logLine(fileCount > 0
        ? tr("覆写资源解压完成，共 %1 个文件").arg(fileCount)
        : tr("整合包不含覆写资源，跳过解压"));
    m_cardInfo[QStringLiteral("fileCount")] = QString::number(fileCount);
    setCardStep(1, QStringLiteral("completed"), 100);
    runDownload();
}

// ── 模组批量下载 ──

void ModpackInstallTask::runDownload()
{
    if (m_meta.files.isEmpty()) {
        emit logLine(tr("整合包不含远端模组，跳过下载"));
        setCardStep(2, QStringLiteral("completed"), 100);
        m_modsDone = true;
        // 并行：模组路已完成，直接启动 MC 路
        runMcInstall();
        tryFinalize();
        return;
    }

    setStep(tr("下载模组"));
    setCardStep(2, QStringLiteral("active"), 0);
    setProgress(kParseWeight + kExtractWeight + 0.01, tr("准备下载 %1 个文件…").arg(m_meta.files.size()));

    // 一次性接线（每个任务生命周期只 start 一次）
    disconnect(m_downloader, nullptr, this, nullptr);

    connect(m_downloader, &ModpackDownloader::statusChanged, this, [this](const QString& t) {
        m_statusText = t;
        emit progressChanged(m_progress, t, m_currentFile);
        syncCard();
    });
    connect(m_downloader, &ModpackDownloader::fileProgress, this,
            [this](int index, const QString& name, qint64 received, qint64 total) {
        Q_UNUSED(index);
        // 200ms 节流：避免 EMA/折算/卡片更新高频抖动
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - m_lastFileProgMs < 200) return;
        m_lastFileProgMs = now;
        m_currentFile = name;
        emit fileProgressChanged(name, total > 0 ? (qreal)received / total : 0.0);
        // 模组路速度：直接用引擎全局 EMA（基于全局已下载字节，带平滑与衰减）——
        // 旧实现用单文件 received 瞬时差：分片/多文件切换时 received 跳变 → 虚高；
        // 且停滞时 fileProgress 不再触发 → 旧速度永不下落。
        // 速度单一来源（契约 §4）：引擎自己的窗口值，不再做 MBps→bps 换算后再平滑
        m_modEma = m_downloader ? qMax<qint64>(0, m_downloader->currentSpeedBps()) : 0;
        m_lastBytes = received;
        m_lastBytesMs = now;
        // 速度聚合：模组路 EMA + MC 路（并行期两路同跑时显示总和）
        m_mcSpeed = (!m_mcSessionId.isEmpty() && m_vb) ? m_vb->installSpeedOf(m_mcSessionId) : 0;
        m_cardSpeed = m_modEma + m_mcSpeed;
        syncCard();
        // 注意：这里**不再**写步骤 2 的百分比。
        // 旧实现在这里另算一套 (doneCount + 单文件 frac) / effective 写同一步骤，
        // 与 queueProgress 的 completed/total 互相踩 → 两个写者来回跳。
        // 模组少时尤其明显（每个文件占总进度 1/N 很大，跳幅可达二三十个点）。
        // 步骤百分比现在只由 queueProgress 一处写（见下）。
        for (int i = 0; i < m_cardMods.size(); ++i) {
            QVariantMap mm = m_cardMods[i].toMap();
            if (mm.value(QStringLiteral("name")).toString() == name
                || mm.value(QStringLiteral("status")).toString() == QStringLiteral("downloading")) {
                mm[QStringLiteral("progress")] = total > 0 ? (qreal)received / total : 0.0;
                mm[QStringLiteral("status")] = QStringLiteral("downloading");
                m_cardMods[i] = mm;
                break;
            }
        }
    });
    connect(m_downloader, &ModpackDownloader::fileFinished, this,
            [this](int index, bool success, const QString& error) {
        // 卡片：同步该条目终态
        if (index >= 0 && index < m_cardMods.size()) {
            QVariantMap mm = m_cardMods[index].toMap();
            mm[QStringLiteral("status")] = success ? QStringLiteral("done") : QStringLiteral("fail");
            mm[QStringLiteral("error")] = error;
            mm[QStringLiteral("progress")] = success ? 1.0 : 0.0;
            m_cardMods[index] = mm;
            syncCardAttachments();
        }
        // 2026-11-20：节流。旧实现每个文件完成都 emit modItemsChanged() 并
        // syncCardAttachments()，422 个小模组批量收尾时等于几百次全量列表重建，
        // UI 直接卡住。现在 150ms 合并一次，收尾时再补一次最终态。
        if (m_cardDone) return;
        if (!m_modItemsPending) {
            m_modItemsPending = true;
            QTimer::singleShot(150, this, [this]() {
                m_modItemsPending = false;
                emit modItemsChanged();
            });
        }
    });
    connect(m_downloader, &ModpackDownloader::queueProgress, this,
            [this](int completed, int total, int failed) {
                if (m_cardDone) return;   // 已收尾：进度不再合成/下发，防覆盖绿色完成态
                if (total <= 0) return;
                // ── 步骤 2 百分比的**唯一**写者（2026-11-14）──
                // 分子必须包含「在跑但没完成」的那部分字节比例，否则模组少时
                // 每完成一个就跳一大格、且当前文件推进完全看不出来（旧实现只数文件个数，
                // 又叠加了 fileProgress 里另算的一套 → 两个真相来源互相踩）。
                const qreal partial = m_downloader ? m_downloader->currentPartialFraction() : 0.0;
                qreal frac = total > 0 ? (completed + partial) / qreal(total) : 0.0;
                frac = qBound(qreal(0.0), frac, qreal(1.0));
                m_modFrac = frac;
                m_modDoneCount = completed;
                m_modTotalCount = total;
                m_modFailedCount = failed;
                // 步骤 2 动态文案：模组批量下载，剩余 XX 个文件
                const int remain = qMax(0, total - completed - failed);
                const QString stepName = failed > 0
                    ? tr("模组批量下载，剩余 %1 个文件（%2 个失败）").arg(remain).arg(failed)
                    : tr("模组批量下载，剩余 %1 个文件").arg(remain);
                setCardStepName(2, stepName);
                // 剩文件时封顶 99：qRound(421/422*100) = 100，于是「剩 1 个」配着 100%
                // —— 用户看上去就是卡死。剩下的那个完成后自然到 100。
                const int raw = remain > 0 ? qMin(99, qRound(100.0 * frac))
                                           : qRound(100.0 * frac);
                // 单调：换源/重试会让在跑比例归零，四舍五入也会抖一档。
                // DOWNLOAD_CONTRACT §3：active 步骤百分比不得回退。
                if (raw > m_modPctShown) m_modPctShown = raw;
                setCardStep(2, QStringLiteral("active"), m_modPctShown);
                // 总进度与副标题由唯一出口合成（原地写文案会与 MC 路互相覆盖）
                recomposeProgress();
            });
    connect(m_downloader, &ModpackDownloader::logLine, this, [this](const QString& msg) {
        emit logLine(msg);
        pushCardLog(msg);
    });
    connect(m_downloader, &ModpackDownloader::allFinished, this, &ModpackInstallTask::onDownloadAllFinished);

    m_downloader->setTargetDir(m_resourceDir);
    m_downloader->setFiles(&m_meta.files);
    m_downloader->setOverwriteHook([this](const QString& savePath) -> bool {
        return registerOverwrite(savePath);
    });
    m_downloader->setCreatedHook([this](const QString& savePath) {
        // 新建文件登记回滚：任务失败/取消时清理，共享目录模式不残留
        registerCreatedFile(savePath);
    });
    m_downloader->start(m_selectedOptionalIndexes);
    refreshCardMods();   // 初始模组明细（含可选文件 skipped 标记）
    m_attachSyncTimer->start();

    // ═══ 并行化：模组下载与 MC+加载器安装同时启动，互不阻塞 ═══
    // 两路完成后由 tryFinalize() 汇合进收尾；任一路失败/取消由守卫统一处理。
    runMcInstall();
}

void ModpackInstallTask::onDownloadAllFinished(bool cancelled)
{
    Q_UNUSED(cancelled);   // 取消判定用 m_cancel（downloader 中止也可能是失败守卫触发）
    emit logLine(tr("[追踪] onDownloadAllFinished 进入 cancelled=%1").arg(cancelled));
    // ── 终态重入保护（2026-11-05 验收 P0）──
    // fail() 里同步 cancel 下载器会重入本函数；此时未完成项已被标 skipped（不是 fail），
    // 于是 failed==0 → 走完成分支 → 先 failure 后 success 的双终态、还会留下空壳版本。
    if (m_finalizing) {
        emit logLine(tr("[追踪] onDownloadAllFinished 忽略：终态已开始"));
        return;
    }
    m_attachSyncTimer->stop();
    m_modsDone = true;

    if (m_cancel) {
        // 用户取消：等待 MC 路停止后统一回滚（两路汇合）
        tryCancelFinish();
        return;
    }

    // ── 加载器确定性失败：模组下完即收口，不再等 MC 路（2026-11-05 实测）──
    // 场景：forge-999.0.0 不存在 → 安装器 404 失败；而 MC 路可能永远不收敛
    // （installFinished 未按会话 id 到达），任务会永久 busy。这里直接终态 + 回滚。
    if (m_vb && !m_mcSessionId.isEmpty()
        && m_vb->isLoaderFailure(m_mcSessionId)
        && !m_vb->isLoaderFailureRetryable(m_mcSessionId)) {
        const QString err = tr("Minecraft %1 的加载器安装失败（确定性错误，重试无效）")
                                .arg(m_meta.mcVersion);
        emit logLine(tr("[追踪] %1").arg(err));
        m_installingMc = false;   // 不让 fail() 进 pendingFail 等待
        m_mcDone = true;
        // 确定性失败没有"保留成果重试"的意义：拆掉 merged 上下文，避免临时目录残留
        // （实测：仅 fail() 时 shadow-merged-* 会留在 %TEMP%，因为没有走 cancel 路径）。
        if (m_vb && !m_mcSessionId.isEmpty())
            m_vb->cancelVersionInstall(m_mcSessionId, false);
        fail(err);
        return;
    }

    refreshCardMods();

    // 统计失败 + 收集失败清单（供「补下失败项」入口）
    int failed = 0;
    int doneCount = 0;
    QString firstError;
    QStringList failedFiles;
    for (const ModpackRemoteFile& rf : m_meta.files) {
        if (rf.status == QLatin1String("done")) ++doneCount;
        else if (rf.status == QLatin1String("fail")) {
            ++failed;
            if (firstError.isEmpty()) firstError = rf.error;
            const QString name = !rf.fileName.isEmpty() ? rf.fileName : rf.relPath;
            if (!name.isEmpty()) failedFiles.append(name);
        }
    }
    m_failedModFiles = failedFiles;
    const int total = m_meta.files.size();

    // ── 全失败判据（2026-11-05 验收修复）──
    // 旧判据 failed==total 在有可选文件时永远不可达：未勾选的可选文件被标 skipped，
    // 既不算 done 也不算 fail，于是"全部必需文件都失败"落进部分失败分支 → 不回滚、留半成品。
    // 新判据：一个成功都没有（doneCount==0）且有失败 → 视为整体失败，回滚。
    if (failed > 0 && doneCount == 0) {
        // 全部失败：视为导入失败（如 CF 密钥 401/403、网络完全不可用）→ 整体回滚
        if (m_installingMc) {
            // MC 路还在跑：登记待失败，等其停止后统一出口（避免与安装线程竞态）
            m_pendingFailSet = true;
            m_pendingFailKeepFiles = false;
            m_pendingFail = tr("全部 %1 个文件下载失败，首个错误: %2").arg(total).arg(firstError);
            emit logLine(tr("⚠ %1").arg(m_pendingFail));
            return;
        }
        fail(tr("全部 %1 个文件下载失败，首个错误: %2").arg(total).arg(firstError));
        return;
    }
    if (failed > 0) {
        // ── 部分失败：任务终态必须是 failed，不能标「完成」──
        // 旧实现只打 warning 并把步骤 2 标 completed 100% → 用户看到"导入完成"但缺文件。
        // 现在：步骤 2 标 failed、finished(false)、已完成文件一律保留（不回滚），
        // 失败清单经 failedModFiles()/modDownloadPartialFailed() 暴露给「补下」入口。
        const QString err = tr("%1/%2 个文件下载失败（已保留 %3 个已完成文件），首个错误: %4")
            .arg(failed).arg(total).arg(doneCount).arg(firstError);
        emit logLine(tr("❌ %1").arg(err));
        if (!failedFiles.isEmpty())
            emit modDownloadPartialFailed(failedFiles);
        failPartial(err);
        return;
    }

    setCardStep(2, QStringLiteral("completed"), 100);
    tryFinalize();
}

// ── 并行汇合：模组路 + MC 路都完成后进收尾 ──

void ModpackInstallTask::tryFinalize()
{
    emit logLine(tr("[追踪] tryFinalize 进入 modsDone=%1 mcDone=%2 phase=%3")
        .arg(m_modsDone).arg(m_mcDone).arg(int(m_phase)));
    if (m_cancel) { tryCancelFinish(); return; }
    if (!m_modsDone || !m_mcDone) return;   // 两路都完成才汇合
    if (m_phase == Phase::Error || m_phase == Phase::Cancelled || m_phase == Phase::Done) return;

    // 覆盖风险收尾提示（2026-11-20）：备份失败但旧文件已保留、随后被新文件覆盖的那些路径。
    // 只在真正收尾（两路都完成）时提示一次，避免每轮补下都刷屏。
    if (m_downloader) {
        const QSet<QString> risk = m_downloader->overwriteRiskFiles();
        if (!risk.isEmpty()) {
            emit logLine(tr("警告：%1 个旧文件覆盖前备份失败，新文件已覆盖，原内容不可恢复：")
                             .arg(risk.size()));
            int shown = 0;
            for (const QString& p : risk) {
                if (shown++ >= 5) {
                    emit logLine(tr("   ...（其余 %1 个见下载日志）").arg(risk.size() - 5));
                    break;
                }
                emit logLine(QStringLiteral("   ") + p);
            }
        }
    }
    runFinalize();
}

void ModpackInstallTask::tryCancelFinish()
{
    if (!m_modsDone || !m_mcDone) return;   // 等两路都停止
    if (!m_busy) return;
    rollback();
    finishCancelled();
}

// ── MC + 加载器安装（复用 VersionBackend merged 流程）──

void ModpackInstallTask::runMcInstall()
{
    setStep(tr("安装游戏本体与加载器"));
    // 不在这里直写文案：并行期间模组路还在下载，直写会让副标题
    // 短暂变成「正在安装 Minecraft」再被 300ms 后的统一口径改回去。
    recomposeProgress();

    m_installingMc = true;

    if (!m_meta.loaderType.isEmpty() && !m_meta.loaderVersion.isEmpty()) {
        // 带加载器：merged 安装（MC + 加载器一体）；原子细分步骤由
        // syncMcSteps 从会话 pipeline 实时透传到卡片（PCL 同款，禁止合并封装）
        m_mcSessionId = m_targetName;   // merged 会话 id = 目标版本名
        emit logLine(tr("安装 Minecraft %1 + %2 %3 → %4")
            .arg(m_meta.mcVersion, m_meta.loaderType, m_meta.loaderVersion, m_targetName));

        connect(m_vb, &VersionBackend::installFinished, this, [this](bool ok) {
            // 只处理本任务触发的安装
            emit logLine(tr("[追踪] installFinished 收到 ok=%1 installingMc=%2").arg(ok).arg(m_installingMc));
            if (!m_installingMc) return;
            m_installingMc = false;
            onMcInstallFinished(ok);
        }, Qt::UniqueConnection);
        emit logLine(tr("[追踪] runMcInstall 已连接 installFinished (m_vb=%1)")
            .arg(m_vb ? QStringLiteral("valid") : QStringLiteral("NULL")));

        m_vb->installModLoader(m_meta.mcVersion, m_meta.loaderType,
                               m_meta.loaderVersion, m_targetName);
    } else {
        // 纯原版整合包：安装 vanilla 后改为目标名
        m_mcSessionId = m_meta.mcVersion;   // vanilla 会话 id = MC 版本
        emit logLine(tr("整合包未指定加载器，按纯原版处理（安装 %1）").arg(m_meta.mcVersion));

        const bool preinstalled = m_vb->versionManager() && m_vb->versionManager()->isInstalled(m_meta.mcVersion);
        m_vanillaPreinstalled = preinstalled;

        connect(m_vb, &VersionBackend::installFinished, this, [this](bool ok) {
            if (!m_installingMc) return;
            m_installingMc = false;
            onMcInstallFinished(ok);
        }, Qt::UniqueConnection);

        if (preinstalled) {
            // 本机已有该 vanilla 版本：复制版本目录 → 目标名（不动原版本）
            m_installedVanillaId = m_meta.mcVersion;
            QTimer::singleShot(0, this, [this]() {
                m_installingMc = false;
                onMcInstallFinished(true);
            });
        } else {
            m_installedVanillaId = m_meta.mcVersion;
            m_vb->installVersion(m_meta.mcVersion);
        }
    }

    // MC 阶段轮询：进度/速度/原子步骤 → 卡片（300ms）
    m_mcPollTimer->start();
}

void ModpackInstallTask::onMcInstallFinished(bool ok)
{
    if (m_mcDone) return;   // 幂等：信号 + 轮询双路触发只处理一次
    emit logLine(tr("[追踪] onMcInstallFinished ok=%1 进入").arg(ok));
    m_mcPollTimer->stop();
    m_mcDone = true;

    if (m_cancel) {
        // 取消路径：等待模组路停止后统一回滚（两路汇合）
        tryCancelFinish();
        return;
    }
    if (m_pendingFailSet) {
        // 模组路已判失败且等待本路停止：统一失败出口。
        // 部分下载失败（KeepFiles）→ 保留已完成文件，不回滚；
        // 全部失败 → 保持原语义整体回滚。
        const QString err = m_pendingFail;
        const bool keepFiles = m_pendingFailKeepFiles;
        m_pendingFailSet = false;
        m_pendingFailKeepFiles = false;
        if (keepFiles) failPartial(err);
        else fail(err);
        return;
    }
    if (!ok) {
        // ── 加载器失败（MC 已下载完成）：保留 MC + 模组成果，只重试加载器 ──
        if (loaderFailureRetryable()) {
            m_mcDone = false;   // 还原：MC+加载器路未最终完成，等重试后置 true
            // 自动重试不再要求模组先下完：旧条件 m_modsDone 在模组还慢时直接跳过，
            // m_mcDone=false 而 poll 已停 → 模组下完也等不到重试/终态，任务永久 busy。
            if (m_loaderAutoRetryCount < 1) {
                // 自动重试 1 次（网络抖动自动救回，模组/MC 不动）
                ++m_loaderAutoRetryCount;
                emit logLine(tr("加载器安装失败，正在自动重试（第 %1 次）…").arg(m_loaderAutoRetryCount));
                if (m_vb) {
                    m_vb->updateTaskCard(m_cardId, m_progress, tr("重新安装加载器…"), false, {}, 0, true);
                    m_vb->setTaskCardRetry(m_cardId, false);
                }
                startLoaderRetry();
                return;
            }
            // 自动重试已用尽 → 保留成果，进入手动重试模式（卡片不消失、有「重试加载器」按钮）
            m_loaderRetryMode = true;
            emit logLine(tr("加载器安装失败（MC 与模组已保留），请点击卡片「重试加载器」重新尝试"));
            if (m_vb) {
                m_vb->updateTaskCard(m_cardId, m_progress, tr("加载器安装失败"), true,
                                     tr("加载器安装失败（MC 与模组已保留），可点击重试"), 0, true);
                m_vb->setTaskCardRetry(m_cardId, true,
                                       tr("加载器安装失败（MC 与模组已保留），可点击重试"));
            }
            return;
        }
        fail(tr("Minecraft %1 安装失败").arg(m_meta.mcVersion));
        return;
    }

    syncMcSteps();   // 最后同步一次 MC 原子步骤（pipeline 已完成态）

    // 纯原版 + 非预装：把 vanilla 版本目录的 jar/json 归并到目标名目录。
    // 2026-12-17：旧实现调 renameVersion(mcVersion→target)，但解析阶段已创建
    // versions/<target>（marker + 已解压的 overrides），renameVersion 见目标存在直接 false
    // → 纯原版整合包必失败。这里改为把装配好的 jar/json 移入既有目标目录。
    if (m_meta.loaderType.isEmpty() && !m_vanillaPreinstalled
        && !m_installedVanillaId.isEmpty() && m_installedVanillaId != m_targetName) {
        emit logLine(tr("将版本 %1 归并到 %2").arg(m_installedVanillaId, m_targetName));
        const QString srcDir = m_gameDir + QStringLiteral("/versions/") + m_installedVanillaId;
        const QString srcJar = srcDir + QLatin1Char('/') + m_installedVanillaId + QLatin1String(".jar");
        const QString srcJson = srcDir + QLatin1Char('/') + m_installedVanillaId + QLatin1String(".json");
        const QString dstJar = m_versionDir + QLatin1Char('/') + m_targetName + QLatin1String(".jar");
        const QString dstJson = m_versionDir + QLatin1Char('/') + m_targetName + QLatin1String(".json");
        if (!QFileInfo::exists(srcJar) || QFileInfo::exists(srcJar) && QFileInfo(srcJar).size() <= 0
            || !QFileInfo::exists(srcJson)) {
            fail(tr("核心 JAR 或版本配置缺失，无法生成版本 %1").arg(m_targetName));
            return;
        }
        QDir().mkpath(m_versionDir);
        QFile::remove(dstJar);
        bool moveOk = QFile::rename(srcJar, dstJar);
        if (!moveOk) moveOk = QFile::copy(srcJar, dstJar) && QFile::remove(srcJar);
        if (!moveOk) {
            fail(tr("版本主文件归并失败: %1 → %2").arg(srcJar, dstJar));
            return;
        }
        // JSON 同步移动并改写 id 为目标版本名
        QFile jf(srcJson);
        if (jf.open(QIODevice::ReadOnly)) {
            QJsonDocument jdoc = QJsonDocument::fromJson(jf.readAll());
            jf.close();
            QJsonObject jo = jdoc.object();
            jo[QStringLiteral("id")] = m_targetName;
            QFile::remove(dstJson);
            QFile wf(dstJson);
            if (wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                wf.write(QJsonDocument(jo).toJson());
                wf.close();
                QFile::remove(srcJson);
            } else {
                fail(tr("版本配置写入失败: %1").arg(dstJson));
                return;
            }
        } else {
            fail(tr("无法读取版本配置: %1").arg(srcJson));
            return;
        }
        QFile::remove(srcDir + QStringLiteral("/.download_progress.json"));
        // 仅当源目录已空才删除，避免误删用户数据
        QDir sd(srcDir);
        if (sd.exists() && sd.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).isEmpty())
            QDir().rmdir(srcDir);
    }

    // 纯原版 + 预装：复制版本目录（含 game 子目录与 json id 改写），工作线程执行
    if (m_vanillaPreinstalled && !m_installedVanillaId.isEmpty()) {
        const QString src = m_vb->versionManager()->getVersionPath(m_installedVanillaId);
        const QString dst = m_versionDir;
        const QString vanillaId = m_installedVanillaId;
        const QString targetName = m_targetName;
        emit logLine(tr("复制已安装的 %1 版本目录到 %2").arg(vanillaId, targetName));
        QtConcurrent::run([this, src, dst, vanillaId, targetName]() {
            if (!QDir(src).exists()) {
                QMetaObject::invokeMethod(this, [this]() {
                    fail(tr("原版版本目录不存在: %1").arg(m_installedVanillaId));
                }, Qt::QueuedConnection);
                return;
            }
            QDir().mkpath(dst);
            // 逐项复制（跳过下载过程标记文件）
            const QStringList entries = QDir(src).entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
            for (const QString& e : entries) {
                if (e == QStringLiteral(".download_progress.json")) continue;
                const QString s = src + QLatin1Char('/') + e;
                const QString d = dst + QLatin1Char('/') + e;
                QFileInfo fi(s);
                if (fi.isDir()) {
                    // 递归复制目录
                    std::function<void(const QString&, const QString&)> copyDir;
                    copyDir = [&copyDir](const QString& from, const QString& to) {
                        QDir().mkpath(to);
                        const QStringList subs = QDir(from).entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
                        for (const QString& sub : subs) {
                            const QString sf = from + QLatin1Char('/') + sub;
                            const QString df = to + QLatin1Char('/') + sub;
                            if (QFileInfo(sf).isDir()) copyDir(sf, df);
                            else QFile::copy(sf, df);
                        }
                    };
                    copyDir(s, d);
                } else {
                    QFile::copy(s, d);
                }
            }
            // 修正 json id：{vanilla}.json → {target}.json 且 id 字段改写
            const QString jsonPath = dst + QLatin1Char('/') + vanillaId + QLatin1String(".json");
            const QString newJsonPath = dst + QLatin1Char('/') + targetName + QLatin1String(".json");
            QFile jf(jsonPath);
            if (jf.exists()) {
                if (jf.open(QIODevice::ReadOnly)) {
                    QJsonDocument doc = QJsonDocument::fromJson(jf.readAll());
                    jf.close();
                    if (doc.isObject()) {
                        QJsonObject o = doc.object();
                        o[QStringLiteral("id")] = targetName;
                        QFile wf(newJsonPath);
                        if (wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                            wf.write(QJsonDocument(o).toJson());
                            wf.close();
                        }
                    }
                }
                QFile::remove(jsonPath);
            }
            // jar 改名（findVersionJar 优先 {name}/{name}.jar）
            const QString jarPath = dst + QLatin1Char('/') + vanillaId + QLatin1String(".jar");
            if (QFileInfo::exists(jarPath))
                QFile::rename(jarPath, dst + QLatin1Char('/') + targetName + QLatin1String(".jar"));
        }).then(this, [this, epoch = m_epoch]() {
            if (epoch != m_epoch) return;   // 旧任务迟到回调
            if (m_cancel) {
                tryCancelFinish();
                return;
            }
            tryFinalize();
        });
        return;
    }

    tryFinalize();
}

// ── 收尾：核对 version.json + 注册版本列表 ──

void ModpackInstallTask::runFinalize()
{
    emit logLine(tr("[追踪] runFinalize 进入"));
    setStep(tr("整理版本信息"));
    if (!m_cardSteps.isEmpty())
        setCardStep(m_cardSteps.size() - 1, QStringLiteral("active"), 0);   // 版本注册步骤（动态索引）
    setProgress(kParseWeight + kExtractWeight + kDownloadWeight + kMcInstallWeight,
                tr("正在生成版本信息…"));

    // version.json 核对：{versions}/{name}/{name}.json 必须存在
    const QString jsonPath = m_versionDir + QLatin1Char('/') + m_targetName + QLatin1String(".json");
    if (QFileInfo::exists(jsonPath)) {
        completeImport();
        return;
    }

    // 2026-12-17：带加载器的整合包绝不能用「纯原版 JSON 兜底」。那条兜底只在
    // MC 部分提前发 installFinished 的竞态下被走到过：加载器 JSON/核心 JAR 还没写入，
    // 兜底却写了一个 vanilla JSON 并报导入完成 → 版本缺加载器/缺核心 jar。
    if (!m_meta.loaderType.isEmpty() || !m_meta.loaderVersion.isEmpty()) {
        fail(tr("加载器版本配置未生成（%1），安装未完成，请重试")
                 .arg(m_versionDir + QLatin1Char('/') + m_targetName + QLatin1String(".json")));
        return;
    }

    // 兜底：从 Mojang 清单取原版 JSON 改写 id（旧代码同思路，作为安全网保留）
    emit logLine(tr("未找到版本 JSON，尝试从原版清单补全…"));
    ensureVersionJsonFallback(0);
}

void ModpackInstallTask::ensureVersionJsonFallback(int attempt)
{
    if (!m_busy) return;
    const quint64 epoch = m_epoch;
    if (m_cancel) {
        rollback();
        finishCancelled();
        return;
    }
    if (!m_meta.loaderType.isEmpty() || !m_meta.loaderVersion.isEmpty()) {
        fail(tr("加载器版本配置缺失，无法用原版配置替代（%1）").arg(m_targetName));
        return;
    }
    if (attempt > 2) {
        fail(tr("版本 JSON 缺失（%1），安装流程异常").arg(m_versionDir + QLatin1Char('/') + m_targetName + QLatin1String(".json")));
        return;
    }
    // 按全局源策略排序：官方优先时 launchermeta 在前（另一源兜底）
    static const char* kMirrorManifest = "https://bmclapi2.bangbang93.com/mc/game/version_manifest.json";
    static const char* kOfficialManifest = "https://launchermeta.mojang.com/mc/game/version_manifest.json";
    // 版本清单属「版本列表源」域（listSource），不跟文件下载源走
    const bool preferOfficial = m_vb && m_vb->listPreferOfficial();
    const char* kManifestUrls[2] = {
        preferOfficial ? kOfficialManifest : kMirrorManifest,
        preferOfficial ? kMirrorManifest : kOfficialManifest
    };
    const QString mcVersion = m_meta.mcVersion;
    const QString jsonPath = m_versionDir + QLatin1Char('/') + m_targetName + QLatin1String(".json");
    const QString targetName = m_targetName;
    const int idx = attempt < 2 ? attempt : 1;

    HttpClient& http = HttpClient::instance();
    http.get(QLatin1String(kManifestUrls[idx]),
             [this, &http, mcVersion, jsonPath, targetName, attempt, epoch](int status, const QByteArray& body) {
        if (epoch != m_epoch || !m_busy) return;   // 旧任务迟到回调
        if (m_cancel) {
            rollback();
            finishCancelled();
            return;
        }
        Q_UNUSED(status);
        QJsonParseError perr;
        const QJsonDocument doc = QJsonDocument::fromJson(body, &perr);
        QString versionUrl;
        if (perr.error == QJsonParseError::NoError) {
            const QJsonArray versions = doc.object().value(QStringLiteral("versions")).toArray();
            for (const QJsonValue& v : versions) {
                const QJsonObject o = v.toObject();
                if (o.value(QStringLiteral("id")).toString() == mcVersion) {
                    versionUrl = o.value(QStringLiteral("url")).toString();
                    break;
                }
            }
        }
        if (versionUrl.isEmpty()) {
            ensureVersionJsonFallback(attempt + 1);
            return;
        }
        http.get(versionUrl, [this, &http, jsonPath, targetName, attempt, epoch](int st2, const QByteArray& vbody) {
            if (epoch != m_epoch || !m_busy) return;
            Q_UNUSED(http);
            if (m_cancel) {
                rollback();
                finishCancelled();
                return;
            }
            if (st2 != 200 || vbody.isEmpty()) {
                ensureVersionJsonFallback(attempt + 1);
                return;
            }
            QJsonParseError perr2;
            QJsonDocument vdoc = QJsonDocument::fromJson(vbody, &perr2);
            if (perr2.error != QJsonParseError::NoError || !vdoc.isObject()) {
                ensureVersionJsonFallback(attempt + 1);
                return;
            }
            QJsonObject vo = vdoc.object();
            vo[QStringLiteral("id")] = targetName;
            QDir().mkpath(QFileInfo(jsonPath).absolutePath());
            QFile f(jsonPath);
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                f.write(QJsonDocument(vo).toJson());
                f.close();
                emit logLine(tr("已补全版本 JSON: %1").arg(jsonPath));
                completeImport();
            } else {
                fail(tr("无法写入版本 JSON: %1").arg(jsonPath));
            }
        });
    });
}

void ModpackInstallTask::completeImport()
{
    emit logLine(tr("[追踪] completeImport 进入"));
    // 成功前最后一道闸：核心 JAR 必须已落到目标版本目录且非空。
    // 缺失/空文件绝不能报「导入完成」——用户随后启动只会看到「核心 Jar 未找到」。
    {
        const QStringList jarCands = {
            m_versionDir + QLatin1Char('/') + m_targetName + QLatin1String(".jar"),
            m_versionDir + QLatin1Char('/') + m_meta.mcVersion + QLatin1String(".jar")
        };
        bool jarOk = false;
        for (const QString& jar : jarCands) {
            const QFileInfo fi(jar);
            if (fi.exists() && fi.isFile() && fi.size() > 0) { jarOk = true; break; }
        }
        if (!jarOk) {
            fail(tr("核心 JAR 缺失或为空，整合包安装未完成"));
            return;
        }
    }
    // 注册到版本列表（QML 版本页立即可见，不再出现 versions 空白）
    if (m_vb) {
        m_vb->refreshInstalled();
        emit logLine(tr("已刷新版本列表"));
    }

    if (!m_cardSteps.isEmpty())
        setCardStep(m_cardSteps.size() - 1, QStringLiteral("completed"), 100);

    // ⚠ 顺序不能反：finishCard() 会置 m_cardDone，而 setProgress() 首行就是
    // "已收尾则直接返回"。旧顺序（先 finishCard 再 setProgress(1.0)）导致成功导入的
    // 总进度永远停在合成值上（实测 0.95，UI 进度条从未到 100%）。
    setProgress(1.0, tr("导入完成"), {});
    finishCard(true, {});

    m_phase = Phase::Done;
    m_busy = false;
    emit stepChanged(tr("完成"));
    emit logLine(tr("✅ 整合包导入完成：%1 → 版本 %2").arg(m_meta.name, m_targetName));
    emit finished(true, m_meta.name, m_targetName);
}

// ── 图标本地化：主线程异步拉取 → 解码(webp/PNG) → 存 {版本目录}/modpack_icon.png ──
// 版本选择界面优先读取本地文件；多数 CDN 图标为 webp，Qt 无 qwebp 插件，需 libwebp 解码转 PNG
void ModpackInstallTask::downloadPackIconToVersionDir()
{
    if (m_packIcon.isEmpty() || m_versionDir.isEmpty()) return;
    if (m_cancel) return;
    QDir().mkpath(m_versionDir);
    const QString dst = m_versionDir + QStringLiteral("/modpack_icon.png");

    auto* mgr = new QNetworkAccessManager(this);
    QUrl iconUrl(m_packIcon);
    QNetworkRequest req(iconUrl);
    req.setRawHeader("User-Agent", "ShadowLauncher/1.0");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply* reply = mgr->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, mgr, dst]() {
        const bool ok = (reply->error() == QNetworkReply::NoError);
        const QByteArray data = reply->readAll();
        reply->deleteLater();
        mgr->deleteLater();
        if (!ok || data.isEmpty()) return;
        // 失败/取消已回滚（版本目录可能被删）：不再写入，避免重建残留目录
        if (m_phase == Phase::Error || m_phase == Phase::Cancelled) return;

        QImage img;
        // webp 优先（CDN 常见），失败再尝试普通格式
        int w = 0, h = 0;
        uint8_t* rgba = WebPDecodeRGBA(
            reinterpret_cast<const uint8_t*>(data.constData()), data.size(), &w, &h);
        if (rgba && w > 0 && h > 0) {
            img = QImage(rgba, w, h, QImage::Format_RGBA8888,
                         [](void* p) { WebPFree(p); }, rgba);
        } else if (!img.loadFromData(data)) {
            return;
        }
        if (img.isNull()) return;
        if (img.width() > 128 || img.height() > 128)
            img = img.scaled(128, 128, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        if (img.save(dst, "PNG"))
            emit logLine(tr("整合包图标已保存: %1").arg(dst));
    });
}

// ── 取消 ──

// ── 加载器失败重试（MC+模组已就绪，只重跑加载器）──────────────────

bool ModpackInstallTask::loaderFailureRetryable() const
{
    if (!m_vb || m_mcSessionId.isEmpty()) return false;
    // 2026-11-05：确定性失败（404/版本不存在）不再进"手动重试"模式，否则任务永久 busy。
    return m_vb->isLoaderFailureRetryable(m_mcSessionId);
}

void ModpackInstallTask::startLoaderRetry()
{
    if (!m_vb) return;
    // 该加载器类型不支持重试（如 quilt）：按整体失败处理（回滚，与现状一致，不卡住）
    if (!m_vb->canRetryLoaderInstall(m_mcSessionId)) {
        m_loaderRetryMode = false;
        fail(tr("加载器安装失败，且该加载器暂不支持重试"));
        return;
    }
    // 只保留一个 installFinished 连接（避免多次重试累积多个 lambda 连接）
    disconnect(m_vb, &VersionBackend::installFinished, this, nullptr);
    connect(m_vb, &VersionBackend::installFinished, this, [this](bool ok) {
        if (!m_installingMc) return;
        m_installingMc = false;
        onMcInstallFinished(ok);
    }, Qt::UniqueConnection);
    m_installingMc = true;
    // 2026-12-17：失败分支已停掉 m_mcPollTimer，重试时必须重新启动轮询兜底，
    // 否则第二次 installFinished 若再丢失就再也没有兜底（永久 busy）。
    if (m_mcPollTimer) m_mcPollTimer->start();
    emit progressChanged(m_progress, tr("重新安装加载器…"), {});
    emit stepChanged(tr("重新安装加载器"));
    m_vb->retryVersionInstall(m_mcSessionId);
}

void ModpackInstallTask::retryLoader()
{
    if (!m_busy || !m_loaderRetryMode || !m_vb) return;
    emit logLine(tr("用户点击「重试加载器」，重新尝试安装加载器…"));
    m_loaderRetryMode = false;
    if (m_vb) {
        m_vb->updateTaskCard(m_cardId, m_progress, tr("重新安装加载器…"), false, {}, 0, true);
        m_vb->setTaskCardRetry(m_cardId, false);
    }
    startLoaderRetry();
}

void ModpackInstallTask::cancel()
{
    if (!m_busy || m_cancel) return;
    m_cancel = true;
    // 卡片取消会立即移除卡片，解压等阶段又在后台收尾，无法靠卡片终态提示。
    // 在接受取消时走全局提示通道，重复取消由上面的守卫过滤。
    if (m_vb) {
        const QString name = !m_targetName.isEmpty() ? m_targetName
            : !m_userVersionName.isEmpty() ? m_userVersionName
            : QFileInfo(m_zipPath).completeBaseName();
        emit m_vb->cancelNotification(m_cardId, name.isEmpty() ? tr("已取消整合包导入")
                                                             : tr("已取消 %1 的安装").arg(name));
    }
    // 取消：任务卡片立即销毁（不等待下载停止/回滚清理完成）。
    // 后台继续收尾；卡片从模型移除后，迟到更新全部因任务卡不注册而自动忽略。
    if (m_vb && !m_cardId.isEmpty()) {
        m_cardDone = true;
        if (m_mcPollTimer) m_mcPollTimer->stop();
        if (m_attachSyncTimer) m_attachSyncTimer->stop();
        if (m_cardSyncTimer) m_cardSyncTimer->stop();
        m_vb->removeTaskCard(m_cardId);
    }
    if (m_phase == Phase::PrepareSelection || m_phase == Phase::AwaitSelection) {
        m_downloader->cancelSelectionMetadata();
        finishCancelled();
        return;
    }

    const bool dlRunning = m_downloader->isRunning();
    const bool mcRunning = m_installingMc && m_vb;
    emit logLine(tr("══ 取消触发：终止全部任务（模组下载 / MC 下载 / 加载器安装）══"));
    if (dlRunning) {
        emit logLine(tr("→ 正在终止模组独立下载引擎（网络请求 + 落盘）…"));
        m_downloader->cancel();   // 同步触发 allFinished(true) → 任务侧 tryCancelFinish 汇合
    }
    if (mcRunning) {
        // MC/加载器安装中：调用版本后端定向取消（→ installFinished → 任务侧汇合）。
        // ⚠ 必须传会话 id（merged=targetName / vanilla=mcVersion）：纯原版路径
        //   传 targetName 命中不到 vanilla 下载器（其 id 是 mcVersion），MC 下载不会停。
        emit logLine(tr("→ 正在终止版本安装（会话 %1）…").arg(m_mcSessionId));
        qCWarning(logMod).noquote() << QStringLiteral("[追踪] 整合包取消 → cancelVersionInstall 会话=%1")
                                            .arg(m_mcSessionId);
        m_vb->cancelVersionInstall(m_mcSessionId, false);
    }
    if (!dlRunning && !mcRunning) {
        if (m_loaderRetryMode) {
            // 待重试加载器：无并发写盘（加载器已停、模组/MC 已完成），直接清理
            emit logLine(tr("→ 放弃待重试的加载器安装，清理已生成文件…"));
            rollback();
            finishCancelled();
            return;
        }
        emit logLine(tr("→ 当前处于解析/解压阶段，等待工作线程响应取消…"));
    }
    // 解析/解压阶段：不抢先回滚——工作线程检查 m_cancel 后自行收尾
    // （onParsed/onExtracted 的 m_cancel 分支 rollback+finishCancelled），
    // 立即回滚会与解压写盘并发竞态产生残留。
    // 统一兜底：任一路回调未触发（信号丢失/工作线程异常），5s 后强制收尾。
    emit logLine(tr("→ 等待全部任务停止后统一清理临时文件…"));
    const quint64 cancelEpoch = m_epoch;
    QTimer::singleShot(5000, this, [this, cancelEpoch]() {
        // 2026-12-17：旧实现只判 m_busy —— 取消已收尾后 5s 内又开始新导入，
        // 旧定时器会把新任务 rollback + finishCancelled 误杀。必须校验任务代次。
        if (!m_busy || cancelEpoch != m_epoch || !m_cancel) return;
        emit logLine(tr("⚠ 取消兜底触发：强制清理（部分任务未响应）"));
        rollback();
        finishCancelled();
    });
}

// ── 失败 / 回滚 ──

void ModpackInstallTask::fail(const QString& error)
{
    if (m_phase == Phase::Error || m_phase == Phase::Cancelled || m_phase == Phase::Done) return;
    m_finalizing = true;   // 先立旗：后面同步 cancel 下载器会重入 onDownloadAllFinished

    // 另一路还在跑：先停它，等汇合后统一失败出口（避免与下载/安装线程写盘竞态）
    if (m_downloader->isRunning())
        m_downloader->cancel();
    if (m_installingMc && m_vb) {
        m_pendingFailSet = true;
        m_pendingFailKeepFiles = false;   // 整体失败：等另一路停止后回滚
        m_pendingFail = error;
        emit logLine(tr("⚠ %1（等待版本安装停止后回滚）").arg(error));
        // ⚠ 同 cancel()：用会话 id（merged=targetName / vanilla=mcVersion）
        m_vb->cancelVersionInstall(m_mcSessionId, false);
        return;   // onMcInstallFinished 汇合后 fail(m_pendingFail) 统一出口
    }

    m_phase = Phase::Error;
    m_busy = false;
    m_statusText = error;
    // 卡片：标记当前活动步骤失败 + 终态
    for (int i = m_cardSteps.size() - 1; i >= 0; --i) {
        if (m_cardSteps[i].toMap().value(QStringLiteral("status")).toString() == QStringLiteral("active")) {
            setCardStep(i, QStringLiteral("failed"),
                        m_cardSteps[i].toMap().value(QStringLiteral("percentage")).toInt());
            break;
        }
    }
    finishCard(false, error);
    emit logLine(tr("❌ 导入失败: %1").arg(error));
    emit progressChanged(m_progress, error, {});
    emit stepChanged(tr("失败"));
    rollback();
    emit finished(false, {}, error);
}

// ── 部分下载失败：任务 failed，但保留已完成文件（不回滚）──
void ModpackInstallTask::failPartial(const QString& error)
{
    if (m_phase == Phase::Error || m_phase == Phase::Cancelled || m_phase == Phase::Done) return;
    m_finalizing = true;

    // 步骤 2（模组批量下载）立即标失败——部分失败绝不能显示 completed 100%
    if (m_cardSteps.size() > 2) {
        setCardStep(2, QStringLiteral("failed"),
                    m_cardSteps[2].toMap().value(QStringLiteral("percentage")).toInt());
    }

    // MC/加载器安装还在跑：等它自然停止后统一出口（不取消、不回滚，成果全保留）
    if (m_installingMc && m_vb) {
        m_pendingFailSet = true;
        m_pendingFailKeepFiles = true;
        m_pendingFail = error;
        emit logLine(tr("⚠ %1（等待版本安装结束后置为失败，已完成文件保留）").arg(error));
        return;
    }

    int doneCount = 0;
    for (const ModpackRemoteFile& rf : m_meta.files) {
        if (rf.status == QLatin1String("done")) ++doneCount;
    }

    m_phase = Phase::Error;
    m_busy = false;
    m_statusText = error;
    finishCard(false, error);
    emit logLine(tr("❌ 导入失败: %1").arg(error));
    emit logLine(tr("→ 已保留 %1 个已下载文件，失败清单可用「补下失败项」重试").arg(doneCount));
    emit progressChanged(m_progress, error, {});
    emit stepChanged(tr("失败"));
    // 终态 failed；versionName 仍为空（版本未注册），失败清单通过成员/信号暴露
    emit finished(false, {}, error);
}

bool ModpackInstallTask::retryFailedModFiles()
{
    if (m_cancel) return false;
    if (m_downloader && m_downloader->isRunning()) return false;

    int retryCount = 0;
    for (ModpackRemoteFile& rf : m_meta.files) {
        if (rf.status == QLatin1String("fail")) {
            rf.status.clear();
            rf.error.clear();
            ++retryCount;
        }
    }
    if (retryCount == 0) {
        emit logLine(tr("没有可补下的失败文件"));
        return false;
    }

    // 复位任务级失败态（allow 再次收尾）
    m_failedModFiles.clear();
    m_pendingFailSet = false;
    m_pendingFailKeepFiles = false;
    m_pendingFail.clear();
    m_modsDone = false;
    m_cardDone = false;
    m_busy = true;
    // m_finalizing 必须和 m_busy 一起复位：fail()/failPartial() 会把它置 true，
    // 而 onDownloadAllFinished() 首行就是 if (m_finalizing) return;。
    // 只清 m_busy 不清它 → 补下轮次下载器照跑，但收尾被这道闸吞掉、永不 emit finished，
    // 任务永久 busy（下一次「补下」也被 isRunning 挡掉），实测必卡死。
    m_finalizing = false;
    m_modFrac = 0.0;
    m_modPctShown = 0;
    m_cardSpeed = 0;
    m_phase = Phase::Download;
    setCardStep(2, QStringLiteral("active"), 0);
    setProgress(kParseWeight + kExtractWeight,
                tr("正在补下 %1 个失败的文件…").arg(retryCount));
    emit logLine(tr("↻ 补下失败项：%1 个文件").arg(retryCount));
    emit stepChanged(tr("正在下载模组"));
    m_attachSyncTimer->start();
    m_downloader->start(m_selectedOptionalIndexes, /*resumeFailedOnly*/ true);
    return true;
}

void ModpackInstallTask::finishCancelled()
{
    if (!m_busy) return;
    const bool wasSelecting = m_phase == Phase::AwaitSelection;
    m_phase = Phase::Cancelled;
    if (wasSelecting) emit componentSelectionChanged();

    // 取消收尾后清扫遗留的 %TEMP%/shadow-merged-*（实测：取消一次会留下 ~670MB 的
    // 合并安装暂存目录，旧实现只把它甩给"下次启动"清理）。
    if (m_vb) {
        QTimer::singleShot(1500, m_vb, [vb = m_vb]() {
            if (vb) vb->cleanupOrphanTempDirsIfIdle();
        });
    }
    m_busy = false;
    m_statusText = tr("已取消");
    finishCard(false, tr("已取消"));
    emit logLine(tr("导入已取消，已清理本次生成的文件"));
    emit progressChanged(0.0, tr("已取消"), {});
    emit stepChanged(tr("已取消"));
    emit finished(false, {}, tr("已取消"));
}

void ModpackInstallTask::rollback()
{
    emit logLine(tr("回滚清理中…"));

    int restored = 0;
    // 1. 恢复被覆盖的旧文件
    for (auto it = m_overwriteBackup.constBegin(); it != m_overwriteBackup.constEnd(); ++it) {
        QFile::remove(it.key());
        QFile::copy(it.value(), it.key());
        ++restored;
    }
    if (restored > 0)
        emit logLine(tr("→ 已恢复被覆盖的旧文件 %1 个").arg(restored));
    // 2. 删除本任务创建的文件（含已下载模组/解压资源/临时 Jar）
    int removedFiles = 0;
    for (const QString& f : m_createdFiles) {
        if (QFile::remove(f)) ++removedFiles;
    }
    emit logLine(tr("→ 已删除任务创建文件 %1 个（模组/解压资源/临时 Jar）").arg(removedFiles));
    // 3. 清理创建文件产生的空目录（从叶子向上，rmdir 只删空目录，安全）
    for (const QString& f : m_createdFiles) {
        QDir dir = QFileInfo(f).absoluteDir();
        while (dir.absolutePath().startsWith(m_resourceDir)
               && dir.absolutePath() != m_resourceDir
               && dir.absolutePath() != m_gameDir) {
            if (!dir.rmdir(dir.absolutePath())) break;
            dir.cdUp();
        }
    }
    // 4. 版本目录整体删除（仅本任务创建且无玩家存档时）
    if (m_versionDirCreated && !m_versionDir.isEmpty() && QDir(m_versionDir).exists()) {
        const QString saves = m_versionDir + QStringLiteral("/game/saves");
        const QString saves2 = m_versionDir + QStringLiteral("/saves");
        const bool hasSaves = QDir(saves).exists() || QDir(saves2).exists();
        if (hasSaves) {
            emit logLine(tr("检测到玩家存档，保留版本目录: %1").arg(m_versionDir));
        } else {
            QDir(m_versionDir).removeRecursively();
            emit logLine(tr("→ 已删除版本目录: %1").arg(m_versionDir));
        }
    }
    // 5. 备份目录
    if (!m_backupDir.isEmpty()) {
        QDir(m_backupDir).removeRecursively();
        emit logLine(tr("→ 已删除覆盖备份目录: %1").arg(m_backupDir));
        m_backupDir.clear();
    }
    emit logLine(tr("✅ 临时文件清理完成，本次任务无残留、无挂起后台任务"));
    emit modItemsChanged();
}

// ── 工具 ──

QString ModpackInstallTask::findFreeVersionName(const QString& base) const
{
    if (m_gameDir.isEmpty()) return base;
    const QString dir = m_gameDir + QStringLiteral("/versions/");
    const auto taken = [&dir](const QString& name) {
        const QFileInfo target(dir + name);
        return target.exists() || target.isSymLink();
    };
    if (!taken(base)) return base;
    for (int i = 2; i <= 999; ++i) {
        const QString suffix = QStringLiteral("-%1").arg(i);
        const QString cand = base.left(128 - suffix.size()) + suffix;
        if (!taken(cand)) return cand;
    }
    const QString suffix = QStringLiteral("-%1").arg(QDateTime::currentMSecsSinceEpoch());
    return base.left(128 - suffix.size()) + suffix;
}

void ModpackInstallTask::setStep(const QString& name)
{
    m_stepName = name;
    emit stepChanged(name);
}

void ModpackInstallTask::setProgress(qreal p, const QString& text, const QString& file)
{
    if (m_cardDone) return;   // 已收尾：进度冻结（finishCard 直接写 1.0，不受此限制）
    m_progress = qBound(0.0, p, 1.0);
    m_statusText = text;
    if (!file.isNull()) m_currentFile = file;
    emit progressChanged(m_progress, text, m_currentFile);
    syncCard();
}

void ModpackInstallTask::recomposeProgress()
{
    if (m_cardDone) return;
    const qreal base = kParseWeight + kExtractWeight;
    const qreal mcFrac = (!m_mcSessionId.isEmpty() && m_vb)
        ? m_vb->installProgressOf(m_mcSessionId) : 0.0;
    const qreal p = base + kDownloadWeight * m_modFrac + kMcInstallWeight * mcFrac;

    // 文案只能有一个来源：模组路还在跑就报模组，它结束了才交给 MC。
    // 以前两路各自 setProgress，300ms 轮询与队列回调交替覆盖，副标题就在
    // 「正在下载模组」与「正在安装 Minecraft」之间来回闪。
    QString text;
    if (!m_modsDone) {
        const int total = m_modTotalCount;
        if (total <= 0) {
            text = tr("正在准备下载文件…");
        } else if (m_modFailedCount > 0) {
            text = tr("正在下载模组 (%1/%2，%3 个失败)…")
                       .arg(m_modDoneCount).arg(total).arg(m_modFailedCount);
        } else {
            text = tr("正在下载模组 (%1/%2)…").arg(m_modDoneCount).arg(total);
        }
    } else if (!m_mcDone) {
        text = tr("正在安装 Minecraft %1…").arg(m_meta.mcVersion);
    } else {
        text = tr("正在整理文件…");
    }
    // 模组路没完成就不能显示 100%（否则「剩 1 个」配着 100% 很像卡死）
    const qreal capped = (!m_modsDone) ? qMin<qreal>(p, 0.995) : p;
    setProgress(capped, text, m_currentFile);
}

void ModpackInstallTask::log(const QString& msg)
{
    emit logLine(msg);
    pushCardLog(msg);
}

// ── 原生任务卡片（InstallCardModel 轮询通道）──

void ModpackInstallTask::initTaskCard()
{
    if (!m_vb) return;
    m_cardId = QStringLiteral("modpack-") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    m_cardSteps.clear();
    // 基础 3 步 + 版本注册（MC 原子步骤由 syncMcSteps 动态插入中间，PCL 同款细分）
    const QStringList names = {
        tr("解析校验"), tr("Overrides 解压"), tr("模组批量下载"),
        tr("版本信息注册")
    };
    for (const QString& n : names) {
        QVariantMap s;
        s[QStringLiteral("name")] = n;
        s[QStringLiteral("status")] = QStringLiteral("pending");
        s[QStringLiteral("percentage")] = 0;
        s[QStringLiteral("show")] = true;
        m_cardSteps.append(s);
    }
    m_cardLogs.clear();
    m_cardMods.clear();
    m_cardInfo.clear();
    if (!m_packIcon.isEmpty()) m_cardInfo[QStringLiteral("icon")] = m_packIcon;  // 保留下载 Tab 传入的图标
    m_cardSpeed = 0;
    m_modEma = 0;
    m_mcSpeed = 0;
    m_lastBytes = 0;
    m_lastBytesMs = 0;
    m_lastFileProgMs = 0;
    m_modFrac = 0.0;
    m_modPctShown = 0;
    m_mcSessionId.clear();
    m_cardDone = false;

    // 卡片 MC 区每秒跟一次会话步骤（原实现只在开始/结束同步，Forge 阶段卡片全灰）
    if (!m_cardSyncTimer) {
        m_cardSyncTimer = new QTimer(this);
        m_cardSyncTimer->setInterval(1000);
        connect(m_cardSyncTimer, &QTimer::timeout, this, [this]() {
            if (m_cardDone) { m_cardSyncTimer->stop(); return; }
            syncMcSteps();
        });
    }
    m_cardSyncTimer->start();
    m_vb->setModpackCard(m_cardId, [this]() { cancel(); });   // 卡片原生取消控件转发
    m_vb->addTaskCard(m_cardId, tr("导入整合包"), m_packIcon);
    m_vb->updateTaskCardSteps(m_cardId, m_cardSteps);
    pushCardLog(tr("开始导入整合包"));
}

void ModpackInstallTask::syncCard()
{
    if (m_cardId.isEmpty() || !m_vb) return;
    // 可能从工作线程（解压进度回调）触发 → 归队主线程再碰模型
    const QString cid = m_cardId;
    const quint64 epoch = m_epoch;
    QMetaObject::invokeMethod(this, [this, cid, epoch]() {
        if (m_cardDone) return;   // 已收尾：排队中的旧 syncCard 不再覆盖完成态
        if (cid != m_cardId || epoch != m_epoch) return;   // 旧任务的迟到更新不得污染新卡片
        if (m_cardId.isEmpty() || !m_vb) return;
        m_vb->updateTaskCard(m_cardId, m_progress, m_statusText, false, {},
                             m_cardSpeed, !m_cardDone);
    }, Qt::QueuedConnection);
}

void ModpackInstallTask::setCardStep(int idx, const QString& status, int pct)
{
    if (m_cardId.isEmpty() || idx < 0 || idx >= m_cardSteps.size()) return;
    const QString cid = m_cardId;
    const quint64 epoch = m_epoch;
    QMetaObject::invokeMethod(this, [this, cid, epoch, idx, status, pct]() {
        if (cid != m_cardId || epoch != m_epoch) return;
        if (idx < 0 || idx >= m_cardSteps.size()) return;
        QVariantMap s = m_cardSteps[idx].toMap();
        // ── 无变化直接跳过（2026-11-14）──
        // 模组下载热路径每秒要调 5 次，而百分比通常一整轮都不变。
        // 旧实现每次都把整份步骤数组推给 QML → 进度页 delegate 每 200ms 全量重算，
        // 实测日志 72MB 全是 QML 告警刷屏，GUI 线程被拖住。
        if (s.value(QStringLiteral("status")).toString() == status
            && s.value(QStringLiteral("percentage")).toInt() == pct)
            return;
        s[QStringLiteral("status")] = status;
        s[QStringLiteral("percentage")] = pct;
        s[QStringLiteral("show")] = s.value(QStringLiteral("show"), true);
        m_cardSteps[idx] = s;
        if (m_vb) m_vb->updateTaskCardSteps(m_cardId, m_cardSteps);
    }, Qt::QueuedConnection);
}

void ModpackInstallTask::setCardStepName(int idx, const QString& name)
{
    if (m_cardId.isEmpty() || idx < 0 || idx >= m_cardSteps.size()) return;
    const QString cid = m_cardId;
    const quint64 epoch = m_epoch;
    QMetaObject::invokeMethod(this, [this, cid, epoch, idx, name]() {
        if (cid != m_cardId || epoch != m_epoch) return;
        if (idx < 0 || idx >= m_cardSteps.size()) return;
        QVariantMap s = m_cardSteps[idx].toMap();
        if (s.value(QStringLiteral("name")).toString() == name) return;  // 未变化跳过
        s[QStringLiteral("name")] = name;
        m_cardSteps[idx] = s;
        if (m_vb) m_vb->updateTaskCardSteps(m_cardId, m_cardSteps);
    }, Qt::QueuedConnection);
}

void ModpackInstallTask::syncMcSteps()
{
    // 会话 pipeline 实时原子步骤 → 卡片 MC 区（[解析,解压,模组] + MC原子 + [版本注册]）
    if (!m_vb || m_mcSessionId.isEmpty() || m_cardId.isEmpty()) return;
    const QVariantList ss = m_vb->sessionSteps(m_mcSessionId);
    if (ss.isEmpty() || m_cardSteps.size() < 4) return;
    const QString cid = m_cardId;
    const quint64 epoch = m_epoch;
    QMetaObject::invokeMethod(this, [this, cid, epoch, ss]() {
        if (cid != m_cardId || epoch != m_epoch) return;
        if (m_cardId.isEmpty() || m_cardSteps.size() < 4) return;
        QVariantList newSteps = m_cardSteps.mid(0, 3);   // 解析校验 / Overrides 解压 / 模组批量下载
        for (const QVariant& v : ss) newSteps.append(v);  // MC/加载器原子步骤（PCL 同款细分）
        newSteps.append(m_cardSteps.last());              // 版本信息注册
        // 内容比较：无变化跳过（避免高频重建）
        if (newSteps.size() == m_cardSteps.size()) {
            bool same = true;
            for (int i = 0; i < newSteps.size(); ++i) {
                const QVariantMap a = newSteps[i].toMap();
                const QVariantMap b = m_cardSteps[i].toMap();
                if (a.value(QStringLiteral("name")) != b.value(QStringLiteral("name"))
                    || a.value(QStringLiteral("status")) != b.value(QStringLiteral("status"))
                    || a.value(QStringLiteral("percentage")).toInt() != b.value(QStringLiteral("percentage")).toInt()
                    || a.value(QStringLiteral("show")).toBool() != b.value(QStringLiteral("show")).toBool()) {
                    same = false;
                    break;
                }
            }
            if (same) return;
        }
        m_cardSteps = newSteps;
        if (m_vb) m_vb->updateTaskCardSteps(m_cardId, m_cardSteps);
    }, Qt::QueuedConnection);
}

void ModpackInstallTask::syncCardAttachments()
{
    if (m_cardId.isEmpty() || !m_vb) return;
    const QString cid = m_cardId;
    const quint64 epoch = m_epoch;
    QMetaObject::invokeMethod(this, [this, cid, epoch]() {
        if (cid != m_cardId || epoch != m_epoch) return;
        if (m_cardId.isEmpty() || !m_vb) return;
        m_cardInfo[QStringLiteral("modCount")] = m_cardMods.size();
        m_vb->updateTaskCardAttachments(m_cardId, m_cardMods, m_cardLogs, m_cardInfo);
    }, Qt::QueuedConnection);
}

void ModpackInstallTask::pushCardLog(const QString& msg)
{
    if (msg.isEmpty()) return;
    QVariantMap l;
    l[QStringLiteral("text")] = msg;
    l[QStringLiteral("color")] =
        msg.contains(QStringLiteral("❌")) ? QStringLiteral("#e06060")
        : msg.contains(QStringLiteral("⚠")) ? QStringLiteral("#ff9800")
        : msg.contains(QStringLiteral("✅")) ? QStringLiteral("#4bc870")
        : QStringLiteral("#a8b0c0");
    m_cardLogs.append(l);
    while (m_cardLogs.size() > 300) m_cardLogs.removeFirst();
    syncCardAttachments();
}

void ModpackInstallTask::refreshCardMods()
{
    m_cardMods.clear();
    for (const ModpackRemoteFile& rf : m_meta.files) {
        QVariantMap mm;
        QString name = rf.displayName;
        if (name.isEmpty()) name = rf.fileName;
        if (name.isEmpty()) name = QStringLiteral("CF:%1/%2").arg(rf.projectId).arg(rf.fileId);
        mm[QStringLiteral("name")] = name;
        mm[QStringLiteral("size")] = rf.size;
        mm[QStringLiteral("status")] = rf.status;
        mm[QStringLiteral("error")] = rf.error;
        mm[QStringLiteral("progress")] = rf.status == QLatin1String("done") ? 1.0 : 0.0;
        m_cardMods.append(mm);
    }
    syncCardAttachments();
}

void ModpackInstallTask::finishCard(bool success, const QString& err)
{
    m_cardDone = true;
    if (m_mcPollTimer) m_mcPollTimer->stop();
    if (m_attachSyncTimer) m_attachSyncTimer->stop();
    if (m_cardId.isEmpty() || !m_vb) return;
    if (success) {
        m_vb->updateTaskCard(m_cardId, 1.0, tr("已完成"), false, {}, 0, false);
    } else {
        const bool cancelled = (err == tr("已取消"));
        m_vb->updateTaskCard(m_cardId, m_progress,
                             cancelled ? tr("已取消") : tr("失败"),
                             true, err, 0, false);
    }
    syncCardAttachments();
}

void ModpackInstallTask::registerCreatedFile(const QString& path)
{
    if (!m_createdFiles.contains(path))
        m_createdFiles.insert(path);
}

bool ModpackInstallTask::registerOverwrite(const QString& path)
{
    if (m_overwriteBackup.contains(path)) return true;
    if (m_backupDir.isEmpty()) {
        m_backupDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation)
            + QStringLiteral("/shadow-modpack-backup-%1")
                .arg(QUuid::createUuid().toString(QUuid::WithoutBraces).left(8));
    }
    QDir().mkpath(m_backupDir);
    const QString backup = m_backupDir + QLatin1Char('/')
        + QString::number(qHash(path)) + QLatin1String(".bak");
    if (QFile::copy(path, backup)) {
        m_overwriteBackup.insert(path, backup);
        emit logLine(tr("已备份将被覆盖的文件: %1").arg(path));
        return true;
    }
    emit logLine(tr("警告：无法备份将被覆盖的文件（覆盖后不可恢复）: %1").arg(path));
    return false;
}

QVariantList ModpackInstallTask::modItems() const
{
    QVariantList out;
    for (const ModpackRemoteFile& rf : m_meta.files) {
        QVariantMap item;
        item[QStringLiteral("index")] = rf.index;
        QString name = rf.displayName;
        if (name.isEmpty()) name = rf.fileName;
        if (name.isEmpty()) name = QStringLiteral("CF:%1/%2").arg(rf.projectId).arg(rf.fileId);
        item[QStringLiteral("name")] = name;
        item[QStringLiteral("size")] = rf.size;
        item[QStringLiteral("status")] = rf.status;
        item[QStringLiteral("error")] = rf.error;
        out.append(item);
    }
    return out;
}
