// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QMap>
#include <QJsonObject>
#include <QJsonArray>

class QNetworkReply;
class QFile;
#include "http_client.h"   // HttpClient::DownloadHandle

namespace ShadowLauncher {

class ResourceFetchEngine;

// --- Data structures ---

struct ModInfo {
    QString slug;
    QString title;
    QString description;
    QString iconUrl;
    QString author;
    int downloads = 0;
    QStringList categories;
    QStringList gameVersions;
    QStringList loaders;
    QString latestVersion;
};

struct ModFile {
    QString name;
    QString url;
    QString filename;
    qint64 size = 0;
    QString sha1;
    QStringList gameVersions;
    QStringList loaders;
    bool isPrimary = false;
};

struct DependencyInfo {
    QString projectId;      // Modrinth project ID (e.g. "P7dR8mSH")
    QString slug;           // resolved slug
    QString title;          // resolved title
    QString dependencyType; // "required" | "optional" | "incompatible" | "embedded"
};

struct ModSearchResult {
    QVector<ModInfo> mods;
    int total = 0;
    int offset = 0;
    int limit = 0;
};

// --- Resource pack specific ---

struct ResourcepackInfo {
    QString slug;
    QString title;
    QString description;
    QString iconUrl;
    int downloads = 0;
    QStringList categories;
    QStringList gameVersions;
};

// --- Main class ---

class ModManager : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool busy READ isBusy NOTIFY busyChanged)

public:
    explicit ModManager(QObject* parent = nullptr);

    // Modrinth API
    void searchModrinth(
        const QString& query,
        const QStringList& categories = {},
        const QStringList& gameVersions = {},
        const QStringList& loaders = {},
        int offset = 0,
        int limit = 20,
        const QString& sort = "downloads"
    );

    // Search with raw facets (e.g., "project_type:mod", "project_type:shader")
    void searchModrinthProjects(
        const QString& query,
        const QStringList& facets = {},
        const QStringList& gameVersions = {},
        const QStringList& loaders = {},
        int offset = 0,
        int limit = 20,
        const QString& sort = "downloads"
    );

    void getModVersions(
        const QString& slug,
        const QStringList& loaders = {},
        const QStringList& gameVersions = {}
    );

    // Fetch dependency info for a mod (required + optional mods)
    Q_INVOKABLE void getModDependencies(const QString& slug, const QString& gameVersion = {});

    // Download a specific mod file to user-chosen path
    Q_INVOKABLE int downloadModFile(const QString& url, const QString& savePath, const QString& displayName,
                                    qint64 expectedSize, const QString& sha1, qint64 receivedOffset = 0, int resumeId = -1, const QString& iconUrl = {});
    Q_INVOKABLE void cancelModFileDownload(int downloadId);
    Q_INVOKABLE void pauseModFileDownload(int downloadId);
    Q_INVOKABLE void resumeModFileDownload(int downloadId);
    Q_INVOKABLE void retryModFileDownload(int downloadId);

    void downloadMod(
        const QString& slug,
        const QString& gameVersion,
        const QString& loader,
        const QString& minecraftDir,
        const QString& targetDir = "mods"
    );

    // Resource packs
    void searchResourcepacks(
        const QString& query,
        const QStringList& gameVersions = {},
        const QStringList& categories = {},
        int offset = 0,
        int limit = 20
    );

    void downloadResourcepack(
        const QString& slug,
        const QString& gameVersion,
        const QString& minecraftDir
    );

    // Shader packs — download (reuses Modrinth version fetch + MCIM CDN)
    void downloadShader(
        const QString& slug,
        const QString& gameVersion,
        const QString& minecraftDir
    );

    // Batch-fetch project game_versions for search result cards
    void fetchResourcepackVersions(const QStringList& slugs);
    void fetchModVersions(const QStringList& slugs);
    void fetchShaderVersions(const QStringList& slugs);

    /// 2026-08-15：单版本前置依赖（悬停 tooltip）——/version/{id} → dependencies →
    /// 批量 /projects(名字) + /versions(版本号) → versionDependenciesResolved
    ///
    /// 2026-12-03：新增两个**可选**参数（默认空，既有调用点 / QML 不用改）。
    /// targetGameVersion + targetLoader = 用户当前选中的实例组合。给了就把「缺 version_id
    /// 的前置该取哪个文件」钉在这个具体组合上；不给则退回父版本自己声明的
    /// game_versions/loaders（OR 语义，可能只覆盖父版本跨度里的一部分 MC 版本）。
    void fetchVersionDependencies(const QString& slug, const QString& versionId,
                                  const QString& targetGameVersion = {},
                                  const QString& targetLoader = {});
    /// 按 versionId 取该版本的主文件（url/filename/size/sha1），供「一键安装前置」使用
    void fetchVersionFile(const QString& versionId);

    /// 目标文件落盘前的查重（2026-12-03）。返回：
    ///   ""          → 目录里没有同名文件，可以下
    ///   "same"      → 已存在且内容一致（sha1 或 size 相符）→ 该跳过
    ///   "conflict"  → 已存在但内容不同 → 也不能覆盖（覆盖=数据风险），跳过并说明
    ///   "unverified"→ 已存在但调用方没给 size/sha1，无法判断 → 按「不覆盖」跳过并说明
    Q_INVOKABLE QString checkModFileTarget(const QString& dirPath, const QString& filename,
                                           qint64 expectedSize, const QString& sha1) const;

    // Popular mods (offline data)
    static QMap<QString, QJsonObject> getPopularMods(const QString& loader);
    static QMap<QString, QJsonObject> getShaderList();

    void cancel();
    bool isBusy() const;

    /// 注入共享资源拉取引擎（司南）：搜索请求走引擎（缓存 + 并发控制）
    void setFetchEngine(ResourceFetchEngine* e) { m_fetchEngine = e; }

signals:
    void searchCompleted(const QJsonArray& results, int totalHits);
    void searchFailed(const QString& error);

    void versionsFetched(const QString& slug, const QJsonArray& files);
    void versionsFailed(const QString& slug, const QString& error);
    void dependenciesResolved(const QString& slug, const QJsonArray& dependencies);

    void downloadProgress(const QString& name, qint64 received, qint64 total);
    void downloadFinished(const QString& slug, bool success, const QString& filePath);
    void modDownloadStarted(const QString& slug);
    void shaderSearchCompleted(const QJsonArray& results, int totalHits);
    void shaderSearchFailed(const QString& error);
    void shaderDownloadFinished(const QString& slug, bool success, const QString& filePath);
    void resourcepackSearchCompleted(const QJsonArray& results, int totalHits);
    void resourcepackSearchFailed(const QString& error);
    void resourcepackDownloadFinished(const QString& slug, bool success, const QString& filePath);
    void resourcepackVersionsLoaded(const QVariantMap& slugToVersions);  // slug → QStringList (major versions)
    void resourcepackVersionsPartial(const QString& slug, const QStringList& versions, const QVariantMap& details);  // incremental: per slug + version details
    void resourcepackVersionsProgress(int done, int total);  // 0..total

    // Mod & Shader version detail signals
    void modVersionsLoaded(const QVariantMap& slugToVersions);
    void modVersionsPartial(const QString& slug, const QStringList& versions, const QVariantMap& details);
    void modVersionsFailed(const QString& slug, const QString& error);
    void modVersionsProgress(int done, int total);

    // Mod file download (user-chosen save path)
    void modFileDownloadStarted(int downloadId, const QString& fileName, qint64 fileSize, const QString& displayName, const QString& iconUrl);
    void modFileDownloadProgress(int downloadId, qint64 received, qint64 total, qint64 speed);
    void modFileDownloadFinished(int downloadId, bool success, const QString& filePath, const QString& displayName);
    void modFileDownloadFailed(int downloadId, const QString& errorDetail, const QString& displayName);
    /// 2026-12-03：目标文件已存在，按「不覆盖」跳过。reason 是给用户看的整句说明
    /// （已存在且一致 / 已存在但内容不同 / 无法判断），必须走信号回 UI —— 静默跳过
    /// 正是「前置莫名少一个」的病根。
    void modFileDownloadSkipped(int downloadId, const QString& filePath, const QString& reason, const QString& displayName);
    /// 2026-08-15：用户主动取消文件下载（QML 弹"取消成功" toast + 卡片标记取消态）
    void modFileDownloadCancelled(int downloadId, const QString& displayName);

    /// 2026-08-15：版本级前置依赖（详情页版本卡片悬停 tooltip 用）
    /// deps 每项: {project_id, dependency_type, title, slug, icon_url, version_number}
    void versionDependenciesResolved(const QString& versionId, const QVariantList& deps);
    void versionFileResolved(const QString& versionId, const QVariantMap& file);

    void shaderVersionsLoaded(const QVariantMap& slugToVersions);
    void shaderVersionsPartial(const QString& slug, const QStringList& versions, const QVariantMap& details);
    void shaderVersionsProgress(int done, int total);

    void logMessage(const QString& msg);

    void busyChanged();

private slots:
    void onVersionsForDownload(const QString& slug, const QJsonArray& files);

public:
    // Exposed for ResourceBackend to use with custom search URLs
    QJsonArray parseSearchResponse(const QByteArray& data, int& outTotalHits);
    QJsonArray parseVersionsResponse(const QByteArray& data);
    void setBusy(bool busy);

private:
    bool m_busy = false;
    ResourceFetchEngine* m_fetchEngine = nullptr;
    /// 统一 JSON 拉取入口（2026-08-07 整合）：司南优先（缓存/重试/并发控制），
    /// 引擎未注入时回退 HttpClient。回调签名与 HttpClient::get 完全一致。
    void fetchViaSinan(const QString& url, bool cacheable,
                       std::function<void(int status, const QByteArray& body)> done,
                       std::function<void(const QString& error)> fail);
    QString buildSearchUrl(
        const QString& query, const QStringList& categories,
        const QStringList& gameVersions, const QStringList& loaders,
        int offset, int limit, const QString& sort) const;
    static QString formatFileSize(qint64 bytes);

    struct PendingDownload {
        QString slug;
        QString gameVersion;
        QString loader;
        QString targetDir;
        bool active = false;
    };
    PendingDownload m_pendingDownload;
    QString m_minecraftDir;
    int m_lastTotalHits = 0;

    // Mod file download tracking
    struct ActiveModDownload {
        int id = 0;
        QString url;
        QString savePath;
        QString displayName;
        QString iconUrl;
        qint64 expectedSize = 0;
        QString sha1;
        qint64 received = 0;
        qint64 speedBytesPerSec = 0;
        double speedEMA = 0.0;      // 速度 EMA（统一口径：引擎 EMA 同款，停滞自然衰减归零）
        qint64 lastSpeedBytes = 0;
        qint64 lastSpeedMs = 0;
        bool cancelled = false;
        bool paused = false;
        bool finished = false;
        bool failed = false;
        QString errorDetail;
        HttpClient::DownloadHandle* reply = nullptr;   // 驿道断点续传（2026-08-07 清理：夸父 fd 路径已废弃）
    };
    QMap<int, ActiveModDownload> m_activeModDownloads;
    int m_nextModDownloadId = 1;

    // ── 前置解析结果缓存（2026-12-03）──
    // 病根：一次装多个 Mod 时，每个父资源都独立跑一遍 fetchVersionDependencies，
    // 于是同一个前置（例如 Fabric API）被解析成不同版本，各自入队、各自落盘，
    // 最后 mods 目录里躺着 2~3 个版本的同名前置。
    // 这里按 project_id 记住「已经解析出哪个文件」，后续父资源命中就复用，
    // 只有已有版本不满足新父资源的 game_versions/loaders 时才重新解析。
    struct ResolvedDep {
        QString projectId;
        QString versionId;
        QString versionNumber;
        QString filename;
        QString url;
        qint64  size = 0;
        QString sha1;
        QStringList gameVersions; // 该文件真正声明支持的 MC 版本
        QStringList loaders;
        QString datePublished;
    };
    // 键 = project_id|game_versions|loaders（实例组合）。**每个实例组合各自一份 canonical**：
    // 不同实例本来就该有不同的版本，跨实例复用会把 A 实例的版本塞进 B 实例。
    // 同一个键写一次就不再改 —— 这样同一实例里不管先打开哪个父资源，拿到的都是同一个文件，
    // 后打开的那次自然落成「已存在，跳过」而不是第二份 jar。
    QMap<QString, ResolvedDep> m_resolvedDepCache;
    static QString depCacheKey(const QString& projectId,
                               const QStringList& gameVersions,
                               const QStringList& loaders);
    /// 这条已解析结果是否覆盖给定组合（game 要全覆盖，loader 命中任意一个即可）
    static bool depSatisfies(const ResolvedDep& r,
                             const QStringList& wantGameVersions,
                             const QStringList& wantLoaders);
    /// 把一次解析结果写进「本组合」的 canonical 位（已存在则不覆盖，见上面的理由）
    void rememberResolvedDep(const ResolvedDep& r,
                             const QStringList& wantGameVersions,
                             const QStringList& wantLoaders);
    /// 解析一个「缺 version_id」的前置该用哪个文件。done 在拿不到任何候选时回空 ResolvedDep。
    /// wantGameVersions / wantLoaders 是调用方的最强约束（实例组合优先于父版本跨度）。
    void resolveDepFileFor(const QString& projectId,
                           const QStringList& wantGameVersions,
                           const QStringList& wantLoaders,
                           std::function<void(const ResolvedDep&)> done);
};

} // namespace ShadowLauncher
