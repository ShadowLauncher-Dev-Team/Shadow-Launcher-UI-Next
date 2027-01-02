// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#include "resource_backend.h"
#include "../core/resource_fetch_engine.h"
#include "../core/cf_api.h"
#include <QTimer>
#include <QRegularExpression>
#include <QSet>
#include "core/mod_manager.h"
#include "core/http_client.h"
#include "utils/logger.h"

#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QUrl>
#include <QUrlQuery>
#include <QVariantMap>
#include <memory>
#include <cmath>

namespace ShadowLauncher {

// ── 双源去重合并：Modrinth 优先（同名模组 CF 不展示），按加权下载量降序混排 ──
// 加权依据（实测 2026-08-02）：Modrinth 头部下载量约为 CF 的 1/2~1/3（Fabric API 2.2亿 vs JEI 6亿），
// Modrinth×2.5 可达到前 10 约 5/5 均衡混合（×1.5 CF 霸榜、×3 Modrinth 反霸、×5 完全淹没 CF）
static QString normTitle(const QString& s)
{
    // 正则必须只编译一次：QRegularExpression 在构造时编译，放函数体里等于每次调用重编译。
    // 启动时 loadMcmodMap + loadModTranslations 会调它 2.8 万次，实测 407ms -> 27ms（2026-11-20 启动性能清点）。
    static const QRegularExpression re(QStringLiteral("[^a-z0-9]"));
    QString n = s.toLower();
    n.remove(re);
    return n;
}

// 纯数字串（CurseForge 详情页 slug 固定用数字 id 标识，Modrinth slug 恒为非数字）
static bool isDigits(const QString& s)
{
    if (s.isEmpty()) return false;
    for (const QChar& c : s) {
        if (!c.isDigit()) return false;
    }
    return true;
}

// 是否含 CJK 中文（逐字符判码点，避免正则兼容性坑；用于识别中文搜索词）
static bool containsCjk(const QString& s)
{
    for (const QChar& c : s) {
        const ushort u = c.unicode();
        if ((u >= 0x4E00 && u <= 0x9FA5) || (u >= 0x3400 && u <= 0x4DBF))
            return true;
    }
    return false;
}
// query 非空时按「搜索词相关度」排序：名称命中权重 1 / 仅简介命中 0.05（防简介喧宾夺主），
// 同层内以加权下载量对数(0~1)作次键，避免下载量淹没相关度、也避免完全无视下载量。
// 2026-11-06：去重键双保险。
//   seenTitle —— 跨源同名（Modrinth 优先），原有行为；
//   seenSlug  —— 同源同 slug（分页游标重叠/服务端翻页抖动会把同一条目拉两次，旧实现只靠标题去重，
//                一旦两次返回的 title 大小写或空白不同就会双双入池 → 翻页时重复出现）。
static QString dedupKey(const QVariantMap& m)
{
    const QString source = m.value(QStringLiteral("source")).toString();
    const QString slug = m.value(QStringLiteral("slug")).toString();
    if (!slug.isEmpty())
        return source + QLatin1Char('#') + slug.toLower();
    return QStringLiteral("title#") + normTitle(m.value(QStringLiteral("title")).toString());
}

static QVariantList mergeDedupSorted(const QVariantList& mrItems, const QVariantList& cfItems, double mrMult, const QString& query = {})
{
    QSet<QString> seenTitle, seenSlug;
    QVariantList merged;
    auto appendDedup = [&](const QVariantList& items) {
        for (const QVariant& v : items) {
            const QVariantMap m = v.toMap();
            const QString key = normTitle(m.value(QStringLiteral("title")).toString());
            const QString dk = dedupKey(m);
            if (seenSlug.contains(dk)) continue;
            if (!key.isEmpty() && seenTitle.contains(key)) continue;
            seenSlug.insert(dk);
            if (!key.isEmpty()) seenTitle.insert(key);
            merged.append(v);
        }
    };
    appendDedup(mrItems);  // Modrinth 先（优先保留）
    appendDedup(cfItems);  // CF 只补充特有
    const QString q = query.trimmed().toLower();
    // stable_sort：同分条目保持入池顺序，避免每次合并把并列项随机洗牌（观感上的"顺序错乱"）。
    std::stable_sort(merged.begin(), merged.end(), [mrMult, &q](const QVariant& a, const QVariant& b) {
        auto score = [mrMult, &q](const QVariant& v) {
            const QVariantMap m = v.toMap();
            const double d = m.value(QStringLiteral("downloads")).toDouble();
            const double w = m.value(QStringLiteral("source")).toString() == QStringLiteral("CurseForge") ? d : d * mrMult;
            if (q.isEmpty())
                return w;  // 无搜索词：纯加权下载量（原行为）
            const QString title = m.value(QStringLiteral("title")).toString().toLower();
            const QString desc  = m.value(QStringLiteral("desc")).toString().toLower();
            double rel = 0.0;
            if (title.contains(q))          rel += 1.00;   // 名称命中：权重最高
            else if (desc.contains(q))      rel += 0.05;   // 仅简介命中：权重低，避免喧宾夺主
            return rel + std::log10(std::max(w, 1.0)) / 9.0;  // 下载量对数(0~1)作同层次键
        };
        return score(a) > score(b);
    });
    return merged;
}

// ── 来源筛选归一化：""=双源, "modrinth", "curseforge"（QML 下拉值）──
static bool sourceIsMrOnly(const QString& s) { return s == QLatin1String("modrinth"); }
static bool sourceIsCfOnly(const QString& s) { return s == QLatin1String("curseforge"); }

// 冻结区 + 候选区合并（旧方案，已废弃）：五个池子现都直接用 mergeDedupSorted 全池重排，
// 本函数已无调用点，保留待清理。
static QVariantList mergePoolFreezeZone(const QVariantList& pool,
                                        const QVariantList& mrAll,
                                        const QVariantList& cfAll,
                                        int shownCount,
                                        double mrMult,
                                        const QString& query = {})
{
    QVariantList frozen = pool.mid(0, shownCount);
    // 冻结区内的条目无论是按标题还是按 slug 命中的，都不能再次进入候选区（否则翻页重复）。
    QSet<QString> frozenTitles, frozenSlugs;
    for (const QVariant& v : frozen) {
        const QVariantMap m = v.toMap();
        const QString t = normTitle(m.value(QStringLiteral("title")).toString());
        if (!t.isEmpty()) frozenTitles.insert(t);
        frozenSlugs.insert(dedupKey(m));
    }
    QVariantList mrRest, cfRest;
    auto keep = [&](const QVariant& v) {
        const QVariantMap m = v.toMap();
        if (frozenSlugs.contains(dedupKey(m))) return false;
        const QString t = normTitle(m.value(QStringLiteral("title")).toString());
        return t.isEmpty() || !frozenTitles.contains(t);
    };
    for (const QVariant& v : mrAll) if (keep(v)) mrRest.append(v);
    for (const QVariant& v : cfAll) if (keep(v)) cfRest.append(v);
    return frozen + mergeDedupSorted(mrRest, cfRest, mrMult, query);
}

QVariantMap ResourceBackend::resourcePoolState(const QString& kind) const
{
    QVariantMap out;
    auto make = [](const QVariantList& pool, int page, int limit, int shown, int pending,
                   bool mrMore, bool cfMore, int mrOffset, int cfOffset) {
        QVariantMap m;
        const int need = (page + 1) * limit;
        m.insert(QStringLiteral("pool"), pool.size());
        m.insert(QStringLiteral("page"), page);
        m.insert(QStringLiteral("limit"), limit);
        m.insert(QStringLiteral("shown"), shown);
        m.insert(QStringLiteral("pending"), pending);
        m.insert(QStringLiteral("mrMore"), mrMore);
        m.insert(QStringLiteral("cfMore"), cfMore);
        m.insert(QStringLiteral("mrOffset"), mrOffset);
        m.insert(QStringLiteral("cfOffset"), cfOffset);
        m.insert(QStringLiteral("hasMore"), pool.size() > need || mrMore || cfMore);
        // 健康度自检：dup = 池内重复条目数（同源同 slug / 跨源同名都算重复）；
        // sortedDesc = 无搜索词时"加权下载量"是否单调不增（顺序错乱的回归探针）。
        QSet<QString> seenTitle, seenSlug;
        int dup = 0;
        double prev = 1e300;   // 探针起点：降序时首项必然小于哨兵（旧起点 -1 会把首项误判为乱序）
        bool sortedDesc = true;
        for (const QVariant& v : pool) {
            const QVariantMap item = v.toMap();
            const QString t = normTitle(item.value(QStringLiteral("title")).toString());
            const QString source = item.value(QStringLiteral("source")).toString();
            const QString slug = item.value(QStringLiteral("slug")).toString();
            const QString dk = slug.isEmpty() ? QString() : source + QLatin1Char('#') + slug.toLower();
            if ((!dk.isEmpty() && seenSlug.contains(dk)) || (!t.isEmpty() && seenTitle.contains(t)))
                ++dup;
            if (!dk.isEmpty()) seenSlug.insert(dk);
            if (!t.isEmpty()) seenTitle.insert(t);
            const double d = item.value(QStringLiteral("downloads")).toDouble();
            const double w = source == QStringLiteral("CurseForge") ? d : d * 2.5;
            if (w > prev + 0.5) sortedDesc = false;
            prev = w;
        }
        m.insert(QStringLiteral("dup"), dup);
        m.insert(QStringLiteral("sortedDesc"), sortedDesc);
        return m;
    };
    const QString k = kind.toLower();
    if (k == QLatin1String("mod"))
        return make(m_modPool, m_modSearchPage, m_modSearchLimit, m_modShownCount, m_modPending,
                    m_modMrMore, m_modCfMore, m_modMrOffset, m_modCfOffset);
    if (k == QLatin1String("shader"))
        return make(m_shaderPool, m_shaderSearchPage, m_shaderSearchLimit, m_shaderShownCount, m_shaderPending,
                    m_shaderMrMore, m_shaderCfMore, m_shaderMrOffset, m_shaderCfOffset);
    if (k == QLatin1String("resourcepack"))
        return make(m_rpPool, m_rpSearchPage, m_rpSearchLimit, m_rpShownCount, m_rpPending,
                    m_rpMrMore, m_rpCfMore, m_rpMrOffset, m_rpCfOffset);
    if (k == QLatin1String("modpack"))
        return make(m_packPool, m_packSearchPage, m_packSearchLimit, m_packShownCount, m_packPending,
                    m_packMrMore, m_packCfMore, m_packMrOffset, m_packCfOffset);
    if (k == QLatin1String("datapack"))
        return make(m_dpPool, m_dpSearchPage, m_dpSearchLimit, m_dpShownCount, m_dpPending,
                    m_dpMrMore, m_dpCfMore, m_dpMrOffset, m_dpCfOffset);
    out.insert(QStringLiteral("error"), QStringLiteral("unknown kind: ") + kind);
    return out;
}

// ============================================================
// Constructor / Destructor
// ============================================================

ResourceBackend::ResourceBackend(QObject* parent)
    : QObject(parent)
    , m_modMgr(new ModManager(this))
{
    connect(m_modMgr, &ModManager::searchCompleted,
            this, &ResourceBackend::onSearchCompleted);
    connect(m_modMgr, &ModManager::downloadProgress,
            this, &ResourceBackend::onDownloadProgress);
    connect(m_modMgr, &ModManager::downloadFinished,
            this, &ResourceBackend::onDownloadFinished);
    connect(m_modMgr, &ModManager::resourcepackSearchCompleted,
            this, &ResourceBackend::onResourcepackSearchCompleted);
    connect(m_modMgr, &ModManager::resourcepackDownloadFinished,
            this, &ResourceBackend::onResourcepackDownloadFinished);
    connect(m_modMgr, &ModManager::resourcepackVersionsLoaded,
            this, &ResourceBackend::onResourcepackVersionsLoaded);
    connect(m_modMgr, &ModManager::resourcepackVersionsPartial,
            this, &ResourceBackend::resourcepackVersionsPartial);
    connect(m_modMgr, &ModManager::resourcepackVersionsProgress,
            this, &ResourceBackend::resourcepackVersionsProgress);
    connect(m_modMgr, &ModManager::modVersionsLoaded,
            this, &ResourceBackend::onModVersionsLoaded);
    connect(m_modMgr, &ModManager::modVersionsPartial,
            this, &ResourceBackend::modVersionsPartial);
    connect(m_modMgr, &ModManager::modVersionsFailed,
            this, &ResourceBackend::resourceVersionsFailed);
    connect(m_modMgr, &ModManager::modVersionsProgress,
            this, &ResourceBackend::modVersionsProgress);
    connect(m_modMgr, &ModManager::shaderVersionsLoaded,
            this, &ResourceBackend::onShaderVersionsLoaded);
    connect(m_modMgr, &ModManager::shaderVersionsPartial,
            this, &ResourceBackend::shaderVersionsPartial);
    connect(m_modMgr, &ModManager::shaderVersionsProgress,
            this, &ResourceBackend::shaderVersionsProgress);
    connect(m_modMgr, &ModManager::logMessage,
            this, &ResourceBackend::logMessage);

    // Mod file download
    connect(m_modMgr, &ModManager::modFileDownloadStarted,
            this, &ResourceBackend::onModFileDownloadStarted);
    connect(m_modMgr, &ModManager::modFileDownloadProgress,
            this, &ResourceBackend::onModFileDownloadProgress);
    connect(m_modMgr, &ModManager::modFileDownloadFinished,
            this, &ResourceBackend::onModFileDownloadFinished);
    connect(m_modMgr, &ModManager::modFileDownloadFailed,
            this, &ResourceBackend::onModFileDownloadFailed);
    connect(m_modMgr, &ModManager::modFileDownloadCancelled,
            this, &ResourceBackend::modFileDownloadCancelled);
    connect(m_modMgr, &ModManager::modFileDownloadSkipped,
            this, &ResourceBackend::modFileDownloadSkipped);
    connect(m_modMgr, &ModManager::versionDependenciesResolved,
            this, &ResourceBackend::versionDependenciesResolved);
    connect(m_modMgr, &ModManager::versionFileResolved,
            this, &ResourceBackend::versionFileResolved);

    loadModTranslations();
    loadMcmodMap();
}

ResourceBackend::~ResourceBackend() = default;

// ============================================================
// D11：搜索失败归因
// 把「请求失败」（断网 / HTTP 非 2xx / 镜像与官方均无有效数据 / 源 25s 无响应）
// 与「请求成功但 0 条」分开：后者一律走结果信号传空池 → QML「没有结果」态。
// 判定：一轮搜索 pending 归零、池子仍空、且没有任何源成功应答 2xx。
// ============================================================
void ResourceBackend::noteFail(SearchFailure& st, const QString& source, FailWhy why,
                               const QString& detail, int httpStatus)
{
    const QString brief = detail.simplified().left(60);
    QString text;
    switch (why) {
    case FailWhy::Net:
        text = brief.isEmpty() ? tr("%1：网络连接失败").arg(source)
                               : tr("%1：网络连接失败（%2）").arg(source, brief);
        break;
    case FailWhy::Http:
        text = tr("%1：服务暂时不可用（HTTP %2）").arg(source).arg(httpStatus);
        break;
    case FailWhy::BothDead:
        // 镜像返回异常空后降级官方，官方也没给出有效数据：两个入口都走死了
        if (httpStatus > 0)
            text = tr("%1：镜像与官方均未返回有效数据（HTTP %2）").arg(source).arg(httpStatus);
        else if (!brief.isEmpty())
            text = tr("%1：镜像与官方均未返回有效数据（%2）").arg(source, brief);
        else
            text = tr("%1：镜像与官方均未返回有效数据").arg(source);
        break;
    }
    st.errors << text;
}

QString ResourceBackend::takeSearchFailure(const QString& kind, SearchFailure& st,
                                           bool poolEmpty, int pending)
{
    if (st.reported || pending > 0 || !poolEmpty) return {};
    if (st.sourceOk > 0) return {};                      // 有源正常应答（哪怕 0 条）→「没有结果」
    if (st.errors.isEmpty() && !st.timedOut) return {};   // 本轮没发请求（源被筛选跳过）→ 不下结论
    QStringList lines = st.errors;
    if (st.timedOut) lines << tr("仍有源 25 秒未返回响应");
    st.reported = true;
    const QString text = lines.join(QStringLiteral("；"));
    emit logMessage(tr("[搜索失败] %1: %2").arg(kind, text));
    return text;
}

void ResourceBackend::loadModTranslations()
{
    const QString path = QStringLiteral(":/qt/qml/ShadowLauncher/assets/data/mod_zh.json");
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        emit logMessage(tr("[汉化] 打开 %1 失败: %2").arg(path, f.errorString()));
        return;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    f.close();
    if (err.error != QJsonParseError::NoError || !doc.isArray()) {
        emit logMessage(tr("[汉化] 解析 %1 失败: %2").arg(path, err.errorString()));
        return;
    }
    const QJsonArray arr = doc.array();
    for (const QJsonValue& v : arr) {
        const QJsonObject o = v.toObject();
        const QString en = o.value(QStringLiteral("en")).toString();
        const QString zh = o.value(QStringLiteral("zh")).toString();
        if (en.isEmpty() || zh.isEmpty()) continue;
        m_zhByTitle.insert(normTitle(en), zh);
        m_enByZh.insert(zh, en);
        const QJsonArray aliases = o.value(QStringLiteral("aliases")).toArray();
        for (const QJsonValue& av : aliases) {
            const QString a = av.toString().trimmed();
            if (!a.isEmpty()) m_enByZh.insert(a, en);
        }
    }
    QString sample;
    int shown = 0;
    for (auto it = m_zhByTitle.constBegin(); it != m_zhByTitle.constEnd() && shown < 3; ++it, ++shown)
        sample += (shown ? ", " : "") + it.key() + "→" + it.value();
    emit logMessage(tr("[汉化] 已加载 %1 条模组中文名，示例: %2").arg(m_zhByTitle.size()).arg(sample));
}

// ── MC 百科 class-id 索引（tools/gen_mcmod_map.py 生成；仅存 id/en/cf/mr 极简映射，不搬运百科内容）──
void ResourceBackend::loadMcmodMap()
{
    const QString path = QStringLiteral(":/qt/qml/ShadowLauncher/assets/data/mcmod_map.json");
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        emit logMessage(tr("[百科] 打开 %1 失败: %2").arg(path, f.errorString()));
        return;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    f.close();
    if (err.error != QJsonParseError::NoError || !doc.isArray()) {
        emit logMessage(tr("[百科] 解析 %1 失败: %2").arg(path, err.errorString()));
        return;
    }
    const QJsonArray arr = doc.array();
    m_mcmodByEn.reserve(arr.size());
    m_mcmodByCf.reserve(arr.size());
    m_mcmodByMr.reserve(arr.size());
    m_mcmodEnPairs.reserve(arr.size());
    m_cfByEn.reserve(arr.size());
    for (const QJsonValue& v : arr) {
        const QJsonObject o = v.toObject();
        const int id = o.value(QStringLiteral("id")).toInt();
        if (id <= 0) continue;
        const QString en = o.value(QStringLiteral("en")).toString().trimmed();
        const QString cf = o.value(QStringLiteral("cf")).toString().trimmed().toLower();
        const QString mr = o.value(QStringLiteral("mr")).toString().trimmed().toLower();
        if (!en.isEmpty()) {
            const QString key = normTitle(en);
            if (!key.isEmpty()) {
                if (!m_mcmodByEn.contains(key))
                    m_mcmodByEn.insert(key, id);
                m_mcmodEnPairs.append(qMakePair(key, id));
                if (!cf.isEmpty() && !m_cfByEn.contains(key))
                    m_cfByEn.insert(key, cf);
            }
        }
        if (!cf.isEmpty() && !m_mcmodByCf.contains(cf))
            m_mcmodByCf.insert(cf, id);
        if (!mr.isEmpty() && !m_mcmodByMr.contains(mr))
            m_mcmodByMr.insert(mr, id);
    }
    emit logMessage(tr("[百科] 已加载 %1 条 class-id 索引（en:%2/cf:%3/mr:%4）")
                        .arg(arr.size()).arg(m_mcmodByEn.size())
                        .arg(m_mcmodByCf.size()).arg(m_mcmodByMr.size()));
}

QString ResourceBackend::resolveMcmodUrl(const QString& title, const QString& slug) const
{
    const QString s = slug.trimmed();
    // 1) Modrinth slug 精确（唯一稳定键）
    if (!s.isEmpty() && !isDigits(s)) {
        const auto it = m_mcmodByMr.constFind(s.toLower());
        if (it != m_mcmodByMr.constEnd())
            return QStringLiteral("https://www.mcmod.cn/class/%1.html").arg(it.value());
    }
    // 2) 英文名精确
    const QString t = normTitle(title);
    if (!t.isEmpty()) {
        const auto eit = m_mcmodByEn.constFind(t);
        if (eit != m_mcmodByEn.constEnd())
            return QStringLiteral("https://www.mcmod.cn/class/%1.html").arg(eit.value());
        // 3) 保守包含匹配：唯一候选才采用（硬规则：不确定的映射不凭空造，多义直接回退搜索）
        if (t.size() >= 4) {
            int matched = 0;
            bool multi = false;
            for (const auto& p : m_mcmodEnPairs) {
                const QString& key = p.first;
                if (key.isEmpty() || key.size() < 4) continue;
                if (key.contains(t) || t.contains(key)) {
                    if (matched == 0) matched = p.second;
                    else if (matched != p.second) { multi = true; break; }
                }
            }
            if (!multi && matched > 0)
                return QStringLiteral("https://www.mcmod.cn/class/%1.html").arg(matched);
        }
    }
    // 4) 回退搜索链接（中文名优先，否则英文名）
    QString key = resolveModZh(title);
    if (key.isEmpty()) key = title.trimmed();
    return QStringLiteral("https://www.mcmod.cn/s?key=") + QString::fromUtf8(QUrl::toPercentEncoding(key));
}

QVariantMap ResourceBackend::resolveProjectLinks(const QString& title, const QString& slug, const QString& kind) const
{
    QVariantMap out;
    out[QStringLiteral("mrUrl")]   = QString();
    out[QStringLiteral("cfUrl")]   = QString();
    out[QStringLiteral("mcmodUrl")] = QString();

    const QString s = slug.trimmed();
    if (s.isEmpty()) return out;

    QString mrPath, cfPath;
    if (kind == QLatin1String("mod"))            { mrPath = QStringLiteral("mod");           cfPath = QStringLiteral("mc-mods"); }
    else if (kind == QLatin1String("resourcepack")) { mrPath = QStringLiteral("resourcepack"); cfPath = QStringLiteral("texture-packs"); }
    else if (kind == QLatin1String("shader"))      { mrPath = QStringLiteral("shader");       cfPath = QStringLiteral("shaders"); }
    else if (kind == QLatin1String("modpack"))     { mrPath = QStringLiteral("modpack");      cfPath = QStringLiteral("modpacks"); }
    else if (kind == QLatin1String("datapack"))    { mrPath = QStringLiteral("datapack");     cfPath.clear(); }

    const bool cf = isDigits(s);
    if (cf) {
        if (!cfPath.isEmpty()) {
            // CurseForge 链接末尾应为字母 slug（如 mouse-tweaks），而非数字 id。
            // 按标题在 mcmod_map 里反查字母 slug；查不到再退回数字 id（CF 仍会重定向）。
            QString cfSlug;
            const QString t = normTitle(title);
            if (!t.isEmpty()) {
                const auto it = m_cfByEn.constFind(t);
                if (it != m_cfByEn.constEnd())
                    cfSlug = it.value();
            }
            if (cfSlug.isEmpty())
                cfSlug = s;
            out[QStringLiteral("cfUrl")] =
                QStringLiteral("https://www.curseforge.com/minecraft/%1/%2").arg(cfPath, cfSlug);
        }
    } else {
        if (!mrPath.isEmpty())
            out[QStringLiteral("mrUrl")] =
                QStringLiteral("https://modrinth.com/%1/%2").arg(mrPath, s);
    }

    out[QStringLiteral("mcmodUrl")] = resolveMcmodUrl(title, s);
    return out;
}

QString ResourceBackend::resolveZhQuery(const QString& query) const
{
    const QString q = query.trimmed();
    if (q.isEmpty()) return {};
    // 1) 精确命中优先（整词相等）
    if (m_enByZh.contains(q))
        return m_enByZh.value(q);
    // 2) 前缀命中（zh 以输入开头，如"简单的"→"简单的语音聊天"），取最短译名（最贴近输入）
    QString bestKey;
    for (auto it = m_enByZh.constBegin(); it != m_enByZh.constEnd(); ++it) {
        const QString& k = it.key();
        if (k.startsWith(q) && (bestKey.isEmpty() || k.size() < bestKey.size()))
            bestKey = k;
    }
    if (!bestKey.isEmpty())
        return m_enByZh.value(bestKey);
    // 3) 包含命中（zh 含输入，取最短），避免 QHash 随机顺序导致反推冷门/落空
    for (auto it = m_enByZh.constBegin(); it != m_enByZh.constEnd(); ++it) {
        const QString& k = it.key();
        if (k.contains(q) && (bestKey.isEmpty() || k.size() < bestKey.size()))
            bestKey = k;
    }
    if (!bestKey.isEmpty())
        return m_enByZh.value(bestKey);
    return {};
}

// 中文模糊：返回所有 zh/别名 匹配 query 的英文名（精确>前缀>包含，同层取最短译名）
QStringList ResourceBackend::resolveZhQueries(const QString& query, int maxCount) const
{
    const QString q = query.trimmed();
    QStringList out;
    if (q.isEmpty() || maxCount <= 0) return out;
    struct Cand { QString zh; QString en; int rank; };  // rank 越小越贴近输入
    QList<Cand> cands;
    QSet<QString> seenEn;
    for (auto it = m_enByZh.constBegin(); it != m_enByZh.constEnd(); ++it) {
        const QString& k = it.key();
        const QString& en = it.value();
        if (seenEn.contains(en)) continue;
        int rank = -1;
        if (k == q)            rank = 0;   // 精确
        else if (k.startsWith(q)) rank = 1;   // 前缀
        else if (k.contains(q))   rank = 2;   // 包含
        if (rank < 0) continue;
        cands.append({k, en, rank});
        seenEn.insert(en);
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.zh.size() != b.zh.size()) return a.zh.size() < b.zh.size();
        return a.en < b.en;
    });
    const int n = qMin(cands.size(), maxCount);
    out.reserve(n);
    for (int i = 0; i < n; ++i)
        out << cands[i].en;
    return out;
}

// 汉化反查：英文名 → 中文名（无中文或与英文相同则返回空，供 QML 依赖卡/详情标题用）
QString ResourceBackend::resolveModZh(const QString& title) const
{
    if (title.isEmpty()) return {};
    const QString zh = m_zhByTitle.value(normTitle(title));
    return (zh.isEmpty() || zh == title) ? QString() : zh;
}

void ResourceBackend::setFetchEngine(ResourceFetchEngine* e)
{
    m_fetchEngine = e;
    if (m_modMgr) m_modMgr->setFetchEngine(e); // ModManager 搜索同样走引擎
    if (e && !m_cfApi) m_cfApi = new CfApi(e, this); // CurseForge 源适配器
}

// ============================================================
// Public Slots — Popular Mods / Shaders (offline data)
// ============================================================

QVariantList ResourceBackend::getPopularMods(const QString& loader)
{
    const auto mods = ModManager::getPopularMods(loader);
    QVariantList result;
    for (auto it = mods.cbegin(); it != mods.cend(); ++it) {
        const QJsonObject& info = it.value();
        QVariantMap entry;
        entry[QStringLiteral("slug")]     = it.key();
        entry[QStringLiteral("title")]    = info[QStringLiteral("title")].toString();
        entry[QStringLiteral("desc")]     = info[QStringLiteral("desc")].toString();
        entry[QStringLiteral("icon")]     = info[QStringLiteral("icon")].toString();
        entry[QStringLiteral("category")] = info[QStringLiteral("category")].toString();
        result.append(entry);
    }
    emit logMessage(tr("加载 %1 个 %2 推荐Mod")
                        .arg(result.size())
                        .arg(loader.toUpper()));
    return result;
}

QVariantList ResourceBackend::getShaderList()
{
    const auto shaders = ModManager::getShaderList();
    QVariantList result;
    for (auto it = shaders.cbegin(); it != shaders.cend(); ++it) {
        const QJsonObject& info = it.value();
        QVariantMap entry;
        entry[QStringLiteral("slug")]      = it.key();
        entry[QStringLiteral("title")]     = info[QStringLiteral("title")].toString();
        entry[QStringLiteral("desc")]      = info[QStringLiteral("desc")].toString();
        entry[QStringLiteral("icon")]      = info[QStringLiteral("icon")].toString();
        entry[QStringLiteral("downloads")] = 0;
        result.append(entry);
    }
    emit logMessage(tr("加载 %1 个光影包").arg(result.size()));
    return result;
}

// ============================================================
// Public Slots — Online Search
// ============================================================

void ResourceBackend::searchMods(const QString& query, const QString& loader)
{
    m_searchKind = SearchKind::Mod;
    QStringList loaders;
    if (!loader.isEmpty())
        loaders << loader;

    emit logMessage(tr("[搜索] 正在搜索Mod: %1 (%2)...").arg(query, loader));
    m_modMgr->searchModrinthProjects(query, {QStringLiteral("project_type:mod")}, {}, loaders, 0, 20,
                             QStringLiteral("relevance"));
}

void ResourceBackend::invalidateResourceSearch(const QString& kind)
{
    // 清除搜索键使下一次搜索重建结果池，并立即忽略旧请求的响应。
    if (kind == QStringLiteral("mod")) { m_modSearchKey.clear(); ++m_modGen; }
    else if (kind == QStringLiteral("shader")) { m_shaderSearchKey.clear(); ++m_shaderGen; }
    else if (kind == QStringLiteral("resourcepack")) { m_rpSearchKey.clear(); ++m_rpGen; }
    else if (kind == QStringLiteral("modpack")) { m_packSearchKey.clear(); ++m_packGen; }
    else if (kind == QStringLiteral("datapack")) { m_dpSearchKey.clear(); ++m_dpGen; }
}

void ResourceBackend::searchModsEx(const QString& query, const QString& loader,
    const QString& category, const QStringList& gameVersions,
    const QString& environment, const QString& license,
    int page, int limit, const QString& source)
{
    // ═══ 池子架构（对齐 主流启动器）：双源结果累积成池，翻页时续拉合并 ═══
    // 页与页之间保持全局加权排序连续性：池 = 已拉双源的去重+加权排序全量。
    m_searchKind = SearchKind::Mod;
    // 中文搜索词 → 查汉化表反推英文名（Modrinth/CF 搜索接口不识别中文昵称）
    QString effQuery = query;
    if (containsCjk(query)) {
        const QStringList ens = resolveZhQueries(query, 20);
        // 多候选 → 聚合搜索（多英文名并发搜后合并，实现片段词出多结果）；CF-only 不支持中文反推，退普通
        if (!sourceIsCfOnly(source) && ens.size() > 1) {
            emit logMessage(tr("[搜索] 中文“%1”命中 %2 个候选，聚合搜索").arg(query).arg(ens.size()));
            // 记录聚合搜索 key（中文原词+条件），否则「重置/后续搜索」因 key 未变而跳过池子重置 → 列表停留在旧聚合结果
            m_modSearchKey = query + QLatin1Char('|') + loader + QLatin1Char('|') + category
                           + QLatin1Char('|') + gameVersions.join(QLatin1Char(',')) + QLatin1Char('|')
                           + environment + QLatin1Char('|') + license + QLatin1Char('|') + source;
            startZhAggregatedModSearch(ens, query, loader, category, gameVersions, environment, license, page, limit);
            return;
        }
        const QString en = resolveZhQuery(query);
        if (!en.isEmpty()) { effQuery = en; emit logMessage(tr("[搜索] 中文“%1”→英文“%2”").arg(query, en)); }
        else emit logMessage(tr("[搜索] 中文“%1”未命中汉化表，原样搜索").arg(query));
    }
    emit logMessage(tr("[搜索] searchModsEx 入口 q=“%1” eff=“%2”").arg(query, effQuery));
    const QString key = effQuery + QLatin1Char('|') + loader + QLatin1Char('|') + category
                      + QLatin1Char('|') + gameVersions.join(QLatin1Char(',')) + QLatin1Char('|')
                      + environment + QLatin1Char('|') + license + QLatin1Char('|') + source;
    m_modSearchPage = limit > 0 ? page / limit : 0;   // QML 传 offset，换算成页号
    m_modSearchLimit = limit;

    const bool cfOnly = CfApi::isCfCategory(category);
    // 环境/许可证为 Modrinth 独占筛选（CF 无对应查询参数）：
    // 激活时一律 Modrinth-only，杜绝 CF 结果绕过筛选混入；
    // 若同时选了 CF 分类，也放弃 CF 侧（分类+独占筛选组合无有效实现）。
    const bool filterMrOnly = !environment.isEmpty() || !license.isEmpty();
    // 来源下拉优先：curseforge → 仅 CF；modrinth → 仅 Modrinth；否则维持分类/环境推断
    const bool cfOnlyEffective = sourceIsCfOnly(source)
        ? true : (sourceIsMrOnly(source) ? false : (cfOnly && !filterMrOnly));
    const bool mrOnly = sourceIsMrOnly(source)
        ? true : (sourceIsCfOnly(source) ? false : (filterMrOnly || (!cfOnly && !category.isEmpty())));
    m_modSearchCfOnly = cfOnlyEffective;
    m_modSearchMrOnly = mrOnly;
    m_modSearchQuery = effQuery;
    m_modSearchLoader = loader;
    m_modSearchCategory = category;
    m_modSearchEnv = environment;
    m_modSearchLic = license;
    m_modSearchVersions = gameVersions;
    m_modSearchSource = source;

    // 搜索词/条件变化 → 重置池子与游标
    // 2026-11-25：「重试」也要重置 —— 否则 ensureModPool 直接发空池、连一个请求都不发，
    // 「重新加载」按钮点了等于没点，网络恢复后列表依旧是空的。
    // D11：判据从「双源都耗尽」改成「空池 + 无在途请求」。旧判据在 Modrinth-only 时失效——
    // 环境/许可证筛选激活、或分类是 CF 专属值时不发 CF 请求，m_modCfMore 恒为 true，
    // 重置永不触发；而失败态下的「重试」正好落在这一格，按下等于没按。
    if (key != m_modSearchKey
        || (m_modPool.isEmpty() && m_modPending == 0)) {
        // 诊断（2026-11-25 复验）：这条日志用来分辨「重置分支到底有没有被编译/执行」——
        // 同一 key 的空池重试若没有这行，说明该分支没进构建，而不是条件没命中。
        qCInfo(logApp) << QStringLiteral("[池子] Mod 重置 keyChanged=%1 poolEmpty=%2 mrMore=%3 cfMore=%4")
                              .arg(key != m_modSearchKey ? 1 : 0).arg(m_modPool.isEmpty() ? 1 : 0)
                              .arg(m_modMrMore ? 1 : 0).arg(m_modCfMore ? 1 : 0);
        ++m_modGen;   // 新搜索代次：旧响应全部作废
        m_modSearchKey = key;
        m_modPending = 0;      // 新代次：旧在途请求的计数一并作废（否则卡死后续所有 ensure）
        m_modPool.clear();
        m_modMrAll.clear();
        m_modCfAll.clear();
        m_modMrOffset = 0;
        m_modCfOffset = 0;
        m_modMrMore = true;
        m_modCfMore = true;
        m_mrFallbackUsed = false;
        m_modShownCount = 0;
        m_modFail = SearchFailure{};   // D11：新代次，失败归因清零
        // 本分支同时承担「重试」语义（上面空池条件），因此不能只当它是"新搜索"。
        emit logMessage(tr("[池子] Mod 搜索重置: q=%1 offset=%2 limit=%3").arg(query).arg(page * limit).arg(limit));
    }

    // 确保池子足够显示目标页（池不够 → 双源续拉；池够 → 直接发）
    ensureModPool(m_modSearchCfOnly, m_modSearchMrOnly, effQuery, loader, category, gameVersions, environment, license);
}

// 池子驱动：Mod 双源续拉 + 合并 + 发信号
void ResourceBackend::ensureModPool(bool cfOnly, bool mrOnly,
    const QString& query, const QString& loader, const QString& category,
    const QStringList& gameVersions, const QString& environment, const QString& license)
{
    const int need = (m_modSearchPage + 1) * m_modSearchLimit;
    if (m_modPending > 0) return;  // 上一轮还没回完，等回调

    // 池已够或双源都耗尽 → 直接发当前池
    if (m_modPool.size() >= need || (!m_modMrMore && !m_modCfMore)) {
        emitModPool();
        return;
    }

    // 双源各拉一页（从各自游标继续）
    const int gen = m_modGen;
    QStringList loaders;
    if (!loader.isEmpty()) loaders << loader;
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:mod")});
    // 仅 Modrinth 分类进 facet；CF 分类（cf:xxx）是 CF 专属值，Modrinth 侧一律丢弃
    if (!category.isEmpty() && !CfApi::isCfCategory(category))
        facetArr.append(QJsonArray{QStringLiteral("categories:") + category});
    if (!gameVersions.isEmpty()) {
        QJsonArray verGroup;
        for (const QString& v : gameVersions)
            verGroup.append(QStringLiteral("versions:") + v);
        facetArr.append(verGroup);
    }
    if (!environment.isEmpty()) {
        if (environment == QStringLiteral("client"))
            facetArr.append(QJsonArray{QStringLiteral("client_side:required")});
        else if (environment == QStringLiteral("server"))
            facetArr.append(QJsonArray{QStringLiteral("server_side:required")});
    }
    if (license == QStringLiteral("open_source")) {
        QJsonArray licGroup;
        licGroup.append(QStringLiteral("license:mit"));
        licGroup.append(QStringLiteral("license:gpl-3.0"));
        licGroup.append(QStringLiteral("license:lgpl-3.0"));
        licGroup.append(QStringLiteral("license:apache-2.0"));
        licGroup.append(QStringLiteral("license:mpl-2.0"));
        licGroup.append(QStringLiteral("license:bsd-3-clause"));
        licGroup.append(QStringLiteral("license:unlicense"));
        facetArr.append(licGroup);
    }
    if (!loaders.isEmpty()) {
        QJsonArray ldGroup;
        for (const QString& l : loaders)
            ldGroup.append(QStringLiteral("categories:") + l);
        facetArr.append(ldGroup);
    }

    m_modPending = 0;
    m_modMgr->setBusy(true);

    // ── Modrinth（游标续拉）──
    if (!cfOnly && m_modMrMore) {
        QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
        QUrlQuery params;
        if (!query.isEmpty())
            params.addQueryItem(QStringLiteral("query"), query);
        params.addQueryItem(QStringLiteral("facets"),
                            QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
        params.addQueryItem(QStringLiteral("offset"), QString::number(m_modMrOffset));
        params.addQueryItem(QStringLiteral("limit"), QString::number(m_modSearchLimit));
        // 有搜索词用 relevance（标题+简介相关度，简介也纳入搜索），无搜索词回到下载量排序
        params.addQueryItem(QStringLiteral("index"), query.isEmpty() ? QStringLiteral("downloads") : QStringLiteral("relevance"));
        url.setQuery(params);
        ++m_modPending;
        const auto onMrOk = [this, gen, url](int status, const QByteArray& body) {
            if (gen != m_modGen) return;
            if (status == 200) {
                int totalHits = 0;
                QJsonArray results = m_modMgr->parseSearchResponse(body, totalHits);
                // 镜像异常空 → 降级官方
                if (totalHits == 0 && results.isEmpty() && !m_mrFallbackUsed) {
                    m_mrFallbackUsed = true;
                    emit logMessage(tr("Modrinth 镜像返回空(异常)，降级官方 API"));
                    QUrl fbUrl = url;
                    fbUrl.setHost(QStringLiteral("api.modrinth.com"));
                    fbUrl.setPath(QStringLiteral("/v2/search"));
                    fbUrl.setScheme(QStringLiteral("https"));
                    const auto onFbOk = [this, gen](int s2, const QByteArray& b2) {
                        if (gen != m_modGen) return;
                        if (s2 == 200) {
                            int t2 = 0;
                            QJsonArray r2 = m_modMgr->parseSearchResponse(b2, t2);
                            m_modMrAll.append(parseSearchResponseItems(r2));
                            m_modMrOffset += r2.size();
                            m_modMrMore = m_modMrOffset < t2;
                            ++m_modFail.sourceOk;   // D11：请求是通的（哪怕 0 条）
                            emit logMessage(tr("官方降级成功: +%1 条").arg(r2.size()));
                        } else {
                            m_modMrMore = false;
                            emit logMessage(tr("Modrinth 官方降级失败: HTTP %1").arg(s2));
                            noteFail(m_modFail, QStringLiteral("Modrinth"), FailWhy::BothDead, QString(), s2);
                        }
                        onModSourceDone(gen);
                    };
                    const auto onFbFail = [this, gen](const QString& e2) {
                        if (gen != m_modGen) return;
                        m_modMrMore = false;
                        emit logMessage(tr("Modrinth 官方降级网络错误: %1").arg(e2));
                        noteFail(m_modFail, QStringLiteral("Modrinth"), FailWhy::BothDead, e2);
                        onModSourceDone(gen);
                    };
                    if (m_fetchEngine)
                        m_fetchEngine->getJson(fbUrl.toString(), true, onFbOk, onFbFail);
                    else
                        HttpClient::instance().get(fbUrl.toString(), onFbOk, onFbFail);
                    return;  // 等待降级回调 onModSourceDone
                }
                m_modMrAll.append(parseSearchResponseItems(results));
                m_modMrOffset += results.size();
                m_modMrMore = m_modMrOffset < totalHits;
                ++m_modFail.sourceOk;   // D11：2xx 应答（含 0 条）→ 不是失败态
            } else {
                m_modMrMore = false;
                emit logMessage(tr("Modrinth 搜索失败: HTTP %1").arg(status));
                noteFail(m_modFail, QStringLiteral("Modrinth"), FailWhy::Http, QString(), status);
            }
            onModSourceDone(gen);
        };
        const auto onMrFail = [this, gen](const QString& error) {
            if (gen != m_modGen) return;
            m_modMrMore = false;
            emit logMessage(tr("Modrinth 网络错误: %1").arg(error));
            noteFail(m_modFail, QStringLiteral("Modrinth"), FailWhy::Net, error);
            onModSourceDone(gen);
        };
        if (m_fetchEngine)
            m_fetchEngine->getJson(url.toString(), true, onMrOk, onMrFail);
        else
            HttpClient::instance().get(url.toString(), onMrOk, onMrFail);
    }

    // ── CurseForge（游标续拉）──
    // mrOnly 时 CF 侧不参与（CF 无环境/许可证参数，且独占筛选下不应混入未过滤结果）
    if (m_cfApi && !mrOnly && m_modCfMore) {
        ++m_modPending;
        m_cfApi->search(6, query, CfApi::cfCategoryId(category),
                        gameVersions.isEmpty() ? QString() : gameVersions.first(),
                        loader, m_modCfOffset, m_modSearchLimit,
            [this, gen](const QVariantList& items, int total) {
                if (gen != m_modGen) return;
                m_modCfAll.append(items);
                m_modCfOffset += items.size();
                m_modCfMore = m_modCfOffset < total;
                ++m_modFail.sourceOk;   // D11
                onModSourceDone(gen);
            },
            [this, gen](const QString& err) {
                if (gen != m_modGen) return;
                m_modCfMore = false;
                emit logMessage(tr("CurseForge 搜索失败: %1").arg(err));
                noteFail(m_modFail, QStringLiteral("CurseForge"), FailWhy::Net, err);
                onModSourceDone(gen);
            });
    }

    // 单源模式（cfOnly 只有 CF；mrOnly 只有 Modrinth）时确保有请求
    if (m_modPending == 0) {
        // 无可发请求（该源已耗尽或不可用）→ 直接发当前池
        emitModPool();
    } else {
        // 慢源保护分两级，**都不能让前端误以为「加载完了」**：
        // ① 8s：先把已有数据发出去（用户不用对着空列表干等），但**保留 pending** ——
        //    慢源确实还在飞，加载条要继续转。
        // ② 25s：仍未回 → 认定该源失联，才清 pending 结束加载。
        // 旧实现只有 ①，而且把 pending 清零了：前端轮询看到 0 立刻关条，
        // 而慢源稍后回包时池子还会再合并重排一次 —— 用户看到的就是
        // 「加载条先没了，几秒后 CF 资源突然蹦出来」。
        QTimer::singleShot(8000, this, [this, gen]() {
            if (gen != m_modGen) return;
            if (m_modPending > 0) emitModPool();   // 只发已到的，不动计数
        });
        QTimer::singleShot(25000, this, [this, gen]() {
            if (gen != m_modGen) return;
            if (m_modPending > 0) {
                emit logMessage(tr("[池子] Mod 有源 25s 未返回，结束等待"));
                m_modFail.timedOut = true;   // D11：有源失联
                m_modPending = 0;
                emitModPool();
            }
        });
    }
}

// 单源回调汇聚：一轮源都回后，合并入池、检查是否需要继续拉、发信号
void ResourceBackend::onModSourceDone(int gen)
{
    if (gen != m_modGen) return;
    if (m_modPending > 0) --m_modPending;  // 归还计数（可为 0：超时兜底已清零）
    m_modMgr->setBusy(false);

    // 2026-11-06：取消"冻结区"，改为全池全局排序。
    // 原因：双源速度差极大（实测 Modrinth 1.0s / CurseForge 5.2s）。旧逻辑在第一源回来时就把
    // 前 N 条冻结，CF 的头部高下载项只能落到冻结区之后 → 第 2/3 页出现"比第 1 页下载量还高"的条目，
    // 就是用户看到的"顺序错乱"。现在任何合并都按同一加权规则全局重排；已显示的页在慢源回包后会
    // 被纠正一次（此时加载条仍在跑，观感是"加载完成后顺序正确"而不是"翻页后突然冒出高分条目"）。
    const QVariantList mergedPool = mergeDedupSorted(m_modMrAll, m_modCfAll, 2.5, m_modSearchQuery);
    const int frozenCount = m_modPool.size();   // 仅用于日志（旧冻结区条数），不再参与排序
    m_modPool = mergedPool;
    emit logMessage(tr("[池子] Mod 合并: 冻结 %1 + 候选 %2 → 池 %3 条")
                        .arg(frozenCount).arg(m_modPool.size() - frozenCount).arg(m_modPool.size()));
    // 池已够目标页（或双源耗尽）→ 立刻发；慢源回包稍后静默并入池子再发一次，
    // 不再「等两个源都回」（旧行为：慢源把首屏拖到 8s 兜底才显示）。
    const int need = (m_modSearchPage + 1) * m_modSearchLimit;
    if (m_modPool.size() >= need || (!m_modMrMore && !m_modCfMore)) {
        emitModPool();
        return;
    }
    if (m_modPending == 0)
        ensureModPool(m_modSearchCfOnly, m_modSearchMrOnly,
                      m_modSearchQuery, m_modSearchLoader, m_modSearchCategory,
                      m_modSearchVersions, m_modSearchEnv, m_modSearchLic);
}

void ResourceBackend::emitModPool()
{
    m_modMgr->setBusy(false);
    // 记录已展示条数（冻结区已取消，这个值现在只用于 resourcePoolState 的 shown 回报）
    const int shown = (m_modSearchPage + 1) * m_modSearchLimit;
    if (shown > m_modShownCount)
        m_modShownCount = qMin(shown, m_modPool.size());
    // 附加中文名（zh != 英文名才附加，避免 "Fabric API（Fabric API）" 这类重复）
    int zhCount = 0;
    if (!m_zhByTitle.isEmpty()) {
        for (QVariant& v : m_modPool) {
            QVariantMap m = v.toMap();
            const QString title = m.value(QStringLiteral("title")).toString();
            const QString zh = m_zhByTitle.value(normTitle(title));
            if (!zh.isEmpty() && zh != title) { m[QStringLiteral("zh")] = zh; ++zhCount; }
            else m.remove(QStringLiteral("zh"));
            v = m;
        }
    }
    emit logMessage(tr("[汉化] emitModPool 池=%1 条，附加中文=%2 条，表=%3 条")
                        .arg(m_modPool.size()).arg(zhCount).arg(m_zhByTitle.size()));
    emit modSearchResultsReady(m_modPool);
    const QString failText = takeSearchFailure(QStringLiteral("mod"), m_modFail,
                                               m_modPool.isEmpty(), m_modPending);
    if (!failText.isEmpty()) emit resourceSearchFailed(QStringLiteral("mod"), failText);
}

// ── 中文多候选聚合搜索：多个英文名并发搜 Modrinth，全部回后合并去重 ──
// （中文词 → 本地模糊命中 N 个英文名 → 逐个 relevance 搜 → 合并展示，实现"片段词出多结果"）
void ResourceBackend::startZhAggregatedModSearch(const QStringList& ens, const QString& origQuery,
    const QString& loader, const QString& category, const QStringList& gameVersions,
    const QString& environment, const QString& license, int page, int limit)
{
    ++m_modGen;
    const int gen = m_modGen;
    m_searchKind = SearchKind::Mod;
    m_modPool.clear();
    m_modMrAll.clear();
    m_modCfAll.clear();
    m_modMrOffset = 0;  m_modCfOffset = 0;
    m_modMrMore = false; m_modCfMore = false;
    m_modShownCount = 0;
    m_modFail = SearchFailure{};   // D11：聚合搜索同样是新代次
    m_modSearchLimit = qMax(1, limit);
    m_modSearchPage = m_modSearchLimit > 0 ? page / m_modSearchLimit : 0;
    m_modSearchQuery = origQuery;

    // facet（对齐 ensureModPool 的 Modrinth 侧）
    QStringList loaders;
    if (!loader.isEmpty()) loaders << loader;
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:mod")});
    if (!category.isEmpty() && !CfApi::isCfCategory(category))
        facetArr.append(QJsonArray{QStringLiteral("categories:") + category});
    if (!gameVersions.isEmpty()) {
        QJsonArray verGroup;
        for (const QString& v : gameVersions)
            verGroup.append(QStringLiteral("versions:") + v);
        facetArr.append(verGroup);
    }
    if (!environment.isEmpty()) {
        if (environment == QStringLiteral("client"))
            facetArr.append(QJsonArray{QStringLiteral("client_side:required")});
        else if (environment == QStringLiteral("server"))
            facetArr.append(QJsonArray{QStringLiteral("server_side:required")});
    }
    if (license == QStringLiteral("open_source")) {
        QJsonArray licGroup;
        const char* lics[] = {"license:mit","license:gpl-3.0","license:lgpl-3.0","license:apache-2.0","license:mpl-2.0","license:bsd-3-clause","license:unlicense"};
        for (const char* l : lics) licGroup.append(QString::fromLatin1(l));
        facetArr.append(licGroup);
    }
    if (!loaders.isEmpty()) {
        QJsonArray ldGroup;
        for (const QString& l : loaders)
            ldGroup.append(QStringLiteral("categories:") + l);
        facetArr.append(ldGroup);
    }

    const int K = qMin(ens.size(), 20);          // 最多聚合 20 个英文名
    const int perLimit = qMin(m_modSearchLimit, 10);  // 每个英文名取其相关前 10
    m_modPending = K;
    m_modMgr->setBusy(true);

    for (int i = 0; i < K; ++i) {
        QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
        QUrlQuery params;
        params.addQueryItem(QStringLiteral("query"), ens[i]);
        params.addQueryItem(QStringLiteral("facets"),
                            QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
        params.addQueryItem(QStringLiteral("offset"), QStringLiteral("0"));
        params.addQueryItem(QStringLiteral("limit"), QString::number(perLimit));
        params.addQueryItem(QStringLiteral("index"), QStringLiteral("relevance"));
        url.setQuery(params);
        const auto onOk = [this, gen](int status, const QByteArray& body) {
            if (gen != m_modGen) return;
            if (status == 200) {
                int total = 0;
                QJsonArray results = m_modMgr->parseSearchResponse(body, total);
                m_modMrAll.append(parseSearchResponseItems(results));
            }
            if (m_modPending > 0) --m_modPending; if (m_modPending <= 0) finishZhAggregatedModSearch(gen);
        };
        const auto onFail = [this, gen](const QString&) {
            if (gen != m_modGen) return;
            if (m_modPending > 0) --m_modPending; if (m_modPending <= 0) finishZhAggregatedModSearch(gen);
        };
        if (m_fetchEngine)
            m_fetchEngine->getJson(url.toString(), true, onOk, onFail);
        else
            HttpClient::instance().get(url.toString(), onOk, onFail);
    }
    // 兜底：8s 未全回 → 用已回结果先出
    QTimer::singleShot(8000, this, [this, gen]() {
        if (gen != m_modGen) return;
        if (m_modPending > 0) { m_modPending = 0; finishZhAggregatedModSearch(gen); }
    });
}

void ResourceBackend::finishZhAggregatedModSearch(int gen)
{
    if (gen != m_modGen) return;
    m_modMgr->setBusy(false);
    // 中文原词无法用于英文标题相关度排序 → 退化为加权下载量排序（mrMult 2.5 与主搜索一致）
    m_modPool = mergeDedupSorted(m_modMrAll, {}, 2.5);
    emit logMessage(tr("[搜索] 中文聚合：合并 %1 条结果").arg(m_modPool.size()));
    emitModPool();
}


// ── 翻页预取：只预热司南引擎缓存，不碰 gen/pending/emit ──
// 旧实现让预取复用 searchModsEx：预取会 ++m_modGen 并重置 pending，
// 打断在途主搜索（主搜索响应被 gen 检查丢弃 → 列表卡 loading/闪动）。
// 预取改为独立入口：请求结果只进 getJson 缓存(cacheable=true) + 图标缓存，
// 翻页/搜索时引擎缓存命中秒开；不产生任何聚合信号，与真实搜索物理隔离。
void ResourceBackend::prefetchModsEx(const QString& query, const QString& loader,
    const QString& category, const QStringList& gameVersions,
    int offset, int limit, const QString& source)
{
    if (!m_fetchEngine || sourceIsCfOnly(source)) return;  // CF-only 无 Modrinth 缓存可预取
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:mod")});
    if (!category.isEmpty())
        facetArr.append(QJsonArray{QStringLiteral("categories:") + category});
    if (!loader.isEmpty())
        facetArr.append(QJsonArray{QStringLiteral("categories:") + loader});
    if (!gameVersions.isEmpty()) {
        QJsonArray verGroup;
        for (const QString& v : gameVersions)
            verGroup.append(QStringLiteral("versions:") + v);
        facetArr.append(verGroup);
    }
    QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
    QUrlQuery params;
    if (!query.isEmpty())
        params.addQueryItem(QStringLiteral("query"), query);
    params.addQueryItem(QStringLiteral("facets"),
                        QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
    params.addQueryItem(QStringLiteral("offset"), QString::number(offset));
    params.addQueryItem(QStringLiteral("limit"), QString::number(limit));
    params.addQueryItem(QStringLiteral("index"), QStringLiteral("relevance"));
    url.setQuery(params);
    m_fetchEngine->getJson(url.toString(), true,
        [](int, const QByteArray&) { /* 只进缓存，丢弃结果 */ },
        [](const QString&) { /* 静默 */ });
}

void ResourceBackend::prefetchShadersEx(const QString& query, const QStringList& gameVersions,
    const QStringList& categories, int offset, int limit, const QString& source)
{
    if (!m_fetchEngine || sourceIsCfOnly(source)) return;
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:shader")});
    for (const QString& c : categories)
        facetArr.append(QJsonArray{QStringLiteral("categories:") + c});
    if (!gameVersions.isEmpty()) {
        QJsonArray verGroup;
        for (const QString& v : gameVersions)
            verGroup.append(QStringLiteral("versions:") + v);
        facetArr.append(verGroup);
    }
    QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
    QUrlQuery params;
    if (!query.isEmpty())
        params.addQueryItem(QStringLiteral("query"), query);
    params.addQueryItem(QStringLiteral("facets"),
                        QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
    params.addQueryItem(QStringLiteral("offset"), QString::number(offset));
    params.addQueryItem(QStringLiteral("limit"), QString::number(limit));
    params.addQueryItem(QStringLiteral("index"), QStringLiteral("downloads"));
    url.setQuery(params);
    m_fetchEngine->getJson(url.toString(), true,
        [](int, const QByteArray&) { /* 只进缓存，丢弃结果 */ },
        [](const QString&) { /* 静默 */ });
}

void ResourceBackend::prefetchResourcepacks(const QString& query, const QString& gameVersion,
    const QStringList& categories, int offset, int limit, const QString& source)
{
    if (!m_fetchEngine || sourceIsCfOnly(source)) return;
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:resourcepack")});
    if (!gameVersion.isEmpty())
        facetArr.append(QJsonArray{QStringLiteral("versions:") + gameVersion});
    for (const QString& c : categories)
        facetArr.append(QJsonArray{QStringLiteral("categories:") + c});
    QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
    QUrlQuery params;
    if (!query.isEmpty())
        params.addQueryItem(QStringLiteral("query"), query);
    params.addQueryItem(QStringLiteral("facets"),
                        QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
    params.addQueryItem(QStringLiteral("offset"), QString::number(offset));
    params.addQueryItem(QStringLiteral("limit"), QString::number(limit));
    params.addQueryItem(QStringLiteral("index"), QStringLiteral("downloads"));
    url.setQuery(params);
    m_fetchEngine->getJson(url.toString(), true,
        [](int, const QByteArray&) { /* 只进缓存，丢弃结果 */ },
        [](const QString&) { /* 静默 */ });
}

QVariantMap ResourceBackend::getModCategories()
{
    QVariantMap map;
    map[QStringLiteral("adventure")] = tr("冒险类");
    map[QStringLiteral("cursed")] = tr("猎奇诡异类");
    map[QStringLiteral("decoration")] = tr("装饰类");
    map[QStringLiteral("economy")] = tr("经济系统类");
    map[QStringLiteral("equipment")] = tr("装备武器类");
    map[QStringLiteral("food")] = tr("食物食材类");
    map[QStringLiteral("game-mechanics")] = tr("游戏机制类");
    map[QStringLiteral("library")] = tr("前置依赖库");
    map[QStringLiteral("magic")] = tr("魔法类");
    map[QStringLiteral("management")] = tr("管理辅助类");
    map[QStringLiteral("minigame")] = tr("迷你小游戏类");
    map[QStringLiteral("mobs")] = tr("生物怪物类");
    map[QStringLiteral("optimization")] = tr("性能优化类");
    map[QStringLiteral("social")] = tr("社交交互类");
    map[QStringLiteral("storage")] = tr("仓储存储类");
    map[QStringLiteral("technology")] = tr("科技工业类");
    map[QStringLiteral("transportation")] = tr("交通载具类");
    map[QStringLiteral("utility")] = tr("实用工具类");
    map[QStringLiteral("world-generation")] = tr("世界生成类");
    return map;
}

void ResourceBackend::searchShadersEx(
    const QString& query, const QStringList& gameVersions,
    const QStringList& categories, const QStringList& performance,
    const QStringList& loader, int offset, int limit, const QString& source)
{
    // ═══ 池子架构（对齐 主流启动器）═══
    const QString key = query + QLatin1Char('|') + gameVersions.join(QLatin1Char(','))
                      + QLatin1Char('|') + categories.join(QLatin1Char(','))
                      + QLatin1Char('|') + performance.join(QLatin1Char(','))
                      + QLatin1Char('|') + loader.join(QLatin1Char(','))
                      + QLatin1Char('|') + source;
    m_shaderSearchPage = limit > 0 ? offset / limit : 0;
    m_shaderSearchLimit = limit;
    m_shaderSearchQuery = query;
    m_shaderSearchVersions = gameVersions;
    m_shaderSearchCats = categories;
    m_shaderSearchPerf = performance;
    m_shaderSearchLoader = loader;
    m_shaderSearchSource = source;

    // 空池 + 无在途请求 = 上一轮什么都没拿到（失败或 0 条）：重试必须重置游标
    // （否则「重新加载」不发请求；判据变更理由见 searchModsEx）
    if (key != m_shaderSearchKey
        || (m_shaderPool.isEmpty() && m_shaderPending == 0)) {
        ++m_shaderGen;   // 新搜索代次：旧响应全部作废
        m_shaderSearchKey = key;
        m_shaderPending = 0;
        m_shaderPool.clear();
        m_shaderMrAll.clear();
        m_shaderCfAll.clear();
        m_shaderMrOffset = 0;
        m_shaderCfOffset = 0;
        m_shaderMrMore = true;
        m_shaderCfMore = true;
        m_shaderFallbackUsed = false;
        m_shaderShownCount = 0;
        m_shaderFail = SearchFailure{};   // D11：新代次，失败归因清零
        emit logMessage(tr("[池子] 光影搜索重置: offset=%1 limit=%2").arg(offset).arg(limit));
    }
    ensureShaderPool();
}

// 池子驱动：光影双源续拉 + 合并 + 发信号
void ResourceBackend::ensureShaderPool()
{
    const int need = (m_shaderSearchPage + 1) * m_shaderSearchLimit;
    if (m_shaderPending > 0) return;
    if (m_shaderPool.size() >= need || (!m_shaderMrMore && !m_shaderCfMore)) {
        emitShaderPool();
        return;
    }

    const int gen = m_shaderGen;
    const QString& query = m_shaderSearchQuery;
    const QStringList& gameVersions = m_shaderSearchVersions;
    const QStringList& categories = m_shaderSearchCats;
    const QStringList& performance = m_shaderSearchPerf;
    const QStringList& loader = m_shaderSearchLoader;
    const QString& source = m_shaderSearchSource;
    const bool cfOnly = sourceIsCfOnly(source);
    const bool mrOnly = sourceIsMrOnly(source);

    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:shader")});
    for (const QString& c : categories)
        facetArr.append(QJsonArray{QStringLiteral("categories:") + c});
    for (const QString& p : performance)
        facetArr.append(QJsonArray{QStringLiteral("categories:") + p});
    for (const QString& l : loader)
        facetArr.append(QJsonArray{QStringLiteral("categories:") + l});
    if (!gameVersions.isEmpty()) {
        QJsonArray verGroup;
        for (const QString& v : gameVersions)
            verGroup.append(QStringLiteral("versions:") + v);
        facetArr.append(verGroup);
    }

    m_shaderPending = 0;
    m_modMgr->setBusy(true);

    if (!mrOnly && m_shaderMrMore) {
        QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
        QUrlQuery params;
        if (!query.isEmpty())
            params.addQueryItem(QStringLiteral("query"), query);
        params.addQueryItem(QStringLiteral("facets"),
                            QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
        params.addQueryItem(QStringLiteral("offset"), QString::number(m_shaderMrOffset));
        params.addQueryItem(QStringLiteral("limit"), QString::number(m_shaderSearchLimit));
        params.addQueryItem(QStringLiteral("index"), query.isEmpty() ? QStringLiteral("downloads") : QStringLiteral("relevance"));
        url.setQuery(params);
        ++m_shaderPending;
        const auto onMrOk = [this, gen, url](int status, const QByteArray& body) {
            if (gen != m_shaderGen) return;
            if (status == 200) {
                int totalHits = 0;
                QJsonArray results = m_modMgr->parseSearchResponse(body, totalHits);
                if (totalHits == 0 && results.isEmpty() && !m_shaderFallbackUsed) {
                    m_shaderFallbackUsed = true;
                    emit logMessage(tr("光影镜像返回空(异常)，降级官方 API"));
                    QUrl fbUrl = url;
                    fbUrl.setHost(QStringLiteral("api.modrinth.com"));
                    fbUrl.setPath(QStringLiteral("/v2/search"));
                    fbUrl.setScheme(QStringLiteral("https"));
                    const auto onFbOk = [this, gen](int s2, const QByteArray& b2) {
                        if (gen != m_shaderGen) return;
                        if (s2 == 200) {
                            int t2 = 0;
                            QJsonArray r2 = m_modMgr->parseSearchResponse(b2, t2);
                            m_shaderMrAll.append(parseSearchResponseItems(r2));
                            m_shaderMrOffset += r2.size();
                            m_shaderMrMore = m_shaderMrOffset < t2;
                            ++m_shaderFail.sourceOk;   // D11：请求是通的（哪怕 0 条）
                            emit logMessage(tr("光影官方降级成功: +%1 条").arg(r2.size()));
                        } else {
                            m_shaderMrMore = false;
                            emit logMessage(tr("光影官方降级失败: HTTP %1").arg(s2));
                            noteFail(m_shaderFail, QStringLiteral("Modrinth"), FailWhy::BothDead, QString(), s2);
                        }
                        onShaderSourceDone(gen);
                    };
                    const auto onFbFail = [this, gen](const QString& e2) {
                        if (gen != m_shaderGen) return;
                        m_shaderMrMore = false;
                        emit logMessage(tr("光影官方降级网络错误: %1").arg(e2));
                        noteFail(m_shaderFail, QStringLiteral("Modrinth"), FailWhy::BothDead, e2);
                        onShaderSourceDone(gen);
                    };
                    if (m_fetchEngine)
                        m_fetchEngine->getJson(fbUrl.toString(), true, onFbOk, onFbFail);
                    else
                        HttpClient::instance().get(fbUrl.toString(), onFbOk, onFbFail);
                    return;
                }
                m_shaderMrAll.append(parseSearchResponseItems(results));
                m_shaderMrOffset += results.size();
                m_shaderMrMore = m_shaderMrOffset < totalHits;
                ++m_shaderFail.sourceOk;   // D11：2xx 应答（含 0 条）→ 不是失败态
            } else {
                m_shaderMrMore = false;
                emit logMessage(tr("光影搜索失败: HTTP %1").arg(status));
                noteFail(m_shaderFail, QStringLiteral("Modrinth"), FailWhy::Http, QString(), status);
            }
            onShaderSourceDone(gen);
        };
        const auto onMrFail = [this, gen](const QString& error) {
            if (gen != m_shaderGen) return;
            m_shaderMrMore = false;
            emit logMessage(tr("光影搜索网络错误: %1").arg(error));
            noteFail(m_shaderFail, QStringLiteral("Modrinth"), FailWhy::Net, error);
            onShaderSourceDone(gen);
        };
        if (m_fetchEngine)
            m_fetchEngine->getJson(url.toString(), true, onMrOk, onMrFail);
        else
            HttpClient::instance().get(url.toString(), onMrOk, onMrFail);
    }

    // ── CurseForge 光影（仅支持 gameVersion+loader；categories/performance 为
    //    Modrinth 独占筛选 → 激活时跳过 CF，避免 CF 结果绕过筛选混入）──
    if (!cfOnly && m_cfApi && m_shaderCfMore && categories.isEmpty() && performance.isEmpty()) {
        ++m_shaderPending;
        m_cfApi->search(6552, query, 0,
                        gameVersions.isEmpty() ? QString() : gameVersions.first(),
                        loader.isEmpty() ? QString() : loader.first(),
                        m_shaderCfOffset, m_shaderSearchLimit,
            [this, gen](const QVariantList& items, int total) {
                if (gen != m_shaderGen) return;
                m_shaderCfAll.append(items);
                m_shaderCfOffset += items.size();
                m_shaderCfMore = m_shaderCfOffset < total;
                ++m_shaderFail.sourceOk;   // D11
                onShaderSourceDone(gen);
            },
            [this, gen](const QString& err) {
                if (gen != m_shaderGen) return;
                m_shaderCfMore = false;
                emit logMessage(tr("CurseForge 光影搜索失败: %1").arg(err));
                noteFail(m_shaderFail, QStringLiteral("CurseForge"), FailWhy::Net, err);
                onShaderSourceDone(gen);
            });
    }

    if (m_shaderPending == 0) {
        emitShaderPool();
    } else {
        // 8s 只发已到的数据、不清计数；25s 才认定失联（理由同 ensureModPool）
        QTimer::singleShot(8000, this, [this, gen]() {
            if (gen != m_shaderGen) return;
            if (m_shaderPending > 0) emitShaderPool();
        });
        QTimer::singleShot(25000, this, [this, gen]() {
            if (gen != m_shaderGen) return;
            if (m_shaderPending > 0) {
                emit logMessage(tr("[池子] 光影有源 25s 未返回，结束等待"));
                m_shaderFail.timedOut = true;   // D11：有源失联
                m_shaderPending = 0;
                emitShaderPool();
            }
        });
    }
}

void ResourceBackend::onShaderSourceDone(int gen)
{
    if (gen != m_shaderGen) return;
    if (m_shaderPending > 0) --m_shaderPending;
    m_modMgr->setBusy(false);
    // 2026-11-06：取消"冻结区"，改为全池全局排序。
    // 原因：双源速度差极大（实测 Modrinth 1.0s / CurseForge 5.2s）。旧逻辑在第一源回来时就把
    // 前 N 条冻结，CF 的头部高下载项只能落到冻结区之后 → 第 2/3 页出现"比第 1 页下载量还高"的条目，
    // 就是用户看到的"顺序错乱"。现在任何合并都按同一加权规则全局重排；已显示的页在慢源回包后会
    // 被纠正一次（此时加载条仍在跑，观感是"加载完成后顺序正确"而不是"翻页后突然冒出高分条目"）。
    const QVariantList mergedPool = mergeDedupSorted(m_shaderMrAll, m_shaderCfAll, 2.5);
    const int frozenCount = m_shaderPool.size();   // 仅用于日志（旧冻结区条数），不再参与排序
    m_shaderPool = mergedPool;
    emit logMessage(tr("[池子] 光影合并: 冻结 %1 + 候选 %2 → 池 %3 条")
                        .arg(frozenCount).arg(m_shaderPool.size() - frozenCount).arg(m_shaderPool.size()));
    const int need = (m_shaderSearchPage + 1) * m_shaderSearchLimit;
    if (m_shaderPool.size() >= need || (!m_shaderMrMore && !m_shaderCfMore)) {
        // 已够当前页（或双源耗尽）→ 立刻发；慢源的回包稍后会静默并入池子再发一次，
        // 不再"等两个源都回"（旧行为：慢源把首屏拖到 8s 兜底才显示）。
        emitShaderPool();
        return;
    }
    if (m_shaderPending == 0)
        ensureShaderPool();
}

void ResourceBackend::emitShaderPool()
{
    m_modMgr->setBusy(false);
    const int shown = (m_shaderSearchPage + 1) * m_shaderSearchLimit;
    if (shown > m_shaderShownCount)
        m_shaderShownCount = qMin(shown, m_shaderPool.size());
    emit shaderSearchResultsReady(m_shaderPool);
    const QString failText = takeSearchFailure(QStringLiteral("shader"), m_shaderFail,
                                               m_shaderPool.isEmpty(), m_shaderPending);
    if (!failText.isEmpty()) emit resourceSearchFailed(QStringLiteral("shader"), failText);
}


// ============================================================
// Public Slots — Download
// ============================================================

void ResourceBackend::downloadMod(const QString& slug, const QString& gameVersion, const QString& minecraftDir)
{
    if (m_downloading) {
        emit logMessage(tr("已有下载任务进行中"));
        return;
    }

    m_downloading = true;
    emit downloadStateChanged();

    QString destDir = minecraftDir.isEmpty() ? m_minecraftDir : minecraftDir;
    emit logMessage(tr("正在查找 %1 MC%2 的最新版本...").arg(slug, gameVersion));
    m_modMgr->downloadMod(slug, gameVersion, QStringLiteral("fabric"), destDir,
                          QStringLiteral("mods"));
}

void ResourceBackend::downloadShader(const QString& slug, const QString& gameVersion, const QString& minecraftDir)
{
    if (m_downloading) {
        emit logMessage(tr("已有下载任务进行中"));
        return;
    }

    m_downloading = true;
    emit downloadStateChanged();

    QString destDir = minecraftDir.isEmpty() ? m_minecraftDir : minecraftDir;
    emit logMessage(tr("正在查找 %1 MC%2 的最新版本...").arg(slug, gameVersion));
    m_modMgr->downloadShader(slug, gameVersion, destDir);
}

void ResourceBackend::searchResourcepacks(const QString& query, const QString& gameVersion, int offset, const QStringList& categories, const QString& source)
{
    // ═══ 池子架构（对齐 主流启动器）═══
    const QString key = query + QLatin1Char('|') + gameVersion + QLatin1Char('|')
                      + categories.join(QLatin1Char(',')) + QLatin1Char('|') + source;
    m_rpSearchPage = 20 > 0 ? offset / 20 : 0;
    m_rpSearchLimit = 20;
    m_rpSearchQuery = query;
    m_rpSearchVersion = gameVersion;
    m_rpSearchCats = categories;
    m_rpSearchSource = source;

    // 空池 + 无在途请求 = 上一轮什么都没拿到（失败或 0 条）：重试必须重置游标（见 searchModsEx）。
    // 资源包这里尤其容易踩：选了分类时 CF 侧整体跳过，m_rpCfMore 恒为 true，旧判据必然不触发。
    if (key != m_rpSearchKey
        || (m_rpPool.isEmpty() && m_rpPending == 0)) {
        ++m_rpGen;   // 新搜索代次：旧响应全部作废
        m_rpSearchKey = key;
        m_rpPending = 0;
        m_rpPool.clear();
        m_rpMrAll.clear();
        m_rpCfAll.clear();
        m_rpMrOffset = 0;
        m_rpCfOffset = 0;
        m_rpMrMore = true;
        m_rpCfMore = true;
        m_rpFallbackUsed = false;
        m_rpShownCount = 0;
        m_rpFail = SearchFailure{};   // D11：新代次，失败归因清零
        emit logMessage(tr("[池子] 资源包搜索重置: offset=%1").arg(offset));
    }
    ensureRpPool();
}

void ResourceBackend::ensureRpPool()
{
    const int need = (m_rpSearchPage + 1) * m_rpSearchLimit;
    if (m_rpPending > 0) return;
    if (m_rpPool.size() >= need || (!m_rpMrMore && !m_rpCfMore)) {
        emitRpPool();
        return;
    }

    const int gen = m_rpGen;
    const QString& query = m_rpSearchQuery;
    const QString& gameVersion = m_rpSearchVersion;
    const QStringList& categories = m_rpSearchCats;
    const QString& source = m_rpSearchSource;
    const bool cfOnly = sourceIsCfOnly(source);
    const bool mrOnly = sourceIsMrOnly(source);

    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:resourcepack")});
    if (!gameVersion.isEmpty())
        facetArr.append(QJsonArray{QStringLiteral("versions:") + gameVersion});
    for (const QString& c : categories)
        facetArr.append(QJsonArray{QStringLiteral("categories:") + c});

    m_rpPending = 0;
    m_modMgr->setBusy(true);

    if (!mrOnly && m_rpMrMore) {
        QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
        QUrlQuery params;
        if (!query.isEmpty())
            params.addQueryItem(QStringLiteral("query"), query);
        params.addQueryItem(QStringLiteral("facets"), QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
        params.addQueryItem(QStringLiteral("offset"), QString::number(m_rpMrOffset));
        params.addQueryItem(QStringLiteral("limit"), QString::number(m_rpSearchLimit));
        params.addQueryItem(QStringLiteral("index"), query.isEmpty() ? QStringLiteral("downloads") : QStringLiteral("relevance"));
        url.setQuery(params);
        ++m_rpPending;
        const auto onRpOk = [this, gen, url](int status, const QByteArray& body) {
            if (gen != m_rpGen) return;
            if (status == 200) {
                int total = 0;
                QJsonArray hits = m_modMgr->parseSearchResponse(body, total);
                if (total == 0 && hits.isEmpty() && !m_rpFallbackUsed) {
                    m_rpFallbackUsed = true;
                    emit logMessage(tr("[RP] 镜像返回空(异常)，降级官方 API"));
                    QUrl fbUrl = url;
                    fbUrl.setHost(QStringLiteral("api.modrinth.com"));
                    fbUrl.setPath(QStringLiteral("/v2/search"));
                    fbUrl.setScheme(QStringLiteral("https"));
                    const auto onFbOk = [this, gen](int s2, const QByteArray& b2) {
                        if (gen != m_rpGen) return;
                        if (s2 == 200) {
                            int t2 = 0;
                            QJsonArray r2 = m_modMgr->parseSearchResponse(b2, t2);
                            QVariantList l2;
                            for (const QJsonValue& item : r2) {
                                const QJsonObject obj = item.toObject();
                                QVariantMap entry;
                                entry[QStringLiteral("slug")]      = obj[QStringLiteral("slug")].toString();
                                entry[QStringLiteral("title")]     = obj[QStringLiteral("title")].toString();
                                entry[QStringLiteral("desc")]      = obj[QStringLiteral("description")].toString();
                                entry[QStringLiteral("icon")]      = obj[QStringLiteral("iconUrl")].toString();
                                entry[QStringLiteral("downloads")] = obj[QStringLiteral("downloads")].toInt();
                                entry[QStringLiteral("author")]    = obj[QStringLiteral("author")].toString();
                                entry[QStringLiteral("updated")]   = obj[QStringLiteral("updated")].toString();
                                entry[QStringLiteral("source")]    = QStringLiteral("Modrinth");
                                entry[QStringLiteral("categories")]  = QVariantList{};
                                entry[QStringLiteral("features")]    = QVariantList{};
                                entry[QStringLiteral("resolutions")] = QVariantList{};
                                l2.append(entry);
                            }
                            m_rpMrAll.append(l2);
                            m_rpMrOffset += l2.size();
                            m_rpMrMore = m_rpMrOffset < t2;
                            ++m_rpFail.sourceOk;   // D11：请求是通的（哪怕 0 条）
                            emit logMessage(tr("[RP] 官方降级成功: +%1 条").arg(l2.size()));
                        } else {
                            m_rpMrMore = false;
                            emit logMessage(tr("[RP] 官方降级失败: HTTP %1").arg(s2));
                            noteFail(m_rpFail, QStringLiteral("Modrinth"), FailWhy::BothDead, QString(), s2);
                        }
                        onRpSourceDone(gen);
                    };
                    const auto onFbFail = [this, gen](const QString& e2) {
                        if (gen != m_rpGen) return;
                        m_rpMrMore = false;
                        emit logMessage(tr("[RP] 官方降级网络错误: %1").arg(e2));
                        noteFail(m_rpFail, QStringLiteral("Modrinth"), FailWhy::BothDead, e2);
                        onRpSourceDone(gen);
                    };
                    if (m_fetchEngine)
                        m_fetchEngine->getJson(fbUrl.toString(), true, onFbOk, onFbFail);
                    else
                        HttpClient::instance().get(fbUrl.toString(), onFbOk, onFbFail);
                    return;
                }
                // 与 onResourcepackSearchCompleted 相同的字段转换
                QVariantList list;
                for (const QJsonValue& item : hits) {
                    const QJsonObject obj = item.toObject();
                    QVariantMap entry;
                    entry[QStringLiteral("slug")]      = obj[QStringLiteral("slug")].toString();
                    entry[QStringLiteral("title")]     = obj[QStringLiteral("title")].toString();
                    entry[QStringLiteral("desc")]      = obj[QStringLiteral("description")].toString();
                    entry[QStringLiteral("icon")]      = obj[QStringLiteral("iconUrl")].toString();
                    entry[QStringLiteral("downloads")] = obj[QStringLiteral("downloads")].toInt();
                    entry[QStringLiteral("author")]    = obj[QStringLiteral("author")].toString();
                    entry[QStringLiteral("updated")]   = obj[QStringLiteral("updated")].toString();
                    entry[QStringLiteral("source")]    = QStringLiteral("Modrinth");
                    QStringList catList, featList, resList;
                    for (const QJsonValue& cv : obj[QStringLiteral("categories")].toArray())
                        catList.append(cv.toString());
                    for (const QJsonValue& fv : obj[QStringLiteral("features")].toArray())
                        featList.append(fv.toString());
                    for (const QJsonValue& rv : obj[QStringLiteral("resolutions")].toArray())
                        resList.append(rv.toString());
                    entry[QStringLiteral("categories")]  = catList;
                    entry[QStringLiteral("features")]    = featList;
                    entry[QStringLiteral("resolutions")] = resList;
                    list.append(entry);
                }
                m_rpMrAll.append(list);
                m_rpMrOffset += list.size();
                m_rpMrMore = m_rpMrOffset < total;
                ++m_rpFail.sourceOk;   // D11：2xx 应答（含 0 条）→ 不是失败态
            } else {
                m_rpMrMore = false;
                emit logMessage(tr("[RP] Modrinth 搜索失败: HTTP %1").arg(status));
                noteFail(m_rpFail, QStringLiteral("Modrinth"), FailWhy::Http, QString(), status);
            }
            onRpSourceDone(gen);
        };
        const auto onRpFail = [this, gen](const QString& error) {
            if (gen != m_rpGen) return;
            m_rpMrMore = false;
            emit logMessage(tr("[RP] Modrinth 网络错误: %1").arg(error));
            noteFail(m_rpFail, QStringLiteral("Modrinth"), FailWhy::Net, error);
            onRpSourceDone(gen);
        };
        if (m_fetchEngine)
            m_fetchEngine->getJson(url.toString(), true, onRpOk, onRpFail);
        else
            HttpClient::instance().get(url.toString(), onRpOk, onRpFail);
    }

    // ── CurseForge 资源包（CF 搜索仅支持 gameVersion，categoryId 恒 0；
    //    分类/特性/分辨率筛选为 Modrinth 独占 → 激活时跳过 CF）──
    if (!cfOnly && m_cfApi && m_rpCfMore && categories.isEmpty()) {
        ++m_rpPending;
        m_cfApi->search(12, query, 0, gameVersion, QString(), m_rpCfOffset, m_rpSearchLimit,
            [this, gen](const QVariantList& items, int total) {
                if (gen != m_rpGen) return;
                m_rpCfAll.append(items);
                m_rpCfOffset += items.size();
                m_rpCfMore = m_rpCfOffset < total;
                ++m_rpFail.sourceOk;   // D11
                onRpSourceDone(gen);
            },
            [this, gen](const QString& err) {
                if (gen != m_rpGen) return;
                m_rpCfMore = false;
                emit logMessage(tr("[RP] CurseForge 搜索失败: %1").arg(err));
                noteFail(m_rpFail, QStringLiteral("CurseForge"), FailWhy::Net, err);
                onRpSourceDone(gen);
            });
    }

    if (m_rpPending == 0) {
        emitRpPool();
    } else {
        // 8s 只发已到的数据、不清计数；25s 才认定失联（理由同 ensureModPool）
        QTimer::singleShot(8000, this, [this, gen]() {
            if (gen != m_rpGen) return;
            if (m_rpPending > 0) emitRpPool();
        });
        QTimer::singleShot(25000, this, [this, gen]() {
            if (gen != m_rpGen) return;
            if (m_rpPending > 0) {
                emit logMessage(tr("[池子] 资源包有源 25s 未返回，结束等待"));
                m_rpFail.timedOut = true;   // D11：有源失联
                m_rpPending = 0;
                emitRpPool();
            }
        });
    }
}

void ResourceBackend::onRpSourceDone(int gen)
{
    if (gen != m_rpGen) return;
    if (m_rpPending > 0) --m_rpPending;
    m_modMgr->setBusy(false);
    // 2026-11-06：取消"冻结区"，改为全池全局排序。
    // 原因：双源速度差极大（实测 Modrinth 1.0s / CurseForge 5.2s）。旧逻辑在第一源回来时就把
    // 前 N 条冻结，CF 的头部高下载项只能落到冻结区之后 → 第 2/3 页出现"比第 1 页下载量还高"的条目，
    // 就是用户看到的"顺序错乱"。现在任何合并都按同一加权规则全局重排；已显示的页在慢源回包后会
    // 被纠正一次（此时加载条仍在跑，观感是"加载完成后顺序正确"而不是"翻页后突然冒出高分条目"）。
    const QVariantList mergedPool = mergeDedupSorted(m_rpMrAll, m_rpCfAll, 2.5);
    const int frozenCount = m_rpPool.size();   // 仅用于日志（旧冻结区条数），不再参与排序
    m_rpPool = mergedPool;
    emit logMessage(tr("[池子] 资源包合并: 冻结 %1 + 候选 %2 → 池 %3 条")
                        .arg(frozenCount).arg(m_rpPool.size() - frozenCount).arg(m_rpPool.size()));
    const int need = (m_rpSearchPage + 1) * m_rpSearchLimit;
    if (m_rpPool.size() >= need || (!m_rpMrMore && !m_rpCfMore)) {
        // 已够当前页（或双源耗尽）→ 立刻发；慢源的回包稍后会静默并入池子再发一次，
        // 不再"等两个源都回"（旧行为：慢源把首屏拖到 8s 兜底才显示）。
        emitRpPool();
        return;
    }
    if (m_rpPending == 0)
        ensureRpPool();
}

void ResourceBackend::emitRpPool()
{
    m_modMgr->setBusy(false);
    const int shown = (m_rpSearchPage + 1) * m_rpSearchLimit;
    if (shown > m_rpShownCount)
        m_rpShownCount = qMin(shown, m_rpPool.size());
    emit resourcepackSearchCompleted(m_rpPool, m_rpPool.size());
    // D11：空池 + 无源成功应答 → 失败态；旧的 resourcepackSearchFailed 壳信号一并接上
    const QString failText = takeSearchFailure(QStringLiteral("resourcepack"), m_rpFail,
                                               m_rpPool.isEmpty(), m_rpPending);
    if (!failText.isEmpty()) {
        emit resourceSearchFailed(QStringLiteral("resourcepack"), failText);
        emit resourcepackSearchFailed(failText);   // 旧壳信号：语义相同，保住既有接线
    }
}


// ═══════════════════════════════════════════════════════════
// 整合包双源搜索（Modrinth project_type:modpack + CF classId=4471）
// 池子架构与 Mod/Shader/RP 完全一致：双源累积成池 → 去重加权混排 →
// QML 按页切片；每次合并都对全池按同一加权规则重排。
// ═══════════════════════════════════════════════════════════

void ResourceBackend::searchModpacksEx(const QString& query, const QString& loader,
    const QString& category, const QStringList& gameVersions,
    int page, int limit, const QString& source)
{
    const QString key = query + QLatin1Char('|') + loader + QLatin1Char('|') + category
                      + QLatin1Char('|') + gameVersions.join(QLatin1Char(','))
                      + QLatin1Char('|') + source;
    m_packSearchPage = limit > 0 ? page / limit : 0;
    m_packSearchLimit = limit;
    m_packSearchQuery = query;
    m_packSearchLoader = loader;
    m_packSearchCategory = category;
    m_packSearchVersions = gameVersions;
    m_packSearchSource = source;

    // 空池 + 无在途请求 = 上一轮什么都没拿到（失败或 0 条）：重试必须重置游标（见 searchModsEx）
    if (key != m_packSearchKey
        || (m_packPool.isEmpty() && m_packPending == 0)) {
        ++m_packGen;
        m_packSearchKey = key;
        m_packPending = 0;
        m_packPool.clear();
        m_packMrAll.clear();
        m_packCfAll.clear();
        m_packMrOffset = 0;
        m_packCfOffset = 0;
        m_packMrMore = true;
        m_packCfMore = true;
        m_packFallbackUsed = false;
        m_packShownCount = 0;
        m_packFail = SearchFailure{};   // D11：新代次，失败归因清零
        emit logMessage(tr("[池子] 整合包搜索重置: q=%1 loader=%2 cat=%3")
            .arg(query).arg(loader).arg(category));
    }
    ensurePackPool();
}

void ResourceBackend::ensurePackPool()
{
    const int need = (m_packSearchPage + 1) * m_packSearchLimit;
    if (m_packPending > 0) return;
    if (m_packPool.size() >= need || (!m_packMrMore && !m_packCfMore)) {
        emitPackPool();
        return;
    }

    const int gen = m_packGen;
    const QString& query = m_packSearchQuery;
    const QString& loader = m_packSearchLoader;
    const QString& category = m_packSearchCategory;
    const QStringList& gameVersions = m_packSearchVersions;
    const QString& source = m_packSearchSource;
    const bool cfOnly = sourceIsCfOnly(source);
    const bool mrOnly = sourceIsMrOnly(source);

    // ── Modrinth：project_type:modpack + 加载器/分类/版本 facets ──
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:modpack")});
    if (!category.isEmpty() && !CfApi::isCfCategory(category))
        facetArr.append(QJsonArray{QStringLiteral("categories:") + category});
    if (!loader.isEmpty())
        facetArr.append(QJsonArray{QStringLiteral("categories:") + loader});
    if (!gameVersions.isEmpty()) {
        QJsonArray verGroup;
        for (const QString& v : gameVersions)
            verGroup.append(QStringLiteral("versions:") + v);
        facetArr.append(verGroup);
    }

    m_packPending = 0;
    m_modMgr->setBusy(true);

    if (!mrOnly && m_packMrMore) {
        QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
        QUrlQuery params;
        if (!query.isEmpty())
            params.addQueryItem(QStringLiteral("query"), query);
        params.addQueryItem(QStringLiteral("facets"),
                            QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
        params.addQueryItem(QStringLiteral("offset"), QString::number(m_packMrOffset));
        params.addQueryItem(QStringLiteral("limit"), QString::number(m_packSearchLimit));
        params.addQueryItem(QStringLiteral("index"), query.isEmpty() ? QStringLiteral("downloads") : QStringLiteral("relevance"));
        url.setQuery(params);
        ++m_packPending;
        const auto onMrOk = [this, gen, url](int status, const QByteArray& body) {
            if (gen != m_packGen) return;
            if (status == 200) {
                int totalHits = 0;
                QJsonArray results = m_modMgr->parseSearchResponse(body, totalHits);
                if (totalHits == 0 && results.isEmpty() && !m_packFallbackUsed) {
                    m_packFallbackUsed = true;
                    emit logMessage(tr("整合包镜像返回空(异常)，降级官方 API"));
                    QUrl fbUrl = url;
                    fbUrl.setHost(QStringLiteral("api.modrinth.com"));
                    fbUrl.setPath(QStringLiteral("/v2/search"));
                    fbUrl.setScheme(QStringLiteral("https"));
                    const auto onFbOk = [this, gen](int s2, const QByteArray& b2) {
                        if (gen != m_packGen) return;
                        if (s2 == 200) {
                            int t2 = 0;
                            QJsonArray r2 = m_modMgr->parseSearchResponse(b2, t2);
                            m_packMrAll.append(parseSearchResponseItems(r2));
                            m_packMrOffset += r2.size();
                            m_packMrMore = m_packMrOffset < t2;
                            ++m_packFail.sourceOk;   // D11：请求是通的（哪怕 0 条）
                            emit logMessage(tr("整合包官方降级成功: +%1 条").arg(r2.size()));
                        } else {
                            m_packMrMore = false;
                            emit logMessage(tr("整合包官方降级失败: HTTP %1").arg(s2));
                            noteFail(m_packFail, QStringLiteral("Modrinth"), FailWhy::BothDead, QString(), s2);
                        }
                        onPackSourceDone(gen);
                    };
                    const auto onFbFail = [this, gen](const QString& e2) {
                        if (gen != m_packGen) return;
                        m_packMrMore = false;
                        emit logMessage(tr("整合包官方降级网络错误: %1").arg(e2));
                        noteFail(m_packFail, QStringLiteral("Modrinth"), FailWhy::BothDead, e2);
                        onPackSourceDone(gen);
                    };
                    if (m_fetchEngine)
                        m_fetchEngine->getJson(fbUrl.toString(), true, onFbOk, onFbFail);
                    else
                        HttpClient::instance().get(fbUrl.toString(), onFbOk, onFbFail);
                    return;
                }
                m_packMrAll.append(parseSearchResponseItems(results));
                m_packMrOffset += results.size();
                m_packMrMore = m_packMrOffset < totalHits;
                ++m_packFail.sourceOk;   // D11：2xx 应答（含 0 条）→ 不是失败态
            } else {
                m_packMrMore = false;
                emit logMessage(tr("整合包 Modrinth 搜索失败: HTTP %1").arg(status));
                noteFail(m_packFail, QStringLiteral("Modrinth"), FailWhy::Http, QString(), status);
            }
            onPackSourceDone(gen);
        };
        const auto onMrFail = [this, gen](const QString& error) {
            if (gen != m_packGen) return;
            m_packMrMore = false;
            emit logMessage(tr("整合包 Modrinth 网络错误: %1").arg(error));
            noteFail(m_packFail, QStringLiteral("Modrinth"), FailWhy::Net, error);
            onPackSourceDone(gen);
        };
        if (m_fetchEngine)
            m_fetchEngine->getJson(url.toString(), true, onMrOk, onMrFail);
        else
            HttpClient::instance().get(url.toString(), onMrOk, onMrFail);
    }

    // ── CurseForge：classId=4471（分类/加载器/版本均有效，实测）──
    if (!cfOnly && m_cfApi && m_packCfMore) {
        ++m_packPending;
        m_cfApi->search(4471, query, CfApi::cfCategoryId(category),
                        gameVersions.isEmpty() ? QString() : gameVersions.first(),
                        loader, m_packCfOffset, m_packSearchLimit,
            [this, gen](const QVariantList& items, int total) {
                if (gen != m_packGen) return;
                m_packCfAll.append(items);
                m_packCfOffset += items.size();
                m_packCfMore = m_packCfOffset < total;
                ++m_packFail.sourceOk;   // D11
                onPackSourceDone(gen);
            },
            [this, gen](const QString& err) {
                if (gen != m_packGen) return;
                m_packCfMore = false;
                emit logMessage(tr("整合包 CurseForge 搜索失败: %1").arg(err));
                noteFail(m_packFail, QStringLiteral("CurseForge"), FailWhy::Net, err);
                onPackSourceDone(gen);
            });
    }

    if (m_packPending == 0) {
        emitPackPool();
    } else {
        // 8s 只发已到的数据、不清计数；25s 才认定失联（理由同 ensureModPool）
        QTimer::singleShot(8000, this, [this, gen]() {
            if (gen != m_packGen) return;
            if (m_packPending > 0) emitPackPool();
        });
        QTimer::singleShot(25000, this, [this, gen]() {
            if (gen != m_packGen) return;
            if (m_packPending > 0) {
                emit logMessage(tr("[池子] 整合包有源 25s 未返回，结束等待"));
                m_packFail.timedOut = true;   // D11：有源失联
                m_packPending = 0;
                emitPackPool();
            }
        });
    }
}

void ResourceBackend::onPackSourceDone(int gen)
{
    if (gen != m_packGen) return;
    if (m_packPending > 0) --m_packPending;
    m_modMgr->setBusy(false);

    // 2026-11-06：取消"冻结区"，改为全池全局排序。
    // 原因：双源速度差极大（实测 Modrinth 1.0s / CurseForge 5.2s）。旧逻辑在第一源回来时就把
    // 前 N 条冻结，CF 的头部高下载项只能落到冻结区之后 → 第 2/3 页出现"比第 1 页下载量还高"的条目，
    // 就是用户看到的"顺序错乱"。现在任何合并都按同一加权规则全局重排；已显示的页在慢源回包后会
    // 被纠正一次（此时加载条仍在跑，观感是"加载完成后顺序正确"而不是"翻页后突然冒出高分条目"）。
    const QVariantList mergedPool = mergeDedupSorted(m_packMrAll, m_packCfAll, 2.5);
    const int frozenCount = m_packPool.size();   // 仅用于日志（旧冻结区条数），不再参与排序
    m_packPool = mergedPool;

    // ── 统一字符串化（防 QML 预编译模式下 QVariantList → QQmlListModel）──
    // ListModel role 若为数组，delegate 赋给 QString 属性报
    // "Unable to assign QQmlListModel to QString"。
    // ⚠ 只处理 versions：loadersList 以前也被 join 了，而资源页的筛选下拉会遍历它
    // 生成选项 —— 字符串被按字符遍历，于是下拉里出现 ","、"F"、"N" 这种垃圾项
    // （2026-12-01 修）。loadersList 保持列表，QML 侧按数组或逗号串都能正确处理。
    for (auto& v : m_packPool) {
        QVariantMap m = v.toMap();
        bool changed = false;
        const QStringList keys = { QStringLiteral("versions") };
        for (const QString& key : keys) {
            const QVariant val = m.value(key);
            // QStringList 的 userType 是 QMetaType::QStringList（≠ QVariantList）
            if (val.userType() == QMetaType::QVariantList || val.userType() == QMetaType::QStringList) {
                QStringList sl;
                const QVariantList vl = val.toList();
                for (const auto& e : vl) sl << e.toString();
                m.insert(key, sl.join(QLatin1Char(',')));
                changed = true;
            }
        }
        if (changed) v = m;
    }
    emit logMessage(tr("[池子] 整合包合并: 冻结 %1 + 候选 %2 → 池 %3 条")
                        .arg(frozenCount).arg(m_packPool.size() - frozenCount).arg(m_packPool.size()));
    const int need = (m_packSearchPage + 1) * m_packSearchLimit;
    if (m_packPool.size() >= need || (!m_packMrMore && !m_packCfMore)) {
        // 已够当前页（或双源耗尽）→ 立刻发；慢源的回包稍后会静默并入池子再发一次，
        // 不再"等两个源都回"（旧行为：慢源把首屏拖到 8s 兜底才显示）。
        emitPackPool();
        return;
    }
    if (m_packPending == 0)
        ensurePackPool();
}

void ResourceBackend::emitPackPool()
{
    m_modMgr->setBusy(false);
    const int shown = (m_packSearchPage + 1) * m_packSearchLimit;
    if (shown > m_packShownCount)
        m_packShownCount = qMin(shown, m_packPool.size());
    emit modpackSearchResultsReady(m_packPool);
    const QString failText = takeSearchFailure(QStringLiteral("modpack"), m_packFail,
                                               m_packPool.isEmpty(), m_packPending);
    if (!failText.isEmpty()) emit resourceSearchFailed(QStringLiteral("modpack"), failText);
}

// ── 整合包详情版本列表：Modrinth slug → fetchModVersions；CF 数字 id → fetchModVersionsCf ──
void ResourceBackend::fetchModpackVersions(const QString& slug, const QString& gameVersion, const QString& loader)
{
    if (slug.isEmpty()) { emit modVersionsPartial(slug, {}, {}); return; }
    const bool isCf = slug.contains(QRegularExpression(QStringLiteral("^\\d+$")));
    if (isCf) {
        fetchModVersionsCf(slug, gameVersion, loader);
    } else {
        fetchModVersions({slug});
    }
}

// 整合包翻页预取：只预热司南引擎缓存（不碰 gen/pending/emit，与 prefetchModsEx 同构）
void ResourceBackend::prefetchModpacks(const QString& query, const QString& loader,
    const QString& category, const QStringList& gameVersions,
    int offset, int limit, const QString& source)
{
    if (!m_fetchEngine || sourceIsCfOnly(source)) return;
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:modpack")});
    if (!category.isEmpty() && !CfApi::isCfCategory(category))
        facetArr.append(QJsonArray{QStringLiteral("categories:") + category});
    if (!loader.isEmpty())
        facetArr.append(QJsonArray{QStringLiteral("categories:") + loader});
    if (!gameVersions.isEmpty()) {
        QJsonArray verGroup;
        for (const QString& v : gameVersions)
            verGroup.append(QStringLiteral("versions:") + v);
        facetArr.append(verGroup);
    }
    QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
    QUrlQuery params;
    if (!query.isEmpty())
        params.addQueryItem(QStringLiteral("query"), query);
    params.addQueryItem(QStringLiteral("facets"),
                        QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
    params.addQueryItem(QStringLiteral("offset"), QString::number(offset));
    params.addQueryItem(QStringLiteral("limit"), QString::number(limit));
    params.addQueryItem(QStringLiteral("index"), QStringLiteral("downloads"));
    url.setQuery(params);
    m_fetchEngine->getJson(url.toString(), true,
        [this](int, const QByteArray& body) {
            // 预热图标缓存（仅限 200 响应）
            int totalHits = 0;
            QJsonArray results = m_modMgr->parseSearchResponse(body, totalHits);
            QStringList urls;
            for (const QJsonValue& v : results) {
                const QString u = v.toObject().value(QStringLiteral("iconUrl")).toString();
                if (!u.isEmpty()) urls.append(u);
            }
            if (!urls.isEmpty() && m_fetchEngine)
                m_fetchEngine->prefetchIcons(urls);
        },
        [](const QString&) {});
}



// ═══════════════════════════════════════════════════════════
// 数据包双源搜索（Modrinth project_type:datapack + CF classId=6945）
// 池子架构与 Mod/Shader/RP/整合包完全一致；sort 映射：
//   ""=下载量(Modrinth index=downloads / CF sortField=2)
//   "updated"=更新时间(index=updated / sortField=3)
//   "name"=名称(index=relevance / sortField=4)
// ═══════════════════════════════════════════════════════════

void ResourceBackend::searchDatapacksEx(const QString& query, const QString& category,
    const QStringList& gameVersions, const QString& sort,
    int page, int limit, const QString& source)
{
    const QString key = query + QLatin1Char('|') + category
                      + QLatin1Char('|') + gameVersions.join(QLatin1Char(','))
                      + QLatin1Char('|') + sort + QLatin1Char('|') + source;
    m_dpSearchPage = limit > 0 ? page / limit : 0;
    m_dpSearchLimit = limit;
    m_dpSearchQuery = query;
    m_dpSearchCategory = category;
    m_dpSearchVersions = gameVersions;
    m_dpSearchSort = sort;
    m_dpSearchSource = source;

    // 空池 + 无在途请求 = 上一轮什么都没拿到（失败或 0 条）：重试必须重置游标（见 searchModsEx）
    if (key != m_dpSearchKey
        || (m_dpPool.isEmpty() && m_dpPending == 0)) {
        ++m_dpGen;
        m_dpSearchKey = key;
        m_dpPending = 0;
        m_dpPool.clear();
        m_dpMrAll.clear();
        m_dpCfAll.clear();
        m_dpMrOffset = 0;
        m_dpCfOffset = 0;
        m_dpMrMore = !sourceIsCfOnly(source);
        m_dpCfMore = !sourceIsMrOnly(source);
        m_dpFallbackUsed = false;
        m_dpShownCount = 0;
        m_dpFail = SearchFailure{};   // D11：新代次，失败归因清零
        emit logMessage(tr("[池子] 数据包搜索重置: q=%1 cat=%2 sort=%3 source=%4")
            .arg(query).arg(category).arg(sort).arg(source));
    }
    ensureDpPool();
}

void ResourceBackend::ensureDpPool()
{
    const int need = (m_dpSearchPage + 1) * m_dpSearchLimit;
    if (m_dpPending > 0) return;
    if (m_dpPool.size() >= need || (!m_dpMrMore && !m_dpCfMore)) {
        emitDpPool();
        return;
    }

    const int gen = m_dpGen;
    const QString& query = m_dpSearchQuery;
    const QString& category = m_dpSearchCategory;
    const QStringList& gameVersions = m_dpSearchVersions;
    const QString& sort = m_dpSearchSort;
    const QString& source = m_dpSearchSource;
    const bool cfOnly = sourceIsCfOnly(source);
    const bool mrOnly = sourceIsMrOnly(source);

    // ── Modrinth：project_type:datapack + 分类/版本 facets + index 排序 ──
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:datapack")});
    if (!category.isEmpty() && !CfApi::isCfCategory(category))
        facetArr.append(QJsonArray{QStringLiteral("categories:") + category});
    if (!gameVersions.isEmpty()) {
        QJsonArray verGroup;
        for (const QString& v : gameVersions)
            verGroup.append(QStringLiteral("versions:") + v);
        facetArr.append(verGroup);
    }

    m_dpPending = 0;
    m_modMgr->setBusy(true);

    if (!cfOnly && m_dpMrMore) {
        QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
        QUrlQuery params;
        if (!query.isEmpty())
            params.addQueryItem(QStringLiteral("query"), query);
        params.addQueryItem(QStringLiteral("facets"),
                            QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
        params.addQueryItem(QStringLiteral("offset"), QString::number(m_dpMrOffset));
        params.addQueryItem(QStringLiteral("limit"), QString::number(m_dpSearchLimit));
        const QString idx = sort == QStringLiteral("updated") ? QStringLiteral("updated")
                          : sort == QStringLiteral("name")    ? QStringLiteral("relevance")
                          : QStringLiteral("downloads");
        params.addQueryItem(QStringLiteral("index"), idx);
        url.setQuery(params);
        ++m_dpPending;
        const auto onMrOk = [this, gen, url](int status, const QByteArray& body) {
            if (gen != m_dpGen) return;
            if (status == 200) {
                int totalHits = 0;
                QJsonArray results = m_modMgr->parseSearchResponse(body, totalHits);
                if (totalHits == 0 && results.isEmpty() && !m_dpFallbackUsed) {
                    m_dpFallbackUsed = true;
                    emit logMessage(tr("数据包镜像返回空(异常)，降级官方 API"));
                    QUrl fbUrl = url;
                    fbUrl.setHost(QStringLiteral("api.modrinth.com"));
                    fbUrl.setPath(QStringLiteral("/v2/search"));
                    fbUrl.setScheme(QStringLiteral("https"));
                    const auto onFbOk = [this, gen](int s2, const QByteArray& b2) {
                        if (gen != m_dpGen) return;
                        if (s2 == 200) {
                            int t2 = 0;
                            QJsonArray r2 = m_modMgr->parseSearchResponse(b2, t2);
                            m_dpMrAll.append(parseSearchResponseItems(r2));
                            m_dpMrOffset += r2.size();
                            m_dpMrMore = m_dpMrOffset < t2;
                            ++m_dpFail.sourceOk;   // D11：请求是通的（哪怕 0 条）
                            emit logMessage(tr("数据包官方降级成功: +%1 条").arg(r2.size()));
                        } else {
                            m_dpMrMore = false;
                            emit logMessage(tr("数据包官方降级失败: HTTP %1").arg(s2));
                            noteFail(m_dpFail, QStringLiteral("Modrinth"), FailWhy::BothDead, QString(), s2);
                        }
                        onDpSourceDone(gen);
                    };
                    const auto onFbFail = [this, gen](const QString& e2) {
                        if (gen != m_dpGen) return;
                        m_dpMrMore = false;
                        emit logMessage(tr("数据包官方降级网络错误: %1").arg(e2));
                        noteFail(m_dpFail, QStringLiteral("Modrinth"), FailWhy::BothDead, e2);
                        onDpSourceDone(gen);
                    };
                    if (m_fetchEngine)
                        m_fetchEngine->getJson(fbUrl.toString(), true, onFbOk, onFbFail);
                    else
                        HttpClient::instance().get(fbUrl.toString(), onFbOk, onFbFail);
                    return;
                }
                m_dpMrAll.append(parseSearchResponseItems(results));
                m_dpMrOffset += results.size();
                m_dpMrMore = m_dpMrOffset < totalHits;
                ++m_dpFail.sourceOk;   // D11：2xx 应答（含 0 条）→ 不是失败态
            } else {
                m_dpMrMore = false;
                emit logMessage(tr("数据包 Modrinth 搜索失败: HTTP %1").arg(status));
                noteFail(m_dpFail, QStringLiteral("Modrinth"), FailWhy::Http, QString(), status);
            }
            onDpSourceDone(gen);
        };
        const auto onMrFail = [this, gen](const QString& error) {
            if (gen != m_dpGen) return;
            m_dpMrMore = false;
            emit logMessage(tr("数据包 Modrinth 网络错误: %1").arg(error));
            noteFail(m_dpFail, QStringLiteral("Modrinth"), FailWhy::Net, error);
            onDpSourceDone(gen);
        };
        if (m_fetchEngine)
            m_fetchEngine->getJson(url.toString(), true, onMrOk, onMrFail);
        else
            HttpClient::instance().get(url.toString(), onMrOk, onMrFail);
    }

    // ── CurseForge：classId=6945（分类/版本/排序均有效，实测；无加载器概念）──
    if (!mrOnly && m_cfApi && m_dpCfMore) {
        ++m_dpPending;
        const int sortField = sort == QStringLiteral("updated") ? 3
                            : sort == QStringLiteral("name")    ? 4
                            : 2;   // 2=总下载量
        m_cfApi->search(6945, query, CfApi::cfCategoryId(category),
                        gameVersions.isEmpty() ? QString() : gameVersions.first(),
                        QString(), m_dpCfOffset, m_dpSearchLimit,
            [this, gen](const QVariantList& items, int total) {
                if (gen != m_dpGen) return;
                m_dpCfAll.append(items);
                m_dpCfOffset += items.size();
                m_dpCfMore = m_dpCfOffset < total;
                ++m_dpFail.sourceOk;   // D11
                onDpSourceDone(gen);
            },
            [this, gen](const QString& err) {
                if (gen != m_dpGen) return;
                m_dpCfMore = false;
                emit logMessage(tr("数据包 CurseForge 搜索失败: %1").arg(err));
                noteFail(m_dpFail, QStringLiteral("CurseForge"), FailWhy::Net, err);
                onDpSourceDone(gen);
            },
            sortField);
    }

    if (m_dpPending == 0) {
        emitDpPool();
    } else {
        // 8s 只发已到的数据、不清计数；25s 才认定失联（理由同 ensureModPool）
        QTimer::singleShot(8000, this, [this, gen]() {
            if (gen != m_dpGen) return;
            if (m_dpPending > 0) emitDpPool();
        });
        QTimer::singleShot(25000, this, [this, gen]() {
            if (gen != m_dpGen) return;
            if (m_dpPending > 0) {
                emit logMessage(tr("[池子] 数据包有源 25s 未返回，结束等待"));
                m_dpFail.timedOut = true;   // D11：有源失联
                m_dpPending = 0;
                emitDpPool();
            }
        });
    }
}

void ResourceBackend::onDpSourceDone(int gen)
{
    if (gen != m_dpGen) return;
    if (m_dpPending > 0) --m_dpPending;
    m_modMgr->setBusy(false);

    // 2026-11-06：取消"冻结区"，改为全池全局排序。
    // 原因：双源速度差极大（实测 Modrinth 1.0s / CurseForge 5.2s）。旧逻辑在第一源回来时就把
    // 前 N 条冻结，CF 的头部高下载项只能落到冻结区之后 → 第 2/3 页出现"比第 1 页下载量还高"的条目，
    // 就是用户看到的"顺序错乱"。现在任何合并都按同一加权规则全局重排；已显示的页在慢源回包后会
    // 被纠正一次（此时加载条仍在跑，观感是"加载完成后顺序正确"而不是"翻页后突然冒出高分条目"）。
    const QVariantList mergedPool = mergeDedupSorted(m_dpMrAll, m_dpCfAll, 1.0);
    const int frozenCount = m_dpPool.size();   // 仅用于日志（旧冻结区条数），不再参与排序
    m_dpPool = mergedPool;

    // ── 统一字符串化（防 QML 预编译模式下 QVariantList → QQmlListModel）──
    for (auto& v : m_dpPool) {
        QVariantMap m = v.toMap();
        bool changed = false;
        const QStringList keys = { QStringLiteral("versions") };   // loadersList 不 join，理由同上
        for (const QString& key : keys) {
            const QVariant val = m.value(key);
            if (val.userType() == QMetaType::QVariantList || val.userType() == QMetaType::QStringList) {
                QStringList sl;
                const QVariantList vl = val.toList();
                for (const auto& e : vl) sl << e.toString();
                m.insert(key, sl.join(QLatin1Char(',')));
                changed = true;
            }
        }
        if (changed) v = m;
    }
    emit logMessage(tr("[池子] 数据包合并: 冻结 %1 + 候选 %2 → 池 %3 条")
                        .arg(frozenCount).arg(m_dpPool.size() - frozenCount).arg(m_dpPool.size()));
    const int need = (m_dpSearchPage + 1) * m_dpSearchLimit;
    if (m_dpPool.size() >= need || (!m_dpMrMore && !m_dpCfMore)) {
        // 已够当前页（或双源耗尽）→ 立刻发；慢源的回包稍后会静默并入池子再发一次，
        // 不再"等两个源都回"（旧行为：慢源把首屏拖到 8s 兜底才显示）。
        emitDpPool();
        return;
    }
    if (m_dpPending == 0)
        ensureDpPool();
}

void ResourceBackend::emitDpPool()
{
    m_modMgr->setBusy(false);
    const int shown = (m_dpSearchPage + 1) * m_dpSearchLimit;
    if (shown > m_dpShownCount)
        m_dpShownCount = qMin(shown, m_dpPool.size());
    emit datapackSearchResultsReady(m_dpPool);
    const QString failText = takeSearchFailure(QStringLiteral("datapack"), m_dpFail,
                                               m_dpPool.isEmpty(), m_dpPending);
    if (!failText.isEmpty()) emit resourceSearchFailed(QStringLiteral("datapack"), failText);
}

// 数据包翻页预取：只预热司南引擎缓存（与 prefetchModpacks 同构）
void ResourceBackend::prefetchDatapacks(const QString& query, const QString& category,
    const QStringList& gameVersions, const QString& sort,
    int offset, int limit, const QString& source)
{
    if (!m_fetchEngine || sourceIsCfOnly(source)) return;
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:datapack")});
    if (!category.isEmpty() && !CfApi::isCfCategory(category))
        facetArr.append(QJsonArray{QStringLiteral("categories:") + category});
    if (!gameVersions.isEmpty()) {
        QJsonArray verGroup;
        for (const QString& v : gameVersions)
            verGroup.append(QStringLiteral("versions:") + v);
        facetArr.append(verGroup);
    }
    QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
    QUrlQuery params;
    if (!query.isEmpty())
        params.addQueryItem(QStringLiteral("query"), query);
    params.addQueryItem(QStringLiteral("facets"),
                        QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
    params.addQueryItem(QStringLiteral("offset"), QString::number(offset));
    params.addQueryItem(QStringLiteral("limit"), QString::number(limit));
    const QString idx = sort == QStringLiteral("updated") ? QStringLiteral("updated")
                      : sort == QStringLiteral("name")    ? QStringLiteral("relevance")
                      : QStringLiteral("downloads");
    params.addQueryItem(QStringLiteral("index"), idx);
    url.setQuery(params);
    m_fetchEngine->getJson(url.toString(), true,
        [this](int, const QByteArray& body) {
            int totalHits = 0;
            QJsonArray results = m_modMgr->parseSearchResponse(body, totalHits);
            QStringList urls;
            for (const QJsonValue& v : results) {
                const QString u = v.toObject().value(QStringLiteral("iconUrl")).toString();
                if (!u.isEmpty()) urls.append(u);
            }
            if (!urls.isEmpty() && m_fetchEngine)
                m_fetchEngine->prefetchIcons(urls);
        },
        [](const QString&) {});
}



// ── CurseForge 详情页版本（复用 modVersionsPartial 等信号）──
void ResourceBackend::fetchModVersionsCf(const QString& modId, const QString& gameVersion, const QString& loader)
{
    // 失败必须走 resourceVersionsFailed：以前发空 Partial，QML 分不出「加载失败」和
    // 「这个资源真的没有版本」，用户看到的是「没有匹配的文件」（审计：详情页无错误态）。
    if (!m_cfApi) { emit resourceVersionsFailed(modId, tr("下载引擎未初始化")); return; }
    m_cfApi->fetchFilesAsVersions(modId, gameVersion, loader,
        [this, modId](const QStringList& versions, const QVariantMap& details) {
            emit modVersionsPartial(modId, versions, details);
        },
        [this, modId](const QString& err) { emit resourceVersionsFailed(modId, err); });
}

void ResourceBackend::fetchCfVersionFacets(const QString& modId)
{
    if (!m_cfApi) { emit cfVersionFacetsReady(modId, {}, {}); return; }
    m_cfApi->fetchModInfo(modId,
        [this, modId](const QVariantMap& info) {
            emit cfVersionFacetsReady(modId,
                                      info.value(QStringLiteral("game_versions")).toStringList(),
                                      info.value(QStringLiteral("loaders")).toStringList());
        },
        [this, modId](const QString&) { emit cfVersionFacetsReady(modId, {}, {}); });
}

void ResourceBackend::fetchShaderVersionsCf(const QString& modId, const QString& gameVersion, const QString& loader)
{
    // 失败必须走 resourceVersionsFailed：以前发空 Partial，QML 分不出「加载失败」和
    // 「这个资源真的没有版本」，用户看到的是「没有匹配的文件」（审计：详情页无错误态）。
    if (!m_cfApi) { emit resourceVersionsFailed(modId, tr("下载引擎未初始化")); return; }
    m_cfApi->fetchFilesAsVersions(modId, gameVersion, loader,
        [this, modId](const QStringList& versions, const QVariantMap& details) {
            emit shaderVersionsPartial(modId, versions, details);
        },
        [this, modId](const QString& err) { emit resourceVersionsFailed(modId, err); }, true);
}

void ResourceBackend::fetchResourcepackVersionsCf(const QString& modId, const QString& gameVersion, const QString& loader)
{
    // 失败必须走 resourceVersionsFailed：以前发空 Partial，QML 分不出「加载失败」和
    // 「这个资源真的没有版本」，用户看到的是「没有匹配的文件」（审计：详情页无错误态）。
    if (!m_cfApi) { emit resourceVersionsFailed(modId, tr("下载引擎未初始化")); return; }
    m_cfApi->fetchFilesAsVersions(modId, gameVersion, loader,
        [this, modId](const QStringList& versions, const QVariantMap& details) {
            emit resourcepackVersionsPartial(modId, versions, details);
        },
        [this, modId](const QString& err) { emit resourceVersionsFailed(modId, err); });
}

// ── CF 详情页前置依赖解析（Modrinth 优先映射）──
// 每个 dep：先取 CF 名称/图标（fetchModInfo），再按名称在 Modrinth 检索
// （searchModrinthForDep，镜像空→官方降级）；命中 → 用 Modrinth slug/title/icon
// （点击进 Modrinth 详情页）；未命中 → 保留 CF 数据（slug=数字 id，可进 CF 详情）。

// CF 详情页直接拉依赖：镜像 files 端点 dependencies 恒空，mod 详情端点
// （/mods/{id} latestFiles）才带依赖（实测 2026-08-07）→ 拉出后走 resolveCfDependencies
void ResourceBackend::fetchCfDependencies(const QString& modId)
{
    if (!m_cfApi) { emit cfDependenciesResolved(modId, {}); return; }
    m_cfApi->fetchModDependencies(modId,
        [this, modId](const QVariantList& deps) {
            if (deps.isEmpty()) { emit cfDependenciesResolved(modId, {}); return; }
            resolveCfDependencies(modId, deps);
        },
        [this, modId](const QString&) { emit cfDependenciesResolved(modId, {}); });
}

void ResourceBackend::resolveCfDependencies(const QString& modId, const QVariantList& deps)
{
    // ── 按 project_id 去重（2026-12-03）──
    // 以前直接 deps.size() 建表：同一个 modId 出现两次就会派两条解析任务、
    // 依赖卡片里出现两行同一个前置，total 的 24 上限也被重复项吃掉名额。
    // 取舍与 Modrinth 侧一致：required 优先；同优先级保留先出现的（CF 无 version_id，
    // 只有关系类型可判，所以「先出现」是唯一稳定的次序依据）。
    QVariantList uniq;
    QMap<QString, int> seenIdx;    // project_id → uniq 下标
    for (const QVariant& v : deps) {
        const QVariantMap d = v.toMap();
        const QString pid = d.value(QStringLiteral("project_id")).toString();
        if (pid.isEmpty()) continue;
        const QString t = d.value(QStringLiteral("dependency_type"),
                                  QStringLiteral("required")).toString();
        const auto it = seenIdx.constFind(pid);
        if (it == seenIdx.constEnd()) {
            seenIdx[pid] = uniq.size();
            uniq.append(d);
            continue;
        }
        // 已有同 project：只有「optional → required」才覆盖，其余保留先出现的
        const QVariantMap prev = uniq.at(it.value()).toMap();
        if (t == QStringLiteral("required")
            && prev.value(QStringLiteral("dependency_type")).toString() != QStringLiteral("required")) {
            uniq[it.value()] = d;
        }
    }
    const int total = qMin(uniq.size(), 24);   // 上限提到 24：Mekanism 全家桶 24 个依赖场景（2026-08-07）
    if (!m_cfApi || total <= 0) { emit cfDependenciesResolved(modId, {}); return; }
    if (uniq.size() != deps.size()) {
        qCInfo(logApp) << QStringLiteral("[CF依赖] modId=%1 去重 %2 → %3（按 project_id）")
                              .arg(modId).arg(deps.size()).arg(uniq.size());
    }
    const QVariantList deduped = uniq.mid(0, total);

    constexpr int kWorkers = 4;   // 与司南引擎并发数一致（2026-08-07）

    // 4 路并发保序：按 idx 占位写入，全部完成后再组装排序（2026-08-07 并发化提速）
    auto out = std::make_shared<std::vector<QVariantMap>>(total);
    auto pending = std::make_shared<int>(total);
    auto proc = std::make_shared<std::function<void(int)>>();

    auto finishIfAll = [this, modId, total, out, pending]() {
        if (--(*pending) > 0) return;
        QVariantList list;
        list.reserve(total);
        for (const QVariantMap& e : *out) list.append(e);
        // 必须前置在前、可选前置在后（2026-08-07 修复，与 Modrinth 一致）
        std::stable_sort(list.begin(), list.end(),
            [](const QVariant& a, const QVariant& b) {
                const QString ta = a.toMap().value(QStringLiteral("dependency_type")).toString();
                const QString tb = b.toMap().value(QStringLiteral("dependency_type")).toString();
                if (ta == tb) return false;
                return ta == QStringLiteral("required");
            });
        // 补中文名：CF 依赖结果无 zh，用汉化表反查英文 title（与 Modrinth 依赖卡一致）
        for (QVariant& v : list) {
            QVariantMap m = v.toMap();
            const QString title = m.value(QStringLiteral("title")).toString();
            const QString zh = m_zhByTitle.value(normTitle(title));
            if (!zh.isEmpty() && zh != title) m[QStringLiteral("zh")] = zh;
            else m.remove(QStringLiteral("zh"));
            // 图标 CDN 换镜像域名（与列表卡一致，否则部分图标直连 cdn.modrinth.com 失败）
            QString icon = m.value(QStringLiteral("icon_url")).toString();
            if (!icon.isEmpty()) {
                icon.replace(QStringLiteral("cdn.modrinth.com"), QStringLiteral("mod.mcimirror.top"));
                icon.replace(QStringLiteral("cdn-alt.modrinth.com"), QStringLiteral("mod.mcimirror.top"));
                m[QStringLiteral("icon_url")] = icon;
            }
            v = m;
        }
        emit cfDependenciesResolved(modId, list);
    };

    *proc = [this, modId, deduped, total, out, pending, proc, finishIfAll](int idx) {
        if (idx >= total) return;
        const QVariantMap dep = deduped[idx].toMap();
        const QString pid = dep.value(QStringLiteral("project_id")).toString();
        const QString depType = dep.value(QStringLiteral("dependency_type"),
                                           QStringLiteral("required")).toString();
        auto fallbackEntry = [pid, depType]() {
            QVariantMap e;
            e[QStringLiteral("project_id")] = pid;
            e[QStringLiteral("dependency_type")] = depType;
            e[QStringLiteral("title")] = pid;   // 无名称时显示数字 id（原始行为）
            e[QStringLiteral("slug")] = pid;    // 数字 slug → 点击进 CF 详情
            e[QStringLiteral("icon_url")] = QString();
            e[QStringLiteral("description")] = QString();
            e[QStringLiteral("source")] = QStringLiteral("CurseForge");
            return e;
        };
        m_cfApi->fetchModInfo(pid,
            [this, out, proc, finishIfAll, idx, depType, pid, fallbackEntry](const QVariantMap& info) {
                const QString cfName = info.value(QStringLiteral("name")).toString();
                if (cfName.isEmpty()) {
                    (*out)[idx] = fallbackEntry();
                    finishIfAll();
                    (*proc)(idx + kWorkers);   // 拉下一个同槽位任务
                    return;
                }
                // 有 CF 名称 → 尝试 Modrinth 映射
                searchModrinthForDep(cfName,
                    [this, out, proc, finishIfAll, idx, depType, pid, info, cfName, fallbackEntry](const QVariantMap& mr) {
                        QVariantMap entry;
                        entry[QStringLiteral("project_id")] = pid;
                        entry[QStringLiteral("dependency_type")] = depType;
                        if (!mr.isEmpty()) {
                            // Modrinth 命中：名称/图标/跳转全部用 Modrinth 数据
                            entry[QStringLiteral("title")] = mr.value(QStringLiteral("title")).toString();
                            entry[QStringLiteral("slug")] = mr.value(QStringLiteral("slug")).toString();
                            entry[QStringLiteral("icon_url")] = mr.value(QStringLiteral("icon")).toString();
                            entry[QStringLiteral("description")] = mr.value(QStringLiteral("desc")).toString();
                            entry[QStringLiteral("source")] = QStringLiteral("Modrinth");
                            emit logMessage(tr("[依赖] %1 → Modrinth: %2").arg(cfName, mr.value(QStringLiteral("title")).toString()));
                        } else {
                            // Modrinth 无匹配 → 保留 CF 数据
                            entry[QStringLiteral("title")] = cfName;
                            entry[QStringLiteral("slug")] = info.value(QStringLiteral("slug"), pid).toString();
                            entry[QStringLiteral("icon_url")] = info.value(QStringLiteral("icon_url")).toString();
                            entry[QStringLiteral("description")] = info.value(QStringLiteral("summary")).toString();
                            entry[QStringLiteral("source")] = QStringLiteral("CurseForge");
                        }
                        (*out)[idx] = entry;
                        finishIfAll();
                        (*proc)(idx + kWorkers);   // 拉下一个同槽位任务
                    });
            },
            [out, proc, finishIfAll, idx, fallbackEntry](const QString&) {
                // CF 信息获取失败：保留原始数字 id
                (*out)[idx] = fallbackEntry();
                finishIfAll();
                (*proc)(idx + kWorkers);   // 拉下一个同槽位任务
            });
    };

    for (int i = 0; i < qMin(kWorkers, total); ++i)
        (*proc)(i);
}

// 按名称在 Modrinth 检索（镜像空→官方降级）；命中取归一化标题精确匹配，
// 无精确则取下载量最高的包含匹配；返回 {slug,title,icon,desc}，空 map = 未命中。
void ResourceBackend::searchModrinthForDep(const QString& name, std::function<void(const QVariantMap&)> done)
{
    QUrl url(QStringLiteral("https://mod.mcimirror.top/modrinth/v2/search"));
    QUrlQuery params;
    params.addQueryItem(QStringLiteral("query"), name);
    QJsonArray facetArr;
    facetArr.append(QJsonArray{QStringLiteral("project_type:mod")});
    params.addQueryItem(QStringLiteral("facets"),
                        QJsonDocument(facetArr).toJson(QJsonDocument::Compact));
    params.addQueryItem(QStringLiteral("limit"), QStringLiteral("8"));
    params.addQueryItem(QStringLiteral("index"), QStringLiteral("relevance"));
    url.setQuery(params);

    const QString normName = normTitle(name);
    const auto parseHits = [this, done, normName](const QByteArray& body) {
        QVariantMap exact, fallback;
        int fallbackDl = -1;
        int totalHits = 0;
        QJsonArray results = m_modMgr->parseSearchResponse(body, totalHits);
        for (const QJsonValue& v : results) {
            const QJsonObject obj = v.toObject();
            const QString title = obj.value(QStringLiteral("title")).toString();
            const QVariantMap m = {
                {QStringLiteral("slug"), obj.value(QStringLiteral("slug")).toString()},
                {QStringLiteral("title"), title},
                {QStringLiteral("icon"), obj.value(QStringLiteral("iconUrl")).toString()},
                {QStringLiteral("desc"), obj.value(QStringLiteral("description")).toString()}
            };
            if (normTitle(title) == normName) { exact = m; break; }
            const int dl = obj.value(QStringLiteral("downloads")).toInt();
            if (dl > fallbackDl) { fallbackDl = dl; fallback = m; }
        }
        if (done) done(!exact.isEmpty() ? exact : fallback);
    };
    const auto onOk = [this, url, parseHits, done](int status, const QByteArray& body) {
        if (status != 200) { if (done) done({}); return; }
        int totalHits = 0;
        QJsonArray r = m_modMgr->parseSearchResponse(body, totalHits);
        // 镜像异常空 → 官方降级一次
        if (totalHits == 0 && r.isEmpty()) {
            QUrl fbUrl = url;
            fbUrl.setHost(QStringLiteral("api.modrinth.com"));
            fbUrl.setPath(QStringLiteral("/v2/search"));
            fbUrl.setScheme(QStringLiteral("https"));
            const auto onFbOk = [parseHits, done](int s2, const QByteArray& b2) {
                if (s2 == 200) parseHits(b2);
                else if (done) done({});
            };
            const auto onFbFail = [done](const QString&) { if (done) done({}); };
            if (m_fetchEngine)
                m_fetchEngine->getJson(fbUrl.toString(), true, onFbOk, onFbFail);
            else
                HttpClient::instance().get(fbUrl.toString(), onFbOk, onFbFail);
            return;
        }
        parseHits(body);
    };
    const auto onFail = [done](const QString&) { if (done) done({}); };
    if (m_fetchEngine)
        m_fetchEngine->getJson(url.toString(), true, onOk, onFail);
    else
        HttpClient::instance().get(url.toString(), onOk, onFail);
}

QVariantList ResourceBackend::cfCategories(int classId) const
{
    return CfApi::categories(classId);
}

void ResourceBackend::downloadResourcepack(const QString& slug, const QString& gameVersion, const QString& minecraftDir)
{
    if (m_downloading) {
        emit logMessage(tr("[警告]️ 已有下载任务进行中"));
        return;
    }

    m_downloading = true;
    emit downloadStateChanged();

    emit logMessage(tr("[搜索] 正在查找资源包 %1 ...").arg(slug));
    QString destDir = minecraftDir.isEmpty() ? m_minecraftDir : minecraftDir;
    m_modMgr->downloadResourcepack(slug, gameVersion, destDir);
}

void ResourceBackend::fetchResourcepackVersions(const QStringList& slugs)
{
    m_modMgr->fetchResourcepackVersions(slugs);
}

void ResourceBackend::fetchModVersions(const QStringList& slugs)
{
    m_modMgr->fetchModVersions(slugs);
}

void ResourceBackend::fetchShaderVersions(const QStringList& slugs)
{
    m_modMgr->fetchShaderVersions(slugs);
}

void ResourceBackend::cancelDownload()
{
    m_modMgr->cancel();
}

// ============================================================
// Private Slots — ModManager signal forwarding
// ============================================================

void ResourceBackend::onSearchCompleted(const QJsonArray& results, int /*totalHits*/)
{
    // 兼容路径：仅 searchMods（非 Ex，QML 已不使用）会经 ModManager 触发本槽。
    // Mod/Shader 实际搜索均已改为 HttpClient 直连 + 硬编码发射（searchModsEx /
    // searchShadersEx），m_searchKind 不再有并发写入来源，此处路由保留作兜底。
    emit logMessage(tr("找到 %1 个结果").arg(results.size()));
    if (m_searchKind == SearchKind::Mod)
        emit modSearchResultsReady(parseSearchResponseItems(results));
    else
        emit shaderSearchResultsReady(parseSearchResponseItems(results));
}

QVariantList ResourceBackend::parseSearchResponseItems(const QJsonArray& results) const
{
    // Mod/Shader 搜索结果统一解析（字段与 QML 端约定一致）：
    // - versions ← gameVersions（parseSearchResponse 将原始 versions 映射到此字段）
    // - loadersList ← loaders（原始 categories，parseSearchResponse 已把加载器从
    //   categories 剔除进 loaders 字段，用 catList 筛选永远为空）
    QVariantList list;
    static const QStringList knownLoaders = {QLatin1String("fabric"), QLatin1String("forge"),
                                             QLatin1String("quilt"), QLatin1String("neoforge"),
                                             QLatin1String("rift"), QLatin1String("liteloader"),
                                             QLatin1String("iris"), QLatin1String("optifine")};
    for (const QJsonValue& item : results) {
        const QJsonObject obj = item.toObject();
        QVariantMap entry;
        entry[QStringLiteral("slug")]      = obj[QStringLiteral("slug")].toString();
        entry[QStringLiteral("title")]     = obj[QStringLiteral("title")].toString();
        entry[QStringLiteral("desc")]      = obj[QStringLiteral("description")].toString();
        entry[QStringLiteral("icon")]      = obj[QStringLiteral("iconUrl")].toString();
        entry[QStringLiteral("downloads")] = obj[QStringLiteral("downloads")].toInt();
        const QJsonArray cats = obj[QStringLiteral("categories")].toArray();
        QStringList catList, typeList;
        QString loader;
        for (const QJsonValue& cv : cats) {
            const QString c = cv.toString();
            catList << c;
            if (knownLoaders.contains(c)) {
                if (loader.isEmpty()) loader = c;
            } else {
                typeList << c;
            }
        }
        entry[QStringLiteral("loader")]     = loader;
        entry[QStringLiteral("categories")] = QVariant(catList);
        entry[QStringLiteral("typeList")]   = QVariant(typeList);
        entry[QStringLiteral("clientSide")] = obj[QStringLiteral("client_side")].toString();
        QStringList allLoaders;
        const QJsonArray rawCats = obj[QStringLiteral("loaders")].toArray();
        for (const QJsonValue& cv : rawCats) {
            const QString c = cv.toString();
            if (knownLoaders.contains(c)) allLoaders.append(c);
        }
        entry[QStringLiteral("loadersList")] = allLoaders;
        // versions 统一为逗号分隔字符串（与 CurseForge toUnified 一致），
        // 避免 QML 端混用数组/字符串导致 .join TypeError → 列表渲染中断
        entry[QStringLiteral("versions")]     = obj[QStringLiteral("gameVersions")].toVariant().toStringList().join(QLatin1Char(','));
        entry[QStringLiteral("dateModified")]= obj[QStringLiteral("updated")].toString();
        entry[QStringLiteral("license")]    = obj[QStringLiteral("license")].toVariant();
        entry[QStringLiteral("source")]     = QStringLiteral("Modrinth");
        list.append(entry);
    }
    return list;
}

void ResourceBackend::onDownloadProgress(const QString& name, qint64 received, qint64 total)
{
    // ── Speed tracking (instantaneous delta / elapsed) ──
    qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    qint64 delta = received - m_dlLastBytes;
    qint64 dt = m_dlLastMs > 0 ? (nowMs - m_dlLastMs) : 0;
    if (delta > 0 && dt > 0) {
        m_dlSpeed = static_cast<int>((delta * 1000) / dt);
    } else if (delta > 0 && dt == 0) {
        // First pulse: record timestamp, don't compute speed yet
    } else if (dt > 30000) {
        m_dlSpeed = 0;
    }
    m_dlLastBytes = received;
    m_dlLastMs = nowMs;

    m_dlProgress = static_cast<int>(received);
    m_dlTotal    = static_cast<int>(total);
    m_dlFile     = name;
    emit downloadProgressChanged(m_dlProgress, m_dlTotal, m_dlFile);
}

void ResourceBackend::onDownloadFinished(const QString& slug, bool success,
                                         const QString& filePath)
{
    m_downloading = false;
    m_dlProgress  = 0;
    m_dlTotal     = 0;
    m_dlSpeed     = 0;
    m_dlLastBytes = 0;
    m_dlLastMs    = 0;
    m_dlFile.clear();
    emit downloadStateChanged();

    if (success) {
        emit logMessage(tr("[完成] %1 下载完成").arg(slug));
    } else {
        emit logMessage(tr("[失败] %1 下载失败，请检查版本兼容性").arg(slug));
    }

    emit downloadFinished(slug, success, filePath);
}

void ResourceBackend::onResourcepackSearchCompleted(const QJsonArray& results, int totalHits)
{
    QVariantList list;
    for (const QJsonValue& item : results) {
        const QJsonObject obj = item.toObject();
        QVariantMap entry;
        entry[QStringLiteral("slug")]      = obj[QStringLiteral("slug")].toString();
        entry[QStringLiteral("title")]     = obj[QStringLiteral("title")].toString();
        entry[QStringLiteral("desc")]      = obj[QStringLiteral("description")].toString();
        entry[QStringLiteral("icon")]      = obj[QStringLiteral("iconUrl")].toString();
        entry[QStringLiteral("downloads")] = obj[QStringLiteral("downloads")].toInt();
        entry[QStringLiteral("author")]    = obj[QStringLiteral("author")].toString();
        entry[QStringLiteral("updated")]   = obj[QStringLiteral("updated")].toString();
        // 保留来源（Modrinth/CurseForge）：池子合并时 CF 条目自带 source=CurseForge，
        // 不能硬编码 Modrinth（曾导致 CF 资源包卡片右上角来源标签错误）
        entry[QStringLiteral("source")]    = obj[QStringLiteral("source")].toString().isEmpty()
                                                ? QStringLiteral("Modrinth") : obj[QStringLiteral("source")].toString();
        // Categories as QVariant string list
        QJsonArray cats = obj[QStringLiteral("categories")].toArray();
        QStringList catList;
        for (const QJsonValue& catVal : cats) {
            catList.append(catVal.toString());
        }
        entry[QStringLiteral("categories")] = catList;

        // Features (split by parseSearchResponse)
        QJsonArray feats = obj[QStringLiteral("features")].toArray();
        QStringList featList;
        for (const QJsonValue& fv : feats) {
            featList.append(fv.toString());
        }
        entry[QStringLiteral("features")] = featList;

        // Resolutions (split by parseSearchResponse)
        QJsonArray resos = obj[QStringLiteral("resolutions")].toArray();
        QStringList resList;
        for (const QJsonValue& rv : resos) {
            resList.append(rv.toString());
        }
        entry[QStringLiteral("resolutions")] = resList;
        list.append(entry);
    }
    emit logMessage(tr("找到 %1 个资源包").arg(list.size()));
    emit resourcepackSearchCompleted(list, totalHits);
}

void ResourceBackend::onResourcepackDownloadFinished(const QString& slug, bool success,
                                                      const QString& filePath)
{
    m_downloading = false;
    m_dlProgress  = 0;
    m_dlTotal     = 0;
    m_dlFile.clear();
    emit downloadStateChanged();
    emit resourcepackDownloadFinished(slug, success, filePath);
}

void ResourceBackend::onResourcepackVersionsLoaded(const QVariantMap& slugToVersions)
{
    emit resourcepackVersionsLoaded(slugToVersions);
}

void ResourceBackend::onModVersionsLoaded(const QVariantMap& slugToVersions)
{
    emit modVersionsLoaded(slugToVersions);
}

void ResourceBackend::onShaderVersionsLoaded(const QVariantMap& slugToVersions)
{
    emit shaderVersionsLoaded(slugToVersions);
}

// ============================================================
// Mod file download — proxy + forwarding
// ============================================================

int ResourceBackend::downloadModFile(const QString& url, const QString& savePath,
                                      const QString& displayName, qint64 expectedSize,
                                      const QString& sha1, qint64 receivedOffset, int resumeId, const QString& iconUrl)
{
    return m_modMgr->downloadModFile(url, savePath, displayName, expectedSize, sha1, receivedOffset, resumeId, iconUrl);
}

void ResourceBackend::cancelModFileDownload(int downloadId)
{
    m_modMgr->cancelModFileDownload(downloadId);
}

void ResourceBackend::pauseModFileDownload(int downloadId)
{
    m_modMgr->pauseModFileDownload(downloadId);
}

void ResourceBackend::resumeModFileDownload(int downloadId)
{
    m_modMgr->resumeModFileDownload(downloadId);
}

void ResourceBackend::retryModFileDownload(int downloadId)
{
    m_modMgr->retryModFileDownload(downloadId);
}

void ResourceBackend::fetchVersionDependencies(const QString& slug, const QString& versionId,
                                               const QString& targetGameVersion,
                                               const QString& targetLoader)
{
    m_modMgr->fetchVersionDependencies(slug, versionId, targetGameVersion, targetLoader);
}

void ResourceBackend::fetchVersionFile(const QString& versionId)
{
    m_modMgr->fetchVersionFile(versionId);
}

QString ResourceBackend::checkModFileTarget(const QString& dirPath, const QString& filename,
                                            qint64 expectedSize, const QString& sha1) const
{
    return m_modMgr->checkModFileTarget(dirPath, filename, expectedSize, sha1);
}

void ResourceBackend::onModFileDownloadStarted(int downloadId, const QString& fileName,
                                                qint64 fileSize, const QString& displayName, const QString& iconUrl)
{
    emit modFileDownloadStarted(downloadId, fileName, fileSize, displayName, iconUrl);
}

void ResourceBackend::onModFileDownloadProgress(int downloadId, qint64 received, qint64 total, qint64 speed)
{
    emit modFileDownloadProgress(downloadId, received, total, speed);
}

void ResourceBackend::onModFileDownloadFinished(int downloadId, bool success,
                                                 const QString& filePath, const QString& displayName)
{
    emit modFileDownloadFinished(downloadId, success, filePath, displayName);
}

void ResourceBackend::onModFileDownloadFailed(int downloadId, const QString& errorDetail,
                                               const QString& displayName)
{
    emit modFileDownloadFailed(downloadId, errorDetail, displayName);
}

} // namespace ShadowLauncher
