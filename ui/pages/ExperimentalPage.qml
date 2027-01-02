// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Window
import ShadowLauncher.Next

Item {
    id: pane
    property Window hostWindow: null
    property var toast: null
    readonly property var b: (typeof backend !== "undefined") ? backend : null
    readonly property var s: pane.b ? pane.b.settings() : null
    readonly property bool narrow: hostWindow ? hostWindow.width < 900 : width < 690
    readonly property int padH: narrow ? 32 : 72

    // MCQMH: 请求开启「收藏」预览功能（由页内的确认弹窗接住）
    signal requestEnableFavorites()

    Item {
        id: topBar
        anchors.left: parent.left
        anchors.right: parent.right
        height: pane.narrow ? 56 : 64
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton
            onPressed: if (pane.b) pane.b.beginWindowMove()
        }
        Text {
            anchors.left: parent.left
            anchors.leftMargin: pane.padH
            anchors.verticalCenter: parent.verticalCenter
            text: qsTr("实验性功能")
            color: Theme.fg
            font.family: Theme.fontFamily
            font.pixelSize: 20
            font.weight: Font.Bold
        }
    }

    Flickable {
        id: flick
        ScrollBar.vertical: SScrollBar {}
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: topBar.bottom
        anchors.bottom: parent.bottom
        clip: true
        contentWidth: width
        contentHeight: col.height + 36
        interactive: contentHeight > height
        boundsBehavior: Flickable.StopAtBounds
        TapHandler { onTapped: pane.forceActiveFocus() }

        Column {
            id: col
            x: pane.padH
            y: 12
            width: Math.max(0, Math.min(900, flick.width - pane.padH * 2))
            spacing: 22

            SetGroup {
                width: parent.width
                title: qsTr("窗口与界面")
                SetRow {
                    width: parent.width
                    label: qsTr("可调整外边框")
                    desc: qsTr("允许拖动窗口四边及四角调整大小。关闭后保留当前尺寸。")
                    SSwitch {
                        checked: pane.s ? pane.s.windowResizeEnabled : false
                        onToggled: (c) => { if (pane.s) pane.s.windowResizeEnabled = c }
                    }
                }
                SetRow {
                    width: parent.width
                    label: qsTr("窗口大小")
                    desc: pane.hostWindow ? qsTr("当前：%1 × %2").arg(pane.hostWindow.width).arg(pane.hostWindow.height) : ""
                    SButton {
                        kind: 1
                        implicitHeight: 34
                        text: qsTr("重置大小")
                        enabled: pane.hostWindow !== null
                        onClicked: if (pane.hostWindow) pane.hostWindow.resetDefaultSize()
                    }
                }
                SetRow {
                    width: parent.width
                    divider: false
                    label: qsTr("折叠侧栏")
                    desc: qsTr("将侧栏收成图标轨道。也可以点击侧栏顶部的品牌图标切换。")
                    SSwitch {
                        checked: pane.s ? pane.s.sideFolded : false
                        onToggled: (c) => { if (pane.s) pane.s.sideFolded = c }
                    }
                }
            }

            SetGroup {
                width: parent.width
                title: qsTr("下载与安装")
                SetRow {
                    width: parent.width
                    divider: false
                    label: qsTr("Mod 实例匹配")
                    desc: qsTr("下载 Mod 时筛选兼容的已安装实例，选择目标实例或另存为。关闭后直接另存为。")
                    SSwitch {
                        checked: pane.s ? pane.s.modInstanceMatchingEnabled : true
                        onToggled: (c) => { if (pane.s) pane.s.modInstanceMatchingEnabled = c }
                    }
                }
            }

            // MCQMH: 收藏（预览功能）。总开关控制侧栏入口 / 资源卡片星标 / 详情页收藏按钮，
            // 关掉只收入口，已收藏的数据原样保留，重新打开就能看到。
            SetGroup {
                width: parent.width
                title: qsTr("资源与收藏")
                SetRow {
                    width: parent.width
                    divider: false
                    label: qsTr("收藏")
                    desc: qsTr("预览功能：在资源库收藏 Mod、光影与资源包，并可一键安装到选中实例。未经高压力测试，可能不稳定，建议另建一个实例文件夹试用。")
                    SSwitch {
                        id: favSwitch
                        checked: pane.s ? !!pane.s.favoritesEnabled : false
                        // 用户拨过之后 checked 会与设置值脱钩：用 Binding 单向回同步，
                        // 保证「弹窗取消 → 开关仍显示关」不会残留成开。
                        Binding {
                            target: favSwitch
                            property: "checked"
                            value: pane.s ? !!pane.s.favoritesEnabled : false
                            restoreMode: Binding.RestoreNone
                        }
                        // 开启不做视觉上的「直接打开」：先把开关弹回，再走确认弹窗。
                        // SSwitch 内部是 checked = !checked，会破坏与设置值的绑定，所以手动回同步。
                        onToggled: (c) => {
                            if (!pane.s) return
                            if (c) {
                                favSwitch.checked = false
                                pane.requestEnableFavorites()
                            } else {
                                pane.s.favoritesEnabled = false
                            }
                        }
                    }
                }
            }

            SetGroup {
                width: parent.width
                title: qsTr("启动器")
                SetRow {
                    width: parent.width
                    label: qsTr("准备就绪时才显示")
                    desc: qsTr("若开启，启动器启动不会显示 Logo。重启启动器后生效。")
                    SSwitch {
                        checked: pane.s ? pane.s.showWhenReady : false
                        onToggled: (c) => { if (pane.s) pane.s.showWhenReady = c }
                    }
                }
                SetRow {
                    width: parent.width
                    divider: false
                    label: qsTr("启动器内嵌登录")
                    desc: qsTr("在启动器窗口内完成微软登录，不弹系统浏览器")
                    SSwitch {
                        checked: pane.s ? pane.s.embeddedLoginEnabled : false
                        onToggled: (c) => { if (pane.s) pane.s.embeddedLoginEnabled = c }
                    }
                }
            }
        }
    }

    // 开启「收藏」前的确认弹窗：红雾遮罩 + 背景模糊 + 抄写校验
    EnableFavoritesDialog {
        id: favDialog
        blurTarget: pane
        settings: pane.s
        toast: pane.toast
    }
    onRequestEnableFavorites: favDialog.open()
}
