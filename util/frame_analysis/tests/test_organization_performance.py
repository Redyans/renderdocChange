"""Exercise static before/after reporting without replay, Qt or real compilers."""
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import organization_performance as worker


def profile(count=2, core='Mali-G78', revision='r1p1', variants=('Main',)):
    shader = dict(core=core, revision=revision, variants=[
        dict(name=name, properties={'work_registers_used': count},
             pipelines=dict(longest_path_cycles=dict(byPipeline={'texture': count},
                                                      boundPipelines=['texture'])))
        for name in variants])
    return dict(ops=dict(source='glslang', functionOps=count, instructionLines=[{}],
                         instructionCategories={'memorySample': count - 2, 'wait': 0}),
                mali=dict(status='ok', data=dict(shaders=[shader])))


class OrganizationPerformanceTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)
        self.request = self.folder / 'job.json'
        self.job = dict(before='before.glsl', after='after.glsl', stage='fragment', out='report')
        for side in ('before', 'after'):
            (self.folder / self.job[side]).write_text(side, encoding='utf8')

    def run_job(self, expected=0, **changes):
        self.request.write_text(json.dumps(dict(self.job, **changes)), encoding='utf-8-sig')
        with mock.patch.object(sys, 'stderr'):
            self.assertEqual(worker.run(self.request, self.folder), expected)
        if not expected:
            out = self.folder / 'report'
            self.md = (out / 'performance.md').read_text(encoding='utf8')
            return json.loads((out / 'performance.json').read_text(encoding='utf8'))

    def test_paired_metrics_and_zero_denominator(self):
        with mock.patch.object(worker.shader_profile, 'profile', side_effect=[
                profile(), profile(3)]) as analyze:
            data = self.run_job(stage='Pixel')
        self.assertEqual(data['stage'], 'frag')
        self.assertEqual(data['status'], 'ok')
        self.assertEqual(data['instructions']['functionOps'],
                         dict(before=2, after=3, delta=1, percent=50))
        self.assertIsNone(data['instructions']['memorySample']['percent'])
        self.assertNotIn('wait', data['instructions'])
        self.assertNotIn('instructionLines', data['before'])
        self.assertEqual(data['mali'][0]['metrics']['longest.texture']['delta'], 1)
        self.assertIn('| 最长路径 | T | T |', self.md)
        for args, _ in analyze.call_args_list:
            self.assertNotEqual(args[0].parent, self.folder)
            self.assertFalse(args[0].exists())
        self.assertEqual((self.folder / 'before.glsl').read_bytes(), b'before')

    def test_incompatible_or_ambiguous_mali_keeps_instruction_comparison(self):
        for second in [profile(core='Mali-G77'), profile(revision='r0p0'),
                       profile(variants=('X',)), profile(variants=('Main', 'Main'))]:
            with mock.patch.object(worker.shader_profile, 'profile', side_effect=[profile(), second]):
                data = self.run_job(stage='vertex')
            self.assertEqual(data['status'], 'partial')
            self.assertEqual(data['mali'], [])
            self.assertEqual(data['instructions']['functionOps']['delta'], 0)
            self.assertTrue(data['notes'])

    def test_missing_compilers_or_failed_compile_no_zeroes(self):
        self.assertEqual(self.run_job()['status'], 'unavailable')
        self.assertIn('glslang.exe', self.md)
        failed = dict(ops=dict(unavailable='syntax <error> | line 9'),
                      mali=dict(status='error', reason='compile failed'))
        with mock.patch.object(worker.shader_profile, 'profile', side_effect=[profile(), failed]):
            data = self.run_job()
        self.assertEqual(data['status'], 'unavailable')
        self.assertEqual(data['instructions'], {})
        self.assertEqual(data['mali'], [])
        self.assertNotIn('<error>', self.md)
        self.assertIn('compile failed', self.md)

    def test_hlsl_and_includes_cannot_invoke_compilers(self):
        with mock.patch.object(worker.metrics, 'instruction_count') as glslang, \
                mock.patch.object(worker.shader_profile.mali, 'analyze') as mali:
            self.assertEqual(self.run_job(language='HLSL')['status'], 'unavailable')
            for name in ('before.glsl', 'after.glsl'):
                (self.folder / name).write_bytes(b'#/**/include "local.glsl"')
            self.assertEqual(self.run_job(stage='compute')['status'], 'unavailable')
            glslang.assert_not_called()
            mali.assert_not_called()

    def test_invalid_request_or_report_collision(self):
        self.run_job(expected=1, before='missing')
        self.run_job(expected=1, stage='unsupported')
        source = self.folder / 'performance.md'
        source.write_bytes(b'preserve me')
        self.run_job(expected=1, before=source.name, out='.')
        self.assertEqual(source.read_bytes(), b'preserve me')


if __name__ == '__main__':
    unittest.main()
