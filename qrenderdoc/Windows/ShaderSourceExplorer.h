#pragma once

#include <QJsonObject>
#include <functional>
struct ICaptureContext;
class QWidget;

namespace ShaderSourceExplorer
{
QWidget *controls(QWidget *parent, ICaptureContext &ctx, std::function<QJsonObject()> snapshot);
QWidget *open(QWidget *parent, ICaptureContext &ctx, const QJsonObject &capture = QJsonObject());
void compare(QWidget *dialog, const QString &revision);
bool isUnitySource(const QString &path);
void follow(QWidget *dialog, const QJsonObject &capture, bool sameShader = false);
void updateCapture(QWidget *dialog, const QJsonObject &capture);
}
