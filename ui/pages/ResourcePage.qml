// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
import QtQuick.Window
import QtQuick.Layouts
import QtQuick.Controls
import QtQuick.Effects
import ShadowLauncher.Next

// 资源库列表（A 方案「货架式」）：五类共用，按 tabIndex 参数化
//   1=Mod 2=光影 3=资源包 4=整合包 5=数据包
// 数据全部走已验证的后端池子接口：池子已经是去重+全局加权排序的全量，本页只负责切片渲染。
// 加载中间态统一：busy 上报给外壳 → 顶部 SLoadingBar（StageShell.root.loading）。
Item {
    id: page
    property int tabIndex: 1
    property var toast: null
    readonly property var b: (typeof backend !== "undefined") ? backend : null

    readonly property var kindList: ["", "mod", "shader", "resourcepack", "modpack", "datapack"]
    readonly property string kind: kindList[tabIndex] || "mod"
    readonly property bool narrow: (Window.window ? Window.window.width : (parent ? parent.width : width)) < 900

    property string query: ""
    property int source: 0           // 0 全部 1 Modrinth 2 CurseForge
    // 筛选按后端能力分档：加载器/环境只有 Mod 有查询参数；排序只有数据包有
    property string loader: ""
    property string env: ""
    property string dpSort: ""
    property int pageNo: 0
    readonly property int pageSize: tabIndex === 2 ? 20 : (tabIndex === 2 ? 20 : 30)
    property var pool: []
    property bool busy: false
    // D11：后端上报的搜索失败原因（网络失败 / HTTP 非 2xx / 镜像与官方均无有效数据）。
    // 非空 = 请求失败；空 + 没有卡片 = 请求成功但 0 条（真的没有结果）。这是两种状态。
    property string searchError: ""
    property bool _autoOpened: false

    // ── 动效：入场预算 ──
    // 首批卡片使用错峰入场，后续渐进合并使用网格的增删、位移过渡。
    property int staggerBudget: 0
    property bool animatePoolMerge: false
    // 骨架屏 / 卡片高光共用的相位（0..1），由本页统一推进，delegate 不各自持有动画
    property real shinePhase: 0
    NumberAnimation {
        target: page; property: "shinePhase"
        from: 0; to: 1
        duration: Theme.marquee
        loops: Animation.Infinite
        running: page.busy || listModel.count > 0
        easing.type: Theme.easeLoop
    }

    signal openDetail(string kind, var item)

    // ══ 拖入导入 ══
    // 只在这三类分类里接受拖入：Mod(.jar) / 资源包(.zip) / 光影(.zip)。
    // MC 版本(0)、整合包(4)、数据包(5) 天然不支持（tabIndex 不在集合里就 active=false）；
    // DownloadPage 的 Java(6)/MC 版本(0) 也不会命中，见 DownloadPage 里的 dropEnabled。
    //
    // 落地目录 = 当前选中实例（backend.selectedVersion）：
    //   Mod    → importMod(path, versionId)          → mods/
    //   资源包 → importResourcePack(path, versionId)  → resourcepacks/
    //   光影   → importShaderPack(path, versionId)    → shaderpacks/（与 VsShadersPane 同一接口）
    // 接口返回 bool；多个文件一起拖进来时逐个调用，全部处理完再只弹一条汇总 toast。
    readonly property bool dropKindSupported: tabIndex === 1 || tabIndex === 2 || tabIndex === 3
    // 扩展名过滤交给 SDropZone（它按 accept 过滤，不合格的根本不会触发 dropped）
    readonly property var dropAccept: tabIndex === 1 ? [".jar"] : [".zip"]
    // 宿主可关（DownloadPage 在「安装配置态」里关掉：那时拖文件进来语义不清）
    property bool dropEnabled: true
    readonly property bool dropActive: page.dropEnabled && page.dropKindSupported
    readonly property string dropKindLabel: tabIndex === 1 ? qsTr("Mod")
                                           : (tabIndex === 2 ? qsTr("光影包") : qsTr("资源包"))
    readonly property string dropDirName: tabIndex === 1 ? "mods"
                                        : (tabIndex === 2 ? "shaderpacks" : "resourcepacks")
    readonly property string dropVersionId: (page.b && page.b.selectedVersion) ? page.b.selectedVersion : ""
    // 入口是否就绪：光影导入是后端新接口，没编进来时给一句明确提示，而不是静默失败
    readonly property bool dropBackendReady: {
        if (!page.b) return false
        if (tabIndex === 1) return typeof page.b.importMod === "function"
        if (tabIndex === 3) return typeof page.b.importResourcePack === "function"
        if (tabIndex === 2) return typeof page.b.importShaderPack === "function"
        return false
    }
    readonly property string dropHintTitle: page.dropVersionId.length > 0
        ? qsTr("松开以导入%1").arg(page.dropKindLabel)
        : qsTr("请先选择一个实例")
    readonly property string dropHintBody: page.dropVersionId.length > 0
        ? qsTr("导入到实例 %1 的 %2 目录 · 只接受 %3")
              .arg(page.dropVersionId).arg(page.dropDirName).arg(page.dropAccept.join(" / "))
        : qsTr("拖入的文件会写进当前选中实例的目录，请先在版本页选择实例")

    // 拖入链接统一转本地路径：资源管理器给的是 file:///D:/x.jar，中文/空格是百分号转义。
    // 两种形态都要认：file:///D:/x（本地盘）与 file://server/share/x（UNC，去掉协议后要补 //）。
    function dropLocalPath(u) {
        var s = String(u)
        var m = /^file:(\/{2,3})([\s\S]*)$/i.exec(s)
        if (!m) return s
        var rest = m[2]
        if (m[1].length === 2) rest = "//" + rest
        try { rest = decodeURIComponent(rest) } catch (e) {}
        return rest
    }

    function dropImportOne(path) {
        if (!page.b || path.length === 0) return false
        var vid = page.dropVersionId
        try {
            if (page.tabIndex === 1) return page.b.importMod(path, vid) === true
            if (page.tabIndex === 3) return page.b.importResourcePack(path, vid) === true
            if (page.tabIndex === 2) return page.b.importShaderPack(path, vid) === true
        } catch (e) {
            console.warn("[drop] import failed: " + e)
        }
        return false
    }

    /** SDropZone.dropped(urls) 的落地处理：多文件全处理，结果合成一条 toast */
    function handleDropped(urls) {
        if (!page.dropActive || !urls || urls.length === 0) return
        var label = page.dropKindLabel
        if (!page.dropBackendReady) {
            if (page.toast) page.toast.show(qsTr("当前版本暂不支持导入%1").arg(label), 4200, "warning", true)
            return
        }
        if (page.dropVersionId.length === 0) {
            if (page.toast) page.toast.show(qsTr("请先在版本页选择一个实例，再拖入文件"), 4200, "warning", true)
            return
        }
        var okCount = 0
        var failCount = 0
        for (var i = 0; i < urls.length; ++i) {
            if (page.dropImportOne(page.dropLocalPath(urls[i]))) okCount++
            else failCount++
        }
        if (!page.toast) return
        if (okCount > 0 && failCount === 0)
            page.toast.show(qsTr("已导入 %1 个%2").arg(okCount).arg(label), -1, "info", true)
        else if (okCount > 0)
            page.toast.show(qsTr("已导入 %1 个%2，%3 个失败").arg(okCount).arg(label).arg(failCount),
                            4200, "warning", true)
        else
            page.toast.show(qsTr("导入失败：文件内容不是有效的%1").arg(label),
                            4200, "warning", true)
    }

    // 列数按「侧栏展开时的内容宽度」决定，而不是自身实时宽度。
    // 侧栏收起/展开属于整页切换：若按自身宽度算，1100 窗口下 3 列会在中途跳到 4 列，
    // 卡片瞬间从 278 宽缩到 206 宽（高度不变）——看起来就是"所有卡片一下变长"。
    // 用固定基准后，无论侧栏在动与否，列数恒定，只有卡片宽度平滑变化。
    readonly property int cols: {
        var winW = Window.window ? Window.window.width : (width + Theme.sideW)
        var ref = winW - Theme.sideW - 96         // 96 = DownloadPage 宽布局左右内边距之和（48+48）
        return ref >= 860 ? 4 : (ref >= 600 ? 3 : 2)
    }

    // ── 空态三态判据（D11）──
    //   loadingState：还在拉（busy 且还没有任何卡片）→ 骨架屏
    //   failedState ：本轮结束、没有卡片、后端报过失败（searchError 非空）→ 失败文案 + 具体原因 + 重试
    //   emptyState  ：本轮结束、没有卡片、后端没报失败 → 请求成功但 0 条，「没有找到匹配的资源」
    // 后端只在「没有任何源成功应答」时才发失败信号，所以这两个状态不会互相误判。
    readonly property bool loadingState: page.busy && listModel.count === 0
    readonly property bool failedState: listModel.count === 0 && !page.busy && page.searchError.length > 0
    readonly property bool emptyState: listModel.count === 0 && !page.busy && page.searchError.length === 0

    function sourceArg() { return page.source === 1 ? "modrinth" : (page.source === 2 ? "curseforge" : "") }

    // 加载器下拉选项：只从本轮实际返回的条目里取（不写死 fabric/forge/neoforge）
    //
    // 2026-12-01 修（下拉里出现逗号、单个字母、「Fabric,Forge,NeoFo...」整串这类垃圾项）：
    //  · 后端 loader 在 CurseForge 链路曾是 join 后的整串 → 整串被当成一个选项；
    //  · loadersList 在资源包/整合包池曾被后端 join 成字符串 → 这里按下标遍历
    //    等于逐字符取，逗号和大写首字母全成了选项。
    // 两种来源、两种类型都可能出现，所以统一做「拆逗号 → 去空白 → 转小写 →
    // 只认已知加载器 → 按小写去重」，显示名单独映射（否则 fabric/Fabric 会重复两次）。
    readonly property var loaderOptions: {
        var known = {
            "fabric": "Fabric", "forge": "Forge", "neoforge": "NeoForge",
            "quilt": "Quilt", "liteloader": "LiteLoader", "rift": "Rift",
            "iris": "Iris", "optifine": "OptiFine"
        }
        var set = {}
        function absorb(v) {
            if (v === undefined || v === null) return
            if (Array.isArray(v)) {
                for (var i = 0; i < v.length; ++i) absorb(v[i])
                return
            }
            var parts = String(v).split(",")
            for (var p = 0; p < parts.length; ++p) {
                var t = parts[p].trim().toLowerCase()
                if (t.length > 0 && known[t] !== undefined) set[t] = true
            }
        }
        for (var i = 0; i < page.pool.length; ++i) {
            var r = page.pool[i] || ({})
            absorb(r.loader)
            absorb(r.loadersList)
        }
        var keys = []
        for (var key in set) keys.push(key)
        keys.sort()
        var out = [{ label: qsTr("全部加载器"), value: "" }]
        for (var n = 0; n < keys.length; ++n)
            out.push({ label: known[keys[n]], value: keys[n] })
        return out
    }

    // 顶栏搜索框输入 → 防抖后再发请求（外部改 query 也走这里）
    onQueryChanged: queryTimer.restart()

    function refreshCurrent() {
        if (!page.b) return
        queryTimer.stop()
        page.b.invalidateResourceSearch(page.kind)
        page.doSearch(0)
    }

    function doSearch(pageNum) {
        if (!page.b) return
        page.pageNo = (pageNum === undefined) ? 0 : Math.max(0, pageNum)
        page.busy = true
        // 新一轮（含失败态下的「重试」）先清失败原因，否则重试后仍停在失败文案上
        page.searchError = ""
        // 必须清零：ticks 原来只在 running 由 false 变 true 时归零，而连续搜索/翻页时
        // busy 一直是 true，计数会跨搜索一路累加 —— 后面某次搜索一上来就撞上限、条立刻关掉。
        settleTimer.ticks = 0
        page.animatePoolMerge = false
        page.staggerBudget = Theme.staggerMax
        var q = page.query.trim()
        var off = page.pageNo * page.pageSize
        if (page.tabIndex === 1) {
            page.b.searchModsEx(q, page.loader, "", [], page.env, "", off, page.pageSize, page.sourceArg())
        } else if (page.tabIndex === 2) {
            page.b.searchShadersEx(q, [], [], [], [], off, page.pageSize, page.sourceArg())
        } else if (page.tabIndex === 3) {
            page.b.searchResourcepacks(q, "", off, [], page.sourceArg())
        } else if (page.tabIndex === 4) {
            page.b.searchModpacksEx(q, "", "", [], off, page.pageSize, page.sourceArg())
        } else if (page.tabIndex === 5) {
            page.b.searchDatapacksEx(q, "", [], page.dpSort, off, page.pageSize, page.sourceArg())
        }
        settleTimer.restart()
    }

    function resourceKey(r) {
        var source = r.source || "Modrinth"
        return JSON.stringify([source, r.slug ? "slug" : "title",
                               (r.slug || r.title || "").toLowerCase()])
    }

    // 结果到达：按池子切片，以来源和 slug 为身份增量更新网格。
    // 慢源保护定时器可能原样重发已显示的池，不能因此销毁卡片或重跑入场动画。
    function applyPool(items) {
        page.animatePoolMerge = page.staggerBudget === 0 && listModel.count > 0
        page.pool = items || []
        if (page.pool.length > 0) page.searchError = ""
        var start = page.pageNo * page.pageSize
        var end = Math.min(start + page.pageSize, page.pool.length)
        var keys = {}
        for (var n = start; n < end; ++n)
            keys[page.resourceKey(page.pool[n] || ({}))] = true
        for (var old = listModel.count - 1; old >= 0; --old) {
            if (!keys[listModel.get(old).resourceKey]) listModel.remove(old)
        }
        for (var i = start; i < end; ++i) {
            var r = page.pool[i] || ({})
            var key = page.resourceKey(r)
            var rowIndex = i - start
            var existing = rowIndex
            while (existing < listModel.count && listModel.get(existing).resourceKey !== key)
                ++existing
            var current = existing < listModel.count ? listModel.get(existing) : null
            // 已回填的本地图标随卡片保留；未命中缓存的图标仍允许再次请求。
            var iconRaw = r.icon || ""
            var iconUrl = current && current.iconRaw === iconRaw ? current.icon : ""
            if (!iconUrl && iconRaw) iconUrl = page.b ? page.b.resolveIconUrl(iconRaw) : iconRaw
            var row = {
                resourceKey: key,
                title: r.title || r.slug || "",
                zh: r.zh || "",
                desc: r.desc || "",
                icon: iconUrl,
                iconRaw: iconRaw,
                slug: r.slug || "",
                downloads: r.downloads || 0,
                source: r.source || "Modrinth",
                dateModified: r.dateModified || ""
            }
            if (!current) {
                listModel.insert(rowIndex, row)
                continue
            }
            if (existing !== rowIndex) listModel.move(existing, rowIndex, 1)
            current = listModel.get(rowIndex)
            for (var role in row) {
                if (current[role] !== row[role]) listModel.setProperty(rowIndex, role, row[role])
            }
        }
        // 只允许首批可见卡片使用错峰入场，晚到资源由 GridView 的过渡处理。
        if (page.staggerBudget > 0 && listModel.count > 0) {
            grid.forceLayout()
            page.staggerBudget = 0
        }
        // 验收钩子：--ui-detail-first 自动打开第一条（截图用，不影响正常交互）
        if (!page._autoOpened && listModel.count > 0
                && Qt.application.arguments.indexOf("--ui-detail-first") >= 0) {
            page._autoOpened = true
            var r0 = page.pool[page.pageNo * page.pageSize] || ({})
            page.openDetail(page.kind, {
                slug: r0.slug || "", title: r0.title || "", zh: r0.zh || "",
                desc: r0.desc || "", icon: r0.icon || "", downloads: r0.downloads || 0,
                source: r0.source || "Modrinth", dateModified: r0.dateModified || ""
            })
        }
    }

    function hasMore() {
        try {
            var st = page.b ? page.b.resourcePoolState(page.kind) : null
            if (st && st.hasMore !== undefined) return !!st.hasMore
        } catch (e) {}
        return page.pool.length > (page.pageNo + 1) * page.pageSize
    }

    onTabIndexChanged: {
        page.animatePoolMerge = false
        listModel.clear(); page.pool = []; page.pageNo = 0; page.query = ""; page.source = 0
        page.doSearch(0)
    }

    Component.onCompleted: page.doSearch(0)

    // 顶栏搜索防抖
    Timer {
        id: queryTimer
        interval: 450
        onTriggered: page.doSearch(0)
    }

    // 后端还在拉（progressive emit）：轮询 pending，归零才关条
    Timer {
        id: settleTimer
        interval: 300; repeat: true
        running: page.busy
        property int ticks: 0
        onTriggered: {
            ticks++
            var pending = 0
            try {
                var st = page.b ? page.b.resourcePoolState(page.kind) : null
                pending = st ? st.pending : 0
            } catch (e) {}
            // 关条的唯一依据是 pending 归零（后端确定没有在途请求了）。
            // 上限提到 100 tick（30s）纯粹是防后端彻底卡死的最后保险，必须**大于**
            // 后端自己的 25s 最终兜底，否则前端会先关条、后端稍后还发一次数据 —— 列表就「蹦」了。
            if (pending === 0 || ticks > 100) {
                // 每次搜索只打一行，用来回查「条是什么时候关的、当时还有没有在途请求」
                console.info("[settle] close ticks=" + ticks + " pool=" + page.pool.length
                             + " timeout=" + (ticks > 100))
                ticks = 0
                page.busy = false
                running = false
            }
        }
        onRunningChanged: if (running) ticks = 0
    }

    Connections {
        target: page.b
        enabled: page.b !== null
        function onModSearchResultsReady(results) { if (page.tabIndex === 1) page.applyPool(results) }
        function onShaderSearchResultsReady(results) { if (page.tabIndex === 2) page.applyPool(results) }
        function onResourcepackSearchCompleted(results, totalHits) { if (page.tabIndex === 3) page.applyPool(results) }
        function onModpackSearchResultsReady(results) { if (page.tabIndex === 4) page.applyPool(results) }
        function onDatapackSearchResultsReady(results) { if (page.tabIndex === 5) page.applyPool(results) }
        // D11：后端失败信号（网络 / HTTP / 双源均无有效数据）→ 失败态，不落到「没有结果」
        function onResourceSearchFailed(kind, error) {
            if (kind !== page.kind) return
            page.searchError = (error && error.length > 0) ? error : qsTr("搜索失败，请稍后重试")
        }
        // 司南异步下完图标 → 回填对应行（原始 URL 命中则换成本地路径）
        function onIconReady(url, localPath) {
            for (var i = 0; i < listModel.count; ++i) {
                if (listModel.get(i).iconRaw === url)
                    listModel.setProperty(i, "icon", localPath)
            }
        }
    }

    ListModel { id: listModel }

    ColumnLayout {
        anchors.fill: parent
        spacing: 12

        // ── 来源 + 重置 ──
        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            Repeater {
                model: [{ t: qsTr("全部来源"), v: 0 }, { t: "Modrinth", v: 1 }, { t: "CurseForge", v: 2 }]
                delegate: Rectangle {
                    Layout.preferredHeight: 28
                    implicitWidth: srcTxt.implicitWidth + 22
                    radius: 14
                    color: page.source === modelData.v ? Theme.accentSoft : "transparent"
                    border.width: 1
                    border.color: page.source === modelData.v ? Theme.line2 : Theme.line2
                    Text {
                        id: srcTxt
                        anchors.centerIn: parent
                        text: modelData.t
                        color: page.source === modelData.v ? Theme.fg : Theme.fg3
                        font.family: Theme.fontFamily
                        font.pixelSize: 11
                    }
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: { page.source = modelData.v; page.doSearch(0) }
                    }
                }
            }

            Item { Layout.fillWidth: true }

            // ── 筛选下拉：选项来自本轮实际返回的数据，不写死 ──
            LoaderDropdown {
                visible: page.loaderOptions.length > 1
                label: qsTr("加载器")
                placeholder: qsTr("全部加载器")
                current: page.loader
                options: page.loaderOptions
                onPicked: (v) => { page.loader = v; page.doSearch(0) }
            }

            LoaderDropdown {
                visible: page.tabIndex === 1
                label: qsTr("环境")
                placeholder: qsTr("全部环境")
                current: page.env
                options: [{ label: qsTr("全部环境"), value: "" }, { label: qsTr("客户端"), value: "client" }, { label: qsTr("服务端"), value: "server" }]
                onPicked: (v) => { page.env = v; page.doSearch(0) }
            }

            LoaderDropdown {
                visible: page.tabIndex === 5
                label: qsTr("排序")
                placeholder: qsTr("下载量")
                current: page.dpSort
                options: [{ label: qsTr("下载量"), value: "" }, { label: qsTr("最近更新"), value: "updated" }, { label: qsTr("名称"), value: "name" }]
                onPicked: (v) => { page.dpSort = v; page.doSearch(0) }
            }

            Rectangle {
                Layout.preferredHeight: 28
                implicitWidth: resetTxt.implicitWidth + 22
                radius: 14
                color: resetHover.containsMouse ? Theme.bgCard : "transparent"
                border.width: 1
                border.color: Theme.line2
                Text {
                    id: resetTxt
                    anchors.centerIn: parent
                    text: qsTr("重置")
                    color: Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                }
                MouseArea {
                    id: resetHover
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: { page.query = ""; page.source = 0; page.loader = ""; page.env = ""; page.dpSort = ""; page.doSearch(0) }
                }
            }
        }

        // ── 网格（宿主：承载网格本体 + 骨架屏 + 上下渐隐）──
        // 三者必须叠在同一个 fillHeight 槽位里：如果各自作为 ColumnLayout 的 fillHeight 子项，
        // 可用高度会被平分，网格和骨架屏各拿一半（历史上就是这种"半屏"bug）。
        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            GridView {
            id: grid
            anchors.fill: parent
            clip: true
            model: listModel
            readonly property int gap: 10
            // GridView 按 cellWidth 决定换行，所以 cellWidth 必须 ≤ width/cols（否则第 3 张会被挤到下一行）。
            // 但 delegate 一律按 cellWidth-gap 算宽，最后又会空出「一个 gap + 取整余数」——
            // 就是用户看到的「三列没铺满、右边留一条」。折中：非最后一列扣 gap，最后一列吃满 cellWidth。
            cellWidth: Math.floor(width / page.cols)
            cellHeight: 156

            // 只有渐进合并产生真实的列表变动时才触发这些过渡。
            // 首批卡片继续由 delegate 自身错峰入场，重复结果不会触发 GridView transition。
            add: Transition {
                enabled: page.animatePoolMerge
                NumberAnimation { property: "mergeOpacity"; from: 0; to: 1; duration: Theme.durSlow; easing.type: Theme.easeEnter }
                NumberAnimation { property: "mergeOffset"; from: 8; to: 0; duration: Theme.durSlow; easing.type: Theme.easeEnter }
            }
            move: Transition {
                enabled: page.animatePoolMerge
                NumberAnimation { properties: "x,y"; duration: Theme.durSlow; easing.type: Theme.easeStandard }
            }
            displaced: Transition {
                enabled: page.animatePoolMerge
                NumberAnimation { properties: "x,y"; duration: Theme.durSlow; easing.type: Theme.easeStandard }
            }
            delegate: Item {
                id: cell
                readonly property bool lastCol: (index % page.cols) === (page.cols - 1)
                width: grid.cellWidth - (lastCol ? 0 : grid.gap)
                height: grid.cellHeight - grid.gap

                // 入场：从下方 14px + 0 透明浮上来，按格子序号错峰
                property bool shown: false
                property bool animateEntrance: false
                property real mergeOpacity: 1
                property real mergeOffset: 0
                property real entranceOpacity: cell.shown ? 1 : 0
                property real entranceOffset: cell.shown ? 0 : 14
                opacity: cell.entranceOpacity * cell.mergeOpacity
                enabled: !cellExit.running
                Behavior on entranceOpacity {
                    enabled: cell.animateEntrance
                    NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter }
                }
                Behavior on entranceOffset {
                    enabled: cell.animateEntrance
                    NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter }
                }
                transform: Translate { y: cell.entranceOffset + cell.mergeOffset }
                // 同一批合并会同时删除、插入和移动；保留离场 delegate 到淡出结束。
                GridView.onRemove: if (page.animatePoolMerge) cellExit.start()
                SequentialAnimation {
                    id: cellExit
                    PropertyAction { target: cell; property: "GridView.delayRemove"; value: true }
                    NumberAnimation { target: cell; property: "mergeOpacity"; to: 0; duration: Theme.durBase; easing.type: Theme.easeExit }
                    PropertyAction { target: cell; property: "GridView.delayRemove"; value: false }
                }
                Timer {
                    id: cellDelay
                    onTriggered: cell.shown = true
                }
                Component.onCompleted: {
                    if (page.staggerBudget > 0) {
                        page.staggerBudget--
                        cell.animateEntrance = true
                        cellDelay.interval = Math.min(index, Theme.staggerMax) * Theme.staggerStep
                        cellDelay.start()
                    } else {
                        cell.shown = true
                    }
                }

                ResourceTile {
                    anchors.fill: parent
                    title: model.title
                    zh: model.zh
                    description: model.desc
                    iconUrl: model.icon
                    slug: model.slug
                    downloads: model.downloads
                    source: model.source
                    dateModified: model.dateModified
                    shimmerPhase: page.shinePhase
                    onClicked: page.openDetail(page.kind, {
                        slug: model.slug, title: model.title, zh: model.zh,
                        desc: model.desc, icon: model.icon, iconRaw: model.iconRaw, downloads: model.downloads,
                        source: model.source, dateModified: model.dateModified
                    })
                }
            }
            }   // GridView

        // ── 骨架屏：首次加载时用"形状"占位，而不是一片空白 ──
        // 只在列表还空的时候出现，已有内容时用顶部进度条表示在拉数据（不闪掉已有卡片）。
        Grid {
            id: skeleton
            readonly property bool on: page.loadingState
            visible: on
            anchors.fill: parent
            anchors.leftMargin: 0
            columns: page.cols
            columnSpacing: 10
            rowSpacing: 10
            Repeater {
                model: page.cols * 3
                delegate: Rectangle {
                    width: (skeleton.width - (page.cols - 1) * 10) / page.cols
                    height: 146
                    radius: Theme.rMd
                    color: Theme.bgCard2
                    border.width: 1
                    border.color: Theme.line
                    clip: true

                    // 图标块
                    Rectangle {
                        x: 12; y: 12
                        width: 40; height: 40; radius: Theme.rSm
                        color: Theme.bgCard
                    }
                    // 标题 / 副标题 / 简介两行
                    Column {
                        x: 62; y: 14
                        spacing: 8
                        Rectangle { width: Math.min(120, parent.parent.width - 90); height: 12; radius: 6; color: Theme.bgCard }
                        Rectangle { width: Math.min(76, parent.parent.width - 120); height: 9; radius: 5; color: Theme.bgCard2 }
                    }
                    Column {
                        x: 12; y: 66
                        spacing: 7
                        Rectangle { width: parent.parent.width - 24; height: 9; radius: 5; color: Theme.bgCard2 }
                        Rectangle { width: (parent.parent.width - 24) * 0.72; height: 9; radius: 5; color: Theme.bgCard2 }
                    }
                    Column {
                        x: 12; y: 116
                        spacing: 6
                        Rectangle { width: 54; height: 8; radius: 4; color: Theme.bgCard2 }
                    }
                    // 扫光（统一相位，不各自跑动画）
                    SShimmer {
                        anchors.fill: parent
                        phase: page.shinePhase
                        bandWidth: 140
                        strength: 0.05
                    }
                }
            }
        }

            // ── 上下渐隐：网格贴边滚动时内容不是被硬切断，而是淡进背景 ──
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                height: 18
                gradient: Gradient {
                    GradientStop { position: 0.0; color: Theme.bg }
                    GradientStop { position: 1.0; color: "transparent" }
                }
            }
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 22
                gradient: Gradient {
                    GradientStop { position: 0.0; color: "transparent" }
                    GradientStop { position: 1.0; color: Theme.bg }
                }
            }
        }   // 网格宿主

        // ── 空态：请求失败 / 真的没有结果（加载中走上面的骨架屏）──
        // 三态判据见文件里的 loadingState / failedState / emptyState。
        // 失败态必须给出**具体原因**（断网 / HTTP 5xx / 镜像与官方均无有效数据）——
        // 笼统写「没有找到匹配的资源」会把断网的用户引导去改搜索词，那是这一条真正要修的病。
        Column {
            Layout.alignment: Qt.AlignHCenter
            spacing: 10
            visible: page.failedState || page.emptyState

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: page.failedState ? qsTr("搜索失败") : qsTr("没有找到匹配的资源")
                color: page.failedState ? Theme.fg2 : Theme.fg3
                font.family: Theme.fontFamily
                font.pixelSize: page.failedState ? 13 : 12
            }
            // 失败原因：后端按「源 + 失败类别」拼好（Modrinth：网络连接失败（…）/
            // CurseForge：服务暂时不可用（HTTP 502）/ 镜像与官方均未返回有效数据）
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                visible: page.failedState
                width: Math.min(page.width - 140, 520)
                text: page.searchError
                color: Theme.fg3
                font.family: Theme.fontFamily
                font.pixelSize: 11
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
            }
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: Math.max(96, retryLabel.implicitWidth + 28); height: 30
                radius: Theme.rSm
                color: retryHover.containsMouse ? Theme.bgCard : "transparent"
                border.width: 1
                border.color: Theme.line2
                Text {
                    id: retryLabel
                    anchors.centerIn: parent
                    // 失败 → 重试（复用 page.pageNo / query / source 等现有参数）；
                    // 没有结果 → 重新加载（可能是后端临时只回了一部分）
                    text: page.failedState ? qsTr("重试") : qsTr("重新加载")
                    color: Theme.fg2
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                }
                MouseArea {
                    id: retryHover
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: page.doSearch(page.pageNo)
                }
            }
        }

        // ── 分页 ──
        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: 32
            // 分页按钮间距 8：英文按钮更宽，靠 Layout 默认间距会挤在一起。
            spacing: 8
            visible: listModel.count > 0
            Item { Layout.fillWidth: true }
            Text {
                text: (page.pageNo + 1) + " / " + Math.max(1, Math.ceil(page.pool.length / page.pageSize))
                color: Theme.fg3
                font.family: Theme.fontFamily
                font.pixelSize: 11
            }
            // 按钮宽度必须随文案自适应：写死 64 时英文「Previous page」比 64 宽，
            // Text 居中后会溢出矩形、压到左侧页码。按 implicitWidth + 24 取大，并保留 64 作为最小宽。
            Rectangle {
                Layout.preferredWidth: Math.max(64, prevLabel.implicitWidth + 24)
                Layout.preferredHeight: 28
                radius: Theme.rSm
                color: prevHover.containsMouse ? Theme.bgCard : "transparent"
                border.width: 1; border.color: Theme.line2
                Text {
                    id: prevLabel
                    anchors.centerIn: parent
                    text: qsTr("上一页")
                    color: page.pageNo > 0 ? Theme.fg2 : Theme.fg3
                    font.family: Theme.fontFamily; font.pixelSize: 11
                }
                MouseArea {
                    id: prevHover; anchors.fill: parent; hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: if (page.pageNo > 0) page.doSearch(page.pageNo - 1)
                }
            }
            Rectangle {
                Layout.preferredWidth: Math.max(64, nextLabel.implicitWidth + 24)
                Layout.preferredHeight: 28
                radius: Theme.rSm
                color: nextHover.containsMouse ? Theme.bgCard : "transparent"
                border.width: 1; border.color: Theme.line2
                Text {
                    id: nextLabel
                    anchors.centerIn: parent
                    text: qsTr("下一页")
                    color: page.hasMore() ? Theme.fg2 : Theme.fg3
                    font.family: Theme.fontFamily; font.pixelSize: 11
                }
                MouseArea {
                    id: nextHover; anchors.fill: parent; hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: if (page.hasMore()) page.doSearch(page.pageNo + 1)
                }
            }
        }
    }

    // 拖入由 StageShell 的全局投放区统一接管。
    // 本页保留 dropActive / dropAccept / handleDropped 这套判断，是为了让
    // "当前分类是什么、目标目录是哪、允许哪些扩展名"这套产品逻辑仍然集中在一处；
    // 全局入口判定类型后会复用同样的后端导入接口。

    // 下拉筛选：触发器 + 挂在触发器上的弹层（不会盖住自己）
    component LoaderDropdown: Rectangle {
        id: dd
        property string label: ""
        property string placeholder: ""
        property string current: ""
        property var options: []
        // 期望的展开状态（由触发器 toggle，由 popup 的 onOpened/onClosed 校正）。
        // 不直接读 ddPop.opened 判断：press 阶段 closePolicy 可能已把它置 false。
        property bool menuWanted: false
        signal picked(string value)




        readonly property string shown: {
            for (var i = 0; i < options.length; ++i)
                if (options[i].value === current) return options[i].label
            return placeholder
        }

        implicitHeight: 28
        implicitWidth: ddTxt.implicitWidth + 30
        radius: 14
        color: ddHover.containsMouse || ddPop.visible ? Theme.bgCard : "transparent"
        border.width: 1
        border.color: current.length > 0 ? Theme.line2 : Theme.line2

        Text {
            id: ddTxt
            anchors.left: parent.left; anchors.leftMargin: 11
            anchors.verticalCenter: parent.verticalCenter
            text: dd.shown
            color: dd.current.length > 0 ? Theme.fg : Theme.fg3
            font.family: Theme.fontFamily
            font.pixelSize: 11
        }
        SIcon {
            id: ddChevron
            anchors.right: parent.right; anchors.rightMargin: 9
            anchors.verticalCenter: parent.verticalCenter
            name: "chevron-down"; size: 10; color: Theme.fg3
            // 展开时箭头翻转。
            // 用 menuWanted 而不是 ddPop.opened：opened 要等弹层真正显示后才为真，
            // 而那时进场动画已经播了一半 —— 用户看到的是「弹层先出来、箭头才翻」，
            // 反直觉。menuWanted 在点击那一刻就变了，箭头与动作同步。
            rotation: dd.menuWanted ? 180 : 0
            Behavior on rotation { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeStandard } }
        }
        MouseArea {
            id: ddHover
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            // ── 收不起来的老病根（2026-12-01 二次修）──
            // 前一次用的是「onPressed 记录 wasOpen，onClicked 按它 toggle」，
            // 但那依赖「onPressed 一定早于 Popup 的 closePolicy 处理 press」——
            // 实测这个顺序不保证：popup 可能先被 CloseOnPressOutside 关掉，
            // wasOpen 记成 false，onClicked 于是又 open，表现仍是「点几次都收不起来」。
            //
            // 现在改成不依赖任何事件顺序：
            //   · 自己维护 dd.menuWanted 作为「我想要的状态」；
            //   · closePolicy 换成 CloseOnPressOutsideParent —— 点击触发器（parent）不触发自动关闭，
            //     于是这次点击只由下面的 onClicked 决定开关；
            //   · onOpened/onClosed 同步外部引起的状态变化（点别处、Esc、选中选项）。
            onClicked: {
                if (dd.menuWanted || ddPop.opened) {
                    dd.menuWanted = false
                    ddPop.close()
                } else {
                    dd.menuWanted = true
                    ddPop.open()
                }
            }
        }

        Popup {
            id: ddPop
            parent: dd
            x: 0
            y: dd.height + 6
            width: Math.max(dd.width, 150)
            height: Math.min(260, dd.options.length * 32)
            // padding 归零：这是「高亮看起来和弹层完全独立」的真正原因 ——
            // 之前 padding:4 让高亮四周始终有 4px 缝，无论怎么调圆角都像「框里套了一个块」。
            // 归零后高亮直接通栏到外框内侧，首/末项的角与外框圆角对齐，视觉上才是同一个面。
            // delegate 自己的左内边距（14）负责文字不贴边，不靠 popup 的 padding。
            padding: 0
            // 用 Item 型：下拉本来就在窗口内部，不需要超出窗口的独立顶层窗口。
            // 独立窗口在最小化时打不开、也无法被 grabWindow() 截到 —— 顺带让这个问题可验收。
            popupType: Popup.Item
            // 用 OutsideParent 而不是 Outside：parent 是触发器 dd，
            // 点击触发器本身**不算** outside，这样这次点击只由 onClicked 处理，
            // 不会被 closePolicy 抢先关掉再重开（那正是「点几次都收不起来」的根因）。
            closePolicy: Popup.CloseOnPressOutsideParent | Popup.CloseOnEscape
            onOpened: dd.menuWanted = true
            onClosed: dd.menuWanted = false
            // 打开/收起做过渡（原来硬切出现，没有任何动画）。
            // 与 SSelect、版本页 gamePopup 同一套节奏：进入用 durFast + easeEnter（快起慢收），
            // 位移从紧贴触发器下方开始，淡入同时落下 6px；收起只淡出，不做位移（收得快才利落）。
            enter: Transition {
                ParallelAnimation {
                    // 只动 contentItem，不动 ddPop 自身：popup 的 y 是声明式绑定
                    // （y: dd.height + 6），NumberAnimation 直接写它会永久打断绑定，
                    // 之后窗口尺寸/布局变化时弹层位置就不再跟随。
                    NumberAnimation { target: ddPop.contentItem; property: "opacity"; from: 0; to: 1; duration: Theme.durFast; easing.type: Theme.easeEnter }
                    NumberAnimation { target: ddPop.contentItem; property: "y"; from: -6; to: 0; duration: Theme.durBase; easing.type: Theme.easeEnter }
                }
            }
            exit: Transition {
                NumberAnimation { target: ddPop.contentItem; property: "opacity"; from: 1; to: 0; duration: Theme.durFast; easing.type: Theme.easeExit }
            }
            // ── 给弹层加投影（2026-12-01）──
            // 像素实测：弹层背景 Theme.bgCard2 = #0b0d12，页面背景 Theme.bg = #08090d，
            // 只差 3 个色阶 —— 弹层等于没有底色，肉眼看不到它的"框"。
            // 于是唯一有对比度的就是那块高亮，看起来就像「一个色块浮在页面上、
            // 跟底下没有关系」。这正是用户说的「高亮和框完全独立」的真正原因，
            // 与高亮的圆角/宽度无关（那两处改了半天没有效果就是因为打错了靶）。
            // 用阴影把弹层从页面里"抬起来"，框就成立了，高亮自然成为框内的一行。
            background: Item {
                Rectangle {
                    id: ddPanel
                    anchors.fill: parent
                    radius: Theme.rSm
                    // 面板色用既有的 bgRaised（比页面亮一档，语义就是"抬起的面板"），
                    // 不再自造偏亮的颜色 —— 之前试过 #191f2a，与整体暗色调脱节、发灰难看。
                    // 暗色界面区分层次靠「边框 + 阴影」，不是靠把面板刷亮。
                    color: Theme.bgRaised
                    border.width: 1
                    border.color: Theme.line3
                    layer.enabled: true
                    layer.effect: MultiEffect {
                        shadowEnabled: true
                        shadowColor: "#000000"
                        shadowBlur: 0.55
                        shadowVerticalOffset: 7
                        shadowOpacity: 0.6
                    }
                }
            }
            contentItem: ListView {
                clip: true
                model: dd.options
                delegate: Rectangle {
                    // ── 高亮与弹层要"长在一起"（2026-12-01 用户反馈：「高亮和底部的框
                    // 看起来完全独立，没有任何配合」）──
                    // 以前是「通栏内再缩 4px 的小方块 + 固定圆角 4」，而弹层外框是圆角 8：
                    // 两者圆角不一致、四周还有缝，视觉上就是一块贴纸浮在框里。
                    // 现在：高亮通栏（与 ListView 视口同宽，不留左右缝），
                    // 首项/末项的角跟随外框圆角，中间项只保留很小的内圆角 ——
                    // 于是整列高亮是弹层的一部分轮廓，而不是独立的方块。
                    // 通栏到边（popup padding 已归零，视口宽度就是弹层内宽）
                    width: ListView.view ? ListView.view.width : ddPop.width
                    x: 0
                    height: 32
                    // 首/末项圆角 = 外框圆角（Theme.rSm=8），与外框同心同值：
                    // 这样第一项的高亮上边缘与弹层上圆角完全重合，看不出第二层轮廓。
                    // 中间项不设圆角（0），整列看起来是一个连通的色带。
                    readonly property bool _isFirst: index === 0
                    readonly property bool _isLast: ListView.view && index === ListView.view.count - 1
                    radius: 0
                    topLeftRadius: _isFirst ? Theme.rSm : 0
                    topRightRadius: _isFirst ? Theme.rSm : 0
                    bottomLeftRadius: _isLast ? Theme.rSm : 0
                    bottomRightRadius: _isLast ? Theme.rSm : 0
                    // 选中与悬停必须分色，否则鼠标扫过时看不出「哪个是当前值、哪个只是划过」：
                    // 选中 = accentSoft（实心）；悬停 = 更淡的一层。
                    color: (dd.current === modelData.value)
                           ? Theme.accentSoft
                           : (optHover.containsMouse ? Theme.bgHover : "transparent")
                    // hover 硬切也是这次要修的：鼠标扫过时颜色要有过渡，不能瞬间跳
                    Behavior on color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                    Text {
                        // 左边距 14 = 原来 10 + padding 4，padding 归零后保持同样的视觉缩进
                        anchors.left: parent.left; anchors.leftMargin: 14
                        anchors.right: parent.right; anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        text: modelData.label
                        color: dd.current === modelData.value ? Theme.fg : Theme.fg2
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                        elide: Text.ElideRight
                    }
                    MouseArea {
                        id: optHover
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: { dd.picked(modelData.value); ddPop.close() }
                    }
                }
            }
        }


    }
}
