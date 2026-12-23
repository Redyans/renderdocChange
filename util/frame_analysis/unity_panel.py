"""Unity source options for BreadFrames. Runs with the bundled Qt 5 / Python 3.6."""
import re
from pathlib import Path

from PySide2 import QtCore as C, QtWidgets as W


UNITY_SUFFIXES = ('.shader', '.compute')


def tr(message):
    return C.QCoreApplication.translate('FrameAnalysis', message)


def defaults():
    return dict(enabled=True, editor='', api='Vulkan', keywords=[''], lods=[], passes=[],
                stages=['vert', 'frag', 'comp'], cores=[], baseline='', compare=False,
                variantLimit=1)


def for_job(options, count, current_core):
    return dict(options, enabled=bool(count and options['enabled']),
                cores=options['cores'] or [current_core.strip() or 'Mali-G78'])


def _unique(values):
    return list(dict.fromkeys(values))


def _split(text):
    return _unique(t.strip() for t in re.split(r'[,;，；]', text) if t.strip())


class UnityOptionsDialog(W.QDialog):
    def __init__(self, parent, options, compiler, current_core):
        super(UnityOptionsDialog, self).__init__(parent)
        self.setWindowTitle(tr('Unity shader analysis'))
        self.setMinimumWidth(680)
        self.compiler = compiler
        self.current_core = current_core.strip() or 'Mali-G78'
        self.result_options = None
        layout = W.QVBoxLayout(self)
        layout.setContentsMargins(18, 16, 18, 16)
        layout.setSpacing(10)
        self.enabled = W.QCheckBox(tr('Compile Unity sources for Android and analyze offline'))
        self.enabled.setChecked(options['enabled'])
        layout.addWidget(self.enabled)
        intro = W.QLabel(tr('BreadFrames finds the project from each source path. The first Unity run may take a minute.'))
        intro.setWordWrap(True)
        layout.addWidget(intro)
        body = W.QWidget()
        layout.addWidget(body)
        self.enabled.toggled.connect(body.setEnabled)
        body.setEnabled(options['enabled'])
        form = W.QFormLayout(body)
        form.setContentsMargins(0, 0, 0, 0)
        form.setVerticalSpacing(8)
        form.setFieldGrowthPolicy(W.QFormLayout.AllNonFixedFieldsGrow)

        def file_field(label, value, hint, pattern):
            row = W.QHBoxLayout()
            row.setSpacing(8)
            edit = W.QLineEdit(value)
            edit.setPlaceholderText(hint)
            row.addWidget(edit, 1)
            browse = W.QPushButton(tr('Browse…'))
            browse.setAutoDefault(False)
            def choose():
                path = W.QFileDialog.getOpenFileName(self, label, edit.text(), pattern)[0]
                if path:
                    edit.setText(path)
            browse.clicked.connect(choose)
            row.addWidget(browse)
            form.addRow(label, row)
            return edit, browse

        self.editor, unused = file_field(tr('Unity editor'), options['editor'],
            tr('Auto-detect a matching Unity 2022.3 editor'), 'Unity (Unity.exe)')
        row = W.QHBoxLayout()
        row.setSpacing(8)
        self.api = W.QComboBox()
        self.api.addItem('Vulkan', 'Vulkan')
        self.api.addItem('OpenGL ES 3', 'GLES3')
        self.api.setCurrentIndex(self.api.findData(options['api']))
        row.addWidget(self.api)
        row.addWidget(W.QLabel(tr('Standalone .compute files always use Vulkan.')), 1)
        form.addRow(tr('Graphics API'), row)
        self.comparison = W.QComboBox()
        self.comparison.addItem(tr('Analyze each source independently'), 'none')
        self.comparison.addItem(tr('Compare other sources with the first .shader or .compute file'), 'first')
        self.comparison.addItem(tr('Compare with a previous results.json'), 'history')
        form.addRow(tr('Comparison'), self.comparison)
        self.baseline, browse_baseline = file_field(tr('Previous report'), options['baseline'],
            tr('Select the results.json from a previous analysis'), 'JSON (*.json)')
        def update_baseline():
            enabled = self.comparison.currentData() == 'history'
            self.baseline.setEnabled(enabled)
            browse_baseline.setEnabled(enabled)
        self.comparison.currentIndexChanged.connect(update_baseline)
        self.comparison.setCurrentIndex(2 if options['baseline'] else int(options['compare']))
        update_baseline()

        self.lods = W.QLineEdit(', '.join(str(x) for x in options['lods']))
        self.lods.setPlaceholderText(tr('All LODs, or enter 100, 300'))
        form.addRow('LOD', self.lods)
        self.passes = W.QLineEdit(', '.join(options['passes']))
        self.passes.setPlaceholderText(tr('All passes, or enter comma-separated pass names'))
        form.addRow('Pass', self.passes)
        self.stages = []
        row = W.QHBoxLayout()
        for stage, label in [('vert', tr('Vertex')), ('frag', tr('Fragment')), ('comp', tr('Compute'))]:
            check = W.QCheckBox(label)
            check.setChecked(stage in options['stages'])
            self.stages.append((stage, check))
            row.addWidget(check)
        form.addRow(tr('Stages'), row)
        self.keywords = W.QPlainTextEdit()
        self.keywords.setFixedHeight(66)
        self.keywords.setPlaceholderText(tr('One set per line, separated by spaces. The empty set is always included.'))
        self.keywords.setPlainText('\n'.join(k for k in options['keywords'] if k))
        form.addRow(tr('Keyword sets'), self.keywords)
        row = W.QHBoxLayout()
        row.setSpacing(8)
        self.limit = W.QSpinBox()
        self.limit.setRange(1, 256)
        self.limit.setValue(options['variantLimit'])
        row.addWidget(self.limit)
        row.addWidget(W.QLabel(tr('1 disables automatic pragma expansion. Maximum 256 per pass.')), 1)
        form.addRow(tr('Variant limit'), row)

        self.use_current = W.QCheckBox(tr('Use the core from Settings (%1)').replace('%1', self.current_core))
        self.use_current.setChecked(not options['cores'])
        self.scan = W.QPushButton(tr('List Mali cores'))
        self.scan.setAutoDefault(False)
        self.scan.clicked.connect(self._scan)
        row = W.QHBoxLayout()
        row.addWidget(self.use_current, 1)
        row.addWidget(self.scan)
        form.addRow(tr('Mali targets'), row)
        self.cores = W.QListWidget()
        self.cores.setFlow(W.QListView.LeftToRight)
        self.cores.setWrapping(True)
        self.cores.setResizeMode(W.QListView.Adjust)
        self.cores.setGridSize(C.QSize(165, 31))
        self.cores.setFixedHeight(105)
        self.cores.setHorizontalScrollBarPolicy(C.Qt.ScrollBarAlwaysOff)
        self.cores.setSelectionMode(W.QAbstractItemView.NoSelection)
        self._fill(options['cores'], options['cores'])
        form.addRow(self.cores)
        self.use_current.toggled.connect(self._toggle_cores)
        self.cores.setVisible(not self.use_current.isChecked())
        actions = W.QHBoxLayout()
        actions.addStretch()
        cancel = W.QPushButton(tr('Cancel'))
        cancel.clicked.connect(self.reject)
        actions.addWidget(cancel)
        apply = W.QPushButton(tr('Apply'))
        apply.setStyleSheet('background:#116d64;font-weight:600;')
        apply.setDefault(True)
        apply.clicked.connect(self._apply)
        actions.addWidget(apply)
        layout.addLayout(actions)

    def _checked(self):
        return [self.cores.item(i).text() for i in range(self.cores.count())
                if self.cores.item(i).checkState() == C.Qt.Checked]

    def _fill(self, cores, selected):
        self.cores.clear()
        for core in cores:
            item = W.QListWidgetItem(core)
            item.setCheckState(C.Qt.Checked if core in selected else C.Qt.Unchecked)
            self.cores.addItem(item)

    def _toggle_cores(self, use_current):
        self.cores.setVisible(not use_current)
        if not use_current and not self.cores.count():
            self._scan()

    def _scan(self):
        from mali import list_cores
        try:
            cores = list_cores(self.compiler)
            if not cores:
                raise RuntimeError(tr('No Mali cores were listed by the compiler'))
            self._fill(cores, self._checked() or [self.current_core])
            self.use_current.setChecked(False)
        except Exception as err:
            if not self.cores.count():
                self.use_current.setChecked(True)
            W.QMessageBox.warning(self, tr('Mali core list unavailable'), str(err))

    def _apply(self):
        if not self.enabled.isChecked():
            self.accept()
            return
        editor = self.editor.text().strip()
        baseline = self.baseline.text().strip() if self.comparison.currentData() == 'history' else ''
        stages = [stage for stage, check in self.stages if check.isChecked()]
        cores = [] if self.use_current.isChecked() else self._checked()
        lods = _split(self.lods.text())
        error = ''
        if editor and (Path(editor).name.lower() != 'unity.exe' or not Path(editor).is_file()):
            error = tr('Choose a valid Unity.exe or clear the path for automatic detection.')
        elif self.comparison.currentData() == 'history' and (
                not Path(baseline).is_file() or Path(baseline).suffix.lower() != '.json'):
            error = tr('Select the results.json from a previous analysis')
        elif any(not re.fullmatch('[0-9]{1,9}', n) for n in lods):
            error = tr('Enter comma-separated nonnegative LOD numbers.')
        elif not stages:
            error = tr('Select at least one shader stage.')
        elif not self.use_current.isChecked() and not cores:
            error = tr('Select at least one Mali core.')
        if error:
            W.QMessageBox.warning(self, self.windowTitle(), error)
            return
        keywords = _unique([''] + [' '.join(k.split()) for k in self.keywords.toPlainText().splitlines()])
        self.result_options = dict(enabled=True, editor=editor, baseline=baseline, api=self.api.currentData(),
            compare=self.comparison.currentData() != 'none', keywords=keywords,
            lods=_unique(int(n) for n in lods), passes=_split(self.passes.text()),
            stages=stages, cores=cores, variantLimit=self.limit.value())
        self.accept()
