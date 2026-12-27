/******************************************************************************
 * The MIT License (MIT)
 *
 * Copyright (c) 2017-2026 Baldur Karlsson
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 ******************************************************************************/

#include "PerformanceCounterViewer.h"
#include <QAbstractTableModel>
#include <QLabel>
#include <QSortFilterProxyModel>
#include "Code/QRDUtils.h"
#include "FrameMetrics.h"
#include "Windows/Dialogs/PerformanceCounterSelection.h"
#include "ui_PerformanceCounterViewer.h"

static const int EIDRole = Qt::UserRole + 1;
static const int SortDataRole = Qt::UserRole + 2;

class PerformanceCounterItemModel : public QAbstractTableModel
{
public:
  explicit PerformanceCounterItemModel(QObject *parent) : QAbstractTableModel(parent) {}

  enum Column
  {
    EID,
    Duration,
    Vertices,
    Triangles,
    DrawCalls,
    FirstCounter,
  };

  void refresh(const QMap<uint32_t, BreadDraw::Stats> &draws,
               const rdcarray<CounterDescription> &descriptions, const rdcarray<CounterResult> &results)
  {
    beginResetModel();

    m_Rows.clear();
    m_RowIndex.clear();
    m_Descriptions.clear();
    m_Columns.clear();

    // Draws are available without replay. Keep events such as dispatches and copies when the
    // counter backend reports them, even though these have no submitted geometry.
    m_Rows.reserve(draws.size());
    m_RowIndex.reserve(draws.size());
    for(auto it = draws.cbegin(); it != draws.cend(); ++it)
    {
      Row &row = ensureRow(it.key());
      row.stats = it.value();
    }

    QMap<GPUCounter, int> counterColumns;
    for(const CounterDescription &desc : descriptions)
    {
      if(desc.counter == GPUCounter::EventGPUDuration)
        continue;
      counterColumns.insert(desc.counter, m_Descriptions.count());
      m_Descriptions.push_back(desc);
    }

    for(const CounterResult &result : results)
    {
      Row &row = ensureRow(result.eventId);
      if(result.counter == GPUCounter::EventGPUDuration)
        row.seconds = result.value.d;
    }

    // Only allocate storage for counters with results. Missing values must not turn into zero.
    m_Columns.resize(m_Descriptions.count());
    for(const CounterResult &result : results)
    {
      const int col = counterColumns.value(result.counter, -1);
      if(col < 0)
        continue;

      QVector<QVariant> &values = m_Columns[col];
      if(values.isEmpty())
        values.resize(m_Rows.size());

      const CounterDescription &desc = m_Descriptions[col];
      QVariant &value = values[m_RowIndex.value(result.eventId)];
      if(desc.resultType == CompType::UInt)
        value = qulonglong(desc.resultByteWidth == 4 ? result.value.u32 : result.value.u64);
      else
        value = desc.resultByteWidth == 4 ? double(result.value.f) : result.value.d;
    }

    endResetModel();
  }

  int rowCount(const QModelIndex &parent = QModelIndex()) const override
  {
    return parent.isValid() ? 0 : m_Rows.size();
  }
  int columnCount(const QModelIndex &parent = QModelIndex()) const override
  {
    return parent.isValid() ? 0 : FirstCounter + m_Descriptions.count();
  }

  QModelIndex indexForEvent(uint32_t eid) const { return index(m_RowIndex.value(eid, -1), EID); }

  void accumulate(int row, BreadDraw::Stats &stats, double &seconds, int &measured) const
  {
    const Row &r = m_Rows[row];
    if(r.stats.draws)
      stats.Add(r.stats);
    if(r.seconds >= 0.0)
    {
      seconds += r.seconds;
      measured++;
    }
  }

  QVariant headerData(int section, Qt::Orientation orientation, int role) const override
  {
    if(orientation != Qt::Horizontal || section < 0 || section >= columnCount())
      return QVariant();

    if(role == Qt::ToolTipRole)
    {
      if(section == Duration)
        return PerformanceCounterViewer::tr(
            "GPU event durations are shared with the Event Browser. Use Capture counters to request additional metrics.");
      if(section == Vertices)
        return PerformanceCounterViewer::tr(
            "Indexed draws count submitted indices. Both counts include instances.");
      if(section == Triangles)
        return PerformanceCounterViewer::tr(
            "Input triangles before clipping. A dash means the topology or count is unknown.");
      if(section >= FirstCounter)
        return m_Descriptions[section - FirstCounter].description;
    }
    if(role != Qt::DisplayRole)
      return QVariant();

    switch(section)
    {
      // i18n-ignore: RenderDoc event identifier.
      case EID: return lit("EID");
      case Duration: return PerformanceCounterViewer::tr("GPU (ms)");
      case Vertices: return PerformanceCounterViewer::tr("Submitted vertices");
      case Triangles: return PerformanceCounterViewer::tr("Triangles");
      case DrawCalls: return PerformanceCounterViewer::tr("Draw calls");
    }

    const CounterDescription &cd = m_Descriptions[section - FirstCounter];
    if(cd.counter == GPUCounter::VSInvocations)
      return PerformanceCounterViewer::tr("VS invocations");
    if(cd.counter == GPUCounter::PSInvocations)
      return PerformanceCounterViewer::tr("PS/FS invocations");

    QString unit;
    switch(cd.unit)
    {
      case CounterUnit::Bytes: unit = lit("bytes"); break;
      case CounterUnit::Cycles: unit = lit("cycles"); break;
      case CounterUnit::Percentage: unit = lit("%"); break;
      // i18n-ignore: SI unit symbol for milliseconds.
      case CounterUnit::Seconds: unit = lit("ms"); break;
      case CounterUnit::Absolute:
      case CounterUnit::Ratio: break;
      case CounterUnit::Hertz: unit = lit("Hz"); break;
      case CounterUnit::Volt: unit = lit("V"); break;
      case CounterUnit::Celsius: unit = lit("°C"); break;
    }
    if(unit.isEmpty())
      return cd.name;
    return QFormatStr("%1 (%2)").arg(cd.name, unit);
  }

  QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override
  {
    if(!index.isValid() || index.row() >= rowCount() || index.column() >= columnCount())
      return QVariant();

    const int col = index.column();
    const Row &row = m_Rows[index.row()];
    if(role == Qt::TextAlignmentRole)
      return QVariant((col == EID ? Qt::AlignLeft : Qt::AlignRight) | Qt::AlignVCenter);
    if(role == EIDRole)
      return row.eid;
    if(role != Qt::DisplayRole && role != SortDataRole)
      return QVariant();

    switch(col)
    {
      case EID: return row.eid;
      case Duration:
        if(row.seconds >= 0.0)
        {
          if(role == SortDataRole)
            return row.seconds;
          return FrameMetrics::Milliseconds(row.seconds);
        }
        break;
      case Vertices:
        if(row.stats.draws && row.stats.verticesKnown)
          return qulonglong(row.stats.vertices);
        break;
      case Triangles:
        if(row.stats.draws && row.stats.trianglesKnown)
          return qulonglong(row.stats.triangles);
        break;
      case DrawCalls:
        if(row.stats.draws)
          return qulonglong(row.stats.draws);
        break;
      default:
      {
        const int metric = col - FirstCounter;
        const QVector<QVariant> &values = m_Columns[metric];
        if(values.isEmpty() || !values[index.row()].isValid())
          break;
        const QVariant &value = values[index.row()];
        if(role == SortDataRole)
          return value;
        const CounterDescription &desc = m_Descriptions[metric];
        if(desc.unit == CounterUnit::Seconds)
          return FrameMetrics::Milliseconds(value.toDouble());
        if(desc.resultType == CompType::UInt)
          return value;
        return Formatter::Format(value.toDouble());
      }
    }

    if(role == Qt::DisplayRole)
      return lit("—");
    return QVariant();
  }

private:
  struct Row
  {
    uint32_t eid = 0;
    BreadDraw::Stats stats;
    double seconds = -1.0;
  };

  Row &ensureRow(uint32_t eid)
  {
    int row = m_RowIndex.value(eid, -1);
    if(row < 0)
    {
      row = m_Rows.size();
      m_RowIndex.insert(eid, row);
      m_Rows.append(Row());
      m_Rows.last().eid = eid;
    }
    return m_Rows[row];
  }

  QVector<Row> m_Rows;
  QHash<uint32_t, int> m_RowIndex;
  QVector<QVector<QVariant>> m_Columns;
  rdcarray<CounterDescription> m_Descriptions;
};

class PerformanceCounterFilterModel : public QSortFilterProxyModel
{
public:
  PerformanceCounterFilterModel(ICaptureContext &ctx, QObject *parent)
      : QSortFilterProxyModel(parent), m_Ctx(ctx)
  {
  }

  void refresh(bool sync)
  {
    if(m_Sync || sync)
    {
      m_Sync = sync;
      invalidateFilter();
    }
  }

protected:
  bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override
  {
    if(!m_Sync || !m_Ctx.HasEventBrowser())
      return true;

    const QModelIndex idx = sourceModel()->index(sourceRow, 0, sourceParent);
    return m_Ctx.GetEventBrowser()->IsAPIEventVisible(idx.data(EIDRole).toUInt());
  }

  bool lessThan(const QModelIndex &left, const QModelIndex &right) const override
  {
    const QVariant lhs = left.data(SortDataRole), rhs = right.data(SortDataRole);
    if(!lhs.isValid() || !rhs.isValid())
      return sortOrder() == Qt::AscendingOrder ? lhs.isValid() : rhs.isValid();
    return lhs < rhs;
  }

private:
  ICaptureContext &m_Ctx;
  bool m_Sync = false;
};

PerformanceCounterViewer::PerformanceCounterViewer(ICaptureContext &ctx, QWidget *parent)
    : QFrame(parent), ui(new Ui::PerformanceCounterViewer), m_Ctx(ctx)
{
  ui->setupUi(this);

  connect(ui->captureCounters, &QToolButton::clicked, this,
          &PerformanceCounterViewer::CaptureCounters);
  ui->captureCounters->setEnabled(false);
  ui->saveCSV->setEnabled(false);

  m_ItemModel = new PerformanceCounterItemModel(this);
  m_FilterModel = new PerformanceCounterFilterModel(m_Ctx, this);
  m_FilterModel->setSourceModel(m_ItemModel);
  ui->counterResults->setModel(m_FilterModel);

  ui->counterResults->horizontalHeader()->setSectionsMovable(true);
  ui->counterResults->horizontalHeader()->setStretchLastSection(false);
  ui->counterResults->horizontalHeader()->setResizeContentsPrecision(128);
  ui->counterResults->setFont(Formatter::PreferredFont());

  ui->counterResults->setSortingEnabled(true);
  ui->counterResults->sortByColumn(0, Qt::AscendingOrder);

  m_Totals = new QLabel(this);
  m_Totals->setWordWrap(true);
  m_Totals->setToolTip(tr("Totals include only visible events. GPU coverage counts valid timings. A dash means no data."));
  m_Totals->setTextFormat(Qt::PlainText);
  m_Totals->setTextInteractionFlags(Qt::TextSelectableByMouse);
  ui->verticalLayout->addWidget(m_Totals);
  ui->syncViews->setChecked(true);

  m_Ctx.AddCaptureViewer(this);
}

PerformanceCounterViewer::~PerformanceCounterViewer()
{
  m_Ctx.BuiltinWindowClosed(this);
  m_Ctx.RemoveCaptureViewer(this);
  delete ui;
}

void PerformanceCounterViewer::CaptureCounters()
{
  if(!m_Ctx.IsCaptureLoaded())
    return;

  PerformanceCounterSelection pcs(m_Ctx, m_SelectedCounters, this);
  if(RDDialog::show(&pcs) != QDialog::Accepted || !m_Ctx.IsCaptureLoaded())
    return;
  m_SelectedCounters = pcs.GetSelectedCounters();

  ANALYTIC_SET(UIFeatures.PerformanceCounters, true);

  FrameMetrics &metrics = FrameMetrics::Get(m_Ctx);
  metrics.RetainSelection(m_SelectedCounters);
  metrics.Request(m_SelectedCounters);
  // A cache hit has no asynchronous completion, but the selected columns may have changed.
  if(!metrics.Pending())
    MetricsChanged();
}

void PerformanceCounterViewer::OnCaptureClosed()
{
  ui->captureCounters->setEnabled(false);
  ui->captureCounters->setText(tr("Capture counters"));
  ui->saveCSV->setEnabled(false);
  m_ItemModel->refresh({}, {}, {});
  m_Totals->clear();
}

void PerformanceCounterViewer::UpdateDurationColumn()
{
  // Both views always display milliseconds, independent of legacy time unit preferences.
}

void PerformanceCounterViewer::OnCaptureLoaded()
{
  // The dialog ignores any counters that the current replay device doesn't expose.
  m_SelectedCounters = {GPUCounter::EventGPUDuration, GPUCounter::VSInvocations,
                        GPUCounter::PSInvocations};
  MetricsChanged();
}

void PerformanceCounterViewer::MetricsChanged()
{
  if(!m_Ctx.IsCaptureLoaded())
    return;

  FrameMetrics &metrics = FrameMetrics::Get(m_Ctx);
  ui->captureCounters->setEnabled(!metrics.Pending());
  ui->captureCounters->setText(metrics.Pending() ? tr("Capturing counters") : tr("Capture counters"));
  if(metrics.Pending() && m_ItemModel->rowCount() > 0)
    return;

  rdcarray<CounterDescription> descriptions;
  rdcarray<CounterResult> results;
  metrics.Results(m_SelectedCounters, descriptions, results);
  m_ItemModel->refresh(metrics.Draws(), descriptions, results);
  ui->counterResults->resizeColumnsToContents();
  UpdateTotals();
  OnEventChanged(m_Ctx.CurEvent());
}

void PerformanceCounterViewer::UpdateTotals()
{
  const int count = m_FilterModel->rowCount();
  ui->saveCSV->setEnabled(count > 0);
  BreadDraw::Stats stats;
  int measured = 0;
  double seconds = 0.0;
  for(int row = 0; row < count; ++row)
  {
    const QModelIndex source = m_FilterModel->mapToSource(m_FilterModel->index(row, 0));
    if(source.isValid())
      m_ItemModel->accumulate(source.row(), stats, seconds, measured);
  }

  const QString unavailable = lit("—");
  QString gpu = measured ? FrameMetrics::Milliseconds(seconds) : unavailable;
  if(measured && measured < count)
    gpu = QFormatStr("(%1/%2) %3").arg(measured).arg(count).arg(gpu);
  m_Totals->setText(
      tr("Visible totals   |   GPU %1 ms   |   Submitted vertices %2   |   Triangles %3   |   Draw calls %4")
          .arg(gpu)
          .arg(stats.verticesKnown ? QString::number(stats.vertices) : unavailable)
          .arg(stats.trianglesKnown ? QString::number(stats.triangles) : unavailable)
          .arg(stats.draws));
}

void PerformanceCounterViewer::EventFilterChanged()
{
  if(!m_Ctx.IsCaptureLoaded() || !ui->syncViews->isChecked())
    return;
  m_FilterModel->refresh(true);
  UpdateTotals();
  OnEventChanged(m_Ctx.CurEvent());
}

void PerformanceCounterViewer::OnEventChanged(uint32_t eventId)
{
  if(!ui->syncViews->isChecked())
    return;
  const QModelIndex index = m_FilterModel->mapFromSource(m_ItemModel->indexForEvent(eventId));
  if(index.isValid())
  {
    ui->counterResults->setCurrentIndex(index);
    ui->counterResults->scrollTo(index);
  }
  else
  {
    ui->counterResults->clearSelection();
  }
}

void PerformanceCounterViewer::on_counterResults_doubleClicked(const QModelIndex &index)
{
  if(index.isValid())
  {
    uint32_t eid = index.data(EIDRole).toUInt();
    m_Ctx.SetEventID({}, eid, eid);
  }
}

void PerformanceCounterViewer::on_syncViews_toggled(bool checked)
{
  m_FilterModel->refresh(checked);
  if(m_Ctx.IsCaptureLoaded())
  {
    UpdateTotals();
    OnEventChanged(m_Ctx.CurEvent());
  }
}

void PerformanceCounterViewer::on_saveCSV_clicked()
{
  QString filename = RDDialog::getSaveFileName(this, tr("Export counter results as CSV"), QString(),
                                               tr("CSV Files (*.csv)"));

  if(!filename.isEmpty())
  {
    QDir dirinfo = QFileInfo(filename).dir();
    if(dirinfo.exists())
    {
      QFile f(filename, this);
      if(f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
      {
        QTextStream ts(&f);
        ts.setCodec("UTF-8");
        ts.setGenerateByteOrderMark(true);

        QAbstractItemModel *model = ui->counterResults->model();
        // Vendor counter names can contain commas or quotes.
        for(int row = -1; row < model->rowCount(); row++)
        {
          for(int col = 0; col < model->columnCount(); col++)
          {
            QString field = row < 0 ? model->headerData(col, Qt::Horizontal).toString()
                                    : model->index(row, col).data().toString();
            if(col > 0)
              ts << lit(",");
            if(field.contains(QLatin1Char(',')) || field.contains(QLatin1Char('"')) ||
               field.contains(QLatin1Char('\n')) || field.contains(QLatin1Char('\r')))
              ts << lit("\"") << field.replace(lit("\""), lit("\"\"")) << lit("\"");
            else
              ts << field;
          }
          ts << lit("\n");
        }

        return;
      }

      RDDialog::critical(
          this, tr("Error exporting counter results"),
          tr("Couldn't open path %1 for write.\n%2").arg(filename).arg(f.errorString()));
    }
    else
    {
      RDDialog::critical(this, tr("Invalid directory"),
                         tr("Cannot find target directory to save to"));
    }
  }
}
