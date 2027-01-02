// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once
#include <QObject>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>
#include <QHash>
#include <QTimer>
#include <QMutex>
#include <atomic>

#include "../utils/types.h"

namespace ShadowLauncher {

class VersionIsolation;

class SettingsBackend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString javaPath READ javaPath WRITE setJavaPath NOTIFY javaPathChanged)
    Q_PROPERTY(QString javaVersion READ javaVersion NOTIFY javaPathChanged)
    Q_PROPERTY(int javaMajor READ javaMajor NOTIFY javaPathChanged)
    Q_PROPERTY(int minMemoryMB READ minMemoryMB NOTIFY memorySettingsChanged)
    Q_PROPERTY(int maxMemoryMB READ maxMemoryMB NOTIFY memorySettingsChanged)
    Q_PROPERTY(bool autoMemoryEnabled READ autoMemoryEnabled WRITE setAutoMemoryEnabled NOTIFY memorySettingsChanged)
    Q_PROPERTY(bool javaReady READ isJavaReady NOTIFY javaPathChanged)
    Q_PROPERTY(bool embeddedLoginEnabled READ embeddedLoginEnabled WRITE setEmbeddedLoginEnabled NOTIFY embeddedLoginChanged)
    Q_PROPERTY(int languageIndex READ languageIndex WRITE setLanguageIndex NOTIFY languageChanged)
    Q_PROPERTY(bool languageChanged READ isLanguageChanged NOTIFY languageChanged)
    // MCQMH: 隐藏赞助入口（侧栏「赞助」项 + 关于页赞助区块）
    Q_PROPERTY(bool sponsorHidden READ sponsorHidden WRITE setSponsorHidden NOTIFY generalSettingsChanged)
    // MCQMH: 隐藏侧栏「使用指南」（帮助文档）入口
    Q_PROPERTY(bool helpHidden READ helpHidden WRITE setHelpHidden NOTIFY generalSettingsChanged)
    // MCQMH: 预览版「收藏」总开关。默认关：收藏页 / 侧栏入口 / 资源星标一起受它控制
    Q_PROPERTY(bool favoritesEnabled READ favoritesEnabled WRITE setFavoritesEnabled NOTIFY generalSettingsChanged)
    // MCQMH: 准备就绪时才显示（个性化最底部的启动期开关）
    Q_PROPERTY(bool showWhenReady READ showWhenReady WRITE setShowWhenReady NOTIFY generalSettingsChanged)
    // MCQMH: 侧栏收缩（图标轨道）；点侧栏品牌图标也能切换，两处共用一个值
    Q_PROPERTY(bool sideFolded READ sideFolded WRITE setSideFolded NOTIFY generalSettingsChanged)
    Q_PROPERTY(bool windowResizeEnabled READ windowResizeEnabled WRITE setWindowResizeEnabled NOTIFY generalSettingsChanged)
    Q_PROPERTY(bool modInstanceMatchingEnabled READ modInstanceMatchingEnabled WRITE setModInstanceMatchingEnabled NOTIFY generalSettingsChanged)
    Q_PROPERTY(int savedWindowWidth READ savedWindowWidth NOTIFY savedWindowSizeChanged)
    Q_PROPERTY(int savedWindowHeight READ savedWindowHeight NOTIFY savedWindowSizeChanged)
    Q_PROPERTY(QString customBgPath READ customBgPath WRITE setCustomBgPath NOTIFY customBgChanged)
    Q_PROPERTY(qreal cropX READ cropX WRITE setCropX NOTIFY customBgChanged)
    Q_PROPERTY(qreal cropY READ cropY WRITE setCropY NOTIFY customBgChanged)
    // 2026-11-13 外观页：背景图缩放倍率（1.0 = 恰好铺满；>1 放大后可在框内拖动取景）
    Q_PROPERTY(qreal bgZoom READ bgZoom WRITE setBgZoom NOTIFY customBgChanged)
    // 配色方案："dark"（黑，默认）/ "light"（白）
    Q_PROPERTY(QString colorScheme READ colorScheme WRITE setColorScheme NOTIFY colorSchemeChanged)
    // 全局动画速度倍率（2026-12-05）：1.0 = 原速，**越大越快**（0.25~3.0）。
    // 真源在这里（QSettings appearance/animSpeed），QML 侧 Theme.animSpeed 只是镜像，
    // 由它再换算成时长（时长 = 基准 ÷ 速度），所以别在别处再乘一遍。
    Q_PROPERTY(qreal animSpeed READ animSpeed WRITE setAnimSpeed NOTIFY animSpeedChanged)
    Q_PROPERTY(int fileDownloadSource READ fileDownloadSource WRITE setFileDownloadSource NOTIFY downloadSettingsChanged)
    Q_PROPERTY(int listDownloadSource READ listDownloadSource WRITE setListDownloadSource NOTIFY downloadSettingsChanged)
    Q_PROPERTY(int maxDownloadThreads READ maxDownloadThreads WRITE setMaxDownloadThreads NOTIFY downloadSettingsChanged)
    /// 并发滑块上界（与引擎同一个常量，避免界面/设置/引擎三处分叉）。
    Q_PROPERTY(int maxDownloadConcurrencyLimit READ maxDownloadConcurrencyLimit CONSTANT)
    Q_PROPERTY(double downloadSpeedLimitMB READ downloadSpeedLimitMB WRITE setDownloadSpeedLimitMB NOTIFY downloadSettingsChanged)
    // 下载完一个资源后是否自动切到「下载进度」页。默认开（= 启动器一直以来的行为）；
    // 关掉后停在当前页，进度照样在跑，用户自己从侧栏进进度页看。
    Q_PROPERTY(bool autoSwitchToProgress READ autoSwitchToProgress WRITE setAutoSwitchToProgress NOTIFY downloadSettingsChanged)
    Q_PROPERTY(int autoLangMode READ autoLangMode WRITE setAutoLangMode NOTIFY autoLangModeChanged)
    // 游戏目录（只读）：设置页「高级」要显示绝对路径
    Q_PROPERTY(QString gameDir READ gameDir NOTIFY gameDirChanged)
    // ── 启动细节（对齐主流启动器的同类选项）──
    Q_PROPERTY(int gcMode READ gcMode WRITE setGcMode NOTIFY launchDetailChanged)
    Q_PROPERTY(int processPriority READ processPriority WRITE setProcessPriority NOTIFY launchDetailChanged)
    Q_PROPERTY(bool fullscreenEnabled READ fullscreenEnabled WRITE setFullscreenEnabled NOTIFY launchDetailChanged)
    Q_PROPERTY(QString autoJoinServer READ autoJoinServer WRITE setAutoJoinServer NOTIFY launchDetailChanged)
    Q_PROPERTY(QString windowTitleOverride READ windowTitleOverride WRITE setWindowTitleOverride NOTIFY launchDetailChanged)
    Q_PROPERTY(QString preLaunchCommand READ preLaunchCommand WRITE setPreLaunchCommand NOTIFY launchDetailChanged)
    Q_PROPERTY(QString postExitCommand READ postExitCommand WRITE setPostExitCommand NOTIFY launchDetailChanged)

public:
    explicit SettingsBackend(QObject* parent = nullptr);

    QString javaPath() const { return m_javaPath; }
    QString javaVersion() const { return m_javaVersion; }
    int javaMajor() const { return m_javaMajor; }
    int minMemoryMB() const { return m_minMemoryMB; }
    int maxMemoryMB() const { return m_maxMemoryMB; }
    bool autoMemoryEnabled() const { return m_autoMemory; }
    QString lastLaunchedVersion() const { return m_lastLaunchedVersion; }
    void setLastLaunchedVersion(const QString& v) {
        m_lastLaunchedVersion = v;
        saveSettings();
    }
    QString lastSelectedVersion() const { return m_lastSelectedVersion; }
    void setLastSelectedVersion(const QString& v) {
        m_lastSelectedVersion = v;
        saveSettings();
    }
    bool isJavaReady() const { return m_javaReady; }

    void setJavaPath(const QString& path);

    // ---- Slots ----
    Q_INVOKABLE QVariantList scanJavaInstallations();
    Q_INVOKABLE bool isJavaScanning() const { return m_javaScanning; }
    Q_INVOKABLE QString autoSelectJava();
    /// 回到「由启动器按版本需求自动挑 Java」：清掉手动指定。
    /// 不能复用 setJavaPath("") —— 它会因为 isFile() 失败而拒绝。
    Q_INVOKABLE void useAutoJava();
    Q_INVOKABLE QString detectJava();         // QML alias
    Q_INVOKABLE QVariantMap getMemoryStatus();
    Q_INVOKABLE void setMinMemory(int mb);
    Q_INVOKABLE void setMaxMemory(int mb);
    Q_INVOKABLE void setAutoMemoryEnabled(bool enabled);

    // Per-version memory override
    Q_INVOKABLE int versionMemoryMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionMemoryMode(const QString& versionId, int mode);
    Q_INVOKABLE int versionMemoryManualMB(const QString& versionId) const;
    Q_INVOKABLE void setVersionMemoryManualMB(const QString& versionId, int mb);

    // ── Per-version Java/launch overrides ──
    Q_INVOKABLE int versionJavaMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionJavaMode(const QString& versionId, int mode);
    Q_INVOKABLE bool setVersionJavaChoice(const QString& versionId, int mode, const QString& path);
    Q_INVOKABLE QString browseVersionJava();
    struct VersionJavaPlan {
        QStringList preferred;
        QString selected;
        QString reason;
        bool followGlobal = false;
        QVariantList choices;
    };
    VersionJavaPlan versionJavaPlan(const QString& versionId, int required) const;
    QString globalJavaForLaunch(int required) const;
    static QString probeVersionJava(const QStringList& paths, int required, QString* failure = nullptr,
                                    const std::atomic_bool* cancelled = nullptr);
    Q_INVOKABLE int versionJvmArgsMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionJvmArgsMode(const QString& versionId, int mode);
    Q_INVOKABLE QString versionJvmArgs(const QString& versionId) const;
    Q_INVOKABLE void setVersionJvmArgs(const QString& versionId, const QString& args);

    Q_INVOKABLE int versionGameArgsMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionGameArgsMode(const QString& versionId, int mode);
    Q_INVOKABLE QString versionGameArgs(const QString& versionId) const;
    Q_INVOKABLE void setVersionGameArgs(const QString& versionId, const QString& args);

    Q_INVOKABLE int versionHighPerfGpuMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionHighPerfGpuMode(const QString& versionId, int mode);
    Q_INVOKABLE bool versionHighPerfGpu(const QString& versionId) const;
    Q_INVOKABLE void setVersionHighPerfGpu(const QString& versionId, bool v);

    // ── 启动细节（版本级覆盖，对齐主流启动器实现 VersionAdvanceGC/VersionServerEnter）──
    Q_INVOKABLE int versionGcMode(const QString& versionId) const;      // 0=跟随全局 1-3=覆盖
    // 进程优先级版本级覆盖：mode 0=跟随全局 1=覆盖（0..2 见 launcher.cpp SetPriorityClass）
    Q_INVOKABLE int versionProcessPriorityMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionProcessPriorityMode(const QString& versionId, int mode);
    Q_INVOKABLE int versionProcessPriority(const QString& versionId) const;
    Q_INVOKABLE void setVersionProcessPriority(const QString& versionId, int v);
    Q_INVOKABLE void setVersionGcMode(const QString& versionId, int mode);
    Q_INVOKABLE QString versionAutoJoinServer(const QString& versionId) const;  // 空=跟随全局
    Q_INVOKABLE void setVersionAutoJoinServer(const QString& versionId, const QString& addr);
    // 全屏/窗口标题/命令：mode 语义同 highPerfGpu（0=跟随全局 1=版本覆盖）
    Q_INVOKABLE int versionFullscreenMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionFullscreenMode(const QString& versionId, int mode);
    Q_INVOKABLE bool versionFullscreen(const QString& versionId) const;
    Q_INVOKABLE void setVersionFullscreen(const QString& versionId, bool v);
    Q_INVOKABLE int versionWindowTitleMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionWindowTitleMode(const QString& versionId, int mode);
    Q_INVOKABLE QString versionWindowTitle(const QString& versionId) const;
    Q_INVOKABLE void setVersionWindowTitle(const QString& versionId, const QString& v);
    Q_INVOKABLE int versionPreLaunchMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionPreLaunchMode(const QString& versionId, int mode);
    Q_INVOKABLE QString versionPreLaunchCommand(const QString& versionId) const;
    Q_INVOKABLE void setVersionPreLaunchCommand(const QString& versionId, const QString& v);
    Q_INVOKABLE int versionPostExitMode(const QString& versionId) const;
    Q_INVOKABLE void setVersionPostExitMode(const QString& versionId, int mode);
    Q_INVOKABLE QString versionPostExitCommand(const QString& versionId) const;
    Q_INVOKABLE void setVersionPostExitCommand(const QString& versionId, const QString& v);

    Q_INVOKABLE QVariantList availableJavaList();
    Q_INVOKABLE void selectJavaByIndex(int index);
    Q_INVOKABLE QVariantList persistedJavaList();
    Q_INVOKABLE QString findJavaForVersion(int requiredMajor, int maxMajor = 0);
    /// 线程安全的「按主版本挑一个 Java」（给 ModLoaderInstaller 这类 worker 线程用）。
    /// 只读一份加锁快照，**不**触发扫描、不发信号（从 worker 线程调 findJavaForVersion
    /// 会启动扫描线程并 emit 信号，那是跨线程未定义行为）。
    QString findJavaForMajorThreadSafe(int requiredMajor, int maxMajor = 0) const;
    // maxMajor>0 时限制在 [requiredMajor, maxMajor] 区间（老版本 Mixin 兼容上限）
    Q_INVOKABLE QString openJavaFileDialog();
    Q_INVOKABLE QString browseJava();          // QML alias

    // ── 多 Java（2026-12-03）──────────────────────────────────────────────
    // 手动添加的「外部 Java」是**一组**路径，不再是覆盖唯一路径：列表里选中/删除，
    // 重启后仍在（QSettings 新键 java/userPaths，既有 java/path、java/list/*、
    // java/removedPaths 语义一律不动，老用户配置照旧能读）。
    /// 校验（文件 / 能读到主版本 / 64 位）→ 同 bin 目录去重 → 加入手动列表并切换过去。
    /// 失败返回 false，原因在 lastJavaError()（同时进日志），绝不静默忽略。
    Q_INVOKABLE bool addJavaPath(const QString& path);
    /// 只从**手动列表**移除（扫描发现的项删不掉，下次扫描还会回来）；若移除的是当前
    /// 正在使用的 Java → 回落到「自动选择」，绝不让 javaPath 指向不存在的文件。
    Q_INVOKABLE bool removeJavaPath(const QString& path);
    /// 按路径选中（QML 用这个而不是下标：列表被扫描刷新后下标可能位移，
    /// 按路径选永远不会选到别的 Java）。返回是否选中成功。
    Q_INVOKABLE bool selectJavaByPath(const QString& path);
    Q_INVOKABLE bool isManualJavaPath(const QString& path) const;
    /// 最近一次 add/remove/select 失败的本地化原因（成功或被取消时为空）
    Q_INVOKABLE QString lastJavaError() const { return m_javaLastError; }
    void setMinecraftDir(const QString& dir);
    Q_INVOKABLE void migrateVersionToIsolated(const QString& versionId);
    Q_INVOKABLE QString getVersionGameDir(const QString& versionId) const;
    Q_INVOKABLE void openGameDir();
    Q_INVOKABLE bool openVersionDir(const QString& versionId);
    Q_INVOKABLE QVariantMap checkVersionDeletion(const QString& versionId) const;
    Q_INVOKABLE QVariantMap deleteVersion(const QString& versionId);
    bool embeddedLoginEnabled() const { return m_embeddedLoginEnabled; }
    Q_INVOKABLE void setEmbeddedLoginEnabled(bool v);
    // MCQMH: 隐藏赞助入口（用户可在设置→关于里自行隐藏/恢复）
    bool sponsorHidden() const { return m_sponsorHidden; }
    Q_INVOKABLE void setSponsorHidden(bool v) {
        if (m_sponsorHidden == v) return;
        m_sponsorHidden = v;
        saveSettings();
        emit generalSettingsChanged();
    }
    // MCQMH: 准备就绪时才显示（启动期设置：只影响下一次启动，运行期改不改都不动当前窗口）
    bool showWhenReady() const { return m_showWhenReady; }
    Q_INVOKABLE void setShowWhenReady(bool v) {
        if (m_showWhenReady == v) return;
        m_showWhenReady = v;
        saveSettings();
        emit generalSettingsChanged();
    }
    // MCQMH: 侧栏收缩（个性化的开关 ↔ 点侧栏品牌图标，双向同步同一个值）
    bool sideFolded() const { return m_sideFolded; }
    Q_INVOKABLE void setSideFolded(bool v) {
        if (m_sideFolded == v) return;
        m_sideFolded = v;
        saveSettings();
        emit generalSettingsChanged();
    }
    bool windowResizeEnabled() const { return m_windowResizeEnabled; }
    Q_INVOKABLE void setWindowResizeEnabled(bool v) {
        if (m_windowResizeEnabled == v) return;
        m_windowResizeEnabled = v;
        saveSettings();
        emit generalSettingsChanged();
    }
    bool modInstanceMatchingEnabled() const { return m_modInstanceMatchingEnabled; }
    Q_INVOKABLE void setModInstanceMatchingEnabled(bool v) {
        if (m_modInstanceMatchingEnabled == v) return;
        m_modInstanceMatchingEnabled = v;
        saveSettings();
        emit generalSettingsChanged();
    }
    int savedWindowWidth() const { return m_savedWindowWidth; }
    int savedWindowHeight() const { return m_savedWindowHeight; }
    Q_INVOKABLE void setSavedWindowSize(int width, int height);
    // MCQMH: 隐藏侧栏「使用指南」入口（用户可在设置→关于里自行隐藏/恢复）
    bool helpHidden() const { return m_helpHidden; }
    Q_INVOKABLE void setHelpHidden(bool v) {
        if (m_helpHidden == v) return;
        m_helpHidden = v;
        saveSettings();
        emit generalSettingsChanged();
    }
    // MCQMH: 收藏功能总开关（预览功能，默认关；开启要走确认弹窗）
    bool favoritesEnabled() const { return m_favoritesEnabled; }
    Q_INVOKABLE void setFavoritesEnabled(bool v) {
        if (m_favoritesEnabled == v) return;
        m_favoritesEnabled = v;
        saveSettings();
        emit generalSettingsChanged();
    }
    int languageIndex() const { return m_languageIndex; }
    Q_INVOKABLE void setLanguageIndex(int idx);
    bool isLanguageChanged() const { return m_languageIndex != m_launchLanguageIndex; }

    // ── 启动细节 getter/setter（全局）──
    int gcMode() const { return m_gcMode; }
    // GC 模式：0=自动 1=分代ZGC 2=仅G1GC 3=不指定（见 launcher.cpp collectGcArgs）
    void setGcMode(int v) { m_gcMode = qBound(0, v, 3); saveSettings(); emit launchDetailChanged(); }
    int processPriority() const { return m_processPriority; }
    // 进程优先级：0=AboveNormal 1=默认 2=BelowNormal（见 launcher.cpp setProcessPriority）
    void setProcessPriority(int v) { m_processPriority = qBound(0, v, 2); saveSettings(); emit launchDetailChanged(); }
    bool fullscreenEnabled() const { return m_fullscreenEnabled; }
    void setFullscreenEnabled(bool v) { m_fullscreenEnabled = v; saveSettings(); emit launchDetailChanged(); }
    QString autoJoinServer() const { return m_autoJoinServer; }
    // 实现见 cpp：只接受 host[:port]，拒绝会污染 --server 后续参数的内容
    void setAutoJoinServer(const QString& v);
    QString windowTitleOverride() const { return m_windowTitleOverride; }
    void setWindowTitleOverride(const QString& v) { m_windowTitleOverride = v; saveSettings(); emit launchDetailChanged(); }
    QString preLaunchCommand() const { return m_preLaunchCommand; }
    void setPreLaunchCommand(const QString& v) { m_preLaunchCommand = v; saveSettings(); emit launchDetailChanged(); }
    QString postExitCommand() const { return m_postExitCommand; }
    void setPostExitCommand(const QString& v) { m_postExitCommand = v; saveSettings(); emit launchDetailChanged(); }

    // Custom background
    QString customBgPath() const { return activeBgPath(); }
    // 兼容旧接口：把某个本地路径直接当成「一张新导入的图」加进图库并激活
    void setCustomBgPath(const QString& path) { importBgFile(path); }
    qreal cropX() const { return activeBg().cropX; }
    void setCropX(qreal v) { setActiveView(activeBg().zoom, qBound(0.0, v, 1.0), activeBg().cropY); }
    Q_INVOKABLE void updateCrop(qreal x, qreal y) {
        setActiveView(activeBg().zoom, qBound(0.0, x, 1.0), qBound(0.0, y, 1.0));
    }
    qreal cropY() const { return activeBg().cropY; }
    void setCropY(qreal v) { setActiveView(activeBg().zoom, activeBg().cropX, qBound(0.0, v, 1.0)); }

    // ── 启动页背景（外观页）──────────────────────────────────
    qreal bgZoom() const { return activeBg().zoom; }
    void setBgZoom(qreal v) { setActiveView(qBound(1.0, v, 4.0), activeBg().cropX, activeBg().cropY); }

    // ── 背景图库 ────────────────────────────────────────────
    // 每张图（内置 / 每张导入的）各自保存 path + zoom + cropX + cropY。
    // 切换只是改 active，谁也不清空谁 —— 「切回默认后再切回来」图和取景都还在。
    struct BgImage {
        QString id;      // 内置用固定 id；导入的用 "u:<sha1>"
        QString name;    // 展示名（导入的是文件名）
        QString path;    // 本地绝对路径；内置为空（走 qrc）
        QString source;  // 可直接喂给 Image 的 URL（qrc:/ 或 file:///）
        bool builtin = false;
        qreal zoom = 1.0;
        qreal cropX = 0.5;
        qreal cropY = 0.5;
    };
    /// 图库列表（内置在前，导入的按加入顺序）；每项带 active 标记
    Q_INVOKABLE QVariantList bgPresets() const;
    /// 切换当前使用的图（未知 id → 回落到默认极光）
    Q_INVOKABLE void applyBgPreset(const QString& presetId);
    /// 选择本地图片：复制进数据目录、追加到图库并激活；返回是否成功
    Q_INVOKABLE bool chooseBgImage();
    /// 恢复默认背景（= 切回内置极光，**不删任何已导入的图**）
    Q_INVOKABLE void restoreDefaultBg();
    /// 只把当前图的取景复位（缩放 1.0、居中），不换图
    Q_INVOKABLE void resetBgView();
    /// 从图库移除一张导入的图（删数据目录副本）；内置图不可删
    Q_INVOKABLE void removeBgImage(const QString& id);
    /// 导入一张本地图片进图库并激活；返回新条目 id（空 = 失败）。
    /// 会复制到 setBgStorageDir() 指定的目录，原图后续被移动/删除都不影响。
    QString importBgFile(const QString& path);
    /// 指定导入图片的存放目录（由 ShadowBackend 注入 dataDir/custom_bg）
    void setBgStorageDir(const QString& dir) { m_bgStorageDir = dir; }
    /// 当前图的本地路径（内置返回空）
    QString activeBgPath() const { return activeBg().path; }
    /// 当前图的显示 URL（内置返回 qrc，导入返回 file:///）
    QString activeBgSource() const { return activeBg().source; }

    // ── 配色方案 ─────────────────────────────────────────────
    QString colorScheme() const { return m_colorScheme; }
    void setColorScheme(const QString& scheme);

    // ── 全局动画速度 ─────────────────────────────────────────
    // 速度倍率：1.0 = 原速，越大越快。夹紧在 [0.25, 3.0]：
    //   0 会让时长变成无穷大（循环动效直接卡住），所以「完全停掉」不作为一档；
    //   下限 0.25 = 最慢 4 倍时长，上限 3.0 = 最快 1/3 时长。
    qreal animSpeed() const { return m_animSpeed; }
    void setAnimSpeed(qreal speed);

    // ── Auto-language mode ──
    int autoLangMode() const { return m_autoLangMode; }
    // Returns combo box index for QML (mode → idx mapping: 0→2, 1→0, 2→1)
    int autoLangModeComboIndex() const;
    Q_INVOKABLE void setAutoLangMode(int mode);
    // Window resolution

    // Download settings
    int fileDownloadSource() const { return m_fileDownloadSource; }
    // DownloadSourcePolicy：0=镜像优先 1=官方优先 2=自动切换（utils/types.h）
    void setFileDownloadSource(int v) { m_fileDownloadSource = qBound(0, v, 2); saveSettings(); emit downloadSettingsChanged(); }
    int listDownloadSource() const { return m_listDownloadSource; }
    void setListDownloadSource(int v) { m_listDownloadSource = qBound(0, v, 2); saveSettings(); emit downloadSettingsChanged(); }
    int maxDownloadThreads() const { return m_maxDownloadThreads; }
    /// 下载并发上界由 utils/types.h 的 kMaxDownloadConcurrency 统一给出。
    int maxDownloadConcurrencyLimit() const { return kMaxDownloadConcurrency; }
    /// 读注册表、迁移默认值、QML 滑块上界、VersionDownloader 引擎全部用同一个常量，
    /// 避免再出现「界面显示 192/256、引擎实际 24」的分叉。
    void setMaxDownloadThreads(int v) { m_maxDownloadThreads = qBound(1, v, kMaxDownloadConcurrency); saveSettings(); emit downloadSettingsChanged(); }
    double downloadSpeedLimitMB() const { return m_downloadSpeedLimitMB; }
    // 限速：<=0 一律表示不限速（-1）。
    // 旧实现用 v<0，导致 UI 拖到 0 想表示"不限速"时被夹成 0.1MB/s（几乎断网）。
    void setDownloadSpeedLimitMB(double v) { m_downloadSpeedLimitMB = (v <= 0) ? -1.0 : qBound(0.1, v, 20.0); saveSettings(); emit downloadSettingsChanged(); }
    bool autoSwitchToProgress() const { return m_autoSwitchToProgress; }
    void setAutoSwitchToProgress(bool v) {
        if (m_autoSwitchToProgress == v) return;
        m_autoSwitchToProgress = v;
        saveSettings();
        emit downloadSettingsChanged();
    }
    void setIsolationGameDir(const QString& dir);
    VersionIsolation* isolation() const { return m_isolation; }
    QString gameDir() const { return m_gameDir; }
    // 只读游戏目录绝对路径。当前消费方是版本管理页（backend.gameDir，VersionPage.qml:176），
    // 设置页并没有任何分区显示它 —— 先前这条注释说「设置页要显示」是错的，别照着接 UI。


signals:
    void javaPathChanged();
    void versionJavaChanged(const QString& versionId);
    /// 一次 Java 扫描完整结束（刷新按钮/自动检测完成后弹 toast）
    void javaScanFinished();
    void javaReadyChanged();
    void memorySettingsChanged();
    void generalSettingsChanged();
    void savedWindowSizeChanged();
    void gameDirChanged();
    void embeddedLoginChanged();

    void languageChanged();
    void customBgChanged();
    // 图库**结构**变化（导入 / 删除 / 切换当前图）。
    // 与 customBgChanged 分开：后者连「拖动取景」都会发，一次拖动就有上百次；
    // 外观页收到 customBgChanged 会重建整排缩略图 delegate，用它重建会卡死。
    void bgLibraryChanged();
    void colorSchemeChanged();
    /// 全局动画速度倍率变更（appearance/animSpeed）
    void animSpeedChanged();
    void downloadSettingsChanged();
    void autoLangModeChanged();
    /// 启动细节设置变更（GC/优先级/全屏/自动进服/窗口标题/pre-post 命令）
    void launchDetailChanged();
    void windowSettingsChanged();
    void logMessage(const QString& msg);

private:
    struct JavaInfo {
        QString path;
        QString version;
        int major = 0;
    };

    void loadSettings();
    void saveSettings();
    void doAutoDetect();
    const QVector<JavaInfo>& cachedJavaList();
    void loadJavaList();
    void saveJavaList(const QVector<JavaInfo>& list);
    bool isPathInCandidateDir(const QString& binDir) const;
    /// 在给定列表里按主版本挑一个 Java 的下标（-1 = 无）。匹配规则唯一实现。
    static int pickJavaIndex(const QVector<JavaInfo>& list, int requiredMajor, int maxMajor);

    // ── 多 Java：合并来源 + 下标一致性 ──
    /// 扫描列表（m_scannedJavaList）与手动列表（m_javaUserPaths）合并成 m_cachedJavaList。
    /// **唯一**的排序/去重入口：availableJavaList()、selectJavaByIndex()、
    /// findJavaForVersion() 全部读 m_cachedJavaList，所以下标永远同序。
    void rebuildJavaList();
    /// 手动列表持久化（新键 java/userPaths，JSON 数组：path/version/major）
    void loadJavaUserPaths();
    void saveJavaUserPaths();
    /// 被用户从列表里移除的 bin 目录（既有键 java/removedPaths）：findAllJava 会过滤掉。
    /// 不写入的话，「删掉一条同时也能被扫描发现的 JDK」会在下一次扫描后原地复活。
    void saveJavaRemovedPaths();
    /// 路径归一化：绝对路径 + cleanPath + 统一小写比较用的 key（保留原始大小写用于显示）
    static QString javaPathKey(const QString& path);
    QString versionJavaSettingsGroup(const QString& versionId) const;
    /// 把一条已校验过的 JavaInfo 记进手动列表（同 bin 目录去重，不落盘、不重建列表）
    void addJavaPathInternal(const JavaInfo& info);
    void setJavaLastError(const QString& err);
    /// 当前 m_javaPath 是否仍可用；不可用则回落到「自动选择」（不钉任何一个具体 Java）
    void ensureJavaPathValid();

    QVector<JavaInfo> findAllJava();
    /// 读 java -version 拿主版本。reason 非空时写入**本地化**的失败原因
    /// （文件不在 / 不是 64 位 / 进程起不来 / 输出解析不到），供界面说明为什么拒绝。
    static JavaInfo getJavaInfo(const QString& exePath, QString* reason = nullptr,
                                const std::atomic_bool* cancelled = nullptr);
    static int parseMajorVersion(const QString& versionStr);
    bool tryAddJavaResult(const QString& exePath, QSet<QString>& seenBinDirs,
                          QVector<JavaInfo>& out);
    QString findJavaInDir(const QString& dirPath);
    void findJavaRecursive(const QString& dirPath, int maxDepth, int currentDepth,
                           QSet<QString>& seenBinDirs,
                           QVector<JavaInfo>& results);
    bool isJavaSpecialPath(const QString& binDir) const;

    QString m_javaPath;
    QString m_javaVersion;
    int m_javaMajor = 0;
    int m_minMemoryMB = 512;
    int m_maxMemoryMB = 2048;
    bool m_autoMemory = true;
    QString m_lastLaunchedVersion;
    QString m_lastSelectedVersion;
    bool m_javaReady = false;
    QString m_gameDir;
    bool m_embeddedLoginEnabled = false;
    // MCQMH: 隐藏赞助入口
    bool m_sponsorHidden = false;
    // MCQMH: 隐藏侧栏「使用指南」入口
    bool m_helpHidden = false;
    // MCQMH: 收藏总开关（预览功能，默认关）
    bool m_favoritesEnabled = false;
    // MCQMH: 准备就绪时才显示（启动时不弹 Logo 封面窗）
    bool m_showWhenReady = false;
    // MCQMH: 侧栏是否收成图标轨道
    bool m_sideFolded = false;
    bool m_windowResizeEnabled = false;
    bool m_modInstanceMatchingEnabled = true;
    int m_savedWindowWidth = 0;
    int m_savedWindowHeight = 0;

    int m_languageIndex = 0;
    int m_launchLanguageIndex = 0;
    VersionIsolation* m_isolation = nullptr;

    // Custom background
    QVector<BgImage> m_bgImages;      // 图库（第 0 项永远是内置默认图）
    QString m_activeBgId;             // 当前使用哪一项
    QString m_bgStorageDir;           // 导入图的存放目录（空 = 相对 exe 的 data/custom_bg）

    // ── 图库内部 ──
    void ensureBgLibrary();                       // 首次访问时初始化 + 迁移旧 customBg/path
    int indexOfBg(const QString& id) const;
    BgImage activeBg() const;                     // 空图库时返回内置默认值（不会崩）
    void setActiveView(qreal zoom, qreal cx, qreal cy);
    void saveBgLibrary();
    void saveBgLibraryTo(QSettings& s);
    QString m_colorScheme = QStringLiteral("dark");
    // 全局动画速度倍率（1.0 = 设计值）。越界值在 load/set 两处都夹紧。
    qreal m_animSpeed = 1.0;

    // Download settings
    // 全局源策略默认 PreferOfficial(1)——仅影响 MC 下载；加载器下载源独立
    // 于 version_backend / mod_loader_installer（默认镜像优先，2026-08-15）
    int m_fileDownloadSource = 1;      // 0=PreferMirror, 1=PreferOfficial, 2=AutoSwitch
    int m_listDownloadSource = 1;
    int m_maxDownloadThreads = defaultDownloadConcurrency();
    double m_downloadSpeedLimitMB = -1; // -1 = unlimited
    // 下载资源后自动切到进度页（默认开 = 既有行为）
    bool m_autoSwitchToProgress = true;

    int m_autoLangMode = 1;  // 0=off, 1=system locale, 2=IP region
    int m_windowWidth = 854;
    int m_windowHeight = 480;

    // ── 启动细节（低垂果实批，2026-08-08）──
    int m_gcMode = 0;                 // 0=自动 1=分代ZGC优先 2=仅G1GC 3=不指定
    int m_processPriority = 1;        // 0=高 1=中 2=低（主流启动器 LaunchArgumentPriority）
    bool m_fullscreenEnabled = false; // --fullscreen
    QString m_autoJoinServer;         // 自动进服 host[:port]
    QString m_windowTitleOverride;    // 游戏窗口标题覆盖
    QString m_preLaunchCommand;       // 启动前命令
    QString m_postExitCommand;        // 退出后命令

    // Cache for Java scan results (expensive operation)
    QVector<JavaInfo> m_cachedJavaList;      // 扫描 + 手动 合并后的**唯一**列表（UI 与匹配器都读它）
    QVector<JavaInfo> m_scannedJavaList;     // 扫描发现的部分（与手动项分开存，重建时用）
    // 手动添加的外部 Java（用户添加顺序，重启后保留）。带 version/major 是**故意的**：
    // 启动时直接读回已知信息，不要为每条手动路径再起一次 `java -version`
    // （每条 100~300ms，坏路径还要等 10s 超时，会把启动卡住）。
    QVector<JavaInfo> m_javaUserPaths;
    // findJavaForMajorThreadSafe() 的只读快照：worker 线程（加载器安装）不能用
    // m_cachedJavaList —— 主线程扫描完成时会整块替换它，读写并发就是数据竞争。
    mutable QMutex m_javaListMutex;
    QString m_javaLastError;                 // 最近一次 Java 操作失败原因（给 QML 弹 toast）
    // 「自动选择」是一条独立路线：javaPath 为空 = 启动时按版本需求匹配。
    // 不能只靠 javaPath.isEmpty() 推导 —— 扫描完成后旧的兜底逻辑会 autoSelectJava()
    // 把用户刚选的「自动」又钉成某个具体路径，重启/重扫后自动匹配就丢了。
    bool m_javaAutoMode = false;
    bool m_javaCacheValid = false;
    bool m_javaScanning = false;
    QSet<QString> m_javaRemovedPaths;
};

} // namespace ShadowLauncher
