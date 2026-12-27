"""Focused tests for the optional Arm MOC adapter."""
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import mali


class MaliAdapterTests(unittest.TestCase):
    def test_portable_path_stages_only_selected_moc_and_its_graphics_drivers(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp).resolve()/'图形 工具'
            (folder/'graphics').mkdir(parents=True)
            exe = folder/'malioc.exe'
            exe.write_bytes(b'compiler')
            (folder/'graphics'/'Mali-Gxx_r56.dll').write_bytes(b'driver')
            (folder/'graphics'/'foreign.dll').write_bytes(b'ignored')
            (folder/'malioc.json').write_bytes(b'ignored')
            source = folder/'test.frag'
            source.write_text('void main() {}', encoding='utf8')
            staged = []

            def run(args, **kwargs):
                compiler = Path(args[0])
                self.assertNotEqual(compiler, exe)
                staged.append(compiler.parent)
                self.assertEqual(compiler.read_bytes(), b'compiler')
                self.assertEqual(sorted(p.name for p in compiler.parent.rglob('*') if p.is_file()),
                                 ['Mali-Gxx_r56.dll', 'malioc.exe'])
                self.assertEqual((compiler.parent/'graphics'/'Mali-Gxx_r56.dll').read_bytes(), b'driver')
                if '--list' in args:
                    return mock.Mock(returncode=0, stdout=b'{"cores":[{"core":"Mali-G78"}]}')
                self.assertNotEqual(Path(kwargs['cwd']), compiler.parent)
                raise mali.subprocess.TimeoutExpired(args, 1)

            with mock.patch.object(mali, 'os') as system, \
                 mock.patch.object(mali, '_ascii_path', side_effect=lambda p: None if p == exe else p), \
                 mock.patch.object(mali.subprocess, 'run', side_effect=run):
                system.name = 'nt'
                self.assertEqual(mali.list_cores(exe), ['Mali-G78'])
                result = mali.analyze(exe, source, 'OpenGLES', 'Mali-G78', 'main', folder/'out')
            self.assertEqual(result['status'], 'timeout')
            self.assertEqual(len(staged), 2)
            self.assertTrue(all(not path.exists() for path in staged))
            self.assertEqual(exe.read_bytes(), b'compiler')

    def test_ascii_and_short_aliases_need_no_staging(self):
        with mock.patch.object(mali, 'os') as system, \
             mock.patch.object(mali.tempfile, 'TemporaryDirectory') as make_temp:
            system.name = 'nt'
            ascii_path = Path('Tools Here')/'malioc.exe'
            with mali._compiler_path(ascii_path) as compiler:
                self.assertEqual(compiler, ascii_path)
            with mock.patch.object(mali, '_ascii_path', return_value=ascii_path):
                with mali._compiler_path(Path('工具')/'malioc.exe') as compiler:
                    self.assertEqual(compiler, ascii_path)
            make_temp.assert_not_called()

    def test_summarizes_pipeline_vectors_without_summing_stages(self):
        report = {
            'schema': {'name': 'performance', 'version': 0},
            'producer': {'name': 'Mali Offline Compiler', 'version': [7, 2, 0]},
            'shaders': [{
                'hardware': {'core': 'Mali-G78', 'architecture': 'Valhall', 'revision': 'r1p1'},
                'shader': {'api': 'Vulkan', 'type': 'Fragment'},
                'properties': [{'name': 'work_registers_used', 'value': 4}],
                'variants': [{'name': 'Main', 'performance': {
                    'pipelines': ['arith_fma', 'texture'],
                    'longest_path_cycles': {'cycle_count': [1.5, 0.25],
                                            'bound_pipelines': ['arith_fma']},
                }}],
            }],
        }
        value = mali.summarize(report)
        self.assertEqual(value['shaders'][0]['core'], 'Mali-G78')
        self.assertEqual(value['shaders'][0]['variants'][0]['pipelines']
                         ['longest_path_cycles']['byPipeline'],
                         {'arith_fma': 1.5, 'texture': 0.25})
        self.assertEqual(value['shaders'][0]['variants'][0]['properties']['work_registers_used'], 4)

    def test_command_selects_vulkan_spirv_and_gles(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            spv = root / 'shader.bin'
            spv.write_bytes(mali.SPIRV_MAGIC + b'\x00' * 16)
            args, reason = mali._command(root / 'malioc.exe', spv, 'Vulkan', 'Mali-G78', 'main')
            self.assertIsNone(reason)
            self.assertIn('--vulkan', args)
            self.assertIn('--spirv', args)
            self.assertIn('-c', args)
            self.assertIn('--format', args)
            glsl = root / 'shader.frag'
            glsl.write_text('void main() {}', encoding='utf-8')
            args, reason = mali._command(root / 'malioc.exe', glsl, 'OpenGL', 'Mali-G78', 'main')
            self.assertIsNone(reason)
            self.assertIn('--opengles', args)
            self.assertIn('-c', args)

    def test_rejects_non_mali_or_mismatched_shader_input(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / 'shader.bin'
            source.write_bytes(b'not shader data')
            args, reason = mali._command(root / 'malioc.exe', source, 'D3D12', 'Mali-G78', 'main')
            self.assertIsNone(args)
            self.assertIn('supported', reason)
            source.write_bytes(mali.SPIRV_MAGIC + b'\x00' * 16)
            args, reason = mali._command(root / 'malioc.exe', source, 'OpenGL', 'Mali-G78', 'main')
            self.assertIsNone(args)
            self.assertIn('non-Vulkan', reason)

    def test_analyze_preserves_raw_report_and_normalized_data(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            exe = root / 'malioc.exe'
            exe.write_bytes(b'fake')
            src = root / 'shader.frag'
            src.write_text('void main() {}', encoding='utf-8')
            payload = {'schema': {'name': 'performance', 'version': 0},
                       'producer': {'name': 'Mali Offline Compiler', 'version': [8, 0]},
                       'shaders': [{'hardware': {'core': 'Mali-G78'},
                                    'shader': {'api': 'OpenGL ES', 'type': 'Fragment'},
                                    'variants': []}]}
            with mock.patch.object(mali.subprocess, 'run') as run:
                run.return_value = mock.Mock(returncode=0, stdout=json.dumps(payload).encode('utf-8'),
                                             stderr=b'')
                result = mali.analyze(exe, src, 'OpenGL', 'Mali-G78', 'main', root / 'out')
            self.assertEqual(result['status'], 'ok')
            self.assertTrue((root / 'out' / result['report']).is_file())
            self.assertEqual(result['data']['producer']['version'], [8, 0])
            self.assertTrue(any(arg.endswith('.frag') for arg in run.call_args.args[0]))
            self.assertEqual(result['command'][0], 'malioc.exe')
            self.assertNotIn(str(exe), json.dumps(result))

    def test_analyze_reports_missing_tool_and_invalid_output(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / 'shader.frag'
            source.write_text('void main() {}', encoding='utf-8')
            missing = mali.analyze(root / 'missing.exe', source, 'OpenGL', 'Mali-G78',
                                   'main', root / 'out')
            self.assertEqual(missing['status'], 'unavailable')
            exe = root / 'malioc.exe'
            exe.write_bytes(b'fake')
            with mock.patch.object(mali.subprocess, 'run') as run:
                run.return_value = mock.Mock(returncode=2, stdout=b'Invalid core', stderr=b'')
                failed = mali.analyze(exe, source, 'OpenGL', 'Mali-G78', 'main', root / 'out')
            self.assertEqual(failed['status'], 'error')
            self.assertEqual(failed['reason'], 'MOC did not return JSON')

    def test_analyze_uses_spirv_filename_for_vulkan_input(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            exe = root / 'malioc.exe'
            exe.write_bytes(b'fake')
            src = root / 'capture.bin'
            src.write_bytes(mali.SPIRV_MAGIC + b'\x00' * 16)
            payload = {'schema': {'name': 'performance', 'version': 0},
                       'producer': {},
                       'shaders': [{'hardware': {'core': 'Mali-G78'},
                                    'shader': {'api': 'Vulkan', 'type': 'Vertex'},
                                    'variants': []}]}
            with mock.patch.object(mali.subprocess, 'run') as run:
                run.return_value = mock.Mock(returncode=0, stdout=json.dumps(payload).encode('utf-8'),
                                             stderr=b'')
                result = mali.analyze(exe, src, 'Vulkan', 'Mali-G78', 'main', root / 'out')
            self.assertEqual(result['status'], 'ok')
            self.assertFalse((root / 'capture.spv').exists())
            self.assertTrue(any(arg.endswith('.spv') for arg in run.call_args.args[0]))

    def test_reads_core_names_from_json_list(self):
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / 'malioc.exe'
            exe.write_bytes(b'fake')
            payload = {'cores': [{'core': 'Mali-G78'}, {'core': 'Immortalis-G715'}]}
            with mock.patch.object(mali.subprocess, 'run') as run:
                run.return_value = mock.Mock(returncode=0, stdout=json.dumps(payload).encode('utf-8'),
                                             stderr=b'')
                self.assertEqual(mali.list_cores(exe), ['Mali-G78', 'Immortalis-G715'])

    def test_falls_back_to_text_core_list(self):
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / 'malioc.exe'
            exe.write_bytes(b'fake')
            with mock.patch.object(mali.subprocess, 'run') as run:
                run.side_effect = [
                    mock.Mock(returncode=2, stdout=b'Unknown JSON option'),
                    mock.Mock(returncode=0, stdout=b'Mali-G78\nImmortalis-G715\n'),
                ]
                self.assertEqual(mali.list_cores(exe), ['Mali-G78', 'Immortalis-G715'])
                self.assertEqual(run.call_count, 2)


if __name__ == '__main__':
    unittest.main()
