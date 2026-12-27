#include "ShaderPerformance.h"
#include <QApplication>
#include <QCache>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDir>
#include <QDragEnterEvent>
#include <QFile>
#include <QFileInfo>
#include <QHeaderView>
#include <QHelpEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSplitter>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <cstring>
#include <initializer_list>
#include "Code/QRDUtils.h"
#include "scintilla/include/qt/ScintillaEdit.h"
#include "toolwindowmanager/ToolWindowManager.h"
#include "ShaderDisplayName.h"
#include "ShaderInstructionPopup.h"
#include "ShaderSourceExplorer.h"
#include "ShaderDrawReport.h"
#include "UnityShaderCompare.h"
#include <QSaveFile>

namespace
{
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

QString mixText(const QJsonObject &categories)
{
  QStringList parts;
  for(auto it = categories.begin(); it != categories.end(); ++it)
    if(it.value().toInt() > 0)
      parts << categoryLabel(it.key()) + QLatin1Char(' ') + QString::number(it.value().toInt());
  return parts.join(QStringLiteral(" · "));
}

QString shareText(int count, int total)
{
  if(total <= 0 || count < 0)
    return QString(QChar(0x2014));
  const double share = 100.0 * count / total;
  if(count && share < 0.01)
    return QStringLiteral("<0.01%");
  return QString::number(share, 'f', 2) + QLatin1Char('%');
}

QString marginText(int count, int total, int mode)
{
  const QString n = QString::number(count);
  const QString share = shareText(count, total);
  if(mode == 1)
    return n;
  if(mode == 2)
    return share;
  if(mode == 3)
    return QString();
  return n + QStringLiteral("  ") + share.rightJustified(7, QLatin1Char(' '));
}

QJsonObject firstVariant(const QJsonObject &mali)
{
  for(const QJsonValue &shader :
      mali.value(QStringLiteral("data")).toObject().value(QStringLiteral("shaders")).toArray())
  {
    const auto variants = shader.toObject().value(QStringLiteral("variants")).toArray();
    if(!variants.isEmpty())
      return variants.at(0).toObject();
  }
  return {};
}

struct PinnedShader
{
  QJsonObject result;
  QString title, stage, source, entry;
};
PinnedShader baseline;

QJsonObject rangeStats(const QMap<int, QJsonObject> &index, int first, int last)
{
  QJsonObject cats;
  int count = 0;
  for(auto it = index.lowerBound(first); it != index.end() && it.key() <= last; ++it)
  {
    const auto line = it.value();
    count += line.value(QStringLiteral("count")).toInt();
    const auto mix = line.value(QStringLiteral("categories")).toObject();
    for(auto c = mix.begin(); c != mix.end(); ++c)
      cats.insert(c.key(), cats.value(c.key()).toInt() + c.value().toInt());
  }
  return {{QStringLiteral("count"), count}, {QStringLiteral("categories"), cats}};
}

class CycleBar : public QStyledItemDelegate
{
public:
  explicit CycleBar(QObject *p) : QStyledItemDelegate(p) {}
  void paint(QPainter *p, const QStyleOptionViewItem &opt, const QModelIndex &idx) const override
  {
    QStyledItemDelegate::paint(p, opt, idx);
    const double v = idx.data(Qt::UserRole).toDouble();
    if(v <= 0)
      return;
    QRect r = opt.rect.adjusted(4, 0, -4, 0);
    r.setTop(r.center().y() - 3);
    r.setHeight(6);
    p->fillRect(r, opt.palette.mid());
    r.setWidth(qMax(1, qRound(r.width() * qMin(1.0, v))));
    p->fillRect(r, idx.data(Qt::UserRole + 1).toBool() ? QColor(225, 126, 42) : QColor(66, 153, 205));
  }
};
}

ShaderPerformance::ShaderPerformance(ICaptureContext &ctx,
                                     std::shared_ptr<const ShaderReflection> shader,
                                     const QList<ScintillaEdit *> &editors, QWidget *parent)
    : QFrame(parent), m_Ctx(ctx)
{
  setObjectName(QStringLiteral("taShaderPerformance"));
  setMinimumWidth(295);
  m_Popup = new ShaderInstructionPopup(this);
  auto layout = new QVBoxLayout(this);
  layout->setContentsMargins(6, 4, 6, 4);
  layout->setSpacing(5);
  auto line = [](QVBoxLayout *box) {
    auto h = new QHBoxLayout();
    h->setSpacing(5);
    box->addLayout(h);
    return h;
  };
  auto label = [](QString name) {
    auto l = new QLabel();
    l->setObjectName(name);
    l->setTextFormat(Qt::PlainText);
    l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    l->setWordWrap(true);
    l->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return l;
  };
  auto h = line(layout);
  m_Title = label(QStringLiteral("taShaderTitle"));
  QFont bold = m_Title->font();
  bold.setBold(true);
  m_Title->setFont(bold);
  h->addWidget(m_Title, 1);
  m_Stage = new QComboBox(this);
  m_Stage->setObjectName(QStringLiteral("taStage"));
  m_Stage->setToolTip(tr("Open a shader bound at the current event."));
  h->addWidget(m_Stage);
  m_Run = new QPushButton(tr("Analyze"), this);
  m_Run->setObjectName(QStringLiteral("taRun"));
  h->addWidget(m_Run);
  m_Status = label(QStringLiteral("taStatus"));
  layout->addWidget(m_Status);

  m_Tabs = new QTabWidget(this);
  m_Tabs->setObjectName(QStringLiteral("taTabs"));
  layout->addWidget(m_Tabs, 1);
  auto page = [&](QString title) {
    QWidget *w = new QWidget();
    m_Tabs->addTab(w, title);
    auto box = new QVBoxLayout(w);
    box->setContentsMargins(6, 6, 6, 6);
    box->setSpacing(6);
    return box;
  };
  auto summary = page(tr("Overview"));
  auto scroll = new QScrollArea();
  scroll->setFrameShape(QFrame::NoFrame);
  scroll->setWidgetResizable(true);
  summary->addWidget(scroll);
  QWidget *content = new QWidget();
  scroll->setWidget(content);
  auto body = new QVBoxLayout(content);
  body->setContentsMargins(0, 0, 0, 0);
  h = line(body);
  const QStringList titles = {tr("Instructions"), tr("Samples"), tr("Control flow")};
  for(int i = 0; i < 3; ++i)
  {
    auto tile = m_Totals[i] = label(QStringLiteral("taTotal%1").arg(i));
    tile->setFont(bold);
    tile->setAlignment(Qt::AlignCenter);
    tile->setBackgroundRole(QPalette::AlternateBase);
    tile->setAutoFillBackground(true);
    tile->setMargin(5);
    tile->setToolTip(titles[i]);
    tile->setText(titles[i] + QStringLiteral("\n—"));
    h->addWidget(tile, 1);
  }
  m_Hint = label(QStringLiteral("taBottleneck"));
  m_Hint->setFont(bold);
  body->addWidget(m_Hint);
  m_Registers = label(QStringLiteral("taRegisters"));
  body->addWidget(m_Registers);
  m_Pipelines = new QTableWidget(4, 3);
  setupTable(m_Pipelines);
  m_Pipelines->setObjectName(QStringLiteral("taCycles"));
  m_Pipelines->setFrameShape(QFrame::NoFrame);
  m_Pipelines->horizontalHeader()->hide();
  m_Pipelines->setShowGrid(false);
  m_Pipelines->setSelectionMode(QAbstractItemView::NoSelection);
  m_Pipelines->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  m_Pipelines->setItemDelegateForColumn(1, new CycleBar(m_Pipelines));
  m_Pipelines->setFixedHeight(4 * (fontMetrics().height() + 10) + 2);
  m_Pipelines->verticalHeader()->setDefaultSectionSize(fontMetrics().height() + 10);
  m_Pipelines->hide();
  body->addWidget(m_Pipelines);
  m_Scope = label(QStringLiteral("taScope"));
  body->addWidget(m_Scope);
  body->addStretch();
  auto hot = page(tr("Hotspots"));
  h = line(hot);
  m_Group = new QComboBox();
  m_Group->setObjectName(QStringLiteral("taGroup"));
  m_Group->addItems({tr("Single lines"), tr("Functions"), tr("Basic blocks")});
  h->addWidget(m_Group);
  auto first = new QPushButton(tr("Hottest"));
  first->setObjectName(QStringLiteral("taJump"));
  h->addWidget(first);
  h->addStretch();
  m_Ranking = new QTableWidget(0, 3);
  setupTable(m_Ranking);
  m_Ranking->setObjectName(QStringLiteral("taRanking"));
  m_Ranking->setItemDelegateForColumn(2, new ShareDelegate(m_Ranking));
  m_Ranking->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
  m_Ranking->setToolTip(tr("Double-click to jump. Compiled functions include inlined code."));
  hot->addWidget(m_Ranking, 1);
  auto comparePage = page(tr("Compare"));
  m_DrawInfo = label(QStringLiteral("taDrawInfo"));
  comparePage->addWidget(m_DrawInfo);
  showDrawBaseline();
  h = line(comparePage);
  m_DrawA = new QPushButton(tr("Save draw A"));
  m_DrawA->setObjectName(QStringLiteral("taDrawA"));
  m_DrawA->setToolTip(tr("Replace the saved RDC baseline with this draw and its bound stages. Ctrl+T first to include replay timing."));
  m_DrawB = new QPushButton(tr("Compare draw B"));
  m_DrawB->setObjectName(QStringLiteral("taDrawB"));
  m_DrawB->setToolTip(tr("Compare this draw with A, even after opening another capture. Check the pass and geometry."));
  h->addWidget(m_DrawA);
  h->addWidget(m_DrawB);
  connect(m_DrawA, &QPushButton::clicked, this, [this]() { drawCompare(true); });
  connect(m_DrawB, &QPushButton::clicked, this, [this]() { drawCompare(false); });
  connect(m_Tabs, &QTabWidget::currentChanged, this, [this](int i) {
    if(i == 2)
      showDrawBaseline();
  });
  m_UnityCompare = new QPushButton(tr("Unity comparison…"));
  m_UnityCompare->setObjectName(QStringLiteral("taCompareUnity"));
  comparePage->addWidget(m_UnityCompare);
  connect(m_UnityCompare, &QPushButton::clicked, this, [this]() {
    if(m_Bound && !m_Closing)
      emit unityCompareRequested(QString());
  });
  h = line(comparePage);
  m_Pin = new QPushButton(tr("Set baseline"));
  m_Pin->setObjectName(QStringLiteral("taPin"));
  m_Pin->setToolTip(tr("Keep this shader as the baseline for other shader tabs in this session."));
  m_UsePin = new QPushButton(tr("Compare tabs"));
  m_UsePin->setObjectName(QStringLiteral("taCompare"));
  m_Open = new QPushButton(tr("Open revision"));
  m_Open->setObjectName(QStringLiteral("taFile"));
  m_Open->setToolTip(tr("Open edited Unity source, standalone GLSL or SPIR-V."));
  for(auto b : {m_Pin, m_UsePin, m_Open})
  {
    b->setEnabled(false);
    h->addWidget(b);
  }
  m_Comparison = label(QStringLiteral("taComparison"));
  m_Tabs->widget(2)->setAcceptDrops(true);
  m_Tabs->widget(2)->installEventFilter(this);
  m_Comparison->setText(
      tr("Drop a Unity source file to compare project versions, or GLSL / SPIR-V to compare with the capture."));
  comparePage->addWidget(m_Comparison);
  m_Delta = new QTableWidget(0, 4);
  setupTable(m_Delta);
  m_Delta->setObjectName(QStringLiteral("taDelta"));
  m_Delta->setHorizontalHeaderLabels({tr("Metric"), tr("Before"), tr("After"), tr("Change")});
  m_Delta->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
  comparePage->addWidget(m_Delta, 1);

  auto details = page(tr("Details"));
  h = line(details);
  m_Mali = new QComboBox(this);
  m_AMD = new QComboBox(this);
  m_Mali->setToolTip(tr("Target Mali GPU for static estimates"));
  m_AMD->setToolTip(tr("Target AMD GPU for Vulkan ISA"));
  m_AMD->setVisible(ctx.APIProps().pipelineType == GraphicsAPI::Vulkan);
  h->addWidget(m_Mali, 1);
  h->addWidget(m_AMD, 1);
  m_Results = new QTreeWidget();
  m_Results->setHeaderLabels({tr("Metric"), tr("Value")});
  m_Results->setColumnWidth(0, 158);
  m_Results->setIndentation(12);
  m_Results->setAlternatingRowColors(true);
  m_Results->setEditTriggers(QAbstractItemView::NoEditTriggers);
  details->addWidget(m_Results, 1);

  m_Explorer = new QPushButton(tr("Source && instructions"), this);
  m_Explorer->setObjectName(QStringLiteral("taExplorer"));
  m_Explorer->setEnabled(false);
  layout->addWidget(m_Explorer);
  layout->addWidget(ShaderSourceExplorer::controls(this, ctx, [this]() {
    QJsonObject job;
    if(!m_Bound || m_Closing || m_Worker || !m_ReportCapture || m_Result.isEmpty())
      return job;
    const auto capture = m_ReportCapture();
    if(capture.isEmpty())
      return job;
    job[QStringLiteral("capture")] = capture;
    job[QStringLiteral("shaderName")] = m_Title->text();
    if(m_LastEditor && m_FirstLine > 0)
    {
      QString file = static_cast<QWidget *>(m_LastEditor.data())->property("filename").toString();
      if(m_Shader->encoding == ShaderEncoding::GLSL)
        file = QStringLiteral("input.") + stageKey(m_Shader->stage);
      job[QStringLiteral("selection")] = QJsonObject{{QStringLiteral("file"), file},
                                                     {QStringLiteral("first"), m_FirstLine},
                                                     {QStringLiteral("last"), m_LastLine}};
    }
    return job;
  }));
  connect(m_Explorer, &QPushButton::clicked, this, [this]() {
    m_Popup->hide();
    if(m_Bound && !m_Closing)
      emit explorerRequested();
  });
  connect(m_Tabs, &QTabWidget::currentChanged, m_Popup, &QWidget::hide);
  connect(qApp, &QGuiApplication::applicationStateChanged, m_Popup, &QWidget::hide);
  h = line(layout);
  h->addWidget(new QLabel(tr("Source margin")));
  m_Mode = new QComboBox();
  m_Mode->setObjectName(QStringLiteral("taMode"));
  m_Mode->addItems({tr("Count + share"), tr("Count only"), tr("Share only"), tr("Off")});
  h->addWidget(m_Mode, 1);
  m_Focus = label(QStringLiteral("taSelection"));
  m_Focus->setMaximumHeight(fontMetrics().height() * 4 + 8);
  layout->addWidget(m_Focus);
  m_Focus->setText(tr("Hover over a count or select source lines to inspect them."));
  m_AnalyzeTimer = new QTimer(this);
  m_AnalyzeTimer->setSingleShot(true);
  connect(m_AnalyzeTimer, &QTimer::timeout, this, [this]() { analyze(false); });
  connect(m_Run, &QPushButton::clicked, this, [this]() { analyze(true); });
  for(auto *target : {m_Mali, m_AMD})
    connect(target, qOverload<int>(&QComboBox::activated), this, [this, target](int) {
      (target == m_Mali ? m_MaliTarget : m_AMDTarget) = target->currentText();
      analyze(false);
    });
  connect(m_Mode, qOverload<int>(&QComboBox::currentIndexChanged), this,
          [this](int) { refreshMargins(); });
  connect(m_Group, qOverload<int>(&QComboBox::currentIndexChanged), this,
          [this](int) { showRanking(); });
  connect(m_Ranking, &QTableWidget::cellClicked, this, [this](int r, int) { showHotspot(r, false); });
  connect(m_Ranking, &QTableWidget::cellDoubleClicked, this,
          [this](int r, int) { showHotspot(r, true); });
  connect(first, &QPushButton::clicked, this, [this]() {
    m_Ranking->sortItems(1, Qt::DescendingOrder);
    if(m_Ranking->rowCount() > 0)
    {
      m_Ranking->selectRow(0);
      m_Ranking->scrollToTop();
      showHotspot(0, true);
    }
  });
  connect(m_Pin, &QPushButton::clicked, this, [this]() {
    baseline = {
        m_Result, m_Title->text(), stageKey(m_Shader->stage),
        m_Result.value(QStringLiteral("ops")).toObject().value(QStringLiteral("source")).toString(),
        QString(m_Shader->entryPoint)};
    m_Comparison->setText(
        tr("Baseline saved for this session. Open the other shader and compare tabs."));
    m_Delta->setRowCount(0);
  });
  connect(m_UsePin, &QPushButton::clicked, this, [this]() { comparePinned(); });
  connect(m_Open, &QPushButton::clicked, this, [this]() {
    const quint64 generation = m_Generation;
    QPointer<ShaderPerformance> self(this);
    const bool glsl = m_Shader->encoding == ShaderEncoding::GLSL;
    const QString file = RDDialog::getOpenFileName(
        this, tr("Open modified shader"), QString(),
        (glsl ? tr("Standalone GLSL (*.%1 *.glsl)").arg(stageKey(m_Shader->stage))
              : tr("SPIR-V (*.spv)")) +
            QStringLiteral(";;") + tr("Unity source (*.shader *.hlsl *.cginc *.compute)"));
    if(self && self->m_Generation == generation && !file.isEmpty())
    {
      if(ShaderSourceExplorer::isUnitySource(file))
        emit unityCompareRequested(file);
      else
        analyze(true, file);
    }
  });
  connect(m_Stage, qOverload<int>(&QComboBox::activated), this, [this](int idx) {
    if(!m_Bound || m_Closing || !m_Ctx.IsCaptureLoaded() || idx < 0 || idx >= m_Stage->count())
      return;
    const ShaderStage stage = ShaderStage(m_Stage->itemData(idx).toInt());
    m_Stage->setCurrentIndex(0);
    if(stage == m_Shader->stage)
      return;
    if(m_Ctx.CurPipelineState().GetShaderReflection(stage))
      emit stageRequested(int(stage));
  });
  bindShader(shader, editors);
}

ShaderPerformance::~ShaderPerformance()
{
  cancelScan();
}

void ShaderPerformance::cancelScan()
{
  m_Closing = true;
  if(m_DrawWorker)
    m_DrawWorker->kill();
  stopAnalysis();
}

void ShaderPerformance::stopAnalysis()
{
  // Invalidate callbacks before kill(), including errors delivered synchronously by Qt.
  ++m_Generation;
  m_AnalyzeTimer->stop();
  m_Popup->hide();
  QPointer<QProcess> worker = m_Worker;
  m_Worker.clear();
  if(worker && worker->state() != QProcess::NotRunning)
    worker->kill();
}

void ShaderPerformance::clearBinding()
{
  m_Bound = false;
  if(m_DrawWorker)
  {
    auto p = m_DrawWorker.data();
    m_DrawWorker.clear();
    p->kill();
  }
  m_DrawA->setText(tr("Save draw A"));
  m_DrawA->setEnabled(false);
  m_DrawB->setEnabled(false);
  stopAnalysis();
  for(const QPointer<ScintillaEdit> &editor : m_Editors)
  {
    if(!editor)
      continue;
    editor->viewport()->removeEventFilter(this);
    QObject::disconnect(editor.data(), NULL, this, NULL);
    QObject::disconnect(editor.data(), NULL, m_Popup, NULL);
    editor->marginTextClearAll();
    editor->setMarginWidthN(3, 0);
    editor->setMarginSensitiveN(3, false);
  }
  m_Editors.clear();
  m_LastEditor.clear();
  m_HoverArea = QRect();
  m_FirstLine = m_LastLine = -1;
  m_ByLine.clear();
  m_Spans.clear();
  m_LineMax = 0;
  m_Total = -1;
  m_Result = QJsonObject();
  m_Results->clear();
  m_Delta->setRowCount(0);
  m_Ranking->setRowCount(0);
  m_Pipelines->clearContents();
  m_Pipelines->hide();
  for(QLabel *tile : m_Totals)
    tile->setText(tile->toolTip() + QStringLiteral("\n—"));
  for(QLabel *label : {m_Title, m_Status, m_Hint, m_Registers, m_Scope, m_Focus, m_Comparison})
  {
    label->clear();
    label->setToolTip(QString());
  }
  for(QComboBox *combo : {m_Stage, m_Mali, m_AMD})
  {
    combo->clear();
    combo->setEnabled(false);
  }
  m_Mode->setEnabled(false);
  for(QPushButton *button : {m_Run, m_Pin, m_Open, m_UsePin, m_Explorer, m_UnityCompare})
    button->setEnabled(false);
}

void ShaderPerformance::bindShader(std::shared_ptr<const ShaderReflection> shader,
                                   const QList<ScintillaEdit *> &editors)
{
  if(m_Closing)
    return;
  clearBinding();
  if(!shader || !m_Ctx.IsCaptureLoaded())
    return;
  m_Shader = shader;
  m_Bound = true;
  const ResourceDescription *resource = m_Ctx.GetResource(m_Shader->resourceId);
  QString name = resource ? ShaderFilterName(m_Ctx, *resource) : QString();
  if(name.isEmpty())
    name = m_Ctx.GetResourceName(m_Shader->resourceId);
  m_Title->setText(ShortShaderName(name));
  m_Title->setToolTip(name + QLatin1Char('\n') + QString(m_Shader->entryPoint));
  m_AMD->setVisible(m_Ctx.APIProps().pipelineType == GraphicsAPI::Vulkan);
  m_Explorer->setEnabled(true);
  m_UnityCompare->setEnabled(true);
  m_Run->setEnabled(true);
  m_Status->setText(tr("Analyzing shader…"));
  updateTiming();

  const quint64 generation = m_Generation;
  for(ScintillaEdit *editor : editors)
  {
    m_Editors << QPointer<ScintillaEdit>(editor);
    if(!editor)
      continue;
    editor->viewport()->installEventFilter(this);
    connect(editor, &ScintillaEdit::horizontalScrolled, m_Popup, &QWidget::hide);
    connect(editor, &ScintillaEdit::verticalScrolled, m_Popup, &QWidget::hide);
    connect(editor, &ScintillaEdit::keyPressed, m_Popup, &QWidget::hide);
    connect(editor, &ScintillaEdit::marginClicked, this,
            [this, editor, generation](int pos, int mods, int margin) {
              if(m_Generation != generation || margin != 3 || !m_ByLine.contains(editor))
                return;
              const int y = int(editor->lineFromPosition(pos));
              editor->setSelection(editor->lineEndPosition(y), editor->positionFromLine(y));
              m_LastEditor.clear();
              selectSource(editor, (mods & SCMOD_SHIFT) != 0);
            });
    connect(editor, &ScintillaEdit::updateUi, this, [this, editor, generation]() {
      if(m_Generation == generation && editor->hasFocus() && m_ByLine.contains(editor))
        selectSource(editor);
    });
  }
  // Dragging through the event list should not launch a process for every transient draw.
  m_AnalyzeTimer->start(100);
}

void ShaderPerformance::updateTiming()
{
  // The pane follows only the shader itself. No event scanning or timing requests.
  if(m_Closing || !m_Bound || !m_Ctx.IsCaptureLoaded())
    return;
  const PipeState &pipe = m_Ctx.CurPipelineState();
  m_Stage->clear();
  auto add = [&](ShaderStage s) {
    QString title = pipe.Abbrev(s);
    if(s == ShaderStage::Vertex)
      title = tr("Vertex VS");
    if(s == ShaderStage::Pixel)
      title = tr("Fragment FS");
    if(s == ShaderStage::Compute)
      title = tr("Compute CS");
    m_Stage->addItem(title, int(s));
  };
  add(m_Shader->stage);
  const ShaderReflection *active = pipe.GetShaderReflection(m_Shader->stage);
  if(active && active->resourceId == m_Shader->resourceId && m_Shader->stage != ShaderStage::Compute)
    for(auto stage : {ShaderStage::Vertex, ShaderStage::Hull, ShaderStage::Domain,
                      ShaderStage::Geometry, ShaderStage::Pixel})
      if(stage != m_Shader->stage && pipe.GetShaderReflection(stage))
        add(stage);
  m_Stage->setEnabled(m_Stage->count() > 1);
}

void ShaderPerformance::analyze(bool refresh, const QString &candidate)
{
  if(m_Closing || !m_Bound || !m_Ctx.IsCaptureLoaded() || !m_Run->isEnabled())
    return;
  m_AnalyzeTimer->stop();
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
  QByteArray bytes = QByteArray::fromRawData(
      reinterpret_cast<const char *>(m_Shader->rawBytes.data()), int(m_Shader->rawBytes.size()));
  if(!candidate.isEmpty())
  {
    m_Delta->setRowCount(0);
    m_Comparison->setText(tr("Analyzing shader…"));
    QFile f(candidate);
    if(!f.open(QIODevice::ReadOnly) || f.size() <= 0 || f.size() > 16 * 1024 * 1024 ||
       (bytes = f.read(16 * 1024 * 1024)).size() != f.size())
    {
      m_Comparison->setText(tr("Use a readable, non-empty shader file up to 16 MiB."));
      return;
    }
  }
  const QString digest =
      QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
  QJsonObject request;
  request[QLatin1String("stage")] = stage;
  request[QLatin1String("entry")] = QString(m_Shader->entryPoint);
  request[QLatin1String("detail")] = candidate.isEmpty();
  request[QLatin1String("encoding")] = glsl ? QLatin1String("GLSL") : QLatin1String("SPIRV");
  request[QLatin1String("api")] = vulkan ? QLatin1String("Vulkan") : QLatin1String("OpenGL");
  if(vulkan && candidate.isEmpty())
  {
    QJsonArray embedded;
    for(const ShaderSourceFile &file : m_Shader->debugInfo.files)
      if(!file.contents.empty() && !file.filename.empty())
        embedded.append(QJsonObject{{QStringLiteral("file"), QString(file.filename)},
                                    {QStringLiteral("text"), QString(file.contents)}});
    if(!embedded.isEmpty())
      request[QStringLiteral("embedded")] = embedded;
  }
  if(!m_MaliTarget.isEmpty())
    request[QLatin1String("maliCore")] = m_MaliTarget;
  if(vulkan && !m_AMDTarget.isEmpty())
    request[QLatin1String("amdAsic")] = m_AMDTarget;

  // Only immutable shader analysis is cached. Never replace source margins with a revision.
  // The detailed result includes a variable-length instruction listing. Use serialized
  // bytes as an estimate rather than retaining a fixed number of potentially large shaders.
  static QCache<QByteArray, QJsonObject> cache(32 * 1024 * 1024);
  // Embedded sources also affect the function ranges. Include them in the key but do not
  // retain another copy of source text in the cache index.
  QByteArray cacheKey =
      digest.toLatin1() +
      QCryptographicHash::hash(QJsonDocument(request).toJson(QJsonDocument::Compact),
                               QCryptographicHash::Sha256);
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
  for(auto b : {m_Pin, m_UsePin, m_Open})
    b->setEnabled(false);
  m_Mali->setEnabled(false);
  m_AMD->setEnabled(false);
  m_Status->setText(tr("Analyzing shader…"));
  // Keep the scratch files alive until the worker exits, even if its shader tab closes.
  QProcess *process = new QProcess(QCoreApplication::instance());
  m_Worker = process;
  process->setStandardInputFile(QProcess::nullDevice());
  process->setWorkingDirectory(app.absolutePath());
  QTimer::singleShot(150000, process, [process]() {
    if(process->state() != QProcess::NotRunning)
      process->kill();
  });
  QPointer<ShaderPerformance> self(this);
  const quint64 generation = m_Generation;
  connect(process, &QProcess::errorOccurred, process,
          [process, self, candidate, generation](QProcess::ProcessError error) {
            if(error == QProcess::FailedToStart)
            {
              if(self && self->m_Generation == generation && self->m_Worker == process)
              {
                self->m_Worker.clear();
                self->m_Status->setText(process->errorString());
                if(!candidate.isEmpty())
                  self->m_Comparison->setText(process->errorString());
                for(auto b : {self->m_Pin, self->m_UsePin, self->m_Open})
                  b->setEnabled(self->m_Total >= 0);
                self->m_Mali->setEnabled(self->m_Mali->count() > 0);
                self->m_AMD->setEnabled(self->m_AMD->count() > 0);
                self->m_Run->setEnabled(true);
              }
              process->deleteLater();
            }
          });
  connect(
      process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
      process,
      [self, process, temp, digest, cacheKey, vulkan, candidate, generation](
          int code, QProcess::ExitStatus status) {
        process->deleteLater();
        if(!self || self->m_Closing || self->m_Generation != generation || self->m_Worker != process)
          return;
        self->m_Worker.clear();
        for(auto b : {self->m_Pin, self->m_UsePin, self->m_Open})
          b->setEnabled(self->m_Total >= 0);
        self->m_Run->setEnabled(true);
        self->m_Mali->setEnabled(self->m_Mali->count() > 0);
        self->m_AMD->setEnabled(self->m_AMD->count() > 0);
        QFile file(temp->filePath(QLatin1String("result.json")));
        QJsonObject result;
        if(file.open(QIODevice::ReadOnly))
          result = QJsonDocument::fromJson(file.readAll()).object();
        if(code || status != QProcess::NormalExit ||
           result.value(QLatin1String("sha256")).toString() != digest)
        {
          self->m_Status->setText(
              tr("Shader analysis failed. Retry or check the compiler settings."));
          if(!candidate.isEmpty())
            self->m_Comparison->setText(self->m_Status->text());
          self->m_Status->setToolTip(result.value(QLatin1String("error")).toString());
          return;
        }
        const auto succeeded = [&result](const char *tool) {
          return result.value(QLatin1String(tool)).toObject().value(QLatin1String("status")).toString() ==
                 QLatin1String("ok");
        };
        if(candidate.isEmpty() && file.size() > 0 && file.size() <= cache.maxCost() &&
           succeeded("mali") && (!vulkan || succeeded("rga")) &&
           result.value(QLatin1String("ops")).toObject().contains(QLatin1String("moduleOps")))
          cache.insert(cacheKey, new QJsonObject(result), int(file.size()));
        if(candidate.isEmpty())
          self->display(result);
        else
        {
          self->m_Status->setText(tr("Static analysis · %1").arg(self->m_Mali->currentText()));
          self->compare(
              self->m_Result, result,
              self->m_Title->text() + QStringLiteral(" → ") + QFileInfo(candidate).fileName());
        }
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
  item->setExpanded(false);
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
  m_ByLine.clear();
  m_Spans.clear();
  m_LineMax = 0;
  m_Total = ops.value(QStringLiteral("functionOps")).toInt(-1);
  int mapped = 0;
  for(const QJsonValue &v : ops.value(QStringLiteral("instructionLines")).toArray())
  {
    auto item = v.toObject();
    m_LineMax = qMax(m_LineMax, item.value(QStringLiteral("count")).toInt());
    auto *ed = sourceEditor(item.value(QStringLiteral("file")).toString());
    const int line = item.value(QStringLiteral("line")).toInt();
    if(!ed || line < 1 || line > ed->lineCount())
      continue;
    auto &dst = m_ByLine[ed][line];
    if(dst.isEmpty())
      dst = item;
    else
    {
      auto a = dst.value(QStringLiteral("categories")).toObject();
      const auto b = item.value(QStringLiteral("categories")).toObject();
      for(auto it = b.begin(); it != b.end(); ++it)
        a[it.key()] = a.value(it.key()).toInt() + it.value().toInt();
      dst[QStringLiteral("categories")] = a;
      dst[QStringLiteral("count")] =
          dst.value(QStringLiteral("count")).toInt() + item.value(QStringLiteral("count")).toInt();
    }
    mapped += item.value(QStringLiteral("count")).toInt();
  }
  for(const QJsonValue &v : m_Result.value(QStringLiteral("spans")).toArray())
  {
    const QJsonObject span = v.toObject();
    ScintillaEdit *editor = sourceEditor(span.value(QStringLiteral("file")).toString());
    const int first = span.value(QStringLiteral("line")).toInt();
    const int last = span.value(QStringLiteral("last")).toInt();
    if(!editor || !m_ByLine.contains(editor) || first < 1 || last < first ||
       last > editor->lineCount() || span.value(QStringLiteral("count")).toInt() <= 0)
      continue;
    m_Spans[editor].insert(first, span);
  }
  m_Mode->setEnabled(mapped > 0);
  m_Mode->setToolTip(
      tr("Bold rows show function totals. Shift-click a total to inspect only the declaration. "
         "Other rows and multi-line selections count mapped lines once. Shares use all function "
         "bodies."));
  m_Scope->setText(
      mapped ? tr("Source mapping: %1 / %2 instructions. Percentages use all function bodies.")
                   .arg(mapped)
                   .arg(m_Total)
             : tr("No matching source lines. Use the compiled function list if available."));
  if(!mapped && !ops.value(QStringLiteral("instructionFunctions")).toArray().isEmpty())
    m_Group->setCurrentIndex(1);
  refreshMargins();
  showRanking();
}

void ShaderPerformance::refreshMargins()
{
  m_Popup->hide();
  const int mode = m_Mode->currentIndex();
  for(auto edit : m_Editors)
  {
    if(!edit)
      continue;
    edit->marginTextClearAll();
    edit->setMarginWidthN(3, 0);
    const auto it = m_ByLine.constFind(edit.data());
    if(mode == 3 || it == m_ByLine.constEnd() || m_Total <= 0)
      continue;
    edit->setMarginTypeN(3, SC_MARGIN_RTEXT);
    edit->setMarginMaskN(3, 0);
    edit->setMarginSensitiveN(3, true);
    const QColor bg = edit->palette().color(QPalette::Base),
                 fg = edit->palette().color(QPalette::Text);
    // Mirror the source explorer's heat scale within Scintilla's one-byte style budget.
    const int shades = 32;
    const int firstStyle = 192;
    for(int k = 0; k < shades * 2; k++)
    {
      const double weight = double(k % shades) / (shades - 1);
      const QColor tint = QColor::fromHsv(int(145 * (1.0 - weight)), 190, 205, int(32 + 78 * weight));
      const auto blend = [&](int a, int b) { return qRound(a + (b - a) * tint.alphaF()); };
      const QColor heat(blend(bg.red(), tint.red()), blend(bg.green(), tint.green()),
                        blend(bg.blue(), tint.blue()));
      const int style = firstStyle + k;
      edit->styleSetBack(style, heat.red() | (heat.green() << 8) | (heat.blue() << 16));
      edit->styleSetFore(style, fg.red() | (fg.green() << 8) | (fg.blue() << 16));
      edit->styleSetFont(style, Formatter::FixedFont().family().toUtf8().constData());
      edit->styleSetSize(style, Formatter::FixedFont().pointSize());
      edit->styleSetBold(style, k >= shades);
    }
    edit->setMarginWidthN(3, edit->textWidth(firstStyle + shades,
                                             marginText(m_Total, m_Total, mode).toUtf8().constData()) +
                                 10);
    const auto paint = [&](int line, const QJsonObject &row, bool group) {
      const int n = row.value(QStringLiteral("count")).toInt();
      if(n <= 0)
        return;
      const double weight =
          group ? qMin(1.0, 4.0 * n / m_Total) : qMin(1.0, double(n) / qMax(1, m_LineMax));
      const int style = firstStyle + (group ? shades : 0) + qRound((shades - 1) * weight);
      edit->marginSetText(line - 1, marginText(n, m_Total, mode).toUtf8().constData());
      edit->marginSetStyle(line - 1, style);
    };
    const QMap<int, QJsonObject> spans = m_Spans.value(edit.data());
    for(auto line = it->cbegin(); line != it->cend(); ++line)
      if(!spans.contains(line.key()))
        paint(line.key(), line.value(), false);
    for(auto span = spans.cbegin(); span != spans.cend(); ++span)
      paint(span.key(), span.value(), true);
  }
}

bool ShaderPerformance::eventFilter(QObject *watched, QEvent *event)
{
  if(m_Closing)
    return QFrame::eventFilter(watched, event);
  if(m_Popup->isVisible())
  {
    if(event->type() == QEvent::Leave || event->type() == QEvent::Hide ||
       event->type() == QEvent::Wheel || event->type() == QEvent::MouseButtonPress ||
       event->type() == QEvent::WindowDeactivate || event->type() == QEvent::Resize ||
       (event->type() == QEvent::MouseMove &&
        !m_HoverArea.contains(static_cast<QMouseEvent *>(event)->pos())))
      m_Popup->hide();
  }
  if((event->type() == QEvent::DragEnter || event->type() == QEvent::Drop) &&
     watched == m_Tabs->widget(2) && m_Bound && !m_Closing)
  {
    auto drop = static_cast<QDropEvent *>(event);
    const auto files = drop->mimeData()->urls();
    if(files.size() != 1 || !files[0].isLocalFile())
      return false;
    const QString file = files[0].toLocalFile();
    const auto suffix = QFileInfo(file).suffix().toLower();
    const bool glsl = m_Shader->encoding == ShaderEncoding::GLSL;
    const bool unity = ShaderSourceExplorer::isUnitySource(file);
    if(!unity && (!m_Open->isEnabled() ||
                  (glsl ? (suffix != stageKey(m_Shader->stage) && suffix != QStringLiteral("glsl"))
                        : suffix != QStringLiteral("spv"))))
      return false;
    drop->setDropAction(Qt::CopyAction);
    drop->accept();
    if(event->type() == QEvent::Drop)
    {
      if(unity)
        emit unityCompareRequested(file);
      else
        analyze(true, file);
    }
    return true;
  }
  if(event->type() == QEvent::ToolTip)
  {
    auto e = static_cast<QHelpEvent *>(event);
    for(auto edit : m_Editors)
    {
      if(!edit || edit->viewport() != watched || !m_ByLine.contains(edit.data()))
        continue;
      int left = 0;
      for(int i = 0; i < 3; i++)
        left += int(edit->marginWidthN(i));
      if(e->x() < left || e->x() >= left + edit->marginWidthN(3))
        break;
      const int width = int(edit->marginWidthN(3));
      const sptr_t pos = edit->positionFromPoint(left + width + edit->marginLeft() + 3, e->y());
      const int line = int(edit->lineFromPosition(pos));
      const int y = int(edit->pointYFromPosition(edit->positionFromLine(line)));
      m_HoverArea = QRect(left, y, width, int(edit->textHeight(line)));
      const bool declarationOnly = QApplication::keyboardModifiers().testFlag(Qt::ShiftModifier);
      QJsonObject v;
      if(!declarationOnly)
        v = m_Spans.value(edit.data()).value(line + 1);
      if(v.isEmpty())
        v = m_ByLine.value(edit.data()).value(line + 1);
      if(v.isEmpty() || !m_HoverArea.contains(e->pos()))
      {
        m_Popup->hide();
        return true;
      }
      m_Popup->showAt(e->globalPos(), sourceTitle(edit.data(), line + 1, declarationOnly),
                      v.value(QStringLiteral("count")).toInt(), m_Total,
                      v.value(QStringLiteral("categories")).toObject());
      return true;
    }
  }
  return QFrame::eventFilter(watched, event);
}

QString ShaderPerformance::sourceTitle(ScintillaEdit *editor, int line, bool declarationOnly) const
{
  const QMap<int, QJsonObject> spans = m_Spans.value(editor);
  auto span = spans.upperBound(line);
  if(span != spans.cbegin())
  {
    --span;
    const int last = span->value(QStringLiteral("last")).toInt();
    const QString name = span->value(QStringLiteral("name")).toString();
    if(!declarationOnly && line == span.key())
      return tr("Function %1 · lines %2–%3").arg(name).arg(line).arg(last);
    if(line <= last)
      return tr("Line %1 · %2").arg(line).arg(name);
  }
  return tr("Line %1").arg(line);
}

void ShaderPerformance::selectSource(ScintillaEdit *ed, bool declarationOnly)
{
  const auto a = ed->selectionStart(), b = ed->selectionEnd();
  const int first = int(ed->lineFromPosition(a)) + 1;
  const int last = int(ed->lineFromPosition(b > a ? b - 1 : b)) + 1;
  if(m_LastEditor == ed && first == m_FirstLine && last == m_LastLine)
    return;
  m_LastEditor = ed;
  m_FirstLine = first;
  m_LastLine = last;
  // A multi-line selection must never add a function total on top of its individual rows.
  const QJsonObject span = first == last ? m_Spans.value(ed).value(first) : QJsonObject();
  const QJsonObject sum =
      !span.isEmpty() && !declarationOnly ? span : rangeStats(m_ByLine.value(ed), first, last);
  const int n = sum.value(QStringLiteral("count")).toInt();
  QString text;
  if(!span.isEmpty() && declarationOnly)
    text =
        n > 0
            ? tr("Declaration line %1 · %2 instructions · %3").arg(first).arg(n).arg(shareText(n, m_Total))
            : tr("No instructions mapped to declaration line %1.").arg(first);
  else if(n <= 0)
    text = tr("No instructions mapped to these lines.");
  else if(first == last)
    text = tr("%1 · %2 instructions · %3")
               .arg(sourceTitle(ed, first, false))
               .arg(n)
               .arg(shareText(n, m_Total));
  else
    text =
        tr("Lines %1–%2 · %3 instructions · %4").arg(first).arg(last).arg(n).arg(shareText(n, m_Total));
  if(n > 0)
    text += QLatin1Char('\n') + mixText(sum.value(QStringLiteral("categories")).toObject());
  m_Focus->setToolTip(text);
  m_Focus->setText(text);
}

void ShaderPerformance::showRanking()
{
  const bool funcs = m_Group->currentIndex() == 1;
  const bool blocks = m_Group->currentIndex() == 2;
  const QJsonObject ops = m_Result.value(QStringLiteral("ops")).toObject();
  const QJsonArray functions = ops.value(QStringLiteral("instructionFunctions")).toArray();
  const QJsonArray list = funcs ? functions
                                : ops.value(blocks ? QStringLiteral("instructionBlocks")
                                                   : QStringLiteral("instructionLines"))
                                      .toArray();
  m_Ranking->setSortingEnabled(false);
  m_Ranking->setRowCount(list.size());
  m_Ranking->setHorizontalHeaderLabels({funcs    ? tr("Function")
                                        : blocks ? tr("Basic block")
                                                 : tr("Single line"),
                                        tr("Count"), tr("Share %")});
  for(int i = 0; i < list.size(); ++i)
  {
    auto obj = list.at(i).toObject();
    const QString file = obj.value(QStringLiteral("file")).toString();
    const int n = obj.value(QStringLiteral("count")).toInt(),
              line = obj.value(QStringLiteral("line")).toInt();
    QString name = obj.value(QStringLiteral("name")).toString();
    if(blocks)
    {
      const int function = obj.value(QStringLiteral("function")).toInt(-1);
      if(function >= 0 && function < functions.size())
        name += QStringLiteral(" · ") +
                functions.at(function).toObject().value(QStringLiteral("name")).toString();
    }
    else if(!funcs)
    {
      name = m_Editors.size() == 1
                 ? tr("Line %1").arg(line)
                 : QFileInfo(file).fileName() + QStringLiteral(" · ") + QString::number(line);
    }
    auto item = new QTableWidgetItem(name);
    item->setData(Qt::UserRole, obj);
    item->setToolTip((name + QLatin1Char('\n') + file + QLatin1Char('\n') +
                      mixText(obj.value(QStringLiteral("categories")).toObject()))
                         .toHtmlEscaped());
    m_Ranking->setItem(i, 0, item);
    m_Ranking->setItem(i, 1, new NumericTableWidgetItem(QString::number(n), n));
    m_Ranking->setItem(
        i, 2,
        new NumericTableWidgetItem(shareText(n, m_Total), m_Total > 0 ? 100.0 * n / m_Total : -1.0));
  }
  m_Ranking->setWordWrap(false);
  m_Ranking->setColumnWidth(1, 66);
  m_Ranking->setColumnWidth(2, 84);
  m_Ranking->setSortingEnabled(true);
  m_Ranking->sortItems(1, Qt::DescendingOrder);
}

void ShaderPerformance::showHotspot(int row, bool jump)
{
  if(row < 0 || row >= m_Ranking->rowCount())
    return;
  auto item = m_Ranking->item(row, 0);
  const auto obj = item->data(Qt::UserRole).toJsonObject();
  const int n = obj.value(QStringLiteral("count")).toInt(),
            line = obj.value(QStringLiteral("line")).toInt();
  const QString file = obj.value(QStringLiteral("file")).toString();
  auto ed = sourceEditor(file);
  QString text = tr("%1 · %2 instructions · %3").arg(item->text()).arg(n).arg(shareText(n, m_Total)) +
                 QLatin1Char('\n') + mixText(obj.value(QStringLiteral("categories")).toObject());
  if(m_Group->currentIndex() == 0 && ed && m_Spans.value(ed).contains(line))
    text =
        tr("Declaration line %1 · %2 instructions · %3").arg(line).arg(n).arg(shareText(n, m_Total)) +
        QLatin1Char('\n') + mixText(obj.value(QStringLiteral("categories")).toObject());
  if(jump)
  {
    if(ed && line > 0 && line <= ed->lineCount())
      emit sourceLineSelected(static_cast<QObject *>(ed)->property("filename").toString(), line);
    else
      text = tr("Source not available for this entry.") + QLatin1Char('\n') + text;
  }
  m_Focus->setText(text);
  m_Focus->setToolTip(text);
}

QJsonObject ShaderPerformance::shaderMetadata(const ShaderReflection &shader) const
{
  QJsonObject result;
  result[QStringLiteral("entry")] = QString(shader.entryPoint);
  result[QStringLiteral("capturePass")] = QString();
  result[QStringLiteral("captureKeywords")] = QString();
  result[QStringLiteral("captureStage")] = stageKey(shader.stage);
  QString platform;
  if(m_Ctx.APIProps().pipelineType == GraphicsAPI::Vulkan)
    platform = QStringLiteral("Vulkan");
  else if(shader.encoding == ShaderEncoding::GLSL)
  {
    // Desktop GL and GLES share the same pipeline enum. Require an ES version directive.
    const QString prefix =
        QString::fromUtf8(reinterpret_cast<const char *>(shader.rawBytes.data()),
                          int(qMin(size_t(8192), shader.rawBytes.size())));
    static const QRegularExpression es3(QStringLiteral(
        "\\A(?:\\s|//[^\\n]*\\n|/\\*[\\s\\S]*?\\*/)*#\\s*version\\s+3[0-9]{2}\\s+es\\b"));
    if(es3.match(prefix).hasMatch())
      platform = QStringLiteral("GLES3");
  }
  result[QStringLiteral("capturePlatform")] = platform;

  // The viewer can outlive the current event. Only take explicit metadata from this
  // shader's own resource label, never from the selected draw or an inferred keyword list.
  const ResourceDescription *resource = m_Ctx.GetResource(shader.resourceId);
  QString label = resource ? ShaderFilterName(m_Ctx, *resource) : QString();
  static const QRegularExpression tags(
      QStringLiteral("[\\s,;|]+(Pass(?:Name)?|Keywords|Stage|LOD)\\s*[:=]\\s*"),
      QRegularExpression::CaseInsensitiveOption);
  auto matches = tags.globalMatch(label);
  int firstTag = -1;
  QMap<QString, QStringList> values;
  while(matches.hasNext())
  {
    const QRegularExpressionMatch tag = matches.next();
    if(firstTag < 0)
      firstTag = tag.capturedStart();
    const int end = matches.hasNext() ? matches.peekNext().capturedStart() : label.size();
    QString value = label.mid(tag.capturedEnd(), end - tag.capturedEnd()).trimmed();
    if(value.size() >= 2 && value.startsWith(QLatin1Char('"')) && value.endsWith(QLatin1Char('"')))
      value = value.mid(1, value.size() - 2).trimmed();
    const QString key = tag.captured(1).toLower();
    if(key == QLatin1String("pass") || key == QLatin1String("passname"))
      values[QStringLiteral("capturePass")].append(value);
    else if(key == QLatin1String("lod"))
      values[QStringLiteral("captureLOD")].append(value);
    else if(key == QLatin1String("keywords"))
      values[QStringLiteral("captureKeywords")].append(
          value.replace(QLatin1Char(','), QLatin1Char(' ')).simplified());
  }
  const QStringList levels = values.take(QStringLiteral("captureLOD"));
  if(levels.size() == 1 && levels.first().toInt() > 0)
    result[QStringLiteral("captureLOD")] = levels.first().toInt();
  const QRegularExpression identifiers(
      QStringLiteral("^[A-Za-z_][A-Za-z_0-9]*(?: [A-Za-z_][A-Za-z_0-9]*)*$"));
  for(auto it = values.cbegin(); it != values.cend(); ++it)
    if(it->size() == 1 && identifiers.match(it->first()).hasMatch())
      result[it.key()] = it->first();
  if(firstTag >= 0)
    label.truncate(firstTag);
  result[QStringLiteral("captureShader")] = ShortShaderName(label);
  result[QStringLiteral("captureShaderPath")] = label;

  return result;
}

void ShaderPerformance::bindReportPair(uint32_t eventId, ShaderStage stage)
{
  // A pinned viewer can outlive its pipeline publication. Snapshot only the companion input
  // while both stages are bound. Do not run another analysis on every Event Browser click.
  if(m_DrawWorker)
    drawCompare(false);
  m_PeerInput = {};
  if(!eventId || !m_Ctx.IsCaptureLoaded() || eventId != m_Ctx.CurEvent() ||
     (stage != ShaderStage::Vertex && stage != ShaderStage::Pixel))
    return;
  const ShaderStage other = stage == ShaderStage::Pixel ? ShaderStage::Vertex : ShaderStage::Pixel;
  const ShaderReflection *peer = m_Ctx.CurPipelineState().GetShaderReflection(other);
  if(!peer || peer->stage != other || peer->rawBytes.empty() ||
     peer->rawBytes.size() > 16 * 1024 * 1024 ||
     (peer->encoding != ShaderEncoding::GLSL && peer->encoding != ShaderEncoding::SPIRV))
    return;

  m_PeerInput = shaderMetadata(*peer);
  m_PeerInput[QStringLiteral("captureEID")] = int(eventId);
  const bool glsl = peer->encoding == ShaderEncoding::GLSL;
  m_PeerInput[QStringLiteral("encoding")] = glsl ? QStringLiteral("GLSL") : QStringLiteral("SPIRV");
  const QByteArray bytes = QByteArray::fromRawData(
      reinterpret_cast<const char *>(peer->rawBytes.data()), int(peer->rawBytes.size()));
  m_PeerInput[QStringLiteral("bytes")] = QString::fromLatin1(bytes.toBase64());
  if(!glsl)
  {
    QJsonArray embedded;
    for(const auto &f : peer->debugInfo.files)
      if(!f.filename.empty() && !f.contents.empty())
        embedded.append(QJsonObject{{QStringLiteral("file"), QString(f.filename)},
                                    {QStringLiteral("text"), QString(f.contents)}});
    if(!embedded.isEmpty())
      m_PeerInput[QStringLiteral("embedded")] = embedded;
  }
}

QJsonObject ShaderPerformance::explorerData() const
{
  if(m_Closing || !m_Bound || !m_Ctx.IsCaptureLoaded())
    return QJsonObject();
  QJsonObject result = m_Result;
  if(!m_MaliTarget.isEmpty())
    result[QStringLiteral("maliCore")] = m_MaliTarget;
  const auto identity = shaderMetadata(*m_Shader);
  for(auto it = identity.constBegin(); it != identity.constEnd(); ++it)
    result[it.key()] = it.value();
  if(!m_PeerInput.isEmpty())
    result[QStringLiteral("peerInput")] = m_PeerInput;

  if(m_Shader->encoding != ShaderEncoding::SPIRV || m_Shader->debugInfo.files.empty() ||
     m_Result.contains(QStringLiteral("sources")))
    return result;

  // Use captured text only. OpLine filenames are identifiers and may refer to another
  // machine. Resolve aliases exactly as the editor margins do, without reading those paths.
  QMap<ScintillaEdit *, QStringList> paths;
  QSet<QString> seen;
  const QJsonArray lines =
      m_Result.value(QStringLiteral("ops")).toObject().value(QStringLiteral("instructionLines")).toArray();
  for(const QJsonValue &v : lines)
  {
    const QString file = v.toObject().value(QStringLiteral("file")).toString();
    if(file.isEmpty() || seen.contains(file))
      continue;
    seen.insert(file);
    if(ScintillaEdit *editor = sourceEditor(file))
      paths[editor].push_back(file);
  }

  QJsonArray sources;
  for(int i = 0; i < m_Shader->debugInfo.files.count(); ++i)
  {
    const ShaderSourceFile &source = m_Shader->debugInfo.files[i];
    if(source.contents.empty())
      continue;
    QStringList names = paths.value(m_Editors.value(i).data());
    if(names.isEmpty() && !source.filename.empty())
      names.push_back(source.filename);
    const QString text = source.contents;
    for(const QString &file : names)
      sources.append(QJsonObject{{QStringLiteral("file"), file}, {QStringLiteral("text"), text}});
  }
  if(!sources.isEmpty())
    result.insert(QStringLiteral("sources"), sources);
  return result;
}

void ShaderPerformance::refreshSummary(const QJsonObject &ops, const QJsonObject &mali)
{
  const auto cats = ops.value(QStringLiteral("instructionCategories")).toObject();
  const QJsonValue counts[] = {ops.value(QStringLiteral("functionOps")),
                               cats.value(QStringLiteral("memorySample")),
                               cats.value(QStringLiteral("controlFlow"))};
  for(int i = 0; i < 3; ++i)
    m_Totals[i]->setText(m_Totals[i]->toolTip() + QLatin1Char('\n') + number(counts[i]));
  const auto variant = firstVariant(mali);
  const auto props = variant.value(QStringLiteral("properties")).toObject();
  m_Pipelines->setVisible(!variant.isEmpty());
  m_Registers->setVisible(!variant.isEmpty());
  if(variant.isEmpty())
  {
    m_Hint->setText(tr("No Mali estimate. Check Details for compiler diagnostics."));
    return;
  }
  const auto totals = variant.value(QStringLiteral("pipelines"))
                          .toObject()
                          .value(QStringLiteral("total_cycles"))
                          .toObject();
  auto costs = totals.value(QStringLiteral("byPipeline")).toObject();
  const auto bounds = totals.value(QStringLiteral("boundPipelines")).toArray();
  if(!costs.contains(QStringLiteral("arith_total")))
    costs.insert(QStringLiteral("arith_total"), costs.value(QStringLiteral("arithmetic")));
  const QStringList keys = {QStringLiteral("arith_total"), QStringLiteral("load_store"),
                            QStringLiteral("texture"), QStringLiteral("varying")};
  const QStringList names = {tr("Arithmetic (A)"), tr("Load / store (LS)"),
                             tr("Texture sampling (T)"), tr("Interpolation (V)")};
  QStringList bottlenecks;
  double highest = 0;
  for(auto key : keys)
    highest = qMax(highest, costs.value(key).toDouble());
  for(int i = 0; i < keys.size(); ++i)
  {
    const auto v = costs.value(keys[i]);
    bool bound =
        bounds.contains(keys[i]) || (i == 0 && bounds.contains(QStringLiteral("arithmetic")));
    if(bound && v.isDouble())
      bottlenecks << names[i];
    auto bar = new QTableWidgetItem();
    bar->setData(Qt::UserRole, highest > 0 ? v.toDouble() / highest : 0.0);
    bar->setData(Qt::UserRole + 1, bound);
    m_Pipelines->setItem(i, 0, new QTableWidgetItem(names[i]));
    m_Pipelines->setItem(i, 1, bar);
    auto value = new QTableWidgetItem(number(v));
    value->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    if(bound)
    {
      value->setBackground(QColor(160, 75, 12));
      value->setForeground(Qt::white);
    }
    m_Pipelines->setItem(i, 2, value);
  }
  m_Pipelines->setAlternatingRowColors(false);
  m_Pipelines->resizeColumnToContents(0);
  m_Pipelines->resizeColumnToContents(2);
  const int spill = props.value(QStringLiteral("stack_spill_bytes")).toInt(-1);
  QString hint = tr("%1 · %2 · Estimated cycles")
                     .arg(m_Mali->currentText(), variant.value(QStringLiteral("name")).toString());
  if(!bottlenecks.empty())
    hint += QLatin1Char('\n') + tr("Bound by %1").arg(bottlenecks.join(QStringLiteral(" + ")));
  if(spill > 0)
    hint +=
        QLatin1Char('\n') + tr("Spill: %1 B. Check the lifetime of temporary variables.").arg(spill);
  m_Hint->setText(hint);
  m_Registers->setText(tr("Work registers %1 · Occupancy %2% · FP16 %3%")
                           .arg(number(props.value(QStringLiteral("work_registers_used"))),
                                number(props.value(QStringLiteral("thread_occupancy"))),
                                number(props.value(QStringLiteral("fp16_arithmetic")))));
}

namespace
{
QString drawBaselinePath()
{
  return ConfigFilePath(QStringLiteral("shader-draw-baseline.json"));
}

QJsonObject drawBaseline()
{
  QFile f(drawBaselinePath());
  if(!f.open(QIODevice::ReadOnly) || f.size() > 1024 * 1024)
    return {};
  auto obj = QJsonDocument::fromJson(f.readAll()).object();
  if(obj.value(QStringLiteral("schema")).toString() != QLatin1String("bread-draw/v1") ||
     obj.value(QStringLiteral("draw")).toObject().value(QStringLiteral("eid")).toInt() <= 0 ||
     obj.value(QStringLiteral("stages")).toArray().isEmpty())
    return {};
  return obj;
}
}

void ShaderPerformance::drawCompare(bool save)
{
  if(m_DrawWorker)
  {
    auto p = m_DrawWorker.data();
    m_DrawWorker.clear();
    p->kill();
    m_DrawA->setText(tr("Save draw A"));
    m_DrawB->setEnabled(true);
    m_Comparison->setText(tr("Cancelled."));
    return;
  }
  const auto before = save ? QJsonObject() : drawBaseline();
  if(!save && before.isEmpty())
  {
    m_Comparison->setText(
        tr("Save draw A first. Open the other RDC or select a second draw, then compare B."));
    return;
  }
  if(m_Worker || m_Result.isEmpty() || !m_ReportCapture || !m_Bound || m_Closing)
  {
    m_Comparison->setText(tr("Wait for shader analysis to finish."));
    return;
  }
  auto cap = m_ReportCapture();
  const int eid = cap.value(QStringLiteral("captureEID")).toInt();
  auto draw = ShaderDrawReport(m_Ctx, eid);
  if(draw.isEmpty() || !eid || !m_Ctx.IsCaptureLoaded())
  {
    m_Comparison->setText(tr("Select a draw with a bound shader in the Event Browser."));
    return;
  }
  auto active = cap.value(QStringLiteral("captureStage")).toString();
  if(active != QLatin1String("frag") && active != QLatin1String("vert") &&
     active != QLatin1String("comp"))
  {
    m_Comparison->setText(tr("Choose a vertex, fragment or compute shader first."));
    return;
  }
  draw[QStringLiteral("captureName")] = QFileInfo(QString(m_Ctx.GetCaptureFilename())).fileName();
  draw[QStringLiteral("replayVendor")] = ToQStr(m_Ctx.APIProps().vendor);
  auto host = m_Ctx.Replay().CurrentRemote();
  QString device = host.IsConnected() ? QString(host.Hostname()) : QStringLiteral("local");
  draw[QStringLiteral("replayDevice")] = QString::fromLatin1(
      QCryptographicHash::hash(device.toUtf8(), QCryptographicHash::Sha256).toHex());
  QJsonObject job;
  job[QStringLiteral("operation")] = QStringLiteral("rdcDrawSnapshot");
  job[QStringLiteral("draw")] = draw;
  auto peer = cap.value(QStringLiteral("peerInput")).toObject();
  peer.remove(QStringLiteral("embedded"));
  job[QStringLiteral("peerInput")] = peer;
  QJsonObject compact;
  for(auto k : {"captureShader", "captureStage", "capturePass", "captureLOD", "captureKeywords",
                "capturePlatform", "captureEID", "entry", "sha256", "mali", "maliCore"})
    compact[QLatin1String(k)] = cap.value(QLatin1String(k));
  // Pin the target actually analyzed even if a later target selection failed.
  compact[QStringLiteral("maliCore")] = m_Result.value(QStringLiteral("maliCore"));
  auto ops = cap.value(QStringLiteral("ops")).toObject();
  QJsonObject counts;
  for(auto k : {"functionOps", "moduleOps", "memoryBreakdown", "instructionCategories",
                "imageOps87to99", "source", "pressurePeak", "risk"})
    counts[QLatin1String(k)] = ops.value(QLatin1String(k));
  compact[QStringLiteral("ops")] = counts;
  job[QStringLiteral("capture")] = compact;
  auto temp = std::make_shared<QTemporaryDir>();
  auto file = temp->filePath(QStringLiteral("request.json"));
  if(!temp->isValid() || !writeFile(file, QJsonDocument(job).toJson(QJsonDocument::Compact)))
  {
    m_Comparison->setText(tr("Cannot write the temporary request."));
    return;
  }
  auto p = new QProcess(QCoreApplication::instance());
  m_DrawWorker = p;
  m_DrawA->setText(tr("Cancel"));
  m_DrawB->setEnabled(false);
  m_Delta->setRowCount(0);
  m_Comparison->setText(tr("Analyzing the shaders bound at EID %1…").arg(eid));
  p->setWorkingDirectory(QCoreApplication::applicationDirPath());
  p->setStandardInputFile(QProcess::nullDevice());
  QPointer<ShaderPerformance> self(this);
  auto finish = [self, p, temp, save, before, eid](bool ok) {
    p->deleteLater();
    if(!self || self->m_DrawWorker != p || self->m_Closing)
      return;
    self->m_DrawWorker.clear();
    self->m_DrawA->setText(tr("Save draw A"));
    self->m_DrawB->setEnabled(true);
    QFile result(temp->filePath(QStringLiteral("result.json")));
    QJsonObject current;
    if(ok && result.open(QIODevice::ReadOnly) && result.size() <= 1024 * 1024)
      current = QJsonDocument::fromJson(result.readAll()).object();
    if(current.value(QStringLiteral("schema")).toString() != QLatin1String("bread-draw/v1") ||
       current.value(QStringLiteral("draw")).toObject().value(QStringLiteral("eid")).toInt() != eid)
    {
      self->m_Comparison->setText(
          tr("Draw analysis failed. Check BreadFrames and the bound shader."));
      return;
    }
    if(save)
    {
      QSaveFile f(drawBaselinePath());
      auto data = QJsonDocument(current).toJson(QJsonDocument::Compact);
      if(!f.open(QIODevice::WriteOnly) || f.write(data) != data.size() || !f.commit())
      {
        self->m_Comparison->setText(
            tr("Could not save draw A. Check configuration folder permissions."));
        return;
      }
      self->m_Comparison->setText(
          tr("Saved A · EID %1. Select B in this or another RDC and click Compare draw B.").arg(eid));
      self->showDrawBaseline();
    }
    else
    {
      auto dialog = new UnityShaderCompare(self, {}, true);
      dialog->setAttribute(Qt::WA_DeleteOnClose);
      dialog->showDraws(before, current);
      self->m_Comparison->setText(tr("Compared draw B · EID %1.").arg(eid));
    }
  };
  connect(p, &QProcess::errorOccurred, p, [finish](QProcess::ProcessError e) {
    if(e == QProcess::FailedToStart)
      finish(false);
  });
  connect(p, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), p,
          [finish](int code, QProcess::ExitStatus s) { finish(!code && s == QProcess::NormalExit); });
  QTimer::singleShot(165000, p, [p]() {
    if(p->state() != QProcess::NotRunning)
      p->kill();
  });
  p->start(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("BreadFrames.exe")),
           {QStringLiteral("--shader-profile"), file});
}

void ShaderPerformance::showDrawBaseline()
{
  const auto saved = drawBaseline();
  auto draw = saved.value(QStringLiteral("draw")).toObject();
  if(draw.isEmpty())
  {
    m_DrawInfo->setText(tr("RDC · Save A, then select B in the same or another capture."));
    return;
  }
  const auto stages = saved.value(QStringLiteral("stages")).toArray();
  auto shader = stages.first().toObject().value(QStringLiteral("captureShader")).toString();
  auto text = tr("A · %1 · Frame %2 · EID %3 · %4")
                  .arg(draw.value(QStringLiteral("captureName")).toString())
                  .arg(draw.value(QStringLiteral("frameNumber")).toInt())
                  .arg(draw.value(QStringLiteral("eid")).toInt())
                  .arg(shader);
  m_DrawInfo->setText(text.left(124));
  m_DrawInfo->setToolTip(text.toHtmlEscaped());
}

void ShaderPerformance::comparePinned()
{
  if(baseline.result.isEmpty() || baseline.stage != stageKey(m_Shader->stage) ||
     baseline.entry != QString(m_Shader->entryPoint) ||
     baseline.source !=
         m_Result.value(QStringLiteral("ops")).toObject().value(QStringLiteral("source")).toString())
  {
    m_Delta->setRowCount(0);
    m_Comparison->setText(
        tr("Set a baseline with the same stage, entry point and input format first."));
    return;
  }
  compare(baseline.result, m_Result, baseline.title + QStringLiteral(" → ") + m_Title->text());
}

void ShaderPerformance::compare(const QJsonObject &before, const QJsonObject &after,
                                const QString &name)
{
  m_Delta->setRowCount(0);
  const auto a = before.value(QStringLiteral("ops")).toObject(),
             b = after.value(QStringLiteral("ops")).toObject();
  if(!a.contains(QStringLiteral("functionOps")) || !b.contains(QStringLiteral("functionOps")) ||
     a.value(QStringLiteral("source")) != b.value(QStringLiteral("source")))
  {
    m_Comparison->setText(
        tr("No comparable instruction counts. Check the shader format and compilation."));
    m_Comparison->setToolTip(b.value(QStringLiteral("unavailable")).toString());
    return;
  }
  m_Comparison->setText(name + QLatin1Char('\n') + tr("Static instructions · After minus before"));
  auto add = [&](QString label, double x, double y) {
    const int row = m_Delta->rowCount();
    m_Delta->insertRow(row);
    m_Delta->setItem(row, 0, new QTableWidgetItem(label));
    m_Delta->item(row, 0)->setToolTip(label);
    for(int col = 1; col < 4; ++col)
    {
      const double val = col == 1 ? x : col == 2 ? y : y - x;
      auto item = new QTableWidgetItem((col == 3 && val > 0 ? QStringLiteral("+") : QString()) +
                                       QString::number(val, 'g', 8));
      item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
      if(col == 3 && val != 0)
        item->setForeground(val < 0 ? QColor(30, 170, 115) : QColor(221, 116, 43));
      m_Delta->setItem(row, col, item);
    }
  };
  add(tr("Instructions"), a.value(QStringLiteral("functionOps")).toInt(),
      b.value(QStringLiteral("functionOps")).toInt());
  auto ac = a.value(QStringLiteral("instructionCategories")).toObject(),
       bc = b.value(QStringLiteral("instructionCategories")).toObject();
  for(auto it = bc.begin(); it != bc.end(); ++it)
    if(!ac.contains(it.key()))
      ac[it.key()] = 0;
  for(auto it = ac.begin(); it != ac.end(); ++it)
    if(it.value().toInt() || bc.value(it.key()).toInt())
      add(categoryLabel(it.key()), it.value().toInt(), bc.value(it.key()).toInt());
  const auto x = firstVariant(before.value(QStringLiteral("mali")).toObject()),
             y = firstVariant(after.value(QStringLiteral("mali")).toObject());
  if(!x.isEmpty() && !y.isEmpty() &&
     before.value(QStringLiteral("maliCore")) == after.value(QStringLiteral("maliCore")) &&
     x.value(QStringLiteral("name")) == y.value(QStringLiteral("name")))
  {
    auto cycles = [](QJsonObject v) {
      return v.value(QStringLiteral("pipelines"))
          .toObject()
          .value(QStringLiteral("total_cycles"))
          .toObject()
          .value(QStringLiteral("byPipeline"))
          .toObject();
    };
    const auto xc = cycles(x), yc = cycles(y);
    auto match = [&](QString title, const QJsonObject &l, const QJsonObject &r, QString key) {
      if(l.value(key).isDouble() && r.value(key).isDouble())
        add(title, l.value(key).toDouble(), r.value(key).toDouble());
    };
    match(tr("Spill (B)"), x.value(QStringLiteral("properties")).toObject(),
          y.value(QStringLiteral("properties")).toObject(), QStringLiteral("stack_spill_bytes"));
    match(tr("A cycles"), xc, yc, QStringLiteral("arith_total"));
    match(tr("A cycles"), xc, yc, QStringLiteral("arithmetic"));
    match(tr("LS cycles"), xc, yc, QStringLiteral("load_store"));
    match(tr("T cycles"), xc, yc, QStringLiteral("texture"));
    match(tr("V cycles"), xc, yc, QStringLiteral("varying"));
  }
  for(int i = 1; i < 4; i++)
    m_Delta->resizeColumnToContents(i);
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

void ShaderPerformance::display(const QJsonObject &result)
{
  const QJsonObject ops = result.value(QLatin1String("ops")).toObject();
  const QString core = result.value(QLatin1String("maliCore")).toString();
  const QString asic = result.value(QLatin1String("amdAsic")).toString();
  populate(m_Mali, result.value(QLatin1String("maliCores")).toArray(), core);
  populate(m_AMD, result.value(QLatin1String("amdAsics")).toArray(), asic);
  m_Result = result;
  m_DrawA->setEnabled(true);
  m_DrawB->setEnabled(!m_DrawWorker);
  m_Focus->setToolTip(QString());
  m_LastEditor.clear();
  m_Delta->setRowCount(0);
  m_Comparison->setText(
      tr("Drop a Unity source file to compare project versions, or GLSL / SPIR-V to compare with the capture."));
  m_Results->clear();
  m_Status->setText(tr("Static analysis · %1").arg(core));
  m_Status->setToolTip(
      tr("Pipeline cycles overlap. They cannot be added or converted to device milliseconds."));
  showSourceLines(ops);
  refreshSummary(ops, result.value(QStringLiteral("mali")).toObject());
  for(auto b : {m_Pin, m_UsePin, m_Open})
    b->setEnabled(m_Total >= 0);
  m_Focus->setText(m_ByLine.empty()
                       ? tr("No SPIR-V source line mapping is available.")
                       : tr("Hover over a count or select source lines to inspect them."));
  QTreeWidgetItem *counts =
      section(m_Shader->encoding == ShaderEncoding::GLSL ? tr("SPIR-V recompiled from GLSL")
                                                         : tr("Captured SPIR-V"));
  if(ops.contains(QLatin1String("moduleOps")))
  {
    metric(counts, tr("Module instructions"), number(ops.value(QLatin1String("moduleOps"))));
    metric(counts, tr("Function body"), number(ops.value(QLatin1String("functionOps"))));
    metric(counts, tr("Image ops 87–99"), number(ops.value(QLatin1String("imageOps87to99"))));

    showInstructionCategories(ops);
    auto mem = ops.value(QStringLiteral("memoryBreakdown")).toObject();
    if(!mem.isEmpty())
    {
      auto group = section(tr("Static memory operations"));
      metric(group, tr("Temporary loads / stores"), QStringLiteral("%1 / %2").arg(number(mem.value(QStringLiteral("temporaryLoad"))), number(mem.value(QStringLiteral("temporaryStore")))));
      metric(group, tr("Resource loads / stores"), QStringLiteral("%1 / %2").arg(number(mem.value(QStringLiteral("resourceLoad"))), number(mem.value(QStringLiteral("resourceStore")))));
      metric(group, tr("Other loads / stores"), QStringLiteral("%1 / %2").arg(number(mem.value(QStringLiteral("otherLoad"))), number(mem.value(QStringLiteral("otherStore")))));
    }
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
    emit analysisReady();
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
  emit analysisReady();
}
