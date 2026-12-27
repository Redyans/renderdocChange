"""Converting authored sources must preserve buffers and run outside the UI thread."""
import ast
from types import SimpleNamespace
from unittest import mock

import pytest

from test_shader_workspace_panel import MODULE_PATH, _load_without_qt
from test_shader_source_flow_async import Executor


def panel():
    workspace = _load_without_qt()
    names = {'_convert_current_to_hlsl', '_hlsl_conversion_ready', '_preview_current_hlsl'}
    nodes = [node for node in ast.walk(ast.parse(MODULE_PATH.read_text('utf8')))
             if isinstance(node, ast.FunctionDef) and node.name in names]
    namespace = {}
    scope = dict(workspace.__dict__, QtCore=SimpleNamespace(QCoreApplication=SimpleNamespace(
        applicationDirPath=lambda: "portable", translate=lambda context, text: text)))
    exec(compile(ast.Module(body=nodes, type_ignores=[]), str(MODULE_PATH), 'exec'), scope, namespace)
    instance = type('ConversionPanel', (), namespace)()
    instance.binding = {'captureSessionId': 'session'}
    instance._current_capture_binding = lambda: instance.binding
    editor = mock.Mock()
    editor.GetText.return_value = 'void main() {}'
    document = {'workspaceId': 'workspace', 'available': True, 'documentToken': 5,
                'sourcePath': 'shader.glsl', 'rawSha256': 'a' * 64,
                'baselineEditorText': editor.GetText(), 'editor': editor,
                'captureBinding': instance.binding}
    instance._documents = {'workspace': document}
    instance._current_document = lambda: document
    instance._document_workspace_path = lambda key, doc: 'workspace/path'
    instance._snapshot_generation = 1
    instance.project_selection_path = 'project'
    instance._snapshot_owner = 'owner'
    instance._snapshot_executor = Executor()
    instance._update_conversion_button = mock.Mock()
    instance._save_client = mock.Mock()
    instance._save_client.live_edit_operation.return_value = {
        'sourcePreserved': True, 'workspacePath': 'new-hlsl', 'sourcePath': 'new-hlsl/shader.hlsl',
        'compiled': True, 'status': 'ok', 'readyForEditing': True}
    instance.status_label = mock.Mock()
    instance.refresh = mock.Mock()
    instance._alive = True
    instance._shutting_down = False
    return instance, document


def test_conversion_submits_only_saved_source_hash_off_the_ui_thread():
    instance, document = panel()
    instance._convert_current_to_hlsl()
    instance._save_client.live_edit_operation.assert_not_called()
    assert document['conversionInFlight']
    instance._snapshot_executor.deliver()
    instance._save_client.live_edit_operation.assert_called_once_with('convert-hlsl', {
        'source_workspace_path': 'workspace/path', 'expected_source_sha256': 'a' * 64}, instance.binding)
    assert 'conversionInFlight' not in document
    document['editor'].SetText.assert_not_called()
    instance.refresh.assert_called_once_with(True)


@pytest.mark.parametrize('condition', ['dirty', 'conflict', 'saveInFlight', 'commitUnknown',
                                      'pendingSave', 'text-changed', 'wrong-capture', 'hlsl'])
def test_conversion_preserves_unsettled_buffers_and_wrong_context(condition):
    instance, document = panel()
    if condition == 'text-changed':
        document['editor'].GetText.return_value += '// unsaved'
    elif condition == 'wrong-capture':
        instance.binding = {'captureSessionId': 'other'}
    elif condition == 'hlsl':
        document['sourcePath'] = 'shader.hlsl'
    else:
        document[condition] = True
    instance._convert_current_to_hlsl()
    assert not instance._snapshot_executor.jobs
    instance._save_client.live_edit_operation.assert_not_called()
    document['editor'].SetText.assert_not_called()


@pytest.mark.parametrize('condition', ['capture', 'source', 'document', 'project', 'closed'])
def test_conversion_finishing_after_context_change_does_not_reopen_or_overwrite(condition):
    instance, document = panel()
    instance._convert_current_to_hlsl()
    if condition == 'capture': instance.binding = {'captureSessionId': 'other'}
    if condition == 'source': document['rawSha256'] = 'b' * 64
    if condition == 'document': document['documentToken'] += 1
    if condition == 'project': instance.project_selection_path = 'other'
    if condition == 'closed': instance._alive = False
    instance._snapshot_executor.deliver()
    instance.refresh.assert_not_called()
    document['editor'].SetText.assert_not_called()


def test_conversion_error_is_explained_and_original_source_stays_editable():
    instance, document = panel()
    instance._convert_current_to_hlsl()
    unused, callback = instance._snapshot_executor.jobs[0]
    callback(None, 'shader.glsl:2: unknown type float4')
    assert 'unknown type float4' in instance.status_label.setText.call_args.args[0]
    assert 'conversionInFlight' not in document
    instance.refresh.assert_not_called()
    document['editor'].SetText.assert_not_called()


def test_conversion_registry_refresh_does_not_discard_its_own_success():
    instance, document = panel()
    instance._convert_current_to_hlsl()
    instance._snapshot_generation += 1  # Registering the new workspace updates the watched registry.
    instance._snapshot_executor.deliver()
    instance.refresh.assert_called_once_with(True)


def test_conversion_abi_failure_is_not_reported_as_a_success():
    instance, document = panel()
    instance._convert_current_to_hlsl()
    unused, callback = instance._snapshot_executor.jobs[0]
    callback({'readyForEditing': False, 'abiValidation': {'error': 'location changed'}}, None)
    assert 'location changed' in instance.status_label.setText.call_args.args[0]
    instance.refresh.assert_not_called()


def test_opengl_preview_uses_current_buffer_and_does_not_call_authoring_host():
    instance, document = panel()
    document.update(workspace={"stage": "fragment", "targetProfile": {"apiEnvironment": "opengl"}},
                    documentKind="capture-source", dirty=True, textRevision=1)
    instance._show_hlsl_preview = mock.Mock()
    compiler = instance._preview_current_hlsl.__globals__["_visual_compiler"]
    with mock.patch.object(compiler.Compiler, "preview_glsl_hlsl",
                           return_value={"text": "float4 main() {}"}) as preview:
        instance._convert_current_to_hlsl()
        preview.assert_not_called()
        instance._snapshot_executor.deliver()
        preview.assert_called_once_with("void main() {}", "fragment")
    instance._show_hlsl_preview.assert_called_once_with(document, {"text": "float4 main() {}"})
    instance._save_client.live_edit_operation.assert_not_called()
    document["editor"].SetText.assert_not_called()
    assert "conversionInFlight" not in document


def test_opengl_preview_rejects_stale_editor_results():
    instance, document = panel()
    instance.ctx = SimpleNamespace(APIProps=lambda: SimpleNamespace(pipelineType="GraphicsAPI.OpenGL"))
    document.update(workspace={"stage": "vertex"}, textRevision=1)
    instance._show_hlsl_preview = mock.Mock()
    instance._convert_current_to_hlsl()
    assert document["conversionInFlight"]["preview"]
    document["textRevision"] += 1
    unused, callback = instance._snapshot_executor.jobs[0]
    callback({"text": "float4 main() {}"}, "")
    instance._show_hlsl_preview.assert_not_called()
    assert "conversionInFlight" not in document


@pytest.mark.parametrize("src", ['#include "inc.glsl"', '#/**/include "abc"', '#inc\\\nlude "abc"',
                                  '#extension GL_GOOGLE_include_directive : enable'])
def test_glsl_preview_never_resolves_includes_from_capture(src):
    module = _load_without_qt()._visual_compiler
    with mock.patch.object(module.Compiler, "_run") as run:
        with pytest.raises(module.CompilerError, match="self-contained"):
            module.Compiler().preview_glsl_hlsl(src, "vertex")
        run.assert_not_called()


def test_glsl_preview_uses_only_packaged_compilers_and_opengl_semantics():
    module = _load_without_qt()._visual_compiler
    compiler = module.Compiler()
    with mock.patch.object(compiler, "_tool", side_effect=lambda name: name), \
            mock.patch.object(compiler, "_run", return_value=(b"float4 main() {}", "")) as run:
        with pytest.raises(module.CompilerError, match="Missing packaged"):
            compiler.preview_glsl_hlsl("void main() {}", "fragment")
        run.assert_not_called()
        compiler._origins = {"glslang": "packaged", "spirv-cross": "packaged"}
        result = compiler.preview_glsl_hlsl("#version 300 es\nvoid main() {}", "fragment")
        assert result["es300"] and "main()" in result["text"]
        first, second = [r.args[0] for r in run.call_args_list]
        assert "-G" in first and "-V" not in first and "310es" in first and "input.frag" in first
        assert "--hlsl" in second and "module.spv" in second
