// Windows MuMu discovery for the replay-context list. No VM is booted or stopped.
#pragma once

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QtEndian>
#include <qt_windows.h>
#include <iphlpapi.h>

#pragma comment(lib, "iphlpapi.lib")

namespace MuMuDevices
{
struct Instance
{
  QString label;
  QStringList endpoints;
};

inline bool isPlayer(DWORD pid)
{
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if(!process)
    return false;
  wchar_t path[4096] = {};
  DWORD count = 4096;
  bool found = QueryFullProcessImageNameW(process, 0, path, &count) != FALSE;
  CloseHandle(process);
  return found && QFileInfo(QString::fromWCharArray(path)).fileName().compare(
                      QStringLiteral("MuMuVMMHeadless.exe"), Qt::CaseInsensitive) == 0;
}

// Only associate aliases when Windows reports the same running VM owns both
// loopback listeners. A different emulator can legitimately be emulator-5554.
inline QMap<int, DWORD> loopbackOwners()
{
  QMap<int, DWORD> owners;
  DWORD bytes = 0;
  if(GetExtendedTcpTable(NULL, &bytes, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) !=
         ERROR_INSUFFICIENT_BUFFER || bytes == 0 || bytes > 8 * 1024 * 1024)
    return owners;
  QByteArray buffer(int(bytes), '\0');
  if(GetExtendedTcpTable(buffer.data(), &bytes, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) !=
     NO_ERROR)
    return owners;
  auto table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID *>(buffer.constData());
  for(DWORD i = 0; i < table->dwNumEntries; ++i)
  {
    const MIB_TCPROW_OWNER_PID &row = table->table[i];
    if(qFromBigEndian<quint32>(row.dwLocalAddr) == 0x7f000001)
      owners[qFromBigEndian<quint16>(quint16(row.dwLocalPort))] = row.dwOwningPid;
  }
  return owners;
}

inline QList<Instance> discover()
{
  QList<Instance> result;
  QSettings install(QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion"
                                   "\\Uninstall\\MuMuPlayer"), QSettings::NativeFormat);
  QString root = install.value(QStringLiteral("InstallLocation")).toString();
  if(!QDir::isAbsolutePath(root) || root.startsWith(QStringLiteral("\\\\")))
    return result;
  QDir vms(QDir(root).filePath(QStringLiteral("vms")));
  if(!vms.exists())
    return result;

  const QMap<int, DWORD> owners = loopbackOwners();
  QSet<DWORD> seen;
  const QRegularExpression pattern(QStringLiteral("^MuMuPlayer-[0-9.]+-([0-9]+)$"));
  for(const QString &dir : vms.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
  {
    auto match = pattern.match(dir);
    if(!match.hasMatch())
      continue;
    QFile file(vms.filePath(dir + QStringLiteral("/configs/vm_config.json")));
    if(!file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024)
      continue;
    QJsonObject vm = QJsonDocument::fromJson(file.read(1024 * 1024)).object();
    for(const QString &key : {QStringLiteral("vm"), QStringLiteral("nat"),
                              QStringLiteral("port_forward"), QStringLiteral("adb")})
      vm = vm.value(key).toObject();
    int port = vm.value(QStringLiteral("host_port")).toVariant().toInt();
    DWORD pid = owners.value(port);
    if(port <= 0 || port > 65535 || !pid || seen.contains(pid) || !isPlayer(pid))
      continue;
    seen.insert(pid);
    Instance instance;
    instance.label = QStringLiteral("MuMu #%1").arg(match.captured(1));
    instance.endpoints << QStringLiteral("127.0.0.1:%1").arg(port)
                       << QStringLiteral("localhost:%1").arg(port);
    for(int alias = 5555; alias <= 5585; alias += 2)
      if(owners.value(alias) == pid)
        instance.endpoints << QStringLiteral("emulator-%1").arg(alias - 1)
                           << QStringLiteral("127.0.0.1:%1").arg(alias);
    if(owners.value(7555) == pid)
      instance.endpoints << QStringLiteral("127.0.0.1:7555");
    result << instance;
  }
  return result;
}

inline QString adbPath(const QString &sdk)
{
  const auto fromSDK = [](const QString &base) -> QString {
    if(!QDir::isAbsolutePath(base))
      return QString();
    QFileInfo adb(QDir(base).filePath(QStringLiteral("platform-tools/adb.exe")));
    return adb.isFile() ? adb.absoluteFilePath() : QString();
  };
  QString path = fromSDK(sdk);
  if(path.isEmpty())
    path = QStandardPaths::findExecutable(QStringLiteral("adb.exe"));
  for(const char *key : {"ANDROID_HOME", "ANDROID_SDK_ROOT", "ANDROID_SDK", "ANDROID_SDK_HOME"})
    if(path.isEmpty())
      path = fromSDK(QString::fromLocal8Bit(qgetenv(key)));
  return path;
}

inline bool connectMissing(const QList<Instance> &instances, const QStringList &devices,
                           const QString &sdk)
{
  bool changed = false;
  for(const Instance &instance : instances)
  {
    bool connected = false;
    for(const QString &endpoint : instance.endpoints)
      connected |= devices.contains(endpoint);
    if(connected)
      continue;
    const QString adb = adbPath(sdk);
    if(adb.isEmpty())
      break;
    QProcess client;
    client.start(adb, QStringList() << QStringLiteral("connect") << instance.endpoints.first());
    if(!client.waitForFinished(2000))
    {
      client.kill();
      client.waitForFinished(500);
      break;
    }
    changed |= client.exitStatus() == QProcess::NormalExit && client.exitCode() == 0;
  }
  return changed;
}

inline QMap<QString, QString> labels(const QList<Instance> &instances, const QStringList &devices)
{
  QMap<QString, QString> result;
  for(const Instance &instance : instances)
  {
    // Keep one active address per VM. Empty entries are duplicate transports.
    QString label = instance.label;
    for(const QString &endpoint : instance.endpoints)
    {
      if(devices.contains(endpoint) && !result.contains(endpoint))
      {
        result.insert(endpoint, label);
        label.clear();
      }
    }
  }
  return result;
}
};    // namespace MuMuDevices
