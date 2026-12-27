#pragma once
#include <QAbstractTableModel>
#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonObject>
#include <QMap>
#include <QSortFilterProxyModel>
#include <QTableView>

// The same static measurements drive the source gutter, ranking and comparison.
// Keep unavailable counters distinct from measured zeros.
class ShaderHotspots final : public QAbstractTableModel
{
  Q_DECLARE_TR_FUNCTIONS(ShaderHotspots)
public:
  enum Mode
  {
    Instructions,
    Memory,
    Pressure,
    Combined
  };
  enum Metric
  {
    Count,
    Read,
    Write,
    Temp,
    Sample,
    Peak,
    Arithmetic,
    Flow,
    Other,
    TempRead,
    TempWrite
  };
  static QStringList labels()
  {
    return {tr("Instructions"),  tr("Resource reads"),  tr("Resource writes"),  tr("Temporary LS"),
            tr("Samples (TEX)"), tr("Peak SSA"),        tr("Arithmetic (ALU)"), tr("Control flow"),
            tr("Other LS"),      tr("Temporary reads"), tr("Temporary writes")};
  }
  static int value(const QJsonObject &obj, int key)
  {
    if(obj.isEmpty())
      return -1;
    if(key == Count)
      return obj.value(QStringLiteral("count"))
          .toInt(obj.value(QStringLiteral("functionOps")).toInt(-1));
    if(key == Peak)
      return obj.value(QStringLiteral("pressurePeak")).toInt(-1);
    if(key == Sample || key == Arithmetic || key == Flow)
    {
      const auto c = obj.value(obj.contains(QStringLiteral("categories"))
                                   ? QStringLiteral("categories")
                                   : QStringLiteral("instructionCategories"))
                         .toObject();
      if(c.isEmpty())
        return -1;
      if(key == Sample || key == Flow)
        return c
            .value(key == Sample ? QStringLiteral("memorySample") : QStringLiteral("controlFlow"))
            .toInt();
      int alu = 0;
      for(auto k : {"aluFloat", "aluHalf", "aluInteger", "aluBoolean", "aluComplex"})
        alu += c.value(QLatin1String(k)).toInt();
      return alu;
    }
    const auto m = obj.value(QStringLiteral("memoryBreakdown")).toObject();
    if(m.isEmpty())
      return -1;
    switch(key)
    {
      case Read: return m.value(QStringLiteral("resourceLoad")).toInt();
      case Write: return m.value(QStringLiteral("resourceStore")).toInt();
      case TempRead: return m.value(QStringLiteral("temporaryLoad")).toInt();
      case TempWrite: return m.value(QStringLiteral("temporaryStore")).toInt();
      case Temp:
        return m.value(QStringLiteral("temporaryLoad")).toInt() +
               m.value(QStringLiteral("temporaryStore")).toInt();
      case Other:
        return m.value(QStringLiteral("otherLoad")).toInt() +
               m.value(QStringLiteral("otherStore")).toInt();
      default: return -1;
    }
  }

  static QString num(int n) { return n < 0 ? QStringLiteral("—") : QString::number(n); }
  static QString risk(int peak)
  {
    return peak < 0 ? num(-1) : peak >= 32 ? tr("High") : peak >= 16 ? tr("Medium") : tr("Low");
  }
  static QString pressureHint()
  {
    return tr(
        "Peak live SPIR-V values within a function. Medium from 16, high from 32. "
        "This heuristic cannot measure physical registers, spills or GPU time.");
  }
  static QString memoryHint()
  {
    return tr(
        "Resource reads and writes include handles and buffers. Temporary LS covers private "
        "and function variables. Texture samples are separate. Counts do not measure bandwidth.");
  }
  static QString summary(const QJsonObject &o)
  {
    return tr("Reads %1  ·  Writes %2  ·  Temp %3  ·  TEX %4  ·  Peak SSA %5 (%6)")
        .arg(num(value(o, Read)), num(value(o, Write)), num(value(o, Temp)), num(value(o, Sample)),
             num(value(o, Peak)), risk(value(o, Peak)));
  }
  static QString detail(const QJsonObject &o)
  {
    return summary(o) + QLatin1Char('\n') +
           tr("Temporary reads %1  ·  Writes %2  ·  Other LS %3  ·  ALU %4  ·  FLOW %5")
               .arg(num(value(o, TempRead)), num(value(o, TempWrite)), num(value(o, Other)),
                    num(value(o, Arithmetic)), num(value(o, Flow)));
  }
  explicit ShaderHotspots(QObject *parent) : QAbstractTableModel(parent) {}
  void reset(const QHash<QString, QMap<int, QJsonObject>> &entries, bool lines)
  {
    beginResetModel();
    m_Lines = lines;
    m_Data.clear();
    for(auto file = entries.cbegin(); file != entries.cend(); ++file)
      for(const auto &o : file.value())
        m_Data.append(o);
    endResetModel();
  }
  int rowCount(const QModelIndex & = {}) const override { return m_Data.size(); }
  int columnCount(const QModelIndex & = {}) const override { return 13; }
  QJsonObject at(int row) const { return m_Data.value(row); }
  QVariant headerData(int col, Qt::Orientation dir, int role) const override
  {
    if(dir != Qt::Horizontal || role != Qt::DisplayRole)
      return {};
    if(!col)
      return m_Lines ? tr("Source location") : tr("Function");
    if(col == 9)
      return tr("File and line");
    return labels().value(col - (col > 9 ? 2 : 1));
  }
  QVariant data(const QModelIndex &idx, int role) const override
  {
    if(!idx.isValid())
      return {};
    const auto &o = m_Data.at(idx.row());
    const int col = idx.column();
    if(role == Qt::TextAlignmentRole && col > 0 && col != 9)
      return int(Qt::AlignRight | Qt::AlignVCenter);
    if(role != Qt::DisplayRole && role != Qt::UserRole && role != Qt::ToolTipRole)
      return {};
    if(col > 0 && col != 9 && role != Qt::ToolTipRole)
    {
      const int n = value(o, col - (col > 9 ? 2 : 1));
      return role == Qt::UserRole ? QVariant(n) : QVariant(num(n));
    }
    const auto path = o.value(QStringLiteral("file")).toString();
    const auto line = QStringLiteral("  L%1").arg(o.value(QStringLiteral("line")).toInt());
    if(role == Qt::ToolTipRole)
      return (path + line + QLatin1Char('\n') + detail(o)).toHtmlEscaped();
    return col == 9 || m_Lines ? QFileInfo(path).fileName() + line
                               : o.value(QStringLiteral("name")).toString();
  }

private:
  QVector<QJsonObject> m_Data;
  bool m_Lines = false;
};
