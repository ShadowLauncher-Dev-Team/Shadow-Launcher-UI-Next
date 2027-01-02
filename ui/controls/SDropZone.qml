import QtQuick
import ShadowLauncher.Next

// 通用「拖入文件」投放区。
// 当前由 StageShell 在整窗挂唯一一个（页面内不再各挂一个，多个 DropArea 会抢同一个拖拽事件）。
//
// 用法：
//   SDropZone {
//       anchors.fill: parent
//       active: page.dragActive          // 由外部或内部状态控制
//       accept: [".jar", ".zip", ".mrpack"]
//       onDropped: (urls) => page.handleDrop(urls)
//   }
//
// 设计约束（项目铁律）：
//   · 不使用任何 emoji / Unicode 图标，提示文字纯文本；图标用 SIcon
//   · 动画只用 Theme.dur* / Theme.ease*
//   · font.pixelSize 用整数
//   · 只挂一个接收器：多页面各挂一个会互相抢拖拽事件
//
// 2026-11-13 踩过的两个坑（都实测过，别再写回去）：
//   ① 根 Item 写 visible: parent/self 的某个"状态" → 常态不可见时 DropArea 收不到任何
//      拖拽事件（ENTERED 都不来），而且第一次修成 visible: containsDrag 会变成
//      "不可见→收不到事件→containsDrag 永远 false" 的死循环。
//   ② 遮罩用不透明底色 → 拖拽时整页被盖死。
//   正解：根 Item 常驻可见（它没有绘制内容，不挡不吞），可见性只给遮罩层。
Item {
    id: root

    property bool active: true
    // 页内拖拽（收藏卡片拖到别的收藏夹）不归这里管：拖的是「界面里的一张卡」，
    // 不是文件。不摘出去的话整页会被「这里不接受这种文件」的红遮罩盖住，
    // 看着像整页都在拒绝，而且页内 DropArea 也被压住看不见高亮。
    property bool ignoreInAppDrag: false
    // 这一次拖拽本身是不是页内卡片（Drag.source 上带 isFavCardDrag）。
    // 光靠上面的状态位会有一个时序缝：拖拽刚成立时遮罩可能先收到 Entered，
    // 那时上层还没来得及把 ignoreInAppDrag 置上，所以还要按来源再判一道。
    property bool suppressed: false
    function inAppDrag(d) { return !!(d && d.source && d.source.isFavCardDrag) }
    // 仅供视觉验收（--ui-drop-hint）：拖动无法脚本模拟，但遮罩长什么样可以。
    property bool forceShow: false
    // 允许的扩展名（小写，含点）；空数组表示不限制
    property var accept: []
    // 拖入内容是否合法：由外部决定（比如版本页只接受整合包）
    property bool showHint: true
    // 拖动过程中：这一批东西当前是否可接受（决定遮罩颜色和文案）
    property bool dropAllowed: false
    // 不可接受时的提示
    property string rejectTitle: qsTr("这里不接受这种文件")
    property string rejectBody: ""
    // 当前这次拖拽带了哪些扩展名（小写、含点），如 [".jar",".zip"]。
    // 上层据此决定遮罩说「松开以导入整合包」还是「松开以识别Mod」——
    // 同一个遮罩在不同文件上做的事不一样，文案不能写死。
    property var dragExts: []
    // 提示文案
    property string hintTitle: qsTr("松开以导入")
    property string hintBody: ""

    signal dropped(var urls)

    anchors.fill: parent
    // 注意：这个根 Item 必须保持 visible=true。
    //   DropArea 是「不可见就收不到拖拽事件」的（res-drop 用 qml.exe 双向探针验证过：
    //   父 Item visible=false 时连 ENTERED 都没有）。
    //   本控件自身没有任何绘制内容，常驻可见不会挡住页面，也不会吞点击。
    //   「拖拽时才出现提示」由下面的遮罩层自己控制。
    z: 500

    function extOf(u) {
        var s = String(u)
        var i = s.lastIndexOf(".")
        if (i < 0) return ""
        var q = s.indexOf("?", i)
        return (q < 0 ? s.substring(i) : s.substring(i, q)).toLowerCase()
    }

    function syncExts(urls) {
        var out = []
        for (var i = 0; i < urls.length; ++i) {
            var e = root.extOf(urls[i])
            if (e.length > 0 && out.indexOf(e) < 0) out.push(e)
        }
        root.dragExts = out
    }

    function filterUrls(list) {
        var out = []
        for (var i = 0; i < list.length; ++i) {
            var u = list[i]
            if (!root.accept || root.accept.length === 0) { out.push(u); continue }
            if (root.accept.indexOf(root.extOf(u)) >= 0) out.push(u)
        }
        return out
    }

    DropArea {
        id: dropOverlay
        anchors.fill: parent
        enabled: root.active && !root.ignoreInAppDrag

        // 拖动经过时就要给出"能不能放"的信号。等到松手才说不行，
        // 等于让用户白拖一次；遮罩还写着「松开以导入」更是误导。
        onEntered: (drag) => {
            root.suppressed = root.ignoreInAppDrag || root.inAppDrag(drag)
            if (root.suppressed) return
            root.syncExts(drag.urls)
            var ok = root.filterUrls(drag.urls)
            // 自定义 scheme 的拖拽（authlib-injector:...）urls 为空、内容在 text 里
            var hasText = drag.hasText && String(drag.text).length > 0
            root.dropAllowed = (ok.length > 0) || hasText
            if (!root.dropAllowed) drag.accept(Qt.IgnoreAction)  // 光标变"禁止"
        }
        onExited: {
            root.dropAllowed = false
            root.dragExts = []
            root.suppressed = false
        }
        onPositionChanged: (drag) => {
            if (root.ignoreInAppDrag || root.inAppDrag(drag)) { root.suppressed = true; return }
            // 有些来源在 entered 时还没把 text/urls 填好，这里补一次判定
            if (!root.dropAllowed) {
                root.syncExts(drag.urls)
                var ok2 = root.filterUrls(drag.urls)
                var hasText2 = drag.hasText && String(drag.text).length > 0
                if (ok2.length > 0 || hasText2) {
                    root.dropAllowed = true
                    drag.accept()
                }
            }
        }
        onDropped: (drop) => {
            if (root.suppressed || root.ignoreInAppDrag || root.inAppDrag(drop)) return
            root.syncExts(drop.urls)
            var urls = root.filterUrls(drop.urls)
            // 自定义 scheme 的拖拽（典型：authlib-injector:yggdrasil-server:https%3A...）
            // 系统不把它当文件，urls 是空的，内容只在 text 里。
            // 不读 text 的话表现就是「拖进去了但什么都没发生」。
            if (urls.length === 0 && drop.text && String(drop.text).length > 0) {
                var trimmed = String(drop.text).trim()
                if (trimmed.length > 0) urls = [trimmed]
            }
            if (urls.length === 0) { drop.accept() }
            root.dropped(urls)
        }

        Rectangle {
            anchors.fill: parent
            // 遮罩只在拖拽经过时出现：
            //   · 不用 root.visible 控制（会让 DropArea 收不到事件）
            //   · 也不用不透明底色（会盖死页面）
            visible: (dropOverlay.containsDrag && !root.ignoreInAppDrag && !root.suppressed) || root.forceShow
            color: Theme.scrim
            opacity: 0.88

            Rectangle {
                anchors.fill: parent
                anchors.margins: 10
                color: "transparent"
                radius: Theme.rMd
                border.width: 2
                // 能放：accent；不能放：danger。一眼可辨，不用等松手
                border.color: (root.dropAllowed || root.forceShow) ? Theme.accent : Theme.danger
                opacity: 0.55
                Behavior on border.color {
                    ColorAnimation { duration: Theme.durFast; easing.type: Theme.easeStandard }
                }
            }

            Column {
                anchors.centerIn: parent
                spacing: 6
                visible: root.showHint

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: (root.dropAllowed || root.forceShow) ? root.hintTitle : root.rejectTitle
                    color: (root.dropAllowed || root.forceShow) ? Theme.fg : Theme.dangerText
                    font.family: Theme.fontFamily
                    font.pixelSize: 15
                    font.weight: Font.DemiBold
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: Math.min(implicitWidth, parent.parent.width - 80)
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    // 不可接受时优先说"为什么不接受"
                    visible: (root.dropAllowed || root.forceShow) ? root.hintBody.length > 0
                                              : root.rejectBody.length > 0
                    text: (root.dropAllowed || root.forceShow) ? root.hintBody : root.rejectBody
                    color: Theme.fg3
                    font.family: Theme.fontFamily
                    font.pixelSize: 12
                }
            }
        }
    }
}
