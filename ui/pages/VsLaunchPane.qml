// SPDX-License-Identifier: AGPL-3.0-or-later
// 版本设置 · 启动配置（定稿甲：单列块卡片）
//
// 一张卡 = 一个功能域：Java 环境 / JVM 参数 / 启动行为 / 游戏参数 / 命令。
// Java 独立选择，不受 JVM / 游戏参数的配置模式影响。
import QtQuick
import QtQuick.Controls.Basic
import ShadowLauncher.Next

Item {
    id: pane
    property string versionId: ""
    property var toast: null

    readonly property var b: (typeof backend !== "undefined") ? backend : null
    readonly property var s: b ? b.settings() : null

    // ── 本地镜像（避免绑定里反复跨 C++ 调用）──
    property int jvmMode: 0
    property int gameMode: 0
    property string jvmArgs: ""
    property string gameArgs: ""
    property int gcMode: 0
    property bool fullscreen: false
    property bool highPerfGpu: false
    property int priorityMode: 0     // 0=跟随全局 1=独立
    property int priorityValue: 1    // 0=高 1=正常 2=低
    property string autoJoin: ""
    property string winTitle: ""
    property string preCmd: ""
    property string postCmd: ""
    property var javaPlan: ({})
    readonly property var javaChoices: (javaPlan.choices || []).filter(entry => entry.compatible)
    readonly property var javaLabels: [qsTr("自动选择（优先版本内 Java）"), qsTr("跟随全局设置")]
        .concat(javaChoices.map(entry => (entry.bundled ? qsTr("版本内") + " · " : "")
            + "Java " + (entry.version || "") + "  " + entry.path))

    readonly property bool independent: pane.jvmMode === 1 || pane.gameMode === 1

    readonly property string mcVer: {
        if (pane.b && pane.b.versionDetails) {
            var arr = pane.b.versionDetails
            for (var i = 0; i < arr.length; ++i)
                if (arr[i] && arr[i].id === pane.versionId && arr[i].mcVersion) return arr[i].mcVersion
        }
        var dash = pane.versionId.indexOf("-")
        return dash > 0 ? pane.versionId.substring(0, dash) : ""
    }
    function refreshJava() {
        if (!pane.b || !pane.versionId) return
        pane.javaPlan = pane.b.versionJavaOptions(pane.versionId)
        const selected = pane.javaPlan.selected
        const index = pane.javaChoices.findIndex(entry => entry.path === selected)
        javaSelect.currentIndex = selected ? (index >= 0 ? index + 2 : -1)
                                           : (pane.javaPlan.global ? 1 : 0)
    }

    function chooseJava(mode, path) {
        if (!pane.s || pane.s.setVersionJavaChoice(pane.versionId, mode, path)) return
        pane.refreshJava()
        if (pane.toast) pane.toast.show(qsTr("指定的 Java 不可用"), -1, "error", true)
    }

    function load() {
        if (!pane.s) return
        var vid = pane.versionId
        pane.jvmMode = pane.s.versionJvmArgsMode(vid)
        pane.gameMode = pane.s.versionGameArgsMode(vid)
        pane.jvmArgs = pane.s.versionJvmArgs(vid)
        pane.gameArgs = pane.s.versionGameArgs(vid)
        pane.gcMode = pane.s.versionGcMode(vid)
        pane.fullscreen = pane.s.versionFullscreen(vid)
        pane.highPerfGpu = pane.s.versionHighPerfGpu(vid)
        pane.priorityMode = pane.s.versionProcessPriorityMode(vid)
        pane.priorityValue = pane.s.versionProcessPriority(vid)
        pane.autoJoin = pane.s.versionAutoJoinServer(vid)
        pane.winTitle = pane.s.versionWindowTitle(vid)
        pane.preCmd = pane.s.versionPreLaunchCommand(vid)
        pane.postCmd = pane.s.versionPostExitCommand(vid)
        pane.refreshJava()
    }

    // 首次载入时 load() 会把设置恢复进来：这一下不播高度动画，否则进入「启动配置」分区会看到
    // 「JVM 参数 / 游戏参数」卡从 0 长出来、下面几张卡整体下移。首帧之后才打开动画，
    // 用户自己切「独立配置 / 跟随全局」时才有 180ms 的展开收起。
    property bool laidOut: false
    onVersionIdChanged: if (pane.laidOut) pane.load()
    Component.onCompleted: {
        pane.load()
        Qt.callLater(function() { pane.laidOut = true })
    }

    Connections {
        target: pane.b
        ignoreUnknownSignals: true
        function onVersionLaunchSettingsChanged(vid) { if (vid === pane.versionId) pane.load() }
    }

    Connections {
        target: pane.s
        function onGameDirChanged() { pane.refreshJava() }
        function onJavaPathChanged() { pane.refreshJava() }
        function onVersionJavaChanged(vid) { if (vid === pane.versionId) pane.refreshJava() }
    }

    function switchMode(idx) {
        if (!pane.s) return
        var m = idx === 1 ? 1 : 0
        pane.s.setVersionJvmArgsMode(pane.versionId, m)
        pane.s.setVersionGameArgsMode(pane.versionId, m)
        pane.jvmMode = m
        pane.gameMode = m
    }

    Flickable {
        ScrollBar.vertical: SScrollBar {}
        anchors.fill: parent
        clip: true
        contentWidth: width
        contentHeight: col.implicitHeight + 56
        boundsBehavior: Flickable.StopAtBounds

        // 点内容空白处清焦点。必须挂在 Flickable 自己身上：
        // 页面根层收不到（这个 Flickable 铺满内容区、会吃掉 press），挂在子项上又会挡拖拽。
        // tap 与 drag 不冲突：只有按下抬起位置基本不变的点击才触发。
        TapHandler {
            onTapped: pane.forceActiveFocus()
        }

        Column {
            id: col
            x: 28
            y: 22
            width: Math.max(360, pane.width - 56)
            spacing: 16

            // ── 配置模式（整页只影响 JVM / 游戏参数两项）──
            SRow {
                width: col.width
                label: qsTr("配置模式")
                labelWidth: 96
                SSegmented {
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    width: 240
                    items: [qsTr("跟随全局设置"), qsTr("独立配置")]
                    currentIndex: pane.independent ? 1 : 0
                    onActivated: (i) => pane.switchMode(i)
                }
            }

            // ── Java 环境 ──
            SCard {
                width: col.width
                title: qsTr("Java 环境")

                SRow {
                    width: parent.width
                    label: qsTr("选择")
                    SSelect {
                        id: javaSelect
                        objectName: "versionJavaSelect"
                        anchors.left: parent.left
                        anchors.right: browseJava.left
                        anchors.rightMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        items: pane.javaLabels
                        fallback: pane.javaPlan.reason || qsTr("指定的 Java 不可用")
                        onActivated: (i) => {
                            if (!pane.s) return
                            const path = i >= 2 ? pane.javaChoices[i - 2].path : ""
                            pane.chooseJava(i === 0 ? 0 : i === 1 ? 3 : 2, path)
                        }
                    }
                    SButton {
                        id: browseJava
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        kind: 1
                        height: 32
                        radius: 2
                        text: qsTr("浏览")
                        onClicked: {
                            if (!pane.s) return
                            const path = pane.s.browseVersionJava()
                            if (path) pane.chooseJava(2, path)
                        }
                    }
                }
                SRow {
                    width: parent.width
                    label: pane.javaPlan.fallback ? qsTr("已回退") : qsTr("启动 Java")
                    SElidedText {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        fullText: pane.javaPlan.effective || qsTr("自动选择（启动时按版本匹配）")
                        elide: Text.ElideMiddle
                        color: pane.javaPlan.fallback ? Theme.warn : Theme.fg2
                        font.pixelSize: 12
                    }
                }
                SRow {
                    width: parent.width
                    label: qsTr("建议")
                    divider: false
                    SElidedText {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        fullText: "Java " + (pane.javaPlan.required || "—")
                                  + (pane.mcVer ? "     " + qsTr("游戏 %1").arg(pane.mcVer) : "")
                        color: Theme.fg
                        font.pixelSize: 12
                    }
                }
            }

            // ── JVM 参数 ──
            SCard {
                width: col.width
                title: qsTr("JVM 参数")
                // 跟随全局时这块什么都不生效，直接收起来，别摆一个灰框。
                // 收起/展开走高度动画：卡片高度本来就由内容隐式高度决定，clip 住内容就不会漏出来。
                height: pane.jvmMode === 1 ? implicitHeight : 0
                clip: true
                visible: height > 1
                Behavior on height {
                    enabled: pane.laidOut
                    NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter }
                }

                STextArea {
                    width: parent.width
                    areaHeight: 92
                    enabled: pane.independent
                    text: pane.jvmArgs
                    placeholder: pane.independent ? qsTr("留空则使用全局 JVM 参数") : qsTr("跟随全局设置时不生效")
                    onEdited: (t) => {
                        if (!pane.s || pane.jvmArgs === t) return
                        pane.s.setVersionJvmArgs(pane.versionId, t)
                        pane.jvmArgs = t
                    }
                }

                Row {
                    topPadding: 10
                    bottomPadding: 10
                    spacing: 8
                    SButton {
                        kind: 1
                        text: qsTr("G1GC 平衡")
                        enabled: pane.independent
                        onClicked: pane.applyPreset("-XX:+UseG1GC -XX:MaxGCPauseMillis=50")
                    }
                    SButton {
                        kind: 1
                        text: qsTr("ZGC 低延迟")
                        enabled: pane.independent
                        onClicked: pane.applyPreset("-XX:+UseZGC -XX:+ZGenerational")
                    }
                    SButton {
                        kind: 1
                        text: qsTr("清空")
                        enabled: pane.independent
                        onClicked: pane.applyPreset("")
                    }
                }
            }

            // ── 启动行为 ──
            SCard {
                width: col.width
                title: qsTr("启动行为")

                SRow {
                    width: parent.width
                    label: qsTr("GC 策略")
                    SSelect {
                        anchors.left: parent.left
                        anchors.verticalCenter: parent.verticalCenter
                        width: 220
                        items: [qsTr("跟随全局"), qsTr("ZGC 优先"), qsTr("仅 G1GC"), qsTr("不指定")]
                        currentIndex: pane.gcMode
                        onActivated: (i) => {
                            if (!pane.s) return
                            pane.s.setVersionGcMode(pane.versionId, i)
                            pane.gcMode = i
                        }
                    }
                }
                SRow {
                    width: parent.width
                    label: qsTr("全屏启动")
                    SSwitch {
                        anchors.left: parent.left
                        anchors.verticalCenter: parent.verticalCenter
                        checked: pane.fullscreen
                        onToggled: (v) => {
                            if (!pane.s) return
                            pane.s.setVersionFullscreenMode(pane.versionId, 1)
                            pane.s.setVersionFullscreen(pane.versionId, v)
                            pane.fullscreen = v
                        }
                    }
                }
                SRow {
                    width: parent.width
                    label: qsTr("高性能 GPU")
                    SSwitch {
                        anchors.left: parent.left
                        anchors.verticalCenter: parent.verticalCenter
                        checked: pane.highPerfGpu
                        onToggled: (v) => {
                            if (!pane.s) return
                            pane.s.setVersionHighPerfGpuMode(pane.versionId, 1)
                            pane.s.setVersionHighPerfGpu(pane.versionId, v)
                            pane.highPerfGpu = v
                        }
                    }
                }
                SRow {
                    width: parent.width
                    label: qsTr("进程优先级")
                    SSelect {
                        anchors.left: parent.left
                        anchors.verticalCenter: parent.verticalCenter
                        width: 220
                        // 后端语义：mode 0=跟随全局，1=用版本值（见 ShadowBackend::resolvedProcessPriority）
                        items: [qsTr("跟随全局"), qsTr("高"), qsTr("正常"), qsTr("低")]
                        currentIndex: pane.priorityMode === 0 ? 0 : 1 + pane.priorityValue
                        onActivated: (i) => {
                            if (!pane.s) return
                            if (i === 0) {
                                pane.s.setVersionProcessPriorityMode(pane.versionId, 0)
                                pane.priorityMode = 0
                            } else {
                                pane.s.setVersionProcessPriorityMode(pane.versionId, 1)
                                pane.s.setVersionProcessPriority(pane.versionId, i - 1)
                                pane.priorityMode = 1
                                pane.priorityValue = i - 1
                            }
                        }
                    }
                }
                SRow {
                    width: parent.width
                    label: qsTr("自动进服")
                    SInput {
                        anchors.left: parent.left
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.min(300, parent.width)
                        text: pane.autoJoin
                        placeholder: qsTr("留空则不自动进服")
                        onEdited: (t) => {
                            if (!pane.s || pane.autoJoin === t) return
                            pane.s.setVersionAutoJoinServer(pane.versionId, t)
                            pane.autoJoin = t
                        }
                    }
                }
                SRow {
                    width: parent.width
                    label: qsTr("窗口标题")
                    divider: false
                    SInput {
                        anchors.left: parent.left
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.min(300, parent.width)
                        text: pane.winTitle
                        placeholder: qsTr("留空则用游戏默认标题")
                        onEdited: (t) => {
                            if (!pane.s || pane.winTitle === t) return
                            pane.s.setVersionWindowTitleMode(pane.versionId, 1)
                            pane.s.setVersionWindowTitle(pane.versionId, t)
                            pane.winTitle = t
                        }
                    }
                }
            }

            // ── 游戏参数 ──
            SCard {
                width: col.width
                title: qsTr("游戏参数")
                height: pane.gameMode === 1 ? implicitHeight : 0
                clip: true
                visible: height > 1
                Behavior on height {
                    enabled: pane.laidOut
                    NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeEnter }
                }
                STextArea {
                    width: parent.width
                    areaHeight: 48
                    enabled: pane.independent
                    text: pane.gameArgs
                    placeholder: pane.independent ? qsTr("留空则使用全局游戏参数") : qsTr("跟随全局设置时不生效")
                    onEdited: (t) => {
                        if (!pane.s || pane.gameArgs === t) return
                        pane.s.setVersionGameArgs(pane.versionId, t)
                        pane.gameArgs = t
                    }
                }
            }

            // ── 命令 ──
            SCard {
                width: col.width
                title: qsTr("命令")
                SRow {
                    width: parent.width
                    rowHeight: 76
                    label: qsTr("启动前")
                    STextArea {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        areaHeight: 48
                        text: pane.preCmd
                        placeholder: qsTr("留空则不执行")
                        onEdited: (t) => {
                            if (!pane.s || pane.preCmd === t) return
                            pane.s.setVersionPreLaunchMode(pane.versionId, 1)
                            pane.s.setVersionPreLaunchCommand(pane.versionId, t)
                            pane.preCmd = t
                        }
                    }
                }
                SRow {
                    width: parent.width
                    rowHeight: 76
                    label: qsTr("退出后")
                    divider: false
                    STextArea {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        areaHeight: 48
                        text: pane.postCmd
                        placeholder: qsTr("留空则不执行")
                        onEdited: (t) => {
                            if (!pane.s || pane.postCmd === t) return
                            pane.s.setVersionPostExitMode(pane.versionId, 1)
                            pane.s.setVersionPostExitCommand(pane.versionId, t)
                            pane.postCmd = t
                        }
                    }
                }
            }
        }
    }

    function applyPreset(text) {
        if (!pane.s) return
        pane.s.setVersionJvmArgs(pane.versionId, text)
        pane.jvmArgs = text
        if (pane.toast) pane.toast.show(text.length > 0 ? qsTr("已套用预设") : qsTr("已清空 JVM 参数"))
    }
}
