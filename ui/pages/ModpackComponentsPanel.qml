// SPDX-License-Identifier: AGPL-3.0-or-later
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import ShadowLauncher.Next

Item {
    id: panel
    property var selection: ({})
    readonly property var requiredItems: selection.required || []
    readonly property var optionalItems: selection.optional || []
    property var selectedIndexes: []
    property bool requiredExpanded: false
    signal indexesEdited(var indexes)
    signal requiredExpandedEdited(bool expanded)
    signal confirmed(string token, var indexes)
    signal cancelled()

    // 内嵌于任务卡。组件选择草稿由进度页持有，列表 delegate 回收时也能保留。
    implicitHeight: 168 + Math.min(Math.max(1, optionalItems.length) * 48, 240)
                    + (requiredExpanded ? Math.min(requiredItems.length * 42, 126) + 10 : 0)

    function isSelected(index) { return selectedIndexes.indexOf(Number(index)) >= 0 }
    function setSelected(index, checked) {
        var values = selectedIndexes.slice()
        var position = values.indexOf(Number(index))
        if (checked && position < 0) values.push(Number(index))
        else if (!checked && position >= 0) values.splice(position, 1)
        indexesEdited(values)
    }
    function selectAll() {
        var values = []
        for (var i = 0; i < optionalItems.length; ++i) values.push(Number(optionalItems[i].index))
        indexesEdited(values)
    }
    function resourceType(category) {
        switch (String(category || "")) {
        case "mods": return qsTr("模组")
        case "resourcepacks": return qsTr("资源包")
        case "shaderpacks": return qsTr("光影包")
        case "datapacks": return qsTr("数据包")
        case "": return qsTr("未知类型")
        default: return qsTr("其他资源")
        }
    }

    // 必需项与可选项使用同一套文件行文案，保持文件名可辨认。
    component FileLabel: RowLayout {
        id: label
        required property var file
        spacing: 8
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 2
            Text {
                Layout.fillWidth: true
                text: label.file.name || ""
                color: Theme.fg
                font.family: Theme.fontFamily
                font.pixelSize: 12
                elide: Text.ElideMiddle
                Accessible.name: text
            }
            Text {
                Layout.fillWidth: true
                visible: label.file.metadataMissing || (label.file.fileName && label.file.fileName !== label.file.name)
                text: label.file.metadataMissing ? qsTr("暂未获取文件名") : (label.file.fileName || "")
                color: Theme.fg3
                font.family: Theme.fontFamily
                font.pixelSize: 10
                elide: Text.ElideMiddle
            }
        }
        Text {
            text: panel.resourceType(label.file.category)
            color: Theme.fg3
            font.family: Theme.fontFamily
            font.pixelSize: 11
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 10
        RowLayout {
            Layout.fillWidth: true
            Text {
                Layout.fillWidth: true
                text: qsTr("必需组件 %1 项 · 自动安装").arg(panel.requiredItems.length)
                color: Theme.fg
                font.family: Theme.fontFamily
                font.pixelSize: 12
                font.weight: Font.DemiBold
            }
            SButton {
                kind: 1; height: 28; radius: 2
                text: panel.requiredExpanded ? qsTr("收起详情") : qsTr("查看详情")
                enabled: panel.requiredItems.length > 0
                onClicked: panel.requiredExpandedEdited(!panel.requiredExpanded)
            }
        }
        ListView {
            visible: panel.requiredExpanded
            Layout.fillWidth: true
            Layout.preferredHeight: visible ? Math.min(panel.requiredItems.length * 42, 126) : 0
            model: panel.requiredItems
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: SScrollBar {}
            delegate: Rectangle {
                required property var modelData
                width: ListView.view.width - 8
                height: 42
                color: Theme.bgCard2
                FileLabel { anchors.fill: parent; anchors.margins: 6; file: modelData }
            }
        }
        Rectangle { Layout.fillWidth: true; height: 1; color: Theme.line2 }
        RowLayout {
            Layout.fillWidth: true
            Text {
                Layout.fillWidth: true
                text: qsTr("可选组件 · 已选 %1 / %2").arg(panel.selectedIndexes.length).arg(panel.optionalItems.length)
                color: Theme.fg
                font.family: Theme.fontFamily
                font.pixelSize: 12
                font.weight: Font.DemiBold
                elide: Text.ElideRight
            }
            SButton {
                kind: 1; height: 28; radius: 2
                text: qsTr("全选")
                enabled: panel.selectedIndexes.length < panel.optionalItems.length
                onClicked: panel.selectAll()
            }
            SButton {
                kind: 1; height: 28; radius: 2
                text: qsTr("清空")
                enabled: panel.selectedIndexes.length > 0
                onClicked: panel.indexesEdited([])
            }
        }
        ListView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 48
            model: panel.optionalItems
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: SScrollBar {}
            delegate: CheckBox {
                id: row
                required property var modelData
                width: ListView.view.width - 8
                height: 48
                padding: 6
                leftPadding: 30
                text: modelData.name || ""
                checked: panel.isSelected(modelData.index)
                onToggled: panel.setSelected(modelData.index, checked)
                indicator: Rectangle {
                    x: 8; y: (row.height - height) / 2
                    width: 16; height: 16; radius: 4
                    color: row.checked ? Theme.accent : Theme.bgCard2
                    border.width: 1
                    border.color: row.checked || row.activeFocus ? Theme.accent : Theme.line2
                    SIcon {
                        anchors.centerIn: parent
                        size: 12; name: "check"
                        visible: row.checked
                        color: Theme.accentFg
                    }
                }
                background: Rectangle {
                    radius: Theme.rSm
                    color: row.hovered || row.checked ? Theme.bgCard : Theme.bgCard2
                }
                contentItem: FileLabel { file: row.modelData }
            }
        }
        Text {
            Layout.fillWidth: true
            text: qsTr("将安装 %1 个必需组件和 %2 个可选组件").arg(panel.requiredItems.length).arg(panel.selectedIndexes.length)
            color: Theme.fg2
            font.family: Theme.fontFamily
            font.pixelSize: 12
            wrapMode: Text.Wrap
        }
        RowLayout {
            Layout.fillWidth: true
            SButton {
                kind: 1; height: 32; radius: 2
                Layout.preferredHeight: 32
                text: qsTr("取消安装")
                onClicked: panel.cancelled()
            }
            Item { Layout.fillWidth: true }
            SButton {
                kind: 0; height: 32; radius: 2
                Layout.preferredHeight: 32
                text: qsTr("开始安装")
                onClicked: panel.confirmed(String(panel.selection.token || ""), panel.selectedIndexes)
            }
        }
    }
}
