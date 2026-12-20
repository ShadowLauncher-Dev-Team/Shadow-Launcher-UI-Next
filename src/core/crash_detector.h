// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QDateTime>
#include <QVariantMap>

namespace ShadowLauncher {

/// 一次游戏会话的上下文（崩溃监测 / 启动前检查失败共用）。
/// startedAtMs: 本次会话开始时间（epoch 毫秒）；只有此前不久之后产生的报告/日志才算本次证据，
///              避免把上一次会话遗留的 crash-reports 当成这次崩溃的原因。
/// runtime:     游戏进程已经启动过、运行期间发生的异常（走崩溃提示弹窗）；
///              false 表示启动阶段失败（走启动浮层的失败面板）。
struct CrashSessionInfo {
    qint64 startedAtMs = 0;      // 0 = 不做时间过滤（旧调用 / 单测）
    bool runtime = false;
    QString gameVersion;
    int exitCode = 0;
    bool exitCrashed = false;    // QProcess::CrashExit（被信号终止等）
    bool exitCodeKnown = true;   // 关闭启动器后才退出的接管进程拿不到退出码
    bool processAlive = false;   // 崩溃报告出现时进程仍在（停在游戏自带崩溃界面）
    QString trigger;             // process_exit / crash_file / detached_exit / precheck
};

/// Result of scanning for a crash report
struct CrashReport {
    QString type;           // "jvm" / "minecraft" / "log" / "exit" / "precheck"（启动前检查失败）
    QString reason;         // Short crash reason (e.g. "java.lang.OutOfMemoryError")
    QString description;    // 1-2 line human-readable summary
    QStringList suspectedMods;  // 堆栈中的疑似相关关键词（启发式，不保证是原因；不包含整份 Mod List）
    QString filePath;       // Absolute path to the crash report file
    QDateTime timestamp;    // When the crash occurred
    bool isValid = false;   // false if no crash report found

    // ── Full analysis (v2) ──
    QStringList suggestions;     // Human-readable fix suggestions (from matched rules)
    QStringList matchedRules;    // Rule ids that matched
    QStringList collectedLogs;   // All log files collected for this analysis
    QStringList jvmOutput;       // Raw game process output (stdout+stderr, for display)
    QString analysisText;        // Full analysis text (for report document)
    QString reportFilePath;      // Path of generated report document ("" if inline only)
    QString exportDir;           // Directory where logs were exported ("" if not exported)
    bool reportTooLong = false;  // true → report written to file, dialog shows summary only

    // ── Runtime crash notice (v3) ──
    QStringList possibleCauses;  // 明确命中规则的原因标题（与 suggestions 一一对应；空 = 无法推断）
    QStringList causeDetails;    // 与 possibleCauses 一一对应的具体信息（涉及模组/冲突对/类名/位置；可为空串）
    QString inferenceFallback;   // 无法推断原因时的标准说辞（必须始终可显示，绝不空白/异常）
    QString gameVersion;         // 发生崩溃的版本 id
    int exitCode = 0;
    bool exitCrashed = false;
    bool exitCodeKnown = true;
    bool processAlive = false;
    bool runtime = false;
    QString exitSummary;         // 进程状态的人话说明
    bool hasInference() const { return !possibleCauses.isEmpty(); }

    QVariantMap toVariantMap() const;

    Q_GADGET
    Q_PROPERTY(QString type MEMBER type)
    Q_PROPERTY(QString reason MEMBER reason)
    Q_PROPERTY(QString description MEMBER description)
    Q_PROPERTY(QStringList suspectedMods MEMBER suspectedMods)
    Q_PROPERTY(QString filePath MEMBER filePath)
    Q_PROPERTY(QDateTime timestamp MEMBER timestamp)
    Q_PROPERTY(bool isValid MEMBER isValid)
    Q_PROPERTY(QStringList suggestions MEMBER suggestions)
    Q_PROPERTY(QStringList matchedRules MEMBER matchedRules)
    Q_PROPERTY(QStringList collectedLogs MEMBER collectedLogs)
    Q_PROPERTY(QStringList jvmOutput MEMBER jvmOutput)
    Q_PROPERTY(QString reportFilePath MEMBER reportFilePath)
    Q_PROPERTY(QString exportDir MEMBER exportDir)
    Q_PROPERTY(bool reportTooLong MEMBER reportTooLong)
    Q_PROPERTY(QStringList possibleCauses MEMBER possibleCauses)
    Q_PROPERTY(QStringList causeDetails MEMBER causeDetails)
    Q_PROPERTY(QString inferenceFallback MEMBER inferenceFallback)
    Q_PROPERTY(QString gameVersion MEMBER gameVersion)
    Q_PROPERTY(int exitCode MEMBER exitCode)
    Q_PROPERTY(bool exitCrashed MEMBER exitCrashed)
    Q_PROPERTY(bool exitCodeKnown MEMBER exitCodeKnown)
    Q_PROPERTY(bool processAlive MEMBER processAlive)
    Q_PROPERTY(bool runtime MEMBER runtime)
    Q_PROPERTY(QString exitSummary MEMBER exitSummary)
};

/// A single crash-analysis rule (ported from 主流启动器 CrashReportAnalyzer)
struct CrashRule {
    QString id;            // Rule identifier
    QString pattern;       // Regex pattern (QRegularExpression syntax)
    QStringList captures;  // Named capture groups to extract
    QString suggestion;    // Human-readable fix suggestion (Chinese)
    QString title;         // Short human-readable rule name (Chinese)
};

class CrashDetector : public QObject {
    Q_OBJECT

public:
    explicit CrashDetector(QObject* parent = nullptr);

    /// Scan for the latest crash report in the game directory.
    /// Returns a CrashReport with isValid=true if found.
    CrashReport scanLatestCrash(const QString& gameDir);

    /// Full crash analysis (v2):
    ///   1. Collect all relevant logs (crash reports + hs_err + latest.log + debug.log)
    ///   2. Run the rule engine over concatenated log text
    ///   3. Extract stack-trace keywords → suspected mods
    ///   4. Build suggestions from matched rules
    ///   5. Export collected logs + write report document if analysis is too long
    /// latestOutput: last N lines captured from the game process (optional)
    /// precheckReason: 启动前检查失败时的「阶段：原因」。
    ///   预检失败没有崩溃报告可读，结论就是这句话；
    ///   交给 detector 而不是事后改 map，导出的报告才会写到真正原因。
    CrashReport analyzeCrash(const QString& gameDir,
                             const QStringList& latestOutput = {},
                             const QString& launcherLogPath = {},
                             const QString& precheckReason = {},
                             const CrashSessionInfo& info = {});

    /// 在 gameDir 下寻找「本次会话产生的」最新崩溃证据：
    ///   crash-reports/crash-*.txt、crash-reports/fml-crash-*.txt、根目录 hs_err_pid*.log
    /// 以及可选的 hsErrOverridePath（如 %TEMP%/hs_err_pid<PID>.log）。
    /// 返回绝对路径；没有则返回空串。sessionStartMs 为 0 时不过滤时间。
    static QString findCrashArtifact(const QString& gameDir, qint64 sessionStartMs = 0,
                                     const QString& hsErrOverridePath = {});

    /// 进程输出尾部是否包含明确的 JVM 致命错误标记（OOM、fatal error、访问冲突等）。
    /// 仅凭「非 0 退出码」不算崩溃：任务管理器/外部工具强制结束进程也会返回非 0，
    /// 必须结合新的崩溃报告/hs_err 或这里返回 true 才判定为崩溃。
    static bool outputIndicatesJvmCrash(const QStringList& recentOutput);

    /// Export all relevant logs (crash reports, hs_err, latest.log, debug.log,
    /// launcher log, JVM process output (full + recent), analysis report) into a zip.
    /// Returns the zip path, or "" on failure.
    QString exportLogs(const QString& gameDir,
                       const QString& exportZipPath,
                       const QString& launcherLogPath = {},
                       const QStringList& recentJvmOutput = {},
                       const QString& reportFilePath = {},
                       const QString& fullJvmLogPath = {},
                       const QString& snapshotDir = {});

    /// Write a full analysis report document (markdown) to reportFilePath.
    /// Returns true on success.
    bool writeReport(const CrashReport& r, const QString& reportFilePath);

    /// The rule engine (static, reusable).
    static QList<CrashRule> rules();
    /// Run all rules against logText, return matched rule ids.
    static QStringList matchRules(const QString& logText);
    /// Extract stack-trace keywords from a crash report (主流启动器-style blacklist filter).
    static QStringList findKeywordsFromCrashReport(const QString& crashReport);

private:
    /// Parse a hs_err_pid*.log (JVM crash) file
    CrashReport parseJvmCrash(const QString& filePath);
    /// Parse a crash-reports/crash-*.txt (Minecraft crash) file
    CrashReport parseMinecraftCrash(const QString& filePath);
    /// Extract suspected mod names from crash report lines
    QStringList extractSuspectedMods(const QStringList& lines);
    /// Collect all log files relevant to a crash into a sorted list (newest first)
    QStringList collectLogFiles(const QString& gameDir);
    /// Build a suggestion list from matched rule ids
    static QStringList suggestionsForRules(const QStringList& matchedRuleIds);
};

} // namespace ShadowLauncher
