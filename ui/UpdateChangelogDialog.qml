// SPDX-License-Identifier: AGPL-3.0-or-later
// 更新完成后显示「本次更新内容」的模态弹窗。
//
// 数据来源：ShadowBackend::updateChangelogAvailable(version, notes)
//   · 更新成功（state=5 Ready）时旧版本把 release_notes 写成 _update/changelog_to_show.json；
//     新版本首次启动 checkChangelog() 校验版本号一致后发出该信号。
//   · notes 是 Markdown，经 backend.renderMarkdownHtml() 渲染为富文本（样式跟随 Theme 深浅配色）。
// 形态沿用启动器语言：bgCard + 1px line2 + rWin 圆角（与 AgreementGate / SCard 一致）、
// SButton 主按钮；动效全部走 Theme 令牌。
import QtQuick
import QtQuick.Layouts
import ShadowLauncher.Next

Item {
    id: dlg
    objectName: "updateChangelogDialog"
    z: 950
    property var b: null

    property string version: ""
    property string notes: ""
    property string html: ""
    property bool opened: false
    property bool closing: false
    property real reveal: 0
    // 正文是否还有更多（用于底部渐隐提示）
    readonly property bool hasMore: flick.contentHeight > flick.height + 4
    // 自动测试钩子：--ui-changelog-demo 直接弹一条示例（不依赖后端信号）
    readonly property bool demoRequested: Qt.application.arguments.indexOf("--ui-changelog-demo") >= 0

    visible: dlg.opened || dlg.closing

    function palette() {
        return {
            fg: Theme.fg, fg2: Theme.fg2, fg3: Theme.fg3,
            accent: Theme.accentText, codeBg: Theme.bgCard2, codeFg: Theme.fg,
            line: Theme.line2, strong: Theme.fg,
            quoteFg: dlg.quoteColor()
        }
    }
    function quoteColor() { return Theme.fg3 }

    function show(ver, md) {
        if (!md || md.length === 0) return
        dlg.version = ver || ""
        dlg.notes = md
        dlg.html = dlg.b ? dlg.b.renderMarkdownHtml(md, dlg.palette()) : ""
        dlg.closing = false
        dlg.opened = true
        dlg.reveal = 0
        openAnim.restart()
        flick.contentY = 0
        Qt.callLater(function() { flick.contentY = 0 })
        okBtn.forceActiveFocus()
        console.info("[ui] changelog dialog shown version=" + dlg.version + " notesLen=" + md.length + " htmlLen=" + dlg.html.length)
    }

    function close() {
        if (!dlg.opened || dlg.closing) return
        dlg.closing = true
        closeAnim.restart()
    }

    Keys.onEscapePressed: dlg.close()
    Component.onCompleted: {
        if (dlg.demoRequested) {
            var sample = [
                "# v2.0.0-beta 更新内容",
                "",
                "本次更新重点修复了**下载引擎**与整合包安装的一系列问题，并带来若干体验改进。",
                "",
                "## 下载与安装",
                "",
                "- 修复下载有几率不下载**核心 jar** 的问题，安装完成前会校验核心文件的 `SHA1` 与大小",
                "- 下载较慢时更早识别「滴字节」连接并换连接重试，不再长时间卡住",
                "- 整合包导入完成后，已消失的卡片不再在下一次下载时复活",
                "",
                "## 其他改进",
                "",
                "1. 设置里的 Java 可添加多个外部路径",
                "2. 资源下载页筛选下拉重做",
                "   - 支持收起与展开动画",
                "   - 修复同一条目重复出现",
                "3. 新增全局动画速度设置",
                "",
                "> 提示：完整变更见 [更新日志](https://shadowlauncher.cn/changelog)。",
                "",
                "| 模块 | 主要改动 |",
                "| --- | --- |",
                "| 夸父 | 慢速连接重试、分片失败重下 |",
                "| 驿道 | 续传不再拼接旧前缀 |",
                "| 山海经 | 分片校验失败自动回退单连接 |",
                "",
                "```",
                "下载完成后自动校验：SHA1 / 大小",
                "失败项会保留在进度页，可单独重试",
                "```",
                "",
                "---",
                "感谢你的反馈与支持！"
            ].join("\n")
            dlg.show("v2.0.0-beta-demo", sample)
        }
    }

    ParallelAnimation {
        id: openAnim
        NumberAnimation { target: dlg; property: "reveal"; from: 0; to: 1; duration: Theme.durBase; easing.type: Theme.easeEnter }
    }
    ParallelAnimation {
        id: closeAnim
        NumberAnimation { target: dlg; property: "reveal"; to: 0; duration: Theme.durBase; easing.type: Theme.easeExit }
        onFinished: { dlg.opened = false; dlg.closing = false }
    }

    // 遮罩：挡住下层一切点击，同时压暗页面
    Rectangle {
        anchors.fill: parent
        color: Theme.dark ? Qt.rgba(0.02, 0.03, 0.05, 0.74 * dlg.reveal)
                          : Qt.rgba(0.06, 0.09, 0.14, 0.46 * dlg.reveal)
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
            onWheel: (w) => { flick.contentY = Math.max(0, Math.min(flick.contentHeight - flick.height, flick.contentY - w.angleDelta.y * 0.5)) }
        }
    }

    Rectangle {
        id: card
        anchors.centerIn: parent
        anchors.verticalCenterOffset: (1.0 - dlg.reveal) * 14
        width: Math.min(620, parent.width - 128)
        height: Math.min(layout.implicitHeight + 64, parent.height - 80)
        radius: Theme.rWin
        color: Theme.bgCard
        border.width: 1
        border.color: Theme.line2
        opacity: dlg.reveal
        scale: 0.97 + 0.03 * dlg.reveal
        antialiasing: true

        // 极淡的顶部高光，和启动器其余卡片一致（不引入新阴影体系）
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
            anchors.margins: 28
            spacing: 0

            // ── 头部 ──
            RowLayout {
                Layout.fillWidth: true
                spacing: 14

                Rectangle {
                    Layout.preferredWidth: 40
                    Layout.preferredHeight: 40
                    radius: Theme.rMd
                    color: Theme.accentSoft
                    SIcon {
                        anchors.centerIn: parent
                        name: "file-text"
                        color: Theme.accentText
                        size: 19
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 3
                    Text {
                        Layout.fillWidth: true
                        text: qsTr("本次更新内容")
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: 18
                        font.weight: Font.Bold
                        elide: Text.ElideRight
                    }
                    Text {
                        Layout.fillWidth: true
                        text: dlg.version.length > 0 ? qsTr("已更新到 %1，以下是这个版本带来的变化").arg(dlg.version)
                                                     : qsTr("更新完成，以下是这个版本带来的变化")
                        color: Theme.fg3
                        font.family: Theme.fontFamily
                        font.pixelSize: 12
                        elide: Text.ElideRight
                    }
                }

                // 版本号胶囊
                Rectangle {
                    visible: dlg.version.length > 0
                    Layout.alignment: Qt.AlignTop
                    Layout.topMargin: 2
                    implicitWidth: verText.implicitWidth + 20
                    implicitHeight: 24
                    radius: Theme.rSm
                    color: Theme.accentSoft
                    border.width: 1
                    border.color: Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, Theme.dark ? 0.32 : 0.22)
                    Text {
                        id: verText
                        anchors.centerIn: parent
                        text: dlg.version
                        color: Theme.accentText
                        font.family: Theme.fontFamily
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                    }
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.topMargin: 18
                Layout.bottomMargin: 4
                height: 1
                color: Theme.line
            }

            // ── 正文（Markdown 渲染后的富文本，可滚动）──
            Item {
                Layout.fillWidth: true
                Layout.topMargin: 6
                Layout.preferredHeight: Math.max(64, Math.min(flick.contentHeight, 380))

                Flickable {
                    id: flick
                    anchors.fill: parent
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    contentWidth: width
                    contentHeight: bodyText.paintedHeight
                    interactive: contentHeight > height
                    flickableDirection: Flickable.VerticalFlick

                    Text {
                        id: bodyText
                        width: flick.width - 14
                        text: dlg.html
                        textFormat: Text.RichText
                        wrapMode: Text.Wrap
                        color: Theme.fg
                        font.family: Theme.fontFamily
                        font.pixelSize: 13
                        lineHeight: 1.55
                        onLinkActivated: (link) => {
                            if (/^https?:\/\//i.test(link) || /^mailto:/i.test(link))
                                Qt.openUrlExternally(link)
                        }
                    }
                }

                // 细滚动条：仅内容超出时显示
                Rectangle {
                    visible: dlg.hasMore
                    anchors.right: parent.right
                    anchors.rightMargin: -6
                    width: 3
                    radius: 1.5
                    color: Theme.line3
                    height: Math.max(24, flick.height * flick.height / Math.max(1, flick.contentHeight))
                    y: Math.max(0, Math.min(flick.height - height,
                          flick.contentY / Math.max(1, flick.contentHeight - flick.height) * (flick.height - height)))
                    opacity: 0.85
                }
            }

            // ── 底部 ──
            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 16
                spacing: 12

                Text {
                    Layout.fillWidth: true
                    text: dlg.hasMore ? qsTr("滚动查看完整内容") : qsTr("更新已完成，感谢你的支持")
                    color: Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 11
                    elide: Text.ElideRight
                }

                SButton {
                    id: okBtn
                    kind: 0
                    text: qsTr("我知道了")
                    onClicked: dlg.close()
                }
            }
        }
    }
}
