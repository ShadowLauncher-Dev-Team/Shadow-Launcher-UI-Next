// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
import QtQuick.Window
import QtQuick.Controls.Basic
import QtQuick.Dialogs
import ShadowLauncher.Next

// 资源详情页（全屏独立页）：选游戏版本 + 加载器 → 展示最新文件与旧版本、前置依赖，支持单文件/批量下载。
// 交互：① 选游戏版本 → ② 选加载器（只列该版本有文件的）→ 展示该组合最新文件 + 折叠旧版 + 前置
// 全页独立：打开时侧栏收起（StageShell 里 resDetailOpen 计入 fullOpen），整页 anchors.fill 整窗，
// 自带不透明底 + 全屏拦截层，不存在"点空白穿透到底层页面"。
Item {
    id: page
    property string kind: "mod"
    property var item: ({})
    property var toast: null
    readonly property var b: (typeof backend !== "undefined") ? backend : null
    signal back()
    // 本页发起的文件下载全部提交完毕（保存对话框都走完了）
    signal downloadsStarted()

    readonly property string slug: item.slug || ""
    // 左右边距必须对称：详情页是「左内容 + 右安装栏」两栏，右栏自己就是一块卡片，
    // 再额外吃 Theme.padR(104) 会让右侧空白比左侧多 40px，整页看着往左偏。
    readonly property int padL: narrow ? 32 : Theme.padL
    readonly property int padR: narrow ? 32 : Theme.padL

    // ── 外部跳转链接：后端按 slug / 标题解析 Modrinth / CurseForge / MC百科 地址 ──
    // 纯数字 slug = CurseForge id；否则是 Modrinth slug。后端还会按标题查百科 class 页。
    readonly property var projectLinks: {
        if (!page.b || page.slug.length === 0) return ({ mrUrl: "", cfUrl: "", mcmodUrl: "" })
        return page.b.resolveProjectLinks(page.item.title || "", page.slug, page.kind)
    }
    function openExternal(url) {
        if (url && url.length > 0) Qt.openUrlExternally(url)
    }

    // ══ MCQMH: 收藏 ══
    // 数据真源是 Favorites 单例（资源库卡片 / 收藏页 / 这里读写同一份），
    // 这一层只管「收藏按钮 + 补必需前置」。
    function favLoad() { /* 单例自持，无需加载 */ }
    function favSave() { /* 单例自己落盘 */ }
    function favAddOne(kind, slug, meta) {
        if (!Favorites.favable(kind) || Favorites.has(kind, slug)) return false
        Favorites.add(kind, slug, {
            source: meta && meta.source,
            title: meta && (meta.title || meta.zh),
            zh: meta && meta.zh,
            desc: meta && meta.desc,
            icon: meta && (meta.icon || meta.iconUrl),
            downloads: meta && meta.downloads,
            dateModified: meta && meta.dateModified,
            ver: meta && meta.ver,
            loaders: meta && meta.loaders,
            env: meta && meta.env
        }, "default")
        return true
    }
    function toggleFavorite() {
        if (page.slug.length === 0) return
        // 数据包 / 整合包不是「按实例装一个文件」的东西，收进收藏夹既装不了也说不清
        if (!Favorites.favable(page.kind)) {
            if (page.toast)
                page.toast.show(qsTr("%1不能收藏").arg(page.kind === "modpack" ? qsTr("整合包") : qsTr("数据包")), 2600, "warning")
            return
        }
        if (page.faved) {
            Favorites.removeByKey(page.favKey)
            if (page.toast) page.toast.show(qsTr("已取消收藏"), 2000, "info")
            return
        }
        page.favAddOne(page.kind, page.slug, page.item)
        if (page.toast) page.toast.show(qsTr("已收藏「%1」").arg(page.item.zh || page.item.title || page.slug), 1800, "info")
        // 只有 Mod 有必需前置；光影/资源包没有
        if (page.kind === "mod") page.favScanDeps()
    }

    // 逐个查必需前置并一起收藏（已在收藏夹里的静默跳过，不重复请求）
    function favScanDeps() {
        page.favQueue = [{ slug: page.slug, meta: page.item }]
        page.favSeen = {}
        page.favSeen[page.slug] = true
        page.favDepAdded = 0
        page.favNextDep()
    }
    function favNextDep() {
        if (!page.b) return
        if (!page.favQueue || page.favQueue.length === 0) {
            page.favPending = ""
            page.favDepPending = ""
            if (page.favDepAdded > 0 && page.toast)
                page.toast.show(qsTr("已一并收藏 %1 个必需前置").arg(page.favDepAdded), 2600, "info")
            return
        }
        var job = page.favQueue.shift()
        page.favCurJob = job
        page.favPending = job.slug
        page.b.fetchModVersions([job.slug])
    }
    // 从版本池里挑一个：release > beta > alpha，同档取日期最新
    function favPickVersion(vers, details) {
        var pool = []
        var gv = page.selGame || ""
        for (var i = 0; i < vers.length; ++i) {
            var v = vers[i] || {}
            var d = details[(v.gv || v.game_version || "") + "|" + (v.version_number || "")] || {}
            var gvs = d.game_version || []
            if (gv.length > 0 && gvs.length > 0 && gvs.indexOf(gv) < 0) continue
            var t = String(d.version_type || v.version_type || "release").toLowerCase()
            pool.push({
                id: v.id || d.id || "", type: t,
                date: String(d.date_published || v.date_published || ""),
                gv: v.gv || (gvs.length > 0 ? gvs[0] : "")
            })
        }
        if (pool.length === 0) return null
        pool.sort(function (a, b) {
            var ra = a.type === "release" ? 3 : (a.type === "beta" ? 2 : (a.type === "alpha" ? 1 : 0))
            var rb = b.type === "release" ? 3 : (b.type === "beta" ? 2 : (b.type === "alpha" ? 1 : 0))
            if (ra !== rb) return rb - ra
            if (a.date !== b.date) return a.date < b.date ? 1 : -1
            return 0
        })
        return pool[0]
    }
    // 版本池回来了：先把这个 mod 本身收进收藏夹（元数据取自入队时的那份），再查它的必需前置
    function favOnVersions(slug, vers, details) {
        if (page.favPending.length === 0 || slug !== page.favPending) return
        page.favPending = ""
        var job = page.favCurJob || ({ slug: slug, meta: null })
        page.favCurJob = null
        if (job.meta) page.favAddOneIfNew(slug, job.meta)
        var best = page.favPickVersion(vers || [], details || ({}))
        if (!best || String(best.id).length === 0) { page.favNextDep(); return }
        page.favDepPending = String(best.id)
        page.b.fetchVersionDependencies(slug, String(best.id), "", "")
    }
    function favAddOneIfNew(slug, meta) {
        if (page.favAddOne("mod", slug, meta || {})) page.favDepAdded++
    }
    function favOnDeps(versionId, deps) {
        if (page.favDepPending.length === 0 || versionId !== page.favDepPending) return
        page.favDepPending = ""
        var list = deps || []
        var q = page.favQueue || []
        for (var i = 0; i < list.length; ++i) {
            var d = list[i] || {}
            if (String(d.dependency_type || "required") !== "required") continue
            var ds = String(d.slug || "")
            if (ds.length === 0 || page.favSeen[ds]) continue
            if (Favorites.has("mod", ds)) { page.favSeen[ds] = true; continue }
            page.favSeen[ds] = true
            if (q.length < 12) q.push({ slug: ds, meta: {
                source: d.source || "Modrinth", title: d.title || ds,
                zh: d.title || "", desc: "", icon: d.icon_url || "",
                dl: "", date: ""
            } })
        }
        page.favQueue = q
        page.favNextDep()
    }
    // 窗口宽度而非自身宽度：侧栏收起/展开时自身宽度会变，用它判断会在动画最后一帧
    // 突然从宽布局切到窄布局（用户看到的「最后一刻震动卡一下」）
    readonly property bool narrow: (Window.window ? Window.window.width : width) < 900

    // 用户在「旧版本」里点中的那一行（空 = 用最新版）。
    // 没有它，旧版本列表只是「能展开看一眼」的纯展示 —— 点了没反应，也没法下载。
    property string pickedId: ""

    property var versions: []
    property var gameList: []
    property var loaderList: []
    property string selGame: ""
    property string selLoader: ""
    property bool loadingVersions: false
    // 版本列表拉取失败时的具体原因；空串 = 没失败。
    // 与「这个资源确实没有版本」严格分开：后者 versions 为空但这里为空串。
    property string versionsError: ""
    // CF：后端给的「全部支持的游戏版本」（来自 latestFilesIndexes）。
    // 下拉框用它，而不是从已下载的文件里反推 —— 否则文件数超过抓取上限时，
    // 老版本（如 JEI 的 1.16.5）压根不会出现在下拉里，用户无从选择。
    property var facetVersions: []
    // 按「游戏版本」缓存已拉到的条目：切换版本时不清空，避免来回切反复请求
    property var versionMap: ({})
    property var requestedCfGames: ({})
    property bool showOld: false
    property var deps: []

    // ── MCQMH: 收藏（数据在 Favorites 单例里，卡片 / 收藏页 / 这里同一份） ──
    // 收藏 Mod 时补前置用的队列（广度优先，去重，上限 12）
    property var favQueue: []
    property var favSeen: ({})
    property string favPending: ""
    property var favCurJob: null
    property string favDepPending: ""
    property int favDepAdded: 0
    readonly property string favKey: page.kind + "|" + page.slug
    // 单例的 items 是 property，改一次就会重新求值，不用再靠计数器刷新
    readonly property bool faved: page.kind.length > 0 && page.slug.length > 0 && Favorites.has(page.kind, page.slug)
    property var depChecked: ({})
    property bool depsLoading: false
    // CurseForge 项目（纯数字 slug）：依赖走 /mods/{id} 的 latestFiles，不是版本级接口
    readonly property bool isCfProject: /^[0-9]+$/.test(slug)
    property var cfDepsCache: ({})      // slug → 依赖列表（同一资源的游戏版本/加载器切换不重复拉）
    property string cfDepsPending: ""
    property var fileCache: ({})
    property var dlQueue: []
    property var pendingJob: null
    property var pendingModpackInstall: null
    // 每次筛选持有独立编号，离页、切换文件或重新筛选后忽略旧结果。
    property var pendingModInstall: null
    property var modInstallTargets: []
    property int modInstallIndex: -1
    property int modMatchId: 0
    property bool modMatchBusy: false
    property var validatingTarget: null
    property string modMatchError: ""
    readonly property bool modInstanceMatchingEnabled: !page.b || !page.b.settings()
        || page.b.settings().modInstanceMatchingEnabled
    property string modpackInstallName: ""
    property string modpackInstallNameError: ""
    property string modpackInstallError: ""
    property string status: ""
    // 批量下载：一次选文件夹，全部文件按各自文件名落盘（保存对话框一次只能选一个文件，
    // 逐个弹框既慢又不符合"一起下载"的语义）。
    property string targetDir: ""
    // 批量模式：第一份走"另存为"，其余用它的目录
    property bool batchMode: false
    property bool batchStarted: false
    property bool batchFilling: false
    property int planTotal: 0
    property bool dialogBusy: false
    property var planJobs: []
    property var pendingDeps: ({})
    // 前置拿不到下载信息时不能静默丢 —— 这里是「这次实际被跳过」的清单，提交完要报给用户。
    property var missedDeps: []
    // 本次因「同一 project 多版本 / 同一目标文件」被去重掉多少条（2026-12-03）
    property int droppedDups: 0
    // 本次因「目标目录已有同名文件」被跳过多少条（2026-12-03）—— 同样要报给用户
    property int skippedExisting: 0
    // 已存在跳过的文件名清单（最多列 3 个，其余按数量报）
    property var skippedNames: []
    // 入场：三段错峰浮现（选择器 → 文件卡 → 右栏），每段间隔 staggerStep。
    // 用递增段号而不是 bool：bool 在同一帧翻 true/false 会把组件打回 0，视觉上整页抖一下。
    property int revealStep: 0
    function playReveal() {
        page.revealStep = 0
        revealTimer.restart()
    }
    onVisibleChanged: {
        if (visible) page.playReveal()
        else {
            page.revealStep = 0
            if (modpackNamePopup) modpackNamePopup.close()
            page.cancelModInstall()
        }
    }
    Timer {
        id: revealTimer
        interval: Theme.staggerStep
        repeat: true
        onTriggered: {
            if (page.revealStep < 3) page.revealStep++
            else revealTimer.stop()
        }
    }
    // 本页发起的文件下载（id 由 downloadModFile 返回）；数据表在 StageShell 里统一收
    property var fileDl: []
    property var myIds: []
    property int submitted: 0
    readonly property var myDls: {
        var out = []
        for (var i = 0; i < fileDl.length; ++i)
            if (myIds.indexOf(fileDl[i].id) >= 0) out.push(fileDl[i])
        return out
    }
    function dlLine(d) {
        if (d.state === "done") return qsTr("已完成 %1").arg(d.name || "")
        if (d.state === "skip") return qsTr("已存在，跳过 %1").arg(d.name || "")
        if (d.state === "fail") return qsTr("失败 %1").arg(d.name || "")
        var pct = d.total > 0 ? Math.round(d.received / d.total * 100) : 0
        var sp = d.speed > 0 ? (" · " + (d.speed / 1048576).toFixed(1) + " MB/s") : ""
        return qsTr("下载中 %1%2 %3").arg(pct).arg(sp).arg(d.name || "")
    }

    readonly property var comboList: {
        var out = []
        for (var i = 0; i < versions.length; ++i) {
            var v = versions[i]
            if (selGame.length > 0 && v.gameVersions.indexOf(selGame) < 0) continue
            if (selLoader.length > 0 && v.loaders.indexOf(selLoader) < 0) continue
            out.push(v)
        }
        // 按完整时间戳排序（不是截到日的 date）：CF 每个文件一条版本后，同组合内常有多个文件
        // 落在同一天，只比到日会让「最新」落在同日里数组靠前的那条（顺序不稳定 → 头部显示的
        // 文件名可能不是真最新）。ts 是 fileDate 原文，ISO-8601 字典序即时间序。
        out.sort(function(a, c) { return a.ts < c.ts ? 1 : (a.ts > c.ts ? -1 : 0) })
        return out
    }
    readonly property var latest: comboList.length > 0 ? comboList[0] : null
    // 当前要下载的那一个：在旧版本里选中了就用选中的，否则用最新。
    // 选中的版本被筛选条件挤掉时自动回落（否则会一直拿着一份已经不在列表里的快照）。
    readonly property var currentFile: {
        if (pickedId.length === 0) return latest
        for (var i = 0; i < comboList.length; ++i)
            if (comboList[i].id === pickedId) return comboList[i]
        return latest
    }
    readonly property int oldCount: comboList.length > 1 ? comboList.length - 1 : 0

    // 「是否选了一个旧版本」：不能只看 pickedId 非空 ——
    // pickedId 是页面级状态，换资源 / 版本列表还没加载时会残留上一个资源的选择，
    // 于是新详情页版本还没出来就先显示「已选旧版本」（用户实测复现）。
    // currentFile 在匹配不到时回落到 latest，所以这里一并排除「回落态」。
    readonly property bool picksOldVersion: pickedId.length > 0
                                           && currentFile !== null
                                           && latest !== null
                                           && currentFile.id !== latest.id

    // 换资源必须清掉选择：否则旧 id 会带到下一个资源的详情页
    onSlugChanged: { page.pickedId = ""; page.showOld = false; page.cancelModInstall(); page.favLoad() }
    onSelGameChanged: if (page.pendingModInstall) page.cancelModInstall()
    onSelLoaderChanged: if (page.pendingModInstall) page.cancelModInstall()

    // 换文件时让主卡文字轻闪一下：值本身是瞬间变的，用户很难注意到「我换到另一个版本了」。
    // 与项目其它「内容更新」同款手法：opacity 变低再回升，一段 durFast 就够，不做花哨的位移动画。
    property bool fileFlash: false
    onCurrentFileChanged: {
        page.fileFlash = true
        fileFlashTimer.restart()
        if (page.pendingModInstall && (!page.currentFile || page.currentFile.url !== page.pendingModInstall.url))
            page.cancelModInstall()
    }
    Timer { id: fileFlashTimer; interval: Theme.durFast; onTriggered: page.fileFlash = false }
    readonly property int reqCount: {
        var n = 0
        for (var i = 0; i < deps.length; ++i)
            if (deps[i].dependency_type === "required" && depChecked[deps[i].project_id]) n++
        return n
    }
    readonly property int checkedCount: {
        var n = 0
        for (var i = 0; i < deps.length; ++i)
            if (depChecked[deps[i].project_id]) n++
        return n
    }

    // 全屏拦截：底下的资源库列表不该收不到点击
    MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: (w) => { w.accepted = true } }

    Rectangle { anchors.fill: parent; color: Theme.bg; z: -1 }

    onItemChanged: {
        if (modpackNamePopup) modpackNamePopup.close()
        if (page.pendingModInstall) page.cancelModInstall()
        Qt.callLater(page.loadVersions)
    }
    Component.onCompleted: { page.favLoad(); if (slug.length > 0) Qt.callLater(page.loadVersions) }

    function loadVersions() {
        page.versions = []
        page.versionsError = ""
        page.versionMap = ({})
        page.requestedCfGames = ({})
        page.facetVersions = []
        page.gameList = []
        page.loaderList = []
        page.deps = []
        page.depChecked = {}
        page.depsLoading = false
        page.selGame = ""
        page.selLoader = ""
        page.loadingVersions = false
        if (!page.b || slug.length === 0) return
        page.loadingVersions = true
        // --ui-res-detail-fail：强制进入「版本列表加载失败」态（截图验收用）。
        // 真实失败在自动化里不好造：CF 的 404 常常在重试后回一个 200 空数据，
        // 那是「成功但没数据」，不能算失败。这个钩子只用于看外观，不影响任何真实逻辑。
        if (Qt.application.arguments.indexOf("--ui-res-detail-fail") >= 0) {
            page.versionsError = qsTr("网络连接失败：无法连接到 CurseForge")
            page.loadingVersions = false
            return
        }
        var isCf = /^[0-9]+$/.test(slug)
        // CF：先拿完整版本清单（1 个请求），再拉最新文件用于首屏；
        // 用户切到别的版本时按需再拉（见 ensureGameLoaded）。
        if (isCf && page.b.fetchCfVersionFacets) page.b.fetchCfVersionFacets(slug)
        if (page.kind === "mod" || page.kind === "datapack") {
            if (isCf) page.b.fetchModVersionsCf(slug); else page.b.fetchModVersions([slug])
        } else if (page.kind === "modpack") {
            page.b.fetchModpackVersions(slug)
        } else if (page.kind === "shader") {
            if (isCf) page.b.fetchShaderVersionsCf(slug); else page.b.fetchShaderVersions([slug])
        } else if (page.kind === "resourcepack") {
            if (isCf) page.b.fetchResourcepackVersionsCf(slug); else page.b.fetchResourcepackVersions([slug])
        }
    }

    function stringList(v) {
        if (!v) return []
        if (typeof v === "string") return v.split(",").map(function(s) { return s.trim() }).filter(function(s) { return s.length > 0 })
        if (typeof v.length === "number") {
            var out = []
            for (var i = 0; i < v.length; ++i) out.push(String(v[i]))
            return out
        }
        return [String(v)]
    }

    function applyVersions(s, vers, details) {
        if (s !== page.slug) return
        // 版本列表被重新拉取（换游戏版本/加载器）时，上一批里选中的 id 可能已不在列表中，
        // 清空选择，免得「已选旧版本」挂着但实际下的是最新。
        page.pickedId = ""
        var list = vers || []
        var arr = []
        for (var i = 0; i < list.length; ++i) {
            var key = list[i]
            var d = details[key] || ({})
            var gv = d.game_version || ""
            var loaders = page.stringList(d.loaders)
            // 同一 Modrinth 项目可同时发布模组和数据包，仅展示数据包版本。
            if (page.kind === "datapack" && !page.isCfProject && loaders.length > 0
                    && loaders.indexOf("datapack") < 0) continue
            // Modrinth 的同一文件 id 会覆盖多个游戏版本的条目，必须保留完整版本集合。
            // CF 使用每个文件 × 游戏版本的复合 key，保持逐版本条目以免同一文件重复展示。
            var gameVersions = d.id ? page.stringList(d.game_versions) : []
            if (gameVersions.length === 0 && gv.length > 0) gameVersions = [gv]
            arr.push({
                // CF 的 files 端点不返回 Modrinth 式的版本 id（见 cf_api.cpp fetchFilesAsVersions），
                // 恒空会让 pickedId 永远是 ""：旧版本行点了没反应、选中态也亮不起来。
                // 复合 key（mcVer|loader|文件id）在同一次列表内唯一，拿它兜底做行标识。
                id: d.id || key,
                serverId: d.id || "",
                // displayName 为空时退回文件名（CF 旧条目偶有空的 displayName；
                // key 现在是 mcVer|loader|文件id，直接显示会露出内部编码）
                version: d.version_number || d.filename || key,
                date: (d.date_published || "").substring(0, 10),
                ts: d.date_published || "",
                gameVersions: gameVersions,
                loaders: loaders,
                url: d.url || "",
                filename: d.filename || "",
                size: d.size || 0,
                sha1: d.sha1 || ""
            })
        }
        // 合并进缓存（同一 id 覆盖），再整体重建。切换游戏版本时会多次进来，
        // 若直接覆盖 page.versions，用户切回上一个版本就得重新请求。
        var merged = {}
        for (var mk in page.versionMap) merged[mk] = page.versionMap[mk]
        for (var ai = 0; ai < arr.length; ++ai) merged[arr[ai].id] = arr[ai]
        page.versionMap = merged
        var all = []
        for (var bk in merged) all.push(merged[bk])
        page.versions = all
        page.loadingVersions = false
        page.versionsError = ""

        // 下拉框：以 facetVersions（后端给的完整清单）为准，再并上已抓到的版本
        var gset2 = {}
        for (var fi = 0; fi < page.facetVersions.length; ++fi) {
            var fg = String(page.facetVersions[fi])
            if (fg.length > 0) gset2[fg] = true
        }
        for (var vi = 0; vi < all.length; ++vi) {
            for (var gi = 0; gi < all[vi].gameVersions.length; ++gi)
                gset2[all[vi].gameVersions[gi]] = true
        }
        var gs = []
        for (var g2 in gset2) gs.push(g2)
        page.gameList = page.sortGameVersions(gs)
        if (page.selGame.length === 0 && gs.length > 0) page.selGame = page.gameList[0]
        page.refreshLoaders()
        // Facets 可能先于首批文件返回，首批结束再补查选中的数据包游戏版本。
        if (page.kind === "datapack") page.ensureGameLoaded(page.selGame)
    }

    // 版本号倒序（纯字符串排序会把 1.9 排在 1.10 后面，所以逐段比数字）
    function sortGameVersions(list) {
        list.sort(function(a, c) {
            var aSnap = /[a-zA-Z]/.test(a)
            var cSnap = /[a-zA-Z]/.test(c)
            if (aSnap !== cSnap) return aSnap ? 1 : -1
            var pa = a.split("."), pc = c.split(".")
            for (var i2 = 0; i2 < Math.max(pa.length, pc.length); ++i2) {
                var na = parseInt(pa[i2]) || 0, nc = parseInt(pc[i2]) || 0
                if (na !== nc) return nc - na
            }
            return 0
        })
        return list
    }

    // 选了某个游戏版本、但缓存里没有它的条目 → 按该版本向后端补拉。
    // 这是「文件数超过抓取上限」的正解：每个版本的文件量都很小
    // （JEI 1.16.5 只有 78 个），不用为了看老版本把几千个文件全下。
    function ensureGameLoaded(gv) {
        if (!page.isCfProject || gv.length === 0 || !page.b) return
        for (var i = 0; i < page.versions.length; ++i) {
            if (page.versions[i].gameVersions.indexOf(gv) >= 0) return   // 已有，不用拉
        }
        if (page.loadingVersions || page.versionsError.length > 0) return
        if (page.requestedCfGames[gv]) return
        var requested = {}
        for (var k in page.requestedCfGames) requested[k] = true
        requested[gv] = true
        page.requestedCfGames = requested
        page.loadingVersions = true
        page.b.fetchModVersionsCf(page.slug, gv)
    }

    function refreshLoaders() {
        if (page.kind === "datapack" || page.selGame.length === 0) {
            page.loaderList = []; page.selLoader = ""; page.refreshDeps(); return
        }
        var set = {}
        for (var i = 0; i < page.versions.length; ++i) {
            var v = page.versions[i]
            if (v.gameVersions.indexOf(page.selGame) < 0) continue
            var parts = v.loaders
            for (var k = 0; k < parts.length; ++k) {
                var t = parts[k].trim()
                if (t.length > 0) set[t] = true
            }
        }
        var ls = []
        for (var key in set) ls.push(key)
        ls.sort()
        page.loaderList = ls
        if (ls.indexOf(page.selLoader) < 0) page.selLoader = ls.length > 0 ? ls[0] : ""
        page.refreshDeps()
    }

    function refreshDeps() {
        page.deps = []
        page.depChecked = {}
        if (!page.b) return
        if (page.kind === "modpack" || page.kind === "datapack") {
            // 整合包由导入器解析；数据包下载仅保存所选文件，不能把模组前置混入存档目录。
            page.depsLoading = false
            return
        }
        // CurseForge 走另一条链路：CF 的 files 端点 dependencies 恒空，只有 /mods/{id}
        // 的 latestFiles 带依赖（cf_api.cpp fetchModDependencies），版本级接口拿不到。
        // 放在「有没有版本」判断之前：CF 项目即使一个文件都没解析出来，前置依然要显示。
        if (page.isCfProject) {
            if (page.cfDepsCache[page.slug]) { page.deps = page.cfDepsCache[page.slug]; return }
            if (page.cfDepsPending === page.slug) return
            // 后端没把 fetchCfDependencies 转发给 QML 时（ShadowBackend 缺 Q_INVOKABLE 包装），
            // 这里会抛 TypeError 并把 depsLoading 永久挂成 true。先探测再调用：
            // 拿不到就当作「该资源的依赖不可用」，不进加载态、不影响批量安装。
            if (typeof page.b.fetchCfDependencies !== "function") {
                page.cfDepsPending = ""
                page.depsLoading = false
                return
            }
            page.cfDepsPending = page.slug
            page.depsLoading = true
            page.b.fetchCfDependencies(page.slug)
            return
        }
        var v = page.currentFile
        if (!v || v.serverId.length === 0) return
        page.depsLoading = true
        // 把用户选中的实例组合一起传下去（2026-12-03）：后端对「缺 version_id 的前置」
        // 要按这个具体组合挑文件。只传父版本的 game_versions 是 OR 语义，实测会挑到
        // 只支持其中较新那个 MC 的构建（jei 19.76.1.484 -> mezz_config 只支持 1.21.1）。
        // 两个参数都是可选的：后端旧版本不认也能跑（多余实参被忽略）。
        if (typeof page.b.fetchVersionDependencies === "function")
            page.b.fetchVersionDependencies(page.slug, v.serverId, page.selGame || "", page.selLoader || "")
    }

    Connections {
        target: page.b
        enabled: page.b !== null
        function onModInstallTargetsReady(requestId, targets) { page.acceptModInstallTargets(requestId, targets) }
        function onModVersionsPartial(s, vers, details) {
            // 收藏补前置时也在拉版本：命中就交给收藏流程，非本页资源不再进详情页列表
            if (page.favPending.length > 0 && s === page.favPending) {
                page.favOnVersions(s, vers, details)
                if (s !== page.slug) return
            }
            page.applyVersions(s, vers, details)
        }
        function onShaderVersionsPartial(s, vers, details) { page.applyVersions(s, vers, details) }
        function onResourcepackVersionsPartial(s, vers, details) { page.applyVersions(s, vers, details) }
        // 版本列表拉取失败（断网 / HTTP 非 2xx / 引擎未初始化）。
        // 以前后端在这种情况下发空 Partial，页面显示「没有匹配的文件」——把网络故障
        // 说成「这个资源没有版本」，用户会以为资源有问题。现在单独进失败态并可重试。
        // 后端给出完整版本清单（1 个请求）：重建下拉框，即使文件没抓全也列得出老版本
        function onCfVersionFacetsReady(modId, gvs, loaders) {
            if (modId !== page.slug) return
            page.facetVersions = gvs || []
            var set = {}
            for (var i = 0; i < page.gameList.length; ++i) set[page.gameList[i]] = true
            for (var j = 0; j < page.facetVersions.length; ++j) {
                var g = String(page.facetVersions[j])
                if (g.length > 0) set[g] = true
            }
            var out = []
            for (var k in set) out.push(k)
            page.gameList = page.sortGameVersions(out)
            if (page.selGame.length === 0 && out.length > 0) {
                page.selGame = page.gameList[0]
                page.ensureGameLoaded(page.selGame)
            }
            page.refreshLoaders()
        }
        function onResourceVersionsFailed(s, err) {
            if (s !== page.slug) return
            page.versions = []
            page.loadingVersions = false
            page.versionsError = err || qsTr("未知错误")
        }
        // CF 依赖走这条：后端映射出名称/图标，但不带前置文件的 url/filename，
        // 所以只做展示提示（manualOnly），不进批量下载队列。
        function onCfDependenciesResolved(modId, deps) {
            if (modId !== page.slug || page.kind === "datapack" || page.kind === "modpack") return
            page.cfDepsPending = ""
            page.depsLoading = false
            var list = []
            for (var i = 0; i < deps.length; ++i) {
                var d = deps[i] || ({})
                list.push({
                    project_id: d.project_id || "",
                    dependency_type: d.dependency_type || "required",
                    title: d.title || d.project_id || "",
                    icon_url: d.icon_url || "",
                    slug: d.slug || "",
                    source: d.source || "CurseForge",
                    manualOnly: true
                })
            }
            var c = {}
            for (var k in page.cfDepsCache) c[k] = page.cfDepsCache[k]
            c[modId] = list
            page.cfDepsCache = c
            page.deps = list
            page.depChecked = {}
        }
        function onVersionDependenciesResolved(versionId, deps) {
            // 收藏补前置（versionId 与当前展示版本相同时两边都跑：内容本就一致，不会串）
            if (page.favDepPending.length > 0 && versionId === page.favDepPending) {
                page.favOnDeps(versionId, deps)
                if (!page.currentFile || versionId !== page.currentFile.id) return
            }
            if (page.kind === "datapack" || page.kind === "modpack" || !page.currentFile || versionId !== page.currentFile.id) return
            page.depsLoading = false
            page.deps = deps || []
            var m = {}
            // 必需项默认勾选；可选不勾
            for (var i = 0; i < page.deps.length; ++i)
                if (page.deps[i].dependency_type === "required") m[page.deps[i].project_id] = true
            page.depChecked = m
        }
        // 后端落盘前查重命中的那个文件（2026-12-03）：后端已经判完并给了解释，
        // 这里只负责记账 + 说出来，不再重复判断。
        function onModFileDownloadSkipped(downloadId, filePath, reason, displayName) {
            var name = displayName || (filePath ? String(filePath).split("/").pop() : "")
            if (page.skippedNames.indexOf(name) < 0) {
                page.skippedExisting++
                page.skippedNames = page.skippedNames.concat([name])
            }
            console.info("[batch] BACKEND-SKIP " + name + " :: " + reason)
            page.status = reason
            if (page.toast) page.toast.show(reason, 4200, "warning")
        }
        function onVersionFileResolved(versionId, file) {
            var m = {}
            for (var k in page.fileCache) m[k] = page.fileCache[k]
            m[versionId] = file || ({})
            page.fileCache = m
            // 同一个 version_id 可能对应多个排队项（复合 key 以 versionId# 开头），全部取出
            var waiting = []
            var rest = {}
            for (var k2 in page.pendingDeps) {
                if (k2.indexOf(versionId + "#") === 0) waiting.push(page.pendingDeps[k2])
                else rest[k2] = page.pendingDeps[k2]
            }
            if (waiting.length === 0) return
            page.pendingDeps = rest
            if (file && file.url) {
                for (var w = 0; w < waiting.length; ++w) {
                    var pend = waiting[w]
                    page.pushJob(file.url, file.filename || pend.filename,
                                 file.size || 0, file.sha1 || "", pend.label)
                }
            } else {
                // 关键：拿不到下载地址时**必须说出来**，否则前置静默消失 ——
                // 用户看到「进度跑完了，目录里少一个」。
                for (var w2 = 0; w2 < waiting.length; ++w2) {
                    page.missedDeps = page.missedDeps.concat([waiting[w2].label || waiting[w2].filename || ""])
                }
                page.reportMissedDeps()
            }
        }
    }

    function capLoader(s) { return s.length > 0 ? s.charAt(0).toUpperCase() + s.slice(1) : s }
    function fmtSize(n) {
        if (!n || n <= 0) return ""
        if (n >= 1048576) return (n / 1048576).toFixed(1) + " MB"
        if (n >= 1024) return (n / 1024).toFixed(0) + " KB"
        return n + " B"
    }
    // 下载量缩写：中文习惯「亿 / 万」，英文没有这两个量级，改用 SI 后缀（120M / 12K）。
    // 探针就是译文本身：中文里「%1 万」含「万」，英文里不含，据此选单位，不必额外传语言。
    function fmtDl(n) {
        n = n || 0
        if (qsTr("%1 万").indexOf("万") < 0) {
            if (n >= 1000000) return qsTr("%1M").arg((n / 1000000).toFixed(1))
            if (n >= 1000) return qsTr("%1K").arg((n / 1000).toFixed(0))
            return String(n)
        }
        if (n >= 100000000) return qsTr("%1 亿").arg((n / 100000000).toFixed(1))
        if (n >= 10000) return qsTr("%1 万").arg((n / 10000).toFixed(0))
        return String(n)
    }

    function toggleDep(pid) {
        var m = {}
        for (var k in page.depChecked) m[k] = page.depChecked[k]
        m[pid] = !m[pid]
        page.depChecked = m
    }

    function installLatest() {
        page.submitted = 0
        page.skippedExisting = 0
        page.skippedNames = []
        page.dialogBusy = false
        page.dlQueue = []
        page.batchMode = false
        page.targetDir = ""          // 单文件：仍然走"另存为"
        var v = page.currentFile
        if (!v || v.url.length === 0) { page.status = qsTr("该组合没有可下载文件"); return }
        page.pushJob(v.url, v.filename, v.size, v.sha1, v.version)
    }

    // 本次要下载的全部条目（主文件 + 勾选的前置）。url 为空表示元数据还没解析出来。
    // 后端偶尔给不出 filename（前置按 game_versions + loaders 反查失败时就是这样）。
        // 文件名不能退到 download.jar：多个前置全同名会互相覆盖，最后只剩一个文件。
        // 用 slug/project_id + 版本号拼稳定名。
    function depFallbackName(d) {
        var base = (d.slug && d.slug.length > 0) ? d.slug
                 : ((d.project_id && d.project_id.length > 0) ? d.project_id : "dependency")
        base = String(base).replace(/[\/:*?"<>|\s]+/g, "_")
        var ver = String(d.version_number || "").replace(/[\/:*?"<>|\s]+/g, "_")
        return ver.length > 0 ? (base + "-" + ver + ".jar") : (base + ".jar")
    }

// ══ 批量下载去重（2026-12-03）══
    // 病根：一次装多个资源时，每个父资源各自解析依赖，同一个前置可能拿到不同版本
    // （实测 1.20.1+fabric：Sodium 在 iris/indium/reeses 下分别解析出 0.5.12-beta.2 /
    //  0.5.11 / 0.5.13 三个版本），入队又不查重，最后三份 jar 一起落盘。
    // 这里做两道闸：
    //   ① 同一 project_id 只保留一条（required 优先）
    //   ② 同一目标文件（filename + size，或 sha1）只保留一条
    // 保留顺序：required 优先 -> 同优先级保留先出现的（主文件总在第一位）。
    function jobKey(j) {
        // 只用来判「同一个目标文件」：文件名 + 大小。没有大小时退回文件名 + url。
        // 不用 sha1 做主键是因为后端偶尔拿不到 sha1（CF 老文件），那样会漏判。
        var name = String(j.filename || "").toLowerCase()
        if (j.size && j.size > 0) return "f:" + name + "|" + j.size
        if (j.sha1 && j.sha1.length > 0) return "h:" + String(j.sha1).toLowerCase()
        return "u:" + name + "|" + String(j.url || "")
    }

    /** 按 project_id 去重：required 优先，同优先级保留先到的 */
    function dedupeByProject(jobs) {
        var byProj = {}
        var out = []
        for (var i = 0; i < jobs.length; ++i) {
            var j = jobs[i]
            var pid = j.depId || ""
            if (pid.length === 0) { out.push(j); continue }     // 主文件没有 depId，永远保留
            var prev = byProj[pid]
            if (!prev) { byProj[pid] = j; out.push(j); continue }
            // 已有同 project：只有「可选 -> 必需」才顶替，否则保留先到的
            if (j.depType === "required" && prev.depType !== "required") {
                var idx = out.indexOf(prev)
                if (idx >= 0) out[idx] = j
                byProj[pid] = j
                console.info("[batch] DEDUPE-PROJECT " + pid + " optional->required " + j.filename)
            } else {
                console.info("[batch] DEDUPE-PROJECT " + pid + " 丢弃 " + j.filename
                             + "（保留 " + prev.filename + "）")
            }
        }
        return out
    }

    /** 按目标文件去重：filename+size / sha1 相同视为同一个文件 */
    function dedupeByFile(jobs) {
        var seen = {}
        var out = []
        for (var i = 0; i < jobs.length; ++i) {
            var j = jobs[i]
            var k = page.jobKey(j)
            if (seen[k] === true) {
                console.info("[batch] DEDUPE-FILE 丢弃重复目标 " + j.filename + " (" + k + ")")
                continue
            }
            seen[k] = true
            out.push(j)
        }
        return out
    }

    /** buildJobs 的结果过两道闸；dropped 数量进状态栏，不静默 */
    function planFinalJobs(jobs) {
        var before = jobs.length
        var out = page.dedupeByFile(page.dedupeByProject(jobs))
        page.droppedDups = before - out.length
        if (page.droppedDups > 0) {
            console.info("[batch] 去重 " + before + " -> " + out.length + "（丢掉 "
                         + page.droppedDups + " 条重复前置/文件）")
        }
        return out
    }

    function buildJobs() {
        var jobs = []
        var v = page.currentFile
        if (v && v.url.length > 0)
            jobs.push({ versionId: "", label: v.version || "", depType: "required",
                        url: v.url, filename: v.filename || (page.kind === "datapack" ? page.slug + ".zip" : page.kind === "modpack"
                            ? page.slug + (page.isCfProject ? ".zip" : ".mrpack")
                            : page.depFallbackName({ slug: page.slug, version_number: v.version })),
                        size: v.size || 0, sha1: v.sha1 || "" })
        if (page.kind === "modpack" || page.kind === "datapack") return jobs
        for (var i = 0; i < page.deps.length; ++i) {
            var d = page.deps[i]
            if (d.manualOnly === true) continue     // CF 前置没有文件信息，只是提示
            if (!page.depChecked[d.project_id]) continue
            var cached = page.fileCache[d.version_id] || null
            // 后端现在会直接带回前置文件（Modrinth 对多数前置不给 version_id，
            // 后端按 game_versions + loaders 自己查了版本 → url/filename/size/sha1）。
            // fileCache 是"用户点过前置卡片"时的补充来源。
            jobs.push({
                versionId: d.version_id || "",
                label: d.version_number || d.project_id || "",
                url: (cached && cached.url) ? cached.url : (d.url || ""),
                // 兜底名必须唯一：空串会退成 download.jar，多前置互相覆盖
                filename: (cached && cached.filename) ? cached.filename
                          : ((d.filename && d.filename.length > 0) ? d.filename : page.depFallbackName(d)),
                depId: d.project_id || "",
                depType: d.dependency_type || "required",
                size: cached ? (cached.size || 0) : (d.size || 0),
                sha1: cached ? (cached.sha1 || "") : (d.sha1 || "")
            })
        }
        // 同一 project 只留一条；同一目标文件只留一条（2026-12-03）
        return page.planFinalJobs(jobs)
    }

    function installAll() {
        if (page.kind === "modpack") {
            page.installModpack()
            return
        }
        page.downloadFiles()
    }

    function targetLabel(target) {
        var loader = target.loaderType || qsTr("原版")
        if (target.loaderVersion) loader += " " + target.loaderVersion
        return target.id + " (" + target.mcVersion + " + " + loader + ")"
    }

    function cancelModInstall() {
        page.modMatchId++
        page.modMatchBusy = false
        page.pendingModInstall = null
        page.validatingTarget = null
        page.modInstallTargets = []
        page.modInstallIndex = -1
        page.modMatchError = ""
        if (modInstallPopup && modInstallPopup.visible) modInstallPopup.close()
    }

    function requestModInstall(withDependencies) {
        if (!page.b || page.modMatchBusy || page.pendingModInstall) return
        var v = page.currentFile
        if (!v || !v.url) { page.status = qsTr("该组合没有可下载文件"); return }
        var includeDeps = withDependencies !== false
        if (!page.modInstanceMatchingEnabled) {
            if (includeDeps) page.downloadFiles()
            else page.installLatest()
            return
        }
        if (includeDeps && page.depsLoading) { page.status = qsTr("前置还在解析，请稍候"); return }
        page.pendingModInstall = { url: v.url, game: page.selGame, loader: page.selLoader,
                                   includeDeps: includeDeps }
        page.modMatchError = ""
        page.modInstallTargets = []
        page.modInstallIndex = -1
        page.modMatchBusy = true
        if (targetSelect) targetSelect.currentIndex = -1
        // 弹窗立即打开，筛选进度显示在弹窗里；详情页不再出现筛选状态。
        if (!modInstallPopup.visible) modInstallPopup.open()
        page.b.requestModInstallTargets(++page.modMatchId, page.selGame, page.selLoader)
    }

    function acceptModInstallTargets(requestId, targets) {
        if (requestId !== page.modMatchId || !page.pendingModInstall) return
        page.modMatchBusy = false
        if (!page.currentFile || page.currentFile.url !== page.pendingModInstall.url
                || page.selGame !== page.pendingModInstall.game || page.selLoader !== page.pendingModInstall.loader) {
            page.cancelModInstall()
            return
        }
        if (page.validatingTarget) {
            var selected = page.validatingTarget
            page.validatingTarget = null
            for (var i = 0; i < targets.length; ++i) {
                var target = targets[i]
                if (target.id === selected.id && target.modsDir === selected.modsDir) {
                    var includeDeps = page.pendingModInstall.includeDeps
                    page.cancelModInstall()
                    page.installToModsDir(target, includeDeps)
                    return
                }
            }
            page.modMatchError = qsTr("所选实例已失效，请重新选择或另存为。")
        }
        page.modInstallTargets = targets || []
        page.modInstallIndex = -1
        if (targetSelect) targetSelect.currentIndex = -1
        if (!modInstallPopup.visible) modInstallPopup.open()
    }

    function confirmModInstall() {
        if (!page.pendingModInstall || page.modMatchBusy
                || page.modInstallIndex < 0 || page.modInstallIndex >= page.modInstallTargets.length) return
        // 确认前再次核对磁盘和活动目录，不能把选择时有效、现已删除或改变的实例当目标。
        page.validatingTarget = page.modInstallTargets[page.modInstallIndex]
        page.modMatchBusy = true
        page.b.requestModInstallTargets(++page.modMatchId, page.pendingModInstall.game, page.pendingModInstall.loader)
    }

    function saveModAs() {
        if (!page.pendingModInstall || page.modMatchBusy) return
        var includeDeps = page.pendingModInstall.includeDeps
        page.cancelModInstall()
        if (includeDeps) page.downloadFiles()
        else page.installLatest()
    }

    // 装进所选实例的 mods/，沿用批量队列及目标查重；首次安装会由下载器创建目录。
    function installToModsDir(target, includeDeps) {
        page.submitted = 0
        page.missedDeps = []
        page.skippedExisting = 0
        page.skippedNames = []
        page.droppedDups = 0
        page.dialogBusy = false
        page.dlQueue = []
        page.pendingJob = null
        if (includeDeps && page.depsLoading) { page.status = qsTr("前置还在解析，请稍候"); return }
        var jobs = page.buildJobs()
        if (!includeDeps) jobs = jobs.slice(0, 1)
        if (jobs.length === 0) { page.status = qsTr("该组合没有可下载文件"); return }
        page.planJobs = jobs
        page.planTotal = jobs.length
        page.batchMode = true
        page.targetDir = target.modsDir
        page.lastDir = target.gameDir
        page.status = qsTr("正在安装到 %1").arg(page.targetLabel(target))
        page.startPlan()
    }

    function installModpack() {
        var v = page.currentFile
        if (!page.b || !v || !v.url) {
            page.status = qsTr("该组合没有可下载文件")
            return
        }
        if (page.b.modpackBusy) {
            page.status = qsTr("已有整合包任务正在进行，请等待完成")
            return
        }
        var filename = v.filename || (page.slug + (page.isCfProject ? ".zip" : ".mrpack"))
        // 确认框打开时记住选中的文件；版本列表继续加载时也不会替换安装目标。
        page.pendingModpackInstall = {
            url: v.url, filename: filename, size: v.size || 0, sha1: v.sha1 || "",
            packName: page.item.title || filename, icon: page.item.icon || ""
        }
        var suggested = page.b.suggestModpackVersionName(filename)
        modpackNameInput.text = suggested
        modpackNameInput.input.text = suggested
        page.updateModpackInstallName(suggested)
        modpackNamePopup.open()
    }

    function updateModpackInstallName(name) {
        page.modpackInstallName = name
        page.modpackInstallNameError = page.b ? page.b.modpackVersionNameError(name) : ""
        page.modpackInstallError = ""
    }

    function confirmModpackInstall() {
        var job = page.pendingModpackInstall
        if (!job || !page.b) return
        page.modpackInstallNameError = page.b.modpackVersionNameError(page.modpackInstallName)
        if (page.modpackInstallNameError.length > 0) return
        if (page.b.modpackBusy) {
            page.modpackInstallError = qsTr("已有整合包任务正在进行，请等待完成")
            return
        }
        var id = page.b.downloadModpack(job.url, job.filename, job.size, job.sha1,
                                       job.packName, job.icon, page.modpackInstallName)
        if (id <= 0) {
            page.modpackInstallNameError = page.b.modpackVersionNameError(page.modpackInstallName)
            if (page.modpackInstallNameError.length === 0)
                page.modpackInstallError = qsTr("无法开始整合包下载，请检查下载信息及游戏目录")
            return
        }
        modpackNamePopup.close()
        page.myIds = page.myIds.concat([id])
        page.status = qsTr("整合包下载完成后将自动导入")
        page.downloadsStarted()
    }

    function downloadFiles() {
        page.submitted = 0
        page.missedDeps = []
        page.skippedExisting = 0
        page.skippedNames = []
        page.droppedDups = 0
        // 复位上一次可能残留的对话框占用与队列（强行关闭对话框时回调可能不触发）
        page.dialogBusy = false
        page.dlQueue = []
        page.pendingJob = null
        if (page.depsLoading) { page.status = qsTr("前置还在解析，请稍候"); return }
        var jobs = page.buildJobs()
        if (jobs.length === 0) { page.status = qsTr("该组合没有可下载文件"); return }
        if (jobs.length === 1) {
            page.batchMode = false
            page.targetDir = ""
            page.planJobs = jobs
            page.startPlan()
            return
        }
        // 多个文件：弹一次"选择保存文件夹"（原生 QFileDialog，由后端 pickFolder 提供），
        // 选完目录后所有文件按各自文件名写进去，不再逐个弹框。
        page.planJobs = jobs
        page.planTotal = jobs.length
        var dir = page.autoTargetDir.length > 0
                  ? page.autoTargetDir
                  : (page.b ? page.b.pickFolder(page.downloadStartDir()) : "")
        if (dir.length === 0) { page.planJobs = []; page.status = qsTr("已取消"); return }
        page.batchMode = true
        page.targetDir = dir
        page.lastDir = dir
        page.startPlan()
    }

    function startPlan() {
        var jobs = page.planJobs || []
        // 先把整批任务全部压进队列，再统一开跑：pushJob 会立刻发出"队列长度为 1"的任务，
        // 队列又空了 → finishBatch() 提前触发（跳进度页），后续前置还没入队就被打断。
        page.batchFilling = true
        var missing = 0
        for (var i = 0; i < jobs.length; ++i) {
            var j = jobs[i]
            if (j.url.length > 0) {
                page.pushJob(j.url, j.filename, j.size, j.sha1, j.label)
            } else if (j.versionId.length > 0) {
                // 前置文件元数据未解析 → 先取，回来再入队。
                // key 必须带 project_id：只拿 version_id 当 key 时，两个前置
                // 若拿到同一个/空的 version_id，后者会把前者覆盖掉（=前置只剩一个）。
                var m = {}
                for (var k in page.pendingDeps) m[k] = page.pendingDeps[k]
                m[j.versionId + "#" + (j.depId || j.label || "")] = j
                page.pendingDeps = m
                page.b.fetchVersionFile(j.versionId)
            } else {
                // 没有 url 也没有 version_id：后端连文件名都没反查出来。
                // 这种必须记进 missedDeps 并报给用户，不能只 missing++ —— 否则用户以为全都下了。
                page.missedDeps = page.missedDeps.concat([j.label || j.filename || ""])
                missing++
            }
        }
        page.batchFilling = false
        page.planJobs = []
        if (page.dlQueue.length > 0) page.nextInQueue()
        else if (missing > 0) page.reportMissedDeps()
        else page.status = qsTr("没有可下载的文件")
    }

    function pushJob(url, filename, size, sha1, label) {
        var q = page.dlQueue.slice()
        q.push({ url: url, filename: filename || (page.kind === "datapack" ? page.slug + ".zip" : "download.jar"), size: size || 0, sha1: sha1 || "", label: label || "" })
        page.dlQueue = q
        // 批量装填阶段不要自动开跑（由 startPlan 装完统一启动）
        if (q.length === 1 && !page.batchFilling) page.nextInQueue()
    }

    function nextInQueue() {
        if (page.dlQueue.length === 0 || page.dialogBusy) return
        var j = page.dlQueue[0]
        // 批量模式：目录已经选过，直接按文件名写盘，不再逐个弹对话框
        if (page.targetDir.length > 0) {
            var path = page.targetDir + "/" + j.filename
            // 写盘前查重（2026-12-03）：目标目录已有同名文件就不下、不覆盖。
            // 后端 downloadModFile 也会再查一次（防非批量/别的入口漏网），
            // 这里先查是为了能一次把「跳过 N 个」汇总进状态栏，不是逐个刷 toast。
            var existing = (page.b && typeof page.b.checkModFileTarget === "function")
                           ? page.b.checkModFileTarget(page.targetDir, j.filename, j.size || 0, j.sha1 || "")
                           : ""
            if (existing.length > 0) {
                var why = existing === "same" ? qsTr("已存在，内容一致")
                        : (existing === "conflict" ? qsTr("已存在同名文件但内容不同")
                                                   : qsTr("已存在同名文件，无法核对内容"))
                page.skippedExisting++
                page.skippedNames = page.skippedNames.concat([j.filename])
                console.info("[batch] SKIP-EXISTING " + j.filename + " (" + existing + ")")
                page.status = qsTr("%1：%2，已跳过").arg(why).arg(j.filename)
                page.dlQueue = page.dlQueue.slice(1)
                page.pendingJob = null
                if (page.dlQueue.length > 0) page.nextInQueue()
                else page.finishBatch()
                return
            }
            var dlId = page.b.downloadModFile(j.url, path, j.filename, j.size, j.sha1)
            if (dlId > 0) { page.myIds = page.myIds.concat([dlId]); page.submitted++ }
            page.dlQueue = page.dlQueue.slice(1)
            page.pendingJob = null
            if (page.dlQueue.length > 0) page.nextInQueue()
            else page.finishBatch()
            return
        }
        page.pendingJob = j
        page.dialogBusy = true
        // 「另存为」也必须落在游戏目录里，不能停在系统下载文件夹。
        // currentFolder 决定对话框**打开在哪个目录**，selectedFile 只负责预填文件名；
        // 两个都要设 —— 只设 selectedFile 时若它指向不存在的目录，对话框会退到默认位置。
        var startDir = page.downloadStartDir()
        if (startDir.length > 0) saveDialog.currentFolder = page.dirUrl(startDir)
        // 预填文件名：selectedFile 可写（Qt 6.8 FileDialog 暴露 setSelectedFile）
        saveDialog.selectedFile = page.dirUrl(startDir.length > 0 ? startDir + "/" + j.filename : j.filename)
        saveDialog.open()
    }

    // 把「有前置没下成」明确告诉用户：列出名字，而不是只显示「已提交 1 个文件」。
    function reportMissedDeps() {
        if (page.missedDeps.length === 0) return
        var names = page.missedDeps.slice(0, 3).join("、")
        if (page.missedDeps.length > 3) names += qsTr(" 等 %1 个").arg(page.missedDeps.length)
        var msg = qsTr("%1 个前置没有可用的下载信息，已跳过：%2").arg(page.missedDeps.length).arg(names)
        console.info("[batch] MISSED-DEPS " + page.missedDeps.length + " -> " + names)
        page.status = msg
        if (page.toast) page.toast.show(msg, 5200, "warning")
    }

    function finishBatch() {
        page.batchMode = false
        // 状态栏必须把「下了几个 / 跳过几个 / 去重几条」一次说清，
        // 否则「已提交 1 个文件」会让人以为前置全都下了（这正是用户报的病）。
        var parts = [qsTr("已提交 %1 个文件").arg(page.submitted)]
        if (page.skippedExisting > 0)
            parts.push(qsTr("跳过已存在 %1 个").arg(page.skippedExisting))
        if (page.droppedDups > 0)
            parts.push(qsTr("合并重复项 %1 个").arg(page.droppedDups))
        page.status = parts.join(" · ")
        page.reportSkippedExisting()
        // 有跳过的前置时，状态栏必须说清楚
        page.reportMissedDeps()
        if (page.submitted > 0) page.downloadsStarted()
    }

    // 「目标目录已有同名文件」的汇总提示（2026-12-03）。
    // 逐个弹 toast 会刷屏，所以只在收尾时报一次，并列出前 3 个文件名。
    function reportSkippedExisting() {
        if (page.skippedExisting === 0) return
        var names = page.skippedNames.slice(0, 3).join("、")
        if (page.skippedNames.length > 3)
            names += qsTr(" 等 %1 个").arg(page.skippedNames.length)
        var msg = qsTr("%1 个文件在目标目录已存在，已跳过（未覆盖）：%2")
                    .arg(page.skippedExisting).arg(names)
        console.info("[batch] SKIP-EXISTING-TOTAL " + page.skippedExisting + " -> " + names)
        page.status = msg
        if (page.toast) page.toast.show(msg, 5200, "warning")
    }

    property string lastDir: ""
    // ── 对话框起始目录 ──
    // 下载 Mod / 光影 / 资源包 / 数据包时，"另存为"和"选择文件夹"都从这里开始：
    //   1) 本会话上一次选过的目录（连续下多个资源不用反复导航）
    //   2) <gameDir>/versions/<当前选中实例>（存在时；实例的 mods/ 等就在它下面）
    //   3) <gameDir>/versions
    //   4) 都不成立 → 空串，交给后端退回系统默认（保持老行为，不硬造路径）
    // 老实现把 lastDir 直接递给 pickFolder，而 lastDir 初值是空串 → 后端退到"下载"文件夹，
    // 于是每次都要从系统下载目录一路点回游戏目录（用户报的就是这个）。
    function downloadStartDir() {
        if (page.lastDir.length > 0) return page.lastDir
        if (!page.b) return ""
        var gd = String(page.b.gameDir || "").replace(/[\\/]+$/, "")
        if (gd.length === 0) return ""
        if (page.kind === "modpack") {
            var downloads = gd + "/downloads"
            return page.b.dirExists(downloads) ? downloads : gd
        }
        var vroot = gd + "/versions"
        var vid = String(page.b.selectedVersion || "")
        if (vid.length > 0) {
            var perVersion = vroot + "/" + vid
            if (page.b.dirExists(perVersion)) return perVersion
        }
        if (page.b.dirExists(vroot)) return vroot
        return gd
    }
    // 目录 → file:// URL。反斜杠必须先转斜杠，否则 FileDialog 认不出来。
    function dirUrl(p) {
        var s = String(p || "").replace(/\\/g, "/")
        if (s.length === 0) return ""
        var encoded = encodeURI(s).replace(/#/g, "%23").replace(/\?/g, "%3F")
        if (s.indexOf("//") === 0) return "file:" + encoded
        return s.charAt(1) === ":" ? "file:///" + encoded : "file://" + encoded
    }
    function localFilePath(url) {
        var s = String(url || "")
        if (s.indexOf("file:") !== 0) return s
        s = s.substring(5)
        if (s.indexOf("///") === 0) s = s.substring(2)
        if (s.charAt(0) === "/" && s.charAt(2) === ":") s = s.substring(1)
        try { s = decodeURIComponent(s) } catch (e) { }
        return s
    }
    // 验收用：给定时 installAll 不弹原生「选择文件夹」，直接下到这里。
    // 原生 QFileDialog 自动化点不动，Batch 下载（模组 + 前置）此前一直没法端到端回归。
    property string autoTargetDir: ""
    onAutoTargetDirChanged: if (autoTargetDir.length > 0) autoKick.restart()
    // --ui-auto-install（配合 --ui-batch-dl <dir>）：版本与前置解析完之后自动点一次
    // 「下载 N 个文件」，这样「一次装多个 → 前置是否重复」可以纯命令行回归，不靠手点。
    property bool autoKickPending: Qt.application.arguments.indexOf("--ui-auto-install") >= 0
    Timer {
        id: autoKick
        interval: 2500
        repeat: true
        running: page.autoKickPending && page.autoTargetDir.length > 0
        onTriggered: {
            // 等版本列表 + 前置都解析完再点，否则点到「前置还在解析，请稍候」
            if (page.currentFile === null || page.loadingVersions || page.depsLoading) return
            console.info("[batch] --ui-auto-install: 自动触发 installAll，deps=" + page.deps.length)
            page.autoKickPending = false
            autoKick.stop()
            page.installAll()
            if (page.kind === "modpack" && page.pendingModpackInstall)
                page.confirmModpackInstall()
        }
    }
    function popQueue() {
        page.dialogBusy = false
        var q = page.dlQueue.slice(1)
        page.dlQueue = q
        page.pendingJob = null
        if (q.length > 0) page.nextInQueue()
        else {
            page.status = qsTr("已提交下载")
            if (page.submitted > 0) page.downloadsStarted()
        }
    }

    // 与版本页命名框统一：单行输入、暗色卡片、细描边及淡入缩放。
    Popup {
        id: modpackNamePopup
        parent: page
        anchors.centerIn: parent
        width: Math.min(380, Math.max(0, page.width - 32))
        modal: true
        focus: true
        padding: 0
        closePolicy: Popup.CloseOnEscape
        transformOrigin: Item.Center
        onOpened: {
            modpackNameInput.input.forceActiveFocus()
            modpackNameInput.input.selectAll()
        }
        onClosed: page.pendingModpackInstall = null
        enter: Transition {
            ParallelAnimation {
                NumberAnimation { property: "opacity"; from: 0; to: 1; duration: Theme.durBase; easing.type: Theme.easeEnter }
                NumberAnimation { property: "scale"; from: 0.96; to: 1; duration: Theme.durBase; easing.type: Theme.easeEnter }
            }
        }
        exit: Transition {
            ParallelAnimation {
                NumberAnimation { property: "opacity"; from: 1; to: 0; duration: Theme.durFast; easing.type: Theme.easeExit }
                NumberAnimation { property: "scale"; from: 1; to: 0.98; duration: Theme.durFast; easing.type: Theme.easeExit }
            }
        }
        background: Rectangle {
            radius: Theme.rMd
            color: Theme.bgCard2
            border.width: 1
            border.color: Theme.line2
        }
        contentItem: Column {
            width: modpackNamePopup.width
            padding: 18
            spacing: 12
            Text {
                text: qsTr("安装整合包")
                color: Theme.fg
                font.family: Theme.fontFamily
                font.pixelSize: 14
                font.weight: Font.DemiBold
            }
            Text {
                width: parent.width - 36
                text: page.pendingModpackInstall ? page.pendingModpackInstall.filename : ""
                color: Theme.fg2
                font.family: Theme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.WrapAnywhere
                maximumLineCount: 2
                elide: Text.ElideRight
            }
            Column {
                width: parent.width - 36
                spacing: 6
                Text {
                    text: qsTr("版本名称")
                    color: Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                }
                SInput {
                    id: modpackNameInput
                    width: parent.width
                    placeholder: qsTr("请输入版本名称")
                    onEdited: (value) => page.updateModpackInstallName(value)
                    Connections {
                        target: modpackNameInput.input
                        function onAccepted() {
                            if (modpackConfirmButton.enabled && modpackNamePopup.opened)
                                page.confirmModpackInstall()
                        }
                    }
                }
                Text {
                    width: parent.width
                    text: page.modpackInstallNameError || page.modpackInstallError
                          || qsTr("下载完成后将使用此名称导入实例。")
                    color: (page.modpackInstallNameError || page.modpackInstallError) ? Theme.dangerText : Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                    wrapMode: Text.Wrap
                }
            }
            Row {
                spacing: 8
                SButton {
                    kind: 1
                    height: 32
                    radius: 2
                    text: qsTr("取消")
                    onClicked: modpackNamePopup.close()
                }
                SButton {
                    id: modpackConfirmButton
                    kind: 0
                    height: 32
                    radius: 2
                    text: qsTr("确认安装")
                    enabled: page.pendingModpackInstall !== null && page.b
                             && !page.b.modpackBusy && page.modpackInstallNameError.length === 0
                    onClicked: page.confirmModpackInstall()
                }
            }
        }
    }

    // 筛选完成后显示所有匹配的实例，用户明确选择安装目标。
    Popup {
        id: modInstallPopup
        parent: page
        anchors.centerIn: parent
        width: Math.min(450, Math.max(0, page.width - 32))
        modal: true
        focus: true
        padding: 0
        closePolicy: Popup.CloseOnEscape
        onClosed: if (page.pendingModInstall) page.cancelModInstall()
        transformOrigin: Item.Center
        enter: Transition {
            ParallelAnimation {
                NumberAnimation { property: "opacity"; from: 0; to: 1; duration: Theme.durBase; easing.type: Theme.easeEnter }
                NumberAnimation { property: "scale"; from: 0.96; to: 1; duration: Theme.durBase; easing.type: Theme.easeEnter }
            }
        }
        exit: Transition {
            ParallelAnimation {
                NumberAnimation { property: "opacity"; from: 1; to: 0; duration: Theme.durFast; easing.type: Theme.easeExit }
                NumberAnimation { property: "scale"; from: 1; to: 0.98; duration: Theme.durFast; easing.type: Theme.easeExit }
            }
        }
        background: Rectangle {
            radius: Theme.rMd
            color: Theme.bgCard2
            border.width: 1
            border.color: Theme.line2
        }
        contentItem: Column {
            width: modInstallPopup.width
            padding: 18
            spacing: 12

            Text {
                text: qsTr("要安装此 Mod 吗？")
                color: Theme.fg
                font.family: Theme.fontFamily
                font.pixelSize: 14
                font.weight: Font.DemiBold
            }

            Row {
                spacing: 12
                width: parent.width - 36

                Rectangle {
                    width: 44
                    height: 44
                    radius: Theme.rSm
                    color: Theme.bgInput
                    clip: true
                    Image {
                        anchors.fill: parent
                        visible: (page.item.icon || "").length > 0
                        source: page.item.icon || ""
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true
                    }
                    Text {
                        anchors.centerIn: parent
                        visible: (page.item.icon || "").length === 0
                        text: ((page.item.zh || page.item.title || "?").charAt(0) || "?").toUpperCase()
                        color: Theme.fg3
                        font.family: Theme.fontFamily
                        font.pixelSize: 18
                        font.weight: Font.DemiBold
                    }
                }

                Column {
                    width: parent.width - 56
                    spacing: 3
                    Text {
                        width: parent.width
                        text: (page.item.zh && page.item.zh.length > 0) ? page.item.zh : (page.item.title || "")
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: 13
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                    }
                    Text {
                        width: parent.width
                        visible: text.length > 0
                        text: page.item.desc || ""
                        color: Theme.fg2
                        font.family: Theme.fontFamily
                        font.pixelSize: 11
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                    }
                }
            }

            Text {
                width: parent.width - 36
                height: 32
                text: page.modMatchBusy
                    ? (page.validatingTarget ? qsTr("正在核对所选实例…") : qsTr("正在筛选匹配的实例…"))
                    : page.modMatchError.length > 0 ? page.modMatchError
                    : page.modInstallTargets.length > 0 ? qsTr("找到 %1 个匹配实例，请选择安装目标。").arg(page.modInstallTargets.length)
                    : qsTr("没有找到完整且匹配的实例，可以选择另存为。")
                color: Theme.fg2
                font.family: Theme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
                verticalAlignment: Text.AlignVCenter
            }
            Item {
                width: parent.width - 36
                height: 34
                SSelect {
                    id: targetSelect
                    anchors.fill: parent
                    visible: page.modInstallTargets.length > 0
                    enabled: visible && !page.modMatchBusy
                    fallback: qsTr("选择实例")
                    items: page.modInstallTargets.map(function(t) { return page.targetLabel(t) })
                    currentIndex: -1
                    onActivated: (index) => { page.modInstallIndex = index }
                }
            }
            Text {
                width: parent.width - 36
                // 固定占位：选中实例后显示路径不能让弹窗高度变化，否则居中弹窗会跳动。
                height: 30
                text: page.modInstallIndex >= 0 && page.modInstallIndex < page.modInstallTargets.length
                      ? qsTr("保存到 %1").arg(page.modInstallTargets[page.modInstallIndex].modsDir) : ""
                color: Theme.fg3
                font.family: Theme.fontFamily
                font.pixelSize: 11
                wrapMode: Text.WrapAnywhere
                maximumLineCount: 2
                elide: Text.ElideRight
                verticalAlignment: Text.AlignTop
                clip: true
            }
            Row {
                spacing: 8
                SButton {
                    kind: 1
                    height: 32
                    radius: 2
                    text: qsTr("取消")
                    onClicked: page.cancelModInstall()
                }
                SButton {
                    kind: 1
                    height: 32
                    radius: 2
                    text: qsTr("另存为")
                    enabled: !page.modMatchBusy
                    onClicked: page.saveModAs()
                }
                SButton {
                    kind: 0
                    height: 32
                    radius: 2
                    text: qsTr("安装")
                    enabled: !page.modMatchBusy && page.modInstallIndex >= 0 && page.modInstallIndex < page.modInstallTargets.length
                    onClicked: page.confirmModInstall()
                }
            }
        }
    }

    FileDialog {
        id: saveDialog
        fileMode: FileDialog.SaveFile
        // 批量时标题要说明"其余文件会存到同一目录"，避免用户以为还要再选 N 次
        title: page.batchMode
               ? qsTr("选择保存位置（共 %1 个文件，其余存入同一文件夹）").arg(page.planTotal)
               : qsTr("选择保存位置")
        onAccepted: {
            var j = page.pendingJob
            var path = page.localFilePath(selectedFile)
            var cut = path.lastIndexOf("/")
            if (cut > 0) {
                page.lastDir = path.substring(0, cut)
                // 批量模式：这一份选在哪，其余就写在哪，不再逐个弹框
                if (page.batchMode) page.targetDir = path.substring(0, cut)
            }
            if (j && page.b) {
                var dlId = page.b.downloadModFile(j.url, path, j.filename, j.size, j.sha1)
                if (dlId > 0) { page.myIds = page.myIds.concat([dlId]); page.submitted++ }
                if (page.toast) page.toast.show(qsTr("开始下载 %1").arg(j.filename), 2400, "info")
            }
            page.popQueue()
        }
        onRejected: {
            page.batchMode = false
            page.targetDir = ""
            page.dlQueue = []
            page.pendingJob = null
            page.dialogBusy = false
            page.status = qsTr("已取消")
        }
    }

    // ══ 顶栏：返回 ══
    Item {
        id: topBar
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
        height: 52

        // 空白处拖动窗口（无边框窗口没有系统标题栏，必须显式请求系统接管移动）。
        // 放在子项最前面：后面的按钮 / 搜索框都盖在它上面，控件照常响应，只有空白区能走到这里。
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton
            onPressed: { if (backend) backend.beginWindowMove() }
        }

        Rectangle {
            id: backBtn
            anchors.left: parent.left; anchors.leftMargin: page.padL
            anchors.verticalCenter: parent.verticalCenter
            width: backRow.width + 20; height: 28; radius: Theme.rSm
            color: backHover.containsMouse ? Theme.bgCard : "transparent"
            border.width: 1; border.color: backHover.containsMouse ? Theme.line2 : Theme.line
            Row {
                id: backRow
                anchors.centerIn: parent
                spacing: 6
                SIcon { name: "arrow-left"; size: 13; color: Theme.fg2; anchors.verticalCenter: parent.verticalCenter }
                Text {
                    text: qsTr("返回"); color: Theme.fg2
                    font.family: Theme.fontFamily; font.pixelSize: 12
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
            MouseArea { id: backHover; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: page.back() }
        }

        // MCQMH: 收藏开关（数据真源是 Favorites 单例，资源库卡片同步显示）
        // 数据包 / 整合包不提供收藏（favable=false 时整颗按钮都不出现）
        Rectangle {
            id: favBtn
            visible: Favorites.favable(page.kind)
            anchors.right: parent.right; anchors.rightMargin: page.padL
            anchors.verticalCenter: parent.verticalCenter
            width: favRow.width + 20; height: 28; radius: Theme.rSm
            color: page.faved ? Theme.accentSoft : "transparent"
            border.width: 1
            border.color: page.faved ? Theme.accent
                                    : (favHover.containsMouse ? Theme.line2 : Theme.line)
            Row {
                id: favRow
                anchors.centerIn: parent
                spacing: 6
                SIcon {
                    name: page.faved ? "star-filled" : "star"
                    size: 13
                    color: page.faved ? "#f5c542" : Theme.fg2
                }
                Text {
                    text: page.faved ? qsTr("已收藏") : qsTr("收藏")
                    color: page.faved ? Theme.accentText : Theme.fg2
                    font.family: Theme.fontFamily; font.pixelSize: 12
                }
            }
            MouseArea {
                id: favHover
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: page.toggleFavorite()
            }
        }
    }

    // ══ 头部：身份 ══
    Item {
        id: head
        anchors.left: parent.left; anchors.right: parent.right
        anchors.top: topBar.bottom; anchors.topMargin: 4
        anchors.leftMargin: page.padL; anchors.rightMargin: page.padR
        height: 76

        Rectangle {
            id: headIcon
            width: 76; height: 76; radius: Theme.rMd; color: Theme.bgCard; clip: true
            Image {
                anchors.fill: parent
                source: page.item.icon || ""
                fillMode: Image.PreserveAspectCrop
                asynchronous: true
            }
        }
        Text {
            id: headTitle
            anchors.left: headIcon.right; anchors.leftMargin: 16; anchors.top: parent.top; anchors.topMargin: 2
            text: page.item.zh && page.item.zh.length > 0 ? page.item.zh : (page.item.title || "")
            color: Theme.fg; font.family: Theme.fontFamily
            font.pixelSize: 22; font.weight: Font.Bold
        }
        Rectangle {
            id: srcBadge
            anchors.left: headTitle.right; anchors.leftMargin: 10
            anchors.verticalCenter: headTitle.verticalCenter
            width: srcTxt.implicitWidth + 16; height: 20; radius: 10
            // 底色用 warnSoft、文字用 warn（墨色）：两者都取 Theme.warn 会同色叠加，
            // CF 徽章只剩一个橙色空胶囊、文字完全看不见（ResourceTile 上的同名徽章同理）。
            color: page.item.source === "CurseForge" ? Theme.warnSoft : Theme.bgCard2
            Text {
                id: srcTxt
                anchors.centerIn: parent
                text: page.item.source === "CurseForge" ? "CurseForge" : "Modrinth"
                color: page.item.source === "CurseForge" ? Theme.warn : Theme.ok
                font.family: Theme.fontFamily; font.pixelSize: 10
            }
        }
        Text {
            id: headDesc
            anchors.left: headIcon.right; anchors.leftMargin: 16
            anchors.top: headTitle.bottom; anchors.topMargin: 8
            anchors.right: headStats.left; anchors.rightMargin: 24
            text: page.item.desc || ""
            color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 12
            elide: Text.ElideRight; maximumLineCount: 1
        }

        // ── 跳转：Modrinth / CurseForge / MC百科 ──
        // 只画后端真正解析得出的那几项（resolveProjectLinks 返回空串表示该源不可用），
        // 所以英文界面下也不会出现「点了没反应的按钮」。
        Row {
            id: headLinks
            anchors.left: headIcon.right; anchors.leftMargin: 16
            anchors.top: headDesc.bottom; anchors.topMargin: 8
            spacing: 8

            component LinkChip: Rectangle {
                id: chip
                property string label: ""
                property string url: ""
                property color dot: Theme.ok
                width: chipRow.implicitWidth + 20; height: 22; radius: 11
                visible: chip.url.length > 0
                color: chipHover.containsMouse ? Theme.bgHover : Theme.bgCard2
                Behavior on color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                border.width: 1; border.color: chipHover.containsMouse ? Theme.line2 : Theme.line
                Behavior on border.color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                // 点击时轻微压一下：项目里所有可点元素都有这层反馈，chip 是自绘的，要自己补
                scale: chipHover.pressed ? 0.96 : 1.0
                Behavior on scale { NumberAnimation { duration: Theme.durPress; easing.type: Theme.easeStandard } }
                Row {
                    id: chipRow
                    anchors.centerIn: parent
                    spacing: 6
                    Rectangle {
                        width: 6; height: 6; radius: 3
                        color: chip.dot
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Text {
                        text: chip.label
                        color: chipHover.containsMouse ? Theme.fg : Theme.fg2
                        font.family: Theme.fontFamily; font.pixelSize: 10
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    SIcon {
                        name: "external-link"; size: 11
                        color: chipHover.containsMouse ? Theme.fg : Theme.fg3
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }
                MouseArea {
                    id: chipHover
                    anchors.fill: parent; hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: page.openExternal(chip.url)
                }
            }

            LinkChip {
                label: "Modrinth"
                url: page.projectLinks.mrUrl || ""
                dot: Theme.ok
            }
            LinkChip {
                label: "CurseForge"
                url: page.projectLinks.cfUrl || ""
                dot: Theme.warn
            }
            LinkChip {
                label: qsTr("MC百科")
                url: page.projectLinks.mcmodUrl || ""
                dot: Theme.accentText
            }
        }
        Row {
            id: headStats
            anchors.right: parent.right; anchors.top: parent.top; anchors.topMargin: 4
            spacing: 18
            Column {
                spacing: 2
                Text { text: page.fmtDl(page.item.downloads); color: Theme.fg; font.family: Theme.fontFamily; font.pixelSize: 13 }
                Text { text: qsTr("下载量"); color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 10 }
            }
            Column {
                spacing: 2
                Text { text: page.versions.length.toString(); color: Theme.fg; font.family: Theme.fontFamily; font.pixelSize: 13 }
                Text { text: qsTr("版本"); color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 10 }
            }
            Column {
                spacing: 2
                Text {
                    text: (page.item.dateModified || "").substring(0, 10)
                    color: Theme.fg; font.family: Theme.fontFamily; font.pixelSize: 13
                }
                Text { text: qsTr("更新"); color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 10 }
            }
        }
    }

    // ══ 内容 ══
    Item {
        id: content
        anchors.left: parent.left; anchors.right: parent.right
        anchors.top: head.bottom; anchors.topMargin: 12
        anchors.bottom: parent.bottom; anchors.bottomMargin: 24
        anchors.leftMargin: page.padL; anchors.rightMargin: page.padR

        // ── 右栏：本次安装 ──
        Item {
            id: rightRail
            anchors.right: parent.right; anchors.top: parent.top
            width: page.narrow ? 232 : 280
            height: installCard.height + 4
            opacity: page.revealStep >= 3 ? 1 : 0
            Behavior on opacity { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
            transform: Translate {
                x: page.revealStep >= 3 ? 0 : 16
                Behavior on x { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
            }

            Rectangle {
                id: installCard
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                height: 168 + (page.kind === "modpack" ? 42 : 0) + Math.min(4, page.myDls.length) * 15; radius: Theme.rSm
                color: Theme.bgCard2; border.width: 1; border.color: Theme.line

                Text {
                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.top: parent.top; anchors.topMargin: 16
                    text: qsTr("本次安装"); color: Theme.fg
                    font.family: Theme.fontFamily; font.pixelSize: 13; font.weight: Font.DemiBold
                }
                Text {
                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.right: parent.right; anchors.rightMargin: 16
                    anchors.top: parent.top; anchors.topMargin: 42
                    text: page.currentFile ? (page.currentFile.filename || "") : qsTr("未选择版本")
                    color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 12
                    elide: Text.ElideMiddle
                }
                Text {
                    anchors.left: parent.left; anchors.leftMargin: 16
                    anchors.top: parent.top; anchors.topMargin: 62
                    visible: page.reqCount > 0
                    text: qsTr("+ %1 个必需前置").arg(page.reqCount)
                    color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 11
                }
                SButton {
                    anchors.left: parent.left; anchors.leftMargin: 16
                    anchors.right: parent.right; anchors.rightMargin: 16
                    anchors.top: parent.top; anchors.topMargin: 88
                    implicitHeight: 38
                    text: page.kind === "modpack" ? qsTr("安装整合包")
                          : page.reqCount > 0 ? qsTr("下载 %1 个文件").arg(page.reqCount + 1) : qsTr("下载")
                    enabled: page.currentFile !== null && !page.modMatchBusy && (page.kind !== "modpack" || (page.b && !page.b.modpackBusy))
                    // MCQMH: Mod 先弹安装确认（说清装到哪个实例），其余类型保持原流程
                    onClicked: page.kind === "mod" ? page.requestModInstall(true) : page.installAll()
                }
                SButton {
                    visible: page.kind === "modpack"
                    kind: 1
                    anchors.left: parent.left; anchors.leftMargin: 16
                    anchors.right: parent.right; anchors.rightMargin: 16
                    anchors.top: parent.top; anchors.topMargin: 132
                    implicitHeight: 34
                    text: qsTr("仅下载整合包文件")
                    enabled: page.currentFile !== null
                    onClicked: page.downloadFiles()
                }
                Text {
                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.right: parent.right; anchors.rightMargin: 16
                    anchors.top: parent.top; anchors.topMargin: page.kind === "modpack" ? 176 : 136
                    visible: page.myDls.length === 0
                    text: page.status.length > 0 ? page.status
                          : page.kind === "modpack" ? ((page.b && page.b.modpackBusy) ? qsTr("已有整合包任务正在进行，请等待完成") : qsTr("整合包下载完成后将自动导入"))
                          : (page.reqCount > 0 ? qsTr("多文件：选一次文件夹，全部存入") : qsTr("下载时由你选择保存位置"))
                    color: Theme.fg3
                    font.family: Theme.fontFamily; font.pixelSize: 10
                    elide: Text.ElideRight
                }
                // 本页发起的下载：就地显示，不用退出去看下载进度
                Column {
                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.right: parent.right; anchors.rightMargin: 16
                    anchors.top: parent.top; anchors.topMargin: page.kind === "modpack" ? 176 : 136
                    spacing: 3
                    Repeater {
                        model: page.myDls.slice(0, 4)
                        delegate: Text {
                            width: parent.width
                            text: page.dlLine(modelData)
                            color: modelData.state === "done" ? Theme.ok
                                 : (modelData.state === "skip" ? Theme.warn
                                 : (modelData.state === "fail" ? Theme.dangerText : Theme.accentText))
                            font.family: Theme.fontFamily; font.pixelSize: 10
                            elide: Text.ElideRight
                        }
                    }
                }
            }
        }

        // ── 左列 ──
        Item {
            id: leftCol
            anchors.left: parent.left; anchors.top: parent.top; anchors.bottom: parent.bottom
            anchors.right: rightRail.left; anchors.rightMargin: 20

            // ①② 选择器
            Rectangle {
                id: pickCard
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                height: 124; radius: Theme.rSm
                color: Theme.bgCard2; border.width: 1; border.color: Theme.line
                opacity: page.revealStep >= 1 ? 1 : 0
                Behavior on opacity { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                transform: Translate {
                    y: page.revealStep >= 1 ? 0 : 12
                    Behavior on y { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                }

                Text {
                    id: gLabel
                    anchors.left: parent.left; anchors.leftMargin: 18; anchors.top: parent.top; anchors.topMargin: 16
                    text: qsTr("游戏版本"); color: Theme.fg3
                    font.family: Theme.fontFamily; font.pixelSize: 11
                }
                Rectangle {
                    id: gameBox
                    anchors.left: parent.left; anchors.leftMargin: 18; anchors.top: gLabel.bottom; anchors.topMargin: 8
                    width: page.kind === "datapack" ? parent.width - 36 : (parent.width - 46) * 0.5; height: 40; radius: Theme.rSm
                    color: Theme.bgCard2; border.width: 1
                    border.color: gameHover.containsMouse ? Theme.line2 : Theme.line
                    Text {
                        anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter
                        text: page.selGame.length > 0 ? page.selGame : qsTr("选择版本")
                        color: page.selGame.length > 0 ? Theme.fg : Theme.fg3
                        font.family: Theme.fontFamily; font.pixelSize: 13
                    }
                    SIcon {
                        anchors.right: parent.right; anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        name: "chevron-down"; size: 12; color: Theme.fg3
                    }
                    MouseArea {
                        id: gameHover; anchors.fill: parent; hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        // 再点一次收起（之前只会 open，closePolicy 又不覆盖触发框本身 → 永远展不开/收不回）
                        onClicked: gamePopup.opened ? gamePopup.close() : gamePopup.open()
                    }
                }
                Text {
                    id: lLabel
                    visible: page.kind !== "datapack"
                    anchors.left: gameBox.right; anchors.leftMargin: 18; anchors.top: parent.top; anchors.topMargin: 16
                    text: qsTr("加载器"); color: page.selGame.length === 0 ? Theme.fg3 : Theme.fg3
                    font.family: Theme.fontFamily; font.pixelSize: 11
                }
                Rectangle {
                    id: loaderBox
                    visible: page.kind !== "datapack"
                    anchors.left: gameBox.right; anchors.leftMargin: 18
                    anchors.right: parent.right; anchors.rightMargin: 18
                    anchors.top: lLabel.bottom; anchors.topMargin: 8
                    height: 40; radius: Theme.rSm
                    color: Theme.bgCard2; border.width: 1
                    border.color: loaderHover.containsMouse ? Theme.line2 : Theme.line
                    opacity: page.selGame.length === 0 ? 0.45 : 1
                    Text {
                        anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter
                        text: page.selLoader.length > 0 ? page.capLoader(page.selLoader) : qsTr("先选版本")
                        color: page.selLoader.length > 0 ? Theme.fg : Theme.fg3
                        font.family: Theme.fontFamily; font.pixelSize: 13
                    }
                    SIcon {
                        anchors.right: parent.right; anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        name: "chevron-down"; size: 12; color: Theme.fg3
                    }
                    MouseArea {
                        id: loaderHover; anchors.fill: parent; hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        enabled: page.selGame.length > 0
                        onClicked: loaderPopup.opened ? loaderPopup.close() : loaderPopup.open()
                    }
                }
                Text {
                    anchors.left: parent.left; anchors.leftMargin: 18
                    anchors.bottom: parent.bottom; anchors.bottomMargin: 14
                    text: page.loadingVersions ? qsTr("正在读取版本…")
                        : (page.versionsError.length > 0 ? qsTr("版本列表读取失败，可点右侧「重试」")
                           : (page.kind === "datapack" ? (page.selGame.length === 0 ? qsTr("选择版本") : qsTr("该版本 %1 个文件").arg(page.comboList.length))
                              : page.selGame.length === 0 ? qsTr("选择版本后，加载器只列出该版本实际有文件的项")
                              : qsTr("%1 个加载器 · 该组合 %2 个版本").arg(page.loaderList.length).arg(page.comboList.length)))
                    color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 10
                }
            }

            // 可下载版本
            Rectangle {
                id: fileCard
                anchors.left: parent.left; anchors.right: parent.right
                anchors.top: pickCard.bottom; anchors.topMargin: 12
                // 失败态多一行原因，卡片长高 20px（正常态仍是 92，视觉零变化）
                height: page.versionsError.length > 0 ? 112 : 92
                radius: Theme.rSm
                color: Theme.bgCard2; border.width: 1; border.color: Theme.line
                opacity: (page.revealStep >= 2 ? 1 : 0)
                Behavior on opacity { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                transform: Translate {
                    y: page.revealStep >= 2 ? 0 : 12
                    Behavior on y { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                }

                Text {
                    id: fileTitle
                    anchors.left: parent.left; anchors.leftMargin: 18; anchors.top: parent.top; anchors.topMargin: 14
                    text: qsTr("可下载版本"); color: Theme.fg
                    font.family: Theme.fontFamily; font.pixelSize: 13; font.weight: Font.DemiBold
                }
                Text {
                    id: fileTag
                    // 失败时不显示「最新」：版本都没读到，谈不上哪个是最新
                    visible: page.versionsError.length === 0
                    // ── 不能用写死偏移 ──
                    // anchors.leftMargin 假设标题宽度固定；英文「Downloadable versions」比中文宽，会直接压在标题上。
                    // 这里锚在标题文字右侧，任何语言都不会重叠。
                    anchors.left: fileTitle.right; anchors.leftMargin: 8
                    anchors.top: parent.top; anchors.topMargin: 16
                    // 选中旧版时必须说清楚「你现在下的不是最新」——否则用户以为自己在下最新
                    text: page.picksOldVersion
                          ? qsTr("已选旧版本")
                          : (page.oldCount > 0 ? qsTr("最新 · 另有 %1 个旧版").arg(page.oldCount) : qsTr("最新"))
                    color: page.picksOldVersion ? Theme.warn : Theme.fg3
                    Behavior on color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                    font.family: Theme.fontFamily; font.pixelSize: 10
                }
                // 选错旧版时的退出口（点了就回到最新）
                Rectangle {
                    id: backLatest
                    anchors.left: fileTag.right; anchors.leftMargin: 10
                    anchors.verticalCenter: fileTag.verticalCenter
                    width: backLatestTxt.implicitWidth + 14; height: 18; radius: 9
                    // 用 opacity + 位移做进出，不用 visible 硬切：这一项是「选中旧版后才有」的退出口，
                    // 直接跳出来会跟主卡文字的闪动打架。enabled 兜住不可见时的点击。
                    readonly property bool shown: page.picksOldVersion
                    opacity: shown ? 1 : 0
                    enabled: shown
                    scale: shown ? 1 : 0.92
                    Behavior on opacity { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter } }
                    Behavior on scale { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easePop } }
                    color: latestHover.containsMouse ? Theme.bgHover : Theme.bgCard
                    Behavior on color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                    border.width: 1; border.color: Theme.line2
                    Text {
                        id: backLatestTxt
                        anchors.centerIn: parent
                        text: qsTr("回到最新")
                        color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 10
                    }
                    MouseArea {
                        id: latestHover
                        anchors.fill: parent; hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: page.pickedId = ""
                    }
                }
                Text {
                    anchors.right: parent.right; anchors.rightMargin: 18; anchors.top: parent.top; anchors.topMargin: 16
                    text: page.currentFile ? ((page.currentFile.date || "") + "   " + page.fmtSize(page.currentFile.size)) : ""
                    visible: page.versionsError.length === 0
                    color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 10
                    opacity: page.fileFlash ? 0.35 : 1
                    Behavior on opacity { NumberAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                }
                Rectangle {
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.top: parent.top; anchors.topMargin: 40
                    height: 1; color: Theme.line
                }
                Text {
                    anchors.left: parent.left; anchors.leftMargin: 18
                    anchors.top: parent.top; anchors.topMargin: 54
                    anchors.right: dlBtn.left; anchors.rightMargin: 16
                    text: page.currentFile ? (page.currentFile.filename || page.currentFile.version) : qsTr("没有匹配的文件")
                    // 失败态下由下面那块「加载失败 + 原因」顶替，不再显示「没有匹配的文件」
                    visible: page.versionsError.length === 0
                    color: page.currentFile ? Theme.fg : Theme.fg3
                    font.family: Theme.fontFamily; font.pixelSize: 12
                    elide: Text.ElideMiddle
                    opacity: page.fileFlash ? 0.35 : 1
                    Behavior on opacity { NumberAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                }
                // ── 失败态：标题 + 具体原因（后端给的是「HTTP 404」「网络连接失败」这类）──
                // 与资源页搜索失败同一套写法：标题用 fg2、原因用 fg3、右侧描边「重试」，
                // 两个页面长得一样，用户不用重新学。
                Column {
                    anchors.left: parent.left; anchors.leftMargin: 18
                    anchors.right: retryBtn.left; anchors.rightMargin: 16
                    anchors.top: parent.top; anchors.topMargin: 48
                    spacing: 4
                    visible: page.versionsError.length > 0
                    Text {
                        text: qsTr("加载失败")
                        color: Theme.fg2; font.family: Theme.fontFamily
                        font.pixelSize: 12; font.weight: Font.DemiBold
                    }
                    Text {
                        width: parent.width
                        text: page.versionsError
                        color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 10
                        wrapMode: Text.WordWrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                    }
                }
                SButton {
                    id: dlBtn
                    anchors.right: parent.right; anchors.rightMargin: 18
                    anchors.top: parent.top; anchors.topMargin: 50
                    implicitWidth: 88; implicitHeight: 32
                    radius: Theme.rSm
                    text: qsTr("下载")
                    visible: page.versionsError.length === 0
                    enabled: page.currentFile !== null && !page.modMatchBusy
                    onClicked: page.kind === "mod" ? page.requestModInstall(false) : page.installLatest()
                }
                // 重试：复用 loadVersions（会清空 versions/versionsError 并重新发起请求）
                Rectangle {
                    id: retryBtn
                    anchors.right: parent.right; anchors.rightMargin: 18
                    anchors.top: parent.top; anchors.topMargin: 50
                    width: 88; height: 32; radius: Theme.rSm
                    visible: page.versionsError.length > 0
                    color: retryHover.containsMouse ? Theme.bgHover : "transparent"
                    border.width: 1; border.color: Theme.line2
                    Behavior on color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                    Text {
                        anchors.centerIn: parent
                        text: qsTr("重试")
                        color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 12
                    }
                    MouseArea {
                        id: retryHover
                        anchors.fill: parent; hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: page.loadVersions()
                    }
                }
            }

            // 旧版本：折叠，点开才显示（不再把 30+ 个版本一次铺出来）
            Item {
                id: oldBox
                anchors.left: parent.left; anchors.right: parent.right
                anchors.top: fileCard.bottom; anchors.topMargin: 10
                visible: page.oldCount > 0
                height: page.oldCount > 0 ? (oldHead.height + (page.showOld ? Math.min(6, page.oldCount) * 38 : 0)) : 0
                // 展开/收起做高度过渡，内容跟着淡入 —— 与设置页折叠卡片同一套（durSlow + easeEnter）。
                Behavior on height { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }

                Rectangle {
                    id: oldHead
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    height: 38; radius: Theme.rSm
                    color: oldHover.containsMouse ? Theme.bgCard2 : Theme.bgCard2
                    border.width: 1; border.color: oldHover.containsMouse ? Theme.line2 : Theme.line
                    Text {
                        anchors.left: parent.left; anchors.leftMargin: 18
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("该组合下还有 %1 个旧版本").arg(page.oldCount)
                        color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 11
                    }
                    Text {
                        anchors.right: parent.right; anchors.rightMargin: 18
                        anchors.verticalCenter: parent.verticalCenter
                        text: page.showOld ? qsTr("收起") : qsTr("展开")
                        color: Theme.fg2; font.family: Theme.fontFamily; font.pixelSize: 11
                    }
                    MouseArea {
                        id: oldHover
                        anchors.fill: parent; hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: page.showOld = !page.showOld
                    }
                }

                ListView {
                    id: oldList
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.top: oldHead.bottom; anchors.topMargin: 4
                    // 固定 6 行高度、**可滚动**：不可滚的话第 7 个之后的旧版本就永远选不到。
                    height: page.showOld ? Math.min(6, page.oldCount) * 38 : 0
                    visible: page.showOld
                    clip: true
                    opacity: page.showOld ? 1 : 0
                    Behavior on height { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                    Behavior on opacity { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeStandard } }
                    model: page.showOld ? page.comboList.slice(1) : []
                    interactive: true
                    boundsBehavior: Flickable.StopAtBounds
                    // 滚动条沿用 VsExportPane 的样式（细轨道 + bgHover 滑块），保持全项目一致
                    ScrollBar.vertical: SScrollBar {
                        id: oldBar
                    }
                    delegate: Item {
                        id: row   // 下面底色/竖条都要读 row.picked；少了这个 id，绑定求值失败会静默落回白色
                        // 覆盖式滚动条不占布局宽度，行宽要让开它，否则行尾内容压在条上
                        width: oldList.width - oldBar.width - 4; height: 38
                        // 这一行是否就是当前选中项（选中后上方文件卡/右栏都跟着换）
                        readonly property bool picked: page.pickedId === modelData.id
                        Rectangle {
                            anchors.fill: parent
                            radius: Theme.rSm
                            color: row.picked ? Theme.accentSoft
                                   : (rowHover.containsMouse ? Theme.bgCard2 : "transparent")
                            // 选中的底色再压一层强调（accentSoft 偏淡，被 hover 的 bgCard2 盖住时读不出选中）
                            opacity: row.picked ? 1 : 0.92
                            Behavior on color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                            Behavior on opacity { NumberAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                        }
                        // 选中标记：左侧 2px 竖条，跟侧栏选中态同一套语言（高度长出来，不是硬切出现）
                        Rectangle {
                            anchors.left: parent.left; anchors.leftMargin: 4
                            anchors.verticalCenter: parent.verticalCenter
                            width: 2; radius: 1
                            height: row.picked ? 16 : 0
                            color: Theme.accentText
                            Behavior on height { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easePop } }
                        }
                        Text {
                            id: rowName
                            anchors.left: parent.left; anchors.leftMargin: 18
                            anchors.right: rowDate.left; anchors.rightMargin: 16
                            anchors.verticalCenter: parent.verticalCenter
                            text: modelData.filename || modelData.version
                            color: row.picked ? Theme.fg : Theme.fg2
                            Behavior on color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                            font.family: Theme.fontFamily; font.pixelSize: 11
                            elide: Text.ElideMiddle
                        }
                        Text {
                            id: rowDate
                            anchors.right: parent.right; anchors.rightMargin: 18
                            anchors.verticalCenter: parent.verticalCenter
                            // 带上大小：现在一行 = 一个文件，同一版本号可能对应多个文件
                            // （作者重传 / 同一天多个构建），只有名字+日期会让它们看起来完全一样。
                            text: modelData.size > 0
                                  ? (modelData.date + "   " + page.fmtSize(modelData.size))
                                  : modelData.date
                            color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 10
                        }
                        MouseArea {
                            id: rowHover
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            // 点一次 = 选中并收起旧版列表，回到上方主卡确认再下载。
                            // （不直接开始下载：这里点错就是下错文件，中间多一步更安全）
                            onClicked: {
                                page.pickedId = (page.pickedId === modelData.id) ? "" : modelData.id
                                if (page.pickedId.length > 0) page.showOld = false
                            }
                        }
                    }
                }
            }

            // 前置（没有就不显示）
            Rectangle {
                id: depCard
                anchors.left: parent.left; anchors.right: parent.right
                anchors.top: oldBox.bottom; anchors.topMargin: 12
                height: 44 + page.deps.length * 44
                visible: page.deps.length > 0
                radius: Theme.rSm
                color: Theme.bgCard2; border.width: 1; border.color: Theme.line

                Text {
                    anchors.left: parent.left; anchors.leftMargin: 18; anchors.top: parent.top; anchors.topMargin: 14
                    text: qsTr("前置模组"); color: Theme.fg
                    font.family: Theme.fontFamily; font.pixelSize: 13; font.weight: Font.DemiBold
                }
                ListView {
                    id: depList
                    ScrollBar.vertical: SScrollBar {}
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.top: parent.top; anchors.topMargin: 44
                    height: page.deps.length * 44
                    clip: true
                    model: page.deps
                    interactive: false
                    delegate: Item {
                        width: depList.width; height: 44
                        Rectangle {
                            anchors.left: parent.left; anchors.leftMargin: 18
                            anchors.right: parent.right; anchors.rightMargin: 18
                            height: 1; color: Theme.line
                        }
                        Rectangle {
                            id: cb
                            x: 18; anchors.verticalCenter: parent.verticalCenter
                            // CF 前置下载不了（后端无文件 url），不给假勾选框
                            visible: modelData.manualOnly !== true
                            width: 16; height: 16; radius: 4
                            color: page.depChecked[modelData.project_id] ? Theme.accent : "transparent"
                            border.width: page.depChecked[modelData.project_id] ? 0 : 1
                            border.color: Theme.line2
                            SIcon {
                                anchors.centerIn: parent
                                name: "check"; size: 11; color: Theme.accentFg
                                visible: page.depChecked[modelData.project_id] === true
                            }
                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: page.toggleDep(modelData.project_id)
                            }
                        }
                        Rectangle {
                            x: 44; anchors.verticalCenter: parent.verticalCenter
                            width: 24; height: 24; radius: Theme.rSm; color: Theme.bgCard; clip: true
                            Image {
                                anchors.fill: parent
                                // 原始 cdn 是 .webp，Qt 解不了 → 走司南缓存换成可解码的本地路径
                                source: (page.b && modelData.icon_url)
                                        ? page.b.resolveIconUrl(modelData.icon_url) : ""
                                fillMode: Image.PreserveAspectCrop
                                asynchronous: true
                            }
                        }
                        Text {
                            anchors.left: parent.left; anchors.leftMargin: 78
                            anchors.right: depVer.left; anchors.rightMargin: 12
                            anchors.verticalCenter: parent.verticalCenter
                            text: modelData.title || modelData.project_id || ""
                            color: Theme.fg; font.family: Theme.fontFamily; font.pixelSize: 12
                            elide: Text.ElideRight
                        }
                        Text {
                            id: depVer
                            anchors.right: depType.left; anchors.rightMargin: 14
                            anchors.verticalCenter: parent.verticalCenter
                            text: modelData.version_number || ""
                            color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 10
                        }
                        Text {
                            id: depType
                            anchors.right: parent.right; anchors.rightMargin: 18
                            anchors.verticalCenter: parent.verticalCenter
                            text: modelData.manualOnly === true
                                  ? qsTr("仅提示")
                                  : (modelData.dependency_type === "required" ? qsTr("必需") : qsTr("可选"))
                            color: (modelData.manualOnly !== true && modelData.dependency_type === "required")
                                   ? Theme.warn : Theme.fg3
                            font.family: Theme.fontFamily; font.pixelSize: 10
                        }
                    }
                }
            }
        }
    }

    // ══ 下拉：Popup 挂在触发框上，位置天然跟随，不会盖住触发框 ══
    Popup {
        id: gamePopup
        parent: gameBox
        x: 0
        y: gameBox.height + 6
        width: gameBox.width
        height: Math.min(300, page.gameList.length * 34 + 8)
        padding: 4
        closePolicy: Popup.CloseOnPressOutsideParent | Popup.CloseOnEscape
        // 开合动效：淡入 + 从触发框下方 6px 落下（原先 Popup 直接弹出来，没有任何过渡）
        enter: Transition {
            ParallelAnimation {
                NumberAnimation { target: gamePopup.contentItem; property: "opacity"; from: 0; to: 1; duration: Theme.durFast; easing.type: Theme.easeEnter }
                NumberAnimation { target: gamePopup; property: "y"; from: gameBox.height; to: gameBox.height + 6; duration: Theme.durBase; easing.type: Theme.easeEnter }
            }
        }
        exit: Transition {
            NumberAnimation { target: gamePopup.contentItem; property: "opacity"; from: 1; to: 0; duration: Theme.durFast; easing.type: Theme.easeExit }
        }
        background: Rectangle { color: Theme.bgCard2; border.width: 1; border.color: Theme.line2; radius: Theme.rSm }
        contentItem: ListView {
            clip: true
            model: page.gameList
            delegate: Rectangle {
                width: gamePopup.width - 8; height: 34; radius: 4
                color: page.selGame === modelData ? Theme.accentSoft : (gHover.containsMouse ? Theme.accentSoft : "transparent")
                Text {
                    anchors.left: parent.left; anchors.leftMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    text: modelData
                    color: page.selGame === modelData ? Theme.fg : Theme.fg2
                    font.family: Theme.fontFamily; font.pixelSize: 12
                }
                MouseArea {
                    id: gHover; anchors.fill: parent; hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        page.selGame = modelData
                        page.refreshLoaders()
                        page.ensureGameLoaded(modelData)   // 该版本还没拉到 → 按需补拉
                        gamePopup.close()
                    }
                }
            }
        }
    }

    Popup {
        id: loaderPopup
        parent: loaderBox
        x: 0
        y: loaderBox.height + 6
        width: loaderBox.width
        height: Math.min(220, page.loaderList.length * 34 + 8)
        padding: 4
        closePolicy: Popup.CloseOnPressOutsideParent | Popup.CloseOnEscape
        enter: Transition {
            ParallelAnimation {
                NumberAnimation { target: loaderPopup.contentItem; property: "opacity"; from: 0; to: 1; duration: Theme.durFast; easing.type: Theme.easeEnter }
                NumberAnimation { target: loaderPopup; property: "y"; from: loaderBox.height; to: loaderBox.height + 6; duration: Theme.durBase; easing.type: Theme.easeEnter }
            }
        }
        exit: Transition {
            NumberAnimation { target: loaderPopup.contentItem; property: "opacity"; from: 1; to: 0; duration: Theme.durFast; easing.type: Theme.easeExit }
        }
        background: Rectangle { color: Theme.bgCard2; border.width: 1; border.color: Theme.line2; radius: Theme.rSm }
        contentItem: ListView {
            clip: true
            model: page.loaderList
            delegate: Rectangle {
                width: loaderPopup.width - 8; height: 34; radius: 4
                color: page.selLoader === modelData ? Theme.accentSoft : (lHover.containsMouse ? Theme.accentSoft : "transparent")
                Text {
                    anchors.left: parent.left; anchors.leftMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    text: page.capLoader(modelData)
                    color: page.selLoader === modelData ? Theme.fg : Theme.fg2
                    font.family: Theme.fontFamily; font.pixelSize: 12
                }
                MouseArea {
                    id: lHover; anchors.fill: parent; hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: { page.selLoader = modelData; page.refreshDeps(); loaderPopup.close() }
                }
            }
        }
    }
}
