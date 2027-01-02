// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#include "settings_backend.h"
#include "../core/region_utils.h"
#include "../utils/types.h"
#include "../core/version_isolation.h"
#include "../core/version_java.h"
#include "../utils/logger.h"

#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QFileDialog>
#include <QFileInfo>
#include <QHash>
#include <QImageReader>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QUrl>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThread>
#include <future>
#include <mutex>
#include <functional>
#include <algorithm>
#include <climits>

#ifdef Q_OS_WIN
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace ShadowLauncher {

// ── 功能开关 ──────────────────────────────────────────────
// 白色配色方案暂时下线（2026-11-13 影：切过去发现大量不适配，先把入口收掉）。
// 恢复时改 true，并把 SetAppearancePane 里配色方案的 model 加回白色一项 —— 两处一起开。
static constexpr bool kEnableLightScheme = false;

// ============================================================
// Constants
// ============================================================

static const char* COMMON_JAVA_DIRS[] = {
    // Standard JDK install paths
    "C:\\Program Files\\Java",
    "C:\\Program Files\\Eclipse Adoptium",
    "C:\\Program Files\\Microsoft",
    "C:\\Program Files\\Eclipse Foundation",
    "C:\\Program Files\\Amazon Corretto",
    "C:\\Program Files\\Azul",
    "C:\\Program Files\\Zulu",
    "C:\\Program Files\\BellSoft",
    "C:\\Program Files\\GraalVM",
    "C:\\Program Files\\Semeru",
    "C:\\Program Files\\Liberica",
    "C:\\Program Files (x86)\\Java",
    "C:\\Program Files (x86)\\Eclipse Adoptium",
    "C:\\Program Files (x86)\\Microsoft",

    // Chocolatey
    "C:\\ProgramData\\chocolatey\\lib",

    // Launcher runtimes — Microsoft
    "C:\\Program Files (x86)\\Minecraft Launcher\\runtime",
    "C:\\Program Files (x86)\\Minecraft\\runtime",
    "C:\\XboxGames\\Minecraft Launcher\\Content\\runtime",
    "%LOCALAPPDATA%\\Packages\\Microsoft.4297127D64EC6_8wekyb3d8bbwe\\LocalCache\\Local\\runtime",

    // Launcher runtimes — other
    "%APPDATA%\\.hmcl\\java",
    "%APPDATA%\\.minecraft\\runtime",
    "%APPDATA%\\ATLauncher\\runtimes\\minecraft",
    "%APPDATA%\\ModrinthApp\\meta\\java_versions",
    "%APPDATA%\\PrismLauncher\\java",
    "%APPDATA%\\.ftba\\bin\\runtime",
    "%USERPROFILE%\\curseforge\\minecraft\\Install\\runtime",
    "%USERPROFILE%\\Documents\\Curse\\Minecraft\\Install\\runtime",

    // Development JDKs
    "%USERPROFILE%\\.jdks",
    "%USERPROFILE%\\.sdkman\\candidates\\java",

    // Package managers
    "%USERPROFILE%\\scoop\\apps",
    "%LOCALAPPDATA%\\Programs",
};

// ============================================================
// Constructor
// ============================================================

SettingsBackend::SettingsBackend(QObject* parent)
    : QObject(parent)
    , m_minMemoryMB(512)
    , m_maxMemoryMB(2048)
    
{
    // Create VersionIsolation (game dir set later)
    m_isolation = new VersionIsolation(this);

    // Game dir is set later by ShadowBackend via setMinecraftDir()
    
    // Load persisted settings
    loadSettings();

    // Auto-detect Java asynchronously (defer to event loop)
    // This avoids blocking the UI during startup
    QTimer::singleShot(100, this, &SettingsBackend::doAutoDetect);
}

namespace {

// versionId 会被直接拼进 QSettings 键（"versionLaunch/<id>/..."）和文件系统路径
// （"<gameDir>/versions/<id>"）。只允许单段目录名：拒绝空、"." / ".."、路径分隔符。
// 少了这个校验，deleteVersion("..") 会递归删掉整个 gameDir（owner 2026-11-10 审计 F2）。
bool isSafeVersionId(const QString& id)
{
    if (id.isEmpty()) return false;
    if (id == QLatin1String(".") || id == QLatin1String("..")) return false;
    if (id.contains(QLatin1Char('/')) || id.contains(QLatin1Char('\\'))) return false;
    if (id.contains(QLatin1String(".."))) return false;
    return true;
}

// 自动进服地址最终作为 "--server <addr>" 传给游戏。
// 只接受 host / host:port：拒绝空格、引号、"--" 等，
// 否则 "srv --username someone" 这类内容可以给游戏塞额外参数（审计 F8）。
bool isSafeServerAddress(const QString& v)
{
    if (v.isEmpty()) return false;
    static const QRegularExpression re(QStringLiteral("^[A-Za-z0-9._:\\-]{1,255}$"));
    return re.match(v).hasMatch();
}

} // namespace

// ============================================================
// Settings persistence (QSettings)
// ============================================================

void SettingsBackend::loadSettings()
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());

    m_javaPath = s.value(QStringLiteral("java/path"), QString()).toString();
    m_javaVersion = s.value(QStringLiteral("java/version"), QString()).toString();
    m_javaMajor = s.value(QStringLiteral("java/major"), 0).toInt();
    m_javaReady = (m_javaMajor > 0);
    // 「自动选择」= 启动时按版本需求匹配（javaPath 为空）。新键 java/autoMode 只**新增**，
    // 老配置没有这个键 → 沿用旧语义：有 java/path 就是手动选中，没有就是自动。
    // 路径为空 ⇒ 必然是自动模式（不依赖新键；这样老配置与新配置的语义统一，
    // 也不会留下「autoMode=false 但 javaPath 空」这种自相矛盾的组合）。
    m_javaAutoMode = m_javaPath.isEmpty()
            ? true
            : s.value(QStringLiteral("java/autoMode"), false).toBool();
    if (m_javaAutoMode) {
        // 自动模式下路径必须是空的，否则 shadow_backend 的匹配器会优先用手动 Java，
        // 每个版本就再也匹配不到各自需要的 Java 了。
        m_javaPath.clear();
        m_javaVersion.clear();
        m_javaMajor = 0;
        m_javaReady = false;
    }
    // 手动添加的外部 Java（新键 java/userPaths，JSON 数组，保持用户添加顺序）
    loadJavaUserPaths();

    // 边界校验：QSettings 里的值可能来自旧版本、损坏数据或外部写入，
    // 不能假设它们经过 setter。这里统一夹一次，保证内存态永远合法
    // （否则 minMB=-5 会被读成 4294967291，min>max，启动参数直接非法）。
    m_minMemoryMB = qBound(256, s.value(QStringLiteral("memory/minMB"), 512).toInt(), 32768);
    m_maxMemoryMB = qBound(m_minMemoryMB, s.value(QStringLiteral("memory/maxMB"), 2048).toInt(), 32768);
    m_autoMemory = s.value(QStringLiteral("memory/autoMemory"), true).toBool();
    m_embeddedLoginEnabled = s.value(QStringLiteral("general/embeddedLogin"), false).toBool();
    // MCQMH: 隐藏赞助入口
    m_sponsorHidden = s.value(QStringLiteral("general/sponsorHidden"), false).toBool();
    // MCQMH: 隐藏侧栏「使用指南」入口
    m_helpHidden = s.value(QStringLiteral("general/helpHidden"), false).toBool();
    // MCQMH: 收藏总开关（默认关，等于"预览功能未启用"）
    m_favoritesEnabled = s.value(QStringLiteral("general/favoritesEnabled"), false).toBool();
    // MCQMH: 准备就绪时才显示
    m_showWhenReady = s.value(QStringLiteral("general/showWhenReady"), false).toBool();
    // MCQMH: 侧栏收缩
    m_sideFolded = s.value(QStringLiteral("general/sideFolded"), false).toBool();
    m_windowResizeEnabled = s.value(QStringLiteral("general/windowResizeEnabled"), false).toBool();
    m_modInstanceMatchingEnabled = s.value(QStringLiteral("general/modInstanceMatchingEnabled"), true).toBool();
    m_savedWindowWidth = s.value(QStringLiteral("general/windowWidth"), 0).toInt();
    m_savedWindowHeight = s.value(QStringLiteral("general/windowHeight"), 0).toInt();
    // 0=简体 1=繁体(港澳) 2=繁体(台湾) 3=English；这四项都有词条。
    // 越界值一律夹进 0..3（负数→0、超大→3），否则 UI 下拉与后端语义会错位。
    // 注：main_release.cpp:514 读同一个键时也夹 0..3，两处必须一致。
    m_languageIndex = qBound(0, s.value(QStringLiteral("general/languageIndex"), 0).toInt(), 3);
    m_launchLanguageIndex = m_languageIndex;  // snapshot for restart detection
    m_lastLaunchedVersion = s.value(QStringLiteral("general/lastVersion"), QString()).toString();
    m_lastSelectedVersion = s.value(QStringLiteral("general/lastSelectedVersion"), QString()).toString();

    // ── 背景图库 ──
    // 结构变了：以前是「一个路径 + 一套取景」，切回默认就把路径清了（图就丢了）。
    // 现在是图库：每张图各自带 path + zoom/cropX/cropY，切换只改 active。
    m_bgImages.clear();
    m_activeBgId.clear();
    {
        const QByteArray raw = s.value(QStringLiteral("customBg/library")).toString().toUtf8();
        if (!raw.isEmpty()) {
            const QJsonDocument doc = QJsonDocument::fromJson(raw);
            for (const QJsonValue& v : doc.array()) {
                const QJsonObject o = v.toObject();
                BgImage img;
                img.id      = o.value(QStringLiteral("id")).toString();
                img.name    = o.value(QStringLiteral("name")).toString();
                img.path    = o.value(QStringLiteral("path")).toString();
                img.builtin = o.value(QStringLiteral("builtin")).toBool();
                img.zoom    = qBound(1.0, o.value(QStringLiteral("zoom")).toDouble(1.0), 4.0);
                img.cropX   = qBound(0.0, o.value(QStringLiteral("cropX")).toDouble(0.5), 1.0);
                img.cropY   = qBound(0.0, o.value(QStringLiteral("cropY")).toDouble(0.5), 1.0);
                if (img.id.isEmpty()) continue;
                img.source = img.builtin
                        ? QStringLiteral("qrc:/ui/stage-aurora.jpg")
                        : QUrl::fromLocalFile(img.path).toString();
                // 文件已不在（用户手动删了数据目录）就跳过，别留一条裂图
                if (!img.builtin && !QFile::exists(img.path)) continue;
                m_bgImages.append(img);
            }
        }
        m_activeBgId = s.value(QStringLiteral("customBg/active"), QString()).toString();

        // 旧版本迁移：customBg/path 还是唯一真源时留下的值 → 变成图库里的一张。
        // id 必须用**文件内容**的 sha1（与 importBgFile 同一套规则），否则同一个文件会以
        // 「按路径算的 id」和「按内容算的 id」各存一份，图库里凭空多出一张重复图。
        // 迁完就把旧 key 清掉，避免每次启动都重算一遍 sha1。
        const QString legacyPath = s.value(QStringLiteral("customBg/path"), QString()).toString();
        if (!legacyPath.isEmpty()) {
            s.remove(QStringLiteral("customBg/path"));
            s.remove(QStringLiteral("customBg/cropX"));
            s.remove(QStringLiteral("customBg/cropY"));
            s.remove(QStringLiteral("customBg/zoom"));
        }
        if (!legacyPath.isEmpty() && QFile::exists(legacyPath)) {
            QByteArray legacyDigest;
            {
                QFile lf(legacyPath);
                if (lf.open(QIODevice::ReadOnly)) {
                    QCryptographicHash h(QCryptographicHash::Sha1);
                    h.addData(&lf);
                    legacyDigest = h.result();
                }
            }
            BgImage img;
            img.id      = QStringLiteral("u:") + QString::fromLatin1(legacyDigest.toHex());
            img.name    = QFileInfo(legacyPath).fileName();
            img.path    = legacyPath;
            img.source  = QUrl::fromLocalFile(legacyPath).toString();
            img.zoom    = qBound(1.0, s.value(QStringLiteral("customBg/zoom"), 1.0).toDouble(), 4.0);
            img.cropX   = qBound(0.0, s.value(QStringLiteral("customBg/cropX"), 0.5).toDouble(), 1.0);
            img.cropY   = qBound(0.0, s.value(QStringLiteral("customBg/cropY"), 0.5).toDouble(), 1.0);
            const int dup = indexOfBg(img.id);
            if (dup < 0) m_bgImages.append(img);
            if (m_activeBgId.isEmpty()) m_activeBgId = img.id;
        }
    }
    ensureBgLibrary();
    m_colorScheme = s.value(QStringLiteral("appearance/scheme"), QStringLiteral("dark")).toString();
    if (m_colorScheme != QStringLiteral("light")) m_colorScheme = QStringLiteral("dark");
    // 白色方案暂时下线（影：切过去发现大量不适配）。旧配置里如果是 light，这里直接归一到 dark，
    // 否则界面会停在白色但设置页只剩黑色卡，看起来像坏了。
    if (!kEnableLightScheme) m_colorScheme = QStringLiteral("dark");
    // 全局动画速度倍率：老版本没有这个键 → 1.0（= 一直以来的动效节奏）。
    // 外部写入/损坏数据也要过一遍夹紧，否则 0 会让循环动效静止、负数会被 Qt 当成默认时长。
    m_animSpeed = qBound(0.25, s.value(QStringLiteral("appearance/animSpeed"), 1.0).toDouble(), 3.0);

    // Auto-language mode
    m_autoLangMode = qBound(0, s.value(QStringLiteral("general/autoLangMode"), 1).toInt(), 2);
    qCInfo(logApp) << QStringLiteral("[autoLang] loaded mode=%1 from QSettings").arg(m_autoLangMode);

    // ── 启动细节（低垂果实批，2026-08-08）──
    m_gcMode = qBound(0, s.value(QStringLiteral("launch/gcMode"), 0).toInt(), 3);
    m_processPriority = qBound(0, s.value(QStringLiteral("launch/processPriority"), 1).toInt(), 2);
    m_fullscreenEnabled = s.value(QStringLiteral("launch/fullscreen"), false).toBool();
    {
        // 历史值/外部写入的地址也要过一遍校验，非法则丢弃（返回空 = 不自动进服）
        const QString join = s.value(QStringLiteral("launch/autoJoinServer"), QString()).toString().trimmed();
        m_autoJoinServer = isSafeServerAddress(join) ? join : QString();
    }
    m_windowTitleOverride = s.value(QStringLiteral("launch/windowTitle"), QString()).toString();
    m_preLaunchCommand = s.value(QStringLiteral("launch/preLaunchCommand"), QString()).toString();
    m_postExitCommand = s.value(QStringLiteral("launch/postExitCommand"), QString()).toString();

    // Download settings
    // 注：全局源策略默认 PreferOfficial(1)——仅影响 MC 下载（夸父/山海经）。
    // 加载器（Forge/NeoForge/Fabric/OptiFine）的下载源在 version_backend /
    // mod_loader_installer 内独立处理（2026-08-15：加载器默认镜像优先，
    // 与全局 fileSource 解耦，避免影响 MC 下载）。
    // 2026-11-18（二次修正）：默认 AutoSwitch(2) = 官方优先 + 镜像兜底。
    // 早上那版让国内「自动」走镜像，是用单发 curl 数据定的；完整量测（5173 文件）
    // 推翻它：镜像优先 105.7s vs 官方优先 16.7s，镜像慢 6 倍。
    m_fileDownloadSource = qBound(0, s.value(QStringLiteral("download/fileSource"), 2).toInt(), 2);
    m_listDownloadSource = qBound(0, s.value(QStringLiteral("download/listSource"), 2).toInt(), 2);
    // 并发上界与引擎一致：都读 utils/types.h 的 kMaxDownloadConcurrency（256）。
    // 历史值先夹进合法范围，再做一次「旧 24 硬上限」迁移（见下方 concurrencyUnclampV1）。
    m_maxDownloadThreads = qBound(1, s.value(QStringLiteral("download/threadLimit"), defaultDownloadConcurrency()).toInt(),
                                  kMaxDownloadConcurrency);
    // 下载资源后是否自动跳到进度页：默认开（不写这个键的老配置仍走原行为）
    m_autoSwitchToProgress = s.value(QStringLiteral("download/autoSwitchToProgress"), true).toBool();

    // ── 一次性迁移（regionPolicyV1）──
    // 老版本把「官方优先(1)」写死成默认并存进了注册表，也把线程数写死成 16。
    // 这两条在国内都是明显吃亏的选择。这里只迁移**一次**（写了标记就不再动），
    // 用户之后手动改设置也不会被覆盖。
    //   源：1(官方优先) → 2(自动：官方优先 + 镜像兜底)
    //   线程：16(旧默认) → 核数×4（≤64）
    if (!s.value(QStringLiteral("download/regionPolicyV1"), false).toBool()) {
        const bool cn = RegionUtils::isChinaRegion();
        bool changed = false;
        if (m_fileDownloadSource == 1) { m_fileDownloadSource = 2; changed = true; }
        // 16 = 更早默认，64 = 2026-11-18 上午那版默认，24 = 旧版 24 硬上限的默认/顶格值。
        // 都迁到当前自动推荐并发；原本就是 32/128/192 等用户保存值保持不变。
        if (m_maxDownloadThreads == 16 || m_maxDownloadThreads == 24 || m_maxDownloadThreads == 64) {
            m_maxDownloadThreads = defaultDownloadConcurrency(); changed = true;
        }
        s.setValue(QStringLiteral("download/fileSource"), m_fileDownloadSource);
        s.setValue(QStringLiteral("download/threadLimit"), m_maxDownloadThreads);
        s.setValue(QStringLiteral("download/regionPolicyV1"), true);
        if (changed) {
            qCInfo(logApp) << QStringLiteral("[设置] 首次按区域调优下载策略 区域=%1 源策略=%2 并发=%3")
                .arg(cn ? QStringLiteral("中国") : QStringLiteral("其他"))
                .arg(m_fileDownloadSource).arg(m_maxDownloadThreads);
        }
    }
    // ── 一次性标记 v2（2026-11-18 下午，已改为「不再覆盖用户选择」）──
    // 原版在这里把 64 → 新默认、0(镜像优先) → 2(自动)，实际把影手动选的「镜像优先」改掉了。
    // 影的原话：覆盖配置用于测试没问题，但**不该悄悄改用户存的设置**。
    // 所以现在这段只写标记 + 记一行日志，一个值都不动。
    // 需要纠正的值只在「新装」（上面 default 生效）时纠正，老装一律尊重注册表。
    if (!s.value(QStringLiteral("download/regionPolicyV2"), false).toBool()) {
        s.setValue(QStringLiteral("download/regionPolicyV2"), true);
        qCInfo(logApp) << QStringLiteral("[设置] 下载策略沿用用户保存值 源策略=%1 并发=%2（v2 标记已写，不再覆盖）")
            .arg(m_fileDownloadSource).arg(m_maxDownloadThreads);
    }
    // ── 一次性迁移：解除 24 并发硬上限 ──
    // v2.0.0/v2.0.1 把设置、引擎、滑块统一夹到 24，冷装几千个资源文件被卡成 58~77 秒。
    // 只迁移「恰好是旧硬上限 24」的值（旧默认与旧滑块顶格都落在这里），
    // 用户主动选过的 1..23 保留不动；新版本记住迁移标记，之后用户再调低也不会被覆盖。
    if (!s.value(QStringLiteral("download/concurrencyUnclampV1"), false).toBool()) {
        bool changed = false;
        if (m_maxDownloadThreads == 24) {
            m_maxDownloadThreads = defaultDownloadConcurrency();
            changed = true;
        }
        s.setValue(QStringLiteral("download/threadLimit"), m_maxDownloadThreads);
        s.setValue(QStringLiteral("download/concurrencyUnclampV1"), true);
        if (changed) {
            qCInfo(logApp) << QStringLiteral("[设置] 并发上限解除：旧值 24 → %1").arg(m_maxDownloadThreads);
        }
    }
    {
        const double lim = s.value(QStringLiteral("download/speedLimitMB"), -1.0).toDouble();
        m_downloadSpeedLimitMB = (lim <= 0.0) ? -1.0 : qBound(0.1, lim, 20.0);
    }
}

void SettingsBackend::saveSettings()
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());

    s.setValue(QStringLiteral("java/path"), m_javaPath);
    s.setValue(QStringLiteral("java/version"), m_javaVersion);
    s.setValue(QStringLiteral("java/major"), m_javaMajor);
    // 新增键：只加不删既有语义。老版本启动器读不到这个键 → 仍然按 java/path 判断，
    // 不会因为升级-降级把配置读坏（自动模式下 java/path 本来就是空的）。
    s.setValue(QStringLiteral("java/autoMode"), m_javaAutoMode);

    s.setValue(QStringLiteral("memory/minMB"), m_minMemoryMB);
    s.setValue(QStringLiteral("memory/maxMB"), m_maxMemoryMB);
    s.setValue(QStringLiteral("memory/autoMemory"), m_autoMemory);
    s.setValue(QStringLiteral("general/embeddedLogin"), m_embeddedLoginEnabled);
    // MCQMH: 隐藏赞助入口
    s.setValue(QStringLiteral("general/sponsorHidden"), m_sponsorHidden);
    // MCQMH: 隐藏侧栏「使用指南」入口
    s.setValue(QStringLiteral("general/helpHidden"), m_helpHidden);
    s.setValue(QStringLiteral("general/favoritesEnabled"), m_favoritesEnabled);
    // MCQMH: 准备就绪时才显示
    s.setValue(QStringLiteral("general/showWhenReady"), m_showWhenReady);
    // MCQMH: 侧栏收缩
    s.setValue(QStringLiteral("general/sideFolded"), m_sideFolded);
    s.setValue(QStringLiteral("general/windowResizeEnabled"), m_windowResizeEnabled);
    s.setValue(QStringLiteral("general/modInstanceMatchingEnabled"), m_modInstanceMatchingEnabled);
    s.setValue(QStringLiteral("general/languageIndex"), m_languageIndex);
    s.setValue(QStringLiteral("general/lastVersion"), m_lastLaunchedVersion);
    s.setValue(QStringLiteral("general/lastSelectedVersion"), m_lastSelectedVersion);

    // Custom background
    // 图库整体序列化（每项含自己的 zoom/crop）；旧的单值 key 不再写，
    // 但读的时候还认一次（迁移），所以老用户升级后自定义图不会丢。
    saveBgLibraryTo(s);
    s.setValue(QStringLiteral("appearance/scheme"), m_colorScheme);
    s.setValue(QStringLiteral("appearance/animSpeed"), m_animSpeed);

    // Auto-language mode
    s.setValue(QStringLiteral("general/autoLangMode"), m_autoLangMode);

    // Download settings
    s.setValue(QStringLiteral("download/fileSource"), m_fileDownloadSource);
    s.setValue(QStringLiteral("download/listSource"), m_listDownloadSource);
    s.setValue(QStringLiteral("download/threadLimit"), m_maxDownloadThreads);
    s.setValue(QStringLiteral("download/speedLimitMB"), m_downloadSpeedLimitMB);
    s.setValue(QStringLiteral("download/autoSwitchToProgress"), m_autoSwitchToProgress);

    // ── 启动细节（低垂果实批，2026-08-08）──
    s.setValue(QStringLiteral("launch/gcMode"), m_gcMode);
    s.setValue(QStringLiteral("launch/processPriority"), m_processPriority);
    s.setValue(QStringLiteral("launch/fullscreen"), m_fullscreenEnabled);
    s.setValue(QStringLiteral("launch/autoJoinServer"), m_autoJoinServer);
    s.setValue(QStringLiteral("launch/windowTitle"), m_windowTitleOverride);
    s.setValue(QStringLiteral("launch/preLaunchCommand"), m_preLaunchCommand);
    s.setValue(QStringLiteral("launch/postExitCommand"), m_postExitCommand);
}

// ============================================================
// Async Java auto-detect (called via QTimer after constructor)
// ============================================================

void SettingsBackend::doAutoDetect()
{
    // Load persisted Java list first (avoids full re-scan on every launch)
    loadJavaList();

    // 自动模式（javaPath 为空）也是「已配置」：用户明确选了「启动时按版本匹配」，
    // 不能因为 javaPath 空就再跑一次 autoSelectJava() 把它钉成某个具体路径。
    if (!m_javaAutoMode && m_javaReady && QFileInfo::exists(m_javaPath)) {
        emit logMessage(tr("Java 已配置: %1 (版本 %2)")
                            .arg(m_javaPath, m_javaVersion));
        // Still scan in background to refresh the list
        scanJavaInstallations();
        return;
    }

    // 自动模式（或还没配过）：起异步扫描把列表填起来。
    // ⚠ 扫描完成**不再** autoSelectJava() 钉一个具体路径 —— 那会让「自动选择」
    // 在每次重扫后丢掉（启动时就再也不按版本需求匹配了）。列表填好即可。
    emit logMessage(tr("正在后台自动检测 Java..."));
    scanJavaInstallations();
    saveSettings();
}

// ============================================================
// Properties
// ============================================================

void SettingsBackend::setJavaPath(const QString& path)
{
    // QML 写入 javaPath 的既有入口（Q_PROPERTY WRITE）。仍保留单值语义：
    // 手动指定一个 Java = 选中它，同时把它记进手动列表（否则重扫后列表里就没有这一项）。
    if (path.isEmpty()) {
        useAutoJava();
        return;
    }
    QFileInfo fi(path);
    if (!fi.isFile()) {
        setJavaLastError(tr("路径不存在: %1").arg(path));
        emit logMessage(tr("[失败] 路径不存在: %1").arg(path));
        return;
    }
    QString reason;
    JavaInfo info = getJavaInfo(path, &reason);
    if (info.major == 0) {
        const QString why = reason.isEmpty() ? tr("无法获取 Java 版本") : reason;
        setJavaLastError(tr("%1: %2").arg(why, path));
        emit logMessage(tr("[失败] %1: %2").arg(why, path));
        return;
    }
    // 手动指定 = 退出自动模式
    m_javaAutoMode = false;
    m_javaPath = info.path;
    m_javaVersion = info.version;
    m_javaMajor = info.major;
    // 记进手动列表：用户明确选过的 Java 不该在下次扫描后凭空消失。
    addJavaPathInternal(info);
    saveJavaUserPaths();
    rebuildJavaList();
    m_javaLastError.clear();

    if (!m_javaReady) {
        m_javaReady = true;
        emit javaReadyChanged();
    }

    saveSettings();
    qCInfo(logUI) << QStringLiteral("Java路径: ") << path;
    emit logMessage(tr("[完成] Java 已设置: %1 (版本 %2)")
                        .arg(path, info.version));
    emit javaPathChanged();
}

// ============================================================
// 多 Java：手动路径列表（新增 2026-12-03）
// ============================================================
//
// 设计要点（改之前先读这段，别再把结构改回「单一路径」）：
//   • 三个来源分开存，合并只在一个函数里做：
//       - m_javaUserPaths  手动添加的外部 Java（QSettings 新键 java/userPaths）
//       - m_scannedJavaList 扫描发现（QSettings 既有键 java/list/*，语义不变）
//       - m_cachedJavaList  = 两者合并 + 去重 + 排序（**UI 下标与匹配器都只读它**）
//   • 合并顺序固定：手动项在前（用户自己加的排前面好找），扫描项在后，各自保持原序。
//     分成两次扫描也不能让顺序抖动，否则 QML 里 Repeater 按 index 回传会选错项。
//   • 去重键是**bin 目录**（不是 exe 路径）：同一个 JDK 的 java.exe / javaw.exe 只算一项。

QString SettingsBackend::javaPathKey(const QString& path)
{
    // 只在比较时用小写（Windows 路径不区分大小写）；显示仍用原始大小写。
    return QDir::cleanPath(QFileInfo(path).absoluteFilePath()).toLower();
}

void SettingsBackend::setJavaLastError(const QString& err)
{
    m_javaLastError = err;
    // QML 侧通过 lastJavaError() 读取后弹 toast；同时留一条日志给排查用。
    // 失败绝不静默：add/remove/select 任何一个入了参就必须给出原因。
    if (!err.isEmpty())
        qCWarning(logJava) << QStringLiteral("[Java] %1").arg(err);
}

void SettingsBackend::loadJavaUserPaths()
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    m_javaUserPaths.clear();
    // 格式：JSON 数组，每项 {path, version, major}。
    // 为什么不直接用 QStringList 只存路径：启动时要为每条未知路径跑一次
    // `java -version`（100~300ms，坏路径 10s 超时）才能知道主版本 —— 手动项越多启动越慢。
    // 存版本号让启动时零进程；rebuildJavaList() 拿记录里的版本，只有版本号空的才去探测。
    const QByteArray raw = s.value(QStringLiteral("java/userPaths")).toString().toUtf8();
    if (raw.isEmpty()) return;
    const QJsonDocument doc = QJsonDocument::fromJson(raw);
    if (!doc.isArray()) {
        // 兼容极早期手写/半途版本可能存成纯 QStringList 的形态
        const QStringList legacy = s.value(QStringLiteral("java/userPaths")).toStringList();
        for (const QString& p : legacy) {
            const QString clean = QDir::cleanPath(p.trimmed());
            if (clean.isEmpty()) continue;
            if (std::any_of(m_javaUserPaths.begin(), m_javaUserPaths.end(),
                            [&](const JavaInfo& j) { return javaPathKey(j.path) == javaPathKey(clean); }))
                continue;
            JavaInfo info;
            info.path = clean;
            m_javaUserPaths.append(info);
        }
        return;
    }
    for (const QJsonValue& v : doc.array()) {
        const QJsonObject o = v.toObject();
        JavaInfo info;
        info.path    = QDir::cleanPath(o.value(QStringLiteral("path")).toString().trimmed());
        info.version = o.value(QStringLiteral("version")).toString();
        info.major   = o.value(QStringLiteral("major")).toInt();
        if (info.path.isEmpty()) continue;
        // 文件暂时不在也保留记录：外接硬盘 / 网络盘拔掉后不该把用户加过的路径删掉，
        // rebuildJavaList() 里会跳过不存在的项，文件恢复后自动回来。
        if (std::any_of(m_javaUserPaths.begin(), m_javaUserPaths.end(),
                        [&](const JavaInfo& j) { return javaPathKey(j.path) == javaPathKey(info.path); }))
            continue;
        m_javaUserPaths.append(info);
    }
}

void SettingsBackend::saveJavaUserPaths()
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    QJsonArray arr;
    for (const JavaInfo& info : m_javaUserPaths) {
        QJsonObject o;
        o.insert(QStringLiteral("path"), info.path);
        o.insert(QStringLiteral("version"), info.version);
        o.insert(QStringLiteral("major"), info.major);
        arr.append(o);
    }
    s.setValue(QStringLiteral("java/userPaths"),
               QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact)));
}

void SettingsBackend::saveJavaRemovedPaths()
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    // 既有键的格式不变（小写 bin 目录的 QStringList），老版本启动器照样认。
    QStringList out;
    out.reserve(m_javaRemovedPaths.size());
    for (const QString& p : m_javaRemovedPaths) out.append(p);
    s.setValue(QStringLiteral("java/removedPaths"), out);
}

void SettingsBackend::rebuildJavaList()
{
    QVector<JavaInfo> merged;
    QSet<QString> seenBinDirs;

    auto appendInfo = [&](const JavaInfo& info) {
        const QString binDir = javaPathKey(QFileInfo(info.path).absolutePath());
        if (binDir.isEmpty() || seenBinDirs.contains(binDir)) return;
        seenBinDirs.insert(binDir);
        merged.append(info);
    };

    // 扫描结果按 bin 目录建索引：手动记录里的版本号可能是旧的（用户原地换了个 JDK），
    // 扫描结果永远比存档新 —— 同一目录优先用扫描到的 version/major，但保留手动项的
    // 位置与「可删」属性。
    QHash<QString, JavaInfo> scannedByBin;
    for (const JavaInfo& j : m_scannedJavaList) {
        if (!QFileInfo(j.path).isFile()) continue;
        scannedByBin.insert(javaPathKey(QFileInfo(j.path).absolutePath()), j);
    }

    // 1) 手动项在前：按用户添加顺序；文件不在就当它暂时不可用（保留记录，跳过显示）。
    for (const JavaInfo& saved : m_javaUserPaths) {
        if (!QFileInfo(saved.path).isFile()) continue;
        JavaInfo info = saved;
        const QString binDir = javaPathKey(QFileInfo(info.path).absolutePath());
        if (scannedByBin.contains(binDir)) {
            const JavaInfo fresh = scannedByBin.value(binDir);
            info.version = fresh.version;
            info.major   = fresh.major;
        } else if (info.major == 0) {
            // 老数据 / 手工写的记录没有版本号：这时才探测一次（每条最多 10s 超时）。
            info = getJavaInfo(saved.path);
            if (info.major == 0) continue;   // 版本读不到（32 位/损坏）就不进列表
        }
        appendInfo(info);
    }

    // 2) 扫描项在后。手动项如果和扫描项是同一个 bin 目录，已被上面去重。
    for (const JavaInfo& info : m_scannedJavaList) {
        if (!QFileInfo(info.path).isFile()) continue;
        appendInfo(info);
    }

    {
        // worker 线程（加载器安装的 findJavaForMajorThreadSafe）会读这份快照，必须加锁替换
        QMutexLocker locker(&m_javaListMutex);
        m_cachedJavaList = merged;
    }
    m_javaCacheValid = true;

    // 当前选中的 Java 若还在列表里，用法保持（但用列表里的规范路径 + 版本号，
    // 免得「文件被替换成另一个 Java 版本」时 UI 还显示旧版本号）。
    if (!m_javaPath.isEmpty()) {
        const QString curKey = javaPathKey(m_javaPath);
        for (const JavaInfo& info : m_cachedJavaList) {
            if (javaPathKey(info.path) == curKey) {
                m_javaPath = info.path;
                m_javaVersion = info.version;
                m_javaMajor = info.major;
                m_javaReady = true;
                break;
            }
        }
    }
}

bool SettingsBackend::isManualJavaPath(const QString& path) const
{
    const QString key = javaPathKey(path);
    for (const JavaInfo& j : m_javaUserPaths)
        if (javaPathKey(j.path) == key) return true;
    return false;
}

void SettingsBackend::addJavaPathInternal(const JavaInfo& info)
{
    // 同 bin 目录已在手动列表里 → 不重复加（扫描列表里有的也照加：
    // 用户手动指定的意思是「这条别在重扫后消失」，靠扫描出来的下次可能就找不到了）
    const QString binDir = javaPathKey(QFileInfo(info.path).absolutePath());
    for (int i = 0; i < m_javaUserPaths.size(); ++i) {
        if (javaPathKey(QFileInfo(m_javaUserPaths.at(i).path).absolutePath()) == binDir) {
            // 同一目录换了 exe（java.exe ↔ javaw.exe）、路径大小写变了、或版本号刷新了
            // → 用新这条覆盖记录（保留用户在列表里的位置）
            m_javaUserPaths[i] = info;
            return;
        }
    }
    m_javaUserPaths.append(info);
}

bool SettingsBackend::addJavaPath(const QString& path)
{
    m_javaLastError.clear();
    const QString clean = QDir::cleanPath(path.trimmed());
    if (clean.isEmpty()) {
        setJavaLastError(tr("没有选择 Java 可执行文件"));
        return false;
    }
    QFileInfo fi(clean);
    // 允许用户直接选 JDK 目录：自动补 bin/java.exe（文件对话框默认只挑文件，
    // 但拖拽/粘贴目录的场景会走到这里，不能因为「不是文件」就拒绝）
    QString exePath = clean;
    if (fi.isDir()) {
        const QString found = findJavaInDir(clean);
        if (found.isEmpty()) {
            setJavaLastError(tr("这个目录里找不到 bin/java.exe: %1").arg(clean));
            return false;
        }
        exePath = found;
        fi = QFileInfo(exePath);
    }
    if (!fi.isFile()) {
        setJavaLastError(tr("不是有效的文件: %1").arg(clean));
        return false;
    }
    // 复用扫描同一套判定：必须是 64 位、-version 能跑出主版本号。
    // 刻意不走 tryAddJavaResult（它依赖本次扫描的 seenBinDirs 集合）。
    // reason 里带的是**具体**原因（不是「不是 64 位」一句糊过去）：
    // 32 位、安装损坏、文件根本不是 java.exe、输出解析不到，用户看到的是不同的处置办法。
    QString reason;
    JavaInfo info = getJavaInfo(exePath, &reason);
    if (info.major == 0) {
        const QString why = reason.isEmpty()
                ? tr("无法识别 Java 版本")
                : reason;
        setJavaLastError(tr("%1: %2").arg(why, exePath));
        emit logMessage(tr("[失败] %1: %2").arg(why, exePath));
        return false;
    }
    // 用户重新把它加回来 = 撤销之前的「移除」标记，否则下次扫描它还是会被过滤掉。
    {
        const QString binDir = javaPathKey(QFileInfo(info.path).absolutePath());
        bool cleared = false;
        {
            QMutexLocker locker(&m_javaListMutex);
            cleared = m_javaRemovedPaths.remove(binDir) > 0;
        }
        if (cleared) {
            saveJavaRemovedPaths();
            // 同步把这条从扫描缓存里补回来：不然「删了又加回来」要等下一次完整扫描
            // 才会出现在列表里，用户以为没加成功。
            const JavaInfo restored = info;
            bool alreadyScanned = false;
            for (const JavaInfo& j : m_scannedJavaList) {
                if (javaPathKey(QFileInfo(j.path).absolutePath()) == binDir) { alreadyScanned = true; break; }
            }
            if (!alreadyScanned) m_scannedJavaList.append(restored);
        }
    }
    // 已在列表里（且是手动项）→ 视为「选中它」，不算错误，也不重复添加。
    addJavaPathInternal(info);
    saveJavaUserPaths();
    rebuildJavaList();
    // ⚠ 这里**不**写 java/list/*（那是扫描结果的专用键）。手动项存在 java/userPaths 里，
    // rebuildJavaList() 每次都会把它并进来，重启后第一帧就在；写进扫描键会让语义混淆。

    // 添加即选中：用户加进来的目的就是要用它
    m_javaAutoMode = false;
    m_javaPath = info.path;
    m_javaVersion = info.version;
    m_javaMajor = info.major;
    m_javaReady = true;
    saveSettings();

    emit logMessage(tr("[完成] 已添加 Java %1: %2")
                        .arg(info.major).arg(info.path));
    emit javaPathChanged();
    emit javaReadyChanged();
    return true;
}

bool SettingsBackend::removeJavaPath(const QString& path)
{
    m_javaLastError.clear();
    const QString key = javaPathKey(path);
    int removed = -1;
    for (int i = 0; i < m_javaUserPaths.size(); ++i) {
        if (javaPathKey(m_javaUserPaths.at(i).path) == key) { removed = i; break; }
    }
    if (removed < 0) {
        // 扫描发现的项删不掉：删了下次扫描还会回来，这里明确拒绝而不是假装成功。
        setJavaLastError(tr("这条是扫描发现的 Java，不能从列表删除（只能切换）"));
        return false;
    }

    const QString removedPath = m_javaUserPaths.takeAt(removed).path;
    saveJavaUserPaths();
    // 关键：把 bin 目录记进 removedPaths。
    // 不记的话「用户删掉的这条如果同时也在扫描范围里」下一次扫描就原地复活 ——
    // 用户会觉得删除按钮坏了（手动加的 JDK 多数恰好也在 Program Files\Java 里）。
    {
        QMutexLocker locker(&m_javaListMutex);
        m_javaRemovedPaths.insert(javaPathKey(QFileInfo(removedPath).absolutePath()));
    }
    saveJavaRemovedPaths();

    // ── 删掉的是当前正在用的那条：必须安全回落 ──
    // 绝不能让 javaPath 指向一个已经被移出列表（甚至被用户删掉）的文件，
    // 否则启动时匹配器看到「手动 Java 存在」就直接用它，用户却以为已经删了。
    bool fellBack = false;
    if (!m_javaPath.isEmpty() && javaPathKey(m_javaPath) == key) {
        m_javaPath.clear();
        m_javaVersion.clear();
        m_javaMajor = 0;
        m_javaReady = false;
        m_javaAutoMode = true;   // 回落路线 = 自动选择（启动时按版本匹配），这是最安全的一种
        fellBack = true;
        emit javaReadyChanged();
    }

    rebuildJavaList();
    saveSettings();

    if (fellBack) {
        // 回落到自动选择后**不**自动钉死某个具体 Java（见上面注释）。
        emit logMessage(tr("[完成] 已移除 %1，当前改为自动选择 Java").arg(removedPath));
    } else {
        emit logMessage(tr("[完成] 已移除 %1").arg(removedPath));
    }
    emit javaPathChanged();
    return true;
}

bool SettingsBackend::selectJavaByPath(const QString& path)
{
    m_javaLastError.clear();
    const QString key = javaPathKey(path);
    for (const JavaInfo& info : m_cachedJavaList) {
        if (javaPathKey(info.path) != key) continue;
        m_javaAutoMode = false;
        m_javaPath = info.path;
        m_javaVersion = info.version;
        m_javaMajor = info.major;
        m_javaReady = true;
        saveSettings();
        emit logMessage(tr("[完成] 已切换 Java %1: %2").arg(info.major).arg(info.path));
        emit javaPathChanged();
        emit javaReadyChanged();
        return true;
    }
    setJavaLastError(tr("列表里没有这条 Java（可能文件已被删除或移动）: %1").arg(path));
    emit logMessage(tr("[失败] 列表里没有这条 Java: %1").arg(path));
    return false;
}

void SettingsBackend::ensureJavaPathValid()
{
    // 当前 javaPath 指向的文件已经不在了（用户删了 JDK / 换了机器）→ 回落到自动选择。
    // 旧的扫描回调只判 javaReady，不判路径；javaReady==true 而文件没了的话，
    // 匹配器里 QFileInfo::exists() 会失败走 findJavaForVersion，但 UI 上仍然显示
    // 一个不存在的路径（影报的「列表没了但当前 Java 还挂着」）。
    // 空路径 = 自动选择模式。首装/清空后这里把标志归一，避免「autoMode=false 但路径为空」
    // 这种自相矛盾的状态被写进注册表。
    if (m_javaPath.isEmpty()) {
        if (!m_javaAutoMode) {
            m_javaAutoMode = true;
            saveSettings();
        }
        return;
    }
    if (QFileInfo::exists(m_javaPath)) {
        if (m_javaAutoMode) {
            // 自动模式下不该保留具体路径（启动时它会压过按版本匹配），清掉即可
            m_javaPath.clear();
            m_javaVersion.clear();
            m_javaMajor = 0;
            m_javaReady = false;
            saveSettings();
            emit javaReadyChanged();
        }
        return;
    }
    m_javaAutoMode = true;
    m_javaPath.clear();
    m_javaVersion.clear();
    m_javaMajor = 0;
    m_javaReady = false;
    saveSettings();
    emit logMessage(tr("[提示] 之前选择的 Java 已不存在，已改为自动选择"));
    emit javaReadyChanged();
}

// ============================================================
// Java Detection Slots
// ============================================================

const QVector<SettingsBackend::JavaInfo>& SettingsBackend::cachedJavaList()
{
    // Return cache immediately — no sync disk scan
    // Cache is populated by scanJavaInstallations() (async) or loadSettings()
    return m_cachedJavaList;
}

QVariantList SettingsBackend::scanJavaInstallations()
{
    if (m_javaScanning) {
        emit logMessage(tr("Java 扫描已在进行中..."));
        return {};
    }
    m_javaScanning = true;
    emit logMessage(tr("正在后台扫描 Java 安装..."));
    emit javaPathChanged();  // signal QML to show loading state

    // Use std::thread::detach() — NOT std::async whose future destructor blocks!
    std::thread([this]() {
        QVector<JavaInfo> results = findAllJava();
        // 优先候选目录中的 JDK，然后按与 Java 21 的接近程度排序
        std::sort(results.begin(), results.end(),
                  [this](const JavaInfo& a, const JavaInfo& b) {
                      bool aInCand = isPathInCandidateDir(QFileInfo(a.path).absolutePath());
                      bool bInCand = isPathInCandidateDir(QFileInfo(b.path).absolutePath());
                      if (aInCand != bInCand) return aInCand;
                      int aDist = qAbs(a.major - 21);
                      int bDist = qAbs(b.major - 21);
                      if (aDist != bDist) return aDist < bDist;
                      return a.major > b.major;
                  });
        // 扫描结果单独落盘（java/list/* 的语义保持「扫描发现的列表」，手动项另有 java/userPaths）。
        // 写合并列表会让「扫描缓存」里混进手动项，老版本启动器读回去就分不清了。
        saveJavaList(results);

        QMetaObject::invokeMethod(this, [this, results]() {
            m_scannedJavaList = results;
            m_javaScanning = false;

            // 合并（手动项在前 + 按 bin 目录去重）→ m_cachedJavaList 是唯一列表
            rebuildJavaList();
            // 当前选中的文件若被删/被移走，在这里回落到自动选择
            ensureJavaPathValid();
            // 合并结果也存一份扫描缓存之外的状态：不写 java/list/*，避免污染扫描语义

            // 列表已更新：通知属性绑定刷新（javaPath/javaVersion 等）
            emit javaPathChanged();

            const int total = m_cachedJavaList.size();
            if (total > 0) {
                emit logMessage(tr("找到 %1 个 Java 安装（含手动添加），最新: Java %2")
                                    .arg(total)
                                    .arg(m_cachedJavaList.first().major));
            } else {
                emit logMessage(tr("[警告] 未在系统中找到 Java 安装"));
            }

            // ⚠ 不在扫描结束时 autoSelectJava()：
            // 旧逻辑在这里把列表第一项当成当前 Java 钉死，于是「自动选择」路线
            // （javaPath 为空 → 启动时按版本匹配）在每次重扫后都会丢。
            // 现在只有「手动模式下当前 Java 失效」才回落到自动，不再擅自钉一个具体路径。

            // 扫描完整结束：专用信号（QML 弹 toast 只用它，避免开始/完成/选中多重通知）
            emit javaScanFinished();
        }, Qt::QueuedConnection);
    }).detach();

    return {};  // return immediately, results arrive via signal
}

QVariantList SettingsBackend::availableJavaList()
{
    // Return cached list immediately — no sync disk scan
    // ⚠ 下标契约：这里的顺序就是 selectJavaByIndex(index) 的顺序 —— 两者都只遍历
    // m_cachedJavaList，不各自排序、不各自过滤。要改排序请只改 rebuildJavaList()。
    QVariantList list;
    for (int i = 0; i < m_cachedJavaList.size(); ++i) {
        const JavaInfo& j = m_cachedJavaList.at(i);
        list.append(QVariantMap{
            { QStringLiteral("path"), j.path },
            { QStringLiteral("version"), j.version },
            { QStringLiteral("major"), j.major },
            // manual=true：用户手动添加的外部 Java，列表里可以删；
            // 扫描发现的项删不掉（删了下次扫描还会回来），QML 据此隐藏删除按钮。
            { QStringLiteral("manual"), isManualJavaPath(j.path) },
            { QStringLiteral("index"), i },
            { QStringLiteral("current"), !m_javaPath.isEmpty()
                  && javaPathKey(m_javaPath) == javaPathKey(j.path) }
        });
    }
    return list;
}

void SettingsBackend::selectJavaByIndex(int index)
{
    const auto& results = cachedJavaList();
    if (index < 0 || index >= results.size()) {
        setJavaLastError(tr("Java 索引无效: %1").arg(index));
        emit logMessage(tr("[失败] Java 索引无效: %1").arg(index));
        return;
    }
    const auto& info = results[index];
    m_javaAutoMode = false;
    m_javaPath = info.path;
    m_javaVersion = info.version;
    m_javaMajor = info.major;
    m_javaReady = true;
    m_javaLastError.clear();
    saveSettings();
    emit logMessage(tr("[完成] 已切换 Java %1: %2")
                        .arg(info.major).arg(info.path));
    emit javaPathChanged();
    emit javaReadyChanged();
}

QString SettingsBackend::autoSelectJava()
{
    const auto& results = cachedJavaList();
    const JavaInfo* best = nullptr;
    for (const auto& j : results) {
        if (j.major >= 17) { best = &j; break; }
    }
    if (!best && !results.isEmpty()) best = &results.first();
    if (best) {
        // 显式「自动检测」= 用户让启动器挑一个装好的 → 这是手动选中，不是自动匹配模式
        m_javaAutoMode = false;
        m_javaPath = best->path;
        m_javaVersion = best->version;
        m_javaMajor = best->major;
        m_javaReady = true;
        m_javaLastError.clear();
        saveSettings();
        emit logMessage(tr("[完成] 已选择 Java %1: %2")
                            .arg(best->major).arg(best->path));
        emit javaPathChanged();
        emit javaReadyChanged();
        return best->path;
    }
    emit logMessage(tr("[警告] 未找到合适的 Java，请手动指定"));
    return {};
}

void SettingsBackend::useAutoJava()
{
    // 已经是自动模式就不再重复写盘（QML 每次进页面都可能点到）
    if (m_javaAutoMode && m_javaPath.isEmpty() && !m_javaReady) return;
    // 清空手动指定：启动时 shadow_backend 的 resolve 逻辑会走 findJavaForVersion，
    // 按每个版本需要的 Java 主版本自动匹配（改这里之前 setJavaPath("") 是被拒绝的）。
    m_javaAutoMode = true;
    m_javaPath.clear();
    m_javaVersion.clear();
    m_javaMajor = 0;
    m_javaReady = false;
    m_javaLastError.clear();
    saveSettings();
    emit javaPathChanged();
    emit javaReadyChanged();
    emit logMessage(tr("[完成] 已改为自动选择 Java（启动时按版本需求匹配）"));
}

// 匹配规则**只有一份**（本函数），findJavaForVersion() 与
// findJavaForMajorThreadSafe() 都走它 —— 两处各写一份必然分叉
// （本项目已经有过「同一匹配规则多份实现」的事故）。
// 返回命中下标，-1 = 没有可用项。
int SettingsBackend::pickJavaIndex(const QVector<JavaInfo>& list,
                                   int requiredMajor, int maxMajor)
{
    int exact = -1;
    int closestHigher = -1;
    int closestDiff = INT_MAX;
    for (int i = 0; i < list.size(); ++i) {
        const int major = list.at(i).major;
        if (maxMajor > 0 && major > maxMajor) continue;   // 超出兼容上限跳过
        if (major == requiredMajor) { exact = i; break; } // exact match always wins
        if (major >= requiredMajor) {
            const int diff = major - requiredMajor;
            if (diff < closestDiff) { closestDiff = diff; closestHigher = i; }
        }
    }
    // Java 8: exact match mandatory（Java 9+ 打不开 pre-1.6 Forge/LaunchWrapper）
    if (exact < 0 && requiredMajor == 8) return -1;
    return exact >= 0 ? exact : closestHigher;
}

QString SettingsBackend::findJavaForVersion(int requiredMajor, int maxMajor)
{
    // Strategy:
    //   1. Exact match (== requiredMajor) → always preferred
    //   2. Closest higher match (>= requiredMajor, smallest diff) → compatible
    //   3. Java 8 special: must be exact (Java 9+ breaks pre-1.6 LaunchWrapper)
    //   4. maxMajor>0: 仅考虑 [requiredMajor, maxMajor] 区间（老版本 Mixin 兼容上限，
    //      如 1.17-1.20.x 的 Forge Mixin 不支持 >Java 21 的类格式）
    const auto& results = cachedJavaList();
    
    if (results.isEmpty()) {
        qCWarning(logLaunch) << QStringLiteral("[JAVA] 缓存中未找到Java安装，触发重新扫描...");
        // 异步重新扫描，结果在下次调用时准备就绪
        emit logMessage(tr("Java 列表为空，正在后台重新扫描..."));
        scanJavaInstallations();
        return {};
    }
    
    const int idx = pickJavaIndex(results, requiredMajor, maxMajor);
    if (idx < 0) {
        if (requiredMajor == 8) {
            qCWarning(logLaunch) << QStringLiteral("[JAVA] 需要Java 8但未找到")
                                 << "Java 9+ is incompatible with pre-1.6 Forge/LaunchWrapper";
        } else {
            qCWarning(logLaunch) << QStringLiteral("[JAVA] 缺少Java %1 未找到匹配").arg(requiredMajor)
                                 << "but no compatible Java ≥" << requiredMajor << "found";
        }
        return {};
    }

    const JavaInfo& best = results.at(idx);
    qCInfo(logLaunch) << QStringLiteral("[JAVA] Requires Java %1 → matched Java %2%3 at %4")
                        .arg(requiredMajor).arg(best.major)
                        .arg(best.major == requiredMajor ? QString()
                             : QStringLiteral(" (+%1)").arg(best.major - requiredMajor))
                        .arg(best.path);
    return best.path;
}

QString SettingsBackend::findJavaForMajorThreadSafe(int requiredMajor, int maxMajor) const
{
    // worker 线程（ModLoaderInstaller::findJavaPath）在用：只读一份加锁快照，
    // 不触发扫描、不 emit 信号。列表为空时返回空 → 调用方继续走自己的探测链。
    QVector<JavaInfo> snapshot;
    {
        QMutexLocker locker(&m_javaListMutex);
        snapshot = m_cachedJavaList;
    }
    if (snapshot.isEmpty()) return {};
    const int idx = pickJavaIndex(snapshot, requiredMajor, maxMajor);
    return idx < 0 ? QString() : snapshot.at(idx).path;
}

QString SettingsBackend::detectJava() { return autoSelectJava(); }

QString SettingsBackend::openJavaFileDialog()
{
    // Use the QML engine's root object as parent to avoid modal issues
    QWidget* parentWidget = nullptr;
    // 多选：多 Java 场景下一次挑多个 JDK 是最自然的操作。
    // 每个路径都走 addJavaPath() 的同一套校验；最后一个成功的会成为当前 Java。
    const QStringList paths = QFileDialog::getOpenFileNames(
        parentWidget, tr("选择 Java 可执行文件（可按住 Ctrl 多选）"),
        QStringLiteral("C:\\Program Files\\Java"),
        tr("Java 可执行文件 (java.exe javaw.exe);;所有文件 (*.*)"));
    if (paths.isEmpty()) {
        // 用户取消：不算错误（否则 QML 会把「已取消」当失败弹 toast）
        m_javaLastError.clear();
        return {};
    }
    QString lastAdded;
    QStringList failures;
    for (const QString& p : paths) {
        if (addJavaPath(p)) {
            lastAdded = p;
        } else if (!m_javaLastError.isEmpty()) {
            failures.append(m_javaLastError);
        }
    }
    if (lastAdded.isEmpty()) {
        // 一条都没加进去：lastJavaError() 里留着最后一条原因，交给 QML 弹 toast
        return {};
    }
    // 部分成功：成功的那条正常返回；失败的逐条进日志，不静默吞掉。
    for (const QString& f : failures)
        emit logMessage(tr("[跳过] %1").arg(f));
    m_javaLastError.clear();
    return lastAdded;
}

QString SettingsBackend::browseJava() { return openJavaFileDialog(); }

// ============================================================
// Memory (Bug 6 fix: use int for QML compatibility)
// ============================================================

QVariantMap SettingsBackend::getMemoryStatus()
{
    QVariantMap map;
#ifdef Q_OS_WIN
    MEMORYSTATUSEX s;
    s.dwLength = sizeof(s);
    if (GlobalMemoryStatusEx(&s)) {
        int totalMB = static_cast<int>(s.ullTotalPhys / (1024 * 1024));
        int availMB = static_cast<int>(s.ullAvailPhys / (1024 * 1024));
        map[QStringLiteral("total")]       = totalMB;
        map[QStringLiteral("available")]   = availMB;
        map[QStringLiteral("percent")]     = static_cast<int>(s.dwMemoryLoad);
        // ── 2026-11-14：推荐值改以**总物理内存**为基准──
        // 原来用 availMB / 2：可用内存是瞬态值（浏览器/游戏自身都占），
        // 开着别的程序时会把推荐值压到很低；而且开机越久可用越少。
        // 现在按业界口径（GDLauncher）：取总量的一半，上限放宽到 12288
        // （ATM10 级大型整合包 8–12GB），并且硬性留出 4GB 给系统。
        int recommended = qMin(totalMB / 2, 12288);
        recommended = qMin(recommended, qMax(2048, totalMB - 4096));
        map[QStringLiteral("recommended")] = qBound(2048, recommended, 32768);
        return map;
    }
#endif
    // Fallback: round-trip estimate
    int totalMB = 8192;
    int percent = 50;
    map[QStringLiteral("total")]       = totalMB;
    map[QStringLiteral("available")]   = totalMB / 2;
    map[QStringLiteral("percent")]     = percent;
    map[QStringLiteral("recommended")] = 2048;
    return map;
}

void SettingsBackend::setMinMemory(int mb)
{
    m_minMemoryMB = qBound(256, mb, m_maxMemoryMB);
    saveSettings();
    emit memorySettingsChanged();
}

void SettingsBackend::setMaxMemory(int mb)
{
    m_maxMemoryMB = qBound(m_minMemoryMB, mb, 32768);
    saveSettings();
    // 打实际生效值而不是入参：入参可能被夹掉，日志打原始值会误导排查（审计 F11）
    qCInfo(logUI) << QStringLiteral("游戏内存: 请求=") << mb << QStringLiteral(" 生效=") << m_maxMemoryMB;
    emit memorySettingsChanged();
}

void SettingsBackend::setAutoMemoryEnabled(bool enabled)
{
    if (m_autoMemory == enabled) return;
    m_autoMemory = enabled;
    saveSettings();
    qCInfo(logUI) << QStringLiteral("自动内存分配: ") << (enabled ? QStringLiteral("开") : QStringLiteral("关"));
    emit memorySettingsChanged();
}

// ============================================================
// Per-Version Memory Override
// ============================================================

int SettingsBackend::versionMemoryMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionMemory/") + versionId + QStringLiteral("/mode"), 0).toInt();
}

void SettingsBackend::setVersionMemoryMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionMemory/") + versionId + QStringLiteral("/mode"), mode);
    s.sync();
    qCInfo(logUI) << QStringLiteral("版本内存模式: ") << versionId << QStringLiteral(" -> ") << mode;
}

int SettingsBackend::versionMemoryManualMB(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionMemory/") + versionId + QStringLiteral("/manualMB"), 2048).toInt();
}

void SettingsBackend::setVersionMemoryManualMB(const QString& versionId, int mb)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionMemory/") + versionId + QStringLiteral("/manualMB"), mb);
    s.sync();
    qCInfo(logUI) << QStringLiteral("版本内存: ") << versionId << QStringLiteral(" -> ") << mb << QStringLiteral("MB");
}

// ── Per-version Java/launch overrides ──

QString SettingsBackend::versionJavaSettingsGroup(const QString& versionId) const
{
    if (m_gameDir.isEmpty() || !isSafeVersionId(versionId)) return {};
    const QFileInfo root(m_gameDir);
    const QString canonical = root.canonicalFilePath();
    const QString normalized = javaPathKey(canonical.isEmpty() ? root.absoluteFilePath() : canonical);
    const QByteArray hash = QCryptographicHash::hash(normalized.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QStringLiteral("versionJava/") + QString::fromLatin1(hash) + QLatin1Char('/') + versionId;
}

int SettingsBackend::versionJavaMode(const QString& versionId) const
{
    const QString group = versionJavaSettingsGroup(versionId);
    if (group.isEmpty()) return 0;
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(group + QStringLiteral("/javaMode"), 0).toInt();
}
void SettingsBackend::setVersionJavaMode(const QString& versionId, int mode)
{
    const QString group = versionJavaSettingsGroup(versionId);
    if (group.isEmpty()) return;
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(group + QStringLiteral("/javaMode"), mode);
    s.sync();
    emit versionJavaChanged(versionId);
}

bool SettingsBackend::setVersionJavaChoice(const QString& versionId, int mode, const QString& path)
{
    const QString group = versionJavaSettingsGroup(versionId);
    if (group.isEmpty() || (mode != 0 && mode != 2 && mode != 3)) return false;
    const QFileInfo file(path);
    if (mode == 2 && !VersionJava::isJavaExecutable(path)) return false;
    QSettings s(QCoreApplication::organizationName(), QCoreApplication::applicationName());
    s.beginGroup(group);
    s.setValue(QStringLiteral("javaMode"), mode);
    if (mode == 2) s.setValue(QStringLiteral("javaPath"), file.absoluteFilePath());
    else s.remove(QStringLiteral("javaPath"));
    s.sync();
    if (s.status() != QSettings::NoError) return false;
    emit versionJavaChanged(versionId);
    return true;
}

QString SettingsBackend::browseVersionJava()
{
    // 全局的 openJavaFileDialog 会修改默认 Java 和手动列表，此处只取文件名。
    return QFileDialog::getOpenFileName(nullptr, tr("选择 Java 可执行文件"), {},
                                        QStringLiteral("Java (java.exe javaw.exe)"));
}

QString SettingsBackend::globalJavaForLaunch(int required) const
{
    if (required <= 0) return {};
    if (required == 16) required = 17; // 保留全局兼容规则，便携安装源没有 Java 16
    if (!m_javaPath.isEmpty() && QFileInfo(m_javaPath).isFile()
        && VersionJava::compatible(m_javaMajor, required)) return m_javaPath;
    return findJavaForMajorThreadSafe(required, required == 17 ? 21 : 0);
}

SettingsBackend::VersionJavaPlan SettingsBackend::versionJavaPlan(const QString& versionId,
                                                                  int required) const
{
    VersionJavaPlan plan;
    if (!isSafeVersionId(versionId) || m_gameDir.isEmpty()) return plan;
    // 原选项 1（版本内）与新的自动模式一致。旧的手动模式没有路径时也按自动处理。
    QSettings s(QCoreApplication::organizationName(), QCoreApplication::applicationName());
    s.beginGroup(versionJavaSettingsGroup(versionId));
    const int mode = s.value(QStringLiteral("javaMode"), 0).toInt();
    plan.followGlobal = mode == 3;
    if (mode == 2) {
        plan.selected = s.value(QStringLiteral("javaPath")).toString();
    }
    const QString root = QDir(m_gameDir).filePath(QStringLiteral("versions/") + versionId);
    QSet<QString> seen;
    QVector<JavaInfo> bundled;
    auto add = [&](JavaInfo info, bool local) {
        const QString key = javaPathKey(info.path);
        if (seen.contains(key) || !QFileInfo(info.path).isFile()) return;
        seen.insert(key);
        if (!info.major) {
            info.version = VersionJava::readVersion(info.path);
            info.major = parseMajorVersion(info.version);
        }
        // 精简 JRE 可能没有 release，留到用户启动时再用 -version 确认。
        const bool compatible = !info.major || VersionJava::compatible(info.major, required);
        if (!compatible && !plan.selected.isEmpty() && key == javaPathKey(plan.selected))
            plan.reason = tr("指定的 Java %1 与版本要求不符").arg(info.major);
        plan.choices.append(QVariantMap{
            {QStringLiteral("path"), info.path}, {QStringLiteral("version"), info.version},
            {QStringLiteral("bundled"), local}, {QStringLiteral("compatible"), compatible}
        });
        if (!compatible || plan.followGlobal) return;
        if (!plan.selected.isEmpty()) {
            if (key == javaPathKey(plan.selected)) plan.preferred.append(info.path);
        } else if (local) {
            bundled.append(info);
        }
    };
    for (const auto& path : VersionJava::discover(root)) add({path}, true);
    for (const auto& info : m_cachedJavaList) add(info, false);
    if (!plan.selected.isEmpty() && VersionJava::isJavaExecutable(plan.selected))
        add({plan.selected}, false);
    std::stable_sort(bundled.begin(), bundled.end(), [](const JavaInfo& a, const JavaInfo& b) {
        return (a.major ? a.major : INT_MAX) < (b.major ? b.major : INT_MAX);
    });
    for (const auto& info : bundled) plan.preferred.append(info.path);
    if (plan.followGlobal) plan.reason = tr("跟随全局设置");
    else if (!plan.selected.isEmpty()) {
        if (!plan.preferred.isEmpty()) plan.reason = tr("使用本版本指定的 Java");
        else if (plan.reason.isEmpty())
            plan.reason = QFileInfo(plan.selected).isFile() ? tr("指定的文件不是有效的 64 位 Java")
                                                           : tr("指定的 Java 文件不存在");
    } else {
        plan.reason = plan.preferred.isEmpty() ? tr("未找到兼容的版本内 Java")
                                               : tr("优先使用兼容的版本内 Java");
    }
    return plan;
}

QString SettingsBackend::probeVersionJava(const QStringList& paths, int required, QString* failure,
                                          const std::atomic_bool* cancelled)
{
    for (const auto& path : paths) {
        if (cancelled && cancelled->load()) return {};
        const JavaInfo info = getJavaInfo(path, failure, cancelled);
        if (cancelled && cancelled->load()) return {};
        if (VersionJava::compatible(info.major, required)) {
            if (failure) failure->clear();
            return info.path;
        }
        if (failure && info.major > 0)
            *failure = tr("检测到的 Java %1 与版本要求不符").arg(info.major);
        qCWarning(logJava) << "[Java] Version runtime unavailable or incompatible";
    }
    return {};
}

int SettingsBackend::versionJvmArgsMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/jvmArgsMode"), 0).toInt();
}
void SettingsBackend::setVersionJvmArgsMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/jvmArgsMode"), mode);
    s.sync();
}
QString SettingsBackend::versionJvmArgs(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/jvmArgs"), QString()).toString();
}
void SettingsBackend::setVersionJvmArgs(const QString& versionId, const QString& args)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/jvmArgs"), args);
    s.sync();
}

int SettingsBackend::versionGameArgsMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/gameArgsMode"), 0).toInt();
}
void SettingsBackend::setVersionGameArgsMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/gameArgsMode"), mode);
    s.sync();
}
QString SettingsBackend::versionGameArgs(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/gameArgs"), QString()).toString();
}
void SettingsBackend::setVersionGameArgs(const QString& versionId, const QString& args)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/gameArgs"), args);
    s.sync();
}

int SettingsBackend::versionHighPerfGpuMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/highPerfGpuMode"), 0).toInt();
}
void SettingsBackend::setVersionHighPerfGpuMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/highPerfGpuMode"), mode);
    s.sync();
}
bool SettingsBackend::versionHighPerfGpu(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/highPerfGpu"), false).toBool();
}
void SettingsBackend::setVersionHighPerfGpu(const QString& versionId, bool v)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/highPerfGpu"), v);
    s.sync();
}

// ── 启动细节（版本级覆盖，2026-08-08：对齐主流启动器实现 VersionAdvanceGC/VersionServerEnter）──

int SettingsBackend::versionGcMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/gcMode"), 0).toInt();
}
void SettingsBackend::setVersionGcMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/gcMode"), mode);
    s.sync();
}
int SettingsBackend::versionProcessPriorityMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/priorityMode"), 0).toInt();
}
void SettingsBackend::setVersionProcessPriorityMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/priorityMode"), qBound(0, mode, 1));
    s.sync();
}
int SettingsBackend::versionProcessPriority(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return qBound(0, s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/priority"), 1).toInt(), 2);
}
void SettingsBackend::setVersionProcessPriority(const QString& versionId, int v)
{
    if (!isSafeVersionId(versionId)) return;
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/priority"), qBound(0, v, 2));
    s.sync();
}

QString SettingsBackend::versionAutoJoinServer(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/autoJoinServer"), QString()).toString();
}
void SettingsBackend::setVersionAutoJoinServer(const QString& versionId, const QString& addr)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/autoJoinServer"), addr);
    s.sync();
}

// ── 全屏/窗口标题/命令 版本级（mode 语义同 highPerfGpu：0=跟随全局 1=版本覆盖）──

int SettingsBackend::versionFullscreenMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/fullscreenMode"), 0).toInt();
}
void SettingsBackend::setVersionFullscreenMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/fullscreenMode"), mode);
    s.sync();
}
bool SettingsBackend::versionFullscreen(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/fullscreen"), false).toBool();
}
void SettingsBackend::setVersionFullscreen(const QString& versionId, bool v)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/fullscreen"), v);
    s.sync();
}
int SettingsBackend::versionWindowTitleMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/windowTitleMode"), 0).toInt();
}
void SettingsBackend::setVersionWindowTitleMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/windowTitleMode"), mode);
    s.sync();
}
QString SettingsBackend::versionWindowTitle(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/windowTitle"), QString()).toString();
}
void SettingsBackend::setVersionWindowTitle(const QString& versionId, const QString& v)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/windowTitle"), v);
    s.sync();
}
int SettingsBackend::versionPreLaunchMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/preLaunchMode"), 0).toInt();
}
void SettingsBackend::setVersionPreLaunchMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/preLaunchMode"), mode);
    s.sync();
}
QString SettingsBackend::versionPreLaunchCommand(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/preLaunchCommand"), QString()).toString();
}
void SettingsBackend::setVersionPreLaunchCommand(const QString& versionId, const QString& v)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/preLaunchCommand"), v);
    s.sync();
}
int SettingsBackend::versionPostExitMode(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/postExitMode"), 0).toInt();
}
void SettingsBackend::setVersionPostExitMode(const QString& versionId, int mode)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/postExitMode"), mode);
    s.sync();
}
QString SettingsBackend::versionPostExitCommand(const QString& versionId) const
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    return s.value(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/postExitCommand"), QString()).toString();
}
void SettingsBackend::setVersionPostExitCommand(const QString& versionId, const QString& v)
{
    if (!isSafeVersionId(versionId)) return;   // 防键空间污染 / 路径越界
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("versionLaunch/") + versionId + QStringLiteral("/postExitCommand"), v);
    s.sync();
}

// 设置导入导出（exportSettingsToFile / importSettingsFromFile / exportSettingsPreview）
// 已于 2026-11-10 整体删除：功能几乎不用，且导入路径是真实攻击面 ——
// 黑名单只过滤 token/secret/password/key/beta，launch/preLaunchCommand 会被原样写入 QSettings，
// 重启后由 Launcher::runPreLaunchCommand() 经 cmd.exe /c 执行（导入一份 .ini = 任意命令执行）。
// 需要迁移配置时另做「受控」方案。


// ============================================================
// ============================================================
void SettingsBackend::setAutoJoinServer(const QString& v)
{
    const QString t = v.trimmed();
    if (!t.isEmpty() && !isSafeServerAddress(t)) {
        // 拒绝而不是静默存下：该值会拼进游戏命令行 "--server <addr>"，
        // 允许空格/引号/-- 就等于允许给游戏塞额外参数。
        qCWarning(logUI) << QStringLiteral("[设置] 拒绝非法自动进服地址: ") << t;
        emit logMessage(QStringLiteral("\u26a0 自动进服地址只接受 host 或 host:port"));
        return;
    }
    if (m_autoJoinServer == t) return;
    m_autoJoinServer = t;
    saveSettings();
    emit launchDetailChanged();
}

void SettingsBackend::setSavedWindowSize(int width, int height)
{
    if (width <= 0 || height <= 0) width = height = 0;
    if (m_savedWindowWidth == width && m_savedWindowHeight == height) return;
    m_savedWindowWidth = width;
    m_savedWindowHeight = height;
    QSettings settings;
    settings.setValue(QStringLiteral("general/windowWidth"), width);
    settings.setValue(QStringLiteral("general/windowHeight"), height);
    emit savedWindowSizeChanged();
}

void SettingsBackend::setEmbeddedLoginEnabled(bool v)
{
    if (m_embeddedLoginEnabled != v) {
        m_embeddedLoginEnabled = v;
        saveSettings();
        emit embeddedLoginChanged();
    }
}

// ============================================================
// Isolation (delegates to VersionManager later)
// ============================================================

void SettingsBackend::setMinecraftDir(const QString& dir)
{
    if (m_gameDir != dir && !dir.isEmpty()) {
        m_gameDir = dir;
        m_isolation->setGameDir(dir);
        QDir().mkpath(m_gameDir + QStringLiteral("/versions"));
        QDir().mkpath(m_gameDir + QStringLiteral("/libraries"));
        QDir().mkpath(m_gameDir + QStringLiteral("/assets"));
        emit gameDirChanged();
        emit logMessage(tr("游戏目录已设置: %1").arg(m_gameDir));
    }
}

void SettingsBackend::migrateVersionToIsolated(const QString& versionId)
{
    bool ok = m_isolation->migrateToIsolated(versionId);
    if (ok) {
        emit logMessage(tr("版本 %1 已迁移到隔离模式").arg(versionId));
    } else {
        emit logMessage(tr("版本 %1 迁移失败：未找到版本 JSON").arg(versionId));
    }
}

QString SettingsBackend::getVersionGameDir(const QString& versionId) const
{
    return m_isolation->getVersionGameDir(versionId);
}

void SettingsBackend::setIsolationGameDir(const QString& dir)
{
    m_isolation->setGameDir(dir);
    // 与 setMinecraftDir 保持同一份目录：两处都会在启动时被调用，
    // 任意一处改了都要让 QML 的 gameDir 跟着变（设置页要显示这个路径）。
    if (!dir.isEmpty() && m_gameDir != dir) {
        m_gameDir = dir;
        emit gameDirChanged();
    }
}

// ============================================================
// Path Operations
// ============================================================

void SettingsBackend::openGameDir()
{
    QDir().mkpath(m_gameDir);
    QDesktopServices::openUrl(QUrl::fromLocalFile(m_gameDir));
}

bool SettingsBackend::openVersionDir(const QString& versionId)
{
    const QString d = m_gameDir + QStringLiteral("/versions/") + versionId;
    // 版本不存在（无版本 JSON）时拒绝打开——不再 mkpath 自动创建空文件夹
    // （用户对不存在的版本点快捷入口会凭空生成垃圾目录）
    if (!QFileInfo::exists(d + QStringLiteral("/") + versionId + QStringLiteral(".json"))) {
        qCWarning(logApp) << "[openVersionDir] 版本不存在，拒绝打开/创建:" << d;
        return false;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(d));
    return true;
}

// Windows 的 junction 也是 reparse point，不能按普通目录递归处理。
static bool isDeletionLink(const QFileInfo& entry)
{
#ifdef Q_OS_WIN
    const QString path = QDir::toNativeSeparators(entry.absoluteFilePath());
    const DWORD attributes = GetFileAttributesW(reinterpret_cast<LPCWSTR>(path.utf16()));
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    return entry.isSymLink();
#endif
}

static bool removeVersionEntry(const QFileInfo& entry)
{
    const QString path = entry.absoluteFilePath();
    if (isDeletionLink(entry)) {
#ifdef Q_OS_WIN
        const QString nativePath = QDir::toNativeSeparators(path);
        const auto* name = reinterpret_cast<LPCWSTR>(nativePath.utf16());
        if (GetFileAttributesW(name) & FILE_ATTRIBUTE_DIRECTORY)
            return RemoveDirectoryW(name) != 0;
#endif
        return QFile::remove(path);
    }
    if (entry.isDir()) {
        const QFileInfoList children = QDir(path).entryInfoList(
            QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const QFileInfo& child : children)
            removeVersionEntry(child);
        return QDir().rmdir(path);
    }

    QFile file(path);
    if (file.remove()) return true;
    // 只对实例内的普通文件处理只读属性，绝不修改链接目标的权限。
    file.setPermissions(file.permissions() | QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return file.remove();
}

static QString deletionDirectoryKey(const QString& name)
{
#ifdef Q_OS_WIN
    return name.toCaseFolded();
#else
    return name;
#endif
}

QVariantMap SettingsBackend::checkVersionDeletion(const QString& versionId) const
{
    if (m_gameDir.isEmpty() || !isSafeVersionId(versionId))
        return {{QStringLiteral("status"), QStringLiteral("invalid")}};

    const QDir versions(m_gameDir + QStringLiteral("/versions"));
    const QFileInfoList entries = versions.entryInfoList(
        QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot);
    const auto target = std::find_if(entries.cbegin(), entries.cend(), [&](const QFileInfo& entry) {
        return entry.fileName() == versionId;
    });
    if (target == entries.cend())
        return {{QStringLiteral("status"), QStringLiteral("missing")}};
    if (isDeletionLink(*target))
        return {{QStringLiteral("status"), QStringLiteral("linked")}};

    // 与启动时的父版本解析顺序一致：先匹配目录同名 JSON，再按 JSON 的 id 查找。
    QHash<QString, QString> directVersions;
    QHash<QString, QString> directoryProfiles;
    QHash<QString, QString> jsonIds;
    QHash<QString, QSet<QString>> parentIds;
    for (const QFileInfo& entry : entries) {
        if (isDeletionLink(entry)) continue;
        const QString directory = entry.fileName();
        const QDir versionDir(entry.absoluteFilePath());
        const QString sameName = directory + QStringLiteral(".json");
        if (QFileInfo::exists(versionDir.filePath(sameName))) {
            directVersions.insert(deletionDirectoryKey(directory), directory);
            directoryProfiles.insert(deletionDirectoryKey(directory), directory);
        }

        const QStringList files = versionDir.entryList({QStringLiteral("*.json")}, QDir::Files);
        for (const QString& name : files) {
            QFile file(versionDir.filePath(name));
            if (!file.open(QIODevice::ReadOnly)) continue;
            const QJsonObject json = QJsonDocument::fromJson(file.readAll()).object();
            const QString id = json.value(QStringLiteral("id")).toString();
            if (!id.isEmpty() && !jsonIds.contains(id))
                jsonIds.insert(id, directory);
            if (!id.isEmpty() && json.contains(QStringLiteral("mainClass")) && json.contains(QStringLiteral("type")))
                directoryProfiles.insert(deletionDirectoryKey(directory), directory);
            const QString parent = json.value(QStringLiteral("inheritsFrom")).toString();
            if (!parent.isEmpty() && (!id.isEmpty() || name == sameName))
                parentIds[directory].insert(parent);
        }
    }

    // 从已知父版本扩展到所有直接、间接依赖它的实例；集合也能终止循环继承。
    QSet<QString> affected{versionId};
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto it = parentIds.cbegin(); it != parentIds.cend(); ++it) {
            if (affected.contains(it.key())) continue;
            for (const QString& parent : it.value()) {
                const QString key = deletionDirectoryKey(parent);
                const QString directory = directVersions.value(key, jsonIds.value(parent));
                // 参数和资源索引也会按目录内的有效版本 JSON 回退解析。
                if (affected.contains(directory) || affected.contains(directoryProfiles.value(key))) {
                    affected.insert(it.key());
                    changed = true;
                    break;
                }
            }
        }
    }
    affected.remove(versionId);
    QStringList dependents = affected.values();
    dependents.sort();
    return {{QStringLiteral("status"), dependents.isEmpty() ? QStringLiteral("ready") : QStringLiteral("dependent")},
            {QStringLiteral("dependents"), dependents}};
}

QVariantMap SettingsBackend::deleteVersion(const QString& versionId)
{
    // 确认弹窗打开后依赖关系可能发生变化，执行时重新检查。
    const QVariantMap plan = checkVersionDeletion(versionId);
    if (plan.value(QStringLiteral("status")).toString() != QStringLiteral("ready"))
        return plan;

    const QString path = QDir(m_gameDir + QStringLiteral("/versions")).absoluteFilePath(versionId);
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0) QThread::msleep(500);
        const QFileInfo entry(path);
        if (isDeletionLink(entry))
            return {{QStringLiteral("status"), QStringLiteral("linked")}};
        if (!entry.exists() || removeVersionEntry(entry)) {
            // assets / libraries 等资源可被其他实例共享，随实例删除时一律保留。
            emit logMessage(QStringLiteral("已删除版本: %1").arg(versionId));
            return {{QStringLiteral("status"), QStringLiteral("deleted")}};
        }
    }
    emit logMessage(QStringLiteral("无法完全删除版本目录: %1").arg(versionId));
    return {{QStringLiteral("status"), QStringLiteral("failed")}};
}

// ============================================================
// Private: findAllJava
// ============================================================

QVector<SettingsBackend::JavaInfo> SettingsBackend::findAllJava()
{
    QVector<JavaInfo> results;
    QSet<QString>     seenBinDirs;

    auto add = [&](const QString& p) { tryAddJavaResult(p, seenBinDirs, results); };

    // 1. JAVA_HOME + JDK_HOME
    QString javaHome = qEnvironmentVariable("JAVA_HOME");
    if (!javaHome.isEmpty()) add(findJavaInDir(javaHome));
    QString jdkHome = qEnvironmentVariable("JDK_HOME");
    if (!jdkHome.isEmpty() && jdkHome != javaHome) add(findJavaInDir(jdkHome));

    // 2. PATH ("where java")
    {
        QProcess proc;
        proc.start(QStringLiteral("where"), QStringList() << QStringLiteral("java"));
        proc.waitForFinished(5000);
        if (proc.exitCode() == 0) {
            QStringList lines = QString::fromLocal8Bit(
                proc.readAllStandardOutput()).split(QRegularExpression(QStringLiteral("[\\r\\n]")),
                                                    Qt::SkipEmptyParts);
            QSet<QString> seenPath;
            for (const auto& line : lines) {
                QString p = QDir::cleanPath(line.trimmed());
                if (p.isEmpty()) continue;
                QString dirLower = QDir::cleanPath(QFileInfo(p).absolutePath()).toLower();
                if (seenPath.contains(dirLower)) continue;
                seenPath.insert(dirLower);
                add(p);
            }
        }
    }

    // 2.5 启动器自带 java_cache（一键安装的便携 Java，用户应可在设置-Java 选用）
    {
        const QString cacheRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/java_cache");
        QDir cacheDir(cacheRoot);
        if (cacheDir.exists()) {
            for (const QString& sub : cacheDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                bool ok = false;
                sub.toInt(&ok);
                if (!ok) continue;
                const QString exe = cacheRoot + QStringLiteral("/") + sub + QStringLiteral("/bin/java.exe");
                if (QFile::exists(exe)) add(exe);
            }
        }
    }

    // 3. Scan common directories (recursive, up to 6 levels, parallel)
    {
        // Collect all valid root directories (expand env vars)
        QVector<QString> dirRoots;
        static const QRegularExpression varRe(QStringLiteral("%([^%]+)%"));
        for (const char* raw : COMMON_JAVA_DIRS) {
            QString searchDir = QString::fromLocal8Bit(raw);
            auto m = varRe.match(searchDir);
            if (m.hasMatch()) {
                QString val = qEnvironmentVariable(m.captured(1).toLocal8Bit());
                if (val.isEmpty()) continue;
                searchDir.replace(m.captured(0), val);
            }
            if (!QDir(searchDir).exists()) continue;
            dirRoots.append(searchDir);
        }

        // Parallel recursive scan (each root in its own thread)
        const int maxDepth = 6;
        std::mutex resultsMutex;
        std::vector<std::future<void>> dirFutures;
        for (const auto& root : dirRoots) {
            dirFutures.push_back(std::async(std::launch::async, [this, &root, &results, &seenBinDirs, &resultsMutex, maxDepth]() {
                QVector<JavaInfo> localResults;
                QSet<QString> localSeen;
                findJavaRecursive(root, maxDepth, 0, localSeen, localResults);
                if (!localResults.isEmpty()) {
                    std::lock_guard<std::mutex> lock(resultsMutex);
                    for (const auto& j : localResults) {
                        QString binDir = QDir::cleanPath(QFileInfo(j.path).absolutePath()).toLower();
                        if (seenBinDirs.contains(binDir)) continue;
                        seenBinDirs.insert(binDir);
                        results.append(j);
                    }
                }
            }));
        }
        for (auto& f : dirFutures) f.wait();
    }

    // 4. Windows Registry
#ifdef Q_OS_WIN
    const wchar_t* regPaths[] = {
        L"SOFTWARE\\JavaSoft\\JDK",
        L"SOFTWARE\\JavaSoft\\Java Runtime Environment",
        L"SOFTWARE\\Eclipse Adoptium\\JDK",
        L"SOFTWARE\\Eclipse Foundation\\JDK",
        L"SOFTWARE\\Microsoft\\JDK",
    };
    for (const auto* rp : regPaths) {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, rp, 0,
                          KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS)
            continue;
        DWORD idx = 0;
        wchar_t name[256];
        DWORD nameLen = 256;
        while (RegEnumKeyExW(hKey, idx, name, &nameLen,
                             nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            HKEY hSub;
            if (RegOpenKeyExW(hKey, name, 0, KEY_READ, &hSub) == ERROR_SUCCESS) {
                wchar_t home[512];
                DWORD sz = sizeof(home), type;
                if (RegQueryValueExW(hSub, L"JavaHome", nullptr, &type,
                                     reinterpret_cast<BYTE*>(home), &sz) == ERROR_SUCCESS
                    && type == REG_SZ) {
                    add(findJavaInDir(QString::fromWCharArray(home)));
                }
                RegCloseKey(hSub);
            }
            ++idx;
            nameLen = 256;
        }
        RegCloseKey(hKey);
    }
#endif

    // Filter out user-removed Java paths
    // 这份集合现在会在运行时被改写（用户点删除），而本函数跑在扫描线程里 ——
    // 必须先在锁里拷一份快照，否则 QSet 的并发读写是 UB。
    QSet<QString> removedSnapshot;
    {
        QMutexLocker locker(&m_javaListMutex);
        removedSnapshot = m_javaRemovedPaths;
    }
    results.erase(std::remove_if(results.begin(), results.end(),
        [&removedSnapshot](const JavaInfo& j) {
            return removedSnapshot.contains(QDir::cleanPath(QFileInfo(j.path).absolutePath()).toLower());
        }), results.end());

    return results;
}

// ============================================================
// Private Helpers
// ============================================================

QString SettingsBackend::findJavaInDir(const QString& dirPath)
{
    static const char* cands[] = { "bin/java.exe", "bin/javaw.exe", "java.exe", "javaw.exe" };
    for (const char* c : cands) {
        QString p = QDir::cleanPath(dirPath + QLatin1Char('/') + QString::fromLatin1(c));
        if (QFileInfo::exists(p)) return p;
    }
    return {};
}

bool SettingsBackend::tryAddJavaResult(const QString& exePath,
                                        QSet<QString>& seenBinDirs,
                                        QVector<JavaInfo>& out)
{
    if (exePath.isEmpty()) return false;
    QFileInfo fi(exePath);
    if (!fi.isFile()) return false;
    QString binDir = QDir::cleanPath(fi.absolutePath()).toLower();
    if (seenBinDirs.contains(binDir)) return false;
    JavaInfo info = getJavaInfo(exePath);
    if (info.major == 0) return false;
    seenBinDirs.insert(binDir);
    out.append(info);
    return true;
}

SettingsBackend::JavaInfo SettingsBackend::getJavaInfo(const QString& exePath, QString* reason,
                                                       const std::atomic_bool* cancelled)
{
    JavaInfo info;
    info.path = exePath;
    const auto fail = [reason](const QString& why) {
        if (reason) *reason = why;
    };

    if (!QFileInfo(exePath).isFile()) {
        fail(tr("文件不存在，或不是普通文件"));
        return info;
    }

    if (cancelled && cancelled->load()) return info;
    QProcess proc;
    proc.start(exePath, QStringList() << QStringLiteral("-version"));
    bool finished = false;
    if (cancelled) {
        QElapsedTimer timer;
        timer.start();
        while (!cancelled->load() && timer.elapsed() < 10000) {
            finished = proc.waitForFinished(100);
            if (finished || proc.state() == QProcess::NotRunning) break;
        }
    } else {
        finished = proc.waitForFinished(10000);
    }
    if (!finished || (cancelled && cancelled->load())) {
        proc.kill();
        proc.waitForFinished(1000);
        if (cancelled && cancelled->load()) return info;
        // 32 位 exe 在 64 位系统上会立刻退出 / 起不来，这里给一句更可行动的原因。
        fail(tr("运行 java -version 超时或无法启动（32 位 Java 在这个系统上跑不了，也可能文件已损坏）"));
        return info;
    }
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
        fail(tr("java -version 报致命错误（安装不完整或与其他 JDK 冲突）"));
        return info;
    }
    QString output = QString::fromLocal8Bit(proc.readAllStandardError());
    if (output.isEmpty()) output = QString::fromLocal8Bit(proc.readAllStandardOutput());
    if (output.isEmpty()) {
        fail(tr("java -version 没有输出（这个文件可能不是 Java 可执行文件）"));
        return info;
    }

    // 输出检查
    QString lower = output.toLower();
    if (lower.contains(QStringLiteral("/lib/ext exists"))) {
        qCWarning(logJava) << QStringLiteral("Java rejected (/lib/ext exists): %1").arg(exePath);
        fail(tr("Java 报 /lib/ext 错误（安装已损坏，或与其他 JDK 混装）"));
        return info;
    }
    if (lower.contains(QStringLiteral("a fatal error")) || lower.contains(QStringLiteral("error: "))) {
        qCWarning(logJava) << QStringLiteral("Java rejected (fatal error): %1").arg(exePath);
        fail(tr("java -version 报致命错误（安装不完整或与其他 JDK 冲突）"));
        return info;
    }
    // Reject 32-bit Java (MC needs 64-bit)
    if (!lower.contains(QStringLiteral("64-bit"))) {
        qCWarning(logJava) << QStringLiteral("Java rejected (not 64-bit): %1").arg(exePath);
        fail(tr("这不是 64 位 Java（Minecraft 需要 64 位运行时）"));
        return info;
    }

    QRegularExpression re(QStringLiteral("version\\s+\"([^\"]+)\""));
    auto match = re.match(output);
    if (!match.hasMatch()) {
        QRegularExpression re2(QStringLiteral("version\\s+(\\S+)"));
        match = re2.match(output);
    }
    if (!match.hasMatch()) {
        fail(tr("无法从 java -version 的输出里解析出版本号"));
        return info;
    }
    info.version = match.captured(1);
    info.major = parseMajorVersion(info.version);
    if (info.major <= 0) {
        fail(tr("Java 版本号无法识别: %1").arg(info.version));
        return info;
    }
    return info;
}

int SettingsBackend::parseMajorVersion(const QString& versionStr)
{
    QString n = versionStr;
    n.replace(QLatin1Char('_'), QLatin1Char('.'));
    QStringList parts = n.split(QLatin1Char('.'));
    if (parts.isEmpty()) return 0;
    if (parts.size() >= 2 && parts[0] == QStringLiteral("1")) {
        bool ok; int v = parts[1].toInt(&ok); return ok ? v : 0;
    }
    bool ok; int v = parts[0].toInt(&ok); return ok ? v : 0;
}

int SettingsBackend::autoLangModeComboIndex() const
{
    int idx = m_autoLangMode == 0 ? 2 : (m_autoLangMode == 2 ? 1 : 0);
    qCInfo(logApp) << QStringLiteral("[autoLang] QML reads mode=%1 → comboIdx=%2").arg(m_autoLangMode).arg(idx);
    return idx;
}

void SettingsBackend::setAutoLangMode(int mode)
{
    if (mode < 0 || mode > 2) return;
    if (mode == m_autoLangMode) return;
    qCInfo(logApp) << QStringLiteral("[autoLang] saving mode=%1 (was %2)").arg(mode).arg(m_autoLangMode);
    m_autoLangMode = mode;
    saveSettings();
    emit autoLangModeChanged();
}

void SettingsBackend::setLanguageIndex(int idx)
{
    if (idx < 0 || idx > 3) return;
    if (idx == m_languageIndex) return;
    m_languageIndex = idx;
    saveSettings();
    emit languageChanged();
}

// ============================================================
// findJavaRecursive -- recursively search a directory tree for Java
// ============================================================

void SettingsBackend::findJavaRecursive(const QString& dirPath, int maxDepth,
                                         int currentDepth,
                                         QSet<QString>& seenBinDirs,
                                         QVector<JavaInfo>& results)
{
    if (currentDepth > maxDepth) return;
    QDir d(dirPath);
    if (!d.exists()) return;

    // Check current directory for java.exe/javaw.exe
    QString javaPath = findJavaInDir(dirPath);
    if (!javaPath.isEmpty()) {
        QFileInfo fi(javaPath);
        QString binDir = QDir::cleanPath(fi.absolutePath()).toLower();
        if (!isJavaSpecialPath(binDir)) {
            tryAddJavaResult(javaPath, seenBinDirs, results);
        }
    }

    // Recurse into subdirectories (skip reparse points / symlinks to avoid loops)
    const auto entries = d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const auto& entry : entries) {
        if (entry.isSymLink() || entry.isShortcut()) continue;
        // Skip Windows special directories that won't contain Java
        QString lowerName = entry.fileName().toLower();
        if (lowerName == "system32" || lowerName == "syswow64" || lowerName == "windows") continue;
        findJavaRecursive(entry.absoluteFilePath(), maxDepth, currentDepth + 1,
                          seenBinDirs, results);
    }
}

// ============================================================
// isJavaSpecialPath -- filter out known bogus/dangling Java paths
// ============================================================

bool SettingsBackend::isJavaSpecialPath(const QString& binDir) const
{
    QString lower = binDir.toLower();
    return lower.contains("java8path_target_")
        || lower.contains("javapath_target_")
        || lower.contains("javatmp")
        || lower.contains("system32")
        || lower.contains("syswow64");
}

// ============================================================
// isPathInCandidateDir -- check if path is inside our known JDK dirs
// ============================================================

bool SettingsBackend::isPathInCandidateDir(const QString& binDir) const
{
    QString lower = binDir.toLower();
    static const QRegularExpression varRe(QStringLiteral("%([^%]+)%"));
    for (const char* raw : COMMON_JAVA_DIRS) {
        QString searchDir = QString::fromLocal8Bit(raw);
        auto m = varRe.match(searchDir);
        if (m.hasMatch()) {
            QString val = qEnvironmentVariable(m.captured(1).toLocal8Bit());
            if (val.isEmpty()) continue;
            searchDir.replace(m.captured(0), val);
        }
        if (lower.startsWith(searchDir.toLower())) {
            int sl = searchDir.length();
            if (lower.length() == sl || lower[sl] == QLatin1Char('\\') || lower[sl] == QLatin1Char('/'))
                return true;
        }
    }
    return false;
}

// ============================================================

// ============================================================
// persistedJavaList -- return persisted list (QML access)
// ============================================================

QVariantList SettingsBackend::persistedJavaList()
{
    return availableJavaList();
}

// ============================================================
// loadJavaList -- restore persisted Java list from QSettings
// ============================================================

void SettingsBackend::loadJavaList()
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());

    // Load removed paths
    QStringList removed = s.value(QStringLiteral("java/removedPaths")).toStringList();
    m_javaRemovedPaths.clear();
    for (const auto& p : removed) m_javaRemovedPaths.insert(p.toLower());

    // 手动添加的外部 Java（新键 java/userPaths）—— 每次启动都要重新读，
    // 它是「重启后还在」的唯一真源；文件暂时不在也保留（外接盘/网络盘场景）。
    loadJavaUserPaths();

    // Load scanned Java list（既有键 java/list/*，语义不变：只有扫描发现的项）
    m_scannedJavaList.clear();
    int count = s.value(QStringLiteral("java/listCount"), 0).toInt();
    if (count > 0) {
        for (int i = 0; i < count; ++i) {
            QString prefix = QStringLiteral("java/list/%1/").arg(i);
            JavaInfo j;
            j.path = s.value(prefix + QStringLiteral("path")).toString();
            j.version = s.value(prefix + QStringLiteral("version")).toString();
            j.major = s.value(prefix + QStringLiteral("major"), 0).toInt();
            if (!j.path.isEmpty() && QFileInfo::exists(j.path)) {
                m_scannedJavaList.append(j);
            }
        }
    }

    // 合并两个来源 → m_cachedJavaList（唯一列表，UI 与匹配器都读它）
    rebuildJavaList();

    // ── 老配置一次性迁移（单 Java 时代 → 多 Java）──
    // 旧版本只有唯一路径 java/path，而且它可能指向扫描范围之外的 JDK（手工浏览加的）。
    // 不补进列表的话，UI 上「当前 Java」有值却没有任何一行被选中，用户重扫/切走后就
    // 再也找不回来 —— 这正是「重新扫描会丢掉手动加的路径」的根因。
    // 只在启动加载时做一次（之后靠 java/userPaths 存活），不在每次 rebuild 里做：
    // 否则「选中一条扫描项」也会把它变成手动项，用户会看到凭空多出来的「手动」标记。
    bool scannedHasCurrent = false;
    if (!m_javaPath.isEmpty()) {
        const QString curBin = javaPathKey(QFileInfo(m_javaPath).absolutePath());
        for (const JavaInfo& j : m_scannedJavaList) {
            if (javaPathKey(QFileInfo(j.path).absolutePath()) == curBin) { scannedHasCurrent = true; break; }
        }
    }
    if (!m_javaPath.isEmpty() && QFileInfo::exists(m_javaPath)
        && !isManualJavaPath(m_javaPath) && !scannedHasCurrent) {
        JavaInfo legacy;
        legacy.path    = m_javaPath;
        legacy.version = m_javaVersion;
        legacy.major   = m_javaMajor;
        if (legacy.major == 0) legacy = getJavaInfo(m_javaPath);
        if (legacy.major > 0) {
            addJavaPathInternal(legacy);
            saveJavaUserPaths();
            qCInfo(logJava) << QStringLiteral("[Java] 已把旧配置里的 Java 并入手动列表: %1")
                                   .arg(legacy.path);
            rebuildJavaList();   // ← 必须放在 addJavaPathInternal 之后，否则列表里还是缺这一项
        }
    }
}

// ============================================================
// saveJavaList -- persist **scan results** to QSettings（java/list/*）
// ============================================================
// ⚠ 只应传扫描结果：手动项有独立键 java/userPaths。把合并列表写进 java/list/*
// 会让老版本启动器把用户手动加的 Java 当成「扫描发现的」，语义就此混淆。

void SettingsBackend::saveJavaList(const QVector<JavaInfo>& list)
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    s.setValue(QStringLiteral("java/listCount"), list.size());
    for (int i = 0; i < list.size(); ++i) {
        QString prefix = QStringLiteral("java/list/%1/").arg(i);
        s.setValue(prefix + QStringLiteral("path"), list[i].path);
        s.setValue(prefix + QStringLiteral("version"), list[i].version);
        s.setValue(prefix + QStringLiteral("major"), list[i].major);
    }
}

// ============================================================
// 外观页：启动页背景图库 + 配色方案（2026-11-13）
// ============================================================
// 设计要点：
//   • **图库模型**：内置默认图 + 每一张用户导入的图，各存一份 path 与取景
//     （zoom / cropX / cropY）。切换只是改 active，谁也不清空谁 ——
//     「导入一张新图 → 切回默认 → 再切回来」，图和取景都还在。
//     旧实现是「一个路径 + 一套取景」，切回默认就 clear() 掉路径，图就"丢"了（影报的 bug）。
//   • 导入的图复制进数据目录（custom_bg/bg_<sha1>.<ext>），原图被移动/删除也不影响。
//   • 内置图走 qrc，不占磁盘；customBg/path 等旧 key 只读一次做迁移。
//   • 取景公式在渲染侧（SBgImage）统一：cover × zoom，再把 crop 中心对齐到框内，
//     启动页与外观页预览共用，避免"预览和实际不一样"。
namespace {
constexpr const char* kDefaultBgId = "aurora";

// 随包发布的启动页背景（2026-11-14 影提供的一批）。
// 顺序 = 外观页里的展示顺序；第一项必须是默认极光（图库第 0 位、兜底都用它）。
// 名字用 QT_TR_NOOP 包起来，实际取值时才 tr() —— 这样 lupdate 能提取，切语言也能跟着变。
struct BuiltinBgDef {
    const char* id;
    const char* source;
    const char* name;
};
constexpr BuiltinBgDef kBuiltinBgs[] = {
    { "aurora",       "qrc:/ui/stage-aurora.jpg",      QT_TR_NOOP("极光（默认）") },
    { "fangcun",      "qrc:/ui/stage-fangcun.jpg",     QT_TR_NOOP("方寸") },
    { "shanhe",       "qrc:/ui/stage-shanhe.jpg",      QT_TR_NOOP("山河") },
    { "linlan",       "qrc:/ui/stage-linlan.jpg",      QT_TR_NOOP("林澜") },
    { "weijian-2",    "qrc:/ui/stage-weijian-2.jpg",   QT_TR_NOOP("未见 二") },
    { "weijian-4",    "qrc:/ui/stage-weijian-4.jpg",   QT_TR_NOOP("未见 四") },
    { "weijian-6",    "qrc:/ui/stage-weijian-6.jpg",   QT_TR_NOOP("未见 六") },
    { "jiguang",      "qrc:/ui/stage-jiguang.jpg",     QT_TR_NOOP("寂光") },
    { "yuwen-1",      "qrc:/ui/stage-yuwen-1.jpg",     QT_TR_NOOP("余温 一") },
    { "yuwen-2",      "qrc:/ui/stage-yuwen-2.jpg",     QT_TR_NOOP("余温 二") },
    { "city-2",       "qrc:/ui/stage-city-2.jpg",      QT_TR_NOOP("城市建筑 二") },
    { "city-4",       "qrc:/ui/stage-city-4.jpg",      QT_TR_NOOP("城市建筑 四") },
    { "citywalk-6",   "qrc:/ui/stage-citywalk-6.jpg",  QT_TR_NOOP("城市漫步 六") },
    { "jingmi",       "qrc:/ui/stage-jingmi.jpg",      QT_TR_NOOP("静谧") },
};
} // namespace

void SettingsBackend::saveBgLibraryTo(QSettings& s)
{
    QJsonArray arr;
    for (const BgImage& img : m_bgImages) {
        // 内置图不写 path（永远走 qrc），导入图必须带 path
        if (!img.builtin && !QFile::exists(img.path)) continue;
        QJsonObject o;
        o.insert(QStringLiteral("id"), img.id);
        o.insert(QStringLiteral("name"), img.name);
        o.insert(QStringLiteral("path"), img.builtin ? QString() : img.path);
        o.insert(QStringLiteral("builtin"), img.builtin);
        o.insert(QStringLiteral("zoom"), img.zoom);
        o.insert(QStringLiteral("cropX"), img.cropX);
        o.insert(QStringLiteral("cropY"), img.cropY);
        arr.append(o);
    }
    s.setValue(QStringLiteral("customBg/library"),
               QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact)));
    s.setValue(QStringLiteral("customBg/active"), m_activeBgId);
}

void SettingsBackend::saveBgLibrary()
{
    QSettings s(QCoreApplication::organizationName(),
                QCoreApplication::applicationName());
    saveBgLibraryTo(s);
}

int SettingsBackend::indexOfBg(const QString& id) const
{
    for (int i = 0; i < m_bgImages.size(); ++i)
        if (m_bgImages.at(i).id == id) return i;
    return -1;
}

void SettingsBackend::ensureBgLibrary()
{
    // 去重：同一个文件只保留一条。
    // 旧数据迁移用的 id 是「路径 sha1」，而 importBgFile 用的是「内容 sha1」，
    // 两者对同一张图会算出不同 id → 图库里会凭空多出一张一模一样的卡片（实测出现过）。
    // 这里按绝对路径归并，优先保留当前正在用的那一条。
    {
        QHash<QString, int> firstByPath;
        for (int i = 0; i < m_bgImages.size(); ) {
            if (m_bgImages.at(i).builtin) { ++i; continue; }
            const QString key = QFileInfo(m_bgImages.at(i).path).absoluteFilePath();
            if (!firstByPath.contains(key)) { firstByPath.insert(key, i); ++i; continue; }
            const int prev = firstByPath.value(key);
            if (m_bgImages.at(i).id == m_activeBgId) {
                m_bgImages.removeAt(prev);
                firstByPath[key] = i - 1;
            } else {
                m_bgImages.removeAt(i);
            }
        }
    }

    // ── 内置图库同步（2026-11-14）──
    // 随包发布的图都在 kBuiltinBgs 表里，这里按表把图库对齐：
    //   ① 缺的补上 —— 老用户升级后也能看到新图（图库存在 QSettings 里，不会自动出现）；
    //   ② 名字每次按当前语言重算 —— 不能沿用上次存进 JSON 的旧语言版本；
    //   ③ 表里已删除的图不再留死卡片。
    // 内置图永远排在最前、顺序与表一致；导入的图保持原顺序跟在后面。
    {
        QSet<QString> keep;
        for (const BuiltinBgDef& d : kBuiltinBgs) keep.insert(QString::fromLatin1(d.id));
        for (int i = m_bgImages.size() - 1; i >= 0; --i) {
            if (m_bgImages.at(i).builtin && !keep.contains(m_bgImages.at(i).id))
                m_bgImages.removeAt(i);
        }
        int slot = 0;
        for (const BuiltinBgDef& d : kBuiltinBgs) {
            const QString id = QString::fromLatin1(d.id);
            int at = indexOfBg(id);
            if (at < 0) {
                BgImage img;
                img.id = id;
                img.builtin = true;
                m_bgImages.insert(slot, img);   // 新图先插到位，随后统一填字段
                at = slot;
            }
            BgImage& img = m_bgImages[at];
            img.builtin = true;
            img.source  = QString::fromLatin1(d.source);
            img.name    = tr(d.name);
            if (at != slot) m_bgImages.move(at, slot);
            ++slot;
        }
    }

    if (m_activeBgId.isEmpty() || indexOfBg(m_activeBgId) < 0)
        m_activeBgId = m_bgImages.first().id;
}

SettingsBackend::BgImage SettingsBackend::activeBg() const
{
    const int i = indexOfBg(m_activeBgId);
    if (i >= 0) return m_bgImages.at(i);
    // 兜底：空图库也给一张内置默认（调用方拿到的永远是合法值，不会出现 zoom=0 之类的死状态）
    BgImage def;
    def.id      = QString::fromLatin1(kDefaultBgId);
    def.name    = tr("极光（默认）");
    def.source  = QStringLiteral("qrc:/ui/stage-aurora.jpg");
    def.builtin = true;
    return def;
}

void SettingsBackend::setActiveView(qreal zoom, qreal cx, qreal cy)
{
    const int i = indexOfBg(m_activeBgId);
    if (i < 0) return;
    BgImage& img = m_bgImages[i];
    img.zoom  = qBound(1.0, zoom, 4.0);
    img.cropX = qBound(0.0, cx, 1.0);
    img.cropY = qBound(0.0, cy, 1.0);
    saveBgLibrary();
    emit customBgChanged();
}

QString SettingsBackend::importBgFile(const QString& path)
{
    ensureBgLibrary();
    if (path.isEmpty()) return QString();

    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        qCWarning(logUI) << QStringLiteral("[外观] 背景图不存在: %1").arg(path);
        return QString();
    }
    // 只接受 Qt 能解码的图片（审计 SET-04）：图库条目会直接铺满整屏启动页，
    // 非图片文件（.txt / 压缩包 / 改错后缀）原先会被原样复制进 custom_bg 并设为当前图，
    // 结果是「导入成功」却得到一张永远解不出来的背景，启动日志刷
    // "QML QQuickImage: Error decoding ... Unsupported image format"，用户看不出哪里错了。
    {
        QImageReader probe(path);
        if (!probe.canRead()) {
            qCWarning(logUI) << QStringLiteral("[外观] 不是可解码的图片，拒绝导入: %1 (%2)")
                                    .arg(path, probe.errorString());
            return QString();
        }
    }

    // 已经导入过同一张图（按内容 sha1 判定）就直接激活它，不重复占磁盘
    QByteArray digest;
    {
        QFile f(path);
        if (f.open(QIODevice::ReadOnly)) {
            QCryptographicHash h(QCryptographicHash::Sha1);
            h.addData(&f);
            digest = h.result();
        }
    }
    const QString id = QStringLiteral("u:") + QString::fromLatin1(digest.toHex());
    const int dup = indexOfBg(id);
    if (dup >= 0) {
        m_activeBgId = id;
        saveBgLibrary();
        emit bgLibraryChanged();
        emit customBgChanged();
        qCInfo(logUI) << QStringLiteral("[外观] 复用已导入的背景: %1").arg(path);
        return id;
    }

    // 复制进数据目录，原图被移动/删除都不影响显示
    QString ext = fi.suffix().isEmpty() ? QStringLiteral("png") : fi.suffix().toLower();
    const QString destDir = m_bgStorageDir.isEmpty()
            ? (QCoreApplication::applicationDirPath() + QStringLiteral("/../data/custom_bg"))
            : m_bgStorageDir;
    QDir().mkpath(destDir);
    const QString dest = destDir + QStringLiteral("/bg_")
                         + (digest.isEmpty() ? QStringLiteral("x") : QString::fromLatin1(digest.toHex()))
                         + QStringLiteral(".") + ext;

    QString stored = path;
    if (QFile::exists(dest) || QFile::copy(path, dest)) {
        stored = dest;
    } else {
        // 复制失败就退回原路径：图还能显示，只是原图被移走会裂
        qCWarning(logUI) << QStringLiteral("[外观] 背景图复制失败，使用原路径: %1").arg(path);
    }

    BgImage img;
    img.id      = id;
    img.name    = fi.fileName();
    img.path    = stored;
    img.source  = QUrl::fromLocalFile(stored).toString();
    img.zoom    = 1.0;   // 新图默认 100%，不影响其它图已经调好的取景
    img.cropX   = 0.5;
    img.cropY   = 0.5;
    m_bgImages.append(img);
    m_activeBgId = id;
    saveBgLibrary();
    emit bgLibraryChanged();
    emit customBgChanged();
    qCInfo(logUI) << QStringLiteral("[外观] 导入背景: %1 -> %2").arg(path, stored);
    return id;
}

QVariantList SettingsBackend::bgPresets() const
{
    const_cast<SettingsBackend*>(this)->ensureBgLibrary();
    QVariantList out;
    for (const BgImage& img : m_bgImages) {
        out.append(QVariantMap{
            { QStringLiteral("id"),      img.id },
            { QStringLiteral("name"),    img.name },
            { QStringLiteral("source"),  img.source },
            { QStringLiteral("builtin"), img.builtin },
            { QStringLiteral("active"),  img.id == m_activeBgId },
            { QStringLiteral("zoom"),    img.zoom },
            { QStringLiteral("cropX"),   img.cropX },
            { QStringLiteral("cropY"),   img.cropY }
        });
    }
    return out;
}

void SettingsBackend::applyBgPreset(const QString& presetId)
{
    ensureBgLibrary();
    QString id = presetId;
    if (id.isEmpty() || indexOfBg(id) < 0) {
        qCWarning(logUI) << QStringLiteral("[外观] 未知背景 id: %1，回落到默认").arg(presetId);
        id = m_bgImages.first().id;
    }
    if (m_activeBgId == id) return;   // 已经是它：不动取景，也不惊动 UI
    // **只改 active**：不碰任何一张图的 path / 取景，所以切走再切回来还是原样
    m_activeBgId = id;
    saveBgLibrary();
    emit bgLibraryChanged();
    emit customBgChanged();
    qCInfo(logUI) << QStringLiteral("[外观] 切换背景 -> %1").arg(id);
}

bool SettingsBackend::chooseBgImage()
{
    const QString file = QFileDialog::getOpenFileName(
        nullptr, tr("选择启动页背景图片"), QString(),
        tr("图片 (*.png *.jpg *.jpeg *.webp *.bmp)"));
    if (file.isEmpty()) return false;
    return !importBgFile(file).isEmpty();
}

void SettingsBackend::restoreDefaultBg()
{
    ensureBgLibrary();
    // 只切回默认图，**不删任何导入的图**（它们的 path/取景都还留在图库里）
    applyBgPreset(m_bgImages.first().id);
}

void SettingsBackend::resetBgView()
{
    // 只复位「当前这张图」的取景，其它图的取景不动
    setActiveView(1.0, 0.5, 0.5);
}

void SettingsBackend::removeBgImage(const QString& id)
{
    ensureBgLibrary();
    const int i = indexOfBg(id);
    if (i < 0 || m_bgImages.at(i).builtin) return;   // 内置图不可删

    const BgImage img = m_bgImages.at(i);
    m_bgImages.removeAt(i);

    // 只删我们自己复制进数据目录的副本，绝不碰用户原图
    const QString dirPath = m_bgStorageDir.isEmpty()
            ? (QCoreApplication::applicationDirPath() + QStringLiteral("/../data/custom_bg"))
            : m_bgStorageDir;
    const QString dirCanonical = QFileInfo(dirPath).canonicalFilePath();
    const QString fileCanonical = QFileInfo(img.path).canonicalFilePath();
    if (!fileCanonical.isEmpty() && !dirCanonical.isEmpty()
        && fileCanonical.startsWith(dirCanonical)) {
        QFile::remove(fileCanonical);
    }

    if (m_activeBgId == id) m_activeBgId = m_bgImages.first().id;
    saveBgLibrary();
    emit bgLibraryChanged();
    emit customBgChanged();
    qCInfo(logUI) << QStringLiteral("[外观] 移除背景: %1").arg(id);
}

void SettingsBackend::setColorScheme(const QString& scheme)
{
    QString next = (scheme == QStringLiteral("light")) ? QStringLiteral("light")
                                                         : QStringLiteral("dark");
    // 白色方案暂时下线：即使 QML/外部传了 light 也只落到 dark（单一入口，避免绕过）
    if (!kEnableLightScheme) next = QStringLiteral("dark");
    if (m_colorScheme == next) return;
    m_colorScheme = next;
    saveSettings();
    emit colorSchemeChanged();
    qCInfo(logUI) << QStringLiteral("[外观] 配色方案 = %1").arg(m_colorScheme);
}

void SettingsBackend::setAnimSpeed(qreal speed)
{
    // 单一入口夹紧：QML 滑块、外部脚本、旧配置都从这里过。
    // 0.25 下限的理由见头文件：0 会让 shimmer / 不确定进度条静止成一张图。
    const qreal next = qBound(0.25, speed, 3.0);
    if (qFuzzyCompare(m_animSpeed, next)) return;
    m_animSpeed = next;
    saveSettings();
    emit animSpeedChanged();
    qCInfo(logUI) << QStringLiteral("[外观] 动画速度 = %1x").arg(m_animSpeed);
}

} // namespace ShadowLauncher
