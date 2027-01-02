// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once

#include <thread>
#include <QtGlobal>

#include <QString>
#include <QStringList>
#include <QDateTime>
#include <QJsonObject>
#include <QVector>
#include <optional>

namespace ShadowLauncher {

// ============================================================
// Minecraft Version
// ============================================================

struct McVersion {
    QString id;           // e.g. "1.21.4"
    QString type;         // "release" | "snapshot" | "old_beta" | "old_alpha"
    QString url;          // Manifest URL from Mojang API
    QDateTime releaseTime;
    bool installed = false;
    QString installPath;

    static McVersion fromJson(const QJsonObject& obj);
    QJsonObject toJson() const;
};

// ============================================================
// Account (offline + online)
// ============================================================

struct Account {
    QString username;
    QString uuid;          // For offline: generated; for online: from Mojang
    QString accessToken;   // Online only
    QString skinUrl;       // NameMC or Mojang skin URL
    bool isOnline = false;

    QJsonObject toJson() const;
    static Account fromJson(const QJsonObject& obj);
};

// ============================================================
// Download Policy
// ============================================================

enum class DownloadSourcePolicy : int {
    PreferMirror   = 0,  // BMCLAPI primary, fall back to Mojang
    PreferOfficial = 1,  // Mojang primary, fall back to BMCLAPI
    AutoSwitch     = 2   // 自动 = 官方优先、镜像兜底（实测官方吞吐更高；与区域无关，见 source_policy.h）
};

/// MC 本体是「几千个小文件、耗时 ≈ 文件数 × 单请求延迟 ÷ 并发」的延迟主导负载。
/// 2026-11-18 实测（5173 文件 / 565.9MB）128→21.5s、192→16.7s、256→16.4s；
/// 2026-12-18 线上日志与冷装复测：并发被夹到 24 后，5464 个资源文件要跑 57.7~76.7s，
/// 在途始终顶在 24、单请求仅 0.25~0.6s、零失败——瓶颈是人为的槽位上限，不是链路。
/// 上限统一为 256，默认按核数×12 夹取 [64,192]；精卫（模组）仍固定 12 不跟此项。
inline constexpr int kMaxDownloadConcurrency = 256;

inline int defaultDownloadConcurrency() {
    const unsigned hw = std::thread::hardware_concurrency();
    const int cores = hw > 0 ? static_cast<int>(hw) : 4;
    return qBound(64, cores * 12, 192);
}

struct DownloadConfig {
    int maxWorkers = defaultDownloadConcurrency();   // 核数×12 夹取 [64,192]；上限 256
    double speedLimitMB = -1;
    DownloadSourcePolicy fileSource = DownloadSourcePolicy::PreferOfficial;   // 全局 MC 下载策略
    DownloadSourcePolicy listSource = DownloadSourcePolicy::PreferOfficial;
};

// ============================================================
// Download Task
// ============================================================

struct DownloadTask {
    QString name;          // Display name
    QString url;           // Primary download URL
    QString savePath;      // Local path to save
    QString sha1;          // Expected SHA1 (Minecraft uses SHA1)
    qint64 totalBytes = 0;
    qint64 downloadedBytes = 0;
    bool completed = false;
    bool failed = false;
    QString errorMsg;
    QStringList mirrors;   // Alternative download URLs (Modrinth/CDN fallback)

    // --- Chunked segmented download fields ---
    int chunkIndex = 0;    // Which chunk this task represents (0-based)
    int chunkTotal = 1;    // Total chunks for this file (=1 means single-chunk)
    qint64 rangeStart = 0; // Byte range start for this chunk
    qint64 rangeEnd = -1;  // Byte range end (inclusive, -1 = to end of file)
};

// ============================================================
// Modrinth Resource
// ============================================================

struct ModrinthResource {
    QString id;
    QString title;
    QString description;
    QString iconUrl;
    QString projectType;   // "mod" | "shader" | "resourcepack"
    QString versionId;
    QString fileName;
    QString downloadUrl;
    qint64 size = 0;
    bool installed = false;
};

// ============================================================
// App Settings
// ============================================================

struct AppSettings {
    // Java
    QString javaPath;
    int minMemoryMB = 2048;
    int maxMemoryMB = 4096;
    QString jvmArgs;  // custom JVM arguments (space-separated)

    // Game
    QString gameDir;
    bool fullscreen = false;
    int windowWidth = 854;
    int windowHeight = 480;

    // Login
    bool rememberAccount = true;
    QString lastUsername;

    // UI
    QString language = "zh_CN";
    QString theme = "dark";

    QJsonObject toJson() const;
    static AppSettings fromJson(const QJsonObject& obj);
};


// ============================================================
// InstallCard — 下载卡片数据 (用于 InstallCardModel)
// ============================================================

struct InstallCard {
    QString iid;
    QString name;
    QString type;
    QString iconUrl;
    qreal progress = 0.0;
    qint64 speed = 0;
    QString phase;
    int remaining = 0;
    // 剩余下载时间（秒）；0 表示无法估算（校验阶段/无速度/无剩余字节）
    qint64 etaSeconds = 0;
    QVariantList steps;
    bool failed = false;
    QString error;
    bool totalProgressVisible = true;
    bool hasUserDataImport = false;
    bool canCancel = true;
    // 失败态卡片是否提供「重试」入口（仅合并安装的加载器失败卡片）
    bool canRetry = false;
    qint64 importFailedAtMs = 0;
    // 整合包任务卡片附属数据（type == "modpack" 时经 cardData 轮询下发）
    QVariantList mods;    // [{name,size,status,error,progress}]
    QVariantList logs;    // [{text,color}] 最近日志（上限约 300 条）
    QVariantMap info;     // {name,version,mc,loader,format,modCount,fileCount,targetName}
};

} // namespace ShadowLauncher
