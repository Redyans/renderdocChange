"""Validate native viewer requests without installed vendor compilers or GPU devices."""
import base64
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
        self.assertEqual(data['ops']['memoryBreakdown'], dict(temporaryLoad=0, temporaryStore=0,
                         resourceLoad=0, resourceStore=0, otherLoad=0, otherStore=0))
        self.assertEqual((data['maliCore'], data['amdAsic']), ('Mali-G78', 'gfx1100'))
        self.assertEqual(data['mali']['status'], 'unavailable')
        self.assertEqual(data['rga']['status'], 'unavailable')

    def test_draw_snapshot_carries_only_measurements_for_matching_event(self):
        ops = dict(functionOps=20, memoryBreakdown={'temporaryLoad': 2}, pressurePeak=18, risk=2,
                   instructionLines=[dict(file='secret-path')])
        cap = dict(captureStage='frag', captureEID=677, captureShader='Cloth', ops=ops,
                   source='secret-source', maliCore='Mali-G78')
        draw = dict(eid=677, frameNumber=2280, gpuMs=.104, private='secret')
        peer = dict(captureEID=677, captureStage='vert', encoding='GLSL',
                    bytes=base64.b64encode(b'void main(){}').decode())
        with mock.patch.object(worker, '_profile_shader', return_value=dict(
                ops=ops, mali=dict(status='unavailable', reason='secret'))):
            res = self.run_job(operation='rdcDrawSnapshot', capture=cap, draw=draw, peerInput=peer)
        self.assertEqual(res['schema'], 'bread-draw/v1')
        self.assertEqual(res['draw']['gpuMs'], .104)
        self.assertEqual([s['stage'] for s in res['stages']], ['frag', 'vert'])
        self.assertEqual(res['stages'][1]['ops']['memoryBreakdown']['temporaryLoad'], 2)
        self.assertEqual(res['stages'][1]['ops']['pressurePeak'], 18)
        self.assertEqual(res['stages'][0]['ops']['risk'], 2)
        self.assertNotIn('secret', json.dumps(res))
        self.assertNotIn('bytes', json.dumps(res))
        peer['captureEID'] = 12
        res = self.run_job(operation='rdcDrawSnapshot', capture=cap, draw=draw, peerInput=peer)
        self.assertEqual(len(res['stages']), 1)
        draw['eid'] = 16
        self.assertIn('error', self.run_job(operation='rdcDrawSnapshot', capture=cap, draw=draw))

    def test_unity_compile_defaults_to_optimized_and_keeps_debug_override(self):
        with mock.patch('unity_source.profile', return_value={}) as compile_source:
            for flags, expected in (({}, True), ({'optimized': False}, False)):
                self.run_job(operation='unityCompile', **flags)
                self.assertIs(compile_source.call_args[0][0]['optimized'], expected)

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

    def test_capture_debug_text_only_uses_unambiguous_embedded_files(self):
        ops = dict(instructionLines=[dict(file='capture/a.hlsl', line=2, count=3,
                                          categories={'memoryLoad': 3})])
        embedded = [dict(file='engine/a.hlsl', text='float gain(){\n return x;\n}')]
        with mock.patch.object(worker.metrics, 'instruction_count', return_value=ops):
            data = self.run_job(detail=True, embedded=embedded)
            self.assertEqual(data['sources'][0]['file'], 'capture/a.hlsl')
            self.assertEqual(data['spans'][0]['count'], 3)
            self.assertNotIn('sources', self.run_job(detail=False, embedded=embedded))
            embedded.append(dict(file='vendor/a.hlsl', text=''))
            self.assertNotIn('sources', self.run_job(detail=True, embedded=embedded))

    def test_only_explicit_unity_actions_accept_project_input(self):
        import unity_source
        source = self.root/'outside job.shader'
        source.write_text('Shader "Test" {}', encoding='utf8')
        with mock.patch.object(unity_source, 'describe', return_value={'passes': []}) as describe:
            self.assertIn('error', self.run_job(source=str(source)))
            describe.assert_not_called()
            self.assertEqual(self.run_job(operation='unityDescribe', source=str(source)),
                             {'passes': []})
            describe.assert_called_once()

    def test_export_profiles_the_bound_stage_without_device_or_shader_paths(self):
        capture = dict(captureStage='vert', captureEID=904, maliCore='Mali-G710')
        peer = dict(captureStage='frag', captureEID=904, encoding='SPIRV', entry='main',
                    bytes=base64.b64encode(self.source.read_bytes()).decode('ascii'))
        with mock.patch.object(worker.mali, 'list_cores') as moc, mock.patch.object(
                worker.rga, 'list_asics') as rga:
            result = self.run_job(operation='shaderExport', capture=capture, peerInput=peer)
            self.assertEqual(result, {'ok': True})
            moc.assert_not_called()
            rga.assert_not_called()
        text = self.request.with_name('results.json').read_text(encoding='utf8')
        data = json.loads(text)
        self.assertNotIn(peer['bytes'], text)
        self.assertEqual([s['stage'] for s in data['stages']], ['vert', 'frag'])
        self.assertEqual(data['stages'][1]['maliCore'], 'Mali-G710')
        self.assertEqual(data['stages'][1]['captureEID'], 904)
        self.assertEqual(data['stages'][1]['moduleOps'], 1)

    def test_export_rejects_stale_malformed_or_missing_peer_and_keeps_primary(self):
        capture = dict(captureStage='frag', captureEID=904)
        peer = dict(captureStage='vert', captureEID=904, encoding='GLSL', bytes='invalid!')
        for other in [None, peer, dict(peer, captureEID=905, bytes='YXNk'),
                      dict(peer, captureStage='frag', bytes='YXNk')]:
            with mock.patch.object(worker, '_profile_shader') as analyze:
                self.assertEqual(self.run_job(operation='shaderExport', capture=capture,
                                              peerInput=other), {'ok': True})
                analyze.assert_not_called()
            data = json.loads(self.request.with_name('results.json').read_text(encoding='utf8'))
            self.assertEqual(len(data['stages']), 1)
            self.assertTrue(data['stages'][0]['peerUnavailable'])

    def test_rga_cannot_select_entry_in_multi_entry_module(self):
        self.source.write_bytes(self.header + self.frag +
                                struct.pack('<HHII4s', 15, 4, 0, 1, b'vs\0\0'))
        with mock.patch.object(worker.rga, 'analyze') as rga:
            self.assertEqual(self.run_job()['rga']['status'], 'unsupported')
            rga.assert_not_called()


if __name__ == '__main__':
    unittest.main()
