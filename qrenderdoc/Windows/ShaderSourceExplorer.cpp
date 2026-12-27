#include "ShaderSourceExplorer.h"
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDragEnterEvent>
#include <QFileDialog>
#include <QGridLayout>
#include <QHeaderView>
#include <QHelpEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScrollBar>
#include <QSet>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStandardPaths>
#include <QStyle>
#include <QTemporaryDir>
#include <QTimer>
#include <QTabBar>
#include <QTreeWidgetItemIterator>
#include "ShaderHotspots.h"
#include <QToolButton>
#include <QToolTip>
#include <QTreeWidget>
#include <algorithm>
#include <memory>
#include "AI/AIAssistant.h"
#include "Code/CaptureContext.h"
#include "Code/QRDUtils.h"
#include "ShaderDrawReport.h"
#include "ShaderInstructionPopup.h"
#include "ShaderSourceDelegate.h"
#include "UnityShaderCompare.h"

namespace
{
using Row = QTreeWidgetItem;
enum Roles
{
  Stats = Qt::UserRole,
  Kind,
  Operation,
  Index,
  Last
};

QString field(const QJsonObject &obj, const char *name)
{
  return obj.value(QLatin1String(name)).toString();
}
int number(const QJsonObject &obj, const char *name)
{
  return obj.value(QLatin1String(name)).toInt();
}

QString settingsPath()
{
  return ConfigFilePath(QStringLiteral("shader-source.json"));
}

bool saveJson(const QString &path, const QJsonObject &obj)
{
  QSaveFile file(path);
  const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
  return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

QJsonObject loadJson(const QString &path, int limit)
{
  QFile file(path);
  if(!file.open(QIODevice::ReadOnly) || file.size() > limit)
    return {};
  return QJsonDocument::fromJson(file.readAll()).object();
}

QJsonObject reportMetrics(const QJsonObject &input);

// The same compact actions are used in both the dock and the standalone source window.
class ReportControls final : public QWidget
{
  Q_DECLARE_TR_FUNCTIONS(ReportControls)
  enum Action
  {
    Both,
    Markdown,
    Json,
    Copy,
    Analyze
  };

public:
  ReportControls(QWidget *parent, ICaptureContext &ctx, std::function<QJsonObject()> snapshot)
      : QWidget(parent), m_Context(ctx), m_Snapshot(std::move(snapshot))
  {
    auto row = new QHBoxLayout(this);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(4);
    auto menu = new QMenu(this);
    auto save = new QToolButton(this);
    save->setText(tr("Export"));
    save->setObjectName(QStringLiteral("taReportExport"));
    save->setToolTip(tr("Export both bound stages (VS + FS), offline metrics and the draw. "
                        "GPU time uses existing replay timings only."));
    save->setPopupMode(QToolButton::InstantPopup);
    save->setMenu(menu);
    auto action = [this, menu](const QString &title, const QString &name, Action mode) {
      auto a = menu->addAction(title);
      a->setObjectName(name);
      connect(a, &QAction::triggered, this, [this, mode]() { run(mode); });
    };
    action(tr("Export MD + JSON"), QStringLiteral("taReportBoth"), Both);
    action(tr("Export Markdown"), QStringLiteral("taReportMD"), Markdown);
    action(tr("Export JSON"), QStringLiteral("taReportJSON"), Json);
    row->addWidget(save);
    auto copy = new QPushButton(tr("Copy for AI"));
    copy->setObjectName(QStringLiteral("taReportCopy"));
    copy->setToolTip(
        tr("Copy the analysis prompt and a summary of hotspots without sending them."));
    connect(copy, &QPushButton::clicked, this, [this]() { run(Copy); });
    row->addWidget(copy);
    auto analyze = new QPushButton(tr("AI analysis"));
    analyze->setObjectName(QStringLiteral("taReportAI"));
    analyze->setToolTip(
        tr("Preview the summary before sending it to the configured Bread AI connection."));
    connect(analyze, &QPushButton::clicked, this, [this]() { run(Analyze); });
    row->addWidget(analyze);
    m_Stop = new QPushButton(tr("Cancel export"));
    m_Stop->setObjectName(QStringLiteral("taReportCancel"));
    row->addWidget(m_Stop);
    m_Stop->hide();
    connect(m_Stop, &QPushButton::clicked, this, [this]() { stop(); });
  }

  ~ReportControls() override { stop(); }

private:
  void busy(bool running)
  {
    for(int i = 0; i < layout()->count(); ++i)
    {
      auto w = layout()->itemAt(i)->widget();
      w->setVisible(w == m_Stop ? running : !running);
    }
  }

  void stop()
  {
    auto worker = m_Worker;
    m_Worker.clear();
    if(worker)
    {
      worker->kill();
      busy(false);
    }
  }

  void notice(const QString &message, const QString &folder = QString())
  {
    auto box = new QMessageBox(QMessageBox::Information, tr("Shader report"), message,
                               QMessageBox::Ok, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setObjectName(QStringLiteral("taReportNotice"));
    if(!folder.isEmpty())
    {
      auto open = box->addButton(tr("Open folder"), QMessageBox::ActionRole);
      connect(open, &QPushButton::clicked, box,
              [folder]() { QDesktopServices::openUrl(QUrl::fromLocalFile(folder)); });
    }
    box->open();
  }

  void preview(const QString &text)
  {
    auto dlg = new QDialog(this);
    dlg->setObjectName(QStringLiteral("taReportPreview"));
    dlg->setWindowTitle(tr("AI analysis · review before sending"));
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->resize(760, 580);
    auto v = new QVBoxLayout(dlg);
    auto label = new QLabel(
        tr("Send the summary below to the configured Bread AI model in a new conversation. "
           "The request asks for optimization priorities, risks and validation steps. "
           "No shader source or RDC file is attached."));
    label->setWordWrap(true);
    v->addWidget(label);
    auto edit = new QPlainTextEdit();
    edit->setPlainText(text);
    edit->setReadOnly(true);
    v->addWidget(edit, 1);
    auto buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    auto send = buttons->addButton(tr("Send to Bread AI"), QDialogButtonBox::AcceptRole);
    send->setObjectName(QStringLiteral("taReportSend"));
    send->setAutoDefault(false);
    buttons->button(QDialogButtonBox::Cancel)->setDefault(true);
    v->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, dlg, &QDialog::reject);
    connect(send, &QPushButton::clicked, dlg, [this, dlg, text]() {
      dlg->accept();
      auto &ctx = static_cast<CaptureContext &>(m_Context);
      ctx.ShowAIAssistant();
      ctx.GetAIAssistant()->AnalyzeShaderReport(text);
    });
    dlg->open();
  }

  void finish(Action mode, const QDir &dir, QString name)
  {
    if(mode == Copy || mode == Analyze)
    {
      QFile prompt(dir.filePath(QStringLiteral("prompt.txt")));
      if(!prompt.open(QIODevice::ReadOnly) || prompt.size() <= 0 || prompt.size() > 65536)
      {
        notice(tr("The shader summary is unavailable. Run the analysis again."));
        return;
      }
      const QString text = QString::fromUtf8(prompt.readAll());
      if(mode == Analyze)
        preview(text);
      else
      {
        QApplication::clipboard()->setText(text);
        QToolTip::showText(mapToGlobal(rect().bottomLeft()), tr("Shader summary copied."), this);
      }
      return;
    }
    QStringList files;
    if(mode != Json)
      files << QStringLiteral("report.md");
    if(mode != Markdown)
      files << QStringLiteral("results.json");
    const auto folder = SaveShaderReports(dir, name, files);
    if(!folder.isEmpty())
    {
      QStringList saved;
      for(const auto &file : files)
        saved << QDir(folder).dirName() + QLatin1Char('.') + QFileInfo(file).suffix();
      notice(
          tr("Saved %1 in %2").arg(saved.join(QStringLiteral(" + ")), QDir::toNativeSeparators(folder)),
          folder);
      return;
    }
    notice(tr("Could not save this report. Check folder permissions and available space."));
  }

  void run(Action mode)
  {
    if(m_Worker)
      return;
    auto job = m_Snapshot();
    if(job.isEmpty())
    {
      notice(tr("Wait for a successful shader analysis before exporting."));
      return;
    }
    const auto capture = job.value(QStringLiteral("capture")).toObject();
    const int eid = number(capture, "captureEID");
    if(eid > 0)
    {
      job[QStringLiteral("draw")] = ShaderDrawReport(m_Context, uint32_t(eid));
      // Only the private temporary worker receives shader input. The report and AI
      // preview are built from an allowlist of metrics after offline analysis.
      const auto other = capture.value(QStringLiteral("peerInput")).toObject();
      if(number(other, "captureEID") == eid)
        job[QStringLiteral("peerInput")] = other;
    }
    for(const auto &key : {QStringLiteral("capture"), QStringLiteral("project")})
      if(job.contains(key))
        job[key] = reportMetrics(job.value(key).toObject());
    const QString name = field(job, "shaderName");
    job[QStringLiteral("operation")] = QStringLiteral("shaderExport");
    // Match the installed application translator (system language can be overridden).
    job[QStringLiteral("language")] =
        tr("Export") == QLatin1String("Export") ? QStringLiteral("en") : QStringLiteral("zh");
    auto dir = std::make_shared<QTemporaryDir>();
    const QString file = dir->filePath(QStringLiteral("request.json"));
    if(!dir->isValid() || !saveJson(file, job))
    {
      notice(tr("Cannot write the temporary request."));
      return;
    }
    auto worker = new QProcess(QCoreApplication::instance());
    m_Worker = worker;
    busy(true);
    worker->setWorkingDirectory(QCoreApplication::applicationDirPath());
    worker->setStandardInputFile(QProcess::nullDevice());
    QPointer<ReportControls> self(this);
    QTimer::singleShot(160000, worker, [worker]() {
      if(worker->state() != QProcess::NotRunning)
        worker->kill();
    });
    connect(worker, &QProcess::errorOccurred, worker, [self, worker](QProcess::ProcessError error) {
      if(error != QProcess::FailedToStart)
        return;
      worker->deleteLater();
      if(self && self->m_Worker == worker)
      {
        self->m_Worker.clear();
        self->busy(false);
        self->notice(tr("Could not start BreadFrames.exe. Check the portable installation."));
      }
    });
    connect(
        worker, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), worker,
        [self, worker, dir, name, mode](int code, QProcess::ExitStatus state) {
          worker->deleteLater();
          if(!self || self->m_Worker != worker)
            return;
          self->m_Worker.clear();
          self->busy(false);
          const auto response = loadJson(dir->filePath(QStringLiteral("result.json")), 65536);
          if(code || state != QProcess::NormalExit || !response.value(QStringLiteral("ok")).toBool())
          {
            self->notice(
                tr("Report generation failed. Check BreadFrames and the shader export module."));
            return;
          }
          self->finish(mode, QDir(dir->path()), name);
        });
    worker->start(
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("BreadFrames.exe")),
        {QStringLiteral("--shader-profile"), file});
  }

  QPushButton *m_Stop;
  ICaptureContext &m_Context;
  std::function<QJsonObject()> m_Snapshot;
  QPointer<QProcess> m_Worker;
};

// Strip bulky shader sources, raw instructions, tool diagnostics and commands before serialization.
QJsonObject reportMetrics(const QJsonObject &input)
{
  QJsonObject result;
  for(const char *key : {"sha256",       "captureShader", "captureStage",    "capturePlatform",
                         "captureEID",   "capturePass",   "captureKeywords", "captureLOD",
                         "stage",        "entry",         "platform",        "passName",
                         "passIndex",    "lod",           "keywords",        "compiler",
                         "optimization", "spans",         "maliCore",        "amdAsic",
                         "target"})
    result[QLatin1String(key)] = input.value(QLatin1String(key));
  const auto ops = input.value(QStringLiteral("ops")).toObject();
  QJsonObject stats;
  for(const char *key : {"functionOps", "instructionCategories", "instructionLines",
                         "instructionFunctions", "moduleOps", "source", "imageOps87to99",
                         "memoryBreakdown", "pressurePeak", "risk"})
    stats[QLatin1String(key)] = ops.value(QLatin1String(key));
  result[QStringLiteral("ops")] = stats;
  for(const auto &key : {QStringLiteral("mali"), QStringLiteral("rga")})
  {
    auto tool = input.value(key).toObject();
    for(const char *skip : {"command", "reason", "report", "log"})
      tool.remove(QLatin1String(skip));
    if(!tool.isEmpty())
      result[key] = tool;
  }
  if(input.contains(QStringLiteral("peer")))
    result[QStringLiteral("peer")] = reportMetrics(input.value(QStringLiteral("peer")).toObject());
  if(input.contains(QStringLiteral("peerError")))
    result[QStringLiteral("peerError")] = true;
  return result;
}

// The capture itself cannot supply project paths, compiler options or executable names.
class SourceExplorer : public QDialog
{
  enum Part
  {
    Wrapper = 1,
    Body,
    Declaration
  };
  Q_DECLARE_TR_FUNCTIONS(SourceExplorer)
public:
  SourceExplorer(QWidget *owner, ICaptureContext &ctx, const QJsonObject &capture)
      : QDialog(owner, Qt::Window | Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint),
        m_Capture(capture)
  {
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName(QStringLiteral("taSourceExplorer"));
    setWindowTitle(tr("Shader source and instructions"));
    setAcceptDrops(true);
    resize(1290, 820);
    m_Popup = new ShaderInstructionPopup(this);
    m_Popup->setObjectName(QStringLiteral("taSourcePopup"));
    auto root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    auto toolbar = new QHBoxLayout();
    root->addLayout(toolbar);
    m_Unity = new QPushButton(tr("Unity project"));
    m_Unity->setObjectName(QStringLiteral("taUnity"));
    m_Unity->setCheckable(true);
    toolbar->addWidget(m_Unity);
    m_Match = new QPushButton(tr("Match Unity source"));
    m_Match->setObjectName(QStringLiteral("taMatchUnity"));
    m_Match->hide();
    toolbar->addWidget(m_Match);
    connect(m_Match, &QPushButton::clicked, this, [this]() {
      m_Unity->setChecked(true);
      if(m_Project->text().trimmed().isEmpty())
      {
        QString folder = QFileDialog::getExistingDirectory(this, tr("Unity project"));
        if(folder.isEmpty())
          return;
        m_Project->setText(folder);
      }
      matchProject();
    });
    m_CaptureButton = new QPushButton(tr("Back to capture"));
    m_CaptureButton->setObjectName(QStringLiteral("taBackToCapture"));
    m_CaptureButton->hide();
    toolbar->addWidget(m_CaptureButton);
    m_Summary = new QLabel();
    m_Summary->setObjectName(QStringLiteral("taSourceSummary"));
    m_Summary->setTextFormat(Qt::PlainText);
    m_Summary->setWordWrap(true);
    m_Summary->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    toolbar->addWidget(m_Summary, 1);
    auto compare = new QPushButton(tr("Unity comparison…"));
    compare->setObjectName(QStringLiteral("taCompareSource"));
    toolbar->addWidget(compare);
    connect(compare, &QPushButton::clicked, this, [this]() { openComparison(QString()); });
    toolbar->addWidget(ShaderSourceExplorer::controls(this, ctx, [this]() {
      QJsonObject job;
      if(m_Busy || m_Worker || m_AutoMatch.isActive() ||
         (!m_Compiled && m_Capture.isEmpty()) ||
         (!m_Capture.isEmpty() && !m_Capture.contains(QStringLiteral("ops"))))
        return job;
      if(!m_Capture.isEmpty())
        job[QStringLiteral("capture")] = m_Capture;
      if(m_Compiled)
      {
        job[QStringLiteral("project")] = m_ProjectResult;
        job[QStringLiteral("suggestion")] = m_Suggestion;
      }
      job[QStringLiteral("shaderName")] =
          m_Compiled ? m_ProjectName : field(m_Capture, "captureShader");
      const auto rows = m_Left->selectedItems();
      if(!rows.isEmpty())
      {
        int first = m_SourceRows.size(), last = 0;
        for(auto row : rows)
        {
          const int line = row->data(0, Index).toInt();
          first = qMin(first, line);
          last = qMax(last, line);
        }
        if(rows.size() == 1)
        {
          auto row = rows.first();
          last = qMax(last, row->data(0, Last).toInt());
          if(row->data(0, Kind).toInt() == Body)
            ++first;
        }
        job[QStringLiteral("selection")] =
            QJsonObject{{QStringLiteral("file"), m_File->currentData().toString()},
                        {QStringLiteral("first"), first},
                        {QStringLiteral("last"), last}};
      }
      return job;
    }));
    m_Form = new QWidget();
    root->addWidget(m_Form);
    buildForm();
    m_Failure = new QWidget(this);
    auto failureRow = new QHBoxLayout(m_Failure);
    failureRow->setContentsMargins(0, 0, 0, 0);
    auto icon = new QLabel(m_Failure);
    icon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxWarning).pixmap(18, 18));
    failureRow->addWidget(icon);
    m_FailureText = new QLabel(m_Failure);
    m_FailureText->setObjectName(QStringLiteral("taCompileFailure"));
    m_FailureText->setTextFormat(Qt::PlainText);
    m_FailureText->setWordWrap(true);
    m_FailureText->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_FailureText->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    failureRow->addWidget(m_FailureText, 1);
    auto log = new QPushButton(tr("Show diagnostics"), m_Failure);
    log->setObjectName(QStringLiteral("taCompileDetails"));
    failureRow->addWidget(log);
    connect(log, &QPushButton::clicked, this, [this]() {
      auto dlg = new QDialog(this);
      dlg->setAttribute(Qt::WA_DeleteOnClose);
      dlg->setWindowTitle(tr("Unity source diagnostics"));
      auto layout = new QVBoxLayout(dlg);
      auto text = new QPlainTextEdit(dlg);
      text->setReadOnly(true);
      text->setPlainText(m_Diagnostic);
      layout->addWidget(text);
      auto close = new QDialogButtonBox(QDialogButtonBox::Close, dlg);
      connect(close, &QDialogButtonBox::rejected, dlg, &QDialog::reject);
      layout->addWidget(close);
      dlg->resize(820, 380);
      dlg->open();
    });
    m_Failure->hide();
    root->addWidget(m_Failure);
    connect(m_Unity, &QPushButton::toggled, m_Form, &QWidget::setVisible);
    connect(m_CaptureButton, &QPushButton::clicked, this, [this]() {
      cancel();
      m_Unity->setChecked(false);
      m_Failure->hide();
      display(m_Capture);
    });
    auto nav = new QHBoxLayout();
    root->addLayout(nav);
    auto combo = [&](const QString &name) {
      auto box = new QComboBox();
      box->setObjectName(name);
      box->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
      box->setMinimumWidth(90);
      nav->addWidget(box, 2);
      return box;
    };
    m_File = combo(QStringLiteral("taSourceFile"));
    m_Function = combo(QStringLiteral("taSourceFunction"));
    m_Find = new QLineEdit();
    m_Find->setObjectName(QStringLiteral("taSourceSearch"));
    m_Find->setPlaceholderText(tr("Find source · Ctrl+F"));
    m_Find->setClearButtonEnabled(true);
    m_Find->setToolTip(tr("Search all loaded files. Press Enter to find the next match."));
    nav->addWidget(m_Find, 1);
    auto find = new QShortcut(QKeySequence::Find, this);
    connect(find, &QShortcut::activated, this, [this]() {
      m_Find->setFocus();
      m_Find->selectAll();
    });
    connect(m_Find, &QLineEdit::returnPressed, this, [this]() { findNext(); });
    m_Back = new QPushButton(tr("Back"));
    m_Back->setObjectName(QStringLiteral("taSourceBack"));
    m_Back->setEnabled(false);
    nav->addWidget(m_Back);
    connect(m_Back, &QPushButton::clicked, this, [this]() {
      if(!m_History.isEmpty())
      {
        const auto where = m_History.takeLast();
        locate(where.first, where.second, false);
        m_Back->setEnabled(!m_History.isEmpty());
      }
    });
    m_Fold = new QPushButton(tr("Collapse"));
    m_Fold->setObjectName(QStringLiteral("taFold"));
    m_Fold->setCheckable(true);
    nav->addWidget(m_Fold);
    m_Prev = new QPushButton(QStringLiteral("‹"));
    m_Next = new QPushButton(QStringLiteral("›"));
    m_Prev->setToolTip(tr("Previous mapped instruction"));
    m_Next->setToolTip(tr("Next mapped instruction"));
    m_Next->setObjectName(QStringLiteral("taSourceNext"));
    for(auto b : {m_Prev, m_Next})
    {
      b->setFixedWidth(30);
      nav->addWidget(b);
    }
    m_Position = new QLabel();
    nav->addWidget(m_Position);
    auto metrics = new QHBoxLayout;
    root->addLayout(metrics);
    m_Mode = new QTabBar;
    m_Mode->setObjectName(QStringLiteral("taHotMode"));
    m_Mode->setDrawBase(false);
    m_Mode->setExpanding(false);
    for(const auto &title : {tr("Instructions"), tr("Memory analysis"), tr("Register pressure"),
                             tr("Combined hotspots")})
      m_Mode->addTab(title);
    m_Mode->setTabToolTip(Hot::Memory, Hot::memoryHint());
    m_Mode->setTabToolTip(Hot::Pressure, Hot::pressureHint());
    metrics->addWidget(m_Mode);
    m_HotStage = new QComboBox;
    m_HotStage->setObjectName(QStringLiteral("taHotStage"));
    m_HotStage->setToolTip(tr("Active stage for ranking and disassembly"));
    m_HotStage->setAccessibleName(m_HotStage->toolTip());
    metrics->addWidget(m_HotStage);
    m_HotInfo = new QLabel;
    m_HotInfo->setObjectName(QStringLiteral("taHotInfo"));
    m_HotInfo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_HotInfo->setWordWrap(true);
    metrics->addWidget(m_HotInfo, 1);
    m_Rank = new QPushButton(tr("Hotspot ranking"));
    m_Rank->setObjectName(QStringLiteral("taHotRank"));
    m_Rank->setCheckable(true);
    metrics->addWidget(m_Rank);
    auto vertical = new QSplitter(Qt::Vertical);
    root->addWidget(vertical, 1);
    auto split = new QSplitter;
    vertical->addWidget(split);
    m_Panel = new QWidget;
    auto panel = new QVBoxLayout(m_Panel);
    panel->setContentsMargins(0, 2, 0, 0);
    auto options = new QHBoxLayout;
    m_Scope = new QComboBox;
    m_Scope->setObjectName(QStringLiteral("taHotScope"));
    m_Scope->addItems({tr("Functions"), tr("Source lines")});
    options->addWidget(m_Scope);
    m_RankHint = new QLabel;
    m_RankHint->setWordWrap(true);
    m_RankHint->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    options->addWidget(m_RankHint, 1);
    panel->addLayout(options);
    m_Ranking = new QTableView;
    m_Ranking->setObjectName(QStringLiteral("taHotTable"));
    m_Ranking->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_Ranking->setSelectionMode(QAbstractItemView::SingleSelection);
    m_Ranking->setAlternatingRowColors(true);
    m_Ranking->verticalHeader()->hide();
    m_Ranking->verticalHeader()->setDefaultSectionSize(fontMetrics().height() + 8);
    m_Ranking->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_RankModel = new Hot(m_Ranking);
    m_Proxy = new QSortFilterProxyModel(m_Ranking);
    m_Proxy->setSourceModel(m_RankModel);
    m_Proxy->setSortRole(Qt::UserRole);
    m_Ranking->setModel(m_Proxy);
    m_Ranking->setSortingEnabled(true);
    panel->addWidget(m_Ranking);
    vertical->addWidget(m_Panel);
    vertical->setChildrenCollapsible(false);
    vertical->setSizes({460, 195});
    vertical->setStretchFactor(0, 1);
    m_Panel->hide();
    connect(m_Rank, &QPushButton::toggled, this, [this](bool on) {
      m_Panel->setVisible(on);
      refreshRank();
    });
    connect(m_Scope, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this]() { refreshRank(); });
    connect(m_Ranking, &QTableView::activated, this, [this](const QModelIndex &idx) {
      auto obj = m_RankModel->at(m_Proxy->mapToSource(idx).row());
      int id = m_FileIDs.value(field(obj, "file"), -1);
      if(id < 0)
        status(tr("Source text unavailable for this location."));
      else
        locate(id, number(obj, "line"), true);
    });
    connect(m_HotStage, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int i) {
      if(i < 0 || m_Busy || m_Active == i)
        return;
      activateStage(i);
      const auto &active = m_Stages[i];
      if(active.entryLine > 0)
        locate(m_FileIDs.value(active.entryFile, -1), active.entryLine, true);
      else
        selectHot();
    });
    connect(m_Mode, &QTabBar::currentChanged, this, [this]() {
      m_Popup->hide();
      configureColumns();
      // Only reformat existing rows. Preserve folding, scroll, selection and linked instructions.
      m_Left->setUpdatesEnabled(false);
      for(QTreeWidgetItemIterator it(m_Left); *it; ++it)
        for(int stage = 0; stage <= int(m_Both); ++stage)
        {
          auto row = *it;
          const auto obj = row->data(stage * 4, Stats).toJsonObject();
          if(!obj.isEmpty())
            stats(row, obj, row->data(0, Last).isValid(), stage);
        }
      m_Left->setUpdatesEnabled(true);
      refreshRank();
    });
    auto tree = [&](const QString &name, QStringList headers) {
      auto t = new QTreeWidget();
      t->setObjectName(name);
      t->setUniformRowHeights(true);
      t->setFont(Formatter::FixedFont());
      t->setIndentation(14);
      t->setMouseTracking(true);
      t->setHeaderLabels(headers);
      t->header()->setStretchLastSection(false);
      t->header()->setSectionsMovable(false);
      t->header()->setMinimumSectionSize(26);
      t->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
      t->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
      t->setColumnWidth(0, 94);
      t->setColumnWidth(1, 82);
      t->setColumnWidth(2, 70);
      t->setColumnWidth(3, 1100);
      t->viewport()->installEventFilter(this);
      connect(t->verticalScrollBar(), &QScrollBar::valueChanged, m_Popup, &QWidget::hide);
      connect(t->horizontalScrollBar(), &QScrollBar::valueChanged, m_Popup, &QWidget::hide);
      split->addWidget(t);
      return t;
    };
    m_Left =
        tree(QStringLiteral("taSourceLines"), {tr("Count"), tr("Share"), tr("Line"), tr("Source")});
    m_Right = tree(QStringLiteral("taSourceAsm"), {tr("Count"), tr("Share"), tr("Type"),
                                                   tr("SPIR-V · function / block / instruction")});
    auto onlySource = new QPushButton(tr("Source only"));
    onlySource->setCheckable(true);
    onlySource->setObjectName(QStringLiteral("taOnlySource"));
    nav->addWidget(onlySource);
    connect(onlySource, &QPushButton::toggled, m_Right, &QWidget::setHidden);
    // Keep source, line and keyboard navigation at their existing logical indices.
    m_Left->setColumnCount(6);
    auto header = m_Left->header();
    header->moveSection(header->visualIndex(4), 2);
    header->moveSection(header->visualIndex(5), 3);
    header->setSectionsClickable(true);
    m_Left->setColumnHidden(4, true);
    m_Left->setColumnHidden(5, true);
    connect(header, &QHeaderView::sectionClicked, this, [this](int column) {
      if(!m_Both || column == 2 || column == 3)
        return;
      const int stage = column < 2 ? 0 : 1;
      activateStage(stage);
      const auto &stageData = m_Stages[stage];
      if(stageData.entryLine > 0)
        locate(m_FileIDs.value(stageData.entryFile, -1), stageData.entryLine, true);
    });
    connect(m_Left, &QTreeWidget::itemClicked, this, [this](Row *row, int column) {
      if(!m_Both || column == 2 || column == 3 || !row || m_Left->selectedItems().size() != 1)
        return;
      const int stage = column < 2 ? 0 : 1;
      if(stage != m_Active && number(row->data(stage * 4, Stats).toJsonObject(), "count"))
      {
        activateStage(stage);
        fromSource(row);
      }
    });
    m_Left->setItemDelegateForColumn(3, new ShaderSourceDelegate(m_Left));
    m_Left->setExpandsOnDoubleClick(false);
    m_Left->setSelectionMode(QAbstractItemView::ContiguousSelection);
    m_Left->headerItem()->setToolTip(
        0, tr("Shift-click to total the mapped instructions in a range of lines."));
    connect(m_Left, &QTreeWidget::itemDoubleClicked, this, [this](Row *row, int) {
      if(!row)
        return;
      if(row->childCount())
      {
        row->setExpanded(!row->isExpanded());
        return;
      }
      const auto candidates = definitions(row);
      if(candidates.isEmpty())
        return;
      int index = 0;
      if(candidates.size() > 1)
      {
        QMenu menu;
        for(const auto &item : candidates)
        {
          auto a =
              menu.addAction(QStringLiteral("%1 · %2 L%3")
                                 .arg(field(item, "name"), QFileInfo(field(item, "file")).fileName())
                                 .arg(number(item, "line")));
          a->setData(index++);
        }
        QPointer<SourceExplorer> self(this);
        const auto area = m_Left->visualItemRect(row);
        const auto previous = m_Sources;
        auto selected = menu.exec(m_Left->viewport()->mapToGlobal(
            QPoint(m_Left->viewport()->width() / 2, area.center().y())));
        if(!self || !selected || previous != m_Sources)
          return;
        index = selected->data().toInt();
      }
      const auto item = candidates.at(index);
      locate(m_FileIDs.value(field(item, "file"), -1), number(item, "line"), true);
    });
    split->setSizes({820, 460});
    m_Status = new QLabel();
    m_Status->setObjectName(QStringLiteral("taSourceStatus"));
    m_Status->setTextFormat(Qt::PlainText);
    m_Status->setWordWrap(true);
    m_Status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_Status->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    root->addWidget(m_Status);
    resetLinks();
    connect(m_Fold, &QPushButton::toggled, this, [this](bool compact) {
      m_Fold->setText(compact ? tr("Expand") : tr("Collapse"));
      if(compact)
        m_Left->collapseAll();
      else
        m_Left->expandAll();
    });
    connect(m_File, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
      if(index >= 0)
      {
        showFile(index);
        selectHot();
      }
    });
    connect(m_Function, qOverload<int>(&QComboBox::activated), this, [this](int idx) {
      auto row = m_SourceRows.value(m_Function->itemData(idx).toInt());
      if(row)
      {
        row->setExpanded(true);
        focusRow(m_Left, row);
        fromSource(row);
      }
    });
    connect(m_Right, &QTreeWidget::itemExpanded, this, [this](Row *row) { populate(row); });
    connect(m_Left, &QTreeWidget::itemSelectionChanged, this, [this]() {
      if(m_Busy)
        return;
      const QList<Row *> selected = m_Left->selectedItems();
      if(selected.size() == 1)
        fromSource(selected.first());
      else if(!selected.isEmpty())
      {
        // Count the original line mappings once, even when a selection contains
        // both a function summary and its declaration detail.
        int first = m_SourceRows.size(), last = 0;
        for(Row *row : selected)
        {
          const int line = row->data(0, Index).toInt();
          first = qMin(first, line);
          last = qMax(last, line);
        }
        linkSourceRange(first, last);
        updateRangeStatus(first, last);
      }
    });
    connect(m_Right, &QTreeWidget::currentItemChanged, this, [this](Row *row) {
      if(row && !m_Busy)
        fromAsm(row);
    });
    connect(m_Prev, &QPushButton::clicked, this, [this]() { seek(-1); });
    connect(m_Next, &QPushButton::clicked, this, [this]() { seek(1); });
    m_AutoMatch.setSingleShot(true);
    connect(&m_AutoMatch, &QTimer::timeout, this, [this]() { run(true, true); });
    m_Form->setVisible(capture.isEmpty());
    m_Unity->setChecked(capture.isEmpty());
    if(!capture.isEmpty())
      follow(capture);
    else
    {
      m_Summary->setText(tr("Drop a .shader, .hlsl, .cginc or .compute file here."));
      status(
          tr("For shared includes, select the host shader that uses the file. The project is "
             "read-only."));
      if(!m_Source->text().isEmpty())
        run(true);
    }
    for(auto b : findChildren<QPushButton *>())
      b->setAutoDefault(false);
  }
  ~SourceExplorer() override { cancel(); }

  void openComparison(const QString &revision)
  {
    m_Unity->setChecked(true);
    if(m_AutoMatch.isActive() || (m_Worker && m_Pass->count() == 0))
    {
      m_ComparePending = true;
      m_Revision = revision;
      return;
    }
    m_ComparePending = false;
    m_Revision.clear();
    if(m_Source->text().trimmed().isEmpty() || m_Pass->currentIndex() < 0 ||
       m_Stage->currentIndex() < 0 || m_Platform->currentIndex() < 0 || m_Entry->text().trimmed().isEmpty())
    {
      status(tr("Choose the original Unity shader, pass, platform and entry, then open Unity comparison."));
      return;
    }
    QJsonObject job = compileSettings();
    // The debug view may use -Od to retain line mappings. Compare optimized programs.
    job[QStringLiteral("optimized")] = true;
    job[QStringLiteral("maliCore")] = field(m_Capture, "maliCore");
    if(m_Comparison && !m_Comparison->matches(job))
    {
      m_Comparison->close();
      m_Comparison->deleteLater();
      m_Comparison.clear();
    }
    if(!m_Comparison)
      m_Comparison = new UnityShaderCompare(this, job);
    m_Comparison->present(revision);
  }

  void follow(const QJsonObject &capture, bool sameShader = false)
  {
    // Consecutive draws can share the shader and pass. Keep the selection, manually
    // chosen variant and any pending analysis, and only update the event label.
    if(sameShader && !capture.isEmpty() && !m_Capture.isEmpty() &&
       capture.value(QStringLiteral("captureContext")) ==
           m_Capture.value(QStringLiteral("captureContext")) &&
       capture.value(QStringLiteral("captureShaderPath")) ==
           m_Capture.value(QStringLiteral("captureShaderPath")))
    {
      m_Capture = capture;
      refreshSummary();
      return;
    }
    cancel();
    if(m_Comparison)
    {
      m_Comparison->close();
      m_Comparison->deleteLater();
      m_Comparison.clear();
    }
    m_Failure->hide();
    m_Capture = capture;
    m_Menu->hide();
    m_Matches = {};
    m_Candidates->clear();
    m_Candidates->hide();
    m_Host->clear();
    m_Find->clear();
    m_Source->clear();
    m_Entry->clear();
    m_Keys->clear();
    m_DefaultPass = 0;
    m_Passes = {};
    m_Pass->clear();
    m_Keywords->setEnabled(false);
    m_Stage->setCurrentIndex(m_Stage->findData(field(capture, "captureStage")));
    m_Platform->setCurrentIndex(m_Platform->findText(field(capture, "capturePlatform")));
    const QString shader = field(capture, "captureShader");
    m_Match->setVisible(!shader.isEmpty());
    m_Match->setToolTip(
        tr("Find %1 in the selected Unity project. Check the pass and variant before compiling.")
            .arg(shader));
    m_CaptureButton->setVisible(!capture.isEmpty());
    display(capture);
    if(capture.isEmpty())
    {
      m_Summary->setText(tr("No shader bound at this event."));
      status(QString());
      return;
    }
    if(!shader.isEmpty() && !m_Project->text().trimmed().isEmpty())
    {
      // Coalesce rapid scrubbing. Edits, Back to capture and Cancel all stop this timer.
      m_Unity->setChecked(true);
      m_AutoMatch.start(180);
      m_Cancel->setEnabled(true);
    }
  }

  void updateCapture(const QJsonObject &capture)
  {
    if(capture.isEmpty() || m_Capture.isEmpty())
      return;
    for(const char *key : {"captureEID", "captureStage", "captureShaderPath", "captureShader"})
      if(capture.value(QLatin1String(key)) != m_Capture.value(QLatin1String(key)))
        return;
    m_Capture = capture;
    if(m_Compiled)
      refreshSummary();
    else
    {
      // A capture result can arrive while the independent matcher or compiler is running.
      // Keep its progress/error message and the Unity controls intact.
      const QString text = m_Status->text();
      const QString tip = m_Status->toolTip();
      display(m_Capture);
      if(m_Worker || m_AutoMatch.isActive() || !m_Matches.isEmpty())
      {
        m_Status->setText(text);
        m_Status->setToolTip(tip);
      }
    }
  }

  void hideEvent(QHideEvent *event) override
  {
    m_Popup->hide();
    QDialog::hideEvent(event);
  }

private:
  void matchProject()
  {
    if(m_Project->text().trimmed().isEmpty())
      return;
    // Explicit project selection can update the remembered folder. An automatic
    // draw change must never replace the user's standalone shader settings.
    QJsonObject settings = loadJson(settingsPath(), 65536);
    settings[QStringLiteral("schema_version")] = 1;
    settings[QStringLiteral("project")] = m_Project->text().trimmed();
    const bool saved = saveJson(settingsPath(), settings);
    run(true, true);
    if(!saved)
      status(tr("Could not save the Unity project folder."));
  }

  void buildForm()
  {
    auto grid = new QGridLayout(m_Form);
    grid->setContentsMargins(0, 0, 0, 0);
    auto path = [&](int row, const QString &label, const QString &name) {
      auto input = new QLineEdit();
      input->setObjectName(name);
      grid->addWidget(new QLabel(label), row, 0);
      grid->addWidget(input, row, 1, 1, 6);
      auto pick = new QPushButton(tr("Browse…"));
      grid->addWidget(pick, row, 7);
      connect(pick, &QPushButton::clicked, this, [this, input, row]() {
        QString start = input->text().isEmpty() ? m_Project->text() : input->text();
        QString file = row == 0
                           ? QFileDialog::getExistingDirectory(this, tr("Unity project"), start)
                           : QFileDialog::getOpenFileName(
                                 this, tr("Shader source"), start,
                                 row == 1 ? tr("Shader files (*.shader *.hlsl *.cginc *.compute)")
                                          : tr("Host shader (*.shader *.compute)"));
        if(file.isEmpty())
          return;
        if(row == 1)
          choose(file);
        else
        {
          input->setText(file);
          if(row == 0 && !field(m_Capture, "captureShader").isEmpty())
            matchProject();
          else if(!m_Source->text().isEmpty())
            run(true);
        }
      });
      connect(input, &QLineEdit::returnPressed, this, [this, row, input]() {
        if(row == 0 && !field(m_Capture, "captureShader").isEmpty())
          matchProject();
        else if(row == 1)
          choose(input->text());
        else
          run(true);
      });
      connect(input, &QLineEdit::textEdited, this, [this]() {
        m_DefaultPass = 0;
        m_Candidates->hide();
        m_Entry->clear();
        m_Keywords->setEnabled(false);
        m_Passes = {};
        m_Pass->clear();
      });
      return input;
    };
    m_Project = path(0, tr("Unity project"), QStringLiteral("taProject"));
    m_Candidates = new QComboBox();
    m_Candidates->setObjectName(QStringLiteral("taUnityCandidates"));
    m_Candidates->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_Candidates->hide();
    connect(m_Project, &QLineEdit::textChanged, m_Candidates, &QWidget::hide);
    grid->addWidget(m_Candidates, 5, 0, 1, 8);
    connect(m_Candidates, qOverload<int>(&QComboBox::activated), this, [this](int i) {
      if(i > 0)
        applyMatch(m_Matches.at(i - 1).toObject());
    });
    m_Source = path(1, tr("Shader source"), QStringLiteral("taSourcePath"));
    m_Host = path(2, tr("Host shader"), QStringLiteral("taHost"));
    m_Host->setPlaceholderText(tr("Optional for includes with their own entry point"));
    m_Pass = new QComboBox();
    m_Pass->setObjectName(QStringLiteral("taPass"));
    m_Pass->setMinimumWidth(125);
    m_Pass->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    grid->addWidget(new QLabel(tr("Pass / LOD")), 3, 0);
    grid->addWidget(m_Pass, 3, 1);
    grid->setColumnStretch(1, 3);
    auto scan = new QPushButton(tr("Read passes"));
    scan->setObjectName(QStringLiteral("taReadPasses"));
    grid->addWidget(scan, 3, 2);
    m_Platform = new QComboBox();
    m_Platform->setObjectName(QStringLiteral("taPlatform"));
    m_Platform->addItems({QStringLiteral("Vulkan"), QStringLiteral("GLES3"), QStringLiteral("D3D11")});
    m_Platform->setToolTip(tr("Select platform macros for debug SPIR-V compilation."));
    grid->addWidget(m_Platform, 3, 3);
    m_Stage = new QComboBox();
    m_Stage->setObjectName(QStringLiteral("taUnityStage"));
    m_Stage->addItem(tr("Fragment"), QStringLiteral("frag"));
    m_Stage->addItem(tr("Vertex"), QStringLiteral("vert"));
    m_Stage->addItem(tr("Compute"), QStringLiteral("comp"));
    grid->addWidget(m_Stage, 3, 4);
    m_Dual = new QPushButton(tr("VS + FS"));
    m_Dual->setObjectName(QStringLiteral("taDualStage"));
    m_Dual->setCheckable(true);
    m_Dual->setChecked(true);
    m_Dual->setToolTip(tr("Compile both graphics stages. Each share uses its own stage total."));
    grid->addWidget(m_Dual, 3, 6);
    m_Optimize = new QPushButton(tr("Performance"));
    m_Optimize->setObjectName(QStringLiteral("taOptimize"));
    m_Optimize->setCheckable(true);
    m_Optimize->setToolTip(
        tr("Use optimized code for performance. Switch off for source debugging (-Od). Unity comparisons always use optimization."));
    grid->addWidget(m_Optimize, 4, 6);
    m_Entry = new QLineEdit();
    m_Entry->setObjectName(QStringLiteral("taEntry"));
    m_Entry->setPlaceholderText(tr("Entry point"));
    grid->addWidget(m_Entry, 3, 5);
    grid->setColumnStretch(5, 2);
    m_Keys = new QLineEdit();
    m_Keys->setObjectName(QStringLiteral("taKeys"));
    m_Keys->setPlaceholderText(tr("Space-separated variant keywords"));
    grid->addWidget(new QLabel(tr("Keywords")), 4, 0);
    m_Keywords = new QToolButton();
    m_Keywords->setText(tr("Select…"));
    m_Keywords->setObjectName(QStringLiteral("taPickKeywords"));
    m_Keywords->setPopupMode(QToolButton::InstantPopup);
    m_Menu = new QMenu(m_Keywords);
    m_Keywords->setMenu(m_Menu);
    auto keywordRow = new QHBoxLayout();
    keywordRow->addWidget(m_Keys);
    keywordRow->addWidget(m_Keywords);
    grid->addLayout(keywordRow, 4, 1, 1, 5);
    auto compile = new QPushButton(tr("Compile"));
    compile->setObjectName(QStringLiteral("taCompile"));
    grid->addWidget(compile, 3, 7);
    m_Cancel = new QPushButton(tr("Cancel"));
    m_Cancel->setEnabled(false);
    grid->addWidget(m_Cancel, 4, 7);
    connect(m_Cancel, &QPushButton::clicked, this, [this]() {
      cancel();
      status(tr("Cancelled."));
    });
    connect(scan, &QPushButton::clicked, this, [this]() { run(true); });
    connect(compile, &QPushButton::clicked, this, [this]() { run(false); });
    connect(m_Keys, &QLineEdit::returnPressed, this, [this]() { run(false); });
    connect(m_Menu, &QMenu::aboutToShow, this, [this]() {
      m_Menu->clear();
      auto keys = pass().value(QStringLiteral("keywords")).toArray();
      for(const auto &key : keys)
      {
        auto name = key.toString();
        auto a = m_Menu->addAction(name);
        a->setCheckable(true);
        a->setChecked(words().contains(name));
        connect(a, &QAction::triggered, this, [this, name](bool add) {
          QStringList list = words();
          list.removeAll(name);
          if(add)
            list.append(name);
          m_Keys->setText(list.join(QLatin1Char(' ')));
        });
      }
    });
    connect(m_Pass, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int idx) {
      if(idx < 0)
        return;
      auto info = pass();
      m_Keywords->setEnabled(!info.value(QStringLiteral("keywords")).toArray().isEmpty());
      if(info.value(m_Stage->currentData().toString()).toString().isEmpty())
        for(int i = 0; i < m_Stage->count(); i++)
          if(!info.value(m_Stage->itemData(i).toString()).toString().isEmpty())
          {
            m_Stage->setCurrentIndex(i);
            break;
          }
      updateEntry();
    });
    connect(m_Stage, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this](int) { updateEntry(); });
    auto paste = new QShortcut(QKeySequence::Paste, this);
    connect(paste, &QShortcut::activated, this, [this]() {
      auto files = QApplication::clipboard()->mimeData()->urls();
      if(files.size() == 1 && files.first().isLocalFile())
        choose(files.first().toLocalFile());
    });
    auto settings = loadJson(settingsPath(), 65536);
    m_Project->setText(field(settings, "project"));
    connect(m_Optimize, &QPushButton::toggled, this, [this](bool optimized) {
      m_Optimize->setText(optimized ? tr("Performance") : tr("Debug (-Od)"));
    });
    // Source debugging is an explicit, temporary choice. Ignore old saved -Od defaults.
    m_Optimize->setChecked(true);
    m_Dual->setChecked(settings.value(QStringLiteral("dualStage")).toBool(true));
    // A remembered source from a different asset must not masquerade as the current draw.
    if(m_Capture.isEmpty())
    {
      m_Source->setText(field(settings, "source"));
      m_Host->setText(field(settings, "host"));
      m_Platform->setCurrentText(field(settings, "platform"));
      m_Stage->setCurrentIndex(qMax(0, m_Stage->findData(field(settings, "stage"))));
      m_Entry->setText(field(settings, "entry"));
      m_Keys->setText(field(settings, "keywords"));
      m_DefaultPass = number(settings, "passIndex");
    }
    else
    {
      m_Stage->setCurrentIndex(qMax(0, m_Stage->findData(field(m_Capture, "captureStage"))));
      m_Platform->setCurrentText(field(m_Capture, "capturePlatform"));
    }
    m_Keywords->setEnabled(false);
    // Discard responses for a previous file or variant, including edits made during compilation.
    auto changed = [this]() {
      if(m_Worker || m_AutoMatch.isActive())
      {
        cancel();
        status(tr("Cancelled."));
      }
    };
    for(auto button : {m_Dual, m_Optimize})
      connect(button, &QPushButton::clicked, this, [this, changed]() {
        changed();
        if(!m_Source->text().isEmpty() && !m_Entry->text().isEmpty())
          run(false, false, m_Suggestion);
      });
    for(auto line : {m_Project, m_Source, m_Host, m_Entry, m_Keys})
      connect(line, &QLineEdit::textChanged, this, changed);
    for(auto box : {m_Pass, m_Platform, m_Stage})
      connect(box, qOverload<int>(&QComboBox::currentIndexChanged), this, changed);
    connect(m_Unity, &QPushButton::clicked, this, [this](bool show) {
      if(show && !m_Worker && !m_AutoMatch.isActive() && m_Source->text().isEmpty() &&
         !field(m_Capture, "captureShader").isEmpty() && !m_Project->text().trimmed().isEmpty() &&
         !m_Candidates->isVisible())
        matchProject();
      else if(show && m_Pass->count() == 0 && !m_Source->text().isEmpty())
        run(true);
    });
  }

  QStringList words() const
  {
    return m_Keys->text().simplified().split(QLatin1Char(' '), QString::SkipEmptyParts);
  }
  QJsonObject pass() const { return m_Passes.at(m_Pass->currentIndex()).toObject(); }
  void updateEntry()
  {
    m_Dual->setEnabled(m_Stage->currentData().toString() != QLatin1String("comp"));
    m_Entry->setText(pass().value(m_Stage->currentData().toString()).toString());
  }
  void choose(QString path)
  {
    m_Unity->setChecked(true);
    m_Pass->clear();
    m_Source->setText(QDir::fromNativeSeparators(path));
    m_Keys->clear();
    m_Entry->clear();
    m_Host->clear();
    m_DefaultPass = 0;
    m_Project->clear();
    QDir dir = QFileInfo(path).absoluteDir();
    do
    {
      if(QFileInfo::exists(dir.filePath(QStringLiteral("ProjectSettings/ProjectVersion.txt"))))
      {
        m_Project->setText(dir.absolutePath());
        break;
      }
    } while(dir.cdUp());
    run(true);
  }
  void showFailure(const QString &error)
  {
    m_ComparePending = false;
    m_Revision.clear();
    // Never leave a previous successful Unity variant underneath a failed compile.
    if(m_Compiled)
      display(m_Capture);
    m_Diagnostic = error;
    QString reason;
    const QString missing = QStringLiteral("Missing Unity include: ");
    const int start = error.indexOf(missing);
    if(start >= 0)
    {
      const auto name = error.mid(start + missing.size()).section(QLatin1Char('\n'), 0, 0).trimmed();
      reason = tr("Missing include %1. Check the host shader and project.").arg(name.left(128));
    }
    else
    {
      const int pos = error.indexOf(QStringLiteral("error: "));
      reason = (pos >= 0 ? error.mid(pos + 7) : error).section(QLatin1Char('\n'), 0, 0)
                   .trimmed().left(160);
    }
    const bool hasCapture = !m_Capture.isEmpty();
    const QString message =
        hasCapture ? tr("Unity analysis failed. Showing captured shader only. %1").arg(reason)
                   : tr("Unity analysis failed. No project results available. %1").arg(reason);
    m_FailureText->setText(message);
    m_Failure->show();
    if(!hasCapture)
      m_Summary->setText(tr("No compiled Unity source."));
    status(tr("Check the diagnostics, correct the input and compile again."));
  }

  void status(const QString &s)
  {
    m_Status->setText(s.left(340));
    m_Status->setToolTip(s.toHtmlEscaped());
    m_Popup->hide();
  }
  void cancel(bool clearPending = true)
  {
    if(clearPending)
    {
      m_ComparePending = false;
      m_Revision.clear();
    }
    m_AutoMatch.stop();
    if(m_Worker)
    {
      auto w = m_Worker.data();
      m_Worker.clear();
      w->kill();
    }
    m_Cancel->setEnabled(false);
  }
  void fillPasses(const QJsonArray &passes, int selected)
  {
    m_Pass->clear();
    m_Passes = passes;
    int i = 0;
    for(const auto &v : m_Passes)
    {
      auto obj = v.toObject();
      QString label = QStringLiteral("%1 · %2").arg(i++).arg(field(obj, "name"));
      if(number(obj, "lod"))
        label += QStringLiteral(" · LOD %1").arg(number(obj, "lod"));
      m_Pass->addItem(label);
    }
    if(i > 0)
      m_Pass->setCurrentIndex(qBound(0, selected, i - 1));
  }
  void applyMatch(const QJsonObject &candidate)
  {
    const auto passes = candidate.value(QStringLiteral("passes")).toArray();
    m_Host->clear();
    m_Keys->clear();
    m_Entry->clear();
    m_Source->setText(field(candidate, "source"));
    m_Source->setCursorPosition(m_Source->text().size());
    const auto stage = field(m_Capture, "captureStage");
    const QString reason = field(candidate, "passReason");
    const bool preview = reason == QLatin1String("ambiguous");
    const int preferred =
        candidate.value(preview ? QStringLiteral("fallbackPass") : QStringLiteral("preferredPass"))
            .toInt(-1);
    m_DefaultPass = qMax(0, preferred);
    fillPasses(passes, m_DefaultPass);
    m_Stage->setCurrentIndex(m_Stage->findData(stage));
    m_Platform->setCurrentIndex(m_Platform->findText(field(m_Capture, "capturePlatform")));
    m_Keys->setText(field(m_Capture, "captureKeywords"));
    updateEntry();
    const bool usable = preview || reason == QLatin1String("context") ||
                        reason == QLatin1String("exact") || reason == QLatin1String("single");
    if(usable && preferred >= 0 && preferred < passes.size() && m_Stage->currentIndex() >= 0 &&
       m_Platform->currentIndex() >= 0 && !m_Entry->text().isEmpty())
    {
      run(false, false,
          preview ? tr("Preview uses the first matching LOD. Verify the variant.")
                  : tr("Suggested pass and variant. Verify against the capture."));
      return;
    }
    if(preferred < 0)
    {
      m_Pass->setCurrentIndex(-1);
      m_Entry->clear();
      m_Keywords->setEnabled(false);
    }
    status(tr("Matched %1 by name. Check Pass, LOD, platform and keywords. Compile to see "
              "independent Unity source estimates.")
               .arg(field(candidate, "name")));
  }

  QJsonObject compileSettings() const
  {
    const int selected = m_Pass->currentIndex();
    QJsonObject job;
    job[QStringLiteral("schema_version")] = 1;
    job[QStringLiteral("source")] = m_Source->text().trimmed();
    const QString suffix = QFileInfo(m_Source->text().trimmed()).suffix().toLower();
    const bool standalone = suffix == QLatin1String("shader") || suffix == QLatin1String("compute");
    job[QStringLiteral("host")] = standalone ? QString() : m_Host->text().trimmed();
    job[QStringLiteral("project")] = m_Project->text().trimmed();
    job[QStringLiteral("stage")] = m_Stage->currentData().toString();
    job[QStringLiteral("optimized")] = m_Optimize->isChecked();
    job[QStringLiteral("dualStage")] = m_Dual->isChecked();
    job[QStringLiteral("platform")] = m_Platform->currentText();
    job[QStringLiteral("entry")] = m_Entry->text().trimmed();
    job[QStringLiteral("keywords")] = m_Keys->text().simplified();
    job[QStringLiteral("passIndex")] = selected < 0 ? m_DefaultPass : selected;
    return job;
  }

  void run(bool describe, bool match = false, const QString &suggestion = QString())
  {
    cancel(false);
    if(describe)
    {
      m_Candidates->hide();
      m_Candidates->clear();
      m_Matches = {};
    }
    if(match)
    {
      m_Source->clear();
      m_Keys->clear();
      m_Entry->clear();
      m_Host->clear();
      m_DefaultPass = 0;
    }
    if(!match && m_Source->text().isEmpty())
    {
      status(tr("Choose a shader source file first."));
      return;
    }
    int selected = m_Pass->currentIndex();
    if(!describe && ((selected < 0 && m_Pass->count()) || m_Stage->currentIndex() < 0 ||
                     m_Platform->currentIndex() < 0))
    {
      status(tr("Select a pass, stage and platform before compiling."));
      return;
    }
    if(describe)
    {
      m_Passes = {};
      m_Pass->clear();
      m_Keywords->setEnabled(false);
    }
    QJsonObject job = compileSettings();
    if(field(job, "host").isEmpty())
      m_Host->clear();
    job[QStringLiteral("operation")] =
        describe ? QStringLiteral("unityDescribe") : QStringLiteral("unityCompile");
    if(match)
    {
      job[QStringLiteral("operation")] = QStringLiteral("unityMatch");
      auto name = field(m_Capture, "captureShaderPath");
      job[QStringLiteral("captureShader")] =
          name.isEmpty() ? field(m_Capture, "captureShader") : name;
      for(const char *key : {"captureStage", "capturePass", "captureLOD", "captureContext"})
        job[QLatin1String(key)] = m_Capture.value(QLatin1String(key));
    }
    if(!describe && m_Pass->count() > 0 && m_Entry->text().trimmed().isEmpty())
    {
      status(tr("Select a stage with an entry point for this pass."));
      return;
    }
    auto dir = std::make_shared<QTemporaryDir>();
    auto file = dir->filePath(QStringLiteral("request.json"));
    if(!dir->isValid() || !saveJson(file, job))
    {
      showFailure(tr("Cannot write the temporary request."));
      return;
    }
    auto w = new QProcess(QCoreApplication::instance());
    m_Worker = w;
    m_Cancel->setEnabled(true);
    status(match ? tr("Looking for %1 in the Unity project…").arg(field(m_Capture, "captureShader"))
           : describe ? tr("Reading shader passes…")
                      : tr("Compiling debug SPIR-V…"));
    w->setWorkingDirectory(QCoreApplication::applicationDirPath());
    w->setStandardInputFile(QProcess::nullDevice());
    QPointer<SourceExplorer> self(this);
    QTimer::singleShot(m_Dual->isChecked() ? 175000 : 100000, w, [w]() {
      if(w->state() != QProcess::NotRunning)
        w->kill();
    });
    connect(w, &QProcess::errorOccurred, w, [self, w](QProcess::ProcessError error) {
      if(error != QProcess::FailedToStart)
        return;
      w->deleteLater();
      if(!self || self->m_Worker != w)
        return;
      self->m_Worker.clear();
      self->m_Cancel->setEnabled(false);
      self->showFailure(w->errorString());
    });
    connect(
        w, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), w,
        [self, w, dir, describe, match, job, suggestion](int code, QProcess::ExitStatus state) {
          w->deleteLater();
          if(!self || self->m_Worker != w)
            return;
          self->m_Worker.clear();
          self->m_Cancel->setEnabled(false);
          auto response = loadJson(dir->filePath(QStringLiteral("result.json")), 64 * 1024 * 1024);
          if(code || state != QProcess::NormalExit || response.isEmpty() ||
             response.contains(QStringLiteral("error")))
          {
            auto err = field(response, "error");
            self->showFailure(
                err.isEmpty() ? tr("Analysis failed or timed out. Check BreadFrames and the compiler.")
                              : err);
            return;
          }
          if(match)
          {
            self->m_Matches = response.value(QStringLiteral("matches")).toArray();
            if(self->m_Matches.isEmpty())
            {
              self->m_ComparePending = false;
              self->m_Revision.clear();
              self->status(
                  tr("No matching shader for %1. Check the project or browse to the source file.")
                      .arg(field(self->m_Capture, "captureShader")));
            }
            else if(self->m_Matches.size() == 1)
              self->applyMatch(self->m_Matches.first().toObject());
            else
            {
              self->m_Candidates->addItem(tr("Choose a matching shader…"));
              for(const auto &v : self->m_Matches)
              {
                const auto option = v.toObject();
                self->m_Candidates->addItem(
                    field(option, "name") + QStringLiteral(" · ") +
                    QDir(self->m_Project->text()).relativeFilePath(field(option, "source")));
              }
              self->m_Candidates->show();
              self->status(tr("Multiple matches. Select the source file for this capture."));
            }
          }
          else if(describe)
          {
            self->fillPasses(response.value(QStringLiteral("passes")).toArray(),
                             number(job, "passIndex"));
            self->status(
                tr("%1 passes. Choose a stage and keywords, then compile.").arg(self->m_Pass->count()));
          }
          else
          {
            const QString host = field(job, "host");
            self->m_ProjectName =
                QFileInfo(host.isEmpty() ? field(job, "source") : host).completeBaseName();
            self->m_Failure->hide();
            self->display(response, suggestion);
            if(suggestion.isEmpty() && !saveJson(settingsPath(), job))
              self->status(tr("Compiled. Could not save the project settings."));
          }
          if(self->m_ComparePending && !self->m_Worker && self->m_Pass->currentIndex() >= 0)
          {
            const QString revision = self->m_Revision;
            self->openComparison(revision);
          }
        });
    w->start(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("BreadFrames.exe")),
             {QStringLiteral("--shader-profile"), file});
  }

  void dragEnterEvent(QDragEnterEvent *e) override
  {
    const auto urls = e->mimeData()->urls();
    if(urls.size() == 1 && urls[0].isLocalFile() &&
       QStringList{QStringLiteral("shader"), QStringLiteral("hlsl"), QStringLiteral("cginc"),
                   QStringLiteral("compute")}
           .contains(QFileInfo(urls[0].toLocalFile()).suffix().toLower()))
      e->acceptProposedAction();
  }
  void dropEvent(QDropEvent *e) override
  {
    auto urls = e->mimeData()->urls();
    if(urls.size() == 1 && urls[0].isLocalFile())
    {
      choose(urls[0].toLocalFile());
      e->acceptProposedAction();
    }
  }
  bool eventFilter(QObject *watched, QEvent *event) override
  {
    switch(event->type())
    {
      case QEvent::ToolTip:
      {
        auto e = static_cast<QHelpEvent *>(event);
        auto t = watched == m_Left->viewport() ? m_Left : m_Right;
        auto row = t->itemAt(e->pos());
        if(!row)
          break;
        int stage = qMax(0, m_Active);
        if(t == m_Left && m_Both)
        {
          const int col = t->columnAt(e->pos().x());
          if(col == 0 || col == 1 || col == 4 || col == 5)
            stage = col < 2 ? 0 : 1;
          else if(m_Mode->currentIndex() == Hot::Instructions && row->data(stage * 4, Stats).isNull())
            stage = 1 - stage;
        }
        auto obj = row->data(t == m_Left ? stage * 4 : 0, Stats).toJsonObject();
        int n = number(obj, "count");
        if(n > 0)
        {
          auto title = field(obj, "name");
          if(title.isEmpty())
            title = tr("Line %1").arg(number(obj, "line"));
          else if(t == m_Left && number(obj, "last") > 0)
            title = tr("Function %1 · lines %2–%3")
                        .arg(title)
                        .arg(number(obj, "line"))
                        .arg(number(obj, "last"));
          if(t == m_Left && row->data(0, Kind).isValid())
            title = row->text(3);
          if(m_Both)
            title = m_Stages[stage].tag + QStringLiteral(" · ") + title;
          if(m_Mode->currentIndex() != Hot::Instructions)
          {
            QToolTip::showText(
                e->globalPos(),
                (title + QLatin1Char('\n') + Hot::detail(obj) + QLatin1Char('\n') +
                 (m_Mode->currentIndex() == Hot::Pressure ? Hot::pressureHint() : Hot::memoryHint()))
                    .toHtmlEscaped(),
                t->viewport(), t->visualItemRect(row));
            return true;
          }
          m_Popup->showAt(e->globalPos(), title, n, m_Stages[stage].total,
                          obj.value(QStringLiteral("categories")).toObject());
          return true;
        }
        break;
      }
      case QEvent::Leave:
      case QEvent::MouseMove:
      case QEvent::MouseButtonPress:
      case QEvent::Hide: m_Popup->hide(); break;
      default: break;
    }
    return QDialog::eventFilter(watched, event);
  }

  // Count and share always refer to the same module. Function headers summarize their mapped lines.
  void stats(Row *row, const QJsonObject &obj, bool group, int stage = -1)
  {
    const auto &stageData = m_Stages[stage < 0 ? m_Active : stage];
    const int column = stage == 1 ? 4 : 0;
    int n = number(obj, "count");
    if(n <= 0 || stageData.total <= 0)
      return;
    double ratio = 100.0 * n / stageData.total;
    row->setData(column, Stats, obj);
    row->setText(column, QString::number(n));
    row->setText(column + 1, ratio < 0.01 ? QStringLiteral("<0.01%")
                                          : QString::number(ratio, 'f', 2) + QLatin1Char('%'));
    QColor heat;
    const double weight =
        group ? qMin(1., ratio / 25.) : qMin(1., double(n) / qMax(1, stageData.maximum));
    double level = weight;
    double second = weight;
    if(stage >= 0)
    {
      const int reads = Hot::value(obj, Hot::Read), writes = Hot::value(obj, Hot::Write);
      const int temp = Hot::value(obj, Hot::Temp), peak = Hot::value(obj, Hot::Peak);
      const int samples = Hot::value(obj, Hot::Sample);
      const double pressure = peak < 0 ? -1. : qMin(1., peak / 32.);
      const auto intensity = [group](int count) {
        return count < 0 ? -1. : qMin(1., count / (group ? 12. : 4.));
      };
      if(m_Mode->currentIndex() == Hot::Memory)
      {
        row->setText(column, Hot::num(reads) + QStringLiteral(" / ") + Hot::num(writes));
        row->setText(column + 1, Hot::num(temp));
        level = intensity(reads + writes);
        second = intensity(temp);
      }
      if(m_Mode->currentIndex() == Hot::Pressure)
      {
        row->setText(column, Hot::num(peak));
        row->setText(column + 1, Hot::risk(peak));
        level = second = pressure;
      }
      if(m_Mode->currentIndex() == Hot::Combined)
      {
        row->setText(column + 1, QStringLiteral("%1 / %2 / %3 / %4")
                                     .arg(Hot::num(reads + writes), Hot::num(temp),
                                          Hot::num(samples), Hot::num(peak)));
        second = qMax(pressure,
                      qMax(intensity(samples), qMax(intensity(temp), intensity(reads + writes))));
      }
    }
    for(int i = column; i < column + 2; i++)
    {
      row->setTextAlignment(i, Qt::AlignRight | Qt::AlignVCenter);
      const double intensity = i == column ? level : second;
      if(intensity > 0)
        heat.setHsv(int(145 * (1.0 - intensity)), 190, 205, int(32 + 78 * intensity));
      row->setBackground(i, intensity > 0 ? QBrush(heat) : QBrush());
    }
    if(group)
    {
      auto font = m_Left->font();
      font.setBold(true);
      row->setFont(3, font);
    }
  }

  QString stageCounts(int a, int b) const
  {
    if(!m_Both)
      return QString::number(a);
    return QStringLiteral("VS %1 · FS %2")
        .arg(a ? QString::number(a) : QStringLiteral("—"),
             b ? QString::number(b) : QStringLiteral("—"));
  }

  void refreshRank()
  {
    if(m_Active < 0)
      return;
    const auto &active = m_Stages[m_Active];
    const int mode = m_Mode->currentIndex();
    QString hint = Hot::memoryHint() + QLatin1Char('\n') + Hot::pressureHint();
    m_HotInfo->setText(mode == Hot::Pressure
                           ? tr("Peak SSA %1 · %2 · estimate only, not a hardware register count")
                                 .arg(Hot::num(Hot::value(active.ops, Hot::Peak)),
                                      Hot::risk(Hot::value(active.ops, Hot::Peak)))
                           : Hot::summary(active.ops));
    m_HotInfo->setToolTip(hint);
    if(!m_Rank->isChecked())
    {
      m_RankModel->reset({}, false);
      return;
    }
    const bool lines = m_Scope->currentIndex() == 1;
    m_RankModel->reset(lines ? active.lines : active.spans, lines);
    // Qt's proxy resets its columns when switching files or scopes. Apply sizing after the reset.
    m_Ranking->setColumnHidden(9, lines);
    for(int i = 10; i <= 12; ++i)
      m_Ranking->setColumnHidden(i, true);
    auto header = m_Ranking->horizontalHeader();
    header->setSectionResizeMode(QHeaderView::Interactive);
    header->setMinimumSectionSize(52);
    m_Ranking->setColumnWidth(9, 270);
    int metricWidth = lines ? 0 : 270;
    for(int i = 1; i < 9; ++i)
    {
      int width = qMax(64, fontMetrics().width(Hot::labels().at(i - 1)) + 28);
      m_Ranking->setColumnWidth(i, width);
      metricWidth += width;
    }
    m_Ranking->setColumnWidth(0, qMax(260, m_Panel->width() - metricWidth - 26));
    int sort = mode == Hot::Memory ? Hot::Read : mode == Hot::Pressure ? Hot::Peak : Hot::Count;
    m_Ranking->sortByColumn(sort + 1, Qt::DescendingOrder);
    m_RankHint->setText(m_RankModel->rowCount()
                            ? tr("%1 · %2 entries · %3 of %4 instructions mapped. Click a column "
                                 "to sort. Double-click to locate.")
                                  .arg(active.tag)
                                  .arg(m_RankModel->rowCount())
                                  .arg(active.mapped)
                                  .arg(active.total)
                            : tr("No matching mappings. Try source lines, compile the Unity "
                                 "project or switch to debug (-Od)."));
    m_RankHint->setToolTip(hint);
  }

  void configureColumns()
  {
    auto h = m_Left->headerItem();
    for(int col : {0, 1, 4, 5})
    {
      const QString prefix =
          !m_Both ? QString() : (col < 2 ? QStringLiteral("VS ") : QStringLiteral("FS "));
      const auto mode = m_Mode->currentIndex();
      QString label = col % 2 ? tr("Share") : tr("Count");
      if(mode == Hot::Memory)
        label = col % 2 ? tr("Temp LS") : tr("Read / write");
      if(mode == Hot::Pressure)
        label = col % 2 ? tr("Risk") : tr("Peak SSA");
      if(mode == Hot::Combined && col % 2)
        label = tr("Res / Tmp / TEX / SSA");
      h->setText(col, prefix + label);
      h->setToolTip(
          col, m_Both ? tr("Click to jump to this stage. Percentages use this stage only. "
                           "Shift-click lines to total a range.")
                      : tr("Shift-click to total the mapped instructions in a range of lines."));
      if(mode != Hot::Instructions)
        h->setToolTip(col, (mode == Hot::Combined
                                ? tr("Resource LS / temporary LS / texture samples / peak SSA") +
                                      QLatin1Char('\n')
                                : QString()) +
                               (mode == Hot::Pressure ? Hot::pressureHint() : Hot::memoryHint()));
      m_Left->setColumnWidth(
          col, qMax(col == 0 ? 96 : 76,
                    m_Left->fontMetrics().width(prefix + label) + (col == 0 ? 42 : 18)));
      bool single = m_Both && mode != Hot::Instructions;
      m_Left->setColumnHidden(col, single ? (col / 4 != m_Active) : col >= 4 && !m_Both);
    }
    m_Left->setTreePosition(m_Left->isColumnHidden(0) ? 4 : 0);
    m_Left->setColumnWidth(2, 54);
  }

  void readStage(int stage, const QJsonObject &result)
  {
    auto &stageData = m_Stages[stage];
    stageData.ops = result.value(QStringLiteral("ops")).toObject();
    stageData.total = number(stageData.ops, "functionOps");
    const auto name =
        field(result, "stage").isEmpty() ? field(result, "captureStage") : field(result, "stage");
    stageData.tag = name == QLatin1String("vert")   ? QStringLiteral("VS")
                    : name == QLatin1String("frag") ? QStringLiteral("FS")
                                                    : QStringLiteral("CS");
    stageData.entryName = field(result, "entry");
    for(const auto &v : stageData.ops.value(QStringLiteral("instructionLines")).toArray())
    {
      auto obj = v.toObject();
      const QString file = field(obj, "file");
      const int count = number(obj, "count");
      stageData.lines[file][number(obj, "line")] = obj;
      stageData.totals[file] += count;
      stageData.mapped += count;
      stageData.maximum = qMax(stageData.maximum, count);
    }
    if(m_Compiled && !stageData.entryName.isEmpty())
    {
      for(const auto &v : stageData.ops.value(QStringLiteral("instructionFunctions")).toArray())
      {
        const auto fn = v.toObject();
        if(field(fn, "name") == stageData.entryName && number(fn, "line") > 0 &&
           !field(fn, "file").isEmpty())
        {
          stageData.entryFile = field(fn, "file");
          stageData.entryLine = number(fn, "line");
          break;
        }
      }
    }
    QList<QJsonObject> candidates;
    for(const auto &v : result.value(QStringLiteral("spans")).toArray())
    {
      const auto obj = v.toObject();
      const QString file = field(obj, "file");
      const int line = number(obj, "line");
      stageData.spans[file][line] = obj;
      if(!m_Spans[file].contains(line))
      {
        m_Spans[file][line] = obj;
        m_Definitions[field(obj, "name")].append(obj);
      }
      if(m_Compiled && field(obj, "name") == stageData.entryName)
      {
        candidates.append(obj);
        if(stageData.entryFile == file && stageData.entryLine >= line &&
           stageData.entryLine <= number(obj, "last"))
          stageData.entryLine = line;
      }
    }
    if(stageData.entryLine == 0 && candidates.size() == 1)
    {
      stageData.entryFile = field(candidates.first(), "file");
      stageData.entryLine = number(candidates.first(), "line");
    }
  }

  void activateStage(int stage)
  {
    if(stage == m_Active)
      return;
    const bool wasBusy = m_Busy;
    m_Busy = true;
    m_Active = stage;
    m_HotStage->setCurrentIndex(stage);
    if(m_Mode->currentIndex() != Hot::Instructions)
      configureColumns();
    refreshRank();
    resetLinks();
    m_Popup->hide();
    m_Right->clear();
    m_BlockRows.clear();
    m_AsmRows.clear();
    m_Ranges.clear();
    m_Indices.clear();
    const auto &stageData = m_Stages[stage];
    const auto &ops = stageData.ops;
    m_Asm = ops.value(QStringLiteral("instructionAsm")).toArray();
    const QString prefix = m_Both ? stageData.tag + QStringLiteral(" · ") : QString();
    m_Right->headerItem()->setText(3, prefix + tr("SPIR-V · function / block / instruction"));
    m_Right->setUpdatesEnabled(false);
    QVector<Row *> funcs;
    for(const auto &v : ops.value(QStringLiteral("instructionFunctions")).toArray())
    {
      auto obj = v.toObject();
      auto row = new Row(m_Right);
      row->setText(3, field(obj, "name"));
      row->setText(2, QStringLiteral("FN"));
      stats(row, obj, true);
      funcs.append(row);
    }
    for(const auto &v : ops.value(QStringLiteral("instructionBlocks")).toArray())
    {
      auto obj = v.toObject();
      auto parent = funcs.value(number(obj, "function"));
      if(!parent)
        continue;
      auto row = new Row(parent);
      row->setText(3, tr("Block %1").arg(field(obj, "name")));
      row->setText(2, QStringLiteral("BB"));
      stats(row, obj, true);
      m_BlockRows.append(row);
    }
    for(int i = 0; i < m_Asm.size(); i++)
    {
      auto op = m_Asm.at(i).toObject();
      Row *parent = m_BlockRows.value(number(op, "block"));
      if(!parent)
        parent = funcs.value(number(op, "function"));
      if(!parent)
        continue;
      if(!m_Ranges.contains(parent))
        parent->setChildIndicatorPolicy(Row::ShowIndicator);
      m_Ranges[parent].append(i);
      const int line = number(op, "line");
      if(line > 0)
        m_Indices[field(op, "file")][line].append(i);
    }
    for(auto fn : funcs)
      fn->setExpanded(true);
    if(m_BlockRows.size() == 1)
      m_BlockRows.first()->setExpanded(true);
    m_Right->setUpdatesEnabled(true);
    m_Busy = wasBusy;
  }

  void refreshSummary()
  {
    QString label = m_SummaryText;
    if(m_Compiled)
    {
      const QJsonObject ops = m_Capture.value(QStringLiteral("ops")).toObject();
      if(ops.contains(QStringLiteral("functionOps")))
        label =
            tr("Capture analysis: %1 instructions   |   %2").arg(number(ops, "functionOps")).arg(label);
    }
    if(number(m_Capture, "captureEID"))
      label = QStringLiteral("EID %1 · ").arg(number(m_Capture, "captureEID")) + label;
    m_Summary->setText(label);
  }

  void display(const QJsonObject &result, const QString &suggestion = QString())
  {
    m_Busy = true;
    m_Compiled = result.contains(QStringLiteral("passName"));
    m_ProjectResult = m_Compiled ? result : QJsonObject();
    m_Popup->hide();
    resetLinks();
    m_Left->clear();
    m_Right->clear();
    m_SourceRows.clear();
    m_Function->clear();
    m_Function->setEnabled(false);
    m_File->clear();
    m_File->setToolTip(QString());
    m_History.clear();
    m_LastFind.clear();
    m_Back->setEnabled(false);
    m_Definitions.clear();
    m_Spans.clear();
    m_FileIDs.clear();
    m_DeclarationRows.clear();
    m_WrapperRows.clear();
    m_Active = -1;
    m_Suggestion = suggestion;
    const auto peer = result.value(QStringLiteral("peer")).toObject();
    m_Both = m_Compiled && !peer.isEmpty();
    const int primary = m_Both && field(result, "stage") == QLatin1String("frag") ? 1 : 0;
    m_Stages[0] = StageData();
    m_Stages[1] = StageData();
    readStage(primary, result);
    if(m_Both)
      readStage(1 - primary, peer);
    {
      QSignalBlocker guard(m_HotStage);
      m_HotStage->clear();
      for(int stage = 0; stage <= int(m_Both); ++stage)
        m_HotStage->addItem(m_Stages[stage].tag);
      m_HotStage->setEnabled(m_Both);
    }
    if(m_Mode->currentIndex() == Hot::Instructions)
      configureColumns();
    m_Sources = result.value(QStringLiteral("sources")).toArray();
    int best = 0;
    const auto &active = m_Stages[primary];
    {
      QSignalBlocker blocker(m_File);
      auto appendFile = [&](const QJsonObject &source) {
        const auto path = field(source, "file");
        const int idx = m_File->count();
        m_FileIDs.insert(path, idx);
        m_File->addItem(
            QFileInfo(path).fileName() + QStringLiteral("   ·   ") +
                stageCounts(m_Stages[0].totals.value(path), m_Stages[1].totals.value(path)),
            path);
        m_File->setItemData(idx, path, Qt::ToolTipRole);
        if(active.totals.value(path) > active.totals.value(m_File->itemData(best).toString()))
          best = idx;
      };
      for(const auto &v : m_Sources)
        appendFile(v.toObject());
      for(const auto &v : peer.value(QStringLiteral("sources")).toArray())
      {
        if(!m_FileIDs.contains(field(v.toObject(), "file")))
        {
          m_Sources.append(v);
          appendFile(v.toObject());
        }
      }
      if(active.totals.value(m_File->itemData(0).toString()))
        best = 0;
      best = m_FileIDs.value(active.entryFile, best);
      m_File->setCurrentIndex(best);
    }
    const int entryLine = active.entryLine;
    activateStage(primary);
    const auto &ops = active.ops;
    QString label = field(ops, "source");
    if(m_Compiled)
    {
      QStringList parts{field(result, "passName")};
      if(number(result, "lod"))
        parts << QStringLiteral("LOD %1").arg(number(result, "lod"));
      parts << field(result, "platform");
      if(m_Both)
        parts << QStringLiteral("VS / %1 · FS / %2").arg(m_Stages[0].entryName, m_Stages[1].entryName);
      else
        parts << m_Stage->currentText() + QStringLiteral(" / ") + field(result, "entry");
      if(!field(result, "keywords").isEmpty())
        parts << field(result, "keywords");
      const QString opt = field(result, "optimization");
      parts << QStringLiteral("SPIR-V (%1)").arg(opt.isEmpty() ? QStringLiteral("-Od") : opt);
      label = tr("Project rebuild · %1").arg(parts.join(QStringLiteral(" · ")));
      if(!field(m_Capture, "captureShader").isEmpty())
        label = field(m_Capture, "captureShader") + QStringLiteral(" · ") + label;
    }
    else if(!field(m_Capture, "captureShader").isEmpty())
      label = tr("Capture · %1 · %2").arg(field(m_Capture, "captureShader"), label);
    m_SummaryText =
        tr("%1   |   %2 static instructions · %3 mapped").arg(label).arg(active.total).arg(active.mapped);
    if(m_Both)
      m_SummaryText =
          label + QStringLiteral("   |   ") +
          tr("Static instructions · %1").arg(stageCounts(m_Stages[0].total, m_Stages[1].total));
    if(!field(result, "peerError").isEmpty())
      m_SummaryText +=
          QStringLiteral("   |   ") + tr("Other stage unavailable. Hover for details.");
    if(!m_Compiled && !ops.contains(QStringLiteral("functionOps")))
      m_SummaryText = label;
    if(!suggestion.isEmpty())
      m_SummaryText += QStringLiteral("   |   ") + suggestion;
    refreshSummary();
    m_Summary->setToolTip((field(ops, "source") + QLatin1Char('\n') + field(result, "peerError"))
                              .trimmed()
                              .toHtmlEscaped());
    m_Busy = false;
    if(!m_Sources.isEmpty())
    {
      showFile(best);
      if(entryLine > 0 && m_SourceRows.contains(entryLine))
      {
        const int fn = m_Function->findData(entryLine);
        if(fn > 0)
          m_Function->setCurrentIndex(fn);
        locate(best, entryLine, false);
      }
      else
        selectHot();
    }
    else
      status(tr(
          "No matching source. Inspect compiled functions and blocks, or open a Unity project."));
    if(!m_Compiled && !result.contains(QStringLiteral("ops")))
      status(tr("Waiting for capture analysis…"));
    else if(m_Asm.isEmpty())
      status(tr("No disassembly. Check spirv-dis.exe and shader debug information."));
  }

  // Split a declaration only where the compiler produced a proven entry wrapper.
  // Never infer that all work attributed to a function's first line is synthetic.
  QJsonObject remainder(QJsonObject obj, const QJsonObject &removed)
  {
    auto cats = obj.value(QStringLiteral("categories")).toObject();
    const auto subtract = removed.value(QStringLiteral("categories")).toObject();
    for(auto it = subtract.begin(); it != subtract.end(); ++it)
      cats[it.key()] = cats.value(it.key()).toInt() - it.value().toInt();
    obj[QStringLiteral("count")] = number(obj, "count") - number(removed, "count");
    obj[QStringLiteral("categories")] = cats;
    obj.remove(QStringLiteral("wrapper"));
    if(!removed.isEmpty())
    {
      // Maxima are not additive. Never copy a wrapper's peak to the remaining instructions.
      obj.remove(QStringLiteral("pressurePeak"));
      obj.remove(QStringLiteral("risk"));
      auto memory = obj.value(QStringLiteral("memoryBreakdown")).toObject();
      const auto part = removed.value(QStringLiteral("memoryBreakdown")).toObject();
      if(part.isEmpty())
        obj.remove(QStringLiteral("memoryBreakdown"));
      else
      {
        for(auto it = part.begin(); it != part.end(); ++it)
          memory[it.key()] = memory.value(it.key()).toInt() - it.value().toInt();
        obj[QStringLiteral("memoryBreakdown")] = memory;
      }
    }
    return obj;
  }

  static void addOp(QJsonObject &obj, const QJsonObject &op)
  {
    auto mem = obj.value(QStringLiteral("memoryBreakdown")).toObject();
    const auto key = field(op, "memoryClass");
    if(mem.isEmpty())
      for(auto k : {"temporaryLoad", "temporaryStore", "resourceLoad", "resourceStore", "otherLoad",
                    "otherStore"})
        mem[QLatin1String(k)] = 0;
    if(!key.isEmpty())
      mem[key] = mem.value(key).toInt() + 1;
    obj[QStringLiteral("memoryBreakdown")] = mem;
    const auto peak = QStringLiteral("pressurePeak");
    const auto value = op.value(peak);
    if(!value.isDouble() || obj.value(peak).isNull())
      obj[peak] = QJsonValue(QJsonValue::Null);
    else
      obj[peak] = qMax(obj.value(peak).toInt(), value.toInt());
  }

  void splitFunction(Row *group, const QString &path, int line, int last)
  {
    Row *wrapper = nullptr, *direct = nullptr, *body = nullptr;
    auto part = [&](Row *&row, const QString &title, int kind) {
      if(!row)
      {
        row = new Row(group);
        row->setData(0, Index, line);
        row->setData(0, Kind, kind);
        row->setText(3, title);
        if(kind == Body)
          row->setData(0, Last, last);
      }
    };
    QMap<QString, Row *> breakdown;
    for(int stage = 0; stage <= int(m_Both); ++stage)
    {
      const auto &stageData = m_Stages[stage];
      const auto span = stageData.spans.value(path).value(line);
      const auto decl = stageData.lines.value(path).value(line);
      auto generated = span.value(QStringLiteral("wrapper")).toObject();
      QJsonObject directMetrics;
      if(number(generated, "count"))
      {
        part(wrapper, tr("Compiler-generated entry wrapper"), Wrapper);

        m_WrapperRows[line] = wrapper;
        QMap<QString, QJsonObject> counts;
        for(const auto &v : stageData.ops.value(QStringLiteral("instructionAsm")).toArray())
        {
          const auto op = v.toObject();
          if(number(op, "line") != line || field(op, "file") != path)
            continue;
          if(!op.value(QStringLiteral("wrapper")).toBool())
          {
            addOp(directMetrics, op);
            continue;
          }
          addOp(generated, op);
          const auto name = opcode(op);
          auto &obj = counts[name];
          addOp(obj, op);
          obj[QStringLiteral("count")] = number(obj, "count") + 1;
          auto cats = obj.value(QStringLiteral("categories")).toObject();
          const auto category = field(op, "category");
          cats[category] = cats.value(category).toInt() + 1;
          obj[QStringLiteral("categories")] = cats;
        }
        stats(wrapper, generated, false, stage);
        for(auto it = counts.cbegin(); it != counts.cend(); ++it)
        {
          auto &child = breakdown[it.key()];
          if(!child)
          {
            child = new Row(wrapper);
            child->setData(0, Index, line);
            child->setData(0, Kind, Wrapper);
            child->setData(0, Operation, it.key());
            child->setText(3, it.key());
          }
          stats(child, it.value(), false, stage);
        }
      }
      auto rest = remainder(decl, generated);
      if(!directMetrics.isEmpty())
        rest[QStringLiteral("pressurePeak")] = directMetrics.value(QStringLiteral("pressurePeak"));
      if(number(rest, "count") > 0)
      {
        part(direct, tr("Declaration line · origin uncertain"), Declaration);
        m_DeclarationRows.insert(line, direct);
        stats(direct, rest, false, stage);
      }
      if(!decl.isEmpty() || group->childCount() ||
         (m_Both && m_Stages[1 - stage].lines.value(path).contains(line)))
      {
        auto inside = remainder(span, decl);
        if(!decl.isEmpty())
        {
          const auto &lines = stageData.lines.constFind(path);
          int peak = -1;
          if(lines != stageData.lines.cend())
            for(auto it = lines.value().upperBound(line);
                it != lines.value().cend() && it.key() <= last; ++it)
            {
              int p = Hot::value(it.value(), Hot::Peak);
              if(p < 0)
              {
                peak = -1;
                break;
              }
              peak = qMax(p, peak);
            }
          if(peak >= 0)
            inside[QStringLiteral("pressurePeak")] = peak;
        }
        if(number(inside, "count") > 0)
        {
          part(body, tr("Directly mapped function body"), Body);
          stats(body, inside, false, stage);
        }
      }
    }
  }

  QString opcode(const QJsonObject &op) const
  {
    return field(op, "text").section(QStringLiteral(" = "), -1).section(QLatin1Char(' '), 0, 0);
  }

  void showFile(int index)
  {
    if(index < 0 || index >= m_Sources.size())
      return;
    m_Busy = true;
    m_Left->setUpdatesEnabled(false);
    m_Left->clear();
    m_Function->clear();
    m_SourceRows.clear();
    m_DeclarationRows.clear();
    auto source = m_Sources.at(index).toObject();
    const auto path = field(source, "file");
    auto lines = field(source, "text").split(QLatin1Char('\n'));
    const auto funcs = m_Spans.value(path);
    m_WrapperRows.clear();
    int last = 0;
    Row *group = nullptr;
    m_Function->addItem(tr("Functions in this file"));
    for(int i = 1; i <= lines.size(); i++)
    {
      const auto span = funcs.value(i);
      if(i > last)
        group = nullptr;
      auto row = new Row(group ? group : m_Left->invisibleRootItem());
      m_SourceRows.insert(i, row);
      QString code = lines.at(i - 1);
      if(code.endsWith(QLatin1Char('\r')))
        code.chop(1);
      row->setText(3, code.replace(QLatin1Char('\t'), QStringLiteral("    ")));
      row->setText(2, QString::number(i));
      row->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
      row->setData(0, Index, i);
      if(!span.isEmpty())
      {
        group = row;
        last = number(span, "last");
        row->setData(0, Last, last);
        for(int stage = 0; stage <= int(m_Both); ++stage)
          stats(row, m_Stages[stage].spans.value(path).value(i), true, stage);
        if(last > i)
          splitFunction(row, path, i, last);
        m_Function->addItem(
            QStringLiteral("%1   ·   %2   L%3")
                .arg(field(span, "name"),
                     stageCounts(number(m_Stages[0].spans.value(path).value(i), "count"),
                                 number(m_Stages[1].spans.value(path).value(i), "count")))
                .arg(i),
            i);
      }
      else
        for(int stage = 0; stage <= int(m_Both); ++stage)
          stats(row, m_Stages[stage].lines.value(path).value(i), false, stage);
    }
    m_Function->setEnabled(m_Function->count() > 1);
    if(!m_Fold->isChecked())
      m_Left->expandToDepth(0);
    m_Left->setUpdatesEnabled(true);
    m_File->setToolTip(path);
    m_Left->horizontalScrollBar()->setValue(0);
    m_Busy = false;
  }

  void populate(Row *row)
  {
    auto it = m_Ranges.find(row);
    if(it == m_Ranges.end())
      return;
    auto list = it.value();
    m_Ranges.erase(it);
    const bool dark = palette().color(QPalette::Base).lightness() < 128;
    for(int idx : list)
    {
      const auto inst = m_Asm.at(idx).toObject();
      const QString key = field(inst, "category");
      QString tag = QStringLiteral("—");
      int hue = -1;
      if(key == QLatin1String("aluInputInterpolation"))
      {
        tag = QStringLiteral("INTERP");
        hue = 190;
      }
      else if(key.startsWith(QLatin1String("alu")))
      {
        tag = QStringLiteral("ALU");
        hue = 205;
      }
      else if(key == QLatin1String("memorySample"))
      {
        tag = QStringLiteral("TEX");
        hue = 153;
      }
      else if(key == QLatin1String("memoryLoad"))
      {
        tag = QStringLiteral("LOAD");
        hue = 40;
      }
      else if(key == QLatin1String("memoryStore"))
      {
        tag = QStringLiteral("STORE");
        hue = 8;
      }
      else if(key == QLatin1String("controlFlow"))
      {
        tag = QStringLiteral("FLOW");
        hue = 285;
      }
      auto child = new Row(row);
      m_AsmRows.insert(idx, child);
      child->setText(2, tag);
      child->setData(0, Index, idx);
      child->setText(3, field(inst, "text"));
      QJsonObject detail;
      addOp(detail, inst);
      detail[QStringLiteral("categories")] = QJsonObject{{key, 1}};
      child->setToolTip(3, Hot::detail(detail));
      if(number(inst, "line"))
        child->setText(0, QStringLiteral("L%1").arg(number(inst, "line")));
      if(hue >= 0)
      {
        QColor color = QColor::fromHsv(hue, dark ? 120 : 218, dark ? 248 : 139);
        child->setForeground(2, color);
        child->setForeground(3, color);
      }
    }
  }
  void resetLinks()
  {
    m_Links.clear();
    m_Current = -1;
    m_Position->clear();
    m_Prev->setEnabled(false);
    m_Next->setEnabled(false);
  }
  void focusRow(QTreeWidget *tree, Row *row)
  {
    if(!row)
      return;
    m_Busy = true;
    for(auto parent = row->parent(); parent; parent = parent->parent())
      parent->setExpanded(true);
    tree->setCurrentItem(row, tree->isColumnHidden(0) ? 4 : 0,
                         QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    tree->scrollToItem(row, QAbstractItemView::PositionAtCenter);
    m_Busy = false;
  }
  void selectHot()
  {
    resetLinks();
    Row *best = nullptr;
    int high = -1;
    for(auto row : m_SourceRows)
    {
      auto obj = row->data(m_Active * 4, Stats).toJsonObject();
      if(m_Both && m_Mode->currentIndex() == Hot::Instructions && obj.isEmpty())
        obj = row->data((1 - m_Active) * 4, Stats).toJsonObject();
      const int mode = m_Mode->currentIndex();
      const int value =
          mode == Hot::Pressure ? Hot::value(obj, Hot::Peak)
          : mode == Hot::Memory
              ? Hot::value(obj, Hot::Read) + Hot::value(obj, Hot::Write) + Hot::value(obj, Hot::Temp)
              : number(obj, "count");
      if(!obj.isEmpty() && value > high)
      {
        high = value;
        best = row;
      }
    }
    if(best)
    {
      focusRow(m_Left, best);
      fromSource(best);
    }
    else
      status(tr("No instructions mapped to this file. Select another source file."));
  }
  // Name lookup offers navigation only. Inlining and overloads prevent assigning
  // a definition's instructions to a particular call site without debug evidence.
  QList<QJsonObject> definitions(Row *row) const
  {
    QList<QJsonObject> out;
    if(!row || row->data(0, Last).isValid())
      return out;
    static const QRegularExpression call(QStringLiteral("\\b([A-Za-z_]\\w*)\\s*\\("));
    const auto code = row->text(3).section(QStringLiteral("//"), 0, 0);
    auto it = call.globalMatch(code);
    QSet<QString> seen;
    while(it.hasNext())
    {
      const auto name = it.next().captured(1);
      if(!seen.contains(name))
        out.append(m_Definitions.value(name));
      seen.insert(name);
    }
    return out;
  }

  void locate(int idx, int line, bool remember)
  {
    if(idx < 0 || idx >= m_Sources.size() || line <= 0)
      return;
    if(remember && m_Left->currentItem())
    {
      m_History.push_back(
          qMakePair(m_File->currentIndex(), m_Left->currentItem()->data(0, Index).toInt()));
      if(m_History.size() > 64)
        m_History.removeFirst();
      m_Back->setEnabled(true);
    }
    if(m_File->currentIndex() != idx)
    {
      QSignalBlocker guard(m_File);
      m_File->setCurrentIndex(idx);
      showFile(idx);
    }
    auto row = m_SourceRows.value(line);
    if(row)
    {
      focusRow(m_Left, row);
      fromSource(row);
    }
  }
  void findNext()
  {
    const auto query = m_Find->text().trimmed();
    if(query.isEmpty() || m_Sources.isEmpty())
      return;
    const int start = m_File->currentIndex();
    const bool firstSearch = m_LastFind != query;
    m_LastFind = query;
    const int after =
        !firstSearch && m_Left->currentItem() ? m_Left->currentItem()->data(0, Index).toInt() : 0;
    // Identical expressions can occur in different LODs. Prefer the compiled
    // function range on a fresh search, while still allowing all text matches.
    if(firstSearch)
    {
      const auto path = m_File->currentData().toString();
      const auto spans = m_Spans.value(path);
      for(auto it = spans.cbegin(); it != spans.cend(); ++it)
      {
        const int end = qMin(number(it.value(), "last"), m_SourceRows.size());
        for(int i = it.key(); i <= end; ++i)
        {
          auto row = m_SourceRows.value(i);
          if(row && row->text(3).contains(query, Qt::CaseInsensitive))
          {
            locate(start, i, true);
            return;
          }
        }
      }
    }
    for(int step = 0; step <= m_Sources.size(); ++step)
    {
      const int idx = (start + step) % m_Sources.size();
      const auto text = field(m_Sources.at(idx).toObject(), "text");
      int from = 0, line = 1;
      while(from < text.size())
      {
        int end = text.indexOf(QLatin1Char('\n'), from);
        if(end < 0)
          end = text.size();
        if((step || line > after) && (step < m_Sources.size() || line <= after) &&
           text.midRef(from, end - from).contains(query, Qt::CaseInsensitive))
        {
          locate(idx, line, true);
          return;
        }
        from = end + 1;
        line++;
      }
    }
    status(tr("No matching text in the loaded sources."));
  }
  void updateRangeStatus(int first, int last)
  {
    QStringList totals;
    for(int stage = 0; stage <= int(m_Both); ++stage)
    {
      const auto &stageData = m_Stages[stage];
      const auto info = stageData.lines.value(m_File->currentData().toString());
      int count = 0;
      for(auto it = info.lowerBound(first); it != info.end() && it.key() <= last; ++it)
        count += number(it.value(), "count");
      if(count > 0 && stageData.total > 0)
        totals << QStringLiteral("%1 %2 (%3%)")
                      .arg(stageData.tag)
                      .arg(count)
                      .arg(100.0 * count / stageData.total, 0, 'f', 2);
    }
    status(totals.isEmpty() ? tr("No instructions mapped to lines %1–%2.").arg(first).arg(last)
                            : tr("Lines %1–%2 · mapped instructions   |   %3")
                                  .arg(first)
                                  .arg(last)
                                  .arg(totals.join(QStringLiteral("   |   "))));
  }

  void linkSourceRange(int first, int last, Row *row = nullptr)
  {
    resetLinks();
    const auto file = m_File->currentData().toString();
    const auto refs = m_Indices.value(file);
    for(auto it = refs.lowerBound(first); it != refs.end() && it.key() <= last; ++it)
      m_Links += it.value();
    if(row && row->data(0, Kind).isValid())
    {
      const int kind = row->data(0, Kind).toInt();
      const QString name = row->data(0, Operation).toString();
      m_Links.erase(std::remove_if(m_Links.begin(), m_Links.end(),
                                   [&](int idx) {
                                     const auto op = m_Asm.at(idx).toObject();
                                     const bool generated =
                                         op.value(QStringLiteral("wrapper")).toBool();
                                     if(kind == Body)
                                       return number(op, "line") == first;
                                     if(kind == Declaration)
                                       return generated;
                                     return !generated || (!name.isEmpty() && opcode(op) != name);
                                   }),
                    m_Links.end());
    }
    std::sort(m_Links.begin(), m_Links.end());
    if(m_Links.isEmpty())
    {
      m_Right->setCurrentItem(nullptr);
      status(tr("No instruction is mapped to this line."));
    }
    else
      seek(1);
  }
  void syncFunction(Row *row)
  {
    while(row->parent())
      row = row->parent();
    const int fn = m_Function->findData(row->data(0, Index));
    m_Function->setCurrentIndex(qMax(0, fn));
  }
  void fromSource(Row *row)
  {
    const int first = row->data(0, Index).toInt();
    syncFunction(row);
    if(m_Both && m_Mode->currentIndex() == Hot::Instructions &&
       row->data(m_Active * 4, Stats).isNull() && !row->data((1 - m_Active) * 4, Stats).isNull())
      activateStage(1 - m_Active);
    linkSourceRange(first, qMax(first, row->data(0, Last).toInt()), row);
    if(row->data(0, Kind).isValid())
    {
      if(row->data(0, Kind).toInt() == Wrapper)
        status(
            tr("Compiler-generated entry code, including setup and input/output conversion. "
               "Counted once in the function total."));
      else if(row->data(0, Kind).toInt() == Declaration)
        status(
            tr("These instructions point to the declaration. Their exact origin cannot be "
               "determined."));
      return;
    }
    const auto file = m_File->currentData().toString();
    const auto defs = definitions(row);
    if(!defs.isEmpty())
    {
      QString hint = defs.size() == 1 ? tr("Double-click to inspect %1 (%2 instructions in the "
                                           "definition, counted separately).")
                                            .arg(field(defs.first(), "name"))
                                            .arg(number(defs.first(), "count"))
                                      : tr("Double-click to choose a function definition.");
      const int n = number(row->data(m_Active * 4, Stats).toJsonObject(), "count");
      const auto here = n ? tr("%1 · line %2 · %3 directly mapped instructions")
                                .arg(QFileInfo(file).fileName())
                                .arg(first)
                                .arg(n)
                          : tr("No instruction is mapped to this line.");
      status(here + QStringLiteral("   |   ") + hint);
    }
  }
  void seek(int delta)
  {
    if(m_Links.isEmpty())
      return;
    m_Current = (m_Current + delta + m_Links.size()) % m_Links.size();
    int i = m_Links[m_Current];
    const auto inst = m_Asm.at(i).toObject();
    auto parent = m_BlockRows.value(number(inst, "block"));
    if(parent)
    {
      parent->parent()->setExpanded(true);
      parent->setExpanded(true);
    }
    focusRow(m_Right, m_AsmRows.value(i));
    updatePosition(inst);
  }
  void updatePosition(const QJsonObject &obj)
  {
    // i18n-ignore: Numeric index and total separated by a slash.
    m_Position->setText(QStringLiteral("%1 / %2").arg(m_Current + 1).arg(m_Links.size()));
    for(auto b : {m_Prev, m_Next})
      b->setEnabled(m_Links.size() > 1);
    status(tr("%1 · line %2   |   Static SPIR-V share, not GPU time. Hover over a count for the "
              "breakdown.")
               .arg(QFileInfo(field(obj, "file")).fileName())
               .arg(number(obj, "line")));
  }
  void fromAsm(Row *row)
  {
    resetLinks();
    int i = row->data(0, Index).isValid() ? row->data(0, Index).toInt() : -1;
    auto obj = i < 0 ? row->data(0, Stats).toJsonObject() : m_Asm.at(i).toObject();
    QString file = field(obj, "file");
    int line = number(obj, "line");
    if(!m_FileIDs.contains(file) || !line)
    {
      m_Left->clearSelection();
      status(tr("This instruction has no matching source location."));
      return;
    }
    if(m_File->currentIndex() != m_FileIDs.value(file))
    {
      QSignalBlocker blocker(m_File);
      m_File->setCurrentIndex(m_FileIDs.value(file));
      showFile(m_File->currentIndex());
    }
    auto target = obj.value(QStringLiteral("wrapper")).toBool()
                      ? m_WrapperRows.value(line, m_SourceRows.value(line))
                      : m_DeclarationRows.value(line, m_SourceRows.value(line));
    if(!target)
    {
      m_Left->clearSelection();
      status(tr("Source line is outside the available text."));
      return;
    }
    syncFunction(target);
    focusRow(m_Left, target);
    m_Links = m_Indices.value(file).value(line);
    if(i >= 0 && m_WrapperRows.contains(line))
    {
      const bool generated = obj.value(QStringLiteral("wrapper")).toBool();
      m_Links.erase(
          std::remove_if(m_Links.begin(), m_Links.end(),
                         [&](int idx) {
                           return m_Asm.at(idx).toObject().value(QStringLiteral("wrapper")).toBool() !=
                                  generated;
                         }),
          m_Links.end());
    }
    m_Current = qMax(0, m_Links.indexOf(i));
    updatePosition(obj);
  }

  using Hot = ShaderHotspots;
  QTabBar *m_Mode;
  QComboBox *m_HotStage, *m_Scope;
  QLabel *m_HotInfo, *m_RankHint;
  QPushButton *m_Rank;
  QWidget *m_Panel;
  QTableView *m_Ranking;
  Hot *m_RankModel;
  QSortFilterProxyModel *m_Proxy;
  struct StageData
  {
    QJsonObject ops;
    QHash<QString, QMap<int, QJsonObject>> lines, spans;
    QHash<QString, int> totals;
    QString tag, entryFile, entryName;
    int total = 0, mapped = 0, maximum = 0, entryLine = 0;
  };
  StageData m_Stages[2];
  bool m_Both = false;
  int m_Active = -1;
  QString m_Suggestion;
  QPushButton *m_Dual, *m_Optimize;
  QJsonObject m_Capture, m_ProjectResult;
  QString m_ProjectName;
  QJsonArray m_Sources, m_Asm, m_Passes, m_Matches;
  QComboBox *m_Candidates;
  QPushButton *m_Match, *m_Back, *m_CaptureButton;
  QLineEdit *m_Find;
  QString m_LastFind, m_SummaryText;
  QTimer m_AutoMatch;
  QPointer<UnityShaderCompare> m_Comparison;
  QString m_Revision;
  bool m_ComparePending = false;
  QVector<QPair<int, int>> m_History;
  QHash<QString, QList<QJsonObject>> m_Definitions;
  QHash<QString, int> m_FileIDs;
  QHash<QString, QMap<int, QJsonObject>> m_Spans;
  QHash<QString, QMap<int, QVector<int>>> m_Indices;
  QHash<Row *, QVector<int>> m_Ranges;
  QHash<int, Row *> m_SourceRows, m_AsmRows, m_DeclarationRows, m_WrapperRows;
  QVector<Row *> m_BlockRows;
  QVector<int> m_Links;
  int m_Current = -1, m_DefaultPass = 0;
  bool m_Busy = false, m_Compiled = false;
  QPointer<QProcess> m_Worker;
  ShaderInstructionPopup *m_Popup;
  QWidget *m_Form, *m_Failure;
  QLabel *m_FailureText;
  QString m_Diagnostic;
  QToolButton *m_Keywords;
  QMenu *m_Menu;
  QLineEdit *m_Project, *m_Source, *m_Host, *m_Entry, *m_Keys;
  QComboBox *m_Pass, *m_Stage, *m_Platform, *m_File, *m_Function;
  QPushButton *m_Unity, *m_Prev, *m_Next, *m_Fold, *m_Cancel;
  QLabel *m_Status, *m_Summary, *m_Position;
  QTreeWidget *m_Left, *m_Right;
};
}
QWidget *ShaderSourceExplorer::controls(QWidget *parent, ICaptureContext &ctx,
                                        std::function<QJsonObject()> snapshot)
{
  return new ReportControls(parent, ctx, std::move(snapshot));
}

QWidget *ShaderSourceExplorer::open(QWidget *parent, ICaptureContext &ctx, const QJsonObject &capture)
{
  auto window = new SourceExplorer(parent, ctx, capture);
  window->show();
  return window;
}

void ShaderSourceExplorer::follow(QWidget *dialog, const QJsonObject &capture, bool sameShader)
{
  if(dialog)
    static_cast<SourceExplorer *>(dialog)->follow(capture, sameShader);
}

void ShaderSourceExplorer::updateCapture(QWidget *dialog, const QJsonObject &capture)
{
  if(dialog)
    static_cast<SourceExplorer *>(dialog)->updateCapture(capture);
}


void ShaderSourceExplorer::compare(QWidget *dialog, const QString &revision)
{
  if(dialog)
    static_cast<SourceExplorer *>(dialog)->openComparison(revision);
}

bool ShaderSourceExplorer::isUnitySource(const QString &path)
{
  auto ext = QFileInfo(path).suffix().toLower();
  return ext == QLatin1String("shader") || ext == QLatin1String("compute") ||
         ext == QLatin1String("hlsl") || ext == QLatin1String("cginc");
}
