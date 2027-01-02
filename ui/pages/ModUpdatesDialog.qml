// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
import QtQuick.Controls.Basic
import ShadowLauncher.Next

Popup {
    id: dialog
    required property var service
    required property string versionId
    required property var mods
    readonly property bool busy: !!service && service.busy
    readonly property var rows: service && service.versionId === versionId ? service.items : []
    readonly property var downloadRows: service && service.versionId === versionId ? service.downloadItems : []
    readonly property bool showingDownloads: downloadRows.length > 0
    readonly property var progressRows: showingDownloads ? service.downloadProgress : []
    readonly property var displayRows: showingDownloads ? downloadRows : rows
    property var selected: []
    readonly property var names: {
        var byFile = Object.create(null)
        for (const m of mods) byFile[m.fileName] = m.modName
        return byFile
    }
    function start() {
        if (!service) return
        selected = []
        open()
        if (!busy) service.check(versionId)
    }
    function toggle(i) {
        const next = selected.slice()
        const old = next.indexOf(i)
        if (old >= 0) next.splice(old, 1)
        else next.push(i)
        selected = next
    }
    function selectAll() {
        selected = selected.length === rows.length ? [] : rows.map((item, i) => i)
    }
    function fraction(received, total) {
        return total > 0 ? Math.max(0, Math.min(1, received / total)) : 0
    }
    function formatBytes(bytes) {
        if (bytes < 1024) return bytes + " B"
        if (bytes < 1048576) return (bytes / 1024).toFixed(1) + " KB"
        if (bytes < 1073741824) return (bytes / 1048576).toFixed(1) + " MB"
        return (bytes / 1073741824).toFixed(2) + " GB"
    }
    function formatSpeed(speed) {
        return formatBytes(speed) + "/s"
    }
    function percent(received, total) {
        if (total > 0 && received >= total) return "100%"
        return Math.min(99, Math.round(fraction(received, total) * 100)) + "%"
    }

    component DownloadBar: ProgressBar {
        id: bar
        from: 0
        to: 1
        implicitHeight: 6
        padding: 0
        property color fillColor: Theme.accent
        background: Rectangle {
            radius: 3
            color: Theme.bgRaised
            border.color: Theme.line2
        }
        contentItem: Item {
            Rectangle {
                width: parent.width * bar.visualPosition
                height: parent.height
                radius: 3
                color: bar.fillColor
            }
        }
    }
    onRowsChanged: if (rows.length === 0) selected = []
    onVersionIdChanged: if (opened) close()
    anchors.centerIn: parent
    width: Math.min(684, parent.width - 20)
    height: Math.min(parent.height - 16, showingDownloads
                     ? 250 + Math.min(4, downloadRows.length) * 114
                     : (rows.length ? 194 + Math.min(5, rows.length) * 80 : 146))
    modal: true
    focus: true
    padding: 20
    closePolicy: busy ? Popup.NoAutoClose : Popup.CloseOnEscape
    background: Rectangle {
        radius: Theme.rMd
        color: Theme.bgCard2
        border.color: Theme.line2
    }
    contentItem: Item {
        Text {
            id: title
            text: qsTr("Mod 更新")
            font.family: Theme.fontFamily
            font.pixelSize: 16
            font.weight: Font.DemiBold
            color: Theme.fg
        }
        SElidedText {
            anchors.left: title.right
            anchors.leftMargin: 16
            anchors.right: parent.right
            anchors.verticalCenter: title.verticalCenter
            fullText: dialog.service ? dialog.service.scope : ""
            horizontalAlignment: Text.AlignRight
            font.pixelSize: 12
            color: Theme.fg2
        }
        SElidedText {
            y: 33
            width: parent.width
            fullText: dialog.service ? dialog.service.summary : ""
            font.pixelSize: 13
            color: Theme.fg
        }
        Item {
            id: totals
            y: 63
            width: parent.width
            height: 45
            visible: dialog.showingDownloads
            readonly property var received: dialog.showingDownloads ? dialog.service.downloadReceived : 0
            readonly property var total: dialog.showingDownloads ? dialog.service.downloadTotal : 0
            readonly property var speed: dialog.showingDownloads ? dialog.service.downloadSpeed : 0

            SElidedText {
                anchors.left: parent.left
                anchors.right: totalSpeed.left
                anchors.rightMargin: 12
                fullText: qsTr("总下载进度 · %1 · %2 / %3")
                    .arg(dialog.percent(totals.received, totals.total))
                    .arg(dialog.formatBytes(totals.received)).arg(dialog.formatBytes(totals.total))
                font.pixelSize: 13
                font.weight: Font.DemiBold
                color: Theme.fg
            }
            SElidedText {
                id: totalSpeed
                width: Math.min(180, parent.width * 0.35)
                anchors.right: parent.right
                horizontalAlignment: Text.AlignRight
                fullText: qsTr("总速度 %1").arg(dialog.formatSpeed(totals.speed))
                font.pixelSize: 13
                color: Theme.accentText
            }
            DownloadBar {
                objectName: "modUpdateTotalProgress"
                y: 27
                width: parent.width
                height: 8
                value: dialog.fraction(totals.received, totals.total)
                fillColor: dialog.progressRows.length > 0
                           && dialog.progressRows.every(item => item.installed) ? Theme.ok : Theme.accent
            }
        }
        ListView {
            id: list
            y: dialog.showingDownloads ? totals.y + totals.height + 8 : 65
            width: parent.width
            height: Math.max(0, footnote.y - y - 12)
            model: dialog.displayRows
            clip: true
            spacing: 6
            reuseItems: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: SScrollBar {}
            delegate: CheckBox {
                id: choice
                required property int index
                required property var modelData
                objectName: "modUpdateChoice" + index
                width: list.width - 10
                height: dialog.showingDownloads ? 114 : 74
                readonly property bool disabledFile: modelData.file.toLowerCase().endsWith(".disabled")
                readonly property int textStart: dialog.showingDownloads ? 14 : 38
                readonly property var progress: dialog.showingDownloads ? dialog.progressRows[index] : null
                readonly property var received: progress ? progress.received : 0
                readonly property var speed: progress ? progress.speed : 0
                readonly property var total: modelData.size || 0
                enabled: !dialog.busy && !dialog.showingDownloads
                checked: !dialog.showingDownloads && dialog.selected.indexOf(index) >= 0
                onToggled: if (!dialog.showingDownloads) dialog.toggle(index)
                Accessible.name: modelData.file + " " + modelData.current + " " + modelData.target
                background: Rectangle {
                    color: choice.hovered ? Theme.bgHover : Theme.bgCard
                    radius: Theme.rSm
                    border.color: choice.activeFocus ? Theme.accent : Theme.line2
                }
                indicator: Rectangle {
                    visible: !dialog.showingDownloads
                    x: 14
                    anchors.verticalCenter: parent.verticalCenter
                    width: 16
                    height: 16
                    radius: 3
                    color: choice.checked ? Theme.accent : Theme.bgInput
                    border.color: choice.checked ? Theme.accent : Theme.line3
                    SIcon {
                        anchors.centerIn: parent
                        size: 12
                        name: "check"
                        color: Theme.accentFg
                        visible: choice.checked
                    }
                }
                contentItem: Item {
                    SElidedText {
                        x: choice.textStart
                        y: 1
                        width: Math.max(0, parent.width - choice.textStart - 112)
                        fullText: dialog.names[choice.modelData.file] || choice.modelData.file
                        font.pixelSize: 13
                        font.weight: Font.DemiBold
                        color: Theme.fg
                    }
                    Text {
                        anchors.right: parent.right
                        anchors.rightMargin: 10
                        y: 2
                        text: choice.modelData.source
                        font.family: Theme.fontFamily
                        font.pixelSize: 11
                        color: Theme.fg3
                    }
                    SElidedText {
                        x: choice.textStart
                        y: 23
                        width: Math.max(0, (parent.width - choice.textStart - 22) / 2)
                        fullText: qsTr("当前 %1").arg(choice.modelData.current)
                        font.pixelSize: 12
                        color: Theme.fg2
                    }
                    SElidedText {
                        x: choice.textStart + 12 + Math.max(0, (parent.width - choice.textStart - 22) / 2)
                        y: 23
                        width: Math.max(0, parent.width - x - 10)
                        fullText: qsTr("更新至 %1").arg(choice.modelData.target)
                        font.pixelSize: 12
                        color: Theme.accentText
                    }
                    SElidedText {
                        x: choice.textStart
                        y: 44
                        width: Math.max(0, parent.width - choice.textStart - 10)
                        fullText: choice.disabledFile ? qsTr("已禁用 · %1").arg(choice.modelData.file)
                                                      : choice.modelData.file
                        elide: Text.ElideMiddle
                        font.pixelSize: 11
                        color: Theme.fg3
                    }
                    SElidedText {
                        visible: dialog.showingDownloads
                        x: choice.textStart
                        y: 64
                        width: Math.max(0, itemSpeed.x - x - 8)
                        fullText: (choice.progress ? choice.progress.status : "") + " · "
                                  + dialog.percent(choice.received, choice.total) + " · "
                                  + dialog.formatBytes(choice.received) + " / " + dialog.formatBytes(choice.total)
                        font.pixelSize: 11
                        color: choice.progress && choice.progress.installed ? Theme.ok : Theme.fg2
                    }
                    SElidedText {
                        id: itemSpeed
                        visible: dialog.showingDownloads
                        anchors.right: parent.right
                        anchors.rightMargin: 10
                        y: 64
                        width: Math.min(132, parent.width * 0.25)
                        horizontalAlignment: Text.AlignRight
                        fullText: dialog.formatSpeed(choice.speed)
                        font.pixelSize: 11
                        color: Theme.accentText
                    }
                    DownloadBar {
                        objectName: "modUpdateItemProgress" + choice.index
                        visible: dialog.showingDownloads
                        x: choice.textStart
                        y: 85
                        width: Math.max(0, parent.width - choice.textStart - 10)
                        height: 6
                        value: dialog.fraction(choice.received, choice.total)
                        fillColor: choice.progress && choice.progress.installed ? Theme.ok : Theme.accent
                    }
                }
            }
        }
        SElidedText {
            id: footnote
            anchors.bottom: footer.top
            anchors.bottomMargin: 16
            width: parent.width
            visible: dialog.displayRows.length > 0
            fullText: qsTr("仅更新勾选项，保留旧文件和原启停状态。")
            font.pixelSize: 11
            color: Theme.fg3
        }
        Row {
            id: footer
            spacing: 8
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            SButton {
                objectName: "toggleAllModUpdates"
                kind: 1; radius: 2; height: 32
                visible: dialog.rows.length > 0 && !dialog.busy && !dialog.showingDownloads
                text: dialog.selected.length === dialog.rows.length ? qsTr("取消全选") : qsTr("全选")
                onClicked: dialog.selectAll()
            }
            SButton {
                kind: 1; radius: 2; height: 32
                visible: dialog.showingDownloads && !dialog.busy && dialog.rows.length > 0
                text: qsTr("返回选择")
                onClicked: dialog.service.clearDownloadProgress()
            }
            SButton {
                kind: 1; radius: 2; height: 32
                visible: !dialog.busy
                text: qsTr("重新检查")
                onClicked: dialog.start()
            }
            SButton {
                kind: 1; radius: 2; height: 32
                text: dialog.busy ? qsTr("取消") : qsTr("关闭")
                onClicked: dialog.busy ? dialog.service.cancel() : dialog.close()
            }
            SButton {
                objectName: "applyModUpdates"
                radius: 2; height: 32; fontPx: 13
                visible: dialog.rows.length > 0 && !dialog.busy && !dialog.showingDownloads
                dimmed: dialog.selected.length === 0
                text: qsTr("更新选中项 (%1)").arg(dialog.selected.length)
                onClicked: dialog.service.apply(dialog.versionId, dialog.selected)
            }
        }
    }
}
