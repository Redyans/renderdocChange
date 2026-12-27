#pragma once

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QPointer>
#include <QProcess>
#include <QTemporaryFile>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <functional>

// A local, opt-in Perfetto ring. The only commands sent to the device are perfetto
// and trigger_perfetto. No files on the device, no global tracing state changes.
class MonitorTrace : public QObject
{
  Q_DECLARE_TR_FUNCTIONS(MonitorTrace)

public:
  explicit MonitorTrace(QObject *parent) : QObject(parent) {}
  ~MonitorTrace() override { stop(); }

  std::function<void(QString)> onStatus;

  void start(QString adb, QString serial)
  {
    stop();
    if(adb.isEmpty() || serial.isEmpty())
    {
      status(tr("Perfetto needs a connected Android device."));
      return;
    }
    m_Adb = adb;
    m_Serial = serial;
    arm(true);
  }

  void stop()
  {
    ++m_Generation;
    m_Ready = false;
    m_Folder.clear();
    if(!m_Client)
      return;

    QProcess *client = m_Client;
    m_Client = NULL;
    client->disconnect(this);
    if(client->state() != QProcess::NotRunning)
    {
      // Only address the private stop trigger for this session. A disconnected
      // phone also has the device-side timeout in the config as a backstop.
      trigger(m_Name + QLatin1String("_stop"));
      client->setParent(QCoreApplication::instance());
      retire(client, 2200);
    }
    else
      client->deleteLater();
  }

  bool snapshot(QString folder)
  {
    if(!m_Client || !m_Ready || !m_Folder.isEmpty() || !QDir::isAbsolutePath(folder))
      return false;
    m_Folder = folder;
    m_Ready = false;
    QProcess *signal = trigger(m_Name + QLatin1String("_save"));
    const QString name = m_Name;
    const auto failed = [this, name]() {
      if(!m_Client || name != m_Name || m_Folder.isEmpty())
        return;
      m_Folder.clear();
      m_Ready = true;
      status(tr("Perfetto trigger failed. Check device support for trigger_perfetto."));
    };
    connect(signal, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            this, [failed](int code, QProcess::ExitStatus exit) {
              if(code != 0 || exit != QProcess::NormalExit)
                failed();
            });
    connect(signal, &QProcess::errorOccurred, this, [failed](QProcess::ProcessError) { failed(); });
    QTimer::singleShot(18000, this, [this, name, folder]() {
      if(m_Client && m_Name == name && m_Folder == folder)
      {
        stop();
        status(tr("Perfetto timed out. Restart tracing to retry."));
      }
    });
    status(tr("Perfetto is collecting 5 more seconds."));
    return true;
  }

private:
  // Keep the binary normalization, packet walk and atomic file publication off
  // the GUI thread. QFile::rename refuses to overwrite an existing destination.
  class Writer : public QThread
  {
  public:
    QByteArray bytes;
    QString folder;
    bool saved = false;

    void run() override
    {
      // Certain Windows platform-tools (including 32.0.0) translate all LF to
      // CRLF even with shell -T. Trace packets always start with protobuf 0x0A.
      if(bytes.startsWith("\r\n"))
        bytes.replace("\r\n", "\n");
      if(bytes.isEmpty())
        return;
      int offset = 0;
      while(offset < bytes.size())
      {
        if(bytes[offset++] != '\n')
          return;
        quint64 size = 0;
        for(int shift = 0;; shift += 7)
        {
          if(offset >= bytes.size() || shift > 28)
            return;
          const quint8 b = quint8(bytes[offset++]);
          size |= quint64(b & 0x7f) << shift;
          if(!(b & 0x80))
            break;
        }
        if(size > quint64(bytes.size() - offset))
          return;
        offset += int(size);
      }
      const QDir dir(folder);
      if(!dir.exists() && !QDir().mkpath(folder))
        return;
      QTemporaryFile output(dir.filePath(QLatin1String(".perfetto-XXXXXX")));
      if(!output.open() || output.write(bytes) != bytes.size() || !output.flush())
        return;
      output.close();
      saved = output.rename(dir.filePath(QLatin1String("timeline.perfetto-trace")));
      if(saved)
        output.setAutoRemove(false);
    }
  };

  void status(const QString &message)
  {
    if(onStatus)
      onStatus(message);
  }

  static void retire(QProcess *p, int timeout)
  {
    connect(p, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), p,
            &QObject::deleteLater);
    connect(p, &QProcess::errorOccurred, p, [p](QProcess::ProcessError error) {
      if(error == QProcess::FailedToStart)
        p->deleteLater();
    });
    QTimer::singleShot(timeout, p, [p]() {
      if(p->state() != QProcess::NotRunning)
        p->kill();
      else
        p->deleteLater();
    });
  }

  QStringList args() const
  {
    return {QLatin1String("-s"), m_Serial, QLatin1String("shell"), QLatin1String("-T")};
  }

  QProcess *trigger(const QString &name)
  {
    QProcess *process = new QProcess(QCoreApplication::instance());
    retire(process, 3000);
    process->start(m_Adb, args() << QLatin1String("trigger_perfetto") << name);
    process->closeWriteChannel();
    return process;
  }

  void arm(bool initial)
  {
    m_Name =
        QLatin1String("bread_") + QUuid::createUuid().toString().mid(1, 36).remove(QLatin1Char('-'));
    m_Ready = false;
    m_Clock.start();
    QProcess *client = new QProcess(this);
    m_Client = client;
    const QString name = m_Name;
    const QByteArray id = name.toLatin1();
    const QByteArray config =
        "buffers { size_kb: 8192 fill_policy: RING_BUFFER }\n"
        "data_sources { config { name: \"android.surfaceflinger.frametimeline\" } }\n"
        "data_sources { config { name: \"android.gpu.memory\" } }\n"
        "unique_session_name: \"" +
        id +
        "\"\n"
        "trigger_config { trigger_mode: STOP_TRACING\n"
        "triggers { name: \"" +
        id +
        "_save\" stop_delay_ms: 5000 }\n"
        "triggers { name: \"" +
        id +
        "_stop\" stop_delay_ms: 0 }\n"
        "trigger_timeout_ms: 120000 }\n";
    connect(client, &QProcess::started, this, [this, client, config, initial, name]() {
      client->write(config);
      client->closeWriteChannel();
      QTimer::singleShot(700, this, [this, name, initial]() {
        if(m_Client && m_Name == name && m_Client->state() == QProcess::Running)
        {
          m_Ready = true;
          if(initial)
            status(tr("Perfetto ring buffer active."));
        }
      });
    });
    connect(client, &QProcess::readyReadStandardOutput, this, [this, client]() {
      if(client->bytesAvailable() > 20 * 1024 * 1024)
      {
        stop();
        status(tr("Perfetto exceeded the trace size limit."));
      }
    });
    connect(client, &QProcess::errorOccurred, this, [this, client](QProcess::ProcessError error) {
      if(error == QProcess::FailedToStart && client == m_Client)
      {
        stop();
        status(tr("Could not start ADB for Perfetto."));
      }
    });
    connect(
        client, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
        this, [this, client](int code, QProcess::ExitStatus exit) {
          if(client != m_Client)
            return;
          m_Client = NULL;
          m_Ready = false;
          client->deleteLater();
          const QString folder = m_Folder;
          m_Folder.clear();
          if(code != 0 || exit != QProcess::NormalExit ||
             (folder.isEmpty() && m_Clock.elapsed() < 115000))
          {
            status(tr("Perfetto unavailable. Check the Android version and device connection."));
            return;
          }

          if(!folder.isEmpty())
          {
            Writer *writer = new Writer();
            writer->folder = folder;
            writer->bytes = client->readAllStandardOutput();
            const quint64 generation = m_Generation;
            connect(writer, &QThread::finished, this, [this, writer, generation]() {
              if(m_Generation == generation)
                status(writer->saved ? tr("Perfetto trace saved.")
                                     : tr("Perfetto trace incomplete or not writable."));
            });
            connect(writer, &QThread::finished, writer, &QObject::deleteLater);
            writer->start(QThread::LowPriority);
          }
          arm(false);
        });
    QTimer::singleShot(140000, this, [this, name]() {
      if(m_Client && m_Name == name)
      {
        stop();
        status(tr("Perfetto timed out. Restart tracing to retry."));
      }
    });
    client->start(m_Adb, args() << QLatin1String("perfetto") << QLatin1String("--txt")
                                << QLatin1String("-c") << QLatin1String("-") << QLatin1String("-o")
                                << QLatin1String("-"));
  }

  QString m_Adb, m_Serial, m_Name, m_Folder;
  QProcess *m_Client = NULL;
  QElapsedTimer m_Clock;
  quint64 m_Generation = 0;
  bool m_Ready = false;
};
