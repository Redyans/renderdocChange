#include "PerformanceMonitor.h"
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QRunnable>
#include <QSaveFile>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardPaths>
#include <QThreadPool>
#include <QUuid>
#include "Code/LiveCaptureDirectory.h"
#include "Code/QRDUtils.h"
#include "Dialogs/LiveCapture.h"
#include "MainWindow.h"
#include "MonitorSession.h"
#include "MonitorTrace.h"
#include "PerformancePlot.h"
#ifdef Q_OS_WIN
#include "Code/Interface/MuMuDevices.h"
#endif

namespace
{
using namespace MonitorData;

QString adbBinary()
{
  QString root;
  if(const SDObject *sdk = RENDERDOC_GetConfigSetting("Android.SDKDirPath"))
    root = sdk->AsString();
#ifdef Q_OS_WIN
  const QString adb = MuMuDevices::adbPath(root);
  if(!adb.isEmpty())
    return adb;
#else
  if(!root.isEmpty() && QFileInfo::exists(root + QStringLiteral("/platform-tools/adb")))
    return root + QStringLiteral("/platform-tools/adb");
#endif
  return QStandardPaths::findExecutable(QStringLiteral("adb"));
}

QString number(double n, int digits = 1)
{
  return qIsFinite(n) && n >= 0 ? QString::number(n, 'f', digits) : QStringLiteral("—");
}

QString stamp(qint64 ms)
{
  return QString::number(ms / 1000.0, 'f', 2);
}

QString uniqueFolder(const QString &base, const QString &prefix)
{
  QDir parent(base);
  if(base.isEmpty() || !parent.exists())
    return QString();
  const QString name =
      prefix + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz-")) +
      QUuid::createUuid().toString().mid(1, 6);
  return parent.mkdir(name) ? parent.filePath(name) : QString();
}

struct Incident
{
  QString folder, reason, token;
  qint64 at = -1;
  QStringList files;
  bool pending = false;
  bool reported = false;
  QString outcome;
};

class ReportWriter : public QRunnable
{
public:
  QString directory, markdown;
  QVector<Row> rows;
  std::function<void(bool)> done;

  void run() override
  {
    auto save = [&](QString name, const QByteArray &bytes) {
      QSaveFile file(QDir(directory).filePath(name));
      return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
    };
    QByteArray csv(
        "elapsed_ms,fps,peak_frame_ms,cpu_system_pct,gpu_busy_pct,gpu_uid_active_pct,"
        "rss_mib,gpu_temp_c,gpu_mhz,frame_count,marker\n");
    QByteArray frames("sample_elapsed_ms,index_in_sample,interval_ms\n");
    for(const Row &r : rows)
    {
      csv += QByteArray::number(r.ms);
      for(int m : {FPS, Frame, CPU, GPU, UID, Memory, Temperature, Frequency})
      {
        const double v = r.value(m);
        csv += ',';
        if(v >= 0 && qIsFinite(v))
          csv += QByteArray::number(v, 'f', 3);
      }
      csv += ',' + QByteArray::number(r.sample.frames.size()) + ',' + QByteArray::number(r.marker) +
             '\n';
      int i = 0;
      for(double dt : r.sample.frames)
        frames += QByteArray::number(r.ms) + ',' + QByteArray::number(++i) + ',' +
                  QByteArray::number(dt, 'f', 4) + '\n';
    }
    const bool success = save(QStringLiteral("samples.csv"), csv) &&
                         save(QStringLiteral("frames.csv"), frames) &&
                         save(QStringLiteral("report.md"), markdown.toUtf8());
    const auto callback = done;
    GUIInvoke::call(qApp, [success, callback]() { callback(success); });
  }
};

class PerformanceMonitor : public QFrame
{
  Q_DECLARE_TR_FUNCTIONS(PerformanceMonitor)
public:
  PerformanceMonitor(ICaptureContext &ctx, MainWindow *main)
      : QFrame(main), m_Ctx(ctx), m_Main(main), m_Reader(this), m_Trace(this)
  {
    setWindowTitle(tr("Live Performance Monitor"));
    m_Writers.setMaxThreadCount(1);
    readSettings();
    buildUi();
    m_Reader.onSample = [this](const AndroidReading &r) { receive(r); };
    m_Reader.onError = [this](const QString &reason) {
      if(m_Running)
      {
        stop();
        message(reason);
      }
    };
    m_Trace.onStatus = [this](QString text) {
      m_TraceStatus->setText(text);
      m_TraceStatus->setToolTip(text);
      m_TraceStatus->setVisible(!text.isEmpty());
    };
    m_Plot->onSelected = [this](qint64 a, qint64 b) { select(a, b); };
    draw();
    sync();
    QTimer::singleShot(0, this, [this]() { refreshDevices(); });
  }

  ~PerformanceMonitor()
  {
    cancelQuery();
    if(m_Running)
      stop();
    // A target can finish copying an RDC after the dock has been closed.
    // Retain the incident samples even when the UI can no longer receive that signal.
    if(m_Pending >= 0 && m_History.contains(m_Pending))
    {
      Incident &incident = m_History[m_Pending];
      incident.outcome =
          tr("Monitor closed during capture. Check this folder for completed RDC files.");
      reportIncident(incident);
    }
    m_Ctx.BuiltinWindowClosed(this);
  }

private:
  ICaptureContext &m_Ctx;
  QPointer<MainWindow> m_Main;
  AndroidMetrics m_Reader;
  MonitorTrace m_Trace;
  QThreadPool m_Writers;
  QPointer<QProcess> m_Query;
  QVector<Row> m_Rows, m_Frozen;
  QMap<qint64, Incident> m_History;
  QElapsedTimer m_Clock;
  QDateTime m_Started;
  Rules m_Rules;
  bool m_Running = false;
  int m_Metric = Frame;
  qint64 m_First = -1, m_Last = -1, m_Current = -1, m_Pending = -1;
  Summary m_Summary;
  double m_Pin = -1;
  int m_Outstanding = 0;
  QString m_Serial, m_Package, m_Adb, m_Model, m_ConfigProblem;
  QComboBox *m_Devices, *m_Apps, *m_Span, *m_Events;
  QPushButton *m_Start, *m_Refresh, *m_Pause, *m_Manual, *m_Export, *m_Open, *m_Folder;
  QPushButton *m_High, *m_Low, *m_PinButton, *m_SetLimit;
  QPushButton *m_Tiles[Count] = {};
  QCheckBox *m_Auto, *m_EnableTrace;
  QLabel *m_Status = nullptr, *m_Connection, *m_Stats, *m_Selected, *m_TraceStatus;
  PerformancePlot *m_Plot;
  const QVector<Row> &shown() const { return m_Frozen.empty() ? m_Rows : m_Frozen; }
  int span() const { return m_Span->currentData().toInt(); }

  static QString title(int metric)
  {
    switch(metric)
    {
      case Frame: return tr("Peak interval");
      case FPS: return tr("FPS");
      case CPU: return tr("System CPU");
      case GPU: return tr("GPU busy");
      case UID: return tr("App GPU activity");
      case Memory: return tr("App memory");
      case Temperature: return tr("GPU temp");
      case Frequency: return tr("GPU clock");
      default: return QString();
    }
  }

  static QString unit(int metric)
  {
    switch(metric)
    {
      case Frame: return QStringLiteral("ms");
      case FPS: return QStringLiteral("FPS");
      case Memory: return QStringLiteral("MiB");
      case Temperature: return QStringLiteral("°C");
      case Frequency: return QStringLiteral("MHz");
      default: return QStringLiteral("%");
    }
  }

  static QString hint(int metric)
  {
    switch(metric)
    {
      case Frame:
        return tr(
            "Longest new presentation interval in each sample. This includes waiting and is not "
            "GPU execution time.");
      case FPS:
        return tr(
            "Presentation rate of the selected Android surface. No new frames means no estimate.");
      case CPU: return tr("System CPU busy time across all cores.");
      case GPU: return tr("Device GPU busy counter. Access depends on the device and driver.");
      case UID:
        return tr(
            "Estimated GPU active time for this app UID. Shared work may overlap. This is not GPU "
            "saturation.");
      case Memory: return tr("Resident memory of the main process, including shared pages.");
      case Temperature: return tr("Highest available GPU temperature sensor.");
      case Frequency: return tr("Sampled device GPU frequency.");
      default: return QString();
    }
  }

  void buildUi()
  {
    auto outer = new QVBoxLayout(this);
    outer->setMargin(0);
    auto scroll = new QScrollArea(this);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    outer->addWidget(scroll);
    QWidget *panel = new QWidget();
    scroll->setWidget(panel);
    auto layout = new QVBoxLayout(panel);
    layout->setContentsMargins(8, 6, 8, 6);
    layout->setSpacing(4);
    auto line = [&]() {
      QHBoxLayout *h = new QHBoxLayout();
      h->setSpacing(5);
      layout->addLayout(h);
      return h;
    };
    auto button = [&](QHBoxLayout *h, QString name, QString label, QString help) {
      auto b = new QPushButton(label, panel);
      b->setObjectName(name);
      b->setToolTip(help);
      b->setAccessibleName(label);
      b->setMinimumHeight(25);
      h->addWidget(b);
      return b;
    };
    auto combo = [&](QHBoxLayout *h, QString name, int minWidth, QString help, int weight) {
      auto box = new QComboBox(panel);
      box->setObjectName(name);
      box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
      box->setMinimumWidth(minWidth);
      box->setToolTip(help);
      box->setAccessibleName(help);
      box->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
      h->addWidget(box, weight);
      return box;
    };
    auto label = [&](QString name) {
      auto l = new QLabel(panel);
      l->setObjectName(name);
      l->setTextFormat(Qt::PlainText);
      l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
      // Keep height-for-width enabled: Qt's default word-wrap size assumes a much
      // narrower panel, unnecessarily moving the trigger controls below the fold.
      l->setWordWrap(true);
      l->setTextInteractionFlags(Qt::TextSelectableByMouse);
      layout->addWidget(l);
      return l;
    };
    auto h = line();
    m_Devices = combo(h, QStringLiteral("monitorDevice"), 124, tr("Android device"), 3);
    m_Apps = combo(h, QStringLiteral("monitorApp"), 120,
                   tr("Choose a package or type its exact name."), 4);
    m_Apps->setEditable(true);
    m_Apps->setInsertPolicy(QComboBox::NoInsert);
    m_Apps->lineEdit()->setPlaceholderText(tr("Application package"));
    m_Apps->completer()->setFilterMode(Qt::MatchContains);
    m_Refresh = button(h, QStringLiteral("monitorRefresh"), tr("Refresh"),
                       tr("Find devices and the foreground application."));
    m_Start =
        button(h, QStringLiteral("monitorStart"), tr("Start"),
               tr("Start a new session. History in memory is reset. Saved reports are kept."));
    h = line();
    m_Manual = button(h, QStringLiteral("monitorCapture"), tr("Capture now"),
                      tr("Request the next frame from a matching live RenderDoc target. Past "
                         "frames cannot be captured."));
    m_Auto = new QCheckBox(tr("Auto trigger"), panel);
    m_Auto->setObjectName(QStringLiteral("monitorAuto"));
    m_Auto->setToolTip(
        tr("Record incidents on threshold crossings. Request an RDC only when the matching live "
           "target is ready."));
    h->addWidget(m_Auto);
    auto rules = button(h, QStringLiteral("monitorRules"), tr("Rules"),
                        tr("Set trigger limits, capture count, sampling interval and cooldown."));
    m_EnableTrace = new QCheckBox(QStringLiteral("Perfetto"), panel);
    m_EnableTrace->setObjectName(QStringLiteral("monitorTrace"));
    m_EnableTrace->setToolTip(
        tr("Optional system trace. Enable before starting. Saves to this computer when triggered. "
           "May add overhead."));
    h->addWidget(m_EnableTrace);
    h->addStretch();
    m_Export = button(h, QStringLiteral("monitorExport"), tr("Export"),
                      tr("Export the selected interval or visible history as CSV and Markdown."));
    m_Connection = label(QStringLiteral("monitorConnection"));
    auto grid = new QGridLayout();
    grid->setSpacing(4);
    layout->addLayout(grid);
    auto group = new QButtonGroup(this);
    for(int i = 0; i < Count; ++i)
    {
      QPushButton *b = m_Tiles[i] = new QPushButton(panel);
      b->setObjectName(QStringLiteral("metric%1").arg(i));
      b->setToolTip(hint(i));
      b->setAccessibleName(title(i));
      b->setCheckable(true);
      b->setMinimumHeight(2 * b->fontMetrics().height() + 10);
      b->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
      grid->addWidget(b, i / 4, i % 4);
      group->addButton(b, i);
      connect(b, &QPushButton::clicked, this, [this, i]() {
        m_Metric = i;
        m_Pin = -1;
        draw();
      });
    }
    m_Tiles[m_Metric]->setChecked(true);
    h = line();
    m_Span = combo(h, QStringLiteral("monitorSpan"), 82, tr("Visible time range"), 1);
    for(int seconds : {10, 30, 60, 300})
      m_Span->addItem(tr("%1 s").arg(seconds), seconds);
    m_Span->setCurrentIndex(2);
    m_Pause = button(h, QStringLiteral("monitorPause"), tr("Freeze"),
                     tr("Freeze the view while sampling and automatic triggers continue."));
    m_High = button(h, QStringLiteral("monitorHigh"), tr("Peak"),
                    tr("Select the highest value in view."));
    m_Low = button(h, QStringLiteral("monitorLow"), tr("Trough"),
                   tr("Select the lowest value in view."));
    m_PinButton = button(h, QStringLiteral("monitorPin"), tr("Compare"),
                         tr("Pin the selected value and select another point to compare."));
    m_SetLimit =
        button(h, QStringLiteral("monitorLimit"), tr("Use as limit"),
               tr("Use the selected value as a future trigger. This does not capture the past."));
    m_Plot = new PerformancePlot(panel);
    m_Plot->setObjectName(QStringLiteral("monitorPlot"));
    layout->addWidget(m_Plot, 1);
    m_Stats = label(QStringLiteral("monitorStats"));
    m_Selected = label(QStringLiteral("monitorSelection"));
    h = line();
    m_Events =
        combo(h, QStringLiteral("monitorEvents"), 120, tr("Triggers and associated captures"), 1);
    m_Open = button(h, QStringLiteral("monitorOpen"), tr("Open RDC"),
                    tr("Open the capture associated with this trigger in RenderDoc."));
    m_Folder =
        button(h, QStringLiteral("monitorFolder"), tr("Folder"), tr("Open the report folder."));
    m_Status = label(QStringLiteral("monitorStatus"));
    m_Status->setWordWrap(false);
    m_TraceStatus = label(QStringLiteral("monitorTraceStatus"));
    m_TraceStatus->setWordWrap(false);
    m_TraceStatus->hide();
    connect(m_Refresh, &QPushButton::clicked, this, [this]() { refreshDevices(); });
    connect(m_Start, &QPushButton::clicked, this, [this]() { m_Running ? stop() : start(); });
    connect(m_Devices, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this,
            [this](int) { refreshApps(); });
    connect(m_Span, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this,
            [this](int) { select(-1, -1); });
    connect(m_Manual, &QPushButton::clicked, this, [this]() { trigger(tr("Manual capture"), true); });
    connect(m_Export, &QPushButton::clicked, this, [this]() { exportView(); });
    connect(rules, &QPushButton::clicked, this, [this]() { editRules(false); });
    connect(m_SetLimit, &QPushButton::clicked, this, [this]() { editRules(true); });
    connect(m_Auto, &QCheckBox::toggled, this, [this](bool on) {
      if(on && m_Rules.thresholds.isEmpty())
        editRules(false);
      if(on && m_Rules.thresholds.isEmpty())
        m_Auto->setChecked(false);
      for(auto &rule : m_Rules.thresholds)
        rule.streak = 0;
      sync();
      draw();
    });
    connect(m_Pause, &QPushButton::clicked, this, [this]() {
      if(m_Frozen.isEmpty())
      {
        m_Frozen = m_Rows;
        draw();
      }
      else
        select(-1, -1);
    });
    connect(m_High, &QPushButton::clicked, this,
            [this]() { select(m_Summary.highTime, m_Summary.highTime); });
    connect(m_Low, &QPushButton::clicked, this,
            [this]() { select(m_Summary.lowTime, m_Summary.lowTime); });
    connect(m_PinButton, &QPushButton::clicked, this, [this]() {
      m_Pin = m_Pin < 0 ? selectedValue() : -1;
      draw();
    });
    connect(
        m_Events, static_cast<void (QComboBox::*)(int)>(&QComboBox::activated), this, [this](int i) {
          qint64 at = m_Events->itemData(i).toLongLong();
          if(at >= 0)
          {
            m_Current = at;
            if(!m_Rows.empty() && at >= m_Rows.front().ms)
            {
              m_Frozen.clear();
              for(const auto &r : m_Rows)
                if(r.ms <= at + 5000)
                  m_Frozen << r;
              select(at, at);
            }
            else
              message(tr(
                  "This event is outside the live buffer. The saved files are still available."));
          }
          sync();
        });
    connect(m_Folder, &QPushButton::clicked, this, [this]() {
      const QString dir = m_Events->currentData(Qt::UserRole + 1).toString();
      if(!dir.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
    });
    connect(m_Open, &QPushButton::clicked, this, [this]() {
      const QString path = m_Events->currentData(Qt::UserRole + 2).toString();
      if(QFileInfo(path).isFile() && path.endsWith(QStringLiteral(".rdc"), Qt::CaseInsensitive))
        m_Main->LoadFromFilename(path, false);
      else
        message(tr("The associated RDC is no longer available."));
    });
  }

  void message(const QString &text)
  {
    m_Status->setText(m_Status->fontMetrics().elidedText(text, Qt::ElideMiddle,
                                                         qMax(360, m_Status->width() - 4)));
    m_Status->setToolTip(text);
  }

  void resizeEvent(QResizeEvent *event) override
  {
    QFrame::resizeEvent(event);
    if(m_Status && !m_Status->toolTip().isEmpty())
      message(m_Status->toolTip());
  }

  void cancelQuery()
  {
    if(!m_Query)
      return;
    auto p = m_Query.data();
    m_Query.clear();
    p->disconnect(this);
    if(p->state() != QProcess::NotRunning)
      p->kill();
    p->deleteLater();
  }

  void query(const QStringList &args, std::function<void(QString)> result)
  {
    cancelQuery();
    QProcess *p = new QProcess(this);
    m_Query = p;
    sync();
    auto fail = [this, p]() {
      if(p != m_Query)
        return;
      cancelQuery();
      message(tr("ADB did not respond. Check the Android SDK path and USB authorization."));
      sync();
    };
    connect(p, &QProcess::errorOccurred, this, [fail](QProcess::ProcessError) { fail(); });
    connect(p, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            this, [this, p, result, fail](int code, QProcess::ExitStatus status) {
              if(p != m_Query)
                return;
              if(code || status != QProcess::NormalExit)
                return fail();
              const QString text = QString::fromUtf8(p->readAllStandardOutput());
              m_Query.clear();
              p->deleteLater();
              result(text);
              sync();
            });
    QTimer::singleShot(7000, p, fail);
    p->start(m_Adb, args);
  }

  void refreshDevices()
  {
    if(m_Running)
      return;
    m_Adb = adbBinary();
    const QString prior = m_Devices->currentData().toString();
    {
      QSignalBlocker block(m_Devices);
      m_Devices->clear();
      m_Apps->clear();
    }
    if(m_Adb.isEmpty())
    {
      message(tr("ADB was not found. Configure the Android SDK path in Settings, then refresh."));
      sync();
      return;
    }
    message(tr("Looking for Android devices…"));
    query({QStringLiteral("devices"), QStringLiteral("-l")}, [this, prior](QString out) {
      QSignalBlocker block(m_Devices);
      QRegularExpression device(QStringLiteral("^([^\\s]+)\\s+device(?:\\s|$)"));
      QRegularExpression model(QStringLiteral("model:(\\S+)"));
      for(const QString &line : out.split(QLatin1Char('\n')))
      {
        const auto m = device.match(line);
        if(!m.hasMatch())
          continue;
        const QString serial = m.captured(1), name = model.match(line).captured(1);
        m_Devices->addItem(name.isEmpty() ? serial : name + QStringLiteral(" · ") + serial, serial);
      }
      if(!m_Devices->count())
      {
        message(tr(
            "No authorized phone. Connect USB, enable debugging, unlock the phone and refresh."));
        return;
      }
      QString preferred = prior;
      for(auto live : m_Main->LiveTargets())
        if(live->IsConnected() && live->hostname().startsWith(QStringLiteral("adb://")))
          preferred = live->hostname().mid(6);
      m_Devices->setCurrentIndex(qMax(0, m_Devices->findData(preferred)));
      refreshApps();
    });
  }

  void refreshApps()
  {
    const QString serial = m_Devices->currentData().toString();
    if(serial.isEmpty() || m_Running)
      return;
    m_Apps->clear();
    message(tr("Reading foreground app and installed packages…"));
    query({QStringLiteral("-s"), serial, QStringLiteral("shell"),
           QStringLiteral("getprop ro.product.marketname; dumpsys window | grep mCurrentFocus | "
                          "head -1; pm list packages -3")},
          [this, serial](QString text) {
            QStringList apps;
            QString foreground;
            const QRegularExpression focus(QStringLiteral("\\bu\\d+\\s+([A-Za-z0-9_.]+)/"));
            const QString market = text.section(QLatin1Char('\n'), 0, 0).trimmed();
            if(!market.isEmpty() && market.size() < 60 && !market.contains(QLatin1Char('=')))
              m_Devices->setItemText(m_Devices->currentIndex(),
                                     market + QStringLiteral(" · ") + serial);
            m_Devices->setToolTip(m_Devices->currentText());
            for(QString line : text.split(QLatin1Char('\n')))
            {
              line = line.trimmed();
              if(line.startsWith(QStringLiteral("package:")))
                apps << line.mid(8);
              if(line.contains(QStringLiteral("mCurrentFocus")))
                foreground = focus.match(line).captured(1);
            }
            apps.sort(Qt::CaseInsensitive);
            for(auto live : m_Main->LiveTargets())
            {
              if(live->IsConnected() && live->hostname() == QStringLiteral("adb://") + serial)
              {
                const QString package = QString(live->Target()).section(QLatin1Char(':'), 0, 0);
                if(apps.contains(package))
                  foreground = package;
              }
            }
            if(!foreground.isEmpty())
              apps.prepend(foreground);
            apps.removeDuplicates();
            m_Apps->addItems(apps);
            // Do not silently select an arbitrary third-party app when the phone is locked.
            if(foreground.isEmpty())
              m_Apps->setCurrentIndex(-1);
            message(m_ConfigProblem.isEmpty() ? tr("Select the running app and start monitoring. "
                                                   "Use RenderDoc to launch it for frame capture.")
                                              : m_ConfigProblem);
          });
  }

  LiveCapture *target() const
  {
    if(!m_Running || m_Rows.empty() || !m_Main)
      return NULL;
    LiveCapture *found = NULL;
    for(auto live : m_Main->LiveTargets())
    {
      if(!live->IsConnected() || !sameTarget(live->hostname(), live->Target(), live->TargetPID(),
                                             m_Serial, m_Package, m_Rows.back().sample.pid))
        continue;
      if(found)
        return NULL;
      found = live;
    }
    return found;
  }

  void sync()
  {
    const bool idle = !m_Running && m_Pending < 0 && !m_Query;
    m_Devices->setEnabled(idle);
    m_Apps->setEnabled(idle);
    m_Refresh->setEnabled(idle);
    m_EnableTrace->setEnabled(idle);
    m_Start->setText(m_Running ? tr("Stop") : tr("Start"));
    m_Start->setAccessibleName(m_Start->text());
    m_Start->setEnabled(m_Running || (idle && m_Devices->count() > 0));
    const auto live = target();
    const bool ready = live && live->MonitorReady() && m_Pending < 0;
    m_Manual->setEnabled(ready);
    m_Export->setEnabled(!shown().empty() && m_Outstanding < 3);
    m_Open->setEnabled(!m_Events->currentData(Qt::UserRole + 2).toString().isEmpty());
    m_Folder->setEnabled(!m_Events->currentData(Qt::UserRole + 1).toString().isEmpty());
    QString text = tr("Idle · Monitoring works without an open RDC.");
    if(m_Pending >= 0)
      text = tr("Waiting for RenderDoc to save the next frame…");
    else if(m_Running)
    {
      text = ready  ? tr("Live · RenderDoc capture ready")
             : live ? tr("Live · Capture target busy")
                    : tr("Live · Monitoring only. No matching RenderDoc capture target.");
      if(m_Auto->isChecked())
        text += tr("   •   Triggers %1/%2").arg(m_Rules.count).arg(m_Rules.maximum);
      if(!m_Rows.empty() && !m_Rows.back().sample.pid)
        text = tr("Waiting for a unique running app process. Automatic triggers paused.");
      else if(!m_Rows.empty() && m_Rows.back().sample.frameMs < 0)
        text += tr("   •   Waiting for new presented frames");
      if(!m_Rows.empty())
        m_Connection->setToolTip(m_Rows.back().sample.layer);
    }
    if(text != m_Connection->text())
      m_Connection->setText(text);
  }

  void start()
  {
    if(m_Query || m_Pending >= 0)
      return;
    const QString packageName = m_Apps->currentText().trimmed();
    if(!QRegularExpression(QStringLiteral("\\A[A-Za-z0-9_][A-Za-z0-9_.]{0,254}\\z"))
            .match(packageName)
            .hasMatch())
    {
      message(tr("Select an app or enter a valid Android package name."));
      return;
    }
    m_Serial = m_Devices->currentData().toString();
    m_Package = packageName;
    m_Model = m_Devices->currentText().section(QStringLiteral(" · "), 0, 0);
    m_First = m_Last = m_Current = -1;
    m_Pin = -1;
    m_Frozen.clear();
    m_Rows.clear();
    m_History.clear();
    m_Events->clear();
    m_Rules.reset();
    m_Auto->setEnabled(true);
    m_Clock.start();
    m_Started = QDateTime::currentDateTime();
    m_Running = true;
    message(tr("Collecting every %1 ms. A dash means no valid reading. Select a metric to plot it.")
                .arg(m_Rules.interval));
    m_Reader.start(m_Adb, m_Serial, m_Package, m_Rules.interval);
    if(m_Running && m_EnableTrace->isChecked())
      m_Trace.start(m_Adb, m_Serial);
    sync();
    draw();
  }

  void stop()
  {
    m_Running = false;
    m_Auto->setChecked(false);
    m_Auto->setEnabled(true);
    m_Reader.stop();
    m_Trace.stop();
    m_TraceStatus->hide();
    for(auto it = m_History.begin(); it != m_History.end(); ++it)
      if(!it->reported && !it->pending)
        reportIncident(it.value());
    message(tr("Stopped. Select a point or drag a range to inspect or export it."));
    sync();
    draw();
  }

  void receive(const AndroidReading &r)
  {
    if(!m_Running)
      return;
    Row row;
    row.ms = m_Clock.elapsed();
    row.sample = r;
    if(!m_Rows.empty() && m_Rows.back().sample.pid != r.pid)
      for(auto &rule : m_Rules.thresholds)
        rule.streak = 0;
    m_Rows.push_back(row);
    int expired = 0;
    while(expired < m_Rows.size() && m_Rows[expired].ms < row.ms - 300000)
      ++expired;
    if(expired)
      m_Rows.remove(0, expired);
    if(m_Auto->isChecked() && m_Pending < 0)
    {
      int id = m_Rules.check(row);
      if(id >= 0)
      {
        const Rule rule = m_Rules.thresholds[id];
        trigger(tr("%1 %2 %3 %4")
                    .arg(title(rule.metric), rule.low ? QStringLiteral("≤") : QStringLiteral("≥"),
                         number(rule.limit, 2), unit(rule.metric)),
                false);
        if(m_Rules.count >= m_Rules.maximum)
        {
          m_Auto->setChecked(false);
          m_Auto->setEnabled(false);
          message(tr("Automatic trigger limit reached. Start a new session to reset the count."));
        }
      }
    }
    for(auto it = m_History.begin(); it != m_History.end(); ++it)
      if(!it->reported && !it->pending && row.ms - it->at >= 5000)
        reportIncident(it.value());
    sync();
    if(m_Frozen.isEmpty() && isVisible())
      draw();
  }

  void showEvent(QShowEvent *event) override
  {
    QFrame::showEvent(event);
    draw();
  }

  void select(qint64 a, qint64 b)
  {
    if(a < 0 || b < 0)
    {
      m_Frozen.clear();
      m_Pin = -1;
    }
    else if(m_Frozen.isEmpty())
      m_Frozen = m_Rows;
    m_First = qMin(a, b);
    m_Last = qMax(a, b);
    if(m_First >= 0)
    {
      auto it = m_History.lowerBound(m_First);
      if(it != m_History.end() && it.key() <= m_Last)
      {
        m_Current = it.key();
        const int i = m_Events->findData(m_Current);
        if(i >= 0 && m_Events->currentData().toLongLong() != m_Current)
          m_Events->setCurrentIndex(i);
      }
      else
        m_Events->setCurrentIndex(-1);
    }
    else if(m_Current >= 0)
      m_Events->setCurrentIndex(m_Events->findData(m_Current));
    draw();
    sync();
  }

  double selectedValue() const
  {
    if(m_First < 0)
      return -1;
    for(const Row &r : shown())
      if(r.ms == m_Last)
        return r.value(m_Metric);
    return -1;
  }

  void draw()
  {
    const auto &rows = shown();
    const qint64 end = rows.isEmpty() ? 0 : rows.last().ms;
    const qint64 start = end - 1000LL * span();
    const bool selection = m_First >= 0;
    QVector<PerformancePlot::Point> values;
    values.reserve(rows.size());
    const Row *display = rows.empty() ? NULL : &rows.back();
    for(const Row &r : rows)
    {
      if(r.ms == m_Last)
        display = &r;
      if(r.ms >= start)
        values.push_back({r.ms, r.value(m_Metric), r.marker});
    }
    for(int i = 0; i < Count; ++i)
    {
      const QString v = number(display ? display->value(i) : -1, i == Frame ? 2 : 1);
      const QString first = m_Tiles[i]->fontMetrics().elidedText(
          title(i), Qt::ElideRight, qMax(78, m_Tiles[i]->width() - 10));
      m_Tiles[i]->setText(first + QLatin1Char('\n') + v + QLatin1Char(' ') + unit(i));
    }
    double threshold = -1;
    bool low = m_Metric == FPS;
    if(m_Auto->isChecked())
      for(const Rule &rule : m_Rules.thresholds)
        if(rule.metric == m_Metric)
          threshold = rule.limit, low = rule.low;
    m_Plot->setSeries(values, end, span(), unit(m_Metric), threshold, low);
    m_Plot->setSelection(m_First, m_Last);
    m_Summary = summarize(rows, m_Metric, start, end);
    const auto stats = selection ? summarize(rows, m_Metric, m_First, m_Last) : m_Summary;
    m_High->setEnabled(m_Summary.highTime >= 0);
    m_Low->setEnabled(m_Summary.lowTime >= 0);
    m_Pause->setEnabled(!rows.empty());
    m_Pause->setText(m_Frozen.empty() ? tr("Freeze") : tr("Resume view"));
    m_Pause->setAccessibleName(m_Pause->text());
    const double current = selectedValue();
    m_PinButton->setEnabled(m_Pin >= 0 || current >= 0);
    m_PinButton->setText(m_Pin >= 0 ? tr("Unpin") : tr("Compare"));
    m_PinButton->setAccessibleName(m_PinButton->text());
    m_SetLimit->setEnabled(current >= 0);
    m_Stats->setText(tr("Mean FPS %1    1% low %2    P95 %3 ms    P99 %4 ms    %5 frames")
                         .arg(number(stats.fps), number(stats.slowFPS), number(stats.p95, 2),
                              number(stats.p99, 2))
                         .arg(stats.frames));
    QString info;
    if(selection)
    {
      info = m_First == m_Last
                 ? tr("At %1 s · %2   %3 %4")
                       .arg(stamp(m_First), title(m_Metric), number(current, 2), unit(m_Metric))
                 : tr("%1–%2 s · %3   Mean %4   Min %5   Max %6 %7")
                       .arg(stamp(m_First), stamp(m_Last), title(m_Metric), number(stats.average),
                            number(stats.low), number(stats.high), unit(m_Metric));
      if(m_Pin >= 0 && current >= 0)
        info += tr("   •   Reference %1   Change %2 %3")
                    .arg(number(m_Pin, 2), QString::number(current - m_Pin, 'f', 2), unit(m_Metric));
      if(m_Events->currentIndex() < 0)
        info += tr("   •   No RDC at this point. Set a limit for the next occurrence.");
    }
    else if(!m_Frozen.empty())
      info = tr("View frozen. Resume to follow the newest samples.");
    else
      info =
          tr("Click a point or drag a range. ↑ / ↓ selects the peak or trough. Esc clears the "
             "selection.");
    m_Selected->setText(info);
  }

  QString settingsPath() const
  {
    return ConfigFilePath(QStringLiteral("performance-monitor.json"));
  }

  void readSettings()
  {
    QFile f(settingsPath());
    if(!f.exists())
      return;
    if(!f.open(QIODevice::ReadOnly))
    {
      m_ConfigProblem = tr("Cannot read monitor settings. Using defaults.");
      return;
    }
    const QJsonObject config = QJsonDocument::fromJson(f.read(32768)).object();
    if(config.value(QStringLiteral("schema_version")).toInt() != 1)
    {
      m_ConfigProblem =
          tr("Unknown monitor settings format. Using defaults without overwriting the file.");
      return;
    }
    m_Rules.interval = qBound(250, config.value(QStringLiteral("interval")).toInt(500), 2000);
    m_Rules.frames = qBound(1, config.value(QStringLiteral("frames")).toInt(1), 3);
    m_Rules.cooldown = qBound(10, config.value(QStringLiteral("cooldown")).toInt(30), 600);
    m_Rules.maximum = qBound(1, config.value(QStringLiteral("maximum")).toInt(10), 100);
    const auto rules = config.value(QStringLiteral("rules")).toArray();
    m_Rules.thresholds.clear();
    QSet<int> seen;
    for(const QJsonValue &item : rules)
    {
      const auto obj = item.toObject();
      const int i = obj.value(QStringLiteral("metric")).toInt(-1);
      const double v = obj.value(QStringLiteral("limit")).toDouble(-1);
      if(i < 0 || i >= Count || v < 0 || v > 1000000 || seen.contains(i))
        continue;
      seen.insert(i);
      m_Rules.thresholds.push_back({i, obj.value(QStringLiteral("low")).toBool(), v,
                                    qBound(1, obj.value(QStringLiteral("consecutive")).toInt(1), 30)});
    }
  }

  void saveSettings()
  {
    if(!m_ConfigProblem.isEmpty())
    {
      message(m_ConfigProblem);
      return;
    }
    QJsonArray rows;
    for(const Rule &rule : m_Rules.thresholds)
      rows.append(QJsonObject{{QStringLiteral("metric"), rule.metric},
                              {QStringLiteral("low"), rule.low},
                              {QStringLiteral("limit"), rule.limit},
                              {QStringLiteral("consecutive"), rule.consecutive}});
    QJsonObject obj{{QStringLiteral("schema_version"), 1},
                    {QStringLiteral("interval"), m_Rules.interval},
                    {QStringLiteral("frames"), m_Rules.frames},
                    {QStringLiteral("maximum"), m_Rules.maximum},
                    {QStringLiteral("cooldown"), m_Rules.cooldown},
                    {QStringLiteral("rules"), rows}};
    const QByteArray json = QJsonDocument(obj).toJson();
    QSaveFile f(settingsPath());
    if(!f.open(QIODevice::WriteOnly) || f.write(json) != json.size() || !f.commit())
      message(tr("Settings apply to this session only. Check write permissions."));
  }

  void editRules(bool useSelected)
  {
    QDialog d(this);
    d.setWindowTitle(tr("Automatic trigger rules"));
    auto box = new QVBoxLayout(&d);
    auto help = new QLabel(
        tr("Any enabled rule can trigger. High frame intervals count consecutive frames. "
           "All other rules count fresh samples. Missing readings never trigger."),
        &d);
    help->setWordWrap(true);
    box->addWidget(help);
    QGridLayout *g = new QGridLayout();
    box->addLayout(g);
    QCheckBox *enabled[Count];
    QComboBox *compare[Count];
    QDoubleSpinBox *limit[Count];
    QSpinBox *repeat[Count];
    g->addWidget(new QLabel(tr("Metric"), &d), 0, 0);
    g->addWidget(new QLabel(tr("Threshold"), &d), 0, 1, 1, 2);
    g->addWidget(new QLabel(tr("Consecutive"), &d), 0, 3);
    const double defaults[Count] = {33.3, 45, 90, 95, 90, 4096, 80, 900};
    for(int i = 0; i < Count; ++i)
    {
      enabled[i] = new QCheckBox(title(i), &d);
      enabled[i]->setToolTip(hint(i));
      enabled[i]->setObjectName(QStringLiteral("rule%1").arg(i));
      compare[i] = new QComboBox(&d);
      compare[i]->addItems({QStringLiteral("≥"), QStringLiteral("≤")});
      compare[i]->setCurrentIndex(i == FPS ? 1 : 0);
      limit[i] = new QDoubleSpinBox(&d);
      limit[i]->setObjectName(QStringLiteral("threshold%1").arg(i));
      limit[i]->setDecimals(2);
      limit[i]->setRange(0, i == CPU || i == GPU || i == UID ? 100 : 1000000);
      limit[i]->setValue(defaults[i]);
      limit[i]->setSuffix(QLatin1Char(' ') + unit(i));
      repeat[i] = new QSpinBox(&d);
      repeat[i]->setRange(1, 30);
      for(const Rule &r : m_Rules.thresholds)
        if(r.metric == i)
        {
          enabled[i]->setChecked(true);
          compare[i]->setCurrentIndex(r.low ? 1 : 0);
          limit[i]->setValue(r.limit);
          repeat[i]->setValue(r.consecutive);
        }
      if(useSelected && i == m_Metric)
      {
        const double v = selectedValue();
        enabled[i]->setChecked(true);
        const bool low = m_Summary.low != m_Summary.high ? v < m_Summary.average : i == FPS;
        compare[i]->setCurrentIndex(low ? 1 : 0);
        limit[i]->setValue(low ? std::ceil(v * 100.0) / 100.0 : std::floor(v * 100.0) / 100.0);
      }
      g->addWidget(enabled[i], i + 1, 0);
      g->addWidget(compare[i], i + 1, 1);
      g->addWidget(limit[i], i + 1, 2);
      g->addWidget(repeat[i], i + 1, 3);
    }
    auto form = new QFormLayout();
    box->addLayout(form);
    auto spin = [&](QString name, int minVal, int maxVal, int value) {
      auto s = new QSpinBox(&d);
      s->setRange(minVal, maxVal);
      s->setValue(value);
      form->addRow(name, s);
      return s;
    };
    auto frames = spin(tr("RDC frames per trigger"), 1, 3, m_Rules.frames);
    auto cooldown = spin(tr("Cooldown (s)"), 10, 600, m_Rules.cooldown);
    auto maximum = spin(tr("Maximum triggers per session"), 1, 100, m_Rules.maximum);
    auto interval = spin(tr("Sampling interval (ms) · when stopped"), 250, 2000, m_Rules.interval);
    interval->setSingleStep(250);
    interval->setEnabled(!m_Running);
    auto arm = new QCheckBox(tr("Enable automatic triggers for this session"), &d);
    arm->setObjectName(QStringLiteral("armTrigger"));
    arm->setChecked(useSelected || m_Auto->isChecked());
    box->addWidget(arm);
    auto buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &d);
    box->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &d, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    if(RDDialog::show(&d) != QDialog::Accepted)
      return;
    m_Rules.frames = frames->value();
    m_Rules.cooldown = cooldown->value();
    m_Rules.maximum = maximum->value();
    m_Rules.interval = interval->value();
    m_Rules.thresholds.clear();
    for(int i = 0; i < Count; ++i)
      if(enabled[i]->isChecked())
        m_Rules.thresholds.push_back(
            {i, compare[i]->currentIndex() == 1, limit[i]->value(), repeat[i]->value()});
    m_Auto->setEnabled(!m_Running || m_Rules.count < m_Rules.maximum);
    m_Auto->setChecked(m_Auto->isEnabled() && arm->isChecked() && !m_Rules.thresholds.empty());
    message(tr("Trigger rules updated. Past samples are not evaluated."));
    saveSettings();
    draw();
    sync();
  }

  void trigger(const QString &reason, bool manual)
  {
    if(!m_Running || m_Rows.empty() || m_Pending >= 0)
      return;
    LiveCapture *live = target();
    if(manual && (!live || !live->MonitorReady()))
    {
      message(tr("The target is not ready. Check the RenderDoc live capture connection."));
      return;
    }
    const qint64 at = m_Rows.last().ms;
    if(m_History.contains(at))
      return;

    const QString root = LiveCaptureDirectory(QCoreApplication::applicationDirPath(), m_Package);
    const QString dir = uniqueFolder(root, QStringLiteral("Monitor-"));
    if(dir.isEmpty())
    {
      message(tr("Could not create the report directory. Check disk space and permissions."));
      m_Auto->setChecked(false);
      return;
    }
    Incident &record = m_History[at];
    record.reason = reason;
    record.folder = dir;
    record.at = at;
    record.token = QUuid::createUuid().toString();
    m_Rows.last().marker = 1;
    if(!m_Frozen.isEmpty() && m_Frozen.last().ms == at)
      m_Frozen.last().marker = 1;
    if(m_EnableTrace->isChecked() && !m_Trace.snapshot(dir))
    {
      m_TraceStatus->setText(
          tr("Perfetto is busy or unavailable. Saving performance samples independently."));
      m_TraceStatus->show();
    }
    if(live && live->MonitorReady())
    {
      QObject::disconnect(live, nullptr, this, nullptr);
      connect(live, &LiveCapture::monitorFrameReady, this,
              [this, at](QString token, uint32_t, uint32_t, QString path) {
                auto it = m_History.find(at);
                if(it == m_History.end() || token != it->token)
                  return;
                it->files << path;
                for(Row &r : m_Rows)
                  if(r.ms == at)
                    r.marker = 2;
                for(Row &r : m_Frozen)
                  if(r.ms == at)
                    r.marker = 2;
                rebuildEvents(at);
                draw();
              });
      connect(live, &LiveCapture::monitorCaptureFinished, this,
              [this, at](QString token, QString error) {
                auto it = m_History.find(at);
                if(it == m_History.end() || token != it->token)
                  return;
                m_Pending = -1;
                it->pending = false;
                it->outcome =
                    error.isEmpty() ? tr("Saved %1 RDC file(s).").arg(it->files.size()) : error;
                if(!m_Running || m_Clock.elapsed() - at >= 5000)
                  reportIncident(it.value());
                message(it->outcome);
                rebuildEvents(at);
              });
      if(live->RequestMonitorCapture(record.token, m_Rules.frames, dir))
      {
        record.pending = true;
        m_Pending = at;
        m_Rules.next = qMax(m_Rules.next, at + m_Rules.cooldown * 1000LL);
      }
    }
    if(!record.pending)
      record.outcome = tr("Samples only. No matching live target was ready to capture an RDC.");
    message(record.pending ? tr("Requested the next frame. The marker is the trigger time.")
                           : record.outcome);
    rebuildEvents(at);
    if(manual)
      select(-1, -1);
  }

  void rebuildEvents(qint64 at)
  {
    const QSignalBlocker block(m_Events);
    m_Events->clear();
    auto it = m_History.constEnd();
    while(it != m_History.constBegin())
    {
      --it;
      const Incident &record = it.value();
      for(int i = 0; i < qMax(1, record.files.size()); i++)
      {
        const QString path = record.files.value(i);
        const QString status = record.pending && path.isEmpty() ? tr("Pending")
                               : path.isEmpty()                 ? tr("Samples")
                                                                : QFileInfo(path).fileName();
        m_Events->addItem(tr("%1 s · %2 · %3").arg(stamp(record.at), record.reason, status),
                          record.at);
        const int idx = m_Events->count() - 1;
        m_Events->setItemData(idx, record.folder, Qt::UserRole + 1);
        m_Events->setItemData(idx, path, Qt::UserRole + 2);
        m_Events->setItemData(idx, record.outcome + QLatin1Char('\n') + record.folder,
                              Qt::ToolTipRole);
      }
    }
    m_Current = at;
    auto selected = m_History.lowerBound(m_First);
    const qint64 id =
        m_First < 0
            ? at
            : (selected != m_History.end() && selected.key() <= m_Last ? selected.key() : -1);
    m_Events->setCurrentIndex(m_Events->findData(id));
    sync();
  }

  void exportView()
  {
    const auto &rows = shown();
    if(rows.empty())
      return;
    const qint64 last = m_Last >= 0 ? m_Last : rows.back().ms;
    const qint64 first = m_First >= 0 ? m_First : last - 1000LL * span();
    QVector<Row> snapshot;
    for(const Row &r : rows)
      if(r.ms >= first && r.ms <= last)
        snapshot.push_back(r);
    const QString base = RDDialog::getExistingDirectory(this, tr("Export performance data"),
                                                        QCoreApplication::applicationDirPath());
    if(base.isEmpty())
      return;
    const QString dir = uniqueFolder(base, QStringLiteral("Performance-"));
    writeReport(dir, snapshot, tr("Selected samples"), QString(), {});
  }

  void reportIncident(Incident &record)
  {
    record.reported = true;
    QVector<Row> snapshot;
    for(const Row &r : m_Rows)
      if(r.ms >= record.at - 10000 && r.ms <= record.at + 5000)
        snapshot << r;
    writeReport(record.folder, snapshot,
                tr("%1 · Trigger at %2 s").arg(record.reason, stamp(record.at)), record.outcome,
                record.files);
  }

  void writeReport(QString dir, const QVector<Row> &rows, QString reason, QString outcome,
                   QStringList paths)
  {
    if(dir.isEmpty() || rows.empty())
    {
      message(tr("No samples to export or the folder is not writable."));
      return;
    }
    const auto stats = summarize(rows, Frame, rows.front().ms, rows.back().ms);
    QString md = QStringLiteral("# ") + tr("Live performance report") + QStringLiteral("\n\n");
    md += tr("Device %1 · Package %2 · Session start %3")
              .arg(m_Model, m_Package, m_Started.toString(Qt::ISODate)) +
          QStringLiteral("\n\n") + reason + QStringLiteral("\n\n") + outcome +
          QStringLiteral("\n\n");
    md += tr("Samples from %1 s to %2 s · %3 frames")
              .arg(stamp(rows.front().ms), stamp(rows.back().ms))
              .arg(stats.frames);
    md += QStringLiteral("\n\n") +
          tr("Mean FPS %1    1% low %2    P95 %3 ms    P99 %4 ms    %5 frames")
              .arg(number(stats.fps), number(stats.slowFPS), number(stats.p95, 2),
                   number(stats.p99, 2))
              .arg(stats.frames);
    md += QStringLiteral("\n\n| ") + tr("Metric | Minimum | Mean | Maximum") +
          QStringLiteral(" |\n|---|---:|---:|---:|\n");
    for(int i = 0; i < Count; ++i)
    {
      const Summary s = summarize(rows, i, rows.front().ms, rows.back().ms);
      const QString metricName =
          i == FPS ? title(i) : QStringLiteral("%1 (%2)").arg(title(i), unit(i));
      md += QStringLiteral("| %1 | %2 | %3 | %4 |\n")
                .arg(metricName, number(s.low, 2), number(s.average, 2), number(s.high, 2));
    }
    md += QStringLiteral("\n") + hint(Frame) + QStringLiteral("\n\n") + hint(UID) +
          QStringLiteral("\n\n");
    md +=
        tr("Times are relative to the monitoring session. An RDC captures a later frame, not the "
           "historical sample. Missing readings are excluded.");
    md += QStringLiteral("\n\n[samples.csv](samples.csv) · [frames.csv](frames.csv)\n");
    for(const QString &path : paths)
      md += QStringLiteral("\n[%1](%1)\n").arg(QFileInfo(path).fileName());
    auto job = new ReportWriter();
    job->rows = rows;
    job->markdown = md;
    job->directory = dir;
    QPointer<PerformanceMonitor> self(this);
    const QDateTime session = m_Started;
    job->done = [self, dir, session](bool ok) {
      if(!self)
        return;
      --self->m_Outstanding;
      if(session == self->m_Started)
        self->message(ok ? tr("Report saved in %1").arg(QDir::toNativeSeparators(dir))
                         : tr("Cannot write the report. Check available space in %1.").arg(dir));
      self->sync();
    };
    ++m_Outstanding;
    m_Writers.start(job);
    m_Export->setEnabled(!shown().empty() && m_Outstanding < 3);
  }
};
}

QWidget *CreatePerformanceMonitor(ICaptureContext &ctx, MainWindow *main)
{
  return new PerformanceMonitor(ctx, main);
}

#if ENABLE_UNIT_TESTS
#include "3rdparty/catch/catch.hpp"

TEST_CASE("Monitor filters stale readings and requires consecutive values", "[monitor]")
{
  using namespace MonitorData;
  Row row;
  row.sample.pid = 11;
  row.sample.temp = 80.0;
  row.sample.slowFresh = true;
  Rules rules;
  rules.thresholds = {{Temperature, false, 80.0, 2}};
  CHECK(rules.check(row) == -1);
  row.sample.slowFresh = false;
  CHECK(rules.check(row) == -1);
  CHECK(rules.thresholds.front().streak == 1);
  row.sample.pid = 0;
  row.sample.slowFresh = true;
  CHECK(rules.check(row) == -1);
  row.sample.pid = 11;
  CHECK(rules.check(row) == -1);
  CHECK(rules.check(row) == 0);
  row.ms = 29999;
  CHECK(rules.check(row) == -1);
  CHECK(rules.count == 1);
  row.ms = 30000;
  CHECK(rules.check(row) == -1);
  CHECK(rules.check(row) == 0);
  rules.maximum = 2;
  row.ms = 60000;
  CHECK(rules.check(row) == -1);
  CHECK(rules.check(row) == -1);
  rules.reset();
  CHECK(rules.count == 0);
  CHECK(rules.next == 0);
}

TEST_CASE("Monitor detects short spikes without mistaking a fast frame for a low peak", "[monitor]")
{
  using namespace MonitorData;
  Row row;
  row.sample.frames = {10.0, 48.0, 52.0, 10.0};
  row.sample.frameMs = 52.0;
  Rule high{Frame, false, 40.0, 2};
  Rule low{Frame, true, 15.0, 1};
  CHECK(high.match(row));
  CHECK_FALSE(low.match(row));
  row.sample.frames = {10.0, 14.0};
  row.sample.frameMs = 14.0;
  CHECK(low.match(row));
  CHECK_FALSE(low.match(Row()));
}

TEST_CASE("Monitor ignores historical, repeated and missing presents", "[monitor]")
{
  using namespace MonitorData;
  BreadAndroid::PresentHistory history;
  Row first, next, empty;
  history.consume({100000000, 120000000}, 500, first.sample);
  CHECK(first.sample.frames.empty());
  history.consume({120000000, 130000000, 130000000, 170000000}, 500, next.sample);
  CHECK(next.sample.frames.size() == 2);
  CHECK(next.sample.frameMs == 40.0);
  CHECK(next.sample.fps == 40.0);
  history.consume({130000000, 170000000}, 500, empty.sample);
  CHECK(empty.sample.fps < 0);
  auto stats = summarize({first, next, empty}, Frame, 0, 1000);
  CHECK(stats.frames == 2);
  CHECK(stats.samples == 1);
  CHECK(stats.p95 == 40.0);
  CHECK(stats.slowFPS < 0);
  next.sample.frames.fill(10.0, 100);
  next.sample.frames.last() = 100;
  stats = summarize({next}, Frame, 0, 1000);
  CHECK(stats.p99 == 10.0);
  CHECK(stats.slowFPS == 10.0);
}

TEST_CASE("Monitor only captures a matching Android process", "[monitor]")
{
  using namespace MonitorData;
  const QString device = QStringLiteral("localhost:16416"),
                app = QStringLiteral("com.example.demo");
  const QString host = QStringLiteral("adb://") + device;
  CHECK(sameTarget(host, app, 42, device, app, 42));
  CHECK_FALSE(sameTarget(host, app, 42, QStringLiteral("other"), app, 42));
  CHECK_FALSE(sameTarget(host, app, 42, device, app, 0));
  CHECK_FALSE(sameTarget(host, app, 42, device, app, 43));
  CHECK_FALSE(sameTarget(host, QStringLiteral("demo"), 42, device, app, 42));
}
#endif
