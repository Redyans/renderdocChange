#pragma once

#include <QApplication>
#include <QPainter>
#include <QRegularExpression>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTextLayout>
#include <QTextOption>
#include <QWidget>

// Tokenise only painted source rows. Leave the tree's original text and font roles intact.
class ShaderSourceDelegate : public QStyledItemDelegate
{
public:
  explicit ShaderSourceDelegate(QObject *parent) : QStyledItemDelegate(parent) {}

  void paint(QPainter *painter, const QStyleOptionViewItem &option,
             const QModelIndex &index) const override
  {
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    QStyle *style = opt.widget ? opt.widget->style() : QApplication::style();
    const QString text = opt.text;
    const QRect rect = style->subElementRect(QStyle::SE_ItemViewItemText, &opt, opt.widget);
    opt.text.clear();
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);
    if(text.isEmpty() || rect.isEmpty())
      return;

    const bool selected = opt.state & QStyle::State_Selected;
    const QColor ink = opt.palette.color(selected ? QPalette::HighlightedText : QPalette::Text);
    const bool dark = opt.palette.color(QPalette::Base).lightness() < 128;
    // i18n-ignore: HLSL and GLSL lexical tokens, in priority order.
    static const QRegularExpression tokens(QStringLiteral(
        "(//.*|/\\*.*?(?:\\*/|$))|(\"(?:\\\\.|[^\"\\\\])*\")|(#[ \\t]*\\w+)|"
        "\\b(if|else|for|while|do|switch|case|default|return|break|continue|discard|struct|"
        "cbuffer|uniform|static|const|in|out|inout|inline|layout|lowp|mediump|highp|true|false)\\b|"
        "\\b(void|(?:float|half|fixed|double|bool|uint|int|min16float)[1-4]?(?:x[1-4])?|"
        "[biud]?vec[2-4]|mat[2-4](?:x[2-4])?|(?:RW)?Texture\\w*|[sS]ampler\\w*)\\b|"
        "(\\b0[xX][\\da-fA-F]+[uU]?|(?:\\b\\d+\\.?\\d*|\\.\\d+)(?:[eE][+-]?\\d+)?[hHfFuU]?)|"
        "\\b([A-Za-z_]\\w*)(?=\\s*\\()"));
    const int colors[] = {0, dark ? 0x8fc58c : 0x34733b, dark ? 0xe6a37e : 0x984124,
                          dark ? 0xd5a6f5 : 0x833ea8, dark ? 0xc9a0ef : 0x7628a6,
                          dark ? 0x71c6fa : 0x075da7, dark ? 0xb9d699 : 0x636600,
                          dark ? 0xf0d890 : 0x865606};
    QVector<QTextLayout::FormatRange> ranges;
    QRegularExpressionMatchIterator it = tokens.globalMatch(text);
    while(it.hasNext())
    {
      const QRegularExpressionMatch match = it.next();
      const int kind = match.lastCapturedIndex();
      QTextLayout::FormatRange range;
      range.start = match.capturedStart();
      range.length = match.capturedLength();
      if(!selected && (opt.state & QStyle::State_Enabled))
        range.format.setForeground(QColor::fromRgb(colors[kind]));
      if(kind == 7)
        range.format.setFontWeight(QFont::Bold);
      ranges.append(range);
    }

    QTextLayout layout(text, opt.font, painter->device());
    QTextOption format;
    format.setWrapMode(QTextOption::NoWrap);
    format.setTextDirection(Qt::LeftToRight);
    layout.setTextOption(format);
    layout.setFormats(ranges);
    layout.beginLayout();
    QTextLine line = layout.createLine();
    if(line.isValid())
      line.setLineWidth(rect.width());
    layout.endLayout();
    if(!line.isValid())
      return;

    painter->save();
    painter->setClipRect(rect, Qt::IntersectClip);
    painter->setPen(ink);
    const int pad = style->pixelMetric(QStyle::PM_FocusFrameHMargin, &opt, opt.widget) + 1;
    layout.draw(painter, QPointF(rect.x() + pad, rect.y() + (rect.height() - line.height()) / 2));
    painter->restore();
  }
};
