// SPDX-License-Identifier: AGPL-3.0-or-later
// 游戏运行中异常崩溃的模态提示窗口。
//
// 数据来源：
//   backend.gameCrashDetected(notice)      —— 检测到崩溃后立即弹出（analyzing=true，只有事实摘要）
//   backend.gameCrashAnalysisReady(report) —— 后台整理完报告后补齐可能原因与导出数据
//
// 交互：只能通过「好的」关闭；点击提示框外部、按 Esc 都不会关闭。
// 事实只陈述本次会话观测到的信息；无法推断原因时显示标准说辞，不猜测、不留空。
import QtQuick
import QtQuick.Layouts
import ShadowLauncher.Next

Item {
    id: dlg
    objectName: "crashDialog"
    z: 970
    property var b: null

    // 当前展示的报告（后端 QVariantMap）。读取一律经 rv()/listOf() 兜底，避免字段缺失时异常显示。
    property var report: ({})
    property string noticeKey: ""
    property bool analyzing: false
    property bool opened: false
    property bool closing: false
    property real reveal: 0
    // 分层入场：卡片（reveal）→ 正文 → 底部按钮；分析结果回来时单独淡入上浮
    property real contentIn: 1
    property real footerIn: 1
    property real inferenceIn: 1
    property bool exporting: false
    property string exportPath: ""
    property string statusHint: ""
    property bool exportFailed: false

    readonly property bool hasMore: bodyFlick.contentHeight > bodyFlick.height + 4
    // 卡片高度永远不超过窗口：正文最大高度随窗口高度收缩（190 = 卡片边距/标题/底栏固定高度）
    readonly property real maxBodyH: Math.max(48, Math.min(420, parent.height - 56 - 190))
    // 开发期界面自检：--ui-crash-demo（可推断）/ --ui-crash-demo-unknown（标准说辞）
    // --ui-crash-demo-many（大量可能原因，检查滚动与窗口边界）
    readonly property bool demoRequested: Qt.application.arguments.indexOf("--ui-crash-demo") >= 0
                                          || Qt.application.arguments.indexOf("--ui-crash-demo-unknown") >= 0
                                          || Qt.application.arguments.indexOf("--ui-crash-demo-many") >= 0
    readonly property bool demoUnknown: Qt.application.arguments.indexOf("--ui-crash-demo-unknown") >= 0
    readonly property bool demoMany: Qt.application.arguments.indexOf("--ui-crash-demo-many") >= 0

    visible: dlg.opened || dlg.closing

    // ── 数据读取与文案（全部容错） ──
    function rv(key, fallback) {
        var r = (dlg.report && typeof dlg.report === "object") ? dlg.report : ({})
        var v = r[key]
        if (v === undefined || v === null) return fallback === undefined ? "" : fallback
        var s = String(v)
        if (s.length === 0) return fallback === undefined ? "" : fallback
        return s
    }
    function listOf(key) {
        var r = (dlg.report && typeof dlg.report === "object") ? dlg.report : ({})
        var v = r[key]
        if (!v || typeof v.length !== "number") return []
        var out = []
        for (var i = 0; i < v.length; ++i) {
            if (v[i] === undefined || v[i] === null) continue
            var s = String(v[i])
            if (s.length > 0) out.push(s)
        }
        return out
    }
    function causes() {
        return dlg.analyzing ? [] : listOf("possibleCauses")
    }
    function advices() {
        return dlg.analyzing ? [] : listOf("suggestions")
    }
    function adviceAt(i) {
        var list = dlg.advices()
        return (i >= 0 && i < list.length) ? list[i] : ""
    }
    function detailAt(i) {
        if (dlg.analyzing || !dlg.report) return ""
        var list = dlg.report.causeDetails
        if (!list || typeof list.length !== "number" || i < 0 || i >= list.length) return ""
        var v = list[i]
        if (v === undefined || v === null) return ""
        return String(v)
    }
    function suspectedKeywords() {
        return dlg.analyzing ? [] : listOf("suspectedMods")
    }
    function fallbackText() {
        var s = dlg.analyzing ? "" : rv("inferenceFallback", "")
        return s.length > 0 ? s : qsTr("暂时无法从现有日志推断出明确原因，可导出完整报告进一步排查。")
    }
    function statusLabel() {
        if (dlg.analyzing) return qsTr("正在分析")
        return dlg.causes().length > 0 ? qsTr("可能原因") : qsTr("原因未知")
    }
    function statusBg() {
        if (dlg.analyzing) return Theme.warnSoft
        return dlg.causes().length > 0 ? Theme.accentSoft : Theme.bgHover
    }
    function statusFg() {
        if (dlg.analyzing) return Theme.warn
        return dlg.causes().length > 0 ? Theme.accentText : Theme.fg2
    }
    function fileName(p) {
        var s = String(p || "")
        var cut = Math.max(s.lastIndexOf("/"), s.lastIndexOf("\\"))
        return cut >= 0 ? s.substring(cut + 1) : s
    }
    function dirName(p) {
        var s = String(p || "")
        var cut = Math.max(s.lastIndexOf("/"), s.lastIndexOf("\\"))
        return cut > 0 ? s.substring(0, cut) : s
    }
    function fmtTime(s) {
        if (!s) return ""
        var d = new Date(String(s))
        if (isNaN(d.getTime())) return String(s)
        function p2(n) { return n < 10 ? "0" + n : "" + n }
        return d.getFullYear() + "-" + p2(d.getMonth() + 1) + "-" + p2(d.getDate())
               + " " + p2(d.getHours()) + ":" + p2(d.getMinutes()) + ":" + p2(d.getSeconds())
    }
    function reportRowValue() {
        var fp = rv("filePath", "")
        var t = rv("type", "")
        if (dlg.analyzing) return fp.length > 0 ? fileName(fp) : qsTr("正在查找…")
        if ((t === "minecraft" || t === "jvm") && fp.length > 0) return fileName(fp)
        if (t === "log") return qsTr("未生成（依据游戏日志）")
        return qsTr("未生成")
    }
    function factRows() {
        var rows = []
        var version = rv("gameVersion", "")
        if (version.length > 0) rows.push({ k: qsTr("游戏版本"), v: version })
        var ts = fmtTime(rv("timestamp", ""))
        if (ts.length > 0) rows.push({ k: qsTr("发生时间"), v: ts })
        var state = rv("exitSummary", "")
        if (state.length > 0) rows.push({ k: qsTr("进程状态"), v: state })
        rows.push({ k: qsTr("崩溃日志"), v: reportRowValue() })
        return rows
    }
    function reasonText() {
        return rv("reason", "")
    }
    function exportStatusText() {
        if (dlg.exportPath.length > 0) return qsTr("已导出：%1").arg(dlg.exportPath)
        if (dlg.statusHint.length > 0) return dlg.statusHint
        return ""
    }

    // ── 展示/更新/关闭 ──
    function showNotice(notice) {
        if (!notice || typeof notice !== "object") return
        dlg.report = notice
        dlg.noticeKey = (notice.noticeId === undefined || notice.noticeId === null)
                        ? "" : String(notice.noticeId)
        dlg.analyzing = notice.analyzing !== false
        dlg.exporting = false
        dlg.exportPath = ""
        dlg.statusHint = ""
        dlg.exportFailed = false
        dlg.closing = false
        dlg.opened = true
        dlg.reveal = 0
        dlg.contentIn = 0
        dlg.footerIn = 0
        dlg.inferenceIn = 1
        openAnim.restart()
        contentAnim.restart()
        footerAnim.restart()
        inferenceAnim.stop()
        bodyFlick.contentY = 0
        Qt.callLater(function() {
            bodyFlick.contentY = 0
            okBtn.forceActiveFocus()
        })
        console.info("[ui] crash dialog shown notice=" + dlg.noticeKey
                     + " analyzing=" + dlg.analyzing)
    }
    function applyReport(report) {
        if (!dlg.opened || dlg.closing) return
        if (!report || typeof report !== "object") return
        if (dlg.noticeKey.length > 0 && report.noticeId !== undefined
                && report.noticeId !== null && String(report.noticeId) !== dlg.noticeKey) {
            return
        }
        dlg.report = report
        dlg.analyzing = false
        dlg.inferenceIn = 0
        inferenceAnim.restart()
        if (dlg.exportFailed) {
            dlg.exportFailed = false
            dlg.statusHint = ""
        }
        console.info("[ui] crash dialog report ready notice=" + dlg.noticeKey
                     + " causes=" + dlg.causes().length
                     + " fallback=" + (dlg.causes().length === 0))
    }
    // 唯一关闭入口：底部「好的」按钮。
    function close() {
        if (!dlg.opened || dlg.closing) return
        dlg.closing = true
        if (dlg.b && dlg.b.acknowledgeCrashNotice) dlg.b.acknowledgeCrashNotice()
        closeAnim.restart()
    }
    function doExport() {
        if (!dlg.b || dlg.analyzing || dlg.exporting || dlg.exportPath.length > 0) return
        dlg.exporting = true
        dlg.exportFailed = false
        dlg.statusHint = ""
        var path = ""
        try {
            path = dlg.b.exportCrashLogs("")
        } catch (e) {
            path = ""
        }
        dlg.exporting = false
        if (path && String(path).length > 0) {
            dlg.exportPath = String(path)
            dlg.exportFailed = false
            dlg.statusHint = ""
            console.info("[ui] crash dialog exported path=" + dlg.exportPath)
        } else {
            dlg.exportPath = ""
            dlg.exportFailed = true
            dlg.statusHint = qsTr("导出失败")
            console.info("[ui] crash dialog export failed")
        }
    }
    function openExportFolder() {
        if (!dlg.b) return
        if (dlg.exportPath.length > 0) dlg.b.openPath(dlg.dirName(dlg.exportPath))
    }

    Keys.onEscapePressed: function(event) {
        // 明确不响应 Esc：只能由「好的」关闭。
        event.accepted = true
    }
    Keys.onPressed: function(event) {
        event.accepted = true
    }

    ParallelAnimation {
        id: openAnim
        NumberAnimation { target: dlg; property: "reveal"; from: 0; to: 1; duration: Theme.durSlow; easing.type: Theme.easeEnter }
    }
    SequentialAnimation {
        id: contentAnim
        PauseAnimation { duration: Theme.durFast }
        NumberAnimation { target: dlg; property: "contentIn"; from: 0; to: 1; duration: Theme.durSlow; easing.type: Theme.easeEnter }
    }
    SequentialAnimation {
        id: footerAnim
        PauseAnimation { duration: Theme.durBase }
        NumberAnimation { target: dlg; property: "footerIn"; from: 0; to: 1; duration: Theme.durSlow; easing.type: Theme.easeEnter }
    }
    NumberAnimation {
        id: inferenceAnim
        target: dlg
        property: "inferenceIn"
        from: 0
        to: 1
        duration: Theme.durSlow
        easing.type: Theme.easeEnter
    }
    ParallelAnimation {
        id: closeAnim
        NumberAnimation { target: dlg; property: "reveal"; to: 0; duration: Theme.durBase; easing.type: Theme.easeExit }
        onFinished: {
            dlg.opened = false
            dlg.closing = false
            console.info("[ui] crash dialog closed")
        }
    }

    Component.onCompleted: {
        if (!dlg.demoRequested) return
        var now = new Date().toISOString()
        if (dlg.demoMany) {
            // 压测夹具：用与真实规则一致的 18 个不同原因标题/建议，检查超长列表滚动与窗口边界。
            // 仅 --ui-crash-demo-many 使用，生产环境的可能原因全部来自 CrashDetector 实际命中的规则。
            var sampleCauses = [
                ["内存不足", "内存不足！请在启动设置中增大内存分配，或关闭其他占用内存的程序后重试。"],
                ["Java 版本过低", "游戏或模组需要更高版本的 Java，请安装与游戏版本匹配的 Java 后重试。"],
                ["Java 版本过高", "游戏（或加载器）与当前 Java 版本不兼容，请改用与游戏版本匹配的 Java 8 / 17 / 21。"],
                ["32 位 Java / 堆内存过大", "请安装 64 位 Java，或将分配内存调低（建议 4GB 以下）。"],
                ["系统内存不足", "请关闭其他占用内存的程序，或在启动设置中调低分配内存。"],
                ["显卡驱动异常", "请更新显卡驱动；双显卡环境请为 Java 指定高性能显卡。"],
                ["不支持 OpenGL", "请更新显卡驱动；虚拟机或远程桌面环境请启用 3D 加速。"],
                ["OpenGL 操作失败", "尝试关闭光影、降低资源包分辨率，或更新显卡驱动。"],
                ["资源包分辨率过高", "请更换分辨率更低的资源包或光影包。"],
                ["模组冲突", "请移除冲突的模组之一（见崩溃报告中的模组名称）。", "涉及模组：sodium 与 iris 冲突"],
                ["缺少必需模组", "请安装报告中所列的前置依赖模组。", "涉及模组：create 需要前置 flywheel"],
                ["Forge 缺少依赖", "请安装报告中列出的前置模组。", "依赖详情：geckolib"],
                ["重复模组", "请在 mods 文件夹中删除重复的模组文件。", "重复模组：sodium（sodium-fabric-0.6.0.jar）"],
                ["模组注入失败 (NoSuchMethodError)", "请更新或移除与游戏版本不兼容的模组。", "相关类：net.example.mod.ClientRenderer"],
                ["Mixin 注入失败", "请更新或移除注入失败的模组。", "涉及模组：jade"],
                ["配置文件加载失败", "请删除对应模组的配置文件（config 目录）后重试。", "涉及模组：create · 配置文件：create-client.toml"],
                ["游戏文件被修改", "请使用版本管理中的「校验/修复」功能修复游戏文件。"],
                ["Forge 安装不完整", "请删除该版本后重新安装 Forge。"]
            ]
            var manyCauses = []
            var manyAdvices = []
            var manyDetails = []
            for (var i = 0; i < sampleCauses.length; ++i) {
                manyCauses.push(sampleCauses[i][0])
                manyAdvices.push(sampleCauses[i][1])
                manyDetails.push(sampleCauses[i].length > 2 ? sampleCauses[i][2] : "")
            }
            dlg.showNotice({
                noticeId: 9002, analyzing: false, runtime: true, isValid: true,
                gameVersion: "26.3", timestamp: now,
                type: "minecraft", filePath: "crash-reports/crash-2026-12-20_23.50.14-client.txt",
                exitSummary: "已退出（退出码 -1）",
                reason: "java.lang.RuntimeException: many possible causes overflow check",
                possibleCauses: manyCauses, causeDetails: manyDetails, suggestions: manyAdvices,
                inferenceFallback: "暂时无法从现有日志推断出明确原因，可导出完整报告进一步排查。"
            })
        } else if (dlg.demoUnknown) {
            dlg.showNotice({
                noticeId: 9001, analyzing: false, runtime: true, isValid: true,
                gameVersion: "26.2", timestamp: now,
                type: "minecraft", filePath: "crash-reports/crash-2026-12-20_22.10.33-client.txt",
                exitSummary: "已退出（退出码 1）",
                reason: "Unexpected error while rendering an unknown modded block",
                possibleCauses: [], causeDetails: [], suggestions: [],
                suspectedMods: ["examplemod", "mysterylib"],
                inferenceFallback: "暂时无法从现有日志推断出明确原因，可导出完整报告进一步排查。"
            })
        } else {
            dlg.showNotice({
                noticeId: 9000, analyzing: true, runtime: true, isValid: true,
                gameVersion: "26.2", timestamp: now,
                type: "", filePath: "crash-reports/crash-2026-12-20_22.08.15-client.txt",
                exitSummary: "仍在运行（停在崩溃界面）",
                reason: "",
                possibleCauses: [], suggestions: [], inferenceFallback: ""
            })
            demoTimer.restart()
        }
    }
    Timer {
        id: demoTimer
        interval: 900
        onTriggered: {
            if (!dlg.demoRequested || dlg.demoUnknown || dlg.demoMany) return
            dlg.applyReport({
                noticeId: 9000, analyzing: false, runtime: true, isValid: true,
                gameVersion: "26.2", timestamp: new Date().toISOString(),
                type: "minecraft", filePath: "crash-reports/crash-2026-12-20_22.08.15-client.txt",
                exitSummary: "仍在运行（停在崩溃界面）",
                reason: "ModResolutionException: Found conflicting mods: sodium conflicts with iris",
                possibleCauses: ["模组冲突"],
                causeDetails: ["涉及模组：sodium 与 iris 冲突"],
                suggestions: ["模组冲突！请移除冲突的模组之一（见报告中的模组名称）。"],
                inferenceFallback: "暂时无法从现有日志推断出明确原因，可导出完整报告进一步排查。"
            })
        }
    }

    // 遮罩：拦住下层点击/滚轮；点击这里（提示框外部）不会关闭窗口。
    Rectangle {
        anchors.fill: parent
        color: Theme.dark ? Qt.rgba(0.02, 0.03, 0.05, 0.76 * dlg.reveal)
                          : Qt.rgba(0.06, 0.09, 0.14, 0.48 * dlg.reveal)
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
            onPressed: (mouse) => { mouse.accepted = true }
            onWheel: (wheel) => { wheel.accepted = true }
        }
    }

    Rectangle {
        id: card
        anchors.centerIn: parent
        anchors.verticalCenterOffset: (1.0 - dlg.reveal) * 14
        width: Math.min(660, Math.max(320, parent.width - 120))
        height: Math.min(layout.implicitHeight + 52, Math.max(220, parent.height - 56))
        radius: Theme.rWin
        color: Theme.bgCard
        border.width: 1
        border.color: Theme.line2
        clip: true
        opacity: dlg.reveal
        scale: 0.97 + 0.03 * dlg.reveal
        antialiasing: true
        // 分析完成时内容变高/变矮：卡片高度平滑跟随，始终不超过上面的上限
        Behavior on height {
            NumberAnimation { duration: Theme.durSlow; easing.type: Theme.easeStandard }
        }

        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
            onWheel: (wheel) => { wheel.accepted = false }
        }

        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 1
            height: 1
            radius: 1
            color: Theme.dark ? Qt.rgba(1, 1, 1, 0.04) : Qt.rgba(1, 1, 1, 0.6)
        }

        ColumnLayout {
            id: layout
            anchors.fill: parent
            anchors.margins: 26
            spacing: 0

            // ── 头部 ──
            RowLayout {
                Layout.fillWidth: true
                spacing: 14
                opacity: dlg.contentIn
                transform: Translate { y: (1.0 - dlg.contentIn) * 6 }

                Rectangle {
                    Layout.preferredWidth: 40
                    Layout.preferredHeight: 40
                    radius: Theme.rMd
                    color: Theme.dangerSoft
                    SIcon {
                        anchors.centerIn: parent
                        name: "alert-triangle"
                        color: Theme.dangerText
                        size: 19
                    }
                }

                Text {
                    Layout.fillWidth: true
                    text: qsTr("游戏崩溃了")
                    color: Theme.fg
                    font.family: Theme.fontFamily
                    font.pixelSize: 18
                    font.weight: Font.Bold
                    elide: Text.ElideRight
                }

                Rectangle {
                    implicitWidth: statusTx.implicitWidth + 20
                    implicitHeight: 24
                    radius: Theme.rSm
                    color: dlg.statusBg()
                    border.width: 1
                    border.color: Theme.line2
                    Behavior on color { ColorAnimation { duration: Theme.durBase; easing.type: Theme.easeStandard } }
                    Text {
                        id: statusTx
                        anchors.centerIn: parent
                        text: dlg.statusLabel()
                        color: dlg.statusFg()
                        font.family: Theme.fontFamily
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                        Behavior on color { ColorAnimation { duration: Theme.durBase; easing.type: Theme.easeStandard } }
                    }
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.topMargin: 16
                Layout.bottomMargin: 4
                height: 1
                color: Theme.line
            }

            // ── 正文（可滚动） ──
            Item {
                Layout.fillWidth: true
                Layout.topMargin: 8
                // 有上限：可能原因再多也只在框内滚动，绝不把卡片/窗口撑出屏幕
                Layout.preferredHeight: Math.max(48, Math.min(bodyCol.implicitHeight, dlg.maxBodyH))
                opacity: dlg.contentIn
                transform: Translate { y: (1.0 - dlg.contentIn) * 8 }

                Flickable {
                    id: bodyFlick
                    anchors.fill: parent
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    contentWidth: width
                    contentHeight: bodyCol.implicitHeight
                    interactive: contentHeight > height
                    flickableDirection: Flickable.VerticalFlick

                    Column {
                        id: bodyCol
                        width: bodyFlick.width - 10
                        spacing: 16

                        // ── 游戏崩溃事实说明 ──
                        Column {
                            width: bodyCol.width
                            spacing: 8
                            Text {
                                text: qsTr("游戏崩溃事实说明")
                                color: Theme.fg3
                                font.family: Theme.fontFamily
                                font.pixelSize: 11
                                font.weight: Font.DemiBold
                                font.letterSpacing: 1
                            }
                            Rectangle {
                                width: parent.width
                                height: factsCol.implicitHeight + 24
                                radius: Theme.rSm
                                color: Theme.bgCard2
                                border.width: 1
                                border.color: Theme.line

                                Column {
                                    id: factsCol
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.top: parent.top
                                    anchors.leftMargin: 12
                                    anchors.rightMargin: 12
                                    anchors.topMargin: 12
                                    spacing: 8

                                    Repeater {
                                        model: dlg.factRows()
                                        delegate: RowLayout {
                                            width: factsCol.width
                                            spacing: 10
                                            Text {
                                                Layout.preferredWidth: 68
                                                Layout.alignment: Qt.AlignTop
                                                text: modelData.k
                                                color: Theme.fg3
                                                font.family: Theme.fontFamily
                                                font.pixelSize: 11
                                            }
                                            Text {
                                                Layout.fillWidth: true
                                                Layout.alignment: Qt.AlignTop
                                                text: modelData.v
                                                color: Theme.fg
                                                font.family: Theme.fontFamily
                                                font.pixelSize: 12
                                                wrapMode: Text.Wrap
                                                lineHeight: 1.25
                                            }
                                        }
                                    }

                                    Text {
                                        width: factsCol.width
                                        visible: dlg.reasonText().length > 0
                                        text: dlg.reasonText()
                                        color: dlg.analyzing ? Theme.fg2 : Theme.dangerText
                                        font.family: "Consolas, Menlo, monospace"
                                        font.pixelSize: 12
                                        wrapMode: Text.Wrap
                                        lineHeight: 1.4
                                    }
                                }
                            }
                        }

                        // ── 可能原因推断 ──
                        Column {
                            width: bodyCol.width
                            spacing: 8
                            Text {
                                text: qsTr("可能原因推断")
                                color: Theme.fg3
                                font.family: Theme.fontFamily
                                font.pixelSize: 11
                                font.weight: Font.DemiBold
                                font.letterSpacing: 1
                            }

                            Rectangle {
                                width: parent.width
                                height: analyzingTx.implicitHeight + 24
                                visible: dlg.analyzing
                                radius: Theme.rSm
                                color: Theme.bgCard2
                                border.width: 1
                                border.color: Theme.line
                                Text {
                                    id: analyzingTx
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.verticalCenter: parent.verticalCenter
                                    anchors.leftMargin: 12
                                    anchors.rightMargin: 12
                                    text: qsTr("正在分析日志…")
                                    color: Theme.fg2
                                    font.family: Theme.fontFamily
                                    font.pixelSize: 12
                                    wrapMode: Text.Wrap
                                }
                            }

                            // 有明确证据：逐条列出可能原因与对应建议
                            Column {
                                width: parent.width
                                spacing: 12
                                visible: !dlg.analyzing && dlg.causes().length > 0
                                opacity: dlg.inferenceIn
                                transform: Translate { y: (1.0 - dlg.inferenceIn) * 8 }
                                Repeater {
                                    model: dlg.causes()
                                    delegate: Column {
                                        width: parent.width
                                        spacing: 4
                                        Row {
                                            width: parent.width
                                            spacing: 8
                                            Rectangle {
                                                width: 4
                                                height: 4
                                                color: Theme.warn
                                                anchors.verticalCenter: parent.verticalCenter
                                            }
                                            Text {
                                                width: parent.width - 12
                                                text: modelData
                                                color: Theme.fg
                                                font.family: Theme.fontFamily
                                                font.pixelSize: 13
                                                font.weight: Font.DemiBold
                                                wrapMode: Text.Wrap
                                            }
                                        }
                                        Text {
                                            x: 12
                                            width: parent.width - 12
                                            visible: text.length > 0
                                            text: dlg.detailAt(index)
                                            color: Theme.accentText
                                            font.family: Theme.fontFamily
                                            font.pixelSize: 12
                                            font.weight: Font.DemiBold
                                            wrapMode: Text.Wrap
                                            lineHeight: 1.4
                                        }
                                        Text {
                                            x: 12
                                            width: parent.width - 12
                                            visible: text.length > 0
                                            text: dlg.adviceAt(index)
                                            color: Theme.fg2
                                            font.family: Theme.fontFamily
                                            font.pixelSize: 12
                                            wrapMode: Text.Wrap
                                            lineHeight: 1.5
                                        }
                                    }
                                }
                            }

                            // 无法推断：只显示标准说辞
                            Rectangle {
                                width: parent.width
                                height: fallbackTx.implicitHeight + 24
                                visible: !dlg.analyzing && dlg.causes().length === 0
                                opacity: dlg.inferenceIn
                                transform: Translate { y: (1.0 - dlg.inferenceIn) * 8 }
                                radius: Theme.rSm
                                color: Theme.bgCard2
                                border.width: 1
                                border.color: Theme.line
                                Text {
                                    id: fallbackTx
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.verticalCenter: parent.verticalCenter
                                    anchors.leftMargin: 12
                                    anchors.rightMargin: 12
                                    text: dlg.fallbackText()
                                    color: Theme.fg2
                                    font.family: Theme.fontFamily
                                    font.pixelSize: 12
                                    wrapMode: Text.Wrap
                                    lineHeight: 1.5
                                }
                            }

                            // 没有明确规则依据时：堆栈关键词只作为不确定线索展示
                            Text {
                                width: parent.width
                                visible: !dlg.analyzing && dlg.causes().length === 0
                                         && dlg.suspectedKeywords().length > 0
                                text: dlg.suspectedKeywords().length > 0
                                      ? qsTr("疑似相关关键词（不保证）：%1").arg(dlg.suspectedKeywords().join(" · "))
                                      : ""
                                color: Theme.fg3
                                font.family: Theme.fontFamily
                                font.pixelSize: 11
                                wrapMode: Text.Wrap
                                lineHeight: 1.4
                                opacity: dlg.inferenceIn
                            }
                        }
                    }
                }

                // 细滚动条：仅内容超出时显示
                Rectangle {
                    anchors.right: parent.right
                    anchors.rightMargin: -4
                    width: 3
                    radius: 1.5
                    color: Theme.line3
                    height: Math.max(24, bodyFlick.height * bodyFlick.height / Math.max(1, bodyFlick.contentHeight))
                    y: Math.max(0, Math.min(bodyFlick.height - height,
                          bodyFlick.contentY / Math.max(1, bodyFlick.contentHeight - bodyFlick.height) * (bodyFlick.height - height)))
                    opacity: dlg.hasMore ? 0.85 : 0.0
                    Behavior on opacity {
                        NumberAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard }
                    }
                }
            }

            // ── 底部：整合导出 / 打开文件夹 / 好的 ──
            Rectangle {
                Layout.fillWidth: true
                Layout.topMargin: 14
                height: 1
                color: Theme.line
            }
            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 14
                spacing: 10
                opacity: dlg.footerIn
                transform: Translate { y: (1.0 - dlg.footerIn) * 6 }

                Text {
                    Layout.fillWidth: true
                    text: dlg.exportStatusText()
                    color: dlg.exportFailed ? Theme.dangerText : Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                    elide: Text.ElideMiddle
                    opacity: dlg.exportStatusText().length > 0 ? 1 : 0
                    Behavior on opacity {
                        NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeStandard }
                    }
                    Behavior on color {
                        ColorAnimation { duration: Theme.durBase; easing.type: Theme.easeStandard }
                    }
                }

                SButton {
                    kind: 1
                    radius: Theme.rMd
                    iconName: "download-cloud"
                    visible: dlg.exportPath.length === 0
                    fontPx: 13
                    iconPx: 14
                    Layout.preferredWidth: 116
                    Layout.minimumWidth: 116
                    Layout.maximumWidth: 116
                    Layout.preferredHeight: 40
                    Layout.minimumHeight: 40
                    Layout.maximumHeight: 40
                    text: dlg.exporting ? qsTr("正在导出…") : qsTr("整合导出")
                    dimmed: dlg.analyzing || dlg.exporting
                    onClicked: dlg.doExport()
                }
                SButton {
                    kind: 1
                    radius: Theme.rMd
                    iconName: "folder-open"
                    visible: dlg.exportPath.length > 0
                    opacity: dlg.exportPath.length > 0 ? 1 : 0
                    Behavior on opacity {
                        NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter }
                    }
                    fontPx: 13
                    iconPx: 14
                    Layout.preferredWidth: 116
                    Layout.minimumWidth: 116
                    Layout.maximumWidth: 116
                    Layout.preferredHeight: 40
                    Layout.minimumHeight: 40
                    Layout.maximumHeight: 40
                    text: qsTr("打开文件夹")
                    onClicked: dlg.openExportFolder()
                }
                SButton {
                    id: okBtn
                    kind: 0
                    radius: Theme.rMd
                    fontPx: 13
                    Layout.preferredWidth: 116
                    Layout.minimumWidth: 116
                    Layout.maximumWidth: 116
                    Layout.preferredHeight: 40
                    Layout.minimumHeight: 40
                    Layout.maximumHeight: 40
                    text: qsTr("好的")
                    onClicked: dlg.close()
                }
            }
        }
    }
}
