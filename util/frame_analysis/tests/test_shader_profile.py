"""Validate native viewer requests without installed vendor compilers or GPU devices."""
import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import frames
import shader_profile as worker


class ShaderProfileTests(unittest.TestCase):
    header = struct.pack('<5I', 0x07230203, 0x10000, 0, 10, 0)
    frag = struct.pack('<HHII8s', 15, 5, 4, 2, b'main\0')

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        folder = self.root/'job'
        folder.mkdir()
        self.request = folder/'request.json'
        self.source = folder/'shader.frag'
        self.source.write_bytes(self.header + self.frag)
        self.job = dict(source=str(self.source), stage='frag', encoding='SPIRV', api='Vulkan')

    def run_job(self, **edits):
        self.request.write_text(json.dumps(dict(self.job, **edits)), encoding='utf-8')
        with mock.patch.object(frames, 'HERE', self.root), mock.patch.object(
                sys, 'argv', ['BreadFrames.exe', '--shader-profile', str(self.request)]):
            code = frames.main()
        data = json.loads(self.request.with_name('result.json').read_text(encoding='utf8'))
        self.assertEqual(code, int('error' in data))
        return data

    def test_no_vendor_tools_still_reports_static_counts(self):
        data = self.run_job()
        self.assertEqual(data['ops']['moduleOps'], 1)
        self.assertEqual((data['maliCore'], data['amdAsic']), ('Mali-G78', 'gfx1100'))
        self.assertEqual(data['mali']['status'], 'unavailable')
        self.assertEqual(data['rga']['status'], 'unavailable')

    def test_saved_tool_targets_and_explicit_overrides(self):
        exe = self.root/'vendor'/'malioc.exe'
        exe.parent.mkdir()
        exe.touch()
        (self.root/'malioc.json').write_text(
            json.dumps(dict(executable='vendor/malioc.exe', core='Mali-G77')), encoding='utf8')
        with mock.patch.object(worker.mali, 'list_cores', side_effect=RuntimeError()), \
                mock.patch.object(worker.mali, 'analyze', return_value={'status':'ok'}) as moc, \
                mock.patch.object(worker.rga, 'list_asics', return_value=['gfx1030']), \
                mock.patch.object(worker.rga, 'analyze', return_value={'status':'ok'}):
            data = self.run_job(amdAsic='gfx1030')
            self.assertEqual(moc.call_args.args[0], exe)
            self.assertEqual((data['maliCore'], data['amdAsic']), ('Mali-G77', 'gfx1030'))
            self.assertEqual(data['amdAsics'], ['gfx1030'])
            self.assertEqual(data['maliCores'], [])
            self.assertEqual(data['mali']['status'], 'ok')
            self.assertEqual(self.run_job(maliCore='Mali-G610')['maliCore'], 'Mali-G610')

    def test_no_tool_for_wrong_stage_unsupported_api_or_external_source(self):
        with mock.patch.object(worker.mali, 'analyze') as moc, \
                mock.patch.object(worker.rga, 'analyze') as rga:
            self.assertIn('error', self.run_job(stage='vert'))
            self.assertIn('error', self.run_job(source=str(self.root/'other.frag')))
            self.assertEqual(self.run_job(api='D3D11')['rga']['status'], 'unsupported')
            self.source.write_bytes(b'#/**/include "local.glsl"')
            self.assertIn('error', self.run_job(encoding='GLSL', api='OpenGL ES'))
            moc.assert_not_called()
            rga.assert_not_called()

    def test_rga_cannot_select_entry_in_multi_entry_module(self):
        self.source.write_bytes(self.header + self.frag +
                                struct.pack('<HHII4s', 15, 4, 0, 1, b'vs\0\0'))
        with mock.patch.object(worker.rga, 'analyze') as rga:
            self.assertEqual(self.run_job()['rga']['status'], 'unsupported')
            rga.assert_not_called()


if __name__ == '__main__':
    unittest.main()
