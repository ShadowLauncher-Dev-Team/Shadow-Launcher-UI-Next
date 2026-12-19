// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
//
// 轻量 Markdown → Qt 富文本 HTML 渲染器（供「本次更新内容」弹窗使用）。
//
// 为什么不直接用 QML Text 的 Text.MarkdownText：
//   · 样式不可控（标题字号/颜色、代码块、链接色都写死），没法跟随 Theme 的深/浅两套配色；
//   · 不支持表格（发布说明里常用）、任务列表等 GFM 扩展。
// 这里覆盖发布说明常用语法，输出只含我们生成的标签（原文全部转义，防注入）：
//   标题 #~######、粗体/斜体/删除线、行内代码、围栏代码块、有序/无序列表（含嵌套）、
//   引用块、表格、分隔线、链接/自动链接、换行。
// 颜色通过 palette 传入（QML 取 Theme 令牌），缺省值按深色主题。
#pragma once

#include <QString>
#include <QVariantMap>

namespace ShadowLauncher {

class MarkdownRenderer {
public:
    /// palette 支持的键（缺省用深色主题值）：
    ///   fg / fg2 / fg3 / accent / codeBg / codeFg / line / strong / quoteFg
    static QString toHtml(const QString& markdown, const QVariantMap& palette = {});
};

} // namespace ShadowLauncher
