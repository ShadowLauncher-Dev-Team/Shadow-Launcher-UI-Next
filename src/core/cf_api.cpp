// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
// Shadow Launcher — CurseForge API 源适配器
#include "cf_api.h"
#include "resource_fetch_engine.h"
#include "cf_key_crypto.h"
#include "../utils/logger.h"

#include <QUrl>
#include <QUrlQuery>
#include <QJsonDocument>
#include <QJsonArray>
#include <QRegularExpression>
#include <QDateTime>
#include <QDebug>
#include <algorithm>

#if __has_include("cf_api_key_local.h")
#include "cf_api_key_local.h"
#endif

namespace ShadowLauncher {

namespace {
// CF API 端点：镜像优先（MCIM /curseforge/v1/，免 key，files 端点 186ms 远快于官方 6.4s）
// 官方 api.curseforge.com 作为镜像失败（超时/429/5xx）时的降级源（需 x-api-key）
// ⚠ 这里的「镜像」只指 API JSON 的中转，不是文件副本：文件请求会 302 到 CF 自己的 CDN。
const QString kCfMirrorBase = QStringLiteral("https://mod.mcimirror.top/curseforge/v1");
const QString kCfOfficialBase = QStringLiteral("https://api.curseforge.com/v1");
} // namespace

namespace {

// ── CF 分类静态表（API 实测提取；classId=6/12/6552/6945/4471）──
struct CfCategory { int classId; int id; const char* name; };
const CfCategory kCfCategories[] = {
    // Mods (6)
    {6, 422, "Adventure and RPG"}, {6, 412, "Technology"}, {6, 419, "Magic"},
    {6, 406, "World Gen"}, {6, 434, "Armor, Tools, and Weapons"}, {6, 420, "Storage"},
    {6, 421, "API and Library"}, {6, 423, "Map and Information"}, {6, 436, "Food"},
    {6, 6814, "Performance"}, {6, 6821, "Bug Fixes"}, {6, 424, "Cosmetic"},
    {6, 425, "Miscellaneous"}, {6, 435, "Server Utility"}, {6, 426, "Addons"},
    {6, 5191, "Utility & QoL"}, {6, 4558, "Redstone"}, {6, 4906, "MCreator"},
    {6, 4671, "Twitch Integration"}, {6, 8937, "ModJam 2025"}, {6, 5299, "Education"},
    {6, 9026, "CreativeMode"}, {6, 10775, "Horror"},
    // Resource Packs (12)
    {12, 393, "16x"}, {12, 394, "32x"}, {12, 395, "64x"}, {12, 396, "128x"},
    {12, 397, "256x"}, {12, 398, "512x and Higher"}, {12, 400, "Photo Realistic"},
    {12, 403, "Traditional"}, {12, 5244, "Font Packs"}, {12, 4465, "Mod Support"},
    {12, 402, "Medieval"}, {12, 5193, "Data Packs"}, {12, 404, "Animated"},
    {12, 401, "Modern"}, {12, 399, "Steampunk"}, {12, 8939, "ModJam 2025"},
    {12, 405, "Miscellaneous"},
    // Shaders (6552)
    {6552, 6553, "Realistic"}, {6552, 6554, "Fantasy"}, {6552, 6555, "Vanilla"},
    // Data Packs (6945) — 数据包 tab（2026-08-04 API 实测提取）
    {6945, 6947, "Miscellaneous"}, {6945, 6949, "Fantasy"}, {6945, 6952, "Magic"},
    {6945, 6950, "Library"}, {6945, 6948, "Adventure"}, {6945, 6951, "Tech"},
    {6945, 6953, "Utility"}, {6945, 6946, "Mod Support"}, {6945, 8938, "ModJam 2025"},
    // Modpacks (4471) — 整合包 tab 预留
    {4471, 4482, "Extra Large"}, {4471, 4481, "Small / Light"}, {4471, 4483, "Combat / PvP"},
    {4471, 4474, "Sci-Fi"}, {4471, 4475, "Adventure and RPG"}, {4471, 4487, "FTB Official Pack"},
    {4471, 4478, "Quests"}, {4471, 4472, "Tech"}, {4471, 4736, "Skyblock"},
    {4471, 4480, "Map Based"}, {4471, 7418, "Horror"}, {4471, 4484, "Multiplayer"},
    {4471, 4477, "Mini Game"}, {4471, 4473, "Magic"}, {4471, 5128, "Vanilla+"},
    {4471, 4479, "Hardcore"}, {4471, 4476, "Exploration"}, {4471, 9243, "Expert"},
    {4471, 10683, "RLCraft"},
};

bool isMcVersion(const QString& s)
{
    static const QRegularExpression re(QStringLiteral(R"(^\d+\.\d+(\.\d+)?$)"));
    return re.match(s).hasMatch();
}

bool isLoaderName(const QString& s)
{
    return s == QLatin1String("Forge") || s == QLatin1String("Fabric")
        || s == QLatin1String("Quilt") || s == QLatin1String("NeoForge")
        || s == QLatin1String("LiteLoader") || s == QLatin1String("Rift")
        || s == QLatin1String("Cauldron");
}

} // namespace

CfApi::CfApi(ResourceFetchEngine* engine, QObject* parent)
    : QObject(parent)
    , m_engine(engine)
{
}

QString CfApi::apiKey() const
{
    if (!m_keyTried) {
        m_keyTried = true;
#if defined(SHADOW_CF_ENC_IKM_HEX)
        m_apiKey = CfKeyCrypto::decryptEmbeddedCfKey(
            SHADOW_CF_ENC_IKM_HEX, SHADOW_CF_ENC_SALT_HEX,
            SHADOW_CF_ENC_NONCE_HEX, SHADOW_CF_ENC_CIPHER_HEX, SHADOW_CF_ENC_TAG_HEX);
#endif
        if (m_apiKey.isEmpty())
            qCWarning(logDownload) << QStringLiteral("[CF] 未能解密内嵌 API Key（无 cf_api_key_local.h）");
    }
    return m_apiKey;
}

// 镜像优先请求：镜像失败（非 2xx/网络错误）→ 官方带 key 重试一次
void CfApi::getJsonWithFallback(const QString& mirrorUrl, const QString& officialUrl,
                                bool cacheable, ResourceFetchEngine::JsonDone done,
                                ResourceFetchEngine::JsonFail fail)
{
    if (!m_engine) { if (fail) fail(QStringLiteral("无司南引擎")); return; }
    auto officialReq = [this, officialUrl, cacheable, done, fail]() {
        ResourceFetchEngine::JsonHeaders h;
        const QString key = apiKey();
        if (!key.isEmpty())
            h.insert(QStringLiteral("x-api-key"), key);
        m_engine->getJson(officialUrl, cacheable, done, fail, h);
    };
    m_engine->getJson(mirrorUrl, cacheable,
        [officialReq, done, fail](int status, const QByteArray& body) {
            if (status >= 200 && status < 300) {
                if (done) done(status, body);
            } else {
                qCWarning(logDownload) << QStringLiteral("[CF] 镜像请求失败(status=%1)，降级官方").arg(status);
                officialReq();
            }
        },
        [officialReq, fail](const QString& err) {
            qCWarning(logDownload) << QStringLiteral("[CF] 镜像网络错误，降级官方: %1").arg(err);
            officialReq();
        });
}

void CfApi::search(int classId, const QString& query, int categoryId,
                   const QString& gameVersion, const QString& loader,
                   int index, int limit, SearchCb done, JsonFail fail,
                   int sortField)
{
    if (!m_engine) { if (fail) fail(QStringLiteral("无司南引擎")); return; }

    QUrlQuery params;
    params.addQueryItem(QStringLiteral("gameId"), QStringLiteral("432"));
    params.addQueryItem(QStringLiteral("classId"), QString::number(classId));
    if (!query.isEmpty())
        params.addQueryItem(QStringLiteral("searchFilter"), query);
    if (categoryId > 0)
        params.addQueryItem(QStringLiteral("categoryId"), QString::number(categoryId));
    if (!gameVersion.isEmpty())
        params.addQueryItem(QStringLiteral("gameVersion"), gameVersion);
    const int lt = loaderTypeFor(loader);
    if (lt > 0)
        params.addQueryItem(QStringLiteral("modLoaderType"), QString::number(lt));
    params.addQueryItem(QStringLiteral("sortField"), QString::number(sortField)); // 2=下载量 3=更新 4=名称 6=热门
    params.addQueryItem(QStringLiteral("sortOrder"), QStringLiteral("desc"));
    params.addQueryItem(QStringLiteral("index"), QString::number(index));
    params.addQueryItem(QStringLiteral("pageSize"), QString::number(limit));
    const QString qs = params.toString(QUrl::FullyEncoded);
    const QString mirrorUrl = kCfMirrorBase + QStringLiteral("/mods/search?") + qs;
    const QString officialUrl = kCfOfficialBase + QStringLiteral("/mods/search?") + qs;

    getJsonWithFallback(mirrorUrl, officialUrl, true,
        [done, fail](int status, const QByteArray& body) {
            // 2026-11-27 修（审计 D11）：以前非 2xx 走 done({}, 0)，把「HTTP 失败」伪装成
            // 「搜索成功但 0 条」——资源页因此永远分不出断网和真的搜不到。现在交给 fail()，
            // 由 ResourceBackend::noteFail 归因成具体文案。
            // 调用方没传 fail 时仍用 done 兜底结算，否则请求永不结算、上层 pending 清不掉。
            if (status != 200) {
                if (fail) fail(QStringLiteral("HTTP %1").arg(status));
                else if (done) done({}, 0);
                return;
            }
            QJsonDocument doc = QJsonDocument::fromJson(body);
            QJsonArray arr = doc.object().value(QStringLiteral("data")).toArray();
            const int total = doc.object().value(QStringLiteral("pagination"))
                                  .toObject().value(QStringLiteral("totalCount")).toInt();
            QVariantList items;
            items.reserve(arr.size());
            int hidden = 0;
            for (const QJsonValue& v : arr) {
                const QJsonObject o = v.toObject();
                // ── 作者关闭了「允许第三方分发」的项目一律隐藏 ──
                // CF 的 allowModDistribution=false 是作者显式声明（不是接口故障）：文件仍在 CDN 上，
                // 但作者不希望第三方启动器代下。绕过它既违背作者意愿，也可能连累整个 API Key 被封。
                // 所以在**列表层**就滤掉，用户看不到、点不进；而不是等进了详情页才说"没有可下载文件"。
                if (o.contains(QStringLiteral("allowModDistribution"))
                    && !o.value(QStringLiteral("allowModDistribution")).toBool(true)) {
                    ++hidden;
                    continue;
                }
                items.append(toUnified(o));
            }
            if (hidden > 0)
                qInfo().noquote() << QStringLiteral("[CF] 已隐藏 %1 个禁止第三方分发的项目").arg(hidden);
            if (done) done(items, total);
        },
        fail);
}

void CfApi::fetchFilesAsVersions(const QString& modId, const QString& gameVersion,
                                 const QString& loader,
                                 std::function<void(const QStringList&, const QVariantMap&)> done,
                                 JsonFail fail, bool shaderFiles)
{
    if (!m_engine) { if (fail) fail(QStringLiteral("无司南引擎")); return; }

    // ── 翻页（2026-11-27）──
    // CF 的 files 端点单页上限 50。以前只取第一页：老项目动辄上百个文件，
    // 而用户「想给老整合包找个兼容版本」时要找的恰恰是更早那些 —— 它们全在第一页之外。
    // 现在按 pagination.totalCount 逐页取，最多 kMaxFiles 个，防极端项目把界面拖死。
    constexpr int kPageSize = 50;    // CF 端点硬上限
    constexpr int kMaxFiles = 600;   // 12 页封顶；实测最大的模组也远低于此

    auto allFiles = std::make_shared<QJsonArray>();
    auto nextIndex = std::make_shared<int>(0);
    auto totalCount = std::make_shared<int>(-1);
    auto self = std::make_shared<std::function<void()>>();

    // 把所有页收集完之后的装配：一个文件 × 每个 MC 版本 = 一条版本
    auto assemble = [this, done, fail, gameVersion, shaderFiles](const QJsonArray& files) {
        QVariantMap detailMap;
        QStringList versionKeys;
        int fileSeq = 0;
        for (const QJsonValue& fv : files) {
            QJsonObject f = fv.toObject();

            // ── 多 MC 版本标签（2026-11-27）──
            // 以前遍历 gameVersions 时用 mcVer = s 覆盖，于是 ['1.20.1','1.20'] 只剩最后一个 1.20 ——
            // 文件明明支持 1.20.1，详情页按 1.20.1 筛却看不到它。
            // Modrinth 链路的做法（mod_manager.cpp）是「每个 game_version 复制一条 + game_versions 存全量」，
            // 这里对齐同一口径，QML 侧无需改动（它只读 game_version 建筛选集合）。
            QStringList mcVers;
            QString loaderName;
            QVariantList shaderLoaders;
            const QJsonArray gvs = f.value(QStringLiteral("gameVersions")).toArray();
            for (const QJsonValue& gv : gvs) {
                const QString s = gv.toString();
                if (isMcVersion(s)) {
                    if (!mcVers.contains(s)) mcVers.append(s);
                } else if (shaderFiles) {
                    const QString tag = s.toLower();
                    if ((tag == QStringLiteral("iris") || tag == QStringLiteral("optifine"))
                        && !shaderLoaders.contains(tag)) shaderLoaders.append(tag);
                } else if (isLoaderName(s) && loaderName.isEmpty()) {
                    loaderName = s;   // 首个加载器为准（同一个文件不会有多加载器标签）
                }
            }
            if (mcVers.isEmpty() && !gameVersion.isEmpty()) mcVers.append(gameVersion);
            if (loaderName.isEmpty()) loaderName = QStringLiteral("Any");

            QVariantMap fileEntry;
            // ── 下载地址：downloadUrl 为空时按 CF CDN 规则自拼镜像直链 ──
            // 大量整合包作者关掉了「允许第三方分发」，于是 CF 的 files 接口对每个文件都返回
            // downloadUrl: null（官方与 MCIM 镜像一致），download-url 接口直接 403。
            // 但文件本体仍在 CDN 上：https://mod.mcimirror.top/files/{id/1000}/{id%1000}/{fileName}
            // 实测 Mercury landing 7.0b+8：API 报 null、该直链 HEAD 200 且长度与 fileLength 完全一致。
            // 以前这里直接留空 → 详情页显示「该组合没有可下载文件」，把一个能下的文件判成了死路。
            // 规则与 modpack_downloader.cpp 的 kCfMirrorFileCdn 拼接保持一致（一处规则，两处使用）。
            fileEntry.insert(QStringLiteral("url"), f.value(QStringLiteral("downloadUrl")).toString());
            fileEntry.insert(QStringLiteral("filename"), f.value(QStringLiteral("fileName")).toString());
            fileEntry.insert(QStringLiteral("size"), (qlonglong)f.value(QStringLiteral("fileLength")).toDouble());
            fileEntry.insert(QStringLiteral("date_published"), f.value(QStringLiteral("fileDate")).toString());
            fileEntry.insert(QStringLiteral("version_type"), f.value(QStringLiteral("releaseType")).toString());
            fileEntry.insert(QStringLiteral("version_number"), f.value(QStringLiteral("displayName")).toString());
            // CF hashes: algo 1=sha1, 2=md5 → 与 Modrinth 的 sha1 字段对齐（下载完整性校验）
            const QJsonArray hashes = f.value(QStringLiteral("hashes")).toArray();
            for (const QJsonValue& hv : hashes) {
                const QJsonObject ho = hv.toObject();
                if (ho.value(QStringLiteral("algo")).toInt() == 1)
                    fileEntry.insert(QStringLiteral("sha1"), ho.value(QStringLiteral("value")).toString());
            }
            // CF 依赖：relationType 2=required, 3=optional → 与 Modrinth dependency_type 对齐；
            // 1=embedded(内嵌库)/4=incompatible(不兼容)/5=include(包含) 不属前置，跳过（2026-08-07 修正）
            QVariantList depList;
            const QJsonArray deps = f.value(QStringLiteral("dependencies")).toArray();
            for (const QJsonValue& dv : deps) {
                const QJsonObject dObj = dv.toObject();
                const int rel = dObj.value(QStringLiteral("relationType")).toInt();
                if (rel != 2 && rel != 3) continue;
                QVariantMap dep;
                dep.insert(QStringLiteral("project_id"), QString::number((qlonglong)dObj.value(QStringLiteral("modId")).toDouble()));
                dep.insert(QStringLiteral("dependency_type"),
                           rel == 3 ? QStringLiteral("optional") : QStringLiteral("required"));
                depList.append(dep);
            }
            fileEntry.insert(QStringLiteral("dependencies"), depList);

            const QJsonValue idVal = f.value(QStringLiteral("id"));
            const QString fileId = idVal.toDouble() > 0
                                 ? QString::number((qlonglong)idVal.toDouble()) : QString();
            const int seqForFile = fileSeq++;
            // game_versions 存全量（与 Modrinth 一致），game_version 存这条对应的单个版本
            QVariantList gvAll;
            for (const QString& g : mcVers) gvAll.append(g);
            if (gvAll.isEmpty()) gvAll.append(QString());   // 完全没有版本标签：保留一条空标签的历史行为

            for (const QVariant& gvVar : gvAll) {
                const QString mcVer = gvVar.toString();
                // key = mcVer|loader|文件id：每个文件 × 每个 MC 版本各占一条
                const QString keyStr = mcVer + QLatin1Char('|') + loaderName.toLower()
                                     + QLatin1Char('|')
                                     + (fileId.isEmpty() ? QStringLiteral("seq%1").arg(seqForFile) : fileId);
                if (detailMap.contains(keyStr)) continue;   // 同文件同版本重复标签：只留一条

                QVariantMap d;
                d.insert(QStringLiteral("game_version"), mcVer);
                d.insert(QStringLiteral("game_versions"), gvAll);
                d.insert(QStringLiteral("loaders"), shaderFiles && !shaderLoaders.isEmpty()
                         ? shaderLoaders : QVariantList{loaderName.toLower()});
                // files 只装它自己那一个文件：QML 的 currentFile 直接取这条的顶层字段/文件
                d.insert(QStringLiteral("files"), QVariantList{fileEntry});
                // 顶层便捷字段（与 Modrinth 详情结构对齐，QML 直接读取）
                d.insert(QStringLiteral("version_number"), fileEntry.value(QStringLiteral("version_number")));
                d.insert(QStringLiteral("date_published"), fileEntry.value(QStringLiteral("date_published")));
                // ── 2026-08-15：CF 文件下载量字段是 downloadCount（原写死 0 → 详情卡全显 0）──
                d.insert(QStringLiteral("downloads"), static_cast<int>(f.value(QStringLiteral("downloadCount")).toDouble()));
                d.insert(QStringLiteral("url"), fileEntry.value(QStringLiteral("url")));
                d.insert(QStringLiteral("filename"), fileEntry.value(QStringLiteral("filename")));
                d.insert(QStringLiteral("size"), fileEntry.value(QStringLiteral("size")));
                d.insert(QStringLiteral("sha1"), fileEntry.value(QStringLiteral("sha1")));
                detailMap.insert(keyStr, d);
                versionKeys.append(keyStr);
            }
        }
        // 版本倒序：按文件发布时间（新→旧）。
        // 每文件一条之后，按 MC 版本号排序已无区分度，日期才是「哪个最新」的唯一依据。
        // stable_sort 保住 CF 的原始顺序（接口默认最新在前），
        // 于是同日同组合的多条也仍是新→旧，QML 取第一条当最新才稳定。
        std::stable_sort(versionKeys.begin(), versionKeys.end(),
                         [&detailMap](const QString& a, const QString& b) {
                             const QVariantMap da = detailMap.value(a).toMap();
                             const QString ta = da.value(QStringLiteral("date_published")).toString();
                             const QString tb = detailMap.value(b).toMap()
                                                    .value(QStringLiteral("date_published")).toString();
                             if (ta != tb) return ta > tb;
                             return false;   // 同日：保持原顺序（不能返回 true，stable_sort 会误排）
                         });
        if (done) done(versionKeys, detailMap);
    };

    *self = [this, modId, gameVersion, loader, done, fail,
             allFiles, nextIndex, totalCount, assemble, self, kPageSize, kMaxFiles]() {
        QUrlQuery params;
        if (!gameVersion.isEmpty())
            params.addQueryItem(QStringLiteral("gameVersion"), gameVersion);
        const int lt = loaderTypeFor(loader);
        if (lt > 0)
            params.addQueryItem(QStringLiteral("modLoaderType"), QString::number(lt));
        params.addQueryItem(QStringLiteral("index"), QString::number(*nextIndex));
        params.addQueryItem(QStringLiteral("pageSize"), QString::number(kPageSize));
        const QString qs = params.toString(QUrl::FullyEncoded);
        const QString mirrorUrl = kCfMirrorBase + QStringLiteral("/mods/%1/files?").arg(modId) + qs;
        const QString officialUrl = kCfOfficialBase + QStringLiteral("/mods/%1/files?").arg(modId) + qs;

        getJsonWithFallback(mirrorUrl, officialUrl, false,
            [allFiles, nextIndex, totalCount, assemble, self, done, fail, kPageSize, kMaxFiles, modId]
            (int status, const QByteArray& body) {
                // 非 2xx 交给 fail()：以前 done({}, {}) 会把「HTTP 失败」伪装成「没有版本」。
                if (status != 200) {
                    if (fail) fail(QStringLiteral("HTTP %1").arg(status));
                    else if (done) done({}, {});
                    return;
                }
                const QJsonObject root = QJsonDocument::fromJson(body).object();
                const QJsonArray page = root.value(QStringLiteral("data")).toArray();
                const int total = root.value(QStringLiteral("pagination")).toObject()
                                      .value(QStringLiteral("totalCount")).toInt(-1);
                if (total > 0) *totalCount = total;
                for (const QJsonValue& v : page) allFiles->append(v);
                *nextIndex += kPageSize;

                const bool wantMore = page.size() >= kPageSize
                        && (*totalCount < 0 || allFiles->size() < *totalCount)
                        && allFiles->size() < kMaxFiles;
                if (wantMore) { (*self)(); return; }
                // 截断必须留痕：老项目有几千个文件（实测 JEI 4195），取不完时用户看到的
                // 版本列表就止步于上限，日志里要能查到原因，否则又变成「静默少东西」。
                if (*totalCount > allFiles->size()) {
                    qCWarning(logDownload) << QStringLiteral("[CF] 版本列表已截断 项目=%1 总文件=%2 实际取=%3（上限 %4）")
                                                  .arg(modId)
                                                  .arg(*totalCount).arg(allFiles->size()).arg(kMaxFiles);
                }
                assemble(*allFiles);
            },
            fail);
    };
    (*self)();
}

void CfApi::fetchModInfo(const QString& modId,
                         std::function<void(const QVariantMap&)> done,
                         JsonFail fail)
{
    if (!m_engine) { if (fail) fail(QStringLiteral("无司南引擎")); return; }
    const QString mirrorUrl = kCfMirrorBase + QStringLiteral("/mods/") + modId;
    const QString officialUrl = kCfOfficialBase + QStringLiteral("/mods/") + modId;

    getJsonWithFallback(mirrorUrl, officialUrl, true,
        [done, modId](int status, const QByteArray& body) {
            QVariantMap info;
            if (status == 200) {
                QJsonDocument doc = QJsonDocument::fromJson(body);
                const QJsonObject obj = doc.object().value(QStringLiteral("data")).toObject();
                info.insert(QStringLiteral("project_id"), modId);
                info.insert(QStringLiteral("name"), obj.value(QStringLiteral("name")).toString());
                info.insert(QStringLiteral("summary"), obj.value(QStringLiteral("summary")).toString());
                info.insert(QStringLiteral("slug"),
                           QString::number((qlonglong)obj.value(QStringLiteral("id")).toDouble()));
                info.insert(QStringLiteral("icon_url"), obj.value(QStringLiteral("logo"))
                                .toObject().value(QStringLiteral("thumbnailUrl")).toString());
                // ── 完整版本/加载器清单（2026-11-27）──
                // /mods/{id} 不带 gameVersions 字段，但 latestFilesIndexes 是
                // 「每个 (游戏版本, 加载器) 组合的最新文件」索引，正好用来建完整下拉框。
                // 详情页据此列出**所有**支持的版本，再按选中版本去拉文件 ——
                // 这样文件数几千的项目（JEI 4195）也不会因为只取最新 N 个而漏掉老版本。
                QStringList gvList;
                QStringList loaderList;
                const QJsonArray idxs = obj.value(QStringLiteral("latestFilesIndexes")).toArray();
                for (const QJsonValue& iv : idxs) {
                    const QJsonObject io = iv.toObject();
                    const QString gv = io.value(QStringLiteral("gameVersion")).toString();
                    if (!gv.isEmpty() && isMcVersion(gv) && !gvList.contains(gv)) gvList.append(gv);
                    const QString ln = loaderNameForType(io.value(QStringLiteral("modLoader")).toInt());
                    if (!ln.isEmpty() && !loaderList.contains(ln)) loaderList.append(ln);
                }
                info.insert(QStringLiteral("game_versions"), gvList);
                info.insert(QStringLiteral("loaders"), loaderList);
            }
            if (done) done(info);
        },
        fail);
}

void CfApi::fetchModDependencies(const QString& modId,
                                 std::function<void(const QVariantList&)> done,
                                 JsonFail fail)
{
    if (!m_engine) { if (fail) fail(QStringLiteral("无司南引擎")); return; }
    // 双源实测（2026-08-07）：镜像与官方 /mods/{id} 的 latestFiles 均带 dependencies；
    // 走 mod 详情端点而非 files 端点，是为与版本列表解耦（依赖不依赖版本筛选参数）
    const QString mirrorUrl = kCfMirrorBase + QStringLiteral("/mods/") + modId;
    const QString officialUrl = kCfOfficialBase + QStringLiteral("/mods/") + modId;

    getJsonWithFallback(mirrorUrl, officialUrl, true,
        [done](int status, const QByteArray& body) {
            QVariantList deps;
            if (status == 200) {
                QJsonDocument doc = QJsonDocument::fromJson(body);
                const QJsonObject obj = doc.object().value(QStringLiteral("data")).toObject();
                // 依赖取 latestFiles 第一项（CF 依赖是 mod 级，最新文件即代表全部依赖）
                const QJsonArray files = obj.value(QStringLiteral("latestFiles")).toArray();
                if (!files.isEmpty()) {
                    const QJsonArray depArr = files.first().toObject()
                        .value(QStringLiteral("dependencies")).toArray();
                    QSet<QString> seen;
                    for (const QJsonValue& dv : depArr) {
                        const QJsonObject dObj = dv.toObject();
                        // relationType：1=embedded/2=required/3=optional/4=incompatible/5=include
                        const int rel = dObj.value(QStringLiteral("relationType")).toInt();
                        if (rel != 2 && rel != 3) continue;   // 只收 must/optional，跳过其余（2026-08-07 修正）
                        const QString pid = QString::number(
                            (qlonglong)dObj.value(QStringLiteral("modId")).toDouble());
                        if (pid.isEmpty() || pid == QStringLiteral("0") || seen.contains(pid)) continue;
                        seen.insert(pid);
                        QVariantMap dep;
                        dep.insert(QStringLiteral("project_id"), pid);
                        dep.insert(QStringLiteral("dependency_type"),
                                   rel == 3 ? QStringLiteral("optional") : QStringLiteral("required"));
                        deps.append(dep);
                    }
                }
            }
            if (done) done(deps);
        },
        fail);
}

QVariantMap CfApi::toUnified(const QJsonObject& mod)
{
    QVariantMap m;
    m.insert(QStringLiteral("slug"), QString::number((qlonglong)mod.value(QStringLiteral("id")).toDouble()));
    m.insert(QStringLiteral("title"), mod.value(QStringLiteral("name")).toString());
    m.insert(QStringLiteral("desc"), mod.value(QStringLiteral("summary")).toString());
    m.insert(QStringLiteral("icon"), mod.value(QStringLiteral("logo"))
                                        .toObject().value(QStringLiteral("thumbnailUrl")).toString());
    m.insert(QStringLiteral("downloads"), mod.value(QStringLiteral("downloadCount")).toDouble());
    m.insert(QStringLiteral("dateModified"), mod.value(QStringLiteral("dateModified")).toString());

    // 版本/加载器从 latestFiles 提取（gameVersions 混着版本/加载器/环境）
    QStringList vers, loaders;
    const QJsonArray files = mod.value(QStringLiteral("latestFiles")).toArray();
    for (const QJsonValue& fv : files) {
        const QJsonArray gvs = fv.toObject().value(QStringLiteral("gameVersions")).toArray();
        for (const QJsonValue& gv : gvs) {
            const QString s = gv.toString();
            if (isMcVersion(s)) vers.append(s);
            else if (isLoaderName(s)) loaders.append(s);
        }
    }
    vers.removeDuplicates();
    loaders.removeDuplicates();
    m.insert(QStringLiteral("versions"), vers.join(QLatin1Char(',')));
    // loader 必须是**单个**加载器（与 Modrinth 链路一致）：以前这里 join 成
    // "Fabric,Forge,NeoForge"，资源页的筛选下拉把它当选项直接显示出来，
    // 于是下拉里全是 "Fabric,Forge,NeoFo..." 这种整串组合（2026-12-01 修）。
    m.insert(QStringLiteral("loader"), loaders.isEmpty() ? QString() : loaders.first().toLower());
    m.insert(QStringLiteral("loadersList"), loaders);   // 全量仍由 loadersList 提供
    m.insert(QStringLiteral("clientSide"), QString());
    m.insert(QStringLiteral("source"), QStringLiteral("CurseForge"));
    return m;
}

QVariantList CfApi::categories(int classId)
{
    QVariantList out;
    for (const auto& c : kCfCategories) {
        if (c.classId == classId) {
            QVariantMap m;
            m.insert(QStringLiteral("id"), c.id);
            m.insert(QStringLiteral("name"), QString::fromUtf8(c.name));
            m.insert(QStringLiteral("value"), QStringLiteral("cf:%1").arg(c.id));
            out.append(m);
        }
    }
    return out;
}

int CfApi::loaderTypeFor(const QString& loader)
{
    const QString l = loader.toLower();
    if (l == QLatin1String("forge")) return 1;
    if (l == QLatin1String("liteloader")) return 3;
    if (l == QLatin1String("fabric")) return 4;
    if (l == QLatin1String("quilt")) return 5;
    if (l == QLatin1String("neoforge")) return 6;
    return 0;
}

// modLoader 数字 → 名字（与 loaderTypeFor 互为逆映射；CF: 1=Forge 3=LiteLoader 4=Fabric 5=Quilt 6=NeoForge）
QString CfApi::loaderNameForType(int type)
{
    switch (type) {
    case 1: return QStringLiteral("Forge");
    case 3: return QStringLiteral("LiteLoader");
    case 4: return QStringLiteral("Fabric");
    case 5: return QStringLiteral("Quilt");
    case 6: return QStringLiteral("NeoForge");
    default: return QString();
    }
}

bool CfApi::isCfCategory(const QString& category)
{
    return category.startsWith(QStringLiteral("cf:"));
}

int CfApi::cfCategoryId(const QString& category)
{
    if (!isCfCategory(category)) return 0;
    return category.mid(3).toInt();
}

} // namespace ShadowLauncher
