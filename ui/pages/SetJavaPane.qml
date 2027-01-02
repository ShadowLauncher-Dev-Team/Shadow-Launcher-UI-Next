// SPDX-License-Identifier: AGPL-3.0-or-later
// Java 与内存：当前 Java / 重新扫描 / 已检测列表（可切换、手动项可删，含"自动选择"）/ 内存双滑块
//
// 多 Java（2026-12-03）：列表 = 手动添加的外部 Java（排前面、可删）+ 扫描发现的（可切换）。
// 手动项存在 QSettings 的 java/userPaths，重启后仍在；「删除」只对手动项出现 ——
// 扫描项删了下次扫描还会回来，所以后端会明确拒绝（见 removeJavaPath）。
import QtQuick
import ShadowLauncher.Next

Item {
    id: pane
    property var toast: null
    // 扫描期间点亮壳的顶部光条。由 javaScanFinished 复位 —— 扫描是异步的，
    // 点完立刻置 false 会让光条一闪而过、而实际还在扫（影报的"光条一直在动"）。
    property bool busy: false

    readonly property var b: (typeof backend !== "undefined") ? backend : null
    readonly property var s: (pane.b ? pane.b.settings() : null)

    property var javaList: []
    property var mem: ({})

    // 是否处于"自动选择"（没有手动指定 Java）
    readonly property bool autoMode: pane.s ? (pane.s.javaPath.length === 0) : true

    function refreshJavaList() {
        if (!pane.s) { pane.javaList = []; return }
        pane.javaList = pane.s.availableJavaList()
    }
    function refreshMemory() {
        if (!pane.s) return
        pane.mem = pane.s.getMemoryStatus()
    }
    // 失败原因来自后端 lastJavaError()：校验失败（不是 64 位 / 读不到版本）必须让用户看见，
    // 不能只是列表没变化。
    function reportError() {
        if (!pane.s) return
        var err = pane.s.lastJavaError()
        if (err && err.length > 0 && pane.toast)
            pane.toast.show(err, 3200, "warning", true)
    }
    // 文件名（列表行右侧的二次确认/提示用；只取末段，别把整条路径塞进 toast）
    function fileNameOf(p) {
        var s = String(p || "")
        var i = Math.max(s.lastIndexOf("/"), s.lastIndexOf("\\"))
        return i >= 0 ? s.substring(i + 1) : s
    }

    // ── 删除 / 选择都必须走**页面级**函数，不能直接写在 Repeater delegate 里 ──
    // 后端删完会同步 emit javaPathChanged → refreshJavaList() 重建 model →
    // 当前 delegate 当场销毁，delegate 里后续的 JS 就落在已销毁对象上（实测会报
    // TypeError 或静默不执行，toast 不弹）。页面根对象不会销毁，逻辑放这儿最安全。
    function removeJava(target, label, wasCurrent) {
        if (!pane.s) return
        var ok = pane.s.removeJavaPath(target)
        if (ok) {
            if (pane.toast) {
                pane.toast.show(wasCurrent
                    ? qsTr("已移除 %1，当前改为自动选择").arg(label)
                    : qsTr("已移除 %1").arg(label), 2200, "info", true)
            }
        } else {
            pane.reportError()
        }
        pane.refreshJavaList()
    }

    function selectJava(target) {
        if (!pane.s) return
        if (!pane.s.selectJavaByPath(target)) pane.reportError()
        pane.refreshJavaList()
    }

    Component.onCompleted: {
        refreshJavaList()
        refreshMemory()
        // 首次进来时后台可能正在扫：直接读实际状态，别假定空闲
        pane.busy = pane.s ? pane.s.isJavaScanning() : false
    }

    Connections {
        target: pane.s
        ignoreUnknownSignals: true
        function onJavaPathChanged() { pane.refreshJavaList() }
        function onMemorySettingsChanged() { pane.refreshMemory() }
        // 扫描真正结束才复位：结果写进缓存后要重新读一次列表
        function onJavaScanFinished() {
            pane.busy = false
            pane.refreshJavaList()
            console.info("[ui] javaScanFinished: busy=false, 列表=" + pane.javaList.length)
        }
    }

    Flickable {
        id: flick
        anchors.fill: parent
        clip: true
        contentWidth: width
        contentHeight: col.height + 60
        interactive: contentHeight > height
        boundsBehavior: Flickable.StopAtBounds

        TapHandler { onTapped: pane.forceActiveFocus() }

        Column {
            id: col
            x: 40
            y: 4
            width: Math.min(900, flick.width - 80)
            spacing: 26

            SetGroup {
                width: parent.width
                title: qsTr("Java 运行时")

                SetRow {
                    width: parent.width
                    minHeight: 62
                    label: qsTr("当前 Java")
                    desc: pane.autoMode
                          ? qsTr("自动选择：启动时按版本需要的 Java 主版本匹配")
                          : (pane.s ? pane.s.javaPath : "")

                    // 版本徽标：26 高、圆角 6，与项目里其它 badge 一致；旁边是 32 高的按钮，
                    // 再矮一点夹在中间就显得又小又扁。
                    Rectangle {
                        anchors.verticalCenter: parent.verticalCenter
                        height: 26
                        width: javaTag.implicitWidth + 26
                        radius: 6
                        color: pane.autoMode ? Theme.bgCard
                                             : ((pane.s && pane.s.javaReady) ? Theme.bgCard2 : Theme.warn)
                        border.width: 1
                        border.color: pane.autoMode ? Theme.line2
                                                    : ((pane.s && pane.s.javaReady) ? Theme.bgHover : Theme.warn)
                        Row {
                            anchors.centerIn: parent
                            spacing: 7
                            Rectangle {
                                width: 6; height: 6; radius: 3
                                anchors.verticalCenter: parent.verticalCenter
                                visible: !pane.autoMode
                                color: (pane.s && pane.s.javaReady) ? Theme.ok : Theme.warn
                            }
                            Text {
                                id: javaTag
                                anchors.verticalCenter: parent.verticalCenter
                                text: pane.autoMode
                                      ? qsTr("自动")
                                      : ((pane.s && pane.s.javaReady)
                                         ? qsTr("Java %1").arg(pane.s.javaMajor) : qsTr("未就绪"))
                                color: pane.autoMode ? Theme.fg2
                                                     : ((pane.s && pane.s.javaReady) ? Theme.ok : Theme.warn)
                                font.family: Theme.fontFamily
                                font.pixelSize: 12
                            }
                        }
                    }

                    // 添加外部 Java：**追加**到下面的列表，不再覆盖唯一路径。
                    // 图标用现有的 folder-plus（项目图标一律取 icons/lucide，禁 emoji）。
                    SButton {
                        kind: 1
                        radius: 2
                        height: 32
                        text: qsTr("添加")
                        iconName: "folder-plus"
                        enabled: !pane.busy
                        onClicked: {
                            if (!pane.s) return
                            // 后端 browseJava()：选文件 → 校验（文件 / 主版本 / 64 位）
                            // → 同 bin 目录去重 → 追加进手动列表并切换；返回该路径（空=取消/失败）
                            var added = pane.s.browseJava()
                            if (added && added.length > 0) {
                                pane.refreshJavaList()
                                if (pane.toast) pane.toast.show(qsTr("已添加并切换到 %1").arg(pane.fileNameOf(added)), 2000)
                            } else {
                                pane.reportError()
                            }
                        }
                    }
                }

                SetRow {
                    width: parent.width
                    divider: false
                    label: qsTr("重新扫描")
                    desc: pane.busy
                          ? qsTr("正在扫描常见安装目录与 PATH…")
                          : qsTr("扫描常见的 Java 安装位置；扫描不会自动改动你当前的选择")
                    SButton {
                        kind: 1
                        radius: 2
                        height: 32
                        text: pane.busy ? qsTr("扫描中") : qsTr("重新扫描")
                        enabled: !pane.busy
                        onClicked: {
                            if (!pane.s) return
                            if (pane.s.isJavaScanning()) return   // 已在扫描：不会再有 finished，别把 busy 卡住
                            pane.busy = true
                            console.info("[ui] 重新扫描：busy=true")
                            // 异步：真正的复位在 onJavaScanFinished
                            pane.s.scanJavaInstallations()
                        }
                    }
                }
            }

            SetGroup {
                width: parent.width
                title: qsTr("Java 选择")

                // 「自动选择」置顶：手动指定过任何一个 Java 之后，
                // 仍然要有入口回到"让启动器自己挑"。
                Item {
                    id: autoRow
                    width: col.width
                    height: 52

                    Rectangle {
                        anchors.fill: parent
                        anchors.leftMargin: 1
                        anchors.rightMargin: 1
                        anchors.topMargin: 1
                        // SetGroup 的 clip 只按矩形裁剪，选中背景需贴合卡片内侧圆角。
                        topLeftRadius: Theme.rMd - 1
                        topRightRadius: Theme.rMd - 1
                        color: pane.autoMode ? Theme.accentSoft : "transparent"
                        Behavior on color {
                            ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard }
                        }
                    }

                    Rectangle {
                        anchors.left: parent.left
                        anchors.leftMargin: 18
                        anchors.verticalCenter: parent.verticalCenter
                        width: 34
                        height: 22
                        radius: 6
                        color: pane.autoMode ? Theme.accentSoft : Theme.bgCard
                        SIcon {
                            anchors.centerIn: parent
                            name: "zap"
                            size: 12
                            color: pane.autoMode ? Theme.accentText : Theme.fg3
                        }
                    }

                    Text {
                        anchors.left: parent.left
                        anchors.leftMargin: 62
                        anchors.right: parent.right
                        anchors.rightMargin: 18
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("自动选择（推荐）— 按每个版本需要的 Java 主版本匹配")
                        elide: Text.ElideRight
                        color: pane.autoMode ? Theme.fg : Theme.fg2
                        font.family: Theme.fontFamily
                        font.pixelSize: 13
                    }

                    Rectangle {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: 1
                        anchors.rightMargin: 1
                        anchors.bottom: parent.bottom
                        height: 1
                        color: Theme.line
                    }

                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        enabled: !pane.busy && !pane.autoMode
                        onClicked: {
                            if (!pane.s) return
                            pane.s.useAutoJava()
                            pane.refreshJavaList()
                        }
                    }
                }

                Repeater {
                    model: pane.javaList

                    Item {
                        id: jrow
                        width: col.width
                        height: 52
                        // 用后端给的 current 标记（后端按归一化路径比较，大小写/斜杠不会误判）；
                        // 退回到路径比较是为了兼容旧后端返回的字段缺失。
                        readonly property bool cur: !pane.autoMode && pane.s
                                                   && ((modelData.current !== undefined)
                                                       ? modelData.current === true
                                                       : pane.s.javaPath === modelData.path)
                        readonly property bool manual: modelData.manual === true
                        readonly property bool last: index === pane.javaList.length - 1

                        Rectangle {
                            anchors.fill: parent
                            anchors.leftMargin: 1
                            anchors.rightMargin: 1
                            anchors.bottomMargin: jrow.last ? 1 : 0
                            bottomLeftRadius: jrow.last ? Theme.rMd - 1 : 0
                            bottomRightRadius: jrow.last ? Theme.rMd - 1 : 0
                            color: jrow.cur ? Theme.accentSoft : "transparent"
                            Behavior on color {
                                ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard }
                            }
                        }

                        Rectangle {
                            anchors.left: parent.left
                            anchors.leftMargin: 18
                            anchors.verticalCenter: parent.verticalCenter
                            width: 34
                            height: 22
                            radius: 6
                            color: jrow.cur ? Theme.accentSoft : Theme.bgCard
                            Text {
                                anchors.centerIn: parent
                                text: modelData.major
                                color: jrow.cur ? Theme.accentText : Theme.fg3
                                font.family: Theme.fontFamily
                                font.pixelSize: 11
                            }
                        }

                        // 路径：右侧要给「手动」标记和删除按钮留位置，否则长路径会压到按钮下面
                        Text {
                            anchors.left: parent.left
                            anchors.leftMargin: 62
                            anchors.right: jrow.manual ? manualTag.left : parent.right
                            anchors.rightMargin: jrow.manual ? 10 : 18
                            anchors.verticalCenter: parent.verticalCenter
                            text: modelData.path
                            elide: Text.ElideMiddle
                            color: jrow.cur ? Theme.fg : Theme.fg2
                            font.family: "Consolas"
                            font.pixelSize: 12
                        }

                        // 「手动」标记：让用户一眼看出这条是自己加的（扫描出来的删不掉，手动项可以删）
                        Text {
                            id: manualTag
                            anchors.right: jrow.manual ? delBtn.left : parent.right
                            anchors.rightMargin: jrow.manual ? 8 : 18
                            anchors.verticalCenter: parent.verticalCenter
                            visible: jrow.manual
                            width: visible ? implicitWidth : 0
                            text: qsTr("手动")
                            color: Theme.fg3
                            font.family: Theme.fontFamily
                            font.pixelSize: 11
                        }

                        // 删除：只对手动项出现。扫描项没有删除按钮 ——
                        // 删了下次扫描还会回来，后端也会明确拒绝（见 removeJavaPath）。
                        Item {
                            id: delBtn
                            anchors.right: parent.right
                            anchors.rightMargin: 12
                            anchors.verticalCenter: parent.verticalCenter
                            width: 28
                            height: 28
                            visible: jrow.manual
                            enabled: !pane.busy
                            // 必须压在同行的整行 MouseArea 之上：那个 MouseArea 铺满整行、
                            // 声明在后 → 默认盖住这里，删除按钮会点不中（只切到别的 Java）。
                            z: 2

                            Rectangle {
                                anchors.fill: parent
                                radius: Theme.rSm
                                color: delHover.containsMouse ? Theme.bgHover : "transparent"
                                Behavior on color {
                                    ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard }
                                }
                                SIcon {
                                    anchors.centerIn: parent
                                    name: "trash-2"
                                    size: 13
                                    color: delHover.containsMouse ? Theme.dangerText : Theme.fg3
                                }
                                MouseArea {
                                    id: delHover
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    // enabled 必须落在 MouseArea 上：Item 的 enabled 不会传递给子项，
                                    // 挂在 delBtn 上看着禁用、实际照样能点（本项目踩过）。
                                    enabled: !pane.busy
                                    cursorShape: Qt.PointingHandCursor
                                    // 先停掉列表行自己的点击区（否则同一次点击会先切换再删）
                                    onClicked: {
                                        // 实参在 delegate 还活着时就算好（modelData / jrow.cur
                                        // 在删除后都不可再用），真正的逻辑交给页面级函数。
                                        pane.removeJava(modelData.path,
                                                        pane.fileNameOf(modelData.path),
                                                        jrow.cur)
                                    }
                                }
                            }
                        }

                        Rectangle {
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.leftMargin: 1
                            anchors.rightMargin: 1
                            anchors.bottom: parent.bottom
                            height: 1
                            color: Theme.line
                            visible: !jrow.last
                        }

                        MouseArea {
                            anchors.fill: parent
                            cursorShape: Qt.PointingHandCursor
                            enabled: !pane.busy && !jrow.cur
                            onClicked: {
                                // 按**路径**选而不是按下标：一次扫描刷新就可能让下标位移，
                                // 按路径选永远选不到别的 Java（后端也会返回是否成功）。
                                pane.selectJava(modelData.path)
                            }
                        }
                    }
                }

                // 列表为空时的说明。必须显式 visible —— 高度为 0 的 Item 不裁剪子项，
                // 否则 Text 会照画出来压住第一行。
                Item {
                    width: col.width
                    visible: pane.javaList.length === 0
                    height: visible ? 52 : 0

                    Text {
                        anchors.left: parent.left
                        anchors.leftMargin: 18
                        anchors.verticalCenter: parent.verticalCenter
                        text: pane.busy ? qsTr("正在扫描…") : qsTr("还没有检测结果：点「重新扫描」扫描系统，或点「添加」指定一个外部 Java")
                        color: Theme.fg3
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                    }
                }
            }

            // 多 Java 的说明：手动项（可删、重启后仍在）与扫描项（可切换、不可删）的区别，
            // 不在界面上说清的话，用户会问「为什么这一行没有删除按钮」。
            SetNote {
                width: parent.width
                kind: "info"
                icon: "info"
                text: qsTr("「手动」是你自己添加的外部 Java，重启后仍在、可以删除；不带标记的是扫描发现的安装，只能切换。删除当前正在使用的那一项会自动回退到「自动选择」。")
            }

            SetGroup {
                width: parent.width
                title: qsTr("内存分配")

                SetRow {
                    width: parent.width
                    label: qsTr("自动分配")
                    desc: qsTr("按模组数与物理内存估算（建议开；大型整合包手动设定很容易设小）")
                    SSwitch {
                        checked: pane.s ? pane.s.autoMemoryEnabled : true
                        onToggled: (c) => { if (pane.s) pane.s.setAutoMemoryEnabled(c) }
                    }
                }

                SetRow {
                    width: parent.width
                    label: qsTr("最小内存")
                    desc: qsTr("JVM 起始堆大小（-Xms）")
                    SSlider {
                        width: 240
                        enabled: pane.s ? !pane.s.autoMemoryEnabled : false
                        from: 256
                        to: pane.s ? Math.max(512, pane.s.maxMemoryMB) : 8192
                        step: 256
                        value: pane.s ? pane.s.minMemoryMB : 512
                        onMoved: (v) => { if (pane.s) pane.s.setMinMemory(v) }
                    }
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        width: 76
                        horizontalAlignment: Text.AlignRight
                        text: (pane.s ? pane.s.minMemoryMB : 512) + " MB"
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                    }
                }

                SetRow {
                    width: parent.width
                    divider: false
                    label: qsTr("最大内存")
                    desc: pane.mem && pane.mem.total
                          ? qsTr("物理内存 %1 MB · 可用 %2 MB · 推荐 %3 MB")
                                .arg(pane.mem.total).arg(pane.mem.available).arg(pane.mem.recommended)
                          : qsTr("JVM 最大堆大小（-Xmx）")
                    SSlider {
                        width: 240
                        enabled: pane.s ? !pane.s.autoMemoryEnabled : false
                        from: 512
                        to: 32768
                        step: 256
                        value: pane.s ? pane.s.maxMemoryMB : 2048
                        onMoved: (v) => { if (pane.s) pane.s.setMaxMemory(v) }
                    }
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        width: 76
                        horizontalAlignment: Text.AlignRight
                        text: (pane.s ? pane.s.maxMemoryMB : 2048) + " MB"
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                    }
                }
            }

            SetNote {
                width: parent.width
                kind: "info"
                icon: "info"
                text: qsTr("自动分配开启时下面的滑块不可调；关掉它才能手动指定上下限。手动值不看模组数，整合包建议用自动。")
            }
        }
    }
}
