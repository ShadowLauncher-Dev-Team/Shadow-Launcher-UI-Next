// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
import QtQuick.Window
import QtQuick.Layouts
import ShadowLauncher.Next

// 下载页：MC 版本列表（正式/快照/远古/愚人节）+ 安装配置，另含资源库五类与 Java 的 tab。
// 结构：
//   · 顶部横向 tab pills（不是侧边导航）
//   · 带计数的筛选 pills + 最新正式版高亮卡 + 版本卡列表
//   · 点卡 → 安装配置：返回栏 + MC 版本卡（名称输入/冲突提示）+ 每个加载器一张可展开卡 + 底部固定操作栏
//   · 进度视图已拆到独立页 ui/pages/ProgressPage.qml，本页只负责列表与配置
// 边距：宽布局左右 48 / 顶栏 64；小窗 32、28 / 顶栏 56（窄窗 = 窗口宽 < 900）
Item {
    id: page
    property var toast: null
    readonly property var b: (typeof backend !== "undefined") ? backend : null
    // 2026-11-25：删掉 narrow（width<900 的窄布局开关）。无边框窗口用户拖不动边界、程序也不提供改尺寸入口，
    // 它唯一存在的理由是为旧的 800×550"最小尺寸"让路，留着只会制造「窄屏破版」这类假缺陷。
    // tab 横向内边距：英文标签比中文长（Packs / Modpacks / Data 加起来多出 ~50px），
    // 13 个字符量级的差异靠"缩搜索框"补不完，英文态同时把 tab 内边距收到 10
    readonly property int tabPad: 14
    // 宽布局左右各 48：1100 窗口下内容区能到 796，三列卡片才不至于挤成一团
    readonly property int padH: 48
    readonly property int padR: 48
    readonly property int topH: 64
    signal close()
    /// 资源库点了卡片：交给外壳打开详情页
    signal openResourceDetail(string kind, var item)
    /// 资源库是否有在途请求（外壳顶部加载条聚合用）
    // 必须带 visible：resourceView 是常驻对象、靠 tabIndex 复用（Mod/光影/资源包/整合包/数据包同一页），
    // 切到 MC 版本页时它只是隐藏，Mod 的扫描还在跑，busy 仍为 true —— 少了这个判断就会出现
    // 「进 Mod 又迅速切到版本页，顶部光条还在转」。
    readonly property bool resourceBusy: (resourceView && resourceView.visible) ? resourceView.busy : false
    // 安装已启动：交给外壳切到独立的「下载进度」页（本页不再持有进度视图）
    signal openProgress()

    readonly property var releaseV: b ? b.releaseVersions : []
    readonly property var snapshotV: b ? b.snapshotVersions : []
    readonly property var oldV: b ? b.oldVersions : []
    readonly property var aprilV: b ? b.aprilFoolVersions : []
    readonly property var installedV: b ? b.installedVersions : []

    property int tab: 0
    // 分段控件几何表（key → {x,w}）。delegate 上报比 itemAt 可靠：首帧就能拿到。
    property var segGeom: ({})
    function reportSegGeom(key, item) {
        var m = {}
        for (var k in page.segGeom) m[k] = page.segGeom[k]
        m[key] = { x: item.x, w: item.width }
        page.segGeom = m
    }
    // 列表入场序号：每次页面显示时 +1，让所有已存在的行重播一次入场
    property var tabGeom: ({})
    function reportTabGeom(idx, item) {
        var m = {}
        for (var k in page.tabGeom) m[k] = page.tabGeom[k]
        m[idx] = { x: item.x, w: item.width }
        page.tabGeom = m
    }
    property int mode: 0        // 0 列表 1 配置
    property int filter: 0      // 0 正式版 1 快照版 2 远古版 3 愚人节版
    // 切换类型时走一次「淡出 → 换数据 → 淡入」；点当前项不重播。
    // swapTimer.running 也要看：从 A 切到 B 再切回 A 时，filterShown 可能还是 A，
    // 但那次切换的淡出已经发生，必须把列表重新淡入回来，否则一直停在半透明。
    onFilterChanged: {
        if (page.filter === page.filterShown && !swapTimer.running) return
        listFadeOut.restart()
        swapTimer.restart()
    }
    property string search: ""
    property string picked: ""
    property string instName: ""
    property bool nameConflict: false
    // 安装名自动生成：用户没手动改过时，跟随「MC 版本 + 加载器」自动变化
    property bool nameEdited: false
    // 程序回写 TextInput 时置真，避免把"自动改名"误判成"用户手动编辑"
    property bool syncingName: false
    // 自动改名序号：只有"程序改写安装名"（选加载器 / 选 Fabric API）才让输入框脉冲，
    // 用户自己打字时不闪（否则每敲一个字边框都在跳，很吵）。
    property int autoNameTick: 0
    property string activeLoader: ""
    property string selectedVersion: ""
    property string fabricApiVersion: ""
    property string fabricApiUrl: ""
    property string fabricApiFile: ""

    // 加载器版本（信号回填）
    property var forgeList: []
    property var neoforgeList: []
    property var fabricList: []
    property var fabricApiList: []
    property var optifineList: []
    property string expandedLoader: ""

    // 2026-11-25：删掉「按语言收缩标签」的 compactTabs 分支。它拿 qsTr("%1 万") 里的「万」字当语言探针，
    // 港台译文写作「萬」就整排变成「資源包（短）」（审计实测的真实缺陷）；而且窗口本来就不支持调整尺寸，
    // 不存在"7 个 tab 挤不下"的场景。标签一律用完整形式。
    readonly property var tabs: [
        qsTr("MC 版本"),
        "Mod",
        qsTr("光影"),
        qsTr("资源包"),
        qsTr("整合包"),
        qsTr("数据包"),
        "Java"
    ]

    // 资源库搜索防抖：不用每敲一个字就发一次请求
    Timer {
        id: resourceTimer
        interval: 450
        onTriggered: if (resourceView) resourceView.doSearch(0)
    }
    readonly property var filters: [
        { key: 0, label: qsTr("正式版") },
        { key: 1, label: qsTr("快照版") },
        { key: 2, label: qsTr("远古版") },
        { key: 3, label: qsTr("愚人节版") }
    ]

    function countFor(k) {
        if (k === 0) return releaseV.length
        if (k === 1) return snapshotV.length
        if (k === 2) return oldV.length
        return aprilV.length
    }

    function listFor(k) {
        if (k === 0) return releaseV
        if (k === 1) return snapshotV
        if (k === 2) return oldV
        return aprilV
    }

    function isInstalled(id) { return installedV.indexOf(id) >= 0 }

    function visibleList(k) {
        var src = listFor(k === undefined ? page.filter : k)
        if (page.search.trim().length === 0) return src
        var q = page.search.trim().toLowerCase()
        var out = []
        for (var i = 0; i < src.length; ++i)
            if (src[i].toLowerCase().indexOf(q) >= 0) out.push(src[i])
        return out
    }
    // 列表实际渲染的版本类型。刻意与 page.filter 分开：切换时先让旧列表淡出，
    // 动画走到中点再换数据 —— 直接换 model 是「硬载入」，一帧内内容全变，看不出发生了什么。
    property int filterShown: 0
    readonly property var rows: visibleList(page.filterShown)

    // 这两个是「列表行上那枚类型标签」，必须跟正在渲染的那批数据（filterShown）走，
    // 不能跟点击意图（filter）走 —— 否则淡出那 120ms 里会出现
    // 「26.3 正式版」配着橙色「快照」标签的错位画面。
    function typeLabel() {
        if (page.filterShown === 1) return qsTr("快照")
        if (page.filterShown === 2) return qsTr("旧版")
        if (page.filterShown === 3) return qsTr("愚人节")
        return qsTr("正式版")
    }

    function typeColor() {
        if (page.filterShown === 1) return Theme.warn
        if (page.filterShown === 2) return Theme.fg2
        if (page.filterShown === 3) return Theme.warn
        return Theme.ok
    }

    // Sidebar 再次点"下载"时回到列表（已在本页时）
    function resetToList() { page.mode = 0; page.search = "" }

    function refreshCurrent() {
        if (!page.b) return
        resourceTimer.stop()
        if (page.tab === 0) {
            page.refreshPending = true
            refreshTimer.restart()
            page.b.refreshVersionList()
        } else if (page.tab === 6) {
            javaView.refreshCurrent()
        } else if (page.tab >= 1 && page.tab <= 5) {
            resourceView.refreshCurrent()
        }
    }

    // 版本发布日期（后端 versionList 已带 date，缺省为空不显示）
    function dateOf(id) { return page.dateMap[id] || "" }

    // QML 里 QVariantList 是"序列包装"：逐项访问 vl[i] 会每次回调 C++ getter，
    // 907 个版本就是 907 次 × 重建 907 条 → O(n²) ≈ 7 s 卡死。
    // 后端已提供一次性构造的 id→date 表（QVariantMap，转 JS 对象一次完成）。
    readonly property var dateMap: (b ? b.versionDateMap : ({}))

    function pickVersion(vid) {
        page.picked = vid
        page.nameEdited = false
        page.activeLoader = ""
        page.selectedVersion = ""
        page.clearFabricApi()
        page.expandedLoader = ""
        page.applyName(vid)      // 自动名 = MC 版本（还没选加载器）
        page.loaderQuery(vid)
        page.mode = 1
    }

    function loaderQuery(mc) {
        if (!b) return
        page.forgeList = []; page.neoforgeList = []; page.fabricList = []
        page.fabricApiList = []; page.optifineList = []
        b.queryForgeVersions(mc)
        b.queryNeoForgeVersions(mc)
        b.queryFabricVersions(mc)
        b.queryFabricApiVersions(mc)
        b.queryOptifineVersions(mc)
    }

    function checkName(v) {
        var name = (v === undefined || v === null) ? "" : String(v).trim()
        page.nameConflict = name.length > 0 && page.isInstalled(name)
    }

    // ── 安装名自动生成 ──
    // 加载器后缀沿用后端命名约定：OptiFine 的 installName 必须含 "OptiFine_<版本>"，
    // mod_loader_installer 会从 installName 反解加载器版本。
    // 后缀按加载器拼：<mc>-forge-<ver> / <mc>-neoforge-<ver> / <mc>-fabric-<ver>[-fabric-api-<apiVer>] / <mc>-OptiFine_<ver>
    // 只拼加载器 key（"26.2-fabric"）会丢加载器版本、也不带 Fabric API，选 API 时名字就不动。
    function loaderSuffix() {
        var parts = []
        if (page.activeLoader === "forge" && page.selectedVersion.length > 0) {
            parts.push("forge-" + page.selectedVersion)
        } else if (page.activeLoader === "neoforge" && page.selectedVersion.length > 0) {
            parts.push("neoforge-" + page.selectedVersion)
        } else if (page.activeLoader === "fabric") {
            if (page.selectedVersion.length > 0) parts.push("fabric-" + page.selectedVersion)
            if (page.fabricApiVersion.length > 0) parts.push("fabric-api-" + page.fabricApiVersion)
        } else if (page.activeLoader === "optifine") {
            parts.push("OptiFine_" + (page.selectedVersion.length > 0 ? page.selectedVersion : "latest"))
        } else if (page.activeLoader.length > 0) {
            parts.push(page.activeLoader)
        }
        return parts.join("-")
    }

    function autoName() {
        if (page.picked.length === 0) return ""
        var suffix = page.loaderSuffix()
        return suffix.length > 0 ? (page.picked + "-" + suffix) : page.picked
    }

    // 同时写属性与输入框：TextInput.text 一旦被用户编辑过，绑定就断了，
    // 只改 instName 不会回显，所以这里显式双写。
    function applyName(n) {
        if (page.instName !== n) {
            page.instName = n
            page.autoNameTick++
        }
        if (nameInput.text !== n) {
            page.syncingName = true
            nameInput.text = n
            page.syncingName = false
        }
        page.checkName(n)
    }

    function refreshName() {
        if (page.nameEdited) return
        page.applyName(page.autoName())
    }

    // ── 加载器选择（可取消）──
    // Fabric API 只在 Fabric 被选中时成立；离开 Fabric / 取消 Fabric 时一并清掉，
    // 否则卡片会靠 "fabricApiVersion.length > 0" 继续挂着。
    function clearFabricApi() {
        if (page.fabricApiVersion.length === 0) return
        page.fabricApiVersion = ""
        page.fabricApiUrl = ""
        page.fabricApiFile = ""
        page.refreshName()
    }

    function deselectLoader() {
        if (page.activeLoader === "fabric") page.clearFabricApi()
        page.activeLoader = ""
        page.selectedVersion = ""
        page.refreshName()
    }

    // 再点一次已选中的版本 = 取消选中（返回 false 表示这次是取消）
    function selectLoader(key, ver) {
        if (page.activeLoader === key && page.selectedVersion === ver) {
            page.deselectLoader()
            return false
        }
        page.activeLoader = key
        page.selectedVersion = ver
        if (key !== "fabric") page.clearFabricApi()
        page.refreshName()
        return true
    }

    // ── 加载器互斥（原 UI 语义）──
    // 后端与卡片传的是内部 key（forge/neoforge/fabric/optifine），
    // 提示文案里必须换成给人看的品牌写法，否则译文会变成「与 forge 不兼容」
    function loaderName(key) {
        if (key === "forge") return "Forge"
        if (key === "neoforge") return "NeoForge"
        if (key === "fabric") return "Fabric"
        if (key === "optifine") return "OptiFine"
        return key
    }

    function loaderDisabled(key) {
        if (page.activeLoader.length === 0) return ""
        if (key === page.activeLoader) return ""
        if (key === "fabric_api") return page.activeLoader === "fabric" ? "" : qsTr("仅 Fabric 可用")
        if (key === "optifine")
            return (page.activeLoader === "fabric" || page.activeLoader === "neoforge")
                   ? qsTr("与 %1 不兼容").arg(page.loaderName(page.activeLoader)) : ""
        if (page.activeLoader === "optifine" && key !== "fabric_api")
            return qsTr("与 OptiFine 不兼容")
        return qsTr("已选 %1").arg(page.loaderName(page.activeLoader))
    }

    function typeText(t) {
        if (t === "version" || t === "vanilla") return qsTr("原版")
        if (t === "merged") return qsTr("整合安装")
        return t
    }

    function canInstall() {
        if (page.nameConflict) return false
        if (page.activeLoader.length === 0) return true
        return page.selectedVersion.length > 0
    }

    function startInstall() {
        if (!b) return
        // 名称被清空时用自动名兜底（带加载器后缀），不再退回裸 MC 版本号
        var fallback = page.autoName().length > 0 ? page.autoName() : page.picked
        var name = page.instName.trim().length > 0 ? page.instName.trim() : fallback
        if (page.activeLoader === "forge" || page.activeLoader === "neoforge"
                || page.activeLoader === "fabric") {
            b.installModLoader(page.picked, page.activeLoader, page.selectedVersion, name,
                               page.fabricApiVersion, page.fabricApiUrl, page.fabricApiFile, "", "")
        } else if (page.activeLoader === "optifine") {
            var found = null
            for (var i = 0; i < page.optifineList.length; ++i)
                if (page.optifineList[i].version === page.selectedVersion) found = page.optifineList[i]
            b.installOptifine(page.picked, page.selectedVersion, "",
                              name,
                              found ? (found.bmclType || "") : "",
                              found ? (found.bmclPatch || "") : "")
        } else {
            b.installVersion(page.picked)
        }
        // force=true：这是用户点按钮的直接结果，连点两次必须两次都有反馈
        if (toast) toast.show(qsTr("已开始安装 %1").arg(name), 2600, "info", true)
        page.openProgress()
    }

    // ── 高光扫过（最新版卡）──
    // 相位由页面统一推进：卡片自己不持有动画，换 tab / 重排都不会留下半截动画
    property real sheenPhase: 0
    NumberAnimation {
        id: sheenAnim
        target: page; property: "sheenPhase"
        from: 0; to: 1
        duration: Theme.durSheen
        easing.type: Theme.easeLoop
    }
    Timer {
        id: sheenTimer
        interval: 9000
        repeat: true
        triggeredOnStart: true
        running: page.visible && page.mode === 0 && page.tab === 0
        onTriggered: sheenAnim.restart()
    }

    // 手动刷新的一次性状态：等后端 versionRefreshFinished 回来再提示
    property bool refreshPending: false
    Timer {
        id: refreshTimer
        interval: 20000
        repeat: false
        onTriggered: page.refreshPending = false   // 超时静默放弃，避免卡住后续提示
    }

    Component.onCompleted: {
        // 版本列表由 VersionBackend 在启动时自己刷新（日志"开始刷新版本列表"）；
        // 这里再同步调一次会让 QML 加载被后端解析阻塞 7 秒（首屏卡死的根因），故不再调用。
        if (Qt.application.arguments.indexOf("--ui-config") >= 0 && page.releaseV.length > 0)
            page.pickVersion(page.releaseV[0])
        // 调试/验收钩子：--ui-tab N 直接落到指定 tab（0=MC 1=Mod … 5=数据包 6=Java）
        var ti = Qt.application.arguments.indexOf("--ui-tab")
        if (ti >= 0 && ti + 1 < Qt.application.arguments.length)
            page.tab = parseInt(Qt.application.arguments[ti + 1]) || 0
    }

    Connections {
        target: page.b
        function onForgeVersionsReady(v) { page.forgeList = v }
        function onNeoForgeVersionsReady(v) { page.neoforgeList = v }
        function onFabricVersionsReady(v) { page.fabricList = v }
        function onFabricApiVersionsReady(v) { page.fabricApiList = v }
        function onOptifineVersionsReady(v) { page.optifineList = v }
        function onInstalledVersionsChanged() { }

        // 手动刷新版本列表的收尾提示（只响应用户手动点击，启动期自动刷新不弹）
        function onVersionRefreshFinished(ok, message, count) {
            if (!page.refreshPending) return
            page.refreshPending = false
            refreshTimer.stop()
            if (page.toast)
                page.toast.show(ok ? qsTr("版本列表刷新成功") : qsTr("版本列表刷新失败"), 2200, ok ? "info" : "warning", true)
        }
        function onCancelNotification(installId, message) {
            if (page.toast && message && message.length > 0)
                page.toast.show(message, 3000, "warning", true)
        }
    }

    Rectangle { anchors.fill: parent; color: Theme.bg }

    // 点空白处收起搜索框焦点（放在最底层，只有没被其它控件吃掉的点击才会到这里）
    MouseArea {
        anchors.fill: parent
        z: -1
        onClicked: {
            if (globalSearch) globalSearch.blur()
            if (nameInput) nameInput.focus = false
        }
    }

    // ══════════ 顶部栏（两种状态共用同一高度，避免切换跳动）══════════
    Item {
        id: topBar
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: page.topH

        // ── 顶栏横向预算 ──
        // tab 是导航（必须全部可达），搜索框是次要控件 —— 先给 tab 区留够，剩下的才给搜索框。
        // 之前搜索框写死 220 且右保留位写死 padR + 96：
        //   英文 7 个标签要 ~378px，tab 区却只剩 ~307px，tabClip 把最后两个（Data / Java）
        //   直接裁掉，用户看到的就是「Java 安装入口凭空消失」。
        // 而窗口按钮实际只占 76px（2 × 32 + 间距 4 + 右边距 8），所以 padR + 96 = 144 白留了 68px。
        // 按实际占用预留后，1100 默认窗口下：中文/英文都是 7 个 tab + 完整 220 搜索框。
        readonly property int winBtnReserve: 76 + 8   // 窗口按钮实际占用 + 与搜索框的间隙
        readonly property real tabsNeed: tabsRow ? tabsRow.implicitWidth : 0
        readonly property real searchRoom: {
            const fixed = page.padH + topLeft.width + 16 + 14 + 8 + 32 + winBtnReserve
            return width - fixed - tabsNeed
        }
        // 再窄就把搜索框整个收起来：宁可少一个搜索入口，也不能让 tab 被裁
        readonly property bool showSearch: searchRoom >= 120
        readonly property real searchW: Math.max(120, Math.min(220, searchRoom))

        // 空白处拖动窗口。无边框窗口没有系统标题栏，必须显式请求系统接管移动
        // （backend.beginWindowMove 内部走 QWindow::startSystemMove，保留贴边吸附）。
        // 放在最前面声明：后面的标题 / tab / 搜索框 / 窗口按钮都盖在它上面，
        // 所以只有真正的空白区能走到这里，控件仍按原样响应。
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton
            onPressed: { if (backend) backend.beginWindowMove() }
        }

        Row {
            id: topLeft
            anchors.left: parent.left
            anchors.leftMargin: page.padH
            anchors.verticalCenter: parent.verticalCenter
            spacing: 10

            // 仅配置页需要"回列表"（列表页本身由侧栏进入，不需要返回）
            Rectangle {
                visible: page.mode === 1
                width: 30; height: 30; radius: Theme.rSm
                color: cfgBackHover.containsMouse ? Theme.bgCard : "transparent"
                SIcon { anchors.centerIn: parent; name: "arrow-left"; size: 16; color: Theme.fg2 }
                MouseArea {
                    id: cfgBackHover
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: page.mode = 0
                }
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: page.mode === 1 ? qsTr("安装配置") : qsTr("下载")
                color: Theme.fg
                font.family: Theme.fontFamily
                font.pixelSize: 20
                font.weight: Font.Bold
            }
        }

        // tab pills（只在列表态显示）
        // 放在裁剪容器里：宽布局下 7 个 tab 加上搜索框会挤到重叠，
        // 这里让 tab 区右边界锁在搜索框左侧，超了裁掉也不压搜索框。
        Item {
            id: tabClip
            visible: page.mode === 0
            anchors.left: topLeft.right
            anchors.leftMargin: 16
            // 搜索框收起时，tab 区直接吃到右边保留位，把空间全让给 tab
            anchors.right: topBar.showSearch ? headerSearch.left : parent.right
            anchors.rightMargin: topBar.showSearch ? 14 : topBar.winBtnReserve
            anchors.verticalCenter: parent.verticalCenter
            // 必须要高度：clip 容器高度默认 0 时，里面整排 tab 会被裁没（表现为"tab 消失"）
            height: parent.height
            clip: true

            // 选中滑块：先铺在下面，tab 只负责文字与 hover。
            // 之前选中态是"每个 tab 自己的底色"，切换永远是一硬切；
            // 现在是一块底色从旧 tab 滑到新 tab，切页有方向感。
            Rectangle {
                id: tabPill
                z: 0
                height: 28
                radius: Theme.rSm
                color: Theme.accentSoft
                anchors.verticalCenter: parent.verticalCenter
                readonly property var sel: page.tabGeom[page.tab] || null
                x: tabsRow.x + (sel ? sel.x : 0)
                width: sel ? sel.w : 0
                Behavior on x { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                Behavior on width { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
            }

            Row {
                id: tabsRow
                z: 1
                anchors.verticalCenter: parent.verticalCenter
                spacing: 0
                Repeater {
                    id: tabRep
                    model: page.tabs
                    delegate: Rectangle {
                        height: 28
                        width: tabTxt.implicitWidth + page.tabPad
                    radius: Theme.rSm
                    function syncTabGeom() { page.reportTabGeom(index, this) }
                    Component.onCompleted: syncTabGeom()
                    onXChanged: syncTabGeom()
                    onWidthChanged: syncTabGeom()
                    color: tabHover.containsMouse && page.tab !== index ? Theme.bgCard : "transparent"
                    Text {
                        id: tabTxt
                        anchors.centerIn: parent
                        text: modelData
                        color: page.tab === index ? Theme.fg : Theme.fg2
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                        font.weight: page.tab === index ? Font.DemiBold : Font.Normal
                    }
                        MouseArea {
                            id: tabHover
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: { globalSearch.blur(); page.tab = index }
                        }
                    }
                }
            }
        }

        // 搜索 + 刷新（列表态）：搜索框全 tab 常驻，位置固定在顶栏右侧
        Row {
            id: headerSearch
            visible: page.mode === 0 && topBar.showSearch
            anchors.right: parent.right
            anchors.rightMargin: topBar.winBtnReserve
            anchors.verticalCenter: parent.verticalCenter
            spacing: 8

            SField {
                id: globalSearch
                width: topBar.showSearch ? topBar.searchW : 0
                height: 34
                anchors.verticalCenter: parent.verticalCenter
                label: page.tab === 6 ? qsTr("Java 无需搜索")
                     : page.tab === 0 ? qsTr("搜索版本号")
                     : page.tab === 1 ? qsTr("搜索 Mod")
                     : page.tab === 2 ? qsTr("搜索光影")
                     : page.tab === 3 ? qsTr("搜索资源包")
                     : page.tab === 4 ? qsTr("搜索整合包") : qsTr("搜索数据包")
                onEdited: (v) => {
                    if (page.tab === 0) page.search = v
                    else if (resourceView) { resourceView.query = v; resourceTimer.restart() }
                }
                onAccepted: {
                    if (page.tab !== 0 && resourceView) resourceView.doSearch(0)
                }
            }
            // 外部状态 → 输入框（聚焦时不覆盖，避免打断输入）
            Binding {
                target: globalSearch
                property: "text"
                value: page.tab === 0 ? page.search
                     : (resourceView ? resourceView.query : "")
                when: !globalSearch.input.activeFocus
                restoreMode: Binding.RestoreNone
            }
            Rectangle {
                width: 32; height: 32; radius: Theme.rSm
                color: refreshHover.containsMouse ? Theme.bgCard : "transparent"
                border.color: Theme.line2
                border.width: 1
                SIcon { anchors.centerIn: parent; name: "refresh-cw"; size: 14; color: Theme.fg2 }
                MouseArea {
                    id: refreshHover
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    // 点击后不弹「正在刷新」：只等后端回结果，再提示一次（成功/失败），
                    // 避免"弹个开始提示然后什么都没有"的反直觉反馈。
                    onClicked: page.refreshCurrent()
                }
            }
        }
    }

    // ══════════ 列表态 ══════════
    // 列表 ↔ 配置是一次"横向推拉"：进入配置时列表左移退场，返回列表时右移回来。
    // 之前列表是 visible 硬切，只有配置页单向淡入 —— 返回时"啪"一下就换了，方向感为零。
    Item {
        id: listLayer
        visible: page.mode === 0 || opacity > 0.01
        opacity: page.mode === 0 ? 1 : 0
        Behavior on opacity {
            NumberAnimation {
                duration: page.mode === 0 ? Theme.durBase : Theme.durFast
                easing.type: page.mode === 0 ? Theme.easeEnter : Theme.easeExit
            }
        }
        transform: Translate {
            x: page.mode === 0 ? 0 : -22
            Behavior on x { NumberAnimation { duration: Theme.durPage; easing.type: Theme.easeEnter } }
        }
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: topBar.bottom
        anchors.bottom: parent.bottom
        anchors.leftMargin: page.padH
        anchors.rightMargin: page.padR
        anchors.topMargin: 20
        anchors.bottomMargin: 24

        // 资源库五类（Mod / 光影 / 资源包 / 整合包 / 数据包）：同一页参数化
        // ── Java Tab ──
        JavaPage {
            id: javaView
            anchors.fill: parent
            visible: page.tab === 6
            toast: page.toast
        }

        ResourcePage {
            id: resourceView
            anchors.fill: parent
            visible: page.tab !== 0 && page.tab !== 6
            tabIndex: page.tab
            toast: page.toast
            // 拖入导入只在「列表态」接受：安装配置态（mode=1）用户正在选加载器/版本，
            // 拖文件进来语义不清；MC 版本(0) 与 Java(6) 两个 tab 也一律不接受。
            dropEnabled: page.mode === 0 && page.tab !== 0 && page.tab !== 6
            onOpenDetail: (kind, item) => page.openResourceDetail(kind, item)
        }

        // 筛选：分段控件（与主页其它页的 seg 同语言，不用旧 UI 的圆胶囊）
        Rectangle {
            id: filterRow
            visible: page.tab === 0
            // 左右各留 3px（不是 2px）：外层圆角 rSm=6，内块圆角 4，两者同心才贴得住；
            // 只留 2px 时内块的圆角会在四角顶到外框，看起来像「滑块冲出边框」。
            width: segContent.width + 6
            height: 32
            radius: Theme.rSm
            color: Theme.bgCard2
            border.color: Theme.line2
            border.width: 1

            // 选中滑块（与 tab 同一套语言）：一块底色在分段控件里平移。
            // x/width 用 delegate 上报的几何，而不是 Repeater.itemAt：
            // itemAt 在首帧可能还是 null，滑块宽度会是 0，整排"选中态"就消失了（用户报的"正式版 Tab 缺失"）。
            Rectangle {
                id: segPill
                height: 26
                radius: 4
                // 选中块用**中性灰**，不用强调蓝：这一排是「版本类型」筛选，和顶栏那排
                // 一级 tab 不是同一层级；一级 tab 才用 accentSoft，二级筛选用蓝会把两排拉平。
                // bgHover(#151a23) 压在容器 bgCard2(#0b0d12) 上是 2.9 倍亮度差（原 bgInput 只差 1.9 倍，
                // 深色屏上几乎看不出选中块），再用 line2 描 1px 边界把轮廓定住。
                color: Theme.bgHover
                border.width: 1
                border.color: Theme.line2
                readonly property var sel: page.segGeom[page.filter] || null
                x: segContent.x + (sel ? sel.x : 0)
                y: segContent.y
                width: sel ? sel.w : 0
                // 这里**不能**用 easePop：OutBack 有约 10% 的过冲，滑块在两端会越过容器边界
                // （从最右滑到最左时左边缘冲出圆角外，用户报的「滑块冲出左右两侧」就是这个）。
                // 选中块的识别度改由 accentSoft 蓝底承担，位移本身用无过冲的 easeEnter。
                Behavior on x { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                Behavior on width { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
            }

            Row {
                id: segContent
                anchors.centerIn: parent
                spacing: 2
                Repeater {
                    id: segRep
                    model: page.filters
                    delegate: Rectangle {
                        height: 26
                        width: segLabel.implicitWidth + segCnt.implicitWidth + 24
                        radius: 4
                        color: "transparent"
                        // 几何上报（首帧即写入，滑块不会出现"宽度 0"的空窗）
                        function syncGeom() { page.reportSegGeom(modelData.key, this) }
                        Component.onCompleted: syncGeom()
                        onXChanged: syncGeom()
                        onWidthChanged: syncGeom()
                        Row {
                            anchors.centerIn: parent
                            spacing: 5
                            Text {
                                id: segLabel
                                text: modelData.label
                                color: page.filter === modelData.key ? Theme.fg : Theme.fg2
                                font.family: Theme.fontFamily
                                font.pixelSize: 12
                                font.weight: page.filter === modelData.key ? Font.DemiBold : Font.Normal
                            }
                            Text {
                                id: segCnt
                                text: page.countFor(modelData.key)
                                color: page.filter === modelData.key ? Theme.accentText : Theme.fg3
                                font.family: Theme.fontFamily
                                font.pixelSize: 11
                            }
                        }
                        MouseArea {
                            anchors.fill: parent
                            cursorShape: Qt.PointingHandCursor
                            onClicked: { globalSearch.blur(); page.filter = modelData.key }
                        }
                    }
                }
            }
        }

        // 最新正式版高亮卡
        // 这块之前用 visible 控制，而 visible 绑的是 page.filter —— 点「快照版」那一帧它就消失、
        // 列表 anchors 立刻上移 88px，可列表内容还在淡出（换数据要等 durFast）。
        // 看到的顺序就是：卡片瞬间没了 → 旧列表闪一下 → 才换成新列表。
        // 现在整块收起交给高度动画：卡片与列表同时淡出，列表在新位置淡入，是一次过渡而不是三次。
        Item {
            id: latestSlot
            // 卡片该不该出现：只看「正式版 + 无搜索 + 已拿到列表」。
            // 这是唯一真相，卡片自己的透明度和这个槽的高度都从它算。
            // 用 filterShown 而不是 filter：filter 在点击那一帧就变了，而列表还要淡出
            // 120ms 才换数据。若此时就让卡片开始收缩，列表会在淡出过程中被往上推，
            // 旧数据在移动里被看见 —— 就是"切出正式版时闪一下"。
            // 绑 filterShown 后，淡出期间卡片与槽高度都不动，等 swapTimer 换数据时
            // 才一起收起，于是只有一次连贯的「卡片收上去 + 新列表淡入」。
            readonly property bool cardShown: page.filterShown === 0
                                              && page.search.length === 0
                                              && page.releaseV.length > 0
            visible: page.tab === 0
            anchors.top: filterRow.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            // 72 的卡 + 16 的间距；收起时两者一起归零，列表才不会留一条空档
            height: cardShown ? 88 : 0
            clip: true
            Behavior on height { NumberAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }

        Rectangle {
            id: latestCard
            width: parent.width
            // 槽高度 88 = 顶部 16 间距 + 卡高 72；这 16 由卡片自己的 y 让出来，
            // 列表再各自留 16，于是上下间距对称。漏了这句会变成「卡贴着筛选栏、
            // 卡下方却空 32」——卡片位置看起来就像被顶到了上面。
            y: 16
            height: 72
            opacity: latestSlot.cardShown ? 1 : 0
            enabled: latestSlot.cardShown
            Behavior on opacity { NumberAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
            radius: 10
            color: Theme.bgCard2
            border.color: Theme.line2
            border.width: 1
            clip: true

            // 高光扫过：进页面时扫一次，之后每 9 秒一次（像被"擦亮"）。
            // 用页面级 phase 驱动，自己不跑动画；扫光被卡片 clip 住，不会越到相邻卡片。
            SShimmer {
                anchors.fill: parent
                phase: page.sheenPhase
                bandWidth: 180
                strength: 0.055
                tint: "#ffffff"
            }

            Text {
                anchors.left: parent.left
                anchors.leftMargin: 16
                anchors.top: parent.top
                anchors.topMargin: 14
                text: qsTr("最新正式版")
                color: Theme.accent
                font.family: Theme.fontFamily
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 1
            }
            Text {
                anchors.left: parent.left
                anchors.leftMargin: 16
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 13
                text: page.releaseV.length > 0 ? page.releaseV[0] : ""
                color: Theme.fg
                font.family: Theme.fontFamily
                font.pixelSize: 24
                font.weight: Font.Bold
            }
            Row {
                anchors.right: parent.right
                anchors.rightMargin: 16
                anchors.verticalCenter: parent.verticalCenter
                spacing: 6
                Text {
                    text: qsTr("安装")
                    color: Theme.accentText
                    font.family: Theme.fontFamily
                    font.pixelSize: 13
                    anchors.verticalCenter: parent.verticalCenter
                }
                SIcon { name: "chevron-right"; size: 15; color: Theme.accentText; anchors.verticalCenter: parent.verticalCenter }
            }
            MouseArea {
                id: hoverLatest
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                // hover 立刻扫一道（之前只把强度 0.045→0.10，光带多数时间在卡片外，肉眼看不到）
                onContainsMouseChanged: if (containsMouse) sheenAnim.restart()
                onClicked: {
                    latestRipple.burst(hoverLatest.mouseX, hoverLatest.mouseY)
                    page.pickVersion(page.releaseV[0])
                }
            }
            // 点击涟漪：从按下的点扩散，作为"要进配置页了"的确认
            SRipple {
                id: latestRipple
                anchors.fill: parent
                color: Theme.accentText
                maxRadius: 160
            }
        }
        }

        // 版本类型切换：淡出 → 换数据 → 淡入 + 自下而上轻推。
        // 「换数据」刻意用 Timer 而不是 SequentialAnimation 里的 ScriptAction：
        // 连点两次时 restart() 会把动画从第一步重来，中间那次 ScriptAction 直接不执行，
        // 于是标签已经是新类型、列表还停在旧数据（实测踩到）。Timer 每次 restart 都会兑现，不会漏。
        ParallelAnimation {
            id: listFadeOut
            NumberAnimation { target: vlist; property: "opacity"; to: 0; duration: Theme.durFast; easing.type: Theme.easeExit }
            NumberAnimation { target: listShift; property: "y"; to: -6; duration: Theme.durFast; easing.type: Theme.easeExit }
        }
        Timer {
            id: swapTimer
            interval: Theme.durFast
            onTriggered: {
                page.filterShown = page.filter
                vlist.positionViewAtBeginning()
                listShift.y = 10
                listFadeIn.restart()
            }
        }
        ParallelAnimation {
            id: listFadeIn
            NumberAnimation { target: vlist; property: "opacity"; to: 1; duration: Theme.durBase; easing.type: Theme.easeEnter }
            NumberAnimation { target: listShift; property: "y"; to: 0; duration: Theme.durBase; easing.type: Theme.easeEnter }
        }

        // 版本卡列表
        ListView {
            id: vlist
            visible: page.tab === 0
            transform: Translate { id: listShift; y: 0 }
            anchors.top: latestSlot.bottom
            anchors.topMargin: 16
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            clip: true
            spacing: 4
            boundsBehavior: Flickable.StopAtBounds
            model: page.rows
            delegate: Rectangle {
                id: vcard
                width: vlist.width
                height: 48
                radius: Theme.rSm
                color: hoverCard.containsMouse ? Theme.bgCard2 : Theme.bgCard2
                border.color: hoverCard.containsMouse ? Theme.bgHover : Theme.bgCard
                border.width: 1
                Behavior on color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                Behavior on border.color { ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }

                // hover 时左侧强调条从中间长出来（不是整条变色，视线先落在这里）
                Rectangle {
                    width: 2
                    radius: 1
                    color: Theme.accent
                    anchors.left: parent.left
                    anchors.leftMargin: 1
                    anchors.verticalCenter: parent.verticalCenter
                    height: hoverCard.containsMouse ? parent.height - 16 : 0
                    Behavior on height { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter } }
                }

                Row {
                    anchors.left: parent.left
                    anchors.leftMargin: 16
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 0
                    // 固定 16px 槽位：有没有绿点，版本号都在同一条左边线上
                    Item {
                        width: 16
                        height: 16
                        anchors.verticalCenter: parent.verticalCenter
                        Rectangle {
                            visible: page.isInstalled(modelData)
                            width: 5; height: 5; radius: 3
                            color: Theme.ok
                            anchors.centerIn: parent
                        }
                    }
                    Text {
                        text: modelData
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: 15
                        font.weight: Font.Medium
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                // 发布日期（真实字段；缺失时留空）
                Text {
                    anchors.left: parent.left
                    anchors.leftMargin: 250
                    anchors.verticalCenter: parent.verticalCenter
                    text: page.dateOf(modelData)
                    color: Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                }

                Row {
                    anchors.right: parent.right
                    anchors.rightMargin: 14
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 10
                    Rectangle {
                        height: 18
                        width: typeTxt.implicitWidth + 12
                        radius: 4
                        color: "transparent"
                        border.color: page.typeColor()
                        border.width: 1
                        Text {
                            id: typeTxt
                            anchors.centerIn: parent
                            text: page.typeLabel()
                            color: page.typeColor()
                            font.family: Theme.fontFamily
                            font.pixelSize: 11
                        }
                    }
                    SIcon {
                        name: "chevron-right"; size: 14
                        color: hoverCard.containsMouse ? Theme.fg2 : Theme.fg3
                        anchors.verticalCenter: parent.verticalCenter
                        transform: Translate {
                            x: hoverCard.containsMouse ? 3 : 0
                            Behavior on x { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter } }
                        }
                    }
                }

                MouseArea {
                    id: hoverCard
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: { globalSearch.blur(); page.pickVersion(modelData) }
                }
            }

            Text {
                visible: page.rows.length === 0
                anchors.centerIn: parent
                text: qsTr("没有匹配的版本")
                color: Theme.fg3
                font.family: Theme.fontFamily
                font.pixelSize: 13
            }
        }
    }

    // ══════════ 配置态 ══════════
    Item {
        id: cfgLayer
        visible: page.mode === 1 || opacity > 0.01
        opacity: page.mode === 1 ? 1 : 0
        Behavior on opacity {
            NumberAnimation {
                duration: page.mode === 1 ? Theme.durBase : Theme.durFast
                easing.type: page.mode === 1 ? Theme.easeEnter : Theme.easeExit
            }
        }
        transform: Translate {
            x: page.mode === 1 ? 0 : 22
            Behavior on x { NumberAnimation { duration: Theme.durPage; easing.type: Theme.easeEnter } }
        }
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: topBar.bottom
        anchors.bottom: parent.bottom

        Flickable {
            id: cfgFlick
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.bottom: actionBar.top
            anchors.leftMargin: page.padH
            anchors.rightMargin: page.padR
            clip: true
            contentHeight: cfgCol.height + 24
            boundsBehavior: Flickable.StopAtBounds

            Column {
                id: cfgCol
                width: cfgFlick.width
                spacing: 12

                // CARD 1：MC 版本 + 安装名称
                Rectangle {
                    width: parent.width
                    height: 118
                    radius: 10
                    color: Theme.bgCard2
                    border.color: page.nameConflict ? Theme.line3 : Theme.line2
                    border.width: 1

                    Text {
                        anchors.left: parent.left
                        anchors.leftMargin: 16
                        anchors.top: parent.top
                        anchors.topMargin: 14
                        text: "Minecraft " + page.picked
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: 22
                        font.weight: Font.Bold
                    }
                    Rectangle {
                        id: nameBox
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: 16
                        anchors.rightMargin: 16
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: 14
                        height: 34
                        radius: Theme.rSm
                        color: Theme.bgCard2
                        border.color: page.nameConflict ? Theme.danger
                                    : (nameInput.activeFocus || pulse.running ? Theme.accent : Theme.line2)
                        border.width: 1
                        Behavior on border.color { ColorAnimation { duration: Theme.durBase; easing.type: Theme.easeStandard } }

                        // 抖动：横向 3 次小位移，幅度递减。只在"第一次检测到冲突"时跑，
                        // 打字过程中持续冲突不重复抖（否则输入会疯）。
                        transform: Translate {
                            id: nameShift
                            x: 0
                        }
                        SequentialAnimation {
                            id: shake
                            NumberAnimation { target: nameShift; property: "x"; to: -6; duration: Theme.durPress; easing.type: Theme.easeStandard }
                            NumberAnimation { target: nameShift; property: "x"; to: 5;  duration: Theme.durPress; easing.type: Theme.easeStandard }
                            NumberAnimation { target: nameShift; property: "x"; to: -3; duration: Theme.durPress; easing.type: Theme.easeStandard }
                            NumberAnimation { target: nameShift; property: "x"; to: 0;  duration: Theme.durFast; easing.type: Theme.easeEnter }
                        }
                        // 边框脉冲：安装名被自动改写（选加载器 / 选 Fabric API）时闪一下，
                        // 明确告诉用户"这个名字变了，是程序改的，不是你打错了"
                        property bool pulseOn: false
                        SequentialAnimation {
                            id: pulse
                            running: false
                            PropertyAction { target: nameBox; property: "pulseOn"; value: true }
                            PauseAnimation { duration: Theme.durBase }
                            PropertyAction { target: nameBox; property: "pulseOn"; value: false }
                        }
                        Connections {
                            target: page
                            function onAutoNameTickChanged() { pulse.restart() }
                            function onNameConflictChanged() {
                                if (page.nameConflict) shake.restart()
                            }
                        }
                        TextInput {
                            id: nameInput
                            anchors.fill: parent
                            anchors.leftMargin: 10
                            anchors.rightMargin: 10
                            verticalAlignment: TextInput.AlignVCenter
                            text: page.instName
                            color: Theme.fg
                            selectionColor: Theme.accent
                            font.family: Theme.fontFamily
                            font.pixelSize: 13
                            clip: true
                            onTextChanged: {
                                if (page.syncingName) return
                                page.instName = text
                                // 内容等于自动名 → 仍算"没手动改过"，后续选加载器继续自动跟随
                                page.nameEdited = text.trim().length > 0 && text !== page.autoName()
                                page.checkName(text)
                            }
                        }
                    }
                    Text {
                        visible: page.nameConflict
                        anchors.right: parent.right
                        anchors.rightMargin: 16
                        anchors.top: parent.top
                        anchors.topMargin: 18
                        text: qsTr("名称已存在")
                        color: Theme.dangerText
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                    }
                }

                // 加载器分段标题
                Text {
                    text: qsTr("Mod 加载器")
                    color: Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 12
                    font.weight: Font.DemiBold
                    leftPadding: 4
                    topPadding: 6
                }

                // 每加载器一张可展开卡（结构复刻旧 ModLoaderCard：标题行 + 可展开版本列表 + 不使用）
                Repeater {
                    model: [
                        { key: "forge", label: "Forge" },
                        { key: "neoforge", label: "NeoForge" },
                        { key: "fabric", label: "Fabric" },
                        { key: "fabric_api", label: "Fabric API" },
                        { key: "optifine", label: "OptiFine" }
                    ]
                    delegate: Rectangle {
                        id: loaderCard
                        width: cfgCol.width
                        height: page.expandedLoader === modelData.key
                                ? 40 + Math.min(6, loaderCard.loaderVersions.length) * 30 + 8 : 44
                        radius: 10
                        color: Theme.bgCard2
                        border.color: (page.activeLoader === modelData.key && modelData.key !== "fabric_api")
                                      ? Qt.rgba(0.231, 0.510, 0.965, .55) : Theme.line2
                        border.width: 1
                        clip: true

                        readonly property string lkey: modelData.key
                        readonly property string llabel: modelData.label
                        readonly property string offReason: page.loaderDisabled(lkey)
                        readonly property bool off: offReason.length > 0
                        // Fabric API 只在 Fabric 被选中（或已选过版本）时才有意义
                        visible: lkey !== "fabric_api" || page.activeLoader === "fabric"
                                 || page.fabricApiVersion.length > 0
                        opacity: off ? 0.62 : 1
                        Behavior on opacity { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter } }
                        property var loaderVersions: (function() {
                            if (lkey === "forge") return page.forgeList
                            if (lkey === "neoforge") return page.neoforgeList
                            if (lkey === "fabric") return page.fabricList
                            if (lkey === "fabric_api") return page.fabricApiList
                            return page.optifineList
                        })()

                        Behavior on height { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter } }

                        // 标题行（点整行展开/收起）
                        Item {
                            id: lhead
                            width: parent.width
                            height: 44
                            Text {
                                anchors.left: parent.left
                                anchors.leftMargin: 14
                                anchors.verticalCenter: parent.verticalCenter
                                text: loaderCard.llabel
                                color: Theme.fg
                                font.family: Theme.fontFamily
                                font.pixelSize: 14
                                font.weight: Font.DemiBold
                            }
                            Row {
                                anchors.right: parent.right
                                anchors.rightMargin: 34
                                anchors.verticalCenter: parent.verticalCenter
                                spacing: 6
                                // 禁用原因做成小标签：比整行红字更轻，也更像状态而不是报错
                                Rectangle {
                                    visible: loaderCard.off
                                    height: 20
                                    width: offTxt.implicitWidth + 16
                                    radius: 4
                                    color: Qt.rgba(0.973, 0.443, 0.443, 0.08)
                                    border.color: Qt.rgba(0.973, 0.443, 0.443, 0.22)
                                    border.width: 1
                                    Text {
                                        id: offTxt
                                        anchors.centerIn: parent
                                        text: loaderCard.offReason
                                        color: Theme.fg2
                                        font.family: Theme.fontFamily
                                        font.pixelSize: 10
                                    }
                                }
                                Text {
                                    visible: !loaderCard.off
                                    text: loaderCard.lkey === "fabric_api"
                                          ? (page.fabricApiVersion.length > 0 ? page.fabricApiVersion : qsTr("可选"))
                                          : (page.activeLoader === loaderCard.lkey && page.selectedVersion.length > 0
                                             ? page.selectedVersion : qsTr("不使用"))
                                    color: ((page.activeLoader === loaderCard.lkey && loaderCard.lkey !== "fabric_api")
                                            || (loaderCard.lkey === "fabric_api" && page.fabricApiVersion.length > 0))
                                           ? Theme.accentText : Theme.fg3
                                    font.family: Theme.fontFamily
                                    font.pixelSize: 12
                                }
                            }
                            SIcon {
                                anchors.right: parent.right
                                anchors.rightMargin: 12
                                anchors.verticalCenter: parent.verticalCenter
                                name: "chevron-down"
                                size: 14
                                color: page.expandedLoader === loaderCard.lkey ? Theme.fg2 : Theme.fg3
                                rotation: page.expandedLoader === loaderCard.lkey ? 180 : 0
                                // 展开/收起时箭头转过去，而不是瞬间翻面
                                Behavior on rotation { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter } }
                            }
                            MouseArea {
                                anchors.fill: parent
                                cursorShape: loaderCard.off ? Qt.ArrowCursor : Qt.PointingHandCursor
                                onClicked: {
                                    if (loaderCard.off) return
                                    // 展开中优先收起；已选中的加载器卡片再点一次 = 取消选中
                                    // （旧 UI 里卡片本身就是开关，新 UI 之前只能靠展开后的"不使用"）
                                    if (page.expandedLoader === loaderCard.lkey) {
                                        page.expandedLoader = ""
                                        return
                                    }
                                    if (loaderCard.lkey === "fabric_api") {
                                        // Fabric API 的选中态记在 fabricApiVersion 上，不在 activeLoader；
                                        // 已选中时再点整行 = 取消勾选它自己，保留已选的 Fabric。
                                        if (page.fabricApiVersion.length > 0) {
                                            page.clearFabricApi()
                                            return
                                        }
                                    } else if (page.activeLoader === loaderCard.lkey) {
                                        page.deselectLoader()
                                        return
                                    }
                                    page.expandedLoader = loaderCard.lkey
                                }
                            }
                        }

                        // 展开区：版本行
                        Column {
                            visible: page.expandedLoader === loaderCard.lkey
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.top: lhead.bottom
                            spacing: 2

                            Repeater {
                                model: loaderCard.loaderVersions.slice(0, 6)
                                delegate: Rectangle {
                                    width: loaderCard.width - 20 - (lvHover.containsMouse ? 3 : 0)
                                    height: 28
                                    radius: 6
                                    readonly property string ver: (typeof modelData === "string") ? modelData : (modelData.version || "")
                                    // 展开瞬间逐条落下（按行号错峰），收起时同时淡出
                                    readonly property bool opened: page.expandedLoader === loaderCard.lkey
                                    opacity: opened ? 1 : 0
                                    Behavior on opacity { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter } }
                                    transform: Translate {
                                        y: opened ? 0 : -4
                                        Behavior on y { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter } }
                                    }
                                    // hover 时整行向右轻推一点（列表有"被摸到"的手感）
                                    x: 10 + (lvHover.containsMouse ? 3 : 0)
                                    Behavior on x { NumberAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard } }
                                    color: ((loaderCard.lkey === "fabric_api" ? page.fabricApiVersion : page.selectedVersion) === ver
                                            && (loaderCard.lkey === "fabric_api" || page.activeLoader === loaderCard.lkey))
                                           ? Qt.rgba(0.231, 0.510, 0.965, .16) : (lvHover.containsMouse ? Theme.bgCard : "transparent")
                                    Text {
                                        anchors.left: parent.left
                                        anchors.leftMargin: 10
                                        anchors.verticalCenter: parent.verticalCenter
                                        text: parent.ver
                                        color: Theme.fg
                                        font.family: Theme.fontFamily
                                        font.pixelSize: 13
                                    }
                                    MouseArea {
                                        id: lvHover
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: loaderCard.off ? Qt.ArrowCursor : Qt.PointingHandCursor
                                        onClicked: {
                                            if (loaderCard.off) return
                                            if (loaderCard.lkey === "fabric_api") {
                                                // 再点已选的 Fabric API 版本 = 取消
                                                if (page.fabricApiVersion === parent.ver) {
                                                    page.clearFabricApi()
                                                    return
                                                }
                                                page.fabricApiVersion = parent.ver
                                                if (typeof modelData === "object") {
                                                    page.fabricApiUrl = modelData.url || ""
                                                    page.fabricApiFile = modelData.filename || ""
                                                }
                                                page.refreshName()   // 选中 Fabric API 也要改安装名
                                                page.expandedLoader = ""
                                            } else if (page.selectLoader(loaderCard.lkey, parent.ver)) {
                                                page.expandedLoader = ""
                                                if (page.toast)
                                                    page.toast.show(loaderCard.llabel + " " + parent.ver, 1600, "info", true)
                                            }
                                        }
                                    }
                                }
                            }

                            // 空态：查询完成但没有版本
                            Text {
                                visible: loaderCard.loaderVersions.length === 0
                                width: loaderCard.width - 20
                                x: 10
                                height: 28
                                text: qsTr("没有可用版本")
                                color: Theme.fg3
                                font.family: Theme.fontFamily
                                font.pixelSize: 12
                                verticalAlignment: Text.AlignVCenter
                            }

                            // 不使用
                            Rectangle {
                                width: loaderCard.width - 20
                                x: 10
                                height: 28
                                radius: 6
                                color: noHover.containsMouse ? Theme.bgCard : "transparent"
                                Text {
                                    anchors.left: parent.left
                                    anchors.leftMargin: 10
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: qsTr("不使用")
                                    color: Theme.fg3
                                    font.family: Theme.fontFamily
                                    font.pixelSize: 12
                                }
                                MouseArea {
                                    id: noHover
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        // Fabric API 的"不使用"只清它自己，别把已选的 Fabric 一起清掉
                                        if (loaderCard.lkey === "fabric_api") page.clearFabricApi()
                                        else page.deselectLoader()
                                        page.expandedLoader = ""
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // 底部固定操作栏
        Rectangle {
            id: actionBar
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: 72
            color: Theme.bgCard2
            Rectangle { anchors.top: parent.top; width: parent.width; height: 1; color: Theme.line }

            Row {
                anchors.left: parent.left
                anchors.leftMargin: page.padH
                anchors.verticalCenter: parent.verticalCenter
                spacing: 8
                SIcon { name: "folder"; size: 14; color: Theme.fg3; anchors.verticalCenter: parent.verticalCenter }
                Text {
                    text: "versions/" + (page.instName.length > 0 ? page.instName : page.picked)
                    color: Theme.fg2
                    font.family: Theme.fontFamily
                    font.pixelSize: 12
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            Rectangle {
                id: installBtn
                width: 120; height: 40; radius: Theme.rSm
                anchors.right: parent.right
                anchors.rightMargin: page.padR
                anchors.verticalCenter: parent.verticalCenter
                readonly property bool ready: page.canInstall()
                // 按钮上是白字：悬停态原来用 Theme.accent(#3b82f6)，白字压上去只有 3.68:1，
                // 不达 WCAG AA（审计 D3）。改为悬停时压更深的 accentBot(#1d4ed8, 6.70:1)，
                // 常态用 accentTop(#2563eb, 5.17:1)，两者都达标且悬停仍能被看出"按下去了"。
                color: ready ? (installPress.containsMouse ? Theme.accentBot : Theme.accentTop) : Theme.bgHover
                border.width: ready ? 0 : 1
                border.color: Theme.line2
                clip: true
                // 可用 / 不可用之间有颜色与轻微缩放过渡（选择加载器版本后按钮"亮起来"）
                Behavior on color { ColorAnimation { duration: Theme.durBase; easing.type: Theme.easeStandard } }
                scale: (ready && installPress.pressed) ? 0.965 : (ready ? 1.0 : 0.985)
                Behavior on scale { NumberAnimation { duration: Theme.durBase; easing.type: Theme.easePop } }
                Text {
                    anchors.centerIn: parent
                    text: installBtn.ready ? qsTr("开始安装")
                          : (page.activeLoader.length > 0 && page.selectedVersion.length === 0
                             ? qsTr("请选择版本") : qsTr("开始安装"))
                    color: installBtn.ready ? Theme.accentFg : Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 13
                    font.weight: Font.DemiBold
                    Behavior on color { ColorAnimation { duration: Theme.durBase; easing.type: Theme.easeStandard } }
                }
                SRipple {
                    id: installRipple
                    anchors.fill: parent
                    color: Theme.accentFg
                    maxRadius: 140
                }
                MouseArea {
                    id: installPress
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    enabled: page.canInstall()
                    onClicked: {
                        installRipple.burst(installPress.mouseX, installPress.mouseY)
                        page.startInstall()
                    }
                }
            }
        }
    }
}
