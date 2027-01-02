// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import ShadowLauncher.Next

// 「收藏」预览功能总开关的确认弹窗（MCQMH）
//
// 为什么不是普通弹窗：收藏功能还没做过高压力测试，开之前必须让用户自己抄一遍话，
// 确认他知道风险、知道要另开一个实例文件夹测。抄错一个字都点不了「继续」。
//
// 视觉：背景先模糊（抓宿主页面的一张静态图，live:false，只在打开时抓一次），
// 再盖 25% 红色。抓图失败/宿主为空时自动退化成纯红遮罩，不会变成一片黑。
Popup {
    id: dlg

    // 要模糊的宿主（实验性功能页根 Item）；null 时只留红雾
    property var blurTarget: null
    // 设置对象（SettingsBackend），确认后由这边写 true
    property var settings: null
    property var toast: null

    // 用户必须一字不差抄写的内容
    readonly property string confirmText: qsTr("我已阅读这些说明，并做好了测试准备。")
    readonly property string typedText: (input.text || "").trim()
    readonly property bool canContinue: dlg.typedText === dlg.confirmText

    width: 560
    modal: true
    dim: true
    closePolicy: Popup.CloseOnEscape
    anchors.centerIn: parent
    topPadding: 22
    bottomPadding: 18
    leftPadding: 24
    rightPadding: 24

    // 每次打开都清空输入、重新抓一张背景
    onOpened: {
        input.input.text = ""
        dlg.forceActiveFocus()
        shot.scheduleUpdate()
    }

    // ── 遮罩：红色 25% + 背景模糊 ──
    Overlay.modal: Item {
        anchors.fill: parent

        // 只抓宿主页面那一块（不含本弹窗：Popup 的视觉父级是 overlay，不在 blurTarget 子树里）
        ShaderEffectSource {
            id: shot
            readonly property point origin: dlg.blurTarget ? dlg.blurTarget.mapToItem(null, 0, 0)
                                                          : Qt.point(0, 0)
            x: origin.x
            y: origin.y
            width: dlg.blurTarget ? dlg.blurTarget.width : 0
            height: dlg.blurTarget ? dlg.blurTarget.height : 0
            sourceItem: dlg.blurTarget
            live: false
            recursive: false
            hideSource: false
            visible: dlg.visible && dlg.blurTarget !== null && width > 0 && height > 0
        }
        MultiEffect {
            x: shot.x
            y: shot.y
            width: shot.width
            height: shot.height
            visible: shot.visible
            source: shot
            blurEnabled: true
            blur: 1.0
            blurMax: 48
            saturation: -0.25
        }
        // 红雾始终在：模糊层没出来的时候，靠它也能看出"这里是阻断态"
        Rectangle {
            anchors.fill: parent
            color: Theme.danger
            opacity: 0.25
        }
    }

    background: Rectangle {
        color: Theme.bgRaised
        radius: Theme.rWin
        border.width: 1
        border.color: Theme.line3
    }

    contentItem: Column {
        id: body
        width: dlg.width - 48
        spacing: 0

        Text {
            width: body.width
            text: qsTr("继续启用？")
            color: Theme.fg
            font.family: Theme.fontFamily
            font.pixelSize: 17
            font.weight: Font.Bold
        }

        Item { width: 1; height: 12 }

        Text {
            width: body.width
            text: qsTr("此功能未经高压力测试，可能拥有严重bug并且不稳定，因此不建议日常使用或投入生产环境。建议在另一个实例文件夹中测试。")
            color: Theme.fg2
            font.family: Theme.fontFamily
            font.pixelSize: 13
            lineHeight: 1.5
            wrapMode: Text.WrapAtWordBoundaryOrAnywhere
        }

        Item { width: 1; height: 16 }

        Text {
            width: body.width
            text: qsTr("如继续，在下方输入：")
            color: Theme.fg2
            font.family: Theme.fontFamily
            font.pixelSize: 13
        }

        Item { width: 1; height: 8 }

        // 要抄的话：加粗，方便一眼看清"一字不差"
        Text {
            width: body.width
            text: dlg.confirmText
            color: Theme.fg
            font.family: Theme.fontFamily
            font.pixelSize: 13
            font.weight: Font.Bold
            wrapMode: Text.WrapAtWordBoundaryOrAnywhere
        }

        Item { width: 1; height: 12 }

        SInput {
            id: input
            width: body.width
            height: 36
            placeholder: qsTr("在此重复以确认继续")
        }
        // 输错时给个明确反馈，而不是只让按钮灰着（用户会以为是按钮坏了）
        Text {
            width: body.width
            visible: input.text.length > 0 && !dlg.canContinue
            text: qsTr("与上面那句不一致，请逐字对齐（含标点）")
            color: Theme.danger
            font.family: Theme.fontFamily
            font.pixelSize: 11
            wrapMode: Text.WrapAtWordBoundaryOrAnywhere
        }

        Item { width: 1; height: 18 }

        Row {
            width: body.width
            height: 36
            spacing: 10

            Item { width: parent.width - 210; height: 1 }

            SButton {
                kind: 1
                width: 96
                height: 36
                text: qsTr("算了")
                onClicked: dlg.close()
            }
            // 红色实心「继续」：不可用态是淡红 + 灰字，仍然能看出它是主按钮，只是点不动
            Rectangle {
                width: 96; height: 36; radius: Theme.rSm
                color: dlg.canContinue ? Theme.danger : Qt.rgba(0.937, 0.267, 0.267, 0.14)
                border.width: dlg.canContinue ? 0 : 1
                border.color: Theme.line2
                Text {
                    anchors.centerIn: parent
                    text: qsTr("继续")
                    color: dlg.canContinue ? "#ffffff" : Theme.fg4
                    font.family: Theme.fontFamily
                    font.pixelSize: 13
                    font.weight: Font.DemiBold
                }
                MouseArea {
                    anchors.fill: parent
                    enabled: dlg.canContinue
                    cursorShape: dlg.canContinue ? Qt.PointingHandCursor : Qt.ArrowCursor
                    onClicked: dlg.doContinue()
                }
            }
        }

        Item { width: 1; height: 18 }
    }

    function doContinue() {
        if (!dlg.canContinue) return
        if (dlg.settings) dlg.settings.favoritesEnabled = true
        dlg.close()
        if (dlg.toast) dlg.toast.show(qsTr("收藏已启用。建议在单独的实例文件夹里测试。"), 4000, "warning", true)
    }
}
