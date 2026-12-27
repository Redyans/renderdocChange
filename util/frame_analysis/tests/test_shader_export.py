"""Privacy, data coverage and operation dispatch for source-free Shader reports."""
import json
import math
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import shader_export
import shader_profile


def stage(entry, file, count, *, role='project', optimization='-Od', stage_name='frag'):
    categories = {'aluFloat': count // 2, 'memorySample': count - count // 2}
    ops = dict(moduleOps=count + 12, functionOps=count, imageOps87to99=3,
               instructionCategories=categories,
               instructionLines=[dict(file=file, line=8, count=5, categories={'other': 5}),
                                 dict(file=file, line=12, count=count-7,
                                      categories=categories),
                                 dict(file=file, line=13, count=2,
                                      categories={'controlFlow': 2})],
               instructionFunctions=[dict(name=entry, file=file, line=8, count=count,
                                          categories=categories)])
    return dict(ops=ops, stage=stage_name, entry=entry, passName='UniversalForward', passIndex=0,
                lod=300, platform='GLES3', keywords='_RIM_ON', compiler='dxc.exe',
                optimization=optimization, sha256='abc123', spans=[
                    dict(name=entry, file=file, line=8, count=count,
                         wrapper=dict(count=5, categories={'other': 5}))])


class ShaderExportTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)
        self.capture = stage('frag', r'D:\builder\capture.frag', 20, role='capture')
        self.capture.update(captureEID=918, captureShader='SampleGame/Chara/Cloth',
                            capturePass='UniversalForward', captureKeywords='_RIM_ON',
                            capturePlatform='GLES3', maliCore='Mali-G78', amdAsic='gfx1100',
                            # Neither logs, source, disk paths nor extra keys may pass through.
                            token='hidden-secret', log=r'C:\private\debug.log',
                            sources=[dict(file='C:/private/source.hlsl', text='NEVER INCLUDE SOURCE')])
        self.capture['rga'] = dict(status='ok', core='gfx1100', api='Vulkan', stage='frag',
                                   instructions=184, isaLines=220, command=r'C:\secret\rga.exe',
                                   statistics=r'C:\private\secret.csv')
        perf = dict(
            total_cycles=dict(byPipeline=dict(arith_total=55.5, texture=29.25),
                              bound_pipelines=['texture']),
            longest_path_cycles=dict(byPipeline={'load_store': 21}, bound_pipelines=['load_store']),
            shortest_path_cycles=dict(byPipeline={'load_store': 2}, bound_pipelines=['load_store']))
        variant = dict(name='Main', properties=dict(work_registers_used=24,
                       stack_spill_bytes=0, privateKey='no'), pipelines=perf)
        self.capture['mali'] = dict(status='ok', data=dict(shaders=[dict(
            core='Mali-G78', architecture='Valhall', stage='Fragment', variants=[variant])]))
        self.project = stage('frag', r'D:\project\Assets\Cloth.hlsl', 100, optimization='-O3')
        self.project['peer'] = stage('vert', r'D:\project\Assets\Cloth.hlsl', 50, optimization='-O3',
                                     stage_name='vert')
        self.selection = dict(file=r'D:\project\Assets\Cloth.hlsl', first=12, last=13)

    def export(self, **kwargs):
        job = dict(operation='shaderExport', capture=self.capture, project=self.project,
                   shaderName='Hero_Cloth_V2', selection=self.selection,
                   suggestion='First LOD candidate, verify runtime variant.', language='zh')
        job.update(kwargs)
        result = shader_export.export(job, self.folder)
        data = json.loads((self.folder/'results.json').read_text(encoding='utf8'))
        return result, data

    def test_writes_three_reports_with_stage_categories_wrappers_cycles_and_selection(self):
        result, data = self.export()
        self.assertEqual(result, {'ok': True})
        self.assertEqual({p.name for p in self.folder.iterdir()},
                         {'report.md', 'results.json', 'prompt.txt'})
        self.assertEqual([x['stage'] for x in data['stages']], ['frag', 'frag', 'vert'])
        captured, project, peer = data['stages']
        self.assertEqual(captured['captureEID'], 918)
        self.assertEqual(captured['captureShader'], 'SampleGame/Chara/Cloth')
        self.assertEqual(captured['mali']['variants'][0]['properties']['work_registers_used'], 24)
        self.assertEqual(captured['mali']['variants'][0]['pipelines']['total_cycles']['texture'], 29.25)
        self.assertEqual(captured['rga']['instructions'], 184)
        self.assertEqual(project['wrappers'][0]['count'], 5)
        self.assertEqual(project['mappingCoveragePercent'], 100)
        self.assertEqual(peer['optimization'], '-O3')
        self.assertEqual(project['optimization'], '-O3')
        self.assertEqual(data['selection']['mappedLines'][0]['line'], 12)
        self.assertEqual(project['sourceFunctions'][0]['wrapperCount'], 5)
        self.assertEqual(project['sourceFunctions'][0]['declarationCount'], 5)
        self.assertEqual(project['sourceFunctions'][0]['bodyCount'], 95)
        self.assertEqual(project['sourceFunctions'][0]['wrapperCount'], 5)
        report = (self.folder/'report.md').read_text(encoding='utf8')
        self.assertIn('Mali Offline Compiler', report)
        self.assertIn('纹理采样', report)
        self.assertIn('静态指令', report)
        self.assertIn('总路径周期估算', report)
        self.assertIn('捕获事件 EID 918', report)
        self.assertIn('声明行指令子集', report)
        self.assertIn('Draw/Dispatch GPU', report)

    def test_paths_logs_and_source_are_not_exported(self):
        _, data = self.export()
        output = ''.join((self.folder/n).read_text(encoding='utf8')
                         for n in ('report.md', 'results.json', 'prompt.txt'))
        for forbidden in ('C:\\private', 'D:\\builder', 'D:\\project', 'debug.log', 'rga.exe',
                          'secret.csv', 'NEVER INCLUDE SOURCE', 'hidden-secret', 'privateKey'):
            self.assertNotIn(forbidden, output)
        self.assertEqual(data['stages'][0]['lines'][0]['file'], 'capture.frag')
        self.assertEqual(data['stages'][1]['functions'][0]['file'], 'Cloth.hlsl')

    def test_capture_only_project_only_and_empty_data(self):
        for capture, project in ((self.capture, {}), ({}, self.project), ({}, {})):
            _, data = self.export(capture=capture, project=project)
            self.assertLessEqual(len(data['stages']), 3)
            self.assertEqual(len(data['stages']), int(bool(capture)) +
                             int(bool(project)) * (1 + int(bool(project.get('peer')))))

    def test_prompt_limit_and_english_mode(self):
        self.project['ops']['instructionFunctions'] = [
            dict(name='entry' + str(i), file=r'D:\project\very-long-file-name.hlsl',
                 line=i, count=100, categories={'aluFloat': 100})
            for i in range(10000)]
        _, data = self.export(language='en')
        prompt = (self.folder/'prompt.txt').read_text(encoding='utf8')
        report = (self.folder/'report.md').read_text(encoding='utf8')
        self.assertLessEqual(len(prompt), 12000)
        self.assertIn('Analyze the Shader evidence', prompt)
        self.assertIn('Float ALU', report)
        self.assertIn('Scope and limitations', report)
        self.assertEqual(len(data['stages'][1]['functions']), 10000)

    def test_numeric_and_text_fields_are_sanitized(self):
        bad = stage('entry', '/home/user/private.hlsl', 10)
        bad['ops']['functionOps'] = 0
        bad['ops']['instructionLines'].append(dict(file='../../secret.hlsl', line=4,
                                                    count=math.inf, categories={'wait': 99}))
        bad['entry'] = 'C:\\private\\entry'
        bad['sha256'] = 'bad\n'
        _, data = self.export(capture={}, project=bad, shaderName='../Secret')
        result = data['stages'][0]
        self.assertEqual(result['moduleSha256'], 'bad')
        self.assertEqual(result['entry'], '')
        self.assertEqual(result['mappingCoveragePercent'], None)
        self.assertNotIn('wait', [x['key'] for x in result['categories']])
        self.assertNotIn('secret', (self.folder/'report.md').read_text(encoding='utf8').lower())
        self.assertEqual(data['shaderName'], 'Shader')

    def test_both_capture_and_project_pairs_and_draw_export(self):
        self.capture['peer'] = stage('VS_main', 'input.vert', 22, stage_name='vert')
        self.capture['peer'].update(captureEID=918, captureStage='vert')
        draw = dict(eid=918, frameNumber=2280, api='GLES3', replayTarget='remote',
                    name='glDrawElements(69276)', markers=['Main Camera', 'Fringe', 'RenderLoop.Draw'],
                    gpuMs=2.092, frameGpuMs=31.554, gpuPercent=6.630, topology='TriangleList',
                    indexed=True, indexCount=69276, instanceCount=1, vertexCount=69276,
                    triangleCount=23092, drawCalls=1, rawLog='PRIVATE_LOG')
        _, data = self.export(draw=draw)
        self.assertEqual([x['stage'] for x in data['stages']], ['frag', 'vert', 'frag', 'vert'])
        self.assertEqual(data['stages'][1]['captureEID'], 918)
        self.assertEqual(len(data['selection']['stageTotals']), 2)
        self.assertEqual(data['draw']['indexed'], True)
        self.assertNotIn('rawLog', data['draw'])
        for artifact in ('report.md', 'prompt.txt'):
            rendered = (self.folder/artifact).read_text(encoding='utf8')
            for expected in ('Main Camera', 'Fringe', 'RenderLoop.Draw', 'glDrawElements(69276)',
                             '2.092 ms', '31.554 ms', '6.630%', '23092', '2280', 'EID 918',
                             'VS · VS_main', 'FS · frag', 'VS · vert', '184'):
                self.assertIn(expected, rendered)
            self.assertEqual(rendered.count('2.092 ms'), 1)
            self.assertNotIn('PRIVATE_LOG', rendered)

    def test_mali_breakdown_bifrost_and_missing_cycles(self):
        variant = self.capture['mali']['data']['shaders'][0]['variants'][0]
        variant.update(properties=dict(thread_occupancy=50, fp16_arithmetic=18, stack_spill_bytes=136,
                                       work_registers_used=64, uniform_registers_used=32),
                       pipelines=dict(total_cycles=dict(
                           byPipeline=dict(arith_total=48.5, load_store=153, texture=4.5, varying=2.75,
                                           arith_fma=10.25, arith_cvt=8.5, arith_sfu=15),
                           boundPipelines=['load_store']),
                           shortest_path_cycles=dict(byPipeline={'arithmetic': 0.125},
                                                     boundPipelines=['arithmetic']),
                           longest_path_cycles=dict(byPipeline={'load_store': None},
                                                    boundPipelines=[None])))
        _, data = self.export()
        pipes = data['stages'][0]['mali']['variants'][0]['pipelines']
        self.assertEqual(pipes['shortest_path_cycles_bound'], ['arith_total'])
        self.assertEqual(pipes['shortest_path_cycles']['arith_total'], 0.125)
        self.assertFalse(pipes['longest_path_cycles'])
        for artifact in ('report.md', 'prompt.txt'):
            rendered = (self.folder/artifact).read_text(encoding='utf8')
            for expected in ('Mali-G78', '136', '64', '50', '18', '153', '48.5', '2.75', 'LS',
                             'FMA', 'CVT', 'SFU', '0.125', '10.25', '8.5'):
                self.assertIn(expected, rendered)
        self.assertIn('最长路径周期估算 | — | —', (self.folder/'report.md').read_text(encoding='utf8'))

    def test_stale_eid_or_duplicate_stage_is_not_exported_and_missing_time_is_unknown(self):
        for eid, stage_name in ((919, 'vert'), (918, 'frag')):
            peer = stage('STALE_SHADER', 'stale.vert', 22, stage_name=stage_name)
            self.capture.update(peer=dict(peer, captureEID=eid), peerError='SENSITIVE_DIAGNOSTIC')
            _, data = self.export(project={}, draw=dict(eid=919, gpuMs=1))
            self.assertEqual(len(data['stages']), 1)
            self.assertTrue(data['stages'][0]['peerUnavailable'])
            self.assertIsNone(data['draw'])
            for item in self.folder.iterdir():
                self.assertNotIn('STALE_SHADER', item.read_text(encoding='utf8'))
                self.assertNotIn('SENSITIVE_DIAGNOSTIC', item.read_text(encoding='utf8'))
        _, data = self.export(draw=dict(eid=918, gpuPercent=math.inf, frameGpuMs=-1))
        self.assertIsNone(data['draw']['gpuMs'])
        self.assertIsNone(data['draw']['frameGpuMs'])
        self.assertIsNone(data['draw']['gpuPercent'])
        self.assertIn('GPU — ·', (self.folder/'report.md').read_text(encoding='utf8'))
        _, data = self.export(draw=dict(eid=918, gpuMs=0, gpuPercent=0))
        self.assertEqual(data['draw']['gpuMs'], 0)
        self.assertEqual(data['draw']['gpuPercent'], 0)

    def test_exact_filename_matching_and_ambiguous_basename(self):
        primary = self.project
        primary['ops']['instructionLines'].append(
            dict(file='D:/project/Packages/Cloth.hlsl', line=8, count=35))
        selected = dict(file='d:/PROJECT/Assets/Cloth.hlsl', first=8, last=8)
        _, data = self.export(selection=selected)
        self.assertEqual([g['count'] for g in data['selection']['stageTotals']], [5, 5])
        self.assertEqual(data['stages'][1]['sourceFunctions'][0]['declarationCount'], 5)
        self.assertEqual(len({x['file'] for x in data['stages'][1]['lines']}), 2)
        _, data = self.export(selection=dict(selected, file='Cloth.hlsl'))
        self.assertIsNone(data['selection'])

    def test_capped_prompt_preserves_all_stage_summaries_and_escaped_markdown(self):
        self.capture.update(peer=dict(stage('VS_main', 'input.vert', 22, stage_name='vert'),
                                      captureEID=918))
        for item in (self.capture, self.capture['peer'], self.project, self.project['peer']):
            item['ops']['instructionFunctions'] = [
                dict(name='n' * 120, file='f' * 120, count=500) for _ in range(50)]
        _, data = self.export(shaderName='[x](file:///invalid)', language='en',
                              draw=dict(eid=918, markers=['[img](file:///x)', '<img src=x>', 'y|z']))
        self.assertEqual(len(data['stages']), 4)
        prompt = (self.folder/'prompt.txt').read_text(encoding='utf8')
        self.assertLessEqual(len(prompt), 12000)
        for expected in ('Capture · FS', 'Capture · VS', 'Unity rebuild · FS', 'Unity rebuild · VS'):
            self.assertIn(expected, prompt)
        report = (self.folder/'report.md').read_text(encoding='utf8')
        for bad in ('[img](', '<img', '[x](', 'y|z'):
            self.assertNotIn(bad, report)

    def test_shader_export_worker_dispatch(self):
        request = self.folder/'request.json'
        request.write_text(json.dumps(dict(operation='shaderExport', capture={}, project={},
                                           language='zh')), encoding='utf8')
        with mock.patch.object(sys, 'argv', ['BreadFrames.exe', '--shader-profile', str(request)]):
            import frames
            with mock.patch.object(frames, 'HERE', self.folder):
                code = frames.main()
        self.assertEqual(code, 0)
        self.assertTrue((self.folder/'report.md').is_file())
        self.assertEqual(json.loads((self.folder/'result.json').read_text(encoding='utf8')), {'ok': True})

    def test_static_diagnostics_in_full_export_and_prompt_with_short_pressure_hotspot(self):
        stats = dict(pressurePeak=39, risk=3, memoryBreakdown=dict(
                     resourceLoad=2, resourceStore=0, temporaryLoad=1, temporaryStore=1,
                     otherLoad=0, otherStore=0, debug='PRIVATE_LOG'))
        self.project['ops'].update(stats)
        self.project['spans'][0].update(stats, signature='abcdef0123456789')
        lines = self.project['ops']['instructionLines']
        lines[1].update(stats)
        lines.extend(dict(file=lines[0]['file'], line=i, count=99) for i in range(80, 140))
        _, data = self.export()
        project = data['stages'][1]
        for row in (project, project['sourceFunctions'][0], data['selection']['mappedLines'][0]):
            self.assertEqual(row['pressurePeak'], 39)
            self.assertEqual(row['risk'], 3)
            self.assertEqual(row['memoryBreakdown']['temporaryStore'], 1)
            self.assertNotIn('debug', row['memoryBreakdown'])
        self.assertEqual(project['sourceFunctions'][0]['signature'], 'abcdef0123456789')
        self.assertIsNone(data['stages'][0]['pressurePeak'])
        self.assertEqual(data['stages'][0]['risk'], 0)
        self.assertIsNone(data['stages'][0]['lines'][0]['memoryBreakdown']['temporaryStore'])
        prompt = (self.folder/'prompt.txt').read_text(encoding='utf8')
        self.assertIn('hotspot Cloth.hlsl:12', prompt)
        self.assertIn('peakSSA=39 risk=High', prompt)
        self.assertIn('resourceR/W=2/0 tempR/W=1/1', prompt)
        self.assertIn('物理寄存器', prompt)
        self.assertIn('资源读取最多的函数 · frag · Cloth.hlsl:8 = 2', prompt)
        self.assertIn('临时读写最多的行 · Cloth.hlsl:12 = 2', prompt)
        self.assertIn('SSA 峰值最高的行 · Cloth.hlsl:12 = 39', prompt)
        self.assertIn('2/0 | 1/1 | 0/0 | 39 | 高', (self.folder/'report.md').read_text(encoding='utf8'))

    def comparison_job(self):
        def version(name, shift):
            def function(line, signature, count):
                return dict(name='Shade', file='Packages/com.game/Lighting.hlsl', line=line+shift,
                            last=line+shift+5, signature=signature, count=count,
                            pressurePeak=32-shift, risk=2 if shift else 3,
                            categories={'memorySample': 5-shift, 'aluFloat': count-5+shift},
                            memoryBreakdown={'resourceLoad': 4-shift, 'temporaryStore': 0},
                            source='NEVER INCLUDE SOURCE')
            functions = [function(10, 'a'*16, 20-shift), function(25, 'b'*16, 13+shift)]
            if shift:
                functions.reverse()
            stages = [dict(stage='frag', entry='Pixel', hotspots=functions,
                           hotspotLines=[dict(x, line=x['line']+1) for x in functions],
                           ops=dict(functionOps=37-shift, pressurePeak=32-shift, risk=2 if shift else 3,
                                    instructionCategories={'memorySample': 10-2*shift},
                                    memoryBreakdown={'resourceLoad': 8-2*shift}),
                           mali=self.capture['mali']),
                      dict(stage='vert', entry='Vertex', hotspots=[], hotspotLines=[],
                           ops=dict(functionOps=100))]
            return dict(contextId='same', shaderName='Game/Test', passName='Forward', lod=300,
                        projectName=name, projectRoot='D:/private/' + name, dependencyMode='project',
                        compiler='dxc.exe', optimization='-O3', includes=['/home/admin/Assets/Demo.hlsl'],
                        stages=stages[::-1] if shift else stages)
        return dict(operation='hotspotExport', before=version('原工程', 0), after=version('新工程', 3))

    def test_hotspot_export_worker_dispatch_and_overload_pairing(self):
        job = self.comparison_job()
        request = self.folder/'request.json'
        request.write_text(json.dumps(job), encoding='utf8')
        with mock.patch.object(sys, 'argv', ['BreadFrames.exe', '--shader-profile', str(request)]):
            import frames
            with mock.patch.object(frames, 'HERE', self.folder):
                self.assertEqual(frames.main(), 0)
        self.assertEqual(json.loads((self.folder/'result.json').read_text(encoding='utf8')), {'ok': True})
        report = (self.folder/'report.md').read_text(encoding='utf8')
        payload = (self.folder/'report.json').read_text(encoding='utf8')
        data = json.loads(payload)
        self.assertEqual([x['stage'] for x in data['stages']], ['vert', 'frag'])
        frag = data['stages'][1]
        self.assertEqual(frag['delta']['count'], -3)
        self.assertEqual(frag['delta']['memoryBreakdown']['resourceLoad'], -6)
        self.assertIsNone(frag['delta']['memoryBreakdown']['resourceStore'])
        self.assertEqual(frag['before']['hotspotLines'][0]['line'], 11)
        self.assertEqual(frag['after']['hotspotLines'][0]['line'], 14)
        self.assertEqual(frag['delta']['pressurePeak'], -3)
        self.assertEqual(frag['before']['mali']['variants'][0]['properties']['work_registers_used'], 24)
        self.assertEqual(len(frag['hotspots']), 2)
        for row in frag['hotspots']:
            self.assertEqual(row['status'], 'matched')
            self.assertEqual(row['before']['signature'], row['after']['signature'])
            self.assertEqual(row['after']['line']-row['before']['line'], 3)
            self.assertEqual(row['delta']['count'], -3 if row['before']['line'] == 10 else 3)
            self.assertEqual(row['delta']['categories']['memorySample'], -3)
        for value in ('原工程', '新工程', 'Shade', '10 → 13', 'SSA 峰值最高的行', '资源读取最多的函数',
                      'VS', 'FS', '-O3', 'Mali-G78'):
            self.assertIn(value, report)
        for forbidden in ('NEVER INCLUDE SOURCE', 'D:/private/', '/home/admin/', 'Demo.hlsl'):
            self.assertNotIn(forbidden, payload + report)

    def test_ambiguous_or_one_sided_functions_have_no_delta(self):
        job = self.comparison_job()
        a, b = job['before']['stages'][0], job['after']['stages'][1]
        a['hotspots'].append(dict(a['hotspots'][0], line=120))
        b['hotspots'][0]['file'] = 'Assets/com.game/Lighting.hlsl'
        a['hotspotLines'].extend(dict(a['hotspotLines'][0], file=path) for path in
                                 ('../../private.hlsl', 'C:/private.hlsl', '/home/private.hlsl'))
        b['hotspots'][0]['signature'] = 'float Shade(float x)'
        shader_export.export_hotspots(dict(job, language='en'), self.folder)
        report = (self.folder/'report.md').read_text(encoding='utf8')
        payload = (self.folder/'report.json').read_text(encoding='utf8')
        rows = json.loads(payload)['stages'][1]['hotspots']
        self.assertEqual(sorted(x['status'] for x in rows), ['afterOnly']+['ambiguous']*3+['beforeOnly'])
        self.assertTrue(all(x['delta'] is None for x in rows))
        self.assertIn('No mapped functions', report)
        self.assertIn('Ambiguous', report)
        self.assertNotIn('private.hlsl', payload + report)
        self.assertNotIn('float Shade', payload + report)

    def test_hotspot_export_rejects_stale_compilations_or_incomplete_stage_data(self):
        for change in ('context', 'stage', 'entry', 'duplicate'):
            job = self.comparison_job()
            side = job['after']
            if change == 'context':
                side['contextId'] = 'changed'
            elif change == 'stage':
                side['stages'].pop()
            elif change == 'duplicate':
                side['stages'].append(side['stages'][0])
            else:
                side['stages'][0]['entry'] = 'Different'
            with self.assertRaises(ValueError):
                shader_export.export_hotspots(job, self.folder)
            self.assertFalse((self.folder/'report.md').exists())


if __name__ == '__main__':
    unittest.main()
