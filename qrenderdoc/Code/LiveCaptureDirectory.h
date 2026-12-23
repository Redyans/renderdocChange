#pragma once

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>

// A target comes from a remote process. Use a single safe directory component,
// independent of the editable capture title and of any previous save dialog.
inline QString LiveCaptureDirectory(const QString &toolDir, QString target)
{
  target.replace(QLatin1Char('\\'), QLatin1Char('/'));
  target = target.section(QLatin1Char('/'), -1).trimmed();
  if(target.endsWith(QStringLiteral(".exe"), Qt::CaseInsensitive))
    target.chop(4);
  target.replace(QRegularExpression(QStringLiteral("[\\x00-\\x1f<>:\"/\\\\|?*]")), QStringLiteral("_"));
  target = target.left(120);
  if(!target.isEmpty() && target.at(target.size() - 1).isHighSurrogate())
    target.chop(1);
  target.remove(QRegularExpression(QStringLiteral("[. ]+$")));
  if(target.isEmpty())
    target = QStringLiteral("Unknown");
  const QRegularExpression reserved(QStringLiteral("^(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9]) *(\\.|$)"),
                                    QRegularExpression::CaseInsensitiveOption);
  if(reserved.match(target).hasMatch())
    target.prepend(QLatin1Char('_'));

  QDir folder(toolDir);
  // Fixed on-disk folder name in every UI language.
  for(const QString &part : {QStringLiteral("\u6e38\u620f\u5feb\u7167"), target})
  {
    const QString path = folder.filePath(part);
    if(QFileInfo(path).isSymLink() || (!folder.exists(part) && !folder.mkdir(part)) ||
       !folder.cd(part))
      return QString();
  }
  return QFileInfo(folder.absolutePath()).isWritable() ? folder.absolutePath() : QString();
}
