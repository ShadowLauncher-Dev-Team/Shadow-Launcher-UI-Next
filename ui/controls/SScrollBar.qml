// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
import QtQuick
import QtQuick.Controls.Basic
import ShadowLauncher.Next

// 全站统一的滚动条（MCQMH 2026-01-02）
//
// 外观按 Windows 11：没有轨道、没有上下箭头按钮，只有一根细圆头滑块；
// 行为也按 Windows 11：平时淡出，滚动或把光标压上去才显现，2 秒不动再淡出。
//
// 为什么不用默认 ScrollBar：默认样式是「一直显形 + 带轨道」的老式外观，
// 在半透明卡片列表上非常抢眼；项目里此前散着三种写法（6px 带轨道、裸默认、
// 自绘 3px 矩形），同一份界面能同时看到两种条。
//
// 两个必须钉死的细节（都是实测踩出来的，别再改回去）：
//  ① 滑块要让开右侧 8px：无边框窗口的缩放热区就是最外 8px（ResizeFrame，z 9000），
//     贴着窗口边的滑块会被缩放热区整个盖住 —— 想拖条结果在拖窗口。所以本体宽 14，
//     右侧留 8px 空白，滑块正好落在缩放热区的内侧。
//  ② 只在「真的溢出」时显形：列表还在异步填充时（下载页各分类、Mod 列表首帧），
//     contentHeight 会短暂大于 height，按默认 policy 就会画出一小截残条，
//     看起来像界面坏了。溢出不足 8px 一律不显示。
//
// 覆盖式：不参与布局宽度。列表里右对齐的内容要么自己有内边距，
// 要么按 `width - bar.width` 让开（见 ResourceDetailPage.oldList 的注释）。
ScrollBar {
    id: bar

    policy: ScrollBar.AsNeeded
    // 命中区 14px：滑块 6px + 右侧 8px 让位给窗口缩放热区
    implicitWidth: 14
    implicitHeight: 14
    leftPadding: 0
    rightPadding: 8
    topPadding: 0
    bottomPadding: 0

    // 是否处于「刚滚过 / 刚悬停」的活跃期；超时就淡出
    property bool hot: false
    readonly property bool overHot: hoverH.hovered || bar.pressed
    readonly property int handleThickness: 6

    // 真的溢出了吗（留 8px 容差，躲开异步填充期的抖动）
    readonly property bool overflowing: {
        var f = bar.parent
        if (!f) return false
        var ch = f.contentHeight
        if (typeof ch === "number" && ch > 0) return (ch - f.height) > 8
        return bar.size < 1
    }
    // 没溢出时彻底隐藏：既不留残条，也不在右边缘偷偷吃掉鼠标
    visible: bar.overflowing

    function wake() {
        bar.hot = true
        idle.restart()
    }

    opacity: (bar.hot || bar.overHot) ? 1 : 0
    Behavior on opacity {
        NumberAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard }
    }

    // 2 秒不用就藏起来
    Timer {
        id: idle
        interval: 2000
        onTriggered: bar.hot = false
    }

    onPositionChanged: bar.wake()
    onSizeChanged: bar.wake()
    onActiveChanged: if (bar.active) bar.wake()
    onPressedChanged: if (bar.pressed) bar.wake()

    HoverHandler {
        id: hoverH
        onHoveredChanged: if (hoverH.hovered) bar.wake()
    }

    contentItem: Rectangle {
        implicitWidth: bar.handleThickness
        implicitHeight: bar.handleThickness
        radius: bar.handleThickness / 2
        color: (hoverH.hovered || bar.pressed) ? Theme.fg4 : Theme.line3
        Behavior on color {
            ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard }
        }
    }

    // Win11 没有轨道：整条底槽一律不画
    background: Item {}
}
