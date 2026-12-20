// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#include "crash_detector.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QTextStream>
#include <QRegularExpression>
#include <QSet>
#include <QHash>
#include <QMap>
#include <QStandardPaths>
#include <QDateTime>
#include <private/qzipwriter_p.h>

#include "../utils/logger.h"

namespace ShadowLauncher {

// ============================================================
// CrashReport → QVariantMap
// ============================================================

QVariantMap CrashReport::toVariantMap() const
{
    QVariantMap report;
    report[QStringLiteral("type")] = type;
    report[QStringLiteral("reason")] = reason;
    report[QStringLiteral("description")] = description;
    report[QStringLiteral("suspectedMods")] = suspectedMods;
    report[QStringLiteral("filePath")] = filePath;
    report[QStringLiteral("timestamp")] = timestamp.isValid()
        ? timestamp.toString(Qt::ISODate) : QString{};
    report[QStringLiteral("isValid")] = isValid;
    report[QStringLiteral("suggestions")] = suggestions;
    report[QStringLiteral("matchedRules")] = matchedRules;
    report[QStringLiteral("collectedLogs")] = collectedLogs;
    report[QStringLiteral("jvmOutput")] = jvmOutput;
    report[QStringLiteral("reportFilePath")] = reportFilePath;
    report[QStringLiteral("exportDir")] = exportDir;
    report[QStringLiteral("reportTooLong")] = reportTooLong;
    report[QStringLiteral("possibleCauses")] = possibleCauses;
    report[QStringLiteral("causeDetails")] = causeDetails;
    report[QStringLiteral("inferenceFallback")] = inferenceFallback;
    report[QStringLiteral("hasInference")] = !possibleCauses.isEmpty();
    report[QStringLiteral("gameVersion")] = gameVersion;
    report[QStringLiteral("exitCode")] = exitCode;
    report[QStringLiteral("exitCrashed")] = exitCrashed;
    report[QStringLiteral("exitCodeKnown")] = exitCodeKnown;
    report[QStringLiteral("processAlive")] = processAlive;
    report[QStringLiteral("runtime")] = runtime;
    report[QStringLiteral("exitSummary")] = exitSummary;
    return report;
}

// ============================================================
// Constructor
// ============================================================

CrashDetector::CrashDetector(QObject* parent)
    : QObject(parent)
{
}

// ============================================================
// Rule engine (ported from 主流启动器 CrashReportAnalyzer)
// ============================================================

QList<CrashRule> CrashDetector::rules()
{
    // NOTE: regexes are QRegularExpression (PCRE) syntax, compatible with
    // the Java patterns used in 主流启动器's CrashReportAnalyzer.
    static const QList<CrashRule> kRules = {
        { QStringLiteral("DEBUG_CRASH"),
          QStringLiteral(R"(Manually triggered debug crash)"),
          {},
          tr("这是由游戏内调试快捷键（默认长按 F3+C 约 10 秒）手动触发的调试崩溃，并非游戏或模组故障。正常重新启动游戏即可。"),
          tr("手动触发的调试崩溃") },

        { QStringLiteral("OPENJ9"),
          QStringLiteral(R"((Open J9 is not supported|OpenJ9 is incompatible|\.J9VMInternals\.))"),
          {},
          tr("检测到您正在使用 OpenJ9 虚拟机。Minecraft 与 OpenJ9 不兼容，请在启动设置中更换为 Oracle/微软 OpenJDK 或 Temurin 等 HotSpot 虚拟机。"),
          tr("OpenJ9 虚拟机不兼容") },

        { QStringLiteral("NEED_JDK11"),
          QStringLiteral(R"((no such method: sun\.misc\.Unsafe\.defineAnonymousClass|UnsupportedClassVersionError: icyllis|The requested compatibility level JAVA_11 could not be set))"),
          {},
          tr("此游戏需要 Java 11 或更高版本。请在 Java 设置中选择已安装的 Java 11+ 运行时。"),
          tr("需要 Java 11") },

        { QStringLiteral("TOO_OLD_JAVA"),
          QStringLiteral(R"(java\.lang\.UnsupportedClassVersionError: (.*?) version (?<expected>\d+)\.0)"),
          { QStringLiteral("expected") },
          tr("Java 版本过低：游戏/模组需要更高版本的 Java。请安装与游戏版本匹配的 Java（1.17+ 需要 Java 17/21）。"),
          tr("Java 版本过低") },

        { QStringLiteral("JVM_32BIT"),
          QStringLiteral(R"((Could not reserve enough space for .*?KB object heap|The specified size exceeds the maximum representable size|Invalid maximum heap size))"),
          {},
          tr("您使用的是 32 位 Java 或分配的内存过大。请安装 64 位 Java，或将分配内存调低（建议 4GB 以下）。"),
          tr("32 位 Java / 堆内存过大") },

        { QStringLiteral("GL_OPERATION_FAILURE"),
          QStringLiteral(R"((1282: Invalid operation|Maybe try a lower resolution resourcepack\?))"),
          {},
          tr("显卡 OpenGL 操作失败，可能是模组/光影包渲染问题。尝试关闭光影、更换资源包分辨率，或更新显卡驱动。"),
          tr("OpenGL 操作失败") },

        { QStringLiteral("OPENGL_NOT_SUPPORTED"),
          QStringLiteral(R"(The driver does not appear to support OpenGL)"),
          {},
          tr("显卡驱动不支持 OpenGL。请更新显卡驱动；虚拟机/远程桌面环境请启用 3D 加速。"),
          tr("不支持 OpenGL") },

        { QStringLiteral("GRAPHICS_DRIVER"),
          QStringLiteral(R"((Pixel format not accelerated|GLX: Failed to create context: GLXBadFBConfig|Couldn't set pixel format|org\.lwjgl\.LWJGLException|EXCEPTION_ACCESS_VIOLATION(.|\n|\r)+# C {2}\[(ig|atio|nvoglv)))"),
          {},
          tr("显卡驱动异常（显示驱动崩溃）。请更新显卡驱动；若使用核显/独显切换，请为 Java 指定高性能显卡。"),
          tr("显卡驱动异常") },

        { QStringLiteral("OUT_OF_MEMORY"),
          QStringLiteral(R"((java\.lang\.OutOfMemoryError|The system is out of physical RAM or swap space|Out of Memory Error|Error occurred during initialization of VM(?:\r?\n)Too small maximum heap))"),
          {},
          tr("内存不足！请在启动设置中增大内存分配，或关闭其他占用内存的程序后重试。"),
          tr("内存不足") },

        { QStringLiteral("MEMORY_EXCEEDED"),
          QStringLiteral(R"(There is insufficient memory for the Java Runtime Environment to continue)"),
          {},
          tr("系统物理内存不足（JVM 无法继续运行）。请关闭其他程序，或在启动设置中调低分配内存。"),
          tr("系统内存不足") },

        { QStringLiteral("RESOLUTION_TOO_HIGH"),
          QStringLiteral(R"(Maybe try a (lower resolution|lowerresolution) (resourcepack|texturepack)\?)"),
          {},
          tr("资源包分辨率过高。请尝试使用更低分辨率的资源包/光影包。"),
          tr("资源包分辨率过高") },

        { QStringLiteral("JDK_9"),
          QStringLiteral(R"(java\.lang\.ClassCastException: (java\.base/jdk|class jdk))"),
          {},
          tr("游戏（或 Forge 旧版本）不兼容高版本 Java。1.12.2 及以下版本建议使用 Java 8。"),
          tr("Java 版本过高") },

        { QStringLiteral("FILE_CHANGED"),
          QStringLiteral(R"(java\.lang\.SecurityException: SHA1 digest error for (?<file>.*)|signer information does not match)"),
          { QStringLiteral("file") },
          tr("游戏核心文件被修改或校验失败。请使用版本管理中的「校验/修复」功能修复游戏文件。"),
          tr("游戏文件被修改") },

        { QStringLiteral("NO_SUCH_METHOD_ERROR"),
          QStringLiteral(R"(java\.lang\.NoSuchMethodError: (?<class>.*))"),
          { QStringLiteral("class") },
          tr("模组/核心注入失败（缺少方法），通常是模组与游戏版本或加载器不兼容。请检查崩溃堆栈中的模组并更新/移除它。"),
          tr("模组注入失败 (NoSuchMethodError)") },

        { QStringLiteral("NO_CLASS_DEF_FOUND_ERROR"),
          QStringLiteral(R"(java\.lang\.NoClassDefFoundError: (?<class>.*))"),
          { QStringLiteral("class") },
          tr("缺少类定义，通常因模组缺失/版本不匹配或安装不完整。请重装对应模组或使用「修复」功能。"),
          tr("缺少类定义 (NoClassDefFoundError)") },

        { QStringLiteral("ILLEGAL_ACCESS_ERROR"),
          QStringLiteral(R"(java\.lang\.IllegalAccessError: tried to access class (.*?) from class (?<class>.*))"),
          { QStringLiteral("class") },
          tr("模组非法访问内部类，多为模组与游戏版本不兼容。请更新或移除相关模组。"),
          tr("非法访问错误") },

        { QStringLiteral("DUPLICATED_MOD"),
          QStringLiteral(R"(Found a duplicate mod (?<name>.*?) at (?<path>.*))"),
          { QStringLiteral("name"), QStringLiteral("path") },
          tr("检测到重复模组！请在 mods 文件夹中删除重复的模组文件（同一模组出现两份）。"),
          tr("重复模组") },

        { QStringLiteral("MOD_RESOLUTION"),
          QStringLiteral(R"(ModResolutionException: (?<reason>(.*)[\n\r]*( - (.*)[\n\r]*)+))"),
          { QStringLiteral("reason") },
          tr("模组依赖解析失败（Fabric）。请检查缺失或冲突的模组依赖，或更新相关模组。"),
          tr("模组依赖解析失败") },

        { QStringLiteral("FORGEMOD_RESOLUTION"),
          QStringLiteral(R"(Missing or unsupported mandatory dependencies:(?<reason>(.*)[\n\r]*([ \t]+(.*)[\n\r]*)+))"),
          { QStringLiteral("reason") },
          tr("Forge 模组缺少必需依赖。请安装报告中列出的前置模组。"),
          tr("Forge 缺少依赖") },

        { QStringLiteral("MOD_RESOLUTION_CONFLICT"),
          QStringLiteral(R"(ModResolutionException: Found conflicting mods: (?<sourcemod>.*) conflicts with (?<destmod>.*))"),
          { QStringLiteral("sourcemod"), QStringLiteral("destmod") },
          tr("模组冲突！请移除冲突的模组之一（见报告中的模组名称）。"),
          tr("模组冲突") },

        { QStringLiteral("MOD_RESOLUTION_MISSING"),
          QStringLiteral(R"(ModResolutionException: Could not find required mod: (?<sourcemod>.*?) requires (?!\{minecraft @ )(?<destmod>.*))"),
          { QStringLiteral("sourcemod"), QStringLiteral("destmod") },
          tr("缺少必需模组：请安装报告中所列的依赖模组。"),
          tr("缺少必需模组") },

        { QStringLiteral("MOD_RESOLUTION_MISSING_MINECRAFT"),
          QStringLiteral(R"(ModResolutionException: Could not find required mod: (?<mod>.*?) requires \{minecraft @ (?<version>.*?)\})"),
          { QStringLiteral("mod"), QStringLiteral("version") },
          tr("模组要求的 Minecraft 版本与当前版本不匹配。请安装模组支持的 Minecraft 版本。"),
          tr("模组与 MC 版本不匹配") },

        { QStringLiteral("LOADING_CRASHED_FORGE"),
          QStringLiteral(R"(LoaderExceptionModCrash: Caught exception from (?<name>.*?) \((?<id>.*?)\))"),
          { QStringLiteral("name"), QStringLiteral("id") },
          tr("Forge 加载模组时崩溃。请移除报告中提到的模组，或更新它到兼容版本。"),
          tr("Forge 加载模组崩溃") },

        { QStringLiteral("BOOTSTRAP_FAILED"),
          QStringLiteral(R"(Failed to create mod instance\. ModID: (?<id>.*?),)"),
          { QStringLiteral("id") },
          tr("模组实例创建失败。请移除或更新对应模组。"),
          tr("模组实例创建失败") },

        { QStringLiteral("LOADING_CRASHED_FABRIC"),
          QStringLiteral(R"(Could not execute entrypoint stage '(.*?)' due to errors, provided by '(?<id>.*?)'!)"),
          { QStringLiteral("id") },
          tr("Fabric 加载模组入口失败。请移除报告中提到的模组，或更新它到兼容版本。"),
          tr("Fabric 加载模组崩溃") },

        { QStringLiteral("FABRIC_VERSION_0_12"),
          QStringLiteral(R"(java\.lang\.NoClassDefFoundError: org/spongepowered/asm/mixin/transformer/FabricMixinTransformerProxy)"),
          {},
          tr("Fabric Loader 版本过旧。请更新 Fabric Loader 到最新版本。"),
          tr("Fabric Loader 过旧") },

        { QStringLiteral("MODLAUNCHER_8"),
          QStringLiteral(R"(java\.lang\.NoSuchMethodError: ('void sun\.security\.util\.ManifestEntryVerifier|sun\.security\.util\.ManifestEntryVerifier\.<init>))"),
          {},
          tr("Forge 与 Java 版本不兼容（已知 JDK 问题）。1.16+Forge 请使用 Java 8/17 的对应版本，或更换 Java 发行版。"),
          tr("Forge 与 Java 不兼容") },

        { QStringLiteral("CONFIG"),
          QStringLiteral(R"(Failed loading config file (?<file>.*?) of type (.*?) for modid (?<id>.*))"),
          { QStringLiteral("file"), QStringLiteral("id") },
          tr("模组配置文件加载失败。请删除对应模组的配置文件（config 目录）后重试。"),
          tr("配置文件加载失败") },

        { QStringLiteral("FABRIC_WARNINGS"),
          QStringLiteral(R"((Warnings were found!|Incompatible mod set!|Incompatible mods found!)(.*?)[\n\r]+(?<reason>[^\[]+)\[)"),
          { QStringLiteral("reason") },
          tr("Fabric 检测到不兼容模组组合。请查看日志中的警告详情并移除冲突模组。"),
          tr("Fabric 模组不兼容警告") },

        { QStringLiteral("ENTITY"),
          QStringLiteral(R"(Entity Type: (?<type>.*?)[\w\W\n\r]*?Entity's Exact location: (?<location>.*))"),
          { QStringLiteral("type"), QStringLiteral("location") },
          tr("游戏在加载实体时崩溃。可能是实体相关模组的问题，请更新/移除相关模组（如实体渲染类模组）。"),
          tr("实体加载崩溃") },

        { QStringLiteral("BLOCK"),
          QStringLiteral(R"(Block: (?<type>.*?)[\w\W\n\r]*?Block location: (?<location>.*))"),
          { QStringLiteral("type"), QStringLiteral("location") },
          tr("游戏在加载方块模型时崩溃。可能是方块/世界生成相关模组的问题，请更新/移除相关模组。"),
          tr("方块加载崩溃") },

        { QStringLiteral("UNSATISFIED_LINK_ERROR"),
          QStringLiteral(R"(java\.lang\.UnsatisfiedLinkError: Failed to locate library: (?<name>.*))"),
          { QStringLiteral("name") },
          tr("找不到本地库文件，通常是模组安装不完整或缺少依赖。请重新安装相关模组。"),
          tr("缺少本地库") },

        { QStringLiteral("OPTIFINE_IS_NOT_COMPATIBLE_WITH_FORGE"),
          QStringLiteral(R"((java\.lang\.NoSuchMethodError: 'java\.lang\.Class sun\.misc\.Unsafe\.defineAnonymousClass|java\.lang\.NoSuchMethodError: 'void net\.minecraft\.client\.renderer\.texture\.SpriteContents|TRANSFORMER/net\.optifine/net\.optifine\.reflect\.Reflector\.<clinit>))"),
          {},
          tr("OptiFine 与当前 Forge 版本不兼容！请更换 OptiFine 版本，或移除 OptiFine 后使用其他光影方案（如 Iris/Sodium）。"),
          tr("OptiFine 与 Forge 不兼容") },

        { QStringLiteral("MOD_FILES_ARE_DECOMPRESSED"),
          QStringLiteral(R"((The directories below appear to be extracted jar files\. Fix this before you continue|Extracted mod jars found, loading will NOT continue))"),
          {},
          tr("发现被解压的模组文件夹！模组不应以解压文件夹形式放入 mods 目录。请删除这些文件夹，只保留 .jar 文件。"),
          tr("模组被解压") },

        { QStringLiteral("TOO_MANY_MODS_LEAD_TO_EXCEEDING_THE_ID_LIMIT"),
          QStringLiteral(R"(maximum id range exceeded)"),
          {},
          tr("模组数量过多导致 ID 超限（常见于 1.12.2 及以下）。请移除部分模组，或安装 ID 修复模组。"),
          tr("模组 ID 超限") },

        { QStringLiteral("MODMIXIN_FAILURE"),
          QStringLiteral(R"((MixinApplyError|Mixin prepare failed |Mixin apply failed |mixin\.injection\.throwables\.|\.mixins\.json\] FAILED during \)))"),
          {},
          tr("模组 Mixin 注入失败，通常为模组与游戏/加载器版本不兼容。请更新或移除相关模组。"),
          tr("Mixin 注入失败") },

        { QStringLiteral("MIXIN_APPLY_MOD_FAILED"),
          QStringLiteral(R"(Mixin apply for mod (?<id>.*?) failed)"),
          { QStringLiteral("id") },
          tr("模组 Mixin 应用失败。请更新或移除该模组。"),
          tr("Mixin 应用失败") },

        { QStringLiteral("FORGE_ERROR"),
          QStringLiteral(R"(An exception was thrown, the game will display an error screen and halt\.(?:\r?\n)*(?<reason>.*))"),
          { QStringLiteral("reason") },
          tr("Forge 抛出异常导致游戏停止。请查看崩溃报告中的具体堆栈信息。"),
          tr("Forge 运行时异常") },

        { QStringLiteral("FORGE_REPEAT_INSTALLATION"),
          QStringLiteral(R"(MultipleArgumentsForOptionException: Found multiple arguments for option)"),
          {},
          tr("Forge 重复安装（检测到多个加载参数）。请使用版本管理删除该版本后重新安装 Forge。"),
          tr("Forge 重复安装") },

        { QStringLiteral("OPTIFINE_REPEAT_INSTALLATION"),
          QStringLiteral(R"(ResolutionException: Module optifine reads another module named optifine)"),
          {},
          tr("OptiFine 重复安装（mods 文件夹和自动安装同时存在）。请删除 mods 文件夹中的 OptiFine，或卸载自动安装的 OptiFine。"),
          tr("OptiFine 重复安装") },

        { QStringLiteral("JAVA_VERSION_IS_TOO_HIGH"),
          QStringLiteral(R"((Unable to make protected final java\.lang\.Class java\.lang\.ClassLoader\.defineClass|Unsupported class file major version|because module java\.base does not export|java\.lang\.ClassNotFoundException: jdk\.nashorn|Exception in thread "main" java\.lang\.NullPointerException: Cannot read the array length because "urls" is null))"),
          {},
          tr("Java 版本过高！此游戏（或加载器）不支持当前 Java。1.12.2 及以下请使用 Java 8，1.16-1.17 建议 Java 8/17，1.18+ 使用 Java 17/21。"),
          tr("Java 版本过高") },

        { QStringLiteral("INSTALL_MIXINBOOTSTRAP"),
          QStringLiteral(R"(java\.lang\.ClassNotFoundException: org\.spongepowered\.asm\.launch\.MixinTweaker)"),
          {},
          tr("缺少 Mixin 引导类，Forge 安装可能不完整。请重新安装 Forge。"),
          tr("Forge 安装不完整") },

        { QStringLiteral("MOD_NAME"),
          QStringLiteral(R"(Invalid module name: '' is not a Java identifier)"),
          {},
          tr("模组文件名非法（纯中文或特殊字符文件名导致 JPMS 模块名无效）。请将 mods 文件夹中的模组重命名为英文+版本号的格式。"),
          tr("模组文件名非法") },

        { QStringLiteral("INCOMPLETE_FORGE_INSTALLATION"),
          QStringLiteral(R"((java\.io\.UncheckedIOException: java\.io\.IOException: Invalid paths argument|Failed to find Minecraft resource version (.*?) at (.*?)forge-(.*?)-client\.jar|Cannot find launch target fmlclient|Could not find net/minecraft/client/Minecraft\.class))"),
          {},
          tr("Forge 安装不完整（缺少核心库）。请删除该版本后重新安装 Forge。"),
          tr("Forge 安装不完整") },

        { QStringLiteral("NIGHT_CONFIG_FIXES"),
          QStringLiteral(R"(com\.electronwill\.nightconfig\.core\.io\.ParsingException: Not enough data available)"),
          {},
          tr("模组配置文件损坏。请删除 config 目录中对应模组的配置文件后重试（或安装 NightConfigFixes 模组）。"),
          tr("配置文件损坏") },

        { QStringLiteral("SHADERS_MOD"),
          QStringLiteral(R"(java\.lang\.RuntimeException: Shaders Mod detected\. Please remove it, OptiFine has built-in support for shaders\.)"),
          {},
          tr("检测到 Shaders Mod 与 OptiFine 冲突。请移除 Shaders Mod（OptiFine 已内置光影支持）。"),
          tr("Shaders Mod 冲突") },

        { QStringLiteral("MOD_FOREST_OPTIFINE"),
          QStringLiteral(R"(Error occurred applying transform of coremod META-INF/asm/multipart\.js function render)"),
          {},
          tr("模组与 OptiFine 不兼容（Forestry 等模组核心变换失败）。请更换模组版本或移除 OptiFine。"),
          tr("模组与 OptiFine 不兼容") },

        { QStringLiteral("PERFORMANT_FOREST_OPTIFINE"),
          QStringLiteral(R"(Critical injection failure: Redirector OnisOnLadder)"),
          {},
          tr("Performant 模组与 OptiFine 不兼容。请移除 Performant 或 OptiFine 之一。"),
          tr("Performant 与 OptiFine 冲突") },

        { QStringLiteral("TWILIGHT_FOREST_OPTIFINE"),
          QStringLiteral(R"(java\.lang\.IllegalArgumentException: (.*?) outside of image bounds (.*?))"),
          {},
          tr("暮色森林模组与 OptiFine 在 1.16 不兼容。请更新暮色森林或移除 OptiFine。"),
          tr("暮色森林与 OptiFine 冲突") },

        { QStringLiteral("JADE_FOREST_OPTIFINE"),
          QStringLiteral(R"(Critical injection failure: LVT in net/minecraft/client/renderer/GameRenderer)"),
          {},
          tr("Jade 模组与 OptiFine 在 1.20+ 不兼容。请更新 Jade 或移除 OptiFine。"),
          tr("Jade 与 OptiFine 冲突") },

        { QStringLiteral("NEOFORGE_FOREST_OPTIFINE"),
          QStringLiteral(R"(cpw\.mods\.modlauncher\.InvalidLauncherSetupException: Invalid Services found OptiFine)"),
          {},
          tr("NeoForge 与 OptiFine 不兼容。请移除 OptiFine，或使用 Iris 等替代光影方案。"),
          tr("NeoForge 与 OptiFine 冲突") },

        { QStringLiteral("RTSS_FOREST_SODIUM"),
          QStringLiteral(R"(RivaTuner Statistics Server \(RTSS\) is not compatible with Sodium)"),
          {},
          tr("检测到 RTSS（微星小飞机/显卡超频工具）与 Sodium 不兼容。请关闭 RTSS 或卸载后重试。"),
          tr("RTSS 与 Sodium 冲突") },
    };
    return kRules;
}

QStringList CrashDetector::matchRules(const QString& logText)
{
    QStringList matched;
    for (const CrashRule& rule : rules()) {
        // 与原版 HMCL CrashReportAnalyzer 一致，`.` 不跨行（不使用 DotMatchesEverything）：
        // 规则里的 `.*` 捕获只在本行内取值，不会把后续整段日志吞进「模组名」。
        QRegularExpression re(rule.pattern,
                              QRegularExpression::CaseInsensitiveOption |
                              QRegularExpression::MultilineOption);
        if (!re.isValid()) {
            qCWarning(logLaunch) << "[崩溃分析] 无效规则:" << rule.id << re.errorString();
            continue;
        }
        if (re.match(logText).hasMatch())
            matched.append(rule.id);
    }
    return matched;
}

QStringList CrashDetector::suggestionsForRules(const QStringList& matchedRuleIds)
{
    QStringList suggestions;
    for (const CrashRule& rule : rules()) {
        if (matchedRuleIds.contains(rule.id) && !rule.suggestion.isEmpty())
            suggestions.append(rule.suggestion);
    }
    return suggestions;
}

// ============================================================
// Stack-trace keyword analysis (主流启动器-style)
// ============================================================

QStringList CrashDetector::findKeywordsFromCrashReport(const QString& crashReport)
{
    // Blacklist of common MC/Java/loader package keywords — same spirit as
    // 主流启动器's PACKAGE_KEYWORD_BLACK_LIST. Any stack-trace package token that
    // is NOT in this list is likely a mod.
    static const QSet<QString> blacklist = {
        // minecraft
        QStringLiteral("net"), QStringLiteral("minecraft"), QStringLiteral("item"), QStringLiteral("setup"),
        QStringLiteral("block"), QStringLiteral("assist"), QStringLiteral("optifine"), QStringLiteral("player"),
        QStringLiteral("unimi"), QStringLiteral("fastutil"), QStringLiteral("tileentity"), QStringLiteral("events"),
        QStringLiteral("common"), QStringLiteral("blockentity"), QStringLiteral("client"), QStringLiteral("entity"),
        QStringLiteral("mojang"), QStringLiteral("main"), QStringLiteral("gui"), QStringLiteral("world"),
        QStringLiteral("server"), QStringLiteral("dedicated"), QStringLiteral("map"), QStringLiteral("dsi"),
        QStringLiteral("renderer"), QStringLiteral("chunk"), QStringLiteral("model"), QStringLiteral("loading"),
        QStringLiteral("color"), QStringLiteral("pipeline"), QStringLiteral("inventory"), QStringLiteral("launcher"),
        QStringLiteral("physics"), QStringLiteral("particle"), QStringLiteral("gen"), QStringLiteral("registry"),
        QStringLiteral("worldgen"), QStringLiteral("texture"), QStringLiteral("biomes"), QStringLiteral("biome"),
        QStringLiteral("monster"), QStringLiteral("passive"), QStringLiteral("ai"), QStringLiteral("integrated"),
        QStringLiteral("tile"), QStringLiteral("state"), QStringLiteral("play"), QStringLiteral("override"),
        QStringLiteral("transformers"), QStringLiteral("structure"), QStringLiteral("nbt"), QStringLiteral("pathfinding"),
        QStringLiteral("audio"), QStringLiteral("entities"), QStringLiteral("items"), QStringLiteral("renderers"),
        QStringLiteral("storage"), QStringLiteral("universal"), QStringLiteral("oshi"), QStringLiteral("platform"),
        // java
        QStringLiteral("java"), QStringLiteral("lang"), QStringLiteral("util"), QStringLiteral("nio"),
        QStringLiteral("io"), QStringLiteral("sun"), QStringLiteral("reflect"), QStringLiteral("zip"),
        QStringLiteral("jar"), QStringLiteral("jdk"), QStringLiteral("nashorn"), QStringLiteral("scripts"),
        QStringLiteral("runtime"), QStringLiteral("internal"),
        // generic titles
        QStringLiteral("mods"), QStringLiteral("mod"), QStringLiteral("impl"), QStringLiteral("org"),
        QStringLiteral("com"), QStringLiteral("cn"), QStringLiteral("cc"), QStringLiteral("jp"),
        QStringLiteral("core"), QStringLiteral("config"), QStringLiteral("registries"), QStringLiteral("lib"),
        QStringLiteral("ruby"), QStringLiteral("mc"), QStringLiteral("codec"), QStringLiteral("recipe"),
        QStringLiteral("channel"), QStringLiteral("embedded"), QStringLiteral("done"), QStringLiteral("netty"),
        QStringLiteral("network"), QStringLiteral("load"), QStringLiteral("github"), QStringLiteral("handler"),
        QStringLiteral("content"), QStringLiteral("feature"), QStringLiteral("file"), QStringLiteral("machine"),
        QStringLiteral("shader"), QStringLiteral("general"), QStringLiteral("helper"), QStringLiteral("init"),
        QStringLiteral("library"), QStringLiteral("api"), QStringLiteral("integration"), QStringLiteral("engine"),
        QStringLiteral("preload"), QStringLiteral("preinit"),
        // forge
        QStringLiteral("fml"), QStringLiteral("minecraftforge"), QStringLiteral("forge"), QStringLiteral("cpw"),
        QStringLiteral("modlauncher"), QStringLiteral("launchwrapper"), QStringLiteral("objectweb"),
        QStringLiteral("asm"), QStringLiteral("event"), QStringLiteral("eventhandler"), QStringLiteral("handshake"),
        QStringLiteral("modapi"), QStringLiteral("kcauldron"),
        // fabric
        QStringLiteral("fabricmc"), QStringLiteral("loader"), QStringLiteral("game"), QStringLiteral("knot"),
        QStringLiteral("launch"), QStringLiteral("mixin"),
    };

    QStringList result;
    static const QRegularExpression stackTraceRe(
        QStringLiteral(R"(Description: (.*?)[\n\r]+(?<stacktrace>[\w\W\n\r]+)A detailed walkthrough of the error)"));
    static const QRegularExpression frameRe(QStringLiteral(R"(at (.*?)\((.*?)\))"));
    static const QRegularExpression moduleRe(QStringLiteral(R"(\{(.*?)\})"));

    auto addTokens = [&result](const QStringList& tokens) {
        for (const QString& tok : tokens) {
            if (tok.isEmpty() || blacklist.contains(tok))
                continue;
            if (!result.contains(tok))
                result.append(tok);
        }
    };

    // Extract stack-trace region:
    //  1. Between "Description:" and "A detailed walkthrough" (some report formats)
    //  2. After "A detailed walkthrough of the error:" (standard MC format)
    QString stacktrace;
    QRegularExpressionMatch sm = stackTraceRe.match(crashReport);
    if (sm.hasMatch())
        stacktrace = sm.captured(QStringLiteral("stacktrace"));

    int walkIdx = crashReport.indexOf(QLatin1String("A detailed walkthrough"));
    if (walkIdx >= 0) {
        QString after = crashReport.mid(walkIdx);
        // take at most ~250 lines after the walkthrough marker
        const QStringList afterLines = after.split(QLatin1Char('\n'));
        QStringList limited;
        for (int i = 0; i < afterLines.size() && i < 250; i++)
            limited.append(afterLines[i]);
        stacktrace += QStringLiteral("\n") + limited.join(QLatin1Char('\n'));
    }

    if (stacktrace.isEmpty())
        return result;

    const QStringList lines = stacktrace.split(QLatin1Char('\n'));
    for (const QString& line : lines) {
        QRegularExpressionMatch fm = frameRe.match(line);
        if (fm.hasMatch()) {
            const QStringList method = fm.captured(1).split(QLatin1Char('.'));
            // Take package tokens, skipping the last two (class.method)
            for (int i = 0; i < method.size() - 2; i++)
                addTokens({ method[i] });
            // Module tokens (e.g. {xf:ModName:...})
            QRegularExpressionMatch mm = moduleRe.match(fm.captured(2));
            if (mm.hasMatch()) {
                for (const QString& module : mm.captured(1).split(QLatin1Char(','))) {
                    const QStringList split = module.split(QLatin1Char(':'));
                    if (split.size() >= 2 && split[0] == QLatin1String("xf"))
                        addTokens({ split[1] });
                }
            }
        }
    }
    return result;
}

// ============================================================
// Log collection
// ============================================================

namespace {

// ── 2026-11-14：分析产物不能无限积压 ──
// 实测：每次崩溃分析都会新建 crash-analysis/<时间戳>/，里面复制整份
// 启动器日志（实测 51 MB），且从来没人清理 —— 崩溃十几次就是半 GB。
// 两道阐门：单文件只保留尾部（分析只需要最近上下文）；
// 分析目录只保留最近 kKeepRuns 次。

constexpr qint64 kMaxLogCopyBytes = 4LL * 1024 * 1024;  // 单日志副本上限 4 MB
constexpr int    kKeepRuns        = 5;                   // 保留最近 5 次分析

/// 复制日志；超过上限时只保留尾部，并在文件头注明。
bool copyLogCapped(const QString& src, const QString& dst)
{
    QFile in(src);
    if (!in.open(QIODevice::ReadOnly)) return false;
    const qint64 size = in.size();

    if (size <= kMaxLogCopyBytes) {
        in.close();
        return QFile::copy(src, dst);
    }

    in.seek(size - kMaxLogCopyBytes);
    const QByteArray tail = in.readAll();
    in.close();

    QFile out(dst);
    if (!out.open(QIODevice::WriteOnly)) return false;
    out.write((QStringLiteral("[日志过大（%1 MB），仅保留最后 %2 MB]")
                   .arg(size / 1024 / 1024)
                   .arg(kMaxLogCopyBytes / 1024 / 1024)
               + QLatin1Char('\n')).toUtf8());
    out.write(tail);
    out.close();
    return true;
}

/// 只保留最近 keep 个时间戳目录（名字形如 yyyyMMdd-HHmmss，字典序即时间序）。
void pruneOldRuns(const QString& base, int keep)
{
    QDir dir(base);
    if (!dir.exists()) return;
    const QFileInfoList entries =
        dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::Reversed);
    for (int i = keep; i < entries.size(); ++i) {
        QDir(entries[i].absoluteFilePath()).removeRecursively();
        qCInfo(logLaunch) << QStringLiteral("[崩溃分析] 清理旧分析产物:")
                          << entries[i].fileName();
    }
}

// 文件时间与「本次会话开始时间」的容差：杀毒/文件系统时间戳偶尔有 1~2 秒误差，
// 但旧会话留下的报告通常早得多，2 秒足够把两者分开。
constexpr qint64 kFreshToleranceMs = 2000;

qint64 freshCutoffMs(qint64 sessionStartMs)
{
    return sessionStartMs > 0 ? sessionStartMs - kFreshToleranceMs : 0;
}

bool fileIsFresh(const QString& path, qint64 sessionStartMs)
{
    QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) return false;
    if (sessionStartMs <= 0) return true;
    return fi.lastModified().toMSecsSinceEpoch() >= freshCutoffMs(sessionStartMs);
}

bool isCrashReportName(const QString& fileName)
{
    return (fileName.startsWith(QLatin1String("crash-")) && fileName.endsWith(QLatin1String(".txt")))
        || (fileName.startsWith(QLatin1String("fml-crash-")) && fileName.endsWith(QLatin1String(".txt")));
}

/// 读取文件尾部（用于推断：只看崩溃前最近的上下文，不让几小时前的旧异常误导判断）。
QString readTailText(const QString& path, int maxLines = 300, qint64 maxBytes = 512 * 1024)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const qint64 size = f.size();
    const qint64 start = qMax<qint64>(0, size - maxBytes);
    if (start > 0) f.seek(start);
    QString text = QString::fromUtf8(f.readAll());
    f.close();
    if (start > 0) {
        const int nl = text.indexOf(QLatin1Char('\n'));
        if (nl >= 0) text.remove(0, nl + 1);
    }
    if (maxLines <= 0) return text;
    const QStringList lines = text.split(QLatin1Char('\n'));
    if (lines.size() <= maxLines) return text;
    return lines.mid(lines.size() - maxLines).join(QLatin1Char('\n'));
}

QString readWholeText(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QString text = QString::fromUtf8(f.readAll());
    f.close();
    return text;
}

/// 捕获值清洗：折叠换行/多余空白，限制长度，避免界面与报告被异常日志撑爆。
QString cleanCapture(const QString& value, int maxChars = 240)
{
    QString s = value.simplified();
    if (s.size() > maxChars)
        s = s.left(maxChars - 1) + QString(QChar(0x2026));
    return s;
}

/// 捕获到的路径用于界面/报告时去掉本机绝对路径，只保留文件名或相对路径。
QString safeCapturedPath(const QString& value)
{
    const QString s = cleanCapture(value);
    if (s.isEmpty()) return {};
    const bool absolute = s.contains(QLatin1Char(':')) || s.startsWith(QLatin1Char('/'))
                          || s.startsWith(QLatin1Char('\\'));
    if (!absolute) return s;
    const int cut = qMax(s.lastIndexOf(QLatin1Char('/')), s.lastIndexOf(QLatin1Char('\\')));
    return (cut >= 0 && cut + 1 < s.size()) ? s.mid(cut + 1) : s;
}

} // namespace

// ============================================================
// Fresh crash artifact lookup (runtime monitoring / analysis)
// ============================================================

QString CrashDetector::findCrashArtifact(const QString& gameDir, qint64 sessionStartMs,
                                         const QString& hsErrOverridePath)
{
    QString bestPath;
    qint64 bestMs = -1;
    const qint64 cutoff = freshCutoffMs(sessionStartMs);
    const auto consider = [&](const QString& path) {
        if (path.isEmpty()) return;
        QFileInfo fi(path);
        if (!fi.exists() || !fi.isFile() || fi.size() <= 0) return;
        const qint64 ms = fi.lastModified().toMSecsSinceEpoch();
        if (cutoff > 0 && ms < cutoff) return;
        if (ms > bestMs) {
            bestMs = ms;
            bestPath = fi.absoluteFilePath();
        }
    };

    if (!gameDir.isEmpty()) {
        QDir crashDir(gameDir + QStringLiteral("/crash-reports"));
        if (crashDir.exists()) {
            const QFileInfoList entries = crashDir.entryInfoList(
                { QStringLiteral("crash-*.txt"), QStringLiteral("fml-crash-*.txt") },
                QDir::Files | QDir::NoDotAndDotDot, QDir::Time);
            for (const QFileInfo& fi : entries) {
                if (isCrashReportName(fi.fileName()))
                    consider(fi.absoluteFilePath());
            }
        }
        QDir rootDir(gameDir);
        if (rootDir.exists()) {
            const QFileInfoList entries = rootDir.entryInfoList(
                { QStringLiteral("hs_err_pid*.log") },
                QDir::Files | QDir::NoDotAndDotDot, QDir::Time);
            for (const QFileInfo& fi : entries)
                consider(fi.absoluteFilePath());
        }
    }
    if (!hsErrOverridePath.isEmpty() && QFileInfo(hsErrOverridePath).fileName().startsWith(QLatin1String("hs_err_pid")))
        consider(hsErrOverridePath);
    return bestPath;
}

bool CrashDetector::outputIndicatesJvmCrash(const QStringList& recentOutput)
{
    if (recentOutput.isEmpty()) return false;
    // 只看进程退出前最后 60 行，避免把很久之前被模组捕获并打印的异常当成本次崩溃。
    const QStringList tail = recentOutput.mid(qMax<qsizetype>(0, recentOutput.size() - 60));
    static const QStringList markers = {
        QStringLiteral("A fatal error has been detected by the Java Runtime Environment"),
        QStringLiteral("Terminating due to java.lang.OutOfMemoryError"),
        QStringLiteral("Terminating due to java.lang.StackOverflowError"),
        QStringLiteral("java.lang.OutOfMemoryError"),
        QStringLiteral("EXCEPTION_ACCESS_VIOLATION"),
        QStringLiteral("EXCEPTION_STACK_OVERFLOW"),
        QStringLiteral("Internal Error ("),
    };
    for (const QString& raw : tail) {
        const QString line = raw.trimmed();
        if (line.isEmpty()) continue;
        for (const QString& marker : markers) {
            if (line.contains(marker))
                return true;
        }
    }
    return false;
}

QStringList CrashDetector::collectLogFiles(const QString& gameDir)
{
    QStringList files;
    QSet<QString> seen;

    auto addFile = [&files, &seen](const QString& path) {
        QFileInfo info(path);
        if (info.exists() && info.size() > 0 && !seen.contains(path)) {
            seen.insert(path);
            files.append(path);
        }
    };

    // 1. crash-reports/*.txt (Minecraft crash reports)
    QDir crashDir(gameDir + QStringLiteral("/crash-reports"));
    if (crashDir.exists()) {
        for (const QFileInfo& fi : crashDir.entryInfoList({ QStringLiteral("crash-*.txt"),
                                                            QStringLiteral("fml-crash-*.txt") },
                                                          QDir::Files | QDir::NoDotAndDotDot, QDir::Time))
            if (isCrashReportName(fi.fileName()))
                addFile(fi.absoluteFilePath());
    }

    // 2. hs_err_pid*.log in game dir root
    QDir rootDir(gameDir);
    for (const QFileInfo& fi : rootDir.entryInfoList({ QStringLiteral("hs_err_pid*.log") },
                                                     QDir::Files | QDir::NoDotAndDotDot, QDir::Time))
        addFile(fi.absoluteFilePath());

    // 3. logs/latest.log + logs/debug.log
    addFile(gameDir + QStringLiteral("/logs/latest.log"));
    addFile(gameDir + QStringLiteral("/logs/debug.log"));

    return files;
}

// ============================================================
// scanLatestCrash (legacy quick scan)
// ============================================================

CrashReport CrashDetector::scanLatestCrash(const QString& gameDir)
{
    qCInfo(logLaunch) << QStringLiteral("[崩溃检测] 开始扫描 目录=%1").arg(gameDir);

    {
        QDir crashDir(gameDir + QStringLiteral("/crash-reports"));
        if (crashDir.exists()) {
            auto entries = crashDir.entryInfoList({ QStringLiteral("crash-*.txt") },
                                                  QDir::Files | QDir::NoDotAndDotDot, QDir::Time);
            if (!entries.isEmpty()) {
                CrashReport r = parseMinecraftCrash(entries.first().absoluteFilePath());
                if (r.isValid) return r;
            }
        }
    }

    {
        QDir rootDir(gameDir);
        auto entries = rootDir.entryInfoList({ QStringLiteral("hs_err_pid*.log") },
                                             QDir::Files | QDir::NoDotAndDotDot, QDir::Time);
        if (!entries.isEmpty()) {
            CrashReport r = parseJvmCrash(entries.first().absoluteFilePath());
            if (r.isValid) return r;
        }
    }

    qCInfo(logLaunch) << QStringLiteral("[崩溃检测] 未找到崩溃报告");
    return CrashReport{};
}

// ============================================================
// Full analysis (v2)
// ============================================================

CrashReport CrashDetector::analyzeCrash(const QString& gameDir,
                                        const QStringList& latestOutput,
                                        const QString& launcherLogPath,
                                        const QString& precheckReason,
                                        const CrashSessionInfo& info)
{
    CrashReport r;
    qCInfo(logLaunch) << QStringLiteral("[崩溃分析] 开始完整分析 目录=%1").arg(gameDir);

    r.gameVersion = info.gameVersion;
    r.exitCode = info.exitCode;
    r.exitCrashed = info.exitCrashed;
    r.exitCodeKnown = info.exitCodeKnown;
    r.processAlive = info.processAlive;
    r.runtime = info.runtime;
    // 标准说辞：任何路径下都必须有可显示的结论，绝不能留空导致界面异常。
    r.inferenceFallback = tr("暂时无法从现有日志推断出明确原因，可导出完整报告进一步排查。");

    // 进程状态：只陈述本次会话观测到的事实
    if (info.runtime) {
        if (info.processAlive) {
            r.exitSummary = tr("仍在运行（停在崩溃界面）");
        } else if (!info.exitCodeKnown) {
            r.exitSummary = tr("已退出（退出码未知）");
        } else if (info.exitCrashed) {
            r.exitSummary = info.exitCode != 0
                ? tr("异常终止（退出码 %1）").arg(info.exitCode)
                : tr("异常终止");
        } else if (info.exitCode != 0) {
            r.exitSummary = tr("已退出（退出码 %1）").arg(info.exitCode);
        } else {
            r.exitSummary = tr("已退出（退出码 0）");
        }
    } else if (info.trigger == QLatin1String("precheck")) {
        r.exitSummary = tr("未启动（启动前检查未通过）");
    } else {
        r.exitSummary = tr("未能启动");
    }

    // ── 1. Collect logs ──
    r.collectedLogs = collectLogFiles(gameDir);
    if (!launcherLogPath.isEmpty() && QFileInfo::exists(launcherLogPath))
        r.collectedLogs.append(launcherLogPath);

    // ── 2. Parse the primary crash source（只认本次会话产生的证据）──
    CrashReport parsed;
    bool parsedLogWithoutErrors = false;
    const QString freshArtifact = findCrashArtifact(gameDir, info.startedAtMs);
    if (!freshArtifact.isEmpty()) {
        if (QFileInfo(freshArtifact).fileName().startsWith(QLatin1String("hs_err_pid")))
            parsed = parseJvmCrash(freshArtifact);
        else
            parsed = parseMinecraftCrash(freshArtifact);
    }
    const QString latestLogPath = gameDir + QStringLiteral("/logs/latest.log");
    if (!parsed.isValid && fileIsFresh(latestLogPath, info.startedAtMs)) {
        QFileInfo latestLog(latestLogPath);
        const QString content = readWholeText(latestLogPath);
        if (!content.isEmpty()) {
            parsed.type = QStringLiteral("log");
            parsed.filePath = latestLog.absoluteFilePath();
            parsed.timestamp = latestLog.lastModified();
            // 取最近的 ERROR/FATAL 行作为直接报错（不是原因推断）
            static const QRegularExpression errRe(
                QStringLiteral(R"((ERROR|FATAL)\][^\n]*)"));
            QStringList reasons;
            auto it = errRe.globalMatch(content);
            while (it.hasNext() && reasons.size() < 5)
                reasons.append(it.next().captured(0).trimmed());
            parsedLogWithoutErrors = reasons.isEmpty();
            parsed.reason = parsedLogWithoutErrors
                ? tr("游戏异常退出（日志中未找到明确错误）")
                : reasons.join(QStringLiteral(" | "));
            parsed.description = tr("游戏进程异常退出，已从日志中提取错误信息");
            parsed.isValid = true;
        }
    }

    if (parsed.isValid) {
        r.type = parsed.type;
        r.reason = parsed.reason;
        r.description = parsed.description;
        r.filePath = parsed.filePath;
        r.timestamp = parsed.timestamp;
        r.suspectedMods = parsed.suspectedMods;
        // latest.log 里没有 ERROR/FATAL 行，但游戏进程最后输出里有明确异常
        // （例如 JVM 的 Terminating due to java.lang.OutOfMemoryError）：用真实的错误行作为直接报错。
        if (parsedLogWithoutErrors && !latestOutput.isEmpty()) {
            const QStringList errLines =
                latestOutput.join(QLatin1Char('\n')).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            for (int i = errLines.size() - 1; i >= 0; --i) {
                const QString line = errLines.at(i).trimmed();
                if (line.contains(QLatin1String("OutOfMemoryError"))
                    || line.contains(QLatin1String("Exception"))
                    || line.contains(QLatin1String("ERROR]"))
                    || line.contains(QLatin1String("FATAL]"))) {
                    r.reason = line;
                    break;
                }
            }
        }
    } else if (!latestOutput.isEmpty()) {
        // 无崩溃报告/游戏日志，但有游戏进程输出（JVM 不匹配/版本过高等启动即退出的典型场景）
        const QString raw = latestOutput.join(QLatin1Char('\n'));
        r.type = QStringLiteral("log");
        r.reason = info.runtime
            ? tr("游戏异常退出（未找到崩溃报告，依据 JVM 输出分析）")
            : tr("游戏进程异常退出（未找到崩溃报告，依据 JVM 输出分析）");
        r.description = info.runtime
            ? tr("游戏运行中异常退出，未找到崩溃报告或游戏日志，以下依据游戏进程最后输出分析。")
            : tr("游戏在启动阶段退出。以下基于游戏进程最后输出进行规则分析。");
        r.isValid = true;
        r.jvmOutput = latestOutput;
        static const QRegularExpression errRe(
            QStringLiteral(R"((?m)^.*(ERROR|FATAL|Exception|Error).*$)"));
        QStringList errLines;
        auto it = errRe.globalMatch(raw);
        while (it.hasNext() && errLines.size() < 8)
            errLines.append(it.next().captured(0).trimmed());
        if (!errLines.isEmpty())
            r.reason = errLines.last();
    } else if (info.runtime) {
        // 运行中的进程异常退出，但没有任何可读的崩溃报告/日志：事实就是事实，不编造原因。
        r.type = QStringLiteral("exit");
        if (info.processAlive) {
            r.reason = tr("检测到游戏崩溃迹象，但未能读取到有效的崩溃报告");
            r.description = tr("游戏进程仍在运行（可能停在崩溃界面），但崩溃报告为空或已被移除。");
        } else if (info.exitCrashed) {
            r.reason = info.exitCode != 0
                ? tr("异常终止（退出码 %1，未生成崩溃报告）").arg(info.exitCode)
                : tr("异常终止（未生成崩溃报告）");
            r.description = tr("游戏异常退出，但未生成崩溃报告，也未找到可用的游戏日志。");
        } else if (info.exitCodeKnown && info.exitCode != 0) {
            r.reason = tr("游戏异常退出（退出码 %1，未生成崩溃报告）").arg(info.exitCode);
            r.description = tr("游戏异常退出，但未生成崩溃报告，也未找到可用的游戏日志。");
        } else {
            r.reason = tr("游戏进程异常退出（未生成崩溃报告）");
            r.description = tr("游戏异常退出，但未生成崩溃报告，也未找到可用的游戏日志。");
        }
        r.isValid = true;
    } else {
        // 启动前检查失败（Java 缺失、版本文件损坏等）：游戏根本没进去，不会有新的崩溃报告
        r.type = QStringLiteral("precheck");
        r.reason = precheckReason.isEmpty()
            ? tr("启动在检查阶段被拦截")
            : precheckReason;
        r.description = tr("游戏进程没有启动。以下结论来自启动器日志与启动前检查结果。");
        r.isValid = true;
    }
    r.isValid = true;
    if (!r.timestamp.isValid()) {
        r.timestamp = info.startedAtMs > 0
            ? QDateTime::fromMSecsSinceEpoch(info.startedAtMs)
            : QDateTime::currentDateTime();
    }

    // ── 3. Build full analysis text（只纳入本次会话的日志，避免旧会话污染）──
    QString analysisText;
    auto appendFileContent = [&analysisText, &info](const QString& path, const QString& header) {
        if (path.isEmpty() || !fileIsFresh(path, info.startedAtMs)) return;
        const QString content = readWholeText(path);
        if (content.isEmpty()) return;
        analysisText += QStringLiteral("\n\n===== %1: %2 =====\n")
                            .arg(header, QFileInfo(path).fileName());
        analysisText += content;
    };

    if (!r.filePath.isEmpty()) {
        const QString primaryHeader = r.type == QLatin1String("minecraft") ? QStringLiteral("崩溃报告") :
                                      r.type == QLatin1String("jvm") ? QStringLiteral("JVM 错误日志") :
                                      QStringLiteral("游戏日志");
        appendFileContent(r.filePath, primaryHeader);
    }
    if (r.filePath != latestLogPath)
        appendFileContent(latestLogPath, QStringLiteral("游戏日志"));
    appendFileContent(gameDir + QStringLiteral("/logs/debug.log"), QStringLiteral("调试日志"));

    if (!latestOutput.isEmpty()) {
        analysisText += QStringLiteral("\n\n===== 游戏进程最后输出 =====\n");
        analysisText += latestOutput.join(QLatin1Char('\n'));
        r.jvmOutput = latestOutput;
    }
    r.analysisText = analysisText;

    // ── 4. Inference: only clearly matched rules count as a cause ──
    // 推断文本只取「本次崩溃报告全文 + 游戏日志最近 300 行 + 进程最后 200 行输出」。
    // 不拿整份 latest.log/debug.log 跑规则：几小时前某个模组捕获后打印的 ERROR
    // 会让规则误命中（PCL 就出现过实际内存充足却提示内存不足的误报）。
    QString evidenceText;
    auto addEvidence = [&evidenceText](const QString& s) {
        if (s.isEmpty()) return;
        evidenceText += s;
        if (!evidenceText.endsWith(QLatin1Char('\n')))
            evidenceText += QLatin1Char('\n');
    };
    if (r.type == QLatin1String("minecraft") || r.type == QLatin1String("jvm"))
        addEvidence(readTailText(r.filePath, 2000, 1024 * 1024));
    if (fileIsFresh(latestLogPath, info.startedAtMs))
        addEvidence(readTailText(latestLogPath, 300));
    if (!latestOutput.isEmpty())
        addEvidence(latestOutput.mid(qMax(0, latestOutput.size() - 200)).join(QLatin1Char('\n')));

    // ── 4a. Run rules and extract named capture groups ──
    // 规则里声明的 captures 与正则中的 (?<name>...) 一一对应。弱规则也记录命中，
    // 但不进入「可能原因」。
    QHash<QString, QMap<QString, QString>> capturesByRule;
    for (const CrashRule& rule : rules()) {
        QRegularExpression re(rule.pattern,
                              QRegularExpression::CaseInsensitiveOption |
                              QRegularExpression::MultilineOption);
        if (!re.isValid()) {
            qCWarning(logLaunch) << "[崩溃分析] 无效规则:" << rule.id << re.errorString();
            continue;
        }
        const QRegularExpressionMatch m = re.match(evidenceText);
        if (!m.hasMatch()) continue;
        r.matchedRules.append(rule.id);
        QMap<QString, QString> values;
        for (const QString& name : rule.captures) {
            const QString v = cleanCapture(m.captured(name));
            if (!v.isEmpty()) values.insert(name, v);
        }
        capturesByRule.insert(rule.id, values);
    }

    // 弱规则只是复述「出错了」，不能算「可能原因」；只命中弱规则时按无法推断处理。
    static const QSet<QString> kWeakRules = {
        QStringLiteral("FORGE_ERROR"),
        QStringLiteral("FABRIC_WARNINGS"),
    };

    // 把命名捕获组变成一句具体信息（涉及哪几个模组/类/文件/位置）。
    // 固定已知冲突（OptiFine 与 Forge、RTSS 与 Sodium 等）的标题本身已经点名，无需 detail。
    const auto detailFor = [this](const QString& id, const QMap<QString, QString>& caps) -> QString {
        const auto cap = [&caps](const char* key) -> QString {
            return caps.value(QString::fromLatin1(key));
        };
        if (id == QLatin1String("MOD_RESOLUTION_CONFLICT")) {
            const QString a = cap("sourcemod");
            const QString b = cap("destmod");
            if (!a.isEmpty() && !b.isEmpty())
                return tr("涉及模组：%1 与 %2 冲突").arg(a, b);
        } else if (id == QLatin1String("MOD_RESOLUTION_MISSING")) {
            const QString a = cap("sourcemod");
            const QString b = cap("destmod");
            if (!a.isEmpty() && !b.isEmpty())
                return tr("涉及模组：%1 需要前置 %2").arg(a, b);
        } else if (id == QLatin1String("MOD_RESOLUTION_MISSING_MINECRAFT")) {
            const QString a = cap("mod");
            const QString v = cap("version");
            if (!a.isEmpty() && !v.isEmpty())
                return tr("涉及模组：%1 需要 Minecraft %2").arg(a, v);
        } else if (id == QLatin1String("MOD_RESOLUTION") || id == QLatin1String("FORGEMOD_RESOLUTION")) {
            const QString reason = cap("reason");
            if (!reason.isEmpty())
                return tr("依赖详情：%1").arg(reason);
        } else if (id == QLatin1String("LOADING_CRASHED_FORGE")) {
            const QString name = cap("name");
            const QString mid = cap("id");
            if (!name.isEmpty() && !mid.isEmpty())
                return tr("涉及模组：%1（%2）").arg(name, mid);
            if (!name.isEmpty() || !mid.isEmpty())
                return tr("涉及模组：%1").arg(name.isEmpty() ? mid : name);
        } else if (id == QLatin1String("BOOTSTRAP_FAILED") || id == QLatin1String("LOADING_CRASHED_FABRIC")
                   || id == QLatin1String("MIXIN_APPLY_MOD_FAILED")) {
            const QString mid = cap("id");
            if (!mid.isEmpty())
                return tr("涉及模组：%1").arg(mid);
        } else if (id == QLatin1String("DUPLICATED_MOD")) {
            const QString name = cap("name");
            const QString path = safeCapturedPath(cap("path"));
            if (!name.isEmpty())
                return path.isEmpty() ? tr("重复模组：%1").arg(name)
                                      : tr("重复模组：%1（%2）").arg(name, path);
        } else if (id == QLatin1String("CONFIG")) {
            const QString mid = cap("id");
            const QString file = safeCapturedPath(cap("file"));
            if (!mid.isEmpty() && !file.isEmpty())
                return tr("涉及模组：%1 · 配置文件：%2").arg(mid, file);
            if (!mid.isEmpty())
                return tr("涉及模组：%1").arg(mid);
        } else if (id == QLatin1String("ENTITY") || id == QLatin1String("BLOCK")) {
            const QString type = cap("type");
            const QString loc = cap("location");
            if (!type.isEmpty()) {
                const QString label = id == QLatin1String("ENTITY") ? tr("实体") : tr("方块");
                if (loc.isEmpty())
                    return tr("%1：%2").arg(label, type);
                return tr("%1：%2 · 位置：%3").arg(label).arg(type).arg(loc);
            }
        } else if (id == QLatin1String("UNSATISFIED_LINK_ERROR")) {
            const QString name = cap("name");
            if (!name.isEmpty()) return tr("缺少本地库：%1").arg(name);
        } else if (id == QLatin1String("NO_SUCH_METHOD_ERROR") || id == QLatin1String("NO_CLASS_DEF_FOUND_ERROR")
                   || id == QLatin1String("ILLEGAL_ACCESS_ERROR")) {
            const QString cls = cap("class");
            if (!cls.isEmpty()) return tr("相关类：%1").arg(cls);
        } else if (id == QLatin1String("FILE_CHANGED")) {
            const QString file = safeCapturedPath(cap("file"));
            if (!file.isEmpty()) return tr("涉及文件：%1").arg(file);
        } else if (id == QLatin1String("TOO_OLD_JAVA")) {
            const QString expected = cap("expected");
            bool ok = false;
            const int classVer = expected.toInt(&ok);
            if (ok && classVer >= 45)
                return tr("需要 Java %1（class file %2）").arg(classVer - 44).arg(classVer);
            if (!expected.isEmpty()) return tr("class file 版本：%1").arg(expected);
        }
        return QString();
    };

    // 比通用规则更具体的规则命中时，隐藏被它涵盖的通用条目，避免同一问题重复刷屏。
    const bool hasSpecificResolution = r.matchedRules.contains(QLatin1String("MOD_RESOLUTION_CONFLICT"))
        || r.matchedRules.contains(QLatin1String("MOD_RESOLUTION_MISSING"))
        || r.matchedRules.contains(QLatin1String("MOD_RESOLUTION_MISSING_MINECRAFT"));
    const bool hasSpecificMixin = r.matchedRules.contains(QLatin1String("MIXIN_APPLY_MOD_FAILED"));

    for (const CrashRule& rule : rules()) {
        if (!capturesByRule.contains(rule.id) || kWeakRules.contains(rule.id))
            continue;
        if (rule.id == QLatin1String("MOD_RESOLUTION") && hasSpecificResolution)
            continue;
        if (rule.id == QLatin1String("MODMIXIN_FAILURE") && hasSpecificMixin)
            continue;
        // 多个规则可能给出同一个原因标题（如 JDK_9 / JAVA_VERSION_IS_TOO_HIGH 都是「Java 版本过高」）：
        // 同标题只保留第一条，避免界面上重复列出同一原因。
        if (r.possibleCauses.contains(rule.title))
            continue;
        r.possibleCauses.append(rule.title);
        r.causeDetails.append(detailFor(rule.id, capturesByRule.value(rule.id)));
        r.suggestions.append(rule.suggestion);
    }

    // 预检失败很少能命中规则：原因本身（precheckReason）已经写在上面。
    // 这里仍给启动浮层的失败面板补上下一步提示（弹窗在无法推断时只显示标准说辞）。
    if (r.type == QLatin1String("precheck") && r.suggestions.isEmpty()) {
        r.suggestions << tr("请先根据上方原因检查对应文件；完整日志可用「导出日志」打包");
        r.suggestions << tr("若是 Java 相关问题，可前往「设置 → Java」或使用一键安装");
    }

    // ── 4b. 动态 Java 版本建议（适配新版 MC：class file version 直接换算所需 Java）──
    if (r.matchedRules.contains(QLatin1String("TOO_OLD_JAVA"))) {
        static const QRegularExpression classVerRe(
            QStringLiteral(R"(UnsupportedClassVersionError: .*? version (\d+)\.0)"),
            QRegularExpression::CaseInsensitiveOption);
        const QRegularExpressionMatch cm = classVerRe.match(evidenceText);
        if (cm.hasMatch()) {
            bool ok = false;
            const int classVer = cm.captured(1).toInt(&ok);
            if (ok && classVer >= 45) {  // 45 = Java 1.1
                const int needJava = classVer - 44;  // 55→11, 61→17, 65→21, 69→25
                const QString dyn = tr("Java 版本过低：游戏/模组需要 Java %1（class file %2.0）。"
                                       "请在「设置 → Java」安装 Java %1，或使用一键安装。")
                                        .arg(needJava).arg(classVer);
                for (int i = 0; i < r.suggestions.size(); ++i) {
                    if (r.suggestions[i].contains(tr("1.17+ 需要 Java")))
                        r.suggestions[i] = dyn;
                }
            }
        }
    }

    // ── 5. Stack-trace keyword analysis (suspected mods) ──
    if (r.type == QLatin1String("minecraft") && fileIsFresh(r.filePath, info.startedAtMs)) {
        const QString crashContent = readWholeText(r.filePath);
        if (!crashContent.isEmpty()) {
            for (const QString& kw : findKeywordsFromCrashReport(crashContent)) {
                if (!r.suspectedMods.contains(kw))
                    r.suspectedMods.append(kw);
            }
        }
    }

    // ── 6. Always snapshot logs + write report (dialog export needs both) ──
    const int kInlineLimit = 6000;  // chars — beyond this, dialog shows summary only
    r.reportTooLong = r.analysisText.size() > kInlineLimit
                      || !r.suggestions.isEmpty() || !r.suspectedMods.isEmpty();

    {
        QString base = gameDir + QStringLiteral("/crash-analysis");
        QDir().mkpath(base);
        QString ts = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
        r.exportDir = base + QStringLiteral("/") + ts;
        int suffix = 1;
        while (QDir(r.exportDir).exists())
            r.exportDir = base + QStringLiteral("/") + ts + QStringLiteral("-") + QString::number(++suffix);
        QDir().mkpath(r.exportDir);

        // Export collected logs（单文件上限 4MB，超出只保留尾部）
        for (const QString& src : r.collectedLogs) {
            QFileInfo si(src);
            if (!si.exists()) continue;
            QString dst = r.exportDir + QStringLiteral("/") + si.fileName();
            if (si.fileName() == QLatin1String("analysis-report.md"))
                dst = r.exportDir + QStringLiteral("/source-") + si.fileName();
            copyLogCapped(src, dst);
        }

        r.reportFilePath = r.exportDir + QStringLiteral("/analysis-report.md");
        writeReport(r, r.reportFilePath);
    }

    if (!r.exportDir.isEmpty())
        pruneOldRuns(QFileInfo(r.exportDir).absolutePath(), kKeepRuns);

    qCInfo(logLaunch) << QStringLiteral("[崩溃分析] 完成 类型=%1 原因=%2 命中规则=%3 推断原因=%4 嫌疑模组=%5")
                             .arg(r.type, r.reason)
                             .arg(r.matchedRules.size())
                             .arg(r.possibleCauses.size())
                             .arg(r.suspectedMods.size());
    return r;
}


// ============================================================
// Export logs
// ============================================================

QString CrashDetector::exportLogs(const QString& gameDir,
                                  const QString& exportZipPath,
                                  const QString& launcherLogPath,
                                  const QStringList& recentJvmOutput,
                                  const QString& reportFilePath,
                                  const QString& fullJvmLogPath,
                                  const QString& snapshotDir)
{
    if (exportZipPath.isEmpty())
        return {};

    // 确保目标目录存在（zip 文件所在目录）
    QFileInfo zipInfo(exportZipPath);
    if (!QDir().mkpath(zipInfo.absolutePath())) {
        qCWarning(logLaunch) << "[崩溃分析] 创建导出目录失败:" << zipInfo.absolutePath();
        return {};
    }

    // 收集日志文件
    const QStringList logs = collectLogFiles(gameDir);
    const bool hasFullJvm = !fullJvmLogPath.isEmpty() && QFileInfo::exists(fullJvmLogPath);
    const bool hasSnapshot = !snapshotDir.isEmpty() && QDir(snapshotDir).exists();
    if (logs.isEmpty() && launcherLogPath.isEmpty() && recentJvmOutput.isEmpty()
        && reportFilePath.isEmpty() && !hasFullJvm && !hasSnapshot) {
        qCWarning(logLaunch) << "[崩溃分析] 没有可导出的日志";
        return {};
    }

    QZipWriter zip(exportZipPath);
    zip.setCompressionPolicy(QZipWriter::AlwaysCompress);
    int added = 0;
    QSet<QString> addedNames;

    const auto readCapped = [](const QString& path, qint64 maxBytes) -> QByteArray {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return {};
        const qint64 size = f.size();
        if (size > maxBytes) {
            f.seek(size - maxBytes);
            QByteArray note = QStringLiteral("[日志过大（%1 MB），仅保留最后 %2 MB]\n")
                                  .arg(size / 1024 / 1024).arg(maxBytes / 1024 / 1024).toUtf8();
            return note + f.readAll();
        }
        return f.readAll();
    };
    const auto addEntry = [&zip, &added, &addedNames](const QString& name, const QByteArray& data) {
        if (name.isEmpty() || data.isEmpty() || addedNames.contains(name)) return;
        addedNames.insert(name);
        zip.addFile(name, data);
        added++;
    };

    // 1a. JVM 全量输出（用户要求：全输出保留为独立文件）
    if (hasFullJvm) {
        addEntry(QStringLiteral("jvm-output.txt"), readCapped(fullJvmLogPath, 32LL * 1024 * 1024));
    }

    // 1b. JVM 最近输出截取（启动器捕获的异常相关部分，独立文件）
    if (!recentJvmOutput.isEmpty()) {
        addEntry(QStringLiteral("jvm-output-recent.txt"),
                 recentJvmOutput.join(QLatin1Char('\n')).toUtf8());
    }

    // 1c. 分析时的日志快照：保证导出内容与当时分析看到的一致，
    //     即使之后玩家直接重启游戏、latest.log 被覆盖，也仍能导出这次崩溃的现场。
    if (hasSnapshot) {
        const QFileInfoList snapFiles = QDir(snapshotDir).entryInfoList(
            QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo& fi : snapFiles) {
            if (fi.fileName() == QLatin1String("analysis-report.md"))
                continue;
            addEntry(fi.fileName(), readCapped(fi.absoluteFilePath(), 64LL * 1024 * 1024));
        }
    }

    // 2. 崩溃报告 / hs_err / latest.log / debug.log
    for (const QString& src : logs) {
        // 顶层目录打平（仅文件名），避免路径嵌套
        addEntry(QFileInfo(src).fileName(), readCapped(src, 64LL * 1024 * 1024));
    }

    // 3. 启动器日志
    if (!launcherLogPath.isEmpty() && QFileInfo::exists(launcherLogPath)) {
        addEntry(QStringLiteral("launcher-log.txt"), readCapped(launcherLogPath, 8LL * 1024 * 1024));
    }

    // 4. 启动器诊断结果（分析报告 markdown）
    if (!reportFilePath.isEmpty() && QFileInfo::exists(reportFilePath))
        addEntry(QStringLiteral("analysis-report.md"), readCapped(reportFilePath, 8LL * 1024 * 1024));

    zip.close();
    if (added == 0 || !QFile::exists(exportZipPath)) {
        QFile::remove(exportZipPath);
        return {};
    }

    qCInfo(logLaunch) << "[崩溃分析] 日志已打包 文件=" << exportZipPath << "条目数=" << added;
    return exportZipPath;
}

// ============================================================
// Report writer
// ============================================================

bool CrashDetector::writeReport(const CrashReport& r, const QString& reportFilePath)
{
    QFile f(reportFilePath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text))
        return false;

    QTextStream out(&f);
    out.setEncoding(QStringConverter::Utf8);

    const QString typeText = r.type == QLatin1String("jvm") ? QStringLiteral("JVM 崩溃") :
                             r.type == QLatin1String("minecraft") ? QStringLiteral("Minecraft 崩溃") :
                             r.type == QLatin1String("precheck") ? QStringLiteral("启动前检查未通过") :
                             r.type == QLatin1String("exit") ? QStringLiteral("游戏异常退出（未生成崩溃报告）") :
                             QStringLiteral("游戏日志");
    out << "# Shadow Launcher 崩溃分析报告\n\n";
    out << "- 生成时间: " << QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) << "\n";
    out << "- 游戏版本: " << (r.gameVersion.isEmpty() ? QStringLiteral("未知") : r.gameVersion) << "\n";
    out << "- 类型: " << typeText << "\n";
    out << "- 崩溃时间: " << (r.timestamp.isValid()
                                 ? r.timestamp.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))
                                 : QStringLiteral("未知")) << "\n";
    out << "- 进程状态: " << (r.exitSummary.isEmpty() ? QStringLiteral("未知") : r.exitSummary) << "\n";
    out << "- 直接报错: " << r.reason << "\n";
    if (r.type == QLatin1String("minecraft") || r.type == QLatin1String("jvm")) {
        out << "- 崩溃日志: " << r.filePath << "\n\n";
    } else {
        out << "- 崩溃日志: 无\n";
        if (!r.filePath.isEmpty())
            out << "- 游戏日志: " << r.filePath << "\n";
        out << "\n";
    }

    out << "## 游戏崩溃事实说明\n\n";
    if (!r.description.isEmpty())
        out << r.description << "\n\n";

    out << "## 可能原因推断\n\n";
    if (!r.possibleCauses.isEmpty()) {
        for (int i = 0; i < r.possibleCauses.size(); ++i) {
            out << "### " << (i + 1) << ". " << r.possibleCauses[i] << "\n\n";
            if (i < r.causeDetails.size() && !r.causeDetails[i].isEmpty())
                out << "- " << r.causeDetails[i] << "\n\n";
            if (i < r.suggestions.size())
                out << r.suggestions[i] << "\n\n";
        }
    } else {
        out << (r.inferenceFallback.isEmpty()
                    ? QStringLiteral("暂时无法从现有日志推断出明确原因，可导出完整报告进一步排查。")
                    : r.inferenceFallback) << "\n\n";
        if (!r.suspectedMods.isEmpty())
            out << "- 疑似相关关键词（不保证）：" << r.suspectedMods.join(QStringLiteral(" · ")) << "\n\n";
    }

    if (!r.suspectedMods.isEmpty()) {
        out << "## 疑似相关关键词（仅供参考，不保证是原因）\n\n";
        for (const QString& mod : r.suspectedMods)
            out << "- " << mod << "\n";
        out << "\n";
    }

    if (!r.analysisText.isEmpty()) {
        out << "## 完整日志\n\n```text\n";
        out << r.analysisText;
        out << "\n```\n";
    }

    f.close();
    return true;
}

// ============================================================
// Legacy parsers (kept from v1)
// ============================================================

CrashReport CrashDetector::parseJvmCrash(const QString& filePath)
{
    CrashReport r;
    r.type = QStringLiteral("jvm");
    r.filePath = filePath;
    r.timestamp = QFileInfo(filePath).lastModified();

    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return r;

    QTextStream in(&f);
    QStringList lines;
    while (!in.atEnd()) {
        lines.append(in.readLine());
    }
    f.close();

    for (int i = 0; i < lines.size() && i < 20; ++i) {
        const QString& line = lines[i];

        if (line.startsWith(QLatin1String("#"))) {
            static const QRegularExpression sigRe(
                QStringLiteral(R"(#\s+(SIG\w+|EXCEPTION_\w+)\s*\()"),
                QRegularExpression::CaseInsensitiveOption);
            auto m = sigRe.match(line);
            if (m.hasMatch()) {
                r.reason = m.captured(1);
                r.description = tr("JVM 崩溃: %1").arg(r.reason);
                break;
            }

            static const QRegularExpression internalRe(
                QStringLiteral(R"(#\s+Internal\s+Error\s*\(([^)]+)\))"),
                QRegularExpression::CaseInsensitiveOption);
            m = internalRe.match(line);
            if (m.hasMatch()) {
                r.reason = m.captured(1).trimmed();
                r.description = tr("JVM 内部错误: %1").arg(r.reason);
                break;
            }
        }
    }

    if (r.reason.isEmpty()) {
        r.reason = QStringLiteral("Unknown JVM crash");
        r.description = tr("JVM 异常崩溃，详见崩溃报告");
    }

    r.suspectedMods = extractSuspectedMods(lines);
    r.isValid = true;

    qCInfo(logLaunch) << QStringLiteral("[崩溃检测] JVM崩溃解析完成 原因=%1").arg(r.reason);
    return r;
}

CrashReport CrashDetector::parseMinecraftCrash(const QString& filePath)
{
    CrashReport r;
    r.type = QStringLiteral("minecraft");
    r.filePath = filePath;
    r.timestamp = QFileInfo(filePath).lastModified();

    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return r;

    QTextStream in(&f);
    QStringList lines;
    while (!in.atEnd()) {
        lines.append(in.readLine());
    }
    f.close();

    QString description;
    QString reason;

    for (const QString& line : lines) {
        if (line.startsWith(QLatin1String("Description: "))) {
            reason = line.mid(13).trimmed();
        }

        if (line.startsWith(QLatin1String("// ")) || line.startsWith(QLatin1String("//"))) {
            QString descLine = line.mid(3).trimmed();
            if (!descLine.isEmpty() && descLine != QLatin1String("Minecraft Crash Report ----")
                && !descLine.startsWith(QLatin1String("Description:"))) {
                if (description.isEmpty())
                    description = descLine;
                else if (description.length() < 200)
                    description += QStringLiteral(" | ") + descLine;
            }
        }

        if (line.startsWith(QLatin1String("A detailed walkthrough")) ||
            line.startsWith(QLatin1String("-- Head --"))) {
            break;
        }
    }

    if (reason.isEmpty()) {
        reason = description.isEmpty()
                     ? QStringLiteral("Unknown Minecraft crash")
                     : description;
    }

    if (description.isEmpty()) {
        description = reason;
    }

    r.reason = reason;
    r.description = description.left(200);
    r.suspectedMods = extractSuspectedMods(lines);
    r.isValid = true;

    qCInfo(logLaunch) << QStringLiteral("[崩溃检测] MC崩溃解析完成 原因=%1").arg(r.reason);
    return r;
}

QStringList CrashDetector::extractSuspectedMods(const QStringList& lines)
{
    QStringList mods;
    // 只从堆栈/日志行里出现的 [xxx.jar] 取线索；
    // 崩溃报告里的 `-- Mod List --` 是「已安装的全部模组」，不能当成嫌疑列表。
    static const QRegularExpression modRe(QStringLiteral(R"(\[([\w-]+(?:-[\d.]+)?\.jar)\])"));
    for (const QString& line : lines) {
        auto it = modRe.globalMatch(line);
        while (it.hasNext()) {
            auto m = it.next();
            QString jarName = m.captured(1);
            jarName.remove(QRegularExpression(QStringLiteral(R"(-\d+[.\d]*.*)")));
            if (!mods.contains(jarName))
                mods.append(jarName);
        }
    }

    return mods;
}

} // namespace ShadowLauncher
