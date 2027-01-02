// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#include "mod_manager.h"
#include "utils/logger.h"
#include "http_client.h"
#include "resource_fetch_engine.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QUrl>
#include <QUrlQuery>
#include <QDir>
#include <QDateTime>
#include <QFile>
#include <cmath>
#include <QFileInfo>
#include <QCryptographicHash>
#include <QNetworkReply>
#include <QTimer>
#include <functional>
#include <memory>
#include <vector>
#include <QtConcurrent>
#include <QFutureWatcher>
#include <QThreadPool>
#include <QPair>

namespace ShadowLauncher {

// ============================================================
// Modrinth API constants
// ============================================================

// Primary: MCIM mirror (faster for China mainland users)
//   API:  api.modrinth.com  → mod.mcimirror.top/modrinth
//   CDN:  cdn.modrinth.com  → mod.mcimirror.top（2026-08-10 用户要求：下载默认镜像优先，官方兜底）
//   Note: mcim-files.pysio.online is DEAD, use mod.mcimirror.top for CDN
static const QString MODRINTH_API = QStringLiteral("https://mod.mcimirror.top/modrinth/v2");
static const QString MODRINTH_API_FALLBACK = QStringLiteral("https://api.modrinth.com/v2");

// ── 2026-08-10：Modrinth 下载镜像优先 + 龟速看门狗 + 官方兜底 ──
// 镜像（mod.mcimirror.top）下载中若龟速（<128KB/s 持续 5s）→ abort 切官方直链；
// 镜像失败（任何原因）→ 官方兜底一次；官方失败 → 失败。
static constexpr qint64 kMrSlowBps   = 128 * 1024;   // 龟速阈值（对齐精卫单任务）
static constexpr int    kMrSlowTicks = 5;            // 连续 5s 龟速 → 换源

static QString modrinthMirrorUrl(const QString& officialUrl)
{
    QString m = officialUrl;
    m.replace(QStringLiteral("cdn.modrinth.com"), QStringLiteral("mod.mcimirror.top"));
    m.replace(QStringLiteral("cdn-alt.modrinth.com"), QStringLiteral("mod.mcimirror.top"));
    return (m != officialUrl) ? m : QString();
}

static void downloadWithModrinthMirrorFirst(
    const QString& officialUrl, const QString& savePath,
    std::function<void(qint64, qint64)> progress,
    std::function<void(bool, const QString&)> done)
{
    const QString mirrorUrl = modrinthMirrorUrl(officialUrl);
    if (mirrorUrl.isEmpty()) {
        // 非 Modrinth URL：直接官方单源下载
        HttpClient::instance().downloadWithReply(officialUrl, savePath,
                                                 progress, done);
        return;
    }

    // 共享状态（回调生命周期跨异步阶段，堆分配）
    struct SlowState {
        qint64 lastBytes = 0;
        qint64 lastMs = 0;
        int slowTicks = 0;
        bool slowAborted = false;
        bool officialTried = false;
        HttpClient::DownloadHandle* handle = nullptr;
    };
    auto state = std::make_shared<SlowState>();

    // 官方兜底（镜像龟速/失败后）
    auto runOfficial = [officialUrl, savePath, progress, done]() {
        HttpClient::instance().downloadWithReply(officialUrl, savePath,
                                                 progress, done);
    };

    // 镜像优先 + 龟速看门狗（progress 回调内 1s 采样）
    auto* handle = HttpClient::instance().downloadWithReply(
        mirrorUrl, savePath,
        [state, progress](qint64 recv, qint64 total) {
            progress(recv, total);
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            if (now - state->lastMs >= 1000) {
                const qint64 delta = recv - state->lastBytes;
                state->lastBytes = recv;
                state->lastMs = now;
                if (delta < kMrSlowBps) state->slowTicks++;
                else state->slowTicks = 0;
                if (state->slowTicks >= kMrSlowTicks && !state->slowAborted) {
                    state->slowAborted = true;
                    if (state->handle) state->handle->abort();   // → done(false) → 切官方
                }
            }
        },
        [state, runOfficial, done](bool ok, const QString& error) {
            if (ok) { done(true, QString()); return; }
            if (!state->officialTried) {
                state->officialTried = true;
                runOfficial();
                return;
            }
            done(false, error);
        });
    state->handle = handle;
}

// ============================================================
// Constructor
// ============================================================

// ============================================================
// Constructor
// ============================================================

ModManager::ModManager(QObject* parent)
    : QObject(parent)
{
    qCInfo(logApp) << QStringLiteral("Mod管理器初始化");

    // Connect versionsFetched signal for download flow interception
    connect(this, &ModManager::versionsFetched,
            this, &ModManager::onVersionsForDownload);
}

// ============================================================
// Busy state
// ============================================================

void ModManager::setBusy(bool busy)
{
    if (m_busy != busy) {
        m_busy = busy;
        emit busyChanged();
    }
}

bool ModManager::isBusy() const
{
    return m_busy;
}

// ============================================================
// searchModrinth()
// ============================================================

void ModManager::searchModrinth(
    const QString& query,
    const QStringList& categories,
    const QStringList& gameVersions,
    const QStringList& loaders,
    int offset,
    int limit,
    const QString& sort)
{
    setBusy(true);
    emit logMessage(tr("正在搜索 Modrinth..."));
    qCInfo(logApp) << QStringLiteral("搜索Mod query=%1 loader=%2").arg(query, loaders.join(","));

    QString url = buildSearchUrl(query, categories, gameVersions, loaders,
                                 offset, limit, sort);

    HttpClient::instance().get(url,
        [this](int status, const QByteArray& body) {
            if (status == 200) {
                int totalHits = 0;
                QJsonArray results = parseSearchResponse(body, totalHits);
                m_lastTotalHits = totalHits;
                emit searchCompleted(results, totalHits);
                qCInfo(logApp) << QStringLiteral("搜索完成 结果数=%1").arg(totalHits);
                emit logMessage(tr("搜索完成，共 %1 个结果").arg(totalHits));
            } else {
                emit searchFailed(tr("搜索失败: HTTP %1").arg(status));
            }
            setBusy(false);
        },
        [this](const QString& error) {
            qCWarning(logApp) << QStringLiteral("网络请求失败 函数=searchModrinth 错误=%1").arg(error);
            emit searchFailed(tr("网络错误: %1").arg(error));
            setBusy(false);
        }
    );
}

void ModManager::searchModrinthProjects(
    const QString& query,
    const QStringList& facets,
    const QStringList& gameVersions,
    const QStringList& loaders,
    int offset,
    int limit,
    const QString& sort)
{
    setBusy(true);
    emit logMessage(tr("正在搜索 Modrinth (facets=%1)...").arg(facets.join(",")));
    qCInfo(logApp) << QStringLiteral("Facets搜索 query=%1").arg(query);

    QJsonArray facetArr;
    if (!facets.isEmpty()) {
        for (const QString& f : facets) {
            QJsonArray single;
            single.append(f);
            facetArr.append(single);
        }
    }
    if (!gameVersions.isEmpty()) {
        QJsonArray verFacet;
        for (const QString& v : gameVersions)
            verFacet.append(QStringLiteral("versions:") + v);
        facetArr.append(verFacet);
    }
    if (!loaders.isEmpty()) {
        QJsonArray ldFacet;
        for (const QString& l : loaders)
            ldFacet.append(QStringLiteral("categories:") + l);
        facetArr.append(ldFacet);
    }

    QUrl url(MODRINTH_API + "/search");
    QUrlQuery params;
    if (!query.isEmpty())
        params.addQueryItem(QStringLiteral("query"), query);
    params.addQueryItem(QStringLiteral("facets"),
                        QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
    params.addQueryItem(QStringLiteral("offset"), QString::number(offset));
    params.addQueryItem(QStringLiteral("limit"), QString::number(limit));
    params.addQueryItem(QStringLiteral("index"), sort);
    url.setQuery(params);

    fetchViaSinan(url.toString(), true,
        [this](int status, const QByteArray& body) {
            if (status == 200) {
                int totalHits = 0;
                QJsonArray results = parseSearchResponse(body, totalHits);
                m_lastTotalHits = totalHits;
                emit searchCompleted(results, totalHits);
                qCInfo(logApp) << QStringLiteral("搜索完成 结果数=%1").arg(totalHits);
                emit logMessage(tr("搜索完成，共 %1 个结果").arg(totalHits));
            } else {
                emit searchFailed(tr("搜索失败: HTTP %1").arg(status));
            }
            setBusy(false);
        },
        [this](const QString& error) {
            qCWarning(logApp) << QStringLiteral("网络请求失败 函数=searchModrinthProjects 错误=%1").arg(error);
            emit searchFailed(tr("网络错误: %1").arg(error));
            setBusy(false);
        }
    );
}

// ============================================================
// getModVersions()
// ============================================================

void ModManager::getModVersions(
    const QString& slug,
    const QStringList& loaders,
    const QStringList& gameVersions)
{
    setBusy(true);
    emit logMessage(tr("正在获取 %1 的版本列表...").arg(slug));
    qCInfo(logApp) << QStringLiteral("获取版本 slug=%1 MC=%2 loader=%3").arg(slug, gameVersions.join(","), loaders.join(","));

    QUrl url(MODRINTH_API + "/project/" + slug + "/version");
    QUrlQuery params;

    if (!loaders.isEmpty()) {
        QJsonDocument doc(QJsonArray::fromStringList(loaders));
        params.addQueryItem(QStringLiteral("loaders"),
                            QString::fromUtf8(doc.toJson(QJsonDocument::Compact)));
    }
    if (!gameVersions.isEmpty()) {
        QJsonDocument doc(QJsonArray::fromStringList(gameVersions));
        params.addQueryItem(QStringLiteral("game_versions"),
                            QString::fromUtf8(doc.toJson(QJsonDocument::Compact)));
    }

    url.setQuery(params);

    fetchViaSinan(url.toString(), true,
        [this, slug](int status, const QByteArray& body) {
            if (status == 200) {
                QJsonArray files = parseVersionsResponse(body);
                emit logMessage(tr("获取到 %1 的 %2 个文件版本")
                                    .arg(slug).arg(files.size()));
                qCInfo(logApp) << QStringLiteral("版本获取完成 slug=%1 文件数=%2").arg(slug).arg(files.size());
                emit versionsFetched(slug, files);
            } else {
                emit versionsFailed(slug,
                    tr("获取版本失败: HTTP %1").arg(status));
            }
            setBusy(false);
        },
        [this, slug](const QString& error) {
            qCWarning(logApp) << QStringLiteral("网络请求失败 slug=%1 错误=%2").arg(slug, error);
            emit versionsFailed(slug,
                tr("网络错误: %1").arg(error));
            setBusy(false);
        }
    );
}

// ============================================================
// downloadMod()
// ============================================================

void ModManager::downloadMod(
    const QString& slug,
    const QString& gameVersion,
    const QString& loader,
    const QString& minecraftDir,
    const QString& targetDir)
{
    m_minecraftDir = minecraftDir;
    m_pendingDownload = {slug, gameVersion, loader, targetDir, true};

    emit logMessage(tr("正在查找 %1 的 %2/%3 版本...")
                        .arg(slug, loader, gameVersion));
    emit modDownloadStarted(slug);

    // Fetch versions; onVersionsForDownload slot handles the download
    getModVersions(slug, {loader}, {gameVersion});
}

// ============================================================
// Private slot: handles version fetch for download flow
// ============================================================

void ModManager::onVersionsForDownload(const QString& slug, const QJsonArray& files)
{
    if (!m_pendingDownload.active || m_pendingDownload.slug != slug)
        return;

    m_pendingDownload.active = false;

    if (files.isEmpty()) {
        emit logMessage(
            tr("[失败] 未找到 %1 的 %2 %3 版本")
                .arg(slug, m_pendingDownload.loader, m_pendingDownload.gameVersion));
        emit downloadFinished(slug, false, QString());
        return;
    }

    // Pick primary file, fallback to first
    QJsonObject chosen;
    for (const QJsonValue& fv : files) {
        QJsonObject f = fv.toObject();
        if (f.value(QStringLiteral("isPrimary")).toBool()) {
            chosen = f;
            break;
        }
    }
    if (chosen.isEmpty()) {
        chosen = files.first().toObject();
    }

    QString filename  = chosen.value(QStringLiteral("filename")).toString();
    qint64  fileSize  = static_cast<qint64>(
                            chosen.value(QStringLiteral("size")).toDouble());
    QString dlUrl     = chosen.value(QStringLiteral("url")).toString();
    QString sha1      = chosen.value(QStringLiteral("sha1")).toString();

    emit logMessage(
        tr("找到 %1 个文件，选择: %2 (%3)")
            .arg(files.size())
            .arg(filename, formatFileSize(fileSize)));

    // Build destination path
    QString destDir = m_minecraftDir + QStringLiteral("/") + m_pendingDownload.targetDir;
    QDir().mkpath(destDir);
    QString destPath = destDir + QStringLiteral("/") + filename;

    if (!ShadowLauncher::suppressUrlLog())
        emit logMessage(tr("开始下载: %1").arg(dlUrl));

    // Use HttpClient::download() for the actual transfer (镜像优先 + 自动降级已内置).
    downloadWithModrinthMirrorFirst(
        dlUrl, destPath,
        [this, slug](qint64 received, qint64 total) {
            emit downloadProgress(slug, received, total);
        },
        [this, slug, destPath, filename](bool ok, const QString& error) {
            setBusy(false);
            if (ok) {
                emit logMessage(tr("[完成] %1 下载完成!").arg(filename));
            } else {
                emit logMessage(tr("[失败] %1 下载失败: %2").arg(filename, error));
            }
            emit downloadFinished(slug, ok, ok ? destPath : QString());
        }
    );
}

// ═══════════════════════════════════════════════════════════
// 前置解析缓存 + 目标文件查重（2026-12-03）
// ═══════════════════════════════════════════════════════════

// 组合覆盖判定：已解析结果必须同时覆盖「想要的全部 MC 版本」与「至少一个加载器」。
// 空约束视为不过滤（与 Modrinth 的 query 语义一致：不传就是不限）。
bool ModManager::depSatisfies(const ResolvedDep& r,
                              const QStringList& wantGameVersions,
                              const QStringList& wantLoaders)
{
    if (wantGameVersions.isEmpty() && wantLoaders.isEmpty()) return true;
    if (!wantGameVersions.isEmpty()) {
        for (const QString& g : wantGameVersions)
            if (!r.gameVersions.contains(g)) return false;
    }
    if (!wantLoaders.isEmpty()) {
        bool any = false;
        for (const QString& l : wantLoaders)
            if (r.loaders.contains(l)) { any = true; break; }
        if (!any) return false;
    }
    return true;
}

QString ModManager::depCacheKey(const QString& projectId,
                                const QStringList& gameVersions,
                                const QStringList& loaders)
{
    // 组合键必须稳定：排序后再拼，避免调用方传进来的顺序影响命中。
    QStringList g = gameVersions;
    QStringList l = loaders;
    g.sort();
    l.sort();
    return projectId + QLatin1Char('|') + g.join(QLatin1Char(','))
           + QLatin1Char('|') + l.join(QLatin1Char(','));
}

void ModManager::rememberResolvedDep(const ResolvedDep& r,
                                     const QStringList& wantGameVersions,
                                     const QStringList& wantLoaders)
{
    if (r.projectId.isEmpty() || r.filename.isEmpty()) return;
    const QString key = depCacheKey(r.projectId, wantGameVersions, wantLoaders);
    if (m_resolvedDepCache.contains(key)) return;   // canonical 只写一次
    m_resolvedDepCache[key] = r;
    qCInfo(logApp) << QStringLiteral("[依赖缓存] 记住 %1=%2 文件=%3（本组合以后都用它）")
                          .arg(r.projectId, r.versionNumber, r.filename);
}

void ModManager::resolveDepFileFor(const QString& projectId,
                                   const QStringList& wantGameVersions,
                                   const QStringList& wantLoaders,
                                   std::function<void(const ResolvedDep&)> done)
{
    // 1) 本组合已经有 canonical → 直接复用，不再发请求。
    //    「同一 project 在不同父资源之间已解析过的版本要复用」就落在这里：
    //    同一实例里先打开的父资源决定了这个前置用哪个版本，后面的父资源一律跟随，
    //    于是不会再出现「同一前置两个版本都落盘」。
    //    兼容性不满足（换了实例 / 换了加载器）才往下走，按新组合重新解析。
    const auto cached = m_resolvedDepCache.constFind(depCacheKey(projectId, wantGameVersions, wantLoaders));
    if (cached != m_resolvedDepCache.constEnd()
        && depSatisfies(cached.value(), wantGameVersions, wantLoaders)) {
        qCInfo(logApp) << QStringLiteral("[依赖缓存] 命中 project=%1 版本=%2（不再重复解析）")
                              .arg(projectId, cached.value().versionNumber);
        if (done) done(cached.value());
        return;
    }

    // 2) 没解析过 / 已解析的不覆盖当前约束 → 按约束问一次
    QUrl u(MODRINTH_API + QStringLiteral("/project/") + projectId + QStringLiteral("/version"));
    QUrlQuery q;
    if (!wantGameVersions.isEmpty())
        q.addQueryItem(QStringLiteral("game_versions"),
            QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(wantGameVersions))
                                  .toJson(QJsonDocument::Compact)));
    if (!wantLoaders.isEmpty())
        q.addQueryItem(QStringLiteral("loaders"),
            QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(wantLoaders))
                                  .toJson(QJsonDocument::Compact)));
    if (!q.isEmpty()) u.setQuery(q);

    const QString reqDesc = (wantGameVersions.isEmpty() ? QStringLiteral("*")
                                                        : wantGameVersions.join(QLatin1Char(',')))
                            + QLatin1Char('/')
                            + (wantLoaders.isEmpty() ? QStringLiteral("*")
                                                     : wantLoaders.join(QLatin1Char(',')));

    fetchViaSinan(u.toString(), true,
        [this, projectId, reqDesc, wantGameVersions, wantLoaders, done](int st, const QByteArray& b) {
            ResolvedDep r;
            r.projectId = projectId;
            if (st == 200) {
                const QJsonArray arr = QJsonDocument::fromJson(b).array();
                // /project/{id}/version 返回按 date_published 倒序（最新在前），
                // game_versions / loaders 是 OR 过滤。所以不能无条件拿 arr.first()：
                // first 可能是「最新、但只支持父版本跨度里较新那个 MC」的构建
                // （实测 jei 19.76.1.484 → mezz_config 0.7.1 只支持 1.21.1，而父版本声明了 1.21）。
                // 这里取「第一个真正覆盖全部请求 MC 版本 + 命中请求加载器」的版本，
                // 也就是兼容这个组合的最新版。
                for (const QJsonValue& vv : arr) {
                    const QJsonObject v0 = vv.toObject();
                    QStringList gv;
                    for (const QJsonValue& g : v0.value(QStringLiteral("game_versions")).toArray())
                        gv.append(g.toString());
                    QStringList ld;
                    for (const QJsonValue& l : v0.value(QStringLiteral("loaders")).toArray())
                        ld.append(l.toString().toLower());

                    bool covers = true;
                    for (const QString& g : wantGameVersions)
                        if (!gv.contains(g)) { covers = false; break; }
                    if (covers && !wantLoaders.isEmpty()) {
                        bool anyLoader = false;
                        for (const QString& l : wantLoaders)
                            if (ld.contains(l)) { anyLoader = true; break; }
                        covers = anyLoader;
                    }
                    if (!covers) continue;   // 更新但不是我们要的兼容面 → 往下找

                    const QJsonArray fs = v0.value(QStringLiteral("files")).toArray();
                    QJsonObject picked;
                    for (const QJsonValue& fv : fs) {
                        const QJsonObject f = fv.toObject();
                        if (f.value(QStringLiteral("primary")).toBool()) { picked = f; break; }
                    }
                    if (picked.isEmpty() && !fs.isEmpty()) picked = fs.first().toObject();
                    if (picked.isEmpty()) continue;

                    r.versionId = v0.value(QStringLiteral("id")).toString();
                    r.versionNumber = v0.value(QStringLiteral("version_number")).toString();
                    r.url = picked.value(QStringLiteral("url")).toString();
                    r.filename = picked.value(QStringLiteral("filename")).toString();
                    r.size = static_cast<qint64>(picked.value(QStringLiteral("size")).toDouble());
                    r.sha1 = picked.value(QStringLiteral("hashes")).toObject()
                                 .value(QStringLiteral("sha1")).toString();
                    r.gameVersions = gv;
                    r.loaders = ld;
                    r.datePublished = v0.value(QStringLiteral("date_published")).toString();
                    break;
                }
            }
            if (!r.filename.isEmpty()) {
                // 记住它 = 本组合的 canonical。后面的父资源直接复用，不再各自挑一个版本。
                rememberResolvedDep(r, wantGameVersions, wantLoaders);
                // 并发情况下「记住」可能没写进去（别的请求先写了同一个键），
                // 所以一律以缓存里的 canonical 为准回传，保证同一组合只有一个答案。
                const auto eff = m_resolvedDepCache.constFind(
                    depCacheKey(projectId, wantGameVersions, wantLoaders));
                if (eff != m_resolvedDepCache.constEnd()) r = eff.value();
                qCInfo(logApp) << QStringLiteral("[依赖解析] project=%1 约束=%2 → 版本=%3 文件=%4")
                                      .arg(projectId, reqDesc, r.versionNumber, r.filename);
            } else {
                qCWarning(logApp) << QStringLiteral("[依赖解析] project=%1 约束=%2 → 没有兼容文件")
                                         .arg(projectId, reqDesc);
            }
            if (done) done(r);
        },
        [projectId, reqDesc, done](const QString& err) {
            qCWarning(logApp) << QStringLiteral("[依赖解析] project=%1 约束=%2 失败: %3")
                                     .arg(projectId, reqDesc, err);
            if (done) done(ResolvedDep());
        });
}

// 目标目录里已有同名文件时怎么处理 —— 一律「跳过 + 说明」，绝不覆盖。
QString ModManager::checkModFileTarget(const QString& dirPath, const QString& filename,
                                       qint64 expectedSize, const QString& sha1) const
{
    if (dirPath.isEmpty() || filename.isEmpty()) return QString();
    const QString path = dirPath + QLatin1Char('/') + filename;
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) return QString();

    // 大小能判就先判大小：不一致 = 另一个文件（同项目不同版本、或同名不同源）
    if (expectedSize > 0 && fi.size() != expectedSize) return QStringLiteral("conflict");

    // 大小一致（或没有大小）时再用 sha1 判；没有 sha1 就只能说「无法判断」
    if (!sha1.isEmpty()) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return QStringLiteral("unverified");
        QCryptographicHash hash(QCryptographicHash::Sha1);
        hash.addData(&f);
        f.close();
        const QString actual = hash.result().toHex().toLower();
        return actual == sha1.toLower() ? QStringLiteral("same") : QStringLiteral("conflict");
    }
    if (expectedSize > 0) return QStringLiteral("same");   // 大小已对上，当作同一份
    return QStringLiteral("unverified");
}

// ═══════════════════════════════════════════════════════════
// Mod file download — user-chosen save path
// ═══════════════════════════════════════════════════════════

int ModManager::downloadModFile(const QString& url, const QString& savePath,
                                 const QString& displayName, qint64 expectedSize,
                                 const QString& sha1, qint64 receivedOffset, int resumeId, const QString& iconUrl)
{
    // ── 落盘前查重（2026-12-03）──
    // 只拦「全新下载」：续传/重试（resumeId>=0 或 receivedOffset>0）是用户对同一文件的
    // 明确继续意图，不该再判「已存在」。
    if (resumeId < 0 && receivedOffset <= 0) {
        const QFileInfo target(savePath);
        const QString verdict = checkModFileTarget(target.absolutePath(), target.fileName(),
                                                   expectedSize, sha1);
        if (!verdict.isEmpty()) {
            const int skipId = m_nextModDownloadId++;
            QString reason;
            if (verdict == QLatin1String("same"))
                reason = tr("文件已存在且内容一致，跳过下载：%1").arg(target.fileName());
            else if (verdict == QLatin1String("conflict"))
                reason = tr("目标目录已有同名文件但内容不同（%1），为免覆盖已跳过。"
                            "如需该版本请先手动移走旧文件").arg(target.fileName());
            else
                reason = tr("目标目录已有同名文件，且没有可核对的校验值，为免覆盖已跳过：%1")
                             .arg(target.fileName());
            qCInfo(logApp) << QStringLiteral("[下载跳过] id=%1 path=%2 verdict=%3")
                                  .arg(skipId).arg(savePath, verdict);
            emit logMessage(QStringLiteral("[跳过] ") + reason);
            // 只发 skipped，不发 started：started 会让进度页先建一条「下载中」的行，
            // 而这条行永远等不到 finished，界面上就挂着一条假的进行中任务。
            emit modFileDownloadSkipped(skipId, savePath, reason, displayName);
            return skipId;
        }
    }

    int id = (resumeId >= 0) ? resumeId : m_nextModDownloadId++;
    ActiveModDownload dl;
    dl.id = id;
    dl.url = url;
    dl.savePath = savePath;
    dl.displayName = displayName;
    dl.iconUrl = iconUrl;
    dl.expectedSize = expectedSize;
    dl.sha1 = sha1;
    m_activeModDownloads[id] = dl;

    emit logMessage(tr("[下载] 开始下载 Mod: %1 → %2").arg(displayName, savePath));
    qCInfo(logApp) << QStringLiteral("下载Mod文件 id=%1 URL=%2").arg(id).arg(url);
    if (resumeId < 0) {
        emit modFileDownloadStarted(id, QFileInfo(savePath).fileName(), expectedSize, displayName, iconUrl);
    }

    // ── 统一驿道（2026-08-02 回退：夸父在 Modrinth 高峰下分片超时风暴 + 首线程
    //    错误响应翻转 isNoSplit → SHA1 风暴，先恢复驿道稳定路径；夸父修复保留待验证）──
    {
        qint64 offset = (resumeId >= 0) ? receivedOffset : -1;
        HttpClient::DownloadHandle* reply = HttpClient::instance().downloadWithReply(
            url, savePath,
            [this, id, offset](qint64 received, qint64 total) {
            auto it = m_activeModDownloads.find(id);
            if (it == m_activeModDownloads.end() || it->cancelled || it->finished || it->paused) return;
            it->received = received;
            // ── 速度：EMA 统一口径（与下载引擎一致）──
            // 瞬时差分 + 0.5/0.5 EMA 平滑；无数据时按时间常数 τ=2s 指数衰减归零
            // （替代旧的 30s 跳零——停滞期旧速度悬浮不落）。
            qint64 now = QDateTime::currentMSecsSinceEpoch();
            qint64 deltaB = received - it->lastSpeedBytes;
            qint64 deltaT = it->lastSpeedMs > 0 ? (now - it->lastSpeedMs) : 0;
            if (deltaB > 0 && deltaT > 0) {
                const double instantBps = double(deltaB) * 1000.0 / double(deltaT);
                it->speedEMA = it->speedEMA <= 0.0
                    ? instantBps
                    : it->speedEMA * 0.5 + instantBps * 0.5;
            } else if (deltaT > 0) {
                // 无数据：指数衰减归零
                it->speedEMA *= std::exp(-double(deltaT) / 2000.0);
                if (it->speedEMA < 1.0) it->speedEMA = 0.0;
            }
            it->speedBytesPerSec = static_cast<qint64>(it->speedEMA);
            it->lastSpeedBytes = received;
            it->lastSpeedMs = now;
            emit modFileDownloadProgress(id, received, total, it->speedBytesPerSec);
        },
        [this, id, savePath, displayName, sha1](bool ok, const QString& error) {
            auto it = m_activeModDownloads.find(id);
            if (it == m_activeModDownloads.end()) return;
            it->reply = nullptr;
            if (it->cancelled) {
                QFile::remove(savePath);
                QFile::remove(savePath + ".tmp");
                m_activeModDownloads.erase(it);
                return;
            }
            if (it->paused) return;
            if (ok) {
                if (!sha1.isEmpty()) {
                    QFile f(savePath);
                    if (f.open(QIODevice::ReadOnly)) {
                        QCryptographicHash hash(QCryptographicHash::Sha1);
                        hash.addData(&f);
                        QString actual = hash.result().toHex().toLower();
                        f.close();
                        if (actual != sha1.toLower()) {
                            QFile::remove(savePath);
                            QString errMsg = tr("SHA1 校验失败\n期望: %1\n实际: %2\n文件已损坏，已被删除")
                                .arg(sha1, actual);
                            emit logMessage(QStringLiteral("[失败] %1 — %2").arg(displayName, errMsg.replace("\n", " ")));
                            it->failed = true;
                            it->errorDetail = errMsg;
                            emit modFileDownloadFailed(id, errMsg, displayName);
                            return;
                        }
                    }
                }
                it->finished = true;
                qCInfo(logApp) << QStringLiteral("Mod文件下载完成 id=%1 大小=%2").arg(id).arg(QFileInfo(savePath).size());
                emit logMessage(tr("[完成] Mod 下载完成: %1").arg(displayName));
                emit modFileDownloadFinished(id, true, savePath, displayName);
            } else {
                QFile::remove(savePath);
                QFile::remove(savePath + ".tmp");
                QString errDetail = error.isEmpty()
                    ? tr("网络连接失败，请检查网络后重试")
                    : tr("下载错误: %1").arg(error);
                emit logMessage(tr("[失败] Mod 下载失败: %1 — %2").arg(displayName, errDetail));
                it->failed = true;
                it->errorDetail = errDetail;
                emit modFileDownloadFailed(id, errDetail, displayName);
            }
        },
            offset
        );
        if (reply) {
            auto it2 = m_activeModDownloads.find(id);
            if (it2 != m_activeModDownloads.end() && !it2->finished && !it2->failed && !it2->cancelled)
                it2->reply = reply;
        }
        return id;
    }
    return id;
}

void ModManager::cancelModFileDownload(int downloadId)
{
    auto it = m_activeModDownloads.find(downloadId);
    if (it == m_activeModDownloads.end() || it->cancelled || it->finished || it->failed) return;
    qCInfo(logApp) << QStringLiteral("取消Mod下载 id=%1").arg(downloadId);
    it->cancelled = true;
    const QString displayName = it->displayName;
    const QString savePath = it->savePath;
    auto* reply = it->reply;
    it->reply = nullptr;
    // abort 可同步触发完成回调并 erase(it)，之后只用已复制的数据。
    if (reply) HttpClient::instance().abortDownload(reply);
    else m_activeModDownloads.erase(it);
    QFile::remove(savePath);
    QFile::remove(savePath + QStringLiteral(".tmp"));
    QFile::remove(savePath + QStringLiteral(".part"));
    emit logMessage(tr("[取消] 已取消 Mod 下载: %1").arg(displayName));
    // ── 2026-08-15：取消完成信号（QML toast + 卡片取消态）──
    // 驿道 abort 后的完成回调（cancelled 分支）只静默 erase 不发信号，
    // 若不在此显式上报，卡片会永久停在"下载中"且无任何用户反馈。
    emit modFileDownloadCancelled(downloadId, displayName);
}

void ModManager::pauseModFileDownload(int downloadId)
{
    auto it = m_activeModDownloads.find(downloadId);
    if (it == m_activeModDownloads.end() || it->finished || it->failed) return;
    it->paused = true;
    if (it->reply) {
        HttpClient::instance().abortDownload(it->reply);
        it->reply = nullptr;
    }
    emit logMessage(tr("[暂停] 已暂停 Mod 下载: %1 (%2/%3)")
        .arg(it->displayName).arg(it->received).arg(it->expectedSize));
    emit modFileDownloadProgress(downloadId, it->received, it->expectedSize, it->speedBytesPerSec);
}

void ModManager::resumeModFileDownload(int downloadId)
{
    auto it = m_activeModDownloads.find(downloadId);
    if (it == m_activeModDownloads.end() || !it->paused) return;
    emit logMessage(tr("▶ 继续 Mod 下载: %1").arg(it->displayName));
    QString url = it->url;
    QString savePath = it->savePath;
    QString displayName = it->displayName;
    qint64 expectedSize = it->expectedSize;
    QString sha1 = it->sha1;
    const QString iconUrl = it->iconUrl;
    qint64 received = it->received;
    int oldId = it->id;
    m_activeModDownloads.erase(it);
    // 驿道断点续传路径（夸父 fd 路径已废弃，2026-08-07 清理）
    downloadModFile(url, savePath, displayName, expectedSize, sha1, received, oldId, iconUrl);
}

void ModManager::retryModFileDownload(int downloadId)
{
    auto it = m_activeModDownloads.find(downloadId);
    if (it == m_activeModDownloads.end()) return;
    QString url = it->url;
    QString savePath = it->savePath;
    QString displayName = it->displayName;
    qint64 expectedSize = it->expectedSize;
    QString sha1 = it->sha1;
    const QString iconUrl = it->iconUrl;
    // 断点续传：擦除前先取 received（erase 后迭代器失效，悬垂读取——2026-08-07 审计修复）
    qint64 received = it->received;
    QFile::remove(savePath);
    m_activeModDownloads.erase(it);
    emit logMessage(tr("[重试] 重试下载 Mod: %1").arg(displayName));
    downloadModFile(url, savePath, displayName, expectedSize, sha1, received, -1, iconUrl);
}

// ═══════════════════════════════════════════════════════════
// Resource packs — search + download
// ═══════════════════════════════════════════════════════════

void ModManager::searchResourcepacks(
    const QString& query,
    const QStringList& gameVersions,
    const QStringList& categories,
    int offset, int limit)
{
    setBusy(true);
    qCInfo(logApp) << QStringLiteral("搜索资源包 query=%1").arg(query);

    // Build facets: force project_type=resourcepack
    QJsonArray facets;
    QJsonArray typeFacet;
    typeFacet.append(QStringLiteral("project_type:resourcepack"));
    facets.append(typeFacet);

    if (!gameVersions.isEmpty()) {
        QJsonArray verFacet;
        for (const QString& v : gameVersions)
            verFacet.append(QStringLiteral("versions:") + v);
        facets.append(verFacet);
    }

    if (!categories.isEmpty()) {
        QJsonArray catFacet;
        for (const QString& cat : categories)
            catFacet.append(QStringLiteral("categories:") + cat);
        // Use OR facet (multiple values in one array = OR)
        facets.append(catFacet);
    }

    QUrl url(MODRINTH_API + "/search");
    QUrlQuery params;
    if (!query.isEmpty())
        params.addQueryItem(QStringLiteral("query"), query);
    params.addQueryItem(QStringLiteral("facets"),
                        QJsonDocument(facets).toJson(QJsonDocument::Compact));
    params.addQueryItem(QStringLiteral("offset"), QString::number(offset));
    params.addQueryItem(QStringLiteral("limit"), QString::number(limit));
    params.addQueryItem(QStringLiteral("index"), QStringLiteral("downloads"));
    url.setQuery(params);

    if (!ShadowLauncher::suppressUrlLog())
        emit logMessage(tr("[MODRINTH] 搜索资源包: %1").arg(url.toString()));

    const auto onOk = [this](int /*status*/, const QByteArray& data) {
        setBusy(false);
        int total = 0;
        QJsonArray hits = parseSearchResponse(data, total);
        emit resourcepackSearchCompleted(hits, total);
        emit logMessage(tr("[MODRINTH] 资源包搜索结果: %1/%2").arg(hits.size()).arg(total));
    };
    const auto onFail = [this](const QString& err) {
        qCWarning(logApp) << QStringLiteral("网络请求失败 函数=searchResourcepacks 错误=%1").arg(err);
        setBusy(false);
        emit logMessage(tr("[MODRINTH] 资源包搜索失败: %1").arg(err));
    };
    if (m_fetchEngine) {
        // 司南引擎：结果缓存（翻页/切 tab 秒开）+ 并发控制
        m_fetchEngine->getJson(url.toString(), true, onOk, onFail);
    } else {
        HttpClient::instance().get(url.toString(), onOk, onFail);
    }
}

void ModManager::downloadResourcepack(
    const QString& slug,
    const QString& gameVersion,
    const QString& minecraftDir)
{
    setBusy(true);
    m_minecraftDir = minecraftDir;

    emit logMessage(tr("[MODRINTH] 下载资源包: %1 MC%2").arg(slug, gameVersion));

    // Step 1: fetch versions filtered by game_version, pick matching primary file
    QUrl versionsUrl(MODRINTH_API + "/project/" + slug + "/version");
    QUrlQuery vp;
    if (!gameVersion.isEmpty())
        vp.addQueryItem(QStringLiteral("game_versions"),
                        QStringLiteral("[\"%1\"]").arg(gameVersion));
    versionsUrl.setQuery(vp);

    fetchViaSinan(versionsUrl.toString(), true,
        [this, slug, gameVersion, minecraftDir](int /*status*/, const QByteArray& data) {
            QJsonArray files = parseVersionsResponse(data);
            if (files.isEmpty()) {
                setBusy(false);
                emit logMessage(tr("[MODRINTH] 无文件匹配 MC%1").arg(gameVersion));
                emit resourcepackDownloadFinished(slug, false, {});
                return;
            }

            // Pick best file: match game version, prefer primary
            QJsonObject bestFile;
            for (const QJsonValue& fv : files) {
                QJsonObject f = fv.toObject();
                QJsonArray gvs = f[QStringLiteral("gameVersions")].toArray();
                bool match = false;
                for (const QJsonValue& gv : gvs) {
                    if (gv.toString() == gameVersion) { match = true; break; }
                }
                if (match) {
                    if (f.value(QStringLiteral("isPrimary")).toBool()) { bestFile = f; break; }
                    if (bestFile.isEmpty()) bestFile = f;
                }
            }
            // Fallback: use first file if no exact match
            if (bestFile.isEmpty()) bestFile = files.first().toObject();

            QString dlUrl = bestFile[QStringLiteral("url")].toString();
            QString filename = bestFile[QStringLiteral("filename")].toString();
            if (filename.isEmpty()) filename = slug + QStringLiteral(".zip");

            // 2026-08-10 用户要求：Modrinth 默认源改官方（cdn.modrinth.com 直链，不再重写镜像）

            QString destDir = minecraftDir + QStringLiteral("/resourcepacks");
            QDir().mkpath(destDir);
            QString destPath = destDir + QStringLiteral("/") + filename;

            if (!ShadowLauncher::suppressUrlLog())
                emit logMessage(tr("[MODRINTH] 资源包文件: %1 → %2").arg(filename, dlUrl));

            downloadWithModrinthMirrorFirst(
                dlUrl, destPath,
                [this, slug](qint64 received, qint64 total) {
                    emit downloadProgress(slug, received, total);
                },
                [this, slug, destPath, filename](bool ok, const QString& error) {
                    setBusy(false);
                    if (ok)
                        emit logMessage(tr("[MODRINTH] 资源包下载完成: %1").arg(filename));
                    else
                        emit logMessage(tr("[MODRINTH] 资源包下载失败: %1").arg(error));
                    emit resourcepackDownloadFinished(slug, ok, ok ? destPath : QString());
                }
            );
        },
        [this, slug](const QString& err) {
            setBusy(false);
            emit resourcepackDownloadFinished(slug, false, {});
            emit logMessage(tr("[MODRINTH] 获取版本列表失败: %1").arg(err));
        }
    );
}

// ═══════════════════════════════════════════════════════════
// Shader packs — download (same pattern as resource packs)
// ═══════════════════════════════════════════════════════════

void ModManager::downloadShader(
    const QString& slug,
    const QString& gameVersion,
    const QString& minecraftDir)
{
    setBusy(true);
    m_minecraftDir = minecraftDir;

    emit logMessage(tr("[MODRINTH] 下载光影: %1 MC%2").arg(slug, gameVersion));

    // Step 1: fetch versions filtered by game_version, pick matching primary file
    QUrl versionsUrl(MODRINTH_API + "/project/" + slug + "/version");
    QUrlQuery vp;
    if (!gameVersion.isEmpty())
        vp.addQueryItem(QStringLiteral("game_versions"),
                        QStringLiteral("[\"%1\"]").arg(gameVersion));
    versionsUrl.setQuery(vp);

    fetchViaSinan(versionsUrl.toString(), true,
        [this, slug, gameVersion, minecraftDir](int /*status*/, const QByteArray& data) {
            QJsonArray files = parseVersionsResponse(data);
            if (files.isEmpty()) {
                setBusy(false);
                emit logMessage(tr("[MODRINTH] 无光影文件匹配 MC%1").arg(gameVersion));
                emit shaderDownloadFinished(slug, false, {});
                return;
            }

            // Pick best file: match game version, prefer primary
            QJsonObject bestFile;
            for (const QJsonValue& fv : files) {
                QJsonObject f = fv.toObject();
                QJsonArray gvs = f[QStringLiteral("gameVersions")].toArray();
                bool match = false;
                for (const QJsonValue& gv : gvs) {
                    if (gv.toString() == gameVersion) { match = true; break; }
                }
                if (match) {
                    if (f.value(QStringLiteral("isPrimary")).toBool()) { bestFile = f; break; }
                    if (bestFile.isEmpty()) bestFile = f;
                }
            }
            // Fallback: use first file if no exact match
            if (bestFile.isEmpty()) bestFile = files.first().toObject();

            QString dlUrl = bestFile[QStringLiteral("url")].toString();
            QString filename = bestFile[QStringLiteral("filename")].toString();
            if (filename.isEmpty()) filename = slug + QStringLiteral(".zip");

            // 2026-08-10 用户要求：Modrinth 默认源改官方（cdn.modrinth.com 直链，不再重写镜像）

            QString destDir = minecraftDir + QStringLiteral("/shaderpacks");
            QDir().mkpath(destDir);
            QString destPath = destDir + QStringLiteral("/") + filename;

            if (!ShadowLauncher::suppressUrlLog())
                emit logMessage(tr("[MODRINTH] 光影文件: %1 → %2").arg(filename, dlUrl));

            downloadWithModrinthMirrorFirst(
                dlUrl, destPath,
                [this, slug](qint64 received, qint64 total) {
                    emit downloadProgress(slug, received, total);
                },
                [this, slug, destPath, filename](bool ok, const QString& error) {
                    setBusy(false);
                    if (ok)
                        emit logMessage(tr("[MODRINTH] 光影下载完成: %1").arg(filename));
                    else
                        emit logMessage(tr("[MODRINTH] 光影下载失败: %1").arg(error));
                    emit shaderDownloadFinished(slug, ok, ok ? destPath : QString());
                }
            );
        },
        [this, slug](const QString& err) {
            setBusy(false);
            emit shaderDownloadFinished(slug, false, {});
            emit logMessage(tr("[MODRINTH] 获取光影版本失败: %1").arg(err));
        }
    );
}

void ModManager::fetchResourcepackVersions(const QStringList& slugs)
{
    if (slugs.isEmpty()) return;

    // Shared state across all batches
    auto results = std::make_shared<QVariantMap>();
    auto total = std::make_shared<int>(slugs.size());
    auto pending = std::make_shared<int>(slugs.size());
    auto resolved = std::make_shared<int>(0);
    auto slugList = std::make_shared<QStringList>(slugs);
    auto index = std::make_shared<int>(0);

    static const int kBatchSize = 5;  // Max concurrent version fetches

    emit logMessage(tr("[MODRINTH] 获取 %1 个资源包版本 (批量 %2/次)")
                    .arg(slugs.size()).arg(kBatchSize));

    // Emit progress signal so QML can show loading
    emit resourcepackVersionsProgress(0, slugs.size());

    // Shared version parser (avoids code duplication)
    auto processOne = [this, results, pending, resolved, total, slugList]() {
        int done = ++(*resolved);
        emit logMessage(tr("[MODRINTH-BATCH] 完成 %1/%2").arg(done).arg(*total));
        emit resourcepackVersionsProgress(done, *total);
        if (done >= *total) {
            emit resourcepackVersionsLoaded(*results);
            emit logMessage(tr("[MODRINTH-BATCH] 全部完成 (%1 个)").arg(*total));
        }
    };

    // Recursive batch launcher (uses shared_ptr to avoid self-capture UB)
    auto launchBatchPtr = std::make_shared<std::function<void()>>();
    auto indexPtr = index;
    *launchBatchPtr = [=]() {
        int start = *indexPtr;
        int end = qMin(start + kBatchSize, slugList->size());
        if (start >= end) return;

        *indexPtr = end;

        emit logMessage(tr("[MODRINTH-BATCH] 启动批次 [%1..%2] (共%3个)")
                        .arg(start).arg(end - 1).arg(end - start));

        for (int i = start; i < end; ++i) {
            const QString& slug = (*slugList)[i];
            QUrl url(MODRINTH_API + "/project/" + slug + "/version");

            emit logMessage(QStringLiteral("[MODRINTH-BATCH] HTTP GET #%1 slug=%2").arg(i).arg(slug));

            fetchViaSinan(url.toString(), true,
                [this, slug, i, results, processOne](int status, const QByteArray& data) {
                    emit logMessage(QStringLiteral("[MODRINTH-BATCH] #%1 slug=%2 HTTP=%3 size=%4")
                                    .arg(i).arg(slug).arg(status).arg(data.size()));
                    // Collect all unique game_versions (MC versions this pack supports)
                    QJsonDocument doc = QJsonDocument::fromJson(data);
                    QJsonArray verObjs = doc.array();
                    QSet<QString> seen;
                    QStringList allGameVersions;

                    for (const QJsonValue& vv : verObjs) {
                        QJsonObject ver = vv.toObject();
                        QJsonArray gvs = ver.value(QStringLiteral("game_versions")).toArray();
                        for (const QJsonValue& gv : gvs) {
                            QString gvStr = gv.toString();
                            if (!seen.contains(gvStr)) {
                                seen.insert(gvStr);
                                allGameVersions.append(gvStr);
                            }
                        }
                    }

                    // Sort by MC version (newest first)
                    std::sort(allGameVersions.begin(), allGameVersions.end(),
                        [](const QString& a, const QString& b) {
                            auto parse = [](const QString& v) -> std::tuple<int,int,int> {
                                auto pts = v.split('.');
                                return {
                                    pts.size() > 0 ? pts[0].toInt() : 0,
                                    pts.size() > 1 ? pts[1].toInt() : 0,
                                    pts.size() > 2 ? pts[2].toInt() : 0
                                };
                            };
                            return parse(a) > parse(b);
                        });

                    // Build detailMap: all versions preserved (2026-08-15)
                    // 全部版本保留：对每个 game_version，所有支持它的版本都发出
                    // （key = gv|version_number 唯一）。QML 已按 MC 主版本分组+折叠，
                    // 多行渲染天然支持。原"每 gv 一个版本"（先到先得/最稳定优先）
                    // 都会丢失可用版本（如 alpha 顶掉 release）。
                    QVariantMap detailMap;
                    QStringList compositeVersions;
                    QSet<QString> dedupComposite;
                    for (const QString& gv : allGameVersions) {
                        for (const QJsonValue& vv : verObjs) {
                            QJsonObject ver = vv.toObject();
                            QJsonArray gvs = ver["game_versions"].toArray();
                            bool found = false;
                            for (const QJsonValue& g : gvs) {
                                if (g.toString() == gv) { found = true; break; }
                            }
                            if (!found) continue;
                            const QString uniqueKey = gv + QStringLiteral("|")
                                + ver["version_number"].toString();
                            if (dedupComposite.contains(uniqueKey)) continue;
                            dedupComposite.insert(uniqueKey);
                            compositeVersions.append(uniqueKey);
                            QVariantMap detail;
                            detail["version_number"] = ver["version_number"].toString();
                            detail["name"] = ver["name"].toString();
                            detail["downloads"] = ver["downloads"].toInt();
                            detail["date_published"] = ver["date_published"].toString();
                            detail["version_type"] = ver["version_type"].toString();
                            detail["game_version"] = gv;
                            // Download file info (first primary file)
                            QJsonArray files = ver["files"].toArray();
                            for (const QJsonValue& fv : files) {
                                QJsonObject f = fv.toObject();
                                if (f["primary"].toBool()) {
                                    detail["url"] = f["url"].toString();
                                    detail["filename"] = f["filename"].toString();
                                    detail["size"] = qint64(f["size"].toDouble());
                                    detail["sha1"] = f["hashes"].toObject()["sha1"].toString();
                                    break;
                                }
                            }
                            if (!detail.contains("url") && !files.isEmpty()) {
                                QJsonObject f = files[0].toObject();
                                detail["url"] = f["url"].toString();
                                detail["filename"] = f["filename"].toString();
                                detail["size"] = qint64(f["size"].toDouble());
                                detail["sha1"] = f["hashes"].toObject()["sha1"].toString();
                            }
                            detailMap[uniqueKey] = detail;
                        }
                    }

                    (*results)[slug] = compositeVersions;
                    emit resourcepackVersionsPartial(slug, compositeVersions, detailMap);
                    processOne();
                },
                [this, slug, processOne](const QString& err) {
                    Q_UNUSED(err); Q_UNUSED(slug);
                    processOne();  // Count failures too
                }
            );
        }

        // Schedule next batch after a short delay
        if (*indexPtr < slugList->size()) {
            QTimer::singleShot(100, [launchBatchPtr]() { (*launchBatchPtr)(); });
        }
    };

    // Start first batch
    (*launchBatchPtr)();
}

// ============================================================
// fetchModVersions() — clone of fetchResourcepackVersions
// for Mod tab detail page
// ============================================================

void ModManager::fetchModVersions(const QStringList& slugs)
{
    if (slugs.isEmpty()) return;

    auto results = std::make_shared<QVariantMap>();
    auto total = std::make_shared<int>(slugs.size());
    auto pending = std::make_shared<int>(slugs.size());
    auto resolved = std::make_shared<int>(0);
    auto slugList = std::make_shared<QStringList>(slugs);
    auto index = std::make_shared<int>(0);

    static const int kBatchSize = 5;

    emit logMessage(tr("[MODRINTH-MOD] 获取 %1 个Mod版本 (批量 %2/次)")
                    .arg(slugs.size()).arg(kBatchSize));
    emit modVersionsProgress(0, slugs.size());

    auto processOne = [this, results, pending, resolved, total, slugList]() {
        int done = ++(*resolved);
        emit logMessage(tr("[MODRINTH-MOD-BATCH] 完成 %1/%2").arg(done).arg(*total));
        emit modVersionsProgress(done, *total);
        if (done >= *total) {
            emit modVersionsLoaded(*results);
            emit logMessage(tr("[MODRINTH-MOD-BATCH] 全部完成 (%1 个)").arg(*total));
        }
    };

    auto launchBatchPtr = std::make_shared<std::function<void()>>();
    auto indexPtr = index;
    *launchBatchPtr = [=]() {
        int start = *indexPtr;
        int end = qMin(start + kBatchSize, slugList->size());
        if (start >= end) return;
        *indexPtr = end;

        for (int i = start; i < end; ++i) {
            const QString& slug = (*slugList)[i];
            QUrl url(MODRINTH_API + "/project/" + slug + "/version");

            emit logMessage(QStringLiteral("[MODRINTH-MOD-BATCH] HTTP GET #%1 slug=%2").arg(i).arg(slug));

            fetchViaSinan(url.toString(), true,
                [this, slug, i, results, processOne](int status, const QByteArray& data) {
                    QJsonDocument doc = QJsonDocument::fromJson(data);
                    if (status != 200 || !doc.isArray()) {
                        emit modVersionsFailed(slug, status != 200
                            ? tr("获取版本失败: HTTP %1").arg(status)
                            : tr("版本列表响应无效"));
                        processOne();
                        return;
                    }
                    QJsonArray verObjs = doc.array();

                    // Build detailMap keyed by "gameVersion|loader|versionNumber" so that
                    // multi-loader mods (Iris: Fabric + NeoForge, etc.) show all loader
                    // variants per game version, and all versions are kept.
                    // ── 2026-08-18：O(n) 单遍历 + QtConcurrent 后台线程 ──
                    // 旧实现是"遍历所有 MC 版本 × 遍历所有版本"的双层嵌套循环（4300 个版本
                    // × 几十个 MC 版本 = 几十万次迭代），且直接在 QML 信号回调（主线程）
                    // 同步执行 → 打开 simple-voice-chat 等大 Mod 详情页时主线程卡死。
                    // 现在：单次遍历 verObjs，每个版本展开其 game_versions 生成条目；
                    // 合成（含去重、按 MC 版本分类）在 QtConcurrent 后台线程执行，
                    // 完成后回主线程发信号。QML 侧无需再对 raw 做分组重算。
                    const QJsonArray verObjsArr = verObjs;
                    auto buildFuture = QtConcurrent::run([this, slug, verObjsArr]() {
                        // 后台线程：纯数据合成，无 QObject 触碰
                        QVariantMap detailMap;
                        QStringList compositeVersions;
                        QSet<QString> dedupComposite;

                        for (const QJsonValue& vv : verObjsArr) {
                            QJsonObject ver = vv.toObject();
                            const QString versionNumber = ver["version_number"].toString();
                            const QString versionId = ver["id"].toString();
                            const QString datePublished = ver["date_published"].toString();
                            const QString versionType = ver["version_type"].toString();
                            const int downloads = ver["downloads"].toInt();
                            QJsonArray gvs = ver["game_versions"].toArray();
                            QJsonArray loaders = ver["loaders"].toArray();
                            QStringList loaderList;
                            for (const QJsonValue& l : loaders) loaderList << l.toString();
                            const QString primaryLoader = loaderList.isEmpty() ? QString() : loaderList.first();

                            // 主文件（primary 优先，否则第一个）
                            QString fileUrl, fileName;
                            qint64 fileSize = 0;
                            QString fileSha1;
                            QJsonArray files = ver["files"].toArray();
                            QJsonObject pickedFile;
                            bool hasFile = false;
                            for (int fi = 0; fi < files.size(); ++fi) {
                                QJsonObject f = files.at(fi).toObject();
                                if (f["primary"].toBool()) { pickedFile = f; hasFile = true; break; }
                            }
                            if (!hasFile && !files.isEmpty()) {
                                pickedFile = files.at(0).toObject();
                                hasFile = true;
                            }
                            if (hasFile) {
                                fileUrl = pickedFile["url"].toString();
                                fileName = pickedFile["filename"].toString();
                                fileSize = static_cast<qint64>(pickedFile["size"].toDouble());
                                fileSha1 = pickedFile["hashes"].toObject()["sha1"].toString();
                            }

                            for (const QJsonValue& g : gvs) {
                                const QString gv = g.toString();
                                if (gv.isEmpty()) continue;
                                const QString uniqueKey = gv + QLatin1Char('|')
                                    + primaryLoader + QLatin1Char('|') + versionNumber;
                                if (dedupComposite.contains(uniqueKey))
                                    continue;   // 防御：同一 (gv, loader, ver) 只发一次
                                dedupComposite.insert(uniqueKey);
                                compositeVersions.append(uniqueKey);

                                QVariantMap detail;
                                detail["version_number"] = versionNumber;
                                detail["name"] = ver["name"].toString();
                                detail["downloads"] = downloads;
                                detail["date_published"] = datePublished;
                                detail["version_type"] = versionType;
                                detail["id"] = versionId;
                                detail["game_version"] = gv;  // plain MC version for QML display
                                detail["game_versions"] = QVariant(gvs);
                                if (!fileUrl.isEmpty()) {
                                    detail["url"] = fileUrl;
                                    detail["filename"] = fileName;
                                    detail["size"] = fileSize;
                                    detail["sha1"] = fileSha1;
                                }
                                detail["loaders"] = loaderList;
                                detailMap[uniqueKey] = detail;
                            }
                        }
                        return QPair<QStringList, QVariantMap>(compositeVersions, detailMap);
                    });

                    // 后台合成完成后回主线程发信号（QVariantList/QStringList 可跨线程排队）
                    auto *watcher = new QFutureWatcher<QPair<QStringList, QVariantMap>>(this);
                    QObject::connect(watcher, &QFutureWatcher<QPair<QStringList, QVariantMap>>::finished,
                        this, [this, watcher, slug, processOne, results]() {
                            const auto pair = watcher->result();
                            watcher->deleteLater();
                            (*results)[slug] = pair.first;
                            emit modVersionsPartial(slug, pair.first, pair.second);
                            processOne();
                        });
                    watcher->setFuture(buildFuture);
                },
                [this, slug, processOne](const QString& err) {
                    emit modVersionsFailed(slug, err);
                    processOne();
                }
            );
        }

        if (*indexPtr < slugList->size()) {
            QTimer::singleShot(100, [launchBatchPtr]() { (*launchBatchPtr)(); });
        }
    };

    (*launchBatchPtr)();
}

// ============================================================
// fetchShaderVersions() — clone of fetchResourcepackVersions
// for Shader tab detail page
// ============================================================

void ModManager::fetchShaderVersions(const QStringList& slugs)
{
    if (slugs.isEmpty()) return;

    auto results = std::make_shared<QVariantMap>();
    auto total = std::make_shared<int>(slugs.size());
    auto pending = std::make_shared<int>(slugs.size());
    auto resolved = std::make_shared<int>(0);
    auto slugList = std::make_shared<QStringList>(slugs);
    auto index = std::make_shared<int>(0);

    static const int kBatchSize = 5;

    emit logMessage(tr("[MODRINTH-SHADER] 获取 %1 个光影版本 (批量 %2/次)")
                    .arg(slugs.size()).arg(kBatchSize));
    emit shaderVersionsProgress(0, slugs.size());

    auto processOne = [this, results, pending, resolved, total, slugList]() {
        int done = ++(*resolved);
        emit logMessage(tr("[MODRINTH-SHADER-BATCH] 完成 %1/%2").arg(done).arg(*total));
        emit shaderVersionsProgress(done, *total);
        if (done >= *total) {
            emit shaderVersionsLoaded(*results);
            emit logMessage(tr("[MODRINTH-SHADER-BATCH] 全部完成 (%1 个)").arg(*total));
        }
    };

    auto launchBatchPtr = std::make_shared<std::function<void()>>();
    auto indexPtr = index;
    *launchBatchPtr = [=]() {
        int start = *indexPtr;
        int end = qMin(start + kBatchSize, slugList->size());
        if (start >= end) return;
        *indexPtr = end;

        for (int i = start; i < end; ++i) {
            const QString& slug = (*slugList)[i];
            QUrl url(MODRINTH_API + "/project/" + slug + "/version");

            emit logMessage(QStringLiteral("[MODRINTH-SHADER-BATCH] HTTP GET #%1 slug=%2").arg(i).arg(slug));

            fetchViaSinan(url.toString(), true,
                [this, slug, i, results, processOne](int status, const QByteArray& data) {
                    QJsonDocument doc = QJsonDocument::fromJson(data);
                    QJsonArray verObjs = doc.array();
                    QSet<QString> seen;
                    QStringList allGameVersions;

                    for (const QJsonValue& vv : verObjs) {
                        QJsonObject ver = vv.toObject();
                        QJsonArray gvs = ver.value(QStringLiteral("game_versions")).toArray();
                        for (const QJsonValue& gv : gvs) {
                            QString gvStr = gv.toString();
                            if (!seen.contains(gvStr)) {
                                seen.insert(gvStr);
                                allGameVersions.append(gvStr);
                            }
                        }
                    }

                    std::sort(allGameVersions.begin(), allGameVersions.end(),
                        [](const QString& a, const QString& b) {
                            auto parse = [](const QString& v) -> std::tuple<int,int,int> {
                                auto pts = v.split('.');
                                return {
                                    pts.size() > 0 ? pts[0].toInt() : 0,
                                    pts.size() > 1 ? pts[1].toInt() : 0,
                                    pts.size() > 2 ? pts[2].toInt() : 0
                                };
                            };
                            return parse(a) > parse(b);
                        });

                    QVariantMap detailMap;
                    QStringList compositeVersions;
                    QSet<QString> dedupComposite;
                    // ── 2026-08-15：全部版本保留（key = gv|version_number 唯一）──
                    // 原"每 gv 一个版本（第一个匹配/最稳定）"会丢失可用版本。
                    for (const QString& gv : allGameVersions) {
                        for (const QJsonValue& vv : verObjs) {
                            QJsonObject ver = vv.toObject();
                            QJsonArray gvs = ver["game_versions"].toArray();
                            bool found = false;
                            for (const QJsonValue& g : gvs) {
                                if (g.toString() == gv) { found = true; break; }
                            }
                            if (!found) continue;
                            const QString uniqueKey = gv + QStringLiteral("|")
                                + ver["version_number"].toString();
                            if (dedupComposite.contains(uniqueKey)) continue;
                            dedupComposite.insert(uniqueKey);
                            compositeVersions.append(uniqueKey);
                            QVariantMap detail;
                            detail["version_number"] = ver["version_number"].toString();
                            detail["name"] = ver["name"].toString();
                            detail["downloads"] = ver["downloads"].toInt();
                            detail["date_published"] = ver["date_published"].toString();
                            detail["version_type"] = ver["version_type"].toString();
                            detail["game_version"] = gv;
                            // Loaders
                            QJsonArray loadersArr = ver["loaders"].toArray();
                            QStringList loadersList;
                            for (const QJsonValue& l : loadersArr)
                                loadersList.append(l.toString());
                            detail["loaders"] = loadersList;
                            // Primary file (download URL)
                            QJsonArray filesArr = ver["files"].toArray();
                            for (const QJsonValue& fv : filesArr) {
                                QJsonObject fobj = fv.toObject();
                                if (fobj.value("primary").toBool(false)) {
                                    detail["url"] = fobj["url"].toString();
                                    detail["filename"] = fobj["filename"].toString();
                                    detail["size"] = fobj["size"].toInt();
                                    detail["sha1"] = fobj["hashes"].toObject()["sha1"].toString();
                                    break;
                                }
                            }
                            detailMap[uniqueKey] = detail;
                        }
                    }

                    (*results)[slug] = compositeVersions;
                    emit shaderVersionsPartial(slug, compositeVersions, detailMap);
                    processOne();
                },
                [this, slug, processOne](const QString& err) {
                    Q_UNUSED(err); Q_UNUSED(slug);
                    processOne();
                }
            );
        }

        if (*indexPtr < slugList->size()) {
            QTimer::singleShot(100, [launchBatchPtr]() { (*launchBatchPtr)(); });
        }
    };

    (*launchBatchPtr)();
}

// ============================================================
// cancel()
// ============================================================

void ModManager::cancel()
{
    qCInfo(logApp) << QStringLiteral("取消当前操作");
    m_pendingDownload.active = false;
    setBusy(false);
}

// ============================================================
// fetchVersionDependencies() — 单版本前置依赖（悬停 tooltip）
// 流程: GET /version/{versionId} → dependencies[{project_id, version_id, type}]
//       → GET /projects?ids=（名字/图标）+ GET /versions?ids=（版本号）
//       → versionDependenciesResolved(versionId, [{title,slug,icon_url,
//          version_number,dependency_type}])
// ============================================================

void ModManager::fetchVersionDependencies(const QString& slug, const QString& versionId,
                                          const QString& targetGameVersion,
                                          const QString& targetLoader)
{
    Q_UNUSED(slug);
    if (versionId.isEmpty()) {
        emit versionDependenciesResolved(versionId, QVariantList());
        return;
    }

    // 目标组合：调用方给了实例版本/加载器就以它为准（用户明确要装到那个实例里），
    // 没给则退回父版本自己声明的跨度 —— 既有调用点不传，行为与以前一致。
    const QString wantGame = targetGameVersion.trimmed();
    const QString wantLoader = targetLoader.trimmed().toLower();

    fetchViaSinan(MODRINTH_API + QStringLiteral("/version/") + versionId, true,
        [this, versionId, wantGame, wantLoader](int status, const QByteArray& body) {
            if (status != 200) {
                qCWarning(logApp) << "[Modrinth] 获取版本依赖失败 HTTP" << status;
                emit versionDependenciesResolved(versionId, QVariantList());
                return;
            }

            QJsonObject ver = QJsonDocument::fromJson(body).object();
            QJsonArray depsArr = ver.value(QStringLiteral("dependencies")).toArray();

            // ── 依赖列表去重（2026-12-03）──
            // 同一个 project_id 在一次依赖响应里出现两次时（required/optional 混排，
            // 或同 project 给了不同 version_id），旧实现是「先到先得」：先出现的
            // optional 会被保留、后面的 required 被丢掉。现在 required 优先；
            // 同优先级保留先出现的 version_id。
            QMap<QString, QString> depType;     // projectId → required/optional
            QMap<QString, QString> depVerId;    // projectId → version_id
            QStringList projIds, verIds;
            for (const QJsonValue& dv : depsArr) {
                QJsonObject dep = dv.toObject();
                const QString t = dep.value(QStringLiteral("dependency_type")).toString();
                if (t != QStringLiteral("required") && t != QStringLiteral("optional"))
                    continue;
                const QString pid = dep.value(QStringLiteral("project_id")).toString();
                if (pid.isEmpty()) continue;
                const bool isReq = (t == QStringLiteral("required"));
                if (!depType.contains(pid)) {
                    depType[pid] = t;
                    projIds.append(pid);
                } else if (isReq && depType.value(pid) != QStringLiteral("required")) {
                    depType[pid] = t;   // optional → required 升级
                }
                const QString vid = dep.value(QStringLiteral("version_id")).toString();
                if (!vid.isEmpty() && !depVerId.contains(pid)) depVerId[pid] = vid;
                if (!vid.isEmpty() && !verIds.contains(vid)) verIds.append(vid);
            }

            if (projIds.isEmpty()) {
                emit versionDependenciesResolved(versionId, QVariantList());
                return;
            }

            auto results = std::make_shared<QMap<QString, QJsonObject>>();   // pid → {title,slug,icon_url}
            auto verMap = std::make_shared<QMap<QString, QString>>();        // versionId → version_number
            auto pending = std::make_shared<int>(2);

            // Modrinth 对很多 required 前置**不给 version_id**（实测 entityculling 的
            // Fabric API 依赖就是 "version_id": null）。这时前端既没有 url 也没有 version_id，
            // 前置就会被静默跳过 —— 这就是"模组能下、前置永远下不下来"的真根因。
            // 现在缺 version_id 的前置统一走 resolveDepFileFor()：先看跨请求缓存里有没有
            // 「已解析过、且覆盖当前组合」的版本，有就复用；没有才按
            // 【实例组合（给了的话）或父版本的 game_versions + loaders】问一次。
            auto resolvedFiles = std::make_shared<QMap<QString, QJsonObject>>();
            auto pendingResolve = std::make_shared<int>(0);

            auto emitList = [this, versionId, depType, depVerId, results, verMap, resolvedFiles]() {
                QVariantList list;
                for (auto it = depType.constBegin(); it != depType.constEnd(); ++it) {
                    QVariantMap e;
                    e[QStringLiteral("project_id")] = it.key();
                    e[QStringLiteral("dependency_type")] = it.value();
                    const QJsonObject info = results->value(it.key());
                    const QString title = info.value(QStringLiteral("title")).toString();
                    e[QStringLiteral("title")] = title.isEmpty() ? it.key() : title;
                    e[QStringLiteral("slug")] = info.value(QStringLiteral("slug")).toString();
                    e[QStringLiteral("icon_url")] = info.value(QStringLiteral("icon_url")).toString();
                    QString vid = depVerId.value(it.key());
                    QString vnum = verMap->value(vid);
                    const QJsonObject r = resolvedFiles->value(it.key());
                    // 沿用了本组合的 canonical 时，version_id 必须跟着文件走，
                    // 否则 UI 会拿一个「和 filename 不配对的 version_id」去查 fileCache，
                    // 点一下前置卡片反而把它换回父资源钉的另一个版本。
                    const QString resVid = r.value(QStringLiteral("version_id")).toString();
                    if (!resVid.isEmpty()) vid = resVid;
                    e[QStringLiteral("version_id")] = vid;
                    if (vnum.isEmpty()) vnum = r.value(QStringLiteral("version_number")).toString();
                    e[QStringLiteral("version_number")] = vnum;
                    e[QStringLiteral("url")] = r.value(QStringLiteral("url")).toString();
                    e[QStringLiteral("filename")] = r.value(QStringLiteral("filename")).toString();
                    e[QStringLiteral("size")] = static_cast<double>(r.value(QStringLiteral("size")).toDouble());
                    e[QStringLiteral("sha1")] = r.value(QStringLiteral("sha1")).toString();
                    list.append(e);
                }
                // 必须前置在前、可选在后（与项目级依赖一致）
                std::stable_sort(list.begin(), list.end(),
                    [](const QVariant& a, const QVariant& b) {
                        const QString ta = a.toMap().value(QStringLiteral("dependency_type")).toString();
                        const QString tb = b.toMap().value(QStringLiteral("dependency_type")).toString();
                        if (ta == tb) return false;
                        return ta == QStringLiteral("required");
                    });
                emit versionDependenciesResolved(versionId, list);
            };

            // 父版本自己声明的游戏版本 / 加载器。只有调用方没给实例组合时才用它。
            QStringList parentGames;
            for (const QJsonValue& g : ver.value(QStringLiteral("game_versions")).toArray())
                parentGames.append(g.toString());
            QStringList parentLoaders;
            for (const QJsonValue& l : ver.value(QStringLiteral("loaders")).toArray())
                parentLoaders.append(l.toString().toLower());

            // 约束优先级：实例组合（单一、确定）> 父版本跨度（可能是 OR 集合）
            const QStringList wantGames = wantGame.isEmpty() ? parentGames : QStringList{ wantGame };
            const QStringList wantLoaders = wantLoader.isEmpty() ? parentLoaders : QStringList{ wantLoader };

            auto commonDone = [this, versionId, depType, depVerId, results, verMap, pending,
                               resolvedFiles, pendingResolve, emitList, wantGames, wantLoaders]() {
                if (--(*pending) > 0) return;
                // 哪些前置缺 version_id，需要自己找文件
                QStringList need;
                for (auto it = depType.constBegin(); it != depType.constEnd(); ++it)
                    if (depVerId.value(it.key()).isEmpty()) need.append(it.key());
                if (need.isEmpty()) { emitList(); return; }
                *pendingResolve = need.size();
                for (const QString& pid : need) {
                    resolveDepFileFor(pid, wantGames, wantLoaders,
                        [resolvedFiles, pendingResolve, emitList, pid](const ResolvedDep& r) {
                            if (!r.url.isEmpty() && !r.filename.isEmpty()) {
                                QJsonObject o;
                                o[QStringLiteral("version_id")] = r.versionId;
                                o[QStringLiteral("url")] = r.url;
                                o[QStringLiteral("filename")] = r.filename;
                                o[QStringLiteral("size")] = static_cast<double>(r.size);
                                o[QStringLiteral("sha1")] = r.sha1;
                                o[QStringLiteral("version_number")] = r.versionNumber;
                                (*resolvedFiles)[pid] = o;
                            }
                            if (--(*pendingResolve) == 0) emitList();
                        });
                }
            };

            // ── 并行: projects(名字) + versions(版本号) ──
            if (projIds.isEmpty()) { commonDone(); } else {
                QUrl pu(MODRINTH_API + QStringLiteral("/projects"));
                QUrlQuery pq;
                pq.addQueryItem(QStringLiteral("ids"),
                    QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(projIds)).toJson(QJsonDocument::Compact)));
                pu.setQuery(pq);
                fetchViaSinan(pu.toString(), true,
                    [results, commonDone](int s, const QByteArray& b) {
                        if (s == 200) {
                            const QJsonArray arr = QJsonDocument::fromJson(b).array();
                            for (const QJsonValue& pv : arr) {
                                const QJsonObject p = pv.toObject();
                                QJsonObject info;
                                info[QStringLiteral("slug")] = p.value(QStringLiteral("slug"));
                                info[QStringLiteral("title")] = p.value(QStringLiteral("title"));
                                info[QStringLiteral("icon_url")] = p.value(QStringLiteral("icon_url"));
                                (*results)[p.value(QStringLiteral("id")).toString()] = info;
                            }
                        }
                        commonDone();
                    },
                    [commonDone](const QString&) { commonDone(); });
            }
            if (verIds.isEmpty()) { commonDone(); } else {
                QUrl vu(MODRINTH_API + QStringLiteral("/versions"));
                QUrlQuery vq;
                vq.addQueryItem(QStringLiteral("ids"),
                    QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(verIds)).toJson(QJsonDocument::Compact)));
                vu.setQuery(vq);
                fetchViaSinan(vu.toString(), true,
                    [this, verMap, resolvedFiles, depVerId, wantGames, wantLoaders, commonDone](int s, const QByteArray& b) {
                        if (s == 200) {
                            const QJsonArray arr = QJsonDocument::fromJson(b).array();
                            for (const QJsonValue& vv : arr) {
                                const QJsonObject vo = vv.toObject();
                                const QString vid = vo.value(QStringLiteral("id")).toString();
                                (*verMap)[vid] = vo.value(QStringLiteral("version_number")).toString();
                                // ★ 这里以前只取 version_number，把 files 整个丢掉了。
                                //   而「依赖带了 version_id」的项不会进下面 resolveDepFile 的 need 列表，
                                //   于是它既没有 url 也没有 filename 就被回传给前端 —— 前端只好再逐个
                                //   fetchVersionFile() 补；那一步失败，前置就静默消失了。
                                //   /versions?ids= 的响应本来就带完整 files，一次就能拿全，不该再赌第二次请求。
                                const QJsonArray fs = vo.value(QStringLiteral("files")).toArray();
                                QJsonObject picked;
                                for (const QJsonValue& fv : fs) {
                                    const QJsonObject f = fv.toObject();
                                    if (f.value(QStringLiteral("primary")).toBool()) { picked = f; break; }
                                }
                                if (picked.isEmpty() && !fs.isEmpty()) picked = fs.first().toObject();
                                if (picked.isEmpty()) continue;
                                // resolvedFiles 是按 project_id 索引的，用 depVerId 反查
                                for (auto it = depVerId.constBegin(); it != depVerId.constEnd(); ++it) {
                                    if (it.value() != vid) continue;
                                    const QString pid = it.key();

                                    // ── 同一 project 在多个父资源之间只用一份（2026-12-03）──
                                    // 病根实例（1.20.1 fabric 实测）：iris 把 Sodium 钉在
                                    // 0.5.12-beta.2、indium 钉在 0.5.11、reeses-sodium-options
                                    // 解析出 0.5.13 —— 三个父各自「正确」，合起来就是三个 jar。
                                    //
                                    // 规则：本组合（实例 game_version + loader）已经有 canonical 就
                                    // 一律沿用它，父资源钉的 version_id 不再另开一份；只有当 canonical
                                    // 不兼容当前组合时，才用父资源钉的这个版本、并把它记为 canonical。
                                    ResolvedDep rd;
                                    rd.projectId = pid;
                                    rd.versionId = vid;
                                    rd.versionNumber = vo.value(QStringLiteral("version_number")).toString();
                                    rd.filename = picked.value(QStringLiteral("filename")).toString();
                                    rd.url = picked.value(QStringLiteral("url")).toString();
                                    rd.size = static_cast<qint64>(picked.value(QStringLiteral("size")).toDouble());
                                    rd.sha1 = picked.value(QStringLiteral("hashes")).toObject()
                                                  .value(QStringLiteral("sha1")).toString();
                                    for (const QJsonValue& g : vo.value(QStringLiteral("game_versions")).toArray())
                                        rd.gameVersions.append(g.toString());
                                    for (const QJsonValue& l : vo.value(QStringLiteral("loaders")).toArray())
                                        rd.loaders.append(l.toString().toLower());
                                    rd.datePublished = vo.value(QStringLiteral("date_published")).toString();

                                    const auto canon = m_resolvedDepCache.constFind(
                                        depCacheKey(pid, wantGames, wantLoaders));
                                    if (canon != m_resolvedDepCache.constEnd()
                                        && depSatisfies(canon.value(), wantGames, wantLoaders)) {
                                        qCInfo(logApp) << QStringLiteral("[依赖缓存] %1 沿用已定版本 %2（父资源钉的是 %3）")
                                                              .arg(pid, canon.value().filename, rd.filename);
                                        rd = canon.value();
                                    } else {
                                        rememberResolvedDep(rd, wantGames, wantLoaders);
                                        const auto eff = m_resolvedDepCache.constFind(
                                            depCacheKey(pid, wantGames, wantLoaders));
                                        if (eff != m_resolvedDepCache.constEnd()) rd = eff.value();
                                    }

                                    QJsonObject r;
                                    r[QStringLiteral("version_id")] = rd.versionId;
                                    r[QStringLiteral("url")] = rd.url;
                                    r[QStringLiteral("filename")] = rd.filename;
                                    r[QStringLiteral("size")] = static_cast<double>(rd.size);
                                    r[QStringLiteral("sha1")] = rd.sha1;
                                    r[QStringLiteral("version_number")] = rd.versionNumber;
                                    (*resolvedFiles)[pid] = r;
                                    break;
                                }
                            }
                        }
                        commonDone();
                    },
                    [commonDone](const QString&) { commonDone(); });
            }
        },
        [this, versionId](const QString& err) {
            qCWarning(logApp) << "[Modrinth] 获取版本依赖失败:" << err;
            emit versionDependenciesResolved(versionId, QVariantList());
        }
    );
}

// ============================================================
// 单版本文件（一键安装前置用，2026-11-06）
// ============================================================
void ModManager::fetchVersionFile(const QString& versionId)
{
    if (versionId.isEmpty()) { emit versionFileResolved(versionId, QVariantMap()); return; }
    fetchViaSinan(MODRINTH_API + QStringLiteral("/version/") + versionId, true,
        [this, versionId](int status, const QByteArray& body) {
            if (status != 200) { emit versionFileResolved(versionId, QVariantMap()); return; }
            const QJsonObject ver = QJsonDocument::fromJson(body).object();
            const QJsonArray files = ver.value(QStringLiteral("files")).toArray();
            QJsonObject picked;
            for (const QJsonValue& fv : files) {
                const QJsonObject f = fv.toObject();
                if (f.value(QStringLiteral("primary")).toBool()) { picked = f; break; }
            }
            if (picked.isEmpty() && !files.isEmpty()) picked = files.first().toObject();
            QVariantMap m;
            if (!picked.isEmpty()) {
                m[QStringLiteral("url")] = picked.value(QStringLiteral("url")).toString();
                m[QStringLiteral("filename")] = picked.value(QStringLiteral("filename")).toString();
                m[QStringLiteral("size")] = static_cast<qint64>(picked.value(QStringLiteral("size")).toDouble());
                m[QStringLiteral("sha1")] = picked.value(QStringLiteral("hashes")).toObject()
                                               .value(QStringLiteral("sha1")).toString();
            }
            m[QStringLiteral("version_number")] = ver.value(QStringLiteral("version_number")).toString();
            emit versionFileResolved(versionId, m);
        },
        [this, versionId](const QString&) { emit versionFileResolved(versionId, QVariantMap()); });
}

// ============================================================
// URL builder
// ============================================================

// 统一 JSON 拉取入口（2026-08-07 整合）：司南优先（缓存/重试/并发控制），未注入回退 HttpClient
void ModManager::fetchViaSinan(const QString& url, bool cacheable,
                               std::function<void(int, const QByteArray&)> done,
                               std::function<void(const QString&)> fail)
{
    const QString kMirror = QStringLiteral("https://mod.mcimirror.top/modrinth/v2");
    const QString kOfficial = QStringLiteral("https://api.modrinth.com/v2");

    // 司南镜像缺数据（如 xaerolib 版本端点 404）→ 降级官方 api.modrinth.com 重试一次（2026-08-23）
    auto onFail = [this, url, kMirror, kOfficial, cacheable, done, fail](const QString& err) {
        if (url.startsWith(kMirror)) {
            const QString official = QString(url).replace(kMirror, kOfficial);
            qCInfo(logApp) << QStringLiteral("司南镜像失败，降级官方: %1 (%2)").arg(url.left(80), err.left(60));
            if (m_fetchEngine) m_fetchEngine->getJson(official, cacheable, done, fail);
            else HttpClient::instance().get(official, done, fail);
        } else if (fail) {
            fail(err);
        }
    };

    if (m_fetchEngine) {
        m_fetchEngine->getJson(url, cacheable, done, onFail);
    } else {
        HttpClient::instance().get(url, done, onFail);
    }
}

QString ModManager::buildSearchUrl(
    const QString& query, const QStringList& categories,
    const QStringList& gameVersions, const QStringList& loaders,
    int offset, int limit, const QString& sort) const
{
    QUrl url(MODRINTH_API + "/search");
    QUrlQuery params;

    params.addQueryItem(QStringLiteral("offset"), QString::number(offset));
    params.addQueryItem(QStringLiteral("limit"),  QString::number(limit));
    params.addQueryItem(QStringLiteral("index"),  sort);

    if (!query.isEmpty()) {
        params.addQueryItem(QStringLiteral("query"), query);
    }

    // Build facets JSON as array of string arrays (Modrinth v2 API format)
    QJsonArray facets;

    if (!categories.isEmpty()) {
        QJsonArray catFacet;
        for (const QString& cat : categories) {
            catFacet.append(QStringLiteral("categories:") + cat);
        }
        facets.append(catFacet);
    }

    if (!gameVersions.isEmpty()) {
        QJsonArray verFacet;
        for (const QString& ver : gameVersions) {
            verFacet.append(QStringLiteral("versions:") + ver);
        }
        facets.append(verFacet);
    }

    if (!loaders.isEmpty()) {
        QJsonArray loaderFacet;
        for (const QString& l : loaders) {
            // Modrinth encodes loaders as categories in facets
            loaderFacet.append(QStringLiteral("categories:") + l);
        }
        facets.append(loaderFacet);
    }

    if (!facets.isEmpty()) {
        QJsonDocument facetDoc(facets);
        params.addQueryItem(QStringLiteral("facets"),
            QString::fromUtf8(facetDoc.toJson(QJsonDocument::Compact)));
    }

    url.setQuery(params);
    return url.toString();
}

// ============================================================
// Response parsers
// ============================================================

QJsonArray ModManager::parseSearchResponse(const QByteArray& data, int& outTotalHits)
{
    QJsonDocument doc = QJsonDocument::fromJson(data);
    QJsonObject root = doc.object();

    outTotalHits = root.value(QStringLiteral("total_hits")).toInt();

    const QJsonArray hits = root.value(QStringLiteral("hits")).toArray();
    QJsonArray results;

    for (const QJsonValue& hitVal : hits) {
        QJsonObject hit = hitVal.toObject();
        QJsonObject mod;

        mod[QStringLiteral("slug")]          = hit.value(QStringLiteral("slug"));
        mod[QStringLiteral("title")]         = hit.value(QStringLiteral("title"));
        mod[QStringLiteral("description")]   = hit.value(QStringLiteral("description"));
        mod[QStringLiteral("iconUrl")]       = hit.value(QStringLiteral("icon_url"));
        mod[QStringLiteral("author")]        = hit.value(QStringLiteral("author"));
        mod[QStringLiteral("downloads")]     = hit.value(QStringLiteral("downloads"));
        mod[QStringLiteral("updated")]       = hit.value(QStringLiteral("date_modified"));
        mod[QStringLiteral("gameVersions")]  = hit.value(QStringLiteral("versions"));
        // Modrinth uses "categories" for loaders in search results
        mod[QStringLiteral("loaders")]       = hit.value(QStringLiteral("categories"));
        mod[QStringLiteral("latestVersion")] = hit.value(QStringLiteral("latest_version"));

        // Split categories into 3 dimensions: resolution, feature, category
        const QJsonArray categoriesArray = hit.value(QStringLiteral("categories")).toArray();
        QStringList resList, featList, catList;
        for (const QJsonValue& cv : categoriesArray) {
            QString c = cv.toString().toLower();
            // Resolution: "16x", "32x", "8x-", "512x+", etc.
            // Modrinth uses "8x-" (≤8x) and "512x+" (≥512x) — strip suffix for classification
            QString cStripped = c;
            if (cStripped.endsWith(QLatin1String("-")) || cStripped.endsWith(QLatin1String("+")))
                cStripped.chop(1);
            if (cStripped.endsWith(QLatin1String("x")) && cStripped.length() <= 5) {
                bool ok = false;
                cStripped.chopped(1).toInt(&ok);
                if (ok) {
                    resList.append(cStripped);  // store "8x" not "8x-"
                    continue;
                }
            }
            // Feature: known Modrinth feature tags
            if (c == QLatin1String("audio") || c == QLatin1String("blocks") ||
                c == QLatin1String("core-shaders") || c == QLatin1String("core_shaders") ||
                c == QLatin1String("entities") || c == QLatin1String("environment") ||
                c == QLatin1String("equipment") || c == QLatin1String("fonts") ||
                c == QLatin1String("gui") || c == QLatin1String("items") ||
                c == QLatin1String("locale") || c == QLatin1String("models") ||
                c == QLatin1String("minecraft")) {
                featList.append(c);
                continue;
            }
            // Everything else → category
            catList.append(c);
        }
        mod[QStringLiteral("resolutions")] = QJsonArray::fromStringList(resList);
        mod[QStringLiteral("features")]    = QJsonArray::fromStringList(featList);
        mod[QStringLiteral("categories")]  = QJsonArray::fromStringList(catList);

        results.append(mod);
    }

    return results;
}

QJsonArray ModManager::parseVersionsResponse(const QByteArray& data)
{
    QJsonDocument doc = QJsonDocument::fromJson(data);
    QJsonArray versions = doc.array();
    QJsonArray files;

    for (const QJsonValue& verVal : versions) {
        QJsonObject ver = verVal.toObject();
        QString verName   = ver.value(QStringLiteral("name")).toString();
        QString verNumber = ver.value(QStringLiteral("version_number")).toString();

        const QJsonArray verFiles = ver.value(QStringLiteral("files")).toArray();
        QJsonArray gameVersions   = ver.value(QStringLiteral("game_versions")).toArray();
        QJsonArray loaders        = ver.value(QStringLiteral("loaders")).toArray();

        for (const QJsonValue& fv : verFiles) {
            QJsonObject f = fv.toObject();
            QJsonObject hashes = f.value(QStringLiteral("hashes")).toObject();

            QJsonObject file;
            file[QStringLiteral("name")]  = verName + QStringLiteral(" (") + verNumber + QStringLiteral(")");
            file[QStringLiteral("url")]   = f.value(QStringLiteral("url"));
            file[QStringLiteral("filename")] = f.value(QStringLiteral("filename"));
            file[QStringLiteral("size")]  = f.value(QStringLiteral("size"));
            file[QStringLiteral("sha1")]  = hashes.value(QStringLiteral("sha1"));
            file[QStringLiteral("gameVersions")] = gameVersions;
            file[QStringLiteral("loaders")]      = loaders;
            file[QStringLiteral("isPrimary")]    = f.value(QStringLiteral("primary"));
            file[QStringLiteral("versionNumber")] = verNumber;  // "1.21.11"

            files.append(file);
        }
    }

    return files;
}

// ============================================================
// getModDependencies() — fetch required + optional deps
// ============================================================

void ModManager::getModDependencies(const QString& slug, const QString& gameVersion)
{
    if (slug.isEmpty()) return;

    qCInfo(logApp) << QStringLiteral("查询依赖 slug=%1").arg(slug);
    emit logMessage(tr("[MODRINTH] 正在查询 %1 的前置模组...").arg(slug));

    QUrl url(MODRINTH_API + "/project/" + slug + "/version");
    if (!gameVersion.isEmpty()) {
        QUrlQuery params;
        QJsonArray gvFilter;
        gvFilter.append(gameVersion);
        params.addQueryItem(QStringLiteral("game_versions"),
            QString::fromUtf8(QJsonDocument(gvFilter).toJson(QJsonDocument::Compact)));
        url.setQuery(params);
    }

    fetchViaSinan(url.toString(), true,
        [this, slug](int status, const QByteArray& body) {
            if (status != 200) {
                emit logMessage(tr("[MODRINTH] 获取 %1 版本失败: HTTP %2").arg(slug).arg(status));
                emit dependenciesResolved(slug, QJsonArray());
                return;
            }

            QJsonDocument doc = QJsonDocument::fromJson(body);
            QJsonArray versions = doc.array();

            // Collect all required/optional dependencies (deduplicated by project_id)
            QMap<QString, QPair<QString, QString>> depMap;  // projectId → (type, versionId)
            for (const QJsonValue& vv : versions) {
                QJsonObject ver = vv.toObject();
                QJsonArray deps = ver.value(QStringLiteral("dependencies")).toArray();
                for (const QJsonValue& dv : deps) {
                    QJsonObject dep = dv.toObject();
                    QString depType = dep.value(QStringLiteral("dependency_type")).toString();
                    if (depType != QStringLiteral("required") && depType != QStringLiteral("optional"))
                        continue;
                    QString pid = dep.value(QStringLiteral("project_id")).toString();
                    if (pid.isEmpty()) continue;
                    // required 优先（2026-12-03）：旧实现是「先到先得」，遍历项目全部版本时
                    // 先撞上的那个版本如果把它标成 optional，后面的 required 就进不来了，
                    // 前端于是默认不勾选这个必需前置。
                    if (!depMap.contains(pid)) {
                        QString vid = dep.value(QStringLiteral("version_id")).toString();
                        depMap[pid] = {depType, vid};
                    } else if (depType == QStringLiteral("required")
                               && depMap.value(pid).first != QStringLiteral("required")) {
                        depMap[pid].first = depType;
                    }
                }
            }

            if (depMap.isEmpty()) {
                emit logMessage(tr("[MODRINTH] %1 无前置/可选依赖").arg(slug));
                emit dependenciesResolved(slug, QJsonArray());
                return;
            }

            // Batch resolve project IDs to slugs + titles
            QUrl projUrl(MODRINTH_API + "/projects");
            QUrlQuery pq;
            QStringList ids = depMap.keys();
            pq.addQueryItem(QStringLiteral("ids"),
                QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(ids)).toJson(QJsonDocument::Compact)));
            projUrl.setQuery(pq);

            fetchViaSinan(projUrl.toString(), true,
                [this, slug, depMap](int pStatus, const QByteArray& pBody) {
                    QJsonArray result;

                    if (pStatus == 200) {
                        QJsonDocument pDoc = QJsonDocument::fromJson(pBody);
                        QJsonArray projects = pDoc.array();

                        // Build id→project info map
                        QMap<QString, QJsonObject> projMap;
                        for (const QJsonValue& pv : projects) {
                            QJsonObject proj = pv.toObject();
                            QString pid = proj.value(QStringLiteral("id")).toString();
                            QJsonObject info;
                            info[QStringLiteral("slug")] = proj.value(QStringLiteral("slug"));
                            info[QStringLiteral("title")] = proj.value(QStringLiteral("title"));
                            info[QStringLiteral("icon_url")] = proj.value(QStringLiteral("icon_url"));
                            info[QStringLiteral("description")] = proj.value(QStringLiteral("description"));
                            projMap[pid] = info;
                        }

                        for (auto it = depMap.begin(); it != depMap.end(); ++it) {
                            QJsonObject depObj;
                            depObj[QStringLiteral("project_id")] = it.key();
                            depObj[QStringLiteral("dependency_type")] = it.value().first;
                            // 前置对应到具体文件版本：前端要靠它去取 url/filename/size/sha1
                            depObj[QStringLiteral("version_id")] = it.value().second;

                            auto resolved = projMap.value(it.key());
                            depObj[QStringLiteral("slug")] = resolved.value(QStringLiteral("slug"));
                            depObj[QStringLiteral("title")] = resolved.value(QStringLiteral("title")).toString().isEmpty() ? it.key() : resolved.value(QStringLiteral("title")).toString();
                            depObj[QStringLiteral("icon_url")] = resolved.value(QStringLiteral("icon_url"));
                            depObj[QStringLiteral("description")] = resolved.value(QStringLiteral("description"));

                            result.append(depObj);
                        }

                        // 必须前置在前、可选前置在后（2026-08-07 修复）
                        // QJsonArray::iterator 的 QJsonValueRef 代理不支持 std::swap → 先转 vector 再排序
                        std::vector<QJsonObject> vec;
                        vec.reserve(result.size());
                        for (const QJsonValue& v : result) vec.push_back(v.toObject());
                        std::stable_sort(vec.begin(), vec.end(),
                            [](const QJsonObject& a, const QJsonObject& b) {
                                const QString ta = a.value(QStringLiteral("dependency_type")).toString();
                                const QString tb = b.value(QStringLiteral("dependency_type")).toString();
                                if (ta == tb) return false;
                                return ta == QStringLiteral("required");
                            });
                        result = QJsonArray();
                        for (const QJsonObject& o : vec) result.append(o);
                    } else {
                        // Fallback: emit with just project IDs
                        for (auto it = depMap.begin(); it != depMap.end(); ++it) {
                            QJsonObject depObj;
                            depObj[QStringLiteral("project_id")] = it.key();
                            depObj[QStringLiteral("dependency_type")] = it.value().first;
                            depObj[QStringLiteral("version_id")] = it.value().second;
                            depObj[QStringLiteral("title")] = it.key();  // fallback to ID
                            result.append(depObj);
                        }
                    }

                    emit logMessage(tr("[MODRINTH] %1 的前置模组: %2 个").arg(slug).arg(result.size()));
                    qCInfo(logApp) << QStringLiteral("依赖查询完成 个数=%1").arg(result.size());
                    emit dependenciesResolved(slug, result);
                },
                [this, slug](const QString& err) {
                    emit logMessage(tr("[MODRINTH] 批量解析项目失败: %1").arg(err));
                    emit dependenciesResolved(slug, QJsonArray());
                }
            );
        },
        [this, slug](const QString& err) {
            emit logMessage(tr("[MODRINTH] 获取 %1 版本列表失败: %2").arg(slug).arg(err));
            emit dependenciesResolved(slug, QJsonArray());
        }
    );
}

// ============================================================
// Utility
// ============================================================

QString ModManager::formatFileSize(qint64 bytes)
{
    if (bytes < 1024)
        return QString::number(bytes) + QStringLiteral(" B");
    if (bytes < 1024 * 1024)
        return QString::number(bytes / 1024.0, 'f', 1) + QStringLiteral(" KB");
    if (bytes < 1024LL * 1024 * 1024)
        return QString::number(bytes / (1024.0 * 1024.0), 'f', 1) + QStringLiteral(" MB");
    return QString::number(bytes / (1024.0 * 1024.0 * 1024.0), 'f', 2) + QStringLiteral(" GB");
}

// ============================================================
// Static data — Popular Mods
// ============================================================

QMap<QString, QJsonObject> ModManager::getPopularMods(const QString& loader)
{
    static bool init = false;
    static QMap<QString, QMap<QString, QJsonObject>> allMods;

    if (!init) {
        init = true;

        // Fabric
        QMap<QString, QJsonObject> fabric;
        auto addFabric = [&](const QString& slug, const QString& title,
                             const QString& desc, const QString& icon,
                             const QString& category) {
            QJsonObject o;
            o[QStringLiteral("title")]    = title;
            o[QStringLiteral("desc")]     = desc;
            o[QStringLiteral("icon")]     = icon;
            o[QStringLiteral("category")] = category;
            fabric[slug] = o;
        };
        addFabric(QStringLiteral("sodium"),              QStringLiteral("Sodium"),              tr("极致性能优化，FPS提升巨大"),           QStringLiteral("[优化]"), QStringLiteral("optimization"));
        addFabric(QStringLiteral("iris"),                 QStringLiteral("Iris Shaders"),        tr("光影加载器，Fabric首选"),              QStringLiteral("[光影]"), QStringLiteral("shader"));
        addFabric(QStringLiteral("lithium"),              QStringLiteral("Lithium"),             tr("服务端性能优化，无兼容性问题"),         QStringLiteral("[加速]"), QStringLiteral("optimization"));
        addFabric(QStringLiteral("phosphor"),             QStringLiteral("Phosphor"),            tr("光照引擎优化（已替代为Starlight）"),    QStringLiteral("[光照]"), QStringLiteral("optimization"));
        addFabric(QStringLiteral("starlight"),            QStringLiteral("Starlight"),           tr("新一代光照引擎，性能飞升"),            QStringLiteral("[优质]"), QStringLiteral("optimization"));
        addFabric(QStringLiteral("ferritecore"),          QStringLiteral("FerriteCore"),         tr("大幅降低内存占用"),                     QStringLiteral("[内存]"), QStringLiteral("optimization"));
        addFabric(QStringLiteral("modmenu"),              QStringLiteral("Mod Menu"),            tr("Fabric必备，Mod列表查看"),             QStringLiteral("[列表]"), QStringLiteral("utility"));
        addFabric(QStringLiteral("cloth-config"),         QStringLiteral("Cloth Config"),        tr("配置API，很多Mod依赖它"),              QStringLiteral("[配置]"), QStringLiteral("library"));
        addFabric(QStringLiteral("sodium-extra"),         QStringLiteral("Sodium Extra"),        tr("Sodium功能扩展"),                      QStringLiteral("[工具]"), QStringLiteral("optimization"));
        addFabric(QStringLiteral("reeses-sodium-options"),QStringLiteral("Reese's Sodium Options"), tr("Sodium选项增强"),                QStringLiteral("[调节]"), QStringLiteral("optimization"));
        addFabric(QStringLiteral("continuity"),           QStringLiteral("Continuity"),          tr("连接纹理（类似OptiFine的玻璃效果）"),  QStringLiteral("[纹理]"), QStringLiteral("decoration"));
        addFabric(QStringLiteral("lambda"),               QStringLiteral("LambdaBetterGrass"),   tr("更好的草地渲染"),                      QStringLiteral("[自然]"), QStringLiteral("decoration"));
        addFabric(QStringLiteral("entityculling"),        QStringLiteral("Entity Culling"),      tr("实体渲染优化"),                        QStringLiteral("[视觉]"), QStringLiteral("optimization"));
        addFabric(QStringLiteral("indium"),               QStringLiteral("Indium"),              tr("Sodium + Fabric渲染API兼容"),          QStringLiteral("[兼容]"), QStringLiteral("library"));
        addFabric(QStringLiteral("fabric-api"),           QStringLiteral("Fabric API"),          tr("Fabric核心API，必装"),                 QStringLiteral("[核心]"), QStringLiteral("library"));
        addFabric(QStringLiteral("lambdynamiclights"),    QStringLiteral("LambDynamicLights"),   tr("动态光源（手持火把发光）"),           QStringLiteral("[热能]"), QStringLiteral("decoration"));
        addFabric(QStringLiteral("zoomify"),              QStringLiteral("Zoomify"),             tr("缩放Mod（类似OptiFine的C键）"),       QStringLiteral("[缩放]"), QStringLiteral("utility"));
        addFabric(QStringLiteral("detail-armor-bar"),     QStringLiteral("Detail Armor Bar"),    tr("详细盔甲耐久显示"),                    QStringLiteral("[防御]"), QStringLiteral("utility"));
        addFabric(QStringLiteral("xaeros-minimap"),       QStringLiteral("Xaero's Minimap"),     tr("小地图Mod"),                           QStringLiteral("[地图]"), QStringLiteral("utility"));
        addFabric(QStringLiteral("journeymap"),           QStringLiteral("JourneyMap"),          tr("实时地图Mod"),                         QStringLiteral("[地图]"), QStringLiteral("utility"));

        // Forge
        QMap<QString, QJsonObject> forge;
        auto addForge = [&](const QString& slug, const QString& title,
                            const QString& desc, const QString& icon,
                            const QString& category) {
            QJsonObject o;
            o[QStringLiteral("title")]    = title;
            o[QStringLiteral("desc")]     = desc;
            o[QStringLiteral("icon")]     = icon;
            o[QStringLiteral("category")] = category;
            forge[slug] = o;
        };
        addForge(QStringLiteral("jei"),                   QStringLiteral("JEI"),                 tr("物品配方查看器，必备"),               QStringLiteral("[手册]"), QStringLiteral("utility"));
        addForge(QStringLiteral("optifine"),              QStringLiteral("OptiFine"),            tr("经典优化+光影Mod"),                    QStringLiteral("[优化]"), QStringLiteral("optimization"));
        addForge(QStringLiteral("create"),                QStringLiteral("Create"),              tr("机械动力模组，工业化"),                QStringLiteral("[配置]"), QStringLiteral("technology"));
        addForge(QStringLiteral("botania"),               QStringLiteral("Botania"),             tr("植物魔法，自然魔法"),                  QStringLiteral("[植物]"), QStringLiteral("magic"));
        addForge(QStringLiteral("tinkers-construct"),     QStringLiteral("Tinkers' Construct"),  tr("匠魂，自定义工具"),                    QStringLiteral("[工具]"), QStringLiteral("equipment"));
        addForge(QStringLiteral("iron-chests"),           QStringLiteral("Iron Chests"),         tr("更多箱子类型"),                        QStringLiteral("[存储]"), QStringLiteral("storage"));
        addForge(QStringLiteral("applied-energistics-2"), QStringLiteral("Applied Energistics 2"),tr("AE2，数字化存储"),                  QStringLiteral("[存储]"), QStringLiteral("storage"));
        addForge(QStringLiteral("thermal-expansion"),     QStringLiteral("Thermal Expansion"),   tr("热能扩展，科技模组"),                  QStringLiteral("[热能]"), QStringLiteral("technology"));
        addForge(QStringLiteral("mekanism"),              QStringLiteral("Mekanism"),            tr("通用机械，高科技工业"),                QStringLiteral("[科技]"), QStringLiteral("technology"));
        addForge(QStringLiteral("biomes-o-plenty"),       QStringLiteral("Biomes O' Plenty"),    tr("超多生物群系"),                        QStringLiteral("[森林]"), QStringLiteral("world-generation"));
        addForge(QStringLiteral("twilight-forest"),       QStringLiteral("Twilight Forest"),     tr("暮色森林，经典冒险"),                  QStringLiteral("[森林]"), QStringLiteral("adventure"));
        addForge(QStringLiteral("pams-harvestcraft"),     QStringLiteral("Pam's HarvestCraft"),  tr("更多农作物和食物"),                    QStringLiteral("[作物]"), QStringLiteral("food"));
        addForge(QStringLiteral("quark"),                 QStringLiteral("Quark"),               tr("夸克，小而美的功能合集"),              QStringLiteral("[组件]"), QStringLiteral("utility"));
        addForge(QStringLiteral("chisel"),                QStringLiteral("Chisel"),              tr("凿子，建筑方块变体"),                  QStringLiteral("[建筑]"), QStringLiteral("decoration"));
        addForge(QStringLiteral("waystones"),             QStringLiteral("Waystones"),           tr("传送石碑"),                            QStringLiteral("[建筑]"), QStringLiteral("utility"));
        addForge(QStringLiteral("gravestone"),            QStringLiteral("GraveStone Mod"),      tr("死亡不掉落，墓碑留存"),                QStringLiteral("[功能]"), QStringLiteral("utility"));
        addForge(QStringLiteral("jade"),                  QStringLiteral("Jade"),                tr("方块/实体信息显示"),                   QStringLiteral("[信息]"), QStringLiteral("utility"));
        addForge(QStringLiteral("the-one-probe"),         QStringLiteral("The One Probe"),       tr("信息探头，查看方块详情"),              QStringLiteral("[探索]"), QStringLiteral("utility"));
        addForge(QStringLiteral("curios"),                QStringLiteral("Curios API"),          tr("饰品API，多模组依赖"),                 QStringLiteral("[饰品]"), QStringLiteral("library"));
        addForge(QStringLiteral("patchouli"),             QStringLiteral("Patchouli"),           tr("模组说明书API"),                       QStringLiteral("[书籍]"), QStringLiteral("library"));

        allMods[QStringLiteral("fabric")] = fabric;
        allMods[QStringLiteral("forge")]  = forge;
    }

    return allMods.value(loader);
}

// ============================================================
// Static data — Shader Packs
// ============================================================

QMap<QString, QJsonObject> ModManager::getShaderList()
{
    static QMap<QString, QJsonObject> shaders;

    if (shaders.isEmpty()) {
        auto add = [&](const QString& slug, const QString& title,
                       const QString& desc, const QString& icon) {
            QJsonObject o;
            o[QStringLiteral("title")] = title;
            o[QStringLiteral("desc")]  = desc;
            o[QStringLiteral("icon")]  = icon;
            shaders[slug] = o;
        };

        add(QStringLiteral("bsl"),                     QStringLiteral("BSL Shaders"),                tr("经典全能光影，性能画质平衡"),         QStringLiteral("[光影]"));
        add(QStringLiteral("complementary"),            QStringLiteral("Complementary Shaders"),       tr("BSL魔改，画面更精美"),                QStringLiteral("[色彩]"));
        add(QStringLiteral("complementary-reimagined"), QStringLiteral("Complementary Reimagined"),    tr("互补重制版，极致画面"),                QStringLiteral("[图像]"));
        add(QStringLiteral("sildurs-vibrant"),          QStringLiteral("Sildur's Vibrant Shaders"),   tr("色彩鲜艳，光影柔和"),                 QStringLiteral("[色彩]"));
        add(QStringLiteral("sildurs-enhanced-default"), QStringLiteral("Sildur's Enhanced Default"),  tr("轻量级，低配机可选"),                 QStringLiteral("[光照]"));
        add(QStringLiteral("seus"),                    QStringLiteral("SEUS"),                        tr("经典光追级光影"),                      QStringLiteral("[日照]"));
        add(QStringLiteral("seus-ptgi"),               QStringLiteral("SEUS PTGI"),                   tr("路径追踪光影，画质巅峰"),              QStringLiteral("[优质]"));
        add(QStringLiteral("solas"),                   QStringLiteral("Solas Shader"),                tr("纳斯达克同款 (Derivative)"),           QStringLiteral("[晨昏]"));
        add(QStringLiteral("rethinking-voxels"),       QStringLiteral("Rethinking Voxels"),           tr("体素光照，原生风格"),                  QStringLiteral("[光照]"));
        add(QStringLiteral("photon"),                  QStringLiteral("Photon Shader"),               tr("新锐光影，画面梦幻"),                  QStringLiteral("[特效]"));
        add(QStringLiteral("astra"),                   QStringLiteral("AstraLex Shaders"),            tr("BSL分支，特效丰富"),                  QStringLiteral("[星空]"));
        add(QStringLiteral("chocapic13"),              QStringLiteral("Chocapic13's Shaders"),        tr("老牌光影，多配置档"),                  QStringLiteral("[山景]"));
        add(QStringLiteral("makeup-ultra-fast"),       QStringLiteral("MakeUp Ultra Fast"),           tr("超轻量，低配福利"),                    QStringLiteral("[优化]"));
        add(QStringLiteral("vanilla-plus"),            QStringLiteral("Vanilla Plus"),                tr("原版风格增强"),                        QStringLiteral("[自然]"));
        add(QStringLiteral("bliss"),                   QStringLiteral("Bliss Shader"),                tr("自然写实风格"),                        QStringLiteral("[风景]"));
    }

    return shaders;
}

// ============================================================
// Static data — Categories (English → 中文)
// ============================================================

} // namespace ShadowLauncher
