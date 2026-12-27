#pragma once
#include <QCoreApplication>
#include <QFrame>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QPointer>
#include <QVector>
#include <functional>
#include <memory>
#include "Code/Interface/QRDInterface.h"

class ScintillaEdit;
class ShaderInstructionPopup;
class QComboBox;
class QLabel;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;
class QTableWidget;
class QTabWidget;
class QProcess;
class QTimer;

class ShaderPerformance : public QFrame
{
  Q_OBJECT
public:
  ShaderPerformance(ICaptureContext &ctx, std::shared_ptr<const ShaderReflection> shader,
                    const QList<ScintillaEdit *> &editors, QWidget *parent);
  ~ShaderPerformance() override;
  void bindShader(std::shared_ptr<const ShaderReflection> shader,
                  const QList<ScintillaEdit *> &editors);
  void clearBinding();
  void setReportCapture(std::function<QJsonObject()> fn) { m_ReportCapture = std::move(fn); }
  void bindReportPair(uint32_t eventId, ShaderStage stage);
  QJsonObject explorerData() const;
  void cancelScan();
  void updateTiming();

protected:
  bool eventFilter(QObject *watched, QEvent *event) override;

private:
  void analyze(bool refresh, const QString &candidate = QString());
  QJsonObject shaderMetadata(const ShaderReflection &shader) const;
  void display(const QJsonObject &result);
  void showCycles(const QJsonObject &cycles);
  void showInstructionCategories(const QJsonObject &ops);
  void showSourceLines(const QJsonObject &ops);
  void refreshMargins();
  void selectSource(ScintillaEdit *editor, bool declarationOnly = false);
  QString sourceTitle(ScintillaEdit *editor, int line, bool declarationOnly) const;
  void showHotspot(int row, bool jump);
  void showRanking();
  void stopAnalysis();
  void compare(const QJsonObject &before, const QJsonObject &after, const QString &name);
  void comparePinned();
  void drawCompare(bool save);
  void showDrawBaseline();
  QPointer<QProcess> m_DrawWorker;
  QPushButton *m_DrawA, *m_DrawB;
  QLabel *m_DrawInfo;
  void refreshSummary(const QJsonObject &ops, const QJsonObject &mali);
  ScintillaEdit *sourceEditor(const QString &path) const;
  QTreeWidgetItem *section(const QString &name);
  void metric(QTreeWidgetItem *parent, const QString &label, const QString &value);
  ICaptureContext &m_Ctx;
  std::shared_ptr<const ShaderReflection> m_Shader;
  QList<QPointer<ScintillaEdit>> m_Editors;
  // Raw mappings are the only input to range sums. Function headers replace a margin
  // value for display only, including when there is no instruction at the declaration.
  QMap<ScintillaEdit *, QMap<int, QJsonObject>> m_ByLine;
  QMap<ScintillaEdit *, QMap<int, QJsonObject>> m_Spans;
  int m_LineMax = 0;
  QPointer<QProcess> m_Worker;
  QTimer *m_AnalyzeTimer;
  quint64 m_Generation = 0;
  bool m_Bound = false;
  QString m_MaliTarget, m_AMDTarget;
  QJsonObject m_Result;
  QJsonObject m_PeerInput;
  std::function<QJsonObject()> m_ReportCapture;
  int m_Total = -1;
  QTabWidget *m_Tabs;
  QComboBox *m_Stage, *m_Mali, *m_AMD, *m_Mode, *m_Group;
  QLabel *m_Status, *m_Focus, *m_Scope, *m_Registers, *m_Hint, *m_Comparison, *m_Title;
  QPushButton *m_Run, *m_Pin, *m_Open, *m_UsePin, *m_Explorer, *m_UnityCompare;
  ShaderInstructionPopup *m_Popup;
  QRect m_HoverArea;
  QTreeWidget *m_Results;
  QTableWidget *m_Ranking, *m_Delta, *m_Pipelines;
  QLabel *m_Totals[3] = {};
  QPointer<ScintillaEdit> m_LastEditor;
  int m_FirstLine = -1, m_LastLine = -1;
  bool m_Closing = false;

Q_SIGNALS:
  void stageRequested(int stage);
  void explorerRequested();
  void unityCompareRequested(const QString &revision);
  void analysisReady();
  void sourceLineSelected(const QString &file, int line);
};
