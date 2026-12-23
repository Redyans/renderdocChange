#include "ShaderPerformance.h"
#include <QApplication>
#include <QCache>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QScrollBar>
#include <QSplitter>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolTip>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <cstring>
#include "Code/QRDUtils.h"
#include "scintilla/include/qt/ScintillaEdit.h"
#include "toolwindowmanager/ToolWindowManager.h"
#include "EventBrowser.h"

namespace
{
int staticSpirvInstructions(const ShaderReflection *reflection)
{
  if(!reflection || reflection->rawBytes.size() < 20 || reflection->rawBytes.size() % 4 != 0)
    return -1;
  const byte *bytes = reflection->rawBytes.data();
  uint32_t magic = 0;
  memcpy(&magic, bytes, sizeof(magic));
  if(magic != 0x07230203)
    return -1;

  const size_t words = reflection->rawBytes.size() / 4;
  size_t pos = 5;
  bool inFunction = false;
  int count = 0;
  while(pos < words)
  {
    uint32_t word = 0;
    memcpy(&word, bytes + pos * 4, sizeof(word));
    const uint32_t length = word >> 16;
    const uint32_t opcode = word & 0xffff;
    if(length == 0 || pos + length > words)
      return -1;
    if(opcode == 54)
    {
      if(inFunction)
        return -1;
      inFunction = true;
    }
    else if(opcode == 56)
      inFunction = false;
    else if(inFunction && opcode != 0 && opcode != 8 && opcode != 55 && opcode != 248 && opcode != 317)
      ++count;
    pos += length;
  }
  return inFunction ? -1 : count;
}

class NumericTableWidgetItem : public QTableWidgetItem
{
public:
  explicit NumericTableWidgetItem(const QString &text, double value) : QTableWidgetItem(text)
  {
    setData(Qt::UserRole, value);
  }
  bool operator<(const QTableWidgetItem &other) const override
  {
    return data(Qt::UserRole).toDouble() < other.data(Qt::UserRole).toDouble();
  }
};

class ShareDelegate : public QStyledItemDelegate
{
public:
  explicit ShareDelegate(QObject *parent) : QStyledItemDelegate(parent) {}
  void paint(QPainter *painter, const QStyleOptionViewItem &option,
             const QModelIndex &index) const override
  {
    QStyleOptionViewItem cell(option);
    initStyleOption(&cell, index);
    const QString label = cell.text;
    cell.text.clear();
    QStyle *style = cell.widget ? cell.widget->style() : QApplication::style();
    style->drawControl(QStyle::CE_ItemViewItem, &cell, painter, cell.widget);
    const double share = index.data(Qt::UserRole).toDouble();
    painter->save();
    if(share > 0.0)
    {
      QRect bar = option.rect.adjusted(2, 3, -2, -3);
      bar.setWidth(qRound(bar.width() * qBound(0.0, share, 100.0) / 100.0));
      painter->fillRect(bar, QColor(66, 153, 205, 85));
    }
    painter->setPen(option.palette.color(
        option.state & QStyle::State_Selected ? QPalette::HighlightedText : QPalette::Text));
    painter->drawText(option.rect.adjusted(4, 0, -4, 0), Qt::AlignRight | Qt::AlignVCenter, label);
    painter->restore();
  }
};

void setupTable(QTableWidget *table)
{
  table->setSortingEnabled(false);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setSelectionBehavior(QAbstractItemView::SelectRows);
  table->setSelectionMode(QAbstractItemView::SingleSelection);
  table->setAlternatingRowColors(true);
  table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
  table->verticalHeader()->hide();
}

QString categoryLabel(const QString &key)
{
  const QPair<const char *, const char *> labels[] = {
      {"aluFloat", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU float")},
      {"aluInputInterpolation", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU input interpolation")},
      {"aluComplex", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU complex")},
      {"aluBoolean", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU boolean")},
      {"aluHalf", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU half")},
      {"aluInteger", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU integer")},
      {"memorySample", QT_TRANSLATE_NOOP("ShaderPerformance", "Memory sample")},
      {"memoryStore", QT_TRANSLATE_NOOP("ShaderPerformance", "Memory store")},
      {"memoryLoad", QT_TRANSLATE_NOOP("ShaderPerformance", "Memory load")},
      {"controlFlow", QT_TRANSLATE_NOOP("ShaderPerformance", "Control flow")},
      {"other", QT_TRANSLATE_NOOP("ShaderPerformance", "Other")}};
  for(const auto &label : labels)
    if(key == QLatin1String(label.first))
      return QCoreApplication::translate("ShaderPerformance", label.second);
  return key;
}

QString normalizedSourcePath(QString path)
{
  return QDir::cleanPath(path.replace(QLatin1Char('\\'), QLatin1Char('/')));
}

// These keys and file extensions form the BreadFrames worker protocol.
QString stageKey(ShaderStage stage)
{
  switch(stage)
  {
    case ShaderStage::Vertex: return QLatin1String("vert");
    case ShaderStage::Hull: return QLatin1String("tesc");
    case ShaderStage::Domain: return QLatin1String("tese");
    case ShaderStage::Geometry: return QLatin1String("geom");
    case ShaderStage::Pixel: return QLatin1String("frag");
    case ShaderStage::Compute: return QLatin1String("comp");
    default: return QString();
  }
}

QString number(const QJsonValue &value)
{
  return value.isDouble() ? QString::number(value.toDouble(), 'g', 6) : QString(QChar(0x2014));
}

bool writeFile(const QString &path, const QByteArray &data)
{
  QFile file(path);
  return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.flush();
}

void populate(QComboBox *box, const QJsonArray &options, const QString &selected)
{
  box->clear();
  for(const QJsonValue &value : options)
    box->addItem(value.toString());
  if(!selected.isEmpty() && box->findText(selected) < 0)
    box->addItem(selected);
  box->setCurrentText(selected);
  box->setEnabled(box->count() > 0);
}
}

ShaderPerformance::ShaderPerformance(ICaptureContext &ctx,
                                     std::shared_ptr<const ShaderReflection> shader,
                                     const QList<ScintillaEdit *> &editors, QWidget *parent)
    : QFrame(parent), m_Ctx(ctx), m_Shader(shader)
{
  QVBoxLayout *layout = new QVBoxLayout(this);
  layout->setContentsMargins(4, 2, 4, 2);
  layout->setSpacing(5);
  setMinimumWidth(255);
  m_Event = new QLabel(this);
  m_Event->setTextFormat(Qt::PlainText);
  m_Event->setWordWrap(true);
  m_Event->setToolTip(tr("GPU time covers the entire draw or dispatch on the replay device."));
  layout->addWidget(m_Event);
  QHBoxLayout *controls = new QHBoxLayout();
  m_Mali = new QComboBox(this);
  m_AMD = new QComboBox(this);
  m_Mali->setToolTip(tr("Target Mali GPU for static estimates"));
  m_AMD->setToolTip(tr("Target AMD GPU for Vulkan ISA"));
  m_AMD->setVisible(ctx.APIProps().pipelineType == GraphicsAPI::Vulkan);
  m_Run = new QPushButton(tr("Analyze"), this);
  m_ScanFrame = new QPushButton(tr("Scan frame"), this);
  controls->addWidget(m_Mali, 1);
  controls->addWidget(m_AMD, 1);
  controls->addWidget(m_Run);

  layout->addLayout(controls);
  QHBoxLayout *frameControls = new QHBoxLayout();
  m_Scope = new QPushButton(tr("Current event"), this);
  m_Scope->setEnabled(false);
  m_Filter = new QLineEdit(this);
  m_Filter->setPlaceholderText(tr("Filter shader, stage or entry"));
  frameControls->addWidget(m_Scope);
  frameControls->addWidget(m_Filter, 1);
  frameControls->addWidget(m_ScanFrame);
  layout->addLayout(frameControls);
  m_ScanStatus = new QLabel(this);
  m_ScanStatus->setTextFormat(Qt::PlainText);
  m_ScanStatus->setWordWrap(true);
  layout->addWidget(m_ScanStatus);
  QSplitter *panes = new QSplitter(Qt::Vertical, this);
  m_Overview = new QTableWidget(0, 8, panes);
  m_Overview->setHorizontalHeaderLabels({tr("Shader"), tr("Stage"), tr("Linked GPU %"),
                                         tr("Linked ms"), tr("Calls"), tr("Instructions"),
                                         tr("Static share %"), tr("Entry")});
  setupTable(m_Overview);
  m_Overview->setMinimumHeight(85);
  m_Overview->horizontalHeader()->setSectionsMovable(true);
  m_Overview->setToolTip(tr(
      "Double-click to open a shader at its first event. Linked GPU times cover entire actions and "
      "overlap across stages. Static shares count SPIR-V function bodies once per binding."));
  m_Overview->horizontalHeader()->setSortIndicator(2, Qt::DescendingOrder);
  m_Overview->setItemDelegateForColumn(2, new ShareDelegate(m_Overview));
  m_Overview->setItemDelegateForColumn(6, new ShareDelegate(m_Overview));
  connect(m_Overview, &QTableWidget::cellDoubleClicked, this,
          [this](int row, int) { openBinding(row); });
  connect(m_Filter, &QLineEdit::textChanged, this, [this]() { filterOverview(); });
  connect(m_Scope, &QPushButton::clicked, this, [this]() {
    m_ShowFrame = !m_ShowFrame;
    refreshOverview();
  });
  for(ScintillaEdit *editor : editors)
  {
    m_Editors.push_back(QPointer<ScintillaEdit>(editor));
    if(editor)
      connect(editor, &ScintillaEdit::marginClicked, this,
              [this, editor](int position, int, int margin) {
                if(margin != 3 || !m_Lines)
                  return;
                const int line = int(editor->lineFromPosition(position)) + 1;
                for(int row = 0; row < m_Lines->rowCount(); ++row)
                {
                  if(m_Lines->item(row, 1)->data(Qt::UserRole).toInt() == line &&
                     sourceEditor(m_Lines->item(row, 0)->data(Qt::UserRole).toString()) == editor)
                  {
                    showLineDetails(row, false);
                    break;
                  }
                }
              });
  }
  QWidget *details = new QWidget(panes);
  QVBoxLayout *detailLayout = new QVBoxLayout(details);
  detailLayout->setContentsMargins(0, 0, 0, 0);
  m_Status = new QLabel(details);
  m_Status->setWordWrap(true);
  m_Status->setTextFormat(Qt::PlainText);
  detailLayout->addWidget(m_Status);
  m_Results = new QTreeWidget(this);
  m_Results->setHeaderLabels({tr("Metric"), tr("Value")});
  m_Results->setColumnWidth(0, 149);
  m_Results->setIndentation(12);
  m_Results->setAlternatingRowColors(true);
  m_Results->setEditTriggers(QAbstractItemView::NoEditTriggers);
  detailLayout->addWidget(m_Results, 1);
  panes->setChildrenCollapsible(false);
  panes->setSizes({170, 430});
  layout->addWidget(panes, 1);
  connect(m_Run, &QPushButton::clicked, this, [this]() { analyze(true); });
  connect(m_ScanFrame, &QPushButton::clicked, this, [this]() { scanFrame(); });
  for(QComboBox *target : {m_Mali, m_AMD})
    connect(target, static_cast<void (QComboBox::*)(int)>(&QComboBox::activated), this,
            [this](int) { analyze(false); });
  if(m_Ctx.HasEventBrowser())
  {
    EventBrowser *events = qobject_cast<EventBrowser *>(m_Ctx.GetEventBrowser()->Widget());
    if(events)
      connect(events, &EventBrowser::gpuTimingsChanged, this, [this]() {
        updateTiming();
        if(m_ShowFrame && m_Ctx.IsCaptureLoaded())
          refreshOverview();
      });
  }
  updateTiming();
  QTimer::singleShot(0, this, [this]() { analyze(false); });
}

void ShaderPerformance::updateTiming()
{
  if(!m_Ctx.IsCaptureLoaded())
    return;
  if(!m_ShowFrame)
    refreshOverview();
  const ActionDescription *action = m_Ctx.CurAction();
  const PipeState &pipe = m_Ctx.CurPipelineState();
  const ActionFlags mask = m_Shader->stage == ShaderStage::Compute
                               ? ActionFlags::Dispatch
                               : ActionFlags::Drawcall | ActionFlags::MeshDispatch;
  if(!action || !(action->flags & mask) || action->eventId != m_Ctx.CurEvent() ||
     m_Shader->resourceId == ResourceId() || pipe.GetShader(m_Shader->stage) != m_Shader->resourceId ||
     (m_Ctx.APIProps().pipelineType == GraphicsAPI::Vulkan &&
      pipe.GetShaderEntryPoint(m_Shader->stage) != m_Shader->entryPoint))
  {
    m_Event->setText(tr("No matching draw or dispatch selected"));
    return;
  }

  EventBrowser *events = m_Ctx.HasEventBrowser()
                             ? qobject_cast<EventBrowser *>(m_Ctx.GetEventBrowser()->Widget())
                             : NULL;
  const uint32_t eid = action->eventId;
  const double ms = events ? events->EventMilliseconds(eid) : -1.0;
  const double percent = events ? events->EventPercent(eid) : -1.0;
  if(ms < 0.0)
    m_Event->setText(tr("EID %1 · Use Ctrl+T in the Event Browser for GPU timing.").arg(eid));
  else
    m_Event->setText(
        events->TimingDevice() + QLatin1Char('\n') +
        tr("EID %1 · Entire action %2 ms · %3%")
            .arg(eid)
            .arg(ms, 0, 'f', 6)
            .arg(percent >= 0 ? QString::number(percent, 'f', 2) : QString(QChar(0x2014))));
}

void ShaderPerformance::analyze(bool refresh)
{
  if(!m_Run->isEnabled())
    return;
  m_Status->setToolTip(QString());
  const QString stage = stageKey(m_Shader->stage);
  const bool vulkan = m_Ctx.APIProps().pipelineType == GraphicsAPI::Vulkan;
  const bool glsl = m_Shader->encoding == ShaderEncoding::GLSL;
  if(stage.isEmpty() || (!glsl && m_Shader->encoding != ShaderEncoding::SPIRV) ||
     m_Shader->rawBytes.empty() || m_Shader->rawBytes.size() > size_t(INT_MAX))
  {
    m_Status->setText(tr("Static analysis requires GLSL or SPIR-V shader bytes."));
    m_Run->setEnabled(false);
    return;
  }

  const QDir app(QCoreApplication::applicationDirPath());
  const QString worker = app.filePath(QLatin1String("BreadFrames.exe"));
  if(!QFileInfo::exists(worker))
  {
    m_Status->setText(tr("BreadFrames.exe is missing from the application folder."));
    return;
  }
  const QByteArray bytes = QByteArray::fromRawData(
      reinterpret_cast<const char *>(m_Shader->rawBytes.data()), int(m_Shader->rawBytes.size()));
  const QString digest =
      QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
  QJsonObject request;
  request[QLatin1String("stage")] = stage;
  request[QLatin1String("entry")] = QString(m_Shader->entryPoint);
  request[QLatin1String("encoding")] = glsl ? QLatin1String("GLSL") : QLatin1String("SPIRV");
  request[QLatin1String("api")] = vulkan ? QLatin1String("Vulkan") : QLatin1String("OpenGL");
  if(!m_Mali->currentText().isEmpty())
    request[QLatin1String("maliCore")] = m_Mali->currentText();
  if(vulkan && !m_AMD->currentText().isEmpty())
    request[QLatin1String("amdAsic")] = m_AMD->currentText();

  // Cache static results only. Action times belong to the current EventBrowser capture.
  static QCache<QByteArray, QJsonObject> cache(48);
  QByteArray cacheKey = digest.toLatin1() + QJsonDocument(request).toJson(QJsonDocument::Compact);
  for(const char *file : {"frame_analysis/malioc.json", "frame_analysis/rga.json"})
  {
    QFile config(app.filePath(QLatin1String(file)));
    if(config.open(QIODevice::ReadOnly))
      cacheKey += config.read(65536);
  }
  if(!refresh && cache.contains(cacheKey))
  {
    display(*cache.object(cacheKey));
    return;
  }

  std::shared_ptr<QTemporaryDir> temp = std::make_shared<QTemporaryDir>();
  const QString source = temp->filePath(QLatin1String("shader.") + stage);
  const QString job = temp->filePath(QLatin1String("request.json"));
  request[QLatin1String("source")] = source;
  if(!temp->isValid() || !writeFile(source, bytes) ||
     !writeFile(job, QJsonDocument(request).toJson(QJsonDocument::Compact)))
  {
    m_Status->setText(tr("Could not prepare the shader analysis files."));
    return;
  }

  m_Run->setEnabled(false);
  m_Mali->setEnabled(false);
  m_AMD->setEnabled(false);
  m_Status->setText(tr("Analyzing shader…"));
  // Keep the scratch files alive until the worker exits, even if its shader tab closes.
  QProcess *process = new QProcess(QCoreApplication::instance());
  process->setWorkingDirectory(app.absolutePath());
  QPointer<ShaderPerformance> self(this);
  connect(process, &QProcess::errorOccurred, process, [process, self](QProcess::ProcessError error) {
    if(error == QProcess::FailedToStart)
    {
      if(self)
      {
        self->m_Status->setText(process->errorString());
        self->m_Mali->setEnabled(self->m_Mali->count() > 0);
        self->m_AMD->setEnabled(self->m_AMD->count() > 0);
        self->m_Run->setEnabled(true);
      }
      process->deleteLater();
    }
  });
  connect(
      process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
      process, [self, process, temp, digest, cacheKey, vulkan](int code, QProcess::ExitStatus status) {
        process->deleteLater();
        if(!self)
          return;
        self->m_Run->setEnabled(true);
        self->m_Mali->setEnabled(true);
        self->m_AMD->setEnabled(true);
        QFile file(temp->filePath(QLatin1String("result.json")));
        QJsonObject result;
        if(file.open(QIODevice::ReadOnly))
          result = QJsonDocument::fromJson(file.readAll()).object();
        if(code || status != QProcess::NormalExit ||
           result.value(QLatin1String("sha256")).toString() != digest)
        {
          self->m_Status->setText(
              tr("Shader analysis failed. Retry or check the compiler settings."));
          self->m_Status->setToolTip(result.value(QLatin1String("error")).toString());
          return;
        }
        const auto succeeded = [&result](const char *tool) {
          return result.value(QLatin1String(tool)).toObject().value(QLatin1String("status")).toString() ==
                 QLatin1String("ok");
        };
        if(succeeded("mali") && (!vulkan || succeeded("rga")) &&
           result.value(QLatin1String("ops")).toObject().contains(QLatin1String("moduleOps")))
          cache.insert(cacheKey, new QJsonObject(result));
        self->display(result);
      });
  process->start(worker, {QLatin1String("--shader-profile"), job});
}

QTreeWidgetItem *ShaderPerformance::section(const QString &name)
{
  QTreeWidgetItem *item = new QTreeWidgetItem(m_Results, QStringList{name});
  item->setFirstColumnSpanned(true);
  QFont font = item->font(0);
  font.setBold(true);
  item->setFont(0, font);
  item->setExpanded(true);
  item->setToolTip(0, name);
  return item;
}

void ShaderPerformance::metric(QTreeWidgetItem *parent, const QString &label, const QString &value)
{
  QTreeWidgetItem *item = new QTreeWidgetItem(parent, {label, value});
  item->setToolTip(0, label);
  item->setToolTip(1, value.toHtmlEscaped());
  item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
}

void ShaderPerformance::showCycles(const QJsonObject &cycles)
{
  struct Pipeline
  {
    QString key, label, abbreviation;
    QColor color;
  };
  const QColor arithmetic(164, 77, 10);
  const QList<Pipeline> main = {
      {QLatin1String("arith_total"), tr("Arithmetic (A)"), QLatin1String("A"), arithmetic},
      {QLatin1String("load_store"), tr("Load / store (LS)"), QLatin1String("LS"), QColor(16, 96, 164)},
      {QLatin1String("varying"), tr("Interpolation (V)"), QLatin1String("V"), QColor(108, 66, 159)},
      {QLatin1String("texture"), tr("Texture sampling (T)"), QLatin1String("T"), QColor(10, 112, 79)}};
  const QList<Pipeline> details = {
      {QLatin1String("arith_fma"), tr("Fused multiply-add (FMA)"), QLatin1String("FMA"), arithmetic},
      {QLatin1String("arith_cvt"), tr("Conversion (CVT)"), QLatin1String("CVT"), arithmetic},
      {QLatin1String("arith_sfu"), tr("Special functions (SFU)"), QLatin1String("SFU"), arithmetic}};

  const QList<Pipeline> all = main + details;
  struct Path
  {
    QString label;
    QJsonObject costs;
    QStringList bound;
  };
  QList<Path> paths;
  auto addPath = [&](const char *key, const QString &label) {
    const QJsonObject path = cycles.value(QLatin1String(key)).toObject();
    const QJsonObject counts = path.value(QLatin1String("byPipeline")).toObject();
    Path row = {label, counts, {}};
    // Bifrost cores expose a single arithmetic unit instead of the Valhall aggregate.
    if(counts.contains(QLatin1String("arithmetic")) &&
       !counts.contains(QLatin1String("arith_total")))
      row.costs.insert(QLatin1String("arith_total"), counts.value(QLatin1String("arithmetic")));
    // A null entry means the compiler could not bound this path. Preserve ties and sub-pipelines.
    for(const QJsonValue &value : path.value(QLatin1String("boundPipelines")).toArray())
    {
      QString name = value.toString();
      if(name == QLatin1String("arithmetic"))
        name = QLatin1String("arith_total");
      if(!name.isEmpty() && row.costs.value(name).isDouble() && !row.bound.contains(name))
        row.bound << name;
    }
    paths << row;
  };
  addPath("total_cycles", tr("Total"));
  addPath("shortest_path_cycles", tr("Shortest path"));
  addPath("longest_path_cycles", tr("Longest path"));

  auto drawTable = [&](const QList<Pipeline> &pipelines, bool overview) {
    QList<Pipeline> columns;
    for(const Pipeline &p : pipelines)
      for(const Path &path : paths)
        if(path.costs.contains(p.key))
        {
          columns << p;
          break;
        }
    if(columns.isEmpty())
      return;

    QTreeWidgetItem *group =
        section(overview ? tr("Pipeline cycles") : tr("Arithmetic breakdown (A)"));
    QTreeWidgetItem *row = new QTreeWidgetItem(group);
    row->setFirstColumnSpanned(true);
    QTableWidget *table = new QTableWidget(paths.size(), columns.size() + (overview ? 2 : 1));
    table->setFrameShape(QFrame::NoFrame);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionMode(QAbstractItemView::NoSelection);
    table->setFocusPolicy(Qt::NoFocus);
    table->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->verticalHeader()->hide();
    table->horizontalHeader()->setSectionsClickable(false);
    table->horizontalHeader()->setMinimumSectionSize(32);
    QStringList labels = {tr("Path")};
    for(const Pipeline &p : columns)
      labels << p.label;
    if(overview)
      labels << tr("Bound");
    table->setHorizontalHeaderLabels(labels);
    const QString explanation =
        tr("Highlighted cells are the bottlenecks reported by Mali Offline Compiler for this path. "
           "A dash means no estimate is available.");
    for(int col = 0; col < labels.size(); ++col)
      table->horizontalHeaderItem(col)->setToolTip(labels[col] + QLatin1Char('\n') + explanation);

    const int lineHeight = table->fontMetrics().height() + 8;
    for(int r = 0; r < paths.size(); ++r)
    {
      const Path &path = paths[r];
      table->setRowHeight(r, lineHeight);
      table->setItem(r, 0, new QTableWidgetItem(path.label));
      for(int c = 0; c < columns.size(); ++c)
      {
        const Pipeline &p = columns[c];
        QTableWidgetItem *cell = new QTableWidgetItem(number(path.costs.value(p.key)));
        cell->setTextAlignment(Qt::AlignCenter);
        cell->setToolTip(QFormatStr("%1 · %2\n%3").arg(path.label, p.label, explanation));
        if(path.bound.contains(p.key))
        {
          QFont font = table->font();
          font.setBold(true);
          cell->setFont(font);
          cell->setForeground(Qt::white);
          cell->setBackground(p.color);
        }
        table->setItem(r, c + 1, cell);
      }
      if(overview)
      {
        QStringList abbreviations, names;
        for(const QString &key : path.bound)
        {
          for(const Pipeline &p : all)
            if(key == p.key)
            {
              abbreviations << p.abbreviation;
              names << p.label;
              break;
            }
        }
        const QString joiner = QLatin1String(" + ");
        QTableWidgetItem *bound = new QTableWidgetItem(
            abbreviations.isEmpty() ? QString(QChar(0x2014)) : abbreviations.join(joiner));
        bound->setToolTip(names.isEmpty() ? explanation : names.join(joiner));
        bound->setTextAlignment(Qt::AlignCenter);
        table->setItem(r, table->columnCount() - 1, bound);
      }
    }
    table->resizeColumnsToContents();
    table->horizontalHeader()->setStretchLastSection(true);
    // QTreeView includes its embedded widget's size hint when laying out each row.
    const int height = table->horizontalHeader()->sizeHint().height() +
                       table->verticalHeader()->length() +
                       table->horizontalScrollBar()->sizeHint().height();
    table->setFixedHeight(height);
    row->setSizeHint(0, QSize(1, height));
    m_Results->setItemWidget(row, 0, table);
  };
  drawTable(main, true);
  drawTable(details, false);
}

void ShaderPerformance::showInstructionCategories(const QJsonObject &ops)
{
  const QJsonObject categories = ops.value(QLatin1String("instructionCategories")).toObject();
  const int total = ops.value(QLatin1String("instructionCategoryTotal")).toInt();
  if(categories.isEmpty() || total <= 0)
    return;
  const QPair<const char *, const char *> known[] = {
      {"aluFloat", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU float")},
      {"aluInputInterpolation", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU input interpolation")},
      {"aluComplex", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU complex")},
      {"aluBoolean", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU boolean")},
      {"aluHalf", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU half")},
      {"aluInteger", QT_TRANSLATE_NOOP("ShaderPerformance", "ALU integer")},
      {"memorySample", QT_TRANSLATE_NOOP("ShaderPerformance", "Memory sample")},
      {"memoryStore", QT_TRANSLATE_NOOP("ShaderPerformance", "Memory store")},
      {"memoryLoad", QT_TRANSLATE_NOOP("ShaderPerformance", "Memory load")},
      {"controlFlow", QT_TRANSLATE_NOOP("ShaderPerformance", "Control flow")},
      {"other", QT_TRANSLATE_NOOP("ShaderPerformance", "Other")}};
  QTreeWidgetItem *group = section(tr("Instruction mix (static)"));
  QTreeWidgetItem *container = new QTreeWidgetItem(group);
  container->setFirstColumnSpanned(true);
  QTableWidget *table = new QTableWidget(0, 3, this);
  table->setHorizontalHeaderLabels({tr("Category"), tr("Instructions"), tr("Share %")});
  table->setSortingEnabled(false);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setSelectionBehavior(QAbstractItemView::SelectRows);
  table->setAlternatingRowColors(true);
  table->verticalHeader()->hide();
  for(const auto &item : known)
  {
    const int count = categories.value(QLatin1String(item.first)).toInt();
    if(count <= 0)
      continue;
    const double percent = 100.0 * double(count) / double(total);
    const int row = table->rowCount();
    table->insertRow(row);
    table->setItem(row, 0, new QTableWidgetItem(tr(item.second)));
    QTableWidgetItem *countItem = new NumericTableWidgetItem(QString::number(count), count);
    table->setItem(row, 1, countItem);
    QTableWidgetItem *percentItem =
        new NumericTableWidgetItem(QString::number(percent, 'f', percent < 0.01 ? 3 : 2), percent);
    table->setItem(row, 2, percentItem);
  }
  table->resizeColumnsToContents();
  table->setSortingEnabled(true);
  const int height =
      table->horizontalHeader()->sizeHint().height() + table->verticalHeader()->length() + 4;
  table->setFixedHeight(height);
  container->setSizeHint(0, QSize(1, height));
  m_Results->setItemWidget(container, 0, table);
}

void ShaderPerformance::showSourceLines(const QJsonObject &ops)
{
  for(const QPointer<ScintillaEdit> &editor : m_Editors)
  {
    if(editor)
    {
      editor->marginTextClearAll();
      editor->setMarginWidthN(3, 0);
    }
  }
  const QJsonArray lines = ops.value(QLatin1String("instructionLines")).toArray();
  if(lines.isEmpty())
  {
    QTreeWidgetItem *group = section(tr("Source line instructions"));
    metric(group, tr("Unavailable"), tr("No SPIR-V source line mapping is available."));
    return;
  }

  QTreeWidgetItem *group = section(tr("Source line instructions"));
  QTreeWidgetItem *container = new QTreeWidgetItem(group);
  container->setFirstColumnSpanned(true);
  m_Lines = new QTableWidget(lines.size(), 5, this);
  QTableWidget *table = m_Lines;
  table->setHorizontalHeaderLabels(
      {tr("File"), tr("Line"), tr("Instructions"), tr("Share %"), tr("Instruction mix")});
  table->setItemDelegateForColumn(3, new ShareDelegate(table));
  table->setSortingEnabled(false);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setSelectionBehavior(QAbstractItemView::SelectRows);
  table->setAlternatingRowColors(true);
  table->verticalHeader()->hide();
  const int total = ops.value(QLatin1String("functionOps")).toInt();
  for(int i = 0; i < lines.size(); ++i)
  {
    const QJsonObject source = lines[i].toObject();
    const QString file = source.value(QLatin1String("file")).toString();
    const int line = source.value(QLatin1String("line")).toInt();
    const int count = source.value(QLatin1String("count")).toInt();
    const double share = total > 0 ? 100.0 * double(count) / double(total) : -1.0;
    QTableWidgetItem *fileItem = new QTableWidgetItem(QFileInfo(file).fileName());
    fileItem->setData(Qt::UserRole, file);
    fileItem->setToolTip(file);
    table->setItem(i, 0, fileItem);
    QTableWidgetItem *lineItem = new NumericTableWidgetItem(QString::number(line), line);
    lineItem->setData(Qt::UserRole, line);
    table->setItem(i, 1, lineItem);
    QTableWidgetItem *countItem = new NumericTableWidgetItem(QString::number(count), count);
    countItem->setData(Qt::UserRole, count);
    table->setItem(i, 2, countItem);
    QStringList mix;
    const QJsonObject lineCategories = source.value(QLatin1String("categories")).toObject();
    for(auto category = lineCategories.constBegin(); category != lineCategories.constEnd(); ++category)
    {
      if(category.value().toInt() > 0)
        mix << tr("%1 %2 (%3%)")
                   .arg(categoryLabel(category.key()))
                   .arg(category.value().toInt())
                   .arg(count > 0 ? QString::number(100.0 * category.value().toInt() / count, 'f', 1)
                                  : QStringLiteral("0"));
    }
    QTableWidgetItem *mixItem = new QTableWidgetItem(mix.join(QLatin1String(" · ")));
    mixItem->setToolTip(mixItem->text());
    table->setItem(i, 4, mixItem);
    table->setItem(
        i, 3,
        new NumericTableWidgetItem(
            share >= 0.0 ? QString::number(share, 'f', 2) : QString(QChar(0x2014)), share));
    ScintillaEdit *editor = sourceEditor(file);
    if(editor && line > 0 && line <= editor->lineCount() && share >= 0.0)
    {
      editor->setMarginTypeN(3, SC_MARGIN_RTEXT);
      editor->setMarginMaskN(3, 0);
      editor->setMarginSensitiveN(3, true);
      editor->setMarginWidthN(3, editor->textWidth(STYLE_LINENUMBER, " 100.00% "));
      const int style = 240 + (share >= 20.0 ? 2 : share >= 5.0 ? 1 : 0);
      const QColor foreground = palette().color(QPalette::Text);
      const QColor background = palette().color(QPalette::Base);
      const QColor tint(66, 153, 205);
      const double weight = share >= 20.0 ? 0.40 : share >= 5.0 ? 0.23 : 0.10;
      const QColor heat(qRound(background.red() * (1.0 - weight) + tint.red() * weight),
                        qRound(background.green() * (1.0 - weight) + tint.green() * weight),
                        qRound(background.blue() * (1.0 - weight) + tint.blue() * weight));
      editor->styleSetFore(
          style, foreground.red() | (foreground.green() << 8) | (foreground.blue() << 16));
      editor->styleSetBack(style, heat.red() | (heat.green() << 8) | (heat.blue() << 16));
      editor->styleSetFont(style, Formatter::FixedFont().family().toUtf8().constData());
      editor->styleSetSize(style, Formatter::FixedFont().pointSize());
      editor->marginSetText(
          line - 1, (QString::number(share, 'f', 2) + QLatin1Char('%')).toUtf8().constData());
      editor->marginSetStyle(line - 1, style);
    }
  }
  connect(table, &QTableWidget::cellClicked, this,
          [this](int row, int) { showLineDetails(row, false); });
  connect(table, &QTableWidget::cellDoubleClicked, this,
          [this](int row, int) { showLineDetails(row, true); });
  table->resizeColumnsToContents();
  table->setSortingEnabled(true);
  const int height =
      table->horizontalHeader()->sizeHint().height() + table->verticalHeader()->length() + 4;
  table->setFixedHeight(qMin(height, 300));
  container->setSizeHint(0, QSize(1, table->height()));
  m_Results->setItemWidget(container, 0, table);
}

ScintillaEdit *ShaderPerformance::sourceEditor(const QString &path) const
{
  const QString normalized = normalizedSourcePath(path);
  const QString base = QFileInfo(normalized).fileName();
  ScintillaEdit *onlyEditor = NULL;
  ScintillaEdit *baseMatch = NULL;
  int editorCount = 0;
  int baseMatches = 0;
  for(const QPointer<ScintillaEdit> &editor : m_Editors)
  {
    if(!editor)
      continue;
    onlyEditor = editor;
    ++editorCount;
    const QString filename = static_cast<QObject *>(editor.data())->property("filename").toString();
    if(normalizedSourcePath(filename).compare(normalized, Qt::CaseInsensitive) == 0)
      return editor;
    if(QFileInfo(normalizedSourcePath(filename)).fileName().compare(base, Qt::CaseInsensitive) == 0)
    {
      baseMatch = editor;
      ++baseMatches;
    }
  }
  if(baseMatches == 1)
    return baseMatch;
  // GLSL is recompiled using a stable temporary name. Its lines refer to the sole generated source.
  return m_Shader->encoding == ShaderEncoding::GLSL && editorCount == 1 &&
                 base == QLatin1String("input.") + stageKey(m_Shader->stage)
             ? onlyEditor
             : NULL;
}

void ShaderPerformance::showLineDetails(int row, bool jump)
{
  if(!m_Lines || row < 0 || row >= m_Lines->rowCount())
    return;
  const QString file = m_Lines->item(row, 0)->data(Qt::UserRole).toString();
  const int line = m_Lines->item(row, 1)->data(Qt::UserRole).toInt();
  const int count = m_Lines->item(row, 2)->data(Qt::UserRole).toInt();
  const QStringList details =
      m_Lines->item(row, 4)->text().split(QLatin1String(" · "), QString::SkipEmptyParts);
  m_ScanStatus->setText(
      tr("Source line %1 · %2 instructions · %3").arg(line).arg(count).arg(QFileInfo(file).fileName()) +
      (details.isEmpty() ? QString() : QLatin1Char('\n') + details.join(QLatin1String(" · "))));
  if(jump)
  {
    ScintillaEdit *editor = sourceEditor(file);
    if(editor && line > 0 && line <= editor->lineCount())
      emit sourceLineSelected(static_cast<QObject *>(editor)->property("filename").toString(), line);
  }
}

ShaderPerformance::~ShaderPerformance()
{
  cancelScan();
}

void ShaderPerformance::cancelScan()
{
  if(m_Cancel)
    m_Cancel->store(true);
}

void ShaderPerformance::collectBindings(const PipeState &pipe, ActionFlags flags, uint32_t eid,
                                        QMap<QString, Binding> &bindings)
{
  const bool compute = bool(flags & ActionFlags::Dispatch);
  const bool mesh = bool(flags & ActionFlags::MeshDispatch);
  const bool draw = bool(flags & ActionFlags::Drawcall);
  if(!compute && !mesh && !draw)
    return;
  const ShaderStage stages[] = {ShaderStage::Vertex,   ShaderStage::Hull,  ShaderStage::Domain,
                                ShaderStage::Geometry, ShaderStage::Pixel, ShaderStage::Compute,
                                ShaderStage::Task,     ShaderStage::Mesh};
  for(ShaderStage stage : stages)
  {
    if(compute ? stage != ShaderStage::Compute
       : mesh ? stage != ShaderStage::Task && stage != ShaderStage::Mesh && stage != ShaderStage::Pixel
              : stage == ShaderStage::Compute || stage == ShaderStage::Task ||
                    stage == ShaderStage::Mesh)
      continue;
    const ResourceId id = pipe.GetShader(stage);
    if(id == ResourceId())
      continue;
    const QString entry = QString(pipe.GetShaderEntryPoint(stage));
    const QString key =
        QString::number(int(stage)) + QLatin1Char('|') + ToQStr(id) + QLatin1Char('|') + entry;
    auto it = bindings.find(key);
    if(it == bindings.end())
    {
      Binding value;
      value.stage = stage;
      value.id = id;
      value.entry = entry;
      value.instructions = staticSpirvInstructions(pipe.GetShaderReflection(stage));
      it = bindings.insert(key, value);
    }
    it->events.push_back(eid);
  }
}

void ShaderPerformance::scanFrame()
{
  if(m_Cancel)
  {
    cancelScan();
    m_ScanStatus->setText(tr("Stopping after the current replay event…"));
    return;
  }
  if(!m_Ctx.IsCaptureLoaded())
    return;
  QVector<QPair<uint32_t, ActionFlags>> events;
  std::function<void(const rdcarray<ActionDescription> &)> collect =
      [&](const rdcarray<ActionDescription> &actions) {
        for(const ActionDescription &action : actions)
        {
          if(!action.children.empty())
            collect(action.children);
          else if(action.flags &
                  (ActionFlags::Drawcall | ActionFlags::MeshDispatch | ActionFlags::Dispatch))
            events.push_back(qMakePair(action.eventId, action.flags));
        }
      };
  collect(m_Ctx.CurRootActions());
  if(events.isEmpty())
  {
    m_ScanStatus->setText(tr("No draw or dispatch events are available for a frame scan."));
    return;
  }

  m_Cancel = std::make_shared<std::atomic<bool>>(false);
  const auto canceled = m_Cancel;
  m_ScanFrame->setText(tr("Cancel scan"));
  m_ScanStatus->setText(tr("Scanning frame shaders… %1 events").arg(events.size()));
  // Timing uses the Event Browser's canonical counters and validity rules.
  EventBrowser *browser = m_Ctx.HasEventBrowser()
                              ? qobject_cast<EventBrowser *>(m_Ctx.GetEventBrowser()->Widget())
                              : NULL;
  if(browser)
    browser->RequestGpuTimes();
  QPointer<ShaderPerformance> self(this);
  m_Ctx.Replay().AsyncInvoke([self, canceled, events](IReplayController *replay) {
    QMap<QString, Binding> bindings;
    struct RestoreEvent
    {
      IReplayController *controller;
      uint32_t eventId;
      ~RestoreEvent() { controller->SetFrameEvent(eventId, true); }
    };
    int scanned = 0;
    {
      RestoreEvent restore = {replay, replay->GetCurrentEventID()};
      for(const auto &event : events)
      {
        if(canceled->load())
          break;
        replay->SetFrameEvent(event.first, false);
        collectBindings(replay->GetPipelineState(), event.second, event.first, bindings);
        ++scanned;
        if(scanned % 32 == 0)
          GUIInvoke::call(qApp, [self, canceled, scanned, events]() {
            if(self && self->m_Cancel == canceled && !canceled->load())
              self->m_ScanStatus->setText(
                  tr("Scanning frame shaders… %1 / %2 events").arg(scanned).arg(events.size()));
          });
      }
    }
    const QVector<Binding> result = bindings.values().toVector();
    GUIInvoke::call(qApp, [self, canceled, result, scanned, events]() {
      if(!self || self->m_Cancel != canceled)
        return;
      self->m_Cancel.reset();
      self->m_ScanFrame->setText(tr("Scan frame"));
      if(!self->m_Ctx.IsCaptureLoaded())
        return;
      if(canceled->load())
      {
        self->m_ScanStatus->setText(tr("Frame scan canceled. Previous results were preserved."));
        return;
      }
      self->m_Frame = result;
      self->m_Scanned = scanned;
      self->m_ShowFrame = true;
      self->m_Scope->setEnabled(true);
      self->refreshOverview();
    });
  });
}

void ShaderPerformance::refreshOverview()
{
  if(!m_Ctx.IsCaptureLoaded())
    return;
  QVector<Binding> bindings;
  if(m_ShowFrame)
    bindings = m_Frame;
  else
  {
    const ActionDescription *action = m_Ctx.CurAction();
    QMap<QString, Binding> current;
    if(action && action->eventId == m_Ctx.CurEvent())
      collectBindings(m_Ctx.CurPipelineState(), action->flags, action->eventId, current);
    bindings = current.values().toVector();
  }
  EventBrowser *browser = m_Ctx.HasEventBrowser()
                              ? qobject_cast<EventBrowser *>(m_Ctx.GetEventBrowser()->Widget())
                              : NULL;
  const double totalMs = browser ? browser->EventMilliseconds(0) : -1.0;
  qint64 totalInstructions = 0;
  bool allKnown = !bindings.isEmpty();
  for(Binding &binding : bindings)
  {
    if(binding.id == m_Shader->resourceId && binding.stage == m_Shader->stage &&
       m_SelectedCount >= 0 &&
       (binding.entry.isEmpty() || binding.entry == QString(m_Shader->entryPoint)))
      binding.instructions = m_SelectedCount;
    if(binding.instructions < 0)
      allKnown = false;
    else
      totalInstructions += binding.instructions;
  }
  m_Bindings = bindings;
  const int sortColumn = m_Overview->horizontalHeader()->sortIndicatorSection();
  const Qt::SortOrder sortOrder = m_Overview->horizontalHeader()->sortIndicatorOrder();
  m_Overview->setSortingEnabled(false);
  m_Overview->setRowCount(bindings.size());
  for(int row = 0; row < bindings.size(); ++row)
  {
    const Binding &binding = bindings[row];
    double ms = 0.0;
    int measured = 0;
    for(uint32_t eid : binding.events)
    {
      const double time = browser ? browser->EventMilliseconds(eid) : -1.0;
      if(time >= 0.0)
      {
        ms += time;
        ++measured;
      }
    }
    const bool complete = measured == binding.events.size() && measured > 0;
    const double gpuShare = complete && totalMs > 0.0 ? 100.0 * ms / totalMs : -1.0;
    const double staticShare = allKnown && totalInstructions > 0 && binding.instructions >= 0
                                   ? 100.0 * double(binding.instructions) / double(totalInstructions)
                                   : -1.0;
    const QString dash(QChar(0x2014));
    auto numberCell = [&](int column, double value, int precision) {
      QTableWidgetItem *item = new NumericTableWidgetItem(
          value < 0.0 ? dash : QString::number(value, 'f', precision), value);
      item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
      m_Overview->setItem(row, column, item);
    };
    QTableWidgetItem *name = new QTableWidgetItem(QString(m_Ctx.GetResourceName(binding.id)));
    name->setData(Qt::UserRole, row);
    name->setToolTip(ToQStr(binding.id));
    m_Overview->setItem(row, 0, name);
    m_Overview->setItem(
        row, 1, new QTableWidgetItem(QString(m_Ctx.CurPipelineState().Abbrev(binding.stage))));
    numberCell(2, gpuShare, 2);
    numberCell(3, complete ? ms : -1.0, 6);
    numberCell(4, binding.events.size(), 0);
    numberCell(5, binding.instructions, 0);
    numberCell(6, staticShare, 2);
    m_Overview->setItem(row, 7, new QTableWidgetItem(binding.entry));
    const QString coverage = tr("Timing coverage %1 / %2 actions. GPU shares overlap across shader "
                                "stages. Missing timings leave linked ms unavailable.")
                                 .arg(measured)
                                 .arg(binding.events.size());
    for(int col : {2, 3, 4})
      m_Overview->item(row, col)->setToolTip(coverage);
    if(binding.id == m_Shader->resourceId && binding.stage == m_Shader->stage &&
       (binding.entry.isEmpty() || binding.entry == QString(m_Shader->entryPoint)))
      for(int col = 0; col < m_Overview->columnCount(); ++col)
      {
        QFont font = m_Overview->item(row, col)->font();
        font.setBold(true);
        m_Overview->item(row, col)->setFont(font);
      }
  }
  m_Overview->resizeColumnsToContents();
  m_Overview->setColumnWidth(0, qMin(230, qMax(100, m_Overview->columnWidth(0))));
  m_Overview->setSortingEnabled(true);
  m_Overview->sortItems(sortColumn, sortOrder);
  m_Scope->setText(m_ShowFrame ? tr("Frame shaders") : tr("Current event"));
  if(!m_Cancel)
    m_ScanStatus->setText(
        (m_ShowFrame ? tr("Scanned %1 events · %2 shader bindings").arg(m_Scanned).arg(bindings.size())
                     : tr("Current event · %1 shader bindings").arg(bindings.size())) +
        QLatin1Char('\n') +
        (browser && !browser->TimingDevice().isEmpty()
             ? browser->TimingDevice()
             : tr("Use Ctrl+T to collect replay-device GPU timings.")));
  filterOverview();
}

void ShaderPerformance::filterOverview()
{
  const QString filter = m_Filter->text();
  for(int row = 0; row < m_Overview->rowCount(); ++row)
  {
    bool visible = filter.isEmpty();
    for(int col : {0, 1, 7})
      visible = visible || m_Overview->item(row, col)->text().contains(filter, Qt::CaseInsensitive);
    m_Overview->setRowHidden(row, !visible);
  }
}

void ShaderPerformance::openBinding(int row)
{
  if(!m_Ctx.IsCaptureLoaded() || row < 0 || row >= m_Overview->rowCount())
    return;
  const int index = m_Overview->item(row, 0)->data(Qt::UserRole).toInt();
  if(index < 0 || index >= m_Bindings.size() || m_Bindings[index].events.isEmpty())
    return;
  const Binding binding = m_Bindings[index];
  const uint32_t eid = binding.events.front();
  m_Ctx.SetEventID({}, eid, eid);
  if(!m_Ctx.IsCaptureLoaded())
    return;
  const PipeState &pipe = m_Ctx.CurPipelineState();
  const ShaderReflection *reflection = pipe.GetShaderReflection(binding.stage);
  if(!reflection || reflection->resourceId != binding.id ||
     (!binding.entry.isEmpty() && QString(pipe.GetShaderEntryPoint(binding.stage)) != binding.entry))
    return;
  IShaderViewer *viewer = m_Ctx.ViewShader(reflection, binding.stage == ShaderStage::Compute
                                                           ? pipe.GetComputePipelineObject()
                                                           : pipe.GetGraphicsPipelineObject());
  if(viewer)
    m_Ctx.AddDockWindow(viewer->Widget(), DockReference::AddTo, this->parentWidget());
}

void ShaderPerformance::display(const QJsonObject &result)
{
  const QJsonObject ops = result.value(QLatin1String("ops")).toObject();
  const QString core = result.value(QLatin1String("maliCore")).toString();
  const QString asic = result.value(QLatin1String("amdAsic")).toString();
  populate(m_Mali, result.value(QLatin1String("maliCores")).toArray(), core);
  populate(m_AMD, result.value(QLatin1String("amdAsics")).toArray(), asic);
  m_Lines = NULL;
  m_Results->clear();
  m_Status->setText(tr("Static estimates · %1 · %2")
                        .arg(stageKey(m_Shader->stage),
                             result.value(QLatin1String("sha256")).toString().left(12)));
  m_Status->setToolTip(
      tr("Pipeline cycles overlap. They cannot be added or converted to device milliseconds."));
  m_SelectedCount = ops.value(QLatin1String("functionOps")).toInt(-1);
  if(m_Ctx.IsCaptureLoaded())
    refreshOverview();
  QTreeWidgetItem *counts =
      section(m_Shader->encoding == ShaderEncoding::GLSL ? tr("SPIR-V recompiled from GLSL")
                                                         : tr("Captured SPIR-V"));
  if(ops.contains(QLatin1String("moduleOps")))
  {
    metric(counts, tr("Module instructions"), number(ops.value(QLatin1String("moduleOps"))));
    metric(counts, tr("Function body"), number(ops.value(QLatin1String("functionOps"))));
    metric(counts, tr("Image ops 87–99"), number(ops.value(QLatin1String("imageOps87to99"))));

    showInstructionCategories(ops);
    showSourceLines(ops);
  }
  else
  {
    metric(counts, tr("Unavailable"), ops.value(QLatin1String("unavailable")).toString());
  }
  const QJsonObject mali = result.value(QLatin1String("mali")).toObject();
  const QJsonObject rga = result.value(QLatin1String("rga")).toObject();
  if(m_Ctx.APIProps().pipelineType == GraphicsAPI::Vulkan)
  {
    QTreeWidgetItem *amd = section(tr("AMD ISA · %1").arg(asic));
    if(rga.value(QLatin1String("instructions")).isDouble())
      metric(amd, tr("ISA instructions"), number(rga.value(QLatin1String("instructions"))));
    else
      metric(amd, tr("Unavailable"), rga.value(QLatin1String("reason")).toString().left(500));
  }

  const QJsonArray shaders =
      mali.value(QLatin1String("data")).toObject().value(QLatin1String("shaders")).toArray();
  if(mali.value(QLatin1String("status")).toString() != QLatin1String("ok") || shaders.isEmpty())
  {
    metric(section(core), tr("Unavailable"),
           mali.value(QLatin1String("reason")).toString().left(500));
    return;
  }
  for(const QJsonValue &shader : shaders)
  {
    const QJsonArray variants = shader.toObject().value(QLatin1String("variants")).toArray();
    for(const QJsonValue &value : variants)
    {
      const QJsonObject variant = value.toObject();
      const QJsonObject props = variant.value(QLatin1String("properties")).toObject();
      const QJsonObject cycles = variant.value(QLatin1String("pipelines")).toObject();
      QTreeWidgetItem *group =
          section(QFormatStr("%1 · %2").arg(core, variant.value(QLatin1String("name")).toString()));
      const int spill = props.value(QLatin1String("stack_spill_bytes")).toInt();
      if(spill > 0)
      {
        metric(group, tr("Register spill"), tr("%1 bytes").arg(spill));
        group->child(0)->setForeground(1, QColor(232, 125, 48));
      }
      metric(group, tr("Work registers"), number(props.value(QLatin1String("work_registers_used"))));
      metric(group, tr("Uniform registers"),
             number(props.value(QLatin1String("uniform_registers_used"))));
      metric(group, tr("Occupancy (%)"), number(props.value(QLatin1String("thread_occupancy"))));
      metric(group, tr("FP16 arithmetic (%)"), number(props.value(QLatin1String("fp16_arithmetic"))));
      showCycles(cycles);
    }
  }
}
