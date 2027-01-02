// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
import QtQuick
import QtQuick.Layouts
import QtQuick.Window
import QtQuick.Controls.Basic
import ShadowLauncher.Next

// 收藏页（MCQMH）
// 结构：顶栏（返回 + 标题 + 分类 tab + 搜索 + 窗口按钮，整条横跨窗口）
//      → 下面分「收藏夹栏 / 内容区」
// 内容区 = 资源来源筛选行 + 卡片网格 + 底部（实例 / 一键安装 / 分页）
// 数据落 QSettings（backend.favoritesJson / setFavoritesJson），QML 侧只维护字符串。
Item {
    id: page
    property var toast: null
    readonly property var b: (typeof backend !== "undefined") ? backend : null
    signal close()

    // ── 外观 ──
    readonly property int topH: 64        // 与 DownloadPage 顶栏同高，切页时不会跳一下
    readonly property int sideW: 208
    readonly property int padH: 24
    readonly property int winBtnReserve: 84   // 右上角是窗口自己的最小化/关闭，留出来
    // 每页 = 列数×3 行（列数一变，这里跟着变；否则 4 列时每页 9 个会剩半行）
    readonly property int pageSize: Math.max(3, page.gridCols * 3)
    // 由 GridView 按自身宽度回写，pageSize / cellWidth 共用同一个值
    property int gridCols: 1
    // ── 排版自适应（MCQMH）──
    // 窄窗切单列列表：3 列挤到 ~150px 时标题会被 elide 成「…」，底部「下载量 日期 来源」会叠字。
    readonly property int cellGap: 14
    readonly property int minCellW: 240
    function colsFor(avail) {
        if (avail <= 0) return 1
        var n = Math.floor((avail + page.cellGap) / (page.minCellW + page.cellGap))
        return Math.max(1, Math.min(6, n))
    }

    // ── 数据 ──
    // item: { key, type, slug, source, title, zh, desc, icon, dl, date, ver, folders:[id] }
    // 唯一真源是 Favorites 单例：资源库卡片 / 详情页 / 这一页读写同一份。
    // 早先三处各自 JSON.parse 自己的副本，才会出现「详情页收藏了，卡片还是空心星」。
    readonly property var items: Favorites.items
    readonly property var folders: Favorites.folders

    // ── 视图状态 ──
    property string scope: "folder"        // folder | all
    property string curFolder: "default"
    property int cat: 0                    // 0 全部 1 Mod 2 光影 3 资源包
    property string query: ""
    property string srcFilter: ""
    property int pageIdx: 0
    property bool inputFocused: false

    // ── 筛选（全部真实生效；来源 / 加载器 / 环境）──
    property string loaderFilter: ""        // "" = 全部；fabric / forge / neoforge / quilt
    property string envFilter: ""           // "" = 全部；client / server / both
    readonly property var loaderOpts: [
        { v: "", t: qsTr("全部加载器") },
        { v: "fabric", t: "Fabric" },
        { v: "forge", t: "Forge" },
        { v: "neoforge", t: "NeoForge" },
        { v: "quilt", t: "Quilt" }
    ]
    readonly property var envOpts: [
        { v: "", t: qsTr("全部环境") },
        { v: "client", t: qsTr("仅客户端") },
        { v: "server", t: qsTr("仅服务端") },
        { v: "both", t: qsTr("客户端+服务端") }
    ]
    property string filterMode: ""          // loaders | env
    readonly property var filterOpts: page.filterMode === "env" ? page.envOpts : page.loaderOpts
    function loaderChipText() {
        for (var i = 0; i < page.loaderOpts.length; ++i)
            if (page.loaderOpts[i].v === page.loaderFilter) return page.loaderOpts[i].t
        return qsTr("全部加载器")
    }
    function envChipText() {
        for (var i = 0; i < page.envOpts.length; ++i)
            if (page.envOpts[i].v === page.envFilter) return page.envOpts[i].t
        return qsTr("全部环境")
    }
    // 加载器 / 环境都可能是"未知"（老条目、资源包和光影本来不看加载器）：
    // 未知一律放行 —— 筛掉它等于让收藏凭空消失。
    function passesLoader(it) {
        if (page.loaderFilter.length === 0) return true
        var ls = String(it.loaders || "")
        if (ls.length === 0) return true
        return ("," + ls.toLowerCase() + ",").indexOf("," + page.loaderFilter + ",") >= 0
    }
    function passesEnv(it) {
        if (page.envFilter.length === 0) return true
        var e = String(it.env || "")
        if (e.length === 0) return true
        if (page.envFilter === "both") return e === "both"
        return e === page.envFilter || e === "both"
    }
    function filtersActive() {
        return page.srcFilter.length > 0 || page.loaderFilter.length > 0 || page.envFilter.length > 0
    }
    function clearFilters() {
        page.srcFilter = ""; page.loaderFilter = ""; page.envFilter = ""
        page.query = ""; page.cat = 0; page.pageIdx = 0; page.clearSel()
    }

    // ── 多选 ──
    property var selected: ({})

    // ── 拖卡片进别的收藏夹（2026-01-02）──
    // 拖的多选中的一张 = 把选中的那批一起拖走；拖的是没选中的那张 = 只拖它自己。
    property var dragKeys: []
    property bool dragActive: false
    property string dropHoverId: ""
    function beginDragKeys(key) {
        var keys = []
        if (page.selected && page.selected[key] && page.selCount() > 1) {
            for (var k in page.selected) keys.push(k)
        } else {
            keys.push(key)
        }
        page.dragKeys = keys
    }
    function dropIntoFolder(fid) {
        var keys = page.dragKeys || []
        page.dragKeys = []
        page.dragActive = false
        page.dropHoverId = ""
        if (keys.length === 0) return
        var n = Favorites.addToFolder(keys, fid)
        if (!page.toast) return
        if (n > 0) page.toast.show(qsTr("已加入「%1」：%2 项").arg(Favorites.folderName(fid)).arg(n), 2800, "success")
        else page.toast.show(qsTr("这些项已经在「%1」里了").arg(Favorites.folderName(fid)), 2400, "info")
    }

    // ── 实例 / 批量安装 ──
    property var instList: []
    property string instId: ""
    property bool installing: false
    property string stageText: ""
    // ── 一键安装可暂停（2026-01-02）──
    property bool paused: false
    property int pausedDlId: -1        // 被暂停在途的那条下载（<=0 表示没有）
    property var waitingVers: null      // 暂停时刚好停在「等版本列表」，先把结果存下来
    property int pausedDone: 0          // 暂停那一刻已经走了几项，恢复后用来说话
    property var queue: []
    property var curJob: null
    property var results: []
    property int pendingDownloadId: -1
    // 后端在「目标文件已存在」时会**同步**发 modFileDownloadSkipped 再 return，
    // 两个标记用来接住那条信号（否则 id 还没写进 pendingDownloadId，队列就空等）
    property bool startingDownload: false
    property int syncSkipId: -1

    // ── 收藏时自动补前置 ──
    property var depQueue: []
    property var depVisited: ({})
    property int depDepth: 0
    property var depAdded: []

    readonly property var catTabs: [
        { key: 0, label: qsTr("全部") },
        { key: 1, label: "Mod" },
        { key: 2, label: qsTr("光影") },
        { key: 3, label: qsTr("资源包") }
    ]
    readonly property var srcChips: ["", "Modrinth", "CurseForge"]

    // 类型 key ↔ 目录 ↔ 中文名
    function typeDir(t) {
        if (t === "shader") return "shaderpacks"
        if (t === "resourcepack") return "resourcepacks"
        return "mods"
    }
    function typeLabel(t) {
        if (t === "shader") return qsTr("光影")
        if (t === "resourcepack") return qsTr("资源包")
        return "Mod"
    }
    function catOf(t) {
        if (t === "shader") return 2
        if (t === "resourcepack") return 3
        return 1
    }
    function keyOf(type, slug) { return type + "|" + slug }

    // 下载量缩写：沿用详情页的口径（亿 / 万，其余用 SI 后缀）
    function fmtDl(n) {
        var v = Number(n) || 0
        if (v >= 1e8) return (v / 1e8).toFixed(1) + qsTr(" 亿")
        if (v >= 1e4) return (v / 1e4).toFixed(1) + qsTr(" 万")
        if (v >= 1e3) return (v / 1e3).toFixed(1) + "K"
        return v > 0 ? String(v) : ""
    }

    // ── 持久化 ──
    Component.onCompleted: { page.loadFav(); page.curFolder = Favorites.currentFolder }
    // 单例才是持有者，这里只是转发（历史调用点不用改）
    function loadFav() { Favorites.reload() }
    function saveFav() { Favorites.save() }

    // 收藏夹选中项与单例保持同步（单例那边持久化）
    onCurFolderChanged: Favorites.setCurrent(page.curFolder)
    Connections {
        target: Favorites
        function onChanged() {
            if (Favorites.currentFolder !== page.curFolder) page.curFolder = Favorites.currentFolder
        }
    }

    // ── 收藏判定 ──
    function findItem(type, slug) { return Favorites.itemByKey(page.keyOf(type, slug)) }
    function inFolder(type, slug, fid) {
        var it = page.findItem(type, slug)
        return !!it && (it.folders || []).indexOf(fid) >= 0
    }
    function folderName(fid) { return Favorites.folderName(fid) }
    function folderColor(fid) {
        for (var i = 0; i < page.folders.length; ++i)
            if (page.folders[i].id === fid) return page.folders[i].color
        return "#98a1ae"
    }
    function countOf(fid) { return Favorites.countOf(fid) }

    // 一个项可属多夹：取消最后一个夹等于取消收藏
    function toggleFolder(type, slug, fid) {
        Favorites.removeFromFolder(page.keyOf(type, slug), fid)
    }
    function unstar(type, slug) { Favorites.removeByKey(page.keyOf(type, slug)) }

    // 收藏（带前置）：先把自己放进去，再异步解析 required 依赖
    function collect(info, fid) {
        if (!info || !info.slug) return
        var type = info.type || "mod"
        if (!Favorites.favable(type)) return     // 数据包 / 整合包不进收藏
        if (page.inFolder(type, info.slug, fid)) return
        Favorites.add(type, info.slug, {
            source: info.source, title: info.title, zh: info.zh,
            desc: info.desc, icon: info.icon, downloads: info.dl,
            dateModified: info.date, ver: info.ver
        }, fid)
        if (type === "mod") page.beginDepResolve(info.slug, fid)
    }

    // ── 补全历史条目的加载器信息 ──
    // v2.0.9 之前收藏的条目没有 loaders 字段；进入收藏页时按版本列表串行补一次，
    // 否则「加载器筛选」对这些老条目只能是摆设。补过的会写回条目，不会重复请求。
    property var metaQueue: []
    property bool metaRunning: false
    property string metaPending: ""
    property var metaLoaders: []
    function startMetaFill() {
        if (page.metaRunning || !page.b) return
        var q = []
        for (var i = 0; i < page.items.length; ++i) {
            var it = page.items[i]
            if (!it || it.type !== "mod") continue
            if (it.loaders && String(it.loaders).length > 0) continue
            q.push(String(it.slug))
            if (q.length >= 40) break
        }
        if (q.length === 0) return
        page.metaQueue = q
        page.metaRunning = true
        page.nextMeta()
    }
    function nextMeta() {
        if (page.metaQueue.length === 0) { page.metaRunning = false; page.metaPending = ""; return }
        var slug = String(page.metaQueue.shift())
        page.metaPending = slug
        page.metaLoaders = []
        page.b.fetchModVersions([slug])
    }
    // 版本详情里每个版本都带 loaders，取并集就是这个 mod 能装的加载器
    function collectLoaders(details) {
        var set = {}
        for (var k in details) {
            var d = details[k] || ({})
            var ls = page.listOf(d.loaders)
            for (var i = 0; i < ls.length; ++i) {
                var v = String(ls[i]).toLowerCase()
                if (v.length > 0) set[v] = true
            }
        }
        var out = []
        for (var k2 in set) out.push(k2)
        out.sort()
        page.metaLoaders = out
    }

    // ── 前置解析（只对 Mod）：版本 → 依赖 → 逐个加入 → 递归 ──
    property string depRootSlug: ""
    property string depRootFolder: ""
    property var depSlugs: []
    function beginDepResolve(slug, fid) {
        page.depRootSlug = slug
        page.depRootFolder = fid
        page.depAdded = []
        page.depVisited = {}
        page.depQueue = [slug]
        page.depVisited[slug] = true
        page.resolveNextDep()
    }
    function resolveNextDep() {
        if (page.depQueue.length === 0) { page.finishDep(); return }
        var slug = page.depQueue.shift()
        page.depResolving = slug
        var mc = page.instMc()
        var loader = page.instLoader()
        // 先拿版本，再拿该版本的依赖（后端没有「项目级依赖」直连，只能按版本解析）
        page.b.fetchModVersions([slug])
        page.depWaitSlug = slug
        page.depWaitFolder = page.depRootFolder
        page.depWaitMc = mc
        page.depWaitLoader = loader
    }
    property string depResolving: ""
    property string depWaitSlug: ""
    property string depWaitFolder: ""
    property string depWaitMc: ""
    property string depWaitLoader: ""
    property var depVersions: []
    property var depDetails: ({})

    function finishDep() {
        if (page.depAdded.length === 0) return
        var names = page.depAdded.slice(0, 3).join("、")
        if (page.depAdded.length > 3) names += qsTr(" 等 %1 个").arg(page.depAdded.length)
        if (page.toast) page.toast.show(qsTr("已一并收藏前置：%1").arg(names), 3600, "info")
        page.depAdded = []
    }

    // 后端给的多值字段可能是数组也可能是单串（CF 那边是串），统一成数组
    function listOf(v) {
        if (!v) return []
        if (typeof v === "string") return [v]
        var out = []
        for (var i = 0; i < v.length; ++i) out.push(String(v[i]))
        return out
    }

    // 版本里挑「适配实例 + release→beta→alpha」
    // 注意 vers 里放的是 details 的复合 key（gv|version_number），details[key] 才是版本详情。
    // MC 版本比到小版本：「26.4」和「26.4.1」算同一档，「26.1」和「26.4」不算
    function mcMinor(v) {
        var str = String(v || "")
        var p = str.split(".")
        if (p.length <= 1) return str
        return p[0] + "." + p[1]
    }
    // 适配档位：0=精确命中实例的 MC 版本，1=同小版本，2=这份文件没声明 MC 版本（通用），3=不适用
    function mcTier(gvs, mc) {
        if (!mc || mc.length === 0) return 0
        if (!gvs || gvs.length === 0) return 2
        if (gvs.indexOf(mc) >= 0) return 0
        var a = page.mcMinor(mc)
        for (var i = 0; i < gvs.length; ++i)
            if (page.mcMinor(String(gvs[i])) === a) return 1
        return 3
    }
    // 版本挑选（2026-01-02 重写）：给选中实例挑「能用的最新一版」
    //   ① 先按加载器滤（mod 才有）
    //   ② 再按 MC 适配档位收敛：精确 > 同小版本 > 未声明；一档都够不着才判「没有适配文件」
    //   ③ 同一档里只认 release —— 有 release 就绝不下 beta/alpha；整档都没 release 才退回去
    //   ④ 同通道里取发布时间最晚的那一版
    function pickVersion(vers, details, mc, loader, type) {
        var rank = { release: 3, beta: 2, alpha: 1 }
        var best = null, bestTier = 9, bestRank = -1, bestDate = ""
        for (var i = 0; i < (vers || []).length; ++i) {
            var key = vers[i]
            var d = details[key] || ({})
            if (!d.url || !d.filename) continue
            if (type === "mod" && loader && loader.length > 0) {
                var lds = page.listOf(d.loaders)
                if (lds.length > 0 && lds.indexOf(loader) < 0) continue
            }
            var gvs = page.listOf(d.game_versions)
            if (gvs.length === 0 && d.game_version) gvs = [String(d.game_version)]
            var tier = page.mcTier(gvs, mc)
            if (tier >= 3) continue
            var r = rank[String(d.version_type || "").toLowerCase()]
            if (r === undefined) r = 3      // 类型缺失/罕见值时按 release 处理，别把能装的丢掉
            var dt = String(d.date_published || "")
            var better = false
            if (!best) better = true
            else if (tier < bestTier) better = true
            else if (tier === bestTier && r > bestRank) better = true
            else if (tier === bestTier && r === bestRank && dt > bestDate) better = true
            if (better) {
                best = {
                    id: String(d.id || ""),                  // 兼容既有调用
                    versionId: String(d.id || key),
                    url: String(d.url),
                    filename: String(d.filename),
                    size: Number(d.size) || 0,
                    sha1: String(d.sha1 || ""),
                    version_number: String(d.version_number || ""),
                    version_type: String(d.version_type || "release"),
                    mcTier: tier
                }
                bestTier = tier; bestRank = r; bestDate = dt
            }
        }
        return best
    }

    // ── 过滤与列表 ──
    function matchesType(it, c) {
        if (c === 0) return true
        return page.catOf(it.type) === c
    }
    function visibleItems() {
        var out = []
        var list = page.items || []
        for (var i = 0; i < list.length; ++i) {
            var it = list[i]
            if (!it) continue
            // 每一条单独兜住：一条数据畸形（老版本写下的缺字段条目）不该让整页变空白 ——
            // 之前这里抛一次异常，visList 就永远是 undefined，表现是「明明 11 项、卡片区全黑」。
            try {
                if (page.scope === "folder" && (it.folders || []).indexOf(page.curFolder) < 0) continue
                if (!page.matchesType(it, page.cat)) continue
                if (page.srcFilter.length > 0 && it.source !== page.srcFilter) continue
                if (!page.passesLoader(it)) continue
                if (!page.passesEnv(it)) continue
                if (page.query.length > 0) {
                    var q = page.query.toLowerCase()
                    var hay = (String(it.title || "") + " " + (it.zh || "") + " " + (it.desc || "")).toLowerCase()
                    if (hay.indexOf(q) < 0) continue
                }
                out.push(it)
            } catch (e) {
                console.warn("[收藏页] 跳过无法显示的一条收藏：" + e)
            }
        }
        return out
    }
    readonly property var visList: page.visibleItems()
    readonly property int pageCount: {
        // 每个数都要自己兜住：这里任何一个 NaN 都会让 int 属性落回 0，
        // 界面上就会显示成「1 / 0」并且一页都切不出来。
        var n = page.pageSize
        if (!(n > 0)) n = 9
        var len = 0
        var list = page.visList
        if (list && list.length !== undefined) len = Number(list.length)
        if (!(len > 0)) return 1
        return Math.max(1, Math.ceil(len / n))
    }
    // 当前页内容：纯派生。
    // 以前这里是「property var pageList + refreshPage() 手动回填」，只在
    // visList / pageIdx / pageSize 变化时才写一次；一旦首帧三者都没变化（或回填时
    // visList 还没算出来），pageList 就永远是空数组 —— 卡片区一片黑、分页显示 1 / 0，
    // 而页头照样写着「11 项」。改成派生后没有这种时序问题。
    readonly property var pageList: {
        var n = page.pageSize
        if (!(n > 0)) n = 9
        var idx = Math.max(0, page.pageIdx)
        var start = idx * n
        var list = page.visList
        if (!list || list.length === undefined) return []
        return list.slice(start, start + n)
    }
    // 数据变少 / 每页条数变多时，把越界的页码夹回最后一页
    onPageCountChanged: if (page.pageIdx > page.pageCount - 1) page.pageIdx = page.pageCount - 1

    // ── 选中（Ctrl+A 全选当前筛选全集，跨页）──
    function selCount() {
        var n = 0
        for (var k in page.selected) n++
        return n
    }
    function selBreakdown() {
        var m = 0, s = 0, r = 0
        for (var k in page.selected) {
            var t = String(k).split("|")[0]
            if (t === "shader") s++
            else if (t === "resourcepack") r++
            else m++
        }
        return { mod: m, shader: s, pack: r }
    }
    function selectAllVisible() {
        var m = {}
        for (var i = 0; i < page.visList.length; ++i) m[page.visList[i].key] = true
        page.selected = m
    }
    function toggleSelect(key) {
        var m = {}
        for (var k in page.selected) if (k !== key) m[k] = page.selected[k]
        if (!page.selected[key]) m[key] = true
        page.selected = m
    }
    function clearSel() { page.selected = ({}) }

    // ── 实例 ──
    // 只列「当前实例文件夹里的」：versionDetails 是后端扫描 gameDir/versions 的结果，
    // 带 mcVersion / loaderType / isModpack；versionList 是完整在线清单（含 19w38a 这种
    // 从没装过的快照），拿它当实例列表就会列出一长串不能装的目标。
    function loadInstances() {
        if (!page.b) return
        var out = []
        var list = page.b.versionDetails || []
        for (var i = 0; i < list.length; ++i) {
            var v = list[i] || {}
            if (v.isModpack === true) continue                 // 整合包不当作安装目标
            var id = String(v.id || "")
            if (id.length === 0) continue
            var gd = String(page.b.getVersionGameDir(id) || "").replace(/[\\/]+$/, "")
            if (gd.length === 0) continue
            out.push({
                id: id, name: id,
                mc: String(v.mcVersion || ""),
                loader: page.normLoader(v.loaderType),
                gameDir: gd
            })
        }
        // 兜底：详情还没扫完时，本地已装 id 至少能列出来（版本/加载器先空着）
        if (out.length === 0) {
            var ids = page.b.installedVersions || []
            for (var j = 0; j < ids.length; ++j) {
                var vid = String(ids[j] || "")
                if (vid.length === 0) continue
                var g2 = String(page.b.getVersionGameDir(vid) || "").replace(/[\\/]+$/, "")
                if (g2.length === 0) continue
                out.push({ id: vid, name: vid, mc: "", loader: "", gameDir: g2 })
            }
        }
        page.instList = out
        var keep = false
        for (var k = 0; k < out.length; ++k) if (out[k].id === page.instId) { keep = true; break }
        if (!keep) page.instId = out.length > 0 ? out[0].id : ""
    }
    // 后端给的是「原版 / Fabric / Forge / NeoForge / Quilt」这种展示名，
    // Modrinth 的 loaders 是小写 id，这里归一化（空串 = 原版）。
    function normLoader(t) {
        var s = String(t || "").toLowerCase()
        if (s === "fabric") return "fabric"
        if (s === "forge") return "forge"
        if (s === "neoforge") return "neoforge"
        if (s === "quilt") return "quilt"
        return ""
    }
    function loaderLabel(l) {
        if (l === "fabric") return "Fabric"
        if (l === "forge") return "Forge"
        if (l === "neoforge") return "NeoForge"
        if (l === "quilt") return "Quilt"
        return ""
    }

    function curInst() {
        for (var i = 0; i < page.instList.length; ++i)
            if (page.instList[i].id === page.instId) return page.instList[i]
        return null
    }
    function instMc() { var t = page.curInst(); return t ? t.mc : "" }
    function instLoader() { var t = page.curInst(); return t ? t.loader : "" }

    // ══ 一键安装：严格串行，一个走完再走下一个 ══
    function startInstall() {
        if (page.installing) return
        var t = page.curInst()
        if (!t) { if (page.toast) page.toast.show(qsTr("先选一个实例"), 3000, "warning"); return }
        var keys = []
        for (var k in page.selected) keys.push(k)
        if (keys.length === 0) { if (page.toast) page.toast.show(qsTr("先勾选要安装的项"), 3000, "warning"); return }
        var jobs = []
        for (var i = 0; i < keys.length; ++i) {
            var it = null
            for (var j = 0; j < page.items.length; ++j)
                if (page.items[j].key === keys[i]) { it = page.items[j]; break }
            if (it) jobs.push(it)
        }
        page.queue = jobs
        page.results = []
        page.installing = true
        page.paused = false
        page.pausedDlId = -1
        page.waitingVers = null
        page.stageText = qsTr("准备中…")
        // 下载统一在「下载进度」页看进度，收藏页只留一句"安装到第几个"
        if (page.toast) page.toast.show(qsTr("开始安装，下载进度见侧栏「下载进度」"), 3200, "info")
        page.runNext()
    }

    // ── 暂停 / 继续（2026-01-02）──
    // 暂停落在两处：① 正在下这一个文件 → 交给后端断点暂停（abort + 记 offset，恢复时续传，
    // 沿用同一个 downloadId，队列那边的 pendingDownloadId 不用改）；② 刚发出版本请求还没回来
    // → 把回包存进 waitingVers，恢复时原样重放。
    function pauseInstall() {
        if (!page.installing || page.paused) return
        page.paused = true
        page.pausedDone = page.results.length
        jobWatch.stop()                         // 别让 90 秒兜底在暂停期间把这项判失败
        if (page.pendingDownloadId > 0 && page.b) {
            page.pausedDlId = page.pendingDownloadId
            page.b.pauseModFileDownload(page.pendingDownloadId)
            page.stageText = qsTr("已暂停（%1/%2）").arg(page.results.length + 1)
                                             .arg(page.results.length + page.queue.length + 1)
        } else {
            page.stageText = qsTr("已暂停")
        }
    }
    function resumeInstall() {
        if (!page.installing || !page.paused) return
        page.paused = false
        page.stageText = qsTr("安装中 %1/%2").arg(page.results.length + 1)
                                             .arg(page.results.length + page.queue.length + 1)
        jobWatch.restart()
        if (page.pausedDlId > 0) {
            var id = page.pausedDlId
            page.pausedDlId = -1
            page.b.resumeModFileDownload(id)
            return
        }
        if (page.waitingVers) {
            var w = page.waitingVers
            page.waitingVers = null
            if (w.failed) page.finishOne("fail")
            else page.onVersionsForJob(w.slug, w.vers, w.details)
        }
    }

    function runNext() {
        if (page.paused) return
        if (page.queue.length === 0) { page.finishInstall(); return }
        var it = page.queue.shift()
        page.curJob = it
        page.pendingVersions = []
        page.pendingDetails = ({})
        jobWatch.restart()
        var done = page.results.length
        page.stageText = qsTr("安装中 %1/%2").arg(done + 1).arg(done + page.queue.length + 1)
        // 统一走 Modrinth 的版本列表（CF 走 CF 适配层，当前仓库无 Key 时不在此列）
        if (it.source === "CurseForge") {
            if (it.type === "shader") page.b.fetchShaderVersionsCf(it.slug, page.instMc(), page.instLoader())
            else if (it.type === "resourcepack") page.b.fetchResourcepackVersionsCf(it.slug, page.instMc(), "")
            else page.b.fetchModVersionsCf(it.slug, page.instMc(), page.instLoader())
        } else {
            if (it.type === "shader") page.b.fetchShaderVersions([it.slug])
            else if (it.type === "resourcepack") page.b.fetchResourcepackVersions([it.slug])
            else page.b.fetchModVersions([it.slug])
        }
    }

    property var pendingVersions: []
    property var pendingDetails: ({})

    function onVersionsForJob(slug, vers, details) {
        if (!page.installing || !page.curJob || page.curJob.slug !== slug) return
        if (page.paused) { page.waitingVers = { slug: slug, vers: vers, details: details }; return }
        page.pendingVersions = vers || []
        page.pendingDetails = details || ({})
        var job = page.curJob
        var f = page.pickVersion(page.pendingVersions, page.pendingDetails,
                                 page.instMc(), page.instLoader(), job.type)
        // ① 没有适配实例（版本 + 加载器）的文件：记跳过，立刻下一个
        if (!f) {
            page.results.push({ title: job.title, type: job.type, status: "skip_nover" })
            page.curJob = null
            page.runNext()
            return
        }
        var inst = page.curInst()
        if (!inst) {
            page.results.push({ title: job.title, type: job.type, status: "skip_noinst" })
            page.curJob = null
            page.runNext()
            return
        }
        var destDir = inst.gameDir + "/" + page.typeDir(job.type)
        // ② 实例里还没有这个类型的目录（从没装过 mod/光影）：不替用户建，记跳过
        if (!page.b.dirExists(destDir)) {
            page.results.push({ title: job.title, type: job.type, status: "skip_nodir" })
            page.curJob = null
            page.runNext()
            return
        }
        var destPath = destDir + "/" + f.filename
        // ③ 覆盖：先删同名旧文件，后端查重就不再拦
        page.b.removeFile(destPath)
        page.startDownload(f, destPath)
    }

    // 调起下载。后端「已存在就跳过」是同步发信号 + 返回 id，所以不能先赋 id 再等信号，
    // 否则那条 skipped 落在 pendingDownloadId 更新之前，队列就永远停在「正在安装」。
    function startDownload(f, destPath) {
        page.syncSkipId = -1
        page.startingDownload = true
        var id = page.b.downloadModFile(String(f.url), destPath, String(f.filename),
                                        Number(f.size) || 0, String(f.sha1) || "")
        page.startingDownload = false
        if (page.syncSkipId >= 0) {
            page.pendingDownloadId = -1
            page.finishOne("ok")        // 已存在、内容一致 = 这一项本来就装好了
            return
        }
        if (id <= 0) {
            page.pendingDownloadId = -1
            page.finishOne("fail")      // 没入队（参数不全/路径不可写），别等一个永远不来的信号
            return
        }
        page.pendingDownloadId = id
        page.pendingJobFile = String(f.filename)
    }
    property string pendingJobFile: ""

    function finishOne(status) {
        jobWatch.stop()
        if (page.curJob)
            page.results.push({ title: page.curJob.title, type: page.curJob.type, status: status })
        page.pendingDownloadId = -1
        page.curJob = null
        page.runNext()
    }

    function finishInstall() {
        jobWatch.stop()
        page.installing = false
        page.stageText = ""
        page.paused = false
        page.pausedDlId = -1
        page.waitingVers = null
        var ok = 0, skip = [], fail = []
        for (var i = 0; i < page.results.length; ++i) {
            var r = page.results[i]
            if (r.status === "ok") ok++
            else if (r.status === "fail") fail.push(r.title)
            else skip.push(r)
        }
        var msg = qsTr("安装完成：成功 %1 项").arg(ok)
        if (skip.length > 0) msg += qsTr("，跳过 %1 项").arg(skip.length)
        if (fail.length > 0) msg += qsTr("，失败 %1 项").arg(fail.length)
        if (page.toast) page.toast.show(msg, 5200, skip.length > 0 ? "warning" : "info")
        page.skipList = skip
        page.clearSel()
        page.runReport = true
    }
    // 兜底：单项 90 秒没结果（后端没回信号 / 卡在网络）就记失败，队列继续，绝不原地卡住
    Timer {
        id: jobWatch
        interval: 90000
        repeat: false
        onTriggered: if (page.installing && page.curJob) page.finishOne("fail")
    }

    property var skipList: []
    property bool runReport: false

    // ── 信号：版本 / 下载 ──
    Connections {
        target: page.b
        ignoreUnknownSignals: true

        function onModVersionsPartial(slug, vers, details) {
            // 补全历史条目：优先，且不打断安装/前置解析（它们跑的时候 metaRunning 一般是 false）
            if (page.metaPending.length > 0 && slug === page.metaPending) {
                page.collectLoaders(details || ({}))
                page.metaPending = ""
                Favorites.patchMeta("mod|" + slug, { loaders: page.metaLoaders.join(",") })
                Qt.callLater(page.nextMeta)
                return
            }
            if (page.installing) page.onVersionsForJob(slug, vers, details)
            // 前置解析：拿到版本后按实例挑一个，再查它的 required 依赖
            else if (page.depResolving === slug) {
                var f = page.pickVersion(vers, details, page.depWaitMc, page.depWaitLoader, "mod")
                if (!f || !f.id) { page.depResolving = ""; Qt.callLater(page.resolveNextDep); return }
                page.b.fetchVersionDependencies(slug, String(f.id), page.depWaitMc, page.depWaitLoader)
                page.depPendingVersionId = String(f.id)
            }
        }
        function onShaderVersionsPartial(slug, vers, details) {
            if (page.installing) page.onVersionsForJob(slug, vers, details)
        }
        function onResourcepackVersionsPartial(slug, vers, details) {
            if (page.installing) page.onVersionsForJob(slug, vers, details)
        }
        // 版本列表拉失败（CF 没配 Key / 网络断了）必须立刻放行队列，
        // 否则要干等到 90 秒兜底，一整批 20 项就是半小时。
        function onResourceVersionsFailed(slug, err) {
            if (!page.installing) return
            if (page.paused) { page.waitingVers = { slug: slug, failed: true }; return }
            if (page.curJob && page.curJob.slug === slug) page.finishOne("fail")
        }
        function onVersionDependenciesResolved(versionId, deps) {
            if (page.depResolving.length === 0) return
            if (versionId !== page.depPendingVersionId) return
            var slug = page.depResolving
            page.depResolving = ""
            var list = deps || []
            for (var i = 0; i < list.length; ++i) {
                var d = list[i]
                if (String(d.dependency_type || "") !== "required") continue
                var dslug = String(d.slug || d.project_id || "")
                if (dslug.length === 0) continue
                if (page.depVisited[dslug]) continue
                page.depVisited[dslug] = true
                // 已经在这个夹里放着 → 静默，不重复加、不提示
                if (page.inFolder("mod", dslug, page.depRootFolder)) continue
                page.addDepItem(dslug, d)
                if (page.depQueue.length < 12) page.depQueue.push(dslug)
            }
            Qt.callLater(page.resolveNextDep)
        }
        function onModFileDownloadFinished(downloadId, success, filePath, displayName) {
            if (page.paused && downloadId === page.pendingDownloadId) return
            if (page.installing && downloadId === page.pendingDownloadId) {
                page.finishOne(success ? "ok" : "fail")
            }
        }
        function onModFileDownloadFailed(downloadId, errorDetail, displayName) {
            if (page.paused && downloadId === page.pendingDownloadId) return
            if (page.installing && downloadId === page.pendingDownloadId) page.finishOne("fail")
        }
        function onModFileDownloadSkipped(downloadId, filePath, reason, displayName) {
            if (!page.installing) return
            // downloadModFile() 调用栈内同步发的：先记下来，交给 startDownload 收尾
            if (page.startingDownload) { page.syncSkipId = downloadId; return }
            // 覆盖前已删过旧文件，走到这里是竞态（又被别人写回来了）：按成功计
            if (downloadId === page.pendingDownloadId) page.finishOne("ok")
        }
    }
    property string depPendingVersionId: ""

    function addDepItem(slug, d) {
        var existed = Favorites.has("mod", slug)
        Favorites.add("mod", slug, {
            source: "Modrinth",
            title: String(d.title || slug),
            zh: "", desc: "",
            icon: String(d.icon_url || ""),
            ver: String(d.version_number || "")
        }, page.depRootFolder)
        if (!existed) page.depAdded.push(String(d.title || slug))
    }

    // ══════════ UI ══════════
    Rectangle { anchors.fill: parent; color: Theme.bg }

    Column {
        anchors.fill: parent
        spacing: 0

        // ── 顶栏（整条横跨）──
        // 横向预算照 DownloadPage 那套：tab 是导航先留够，搜索框吃剩下的，
        // 剩不到 130 就把搜索框整个收起来 —— 宁可少一个入口，也不能让 tab / 搜索框互相压。
        // 副标题在窄窗自动收起（它是补充信息，不是操作）。
        Item {
            id: topBar
            width: parent.width
            height: page.topH
            readonly property bool wide: page.width >= 960
            readonly property real tabsNeed: tabsRow.implicitWidth
            readonly property real fixed: page.padH + topLeft.width + 14 + page.winBtnReserve
            readonly property real searchRoom: width - fixed - tabsNeed
            readonly property bool showSearch: searchRoom >= 130
            readonly property real searchW: Math.max(130, Math.min(220, searchRoom))

            Rectangle {
                anchors.left: parent.left; anchors.right: parent.right
                anchors.bottom: parent.bottom; height: 1; color: Theme.line
            }
            // 无边框窗口拖动（空白处按住即可拖，控件都盖在它上面）
            MouseArea {
                anchors.fill: parent
                onPressed: (m) => { if (page.b) page.b.beginWindowMove() }
            }

            Row {
                id: topLeft
                anchors.left: parent.left
                anchors.leftMargin: page.padH
                anchors.verticalCenter: parent.verticalCenter
                spacing: 10

                // 返回：与 DownloadPage 配置页同款方形图标钮
                Rectangle {
                    width: 30; height: 30; radius: Theme.rSm
                    color: backHover.containsMouse ? Theme.bgCard : "transparent"
                    SIcon { anchors.centerIn: parent; name: "arrow-left"; size: 16; color: Theme.fg2 }
                    MouseArea {
                        id: backHover
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            if (page.scope === "all") { page.scope = "folder"; page.pageIdx = 0; page.clearSel() }
                            else page.close()
                        }
                    }
                }

                Text {
                    text: page.scope === "all" ? qsTr("所有") : qsTr("收藏")
                    height: 30
                    verticalAlignment: Text.AlignVCenter
                    color: Theme.fg; font.family: Theme.fontFamily
                    font.pixelSize: 19; font.weight: Font.Bold
                }
                Text {
                    visible: topBar.wide
                    text: page.scope === "all"
                          ? qsTr("全部收藏夹 · %1 项").arg(page.items.length)
                          : qsTr("%1 · %2 项").arg(page.folderName(page.curFolder)).arg(page.countOf(page.curFolder))
                    height: 30
                    verticalAlignment: Text.AlignVCenter
                    color: Theme.fg4; font.family: Theme.fontFamily; font.pixelSize: 11
                }
            }

            Row {
                id: tabsRow
                anchors.left: topLeft.right
                anchors.leftMargin: 14
                anchors.verticalCenter: parent.verticalCenter
                spacing: 1
                Repeater {
                    model: page.catTabs
                    delegate: Rectangle {
                        width: t1.implicitWidth + 20; height: 28; radius: Theme.rSm
                        color: page.cat === modelData.key ? Theme.bgHover
                             : (t1Hov.containsMouse ? Theme.bgCard : "transparent")
                        Text {
                            id: t1
                            anchors.centerIn: parent
                            text: modelData.label
                            color: page.cat === modelData.key ? Theme.fg : Theme.fg2
                            font.family: Theme.fontFamily; font.pixelSize: 12
                            font.weight: page.cat === modelData.key ? Font.DemiBold : Font.Normal
                        }
                        MouseArea {
                            id: t1Hov
                            anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                page.cat = modelData.key
                                page.pageIdx = 0; page.clearSel()
                            }
                        }
                    }
                }
            }

            // 搜索：直接用全站统一的 SField（自带占位标签上浮/收起，不再自写 TextInput + 叠字）
            SField {
                id: searchField
                visible: topBar.showSearch
                width: topBar.showSearch ? topBar.searchW : 0
                height: 34
                anchors.right: parent.right
                anchors.rightMargin: page.winBtnReserve
                anchors.verticalCenter: parent.verticalCenter
                label: qsTr("搜索收藏")
                onEdited: (v) => { page.query = v; page.pageIdx = 0 }
            }
            Connections {
                target: searchField.input
                function onActiveFocusChanged() { page.inputFocused = searchField.input.activeFocus }
            }
            // 外部改 page.query（重置按钮）时回填输入框，聚焦中不覆盖，避免打断输入
            Binding {
                target: searchField
                property: "text"
                value: page.query
                when: !searchField.input.activeFocus
                restoreMode: Binding.RestoreNone
            }

            // 窗口按钮由 StageShell 统一提供（z:900，所有页面共用），这里不再自绘。
        }

        // ── 左栏 + 内容 ──
        Item {
            width: parent.width
            height: parent.height - page.topH

            // 收藏夹栏
            Item {
                id: sideCol
                width: page.scope === "all" ? 0 : page.sideW
                height: parent.height
                visible: page.scope !== "all"
                clip: true
                Rectangle {
                    anchors.right: parent.right; width: 1; height: parent.height; color: Theme.line
                }
                Column {
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.top: parent.top; anchors.topMargin: 12
                    anchors.margins: 10
                    spacing: 3
                    Repeater {
                        model: page.folders
                        Rectangle {
                            id: fRow
                            width: sideCol.width - 20; height: 40; radius: Theme.rSm
                            property bool hot: fHov.hovered
                            readonly property bool dropTarget: page.dragActive && page.dropHoverId === modelData.id
                            color: dropTarget ? Theme.bgHover
                                              : (page.curFolder === modelData.id && page.scope === "folder"
                                                 ? Theme.bgHover : (fRow.hot ? Theme.bgRaised : "transparent"))
                            border.width: dropTarget ? 1 : 0
                            border.color: Theme.accent
                            Behavior on color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                            HoverHandler { id: fHov }
                            // 卡片拖到这一行松手 = 加进这个收藏夹
                            DropArea {
                                anchors.fill: parent
                                keys: ["favcard"]
                                onEntered: page.dropHoverId = String(modelData.id)
                                onExited: if (page.dropHoverId === String(modelData.id)) page.dropHoverId = ""
                                onDropped: { page.dropHoverId = ""; page.dropIntoFolder(String(modelData.id)) }
                            }
                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 11
                                anchors.right: parent.right; anchors.rightMargin: 10
                                anchors.verticalCenter: parent.verticalCenter
                                height: 20
                                spacing: 10
                                Item {
                                    width: 16; height: parent.height
                                    SIcon {
                                        anchors.centerIn: parent
                                        name: modelData.locked ? "star-filled" : "folder"
                                        size: 16
                                        color: modelData.locked ? "#f5c542" : Theme.fg3
                                    }
                                }
                                Text {
                                    width: parent.width - 52
                                    height: parent.height
                                    verticalAlignment: Text.AlignVCenter
                                    text: modelData.name
                                    color: page.curFolder === modelData.id ? Theme.fg : Theme.fg2
                                    font.family: Theme.fontFamily; font.pixelSize: 13
                                    elide: Text.ElideRight
                                }
                                Text {
                                    height: parent.height
                                    verticalAlignment: Text.AlignVCenter
                                    text: page.countOf(modelData.id)
                                    color: Theme.fg4; font.family: Theme.fontFamily; font.pixelSize: 11
                                    visible: !fRow.hot
                                }
                            }
                            MouseArea {
                                anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    page.scope = "folder"
                                    page.curFolder = modelData.id
                                    page.pageIdx = 0
                                    page.clearSel()
                                }
                            }
                            // 管理入口：光标进这一行才出现，只有一个「···」，点开是重命名 / 删除
                            Item {
                                id: fMore
                                width: 22; height: 22
                                anchors.right: parent.right; anchors.rightMargin: 8
                                anchors.verticalCenter: parent.verticalCenter
                                visible: fRow.hot
                                Rectangle {
                                    anchors.fill: parent; radius: Theme.rSm
                                    color: mHov.containsMouse ? Theme.bgHover : "transparent"
                                }
                                Text {
                                    anchors.centerIn: parent
                                    text: "···"
                                    color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 13
                                }
                                MouseArea {
                                    id: mHov
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        folderMenu.targetId = modelData.id
                                        folderMenu.targetLocked = !!modelData.locked
                                        var g = fMore.mapToItem(null, 0, fMore.height + 4)
                                        folderMenu.x = Math.max(8, g.x - 146)
                                        folderMenu.y = Math.min(g.y, page.height - 84)
                                        folderMenu.open()
                                    }
                                }
                            }
                        }
                    }
                    Rectangle {
                        width: sideCol.width - 20; height: 36; radius: Theme.rSm
                        color: "transparent"
                        border.width: 1; border.color: Theme.line2
                        Row {
                            anchors.centerIn: parent; spacing: 6
                            SIcon { name: "plus"; size: 13; color: Theme.fg3 }
                            Text {
                                text: qsTr("新建收藏夹")
                                color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 12
                            }
                        }
                        MouseArea {
                            anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                            onClicked: page.openNewFolder()
                        }
                    }
                }
            }

            // 内容区
            Item {
                anchors.left: sideCol.right
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom

                Column {
                    anchors.fill: parent
                    spacing: 0

                    // 来源筛选行
                    Item {
                        width: parent.width; height: 44
                        Row {
                            anchors.left: parent.left; anchors.leftMargin: page.padH
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 6
                            Repeater {
                                model: page.srcChips
                                Rectangle {
                                    height: 28; radius: 14
                                    width: lbl.width + 24
                                    color: page.srcFilter === modelData ? Theme.bgHover : Theme.bgCard2
                                    Text {
                                        id: lbl
                                        anchors.centerIn: parent
                                        text: modelData.length === 0 ? qsTr("全部来源") : modelData
                                        color: page.srcFilter === modelData ? Theme.fg : Theme.fg3
                                        font.family: Theme.fontFamily; font.pixelSize: 12
                                    }
                                    MouseArea {
                                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                        onClicked: { page.srcFilter = modelData; page.pageIdx = 0 }
                                    }
                                }
                            }
                        }
                        Row {
                            // 真筛选，窄窗也保留；「重置」只留一个图标，有筛选时才出现
                            anchors.right: parent.right; anchors.rightMargin: page.padH
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 6

                            Rectangle {
                                id: loaderChip
                                height: 28; radius: 14
                                width: loaderChipTxt.implicitWidth + 30
                                color: page.loaderFilter.length > 0 ? Theme.bgHover : "transparent"
                                border.width: 1
                                border.color: page.loaderFilter.length > 0 ? Theme.line3 : Theme.line2
                                Text {
                                    id: loaderChipTxt
                                    anchors.centerIn: parent
                                    text: page.loaderChipText()
                                    color: page.loaderFilter.length > 0 ? Theme.fg : Theme.fg3
                                    font.family: Theme.fontFamily; font.pixelSize: 12
                                }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        page.filterMode = "loaders"
                                        var g = loaderChip.mapToItem(null, 0, loaderChip.height + 6)
                                        filterMenu.x = Math.max(8, Math.min(g.x, page.width - 160))
                                        filterMenu.y = Math.min(g.y, page.height - 190)
                                        filterMenu.open()
                                    }
                                }
                            }

                            Rectangle {
                                id: envChip
                                height: 28; radius: 14
                                width: envChipTxt.implicitWidth + 30
                                color: page.envFilter.length > 0 ? Theme.bgHover : "transparent"
                                border.width: 1
                                border.color: page.envFilter.length > 0 ? Theme.line3 : Theme.line2
                                Text {
                                    id: envChipTxt
                                    anchors.centerIn: parent
                                    text: page.envChipText()
                                    color: page.envFilter.length > 0 ? Theme.fg : Theme.fg3
                                    font.family: Theme.fontFamily; font.pixelSize: 12
                                }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        page.filterMode = "env"
                                        var g2 = envChip.mapToItem(null, 0, envChip.height + 6)
                                        filterMenu.x = Math.max(8, Math.min(g2.x, page.width - 160))
                                        filterMenu.y = Math.min(g2.y, page.height - 190)
                                        filterMenu.open()
                                    }
                                }
                            }

                            Rectangle {
                                visible: page.filtersActive() || page.query.length > 0
                                width: 28; height: 28; radius: 14
                                color: resetHov.containsMouse ? Theme.bgHover : "transparent"
                                border.width: 1; border.color: Theme.line2
                                SIcon { anchors.centerIn: parent; name: "x"; size: 12; color: Theme.fg3 }
                                MouseArea {
                                    id: resetHov
                                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: page.clearFilters()
                                }
                            }
                        }
                    }

                    // 卡片网格 / 列表（窄窗自动切成一列）
                    // 之前 cellWidth 写死 (width+14)/3：窗口一缩到 800 出头，每格只剩 ~150，
                    // 标题被 elide 成「…」、底部「下载量 日期 来源」三串字直接叠在一起。
                    Item {
                        width: parent.width
                        height: parent.height - 44 - 60
                        clip: true

                        GridView {
                            id: grid
                            ScrollBar.vertical: SScrollBar {}
                            anchors.fill: parent
                            anchors.leftMargin: page.padH
                            anchors.rightMargin: page.padH
                            anchors.topMargin: 4
                            readonly property bool listMode: page.gridCols === 1
                            cellWidth: (width + page.cellGap) / Math.max(1, page.gridCols)
                            // 宽度变了才回写列数：pageSize（每页条数）靠它算，两者必须同一个值
                            onWidthChanged: page.gridCols = page.colsFor(width)
                            Component.onCompleted: page.gridCols = page.colsFor(width)
                            cellHeight: listMode ? 88 : 138
                            model: page.pageList
                            boundsBehavior: Flickable.StopAtBounds

                            delegate: Rectangle {
                                required property var modelData
                                readonly property bool sel: !!page.selected[modelData.key]
                                readonly property bool listMode: grid.listMode
                                width: grid.cellWidth - page.cellGap
                                height: listMode ? 80 : 124
                                radius: Theme.rMd
                                color: sel ? Theme.bgHover : Theme.bgCard
                                border.width: 1
                                border.color: sel ? Theme.accent : Theme.line
                                // 拖向左侧收藏夹时把自己压暗，说明"正在搬这一张"
                                opacity: hov.drag.active ? 0.45 : 1
                                Behavior on opacity { NumberAnimation { duration: Theme.durFast } }

                                // 拖拽载体：真正被 drag.target 搬着走的 1×1 空件（本身不可见）
                                Item {
                                    id: dragCarrier
                                    width: 1; height: 1
                                    // 给全局 SDropZone 认的标记：这是页内卡片，不是文件
                                    readonly property bool isFavCardDrag: true
                                    Drag.active: hov.drag.active
                                    Drag.dragType: Drag.Internal
                                    Drag.keys: ["favcard"]
                                    Drag.mimeData: ({ "text/plain": String(modelData.key) })
                                    Drag.hotSpot: Qt.point(0, 0)
                                }

                                // 选中框（列表态垂直居中，卡片态贴左上）
                                Rectangle {
                                    x: 9
                                    y: listMode ? (parent.height - 16) / 2 : 9
                                    width: 16; height: 16; radius: 4
                                    visible: sel || hov.containsMouse
                                    color: sel ? Theme.accent : "transparent"
                                    border.width: 1.5
                                    border.color: sel ? Theme.accent : Theme.line3
                                    SIcon {
                                        anchors.centerIn: parent; name: "check"; size: 10
                                        color: Theme.accentFg; visible: sel
                                    }
                                }

                                // ── 列表态：一行排开（图标 / 标题+描述 / 下载量·日期 / 来源 / 星标）──
                                Row {
                                    visible: listMode
                                    anchors.left: parent.left; anchors.leftMargin: 34
                                    anchors.right: parent.right; anchors.rightMargin: 12
                                    anchors.verticalCenter: parent.verticalCenter
                                    height: 44
                                    spacing: 10

                                    Rectangle {
                                        width: 40; height: 40; radius: 8
                                        color: Theme.bgCard2; clip: true
                                        Image {
                                            anchors.fill: parent
                                            source: modelData.icon
                                            fillMode: Image.PreserveAspectCrop
                                            asynchronous: true
                                            visible: String(modelData.icon || "").length > 0
                                        }
                                        Text {
                                            anchors.centerIn: parent
                                            visible: String(modelData.icon || "").length === 0
                                            text: String(modelData.title || "?").substring(0, 2)
                                            color: Theme.fg3; font.family: Theme.fontFamily
                                            font.pixelSize: 12; font.weight: Font.DemiBold
                                        }
                                    }
                                    Column {
                                        width: Math.max(80, parent.width - 40 - 10 - 118 - 24 - 10 - 10)
                                        spacing: 3
                                        Text {
                                            width: parent.width
                                            text: modelData.zh && modelData.zh.length > 0 ? modelData.zh : modelData.title
                                            color: Theme.fg; font.family: Theme.fontFamily
                                            font.pixelSize: 13; font.weight: Font.DemiBold
                                            elide: Text.ElideRight
                                        }
                                        Text {
                                            width: parent.width
                                            text: modelData.desc || modelData.title
                                            color: Theme.fg3; font.family: Theme.fontFamily
                                            font.pixelSize: 11; elide: Text.ElideRight
                                        }
                                    }
                                    Text {
                                        width: 118
                                        height: 44
                                        verticalAlignment: Text.AlignVCenter
                                        horizontalAlignment: Text.AlignRight
                                        text: page.fmtDl(modelData.dl)
                                              + (String(modelData.date || "").length >= 10
                                                 ? "  " + String(modelData.date).substring(0, 10) : "")
                                        color: Theme.fg4; font.family: Theme.fontFamily; font.pixelSize: 11
                                        elide: Text.ElideRight
                                    }
                                }

                                // ── 卡片态：图标 + 标题 / 描述 / 底部两段（原来三栏并排会叠字）──
                                Column {
                                    visible: !listMode
                                    anchors.fill: parent
                                    anchors.margins: 12
                                    anchors.leftMargin: 32
                                    spacing: 6

                                    Row {
                                        width: parent.width
                                        spacing: 10
                                        Rectangle {
                                            width: 38; height: 38; radius: 8
                                            color: Theme.bgCard2; clip: true
                                            Image {
                                                anchors.fill: parent
                                                source: modelData.icon
                                                fillMode: Image.PreserveAspectCrop
                                                asynchronous: true
                                                visible: String(modelData.icon || "").length > 0
                                            }
                                            Text {
                                                anchors.centerIn: parent
                                                visible: String(modelData.icon || "").length === 0
                                                text: String(modelData.title || "?").substring(0, 2)
                                                color: Theme.fg3; font.family: Theme.fontFamily
                                                font.pixelSize: 12; font.weight: Font.DemiBold
                                            }
                                        }
                                        Column {
                                            width: Math.max(60, parent.width - 38 - 10 - 26)
                                            spacing: 1
                                            Text {
                                                width: parent.width
                                                text: modelData.zh && modelData.zh.length > 0 ? modelData.zh : modelData.title
                                                color: Theme.fg; font.family: Theme.fontFamily
                                                font.pixelSize: 13; font.weight: Font.DemiBold
                                                elide: Text.ElideRight
                                            }
                                            Text {
                                                width: parent.width
                                                text: modelData.title
                                                color: Theme.fg4; font.family: Theme.fontFamily
                                                font.pixelSize: 11; elide: Text.ElideRight
                                                visible: text.length > 0 && text !== modelData.zh
                                            }
                                        }
                                    }

                                    Text {
                                        width: parent.width
                                        height: 34
                                        text: modelData.desc || ""
                                        color: Theme.fg3; font.family: Theme.fontFamily
                                        font.pixelSize: 11
                                        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                                        maximumLineCount: 2; elide: Text.ElideRight
                                    }

                                    // 底部：左边「下载量 · 日期」右边「来源」，两段各自 elide，永远不会叠
                                    Item {
                                        width: parent.width; height: 16
                                        Text {
                                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                            width: Math.max(0, parent.width - srcTxt.width - 8)
                                            text: page.fmtDl(modelData.dl)
                                                  + (String(modelData.date || "").length >= 10
                                                     ? "  ·  " + String(modelData.date).substring(0, 10) : "")
                                            color: Theme.fg4; font.family: Theme.fontFamily; font.pixelSize: 11
                                            elide: Text.ElideRight
                                        }
                                        Text {
                                            id: srcTxt
                                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                            text: modelData.source === "CurseForge" ? "CurseForge" : "Modrinth"
                                            color: modelData.source === "CurseForge" ? Theme.warn : Theme.ok
                                            font.family: Theme.fontFamily; font.pixelSize: 10
                                        }
                                    }
                                }

                                MouseArea {
                                    id: hov
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: page.toggleSelect(modelData.key)
                                    // 拖动超过 6px 才算拖：单击选中不受影响
                                    drag.target: dragCarrier
                                    drag.threshold: 6
                                    onPressed: page.beginDragKeys(modelData.key)
                                    onPositionChanged: page.dragActive = drag.active
                                    // 松手就复位：drag.active 在松手那一瞬仍是 true，
                                    // 只按它判断会把这个状态永久留在 true 上（拖入遮罩就一直被禁用）
                                    onReleased: page.dragActive = false
                                    onCanceled: { page.dragActive = false; page.dragKeys = [] }
                                }

                                // 列表态星标（右侧居中）
                                Item {
                                    width: 24; height: 24
                                    visible: listMode
                                    anchors.right: parent.right; anchors.rightMargin: 12
                                    anchors.verticalCenter: parent.verticalCenter
                                    SIcon { anchors.centerIn: parent; name: "star-filled"; size: 15; color: "#f5c542" }
                                    MouseArea {
                                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                        onClicked: {
                                            page.unstar(modelData.type, modelData.slug)
                                            if (page.toast) page.toast.show(qsTr("已取消收藏 %1").arg(modelData.title), 2600, "info")
                                        }
                                    }
                                }

                                // 卡片态星标（右上角，光标进来才亮）
                                Rectangle {
                                    width: 24; height: 24; radius: 12
                                    visible: !listMode && hov.containsMouse
                                    anchors.right: parent.right; anchors.rightMargin: 8
                                    anchors.top: parent.top; anchors.topMargin: 8
                                    color: Theme.bgCard2
                                    border.width: 1; border.color: Theme.line2
                                    SIcon { anchors.centerIn: parent; name: "star-filled"; size: 13; color: "#f5c542" }
                                    MouseArea {
                                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                        onClicked: {
                                            page.unstar(modelData.type, modelData.slug)
                                            if (page.toast) page.toast.show(qsTr("已取消收藏 %1").arg(modelData.title), 2600, "info")
                                        }
                                    }
                                }
                            }
                        }

                        // 空状态
                        Column {
                            anchors.centerIn: parent
                            width: 360
                            spacing: 8
                            visible: page.visList.length === 0
                            Text {
                                width: parent.width
                                horizontalAlignment: Text.AlignHCenter
                                text: page.items.length === 0 ? qsTr("收藏夹还是空的")
                                                              : qsTr("没有匹配的结果")
                                color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 13
                            }
                            Text {
                                width: parent.width
                                horizontalAlignment: Text.AlignHCenter
                                text: page.items.length === 0
                                      ? qsTr("在资源库里点卡片右上角的星标即可收藏")
                                      : qsTr("换个关键词，或把来源切回全部来源")
                                color: Theme.fg4; font.family: Theme.fontFamily; font.pixelSize: 11
                            }
                        }
                    }

                    // 底部：实例 / 一键安装 / 分页
                    Item {
                        width: parent.width; height: 60
                        // 不透明底：不加的话网格最后一行会从底栏下面透出来，看着像"底栏压着卡片"
                        Rectangle { anchors.fill: parent; color: Theme.bg }
                        Rectangle {
                            anchors.top: parent.top; width: parent.width; height: 1; color: Theme.line
                        }
                        Row {
                            anchors.left: parent.left; anchors.leftMargin: page.padH
                            anchors.verticalCenter: parent.verticalCenter
                            height: 30
                            spacing: 8

                            Rectangle {
                                height: 30; radius: Theme.rSm; width: instRow.width + 20
                                color: Theme.bgCard2; border.width: 1; border.color: Theme.line2
                                Row {
                                    id: instRow
                                    anchors.centerIn: parent; spacing: 7
                                    SIcon { name: "box"; size: 13; color: Theme.fg3 }
                                    Text {
                                        text: {
                                            var t = page.curInst()
                                            return t ? (t.name + "  " + (t.loader.length > 0 ? page.loaderLabel(t.loader) : qsTr("原版")))
                                                     : qsTr("未选实例")
                                        }
                                        color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 12
                                    }
                                    SIcon { name: "chevron-down"; size: 12; color: Theme.fg4 }
                                }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: instPopup.open()
                                }
                            }

                            SButton {
                                id: instBtn
                                kind: 0
                                height: 40
                                width: Math.min(240, implicitWidth)
                                text: page.installing ? page.stageText
                                                      : qsTr("一键安装到选中实例%1")
                                                        .arg(page.selCount() > 0 ? "（" + page.selCount() + "）" : "")
                                busy: page.installing && !page.paused
                                onClicked: page.startInstall()
                            }

                            // 安装途中才能暂停：暂停后按钮变「继续」，主按钮停转但保留进度文案
                            SButton {
                                visible: page.installing
                                kind: 1
                                height: 40
                                width: Math.min(96, implicitWidth)
                                text: page.paused ? qsTr("继续") : qsTr("暂停")
                                onClicked: page.paused ? page.resumeInstall() : page.pauseInstall()
                            }
                        }

                        Row {
                            anchors.right: parent.right; anchors.rightMargin: page.padH
                            anchors.verticalCenter: parent.verticalCenter
                            height: 28
                            spacing: 6
                            Text {
                                height: parent.height
                                verticalAlignment: Text.AlignVCenter
                                text: (page.pageIdx + 1) + " / " + page.pageCount
                                color: Theme.fg4; font.family: Theme.fontFamily; font.pixelSize: 12
                            }
                            Rectangle {
                                width: 62; height: 28; radius: Theme.rSm
                                color: Theme.bgCard2
                                opacity: page.pageIdx <= 0 ? 0.4 : 1
                                Text {
                                    anchors.centerIn: parent; text: qsTr("上一页")
                                    color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 12
                                }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: if (page.pageIdx > 0) page.pageIdx--
                                }
                            }
                            Rectangle {
                                width: 62; height: 28; radius: Theme.rSm
                                color: Theme.bgCard2
                                opacity: page.pageIdx >= page.pageCount - 1 ? 0.4 : 1
                                Text {
                                    anchors.centerIn: parent; text: qsTr("下一页")
                                    color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 12
                                }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: if (page.pageIdx < page.pageCount - 1) page.pageIdx++
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // ── 批量条 ──
    Rectangle {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom; anchors.bottomMargin: 72
        width: batchRow.width + 20; height: 44; radius: Theme.rMd
        color: Theme.bgRaised
        border.width: 1; border.color: Theme.line2
        visible: page.selCount() > 0
        Row {
            id: batchRow
            anchors.centerIn: parent
            height: 28
            spacing: 8
            Text {
                height: parent.height
                verticalAlignment: Text.AlignVCenter
                text: {
                    var bd = page.selBreakdown()
                    var parts = []
                    if (bd.mod > 0) parts.push("Mod " + bd.mod)
                    if (bd.shader > 0) parts.push(qsTr("光影") + " " + bd.shader)
                    if (bd.pack > 0) parts.push(qsTr("资源包") + " " + bd.pack)
                    return qsTr("已选 %1 项（%2）").arg(page.selCount()).arg(parts.join(" · "))
                }
                color: Theme.fg; font.family: Theme.fontFamily; font.pixelSize: 12
            }
            Rectangle {
                width: 1; height: 20; color: Theme.line2
            }
            Rectangle {
                height: 28; radius: Theme.rSm; width: biTxt.width + 20; color: Theme.accent
                Text {
                    id: biTxt
                    anchors.centerIn: parent; text: qsTr("安装到实例")
                    color: Theme.accentFg; font.family: Theme.fontFamily; font.pixelSize: 12
                }
                MouseArea {
                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                    onClicked: page.startInstall()
                }
            }
            Rectangle {
                height: 28; radius: Theme.rSm; width: buTxt.width + 20; color: Theme.bgCard
                Text {
                    id: buTxt
                    anchors.centerIn: parent; text: qsTr("取消收藏")
                    color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 12
                }
                MouseArea {
                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        var keys = []
                        for (var k in page.selected) keys.push(k)
                        for (var i = 0; i < keys.length; ++i) Favorites.removeByKey(keys[i])
                        page.clearSel()
                    }
                }
            }
            Rectangle {
                height: 28; radius: Theme.rSm; width: bcTxt.width + 20; color: Theme.bgCard
                Text {
                    id: bcTxt
                    anchors.centerIn: parent; text: qsTr("取消选择")
                    color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 12
                }
                MouseArea {
                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                    onClicked: page.clearSel()
                }
            }
        }
    }

    // ── 实例选择（贴着底栏往上弹，限高 320、可滚动）──
    // 不能用 anchors.centerIn：Popup 不吃 anchors，内容又没上限，实例一多就整屏炸开。
    Popup {
        id: instPopup
        width: 260
        padding: 6
        modal: false
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        x: page.padH
        y: Math.max(8, page.height - height - 58)
        height: Math.min(320, Math.max(64, instView.contentHeight + 12))
        background: Rectangle {
            color: Theme.bgRaised; radius: Theme.rMd
            border.width: 1; border.color: Theme.line2
        }
        contentItem: Item {
            ListView {
                id: instView
                ScrollBar.vertical: SScrollBar {}
                anchors.fill: parent
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                model: page.instList
                delegate: Rectangle {
                    width: instView.width
                    height: 34
                    radius: Theme.rSm
                    color: page.instId === modelData.id ? Theme.bgHover : "transparent"
                    Text {
                        anchors.left: parent.left; anchors.leftMargin: 8
                        anchors.right: parent.right; anchors.rightMargin: 8
                        anchors.verticalCenter: parent.verticalCenter
                        text: modelData.name
                              + (modelData.mc.length > 0 ? "  " + modelData.mc : "")
                              + (modelData.loader.length > 0 ? "  " + page.loaderLabel(modelData.loader) : qsTr("  原版"))
                        color: page.instId === modelData.id ? Theme.fg : Theme.fg2
                        elide: Text.ElideRight
                        font.family: Theme.fontFamily; font.pixelSize: 12
                    }
                    MouseArea {
                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                        onClicked: { page.instId = modelData.id; instPopup.close() }
                    }
                }
            }
            Text {
                anchors.centerIn: parent
                visible: page.instList.length === 0
                text: qsTr("还没有可用的实例")
                color: Theme.fg4; font.family: Theme.fontFamily; font.pixelSize: 12
            }
        }
        onOpened: page.loadInstances()
    }

    // ── 新建 / 重命名收藏夹 ──
    property bool newFolderOpen: false
    property string folderEditId: ""           // 空 = 新建，非空 = 重命名
    readonly property bool folderRenaming: page.folderEditId.length > 0
    function openNewFolder() { page.folderEditId = ""; page.newFolderOpen = true; folderInput.text = "" }
    function openRenameFolder(fid) {
        page.folderEditId = fid
        page.newFolderOpen = true
        folderInput.text = Favorites.folderName(fid)
        folderInput.selectAll()
    }

    // 筛选菜单（加载器 / 环境共用一个，内容按 filterMode 切）
    Popup {
        id: filterMenu
        width: 156; padding: 6
        modal: false
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        background: Rectangle {
            color: Theme.bgRaised; radius: Theme.rMd
            border.width: 1; border.color: Theme.line2
        }
        contentItem: Column {
            spacing: 2
            Repeater {
                model: page.filterOpts
                delegate: Rectangle {
                    width: parent.width; height: 30; radius: Theme.rSm
                    readonly property bool on: (page.filterMode === "env" ? page.envFilter : page.loaderFilter) === modelData.v
                    color: oHov.containsMouse ? Theme.bgHover : "transparent"
                    Text {
                        anchors.left: parent.left; anchors.leftMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        text: modelData.t
                        color: parent.on ? Theme.accentText : Theme.fg2
                        font.family: Theme.fontFamily; font.pixelSize: 12
                        font.weight: parent.on ? Font.DemiBold : Font.Normal
                    }
                    SIcon {
                        visible: parent.on
                        anchors.right: parent.right; anchors.rightMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        name: "check"; size: 12; color: Theme.accentText
                    }
                    MouseArea {
                        id: oHov
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            if (page.filterMode === "env") page.envFilter = modelData.v
                            else page.loaderFilter = modelData.v
                            page.pageIdx = 0; page.clearSel()
                            filterMenu.close()
                        }
                    }
                }
            }
        }
    }

    // 左栏「···」弹出的菜单
    Popup {
        id: folderMenu
        property string targetId: ""
        property bool targetLocked: false
        width: 168; padding: 6
        modal: false
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        background: Rectangle {
            color: Theme.bgRaised; radius: Theme.rMd
            border.width: 1; border.color: Theme.line2
        }
        contentItem: Column {
            spacing: 2
            Rectangle {
                width: parent.width; height: 32; radius: Theme.rSm
                color: rHov.containsMouse && !folderMenu.targetLocked ? Theme.bgHover : "transparent"
                Text {
                    anchors.left: parent.left; anchors.leftMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("重命名")
                    color: folderMenu.targetLocked ? Theme.fg4 : Theme.fg2
                    font.family: Theme.fontFamily; font.pixelSize: 12
                }
                MouseArea {
                    id: rHov
                    anchors.fill: parent
                    hoverEnabled: true
                    enabled: !folderMenu.targetLocked
                    cursorShape: folderMenu.targetLocked ? Qt.ArrowCursor : Qt.PointingHandCursor
                    onClicked: {
                        var id0 = folderMenu.targetId
                        folderMenu.close()
                        page.openRenameFolder(id0)
                    }
                }
            }
            Rectangle {
                width: parent.width; height: 32; radius: Theme.rSm
                color: dHov.containsMouse && !folderMenu.targetLocked ? Theme.bgHover : "transparent"
                Text {
                    anchors.left: parent.left; anchors.leftMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("删除收藏夹")
                    color: folderMenu.targetLocked ? Theme.fg4 : Theme.danger
                    font.family: Theme.fontFamily; font.pixelSize: 12
                }
                MouseArea {
                    id: dHov
                    anchors.fill: parent
                    hoverEnabled: true
                    enabled: !folderMenu.targetLocked
                    cursorShape: folderMenu.targetLocked ? Qt.ArrowCursor : Qt.PointingHandCursor
                    onClicked: {
                        var id1 = folderMenu.targetId
                        folderMenu.close()
                        if (Favorites.removeFolder(id1)) {
                            page.pageIdx = 0
                            page.clearSel()
                            if (page.toast) page.toast.show(qsTr("已删除收藏夹"), 2200, "info")
                        }
                    }
                }
            }
        }
    }
    Popup {
        id: folderPopup
        visible: page.newFolderOpen
        width: 320; padding: 16
        anchors.centerIn: parent
        modal: false
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        onClosed: { page.newFolderOpen = false; page.folderEditId = "" }
        background: Rectangle {
            color: Theme.bgRaised; radius: Theme.rMd
            border.width: 1; border.color: Theme.line2
        }
        contentItem: Column {
            spacing: 10
            Text {
                text: page.folderRenaming ? qsTr("重命名收藏夹") : qsTr("新建收藏夹")
                color: Theme.fg; font.family: Theme.fontFamily; font.pixelSize: 14; font.weight: Font.DemiBold
            }
            Rectangle {
                width: parent.width; height: 34; radius: Theme.rSm
                color: Theme.bgInput; border.width: 1; border.color: Theme.line
                TextInput {
                    id: folderInput
                    anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 10
                    verticalAlignment: TextInput.AlignVCenter
                    color: Theme.fg; font.family: Theme.fontFamily; font.pixelSize: 13
                    selectionColor: Theme.accentSoft; selectedTextColor: Theme.fg
                }
            }
            Row {
                width: parent.width
                spacing: 8
                Item { width: parent.width - 160; height: 1 }
                Rectangle {
                    width: 68; height: 30; radius: Theme.rSm; color: Theme.bgCard
                    Text {
                        anchors.centerIn: parent; text: qsTr("取消")
                        color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 12
                    }
                    MouseArea {
                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                        onClicked: folderPopup.close()
                    }
                }
                Rectangle {
                    width: 68; height: 30; radius: Theme.rSm; color: Theme.accent
                    Text {
                        anchors.centerIn: parent
                        text: page.folderRenaming ? qsTr("保存") : qsTr("创建")
                        color: Theme.accentFg; font.family: Theme.fontFamily; font.pixelSize: 12
                    }
                    MouseArea {
                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            var name = folderInput.text.trim()
                            if (name.length === 0) return
                            if (page.folderRenaming) {
                                Favorites.renameFolder(page.folderEditId, name)
                            } else {
                                var nid = Favorites.addFolder(name)
                                if (nid.length > 0) page.curFolder = nid
                            }
                            folderPopup.close()
                        }
                    }
                }
            }
        }
    }

    // Ctrl+A：全选当前筛选结果（跨页）；输入框聚焦时让 TextInput 自己处理
    Shortcut {
        sequence: "Ctrl+A"
        enabled: !page.inputFocused
        onActivated: page.selectAllVisible()
    }
    Shortcut {
        sequence: "Esc"
        enabled: !page.inputFocused
        onActivated: page.clearSel()
    }

    // 页面显示时刷新实例列表
    function refreshOnShow() {
        page.loadFav()
        page.loadInstances()
        if (page.pageIdx > page.pageCount - 1) page.pageIdx = page.pageCount - 1
        Qt.callLater(page.startMetaFill)
    }
}
