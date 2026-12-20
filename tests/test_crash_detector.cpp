// SPDX-License-Identifier: AGPL-3.0-or-later
// CrashDetector v3 regression:
//   - only evidence produced during THIS session is analysed
//   - a clearly matched rule becomes a possible cause; weak/generic rules do not
//   - when nothing can be inferred the standard wording is always available
//   - all reports (crash report, game logs, JVM output, launcher log, analysis) export as one zip
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QDateTime>
#include <QTextStream>
#include <QRegularExpression>
#include <private/qzipreader_p.h>
#include <private/qzipwriter_p.h>

#include "core/crash_detector.h"
#include "utils/logger.h"

using namespace ShadowLauncher;

static int g_failed = 0;

static void check(bool ok, const QString& what)
{
    if (!ok) {
        ++g_failed;
        fprintf(stderr, "  FAIL: %s\n", qPrintable(what));
    } else {
        fprintf(stdout, "  ok: %s\n", qPrintable(what));
    }
}

static void writeText(const QString& path, const QString& text)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text);
    f.write(text.toUtf8());
    f.close();
}

static void setMtime(const QString& path, qint64 ms)
{
    QFile f(path);
    if (f.open(QIODevice::ReadWrite))
        f.setFileTime(QDateTime::fromMSecsSinceEpoch(ms), QFileDevice::FileModificationTime);
}

static QString readAll(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    return QString::fromUtf8(f.readAll());
}

static CrashSessionInfo runtimeInfo(qint64 startedAtMs)
{
    CrashSessionInfo info;
    info.startedAtMs = startedAtMs;
    info.runtime = true;
    info.gameVersion = QStringLiteral("test-26.2");
    info.exitCode = 1;
    info.exitCrashed = false;
    info.exitCodeKnown = true;
    info.processAlive = false;
    info.trigger = QStringLiteral("process_exit");
    return info;
}

static QString detailForCause(const CrashReport& r, const QString& title)
{
    const int i = r.possibleCauses.indexOf(title);
    if (i < 0 || i >= r.causeDetails.size()) return {};
    return r.causeDetails.at(i);
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    initLogger(QDir::tempPath() + QStringLiteral("/shadow-crash-test-log"));
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 sessionStart = now - 5000;

    // ── 1. Fresh OOM crash report → clear cause ──
    fprintf(stdout, "[1] fresh OOM crash report\n");
    {
        QTemporaryDir dir;
        const QString crash = dir.path() + QStringLiteral("/crash-reports/crash-2026-12-20_12.00.00-client.txt");
        writeText(crash, QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "// Ouch. That hurt :(\n"
            "Time: 2026-12-20 12:00:00\n"
            "Description: Ticking entity\n\n"
            "java.lang.OutOfMemoryError: Java heap space\n"
            "\tat net.minecraft.world.level.Level.tick(Level.java:1)\n"
            "A detailed walkthrough of the error, its code path and all known details is as follows:\n"
            "----------------\n"
            "-- Mod List --\n"
            "Sodium | 0.6.0 | minecraft\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(r.type == QLatin1String("minecraft"), QStringLiteral("type = minecraft"));
        check(r.isValid, QStringLiteral("report valid"));
        check(r.possibleCauses.contains(QStringLiteral("内存不足")), QStringLiteral("cause inferred: 内存不足"));
        check(r.suggestions.size() == r.possibleCauses.size(), QStringLiteral("cause/advice aligned"));
        check(r.gameVersion == QLatin1String("test-26.2"), QStringLiteral("game version carried"));
        check(r.exitSummary.contains(QStringLiteral("退出码 1")), QStringLiteral("exit summary has exit code"));
        check(QFileInfo::exists(r.reportFilePath), QStringLiteral("analysis report written"));
        const QString md = readAll(r.reportFilePath);
        check(md.contains(QStringLiteral("## 可能原因推断")), QStringLiteral("report has inference section"));
        check(md.contains(QStringLiteral("内存不足")), QStringLiteral("report contains inferred cause"));
        check(md.contains(QStringLiteral("游戏崩溃事实说明")), QStringLiteral("report has facts section"));
        check(!r.inferenceFallback.isEmpty(), QStringLiteral("fallback wording always populated"));
    }

    // ── 2. Stale crash report from an older session must be ignored ──
    fprintf(stdout, "[2] stale crash report ignored\n");
    {
        QTemporaryDir dir;
        const QString crash = dir.path() + QStringLiteral("/crash-reports/crash-old.txt");
        writeText(crash, QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: java.lang.OutOfMemoryError\n\n"
            "java.lang.OutOfMemoryError: Java heap space\n"));
        setMtime(crash, now - 3600 * 1000);
        check(CrashDetector::findCrashArtifact(dir.path(), sessionStart).isEmpty(),
              QStringLiteral("stale artifact not returned"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(r.type == QLatin1String("exit"), QStringLiteral("no fresh evidence → type exit"));
        check(r.possibleCauses.isEmpty(), QStringLiteral("no cause inferred from stale report"));
        check(r.suggestions.isEmpty(), QStringLiteral("no advice from stale report"));
        check(!r.inferenceFallback.isEmpty(), QStringLiteral("standard wording present"));
        const QString md = readAll(r.reportFilePath);
        check(md.contains(r.inferenceFallback), QStringLiteral("report shows standard wording"));
        check(!md.contains(QStringLiteral("Java heap space")), QStringLiteral("stale log text not in report"));
        check(r.reason.contains(QStringLiteral("未生成崩溃报告")), QStringLiteral("reason states no crash report"));
    }

    // ── 3. Unknown crash → standard wording, no made-up cause ──
    fprintf(stdout, "[3] unknown crash shows standard wording\n");
    {
        QTemporaryDir dir;
        const QString crash = dir.path() + QStringLiteral("/crash-reports/crash-unknown.txt");
        writeText(crash, QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "// Something odd happened\n"
            "Description: Testing something weird\n\n"
            "java.lang.IllegalStateException: mystery failure\n"
            "\tat some.unknown.mod.Thing.run(Thing.java:9)\n"
            "A detailed walkthrough of the error, its code path and all known details is as follows:\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(r.type == QLatin1String("minecraft"), QStringLiteral("type = minecraft"));
        check(r.matchedRules.isEmpty(), QStringLiteral("no rule matched"));
        check(r.possibleCauses.isEmpty(), QStringLiteral("no possible causes"));
        check(r.suggestions.isEmpty(), QStringLiteral("no advice without cause"));
        check(r.inferenceFallback == QStringLiteral("暂时无法从现有日志推断出明确原因，可导出完整报告进一步排查。"),
              QStringLiteral("standard wording exact"));
    }

    // ── 4. Weak generic rule only (FORGE_ERROR) is not a diagnosis ──
    fprintf(stdout, "[4] weak rule does not pretend to be a cause\n");
    {
        QTemporaryDir dir;
        const QString crash = dir.path() + QStringLiteral("/crash-reports/crash-forge.txt");
        writeText(crash, QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: Forge error\n\n"
            "An exception was thrown, the game will display an error screen and halt.\n"
            "(some generic detail)\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(r.matchedRules.contains(QStringLiteral("FORGE_ERROR")), QStringLiteral("weak rule matched"));
        check(r.possibleCauses.isEmpty(), QStringLiteral("weak rule excluded from causes"));
        check(r.suggestions.isEmpty(), QStringLiteral("weak rule advice excluded"));
        check(!r.inferenceFallback.isEmpty(), QStringLiteral("falls back to standard wording"));
    }

    // ── 5. Debug crash key → specific cause ──
    fprintf(stdout, "[5] manually triggered debug crash is recognised\n");
    {
        QTemporaryDir dir;
        const QString crash = dir.path() + QStringLiteral("/crash-reports/crash-debug.txt");
        writeText(crash, QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: Manually triggered debug crash\n\n"
            "java.lang.Throwable: Manually triggered debug crash\n"
            "\tat net.minecraft.client.Minecraft.crash(Minecraft.java:1)\n"
            "A detailed walkthrough of the error, its code path and all known details is as follows:\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(r.possibleCauses.contains(QStringLiteral("手动触发的调试崩溃")),
              QStringLiteral("cause inferred: 手动触发的调试崩溃"));
        check(r.suggestions.size() == r.possibleCauses.size(), QStringLiteral("advice aligned"));
    }

    // ── 6. Old error early in latest.log must not mislead inference ──
    fprintf(stdout, "[6] old exception at top of latest.log does not cause false OOM\n");
    {
        QTemporaryDir dir;
        QString log = QStringLiteral("[12:00:00] [main/ERROR] [Test]: java.lang.OutOfMemoryError: Java heap space\n");
        for (int i = 0; i < 350; ++i)
            log += QStringLiteral("[12:00:01] [main/INFO] [Test]: ordinary tick line %1\n").arg(i);
        writeText(dir.path() + QStringLiteral("/logs/latest.log"), log);
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(r.type == QLatin1String("log"), QStringLiteral("type = log"));
        check(r.matchedRules.isEmpty(), QStringLiteral("old OOM outside tail not matched"));
        check(r.possibleCauses.isEmpty(), QStringLiteral("no false OOM cause"));
        check(!r.inferenceFallback.isEmpty(), QStringLiteral("standard wording shown"));
    }

    // ── 7. JVM hs_err is picked up ──
    fprintf(stdout, "[7] fresh hs_err_pid log recognised\n");
    {
        QTemporaryDir dir;
        const QString hs = dir.path() + QStringLiteral("/hs_err_pid1234.log");
        writeText(hs, QStringLiteral(
            "#\n"
            "# A fatal error has been detected by the Java Runtime Environment:\n"
            "#\n"
            "#  EXCEPTION_ACCESS_VIOLATION (0xc0000005) at pc=0x00007ff0, pid=1234, tid=5678\n"
            "#\n"));
        check(CrashDetector::findCrashArtifact(dir.path(), sessionStart) == QFileInfo(hs).absoluteFilePath(),
              QStringLiteral("hs_err found as fresh artifact"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(r.type == QLatin1String("jvm"), QStringLiteral("type = jvm"));
        check(r.reason.contains(QStringLiteral("EXCEPTION_ACCESS_VIOLATION")), QStringLiteral("jvm reason parsed"));
        check(!r.inferenceFallback.isEmpty(), QStringLiteral("fallback wording present"));
    }

    // ── 8. Integrated export contains every report type ──
    fprintf(stdout, "[8] integrated zip export\n");
    {
        QTemporaryDir dir;
        QTemporaryDir launcherLogDir;
        const QString runDir = dir.path() + QStringLiteral("/game");
        const QString crash = runDir + QStringLiteral("/crash-reports/crash-2026-12-20_12.00.00-client.txt");
        writeText(crash, QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: Manually triggered debug crash\n\n"
            "java.lang.Throwable: Manually triggered debug crash\n"
            "A detailed walkthrough of the error, its code path and all known details is as follows:\n"));
        writeText(runDir + QStringLiteral("/logs/latest.log"), QStringLiteral("[12:00:00] [main/INFO] [Test]: hello\n"));
        writeText(runDir + QStringLiteral("/logs/debug.log"), QStringLiteral("[12:00:00] [main/DEBUG] [Test]: debug\n"));
        writeText(runDir + QStringLiteral("/logs/shadow-jvm-output.log"), QStringLiteral("jvm full output line\n"));
        const QString launcherLog = launcherLogDir.path() + QStringLiteral("/shadow_launcher_test.log");
        writeText(launcherLog, QStringLiteral("launcher log line\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(runDir, {QStringLiteral("recent stderr line")}, launcherLog,
                                       {}, runtimeInfo(sessionStart));
        const QString zipPath = dir.path() + QStringLiteral("/export-test.zip");
        const QString out = d.exportLogs(runDir, zipPath, launcherLog,
                                         {QStringLiteral("recent stderr line")},
                                         r.reportFilePath, runDir + QStringLiteral("/logs/shadow-jvm-output.log"),
                                         r.exportDir);
        check(out == zipPath, QStringLiteral("export returns zip path"));
        QZipReader zip(zipPath);
        QStringList names;
        for (const QZipReader::FileInfo& fi : zip.fileInfoList())
            names.append(fi.filePath);
        zip.close();
        check(names.contains(QStringLiteral("analysis-report.md")), QStringLiteral("zip has analysis-report.md"));
        check(names.contains(QStringLiteral("jvm-output.txt")), QStringLiteral("zip has jvm-output.txt"));
        check(names.contains(QStringLiteral("jvm-output-recent.txt")), QStringLiteral("zip has jvm-output-recent.txt"));
        check(names.contains(QStringLiteral("latest.log")), QStringLiteral("zip has latest.log"));
        check(names.contains(QStringLiteral("debug.log")), QStringLiteral("zip has debug.log"));
        check(names.contains(QFileInfo(crash).fileName()), QStringLiteral("zip has original crash report"));
        check(names.contains(QStringLiteral("launcher-log.txt")), QStringLiteral("zip has launcher-log.txt"));
        check(names.contains(QStringLiteral("shadow_launcher_test.log")), QStringLiteral("zip has launcher snapshot"));
    }

    // ── 9. JVM OOM only in process output → reason + cause both from that evidence ──
    fprintf(stdout, "[9] JVM output OOM without crash report\n");
    {
        QTemporaryDir dir;
        writeText(dir.path() + QStringLiteral("/logs/latest.log"),
                  QStringLiteral("[12:00:00] [main/INFO] [Test]: normal line\n"));
        const QStringList out = {
            QStringLiteral("[12:00:01] [main/INFO] [Test]: entering world"),
            QStringLiteral("Terminating due to java.lang.OutOfMemoryError: Java heap space")
        };
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), out, {}, {}, runtimeInfo(sessionStart));
        check(r.type == QLatin1String("log"), QStringLiteral("type = log"));
        check(r.reason.contains(QStringLiteral("OutOfMemoryError")),
              QStringLiteral("direct error taken from JVM output"));
        check(r.possibleCauses.contains(QStringLiteral("内存不足")),
              QStringLiteral("cause inferred from JVM output"));
        check(r.exitSummary == QStringLiteral("已退出（退出码 1）"),
              QStringLiteral("exit summary concise"));
    }

    // ── 10. Forced kill (non-zero exit, no crash evidence) must not look like a crash ──
    fprintf(stdout, "[10] classify JVM output evidence\n");
    {
        check(!CrashDetector::outputIndicatesJvmCrash({}), QStringLiteral("empty output is not a crash"));
        check(!CrashDetector::outputIndicatesJvmCrash({
                  QStringLiteral("[12:00:00] [Render thread/INFO] [Test]: stopping"),
                  QStringLiteral("[12:00:01] [Render thread/INFO] [Test]: saving chunks")
              }), QStringLiteral("normal log + forced termination is not a crash"));
        check(CrashDetector::outputIndicatesJvmCrash({
                  QStringLiteral("[12:00:00] [Render thread/INFO] [Test]: entering world"),
                  QStringLiteral("Terminating due to java.lang.OutOfMemoryError: Java heap space")
              }), QStringLiteral("OOM exit is a crash"));
        check(CrashDetector::outputIndicatesJvmCrash({
                  QStringLiteral("# A fatal error has been detected by the Java Runtime Environment")
              }), QStringLiteral("JVM fatal error is a crash"));
        // 很久以前被模组捕获打印的异常，不在最后 60 行内 → 不作为退出时的崩溃证据
        QStringList old = { QStringLiteral("java.lang.OutOfMemoryError: caught by mod") };
        for (int i = 0; i < 80; ++i) old << QStringLiteral("[INFO] normal line %1").arg(i);
        check(!CrashDetector::outputIndicatesJvmCrash(old),
              QStringLiteral("old caught exception outside tail is not crash evidence"));
    }

    // ── 11. Two rules with the same title must not duplicate the cause in the dialog ──
    fprintf(stdout, "[11] duplicate rule titles are deduplicated\n");
    {
        QTemporaryDir dir;
        const QString crash = dir.path() + QStringLiteral("/crash-reports/crash-java-high.txt");
        writeText(crash, QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: Java version mismatch\n\n"
            "java.lang.UnsupportedClassVersionError: Unsupported class file major version 69\n"
            "java.lang.ClassCastException: class jdk.internal.misc.Unsafe cannot be cast\n"
            "A detailed walkthrough of the error, its code path and all known details is as follows:\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(r.matchedRules.contains(QStringLiteral("JDK_9"))
              && r.matchedRules.contains(QStringLiteral("JAVA_VERSION_IS_TOO_HIGH")),
              QStringLiteral("both Java-high rules matched"));
        check(r.possibleCauses.count(QStringLiteral("Java 版本过高")) == 1,
              QStringLiteral("same cause title appears once"));
        check(r.possibleCauses.size() == r.suggestions.size(),
              QStringLiteral("deduplicated cause/advice stay aligned"));
    }

    // ── 12. Every declared capture name must be a named group in its regex ──
    fprintf(stdout, "[12] capture names match regex named groups\n");
    {
        for (const CrashRule& rule : CrashDetector::rules()) {
            const QRegularExpression re(rule.pattern,
                                        QRegularExpression::CaseInsensitiveOption |
                                        QRegularExpression::MultilineOption);
            check(re.isValid(), QStringLiteral("regex valid: ") + rule.id);
            if (!re.isValid()) continue;
            const QStringList names = re.namedCaptureGroups();
            for (const QString& cap : rule.captures) {
                if (!names.contains(cap))
                    check(false, rule.id + QStringLiteral(" missing named group ") + cap);
            }
        }
    }

    // ── 13. Fabric mod conflict → concrete mod pair ──
    fprintf(stdout, "[13] concrete mod conflict capture\n");
    {
        QTemporaryDir dir;
        writeText(dir.path() + QStringLiteral("/crash-reports/crash-conflict.txt"), QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: Mod resolution failure\n\n"
            "ModResolutionException: Found conflicting mods: sodium conflicts with iris\n"
            "A detailed walkthrough of the error, its code path and all known details is as follows:\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        const QString detail = detailForCause(r, QStringLiteral("模组冲突"));
        check(r.possibleCauses.contains(QStringLiteral("模组冲突")), QStringLiteral("conflict cause present"));
        check(detail == QStringLiteral("涉及模组：sodium 与 iris 冲突"),
              QStringLiteral("conflict detail names both mods"));
        check(!r.possibleCauses.contains(QStringLiteral("模组依赖解析失败")),
              QStringLiteral("generic resolution cause suppressed"));
        check(r.possibleCauses.size() == r.causeDetails.size()
              && r.possibleCauses.size() == r.suggestions.size(),
              QStringLiteral("cause/detail/advice aligned"));
        const QString md = readAll(r.reportFilePath);
        check(md.contains(QStringLiteral("涉及模组：sodium 与 iris 冲突")),
              QStringLiteral("report contains concrete conflict"));
    }

    // ── 14. Missing required mod → concrete dependency ──
    fprintf(stdout, "[14] concrete missing dependency capture\n");
    {
        QTemporaryDir dir;
        writeText(dir.path() + QStringLiteral("/crash-reports/crash-missing.txt"), QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: Mod resolution failure\n\n"
            "ModResolutionException: Could not find required mod: create requires flywheel\n"
            "A detailed walkthrough of the error, its code path and all known details is as follows:\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(detailForCause(r, QStringLiteral("缺少必需模组"))
                  == QStringLiteral("涉及模组：create 需要前置 flywheel"),
              QStringLiteral("missing dependency detail"));
        check(!r.possibleCauses.contains(QStringLiteral("模组依赖解析失败")),
              QStringLiteral("generic resolution cause suppressed"));
    }

    // ── 15. Missing Minecraft version → specific mod + required version ──
    fprintf(stdout, "[15] mod requires another Minecraft version\n");
    {
        QTemporaryDir dir;
        writeText(dir.path() + QStringLiteral("/crash-reports/crash-mcver.txt"), QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: Mod resolution failure\n\n"
            "ModResolutionException: Could not find required mod: fancymod requires {minecraft @ 1.20.1}\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(detailForCause(r, QStringLiteral("模组与 MC 版本不匹配"))
                  == QStringLiteral("涉及模组：fancymod 需要 Minecraft 1.20.1"),
              QStringLiteral("Minecraft version dependency detail"));
        check(!r.possibleCauses.contains(QStringLiteral("缺少必需模组")),
              QStringLiteral("generic missing rule does not also match"));
    }

    // ── 16. Forge loading crash, Mixin, config, duplicate mod captures ──
    fprintf(stdout, "[16] Forge/Mixin/config/duplicate captures\n");
    {
        QTemporaryDir dir;
        writeText(dir.path() + QStringLiteral("/crash-reports/crash-mods.txt"), QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: Multiple mod failures for capture test\n\n"
            "LoaderExceptionModCrash: Caught exception from Awesome Mod (awesomemod)\n"
            "Mixin apply for mod jade failed\n"
            "Failed loading config file config/create-client.toml of type TOML for modid create\n"
            "Found a duplicate mod sodium at C:/Users/someone/AppData/Roaming/.minecraft/mods/sodium.jar\n"
            "A detailed walkthrough of the error, its code path and all known details is as follows:\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(detailForCause(r, QStringLiteral("Forge 加载模组崩溃"))
                  == QStringLiteral("涉及模组：Awesome Mod（awesomemod）"),
              QStringLiteral("Forge crashed mod name + id"));
        check(detailForCause(r, QStringLiteral("Mixin 应用失败")) == QStringLiteral("涉及模组：jade"),
              QStringLiteral("Mixin failed mod id"));
        check(detailForCause(r, QStringLiteral("配置文件加载失败"))
                  == QStringLiteral("涉及模组：create · 配置文件：config/create-client.toml"),
              QStringLiteral("config failure mod + relative file"));
        check(detailForCause(r, QStringLiteral("重复模组"))
                  == QStringLiteral("重复模组：sodium（sodium.jar）"),
              QStringLiteral("duplicate mod name + safe basename"));
        check(!detailForCause(r, QStringLiteral("重复模组")).contains(QStringLiteral("Users")),
              QStringLiteral("absolute user path not leaked into detail"));
        check(r.possibleCauses.size() == r.causeDetails.size()
              && r.possibleCauses.size() == r.suggestions.size(),
              QStringLiteral("cause/detail/advice aligned"));
        check(!r.possibleCauses.contains(QStringLiteral("Mixin 注入失败")),
              QStringLiteral("generic mixin cause suppressed by specific rule"));
    }

    // ── 17. Old Java version captures required class file version ──
    fprintf(stdout, "[17] Java too old detail\n");
    {
        QTemporaryDir dir;
        writeText(dir.path() + QStringLiteral("/crash-reports/crash-java-old.txt"), QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: java.lang.UnsupportedClassVersionError\n\n"
            "java.lang.UnsupportedClassVersionError: example/Foo has been compiled by a more recent version: foo version 61.0\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(detailForCause(r, QStringLiteral("Java 版本过低"))
                  == QStringLiteral("需要 Java 17（class file 61）"),
              QStringLiteral("Java version detail from class file version"));
    }

    // ── 18. Mod List is not a suspect list; stack keywords are heuristic only ──
    fprintf(stdout, "[18] mod list not treated as suspects; keywords labelled heuristic\n");
    {
        QTemporaryDir dir;
        writeText(dir.path() + QStringLiteral("/crash-reports/crash-unknown-mods.txt"), QStringLiteral(
            "---- Minecraft Crash Report ----\n"
            "Description: Some unknown failure\n\n"
            "java.lang.IllegalStateException: mystery\n"
            "\tat some.unknown.Thing.run(Thing.java:9)\n"
            "A detailed walkthrough of the error, its code path and all known details is as follows:\n"
            "-- Mod List --\n"
            "Sodium | 0.6.0 | minecraft\n"
            "Iris | 1.7.0 | minecraft\n"));
        CrashDetector d;
        CrashReport r = d.analyzeCrash(dir.path(), {}, {}, {}, runtimeInfo(sessionStart));
        check(r.possibleCauses.isEmpty(), QStringLiteral("no confirmed cause"));
        check(!r.suspectedMods.contains(QStringLiteral("Sodium"))
              && !r.suspectedMods.contains(QStringLiteral("Iris")),
              QStringLiteral("installed Mod List entries are not suspects"));
        check(r.suspectedMods.contains(QStringLiteral("some")), QStringLiteral("stack keyword kept as heuristic"));
        const QString md = readAll(r.reportFilePath);
        check(md.contains(QStringLiteral("疑似相关关键词（不保证）：")),
              QStringLiteral("report labels keywords as uncertain"));
    }

    if (g_failed == 0) {
        fprintf(stdout, "CrashDetectorTest: ALL PASS\n");
        return 0;
    }
    fprintf(stderr, "CrashDetectorTest: %d FAILED\n", g_failed);
    return 1;
}
