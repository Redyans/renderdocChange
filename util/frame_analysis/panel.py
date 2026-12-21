"""Qt front end for a standalone, serial replay worker."""
import json
import os
import sys
import time
import shutil
import subprocess
from pathlib import Path
from PySide2 import QtCore as C, QtGui as G, QtWidgets as W


def tr(message):
    return C.QCoreApplication.translate('FrameAnalysis',message)


def show(arguments):
    app = W.QApplication([sys.executable])
    translator = C.QTranslator()
    if C.QLocale.system().name().startswith('zh') or '--zh' in arguments:
        translator.load(str(Path(__file__).with_name('frames_zh_CN.qm')))
        app.installTranslator(translator)
    win = W.QWidget()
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
    layout.addWidget(title)
    layout.addWidget(W.QLabel(tr('Add RDCs in order. The first is the baseline. Select a replay target before adding files.')))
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
    def add(path):
        p = Path(path)
        if not p.is_file():
            return
        rec = dict(file=str(p.resolve()))
        if p.suffix.lower()=='.rdc':
            rec.update(target=target.currentData(),label=p.stem,build=build.text())
            text = target.currentText()+'   '+build.text()
        elif p.suffix.lower() in ('.shader','.hlsl','.cginc'):
            text = 'Unity'
        else:
            return
        jobs.append(rec)
        files.addItem(text+'    '+str(p))
    def choose():
        for path in W.QFileDialog.getOpenFileNames(win,tr('Select captures and Unity sources'),'',
                                                  'RDC / Unity (*.rdc *.shader *.hlsl *.cginc)')[0]:
            add(path)
    def remove():
        idx = files.currentRow()
        if idx>=0:
            jobs.pop(idx)
            files.takeItem(idx)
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
    for arg in arguments:
        if not arg.startswith('--'):
            add(arg)
    opts = line()
    gpu = W.QCheckBox(tr('GPU timing'))
    gpu.setChecked(True)
    opts.addWidget(gpu)
    material = W.QCheckBox(tr('Only UnityPerMaterial and globals'))
    opts.addWidget(material)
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
    output = Path.home()/'BreadFrames'
    dest = W.QLineEdit(str(output))
    bar = line()
    bar.addWidget(dest,1)
    def browse():
        d = W.QFileDialog.getExistingDirectory(win,tr('Output directory'),dest.text())
        if d:
            dest.setText(d)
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
        log.appendPlainText(tr('Exit status: ')+str(proc.exitCode()))
        if proc.exitCode()!=0:
            log.appendPlainText(proc.readAllStandardError().data().decode('utf8','replace')[-1800:])
    def begin():
        if not jobs or not dest.text().strip():
            return
        out = Path(dest.text()).resolve()
        try:
            out.mkdir(parents=True,exist_ok=True)
            key = time.strftime('%Y%m%d-%H%M%S')+'-'+str(os.getpid())+'-'+str(time.time_ns() if hasattr(time,'time_ns') else int(time.time()*1000))
            current['path'] = out/key
            job = out/(key+'.json')
            job.write_text(json.dumps(dict(out=str(out/key),frames=[j for j in jobs if 'target' in j],
                sources=[j['file'] for j in jobs if 'target' not in j],
                options=dict(timing=gpu.isChecked(),materialOnly=material.isChecked(),edits=edits,
                             tolerance=tolerance.value(),maxChanged=allowed.value()/100))),encoding='utf8')
        except OSError as err:
            W.QMessageBox.warning(win,tr('Output directory'),str(err))
            return
        proc.start(str(Path(__file__).resolve().parents[1]/'BreadFrames.exe'),['--batch',str(job)])
        if not proc.waitForStarted(5000):
            log.setPlainText(proc.errorString())
            return
        run.setEnabled(False)
        view.setEnabled(False)
        timer.start(800)
    def open_report():
        G.QDesktopServices.openUrl(C.QUrl.fromLocalFile(str(current['path']/'index.html')))
    run = button(bar,tr('Run analysis'),begin)
    run.setStyleSheet('background:#116d64;font-weight:600;')
    view = button(bar,tr('Open report'),open_report)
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
