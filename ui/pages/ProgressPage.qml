// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
import QtQuick.Window
import ShadowLauncher.Next

// 下载进度：顶部标题栏 + 总览条（总进度/总速度/任务/剩余）+ 带步骤的任务卡列表（结构对齐 design/e2 方案 B）。
// 由 DownloadPage 的进度视图拆出；这里也播安装/下载完成的通知。
// 数据：每 400ms 从 backend.installCardsModel 取快照，按 iid 原地 set/append/remove。
Item {
    id: page
    property var toast: null
    readonly property var b: (typeof backend !== "undefined") ? backend : null
    readonly property var importer: b ? b.modpackImporter : null
    readonly property var componentSelection: importer ? (importer.componentSelection || ({})) : ({})
    // 草稿跟随任务 token，而不是 ListView 的 delegate 生命周期。
    property var componentDraft: ({})
    property var selectedComponentIndexes: []
    property bool requiredComponentsExpanded: false
    function syncComponentSelection() {
        var selection = page.componentSelection
        if (selection.token && selection.token !== page.componentDraft.token) {
            page.selectedComponentIndexes = []
            page.requiredComponentsExpanded = false
            page.componentDraft = selection
        }
        // 确认后保留最后一帧草稿，让内嵌区域平滑淡出；新 token 到来时才换清单。
        if (!selection.token || !page.visible) {
            if (scrollToComponent) scrollToComponent.stop()
            if (settleComponentScroll) settleComponentScroll.stop()
        }
        if (page.visible && selection.token && cardModel && taskList) {
            page.recalc()
            Qt.callLater(page.revealComponentCard)
        }
    }
    function revealComponentCard(animated) {
        if (!page.visible || !page.componentSelection.token) return
        taskList.forceLayout()
        for (var i = 0; i < cardModel.count; ++i) {
            if (cardModel.get(i).iid === page.componentSelection.cardId) {
                if (taskList.dragging) return
                var card = taskList.itemAtIndex(i)
                if (animated && card) {
                    var maxY = Math.max(taskList.originY, taskList.originY + taskList.contentHeight - taskList.height)
                    scrollToComponent.stop()
                    scrollToComponent.from = taskList.contentY
                    var cardY = taskList.contentY + card.mapToItem(taskList, 0, 0).y
                    scrollToComponent.to = Math.max(taskList.originY, Math.min(cardY, maxY))
                    scrollToComponent.start()
                } else {
                    taskList.positionViewAtIndex(i, ListView.Beginning)
                }
                return
            }
        }
    }
    NumberAnimation {
        id: scrollToComponent
        target: taskList
        property: "contentY"
        duration: Theme.durSlow
        easing.type: Theme.easeEnter
    }
    Timer {
        id: settleComponentScroll
        interval: 80
        onTriggered: page.revealComponentCard(true)
    }
    onVisibleChanged: {
        if (page.visible && !page.componentSelection.token) page.recalc()
        page.syncComponentSelection()
    }
    onComponentSelectionChanged: page.syncComponentSelection()
    // 窗口宽度而非自身宽度：侧栏收起/展开时自身宽度会变，用它判断会在动画最后一帧
    // 突然从宽布局切到窄布局（用户看到的「最后一刻震动卡一下」）
    readonly property bool narrow: (Window.window ? Window.window.width : width) < 900
    readonly property int padH: narrow ? 32 : 72
    readonly property int padR: narrow ? 28 : 72
    readonly property int topH: narrow ? 56 : 64

    // 进度条流光相位：页面级 0..1，delegate 重建不会打断
    property real flowPhase: 0
    property bool downloading: cardModel.count > 0
    NumberAnimation on flowPhase {
        running: page.downloading
        loops: Animation.Infinite
        from: 0
        to: 1
        duration: Theme.durLoop
    }

    function fmtEta(sec) {
        sec = Math.round(sec || 0)
        if (sec <= 0) return "—"
        if (sec < 60) return qsTr("%1 秒").arg(sec)
        if (sec < 3600) return qsTr("%1 分钟").arg(Math.round(sec / 60))
        return qsTr("%1 小时 %2 分").arg(Math.floor(sec / 3600)).arg(Math.round((sec % 3600) / 60))
    }

    // 速度格式化（DOWNLOAD_CONTRACT §4：内部一律 bytes/s，只在 QML 里转 KB/s / MB/s 一位小数）。
    // 之前一律按 MB/s 输出 —— 低于 52 KB/s 的真实下载、以及刚起步那一刻，都会显示成
    // "0.0 MB/s"，和"连接卡死"完全无法区分（实测 dl-ui-14：进度在涨，总速度写着 0.0 MB/s）。
    function fmtSpeed(bps) {
        var v = Number(bps || 0)
        if (v <= 0) return qsTr("0 KB/s")
        if (v < 1048576) return (v / 1024).toFixed(1) + " KB/s"
        return (v / 1048576).toFixed(1) + " MB/s"
    }

    // steps 可能是数组，也可能被 QML 包装成 ListModel（有 get/length）——两种都兼容
    function stepField(src, idx, key) {
        var s = stepAt(src, idx)
        if (!s) return key === "pct" ? 0 : ""
        if (key === "status") return (s.status !== undefined && s.status !== null) ? String(s.status) : "pending"
        if (key === "detail") return (s.detail !== undefined && s.detail !== null) ? String(s.detail) : ""
        if (key === "pct") return (s.percentage !== undefined && s.percentage !== null) ? Number(s.percentage) : 0
        return (s.name !== undefined && s.name !== null) ? String(s.name) : ""
    }

    function stepAt(src, idx) {
        if (!src) return null
        var n = (typeof src.count === "number") ? src.count : (src.length || 0)
        var out = []
        for (var i = 0; i < n; ++i) {
            var it = (typeof src.get === "function") ? src.get(i) : src[i]
            if (it && it.show !== false && it.name) out.push(it)
        }
        return idx < out.length ? out[idx] : null
    }

    function countSteps(src) {
        if (!src) return 0
        var n = (typeof src.count === "number") ? src.count : (src.length || 0)
        var c = 0
        for (var i = 0; i < n; ++i) {
            var it = (typeof src.get === "function") ? src.get(i) : src[i]
            if (it && it.show !== false && it.name) c++
        }
        return c
    }

    // 供 delegate 用：只吃标量 rev 作依赖，真正的数组从 _stepsByIid 取（不参与依赖分析）
    function stepsOf(iid) {
        var v = page._stepsByIid[String(iid)]
        return v ? v : null
    }
    function stepFieldRev(rev, iid, idx, key) { return stepField(page.stepsOf(iid), idx, key) }
    function countStepsRev(rev, iid) { return countSteps(page.stepsOf(iid)) }

    function visibleSteps(src) {
        var out = []
        if (!src) return out
        var n = (typeof src.count === "number") ? src.count : (src.length || 0)
        for (var i = 0; i < n; ++i) {
            var it = (typeof src.get === "function") ? src.get(i) : src[i]
            if (it && it.show !== false && it.name) out.push(it)
        }
        return out
    }

    // 汇总
    property real totalSpeed: 0
    property real totalProgress: 0
    property int runningCount: 0
    property var cards: []
    property int tick: 0   // 每 400ms 自增，驱动卡片绑定重算（不重建 delegate，动画才不会被打断）
    property string remainText: "—"
    property var _doneAt: ({})
    property var _rowSig: ({})   // iid -> 上次写入的内容签名（内容未变就不 set）
    // ── 步骤快照（修 binding loop 用）──
    // steps 是 ListModel 的**数组角色**：每读一次就返回一个新数组，
    // 于是 delegate 里任何「绑定里调用 stepField(steps, ...)」都会被 QML 判成循环
    //（实测一轮整合包导入刷了 368 条 stepDetail binding loop）。
    // 修法：steps 不再作为绑定依赖，改存进这个普通 JS 表（不是 QML 属性，不参与依赖分析）；
    // delegate 只绑**标量** stepsRev，steps 内容一变就让 rev 变 → 绑定求值一次，不会循环。
    property var _stepsByIid: ({})
    property int _stepsRev: 0
    property var _fadeAt: ({})   // iid -> 失败态首次出现时间（用于延迟自动移除卡片）
    Timer {
        interval: 400; repeat: true
        // 页面隐藏时停表：没打开过进度页就不该发"安装完成"通知。
        // 只看宿主可见性：若同时读 page.visible（本项自身），Qt 会报 running 的 binding loop。
        running: page.parent !== null && page.parent.visible
        onTriggered: page.recalc()
    }
    // 行内容签名：只要任一字段变化就必须重写，
    // 包括 steps（步骤状态变化而数量不变时得通知 delegate）。
    function rowSignature(it) {
        return JSON.stringify([
            it.name, it.iconUrl, it.phase, it.progress, it.speed, it.eta,
            it.failed, it.error, it.canCancel, it.canRetry, it.steps
        ])
    }

    // 使用资源图标缓存，兼容服务端返回的 WebP 图标。
    property var _iconPaths: ({})
    function cardIconPath(url) {
        if (!url || !page.b) return ""
        if (/^(file|qrc):/i.test(url)) return url
        if (page._iconPaths[url] !== undefined) return page._iconPaths[url]
        var paths = page._iconPaths
        paths[url] = page.b.resolveIconUrl(url) || ""
        return paths[url]
    }
    Connections {
        target: page.b
        function onIconReady(url, localPath) {
            if (page._iconPaths[url] === undefined) return
            page._iconPaths[url] = localPath
            page.recalc()
        }
    }

    function recalc() {
        if (!b || !b.installCardsModel) return
        var m = b.installCardsModel
        if (!m.cardDataAt) return
        var list = [], dismiss = [], sp = 0, run = 0, prog = 0, eta = 0
        for (var i = 0; i < m.count; ++i) {
            var r = m.cardDataAt(i)
            if (!r || !r.iid) continue
            // 文件字节进度可能先达到 100%，校验回调随后才结束任务。
            var fileTask = String(r.iid).startsWith("mod:")
            var done = !r.failed && (r.progress || 0) >= 1 && (!fileTask || !r.canCancel)
            if (done) {
                if (!page._doneAt[r.iid]) {
                    page._doneAt[r.iid] = Date.now()
                    // 卡片名是文件名（.jar/.zip）时说明这是"下载"任务，措辞跟着变，
                    // 避免同一个动作一处说"下载完成"、一处说"安装完成"
                    var nm = r.name || qsTr("任务")
                    // 卡片名对整合包是「导入整合包：XXX」（动作+名字），
                    // 直接拿去拼 toast 会变成「导入整合包：XXX 安装完成」。先剥掉动作前缀。
                    var cleanNm = String(nm).replace(/^导入整合包[：:]\s*/, "")
                    var isFile = /\.(jar|zip|mrpack)$/i.test(cleanNm)
                    if (!fileTask && page.toast) page.toast.show(isFile ? qsTr("%1 下载完成").arg(cleanNm) : qsTr("%1 安装完成").arg(cleanNm), 2600, "success")
                    if (!fileTask && page.b.refreshInstalled) page.b.refreshInstalled()
                }
                // 完成态必须看得见：让卡片在 100% / "已完成" 停留 2.5s 再退场。
                // 之前 done 直接 continue —— 卡片会在同一轮（≤400ms）就被移出列表，
                // 用户永远看不到完成态（实测 dl-ui-17：进度刚跳到 100%，整页立刻变成"当前没有下载任务"）。
                if (Date.now() - page._doneAt[r.iid] > 2500) {
                    if (fileTask) dismiss.push(r.iid)
                    continue
                }
            } else if (page._doneAt[r.iid]) {
                // 同一版本第二次下载不再弹「下载完成」：_doneAt 以 iid 为键，而版本卡片的 iid 就是版本号，
                // 第一次完成写进去后没人清，第二次就会被当成「已播报」吞掉。卡片回到未完成态必须清标记。
                delete page._doneAt[r.iid]
            }
            // 失败 / 取消的卡片自动退场：给 3 秒让用户看清终态再 dismissCard；
            // 想立刻关的仍有卡片上的「关闭」按钮。
            var iidKey = String(r.iid)
            if (r.failed) {
                if (!page._fadeAt[iidKey]) {
                    page._fadeAt[iidKey] = Date.now()
                } else if (Date.now() - page._fadeAt[iidKey] > 3000) {
                    delete page._fadeAt[iidKey]
                    dismiss.push(r.iid)
                    continue
                }
            } else if (page._fadeAt[iidKey]) {
                // 重试后恢复为进行中：清掉计时，别把它关了
                delete page._fadeAt[iidKey]
            }
            list.push({
                // rev 每次 push 都换新值：set() 后 delegate 只重算一次步骤相关绑定
                rev: (page._stepsRev = page._stepsRev + 1),
                iid: r.iid, name: r.name || r.iid, phase: r.phase, iconUrl: page.cardIconPath(r.iconUrl || ""),
                progress: r.progress || 0, speed: r.speed || 0, eta: r.eta || 0,
                steps: (r.steps || []).map(function(s) {
                    return { name: s.name, detail: s.detail, status: s.status, percentage: s.percentage, show: s.show }
                }), failed: r.failed, error: r.error || "",
                // 已完成的卡片在滞留期内不许显示"取消"（后端对已完成任务仍然回 canCancel=true）
                canCancel: r.canCancel && !done, canRetry: r.canRetry
            })
            if (!r.failed) {
                // 完成态卡片停在 100%：总进度跟着到 100%，但不再计入"进行中/速度/剩余"
                prog = Math.max(prog, r.progress || 0)
                if (!done) {
                    run++
                    sp += (r.speed || 0)
                    eta = Math.max(eta, r.eta || 0)
                }
            }
        }
        // 遍历结束后再关闭终态卡片，避免后端移除行造成下一项被跳过。
        for (var j = 0; j < dismiss.length; ++j)
            if (page.b.dismissCard) page.b.dismissCard(dismiss[j])
        // 同步进 ListModel：已存在则原地 set（role 变化会通知 delegate），否则 append
        var seenIds = {}
        for (var n = 0; n < list.length; ++n) {
            var item = list[n]
            seenIds[item.iid] = true
            // 快照进表（供 delegate 用，见 _stepsByIid 注释）
            page._stepsByIid[String(item.iid)] = item.steps
            var row = -1
            for (var r = 0; r < cardModel.count; ++r) {
                if (cardModel.get(r).iid === item.iid) { row = r; break }
            }
            if (row < 0) {
                cardModel.append(item)
                page._rowSig[item.iid] = page.rowSignature(item)
            } else if (page._rowSig[item.iid] !== page.rowSignature(item)) {
                // 内容没变就不要 set：steps 是数组角色，每次 set() 都会通知全部角色、
                // 让 delegate 重算 steps 相关绑定（曾刷出上万条 stepDetail binding loop）。
                cardModel.set(row, item)
                page._rowSig[item.iid] = page.rowSignature(item)
            }
        }
        for (var d = cardModel.count - 1; d >= 0; --d) {
            var goneIid = cardModel.get(d).iid
            if (!seenIds[goneIid]) {
                cardModel.remove(d)
                // 这里**不能**清 _doneAt：完成态卡片退场后就走到这条分支，
                // 清了下一轮 recalc 会重新判定成"刚完成"→ 再弹一次 toast、再把卡片加回来，
                // 变成每 2.5 秒循环一次的鬼影。标记只在"卡片回到未完成态"时清（见上面的 else if）。
            }
        }
        page.totalSpeed = sp
        page.totalProgress = prog
        page.runningCount = run
        page.remainText = page.fmtEta(eta)
    }

    Component.onCompleted: {
        page.recalc()
        page.syncComponentSelection()
    }

    // 进度卡片的稳定模型：JS 数组每次替换会重建 delegate，动画被打断；ListModel 支持原地更新
    ListModel { id: cardModel }

    Rectangle { anchors.fill: parent; color: Theme.bg }

    // 顶部栏（与下载页同一高度/边距，避免切页跳动）
    Item {
        id: topBar
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: page.topH

        // 空白处拖动窗口（无边框窗口没有系统标题栏，必须显式请求系统接管移动）。
        // 放在子项最前面：后面的按钮 / 搜索框都盖在它上面，控件照常响应，只有空白区能走到这里。
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton
            onPressed: { if (backend) backend.beginWindowMove() }
        }

        Text {
            anchors.left: parent.left
            anchors.leftMargin: page.padH
            anchors.verticalCenter: parent.verticalCenter
            text: qsTr("下载进度")
            color: Theme.fg
            font.family: Theme.fontFamily
            font.pixelSize: 20
            font.weight: Font.Bold
        }
    }

    Item {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: topBar.bottom
        anchors.bottom: parent.bottom
        anchors.leftMargin: page.padH
        anchors.rightMargin: page.padR
        anchors.topMargin: 12

        // 顶部总览条
        Rectangle {
            id: sumBar
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: 76
            radius: 10
            color: Theme.bgCard2
            border.color: Theme.line2
            border.width: 1

            readonly property bool compactStats: width < 620

            // 三块统计各自固定宽度：速度/任务/剩余的数字变宽变窄都只发生在列内，
            // 列宽不参与布局，所以相邻列零位移（之前用 implicitWidth 的 Row，速度一变就互挤）。
            // 总进度列吃掉剩下的空间——它只随窗口宽度变化，与速度无关。
            Column {
                id: progCol
                anchors.left: parent.left
                anchors.leftMargin: 18
                anchors.right: statsRow.left
                anchors.rightMargin: sumBar.compactStats ? 12 : 36
                anchors.verticalCenter: parent.verticalCenter
                spacing: 4
                Text { text: qsTr("总进度"); color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 11 }
                Text {
                    width: parent.width
                    text: Math.round(page.totalProgress * 100) + "%"
                    color: Theme.fg
                    font.family: Theme.fontFamily
                    font.pixelSize: 22
                    font.weight: Font.Bold
                    horizontalAlignment: Text.AlignLeft
                    // 百分比变化时脉冲一下：大盘数字是这一页的"心跳"
                    SequentialAnimation on scale {
                        id: pctPulse
                        running: false
                        NumberAnimation { to: 1.06; duration: Theme.durPress; easing.type: Theme.easeStandard }
                        NumberAnimation { to: 1.0;  duration: Theme.durBase; easing.type: Theme.easeEnter }
                    }
                    Connections {
                        target: page
                        function onTotalProgressChanged() { pctPulse.restart() }
                    }
                }
                Rectangle {
                    width: parent.width
                    height: 3
                    radius: 2
                    color: Theme.bgCard
                    Rectangle {
                        width: Math.max(0, Math.min(1, page.totalProgress)) * parent.width
                        height: 3
                        radius: 2
                        color: Theme.accent
                    }
                }
            }

            Row {
                id: statsRow
                anchors.right: parent.right
                anchors.rightMargin: 18
                anchors.verticalCenter: parent.verticalCenter
                spacing: sumBar.compactStats ? 12 : 36

                // 固定列宽 + 数值 Text 固定 width 左对齐：数字长短只影响列内空白
                Column {
                    width: sumBar.compactStats ? 112 : 150
                    spacing: 4
                    Text { text: qsTr("总速度"); color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 11 }
                    Text {
                        width: parent.width
                        text: page.fmtSpeed(page.totalSpeed)
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: sumBar.compactStats ? 15 : 18
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                        horizontalAlignment: Text.AlignLeft
                    }
                }
                Column {
                    width: sumBar.compactStats ? 80 : 104
                    spacing: 4
                    Text { text: qsTr("任务"); color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 11 }
                    Text {
                        width: parent.width
                        text: qsTr("%1 进行中").arg(page.runningCount)
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: sumBar.compactStats ? 15 : 18
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                        horizontalAlignment: Text.AlignLeft
                    }
                }
                Column {
                    width: sumBar.compactStats ? 96 : 132
                    spacing: 4
                    Text { text: qsTr("剩余"); color: Theme.fg3; font.family: Theme.fontFamily; font.pixelSize: 11 }
                    Text {
                        width: parent.width
                        text: page.remainText
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: sumBar.compactStats ? 15 : 18
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                        horizontalAlignment: Text.AlignLeft
                    }
                }
            }
        }

        // 任务卡
        ListView {
            id: taskList
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: sumBar.bottom
            anchors.topMargin: 12
            anchors.bottom: parent.bottom
            clip: true
            spacing: 10
            boundsBehavior: Flickable.StopAtBounds
            onDraggingChanged: if (dragging) scrollToComponent.stop()
            model: cardModel
            delegate: Rectangle {
                id: tcard
                width: taskList.width
                // 入场：新任务卡从下方 12px + 0.98 缩放入位。
                // 卡片会随 400ms 轮询原地更新，所以用"第一次出现才播"的开关，不随数据刷新重播。
                property bool cardShown: false
                opacity: cardShown ? 1 : 0
                Behavior on opacity { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                scale: cardShown ? 1.0 : 0.98
                Behavior on scale { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                transform: Translate {
                    y: tcard.cardShown ? 0 : 12
                    Behavior on y { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }
                }
                Component.onCompleted: {
                    cardShown = true
                    choiceReveal = choosingComponents ? 1 : 0
                }
                // 高度只依赖 stepCount（计数），不依赖 cardSteps 数组，
                // 否则 height <-> cardSteps 会形成 binding loop，delegate 反复重建、动画被重置。
                // 失败态在进度条下方多一行错误文案，步骤列表的 topMargin
                // 从 8 变成 30（见 stepsCol），但旧公式里还写着 8 → 卡片少算 22px，
                // 底部按钮行直接压在最后一行步骤上（实测重叠）。
                // 这里必须跟 stepsCol 用同一个条件。
                readonly property bool choosingComponents: !isFailed && !!page.componentSelection.token
                                                           && page.componentSelection.cardId === cardIid
                readonly property bool hasActions: isFailed || cardCanCancel
                readonly property bool hasEta: !isFailed && pv < 1 && cardEta > 0
                readonly property bool hasFooter: hasActions || hasEta
                readonly property int stepTopMargin: isFailed ? 30 : 8
                readonly property int detailsHeight: (isFailed || stepCount > 0) ? stepTopMargin + stepCount * 23 : 0
                readonly property real normalBodyHeight: detailsHeight + (hasFooter ? (detailsHeight > 0 ? 12 : 8) + 30 + 12 : 14)
                property real choiceReveal: 0
                onChoosingComponentsChanged: if (cardShown) choiceReveal = choosingComponents ? 1 : 0
                Behavior on choiceReveal {
                    NumberAnimation {
                        duration: Theme.durSlow
                        easing.type: Theme.easeEnter
                        onRunningChanged: if (!running && tcard.choosingComponents)
                            settleComponentScroll.restart()
                    }
                }
                height: 59 + normalBodyHeight * (1 - choiceReveal) + (componentsPanel.implicitHeight + 24) * choiceReveal
                clip: true
                readonly property int stepsRev: rev
                readonly property int stepCount: page.countStepsRev(stepsRev, cardIid)
                radius: 10
                color: tcard.isFailed ? Theme.bgCard2 : Theme.bgCard2
                border.color: tcard.choosingComponents ? Theme.warn : (tcard.isFailed ? Theme.bgHover : Theme.line2)
                Behavior on border.color { ColorAnimation { duration: Theme.durBase } }
                border.width: 1

                // 角色名在 delegate 里直接可用（不是 model.xxx）。
                // 这里不再包一层 JS 对象：对象每次角色变化都会重建，
                // 与 height <- cardSteps.length 形成 binding loop，导致 delegate 反复刷新。
                readonly property bool isFailed: failed
                readonly property real pv: progress || 0
                readonly property real sp: speed || 0
                readonly property string ph: phase || ""
                readonly property string cardName: name || ""
                readonly property string cardIcon: iconUrl || ""
                readonly property string cardError: error || ""
                readonly property string cardIid: iid
                readonly property bool cardCanRetry: canRetry
                readonly property bool cardCanCancel: canCancel
                // 本卡自己的剩余时间。之前右下角直接绑 page.remainText（页面级最大值），
                // 多任务时每张卡都显示同一个数（实测：把 remainText 改成哨兵，卡片右下角同步变成哨兵）。
                readonly property real cardEta: eta || 0

                // 速度归零持续 1.2s 才算"停滞"（避免刚开始还没测速时闪一下流光）
                property bool stalled: false
                Timer {
                    id: stallTimer
                    interval: 1200
                    repeat: false
                    running: { var t = page.tick; return !tcard.isFailed && tcard.pv < 1 && tcard.sp <= 0 }
                    onTriggered: tcard.stalled = (!tcard.isFailed && tcard.pv < 1 && tcard.sp <= 0)
                }
                onSpChanged: if (tcard.sp > 0) tcard.stalled = false

                // 头部
                Rectangle {
                    id: icBox
                    x: 14
                    anchors.verticalCenter: headRow.verticalCenter
                    width: 30
                    height: 30
                    radius: 8
                    color: tcard.isFailed ? Qt.rgba(0.973, 0.443, 0.443, .06) : Theme.bgCard
                    border.color: tcard.isFailed ? Qt.rgba(0.973, 0.443, 0.443, .25) : Theme.bgInput
                    border.width: 1
                    Image {
                        id: resourceIcon
                        anchors.fill: parent
                        anchors.margins: 4
                        source: tcard.isFailed ? "" : tcard.cardIcon
                        fillMode: Image.PreserveAspectFit
                        asynchronous: true
                        visible: status === Image.Ready
                    }
                    SIcon {
                        anchors.centerIn: parent
                        visible: !resourceIcon.visible
                        name: tcard.isFailed ? "alert-triangle" : "box"
                        size: 15
                        color: tcard.choosingComponents ? Theme.warn : (tcard.isFailed ? Theme.dangerText : Theme.fg2)
                    }
                }
                Row {
                    id: headRow
                    anchors.left: icBox.right
                    anchors.leftMargin: 10
                    anchors.right: headRight.left
                    anchors.rightMargin: 12
                    anchors.top: parent.top
                    anchors.topMargin: 12
                    spacing: 0
                    Column {
                        spacing: 2
                        Text {
                            text: tcard.cardName
                            color: Theme.fg
                            font.family: Theme.fontFamily
                            font.pixelSize: 13
                            font.weight: Font.DemiBold
                        }
                        Text {
                            text: tcard.ph || (tcard.isFailed ? qsTr("部分失败") : (tcard.cardIid.startsWith("mod:") ? qsTr("下载中") : ""))
                            color: tcard.choosingComponents ? Theme.warn : (tcard.isFailed ? Theme.dangerText : Theme.fg3)
                            font.family: Theme.fontFamily
                            font.pixelSize: 11
                        }
                    }
                }
                Row {
                    id: headRight
                    anchors.right: parent.right
                    anchors.rightMargin: 14
                    anchors.verticalCenter: headRow.verticalCenter
                    spacing: 6
                    Text {
                        // 失败/取消不再伪造 "0 MB/s"：那读起来像"正在下但很慢"，
                        // 实际是已经停了。只报停在了百分之几，用户才知道还剩多少要补。
                        text: tcard.isFailed || tcard.choosingComponents || (!tcard.cardCanCancel && tcard.pv >= 1) ? (Math.round(tcard.pv * 100) + "%")
                              : (page.fmtSpeed(tcard.sp) + " · "
                                 + Math.round(tcard.pv * 100) + "%")
                        color: tcard.choosingComponents ? Theme.warn : (tcard.isFailed ? Theme.dangerText : Theme.accentText)
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                    }
                }

                // 总进度线（clip：流光只在轨道内走，越界部分被裁掉——"穿模"的根治手段）
                Rectangle {
                    id: bar
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: 14
                    anchors.rightMargin: 14
                    anchors.top: parent.top
                    anchors.topMargin: 56
                    height: 3
                    radius: 2
                    clip: true
                    color: Theme.bgCard
                    // 已填充段：流光放在**这一层里面**，所以它永远只出现在已经走过的区域，
                    // 不可能穿到未填充的轨道上（clip 就是"不穿模"的保证，不是靠算位置）。
                    Rectangle {
                        id: fillBar
                        width: Math.max(0, Math.min(1, tcard.pv)) * parent.width
                        height: 3
                        radius: 2
                        color: tcard.choosingComponents ? Theme.warn : (tcard.isFailed ? Theme.dangerText : Theme.accent)
                        clip: true
                        // 真实进度也要平滑地"走过去"，而不是每 400ms 跳一格
                        Behavior on width { NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeEnter } }

                        // Google 风格流光：整段下载期间一直跑，而不是只在停滞时闪一下。
                        // 宽度取自身宽度（父级），相位读页面级 flowPhase —— delegate 重建也不会打断。
                        Rectangle {
                            id: shine
                            visible: fillBar.width > 6 && !tcard.choosingComponents && !tcard.isFailed && (tcard.pv < 1)
                            width: Math.max(28, fillBar.width * 0.35)
                            height: parent.height
                            radius: height / 2
                            color: Theme.accentText
                            opacity: 0.5
                            x: -shine.width + page.flowPhase * (fillBar.width + shine.width)
                        }
                    }
                }

                // 普通进度内容、选择内容共享同一个卡片头部和进度线，交叉过渡时不重建任务卡。
                Item {
                    id: normalBody
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: bar.bottom
                    height: tcard.normalBodyHeight
                    visible: tcard.choiceReveal < 1
                    opacity: Math.max(0, 1 - 2 * tcard.choiceReveal)
                    enabled: !tcard.choosingComponents
                    clip: true

                    // 失败信息
                    Text {
                        visible: tcard.isFailed
                        anchors.left: parent.left
                        anchors.leftMargin: 14
                        anchors.right: parent.right
                        anchors.rightMargin: 14
                        anchors.top: parent.top
                        anchors.topMargin: 8
                        text: tcard.cardError.length > 0 ? tcard.cardError : qsTr("安装失败，可重试")
                        color: Theme.dangerText
                        font.family: Theme.fontFamily
                        font.pixelSize: 11
                        elide: Text.ElideRight
                    }

                    // 步骤列表
                    Column {
                        id: stepsCol
                        anchors.left: parent.left
                        anchors.leftMargin: 14
                        anchors.right: parent.right
                        anchors.rightMargin: 14
                        anchors.top: parent.top
                        anchors.topMargin: tcard.stepTopMargin
                        spacing: 0
                        Repeater {
                            // 步骤数必须动态：合并安装 = MC 4 步 + 加载器 3~4 步，写死 4 会把
                            // 加载器 / Fabric API 的步骤整段裁掉。
                            // 步骤数组只在重建步骤时改长度（下载热路径只改字段），delegate 不会反复重建；
                            // 转圈是 C++ 场景图 item，即使重建也不会打断动画。
                            model: page.countStepsRev(stepsRev, cardIid)
                            delegate: Item {
                                width: stepsCol.width
                                // 只绑原始值（字符串/数字），不绑对象：返回对象会让 QML 认为
                                // 每次求值都产生新值，触发 binding loop，delegate 反复刷新 → 动画重启。
                                readonly property string stepName: page.stepFieldRev(stepsRev, cardIid, index, "name")
                                readonly property string st: page.stepFieldRev(stepsRev, cardIid, index, "status")
                                readonly property string stepDetail: page.stepFieldRev(stepsRev, cardIid, index, "detail")
                                readonly property real stepPct: page.stepFieldRev(stepsRev, cardIid, index, "pct")
                                height: stepName.length > 0 ? 23 : 0
                                visible: stepName.length > 0
                                Item {
                                    id: dot
                                    width: 16
                                    height: 16
                                    anchors.verticalCenter: parent.verticalCenter

                                    // 待开始 / 完成：静态环（完成带对勾，不再用实心点，避免圆心偏移）
                                    Rectangle {
                                        visible: st !== "active"
                                        anchors.centerIn: parent
                                        width: 16
                                        height: 16
                                        radius: 8
                                        color: st === "completed" ? Qt.rgba(0.290, 0.871, 0.502, 0.12) : "transparent"
                                        border.color: st === "completed" ? Theme.ok : Theme.bgHover
                                        border.width: 1.5
                                    }

                                    // 不确定环：C++ 场景图 item（QQuickItem + QSGNode，见 src/ui_next/dl_spinner_item.cpp）。
                                    // 几何在 updatePaintNode 里重建，相位由节点自己的 16ms 定时器推进，
                                    // QML 侧没有任何逐帧绑定——卡片数据每 400ms 刷新、delegate 重建都打断不了它。
                                    DlSpinner {
                                        visible: st === "active"
                                        width: 16
                                        height: 16
                                        running: visible
                                        color: Theme.accent
                                        trackColor: Theme.bgHover
                                    }
                                }
                                Text {
                                    anchors.left: dot.right
                                    anchors.leftMargin: 9
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: stepName
                                    color: st === "completed" ? Theme.fg2 : (st === "active" ? Theme.fg : Theme.fg3)
                                    font.family: Theme.fontFamily
                                    font.pixelSize: 11
                                }
                                Text {
                                    anchors.right: parent.right
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: st === "completed" ? qsTr("完成") : (st === "active" ? (stepDetail.length > 0 ? stepDetail : (stepPct + "%")) : "")
                                    color: st === "active" ? Theme.accentText : Theme.fg3
                                    font.family: Theme.fontFamily
                                    font.pixelSize: 10
                                }
                            }
                        }
                    }

                    Text {
                        anchors.right: parent.right
                        anchors.rightMargin: 14
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: 18
                        visible: tcard.hasEta
                        text: page.fmtEta(tcard.cardEta)
                        color: Theme.fg3
                        font.family: Theme.fontFamily
                        font.pixelSize: 11
                    }

                    // 操作行
                    Row {
                        visible: tcard.hasActions
                        anchors.left: parent.left
                        anchors.leftMargin: 14
                        anchors.right: parent.right
                        anchors.rightMargin: 14
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: 12
                        spacing: 8
                        // 与登录页统一：SButton ghost + 直角(radius 2) + 图标；
                        // 取消是危险动作 → danger 红镶边（kind 1 / radius 2 / height 30，与登录页同规格）
                        SButton {
                            visible: tcard.isFailed && tcard.cardCanRetry
                            kind: 1
                            radius: 2
                            height: 30
                            width: 84
                            danger: true
                            iconName: "rotate-ccw"
                            text: qsTr("重试")
                            onClicked: if (page.b && page.b.retryVersionInstall)
                                           page.b.retryVersionInstall(tcard.cardIid)
                        }
                        SButton {
                            visible: tcard.cardCanCancel && !tcard.isFailed
                            kind: 1
                            radius: 2
                            height: 30
                            width: 84
                            danger: true
                            iconName: "x"
                            text: qsTr("取消")
                            onClicked: {
                                if (page.b && page.b.cancelVersionInstall)
                                    page.b.cancelVersionInstall(tcard.cardIid)
                                // 取消即销毁卡片（后端同步移除任务卡）：立刻收一轮
                                // 模型，不等 400ms 轮询，避免卡片/转圈滞留。
                                page.recalc()
                            }
                        }
                        // 失败/取消后的卡片必须能关掉：自动退场之外，这里再给一个立即关闭的入口，
                        // 走后端已有的 dismissCard(installId)。
                        SButton {
                            visible: tcard.isFailed
                            kind: 1
                            radius: 2
                            height: 30
                            width: 84
                            iconName: "x"
                            text: qsTr("关闭")
                            onClicked: if (page.b && page.b.dismissCard)
                                           page.b.dismissCard(tcard.cardIid)
                        }

                    }
                }

                ModpackComponentsPanel {
                    id: componentsPanel
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: 14
                    anchors.rightMargin: 14
                    anchors.top: bar.bottom
                    anchors.topMargin: 12
                    height: implicitHeight
                    visible: tcard.choiceReveal > 0
                    enabled: tcard.choosingComponents
                    opacity: Math.max(0, (tcard.choiceReveal - 0.25) / 0.75)
                    transform: Translate { y: (1 - tcard.choiceReveal) * 8 }
                    selection: page.componentDraft.cardId === tcard.cardIid ? page.componentDraft : ({})
                    selectedIndexes: page.selectedComponentIndexes
                    requiredExpanded: page.requiredComponentsExpanded
                    onIndexesEdited: (indexes) => page.selectedComponentIndexes = indexes
                    onRequiredExpandedEdited: (expanded) => {
                        page.requiredComponentsExpanded = expanded
                        settleComponentScroll.restart()
                    }
                    onConfirmed: (token, indexes) => {
                        if (page.importer && tcard.choosingComponents)
                            page.importer.confirmComponentSelection(token, indexes)
                    }
                    onCancelled: {
                        if (page.importer && tcard.choosingComponents) page.importer.cancelImport()
                        page.recalc()
                    }
                }
            }

            Text {
                anchors.centerIn: parent
                visible: cardModel.count === 0
                text: qsTr("当前没有下载任务")
                color: Theme.fg3
                font.family: Theme.fontFamily
                font.pixelSize: 13
            }
        }
    }
}
