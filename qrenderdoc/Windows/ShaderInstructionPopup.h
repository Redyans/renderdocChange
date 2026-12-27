#pragma once

#include <QApplication>
#include <QDesktopWidget>
#include <QFontMetrics>
#include <QJsonObject>
#include <QPainter>
#include <QVector>
#include <QWidget>

class ShaderInstructionPopup : public QWidget
{
  Q_DECLARE_TR_FUNCTIONS(ShaderInstructionPopup)

public:
  explicit ShaderInstructionPopup(QWidget *parent)
      : QWidget(parent, Qt::ToolTip | Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput)
  {
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setFocusPolicy(Qt::NoFocus);
  }

  void showAt(QPoint globalPos, const QString &title, int count, int total,
              const QJsonObject &categories)
  {
    m_Title = title.simplified();
    m_Count = count;
    m_Total = total;
    m_Rows.clear();

    // Each instruction falls into exactly one metrics.py category. Group headers are
    // subtotals. The legacy "wait" field is a placeholder, never a measurement.
    const auto value = [&categories, count](const char *key) {
      if(count < 0 || (count > 0 && categories.isEmpty()))
        return -1;
      return qMax(0, categories.value(QLatin1String(key)).toInt());
    };
    const auto group = [this](const QString &label, int hueOffset) {
      m_Rows.push_back({label, 0, hueOffset, true});
      return m_Rows.size() - 1;
    };
    const auto detail = [this, &value](int parent, const QString &label, const char *key) {
      const int n = value(key);
      m_Rows[parent].count = n < 0 ? -1 : m_Rows[parent].count + n;
      m_Rows.push_back({label, n, m_Rows[parent].hueOffset, false});
    };
    const int alu = group(tr("ALU"), 0);
    detail(alu, tr("Float"), "aluFloat");
    detail(alu, tr("Half"), "aluHalf");
    detail(alu, tr("Integer"), "aluInteger");
    detail(alu, tr("Boolean"), "aluBoolean");
    detail(alu, tr("Complex"), "aluComplex");
    detail(alu, tr("Input interpolation"), "aluInputInterpolation");
    const int memory = group(tr("Memory"), -60);
    detail(memory, tr("Sample"), "memorySample");
    detail(memory, tr("Load"), "memoryLoad");
    detail(memory, tr("Store"), "memoryStore");
    m_Rows.push_back({tr("Control flow"), value("controlFlow"), 70, true});
    m_Rows.push_back({tr("Other"), value("other"), 180, true});

    const QRect screen = QApplication::desktop()->availableGeometry(globalPos).adjusted(4, 4, -4, -4);
    if(screen.isEmpty())
    {
      hide();
      return;
    }

    m_Bold = font();
    m_Bold.setBold(true);
    const QFontMetrics bold(m_Bold);
    m_RowHeight = bold.height() + 4;
    const int maxHeight = qMin(screen.height(), qMax(9 * m_RowHeight, screen.height() * 3 / 4));
    // On compact displays omit zero details first. Keep each non-empty breakdown complete,
    // or fall back to just its group total.
    if(cardHeight() > maxHeight)
    {
      for(int i = m_Rows.size() - 1; i >= 0; --i)
        if(!m_Rows[i].group && m_Rows[i].count <= 0)
          m_Rows.removeAt(i);
    }
    for(int i = 0; i < m_Rows.size() && cardHeight() > maxHeight; ++i)
    {
      while(i + 1 < m_Rows.size() && !m_Rows[i + 1].group)
        m_Rows.removeAt(i + 1);
    }
    m_RowHeight = qMin(m_RowHeight, qMax(1, (screen.height() - 24) / (m_Rows.size() + 4)));
    m_AmountWidth = qMax(bold.width(tr("Count")), bold.width(QString::number(qMax(0, count)))) + 8;
    m_ShareWidth = qMax(bold.width(tr("Local %")), bold.width(QStringLiteral("100.00%"))) + 8;
    m_LabelWidth = 0;
    for(const Row &row : m_Rows)
      m_LabelWidth = qMax(m_LabelWidth, bold.width(row.label) + (row.group ? 0 : 14));
    const int preferred = m_LabelWidth + m_AmountWidth + m_ShareWidth + 158;
    const QSize size(qMin(screen.width(), qMax(368, preferred)), qMin(screen.height(), cardHeight()));
    QRect card(globalPos + QPoint(16, 16), size);
    if(card.right() > screen.right())
      card.moveRight(globalPos.x() - 12);
    if(card.bottom() > screen.bottom())
      card.moveBottom(globalPos.y() - 10);
    card.moveLeft(qBound(screen.left(), card.left(), screen.right() - size.width() + 1));
    card.moveTop(qBound(screen.top(), card.top(), screen.bottom() - size.height() + 1));
    setGeometry(card);
    show();
    update();
  }

protected:
  void paintEvent(QPaintEvent *) override
  {
    QPainter painter(this);
    const QPalette colors = parentWidget() ? parentWidget()->palette() : palette();
    const QColor text = colors.color(QPalette::Text);
    const QColor base = colors.color(QPalette::Base);
    const QColor accent = colors.color(QPalette::Highlight);
    QColor separator = text;
    separator.setAlpha(48);
    painter.fillRect(rect(), base);
    painter.setPen(separator);
    painter.drawRect(rect().adjusted(0, 0, -1, -1));

    const int left = 12, right = width() - 12;
    int y = 8;
    const int shareX = qMax(left, right - m_ShareWidth);
    const int countX = qMax(left, shareX - m_AmountWidth);
    const int barX = qMin(left + m_LabelWidth + 8, countX);
    const auto label = [&](int x, int end, const QString &str, bool alignRight = false) {
      if(end <= x)
        return;
      const QRect area(x, y, end - x, m_RowHeight);
      painter.drawText(area, Qt::AlignVCenter | (alignRight ? Qt::AlignRight : Qt::AlignLeft),
                       painter.fontMetrics().elidedText(str, Qt::ElideRight, area.width()));
    };
    painter.setPen(text);
    painter.setFont(m_Bold);
    label(left, shareX - 4, m_Title);
    label(shareX, right, percent(m_Count, m_Total), true);
    y += m_RowHeight;
    painter.setFont(font());
    label(left, right,
          tr("%1 of %2 static SPIR-V instructions").arg(number(m_Count)).arg(number(m_Total)));
    y += m_RowHeight + 4;
    painter.fillRect(QRect(left, y - 2, right - left, 1), separator);
    label(left, countX - 4, tr("Category"));
    label(countX, shareX, tr("Count"), true);
    label(shareX, right, tr("Local %"), true);
    y += m_RowHeight;

    for(const Row &row : m_Rows)
    {
      QColor fill = accent;
      if(fill.hsvHue() >= 0)
        fill.setHsv((fill.hsvHue() + row.hueOffset + 360) % 360, fill.hsvSaturation(), fill.value());
      if(row.group)
      {
        QColor highlight = fill;
        highlight.setAlpha(26);
        painter.fillRect(QRect(1, y, width() - 2, m_RowHeight), highlight);
      }
      painter.setFont(row.group ? m_Bold : font());
      label(left + (row.group ? 0 : 14), barX - 4, row.label);
      label(countX, shareX, number(row.count), true);
      label(shareX, right, percent(row.count, m_Count), true);
      const int barWidth = countX - barX - 6;
      if(barWidth > 6 && m_Count > 0 && row.count >= 0 && row.count <= m_Count)
      {
        const int h = row.group ? 6 : 4;
        const QRect bar(barX, y + (m_RowHeight - h) / 2, barWidth, h);
        painter.fillRect(bar, separator);
        if(row.count > 0)
        {
          const double ratio = qMin(1.0, double(row.count) / m_Count);
          painter.fillRect(bar.x(), bar.y(), qMax(1, qRound(barWidth * ratio)), h, fill);
        }
      }
      y += m_RowHeight;
    }

    y += 4;
    const int waitEnd = qMin(right, left + painter.fontMetrics().width(tr("Wait")) + 8);
    label(left, waitEnd, tr("Wait"));
    painter.setFont(font());
    label(waitEnd, right, tr("Requires hardware sampling"), true);
  }

private:
  struct Row
  {
    QString label;
    qint64 count;
    int hueOffset;
    bool group;
  };

  int cardHeight() const { return (m_Rows.size() + 4) * m_RowHeight + 24; }

  static QString number(qint64 count)
  {
    return count < 0 ? QString(QChar(0x2014)) : QString::number(count);
  }

  static QString percent(qint64 count, int total)
  {
    if(count < 0 || total <= 0 || count > total)
      return QString(QChar(0x2014));
    const double share = 100.0 * count / total;
    if(count > 0 && share < 0.01)
      return QStringLiteral("<0.01%");
    return QString::number(share, 'f', 2) + QLatin1Char('%');
  }

  QString m_Title;
  QFont m_Bold;
  QVector<Row> m_Rows;
  int m_Count = 0, m_Total = 0;
  int m_RowHeight = 0, m_LabelWidth = 0, m_AmountWidth = 0, m_ShareWidth = 0;
};
