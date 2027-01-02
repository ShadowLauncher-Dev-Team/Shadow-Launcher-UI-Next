// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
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
                    label: qsTr("资源实例匹配")
                    desc: qsTr("下载 Mod、光影和资源包时筛选已安装实例，选择目标实例或另存为。关闭后直接另存为。")
                    SSwitch {
                        checked: pane.s ? pane.s.modInstanceMatchingEnabled : true
                        onToggled: (c) => { if (pane.s) pane.s.modInstanceMatchingEnabled = c }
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
}
