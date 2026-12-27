#pragma once
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDragEnterEvent>
#include <QFileDialog>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <memory>
#include "ShaderHotspots.h"

inline QString SaveShaderReports(const QDir &dir, QString name, const QStringList &files)
{
  name = name.section(QLatin1Char('/'), -1).section(QLatin1Char('\\'), -1);
  name.replace(QRegularExpression(QStringLiteral("[^\\p{L}\\p{N}_.-]")), QStringLiteral("_"));
  const QString suffix =
      QStringLiteral("BreadFrames/ShaderReports/%1-%2-XXXXXX")
          .arg(name.isEmpty() ? QStringLiteral("Shader") : name.left(36),
               QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz")));
  for(const QString &root : {QCoreApplication::applicationDirPath(),
                             QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)})
  {
    if(root.isEmpty())
      continue;
    const auto path = QDir(root).filePath(suffix);
    if(!QDir().mkpath(QFileInfo(path).absolutePath()))
      continue;
    QTemporaryDir output(path);
    if(!output.isValid())
      continue;
    bool ok = true;
    // Reuse the atomically reserved directory's random suffix in the filenames too.
    // Copying multiple reports out of their folders must never collide.
    const QString prefix = QDir(output.path()).dirName();
    for(const auto &file : files)
    {
      const QString target = prefix + QLatin1Char('.') + QFileInfo(file).suffix();
      ok = ok && QFile::copy(dir.filePath(file), output.filePath(target));
    }
    if(!ok)
      continue;
    output.setAutoRemove(false);
    return output.path();
  }
  return {};
}

// Both the dock and the source view own this dialog through the same SourceExplorer.
// Keep the original compilation settings and only the compact measurements in memory.
class UnityShaderCompare final : public QDialog
{
  Q_DECLARE_TR_FUNCTIONS(UnityShaderCompare)
  using Hot = ShaderHotspots;
  class Cell : public QTableWidgetItem
  {
  public:
    explicit Cell(const QString &label) : QTableWidgetItem(label) {}
    bool operator<(const QTableWidgetItem &other) const override
    {
      const auto a = data(Qt::UserRole), b = other.data(Qt::UserRole);
      if(a.isValid() && b.isValid())
        return a.toDouble() < b.toDouble();
      if(a.isValid() != b.isValid())
        return !a.isValid();
      return QTableWidgetItem::operator<(other);
    }
  };

public:
  UnityShaderCompare(QWidget *owner, const QJsonObject &job, bool rdc = false)
      : QDialog(owner, Qt::Window | Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint),
        m_Job(job),
        m_Rdc(rdc)
  {
    setObjectName(QStringLiteral("taUnityCompare"));
    setWindowTitle(tr("Unity shader comparison"));
    if(m_Rdc)
    {
      setWindowTitle(tr("RDC draw comparison"));
      setObjectName(QStringLiteral("taDrawComparison"));
    }
    setAcceptDrops(!m_Rdc);
    resize(940, 690);
    auto layout = new QVBoxLayout(this);
    auto line = [&]() {
      auto h = new QHBoxLayout;
      layout->addLayout(h);
      return h;
    };
    auto label = [&](const char *id) {
      auto l = new QLabel;
      l->setObjectName(QLatin1String(id));
      l->setTextFormat(Qt::PlainText);
      l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
      l->setTextInteractionFlags(Qt::TextSelectableByMouse);
      l->setWordWrap(true);
      layout->addWidget(l);
      return l;
    };
    m_Title = label("taDiffContext");
    m_Title->setText(QFileInfo(str(job, "source")).fileName());
    auto h = line();
    auto button = [&](const char *id, const QString &text) {
      auto b = new QPushButton(text);
      b->setObjectName(QLatin1String(id));
      b->setAutoDefault(false);
      h->addWidget(b);
      return b;
    };
    m_Base = button("taDiffBaseline", tr("Reset baseline"));
    m_Base->setToolTip(
        tr("Recompile the original project files and replace the saved measurements."));
    m_Input = new QLineEdit;
    m_Input->setObjectName(QStringLiteral("taDiffInput"));
    m_Input->setPlaceholderText(
        tr("Drop a modified .shader, .hlsl or .cginc here, or leave empty to reread the project."));
    m_Input->setClearButtonEnabled(true);
    m_Input->setAcceptDrops(false);
    h->addWidget(m_Input, 1);
    m_Browse = button("taDiffBrowse", tr("Browse…"));
    m_Run = button("taDiffRun", tr("Compare"));
    m_Stop = button("taDiffStop", tr("Cancel"));
    h = line();
    m_Include = new QComboBox;
    m_Include->setObjectName(QStringLiteral("taDiffInclude"));
    m_Include->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_Include->setToolTip(
        tr("If the copy has a different name, choose the original file to replace for this "
           "compilation only."));
    h->addWidget(m_Include, 1);
    m_Summary = label("taDiffSummary");
    m_Insight = label("taDiffInsight");
    auto font = m_Summary->font();
    font.setBold(true);
    m_Summary->setFont(font);
    h = line();
    m_Stage = new QComboBox;
    m_Stage->setObjectName(QStringLiteral("taDiffStage"));
    h->addWidget(m_Stage);
    m_Filter = new QComboBox;
    m_Filter->setObjectName(QStringLiteral("taDiffFilter"));
    m_Filter->addItems({tr("Overview"), tr("Instructions"), tr("Mali estimates"), tr("All metrics")});
    if(!m_Rdc)
      m_Filter->addItem(tr("Function hotspots"));
    h->addWidget(m_Filter);
    m_Measure = new QComboBox;
    m_Measure->setObjectName(QStringLiteral("taDiffMeasure"));
    m_Measure->addItems(Hot::labels());
    m_Measure->hide();
    h->addWidget(m_Measure);
    connect(m_Measure, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this]() { display(); });
    m_Changed = new QCheckBox(tr("Changes only"));
    m_Changed->setObjectName(QStringLiteral("taDiffChanged"));
    h->addWidget(m_Changed);
    h->addStretch();
    auto copy = button("taDiffCopy", tr("Copy table"));
    m_Export = button("taDiffExport", tr("Export MD + JSON"));
    m_Export->setVisible(!m_Rdc);
    m_Export->setToolTip(
        tr("Export all compared stages and mapped hotspots from this comparison."));
    connect(m_Export, &QPushButton::clicked, this, [this]() { start(false, true); });
    m_Folder = button("taDiffFolder", tr("Open folder"));
    m_Folder->hide();
    connect(m_Folder, &QPushButton::clicked, this,
            [this]() { QDesktopServices::openUrl(QUrl::fromLocalFile(m_Folder->toolTip())); });
    m_Table = new QTableWidget(0, 6);
    m_Table->setObjectName(QStringLiteral("taDiffTable"));
    m_Table->setHorizontalHeaderLabels(
        {tr("Group"), tr("Metric"), tr("Before"), tr("After"), tr("Delta"), tr("Change (%)")});
    m_Table->verticalHeader()->hide();
    m_Table->verticalHeader()->setDefaultSectionSize(qMax(23, fontMetrics().height() + 7));
    m_Table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_Table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_Table->setAlternatingRowColors(true);
    m_Table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    auto header = m_Table->horizontalHeader();
    header->setSectionResizeMode(QHeaderView::ResizeToContents);
    header->setSectionResizeMode(1, QHeaderView::Stretch);
    header->setMinimumSectionSize(92);
    header->setSectionsClickable(true);
    header->setSortIndicator(-1, Qt::AscendingOrder);
    connect(header, &QHeaderView::sectionClicked, this, [this, header](int column) {
      m_SortOrder =
          ((column == m_Sort && m_SortOrder == Qt::DescendingOrder) ||
           (m_Sort < 0 && m_Filter->currentIndex() == 4 && column == (m_After.isEmpty() ? 2 : 3)))
              ? Qt::AscendingOrder
              : Qt::DescendingOrder;
      m_Sort = column;
      header->setSortIndicatorShown(true);
      header->setSortIndicator(column, m_SortOrder);
      m_Table->sortItems(column, m_SortOrder);
    });
    connect(m_Table, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
      if(m_Filter->currentIndex() == 4)
        lineDetails(row);
    });
    layout->addWidget(m_Table, 1);
    m_Message = new QPlainTextEdit;
    m_Message->setObjectName(QStringLiteral("taDiffStatus"));
    m_Message->setReadOnly(true);
    m_Message->setMaximumHeight(fontMetrics().height() * 4 + 10);
    m_Message->setMinimumHeight(fontMetrics().height() * 2 + 8);
    layout->addWidget(m_Message);
    label("taDiffHint")
        ->setText(m_Rdc ? tr("◆ Mali estimate. GLES counts use recompiled GLSL, Vulkan uses "
                             "captured SPIR-V. GPU ms cover the whole replayed draw. Hover the "
                             "title for event paths.")
                        : tr("After − before. ◆ marks the estimated Mali bottleneck. Temporary "
                             "operations do not measure bandwidth. FP16 share is neutral. Static "
                             "estimates are not device time."));
    if(m_Rdc)
    {
      for(auto b : {m_Base, m_Browse, m_Run, m_Stop})
        b->hide();
      m_Input->hide();
    }
    connect(m_Base, &QPushButton::clicked, this, [this]() { start(true); });
    connect(m_Run, &QPushButton::clicked, this, [this]() { start(false); });
    connect(m_Input, &QLineEdit::returnPressed, this, [this]() {
      if(m_Run->isEnabled())
        start(false);
    });
    connect(m_Input, &QLineEdit::textChanged, this, [this]() {
      m_Include->setVisible(isInclude());
      invalidate();
    });
    connect(m_Include, qOverload<int>(&QComboBox::activated), this, [this]() { invalidate(); });
    connect(m_Stop, &QPushButton::clicked, this, [this]() { stop(); });
    connect(m_Stage, qOverload<int>(&QComboBox::currentIndexChanged), this, [this]() { display(); });
    connect(m_Filter, qOverload<int>(&QComboBox::currentIndexChanged), this, [this]() { display(); });
    connect(m_Changed, &QCheckBox::toggled, this, [this]() { display(); });
    connect(m_Browse, &QPushButton::clicked, this, [this]() {
      QPointer<UnityShaderCompare> self(this);
      QString path = QFileDialog::getOpenFileName(
          this, tr("Open modified Unity shader"), QFileInfo(str(m_Job, "source")).absolutePath(),
          tr("Shader files (*.shader *.hlsl *.cginc *.compute *.hlsli *.inc *.cg *.h)"));
      if(self && !path.isEmpty())
        useFile(path);
    });
    connect(copy, &QPushButton::clicked, this, [this]() {
      if(!m_Table->rowCount())
        return;
      QStringList lines{m_Title->text(), m_Summary->text(), m_Stage->currentText(),
                        m_Insight->text(), m_Message->toPlainText()};
      for(int row = -1; row < m_Table->rowCount(); ++row)
      {
        QStringList cells;
        for(int col = 0; col < m_Table->columnCount(); ++col)
          cells << (row < 0 ? m_Table->horizontalHeaderItem(col) : m_Table->item(row, col))->text();
        lines << cells.join(QLatin1Char('\t'));
      }
      QApplication::clipboard()->setText(lines.join(QLatin1Char('\n')));
    });
    m_Include->hide();
    busy(false);
  }

  void showDraws(const QJsonObject &before, const QJsonObject &after)
  {
    m_Before = before;
    m_After = after;
    auto left = m_Before.value(QStringLiteral("draw")).toObject(),
         right = m_After.value(QStringLiteral("draw")).toObject();
    auto path = [](const QJsonObject &draw) {
      QStringList names;
      for(const auto &item : draw.value(QStringLiteral("markers")).toArray())
        names << item.toString();
      return names.join(QStringLiteral(" / "));
    };
    auto describe = [&](const QJsonObject &obj) {
      auto draw = obj.value(QStringLiteral("draw")).toObject();
      auto shaders = obj.value(QStringLiteral("stages")).toArray();
      const auto shader = shaders.first().toObject();
      const auto replay = str(draw, "replayTarget") == QLatin1String("remote") ? tr("Remote replay")
                                                                               : tr("Local replay");
      QString desc =
          tr("%1 · Frame %2 · EID %3 · %4 · %5 · %6 · %7")
              .arg(str(draw, "captureName"))
              .arg(draw.value(QStringLiteral("frameNumber")).toInt())
              .arg(draw.value(QStringLiteral("eid")).toInt())
              .arg(str(shader, "captureShader"), str(draw, "api"), str(obj, "maliCore"), replay);
      if(!str(shader, "capturePass").isEmpty())
        desc += QStringLiteral(" · ") + str(shader, "capturePass");
      return desc;
    };
    auto title = QStringLiteral("A   %1\nB   %2").arg(describe(before), describe(after));
    m_Title->setText(title);
    m_Title->setToolTip(
        (title + QStringLiteral("\nA   ") + path(left) + QStringLiteral("\nB   ") + path(right))
            .toHtmlEscaped());
    QStringList notes;
    const bool format = str(left, "api") == str(right, "api");
    bool sameCore =
        !str(before, "maliCore").isEmpty() && str(before, "maliCore") == str(after, "maliCore");
    if(!sameCore)
      notes << tr("Mali targets differ. Cycle and register comparisons are hidden.");
    auto inputs = before.value(QStringLiteral("stages")).toArray();
    bool different = path(left) != path(right);
    for(const auto *key :
        {"vertexCount", "triangleCount", "indexCount", "instanceCount", "topology"})
      different |= left.value(QLatin1String(key)) != right.value(QLatin1String(key));
    QStringList missing;
    for(const auto &item : inputs)
    {
      auto x = item.toObject();
      auto k = str(x, "stage");
      auto y = stage(after, k);
      if(!format || y.isEmpty() || str(x, "capturePlatform") != str(y, "capturePlatform") ||
         str(x.value(QStringLiteral("ops")).toObject(), "source") !=
             str(y.value(QStringLiteral("ops")).toObject(), "source"))
      {
        missing << tag(k);
        continue;
      }
      for(auto id : {"captureShader", "capturePass", "captureLOD", "captureKeywords", "entry"})
        different |= x.value(QLatin1String(id)) != y.value(QLatin1String(id));
      m_Stage->addItem(tag(k) + QStringLiteral(" · ") + str(x, "entry"), k);
    }
    for(const auto &item : after.value(QStringLiteral("stages")).toArray())
    {
      auto k = str(item.toObject(), "stage");
      if(stage(before, k).isEmpty())
        missing << tag(k);
    }
    if(!missing.isEmpty())
      notes << tr("Missing stage or incompatible API / format: %1")
                   .arg(missing.join(QStringLiteral(", ")));
    if(different)
      notes << tr(
          "Shader, variant, event path or geometry differs. Check that A and B represent the same "
          "workload.");
    if(str(left, "captureName") == str(right, "captureName") &&
       left.value(QStringLiteral("eid")) == right.value(QStringLiteral("eid")) &&
       left.value(QStringLiteral("frameNumber")) == right.value(QStringLiteral("frameNumber")))
      notes << tr(
          "The file name, frame and EID match. Check that you selected the intended captures.");
    m_SameReplay = format && str(left, "replayTarget") == str(right, "replayTarget") &&
                   str(left, "replayDevice") == str(right, "replayDevice") &&
                   str(left, "replayVendor") == str(right, "replayVendor");
    if(!m_SameReplay)
      notes << tr("Replay targets differ. GPU time deltas are hidden.");
    else if(!left.contains(QStringLiteral("gpuMs")) || !right.contains(QStringLiteral("gpuMs")))
      notes << tr(
          "GPU time unavailable. Run Ctrl+T in both captures before saving A and comparing B.");
    if(m_Stage->count() == 0)
      notes.prepend(tr("No comparable stages. Select the same API and shader stage."));
    else
      m_Stage->setCurrentIndex(qMax(0, m_Stage->findData(QStringLiteral("frag"))));
    if(!sameCore)
    {
      hideMali(m_Before);
      hideMali(m_After);
    }
    notes << tr(
        "Only the selected draws are compared. Matching EIDs do not establish matching work.");
    m_Message->setPlainText(notes.join(QLatin1Char('\n')));
    display();
    show();
    raise();
  }

  ~UnityShaderCompare() override
  {
    if(m_Process)
      m_Process->kill();
  }
  bool matches(const QJsonObject &job) const { return m_Job == job; }
  void present(const QString &file)
  {
    if(isMinimized())
      showNormal();
    show();
    raise();
    activateWindow();
    if(!file.isEmpty())
      useFile(file);
    else if(m_Before.isEmpty() && !m_Process)
      start(true);
  }

protected:
  void done(int code) override
  {
    if(m_Process)
      stop();
    QDialog::done(code);
  }
  void dragEnterEvent(QDragEnterEvent *e) override
  {
    auto list = e->mimeData()->urls();
    if(!m_Process && list.size() == 1 && list.first().isLocalFile())
      e->acceptProposedAction();
  }
  void dropEvent(QDropEvent *e) override
  {
    auto list = e->mimeData()->urls();
    if(!m_Process && list.size() == 1 && list.first().isLocalFile())
    {
      e->setDropAction(Qt::CopyAction);
      e->accept();
      useFile(list.first().toLocalFile());
    }
  }

private:
  static QString str(const QJsonObject &obj, const char *key)
  {
    return obj.value(QLatin1String(key)).toString();
  }
  bool isInclude() const
  {
    const auto suffix = QFileInfo(m_Input->text().trimmed()).suffix().toLower();
    return !suffix.isEmpty() && suffix != QLatin1String("shader") &&
           suffix != QLatin1String("compute");
  }
  void useFile(const QString &file)
  {
    if(m_Process && !m_Before.isEmpty())
      stop();
    m_Include->setCurrentIndex(0);
    m_Input->setText(QDir::fromNativeSeparators(file));
    m_Input->setToolTip(file.toHtmlEscaped());
    if(m_Before.isEmpty())
    {
      m_AutoRun = true;
      if(!m_Process)
        start(true);
    }
    else
      start(false);
  }
  void invalidate()
  {
    if(!m_Before.isEmpty())
    {
      m_After = {};
      m_Export->setEnabled(false);
      m_Folder->hide();
      display();
      m_Message->setPlainText(
          tr("Select Compare to recompile. No project files will be overwritten."));
    }
  }
  void busy(bool running)
  {
    m_Stop->setEnabled(running);
    m_Export->setEnabled(!running && !m_After.isEmpty() && !m_Rdc);
    m_Run->setEnabled(!running && !m_Before.isEmpty());
    m_Input->setEnabled(!running);
    m_Browse->setEnabled(!running);
    m_Include->setEnabled(!running);
    m_Base->setEnabled(!running);
  }
  void stop()
  {
    auto p = m_Process.data();
    m_Process.clear();
    if(p)
      p->kill();
    m_AutoRun = false;
    busy(false);
    m_Message->setPlainText(tr("Cancelled."));
  }
  void error(const QString &detail)
  {
    m_AutoRun = false;
    busy(false);
    m_Message->setPlainText(
        tr("Comparison failed. Check the original pass, LOD, keywords and include selection.\n%1")
            .arg(detail));
  }
  void start(bool baseline, bool exporting = false)
  {
    if(m_Process || (!baseline && m_Before.isEmpty()))
      return;
    m_Folder->hide();
    QJsonObject job;
    if(exporting)
    {
      if(m_After.isEmpty() || m_Rdc)
        return;
      job[QStringLiteral("operation")] = QStringLiteral("hotspotExport");
      job[QStringLiteral("language")] =
          tr("Compare") == QLatin1String("Compare") ? QStringLiteral("en") : QStringLiteral("zh");
      job[QStringLiteral("before")] = m_Before;
      job[QStringLiteral("after")] = m_After;
    }
    else
    {
      job = m_Job;
      if(baseline)
      {
        m_Before = {};
        m_Stage->clear();
        m_Include->clear();
        m_Title->setText(QFileInfo(str(m_Job, "source")).fileName());
      }
      m_After = {};
      display();
      job[QStringLiteral("operation")] =
          baseline ? QStringLiteral("unityBaseline") : QStringLiteral("unityRevision");
      if(!baseline)
      {
        job[QStringLiteral("baselineContextId")] = str(m_Before, "contextId");
        auto path = m_Input->text().trimmed();
        job[QStringLiteral("replacement")] = path.isEmpty() ? str(m_Job, "source") : path;
        if(isInclude() && m_Include->currentIndex() > 0)
          job[QStringLiteral("originalInclude")] = m_Include->currentData().toString();
      }
    }
    auto temp = std::make_shared<QTemporaryDir>();
    const QString file = temp->filePath(QStringLiteral("request.json"));
    QFile f(file);
    const auto bytes = QJsonDocument(job).toJson(QJsonDocument::Compact);
    if(!temp->isValid() || !f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() ||
       !f.flush())
    {
      error(tr("Cannot write the temporary request."));
      return;
    }
    f.close();
    busy(true);
    m_Message->setPlainText(exporting  ? tr("Writing comparison reports…")
                            : baseline ? tr("Compiling the original Unity project files…")
                                       : tr("Compiling the revision with the saved settings…"));
    auto p = new QProcess(QCoreApplication::instance());
    m_Process = p;
    p->setWorkingDirectory(QCoreApplication::applicationDirPath());
    p->setStandardInputFile(QProcess::nullDevice());
    QPointer<UnityShaderCompare> self(this);
    connect(p, &QProcess::errorOccurred, p, [self, p](QProcess::ProcessError e) {
      if(e != QProcess::FailedToStart)
        return;
      p->deleteLater();
      if(!self || self->m_Process != p)
        return;
      self->m_Process.clear();
      self->error(p->errorString());
    });
    connect(
        p, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), p,
        [self, p, temp, baseline, exporting](int code, QProcess::ExitStatus state) {
          p->deleteLater();
          if(!self || self->m_Process != p)
            return;
          self->m_Process.clear();
          QFile out(temp->filePath(QStringLiteral("result.json")));
          QJsonObject result;
          if(out.open(QIODevice::ReadOnly) && out.size() < 48 * 1024 * 1024)
            result = QJsonDocument::fromJson(out.readAll()).object();
          if(exporting)
          {
            self->busy(false);
            QString folder;
            if(!code && state == QProcess::NormalExit && result.value(QStringLiteral("ok")).toBool())
              folder =
                  SaveShaderReports(QDir(temp->path()), str(self->m_Before, "shaderName"),
                                    {QStringLiteral("report.md"), QStringLiteral("report.json")});
            if(folder.isEmpty())
              self->m_Message->setPlainText(
                  tr("Export failed. Check folder permissions and space. %1")
                      .arg(str(result, "error")));
            else
            {
              self->m_Folder->setToolTip(folder);
              self->m_Folder->show();
              self->m_Message->setPlainText(
                  tr("Saved Markdown and JSON in %1").arg(QDir::toNativeSeparators(folder)));
            }
            return;
          }
          if(code || state != QProcess::NormalExit ||
             str(result, "schema") != QLatin1String("bread-unity-diff/v1") ||
             str(result, "contextId").isEmpty() ||
             result.value(QStringLiteral("stages")).toArray().isEmpty() ||
             (!baseline && str(result, "contextId") != str(self->m_Before, "contextId")))
          {
            self->error(
                str(result, "error").isEmpty()
                    ? tr("Analysis failed or timed out. Check BreadFrames and the compiler.")
                    : str(result, "error"));
            return;
          }
          self->acceptResult(result, baseline);
        });
    QTimer::singleShot(240000, p, [p]() {
      if(p->state() != QProcess::NotRunning)
        p->kill();
    });
    p->start(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("BreadFrames.exe")),
             {QStringLiteral("--shader-profile"), file});
  }
  static QString tag(const QString &key)
  {
    return key == QLatin1String("frag")   ? QStringLiteral("FS")
           : key == QLatin1String("vert") ? QStringLiteral("VS")
                                          : QStringLiteral("CS");
  }
  static QJsonObject stage(const QJsonObject &obj, const QString &key)
  {
    for(const auto &item : obj.value(QStringLiteral("stages")).toArray())
      if(str(item.toObject(), "stage") == key)
        return item.toObject();
    return {};
  }
  void acceptResult(const QJsonObject &result, bool baseline)
  {
    QStringList warnings;
    for(const auto &s : result.value(QStringLiteral("stages")).toArray())
    {
      const auto obj = s.toObject();
      const auto m = obj.value(QStringLiteral("mali")).toObject();
      if(str(m, "status") != QLatin1String("ok"))
        warnings << tr("Mali estimates unavailable for %1. %2")
                        .arg(tag(str(obj, "stage")), str(m, "reason"));
    }
    if(baseline)
    {
      m_Before = result;
      m_BaselineWarnings = warnings;
      const auto keys = str(result, "keywords");
      QString desc = QStringLiteral("%1   ·   %2   ·   LOD %3   ·   %4   ·   %5 %6   ·   %7")
                         .arg(str(result, "shaderName"), str(result, "passName"))
                         .arg(result.value(QStringLiteral("lod")).toInt())
                         .arg(str(result, "platform"), str(result, "compiler"),
                              str(result, "optimization"), str(result, "maliCore"));
      if(!keys.isEmpty())
        desc += QStringLiteral("   ·   ") + keys;
      m_Description = desc.left(200);
      m_Title->setText(m_Description);
      m_Title->setToolTip((desc + QLatin1Char('\n') + str(m_Job, "source")).toHtmlEscaped());
      m_Include->addItem(tr("Original include · match by file name"));
      for(const auto &v : result.value(QStringLiteral("includes")).toArray())
      {
        const auto path = v.toString();
        m_Include->addItem(QDir(str(m_Job, "project")).relativeFilePath(path), path);
        m_Include->setItemData(m_Include->count() - 1, path, Qt::ToolTipRole);
      }
      for(const auto &s : result.value(QStringLiteral("stages")).toArray())
      {
        const QString key = str(s.toObject(), "stage");
        m_Stage->addItem(tag(key) + QStringLiteral("  ·  ") + str(s.toObject(), "entry"), key);
      }
      m_Stage->setMinimumContentsLength(8);
      m_Stage->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
      m_Stage->setMinimumWidth(165);
      m_Stage->setCurrentIndex(qMax(0, m_Stage->findData(QStringLiteral("frag"))));
    }
    else
    {
      m_After = result;
      const auto project = [](const QJsonObject &item) {
        return str(item, "dependencyMode") == QLatin1String("overlay")
                   ? tr("%1 (single-file override)").arg(str(item, "projectName"))
               : str(item, "projectName").isEmpty() ? tr("Standalone")
                                                    : str(item, "projectName");
      };
      m_Title->setText(m_Description + QStringLiteral("\n") +
                       tr("Dependencies · %1 → %2").arg(project(m_Before), project(m_After)));
      m_Title->setToolTip((m_Description + QStringLiteral("\nA   ") + str(m_Before, "projectRoot") +
                           QStringLiteral("\nB   ") + str(m_After, "projectRoot"))
                              .toHtmlEscaped());
      warnings += m_BaselineWarnings;
      warnings.removeDuplicates();
    }
    busy(false);
    display();
    if(baseline && m_AutoRun)
    {
      m_AutoRun = false;
      start(false);
      return;
    }
    const auto now = QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
    warnings.prepend(
        baseline
            ? tr("Baseline saved at %1. Edit and save the project, then compare, or drop a "
                 "modified copy here.")
                  .arg(now)
            : tr("Comparison completed at %1. Both versions use the same compile settings.").arg(now));
    m_Message->setPlainText(warnings.join(QLatin1Char('\n')));
  }
  static QString fmt(double v, bool sign = false)
  {
    return (sign && v > 0 ? QStringLiteral("+") : QString()) + QString::number(v, 'g', 7);
  }
  static QString rate(double a, double b)
  {
    if(!a)
      return QStringLiteral("—");
    double r = (b - a) * 100 / a;
    return (r > 0 ? QStringLiteral("+") : QString()) + QString::number(r, 'f', 2) + QLatin1Char('%');
  }
  void metric(const QString &group, const QString &name, const QJsonValue &a, const QJsonValue &b,
              int direction = 1, bool boundA = false, bool boundB = false)
  {
    bool pair = a.isDouble() && b.isDouble();
    if(!a.isDouble() && !b.isDouble() && a.isUndefined() && b.isUndefined())
      return;
    if(m_Filter->currentIndex() != 4 && m_Changed->isChecked() && !m_After.isEmpty() &&
       (!pair || (a == b && boundA == boundB)))
      return;
    const auto x = a.toDouble(), y = b.toDouble();
    int r = m_Table->rowCount();
    m_Table->insertRow(r);
    const bool dark = palette().color(QPalette::Base).lightness() < 128;
    const auto good = dark ? QColor(90, 216, 159) : QColor(0, 115, 74);
    const auto poor = dark ? QColor(255, 172, 90) : QColor(169, 66, 2);
    for(int col = 0; col < 6; col++)
    {
      auto cell = new Cell(col == 0 ? group : col == 1 ? name : QStringLiteral("—"));
      m_Table->setItem(r, col, cell);
      if(col < 2)
      {
        cell->setToolTip(cell->text());
        continue;
      }
      cell->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
      if((col == 2 && !a.isDouble()) || (col == 3 && !b.isDouble()) || (col >= 4 && !pair) ||
         (col == 5 && !x))
        continue;
      double n = col == 2 ? x : col == 3 ? y : col == 4 ? y - x : (y - x) * 100 / x;
      cell->setData(Qt::UserRole, n);
      bool share = name == tr("FP16 arithmetic (%)") || name == tr("Occupancy (%)") ||
                   name == tr("Frame share (%)");
      bool bound = (col == 2 && boundA) || (col == 3 && boundB);
      cell->setText((bound ? QStringLiteral("◆ ") : QString()) +
                    (col == 5 ? rate(x, y) : fmt(n, col == 4)));
      if(share && col == 4)
        cell->setText(tr("%1 pp").arg(fmt(n, true)));
      if(name == tr("FP16 arithmetic (%)"))
        cell->setToolTip(
            tr("FP16 share is a precision mix. An increase alone does not indicate slower "
               "execution."));
      if(bound)
      {
        auto font = cell->font();
        font.setBold(true);
        cell->setFont(font);
        cell->setForeground(palette().color(QPalette::HighlightedText));
        cell->setBackground(palette().color(QPalette::Highlight));
      }
      if(col >= 4 && n && direction)
        cell->setForeground(n * direction < 0 ? good : poor);
    }
  }
  static QJsonObject counts(QJsonObject obj)
  {
    auto o = obj.value(QStringLiteral("ops")).toObject();
    if(o.isEmpty())
      return {};
    auto c = o.value(QStringLiteral("instructionCategories")).toObject();
    for(auto it = c.constBegin(); it != c.constEnd(); ++it)
      o[it.key()] = it.value();
    int alu = 0;
    for(auto key : {"aluFloat", "aluHalf", "aluInteger", "aluBoolean", "aluComplex"})
      alu += c.value(QLatin1String(key)).toInt();
    o[QStringLiteral("alu")] = alu;
    o[QStringLiteral("ls")] = c.value(QStringLiteral("memoryLoad")).toInt() +
                              c.value(QStringLiteral("memoryStore")).toInt();
    auto mem = o.value(QStringLiteral("memoryBreakdown")).toObject();
    for(auto it = mem.constBegin(); it != mem.constEnd(); ++it)
      o[it.key()] = it.value();
    if(!mem.isEmpty())
      for(auto prefix : {"temporary", "resource", "otherMemory"})
      {
        QString id = QLatin1String(prefix);
        QString group = id == QLatin1String("otherMemory") ? QStringLiteral("other") : id;
        o[id] = mem.value(group + QStringLiteral("Load")).toInt() +
                mem.value(group + QStringLiteral("Store")).toInt();
      }
    return o;
  }
  static QMap<QString, QJsonObject> variants(const QJsonObject &stage)
  {
    const auto m = stage.value(QStringLiteral("mali")).toObject();
    QMap<QString, QJsonObject> v;
    if(str(m, "status") != QLatin1String("ok"))
      return v;
    for(const auto &s :
        m.value(QStringLiteral("data")).toObject().value(QStringLiteral("shaders")).toArray())
      for(const auto &item : s.toObject().value(QStringLiteral("variants")).toArray())
        v[str(item.toObject(), "name")] = item.toObject();
    return v;
  }
  static void hideMali(QJsonObject &obj)
  {
    QJsonArray list;
    for(const auto &item : obj.value(QStringLiteral("stages")).toArray())
    {
      auto s = item.toObject();
      s.remove(QStringLiteral("mali"));
      list.append(s);
    }
    obj[QStringLiteral("stages")] = list;
  }

  void summarize(const QJsonObject &a, const QJsonObject &b)
  {
    QStringList lines;
    auto x = counts(a), y = counts(b);
    if(!y.isEmpty())
    {
      QStringList changes;
      auto add = [&](const char *key, const QString &name) {
        auto old = x.value(QLatin1String(key)), now = y.value(QLatin1String(key));
        if(!old.isDouble() || !now.isDouble())
          return;
        changes << name + QStringLiteral(" ") +
                       (old.toDouble() ? rate(old.toDouble(), now.toDouble())
                                       : fmt(now.toDouble(), true));
      };
      add("alu", QStringLiteral("ALU"));
      add("resource", tr("Resource LS"));
      add("temporary", tr("Temporary LS"));
      add("memorySample", QStringLiteral("TEX"));
      if(m_Rdc && !str(a, "sha256").isEmpty() && str(a, "sha256") == str(b, "sha256"))
        changes.prepend(tr("Same shader bytes"));
      lines << changes.join(QStringLiteral("    "));
    }
    auto current = variants(b.isEmpty() ? a : b);
    const auto prior = variants(a);
    QStringList bound;
    for(auto it = current.constBegin(); it != current.constEnd(); ++it)
    {
      auto total = [](const QJsonObject &v) {
        return v.value(QStringLiteral("pipelines"))
            .toObject()
            .value(QStringLiteral("total_cycles"))
            .toObject();
      };
      auto now = total(it.value());
      auto old = total(prior.value(it.key()));
      for(const auto &entry : now.value(QStringLiteral("boundPipelines")).toArray())
      {
        auto k = entry.toString();
        auto val = now.value(QStringLiteral("byPipeline")).toObject().value(k);
        if(!val.isDouble() || val.toDouble() <= 0)
          continue;
        QString unit = k;
        if(k == QLatin1String("load_store"))
          unit = tr("Load/store (LS)");
        else if(k == QLatin1String("texture"))
          unit = tr("Texture sampling (T)");
        else if(k == QLatin1String("varying"))
          unit = tr("Varying (V)");
        else if(k == QLatin1String("arithmetic") || k == QLatin1String("arith_total"))
          unit = tr("Arithmetic (A)");
        auto last = old.value(QStringLiteral("byPipeline")).toObject().value(k);
        QString text = unit + QStringLiteral(" ") + fmt(val.toDouble());
        if(!b.isEmpty() && last.isDouble() && last.toDouble())
          text += QStringLiteral(" (%1)").arg(rate(last.toDouble(), val.toDouble()));
        if(current.size() > 1)
          text = it.key() + QStringLiteral(" · ") + text;
        bound << text;
      }
    }
    lines << (bound.isEmpty() ? tr("No overall Mali bottleneck estimate.")
                              : tr("Mali bottleneck · %1").arg(bound.join(QStringLiteral("    "))));
    if(m_Rdc && !b.isEmpty())
    {
      QStringList sources;
      for(const auto &s : {a, b})
      {
        auto pass = str(s, "capturePass");
        auto keywords = str(s, "captureKeywords");
        auto lod = s.value(QStringLiteral("captureLOD")).toInt();
        QString text = str(s, "captureShader") + QStringLiteral(" · ") + str(s, "entry");
        if(!pass.isEmpty())
          text += QStringLiteral(" · ") + pass;
        if(lod)
          text += QStringLiteral(" · LOD %1").arg(lod);
        if(!keywords.isEmpty())
          text += QStringLiteral(" · ") + keywords;
        sources << text;
      }
      auto info = sources.join(QStringLiteral("  →  "));
      m_Insight->setToolTip(info.toHtmlEscaped());
      lines.prepend(info.left(160));
    }
    m_Insight->setText(lines.join(QLatin1Char('\n')));
  }

  void fillHotspots(const QJsonObject &a, const QJsonObject &b)
  {
    struct Pair
    {
      QVector<QJsonObject> items[2];
    };
    QMap<QString, Pair> groups;
    for(int i = 0; i < 2; ++i)
      for(const auto &v : (i ? b : a).value(QStringLiteral("hotspots")).toArray())
      {
        const auto obj = v.toObject();
        const QString key = str(obj, "file") + QLatin1Char('\n') + str(obj, "name") +
                            QLatin1Char('\n') + str(obj, "signature");
        groups[key].items[i].append(obj);
      }
    const int measure = m_Measure->currentIndex();
    int matched = 0, single = 0;
    auto append = [&](const QString &state, const QJsonObject &l, const QJsonObject &r) {
      const auto n = Hot::value(l, measure), m = Hot::value(r, measure);
      if(m_Changed->isChecked() && !b.isEmpty() && !l.isEmpty() && !r.isEmpty() && n == m)
        return;
      const auto &obj = l.isEmpty() ? r : l;
      auto where = [](const QJsonObject &o) {
        return o.isEmpty() ? QStringLiteral("—")
                           : QStringLiteral("L%1").arg(o.value(QStringLiteral("line")).toInt());
      };
      auto path = str(obj, "file");
      auto label = QStringLiteral("%1  ·  %2  %3 → %4")
                       .arg(str(obj, "name"), QFileInfo(path).fileName(), where(l), where(r));
      int row = m_Table->rowCount();
      auto amount = [](int v) { return v < 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(v); };
      metric(state, label, amount(n), amount(m));
      if(row == m_Table->rowCount())
        return;
      m_Table->item(row, 1)->setToolTip((path + QStringLiteral("\nA   ") + Hot::detail(l) +
                                         QStringLiteral("\nB   ") + Hot::detail(r))
                                            .toHtmlEscaped());
      m_Table->item(row, 1)->setData(Qt::UserRole + 1, l);
      m_Table->item(row, 1)->setData(Qt::UserRole + 2, r);
    };
    for(const auto &group : groups)
    {
      const auto &left = group.items[0], &right = group.items[1];
      if(left.size() == 1 && right.size() == 1)
      {
        ++matched;
        append(tr("Matched"), left.first(), right.first());
      }
      else
      {
        const bool many = left.size() > 1 || right.size() > 1;
        single += left.size() + right.size();
        for(const auto &o : left)
          append(many ? tr("Ambiguous") : tr("Before only"), o, {});
        for(const auto &o : right)
          append(many ? tr("Ambiguous") : tr("After only"), {}, o);
      }
    }
    m_Insight->setText(tr("%1 matched · %2 unpaired. Double-click a function for line details. "
                          "Only unique file, name and signature matches have deltas.")
                           .arg(matched)
                           .arg(single));
    m_Insight->setToolTip(Hot::pressureHint() + QLatin1Char('\n') + Hot::memoryHint());
    if(!m_Table->rowCount())
      m_Insight->setText(
          matched > 0 && m_Changed->isChecked()
              ? tr("%1 matched functions. No changes for %2. Clear Changes only to see both "
                   "values.")
                    .arg(matched)
                    .arg(m_Measure->currentText())
              : tr("No matching functions. Check source mappings and the changes filter."));
    const int col = m_Sort >= 0 ? m_Sort : (b.isEmpty() ? 2 : 3);
    m_Table->sortItems(col, m_Sort >= 0 ? m_SortOrder : Qt::DescendingOrder);
    m_Table->horizontalHeader()->setSortIndicator(col,
                                                  m_Sort >= 0 ? m_SortOrder : Qt::DescendingOrder);
    m_Table->horizontalHeader()->setSortIndicatorShown(true);
  }

  void lineDetails(int row)
  {
    auto cell = m_Table->item(row, 1);
    if(!cell)
      return;
    auto dialog =
        new QDialog(this, Qt::Window | Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName(QStringLiteral("taDiffLines"));
    dialog->resize(1020, 620);
    dialog->setWindowTitle(cell->text());
    auto layout = new QVBoxLayout(dialog);
    auto hint = new QLabel(
        tr("Line numbers belong to each version. Edited lines are not paired by number."));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    for(int i = 0; i < 2; ++i)
    {
      const auto o = cell->data(Qt::UserRole + 1 + i).toJsonObject();
      if(o.isEmpty())
        continue;
      const auto key = str(o, "file");
      auto title = new QLabel;
      title->setTextFormat(Qt::PlainText);
      title->setWordWrap(true);
      title->setTextInteractionFlags(Qt::TextSelectableByMouse);
      title->setText((i ? tr("After") : tr("Before")) + QStringLiteral("  ·  ") + key +
                     QLatin1Char('\n') + Hot::summary(o));
      layout->addWidget(title);
      QHash<QString, QMap<int, QJsonObject>> lines;
      const auto program = stage(i ? m_After : m_Before, m_Stage->currentData().toString());
      for(const auto &item : program.value(QStringLiteral("hotspotLines")).toArray())
      {
        auto obj = item.toObject();
        int line = obj.value(QStringLiteral("line")).toInt();
        if(str(obj, "file") == key && line >= o.value(QStringLiteral("line")).toInt() &&
           line <= o.value(QStringLiteral("last")).toInt())
          lines[key][line] = obj;
      }
      auto view = new QTableView;
      layout->addWidget(view);
      auto model = new Hot(view);
      model->reset(lines, true);
      auto proxy = new QSortFilterProxyModel(view);
      proxy->setSourceModel(model);
      proxy->setSortRole(Qt::UserRole);
      view->setModel(proxy);
      view->setColumnHidden(9, true);
      for(int k = 10; k <= 12; ++k)
        view->setColumnHidden(k, k != m_Measure->currentIndex() + 2);
      view->setSortingEnabled(true);
      view->setAlternatingRowColors(true);
      view->verticalHeader()->hide();
      view->setSelectionBehavior(QAbstractItemView::SelectRows);
      view->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
      const int keyIndex = m_Measure->currentIndex();
      view->sortByColumn(keyIndex + (keyIndex >= 8 ? 2 : 1), Qt::DescendingOrder);
    }
    dialog->show();
  }

  void display()
  {
    m_Measure->setVisible(m_Filter->currentIndex() == 4);
    m_Table->setRowCount(0);
    const bool hot = m_Filter->currentIndex() == 4;
    auto header = m_Table->horizontalHeader();
    if(!hot)
    {
      header->setSectionResizeMode(QHeaderView::ResizeToContents);
      header->setSectionResizeMode(1, QHeaderView::Stretch);
      header->setSortIndicatorShown(m_Sort >= 0);
    }
    if(!m_Rdc && !m_Description.isEmpty() && m_After.isEmpty() && !m_Before.isEmpty())
    {
      m_Title->setText(m_Description);
      m_Title->setToolTip(str(m_Before, "projectRoot").toHtmlEscaped());
    }
    m_Table->horizontalHeaderItem(0)->setText(hot ? tr("Match") : tr("Group"));
    m_Table->horizontalHeaderItem(1)->setText(hot ? m_Measure->currentText() : tr("Metric"));
    m_Insight->clear();
    QStringList stages;
    for(int i = 0; i < m_Stage->count(); ++i)
    {
      auto key = m_Stage->itemData(i).toString();
      const auto x = counts(stage(m_Before, key)), y = counts(stage(m_After, key));
      double a = x.value(QStringLiteral("functionOps")).toDouble(),
             b = y.value(QStringLiteral("functionOps")).toDouble();
      QString text = tag(key) + QStringLiteral("   ") + fmt(a);
      if(!y.isEmpty())
        text += QStringLiteral("  →  %1    (%2  /  %3)").arg(fmt(b), fmt(b - a, true), rate(a, b));
      stages << text;
    }
    m_Summary->setText(
        stages.isEmpty()
            ? QString()
            : tr("Function instructions    %1").arg(stages.join(QStringLiteral("          "))));
    if(stages.isEmpty())
      return;
    auto key = m_Stage->currentData().toString();
    const auto a = stage(m_Before, key), b = stage(m_After, key);
    const auto x = counts(a), y = counts(b);
    summarize(a, b);
    const int filter = m_Filter->currentIndex();
    if(hot)
    {
      fillHotspots(a, b);
      // Qt can reset section sizes when the first row is inserted into an empty table.
      // Allocate the spare width to the function and location after rebuilding the rows.
      header->setSectionResizeMode(QHeaderView::Interactive);
      header->setMinimumSectionSize(68);
      for(int i : {0, 2, 3, 4, 5})
        m_Table->setColumnWidth(i, i == 5 ? 108 : 88);
      m_Table->setColumnWidth(1, qMax(240, m_Table->width() - 482));
      header->setSectionResizeMode(1, QHeaderView::Stretch);
      return;
    }
    if(m_Rdc && (filter == 0 || filter == 3))
    {
      auto l = m_Before.value(QStringLiteral("draw")).toObject();
      auto r = m_After.value(QStringLiteral("draw")).toObject();
      auto draw = [&](const char *k, const QString &name) {
        metric(QStringLiteral("RDC"), name, l.value(QLatin1String(k)), r.value(QLatin1String(k)), 0);
      };
      if(m_SameReplay)
      {
        auto ms = QStringLiteral("gpuMs");
        metric(QStringLiteral("RDC"), tr("Draw GPU (ms)"),
               l.value(ms).isDouble() ? l.value(ms) : QJsonValue(QJsonValue::Null),
               r.value(ms).isDouble() ? r.value(ms) : QJsonValue(QJsonValue::Null));
        draw("gpuPercent", tr("Frame share (%)"));
      }
      draw("vertexCount", tr("Submitted vertices"));
      draw("triangleCount", tr("Triangles"));
      draw("instanceCount", tr("Instances"));
      draw("indexCount", tr("Indices"));
    }
    if(filter != 2)
    {
      auto add = [&](const char *id, const QString &label) {
        metric(QStringLiteral("SPIR-V"), label, x.value(QLatin1String(id)),
               y.value(QLatin1String(id)));
      };
      add("functionOps", tr("Function instructions"));
      add("pressurePeak", tr("Peak live values (SSA estimate)"));
      add("alu", tr("Arithmetic (ALU)"));
      add("resource", tr("Resource loads + stores"));
      add("temporary", tr("Temporary loads + stores"));
      add("memorySample", tr("Texture samples (TEX)"));
      add("controlFlow", tr("Control flow (FLOW)"));
      if(filter != 0)
      {
        add("ls", tr("All loads + stores (LS)"));
        add("resourceLoad", tr("Resource loads"));
        add("resourceStore", tr("Resource stores"));
        add("temporaryLoad", tr("Temporary loads"));
        add("temporaryStore", tr("Temporary stores"));
        add("otherLoad", tr("Other loads"));
        add("otherStore", tr("Other stores"));
        add("moduleOps", tr("Module instructions"));
        add("imageOps87to99", tr("Image operations 87–99"));
        add("memoryLoad", tr("Loads (LOAD)"));
        add("memoryStore", tr("Stores (STORE)"));
        add("aluFloat", tr("Float ALU"));
        add("aluHalf", tr("Half ALU"));
        add("aluInteger", tr("Integer ALU"));
        add("aluBoolean", tr("Boolean ALU"));
        add("aluComplex", tr("Complex ALU"));
        add("aluInputInterpolation", tr("Input and interpolation"));
        add("other", tr("Other"));
      }
    }
    if(filter != 1)
    {
      auto left = variants(a), right = variants(b);
      auto names = left.keys();
      for(const auto &name : right.keys())
        if(!names.contains(name))
          names << name;
      for(const QString &name : names)
      {
        auto u = left.value(name), v = right.value(name);
        auto props = [&](const char *id, const QString &label, int direction = 1) {
          auto k = QLatin1String(id);
          metric(name, label, u.value(QStringLiteral("properties")).toObject().value(k),
                 v.value(QStringLiteral("properties")).toObject().value(k), direction);
        };
        props("stack_spill_bytes", tr("Spill (B)"));
        props("work_registers_used", tr("Work registers"));
        props("uniform_registers_used", tr("Uniform registers"));
        props("thread_occupancy", tr("Occupancy (%)"), -1);
        props("fp16_arithmetic", tr("FP16 arithmetic (%)"), 0);
        auto path = [&](const char *id, const QString &title) {
          auto l =
              u.value(QStringLiteral("pipelines")).toObject().value(QLatin1String(id)).toObject();
          auto r =
              v.value(QStringLiteral("pipelines")).toObject().value(QLatin1String(id)).toObject();
          auto lc = l.value(QStringLiteral("byPipeline")).toObject(),
               rc = r.value(QStringLiteral("byPipeline")).toObject();
          auto unit = [&](const char *code, const QString &label) {
            auto k = QLatin1String(code);
            metric(name + QStringLiteral(" · ") + title, label, lc.value(k), rc.value(k), 1,
                   l.value(QStringLiteral("boundPipelines")).toArray().contains(k),
                   r.value(QStringLiteral("boundPipelines")).toArray().contains(k));
          };
          unit("arith_total", tr("Arithmetic (A)"));
          unit("arithmetic", tr("Arithmetic (A)"));
          unit("load_store", tr("Load/store (LS)"));
          unit("varying", tr("Varying (V)"));
          unit("texture", tr("Texture sampling (T)"));
          if(filter != 0)
          {
            unit("arith_fma", tr("Fused multiply-add (FMA)"));
            unit("arith_cvt", tr("Conversion (CVT)"));
            unit("arith_sfu", tr("Special functions (SFU)"));
          }
        };
        path("total_cycles", tr("Total cycles"));
        if(filter != 0)
        {
          path("shortest_path_cycles", tr("Shortest path"));
          path("longest_path_cycles", tr("Longest path"));
        }
      }
    }
    if(m_Sort >= 0)
      m_Table->sortItems(m_Sort, m_SortOrder);
    if(!m_Table->rowCount())
      m_Summary->setText(m_Summary->text() + QStringLiteral("     ") + tr("No matching metrics."));
  }

  QString m_Description;
  QComboBox *m_Measure;
  QPushButton *m_Export, *m_Folder;
  const QJsonObject m_Job;
  const bool m_Rdc;
  bool m_SameReplay = false;
  QLabel *m_Insight;
  QJsonObject m_Before, m_After;
  QStringList m_BaselineWarnings;
  QPointer<QProcess> m_Process;
  bool m_AutoRun = false;
  int m_Sort = -1;
  Qt::SortOrder m_SortOrder = Qt::AscendingOrder;
  QLineEdit *m_Input;
  QPushButton *m_Base, *m_Run, *m_Browse, *m_Stop;
  QComboBox *m_Include, *m_Stage, *m_Filter;
  QCheckBox *m_Changed;
  QTableWidget *m_Table;
  QPlainTextEdit *m_Message;
  QLabel *m_Summary, *m_Title;
};
