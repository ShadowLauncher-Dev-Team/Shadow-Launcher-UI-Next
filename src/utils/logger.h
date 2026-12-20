// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once

#include <QLoggingCategory>
#include <QString>

/// Declare per-module QLoggingCategory for structured logging.
/// Usage: qCDebug(logApp) << "message";
///        qCInfo(logApp)  << "message";
///        qCWarning(logApp) << "message";
///        qCCritical(logApp) << "message";

namespace ShadowLauncher {

// ── Module categories ──
Q_DECLARE_LOGGING_CATEGORY(logApp)
Q_DECLARE_LOGGING_CATEGORY(logAccount)
Q_DECLARE_LOGGING_CATEGORY(logVersion)
Q_DECLARE_LOGGING_CATEGORY(logLaunch)
Q_DECLARE_LOGGING_CATEGORY(logDownload)
Q_DECLARE_LOGGING_CATEGORY(logMod)
Q_DECLARE_LOGGING_CATEGORY(logLoader)
Q_DECLARE_LOGGING_CATEGORY(logJava)
Q_DECLARE_LOGGING_CATEGORY(logNet)
Q_DECLARE_LOGGING_CATEGORY(logUI)
Q_DECLARE_LOGGING_CATEGORY(logMgr)  // legacy, maps to Shadow.Mod

/// One-time logger initialisation. Must be called once at process start
/// before any qCDebug/qCInfo/qCWarning/qCCritical calls.
/// Creates: {exeDir}/logs/shadow_launcher_<yyyy-MM-dd_HH-mm-ss>.log (one per launch)
void initLogger(const QString& exeDir);

/// Install a Qt message handler that writes to the log file and, when a
/// debugger is attached or SHADOW_DEBUG_OUTPUT is set, to the debug output.
/// Called by initLogger().
void installFileLogger(const QString& exeDir);

/// Check SHADOW_SUPPRESS_URL_LOG env var — suppress download URL logging
/// when set (cached on first call).
bool suppressUrlLog();

/// 本次启动会话实际写入的日志文件绝对路径（未初始化时返回空串）。
/// 崩溃报告导出用它打包启动器日志，避免再按旧的「一天一个文件」规则猜错路径。
QString currentLogFilePath();

} // namespace ShadowLauncher
