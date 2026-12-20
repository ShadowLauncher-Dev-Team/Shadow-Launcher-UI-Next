// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantMap>
#include <QList>
#include <QtConcurrent>
#include "core/step_pipeline.h"

namespace ShadowLauncher {

class AccountBackend;
class Launcher;
class CrashDetector;

class LaunchBackend : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool launching READ isLaunching NOTIFY launchStateChanged)
    Q_PROPERTY(int launchProgress READ launchProgress NOTIFY launchProgressChanged)
    Q_PROPERTY(QString launchStatus READ launchStatus NOTIFY launchProgressChanged)
    Q_PROPERTY(bool isRunning READ isRunning NOTIFY isRunningChanged)
    Q_PROPERTY(int runningCount READ runningCount NOTIFY runningCountChanged)
    // ── 启动阶段管线（QML 浮层用）：节点数/节点名完全由后端决定 ──
    Q_PROPERTY(QObject* launchPipeline READ launchPipeline NOTIFY launchStepsChanged)
    Q_PROPERTY(qreal launchOverallProgress READ launchOverallProgress NOTIFY launchStepsChanged)
    Q_PROPERTY(int launchStepCount READ launchStepCount NOTIFY launchStepsChanged)
    Q_PROPERTY(int launchStepNumber READ launchStepNumber NOTIFY launchStepsChanged)
    // 浮层用的行数据（QVariantList）：{key,name,detail,status,isLast}。
    // 2026-11-04：QML 直接吃 QAbstractItemModel 路径在本工程里从未真正跑通过
    // （版本下载卡片一直用 QVariantList 手工构建），浮层改用同一套已验证的模式。
    Q_PROPERTY(QVariantList launchStepRows READ launchStepRows NOTIFY launchStepsChanged)
    Q_PROPERTY(bool launchFailed READ launchFailed NOTIFY launchStepsChanged)
    Q_PROPERTY(QString launchFailReason READ launchFailReason NOTIFY launchStepsChanged)
    Q_PROPERTY(bool launchFinishedOk READ launchFinishedOk NOTIFY launchStepsChanged)
    // A2「准备运行环境」：启动过程中自动补全的任务（Java / authlib 等），
    // 行数据 {key,name,detail,progress(0-100),state(1 进行中 2 完成 3 失败)}。
    Q_PROPERTY(QVariantList launchRepairs READ launchRepairs NOTIFY launchRepairsChanged)

public:
    explicit LaunchBackend(QObject* parent = nullptr);
    ~LaunchBackend() override;

    bool isLaunching() const { return m_launching; }
    int launchProgress() const { return m_launchProgress; }
    QString launchStatus() const { return m_launchStatus; }
    bool isRunning() const { return !m_runningLaunchers.isEmpty(); }
    int runningCount() const { return m_runningLaunchers.size(); }
    QObject* launchPipeline() const;
    qreal launchOverallProgress() const;  // 阶段级 = 已完成可见节点 / 可见节点总数
    int launchStepCount() const;   // 可见节点数（离线时不含 login）
    int launchStepNumber() const;  // 当前第几步（1 基）
    QVariantList launchStepRows() const;  // 浮层行数据，只含可见节点
    bool launchFailed() const { return m_launchFailed; }
    QString launchFailReason() const { return m_launchFailReason; }
    bool launchFinishedOk() const { return m_launchFinishedOk; }
    QVariantList launchRepairs() const { return m_repairs; }

    // ── 开发期安全演示（--ui-demo-launch / --ui-demo-fail）──
    // 只驱动阶段管线走假数据，绝不触碰真实启动流程（不检测 Java、不拉文件、不起进程）。
    Q_INVOKABLE void demoLaunch(int mode);  // mode 0=在 Java 节点失败，1=全流程成功
    Q_INVOKABLE void stopDemo();
    // 只填「准备运行环境」卡片并停在 Java 节点，用于截图核对该卡片的排版。
    Q_INVOKABLE void demoRepairs();
    // 只把管线推进到失败态，用于核对 B1 失败面板的排版（不启动游戏）。
    Q_INVOKABLE void demoFailure();

    // ---- Slots ----
    Q_INVOKABLE void launch(const QString& versionId, const QString& username,
                            const QString& javaPath, int maxMemoryMB,
                            const QString& jvmArgs = {}, const QString& gameArgs = {},
                            bool highPerfGpu = false,
                            int windowWidth = 854, int windowHeight = 480);
    Q_INVOKABLE QString exportLaunchScript(const QString& versionId, const QString& javaPath,
                                           int maxMemoryMB, const QString& jvmArgs = {},
                                           const QString& gameArgs = {}, bool highPerfGpu = false);
    Q_INVOKABLE void cancelLaunch();
    Q_INVOKABLE void killGameProcess();  // kill ALL running games
    Q_INVOKABLE void killGameByPid(qint64 pid);  // kill one game by PID
    /// 退出启动器时调用：分离所有运行中的游戏进程，游戏继续独立运行。
    void detachAllGames();
    /// 启动后调用：接管上次退出时 detach 后仍存活的游戏进程（恢复强制结束按钮）。
    Q_INVOKABLE void adoptDetachedGames();
    Q_INVOKABLE QVariantList runningGames() const;  // [{version,pid,displayVersion}, ...]
    Q_INVOKABLE int getAutoMemory();
    Q_INVOKABLE int getAutoMemoryForVersion(const QString& versionId);   // 按模组数/版本类型分层 + 阶梯预分配
    Q_INVOKABLE int getSystemMemory();
    Q_INVOKABLE QVariantMap getMemoryStatus();
    bool versionIsModdable(const QString& versionId) const;   // 版本是否具备模组能力
    int countModsForVersion(const QString& versionId) const;  // 统计 mods 目录模组数

    // ---- Pre-launch checks ----
    Q_INVOKABLE QString checkJavaArchitecture(const QString& javaPath);
    Q_INVOKABLE bool checkVersionHasNatives(const QString& versionId);
    Q_INVOKABLE QStringList checkVersionMissingNatives(const QString& versionId);
    Q_INVOKABLE QStringList checkVersionLibraries(const QString& versionId);

    // Yggdrasil 外置登录模式
    void setYggdrasilMode(const QString &apiRoot, const QString &accessToken);
    void clearYggdrasilMode();

    // Auto-language mode (0=off, 1=system locale, 2=IP region)
    void setAutoLangMode(int mode) { m_autoLangMode = mode; }
    void setDetectedRegion(const QString& region) { m_detectedRegion = region; }
    void setVersionGameDir(const QString& dir) { m_versionGameDir = dir; }

    // ── 启动细节配置（ShadowBackend 启动前注入）──
    void setGcMode(int mode) { m_gcMode = mode; }
    void setMinMemoryMB(int mb) { m_minMemoryMB = mb; }
    void setProcessPriority(int priority) { m_processPriority = priority; }
    void setFullscreenEnabled(bool v) { m_fullscreenEnabled = v; }
    void setAutoJoinServer(const QString& addr) { m_autoJoinServer = addr; }
    void setWindowTitleOverride(const QString& title) { m_windowTitleOverride = title; }
    void setPreLaunchCommand(const QString& cmd) { m_preLaunchCommand = cmd; }
    void setPostExitCommand(const QString& cmd) { m_postExitCommand = cmd; }

    // Auth info for online mode
    void setAuthInfo(const QString& username, const QString& uuid,
                    const QString& accessToken, bool isOnline);

    // ---- Called by ShadowBackend to sync game directory ----
    void setGameDir(const QString& dir);

    /// 从游戏 logs/latest.log 探测最近一次 LAN 端口（0 = 没找到/端口已不监听）。
    /// 覆盖“游戏已开启 LAN、启动器重启后接管进程（无 stdout 管道）”的场景。
    int probeLanPortFromLogs() const;

    /// 最近一次「对局域网开放」的端口（0 = 未开放/已关闭）。
    /// 联机页在进入“等待 MC 服务器”状态时用它补拿缓存值——
    /// 玩家常先开 LAN 再点联机开房，信号那时已经发过了。
    int lastMcLanPort() const { return m_lastMcLanPort; }
    void setAccount(AccountBackend* account) { m_account = account; }

    /// 注入 Java 自动安装器（ShadowBackend 提供，指向 JavaRuntimeInstaller::installJavaAsync）。
    /// major: 需求版本；onProgress(pct, status) 下载进度（可选，用于 toast）；
    /// onDone(ok, error, javaExe)。安装完成后由本类刷新列表并继续启动。
    using JavaInstallFn = std::function<void(
        int, std::function<void(int, const QString&)>,
        std::function<void(bool, const QString&, const QString&)>)>;
    void setJavaInstaller(JavaInstallFn fn) { m_javaInstallFn = std::move(fn); }
    /// 注入 Java 安装取消器（指向 JavaRuntimeInstaller::cancelInstall）：
    /// 下载中取消 → abort + 清理残存；解压/安装中取消 → 不打断（留着装完下次用）
    using JavaCancelFn = std::function<void()>;
    void setJavaCanceler(JavaCancelFn fn) { m_javaCancelFn = std::move(fn); }
    /// 注入 Java 需求解析器（ShadowBackend 提供）：给定版本 id，返回所需 Java 主版本号。
    /// 状态机 Step 1 用它判定需求（避免 Java 检测独立于启动检查流程）。
    using JavaMajorResolverFn = std::function<int(const QString& versionId)>;
    void setJavaMajorResolver(JavaMajorResolverFn fn) { m_javaMajorResolver = std::move(fn); }
    /// 注入 Java 匹配器（ShadowBackend 提供）：在已安装 Java 中找兼容版本。
    /// 返回匹配路径；空 = 未找到（此时由状态机决定自动安装）。
    using JavaMatcherFn = std::function<QString(int requiredMajor)>;
    void setJavaMatcher(JavaMatcherFn fn) { m_javaMatcher = std::move(fn); }
    /// 注入 Java 列表刷新器（ShadowBackend 提供）：刷新已安装 Java 列表（异步），
    /// 完成后调用 onDone。启动 Step 1 先刷新再匹配，保证检测基于最新列表
    /// （启动器开着时删除 Java 也能感知；刷新不弹 toast）。
    using JavaRefreshFn = std::function<void(std::function<void()> onDone)>;
    void setJavaRefresher(JavaRefreshFn fn) { m_javaRefreshFn = std::move(fn); }
    /// 请求在启动状态机内自动安装指定版本 Java（由 ShadowBackend 在 Java 匹配失败时设置）
    void setJavaAutoInstallRequest(int major) { m_javaAutoInstallMajor = major; }

    // ── Crash analysis (public API) ──
    /// 验收用：直接走一次 abortCheck，验证「检查阶段失败 → 异常分析 → 面板」链路。
    /// 不装 Java、不跑游戏，生产路径永远不会调它。
    Q_INVOKABLE void demoPrecheckFail(const QString& reason = {});

    Q_INVOKABLE QString exportCrashLogs(const QString& destDir = {});  // one-click log export
    Q_INVOKABLE void openPath(const QString& path);  // open file/folder in system explorer
    /// 清理启动器生成的崩溃分析产物（crash-analysis/<时间戳>/ 子目录），
    /// 保留用户导出的 zip；不碰启动器 logs/ 与游戏侧日志（用户要求）。
    Q_INVOKABLE void cleanupCrashArtifacts();

signals:
    void launchProgressChanged(int progress, const QString& status);
    void launchStateChanged();
    /// 阶段节点集合的内容变化（状态 / 详情 / 显隐 / 总进度）
    void launchStepsChanged();
    void launchRepairsChanged();
    void minecraftStarted();
    void minecraftStopped();
    /// 游戏已对局域网开放 / 已关闭（来自 JVM 输出解析，供联机页取用）
    void mcLanOpened(int port);
    void mcLanClosed();
    void crashDetected(const QVariantMap& report);
    /// Emitted when a failed launch triggers async crash analysis (QML shows "analyzing" state)
    void crashAnalysisStarted();
    /// Emitted when async crash analysis completes
    void crashAnalysisReady(const QVariantMap& report);
    /// 运行中的游戏被确认崩溃：立即通知界面弹出崩溃提示（此时 report 只含事实摘要，
    /// analyzing=true；完整推断稍后由 gameCrashAnalysisReady 补上）。
    void gameCrashDetected(const QVariantMap& notice);
    /// 运行中崩溃的完整分析结果（与 notice 的 noticeId 对应）。
    void gameCrashAnalysisReady(const QVariantMap& report);
    void isRunningChanged();
    void runningCountChanged();
    void logMessage(const QString& msg);

    // ── Pre-launch check signals ──
    void launchCheckProgress(const QString& step);
    void launchCheckFailed(const QString& phase, const QString& details);
    void launchCheckMissingFiles(const QStringList& files);
    void launchCheckWarning(const QString& warning);

private slots:
    void onLaunchProgress(const QString& message);
    /// 游戏日志增量监视（2s）：26.2 改 LAN 文案 + 组播漏包时的最终兜底，
    /// 也是「启动器重启接管进程（无 stdout）」时唯一能拿到端口的通道。
    void onLanLogWatchTick();
    /// 运行中进程轮询（2s）：被接管（detach 后重新 adopt）的游戏没有 QProcess，
    /// 退出时不会发 finished；不轮询的话启动页会永远显示「游戏运行中」。
    void onGameProcessPoll();

    // ── Async pre-launch check steps ──
    void runNextCheck();
    void abortCheck(const QString& phase, const QString& reason);
    void beginTokenRefreshAttempt();
    /// 令牌刷新最终失败后的收尾：仅当缓存令牌本身仍有效才放行，否则阻止启动
    void finishTokenRefreshOnFailure(const QString& reason);

private:
    /// 启动状态机内自动安装 Java（Step 1 检测到 javaPath 无效时调用）
    void startJavaAutoInstall(int requiredMajor);
    void cleanupJavaInstallPoll();
    void handleLaunchStarted(Launcher* launcher);
    void handleLaunchFinished(Launcher* launcher, bool success, const QString& errorMsg);
    void writeLauncherProfilesJson();  // 写入官方启动器兼容的认证信息
    void runCrashAnalysis();           // async analysis worker (singleShot)

    // ── 运行中崩溃监测（v3）──
    struct RuntimeCrashRequest {
        quint64 noticeId = 0;
        QString runDir;
        QStringList recentOutput;
        QString launcherLogPath;
        QString jvmFullLogPath;
        QString versionId;
        qint64 startedAtMs = 0;
        int exitCode = 0;
        bool exitCrashed = false;
        bool exitCodeKnown = true;
        bool processAlive = false;
        QString trigger;
    };
    void ensureCrashWatch();
    void onCrashWatchTick();
    void beginRuntimeCrash(Launcher* launcher, const QString& artifactPath,
                           int exitCode, bool exitCrashed, bool exitCodeKnown,
                           bool processAlive, const QString& trigger);
    void runRuntimeCrashAnalysis(const RuntimeCrashRequest& req);
    QTimer* m_crashWatch = nullptr;
    quint64 m_crashSeq = 0;
    quint64 m_runtimeNoticeId = 0;
    qint64 m_launchAttemptMs = 0;
    QString m_crashRunDir;     // 最近一次分析使用的游戏运行目录（导出/清理锚点）
    QString m_crashExportDir;  // 分析快照目录

    // ── 启动阶段管线 ──
    void buildLaunchPipeline();      // 每次启动重建节点（顺序与 runNextCheck 的 case 0..6 对应）
    void syncPipelineStep(int step); // 按当前 m_checkStep 推进节点状态
    void completePipeline();         // 全部完成
    void failPipelineStep(const QString& reason);
    void demoTick();                 // 演示：推进一格
    StepPipeline* m_pipeline = nullptr;
    bool m_launchFailed = false;
    QString m_launchFailReason;
    bool m_launchFinishedOk = false;

    AccountBackend* m_account = nullptr;
    Launcher* m_activeLauncher = nullptr;  // only accept progress from this launcher
    QList<Launcher*> m_runningLaunchers;
    int m_lastMcLanPort = 0;   // 最近一次 LAN 开放端口（JVM 输出解析，0=未开放）

    /// 懒启动进程轮询器（有游戏在跑才跑）
    void ensureGamePoller();
    /// 把 m_runningLaunchers 重新落盘成 detached 记录（进程退出后同步清理）
    void persistRunningGamesAsDetached();
    QTimer* m_gamePoller = nullptr;

    // ── 游戏日志增量监视（2026-11-25）──
    void startLanLogWatch();
    void stopLanLogWatch();
    /// 找当前最新的游戏 logs/latest.log（优先版本隔离目录，其次按 mtime 取最近 3 个实例）
    QString resolveGameLogPath() const;
    QTimer* m_lanLogWatch = nullptr;
    QString m_lanLogPath;         // 当前监视的日志文件
    qint64 m_lanLogPos = -1;      // 已读到第几字节（-1 = 下次重建）
    qint64 m_lanLogPathAtMs = 0;  // 上次解析路径的时间（每 15s 重新找一次）
    QString m_lanLogLineBuf;      // 跨块半行缓冲
    QString m_gameDir;
    bool m_launching = false;
    int m_launchProgress = 0;
    QString m_launchStatus;
    bool m_cancelled = false;

    // Auth info for online mode
    QString m_authName;
    QString m_authUuid;
    QString m_authToken;
    bool m_authIsOnline = false;

    // Yggdrasil 外置登录
    QString m_yggApiRoot;
    QString m_yggAccessToken;
    bool m_yggdrasilMode = false;

    int m_autoLangMode = 1;
    QString m_detectedRegion;
    QString m_versionGameDir;

    // ── 启动细节配置 ──
    int m_gcMode = 0;                 // 0=自动 1=分代ZGC优先 2=仅G1GC 3=不指定
    int m_minMemoryMB = -1;
    int m_processPriority = 1;        // 0=高 1=中 2=低
    bool m_fullscreenEnabled = false; // --fullscreen
    QString m_autoJoinServer;         // 自动进服 host[:port]
    QString m_windowTitleOverride;    // 游戏窗口标题覆盖
    QString m_preLaunchCommand;       // 启动前命令
    QString m_postExitCommand;        // 退出后命令

    // ── Token refresh retry state ──
    int m_refreshRetryCount = 0;
    bool m_refreshNeededForExpiry = false;  // true=令牌已过期（刷新失败必须拦住启动）
                                            // false=仅续期（失败时若令牌仍有效可继续）

    // ── Async check state ──
    QTimer* m_checkTimer = nullptr;
    QTimer* m_refreshTimeoutTimer = nullptr;  // Cancel on crash to avoid stale abort
    int m_checkStep = 0;

    // ── 演示状态机（仅 --ui-demo-* 使用；生产路径永不启动）──
    QTimer* m_demoTimer = nullptr;
    int m_demoStep = 0;
    bool m_demoFailMode = false;
    bool m_demoForceOnline = false;
    bool m_demoFailPending = false;
    QString m_pendingVersionId;
    QString m_resolvedJsonPath;  // flexible json path (set during check step 2)
    QString m_resolvedJarPath;   // flexible jar path
    QString m_pendingJavaPath;
    int m_pendingMaxMemory = 0;
    QString m_pendingJvmArgs;
    QString m_pendingGameArgs;
    bool m_pendingHighPerfGpu = false;
    int m_windowWidth = 854;
    int m_windowHeight = 480;

    // ── 启动自动安装 Java（2026-08-08）：Java 缺失/不满足时纳入启动状态机 ──
    JavaInstallFn m_javaInstallFn;
    JavaCancelFn m_javaCancelFn;
    JavaMajorResolverFn m_javaMajorResolver;
    JavaMatcherFn m_javaMatcher;
    JavaRefreshFn m_javaRefreshFn;
    int m_javaAutoInstallMajor = 0;      // >0 表示当前在自动安装该版本 Java
    QTimer* m_javaInstallPoll = nullptr; // 下载进度轮询 → launchCheckProgress
    bool m_javaInstallFailed = false;    // 安装失败标志（避免重入）
    bool m_javaListRefreshed = false;    // Step 1 本轮已刷新列表（防重复刷新）
    bool m_authlibProbed = false;        // Step 5 本轮已探测外置服务器（异步，防重复）
    bool m_authlibArgAdded = false;      // javaagent 参数只注入一次（异步恢复会二次进入本步）

    // ── 自动补全任务（A2 卡片）──
    QVariantList m_repairs;
    void clearRepairs();
    void beginRepair(const QString& key, const QString& name, const QString& detail);
    void updateRepair(const QString& key, int pct, const QString& detail);
    void finishRepair(const QString& key, bool ok, const QString& detail);

    // ── Crash analysis state ──
    QStringList m_pendingOutput;   // last output of the crashed game
    QString m_launcherLogPath;     // path of the launcher's own log file
    QString m_crashReportPath;     // path of last analysis report (for export)
    QString m_jvmFullLogPath;      // full JVM output log (all stdout+stderr, per launch)
    // 预检失败的具体原因（阶段：原因）。分析完成后用它覆盖通用文案，
    // 否则面板只显示"启动在检查阶段被拦截"，用户仍不知道哪里坏了。
    QString m_precheckReason;
    bool m_crashAnalysisRunning = false;
};

} // namespace ShadowLauncher
