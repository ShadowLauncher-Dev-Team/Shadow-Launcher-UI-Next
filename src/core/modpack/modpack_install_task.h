// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
//
// modpack_install_task.h — 整合包导入任务调度层（参照 主流启动器 LoaderCombo 流程）。
//
// 业务流程（对齐主流启动器实现 ModModpack.vb）：
//   选择文件 → 识别 CF/Modrinth → 解析清单 → 解压 overrides 至目标游戏目录
//   → 批量下载模组并校验 ∥ 安装 MC+加载器（两路并行、完成后汇合；MC 用 VersionBackend merged 安装）
//   → 生成/核对 version.json → 注册版本列表 → 完成信号
//
// 失败/取消：回滚已生成文件与目录（含覆盖文件备份恢复），不留垃圾残留。
// 路径策略：动态读取版本隔离开关（VersionIsolation::getVersionGameDir），
//   隔离开启 → versions/{name}/game 私有目录；关闭 → 公共游戏根目录。
//   全程禁止硬编码路径。

#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QSet>
#include <QMap>
#include <QElapsedTimer>
#include <QTimer>

#include <atomic>

#include "modpack_common.h"

namespace ShadowLauncher {

class ModpackParser;
class ModpackDownloader;
class VersionBackend;
class VersionIsolation;

class ModpackInstallTask : public QObject {
    Q_OBJECT
public:
    explicit ModpackInstallTask(QObject* parent = nullptr);
    ~ModpackInstallTask() override;

    // 依赖注入：版本后端（MC+加载器安装）、隔离开关（路径策略）、游戏根目录
    void configure(VersionBackend* vb, VersionIsolation* iso,
                   const QString& gameDir, const QString& cfApiKey);

    void start(const QString& zipPath, const QString& versionName = {}, bool includeOptional = false, const QString& iconUrl = {});
    void cancel();
    /// 加载器失败（MC+模组已就绪）后手动重试：只重跑加载器，保留成果
    void retryLoader();
    bool isBusy() const { return m_busy; }

    // 整合包图标（下载 tab 来源 URL；外部导入为空 → 卡片显示占位）
    // 空 URL 时移除卡片图标（每次导入由 start() 重置 m_packIcon，杜绝上一个包图标残留）
    void setPackIcon(const QString& url) {
        m_packIcon = url;
        if (!url.isEmpty()) m_cardInfo[QStringLiteral("icon")] = url;
        else m_cardInfo.remove(QStringLiteral("icon"));
    }

    // 供 QML 展示的模组列表（status 随下载实时更新）
    QVariantList modItems() const;

    /// 部分下载失败时暴露的失败文件清单（文件名），供后续「补下失败项」入口使用。
    /// 只有任务以「部分失败」收尾时非空；已完成文件一律保留，不回滚。
    QStringList failedModFiles() const { return m_failedModFiles; }
    /// 「补下失败项」：只重下 status=="fail" 的文件，已完成的文件不再碰。
    /// 返回 true 表示已重新进入下载阶段；false 表示没有可补下的文件或当前正在跑。
    bool retryFailedModFiles();

signals:
    void stepChanged(const QString& stepName);
    void progressChanged(qreal total, const QString& text, const QString& file);
    void fileProgressChanged(const QString& fileName, qreal fileProgress);
    void logLine(const QString& msg);
    void modItemsChanged();
    /// 部分文件下载失败（任务终态 failed，但已完成文件保留）：携带失败清单。
    void modDownloadPartialFailed(const QStringList& failedFiles);
    void finished(bool success, const QString& versionName, const QString& error);

private:
    enum class Phase {
        Idle, Parse, Extract, Download, McInstall, Finalize, Done, Error, Cancelled
    };

    // ── 流程步骤 ──
    void runParse();          // 工作线程：探测格式 + 解析清单 + 计算路径
    void onParsed(bool ok, const QString& error);
    void runExtract();        // 工作线程：解压 overrides → 目标游戏目录
    void onExtracted(int fileCount);
    void runDownload();       // 主线程异步：模组批量下载
    void onDownloadAllFinished(bool cancelled);
    void runMcInstall();      // 复用 VersionBackend（merged 安装）
    void onMcInstallFinished(bool ok);
    void runFinalize();
    void ensureVersionJsonFallback(int attempt);  // 兜底：清单补全 version.json
    void completeImport();    // 刷新版本列表 + 成功信号
    void downloadPackIconToVersionDir();  // 主线程异步：拉取图标→解码(webp/PNG)→存 {版本目录}/modpack_icon.png
    void fail(const QString& error);      // 统一失败出口（含回滚）
    void failPartial(const QString& error); // 部分下载失败出口：任务 failed，但保留已完成文件（不回滚）
    void finishCancelled();               // 取消出口（含回滚）
    void rollback();                      // 删除自建文件/恢复备份/清理版本目录

    // ── 工具 ──
    QString findFreeVersionName(const QString& base) const;
    void setStep(const QString& name);
    void setProgress(qreal p, const QString& text, const QString& file = {});
    /// 总进度/文案的**唯一**出口。
    /// 模组路（queueProgress）与 MC 路（300ms 轮询）以前各自调 setProgress，
    /// 两个文案交替覆盖同一个副标题 → 界面上一直在闪。现在两路只更新各自分量，
    /// 文案由这里按“谁还在跑”唯一决定。
    void recomposeProgress();
    void log(const QString& msg);
    void registerCreatedFile(const QString& path);
    bool registerOverwrite(const QString& path);   // 2026-11-19：返回是否已成功备份

    // ── 原生任务卡片（InstallCardModel 轮询通道）──
    void initTaskCard();                 // 注册卡片 + 基础步骤初始化
    void syncCard();                     // 进度/阶段/速度 → 卡片
    void setCardStep(int idx, const QString& status, int pct);  // 更新单步骤并同步
    void setCardStepName(int idx, const QString& name);         // 更新单步骤名称（动态文案）
    void syncMcSteps();                  // 会话原子步骤 → 卡片 MC 区（PCL 同款细分透传）
    void syncCardAttachments();          // mods/logs/info → 卡片
    void pushCardLog(const QString& msg);
    void refreshCardMods();              // 从 m_meta.files 重建模组明细
    void finishCard(bool success, const QString& err);  // 终态（完成/失败/取消）

    // ── 并行汇合（模组路 + MC 路）──
    void tryFinalize();                  // 两路都完成后进收尾
    void tryCancelFinish();              // 两路都停止后统一回滚+取消出口

    QString m_cardId;
    QVariantList m_cardSteps;    // [解析,解压,模组] + MC原子步骤(动态) + [版本注册]
    QVariantList m_cardMods;     // [{name,size,status,error,progress}]
    QVariantList m_cardLogs;     // [{text,color}] 上限 300
    QVariantMap m_cardInfo;      // {name,version,mc,loader,format,modCount,fileCount,targetName,icon}
    QString m_packIcon;          // 整合包图标 URL（下载 tab 传入）
    qint64 m_cardSpeed = 0;      // 卡片总速度（模组路 EMA + MC 路聚合）
    qint64 m_modEma = 0;         // 模组路速度（500ms 窗口瞬时值，无数据衰减）
    qint64 m_mcSpeed = 0;        // MC 路速度（轮询 installSpeedOf）
    qint64 m_lastBytes = 0;
    qint64 m_lastBytesMs = 0;
    qint64 m_lastFileProgMs = 0; // fileProgress 回调节流（200ms）
    // ── 速度心跳（2026-11-18）──
    // 现场：卡片显示 1.7MB/s 不动，但文件仍在一个个完成。
    // 光看界面上那个数字无法分辨「显示冻结」还是「引擎真停了」，
    // 所以每 2 秒把三个来源各打一次：卡片值 / 模组引擎窗口值 / MC 路值 + 累计字节。
    // 字节在涨而卡片速度不变 = 显示问题；字节不涨 = 真停滞。
    qint64 m_lastSpeedBeatMs = 0;
    qint64 m_lastBeatBytes = 0;
    qreal m_modFrac = 0.0;       // 模组路完成比例（总进度合成用）
    int m_modPctShown = 0;       // 模组步骤已显示过的百分比（单调，绝不回退）
    int m_modDoneCount = 0;      // 模组路已完成数（文案+百分比用）
    int m_modTotalCount = 0;     // 模组路总数
    int m_modFailedCount = 0;    // 模组路已失败数
    qint64 m_modStallSinceMs = 0;  // 模组路连续无速度的起始时刻（悬挂兜底用）
    // ── MC/加载器安装停摆检测（2026-11-05 验收：加载器失败时 installFinished 没来 → 任务永久 busy）──
    qreal m_lastMcProgress = -1.0;
    int   m_mcStallTicks = 0;
    QString m_mcSessionId;       // MC 阶段轮询的会话 id（merged=targetName / vanilla=mcVersion）
    QTimer* m_mcPollTimer = nullptr;     // MC 阶段 300ms 轮询进度/速度/步骤
    QTimer* m_attachSyncTimer = nullptr; // 下载阶段 500ms 同步附件
    bool m_cardDone = false;
    /// 终态已开始（fail/failPartial/finishCancelled/completeImport 任一已进入）：
    /// 用于挡住"失败时同步 cancel 下载器 → 重入 onDownloadAllFinished → 反而走完成"的路径。
    bool m_finalizing = false;
    // 2026-11-20：卡片 MC 区定时同步（原来只在开始/结束各同步一次，
    // Forge 阶段卡片上的步骤全灰 = 看起来「全部没激活」）
    QTimer* m_cardSyncTimer = nullptr;
    // 2026-11-20：模组列表刷新节流（422 个文件逐个 emit 会卡死 UI）
    bool m_modItemsPending = false;

    // ── 并行汇合状态 ──
    bool m_modsDone = false;     // 模组路完成
    bool m_mcDone = false;       // MC 路完成
    bool m_pendingFailSet = false;
    bool m_pendingFailKeepFiles = false;  // 待失败出口是否保留已完成文件（部分下载失败）
    QString m_pendingFail;       // 失败等待另一路停止后统一出口
    QStringList m_failedModFiles; // 部分失败的文件清单（供「补下」入口）

    // ── 加载器失败重试（MC+模组已就绪，只重跑加载器）──
    bool loaderFailureRetryable() const;  // 当前失败是否为「加载器终态失败（可重试）」
    void startLoaderRetry();              // 重新连接 installFinished 并触发 retryVersionInstall
    int  m_loaderAutoRetryCount = 0;      // 自动重试计数（上限 1）
    bool m_loaderRetryMode = false;       // 处于「待手动重试加载器」状态（卡片保留成果）

    // ── 依赖 ──
    VersionBackend* m_vb = nullptr;
    VersionIsolation* m_iso = nullptr;
    QString m_gameDir;        // .minecraft 根
    QString m_cfApiKey;

    // ── 任务状态 ──
    std::atomic<bool> m_cancel{false};
    // 任务代次：每次 start() 自增。解析/解压线程回调、取消兜底定时器、兜底 HTTP 回调
    // 都携带 epoch，旧任务的迟到回调一律丢弃（否则会覆写新任务状态或误杀新导入）。
    quint64 m_epoch = 0;
    bool m_busy = false;
    Phase m_phase = Phase::Idle;
    QString m_stepName;
    QString m_statusText;
    qreal m_progress = 0.0;
    QString m_currentFile;

    // ── 输入 / 解析结果 ──
    QString m_zipPath;
    QString m_userVersionName;   // 用户指定版本名（下载 tab 输入，注册名）；空=自动生成
    bool m_includeOptional = false;
    ModpackMeta m_meta;
    QString m_targetName;     // 版本文件夹名 / 版本 id
    QString m_versionDir;     // {gameDir}/versions/{targetName}
    QString m_resourceDir;    // 资源落盘目录（隔离开关动态计算）
    bool m_versionDirCreated = false;

    // ── 回滚追踪 ──
    QSet<QString> m_createdFiles;            // 本任务创建的文件（失败时删除）
    QSet<QString> m_createdDirs;             // 本任务创建的目录（失败时若空则删）
    QMap<QString, QString> m_overwriteBackup;// 被覆盖的旧文件 → 备份路径（失败时恢复）
    QString m_backupDir;                     // 备份根目录（%TEMP%/shadow-modpack-backup-xxx）

    // ── 子组件 ──
    ModpackDownloader* m_downloader = nullptr;

    // ── MC/加载器安装联动 ──
    bool m_installingMc = false;
    QString m_installedVanillaId;  // 纯原版路径：先装 vanilla 再改名
    bool m_vanillaPreinstalled = false;
};

} // namespace ShadowLauncher
