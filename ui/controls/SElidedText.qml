// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
import QtQuick.Controls.Basic
import ShadowLauncher.Next

// 来自文件名或元数据的文字按纯文本显示，显式换行也不能撑高列表行。
Text {
    id: label
    required property string fullText
    text: fullText.replace(/[\r\n\u2028\u2029]+/g, " ")
    textFormat: Text.PlainText
    maximumLineCount: 1
    elide: Text.ElideRight
    font.family: Theme.fontFamily

    HoverHandler {
        id: hover
        enabled: label.truncated
    }

    // 列表会复用 delegate，只在悬停时创建提示，离开或文字不再截断时销毁。
    Loader {
        active: label.truncated && hover.hovered && label.visible
        sourceComponent: Component {
            ToolTip {
                parent: label
                visible: true
                delay: 450
                width: Math.min(implicitWidth, 440, Math.max(1, label.Window.width - 24))
                x: (label.width - width) / 2
                padding: 9
                contentItem: Text {
                    text: label.fullText
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    color: Theme.fg
                    font.family: Theme.fontFamily
                    font.pixelSize: 12
                }
                background: Rectangle {
                    color: Theme.bgRaised
                    border.color: Theme.line3
                    radius: Theme.rSm
                }
            }
        }
    }
}
