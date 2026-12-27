#pragma once

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QProcess>
#include <QRegularExpression>
#include <QTimer>
#include <QVector>
#include <algorithm>
#include <functional>

struct AndroidReading
{
  double fps = -1, frameMs = -1, cpu = -1, gpu = -1, uidGpu = -1, temp = -1, memoryMB = -1,
         gpuMHz = -1;
  quint32 pid = 0;
  bool slowFresh = false;
  QVector<double> frames;
  QString layer;
};

namespace BreadAndroid
{
// The SF history is a circular buffer. Only actual present timestamps (column two)
// are useful. Never include old history in the first sample, bridge missing records
// when the ring overflows, or interpret a pending fence as a frame.
struct PresentHistory
{
  qint64 last = 0;
  int quietMs = 0;

  void consume(QVector<qint64> times, int intervalMs, AndroidReading &out)
  {
    std::sort(times.begin(), times.end());
    if(times.isEmpty() || times.last() <= last)
    {
      quietMs = qMin(60000, quietMs + intervalMs);
      return;
    }
    const qint64 old = last;
    last = times.last();
    const int quiet = quietMs;
    quietMs = 0;
    if(!old)
      return;

    qint64 prev = times.first() > old ? times.first() : old;
    double sum = 0.0;
    for(qint64 ns : times)
    {
      if(ns <= prev)
        continue;
      const double ms = double(ns - prev) / 1000000.0;
      prev = ns;
      // A stale layer after pause/resume is not a continuous sequence of frames.
      if(ms < 1.0 || ms > 3000.0 || (quiet > 2000 && ms > 1000.0))
        continue;
      out.frames.push_back(ms);
      out.frameMs = qMax(out.frameMs, ms);
      sum += ms;
    }
    if(sum > 0.0)
      out.fps = out.frames.size() * 1000.0 / sum;
  }
};

// Prefer the newest buffer-bearing game surface over the activity's UI surface.
// Android 16 wraps --list entries in RequestedLayerState but --latency requires
// the plain layer name including #id. The device strips that wrapper itself.
inline int chooseLayer(const QStringList &names, const QString &packageName)
{
  const QRegularExpression boundary(QStringLiteral("(?:^|[^A-Za-z0-9_.])") +
                                    QRegularExpression::escape(packageName) +
                                    QStringLiteral("(?:$|[^A-Za-z0-9_.])"));
  int best = -1, rank = -1;
  qulonglong newest = 0;
  for(int i = 0; i < names.size(); ++i)
  {
    const QString &name = names[i];
    if(!boundary.match(name).hasMatch() || name.contains(QStringLiteral("ActivityRecord")) ||
       name.contains(QStringLiteral("InputSink")) || name.contains(QStringLiteral("Background for")) ||
       name.contains(QStringLiteral("Splash Screen")) || name.contains(QStringLiteral("Bounds for")) ||
       name.contains(QStringLiteral("Dim Layer")) || name.size() > 1024)
      continue;

    const bool surface = name.contains(QStringLiteral("SurfaceView"));
    int score = surface ? 8 : 0;
    if(name.contains(QStringLiteral("BLAST")))
      score += 4;
    if(name.startsWith(packageName + QLatin1Char('/')))
      score += 2;
    if(name.contains(QLatin1Char('/')))
      ++score;
    if(!score)
      continue;
    const qulonglong id = name.section(QLatin1Char('#'), -1).toULongLong();
    if(score > rank || (score == rank && id > newest))
    {
      best = i;
      rank = score;
      newest = id;
    }
  }
  return best;
}
}

class AndroidMetrics : public QObject
{
public:
  std::function<void(const AndroidReading &)> onSample;
  std::function<void(const QString &)> onError;

  explicit AndroidMetrics(QObject *parent) : QObject(parent)
  {
    m_Watchdog.setSingleShot(true);
    connect(&m_Timer, &QTimer::timeout, this, [this]() { request(); });
    connect(&m_Watchdog, &QTimer::timeout, this, [this]() {
      fail(QCoreApplication::translate(
          "AndroidMetrics",
          "The Android device stopped responding. Check the connection and restart monitoring."));
    });
  }

  ~AndroidMetrics() override { stop(); }

  void start(QString adb, QString serial, QString packageName, int intervalMs)
  {
    stop();
    // adb passes the command arguments through the remote shell, so validate
    // the only variable remote argument even when the caller uses a picker.
    if(serial.trimmed().isEmpty() ||
       !QRegularExpression(QStringLiteral("\\A[A-Za-z0-9_][A-Za-z0-9_.]{0,254}\\z"))
            .match(packageName)
            .hasMatch())
    {
      fail(QCoreApplication::translate("AndroidMetrics",
                                       "Select an Android device and a valid package name."));
      return;
    }
    m_State = State();
    m_Package = packageName;
    m_Clock.start();
    m_Timer.setInterval(qBound(250, intervalMs, 2000));
    m_Watchdog.start(6000);
    QProcess *p = m_Process = new QProcess(this);
    p->setStandardErrorFile(QProcess::nullDevice());
    connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError) {
      if(m_Process == p)
        disconnectedDevice();
    });
    connect(p, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            this, [this, p](int, QProcess::ExitStatus) {
              if(m_Process == p)
                disconnectedDevice();
            });
    connect(p, &QProcess::readyReadStandardOutput, this, [this, p]() {
      if(m_Process == p)
        receive();
    });
    connect(p, &QProcess::started, this, [this, p]() {
      if(m_Process != p)
        return;
      p->write(program());
      m_Watchdog.stop();
      m_Timer.start();
      request();
    });
    p->start(adb, QStringList{QStringLiteral("-s"), serial, QStringLiteral("shell"),
                              QStringLiteral("-T"), QStringLiteral("sh"), QStringLiteral("-s"),
                              QStringLiteral("--"), packageName});
  }

  void stop()
  {
    m_Timer.stop();
    m_Watchdog.stop();
    if(m_Process)
    {
      QProcess *p = m_Process;
      m_Process = nullptr;
      p->disconnect(this);
      if(p->state() == QProcess::NotRunning)
        p->deleteLater();
      else
      {
        // Reap the single client asynchronously even if the panel closes now.
        // On application shutdown only, drain an already killed client briefly.
        p->setParent(QCoreApplication::instance());
        connect(p, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
                p, &QObject::deleteLater);
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, p, [p]() {
          if(p->state() != QProcess::NotRunning)
            p->waitForFinished(100);
        });
        p->kill();
      }
    }
    m_Buffer.clear();
  }

private:
  // Keep one adb transport open. Nothing is installed, uploaded or written to
  // storage on the phone. Commands are fixed, with only integer selectors from
  // the host. A layer name stays quoted on the device, never re-evaluated by sh.
  static const char *program()
  {
    return R"BREAD(
app=$1
layers=
bread_read() {
  p=$(pidof "$app")
  case "$p" in *' '*) p= ;; esac
  echo "pid $p"
  read -r counters < /proc/stat && echo "$counters"
  if [ -n "$p" ]; then
    grep -E '^(Uid|VmRSS):' "/proc/$p/status"
    if [ "$1" -gt 0 ]; then
      name=$(printf '%s\n' "$layers" | sed -n "${1}p")
      [ -n "$name" ] && dumpsys SurfaceFlinger --latency "$name"
    fi
  fi
  kg=/sys/class/kgsl/kgsl-3d0
  if read -r busy < "$kg/gpu_busy_percentage"; then
    echo "percent $busy"
  elif read -r busy total < "$kg/gpubusy"; then
    echo "busy $busy $total"
  fi
  for freq in "$kg/devfreq/cur_freq" "$kg/gpuclk" /sys/class/devfreq/*gpu*/cur_freq; do
    if read -r hz < "$freq"; then echo "hz $hz"; break; fi
  done
  if [ "$2" -eq 1 ]; then
    echo slow
    read -r up rest < /proc/uptime && echo "up $up"
    if [ -n "$p" ]; then
      echo work
      dumpsys gpu --gpuwork | head -512
    fi
    echo thermal
    dumpsys thermalservice | sed -n '/Current temperatures from HAL:/,/Current cooling devices from HAL:/{/mType=1,/p;}'
  fi
  if [ "$3" -eq 1 ]; then
    echo layers
    layers=$(dumpsys SurfaceFlinger --list | grep -F "$app" | sed -E 's/^RequestedLayerState\{(.*#[0-9]+)( .*)?\}$/\1/' | head -80)
    printf '%s\n' "$layers"
  fi
  echo __bread_metrics_end__
}
)BREAD";
  }

  struct State
  {
    quint32 pid = 0;
    int layer = -1;
    QString name;
    qint64 nextSlow = 0, nextList = 0;
    qint64 cpuTicks = 0, idle = 0, gpuTime = -1;
    double uptime = -1, uidShare = -1, temperature = -1;
    BreadAndroid::PresentHistory history;
  } m_State;

  void disconnectedDevice()
  {
    fail(QCoreApplication::translate("AndroidMetrics",
                                     "ADB connection failed. Check USB debugging, device "
                                     "authorization and the Android SDK path."));
  }

  void fail(const QString &reason)
  {
    stop();
    auto notify = onError;
    if(notify)
      notify(reason);
  }

  void request()
  {
    if(!m_Process || m_Watchdog.isActive())
      return;
    const qint64 now = m_Clock.elapsed();
    const bool slow = now >= m_State.nextSlow;
    const bool list = now >= m_State.nextList;
    if(slow)
      m_State.nextSlow = now + 2000;
    if(list)
      m_State.nextList = now + (m_State.layer < 0 ? 1500 : 4000);

    const QByteArray cmd = "bread_read " + QByteArray::number(m_State.layer + 1) +
                           (slow ? " 1" : " 0") + (list ? " 1\n" : " 0\n");
    m_Watchdog.start(5000);
    m_Process->write(cmd);
  }

  void receive()
  {
    m_Buffer.append(m_Process->readAllStandardOutput());
    if(m_Buffer.size() > 256 * 1024)
    {
      disconnectedDevice();
      return;
    }
    if(!m_Buffer.endsWith("__bread_metrics_end__\n") &&
       !m_Buffer.endsWith("__bread_metrics_end__\r\n"))
      return;
    m_Watchdog.stop();
    m_Buffer.replace("\r", "");
    const QList<QByteArray> lines = m_Buffer.split('\n');
    m_Buffer.clear();

    AndroidReading out;
    int uid = -1;
    qint64 active = -1;
    double uptime = -1;
    bool slow = false, work = false, list = false;
    QStringList names;
    QVector<qint64> times;
    for(const QByteArray &line : lines)
    {
      if(line.isEmpty() || line == "__bread_metrics_end__")
        continue;
      if(list)
      {
        names.append(QString::fromUtf8(line));
        continue;
      }
      if(line == "layers")
        list = true;
      else if(line == "slow")
      {
        slow = true;
        m_State.temperature = -1;
      }
      else if(line == "work")
        work = true;
      else if(line == "thermal")
        work = false;
      else if(line.contains("Temperature{mValue="))
      {
        bool ok = false;
        const double t = line.mid(line.indexOf('=') + 1).split(',').first().toDouble(&ok);
        if(ok && t >= 0.0 && t < 180.0)
          m_State.temperature = qMax(m_State.temperature, t);
      }
      else
      {
        const QList<QByteArray> parts = line.simplified().split(' ');
        if(parts.size() < 2)
          continue;
        const QByteArray &key = parts[0];
        if(work)
        {
          if(parts.size() == 4 && uid > 0 && parts[1] == QByteArray::number(uid))
          {
            bool ok = false;
            const qint64 value = parts[2].toLongLong(&ok);
            if(ok)
              active = qMax(active, value);
          }
        }
        else if(key == "pid")
          out.pid = parts[1].toUInt();
        else if(key == "Uid:")
          uid = parts[1].toInt();
        else if(key == "VmRSS:")
          out.memoryMB = parts[1].toDouble() / 1024.0;
        else if(key == "percent")
        {
          bool ok = false;
          const double pct = QByteArray(parts[1]).replace("%", "").toDouble(&ok);
          if(ok && pct >= 0.0 && pct <= 100.0)
            out.gpu = pct;
        }
        else if(key == "busy" && parts.size() >= 3)
        {
          const double busy = parts[1].toDouble(), total = parts[2].toDouble();
          if(total > 0.0 && busy >= 0.0 && busy <= total)
            out.gpu = busy * 100.0 / total;
        }
        else if(key == "hz" && parts[1].toDouble() >= 1000000.0)
          out.gpuMHz = parts[1].toDouble() / 1000000.0;
        else if(key == "up")
          uptime = parts[1].toDouble();
        else if(key == "cpu" && parts.size() >= 9)
        {
          qint64 total = 0;
          for(int i = 1; i <= 8; ++i)
            total += parts[i].toLongLong();
          const qint64 idle = parts[4].toLongLong() + parts[5].toLongLong();
          const qint64 diff = total - m_State.cpuTicks;
          const qint64 rest = idle - m_State.idle;
          if(m_State.cpuTicks > 0 && diff > 0 && rest >= 0 && rest <= diff)
            out.cpu = (diff - rest) * 100.0 / double(diff);
          m_State.cpuTicks = total;
          m_State.idle = idle;
        }
        else if(parts.size() == 3)
        {
          const qint64 ns = parts[1].toLongLong();
          if(ns > 0 && ns < 9000000000000000000LL)
            times.push_back(ns);
        }
      }
    }

    if(out.pid != m_State.pid)
    {
      m_State.pid = out.pid;
      m_State.gpuTime = -1;
      m_State.uidShare = -1.0;
      m_State.history = BreadAndroid::PresentHistory();
      if(!list)
        m_State.nextList = 0;
    }
    if(slow)
    {
      m_State.uidShare = -1.0;
      // Per-UID work records can be delayed. Do not silently clamp a reset
      // or impossible delta to 100%, and never label it as device utilization.
      if(m_State.gpuTime >= 0 && active >= m_State.gpuTime && m_State.uptime >= 0.0 &&
         uptime > m_State.uptime)
      {
        const double pct = double(active - m_State.gpuTime) / ((uptime - m_State.uptime) * 1.0e7);
        if(pct <= 100.0)
          m_State.uidShare = pct;
      }
      m_State.gpuTime = active;
      m_State.uptime = uptime;
    }
    out.slowFresh = slow;
    out.temp = m_State.temperature;
    out.uidGpu = m_State.uidShare;
    if(list)
    {
      m_State.layer = BreadAndroid::chooseLayer(names, m_Package);
      const QString name = names.value(m_State.layer);
      if(name != m_State.name)
      {
        m_State.name = name;
        m_State.history = BreadAndroid::PresentHistory();
        times.clear();
      }
    }
    out.layer = m_State.name;
    if(out.pid && !out.layer.isEmpty())
      m_State.history.consume(times, m_Timer.interval(), out);
    auto notify = onSample;
    if(notify)
      notify(out);
  }

  QProcess *m_Process = nullptr;
  QTimer m_Timer, m_Watchdog;
  QElapsedTimer m_Clock;
  QString m_Package;
  QByteArray m_Buffer;
};
