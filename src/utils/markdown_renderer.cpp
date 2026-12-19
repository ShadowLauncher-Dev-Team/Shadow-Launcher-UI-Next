// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#include "markdown_renderer.h"

#include <QColor>
#include <QRegularExpression>
#include <QStringList>
#include <QVector>

namespace ShadowLauncher {
namespace {

struct Palette {
    QString fg       = QStringLiteral("#e8ebf2");
    QString fg2      = QStringLiteral("#98a1ae");
    QString fg3      = QStringLiteral("#868f9d");
    QString accent   = QStringLiteral("#7aa7ff");
    QString codeBg   = QStringLiteral("#12151c");
    QString codeFg   = QStringLiteral("#d6e2ff");
    QString line     = QStringLiteral("#262b35");
    QString strong   = QStringLiteral("#ffffff");
    QString quoteFg  = QStringLiteral("#98a1ae");
};

QString colorOf(const QVariantMap& map, const QString& key, const QString& fallback)
{
    const QVariant v = map.value(key);
    if (!v.isValid()) return fallback;
    if (v.canConvert<QColor>()) {
        const QColor c = v.value<QColor>();
        if (c.isValid()) return c.name(QColor::HexRgb);
    }
    const QString s = v.toString().trimmed();
    if (s.startsWith(QLatin1Char('#')) && (s.size() == 7 || s.size() == 4 || s.size() == 9))
        return s;
    return fallback;
}

Palette paletteFrom(const QVariantMap& map)
{
    Palette p;
    p.fg      = colorOf(map, QStringLiteral("fg"), p.fg);
    p.fg2     = colorOf(map, QStringLiteral("fg2"), p.fg2);
    p.fg3     = colorOf(map, QStringLiteral("fg3"), p.fg3);
    p.accent  = colorOf(map, QStringLiteral("accent"), p.accent);
    p.codeBg  = colorOf(map, QStringLiteral("codeBg"), p.codeBg);
    p.codeFg  = colorOf(map, QStringLiteral("codeFg"), p.codeFg);
    p.line    = colorOf(map, QStringLiteral("line"), p.line);
    p.strong  = colorOf(map, QStringLiteral("strong"), p.strong);
    p.quoteFg = colorOf(map, QStringLiteral("quoteFg"), p.quoteFg);
    return p;
}

QString esc(const QString& s)
{
    QString out;
    out.reserve(s.size() + 16);
    for (const QChar ch : s) {
        if (ch == QLatin1Char('&'))       out += QStringLiteral("&amp;");
        else if (ch == QLatin1Char('<'))  out += QStringLiteral("&lt;");
        else if (ch == QLatin1Char('>'))  out += QStringLiteral("&gt;");
        else                               out += ch;
    }
    return out;
}

QString escAttr(const QString& s)
{
    QString out = esc(s);
    out.replace(QLatin1Char('"'), QStringLiteral("&quot;"));
    return out;
}

bool isSafeUrl(const QString& url)
{
    const QString u = url.trimmed().toLower();
    return u.startsWith(QStringLiteral("http://"))
        || u.startsWith(QStringLiteral("https://"))
        || u.startsWith(QStringLiteral("mailto:"));
}

// 去掉链接目标里的可选标题：[text](url "title") → url
QString cleanLinkTarget(const QString& raw)
{
    QString t = raw.trimmed();
    int sp = -1;
    for (int i = 0; i < t.size(); ++i) {
        if (t[i].isSpace()) { sp = i; break; }
    }
    if (sp > 0) t = t.left(sp);
    if (t.startsWith(QLatin1Char('<')) && t.endsWith(QLatin1Char('>')))
        t = t.mid(1, t.size() - 2);
    return t;
}

bool isIdentChar(QChar c) { return c.isLetterOrNumber() || c == QLatin1Char('_'); }

// 行内语法：代码、链接、自动链接、粗体、斜体、删除线、转义、HTML 转义
QString inlineFormat(const QString& text, const Palette& p);

QString inlineFormat(const QString& text, const Palette& p)
{
    QString out;
    out.reserve(text.size() + 32);
    const int n = text.size();
    int i = 0;
    while (i < n) {
        const QChar c = text[i];

        // 反斜杠转义标点
        if (c == QLatin1Char('\\') && i + 1 < n && text[i + 1].isPunct()) {
            out += esc(QString(text[i + 1]));
            i += 2;
            continue;
        }

        // 行内代码：`code` / ``code``
        if (c == QLatin1Char('`')) {
            int run = 0;
            while (i + run < n && text[i + run] == QLatin1Char('`')) ++run;
            const QString fence(run, QLatin1Char('`'));
            const int close = text.indexOf(fence, i + run);
            if (close > i + run) {
                QString code = text.mid(i + run, close - (i + run));
                if (code.size() >= 2 && code.startsWith(QLatin1Char(' ')) && code.endsWith(QLatin1Char(' ')))
                    code = code.mid(1, code.size() - 2);
                out += QStringLiteral("<span style=\"font-family:'Cascadia Mono','Consolas','Courier New',monospace; color:%1;\">%2</span>")
                           .arg(p.codeFg, esc(code));
                i = close + run;
                continue;
            }
        }

        // 图片 ![alt](url) → 与链接同样处理（只显示 alt 文字/链接，不加载远程图）
        if (c == QLatin1Char('!') && i + 1 < n && text[i + 1] == QLatin1Char('[')) {
            i++;   // 落到链接分支，方括号在 i 位置
            continue;
        }

        // 链接 [text](url)
        if (c == QLatin1Char('[')) {
            const int closeBracket = text.indexOf(QLatin1Char(']'), i + 1);
            if (closeBracket > i && closeBracket + 1 < n && text[closeBracket + 1] == QLatin1Char('(')) {
                const int closeParen = text.indexOf(QLatin1Char(')'), closeBracket + 2);
                if (closeParen > closeBracket + 1) {
                    const QString label = text.mid(i + 1, closeBracket - (i + 1));
                    const QString url = cleanLinkTarget(text.mid(closeBracket + 2, closeParen - (closeBracket + 2)));
                    if (isSafeUrl(url)) {
                        out += QStringLiteral("<a href=\"%1\" style=\"color:%2; text-decoration:none;\">%3</a>")
                                   .arg(escAttr(url), p.accent, inlineFormat(label, p));
                    } else {
                        out += inlineFormat(label, p);
                    }
                    i = closeParen + 1;
                    continue;
                }
            }
        }

        // 自动链接 <https://...>
        if (c == QLatin1Char('<')) {
            const int gt = text.indexOf(QLatin1Char('>'), i + 1);
            if (gt > i) {
                const QString url = text.mid(i + 1, gt - (i + 1)).trimmed();
                if (isSafeUrl(url)) {
                    out += QStringLiteral("<a href=\"%1\" style=\"color:%2; text-decoration:none;\">%3</a>")
                               .arg(escAttr(url), p.accent, esc(url));
                    i = gt + 1;
                    continue;
                }
            }
        }

        // 粗体 **text** / __text__
        if ((c == QLatin1Char('*') || c == QLatin1Char('_')) && i + 1 < n && text[i + 1] == c) {
            if (c == QLatin1Char('_') && i > 0 && isIdentChar(text[i - 1])) {
                out += esc(QString(c)); ++i; continue;
            }
            const QString marker = QString(c) + QString(c);
            const int close = text.indexOf(marker, i + 2);
            if (close > i + 2) {
                out += QStringLiteral("<b style=\"color:%1;\">%2</b>")
                           .arg(p.strong, inlineFormat(text.mid(i + 2, close - (i + 2)), p));
                i = close + 2;
                continue;
            }
        }

        // 删除线 ~~text~~
        if (c == QLatin1Char('~') && i + 1 < n && text[i + 1] == QLatin1Char('~')) {
            const int close = text.indexOf(QStringLiteral("~~"), i + 2);
            if (close > i + 2) {
                out += QStringLiteral("<s>%1</s>").arg(inlineFormat(text.mid(i + 2, close - (i + 2)), p));
                i = close + 2;
                continue;
            }
        }

        // 斜体 *text* / _text_
        if (c == QLatin1Char('*') || c == QLatin1Char('_')) {
            const QChar prev = i > 0 ? text[i - 1] : QChar();
            const QChar next = i + 1 < n ? text[i + 1] : QChar();
            const bool blocked = c == QLatin1Char('_') && isIdentChar(prev);
            if (!blocked && !next.isSpace() && next != c) {
                const int close = text.indexOf(c, i + 1);
                if (close > i + 1 && text[close - 1] != QLatin1Char('\\')
                    && !(close + 1 < n && text[close + 1] == c)
                    && (c != QLatin1Char('_') || close + 1 >= n || !isIdentChar(text[close + 1]))) {
                    out += QStringLiteral("<i>%1</i>").arg(inlineFormat(text.mid(i + 1, close - (i + 1)), p));
                    i = close + 1;
                    continue;
                }
            }
        }

        out += esc(QString(c));
        ++i;
    }
    return out;
}

QString expandTabs(const QString& s)
{
    QString out;
    for (const QChar c : s) {
        if (c == QLatin1Char('\t')) out += QStringLiteral("    ");
        else out += c;
    }
    return out;
}

struct ListItem {
    bool ok = false;
    int indent = 0;
    bool ordered = false;
    QString text;
};

ListItem parseListItem(const QString& raw)
{
    ListItem it;
    const QString line = expandTabs(raw);
    static const QRegularExpression ulRe(QStringLiteral("^( *)([-*+])\\s+(.*)$"));
    static const QRegularExpression olRe(QStringLiteral("^( *)(\\d+)[.)]\\s+(.*)$"));
    QRegularExpressionMatch m = ulRe.match(line);
    if (m.hasMatch()) {
        it.ok = true; it.indent = m.captured(1).size(); it.ordered = false; it.text = m.captured(3);
        return it;
    }
    m = olRe.match(line);
    if (m.hasMatch()) {
        it.ok = true; it.indent = m.captured(1).size(); it.ordered = true; it.text = m.captured(3);
        return it;
    }
    return it;
}

QStringList splitTableRow(const QString& line)
{
    QString s = line.trimmed();
    if (s.startsWith(QLatin1Char('|'))) s = s.mid(1);
    if (s.endsWith(QLatin1Char('|'))) s.chop(1);
    QStringList cells;
    QString cur;
    for (int i = 0; i < s.size(); ++i) {
        const QChar c = s[i];
        if (c == QLatin1Char('\\') && i + 1 < s.size() && s[i + 1] == QLatin1Char('|')) {
            cur += QLatin1Char('|'); ++i; continue;
        }
        if (c == QLatin1Char('|')) { cells << cur.trimmed(); cur.clear(); continue; }
        cur += c;
    }
    cells << cur.trimmed();
    return cells;
}

bool isTableSeparator(const QString& line)
{
    if (!line.contains(QLatin1Char('|')) && !line.contains(QLatin1Char('-'))) return false;
    const QString s = line.trimmed();
    if (!s.contains(QLatin1Char('-'))) return false;
    const QStringList cells = splitTableRow(s);
    if (cells.isEmpty()) return false;
    static const QRegularExpression cellRe(QStringLiteral("^:?-{3,}:?$"));
    for (const QString& c : cells) {
        if (!cellRe.match(c).hasMatch()) return false;
    }
    // 至少要有一个 '|' 或在行内出现多列，避免把普通 "---" 误判成表格
    return s.contains(QLatin1Char('|'));
}

bool isHorizontalRule(const QString& trimmed)
{
    static const QRegularExpression hrRe(QStringLiteral("^(\\*\\s*){3,}$|^(-\\s*){3,}$|^(_\\s*){3,}$"));
    return hrRe.match(trimmed).hasMatch();
}

bool isTableStart(const QStringList& lines, int i)
{
    if (i + 1 >= lines.size()) return false;
    if (!lines[i].contains(QLatin1Char('|'))) return false;
    return isTableSeparator(lines[i + 1]);
}

void renderBlocks(const QStringList& lines, int start, int end, const Palette& p, QString& out);

int renderList(const QStringList& lines, int i, int baseIndent, const Palette& p, QString& out)
{
    ListItem first = parseListItem(lines[i]);
    if (!first.ok) return i;
    const bool ordered = first.ordered;
    // 嵌套列表（baseIndent>0）给左侧缩进：Qt 富文本对「li 内嵌 ul」的默认缩进不叠加
    const QString listStyle = baseIndent > 0
        ? QStringLiteral("margin-top:4px; margin-bottom:4px; margin-left:24px; -qt-list-indent:1;")
        : QStringLiteral("margin-top:6px; margin-bottom:6px; -qt-list-indent:1;");
    out += ordered ? QStringLiteral("<ol style=\"%1\">").arg(listStyle)
                   : QStringLiteral("<ul style=\"%1\">").arg(listStyle);
    bool liOpen = false;
    const int n = lines.size();
    while (i < n) {
        if (lines[i].trimmed().isEmpty()) break;
        ListItem it = parseListItem(lines[i]);
        if (!it.ok) break;
        if (it.indent < baseIndent) break;
        if (it.indent > baseIndent) {
            // 嵌套列表：递归结果直接放进当前（尚未闭合的）<li> 内
            if (!liOpen) break;
            const int before = i;
            i = renderList(lines, i, it.indent, p, out);
            if (i == before) break;
            continue;
        }
        if (it.ordered != ordered) break;   // 同级切换列表类型：交给外层开新列表
        if (liOpen) out += QStringLiteral("</li>");
        QString text = it.text;
        QString prefix;
        if (text.startsWith(QStringLiteral("[ ] "))) {
            prefix = QStringLiteral("<span style=\"font-family:'Cascadia Mono','Consolas',monospace; color:%1;\">[ ]</span> ").arg(p.fg3);
            text = text.mid(4);
        } else if (text.startsWith(QStringLiteral("[x] ")) || text.startsWith(QStringLiteral("[X] "))) {
            prefix = QStringLiteral("<span style=\"font-family:'Cascadia Mono','Consolas',monospace; color:%1;\">[x]</span> ").arg(p.accent);
            text = text.mid(4);
        }
        out += QStringLiteral("<li style=\"margin-bottom:4px;\">%1%2").arg(prefix, inlineFormat(text, p));
        liOpen = true;
        ++i;
    }
    if (liOpen) out += QStringLiteral("</li>");
    out += ordered ? QStringLiteral("</ol>") : QStringLiteral("</ul>");
    return i;
}

bool startsBlock(const QStringList& lines, int i)
{
    if (i >= lines.size()) return true;
    const QString t = lines[i].trimmed();
    if (t.isEmpty()) return true;
    if (t.startsWith(QStringLiteral("```")) || t.startsWith(QStringLiteral("~~~"))) return true;
    static const QRegularExpression atxRe(QStringLiteral("^#{1,6}\\s+"));
    if (atxRe.match(t).hasMatch()) return true;
    if (t.startsWith(QLatin1Char('>'))) return true;
    if (isHorizontalRule(t)) return true;
    if (parseListItem(lines[i]).ok) return true;
    if (isTableStart(lines, i)) return true;
    return false;
}

void renderBlocks(const QStringList& lines, int start, int end, const Palette& p, QString& out)
{
    int i = start;
    static const QRegularExpression atxRe(QStringLiteral("^(#{1,6})\\s+(.*?)\\s*#*\\s*$"));
    static const QRegularExpression fenceRe(QStringLiteral("^(`{3,}|~{3,})\\s*([A-Za-z0-9_+-]*)\\s*$"));
    static const int headingSize[7] = { 13, 22, 18, 16, 14, 13, 12 };
    while (i < end) {
        const QString raw = lines[i];
        const QString t = raw.trimmed();
        if (t.isEmpty()) { ++i; continue; }

        // 围栏代码块
        const QRegularExpressionMatch fenceM = fenceRe.match(t);
        if (fenceM.hasMatch()) {
            const QString fence = fenceM.captured(1);
            const QChar fch = fence[0];
            int fenceLen = fence.size();
            QStringList code;
            ++i;
            while (i < end) {
                const QString ct = lines[i].trimmed();
                if (ct.startsWith(QString(fch).repeated(fenceLen)) && ct.size() >= fenceLen) { ++i; break; }
                code << lines[i];
                ++i;
            }
            out += QStringLiteral("<pre style=\"font-family:'Cascadia Mono','Consolas','Courier New',monospace; font-size:12px; color:%1;\">%2</pre>")
                       .arg(p.codeFg, esc(code.join(QLatin1Char('\n'))));
            continue;
        }

        // ATX 标题
        const QRegularExpressionMatch h = atxRe.match(t);
        if (h.hasMatch()) {
            const int lvl = qBound(1, h.captured(1).size(), 6);
            out += QStringLiteral("<p style=\"font-size:%1px; font-weight:700; color:%2; margin-top:10px; margin-bottom:4px;\">%3</p>")
                       .arg(headingSize[lvl]).arg(p.strong, inlineFormat(h.captured(2), p));
            ++i;
            continue;
        }

        // 分隔线
        if (isHorizontalRule(t)) {
            out += QStringLiteral("<hr style=\"color:%1;\"/>").arg(p.line);
            ++i;
            continue;
        }

        // 引用块
        if (t.startsWith(QLatin1Char('>'))) {
            QStringList inner;
            while (i < end) {
                QString l = lines[i];
                QString trimmed = l.trimmed();
                if (!trimmed.startsWith(QLatin1Char('>'))) break;
                QString stripped = trimmed.mid(1);
                if (stripped.startsWith(QLatin1Char(' '))) stripped = stripped.mid(1);
                inner << stripped;
                ++i;
            }
            QString innerHtml;
            renderBlocks(inner, 0, inner.size(), p, innerHtml);
            out += QStringLiteral("<blockquote style=\"margin-left:10px; color:%1;\">%2</blockquote>")
                       .arg(p.quoteFg, innerHtml);
            continue;
        }

        // GFM 表格
        if (isTableStart(lines, i)) {
            const QStringList header = splitTableRow(lines[i]);
            i += 2;   // 跳过表头与分隔行
            const QString cellStyle = QStringLiteral("padding:5px 9px; border-color:%1; vertical-align:top;").arg(p.line);
            out += QStringLiteral("<table border=\"1\" cellspacing=\"0\" cellpadding=\"4\" width=\"100%\" style=\"border-collapse:collapse; border-color:%1; margin-top:6px; margin-bottom:6px;\">").arg(p.line);
            out += QStringLiteral("<tr>");
            for (const QString& hc : header) {
                out += QStringLiteral("<th align=\"left\" style=\"%1 color:%2; font-weight:700;\">%3</th>")
                           .arg(cellStyle, p.strong, inlineFormat(hc, p));
            }
            out += QStringLiteral("</tr>");
            while (i < end) {
                if (lines[i].trimmed().isEmpty() || !lines[i].contains(QLatin1Char('|'))) break;
                const QStringList cells = splitTableRow(lines[i]);
                if (cells.size() == 1 && cells[0].isEmpty()) break;
                out += QStringLiteral("<tr>");
                const int cols = qMax(header.size(), cells.size());
                for (int c = 0; c < cols; ++c) {
                    const QString cell = c < cells.size() ? cells[c] : QString();
                    out += QStringLiteral("<td style=\"%1 color:%2;\">%3</td>")
                               .arg(cellStyle, p.fg, inlineFormat(cell, p));
                }
                out += QStringLiteral("</tr>");
                ++i;
            }
            out += QStringLiteral("</table>");
            continue;
        }

        // 列表
        const ListItem li = parseListItem(lines[i]);
        if (li.ok) {
            const int before = i;
            i = renderList(lines, i, li.indent, p, out);
            if (i == before) ++i;
            continue;
        }

        // 段落：连续非块起始行
        QStringList para;
        while (i < end && !startsBlock(lines, i)) {
            para << lines[i].trimmed();
            ++i;
        }
        if (para.isEmpty()) { ++i; continue; }
        QString joined;
        for (int k = 0; k < para.size(); ++k) {
            if (k > 0) joined += QStringLiteral("<br/>");
            joined += inlineFormat(para[k], p);
        }
        out += QStringLiteral("<p style=\"margin-top:6px; margin-bottom:6px; line-height:160%;\">%1</p>").arg(joined);
    }
}

} // namespace

QString MarkdownRenderer::toHtml(const QString& markdown, const QVariantMap& palette)
{
    const Palette p = paletteFrom(palette);
    QString md = markdown;
    md.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    md.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    // 去掉 HTML 注释
    static const QRegularExpression commentRe(QStringLiteral("<!--.*?-->"),
                                              QRegularExpression::DotMatchesEverythingOption);
    md.remove(commentRe);

    QStringList lines = md.split(QLatin1Char('\n'));
    QString out;
    out.reserve(md.size() * 2 + 128);
    renderBlocks(lines, 0, lines.size(), p, out);
    return out;
}

} // namespace ShadowLauncher
