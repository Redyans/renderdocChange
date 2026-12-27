#pragma once

#include <QCoreApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QWidget>
#include <algorithm>
#include <cmath>
#include <functional>

// Single-metric timeline. All positions, including a selection, refer to monotonic session
// milliseconds. No polling here: the owner publishes data, and only the cursor moves on hover.
class PerformancePlot : public QWidget
{
  Q_DECLARE_TR_FUNCTIONS(PerformancePlot)

public:
  struct Point
  {
    qint64 ms = 0;
    double value = -1;
    int marker = 0;    // 1 = trigger requested, 2 = associated capture available
  };

  explicit PerformancePlot(QWidget *parent) : QWidget(parent)
  {
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setAccessibleName(tr("Performance timeline"));
    setAccessibleDescription(
        tr("Click a sample or drag a range. Left and right step through samples. Up and down "
           "select the high and low. Esc clears the selection."));
  }

  QSize sizeHint() const override { return QSize(560, 136); }
  QSize minimumSizeHint() const override
  {
    return QSize(160, qMax(122, fontMetrics().height() * 7));
  }

  std::function<void(qint64, qint64)> onSelected;

  void setSelection(qint64 firstMs, qint64 lastMs)
  {
    if(firstMs < 0 || lastMs < 0)
      firstMs = lastMs = -1;
    m_First = qMin(firstMs, lastMs);
    m_Last = qMax(firstMs, lastMs);
    if(!m_Dragging && m_Caret != m_First && m_Caret != m_Last)
      m_Caret = m_Last;
    update();
  }

  // Points are ordered by time. Missing values break the curve, but capture markers on
  // those samples remain visible and selectable even when this metric is unavailable.
  void setSeries(const QVector<Point> &points, qint64 endMs, int spanSeconds, QString unit,
                 double threshold, bool lowIsBad)
  {
    m_End = endMs;
    m_Span = qint64(qMax(spanSeconds, 1)) * 1000;
    m_Unit = unit;
    m_Threshold = qIsFinite(threshold) ? threshold : -1;
    m_LowIsBad = lowIsBad;
    m_Points.clear();
    m_Markers.clear();
    m_Peak = m_Trough = -1;
    int count = 0;
    m_Average = 0;
    bool gap = true;
    const auto first = std::lower_bound(points.cbegin(), points.cend(), m_End - m_Span,
                                        [](const Point &p, qint64 t) { return p.ms < t; });
    for(auto it = first; it != points.cend() && it->ms <= m_End; ++it)
    {
      const Point &pt = *it;
      const bool valid = qIsFinite(pt.value) && pt.value >= 0;
      if(valid || pt.marker)
      {
        const int index = m_Points.size();
        if(pt.marker)
          m_Markers.push_back(index);
        m_Points.push_back({pt.ms, valid ? pt.value : -1, pt.marker, gap});
        if(valid)
        {
          if(m_Peak < 0 || pt.value > m_Points[m_Peak].value)
            m_Peak = index;
          if(m_Trough < 0 || pt.value < m_Points[m_Trough].value)
            m_Trough = index;
          m_Average += (pt.value - m_Average) / ++count;
        }
      }
      gap = !valid;
    }
    if(m_Points.isEmpty())
    {
      m_Dragging = false;
      m_Hover = -1;
    }
    m_Backdrop = QPixmap();
    update();
  }

protected:
  void paintEvent(QPaintEvent *) override
  {
    const qreal dpr = devicePixelRatioF();
    if(m_Backdrop.isNull() || m_Backdrop.devicePixelRatioF() != dpr ||
       m_Backdrop.size() != size() * dpr)
    {
      m_Backdrop = QPixmap(size() * dpr);
      m_Backdrop.setDevicePixelRatio(dpr);
      m_Backdrop.fill(palette().base().color());
      QPainter plot(&m_Backdrop);
      plot.setFont(font());
      drawSeries(plot);
    }

    QPainter p(this);
    p.drawPixmap(0, 0, m_Backdrop);
    p.setRenderHint(QPainter::Antialiasing);
    if(hasFocus())
    {
      p.setPen(QPen(m_Accent, 1));
      p.drawRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5));
    }
    if(m_Points.isEmpty() || !m_Area.isValid())
      return;

    const qint64 first = m_Dragging ? qMin(m_Anchor, m_Hover) : m_First;
    const qint64 last = m_Dragging ? qMax(m_Anchor, m_Hover) : m_Last;
    if(first >= 0 && first <= m_End && last >= m_End - m_Span)
    {
      const qreal left = qMax(m_Area.left(), x(first));
      const qreal right = qMin(m_Area.right(), x(last));
      if(first != last)
        p.fillRect(QRectF(left, m_Area.top(), right - left, m_Area.height()), fade(m_Accent, 46));
      p.setPen(QPen(m_Accent, 1.5));
      p.drawLine(QPointF(left, m_Area.top()), QPointF(left, m_Area.bottom()));
      if(right > left)
        p.drawLine(QPointF(right, m_Area.top()), QPointF(right, m_Area.bottom()));
    }

    const qint64 cursor = m_Hover >= 0 ? m_Hover : m_Caret;
    if(cursor >= 0)
    {
      const int i = findTime(cursor);
      if(i < m_Points.size() && m_Points[i].ms == cursor)
        drawCursor(p, m_Points[i]);
    }
  }

  void changeEvent(QEvent *e) override
  {
    if(e->type() == QEvent::PaletteChange || e->type() == QEvent::FontChange ||
       e->type() == QEvent::StyleChange || e->type() == QEvent::EnabledChange)
      m_Backdrop = QPixmap();
    QWidget::changeEvent(e);
  }

  void mouseMoveEvent(QMouseEvent *e) override
  {
    const qint64 t = hit(e->localPos());
    if(t != m_Hover)
    {
      m_Hover = t;
      update();
    }
  }

  void mousePressEvent(QMouseEvent *e) override
  {
    if(e->button() != Qt::LeftButton || (m_Hover = hit(e->localPos())) < 0)
      return QWidget::mousePressEvent(e);
    m_Anchor = m_Hover;
    m_Dragging = true;
    update();
  }

  void mouseReleaseEvent(QMouseEvent *e) override
  {
    if(e->button() != Qt::LeftButton || !m_Dragging)
      return QWidget::mouseReleaseEvent(e);
    m_Hover = hit(e->localPos());
    m_Dragging = false;
    select(m_Anchor, m_Hover);
  }

  void leaveEvent(QEvent *e) override
  {
    if(!m_Dragging && m_Hover >= 0)
    {
      m_Hover = -1;
      update();
    }
    QWidget::leaveEvent(e);
  }

  void keyPressEvent(QKeyEvent *e) override
  {
    if(e->key() == Qt::Key_Escape)
    {
      m_Dragging = false;
      m_Hover = -1;
      select(-1, -1);
      return;
    }
    if(m_Points.isEmpty() || m_Dragging)
      return QWidget::keyPressEvent(e);
    const int last = m_Points.size() - 1;
    int i = m_Caret < 0 ? -1 : findTime(m_Caret);
    switch(e->key())
    {
      case Qt::Key_Home: i = 0; break;
      case Qt::Key_End: i = last; break;
      case Qt::Key_Up: i = m_Peak; break;
      case Qt::Key_Down: i = m_Trough; break;
      case Qt::Key_Left: i = i < 0 ? last : qMax(0, i - 1); break;
      case Qt::Key_Right: i = qMin(last, i + 1); break;
      default: return QWidget::keyPressEvent(e);
    }
    if(i < 0)
      return;
    m_Hover = -1;
    const qint64 t = m_Points[i].ms;
    const qint64 anchor = m_Caret == m_Last ? m_First : m_Last;
    select((e->modifiers() & Qt::ShiftModifier) && anchor >= 0 ? anchor : t, t);
  }

private:
  struct Sample
  {
    qint64 ms;
    double value;
    int marker;
    bool start;
  };

  static QColor fade(QColor color, int alpha)
  {
    color.setAlpha(alpha);
    return color;
  }

  static QString number(double value)
  {
    return QString::number(value, 'f', value == std::floor(value) ? 0 : value < 100 ? 2 : 1);
  }

  qreal x(qint64 ms) const { return m_Area.right() - (m_End - ms) * m_Area.width() / m_Span; }
  qreal y(double value) const
  {
    return m_Area.bottom() - (value - m_Bottom) * m_Area.height() / (m_Top - m_Bottom);
  }

  int findTime(qint64 ms) const
  {
    return int(std::lower_bound(m_Points.cbegin(), m_Points.cend(), ms,
                                [](const Sample &s, qint64 t) { return s.ms < t; }) -
               m_Points.cbegin());
  }

  void select(qint64 anchor, qint64 end)
  {
    m_Caret = end;
    setSelection(anchor, end);
    if(onSelected)
      onSelected(m_First, m_Last);
  }

  qint64 hit(const QPointF &pos) const
  {
    if(m_Points.isEmpty() || !m_Area.isValid() ||
       (!m_Dragging && !m_Area.adjusted(-5, -6, 5, 6).contains(pos)))
      return -1;

    const qreal mouseX = qBound(m_Area.left(), pos.x(), m_Area.right());
    const qreal msPerPixel = m_Span / m_Area.width();
    const qint64 time = m_End - qRound64(msPerPixel * (m_Area.right() - mouseX));
    int best = qMin(findTime(time), m_Points.size() - 1);
    if(best > 0 && qAbs(m_Points[best - 1].ms - time) < qAbs(m_Points[best].ms - time))
      --best;

    // Give narrow peaks and capture flags a hit target even at five-minute zoom.
    double distance = 64.0;
    for(int i = findTime(time - qRound64(msPerPixel * 8)); i < m_Points.size(); ++i)
    {
      const Sample &pt = m_Points[i];
      const double dx = x(pt.ms) - mouseX;
      if(dx > 8)
        break;
      const double dy = y(pt.value) - pos.y();
      const double flag = pos.y() - m_Area.top();
      double score = pt.value < 0 ? distance : dx * dx + dy * dy;
      if(pt.marker)
        score = qMin(score, dx * dx + flag * flag);
      if(score < distance)
      {
        distance = score;
        best = i;
      }
    }
    return m_Points[best].ms;
  }

  void drawCursor(QPainter &p, const Sample &s) const
  {
    const qreal cx = x(s.ms);
    const QColor text = palette().text().color();
    p.setPen(QPen(fade(text, 160), 1, Qt::DashLine));
    p.drawLine(QPointF(cx, m_Area.top()), QPointF(cx, m_Area.bottom()));
    if(s.value >= 0)
    {
      p.setBrush(m_Accent);
      p.setPen(QPen(palette().base(), 1.5));
      p.drawEllipse(QPointF(cx, y(s.value)), 4.5, 4.5);
    }
    const QString time = QString::number(s.ms / 1000.0, 'f', 3);
    QString line =
        s.value >= 0 ? tr("%1 s   %2 %3").arg(time, number(s.value), m_Unit) : tr("%1 s").arg(time);
    if(s.marker == 2)
      line = tr("%1   RDC").arg(line);
    else if(s.marker == 1)
      line = tr("%1   Trigger").arg(line);
    const QFontMetrics fm = p.fontMetrics();
    line = fm.elidedText(line, Qt::ElideRight, qMax(1, width() - 24));
    const qreal w = fm.width(line) + 16;
    const qreal left = cx + w + 10 <= width() ? cx + 8 : qMax(3.0, cx - w - 8);
    const QRectF box(left, m_Area.top() + 6, w, fm.height() + 8);
    p.setPen(m_Accent);
    p.setBrush(palette().base());
    p.drawRoundedRect(box, 4, 4);
    p.setPen(text);
    p.drawText(box, Qt::AlignCenter, line);
  }

  void drawSeries(QPainter &p)
  {
    const QFontMetrics fm = p.fontMetrics();
    const int row = fm.height();
    const QColor text = palette().text().color();
    const bool dark = palette().base().color().lightness() < 128;
    const QColor link = palette().link().color();
    const int saturation = qMax(link.hslSaturation(), 145);
    const int lightness = dark ? 173 : 93;
    m_Accent = QColor::fromHsl(link.hslHue() < 0 ? 205 : link.hslHue(), saturation, lightness);
    const QColor warn = QColor::fromHsl(14, saturation, lightness);
    const QColor good = QColor::fromHsl(157, saturation, dark ? 145 : 78);
    const QColor high = m_LowIsBad ? good : warn;
    const QColor low = m_LowIsBad ? warn : good;
    const QColor grid = fade(text, 29);

    const double upper = m_Peak < 0 ? 1.0 : m_Points[m_Peak].value;
    const double lower = m_Trough < 0 ? 0.0 : m_Points[m_Trough].value;
    const double ceiling = qMax(upper, m_Threshold);
    const double floor = m_Threshold >= 0 ? qMin(lower, m_Threshold) : lower;
    const double pad = qMax(1.0, qMax(ceiling * 0.03, (ceiling - floor) * 0.1));
    const double span = ceiling - floor + pad * 2;
    const double step = std::pow(10.0, std::floor(std::log10(span)) - 1);
    m_Top = std::ceil((ceiling + pad) / step) * step;
    m_Bottom = qMax(0.0, std::floor((floor - pad) / step) * step);
    // Middle grid labels can include a decimal even when the endpoints are integers.
    const int margin = fm.width(QString::number(m_Top, 'f', 1)) + 16;
    m_Area = QRectF(margin, row + 16, width() - margin - 14, height() - 2 * row - 30);
    if(!m_Area.isValid())
      return;

    p.setPen(text);
    p.drawText(QRect(8, 4, width() - 16, row), Qt::AlignVCenter | Qt::AlignLeft, m_Unit);
    int left = fm.width(m_Unit) + 22;
    const auto legend = [&](const QColor &color, const QString &label, Qt::PenStyle style) {
      const int length = fm.width(label);
      if(left + length + 22 > width())
        return;
      p.setPen(QPen(color, 2, style));
      p.drawLine(left, 4 + row / 2, left + 11, 4 + row / 2);
      p.setPen(text);
      p.drawText(QRect(left + 16, 4, length + 2, row), Qt::AlignCenter, label);
      left += length + 31;
    };
    if(m_Peak >= 0)
    {
      legend(high, tr("High %1").arg(number(upper)), Qt::SolidLine);
      legend(low, tr("Low %1").arg(number(lower)), Qt::SolidLine);
      legend(text, tr("Mean %1").arg(number(m_Average)), Qt::DotLine);
      if(m_Threshold >= 0)
        legend(warn, tr("Limit %1").arg(number(m_Threshold)), Qt::DashLine);
    }

    const int bands = m_Area.height() > row * 6 ? 4 : 2;
    for(int i = 0; i <= bands; ++i)
    {
      const double v = m_Bottom + (m_Top - m_Bottom) * i / bands;
      const int cy = qRound(y(v));
      p.setPen(grid);
      p.drawLine(margin, cy, width() - 14, cy);
      if(m_Peak >= 0)
      {
        p.setPen(fade(text, 188));
        const QString label = QString::number(v, 'f', step >= 1.0 && i % bands == 0 ? 0 : 1);
        p.drawText(QRect(1, cy - row / 2, margin - 6, row), Qt::AlignRight | Qt::AlignVCenter, label);
      }
    }
    const int ticks = m_Area.width() > 425 ? 6 : m_Area.width() > 235 ? 4 : 2;
    for(int i = 0; i <= ticks; ++i)
    {
      const int cx = qRound(m_Area.left() + i * m_Area.width() / ticks);
      p.setPen(grid);
      p.drawLine(cx, qRound(m_Area.top()), cx, qRound(m_Area.bottom()));
      const QString time = tr("%1 s").arg(number((i - ticks) * (m_Span / 1000.0) / ticks));
      const int length = fm.width(time) + 2;
      const int start = qBound(1, cx - length / 2, qMax(1, width() - length - 4));
      p.setPen(fade(text, 188));
      p.drawText(QRect(start, height() - row - 4, length, row), Qt::AlignCenter, time);
    }

    p.setRenderHint(QPainter::Antialiasing);
    if(m_Peak < 0)
    {
      p.setPen(text);
      p.drawText(m_Area, Qt::AlignCenter | Qt::TextWordWrap, tr("No samples in this interval"));
    }
    else
    {
      p.setPen(QPen(fade(text, 147), 1.25, Qt::DotLine));
      p.drawLine(QPointF(m_Area.left(), y(m_Average)), QPointF(m_Area.right(), y(m_Average)));
      if(m_Threshold >= 0)
      {
        p.setPen(QPen(warn, 1.2, Qt::DashLine));
        p.drawLine(QPointF(m_Area.left(), y(m_Threshold)), QPointF(m_Area.right(), y(m_Threshold)));
      }
      drawCurve(p);
      const auto dot = [&](int index, const QColor &color) {
        const Sample &pt = m_Points[index];
        p.setBrush(color);
        p.setPen(QPen(palette().base(), 1.5));
        p.drawEllipse(QPointF(x(pt.ms), y(pt.value)), 4.0, 4.0);
      };
      dot(m_Peak, upper == lower ? m_Accent : high);
      if(upper != lower)
        dot(m_Trough, low);
    }

    for(int index : m_Markers)
    {
      const Sample &pt = m_Points[index];
      const bool ready = pt.marker == 2;
      const QColor color = ready ? good : warn;
      const qreal cx = x(pt.ms), top = m_Area.top();
      p.setPen(QPen(fade(color, 180), 1, Qt::DashLine));
      p.drawLine(QPointF(cx, top), QPointF(cx, m_Area.bottom()));
      p.setBrush(color);
      p.setPen(QPen(palette().base(), 1));
      QPolygonF flag;
      flag << QPointF(cx - 6, top) << QPointF(cx, top + 6) << QPointF(cx + 6, top);
      if(ready)
        flag << QPointF(cx, top - 6);
      p.drawPolygon(flag);
    }
  }

  void drawCurve(QPainter &p) const
  {
    QLinearGradient fill(m_Area.topLeft(), m_Area.bottomLeft());
    fill.setColorAt(0, fade(m_Accent, 80));
    fill.setColorAt(1, fade(m_Accent, 6));
    p.setPen(QPen(m_Accent, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    int i = 0;
    while(i < m_Points.size())
    {
      if(m_Points[i].value < 0)
      {
        ++i;
        continue;
      }
      const qreal start = x(m_Points[i].ms);
      QPainterPath line(QPointF(start, y(m_Points[i].value)));
      // In each logical pixel retain the first, both extrema in time order and the last
      // value. This bounds paint complexity while preserving short frame-time spikes.
      do
      {
        const int first = i++;
        const int pixel = qRound(x(m_Points[first].ms));
        int lo = first, hi = first;
        while(i < m_Points.size() && !m_Points[i].start && m_Points[i].value >= 0 &&
              qRound(x(m_Points[i].ms)) == pixel)
        {
          if(m_Points[i].value < m_Points[lo].value)
            lo = i;
          if(m_Points[i].value > m_Points[hi].value)
            hi = i;
          ++i;
        }
        for(int index : {first, qMin(lo, hi), qMax(lo, hi), i - 1})
          line.lineTo(x(m_Points[index].ms), y(m_Points[index].value));
      } while(i < m_Points.size() && !m_Points[i].start && m_Points[i].value >= 0);
      if(line.isEmpty())
        p.drawPoint(line.currentPosition());
      else
      {
        p.drawPath(line);
        line.lineTo(line.currentPosition().x(), m_Area.bottom());
        line.lineTo(start, m_Area.bottom());
        p.fillPath(line, fill);
      }
    }
  }

  QVector<Sample> m_Points;
  QVector<int> m_Markers;
  QPixmap m_Backdrop;
  QRectF m_Area;
  QString m_Unit;
  QColor m_Accent;
  double m_Top = 1, m_Bottom = 0, m_Average = 0, m_Threshold = -1;
  int m_Peak = -1, m_Trough = -1;
  bool m_LowIsBad = false, m_Dragging = false;
  qint64 m_End = 0, m_Span = 60000, m_Anchor = -1, m_Hover = -1;
  qint64 m_First = -1, m_Last = -1, m_Caret = -1;
};
