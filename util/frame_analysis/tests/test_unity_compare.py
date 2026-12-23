"""Unity comparison fixtures do not require a Unity installation or a real GPU."""
import json
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from unity_compare import compare


def source(path, *rows, name='Demo'):
    return dict(file=path, name=name, rows=list(rows))


def row(n=3, **options):
    data = dict(lod=300, passOrdinal=0, passIndex=0, sub=0, stage='frag', entry='main',
                keywords=['B', 'A'], backend='Vulkan', status='ok', sha256=str(n),
                ops=dict(moduleOps=n, functionOps=n-1, imageOps87to99=0))
    data['pass'] = 'Forward'
    data.update(options)
    return data


def mali(core, n, names=('Position', 'Varying')):
    variants = []
    for name in names:
        sign = 1 if name == 'Position' else -1
        props = dict(work_registers_used=10+sign*n, stack_spill_bytes=0)
        paths = {k: {'byPipeline': {'texture': n, 'arith_total': None}}
                 for k in ('total_cycles', 'shortest_path_cycles', 'longest_path_cycles')}
        variants.append(dict(name=name, properties=props, pipelines=paths))
    return row(n, core=core, mali=dict(status='ok', data=dict(shaders=[
        dict(core=core, variants=variants)])))


def pair(before, after):
    return compare(dict(sources=[source('a', *before), source('b', *after)]))


class CompareTests(unittest.TestCase):
    def test_keywords_ordinal_and_multiple_sources(self):
        a = source('a', row(4), row(6, passOrdinal=1))
        b = source('b', row(2, passOrdinal=1), row(4, keywords=['A','B'], sub=1, passIndex=3))
        c = source('c', row(7))
        results = compare(dict(sources=[a, b, c]))
        self.assertEqual([r['after'] for r in results], ['b', 'b', 'c', 'c'])
        self.assertEqual([r['metrics']['moduleOps']['delta'] for r in results[:3]], [0, -4, 3])
        self.assertEqual(results[-1]['status'], 'removed')

    def test_compare_disjoint_targets_only_on_common_core_and_variant(self):
        rows = pair([mali('Mali-G610', 2), mali('Mali-G78', 2)],
                    [mali('Mali-G78', 5, ('Varying','Position')), mali('Mali-G52', 5)])
        self.assertEqual(sum('moduleOps' in r['metrics'] for r in rows), 1)
        for result in rows:
            if 'Mali-G78' in result['key']:
                metrics = result['metrics']
                self.assertEqual(metrics['work_registers_used']['delta'],
                                 3 if 'Position' in result['key'] else -3)
                self.assertEqual(metrics['stack_spill_bytes']['delta'], 0)
                for path in ('total', 'shortest', 'longest'):
                    self.assertEqual(metrics[path+'.texture']['delta'], 3)
                    self.assertNotIn(path+'.arith_total', metrics)
            elif 'Mali' in result['key']:
                self.assertEqual(result['status'], 'incompatible')
                self.assertFalse(result['metrics'])

    def test_kernel_stage_lod_and_keys_are_distinct(self):
        for change in (dict(stage='vert'), dict(lod=200), dict(keywords=['A']),
                       dict(kernel='K1'), dict(entry='other')):
            results = pair([row()], [row(**change)])
            self.assertEqual([r['status'] for r in results], ['removed', 'added'])
        results = pair([row()], [row(backend='GLES3')])
        self.assertTrue(all(r['status']=='incompatible' for r in results))

    def test_rga_extracts_only_selected_asic(self):
        def gpu(n):
            stats = 'DEVICE,USED_VGPRs,SGPR_SPILLS\ngfx1030,100,2\ngfx1100,{},0\n'.format(n)
            return row(n, asic='gfx1100', rga=dict(status='ok', core='gfx1100',
                       statistics=stats, instructions=n*2))
        results = pair([gpu(5)], [gpu(3)])
        rga = next(r for r in results if 'RGA' in r['key'])
        self.assertEqual(rga['metrics']['amdISA'], {'before':10, 'after':6, 'delta':-4})
        self.assertEqual(rga['metrics']['amdVGPR']['delta'], -2)
        self.assertEqual(rga['metrics']['amdSGPRSpills']['delta'], 0)

    def test_gles_source_label_is_preserved(self):
        results = pair([row(4, backend='GLES3', ops=dict(moduleOps=4, functionOps=2,
                                                        imageOps87to99=0,
                                                        source='GLSL ES 300 → glslang 310es -G SPIR-V'))],
                       [row(6, backend='GLES3', ops=dict(moduleOps=6, functionOps=3,
                                                        imageOps87to99=0,
                                                        source='GLSL ES 300 → glslang 310es -G SPIR-V'))])
        self.assertIn('GLSL ES 300', results[0]['key'])

    def test_failed_entry_is_one_unavailable_record(self):
        before = row(4, entry='main')
        after = row(status='error', entry='', error='compiler failed')
        results = pair([before], [after])
        self.assertEqual(len(results), 1)
        self.assertEqual(results[0]['status'], 'unavailable')

    def test_history_prefers_unique_shader_name_before_basename(self):
        baseline = dict(editorVersion='2022', sources=[
            source('old/A.shader', row(5), name='Group/A'),
            source('old/B.shader', row(10), name='Group/B')])
        current = dict(editorVersion='2022', sources=[
            source('new/A.shader', row(11), name='Group/B'),
            source('new/B.shader', row(6), name='Group/A')])
        results = compare(current, baseline)
        matched = [r for r in results if r['status'] == 'matched']
        self.assertEqual(sorted(r['metrics']['moduleOps']['delta'] for r in matched), [1, 1])

    def test_missing_data_is_not_zero_and_failures_are_explicit(self):
        results = pair([row()], [row(status='error')])
        self.assertEqual(results[0]['status'], 'unavailable')
        self.assertFalse(results[0]['metrics'])
        results = pair([mali('Mali-G78', 2)], [row(mali=dict(status='error'), core='Mali-G78')])
        self.assertTrue(all(r['status']=='unavailable' for r in results if 'Mali' in r['key']))
        results = pair([row()], [row(ops=dict(moduleOps=None, functionOps=float('nan')))])
        self.assertEqual(results[0]['status'], 'unavailable')
        json.dumps(results, allow_nan=False)

    def test_history_batch_unique_basename_and_shader_name(self):
        baseline = dict(editorVersion='2022', sources=[source('old/A.shader', row(8), name='A'),
            source('old/B.shader', row(4), name='B'),source('old/C.shader', row(2), name='C')])
        current = dict(editorVersion='2022', sources=[source(r'new\Other.shader', row(2), name='B'),
            source('new/a.shader', row(10), name='Renamed'),source('new/D.shader', row(3), name='D')])
        results = compare(current, baseline)
        self.assertEqual([r['status'] for r in results], ['matched', 'matched', 'removed', 'added'])
        self.assertEqual([r['metrics']['moduleOps']['delta'] for r in results[:2]], [2, -2])
        current['editorVersion']='2023'
        self.assertTrue(all(not r['metrics'] for r in compare(current, baseline)))

    def test_ambiguous_pairs_are_not_guessed(self):
        results = compare(dict(sources=[source('c/x.shader', row())]),
                          dict(sources=[source('a/x.shader', row()),source('b/x.shader', row())]))
        self.assertTrue(all(r['status']=='incompatible' for r in results))
        self.assertEqual(pair([row(),row(7)], [row()])[0]['status'], 'incompatible')
        self.assertEqual(compare(dict(sources=[])), [])


if __name__ == '__main__':
    unittest.main()
