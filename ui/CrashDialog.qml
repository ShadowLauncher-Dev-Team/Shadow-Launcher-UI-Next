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
    property bool exporting: false
    property string exportPath: ""
    property string statusHint: ""
    property bool exportFailed: false

    readonly property bool hasMore: bodyFlick.contentHeight > bodyFlick.height + 4
    // 开发期界面自检：--ui-crash-demo（可推断）/ --ui-crash-demo-unknown（标准说辞）
    readonly property bool demoRequested: Qt.application.arguments.indexOf("--ui-crash-demo") >= 0
                                          || Qt.application.arguments.indexOf("--ui-crash-demo-unknown") >= 0
    readonly property bool demoUnknown: Qt.application.arguments.indexOf("--ui-crash-demo-unknown") >= 0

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
        openAnim.restart()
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
        NumberAnimation { target: dlg; property: "reveal"; from: 0; to: 1; duration: Theme.durBase; easing.type: Theme.easeEnter }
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
        if (dlg.demoUnknown) {
            dlg.showNotice({
                noticeId: 9001, analyzing: false, runtime: true, isValid: true,
                gameVersion: "26.2", timestamp: now,
                type: "minecraft", filePath: "crash-reports/crash-2026-12-20_22.10.33-client.txt",
                exitSummary: "已退出（退出码 1）",
                reason: "Unexpected error while rendering an unknown modded block",
                possibleCauses: [], suggestions: [],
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
            if (!dlg.demoRequested || dlg.demoUnknown) return
            dlg.applyReport({
                noticeId: 9000, analyzing: false, runtime: true, isValid: true,
                gameVersion: "26.2", timestamp: new Date().toISOString(),
                type: "minecraft", filePath: "crash-reports/crash-2026-12-20_22.08.15-client.txt",
                exitSummary: "仍在运行（停在崩溃界面）",
                reason: "java.lang.OutOfMemoryError: Java heap space",
                possibleCauses: ["内存不足"],
                suggestions: ["内存不足！请在启动设置中增大内存分配，或关闭其他占用内存的程序后重试。"],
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
        width: Math.min(660, parent.width - 120)
        height: Math.min(layout.implicitHeight + 52, parent.height - 56)
        radius: Theme.rWin
        color: Theme.bgCard
        border.width: 1
        border.color: Theme.line2
        opacity: dlg.reveal
        scale: 0.97 + 0.03 * dlg.reveal
        antialiasing: true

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
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 26
            spacing: 0

            // ── 头部 ──
            RowLayout {
                Layout.fillWidth: true
                spacing: 14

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
                    Text {
                        id: statusTx
                        anchors.centerIn: parent
                        text: dlg.statusLabel()
                        color: dlg.statusFg()
                        font.family: Theme.fontFamily
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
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
                Layout.preferredHeight: Math.max(72, Math.min(bodyCol.implicitHeight, 420))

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
                        }
                    }
                }

                // 细滚动条：仅内容超出时显示
                Rectangle {
                    visible: dlg.hasMore
                    anchors.right: parent.right
                    anchors.rightMargin: -4
                    width: 3
                    radius: 1.5
                    color: Theme.line3
                    height: Math.max(24, bodyFlick.height * bodyFlick.height / Math.max(1, bodyFlick.contentHeight))
                    y: Math.max(0, Math.min(bodyFlick.height - height,
                          bodyFlick.contentY / Math.max(1, bodyFlick.contentHeight - bodyFlick.height) * (bodyFlick.height - height)))
                    opacity: 0.85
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

                Text {
                    Layout.fillWidth: true
                    text: dlg.exportStatusText()
                    color: dlg.exportFailed ? Theme.dangerText : Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                    elide: Text.ElideMiddle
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
