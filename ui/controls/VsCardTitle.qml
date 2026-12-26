// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
import ShadowLauncher.Next

// Mod 和资源包共用。短标题保持紧凑；两项都很长时，名称至少占可用宽度的六成。
Row {
    id: title
    required property string nameText
    required property string versionText
    property color nameColor: Theme.fg
    spacing: 8
    readonly property real available: Math.max(0, width - (version.visible ? spacing : 0))

    SElidedText {
        id: name
        fullText: title.nameText
        width: Math.min(implicitWidth, title.available - version.width)
        color: title.nameColor
        font.pixelSize: 14
        font.weight: Font.DemiBold
    }
    SElidedText {
        id: version
        anchors.verticalCenter: parent.verticalCenter
        fullText: title.versionText
        visible: fullText.length > 0
        width: visible ? Math.min(implicitWidth, title.available - Math.min(name.implicitWidth, title.available * 0.6)) : 0
        elide: Text.ElideMiddle
        color: Theme.fg3
        font.pixelSize: 11
    }
}
