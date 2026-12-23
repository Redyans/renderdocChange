#pragma once

#include <QCoreApplication>
#include <QFrame>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QPointer>
#include <QVector>
#include <atomic>
#include <memory>
#include "Code/Interface/QRDInterface.h"

class ScintillaEdit;
class QLineEdit;
class QComboBox;
class QLabel;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;
class QTableWidget;

class ShaderPerformance : public QFrame
{
  Q_OBJECT
public:
  ShaderPerformance(ICaptureContext &ctx, std::shared_ptr<const ShaderReflection> shader,
                    const QList<ScintillaEdit *> &editors, QWidget *parent);
  ~ShaderPerformance() override;
  void cancelScan();
  void updateTiming();

private:
  struct Binding
  {
    ShaderStage stage = ShaderStage::Vertex;
    ResourceId id;
    QString entry;
    QVector<uint32_t> events;
    int instructions = -1;
  };
  void analyze(bool refresh);
  void display(const QJsonObject &result);
  void showCycles(const QJsonObject &cycles);
  void showInstructionCategories(const QJsonObject &ops);
  void showSourceLines(const QJsonObject &ops);
  void showLineDetails(int row, bool jump);
  ScintillaEdit *sourceEditor(const QString &path) const;
  void scanFrame();
  void refreshOverview();
  void openBinding(int row);
  void filterOverview();
  static void collectBindings(const PipeState &pipe, ActionFlags flags, uint32_t eid,
                              QMap<QString, Binding> &bindings);
  QTreeWidgetItem *section(const QString &name);
  void metric(QTreeWidgetItem *parent, const QString &label, const QString &value);

  ICaptureContext &m_Ctx;
  std::shared_ptr<const ShaderReflection> m_Shader;
  QLabel *m_Event = NULL;
  QLabel *m_Status = NULL;
  QComboBox *m_Mali = NULL;
  QComboBox *m_AMD = NULL;
  QPushButton *m_Run = NULL;
  QPushButton *m_ScanFrame = NULL;
  QPushButton *m_Scope = NULL;
  QLabel *m_ScanStatus = NULL;
  QLineEdit *m_Filter = NULL;
  std::shared_ptr<std::atomic<bool>> m_Cancel;
  QList<QPointer<ScintillaEdit>> m_Editors;
  QVector<Binding> m_Bindings;
  QVector<Binding> m_Frame;
  int m_Scanned = 0;
  int m_SelectedCount = -1;
  bool m_ShowFrame = false;
  QTableWidget *m_Lines = NULL;
  QTreeWidget *m_Results = NULL;
  QTableWidget *m_Overview = NULL;

Q_SIGNALS:
  void sourceLineSelected(const QString &file, int line);
};
