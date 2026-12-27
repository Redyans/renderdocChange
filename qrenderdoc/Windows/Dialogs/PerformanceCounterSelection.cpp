/******************************************************************************
 * The MIT License (MIT)
 *
 * Copyright (c) 2017-2026 Baldur Karlsson
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 ******************************************************************************/

#include "PerformanceCounterSelection.h"
#include <QApplication>
#include <QLabel>
#include <QMenu>
#include <QPointer>
#include <QTemporaryDir>
#include "Code/QRDUtils.h"
#include <QSet>
#include "Code/Interface/QRDInterface.h"
#include "Code/Resources.h"
#include "ui_PerformanceCounterSelection.h"

#include <unordered_map>

#if defined(Q_OS_WIN) && defined(_WIN64)
#include <windows.h>
#include <wintrust.h>
#include <softpub.h>
#include <wincrypt.h>
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")
#endif

#define JSON_ID "rdocPerformanceCounterSettings"
#define JSON_VER 1

// we can't specialise the template, but creating an overload works. This lets us use
// QSet<GPUCounter>
inline uint qHash(const GPUCounter &t)
{
  return qHash(uint32_t(t));
}

namespace
{
#if defined(Q_OS_WIN) && defined(_WIN64)
QString NvPerfPluginPath()
{
  // i18n-ignore: fixed NVIDIA SDK path in the active RenderDoc profile.
  return ConfigFilePath(lit("plugins/nv/nvperf_grfx_host.dll"));
}

bool IsNvPerfHost(const QString &path)
{
  QFile file(path);
  IMAGE_DOS_HEADER dos = {};
  IMAGE_NT_HEADERS64 nt = {};
  if(!file.open(QIODevice::ReadOnly) || file.size() > 512LL * 1024 * 1024 ||
     file.read((char *)&dos, sizeof(dos)) != sizeof(dos) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
     dos.e_lfanew < 0 || !file.seek(dos.e_lfanew) ||
     file.read((char *)&nt, sizeof(nt)) != sizeof(nt) || nt.Signature != IMAGE_NT_SIGNATURE ||
     nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
     !(nt.FileHeader.Characteristics & IMAGE_FILE_DLL) ||
     nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
    return false;

  // Check for the graphics loader entry point without executing the selected DLL.
  uchar *mapped = file.map(0, file.size());
  if(!mapped)
    return false;
  const bool found = QByteArray::fromRawData((const char *)mapped, int(file.size()))
                         .contains("NVPA_GetProcAddress");
  file.unmap(mapped);
  return found;
}

bool HasNvidiaSignature(const QString &path)
{
  const std::wstring native = QDir::toNativeSeparators(path).toStdWString();
  WINTRUST_FILE_INFO file = {};
  file.cbStruct = sizeof(file);
  file.pcwszFilePath = native.c_str();
  WINTRUST_DATA data = {};
  data.cbStruct = sizeof(data);
  data.dwUIChoice = WTD_UI_NONE;
  data.fdwRevocationChecks = WTD_REVOKE_NONE;
  data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
  data.dwUnionChoice = WTD_CHOICE_FILE;
  data.pFile = &file;
  data.dwStateAction = WTD_STATEACTION_VERIFY;
  GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
  bool valid = false;
  if(WinVerifyTrust(NULL, &policy, &data) == ERROR_SUCCESS)
  {
    CRYPT_PROVIDER_DATA *provider = WTHelperProvDataFromStateData(data.hWVTStateData);
    CRYPT_PROVIDER_SGNR *signer =
        provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : NULL;
    if(signer && signer->csCertChain && signer->pasCertChain[0].pCert)
    {
      wchar_t org[256] = {};
      char oid[] = szOID_ORGANIZATION_NAME;
      if(CertGetNameStringW(signer->pasCertChain[0].pCert, CERT_NAME_ATTR_TYPE, 0, oid, org,
                            DWORD(sizeof(org) / sizeof(org[0]))) > 1)
        valid = _wcsicmp(org, L"NVIDIA Corporation") == 0;
    }
  }
  data.dwStateAction = WTD_STATEACTION_CLOSE;
  WinVerifyTrust(NULL, &policy, &data);
  return valid;
}
#endif

enum class CounterFamily
{
  Unknown,
  Generic,
  AMD,
  Intel,
  NVIDIA,
  VulkanExtended,
  ARM,
};

CounterFamily GetCounterFamily(GPUCounter counter)
{
  if(IsAMDCounter(counter))
  {
    return CounterFamily::AMD;
  }
  else if(IsIntelCounter(counter))
  {
    return CounterFamily::Intel;
  }
  else if(IsNvidiaCounter(counter))
  {
    return CounterFamily::NVIDIA;
  }
  else if(IsVulkanExtendedCounter(counter))
  {
    return CounterFamily::VulkanExtended;
  }
  else if(IsARMCounter(counter))
  {
    return CounterFamily::ARM;
  }

  return CounterFamily::Generic;
}

QString ToString(CounterFamily family)
{
  switch(family)
  {
    case CounterFamily::AMD: return lit("AMD");
    case CounterFamily::Generic: return lit("Generic");
    case CounterFamily::Intel: return lit("Intel");
    case CounterFamily::NVIDIA: return lit("NVIDIA");
    case CounterFamily::VulkanExtended: return lit("Vulkan Extended");
    case CounterFamily::ARM: return lit("ARM");
    case CounterFamily::Unknown: return lit("Unknown");
  }

  return QString();
}
}    // namespace

const int PerformanceCounterSelection::CounterDescriptionRole = Qt::UserRole + 1;
const int PerformanceCounterSelection::CounterIdRole = Qt::UserRole + 2;
const int PerformanceCounterSelection::PreviousCheckStateRole = Qt::UserRole + 3;

void PerformanceCounterSelection::uncheckAllChildren(RDTreeWidgetItem *item)
{
  for(int i = 0; i < item->childCount(); i++)
  {
    uncheckAllChildren(item->child(i));

    item->child(i)->setCheckState(0, Qt::Unchecked);
    item->child(i)->setData(0, PreviousCheckStateRole, Qt::Unchecked);
  }
}

void PerformanceCounterSelection::checkAllChildren(RDTreeWidgetItem *item)
{
  for(int i = 0; i < item->childCount(); i++)
  {
    checkAllChildren(item->child(i));

    item->child(i)->setCheckState(0, Qt::Checked);
    item->child(i)->setData(0, PreviousCheckStateRole, Qt::Checked);
  }
}

void PerformanceCounterSelection::updateParentCheckState(RDTreeWidgetItem *item)
{
  if(!item)
    return;

  int numChecked = 0;
  int numPartial = 0;

  for(int i = 0; i < item->childCount(); i++)
  {
    Qt::CheckState state = item->child(i)->checkState(0);
    if(state == Qt::PartiallyChecked)
      numPartial++;
    else if(state == Qt::Checked)
      numChecked++;
  }

  if(numChecked == item->childCount())
    item->setCheckState(0, Qt::Checked);
  else if(numChecked > 0 || numPartial > 0)
    item->setCheckState(0, Qt::PartiallyChecked);
  else
    item->setCheckState(0, Qt::Unchecked);

  item->setData(0, PreviousCheckStateRole, item->checkState(0));

  updateParentCheckState(item->parent());
}

void PerformanceCounterSelection::expandToNode(RDTreeWidgetItem *node)
{
  RDTreeWidgetItem *n = node;
  while(node != NULL)
  {
    ui->counterTree->expandItem(node);
    node = node->parent();
  }

  if(n)
    ui->counterTree->scrollToItem(n);
}

PerformanceCounterSelection::PerformanceCounterSelection(ICaptureContext &ctx,
                                                         const QList<GPUCounter> &selectedCounters,
                                                         QWidget *parent)
    : QDialog(parent), ui(new Ui::PerformanceCounterSelection), m_Ctx(ctx)
{
  ui->setupUi(this);

  setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);

  m_NvPerfStatus = new QLabel(this);
  m_NvPerfStatus->setWordWrap(true);
  m_NvPerfStatus->setTextFormat(Qt::PlainText);
  m_NvPerfStatus->hide();
  ui->verticalLayout_2->addWidget(m_NvPerfStatus);

#if defined(Q_OS_WIN) && defined(_WIN64)
  if(!m_Ctx.Replay().CurrentRemote().IsConnected())
  {
    QHBoxLayout *nvButtons = new QHBoxLayout();
    QPushButton *importButton = new QPushButton(tr("Import NVIDIA SDK..."), this);
    importButton->setAutoDefault(false);
    importButton->setToolTip(tr("Import the signed nvperf_grfx_host.dll for local NVIDIA replay."));
    connect(importButton, &QPushButton::clicked, this, &PerformanceCounterSelection::ImportNvPerf);
    nvButtons->addWidget(importButton);
    // i18n-ignore: NVIDIA's official Graphics SDK download address.
    const QString link = lit("https://developer.nvidia.com/nsight-perf-sdk/get-started");
    // i18n-ignore: HTML wrapper only, the link caption is translated separately.
    QLabel *download = new QLabel(lit("<a href=\"%1\">%2</a>").arg(link, tr("Get SDK")), this);
    download->setOpenExternalLinks(true);
    download->setToolTip(link);
    nvButtons->addWidget(download);
    ui->verticalLayout_2->addLayout(nvButtons);
  }
#endif

  ui->counterTree->setColumns({QString()});
  ui->counterTree->setHeaderHidden(true);

  connect(ui->counterTree, &RDTreeWidget::currentItemChanged,
          [this](RDTreeWidgetItem *item, RDTreeWidgetItem *) -> void {
            if(!item)
              return;
            const QVariant d = item->data(0, CounterDescriptionRole);

            if(d.isValid())
            {
              ui->counterDescription->setText(
                  QString(lit("<b>%1</b><hr>%2")).arg(item->text(0)).arg(d.toString()));
            }
          });

  connect(ui->save, &QPushButton::clicked, this, &PerformanceCounterSelection::Save);
  connect(ui->load, &QPushButton::clicked, this, &PerformanceCounterSelection::Load);
  connect(ui->sampleCounters, &QPushButton::clicked, this, &PerformanceCounterSelection::accept);
  connect(ui->cancel, &QPushButton::clicked, this, &PerformanceCounterSelection::reject);

  connect(ui->counterTree, &RDTreeWidget::itemChanged, [this](RDTreeWidgetItem *item, int) -> void {
    const QVariant d = item->data(0, CounterIdRole);

    static bool recurse = false;

    if(d.isValid())
    {
      if(item->checkState(0) == Qt::Checked)
      {
        // Add
        if(!m_SelectedCounters.contains((GPUCounter)d.toUInt()))
        {
          QListWidgetItem *listItem = new QListWidgetItem(ui->enabledCounters);
          listItem->setText(item->text(0));
          listItem->setData(CounterIdRole, d);
          m_SelectedCounters.insert((GPUCounter)d.toUInt(), listItem);
        }
      }
      else
      {
        // Remove
        QListWidgetItem *listItem = m_SelectedCounters.take((GPUCounter)d.toUInt());
        delete listItem;
      }

      if(!recurse)
      {
        recurse = true;
        updateParentCheckState(item->parent());
        recurse = false;
      }
    }
    else if(!recurse)
    {
      Qt::CheckState prev = item->data(0, PreviousCheckStateRole).value<Qt::CheckState>();

      if(item->checkState(0) != prev)
      {
        recurse = true;

        if(item->checkState(0) == Qt::Checked)
        {
          checkAllChildren(item);
        }
        else
        {
          uncheckAllChildren(item);
        }

        item->setData(0, PreviousCheckStateRole, item->checkState(0));

        updateParentCheckState(item);

        recurse = false;
      }
    }
  });

  ui->counterTree->setMouseTracking(true);

  ui->sampleCounters->setEnabled(false);
  QPointer<PerformanceCounterSelection> ptr(this);
  ctx.Replay().AsyncInvoke([ptr, selectedCounters](IReplayController *controller) {
    QVector<CounterDescription> counterDescriptions;
    for(const GPUCounter counter : controller->EnumerateCounters())
    {
      counterDescriptions.append(controller->DescribeCounter(counter));
    }

    GUIInvoke::call(qApp, [ptr, counterDescriptions, selectedCounters]() {
      if(!ptr)
        return;
      ptr->SetCounters(counterDescriptions);
      ptr->SetSelectedCounters(selectedCounters);
      ptr->ui->sampleCounters->setEnabled(true);
    });
  });
}

PerformanceCounterSelection::~PerformanceCounterSelection()
{
  delete ui;
}

#if defined(Q_OS_WIN) && defined(_WIN64)
void PerformanceCounterSelection::ImportNvPerf()
{
  const QString title = tr("NVIDIA Nsight Perf SDK");
  // i18n-ignore: fixed portable SDK location and official module filename.
  const QString bundled = QDir(qApp->applicationDirPath()).filePath(lit("plugins/nv/nvperf_grfx_host.dll"));
  const QString input = RDDialog::getOpenFileName(
      this, title, QFileInfo::exists(bundled) ? bundled : QDir::homePath(),
      tr("Nsight Perf SDK for Graphics (nvperf_grfx_host.dll)"));
  if(input.isEmpty())
    return;

  const QString target = NvPerfPluginPath();
  const QString display = QDir::toNativeSeparators(target);
  if(QFileInfo(input).fileName().compare(QFileInfo(target).fileName(), Qt::CaseInsensitive) != 0)
  {
    RDDialog::critical(this, title, tr("Select nvperf_grfx_host.dll from the Windows x64 Graphics SDK."));
    return;
  }
  const bool replacing = QFileInfo::exists(target);
  if(replacing && RDDialog::question(this, title, tr("Replace the installed NVIDIA library at %1?").arg(display),
                                     QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
    return;

  QString error;
  LambdaThread *worker = new LambdaThread([&error, input, target, replacing]() {
    const QString folder = QFileInfo(target).absolutePath();
    if(!QDir().mkpath(folder))
    {
      error = tr("Cannot create the plugin directory. Check write permissions.");
      return;
    }
    // i18n-ignore: private temporary directory pattern for staging a local DLL.
    QTemporaryDir staging(QDir(folder).filePath(lit("nvperf-XXXXXX")));
    const QString candidate = staging.filePath(QFileInfo(target).fileName());
    if(!staging.isValid() || !QFile::copy(input, candidate))
    {
      error = tr("Cannot copy the library. Check file access and free space.");
      return;
    }
    if(!IsNvPerfHost(candidate))
    {
      error = tr("This file is not a Windows x64 Nsight Perf SDK graphics library.");
      return;
    }
    if(!HasNvidiaSignature(candidate))
    {
      error = tr("The NVIDIA digital signature could not be verified. Use the original signed DLL.");
      return;
    }
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replacing ? MOVEFILE_REPLACE_EXISTING : 0);
    if(!MoveFileExW(QDir::toNativeSeparators(candidate).toStdWString().c_str(),
                    QDir::toNativeSeparators(target).toStdWString().c_str(), flags))
      error = tr("Cannot install the library. Close other replay sessions and check write permissions.");
  });
  worker->start();
  ShowProgressDialog(this, tr("Verifying NVIDIA library..."), [worker]() { return !worker->isRunning(); });
  worker->wait();
  delete worker;
  if(!error.isEmpty())
  {
    RDDialog::critical(this, title, error);
    return;
  }
  m_NvPerfStatus->setText(tr("NVIDIA SDK imported. Restart RdcBread and reopen the capture."));
  m_NvPerfStatus->show();
  RDDialog::information(this, title, tr("Installed at %1. Restart RdcBread and reopen the capture. "
                                        "Available counters depend on the replay GPU and driver.").arg(display));
}
#endif

void PerformanceCounterSelection::SetCounters(const QVector<CounterDescription> &descriptions)
{
  ui->counterTree->clear();
  ui->enabledCounters->clear();

  RDTreeWidgetItem *currentRoot = NULL;
  CounterFamily currentFamily = CounterFamily::Unknown;

  QMap<rdcstr, RDTreeWidgetItem *> categories;

  for(const CounterDescription &desc : descriptions)
  {
    // The NVIDIA backend returns a synthetic diagnostic instead of a sampleable counter.
    // Exclude it from both tree selection (including parent toggles) and saved presets.
    if(desc.resultByteWidth == 0 || desc.resultType == CompType::Typeless)
    {
      if(IsNvidiaCounter(desc.counter))
      {
        if(m_Ctx.Replay().CurrentRemote().IsConnected())
          m_NvPerfStatus->setText(tr("NVIDIA counters unavailable on the remote replay device."));
        else if(desc.name.contains("Could not find Nsight Perf SDK"_lit))
          m_NvPerfStatus->setText(tr("Nsight Perf SDK missing. Import nvperf_grfx_host.dll to enable NVIDIA counters."));
        else
          m_NvPerfStatus->setText(tr("NVIDIA counters unavailable. Check the Nsight Perf SDK version and driver."));
        m_NvPerfStatus->setToolTip(QString(desc.name));
        m_NvPerfStatus->show();
      }
      continue;
    }
    m_CounterToUuid[desc.counter] = desc.uuid;
    m_UuidToCounter[desc.uuid] = desc.counter;

    const CounterFamily family = GetCounterFamily(desc.counter);
    if(family != currentFamily)
    {
      currentRoot = new RDTreeWidgetItem();
      currentRoot->setText(0, ToString(family));
      currentRoot->setCheckState(0, Qt::Unchecked);
      currentRoot->setData(0, PreviousCheckStateRole, Qt::Unchecked);
      ui->counterTree->addTopLevelItem(currentRoot);

      categories.clear();

      currentFamily = family;
    }

    RDTreeWidgetItem *categoryItem = NULL;

    if(desc.category.empty())
    {
      // Show uncategorized counters at the root level
      categoryItem = currentRoot;
    }
    else
    {
      const rdcstr category = desc.category;
      auto categoryIterator = categories.find(category);

      if(categoryIterator == categories.end())
      {
        RDTreeWidgetItem *item = new RDTreeWidgetItem();
        item->setText(0, desc.category);
        item->setCheckState(0, Qt::Unchecked);
        item->setData(0, PreviousCheckStateRole, Qt::Unchecked);
        currentRoot->addChild(item);

        categories[category] = item;
        categoryItem = item;
      }
      else
      {
        categoryItem = categoryIterator.value();
      }
    }

    RDTreeWidgetItem *counterItem = new RDTreeWidgetItem();
    QString label = desc.name;
    if(desc.counter == GPUCounter::EventGPUDuration)
      label = tr("GPU (ms)");
    else if(desc.counter == GPUCounter::VSInvocations)
      label = tr("VS invocations");
    else if(desc.counter == GPUCounter::PSInvocations)
      label = tr("PS/FS invocations");
    counterItem->setText(0, label);
    counterItem->setData(0, CounterDescriptionRole, desc.description);
    counterItem->setData(0, CounterIdRole, (uint32_t)desc.counter);
    counterItem->setCheckState(0, Qt::Unchecked);
    counterItem->setData(0, PreviousCheckStateRole, Qt::Unchecked);
    categoryItem->addChild(counterItem);

    m_CounterToTreeItem[desc.counter] = counterItem;
  }
  if(!m_CounterToTreeItem.contains(GPUCounter::VSInvocations) &&
     !m_CounterToTreeItem.contains(GPUCounter::PSInvocations))
  {
    QLabel *note = new QLabel(tr("This replay device and API do not expose standard VS or PS/FS invocation counters."), this);
    note->setWordWrap(true);
    ui->verticalLayout_2->addWidget(note);
  }
  if(ui->counterTree->topLevelItemCount() > 0 &&
     ui->counterTree->topLevelItem(0)->childCount() <= 16)
    ui->counterTree->expandItem(ui->counterTree->topLevelItem(0));
}

QList<GPUCounter> PerformanceCounterSelection::GetSelectedCounters() const
{
  return m_SelectedCounters.keys();
}

void PerformanceCounterSelection::SetSelectedCounters(const QList<GPUCounter> &counters)
{
  // We we walk over the complete tree, and toggle everything so it
  // matches the settings
  RDTreeWidgetItemIterator it(ui->counterTree);
  while(*it)
  {
    const QVariant id = (*it)->data(0, CounterIdRole);
    if(id.isValid())
    {
      const GPUCounter counter = (GPUCounter)id.toUInt();

      (*it)->setCheckState(0, counters.contains(counter) ? Qt::Checked : Qt::Unchecked);
    }

    // The loop above will uncheck all unknown counters, and not crash if some counter is no
    // longer present, or unknown

    ++it;
  }
}

void PerformanceCounterSelection::Save()
{
  QString filename = RDDialog::getSaveFileName(this, tr("Save File"), QDir::homePath(),
                                               tr("Performance Counter Settings (*.json)"));

  if(filename.isEmpty())
    return;

  QVariantList counterIds;
  for(const GPUCounter v : m_SelectedCounters.keys())
  {
    const Uuid uuid = m_CounterToUuid[v];
    QVariantList e;

    for(const uint32_t b : uuid.words)
    {
      e.append(b);
    }

    counterIds.append(QVariant(e));
  }

  QVariantMap doc;
  doc[lit("counters")] = counterIds;

  QFile f(filename);
  if(f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
  {
    SaveToJSON(doc, f, JSON_ID, JSON_VER);
  }
  else
  {
    RDDialog::critical(this, tr("Error saving config"),
                       tr("Couldn't open path %1 for write.").arg(filename));
  }
}

void PerformanceCounterSelection::Load()
{
  QString filename = RDDialog::getOpenFileName(this, tr("Load file"), QDir::homePath(),
                                               tr("Performance Counter Settings (*.json)"));

  if(filename.isEmpty())
    return;

  QVariantMap doc;
  QFile f(filename);
  if(f.open(QIODevice::ReadOnly | QIODevice::Text))
  {
    bool success = LoadFromJSON(doc, f, JSON_ID, JSON_VER);

    if(success)
    {
      QSet<GPUCounter> selectedCounters;

      QVariantList counters = doc[lit("counters")].toList();

      for(const QVariant &counter : counters)
      {
        QVariantList bytes = counter.toList();
        Uuid uuid;

        if(bytes.size() != 4)
        {
          qWarning() << "Counter ID doesn't count 4 words";
          continue;
        }

        for(int i = 0; i < 4; ++i)
        {
          uuid.words[i] = bytes[i].toUInt();
        }

        if(!m_UuidToCounter.contains(uuid))
          continue;

        selectedCounters.insert(m_UuidToCounter[uuid]);
      }

      SetSelectedCounters(selectedCounters.toList());
    }
    else
    {
      RDDialog::critical(this, tr("Error loading config"),
                         tr("Couldn't interpret settings in %1.").arg(filename));
    }
  }
  else
  {
    RDDialog::critical(this, tr("Error loading config"),
                       tr("Couldn't open path %1 for reading.").arg(filename));
  }
}

void PerformanceCounterSelection::on_enabledCounters_activated(const QModelIndex &index)
{
  QListWidgetItem *item = ui->enabledCounters->item(index.row());

  if(!item)
    return;

  QVariant counterID = item->data(CounterIdRole);

  // locate the item in the description tree
  auto it = m_CounterToTreeItem.find((GPUCounter)counterID.toUInt());

  if(it != m_CounterToTreeItem.end())
  {
    ui->counterTree->setCurrentItem(it.value());
    ui->counterTree->setSelectedItem(it.value());

    expandToNode(it.value());
  }
}
