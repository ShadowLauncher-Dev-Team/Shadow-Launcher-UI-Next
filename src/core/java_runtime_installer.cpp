#include <QPointer>
// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#include "java_runtime_installer.h"

#include "http_client.h"
#include "../utils/logger.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QCoreApplication>
#include <QRegularExpression>
#include <QLockFile>
#include <QBuffer>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QEventLoop>
#include <QTimer>
#include <QThreadPool>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QSet>
#include <QVariantMap>
#include <thread>

#ifdef Q_OS_WIN
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <private/qzipreader_p.h>

namespace ShadowLauncher {

// ============================================================
// 构造 / 架构检测
// ============================================================

// ── 2026-11-25 审计：ZIP 条目路径净化 ──
// 规则与 core/modpack/modpack_common.cpp:80 的 sanitizeRelPath 完全一致（解压层同一套口径）。
// 这里必须自带一份拷贝：JavaAutoInstallTest / JavaCancelTest 两个自测目标只链接本文件
// + http_client，如果改成引用 modpack 的符号会直接链接失败。
// 返回空字符串 = 非法条目（绝对路径 / 盘符 / ".." / Windows 非法字符 / 控制字符）。
static QString safeZipEntryPath(const QString& entryName)
{
    QString name = entryName;
    name.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (name.startsWith(QLatin1Char('/')))
        return {};
    if (name.length() >= 2 && name[1] == QLatin1Char(':') && name[0].isLetter())
        return {};
    QStringList safe;
    const QStringList parts = name.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        if (part == QLatin1String("..") || part == QLatin1String("."))
            return {};
        // Win32 会剥掉每个分量结尾的空格与点，".. " 因此等价于 ".."
        if (part.endsWith(QLatin1Char(' ')) || part.endsWith(QLatin1Char('.')))
            return {};
        for (const QChar c : part) {
            if (c == QLatin1Char(':') || c == QLatin1Char('*') || c == QLatin1Char('?')
                || c == QLatin1Char('"') || c == QLatin1Char('<') || c == QLatin1Char('>')
                || c == QLatin1Char('|') || c.unicode() < 0x20) {
                return {};
            }
        }
        safe.append(part);
    }
    return safe.isEmpty() ? QString() : safe.join(QLatin1Char('/'));
}

// 从 Adoptium 文件名里抓版本号并按数值比较（2026-11-06）
// 例：OpenJDK8U-jdk_x64_windows_hotspot_8u504b01.zip → (8, 504, 1)
//     OpenJDK17U-jdk_x64_windows_hotspot_17.0.20.1_1.zip → (17, 20, 1)
// 目的：镜像里同时存在多个补丁版时，用数值挑最新，而不是字符串序（8u99 会排在 8u504 之后）。
static QVector<int> parseJavaZipVersion(const QString& fileName)
{
    static const QRegularExpression re8(QStringLiteral("_(\\d+)u(\\d+)(?:b(\\d+))?"));
    static const QRegularExpression re9(QStringLiteral("_(\\d+)\\.(\\d+)\\.(\\d+)"));
    QVector<int> v;
    auto m8 = re8.match(fileName);
    if (m8.hasMatch()) {
        v << m8.captured(1).toInt() << m8.captured(2).toInt()
          << (m8.captured(3).isEmpty() ? 0 : m8.captured(3).toInt());
        return v;
    }
    auto m9 = re9.match(fileName);
    if (m9.hasMatch())
        v << m9.captured(1).toInt() << m9.captured(2).toInt() << m9.captured(3).toInt();
    return v;
}

QString JavaRuntimeInstaller::pickNewestZip(const QStringList& zipUrls)
{
    if (zipUrls.isEmpty()) return {};
    QString best = zipUrls.first();
    QVector<int> bestV = parseJavaZipVersion(QFileInfo(best).fileName());
    for (const QString& u : zipUrls) {
        const QVector<int> v = parseJavaZipVersion(QFileInfo(u).fileName());
        if (v.size() != bestV.size()) continue;   // 解析不出/长度不同 → 不参与比较
        for (int i = 0; i < v.size(); ++i) {
            if (v[i] != bestV[i]) {
                if (v[i] > bestV[i]) { best = u; bestV = v; }
                break;
            }
        }
    }
    return best;
}

JavaRuntimeInstaller::JavaRuntimeInstaller(QObject* parent)
    : QObject(parent)
    , m_cpuArch(detectCpuArch())
{
    qCInfo(logJava) << QStringLiteral("[Java安装] 初始化 架构=%1").arg(m_cpuArch);
    // 前置检测完成后自动继续安装流程（installRequiredJavas 触发扫描后等待此回调）
    connect(this, &JavaRuntimeInstaller::systemJavaScanFinished,
            this, &JavaRuntimeInstaller::runInstallAfterScan);
    cleanupStaleCache();
}

/// 启动清理：删除上次崩溃/失败残留的临时 zip 与残缺目录
void JavaRuntimeInstaller::cleanupStaleCache()
{
    // 统一用 applicationDirPath（与安装缓存 javaInstallDir 一致，避免 currentPath 漂移）
    const QString cacheRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/java_cache");
    QDir root(cacheRoot);
    if (!root.exists()) return;

    // 1. 残留临时 zip（注意 . 开头文件默认被 QDir 过滤，需 QDir::Hidden）
    const QStringList tmpZips = root.entryList({ QStringLiteral(".tmp-jdk-*.zip") },
                                               QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QString& f : tmpZips) {
        // 2026-12-17：另一个启动器进程可能正持锁下载/解压该 major —— 旧实现不持锁直接删
        // 它的临时 zip / 半解压目录，两个实例并存时互相破坏安装。这里按 major 锁探测：
        const QString major = f.mid(QStringLiteral(".tmp-jdk-").length()).section(QLatin1Char('.'), 0, 0);
        QLockFile probe(cacheRoot + QStringLiteral("/jdk-%1.lock").arg(major));
        probe.setStaleLockTime(600000);
        if (!probe.tryLock(0)) continue;   // 有进程在安装该版本 → 不清理
        QFile::remove(cacheRoot + QStringLiteral("/") + f);
        probe.unlock();
        qCInfo(logJava) << QStringLiteral("[Java安装] 清理残留临时文件: %1").arg(f);
    }

    // 2. 半解压残留目录（**只删 java.exe 都不存在的**）
    // ── 2026-11-06 修正 ──
    // 旧逻辑会在这里对每个目录跑 java -version（waitForFinished 8s）来判断完整性，
    // 超时就当成"残缺"→ removeRecursively()。冷盘/杀软正在扫刚解压的 190MB JDK 时，
    // 8 秒很容易不够 → 下次启动把刚装好的 Java 删掉，用户看到"装了又没了"。
    // 现在只做确定性判断：没有 bin/java.exe 的目录才是残留；
    // 有 java.exe 的一律留给安装流程校验（installJavaAsync 会 verifyJavaMajor + isJavaComplete，
    // 失败时删了重装，那条路径有明确日志，不会静默消失）。
    const QStringList dirs = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& d : dirs) {
        bool ok = false;
        d.toInt(&ok);
        if (!ok) continue;  // 只处理数字版本目录
        const QString exe = cacheRoot + QStringLiteral("/") + d + QStringLiteral("/bin/java.exe");
        if (QFile::exists(exe))
            continue;  // 有 java.exe → 交给安装流程判断，这里不动
        QLockFile probe(cacheRoot + QStringLiteral("/jdk-%1.lock").arg(d));
        probe.setStaleLockTime(600000);
        if (!probe.tryLock(0)) continue;   // 另一进程正在安装这个 major，不删它的半成品
        QDir sub(cacheRoot + QStringLiteral("/") + d);
        if (sub.isEmpty()) {
            sub.rmdir(cacheRoot + QStringLiteral("/") + d);  // 空目录
        } else {
            sub.removeRecursively();
            qCInfo(logJava) << QStringLiteral("[Java安装] 清理半解压残留目录: %1").arg(d);
        }
        probe.unlock();
    }
}

QString JavaRuntimeInstaller::detectCpuArch()
{
    // 1. QSysInfo 报告（Qt 编译目标架构，够用）
    QString arch = QSysInfo::currentCpuArchitecture();  // x86_64 / i686 / arm / arm64 ...

    // 2. Windows 下用 PROCESSOR_ARCHITECTURE 环境变量做权威检测
    //    （Qt 的 currentCpuArchitecture 在 32 位进程跑 64 位系统时会误报 x86）
#ifdef Q_OS_WIN
    QByteArray env = qgetenv("PROCESSOR_ARCHITECTURE");
    if (!env.isEmpty()) {
        const QString pa = QString::fromLatin1(env).toLower();
        if (pa.contains(QLatin1String("amd64")) || pa.contains(QLatin1String("x86_64")))
            return QStringLiteral("x64");
        if (pa.contains(QLatin1String("arm64")))
            return QStringLiteral("aarch64");
        if (pa.contains(QLatin1String("x86")))
            return QStringLiteral("x32");
        // PROCESSOR_ARCHITEW6432: 32 位进程跑 64 位系统
        QByteArray wow = qgetenv("PROCESSOR_ARCHITEW6432");
        if (wow.contains("AMD64") || wow.contains("arm64"))
            arch = QString::fromLatin1(wow).toLower();
    }
#endif

    if (arch == QLatin1String("x86_64") || arch == QLatin1String("amd64"))
        return QStringLiteral("x64");
    if (arch == QLatin1String("i386") || arch == QLatin1String("i486")
        || arch == QLatin1String("i586") || arch == QLatin1String("i686")
        || arch == QLatin1String("x86"))
        return QStringLiteral("x32");
    if (arch == QLatin1String("arm64") || arch == QLatin1String("aarch64"))
        return QStringLiteral("aarch64");
    if (arch == QLatin1String("arm"))
        return QStringLiteral("arm");
    return QStringLiteral("unknown");
}

// ============================================================
// 一键安装
// ============================================================

void JavaRuntimeInstaller::installRequiredJavas()
{
    if (m_running) {
        emit logMessage(tr("Java 安装已在运行中"));
        return;
    }
    m_running = true;
    m_cancelled = false;
    m_currentStep = 0;
    emit runningChanged();
    emit progressChanged();

    // ── 前置检测（异步完整扫描）→ 完成后自动进入安装流程 ──
    m_statusText = tr("正在扫描系统中已有的 Java...");
    emit progressChanged();
    if (m_scanThreadRunning) {
        // 扫描已在进行中（如设置页加载时触发过）——等待其完成回调
        m_waitingForScan = true;
        emit logMessage(tr("Java 扫描已在进行中，等待完成..."));
    } else {
        m_waitingForScan = true;
        scanSystemJavas();
    }
}

/// 扫描完成回调：执行实际安装
void JavaRuntimeInstaller::runInstallAfterScan()
{
    if (!m_running) {
        m_waitingForScan = false;
        return;  // 安装未在进行（纯 UI 刷新场景）
    }
    m_waitingForScan = false;
    const int detectedCount = m_detectedJavas.size();
    emit logMessage(tr("前置检测完成：系统中已有 %1 个 Java 运行时").arg(detectedCount));

    // 架构降级策略
    if (m_cpuArch == QLatin1String("aarch64")) {
        // Temurin 17/25 无 Windows ARM64（Adoptium API 实测 0 结果），
        // Win11 ARM64 通过 Prism x64 模拟运行
        emit logMessage(tr("当前系统为 ARM64，将安装 x64 版 Java（Windows 11 可通过模拟运行）"));
    } else if (m_cpuArch == QLatin1String("arm")) {
        emit finished(false, tr("当前系统为 32 位 ARM，暂不支持自动安装 Java。请手动安装 Java 后重试。"));
        m_running = false;
        emit runningChanged();
        return;
    } else if (m_cpuArch == QLatin1String("unknown")) {
        emit finished(false, tr("无法检测系统架构，请手动安装 Java。"));
        m_running = false;
        emit runningChanged();
        return;
    }

    // 安装清单：{版本, 类型, 标签}（成员 m_planItems，异步回调需要）
    // ── 2026-08-17：全部改 JDK（JRE 裁剪了 jdk.crypto.ec 等模块，NeoForge 1.21.8+
    //    认证库 com.nimbusds.jose.jwt 依赖 EC 模块，JRE 缺失会导致启动崩溃
    //    "Module jdk.crypto.ec not found"。JDK 包含全部模块，一劳永逸。）
    m_planItems = {
        { 8,  QStringLiteral("jdk"), QStringLiteral("Java 8 (JDK)") },
        { 17, QStringLiteral("jdk"), QStringLiteral("Java 17 (JDK)") },
        { 25, QStringLiteral("jdk"), QStringLiteral("Java 25 (JDK)") },
    };
    m_installedCount = 0;
    m_skippedCount = 0;

    // 异步串联安装三个版本（每个版本下载/解压/验证完成后才进入下一个）
    installNext(0);
}

/// 安装链：处理第 idx 个版本
void JavaRuntimeInstaller::installNext(int idx)
{
    if (m_cancelled) {
        emit finished(false, tr("Java 安装已取消"));
        m_running = false;
        emit runningChanged();
        return;
    }
    if (idx >= m_planItems.size()) {
        m_statusText = tr("全部 Java 就绪（已安装 %1 个，跳过 %2 个）")
                           .arg(m_installedCount).arg(m_skippedCount);
        emit progressChanged();
        emit finished(true, {});
        m_running = false;
        emit runningChanged();
        return;
    }

    const PlanItem& item = m_planItems[idx];
    m_currentStep = idx + 1;
    m_retriedThisRound = false;
    m_lastFailedMajor = item.major;
    emit progressChanged();

    const bool isJdkTarget = (item.type == QLatin1String("jdk"));
    const QString cacheExe = QCoreApplication::applicationDirPath()
        + QStringLiteral("/java_cache/%1/bin/java.exe").arg(item.major);

    // ── 前置检测跳过逻辑 ──
    // 规则（见 isRequired）：已有同 major 的 JDK，或含 jdk.crypto.ec 的完整 JRE → 跳过。
    // 缺损 JRE（Adoptium 裁剪版，无 crypto.ec）不算满足：NeoForge 1.21.8+ 的认证库
    // 依赖 EC 模块，装上去也会崩，所以仍按预设类型补装 JDK。
    if (!isRequired(item.major, isJdkTarget)) {
        m_statusText = tr("已检测到 %1，跳过").arg(existingJavaLabel(item.major));
        emit progressChanged();
        emit javaInstalled(item.label, existingJavaPath(item.major), true);
        m_skippedCount++;
        installNext(idx + 1);
        return;
    }

    // 启动器自身缓存已有（版本 + 完整性校验通过）→ 跳过
    if (QFile::exists(cacheExe)
        && verifyJavaMajor(cacheExe) == item.major
        && isJavaComplete(cacheExe)) {
        qCInfo(logJava) << QStringLiteral("[Java安装] %1 已存在于缓存，跳过").arg(item.label);
        m_statusText = tr("%1 已在启动器缓存中，跳过").arg(item.label);
        emit progressChanged();
        emit javaInstalled(item.label, cacheExe, true);
        m_skippedCount++;
        installNext(idx + 1);
        return;
    }

    m_statusText = tr("正在安装 %1...").arg(item.label);
    emit progressChanged();

    installJavaAsync(item.major, item.type,
        [this, idx](bool ok, const QString& error, const QString& exe) {
            onInstallDone(idx, ok, error, exe);
        });
}

/// 单个版本安装完成回调（含自动重试）
void JavaRuntimeInstaller::onInstallDone(int idx, bool ok, const QString& error, const QString& exe)
{
    const PlanItem item = m_planItems[idx];  // 值拷贝（retry lambda 捕获用）
    if (!ok) {
        // 网络抖动自动重试一次（非取消场景）
        if (!m_cancelled && !m_retriedThisRound) {
            m_retriedThisRound = true;
            m_statusText = tr("%1 安装失败，正在自动重试...").arg(item.label);
            emit progressChanged();
            emit logMessage(tr("%1 安装失败（%2），正在自动重试...").arg(item.label, error));
            // 延迟 800ms 后重试（给网络/锁释放时间）
            QTimer::singleShot(800, this, [this, idx, item]() {
                if (m_cancelled) {
                    // 2026-12-17：退避窗口里用户取消 → 旧实现照常再入并复位取消标志，
                    // 取消后仍然下载安装并报成功。
                    emit finished(false, tr("Java 安装已取消"));
                    m_running = false;
                    m_jobActive = false;
                    emit runningChanged();
                    return;
                }
                m_internalRetry = true;
                installJavaAsync(item.major, item.type,
                    [this, idx](bool ok2, const QString& err2, const QString& exe2) {
                        onInstallDone(idx, ok2, err2, exe2);
                    });
            });
            return;
        }
        if (m_cancelled) {
            emit finished(false, tr("Java 安装已取消"));
        } else {
            emit finished(false, error.isEmpty()
                ? tr("%1 安装失败，请检查网络后重试").arg(item.label)
                : tr("%1 安装失败: %2").arg(item.label, error));
        }
        m_running = false;
        emit runningChanged();
        return;
    }
    emit javaInstalled(item.label, exe, false);
    m_installedCount++;
    installNext(idx + 1);
}

void JavaRuntimeInstaller::cancelInstall()
{
    m_cancelled = true;
    // 立即中止进行中的下载（如果有）
    if (m_job.dlHandle) {
        m_job.dlHandle->abort();
        m_job.dlHandle = nullptr;
    }
    // 2026-12-17：列 zip 列表阶段也在途一个请求 —— 旧实现没有句柄可 abort，
    // 取消后仍会继续走完列表并整包下载。这里一并中止。
    if (m_job.listReply) {
        m_job.listReply->abort();
        m_job.listReply = nullptr;
    }
    emit logMessage(tr("Java 安装取消请求已发送（当前版本下载完成后停止）"));
}

// ============================================================
// 前置检测：扫描系统已有 Java
// ============================================================

QVariantList JavaRuntimeInstaller::detectedSystemJavas() const
{
    return m_detectedJavas;
}

QVariantList JavaRuntimeInstaller::scanSystemJavas()
{
    // 完整扫描在后台线程执行，避免阻塞 UI（递归扫目录可能耗时数百 ms）
    if (m_scanThreadRunning)
        return m_detectedJavas;
    m_scanThreadRunning = true;

    QThreadPool::globalInstance()->start([self = QPointer<JavaRuntimeInstaller>(this)]() {
        QVariantList results;
        QSet<QString> seen;

        auto collect = [&](const QString& exePath) {
            if (exePath.isEmpty()) return;
            const QFileInfo fi(exePath);
            if (!fi.isFile()) return;
            const QString binDir = QDir::cleanPath(fi.absolutePath()).toLower();
            if (seen.contains(binDir) || isSpecialPath(binDir)) return;

            // 版本解析
            QProcess proc;
            proc.start(exePath, { QStringLiteral("-version") });
            if (!proc.waitForFinished(8000) || proc.exitCode() != 0)
                return;
            const QString output = QString::fromUtf8(proc.readAllStandardError());
            static const QRegularExpression verRe(QStringLiteral("version\\s+\"([^\"]+)\""));
            auto m = verRe.match(output);
            if (!m.hasMatch()) return;
            const QString rawVer = m.captured(1);   // 显示用原值：1.8.0_512
            QString ver = rawVer;
            ver.replace(QLatin1Char('_'), QLatin1Char('.'));   // 仅用于解析主版本
            const QStringList parts = ver.split(QLatin1Char('.'));
            if (parts.isEmpty()) return;
            int major = parts[0].toInt();
            if (major == 1 && parts.size() > 1)
                major = parts[1].toInt();  // 1.8.0 → 8
            if (major <= 0) return;

            // 完整性校验：-version 能跑 ≠ 完整（bin 解压了但 lib/modules 缺失时
            // 照样能输出版本号，但实际无法运行）。残缺 Java 不列入检测列表，
            // 视为缺失 → 会重新安装。
            if (!isJavaComplete(exePath)) {
                qCInfo(logJava) << QStringLiteral("[Java安装] 检测到残缺 Java（忽略）: %1").arg(exePath);
                return;
            }

            // JDK 判定：同目录存在 javac.exe
            const bool isJdk = QFile::exists(QDir(fi.absolutePath()).filePath(QStringLiteral("javac.exe")));
            seen.insert(binDir);

            QVariantMap entry;
            entry[QStringLiteral("major")] = major;
            entry[QStringLiteral("version")] = rawVer;   // 审计修复：别再显示成 1.8.0.512
            entry[QStringLiteral("path")] = exePath;
            entry[QStringLiteral("isJdk")] = isJdk;
            results.append(entry);
            qCInfo(logJava) << QStringLiteral("[Java安装] 检测到 Java %1 %2: %3")
                                   .arg(major).arg(isJdk ? QStringLiteral("JDK") : QStringLiteral("JRE")).arg(exePath);
        };

        auto scanDir = [&](const QString& dir, int depth) {
            auto impl = [&](auto&& self, const QString& d, int cur) -> void {
                if (cur > depth) return;
                QDir qd(d);
                if (!qd.exists()) return;
                // 本目录标准布局 bin/java.exe
                const QString direct = d + QStringLiteral("/bin/java.exe");
                if (QFile::exists(direct)) collect(direct);
                const QString flat = d + QStringLiteral("/java.exe");
                if (QFile::exists(flat)) collect(flat);
                // 递归子目录
                const auto entries = qd.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
                for (const auto& entry : entries) {
                    if (entry.isSymLink() || entry.isShortcut()) continue;
                    const QString lower = entry.fileName().toLower();
                    if (lower == QLatin1String("system32") || lower == QLatin1String("syswow64")
                        || lower == QLatin1String("windows"))
                        continue;
                    self(self, entry.absoluteFilePath(), cur + 1);
                }
            };
            impl(impl, dir, 0);
        };

        // 1. JAVA_HOME / JDK_HOME
        const QString javaHome = qEnvironmentVariable("JAVA_HOME");
        if (!javaHome.isEmpty()) scanDir(javaHome, 3);
        const QString jdkHome = qEnvironmentVariable("JDK_HOME");
        if (!jdkHome.isEmpty() && jdkHome != javaHome) scanDir(jdkHome, 3);

        // 2. PATH (where java)
        {
            QProcess proc;
            proc.start(QStringLiteral("where"), { QStringLiteral("java") });
            if (proc.waitForFinished(5000) && proc.exitCode() == 0) {
                const QStringList lines = QString::fromLocal8Bit(proc.readAllStandardOutput())
                                              .split(QRegularExpression(QStringLiteral("[\\r\\n]")), Qt::SkipEmptyParts);
                for (const QString& line : lines)
                    collect(QDir::cleanPath(line.trimmed()));
            }
        }

        // 3. 启动器自身缓存 java_cache/*/bin/java.exe
        {
            const QString cacheRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/java_cache");
            QDir cd(cacheRoot);
            if (cd.exists()) {
                for (const QString& sub : cd.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
                    scanDir(cacheRoot + QStringLiteral("/") + sub, 2);
            }
        }

        // 4. 常见安装目录（递归完整扫描，深度 5）
        {
            static const QStringList commonRoots = {
                QStringLiteral("C:/Program Files/Java"),
                QStringLiteral("C:/Program Files/Eclipse Adoptium"),
                QStringLiteral("C:/Program Files/Adoptium"),
                QStringLiteral("C:/Program Files/Amazon Corretto"),
                QStringLiteral("C:/Program Files/Microsoft"),
                QStringLiteral("C:/Program Files/Zulu"),
                QStringLiteral("C:/Program Files (x86)/Java"),
                QStringLiteral("C:/Program Files (x86)/Eclipse Adoptium"),
                QStringLiteral("C:/Program Files (x86)/Adoptium"),
                QStringLiteral("C:/Program Files (x86)/Zulu"),
                QStringLiteral("%USERPROFILE%/.jdks"),
                // MC 官方 runtime（自建 .minecraft 与官方启动器都会装；jre-legacy/jre-x64 等）
                QStringLiteral("%APPDATA%/.minecraft/runtime"),
                QStringLiteral("%USERPROFILE%/AppData/Roaming/.minecraft/runtime"),
                QStringLiteral("C:/Program Files (x86)/Minecraft Launcher/runtime"),
                QStringLiteral("C:/Program Files (x86)/Minecraft/runtime"),
            };
            for (const QString& raw : commonRoots) {
                QString root = raw;
                if (root.startsWith(QLatin1Char('%'))) {
                    const int end = root.indexOf(QLatin1Char('%'), 1);
                    if (end > 1) {
                        const QString var = root.mid(1, end - 1);
                        const QString val = qEnvironmentVariable(var.toLocal8Bit());
                        if (val.isEmpty()) continue;
                        root = val + root.mid(end + 1);
                    }
                }
                scanDir(root, 5);
            }
        }

        // 5. Windows 注册表（JDK/JRE JavaHome）
        {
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
                            scanDir(QString::fromWCharArray(home), 3);
                        }
                        RegCloseKey(hSub);
                    }
                    ++idx;
                    nameLen = 256;
                }
                RegCloseKey(hKey);
            }
#endif
        }

        // 回到主线程发布结果
        if (!self) return;
        QMetaObject::invokeMethod(self.data(), [self, results]() {
            if (!self) return;
            self->m_detectedJavas = results;
            self->m_seenBinDirs.clear();
            self->m_scanThreadRunning = false;
            qCInfo(logJava) << QStringLiteral("[Java安装] 前置检测完成 共检测到 %1 个 Java")
                                   .arg(results.size());
            emit self->systemJavaScanFinished();
        }, Qt::QueuedConnection);
    });

    return m_detectedJavas;
}

bool JavaRuntimeInstaller::isSpecialPath(const QString& binDir)
{
    const QString lower = binDir.toLower();
    return lower.contains(QLatin1String("javapath_target_"))
        || lower.contains(QLatin1String("java8path_target_"))
        || lower.contains(QLatin1String("javatmp"))
        || lower.contains(QLatin1String("system32"))
        || lower.contains(QLatin1String("syswow64"));
}

bool JavaRuntimeInstaller::isRequired(int major, bool targetIsJdk) const
{
    // ── 2026-08-18：JRE 完整即满足，只有缺损 JRE 才需要 JDK ──
    // 判断标准：JRE/JDK 必须含 jdk.crypto.ec 模块（NeoForge 1.21.8+ 认证库
    // com.nimbusds.jose.jwt 依赖 EC 加密）。Adoptium JRE 被裁剪了该模块
    // （--list-modules 仅 49 个，无 crypto.ec），用户已装的完整版 JRE
    // （含 crypto.ec）无需再装 JDK。
    for (const auto& entry : m_detectedJavas) {
        const QVariantMap e = entry.toMap();
        if (e.value(QStringLiteral("major")).toInt() != major)
            continue;
        const QString path = e.value(QStringLiteral("path")).toString();
        if (path.isEmpty()) continue;
        if (targetIsJdk) {
            // 目标 JDK：已有 JDK 或完整 JRE 都算满足
            if (e.value(QStringLiteral("isJdk")).toBool())
                return false;
            if (hasCryptoEcModule(path))
                return false;   // 完整 JRE（含 crypto.ec）→ 满足
            continue;           // 缺损 JRE → 不满足，继续找/需要 JDK
        }
        return false;           // 目标 JRE：同 major 任意完整类型满足
    }
    return true;
}

/// 校验 java.exe 是否含 jdk.crypto.ec 模块
/// - Java 9+：执行 java --list-modules，查 jdk.crypto.ec（模块系统）
/// - Java 8：EC 实现（sun/ec）内置于 rt.jar，无模块系统 → 完整即视为含 EC
bool JavaRuntimeInstaller::hasCryptoEcModule(const QString& javaExe)
{
    const int major = verifyJavaMajor(javaExe);
    if (major <= 0)
        return false;
    if (major < 9)
        return true;   // Java 8 无模块裁剪机制，rt.jar 内嵌 EC

    QProcess proc;
    proc.start(javaExe, {QStringLiteral("--list-modules")});
    if (!proc.waitForFinished(8000))
        return false;
    const QString output = QString::fromUtf8(proc.readAllStandardOutput());
    return output.contains(QLatin1String("jdk.crypto.ec"));
}

/// 已检测到的同 major Java 的显示名（"Java 17 (JDK)"）
static QString existingJavaLabelFor(const QVariantList& list, int major)
{
    for (const auto& entry : list) {
        const QVariantMap e = entry.toMap();
        if (e.value(QStringLiteral("major")).toInt() == major) {
            return QStringLiteral("Java %1 (%2)")
                .arg(major)
                .arg(e.value(QStringLiteral("isJdk")).toBool() ? QStringLiteral("JDK") : QStringLiteral("JRE"));
        }
    }
    return QStringLiteral("Java %1").arg(major);
}

QString JavaRuntimeInstaller::existingJavaLabel(int major) const
{
    return existingJavaLabelFor(m_detectedJavas, major);
}

QString JavaRuntimeInstaller::existingJavaPath(int major) const
{
    for (const auto& entry : m_detectedJavas) {
        const QVariantMap e = entry.toMap();
        if (e.value(QStringLiteral("major")).toInt() == major)
            return e.value(QStringLiteral("path")).toString();
    }
    return {};
}

// ============================================================
// 单版本异步安装（状态机：列目录 → 下载 → 解压 → 验证）
// ============================================================

void JavaRuntimeInstaller::installJavaAsync(int majorVersion, const QString& type,
                                            std::function<void(bool, const QString&, const QString&)> onDone,
                                            const QString& archOverride)
{
    // ── 单任务互斥（2026-11-06）──
    // 下面会整体重置 m_job。若已有任务在跑（设置页一键安装 + 启动流程同时要 Java），
    // 直接拒绝，避免前一个任务的回调被吞掉 → 永久"正在安装"、m_running 卡死。
    if (m_jobActive) {
        qCWarning(logJava) << QStringLiteral("[Java安装] 已有安装任务在跑，拒绝并发请求 major=%1").arg(majorVersion);
        if (onDone) onDone(false, tr("已有 Java 安装任务在进行中，请等待完成"), QString());
        return;
    }
    m_jobActive = true;
    if (!m_internalRetry) {
        // 每次任务起点复位取消标志：否则上一次的取消会让本次解压在第一个条目就中止；
        // 自动重试再入不进这里（不得把退避窗口里的用户取消冲掉）。
        m_cancelled = false;
    }
    m_internalRetry = false;
    m_job = InstallJob{};
    m_job.major = majorVersion;
    m_job.type = type;
    m_job.arch = archOverride;
    m_job.retryCount = 0;
    m_job.javaDir = QCoreApplication::applicationDirPath() + QStringLiteral("/java_cache/%1").arg(majorVersion);
    m_job.javaExe = m_job.javaDir + QStringLiteral("/bin/java.exe");
    m_job.zipPath = QCoreApplication::applicationDirPath()
        + QStringLiteral("/java_cache/.tmp-jdk-%1.zip").arg(majorVersion);
    m_job.onDone = std::move(onDone);

    // ── 缓存校验（后台线程）──
    // 2026-12-17：旧实现在主线程同步跑 verifyJavaMajor/isJavaComplete/hasCryptoEcModule
    // （每项都要 QProcess waitForFinished(8000) 等 `java.exe -version/--list-modules`，
    // 锁前锁后各跑一遍，最坏卡 UI 几十秒且取消无法及时响应）。现在全部放到线程池，
    // 回主线程只做状态判断与发起网络请求。
    const int gen = ++m_javaCheckGen;
    const QString javaDir = m_job.javaDir;
    const QString javaExe = m_job.javaExe;
    const QString typeCopy = type;
    QPointer<JavaRuntimeInstaller> self(this);
    QThreadPool::globalInstance()->start([self, gen, majorVersion, javaDir, javaExe, typeCopy]() {
        if (!self) return;
        auto cacheUsable = [&]() -> bool {
            if (!QFile::exists(javaExe)) return false;
            if (verifyJavaMajor(javaExe) != majorVersion) return false;
            if (!isJavaComplete(javaExe)) return false;
            if (typeCopy == QLatin1String("jdk")) {
                const QString javacExe = javaDir + QStringLiteral("/bin/javac.exe");
                return QFile::exists(javacExe) || hasCryptoEcModule(javaExe);
            }
            return true;
        };
        const bool cacheValid = cacheUsable();
        QLockFile* lock = nullptr;
        bool locked = false;
        bool lockedValid = false;
        if (!cacheValid) {
            QDir().mkpath(QCoreApplication::applicationDirPath() + QStringLiteral("/java_cache"));
            lock = new QLockFile(QCoreApplication::applicationDirPath()
                + QStringLiteral("/java_cache/jdk-%1.lock").arg(majorVersion));
            lock->setStaleLockTime(600000);
            locked = lock->tryLock(1000);
            if (locked) lockedValid = cacheUsable();
        }
        QMetaObject::invokeMethod(self.data(), [self, gen, cacheValid, lock, locked, lockedValid, majorVersion, javaDir, javaExe]() {
            if (!self) { if (lock) { if (locked) lock->unlock(); delete lock; } return; }
            if (gen != self->m_javaCheckGen) { if (lock) { if (locked) lock->unlock(); delete lock; } return; }
            if (self->m_cancelled) { if (lock) { if (locked) lock->unlock(); delete lock; } self->failJob(tr("已取消")); return; }
            if (cacheValid) { if (lock) { if (locked) lock->unlock(); delete lock; } self->finishJob(javaExe); return; }
            self->m_job.lock = lock;
            if (!locked) { self->failJob(tr("Java %1 下载被其他进程锁定").arg(majorVersion)); return; }
            if (lockedValid) { self->finishJob(javaExe); return; }
            // 持锁后才允许删除残缺缓存（上次解压中断残留：bin 解压了但 lib/modules 缺失）
            if (QFile::exists(javaExe)) {
                qCWarning(logJava) << QStringLiteral("[Java安装] %1 缓存残缺（版本/完整性/类型校验失败），删除重装")
                                          .arg(majorVersion);
                QDir(javaDir).removeRecursively();
            }
            self->stepFetchZipList();
        }, Qt::QueuedConnection);
    });
}

void JavaRuntimeInstaller::stepFetchZipList()
{
    if (m_cancelled) { failJob(tr("已取消")); return; }
    // 架构优先级：页面显式选的 > 自动检测；ARM64 → x64（Prism 模拟）
    QString arch = m_job.arch.isEmpty() ? m_cpuArch : m_job.arch;
    if (arch == QLatin1String("aarch64"))
        arch = QStringLiteral("x64");

    // 32 位镜像只到 Java 17；21/25 没有 x86-32 构建（2026-11-06 实测 404）。
    // 提前给明确文案，而不是让用户看到"获取文件列表失败 404"。
    if (arch == QLatin1String("x32") && m_job.major >= 21) {
        failJob(tr("Java %1 没有 32 位版本（镜像仅提供 64 位）。32 位系统请改用 Java 17。").arg(m_job.major));
        return;
    }

    const QString mirrorBase = QStringLiteral("https://mirrors.tuna.tsinghua.edu.cn/Adoptium/%1/%2/%3/windows/")
                                   .arg(m_job.major).arg(m_job.type, arch);

    QNetworkAccessManager* nam = HttpClient::instance().manager();
    QNetworkRequest req{QUrl(mirrorBase)};
    req.setRawHeader("User-Agent", "ShadowLauncher/1.0");
    QNetworkReply* reply = nam->get(req);
    m_job.listReply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply, mirrorBase]() {
        if (m_job.listReply == reply) m_job.listReply = nullptr;
        reply->deleteLater();
        // 2026-12-17：列列表阶段取消：abort 后走这里，不再继续整包下载
        if (m_cancelled) { failJob(tr("已取消")); return; }
        if (reply->error() != QNetworkReply::NoError) {
            failJob(tr("获取 Java %1 文件列表失败: %2").arg(m_job.major).arg(reply->errorString()));
            return;
        }
        const QString html = QString::fromUtf8(reply->readAll());
        static const QRegularExpression zipRe(QLatin1String("<a href=\"([^\"]+\\.zip)\""));
        QStringList zipUrls;
        auto it = zipRe.globalMatch(html);
        while (it.hasNext())
            zipUrls.append(mirrorBase + it.next().captured(1));
        if (zipUrls.isEmpty()) {
            failJob(tr("镜像中未找到 Java %1 (%2) 的 .zip 文件").arg(m_job.major).arg(m_job.type));
            return;
        }
        m_job.zipUrl = pickNewestZip(zipUrls);  // 按版本号数值取最新（不是字符串序）
        stepDownloadZip();
    });
}

void JavaRuntimeInstaller::stepDownloadZip()
{
    if (m_cancelled) { failJob(tr("已取消")); return; }
    m_statusText = tr("正在下载 Java %1...").arg(m_job.major);
    emit progressChanged();

    // 进度复位
    m_dlPercent = 0; m_dlBytes = 0; m_dlTotal = 0; m_dlSpeedMBps = 0.0;
    m_dlLastBytes = 0; m_dlTimer.start();
    emit downloadProgressChanged();

    QFile::remove(m_job.zipPath);

    m_job.dlHandle = HttpClient::instance().downloadWithReply(
        m_job.zipUrl, m_job.zipPath,
        [this](qint64 received, qint64 total) {
            m_dlBytes = received;
            m_dlTotal = total;
            m_dlPercent = total > 0 ? qMin(100, static_cast<int>(received * 100 / total)) : 0;
            // 速度：每 500ms 采样一次
            const qint64 elapsedMs = m_dlTimer.elapsed();
            if (elapsedMs >= 500) {
                const qint64 delta = received - m_dlLastBytes;
                m_dlSpeedMBps = (delta * 1000.0) / (elapsedMs * 1024.0 * 1024.0);
                m_dlLastBytes = received;
                m_dlTimer.restart();
            }
            emit downloadProgressChanged();
        },
        [this](bool ok, const QString& err) {
            // 2026-12-17：下载结束即摘掉句柄（驿道完成回调后会自动 deleteLater，
            // 旧代码放着不置空 → 后续 failJob/finishJob 的 abort() 会碰到已释放对象）。
            m_job.dlHandle = nullptr;
            if (!ok) {
                failJob(tr("下载 Java %1 失败: %2").arg(m_job.major).arg(err));
                return;
            }
            // 下载刚结束就被取消 → 不再进入解压（否则用户点了取消，Java 照样装好）
            if (m_cancelled) {
                failJob(tr("已取消"));
                return;
            }
            stepExtractZip();
        });
}

void JavaRuntimeInstaller::stepExtractZip()
{
    m_dlPercent = 100;
    emit downloadProgressChanged();

    m_statusText = tr("正在解压 Java %1...").arg(m_job.major);
    emit progressChanged();

    // 解压是 CPU+IO 密集操作（40-180MB、数百文件），必须在后台线程执行，
    // 否则 UI 线程阻塞 → 转圈/进度条冻结（表现为"卡顿"）。
    const QString zipPath = m_job.zipPath;
    const QString javaDir = m_job.javaDir;
    const QString javaExe = m_job.javaExe;
    const int major = m_job.major;

    QThreadPool::globalInstance()->start([self = QPointer<JavaRuntimeInstaller>(this), zipPath, javaDir, javaExe, major]() {
        // ── 后台线程：读 zip + 解压 + 剥离顶层目录 ──
        QFile zipFile(zipPath);
        if (!zipFile.open(QIODevice::ReadOnly)) {
            if (!self) return;
            QMetaObject::invokeMethod(self.data(), [self, major]() {
                if (self) self->failJob(tr("无法读取 Java %1 压缩包").arg(major));
            }, Qt::QueuedConnection);
            return;
        }
        const QByteArray zipData = zipFile.readAll();
        zipFile.close();
        QFile::remove(zipPath);

        QBuffer buf;
        buf.setData(zipData);
        if (!buf.open(QIODevice::ReadOnly)) {
            if (!self) return;
            QMetaObject::invokeMethod(self.data(), [self, major]() {
                if (self) self->failJob(tr("Java %1 压缩包损坏").arg(major));
            }, Qt::QueuedConnection);
            return;
        }

        QZipReader reader(&buf);
        const QList<QZipReader::FileInfo> entries = reader.fileInfoList();

        // 剥离顶层目录（Adoptium zip 均带一层 jdk-x.x.x+/ 或 jre-x.x.x+/）
        QString commonPrefix;
        int nonDir = 0;
        for (const auto& entry : entries) {
            if (entry.isDir) continue;
            ++nonDir;
            const QString fp = entry.filePath;
            const int slash = fp.indexOf(QLatin1Char('/'));
            const QString top = (slash < 0) ? fp : fp.left(slash);
            if (commonPrefix.isEmpty()) commonPrefix = top;
            else if (commonPrefix != top) { commonPrefix.clear(); break; }
        }
        if (nonDir > 0 && !commonPrefix.isEmpty())
            qCInfo(logJava) << QStringLiteral("[Java安装] %1 ZIP 顶层目录: %2，剥离").arg(major).arg(commonPrefix);

        int extracted = 0;
        int rejected = 0;
        bool cancelledEarly = false;
        const QDir rootDir(javaDir);
        for (const auto& entry : entries) {
            // 取消：解压是"点了取消还在装"的唯一阶段（下载阶段能 abort 句柄）。
            // 已写出的文件由 failJob 的 removeRecursively 统一清掉。
            if (!self) return;
            if (self->m_cancelled) { cancelledEarly = true; break; }
            if (entry.isDir || entry.isSymLink) continue;
            QString rel = entry.filePath;
            if (!commonPrefix.isEmpty()) {
                if (rel.startsWith(commonPrefix + QLatin1Char('/')))
                    rel = rel.mid(commonPrefix.length() + 1);
                else if (rel == commonPrefix)
                    continue;
            }
            // 路径净化（审计修复）：ZIP 条目名不再直接拼进 javaDir。
            // 旧代码 javaDir + "/" + rel 允许 "../" 与盘符把文件写到 java_cache 之外
            // （恶意/被替换的压缩包 = 任意文件写）。非法条目一律拒绝，包直接判失败。
            const QString safeRel = safeZipEntryPath(rel);
            if (safeRel.isEmpty()) {
                ++rejected;
                continue;
            }
            const QString outPath = rootDir.filePath(safeRel);
            // 双保险：净化后仍必须落在 javaDir 内（大小写不敏感比较，Windows）
            if (!QFileInfo(outPath).absoluteFilePath()
                     .startsWith(QFileInfo(javaDir).absoluteFilePath() + QLatin1Char('/'), Qt::CaseInsensitive)) {
                ++rejected;
                continue;
            }
            QDir().mkpath(QFileInfo(outPath).absolutePath());
            QFile out(outPath);
            if (out.open(QIODevice::WriteOnly)) {
                out.write(reader.fileData(entry.filePath));
                out.close();
                extracted++;
            }
        }
        reader.close();
        qCInfo(logJava) << QStringLiteral("[Java安装] %1 解压完成: %2 个文件，拒绝非法条目 %3 个")
                               .arg(major).arg(extracted).arg(rejected);
        if (cancelledEarly) {
            if (!self) return;
            QMetaObject::invokeMethod(self.data(), [self, major]() {
                if (self) self->failJob(self->m_cancelled ? tr("已取消") : tr("Java %1 解压已中止").arg(major));
            }, Qt::QueuedConnection);
            return;
        }
        if (rejected > 0) {
            // 只跳过被拒绝的条目会让"半装"看起来装好了；直接判失败最安全
            if (!self) return;
            QMetaObject::invokeMethod(self.data(), [self, major, rejected]() {
                if (self) self->failJob(tr("Java %1 压缩包含 %2 个非法路径条目（疑似被篡改），已中止安装")
                            .arg(major).arg(rejected));
            }, Qt::QueuedConnection);
            return;
        }

        // ── 验证（仍在工作线程：QProcess 校验不阻塞 UI）然后回主线程收尾 ──
        if (!self) return;
        QString exe = javaExe;
        QString verifyErr;
        if (!QFile::exists(exe)) {
            exe = findJavaExeRecursive(javaDir);
            if (exe.isEmpty()) verifyErr = tr("Java %1 解压后未找到 java.exe").arg(major);
        }
        if (verifyErr.isEmpty()) {
            const int realMajor = verifyJavaMajor(exe);
            if (realMajor != major)
                verifyErr = tr("Java %1 版本校验失败（实际 %2）").arg(major).arg(realMajor);
            else if (!isJavaComplete(exe))
                verifyErr = tr("Java %1 解压不完整（缺少核心文件），请重试").arg(major);
        }
        QMetaObject::invokeMethod(self.data(), [self, exe, verifyErr, major]() {
            if (!self) return;
            if (self->m_cancelled) { self->failJob(tr("已取消")); return; }
            if (!verifyErr.isEmpty()) { self->failJob(verifyErr); return; }
            qCInfo(logJava) << QStringLiteral("[Java安装] Java %1 已就绪: %2").arg(major).arg(exe);
            self->finishJob(exe);
        }, Qt::QueuedConnection);
    });
}

void JavaRuntimeInstaller::failJob(const QString& error)
{
    qCWarning(logJava) << QStringLiteral("[Java安装] 安装失败: %1").arg(error);
    if (m_job.dlHandle) {
        m_job.dlHandle->abort();
        m_job.dlHandle = nullptr;
    }
    // 清理残留：临时 zip（含 .part 分片）+ 半解压目录（避免下次检测到残缺 java.exe 误判"已安装"）
    QFile::remove(m_job.zipPath);
    QFile::remove(m_job.zipPath + QStringLiteral(".part"));
    if (!m_job.javaDir.isEmpty() && m_job.lock) {
        // 只在本次确实持锁时清理；tryLock 失败时目录属于另一进程，不能删。
        QDir(m_job.javaDir).removeRecursively();
        qCInfo(logJava) << QStringLiteral("[Java安装] 已清理残留目录: %1").arg(m_job.javaDir);
    }
    if (m_job.lock) {
        m_job.lock->unlock();
        delete m_job.lock;
        m_job.lock = nullptr;
    }
    // 终态文案：旧代码失败后 m_statusText 永远停在"正在下载/正在解压…"，
    // 界面上看起来像还在跑（installStatusText 是 QML 直接绑定的属性）
    m_statusText = m_cancelled ? tr("已取消") : error;
    emit progressChanged();
    auto cb = std::move(m_job.onDone);
    m_job = InstallJob{};
    m_jobActive = false;
    if (cb) cb(false, error, {});
}

void JavaRuntimeInstaller::finishJob(const QString& javaExe)
{
    if (m_job.dlHandle) {
        m_job.dlHandle->abort();
        m_job.dlHandle = nullptr;
    }
    QFile::remove(m_job.zipPath);
    QFile::remove(m_job.zipPath + QStringLiteral(".part"));
    if (m_job.lock) {
        m_job.lock->unlock();
        delete m_job.lock;
        m_job.lock = nullptr;
    }
    // 终态文案：否则装好后 statusText 仍停在"正在解压 Java N…"
    m_statusText = tr("Java %1 已就绪").arg(m_job.major);
    emit progressChanged();
    auto cb = std::move(m_job.onDone);
    const QString exeCopy = javaExe;  // 拷贝：m_job 即将被清空
    m_job = InstallJob{};
    m_jobActive = false;
    if (cb) cb(true, {}, exeCopy);
}

// ============================================================
// 工具
// ============================================================

int JavaRuntimeInstaller::verifyJavaMajor(const QString& javaExe)
{
    QProcess proc;
    proc.start(javaExe, { QStringLiteral("-version") });
    if (!proc.waitForFinished(8000))
        return 0;
    const QString output = QString::fromUtf8(proc.readAllStandardError());
    static const QRegularExpression re(QStringLiteral("version\\s+\"([^\"]+)\""));
    auto m = re.match(output);
    if (!m.hasMatch()) return 0;
    QString ver = m.captured(1);
    ver.replace(QLatin1Char('_'), QLatin1Char('.'));
    const QStringList parts = ver.split(QLatin1Char('.'));
    if (parts.isEmpty()) return 0;
    int major = parts[0].toInt();
    if (major == 1 && parts.size() > 1)
        major = parts[1].toInt();  // 1.8.0 → 8
    return major;
}

/// 校验 Java 安装是否完整（-version 能跑 ≠ 完整：bin 解压了但 lib 缺失时
/// -version 照样能输出版本号，但实际启动游戏/安装器会失败）。
/// 检查运行必需的核心文件：
///   - Java 9+：lib/modules（模块镜像，缺失则 JVM 无法加载任何类）
///   - Java 8：lib/rt.jar（核心运行时库）
///   - 通用：bin/server/jvm.dll（JVM 本体）、release（版本标识）
bool JavaRuntimeInstaller::isJavaComplete(const QString& javaExe)
{
    const QString binDir = QFileInfo(javaExe).absolutePath();  // .../bin
    const QString base = QDir(binDir).absolutePath();           // .../bin
    // 根目录 = bin 的上一级（{root}/bin/java.exe → {root}）
    QDir baseDir(base);
    const QString root = baseDir.filePath(QStringLiteral(".."));

    // 1. JVM 本体 DLL（Windows）
    // ── 2026-08-18：兼容 JDK 8 结构 ──
    // JRE 8: {root}/bin/server/jvm.dll；JDK 8: {root}/jre/bin/server/jvm.dll
    // （JDK 8 自带 jre 子目录，Java 运行时在 jre 里，bin 下只有开发工具）
#ifdef Q_OS_WIN
    {
        const int major = verifyJavaMajor(javaExe);
        if (major == 8) {
            const QString jdk8Jvm = root + QStringLiteral("/jre/bin/server/jvm.dll");
            const QString jre8Jvm = binDir + QStringLiteral("/server/jvm.dll");
            if (!QFile::exists(jdk8Jvm) && !QFile::exists(jre8Jvm))
                return false;
        } else {
            const QString jvmDll = binDir + QStringLiteral("/server/jvm.dll");
            if (!QFile::exists(jvmDll))
                return false;
        }
    }
#endif

    // 2. release 文件（所有 Java 8+ 都有）
    if (!QFile::exists(root + QStringLiteral("/release")))
        return false;

    // 3. 模块镜像 / 核心运行时库（区分 Java 8 与 9+）
    const int major = verifyJavaMajor(javaExe);
    if (major <= 0)
        return false;
    if (major >= 9) {
        // Java 9+：lib/modules 是模块镜像，缺失则 JVM 无法加载任何类
        return QFile::exists(root + QStringLiteral("/lib/modules"));
    }
    // Java 8：rt.jar 在 {root}/lib/rt.jar 或 {root}/jre/lib/rt.jar
    return QFile::exists(root + QStringLiteral("/lib/rt.jar"))
        || QFile::exists(root + QStringLiteral("/jre/lib/rt.jar"));
}

QString JavaRuntimeInstaller::findJavaExeRecursive(const QString& dir)
{
    const QString direct = dir + QStringLiteral("/bin/java.exe");
    if (QFile::exists(direct)) return direct;
    QDir d(dir);
    if (!d.exists()) return {};
    const QStringList subdirs = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& sub : subdirs) {
        const QString found = findJavaExeRecursive(dir + QStringLiteral("/") + sub);
        if (!found.isEmpty()) return found;
    }
    return {};
}

} // namespace ShadowLauncher
