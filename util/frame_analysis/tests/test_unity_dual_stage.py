"""Unity stage pairing, optimization flags and evidence-backed DXC wrapper attribution."""
import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import shader_profile
import unity_source


class DualStageTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        temp = Path(work.name)
        self.root = temp/'frame_analysis'
        self.dxc = self.root/'rga_tool/utils/dx12/dxc/dxc.exe'
        self.dxc.parent.mkdir(parents=True)
        self.dxc.touch()
        self.request = temp/'request.json'
        self.source = temp/'test.shader'
        self.source.write_text('''Shader "Sample" { SubShader { Pass {
Name "Forward"
HLSLPROGRAM
#pragma vertex Vertex
#pragma fragment Pixel
float4 Vertex() : SV_Position { return 0; }
float4 Pixel() : SV_Target { return 1; }
ENDHLSL
} } }
''', encoding='utf8')
        self.calls = []
        self.fail = None

    def compile(self, cmd, cwd, **kwargs):
        self.calls.append(cmd)
        flag = '-Fo' if '-Fo' in cmd else '-o'
        name = cmd[cmd.index(flag) + 1]
        if name == self.fail:
            return mock.Mock(returncode=1, stdout=b'Compile error')
        (Path(cwd)/name).write_bytes(b'compiled')
        return mock.Mock(returncode=0, stdout=b'')

    def profile(self, **kwargs):
        job = dict(operation='unityCompile', source=str(self.source), stage='vert',
                   entry='Override', keywords='KEY_A KEY_B', platform='D3D11', dualStage=True)
        job.update(kwargs)
        self.request.write_text(json.dumps(job), encoding='utf8')
        with mock.patch.object(unity_source.subprocess, 'run', side_effect=self.compile), \
             mock.patch.object(unity_source.metrics, 'spirv_details',
                               side_effect=lambda *a: dict(functionOps=1, instructionLines=[
                                   dict(file='Source.hlsl', line=6, count=1, categories={'other': 1})])):
            return shader_profile.profile(self.request, self.root)

    def test_primary_override_not_copied_to_other_stage(self):
        result = self.profile(optimized=True)
        self.assertEqual(len(self.calls), 2)
        self.assertEqual(result['entry'], 'Override')
        peer = result['peer']
        self.assertEqual((peer['stage'], peer['entry']), ('frag', 'Pixel'))
        self.assertTrue(peer['spans'])
        self.assertNotIn('peer', peer)
        for key in ('keywords', 'platform', 'passIndex', 'passName', 'optimization'):
            self.assertEqual(result[key], peer[key])
        for cmd in self.calls:
            self.assertIn('-O3', cmd)
            self.assertNotIn('-Od', cmd)
            self.assertIn('-DKEY_A=1', cmd)
        self.assertIn('-DSHADER_STAGE_VERTEX=1', self.calls[0])
        self.assertIn('-DSHADER_STAGE_FRAGMENT=1', self.calls[1])
        self.assertNotIn('Override', self.calls[1])

    def test_peer_failure_does_not_replace_primary_and_primary_failure_stops(self):
        self.fail = 'peer.spv'
        result = self.profile(stage='frag', entry='', optimized=False)
        self.assertIn('Compile error', result['peerError'])
        self.assertNotIn('peer', result)
        self.assertEqual(result['entry'], 'Pixel')
        self.assertEqual(result['optimization'], '-Od')
        self.assertIn('Vertex', self.calls[-1])
        self.calls.clear()
        self.fail = 'module.spv'
        with self.assertRaisesRegex(ValueError, 'Compile error'):
            self.profile()
        self.assertEqual(len(self.calls), 1)

    def test_missing_peer_entry_skips_second_compilation(self):
        self.source.write_text(self.source.read_text().replace('#pragma fragment Pixel', ''))
        result = self.profile()
        self.assertIn('frag', result['peerError'])
        self.assertEqual(len(self.calls), 1)

    def test_single_and_compute_remain_single(self):
        for options in (dict(dualStage=False), dict(stage='comp', entry='Kernel')):
            self.calls.clear()
            result = self.profile(optimized=False, **options)
            self.assertNotIn('peer', result)
            self.assertNotIn('peerError', result)
            self.assertEqual(len(self.calls), 1)
            self.assertIn('-Od', self.calls[0])

    def test_glslang_default_does_not_claim_o3(self):
        self.dxc.unlink()
        compiler = self.root.parent/'replaylab/tools/glslang.exe'
        compiler.parent.mkdir(parents=True)
        compiler.touch()
        result = self.profile(optimized=True)
        for item, cmd in zip((result, result['peer']), self.calls):
            self.assertEqual(item['optimization'], 'default')
            self.assertNotIn('-O3', cmd)
            self.assertNotIn('-Od', cmd)


class WrapperTests(unittest.TestCase):
    def mark(self, caller=2, target=3, named='src.VERT', line=1):
        def instruction(op, *words):
            return struct.pack('<HH' + 'I'*len(words), op, 1 + len(words), *words)

        def string(name):
            data = name.encode('ascii') + b'\0'
            data += b'\0' * (-len(data) % 4)
            return struct.unpack('<' + 'I'*(len(data)//4), data)

        blob = (b'\0'*20 + instruction(15, 0, 2, *string('VERT')) +
                instruction(5, 3, *string(named)) + instruction(54, 1, caller, 0, 4) +
                instruction(57, 1, 5, target) + instruction(56))
        spans = [dict(name='VERT', file='Skin.hlsl', line=1, count=4)]
        asm = [dict(file=f, line=n, category='other', function=i) for f, n, i in
               [('Skin.hlsl', 1, 0), ('Skin.hlsl', 1, 1), ('Skin.hlsl', 2, 0), ('Extra.hlsl', 1, 0)]]
        ops = dict(instructionFunctions=[dict(name='VERT', file='Skin.hlsl', line=line),
                                        dict(name='src.VERT', file='Skin.hlsl', line=1)],
                   instructionAsm=asm, instructionCategories={'other': 4})
        unity_source._mark_wrapper(blob, 'VERT', ops, spans)
        return spans[0], asm

    def test_only_entry_wrapper_instructions_mapped_to_declaration(self):
        span, asm = self.mark()
        self.assertEqual(span['wrapper'], dict(count=1, categories={'other': 1}))
        self.assertEqual([i for i, row in enumerate(asm) if 'wrapper' in row], [0])
        self.assertTrue(asm[0]['wrapper'])
        self.assertEqual(span['count'], 4)

    def test_no_wrapper_without_matching_id_call_and_declaration(self):
        for options in (dict(caller=7), dict(target=7), dict(named='src.OTHER'), dict(line=2)):
            span, asm = self.mark(**options)
            self.assertNotIn('wrapper', span)
            self.assertFalse(any('wrapper' in row for row in asm))


if __name__ == '__main__':
    unittest.main()
