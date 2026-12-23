"""Qt front end for a standalone, serial replay worker."""
import json
import os
import sys
import time
import shutil
import subprocess
from pathlib import Path
from PySide2 import QtCore as C, QtGui as G, QtWidgets as W
import unity_panel


def tr(message):
    return C.QCoreApplication.translate('FrameAnalysis',message)


INPUT_SUFFIXES = ('.rdc', '.hlsl', '.cginc') + unity_panel.UNITY_SUFFIXES


def local_inputs(mime):
    if mime and mime.hasUrls():
        for url in mime.urls():
            if url.isLocalFile():
                path = Path(url.toLocalFile())
                if path.suffix.lower() in INPUT_SUFFIXES and path.is_file():
                    yield str(path)


class FrameWindow(W.QWidget):
    fileRequested = C.Signal(str)

    def __init__(self):
        super(FrameWindow, self).__init__()
        self.setAcceptDrops(True)
        paste = W.QShortcut(G.QKeySequence.Paste, self)
        paste.activated.connect(self.paste_files)

    def paste_files(self):
        # Keep the clipboard alive while PySide2 reads its borrowed MIME data.
        clipboard = W.QApplication.clipboard()
        for path in local_inputs(clipboard.mimeData()):
            self.fileRequested.emit(path)

    def dragEnterEvent(self, event):
        if any(local_inputs(event.mimeData())):
            self.dragMoveEvent(event)
        else:
            event.ignore()

    def dragMoveEvent(self, event):
        # Preserve copy semantics even when Explorer proposes a move while hovering.
        if event.possibleActions() & C.Qt.CopyAction:
            event.setDropAction(C.Qt.CopyAction)
            event.accept()
        else:
            event.ignore()

    def dropEvent(self, event):
        if event.possibleActions() & C.Qt.CopyAction:
            paths = list(local_inputs(event.mimeData()))
            if paths:
                # Import references only. Never signal a move to the source application.
                event.setDropAction(C.Qt.CopyAction)
                event.accept()
                for path in paths:
                    self.fileRequested.emit(path)
                return
        event.ignore()


def show(arguments):
    from report import application_folder
    app = W.QApplication([sys.executable])
    translator = C.QTranslator()
    if C.QLocale.system().name().startswith('zh') or '--zh' in arguments:
        translator.load(str(Path(__file__).with_name('frames_zh_CN.qm')))
        app.installTranslator(translator)
    win = FrameWindow()
    win.setWindowTitle(tr('Bread | Frame comparison and profiling'))
    win.resize(970,580)
    win.setStyleSheet('QWidget{background:#141c27;color:#e4edf6;font-size:14px;}'
                      'QPushButton,QLineEdit,QComboBox{background:#233248;border:1px solid #425973;'
                      'padding:7px;border-radius:5px;} QPushButton:hover{background:#36546b}'
                      'QPushButton:disabled{color:#64758b;} QListWidget{border:1px solid #354961;}'
                      'QListWidget::item{padding:7px;} QListWidget::item:selected{background:#216567;}')
    layout = W.QVBoxLayout(win)
    layout.setContentsMargins(22,18,22,18)
    title = W.QLabel(tr('Compare frames  /  GPU cost  /  Shader variants'))
    title.setStyleSheet('font-size:21px;font-weight:600;color:#7fe0ca;')
    heading = W.QHBoxLayout()
    heading.addWidget(title, 1)
    layout.addLayout(heading)
    layout.addWidget(W.QLabel(tr('Drop RDC or Unity files here, or paste with Ctrl+V. Choose a replay target before adding RDC files.')))
    def line():
        row = W.QHBoxLayout()
        layout.addLayout(row)
        return row
    def button(row,name,fn):
        b = W.QPushButton(name)
        b.clicked.connect(lambda checked=False:fn())
        row.addWidget(b)
        return b
    target = W.QComboBox()
    def refresh():
        target.clear()
        target.addItem(tr('Local GPU'),'local')
        target.addItem(tr('Vulkan shaders only (offline)'),'vulkan-static')
        target.addItem(tr('Thumbnails only'),'thumbnail')
        adb = shutil.which('adb.exe')
        if adb:
            try:
                text = subprocess.check_output([adb,'devices','-l'],timeout=6,creationflags=0x08000000)
                for item in text.decode('utf8','replace').splitlines():
                    parts = item.split()
                    if len(parts)>1 and parts[1]=='device':
                        model = next((v[6:] for v in parts if v.startswith('model:')),'Android')
                        target.addItem(model+' · '+parts[0],'adb://'+parts[0])
            except Exception as err:
                W.QMessageBox.warning(win,tr('ADB unavailable'),str(err))
    refresh()
    bar = line()
    bar.addWidget(target,2)
    button(bar,tr('Refresh devices'),refresh)
    build = W.QLineEdit()
    build.setPlaceholderText(tr('Build / test group (for regression checks)'))
    bar.addWidget(build,3)
    files = W.QListWidget()
    jobs = []
    unity = unity_panel.defaults()
    unity_summary = W.QLabel()
    unity_summary.setWordWrap(True)
    unity_summary.hide()
    def unity_sources():
        return [j['file'] for j in jobs if 'target' not in j and
                Path(j['file']).suffix.lower() in unity_panel.UNITY_SUFFIXES]
    def update_unity():
        sources = unity_sources()
        unity_summary.setVisible(bool(sources))
        if not sources:
            return
        if not unity['enabled']:
            unity_summary.setText(tr('Unity compilation is off. Only pragma estimates will be collected.'))
            return
        api = 'Vulkan' if all(Path(p).suffix.lower()=='.compute' for p in sources) else unity['api']
        summary = tr('Unity · %1 sources · %2 · %3').replace('%1', str(len(sources))).replace(
            '%2', api).replace('%3', ', '.join(unity['cores']) or tr('Mali core from Settings'))
        if unity['compare']:
            summary += '   ' + tr('Baseline: %1').replace('%1', Path(unity['baseline'] or sources[0]).name)
        unity_summary.setTextFormat(C.Qt.PlainText)
        unity_summary.setText(summary)
    output = Path(__file__).resolve().parents[1]/'BreadFrames'
    dest = W.QLineEdit(str(output))
    def update_output():
        if dest.isModified():
            return
        first = next((j['file'] for j in jobs if 'target' in j), None)
        dest.setText(str(application_folder(output, first) if first else output))
        dest.setCursorPosition(len(dest.text()))
    def add(path):
        p = Path(path)
        if p.suffix.lower() not in INPUT_SUFFIXES or not p.is_file():
            return
        rec = dict(file=str(p.resolve()))
        if p.suffix.lower()=='.rdc':
            rec.update(target=target.currentData(),label=p.stem,build=build.text())
            text = target.currentText()+'   '+build.text()
        else:
            text = 'Unity'
        jobs.append(rec)
        files.addItem(text+'    '+str(p))
        if 'target' in rec and not any('target' in j for j in jobs[:-1]):
            update_output()
        if p.suffix.lower() in unity_panel.UNITY_SUFFIXES:
            update_unity()
    win.fileRequested.connect(add)
    def choose():
        for path in W.QFileDialog.getOpenFileNames(win,tr('Select captures and Unity sources'),'',
                                                  'RDC / Unity (*.rdc *.shader *.compute *.hlsl *.cginc)')[0]:
            add(path)
    def remove():
        idx = files.currentRow()
        if idx>=0:
            jobs.pop(idx)
            files.takeItem(idx)
            update_output()
            update_unity()
    def change():
        idx = files.currentRow()
        if idx>=0 and 'target' in jobs[idx]:
            rec = jobs[idx]
            rec.update(target=target.currentData(),build=build.text())
            files.item(idx).setText(target.currentText()+'   '+build.text()+'    '+rec['file'])
    button(bar,tr('Add files'),choose)
    button(bar,tr('Apply to row'),change)
    button(bar,tr('Remove'),remove)
    layout.addWidget(files,2)
    layout.addWidget(unity_summary)
    for arg in arguments:
        if not arg.startswith('--'):
            add(arg)
    opts = line()
    gpu = W.QCheckBox(tr('GPU timing'))
    gpu.setChecked(True)
    opts.addWidget(gpu)
    material = W.QCheckBox(tr('Only UnityPerMaterial and globals'))
    opts.addWidget(material)
    maliEnabled = W.QCheckBox(tr('Mali Offline Compiler'))
    opts.addWidget(maliEnabled)
    rgaEnabled = W.QCheckBox(tr('Radeon GPU Analyzer'))
    opts.addWidget(rgaEnabled)
    opts.addWidget(W.QLabel(tr('RGB tolerance')))
    tolerance = W.QSpinBox()
    tolerance.setRange(0,255)
    tolerance.setValue(3)
    opts.addWidget(tolerance)
    opts.addWidget(W.QLabel(tr('Allowed change (%)')))
    allowed = W.QDoubleSpinBox()
    allowed.setRange(0,100)
    allowed.setValue(1)
    opts.addWidget(allowed)
    settings = W.QDialog(win)
    settings.setWindowTitle(tr('Settings'))
    settings.setMinimumWidth(680)
    settingsLayout = W.QVBoxLayout(settings)
    settingsLayout.setContentsMargins(20,16,20,16)
    settingsLayout.setSpacing(14)

    def tool_section(title, target_name, path, browse, combo, scan):
        group = W.QGroupBox(title)
        group.setStyleSheet('QGroupBox{border:1px solid #354961;border-radius:6px;'
                            'margin-top:10px;padding-top:12px;}'
                            'QGroupBox::title{subcontrol-origin:margin;left:10px;'
                            'padding:0 5px;color:#7fe0ca;}')
        row = W.QGridLayout(group)
        row.addWidget(W.QLabel(tr('Executable')),0,0)
        row.addWidget(path,0,1)
        row.addWidget(browse,0,2)
        row.addWidget(W.QLabel(target_name),1,0)
        row.addWidget(combo,1,1)
        row.addWidget(scan,1,2)
        row.setColumnStretch(1,1)
        settingsLayout.addWidget(group)

    maliExe = W.QLineEdit()
    maliExe.setPlaceholderText(tr('Path to malioc.exe'))
    maliCore = W.QComboBox()
    maliCore.setEditable(True)
    maliCore.setInsertPolicy(W.QComboBox.NoInsert)
    maliScan = W.QPushButton(tr('List Mali cores'))
    maliBrowse = W.QPushButton(tr('Find malioc.exe'))
    tool_section(tr('Mali Offline Compiler'), tr('Mali GPU core'),
                 maliExe, maliBrowse, maliCore, maliScan)
    maliConfig = Path(__file__).resolve().with_name('malioc.json')
    try:
        maliSettings = json.loads(maliConfig.read_text(encoding='utf-8'))
    except (OSError, ValueError, TypeError):
        maliSettings = {}
    if not isinstance(maliSettings, dict):
        maliSettings = {}

    def save_mali_config():
        try:
            executable = Path(maliExe.text().strip()).expanduser().resolve()
            try:
                saved_executable = str(executable.relative_to(maliConfig.parent.resolve()))
            except ValueError:
                saved_executable = str(executable)
            tempConfig = maliConfig.with_suffix('.json.tmp')
            tempConfig.write_text(json.dumps(dict(executable=saved_executable,
                core=maliCore.currentText().strip()), ensure_ascii=False, indent=2), encoding='utf-8')
            tempConfig.replace(maliConfig)
        except OSError as err:
            W.QMessageBox.warning(settings, tr('Mali configuration unavailable'), str(err))
            return False
        return True

    def find_malioc():
        saved = str(maliSettings.get('executable') or '')
        saved_path = Path(saved).expanduser() if saved else Path()
        if saved and not saved_path.is_absolute():
            saved_path = maliConfig.parent / saved_path
        candidates = [saved_path, Path(__file__).resolve().parent/'malioc.exe',
                      Path(__file__).resolve().parent/'mali_offline_compiler'/'malioc.exe']
        program_files = Path(os.environ.get('ProgramFiles', r'C:\Program Files'))
        arm_root = program_files/'Arm'
        if arm_root.is_dir():
            for pattern in ('*/mali_offline_compiler/malioc.exe',
                            '*/*/mali_offline_compiler/malioc.exe',
                            '*/*/*/mali_offline_compiler/malioc.exe'):
                candidates.extend(arm_root.glob(pattern))
            candidates.extend(arm_root.rglob('malioc.exe'))
        for candidate in candidates:
            if candidate.is_file():
                return str(candidate.resolve())
        return str(saved_path) if saved else ''

    maliExe.setText(find_malioc())
    saved_core = maliSettings.get('core', '')
    if saved_core:
        maliCore.setCurrentText(saved_core)
    rgaExe = W.QLineEdit()
    rgaExe.setPlaceholderText(tr('Path to rga.exe'))
    rgaAsic = W.QComboBox()
    rgaAsic.setEditable(True)
    rgaAsic.setInsertPolicy(W.QComboBox.NoInsert)
    rgaScan = W.QPushButton(tr('List AMD ASICs'))
    rgaBrowse = W.QPushButton(tr('Find rga.exe'))
    tool_section(tr('Radeon GPU Analyzer'), tr('AMD ASIC'),
                 rgaExe, rgaBrowse, rgaAsic, rgaScan)
    rgaConfig = Path(__file__).resolve().with_name('rga.json')
    try:
        rgaSettings = json.loads(rgaConfig.read_text(encoding='utf-8'))
    except (OSError, ValueError, TypeError):
        rgaSettings = {}
    if not isinstance(rgaSettings, dict):
        rgaSettings = {}

    def save_rga_config():
        try:
            executable = Path(rgaExe.text().strip()).expanduser().resolve()
            try:
                saved_executable = str(executable.relative_to(rgaConfig.parent.resolve()))
            except ValueError:
                saved_executable = str(executable)
            temp_config = rgaConfig.with_suffix('.json.tmp')
            temp_config.write_text(json.dumps(dict(executable=saved_executable,
                asic=rgaAsic.currentText().strip()), ensure_ascii=False, indent=2), encoding='utf-8')
            temp_config.replace(rgaConfig)
        except OSError as err:
            W.QMessageBox.warning(settings, tr('RGA configuration unavailable'), str(err))
            return False
        return True

    def find_rga():
        saved = str(rgaSettings.get('executable') or '')
        saved_path = Path(saved).expanduser() if saved else Path()
        if saved and not saved_path.is_absolute():
            saved_path = rgaConfig.parent / saved_path
        candidates = [saved_path, Path(__file__).resolve().parent/'rga.exe',
                      Path(__file__).resolve().parent/'rga_tool'/'rga.exe',
                      Path(__file__).resolve().parent/'rga_tool'/'bin'/'rga.exe']
        program_files = Path(os.environ.get('ProgramFiles', r'C:\Program Files'))
        candidates.extend(program_files.rglob('rga.exe') if (program_files/'AMD GPU Analyzer').is_dir()
                          else [])
        for candidate in candidates:
            if candidate.is_file():
                return str(candidate.resolve())
        return str(saved_path) if saved else ''

    rgaExe.setText(find_rga())
    saved_asic = str(rgaSettings.get('asic') or '')
    if saved_asic:
        rgaAsic.setCurrentText(saved_asic)

    def read_rga_asics():
        from rga import list_asics
        try:
            asics = list_asics(rgaExe.text())
            if not asics:
                raise RuntimeError(tr('No AMD ASICs were listed by RGA'))
            current = rgaAsic.currentText()
            rgaAsic.clear()
            rgaAsic.addItems(asics)
            rgaAsic.setCurrentText(current if current in asics else asics[0])
        except Exception as err:
            W.QMessageBox.warning(settings, tr('RGA ASIC list unavailable'), str(err))

    def choose_rga():
        path = W.QFileDialog.getOpenFileName(settings, tr('Select Radeon GPU Analyzer'),
            rgaExe.text(), 'Radeon GPU Analyzer (rga.exe)')[0]
        if path:
            rgaExe.setText(path)
            read_rga_asics()

    rgaBrowse.clicked.connect(choose_rga)
    rgaScan.clicked.connect(read_rga_asics)

    def choose_malioc():
        path = W.QFileDialog.getOpenFileName(settings, tr('Select Mali Offline Compiler'),
            maliExe.text(), 'Mali Offline Compiler (malioc.exe)')[0]
        if path:
            maliExe.setText(path)
            read_mali_cores()

    def read_mali_cores():
        from mali import list_cores
        try:
            cores = list_cores(maliExe.text())
            if not cores:
                raise RuntimeError(tr('No Mali cores were listed by the compiler'))
            current = maliCore.currentText()
            maliCore.clear()
            maliCore.addItems(cores)
            maliCore.setCurrentText(current if current in cores else cores[0])
        except Exception as err:
            W.QMessageBox.warning(settings, tr('Mali core list unavailable'), str(err))

    maliBrowse.clicked.connect(choose_malioc)
    maliScan.clicked.connect(read_mali_cores)
    tools = [(maliExe, maliCore, maliEnabled, save_mali_config,
              tr('Choose malioc.exe and a Mali GPU core before starting.')),
             (rgaExe, rgaAsic, rgaEnabled, save_rga_config,
              tr('Choose rga.exe and an AMD ASIC before starting.'))]
    previous = {}
    def snapshot(path, combo):
        return path.text(), combo.currentText(), [combo.itemText(i) for i in range(combo.count())]

    def open_settings(focus=None):
        for path, combo, enabled, save, message in tools:
            previous[path] = snapshot(path, combo)
        if focus is not None:
            focus.setFocus()
        if settings.exec_() == W.QDialog.Accepted:
            return True
        for path, combo, enabled, save, message in tools:
            original, choice, items = previous[path]
            path.setText(original)
            combo.clear()
            combo.addItems(items)
            combo.setCurrentText(choice)
        return False

    def save_settings():
        changed = []
        for path, combo, enabled, save, message in tools:
            dirty = (path.text(), combo.currentText()) != previous[path][:2]
            if (dirty or enabled.isChecked()) and (
                    not Path(path.text().strip()).is_file() or not combo.currentText().strip()):
                W.QMessageBox.warning(settings, enabled.text(), message)
                return
            if dirty:
                changed.append((path, combo, save))
        for path, combo, save in changed:
            if not save():
                return
            previous[path] = snapshot(path, combo)
        settings.accept()

    actions = W.QHBoxLayout()
    settingsLayout.addLayout(actions)
    actions.addStretch()
    button(actions, tr('Cancel'), settings.reject)
    saveButton = button(actions, tr('Save'), save_settings)
    saveButton.setDefault(True)
    saveButton.setStyleSheet('background:#116d64;font-weight:600;')
    def unity_options():
        dialog = unity_panel.UnityOptionsDialog(win, unity, maliExe.text().strip(),
                                                maliCore.currentText())
        if dialog.exec_() == W.QDialog.Accepted:
            unity.update(dialog.result_options or dict(enabled=False))
            update_unity()
        dialog.deleteLater()
    button(heading, tr('Unity shader analysis'), unity_options)
    button(heading, tr('Settings'), open_settings)
    edits = []
    bar = line()
    editText = W.QLabel(tr('Optional: choose the exported original, then an edited GLSL copy.'))
    def add_edit():
        from metrics import digest
        src = W.QFileDialog.getOpenFileName(win,tr('Original exported shader'),'',
                                            'GLSL (*.vert *.frag *.comp *.geom *.tesc *.tese)')[0]
        if not src:
            return
        changed = W.QFileDialog.getOpenFileName(win,tr('Modified GLSL source'))[0]
        if changed:
            edits.append(dict(file=changed,sha256=digest(Path(src).read_bytes()),stage=Path(src).suffix[1:]))
            editText.setText(str(len(edits))+' · '+Path(changed).name)
    def clear():
        edits.clear()
        editText.setText('0')
    button(bar,tr('Add shader edit'),add_edit)
    button(bar,tr('Clear edits'),clear)
    bar.addWidget(editText,1)
    log = W.QPlainTextEdit()
    log.setReadOnly(True)
    layout.addWidget(log,1)
    bar = line()
    bar.addWidget(dest,1)
    def browse():
        d = W.QFileDialog.getExistingDirectory(win,tr('Output directory'),dest.text())
        if d:
            dest.setText(d)
            dest.setModified(True)
    button(bar,tr('Output directory'),browse)
    proc = C.QProcess(win)
    timer = C.QTimer(win)
    current = {}
    def poll():
        path = current['path']/'progress.log'
        if path.exists():
            log.setPlainText(path.read_text(encoding='utf8',errors='replace')[-4000:])
            log.verticalScrollBar().setValue(log.verticalScrollBar().maximum())
    def done(*args):
        timer.stop()
        poll()
        run.setEnabled(True)
        view.setEnabled((current['path']/'index.html').is_file())
        markdown.setEnabled((current['path']/'report.md').is_file())
        log.appendPlainText(tr('Exit status: ')+str(proc.exitCode()))
        if proc.exitCode()==4 and 'Static SPIR-V report only' in log.toPlainText():
            log.appendPlainText(tr('Local Vulkan replay is unavailable. Open the static shader report, or select the capture device and apply it to the row for GPU timing.'))
        if proc.exitCode()!=0:
            log.appendPlainText(proc.readAllStandardError().data().decode('utf8','replace')[-1800:])
    def begin():
        if not jobs or not dest.text().strip():
            return
        source_count = len(unity_sources())
        if (source_count == 1 and unity['enabled'] and unity['compare'] and not unity['baseline']):
            W.QMessageBox.warning(win, tr('Unity shader analysis'),
                tr('Add a second Unity source or select a previous report as the baseline.'))
            return
        for path, combo, enabled, save, message in tools:
            if enabled.isChecked() and (not Path(path.text().strip()).is_file()
                                        or not combo.currentText().strip()):
                if not open_settings(combo):
                    return
                break
        out = Path(dest.text()).resolve()
        try:
            out.mkdir(parents=True,exist_ok=True)
            key = time.strftime('%Y%m%d-%H%M%S')+'-'+str(os.getpid())+'-'+str(time.time_ns() if hasattr(time,'time_ns') else int(time.time()*1000))
            current['path'] = out/key
            job = out/(key+'.json')
            job.write_text(json.dumps(dict(out=str(out/key),frames=[j for j in jobs if 'target' in j],
                sources=[j['file'] for j in jobs if 'target' not in j],
                options=dict(timing=gpu.isChecked(),materialOnly=material.isChecked(),edits=edits,
                             unity=unity_panel.for_job(unity, source_count, maliCore.currentText()),
                             tolerance=tolerance.value(),maxChanged=allowed.value()/100,
                             mali=dict(enabled=maliEnabled.isChecked(),executable=maliExe.text().strip(),
                                       core=maliCore.currentText().strip(),timeout=120),
                             rga=dict(enabled=rgaEnabled.isChecked(),executable=rgaExe.text().strip(),
                                      asic=rgaAsic.currentText().strip(),timeout=180)))),encoding='utf8')
        except OSError as err:
            W.QMessageBox.warning(win,tr('Output directory'),str(err))
            return
        proc.start(str(Path(__file__).resolve().parents[1]/'BreadFrames.exe'),['--batch',str(job)])
        if not proc.waitForStarted(5000):
            log.setPlainText(proc.errorString())
            return
        run.setEnabled(False)
        view.setEnabled(False)
        markdown.setEnabled(False)
        timer.start(800)
    def open_report():
        G.QDesktopServices.openUrl(C.QUrl.fromLocalFile(str(current['path']/'index.html')))
    run = button(bar,tr('Run analysis'),begin)
    run.setStyleSheet('background:#116d64;font-weight:600;')
    markdown = button(bar,tr('Open Markdown'),lambda: G.QDesktopServices.openUrl(
        C.QUrl.fromLocalFile(str(current['path']/'report.md'))))
    markdown.setEnabled(False)
    view = button(bar,tr('Open HTML'),open_report)
    view.setEnabled(False)
    timer.timeout.connect(poll)
    proc.finished.connect(done)
    class BlockClose(C.QObject):
        def eventFilter(self,obj,event):
            if event.type()==C.QEvent.Close and proc.state()!=C.QProcess.NotRunning:
                event.ignore()
                return True
            return False
    closer = BlockClose(win)
    win.installEventFilter(closer)
    if '--self-test' in arguments:
        if not jobs:
            raise ValueError('Expected an input file')
        begin()
        if proc.state()==C.QProcess.NotRunning and not view.isEnabled():
            raise RuntimeError('Worker not started')
        def finish_test(*args):
            print(log.toPlainText(),flush=True)
            app.exit(proc.exitCode() if view.isEnabled() else 9)
        proc.finished.connect(finish_test)
        C.QTimer.singleShot(30000,lambda:app.exit(8))
    else:
        win.show()
    return app.exec_()
