// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QHash>
#include <QList>
#include <QPair>
#include <functional>

namespace ShadowLauncher {

class ModManager;
class ResourceFetchEngine;
class CfApi;

class ResourceBackend : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool downloading READ isDownloading NOTIFY downloadStateChanged)
    Q_PROPERTY(int dlProgress READ dlProgress NOTIFY downloadProgressChanged)
    Q_PROPERTY(int dlTotal READ dlTotal NOTIFY downloadProgressChanged)
    Q_PROPERTY(int dlSpeed READ dlSpeed NOTIFY downloadProgressChanged)
    Q_PROPERTY(QString dlFile READ dlFile NOTIFY downloadProgressChanged)

public:
    explicit ResourceBackend(QObject* parent = nullptr);
    ~ResourceBackend() override;

    /// 注入共享资源拉取引擎（由 ShadowBackend 创建后传入，搜索走引擎缓存/并发）
    void setFetchEngine(ResourceFetchEngine* e);

    // ── CurseForge 详情页版本（复用 modVersionsPartial 等信号，QML 零改动）──
    Q_INVOKABLE void fetchModVersionsCf(const QString& modId, const QString& gameVersion = {}, const QString& loader = {});
    /// CF 详情页：取「该模组支持的全部游戏版本 + 加载器」（来自 latestFilesIndexes）。
    /// 详情页用它建完整下拉框，再按选中版本按需拉文件 —— 避免为拿全版本而把几千个文件全下。
    Q_INVOKABLE void fetchCfVersionFacets(const QString& modId);
    Q_INVOKABLE void fetchShaderVersionsCf(const QString& modId, const QString& gameVersion = {}, const QString& loader = {});
    Q_INVOKABLE void fetchResourcepackVersionsCf(const QString& modId, const QString& gameVersion = {}, const QString& loader = {});
    /// CF 分类静态表（QML 叠加下拉用）：classId 6/12/6552/4471
    Q_INVOKABLE QVariantList cfCategories(int classId) const;

    ModManager* modManager() const { return m_modMgr; }

    bool isDownloading() const { return m_downloading; }
    int dlProgress() const { return m_dlProgress; }
    int dlTotal() const { return m_dlTotal; }
    int dlSpeed() const { return m_dlSpeed; }
    QString dlFile() const { return m_dlFile; }

    // Slots
    Q_INVOKABLE QVariantList getPopularMods(const QString& loader);
    Q_INVOKABLE QVariantList getShaderList();
    Q_INVOKABLE void searchMods(const QString& query, const QString& loader = {});
    Q_INVOKABLE void searchModsEx(const QString& query, const QString& loader,
        const QString& category, const QStringList& gameVersions,
        const QString& environment, const QString& license,
        int offset, int limit, const QString& source = {});
    Q_INVOKABLE QVariantMap getModCategories();
    Q_INVOKABLE void searchShadersEx(const QString& query, const QStringList& gameVersions,
        const QStringList& categories, const QStringList& performance,
        const QStringList& loader, int offset, int limit, const QString& source = {});
    Q_INVOKABLE void downloadMod(const QString& slug, const QString& gameVersion, const QString& minecraftDir = QString());
    Q_INVOKABLE void downloadShader(const QString& slug, const QString& gameVersion, const QString& minecraftDir = QString());
    Q_INVOKABLE void searchResourcepacks(const QString& query, const QString& gameVersion = {}, int offset = 0, const QStringList& categories = {}, const QString& source = {});
    /// 整合包双源搜索（Modrinth project_type:modpack + CF classId=4471，池子架构）
    Q_INVOKABLE void searchModpacksEx(const QString& query, const QString& loader,
        const QString& category, const QStringList& gameVersions,
        int offset, int limit, const QString& source = {});
    /// 数据包双源搜索（Modrinth project_type:datapack + CF classId=6945，池子架构）
    /// sort: ""=下载量, "updated"=更新时间, "name"=名称（Modrinth index / CF sortField 映射）
    Q_INVOKABLE void searchDatapacksEx(const QString& query, const QString& category,
        const QStringList& gameVersions, const QString& sort,
        int offset, int limit, const QString& source = {});
    /// 整合包详情版本列表（Modrinth slug → fetchModVersions；CF 数字 id → fetchModVersionsCf）
    /// 复用 modVersionsPartial 信号回传，QML 与 Mod 详情页同构
    Q_INVOKABLE void fetchModpackVersions(const QString& slug, const QString& gameVersion = {}, const QString& loader = {});
    // 翻页预取（只预热缓存，不产生聚合信号，与真实搜索物理隔离）
    Q_INVOKABLE void prefetchModsEx(const QString& query, const QString& loader,
        const QString& category, const QStringList& gameVersions,
        int offset, int limit, const QString& source = {});
    Q_INVOKABLE void prefetchShadersEx(const QString& query, const QStringList& gameVersions,
        const QStringList& categories, int offset, int limit, const QString& source = {});
    Q_INVOKABLE void prefetchResourcepacks(const QString& query, const QString& gameVersion,
        const QStringList& categories, int offset, int limit, const QString& source = {});
    /// 整合包翻页预取（只预热司南缓存 + 图标，不产生聚合信号）
    Q_INVOKABLE void prefetchModpacks(const QString& query, const QString& loader,
        const QString& category, const QStringList& gameVersions,
        int offset, int limit, const QString& source = {});
    /// 数据包翻页预取（同构）
    Q_INVOKABLE void prefetchDatapacks(const QString& query, const QString& category,
        const QStringList& gameVersions, const QString& sort,
        int offset, int limit, const QString& source = {});
    Q_INVOKABLE void downloadResourcepack(const QString& slug, const QString& gameVersion, const QString& minecraftDir = QString());
    Q_INVOKABLE void fetchResourcepackVersions(const QStringList& slugs);
    Q_INVOKABLE void fetchModVersions(const QStringList& slugs);
    Q_INVOKABLE void fetchShaderVersions(const QStringList& slugs);
    Q_INVOKABLE void cancelDownload();

    // Mod file download (user-chosen path)
    Q_INVOKABLE int downloadModFile(const QString& url, const QString& savePath, const QString& displayName,
                                    qint64 expectedSize, const QString& sha1, qint64 receivedOffset = 0, int resumeId = -1, const QString& iconUrl = {});
    Q_INVOKABLE void cancelModFileDownload(int downloadId);
    Q_INVOKABLE void pauseModFileDownload(int downloadId);
    Q_INVOKABLE void resumeModFileDownload(int downloadId);
    Q_INVOKABLE void retryModFileDownload(int downloadId);
    /// 2026-08-15：版本级前置依赖（详情页悬停 tooltip）
    Q_INVOKABLE void fetchVersionDependencies(const QString& slug, const QString& versionId,
                                              const QString& targetGameVersion = QString(),
                                              const QString& targetLoader = QString());
    /// 按 versionId 取该版本主文件（一键安装前置）
    Q_INVOKABLE void fetchVersionFile(const QString& versionId);
    /// 落盘前目标文件查重（2026-12-03）：""/"same"/"conflict"/"unverified"
    Q_INVOKABLE QString checkModFileTarget(const QString& dirPath, const QString& filename,
                                           qint64 expectedSize = 0,
                                           const QString& sha1 = QString()) const;
    /// 汉化：英文名 → 中文名（查汉化表；无中文或与英文相同则返回空串，供 QML 用）
    Q_INVOKABLE QString resolveModZh(const QString& title) const;

    /// 2026-11-06：池子运行时状态（诊断 + 分页 hasMore 判定）。
    /// kind: mod | shader | resourcepack | modpack | datapack
    /// 返回 { pool, page, limit, shown, pending, mrMore, cfMore, mrOffset, cfOffset, hasMore, dup, sortedDesc }
    /// hasMore = 池里还有下一页 或 任一源仍有未拉完的数据 —— 旧 QML 用
    /// pool.length > (page+1)*limit 判断，池刚好等于 need 时会误判"没有更多"，翻页按钮被禁死。
    Q_INVOKABLE QVariantMap resourcePoolState(const QString& kind) const;
    // 下一次搜索重新请求当前分类，保留其它分类的结果池。
    Q_INVOKABLE void invalidateResourceSearch(const QString& kind);

    /// 详情页「转到 XX / 复制链接」统一链接解析（2026-08-23）。
    /// kind: mod | resourcepack | shader | modpack | datapack
    /// 纯数字 slug 视为 CurseForge id，否则视为 Modrinth slug。
    /// 返回 { mrUrl, cfUrl, mcmodUrl } —— 空串表示该信源不可用；
    /// mcmodUrl 命中 class-id 索引返回 class 页直达，否则回退 mcmod.cn 搜索链接。
    Q_INVOKABLE QVariantMap resolveProjectLinks(const QString& title, const QString& slug, const QString& kind) const;

    /// CF 详情页前置依赖解析：先取 CF 名称/图标，再按名称在 Modrinth 检索映射
    /// （命中 → Modrinth slug/title/icon，点击进 Modrinth 详情；未命中 → 保留 CF 数据）
    Q_INVOKABLE void resolveCfDependencies(const QString& modId, const QVariantList& deps);
    /// CF 详情页直接拉依赖（/mods/{id} latestFiles）：镜像 files 端点 dependencies 恒空，
    /// mod 详情端点的 latestFiles 才带依赖（实测 2026-08-07）→ 拉出后走 resolveCfDependencies 映射
    Q_INVOKABLE void fetchCfDependencies(const QString& modId);

signals:
    void downloadProgressChanged(int completed, int total, const QString& fileName);
    void downloadStateChanged();
    void downloadFinished(const QString& slug, bool success, const QString& filePath);
    void modFileDownloadStarted(int downloadId, const QString& fileName, qint64 fileSize, const QString& displayName, const QString& iconUrl);
    void modFileDownloadProgress(int downloadId, qint64 received, qint64 total, qint64 speed);
    void modFileDownloadFinished(int downloadId, bool success, const QString& filePath, const QString& displayName);
    void modFileDownloadFailed(int downloadId, const QString& errorDetail, const QString& displayName);
    /// 2026-12-03：目标文件已存在，按「不覆盖」跳过（reason 是给用户看的整句说明）
    void modFileDownloadSkipped(int downloadId, const QString& filePath, const QString& reason, const QString& displayName);
    /// 2026-08-15：用户主动取消文件下载（转发自 ModManager）
    void modFileDownloadCancelled(int downloadId, const QString& displayName);
    /// 2026-08-15：版本级前置依赖（悬停 tooltip）
    void versionDependenciesResolved(const QString& versionId, const QVariantList& deps);
    void versionFileResolved(const QString& versionId, const QVariantMap& file);
    /// 整合包搜索完成（池子全量，QML 按页切片）
    void modpackSearchResultsReady(const QVariantList& results);
    /// 数据包搜索完成（池子全量，QML 按页切片）
    void datapackSearchResultsReady(const QVariantList& results);
    /// CF 前置依赖解析完成（QML 回填依赖卡片）
    void cfDependenciesResolved(const QString& modId, const QVariantList& deps);
    void searchResultsReady(const QVariantList& results);  // deprecated — use modSearchResultsReady / shaderSearchResultsReady
    void modSearchResultsReady(const QVariantList& results);
    void shaderSearchResultsReady(const QVariantList& results);
    void resourcepackSearchCompleted(const QVariantList& results, int totalHits);
    void resourcepackSearchFailed(const QString& error);
    /// D11：搜索**失败**（断网 / HTTP 非 2xx / 双源均无有效数据 / 源 25s 无响应）。
    /// kind: mod | shader | resourcepack | modpack | datapack
    /// 与「请求成功但 0 条」严格分开：那种情况只发结果信号（空列表），走「没有结果」态。
    void resourceSearchFailed(const QString& kind, const QString& error);
    /// 详情页**版本列表**拉取失败（与 *VersionsPartial 互斥：失败时不再发空列表）。
    /// 不区分 mod / shader / resourcepack：QML 侧只按 slug 匹配当前页，
    /// 收到就进失败态，避免「加载失败」被画成「这个资源没有版本」。
    void resourceVersionsFailed(const QString& slug, const QString& error);
    /// CF 版本/加载器清单（详情页下拉框用；失败时两个列表都为空，页面按"无版本"处理）
    void cfVersionFacetsReady(const QString& modId, const QStringList& gameVersions,
                              const QStringList& loaders);
    void resourcepackDownloadFinished(const QString& slug, bool success, const QString& filePath);
    void resourcepackVersionsLoaded(const QVariantMap& slugToVersions);
    void resourcepackVersionsPartial(const QString& slug, const QStringList& versions, const QVariantMap& details);
    void resourcepackVersionsProgress(int done, int total);

    void modVersionsLoaded(const QVariantMap& slugToVersions);
    void modVersionsPartial(const QString& slug, const QStringList& versions, const QVariantMap& details);
    void modVersionsProgress(int done, int total);

    void shaderVersionsLoaded(const QVariantMap& slugToVersions);
    void shaderVersionsPartial(const QString& slug, const QStringList& versions, const QVariantMap& details);
    void shaderVersionsProgress(int done, int total);
    void logMessage(const QString& msg);

private slots:
    void onSearchCompleted(const QJsonArray& results, int totalHits);
    void onResourcepackSearchCompleted(const QJsonArray& results, int totalHits);
    void onResourcepackDownloadFinished(const QString& slug, bool success, const QString& filePath);
    void onResourcepackVersionsLoaded(const QVariantMap& slugToVersions);
    void onModVersionsLoaded(const QVariantMap& slugToVersions);
    void onShaderVersionsLoaded(const QVariantMap& slugToVersions);
    void onDownloadProgress(const QString& name, qint64 received, qint64 total);
    void onDownloadFinished(const QString& slug, bool success, const QString& filePath);

    // Mod file download forwarding
    void onModFileDownloadStarted(int downloadId, const QString& fileName, qint64 fileSize, const QString& displayName, const QString& iconUrl);
    void onModFileDownloadProgress(int downloadId, qint64 received, qint64 total, qint64 speed);
    void onModFileDownloadFinished(int downloadId, bool success, const QString& filePath, const QString& displayName);
    void onModFileDownloadFailed(int downloadId, const QString& errorDetail, const QString& displayName);

private:
    enum class SearchKind { Mod, Shader };
    ModManager* m_modMgr = nullptr;
    ResourceFetchEngine* m_fetchEngine = nullptr;
    CfApi* m_cfApi = nullptr;

    // ── Mod 常用名汉化（assets/data/mod_zh.json）：英文名 → 中文名；中文名/别名 → 英文名 ──
    QHash<QString, QString> m_zhByTitle;   // normalize(en) → zh
    QHash<QString, QString> m_enByZh;      // zh 或 alias → en

    // ── MC 百科 class-id 索引（assets/data/mcmod_map.json，tools/gen_mcmod_map.py 生成，仅存 id/en/cf/mr 极简映射）──
    QHash<QString, int> m_mcmodByEn;    // normalize(en) → classId
    QHash<QString, int> m_mcmodByCf;    // lowercase(cf slug) → classId
    QHash<QString, int> m_mcmodByMr;    // lowercase(mr slug) → classId
    QHash<QString, QString> m_cfByEn;   // normalize(en) → lowercase(cf 字母 slug)，供 CF 数字id → 字母 slug 反查
    QList<QPair<QString, int>> m_mcmodEnPairs;  // (normalize(en), classId) 用于保守的包含匹配

    // ── 双源聚合状态（代次号防并发搜索污染）──
    // 2026-11-06：原先五个池子共用 m_searchGen，切 Tab 会作废另一 Tab 在途请求，
    // 而回调在代次不符时直接 return、不归还各自 Pending → 该池 permanently 卡在
    // "Pending > 0"，此后 ensureXxxPool 永远提前返回，列表再也不刷新（重置也救不回来）。
    // 现改为每池独立代次：切 Tab 不再互相作废，重置时同步清零 Pending。
    int m_searchGen = 0;   // 兼容旧聚合路径（Mod 中文聚合搜索复用 m_modGen）
    int m_modGen = 0, m_shaderGen = 0, m_rpGen = 0, m_packGen = 0, m_dpGen = 0;

    // ── 池子架构（对齐 主流启动器）：双源结果累积成池，翻页时从池子续拉 ──
    // 池 = 已拉取双源结果的 去重+加权排序 全量；QML 按页切片显示。
    // 每 Tab 一组：m_xxxPool(合并池) + m_xxxMrAll/m_xxxCfAll(各源已拉原始) + 游标。
    // 搜索 → 重置；翻页 → 池够则直接发，不够则双源续拉(offset=游标)合并。
    QVariantList m_modPool;
    QVariantList m_modMrAll, m_modCfAll;
    int m_modMrOffset = 0, m_modCfOffset = 0;
    int m_modPending = 0;
    bool m_modMrMore = true, m_modCfMore = true;
    bool m_modSearchActive = false;
    int m_modShownCount = 0;   // 已展示条数（冻结区已取消，仅供 resourcePoolState 回报）
    int m_modSearchPage = 0, m_modSearchLimit = 30;
    QString m_modSearchKey;
    QString m_modSearchQuery, m_modSearchLoader, m_modSearchCategory, m_modSearchEnv, m_modSearchLic;
    QString m_modSearchSource;
    QStringList m_modSearchVersions;
    bool m_modSearchCfOnly = false, m_modSearchMrOnly = false;

    QVariantList m_shaderPool;
    QVariantList m_shaderMrAll, m_shaderCfAll;
    int m_shaderMrOffset = 0, m_shaderCfOffset = 0;
    int m_shaderPending = 0;
    bool m_shaderMrMore = true, m_shaderCfMore = true;
    bool m_shaderSearchActive = false;
    int m_shaderShownCount = 0;   // 已展示条数（冻结区已取消）
    int m_shaderSearchPage = 0, m_shaderSearchLimit = 50;
    QString m_shaderSearchKey;
    QString m_shaderSearchQuery, m_shaderSearchSource;
    QStringList m_shaderSearchVersions, m_shaderSearchCats, m_shaderSearchPerf, m_shaderSearchLoader;

    QVariantList m_rpPool;
    QVariantList m_rpMrAll, m_rpCfAll;
    int m_rpMrOffset = 0, m_rpCfOffset = 0;
    int m_rpPending = 0;
    bool m_rpMrMore = true, m_rpCfMore = true;
    bool m_rpSearchActive = false;
    int m_rpShownCount = 0;   // 已展示条数（冻结区已取消）
    int m_rpSearchPage = 0, m_rpSearchLimit = 20;
    QString m_rpSearchKey;
    QString m_rpSearchQuery, m_rpSearchVersion, m_rpSearchSource;
    QStringList m_rpSearchCats;

    // ── 整合包池子（Modrinth project_type:modpack + CF classId=4471）──
    QVariantList m_packPool;
    QVariantList m_packMrAll, m_packCfAll;
    int m_packMrOffset = 0, m_packCfOffset = 0;
    int m_packPending = 0;
    bool m_packMrMore = true, m_packCfMore = true;
    bool m_packSearchActive = false;
    int m_packShownCount = 0;   // 已展示条数（冻结区已取消）
    int m_packSearchPage = 0, m_packSearchLimit = 20;
    QString m_packSearchKey;
    QString m_packSearchQuery, m_packSearchLoader, m_packSearchCategory, m_packSearchSource;
    QStringList m_packSearchVersions;
    bool m_packFallbackUsed = false;
    void ensurePackPool();
    void onPackSourceDone(int gen);
    void emitPackPool();

    // ── 数据包池子（Modrinth project_type:datapack + CF classId=6945）──
    QVariantList m_dpPool;
    QVariantList m_dpMrAll, m_dpCfAll;
    int m_dpMrOffset = 0, m_dpCfOffset = 0;
    int m_dpPending = 0;
    bool m_dpMrMore = true, m_dpCfMore = true;
    bool m_dpSearchActive = false;
    int m_dpShownCount = 0;   // 已展示条数（冻结区已取消）
    int m_dpSearchPage = 0, m_dpSearchLimit = 20;
    QString m_dpSearchKey;
    QString m_dpSearchQuery, m_dpSearchCategory, m_dpSearchSort, m_dpSearchSource;
    QStringList m_dpSearchVersions;
    bool m_dpFallbackUsed = false;
    void ensureDpPool();
    void onDpSourceDone(int gen);
    void emitDpPool();

    // 本代是否已降级过官方（防镜像异常空时重复降级）
    bool m_mrFallbackUsed = false;
    bool m_shaderFallbackUsed = false;
    bool m_rpFallbackUsed = false;
    void tryAggregateMod(int gen);
    void tryAggregateShader(int gen);
    void tryAggregateRp(int gen);
    // 池子架构辅助（对齐 主流启动器 分页思路）
    void ensureModPool(bool cfOnly, bool mrOnly,
        const QString& query, const QString& loader, const QString& category,
        const QStringList& gameVersions, const QString& environment, const QString& license);
    void onModSourceDone(int gen);
    void emitModPool();
    void ensureShaderPool();
    void onShaderSourceDone(int gen);
    void emitShaderPool();
    void ensureRpPool();
    void onRpSourceDone(int gen);
    void emitRpPool();
    // ── D11：搜索失败归因（每池一份，按代次重置）──
    // 只有「本轮 pending 归零、池子仍空、且没有任何源成功应答 2xx」才判失败；
    // 有源成功应答（哪怕 0 条）说明请求是通的 → 那是「没有结果」，不发失败信号。
    enum class FailWhy { Net, Http, BothDead };
    struct SearchFailure {
        QStringList errors;     // 本代各源失败原因（已分类成用户可读文案）
        int sourceOk = 0;       // 本代成功应答 2xx 的源数（含 0 条）
        bool timedOut = false;  // 有源 25s 未返回
        bool reported = false;  // 本代已上报，防渐进 emit 重复发
    };
    SearchFailure m_modFail, m_shaderFail, m_rpFail, m_packFail, m_dpFail;
    void noteFail(SearchFailure& st, const QString& source, FailWhy why,
                  const QString& detail = {}, int httpStatus = 0);
    /// 判定本轮是否失败；返回非空 = 失败（用户可读文案，调用方负责 emit），空 = 不是失败态
    QString takeSearchFailure(const QString& kind, SearchFailure& st, bool poolEmpty, int pending);

    bool m_downloading = false;
    int m_dlProgress = 0;
    int m_dlTotal = 0;
    int m_dlSpeed = 0;
    qint64 m_dlLastBytes = 0;
    qint64 m_dlLastMs = 0;
    QString m_dlFile;
    QString m_minecraftDir;
    SearchKind m_searchKind = SearchKind::Mod;

    // CF 前置依赖解析：按名称在 Modrinth 检索（镜像空→官方降级），命中取 Modrinth 数据
    void searchModrinthForDep(const QString& name, std::function<void(const QVariantMap&)> done);

    // Mod/Shader 搜索结果解析（字段与 QML 端约定一致，两路径共用）
    QVariantList parseSearchResponseItems(const QJsonArray& results) const;

    // 汉化：加载 assets/data/mod_zh.json 并建映射；中文搜索词反推英文名
    void loadModTranslations();
    // MC 百科 class-id 索引：加载 assets/data/mcmod_map.json；并解析出直达 class 页或搜索链接
    void loadMcmodMap();
    QString resolveMcmodUrl(const QString& title, const QString& slug) const;
    QString resolveZhQuery(const QString& query) const;
    // 中文模糊：返回所有 zh/别名 匹配 query 的英文名（精确>前缀>包含，取最短，最多 maxCount 个）
    QStringList resolveZhQueries(const QString& query, int maxCount) const;
    // 中文多候选聚合：多英文名并发搜 Modrinth 后合并去重（一次拉全，不分页续拉）
    void startZhAggregatedModSearch(const QStringList& ens, const QString& origQuery,
        const QString& loader, const QString& category, const QStringList& gameVersions,
        const QString& environment, const QString& license, int page, int limit);
    void finishZhAggregatedModSearch(int gen);
};

} // namespace ShadowLauncher
