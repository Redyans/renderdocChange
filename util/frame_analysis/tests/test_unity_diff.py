"""Unity source comparisons use the existing compiler pipeline and never edit project assets."""
import json
import shutil
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import shader_profile
import unity_diff


class UnityDiffTests(unittest.TestCase):
    def setUp(self):
        area = tempfile.TemporaryDirectory()
        self.addCleanup(area.cleanup)
        tmp = Path(area.name).resolve()
        self.root = tmp/'frame_analysis'
        self.project = tmp/'项目 1'
        self.output = tmp/'revision'
        self.output.mkdir()
        self.request = tmp/'request.json'
        self.shader = self.project/'Assets/Cloth.shader'
        self.shader.parent.mkdir(parents=True)
        self.shader.write_text('''Shader "Game/Cloth" {
SubShader { LOD 300
Pass { Name "Forward"
HLSLPROGRAM
#pragma vertex Vertex
#pragma fragment Pixel
#include_with_pragmas "Lighting/Helper.hlsl"
float4 Pixel() : SV_Target { return Lighting(); }
ENDHLSL
} } }
''', encoding='utf8')
        self.helper = self.shader.parent/'Lighting/Helper.hlsl'
        self.helper.parent.mkdir()
        self.helper.write_text('#pragma target 3.5\n#include "Material.cginc"\n', encoding='utf8')
        self.material = self.helper.parent/'Material.cginc'
        self.material.write_text('float Lighting() { return 1; }\n', encoding='utf8')
        self.compiler = self.root/'rga_tool/utils/dx12/dxc/dxc.exe'
        self.compiler.parent.mkdir(parents=True)
        self.compiler.touch()
        self.job = dict(operation='unityBaseline', source=str(self.shader), project=str(self.project),
                        stage='frag', entry='Pixel', dualStage=True, passIndex=0, platform='GLES3',
                        keywords='LIGHTS', maliCore='Mali-G78')
        self.compiled = []
        self.fail = None
        self.mali = mock.Mock(return_value=dict(status='ok', data={'shaders': []}))

    def compile(self, cmd, cwd, **kwargs):
        name = cmd[cmd.index('-Fo') + 1]
        if self.fail == name:
            return mock.Mock(returncode=1, stdout=b'Failed')
        text = '\n'.join(path.read_text(encoding='utf-8-sig')
                         for path in Path(cwd).glob('*.hlsl'))
        self.compiled.append(text)
        # A small SPIR-V instruction stream to exercise the real category counters.
        ops = [61, 62, 129, 253]
        if name == 'module.spv' and 'return 0;' not in text:
            ops.insert(0, 87)
        body = b''.join(struct.pack('<HH', op, 1) for op in ops)
        filename = b'Source.hlsl\0'
        blob = (b'\x03\x02#\x07' + bytes(16) + struct.pack('<HHI', 7, 5, 3) + filename
                + struct.pack('<HHIIII', 54, 5, 1, 2, 0, 4)
                + struct.pack('<HHIII', 8, 4, 3, 8, 1) + body + struct.pack('<HH', 56, 1))
        (Path(cwd)/name).write_bytes(blob)
        return mock.Mock(returncode=0, stdout=b'')

    def run_job(self, **changes):
        self.request.write_text(json.dumps(dict(self.job, **changes)), encoding='utf8')
        with mock.patch.object(unity_diff.unity_source.subprocess, 'run', side_effect=self.compile), \
             mock.patch.object(unity_diff.mali, 'analyze', self.mali):
            return shader_profile.profile(self.request, self.root)

    def baseline(self):
        base = self.run_job()
        self.job.update(operation='unityRevision', baselineContextId=base['contextId'],
                        replacement=str(self.shader))
        return base

    def other_project(self):
        version = self.project/'ProjectSettings/ProjectVersion.txt'
        version.parent.mkdir()
        version.write_text('m_EditorVersion: 2022.3.62f3\n', encoding='utf8')
        other = self.output/'ProjectACGMain2/ProjectACG/Client'
        shutil.copytree(self.project, other)
        return other

    def test_baseline_and_revision_use_identical_context_and_compact_counters(self):
        base = self.baseline()
        self.assertEqual(self.run_job(), base)
        self.assertEqual(base['schema'], 'bread-unity-diff/v1')
        self.assertEqual(base['dependencyMode'], 'project')
        self.assertEqual(base['projectName'], self.project.name)
        self.assertEqual(base['optimization'], '-O3')
        self.assertEqual((base['shaderName'], base['passName'], base['lod']),
                         ('Game/Cloth', 'Forward', 300))
        self.assertEqual(base['includes'], sorted([self.helper.as_posix(), self.material.as_posix()]))
        self.assertEqual([s['stage'] for s in base['stages']], ['frag', 'vert'])
        self.assertEqual([c[0][2:5] for c in self.mali.call_args_list[:2]],
                         [('Vulkan', 'Mali-G78', 'Pixel'), ('Vulkan', 'Mali-G78', 'Vertex')])
        self.assertNotIn('instructionLines', json.dumps(base))
        self.assertNotIn('float4', json.dumps(base))
        frag = base['stages'][0]
        fn = frag['hotspots'][0]
        self.assertEqual((fn['file'], fn['name'], fn['line'], fn['last'], fn['count']),
                         ('Assets/Cloth.shader', 'Pixel', 8, 8, 5))
        self.assertRegex(fn['signature'], '^[0-9a-f]{16}$')
        line = frag['hotspotLines'][0]
        for field in ('file', 'line', 'count', 'categories', 'memoryBreakdown', 'risk', 'pressurePeak'):
            self.assertEqual(line[field], fn[field])
        for field in ('memoryBreakdown', 'risk', 'pressurePeak'):
            self.assertEqual(line[field], frag['ops'][field])
        original = self.shader.read_text(encoding='utf8')
        copy = self.output/'修改 副本.shader'
        copy.write_text(original.replace('return Lighting();', 'return 0;'), encoding='utf8')
        rev = self.run_job(replacement=str(copy))
        self.assertEqual(rev['dependencyMode'], 'overlay')
        self.assertEqual(rev['contextId'], base['contextId'])
        self.assertEqual(rev['stages'][1], base['stages'][1])
        a = base['stages'][0]['ops']
        b = rev['stages'][0]['ops']
        self.assertEqual((a['functionOps'], b['functionOps']), (5, 4))
        self.assertEqual(a['instructionCategories']['memorySample'], 1)
        self.assertEqual(b['instructionCategories']['memorySample'], 0)
        for stage in base['stages'] + rev['stages']:
            self.assertEqual(stage['ops']['memoryBreakdown'], dict(temporaryLoad=0,
                             temporaryStore=0, resourceLoad=0, resourceStore=0,
                             otherLoad=1, otherStore=1))
        self.assertEqual(self.shader.read_text(encoding='utf8'), original)

    def test_project_revision_switches_all_nested_includes_and_package_cache(self):
        self.helper.write_text(self.helper.read_text(encoding='utf8') +
                               '#include "Packages/com.game.render/Pipeline.hlsl"\n', encoding='utf8')
        other = self.other_project()
        for project, value in ((self.project, 1), (other, 0)):
            package = 'com.game.render'
            packages = project/'Packages'
            packages.mkdir()
            version = str(value) + '.1.0'
            lock = {'dependencies': {package: {'version': version}}}
            (packages/'packages-lock.json').write_text(json.dumps(lock), encoding='utf8')
            for key, ver in [('stale', '2.1.0'), ('abc123', version)]:
                cached = project/'Library/PackageCache'/(package+'@'+key)
                cached.mkdir(parents=True)
                (cached/'package.json').write_text(json.dumps({'name': package, 'version': ver}),
                                                  encoding='utf8')
                text = '#error stale cache' if key == 'stale' else 'float Package%d;' % value
                (cached/'Pipeline.hlsl').write_text(text, encoding='utf8')
        changed = other/'Assets/Lighting/Material.cginc'
        changed.write_text('float Lighting() { return 0; }', encoding='utf8')
        base = self.baseline()
        self.assertIn('float Package1;', self.compiled[-1])
        for item in ('Assets/Cloth.shader', 'Assets/Lighting/Helper.hlsl',
                     'Assets/Lighting/Material.cginc', 'Library/PackageCache/com.game.render@abc123/Pipeline.hlsl'):
            after = self.run_job(replacement=str(other/item))
            self.assertEqual(after['contextId'], base['contextId'])
            self.assertEqual(after['dependencyMode'], 'project')
            self.assertEqual(after['projectRoot'], other.as_posix())
            self.assertEqual(after['projectName'], 'ProjectACGMain2')
            self.assertTrue(all(other in Path(p).parents for p in after['includes']))
            self.assertIn('float Package0;', self.compiled[-1])
            self.assertNotIn('float Package1;', self.compiled[-1])
            self.assertNotIn('#error', self.compiled[-1])
            self.assertEqual(after['stages'][0]['ops']['functionOps'], 4)
        standalone = self.run_job(operation='unityBaseline', source=str(other/'Assets/Cloth.shader'),
                                  project=str(other))
        self.assertEqual(standalone, after)
        old_source = dict(source=str(self.helper), host=str(self.shader))
        base = self.run_job(operation='unityBaseline', **old_source)
        result = self.run_job(replacement=str(changed), baselineContextId=base['contextId'], **old_source)
        self.assertIn(changed.as_posix(), result['includes'])

    def test_other_project_compute_uses_own_host_and_local_package(self):
        compute = self.shader.with_suffix('.compute')
        compute.write_text('#pragma kernel Main\n#include "Packages/com.game.fx/Tone.hlsl"\n',
                           encoding='utf8')
        self.job.update(source=str(compute), stage='comp', entry='Main', dualStage=False)
        other = self.other_project()
        for project, value in ((self.project, 1), (other, 0)):
            directory = project/'Packages'/('com.game.fx@%d' % value)
            directory.mkdir(parents=True)
            manifest = {'dependencies': {'com.game.fx': 'file:'+directory.name}}
            (directory.parent/'manifest.json').write_text(json.dumps(manifest), encoding='utf8')
            (directory/'package.json').write_text('{"name":"com.game.fx"}', encoding='utf8')
            (directory/'Tone.hlsl').write_text('float Tint%d;' % value, encoding='utf8')
        base = self.baseline()
        self.assertIn('float Tint1;', self.compiled[-1])
        for path in (other/'Assets/Cloth.compute', other/'Packages/com.game.fx@0/Tone.hlsl'):
            revision = self.run_job(replacement=str(path))
            self.assertEqual(revision['contextId'], base['contextId'])
            self.assertIn('float Tint0;', self.compiled[-1])
            self.assertNotIn('float Tint1;', self.compiled[-1])

    def test_other_project_rejects_wrong_include_missing_host_and_changed_context(self):
        other = self.other_project()
        self.baseline()
        wrong = other/'Assets/Material.cginc'
        wrong.write_text('float Wrong;', encoding='utf8')
        selected = other/'Assets/Lighting/Material.cginc'
        with self.assertRaisesRegex(ValueError, 'project-relative'):
            self.run_job(replacement=str(wrong))
        with self.assertRaisesRegex(ValueError, 'project-relative'):
            self.run_job(replacement=str(selected), originalInclude=str(self.helper))
        host = other/'Assets/Cloth.shader'
        text = host.read_text(encoding='utf8')
        host.write_text(text.replace('Forward', 'Outline'), encoding='utf8')
        with self.assertRaisesRegex(ValueError, 'changed'):
            self.run_job(replacement=str(host))
        host.write_text(text.replace('#include_with_pragmas', '//'), encoding='utf8')
        with self.assertRaisesRegex(ValueError, 'does not include'):
            self.run_job(replacement=str(selected))
        host.unlink()
        with self.assertRaisesRegex(ValueError, 'Missing source'):
            self.run_job(replacement=str(selected))

    def test_overlay_uses_original_include_roots_and_does_not_change_dependencies(self):
        self.baseline()
        copy = self.output/'Helper.hlsl'
        copy.write_text('#pragma target 3.5\n#include "Material.cginc"\nfloat Changed;\n',
                        encoding='utf8')
        (self.output/'Material.cginc').write_text('#error wrong tree', encoding='utf8')
        self.run_job(replacement=str(copy))
        self.assertIn('float Changed;', self.compiled[-1])
        self.assertIn('float Lighting()', self.compiled[-1])
        self.assertNotIn('wrong tree', self.compiled[-1])
        edited = self.output/'Renamed.cginc'
        edited.write_text('float Lighting() { return 0; }\n', encoding='utf8')
        revision = self.run_job(replacement=str(edited), originalInclude=str(self.material))
        self.assertEqual(revision['stages'][0]['ops']['functionOps'], 4)
        self.assertIn('return 1;', self.material.read_text(encoding='utf8'))
        with self.assertRaisesRegex(ValueError, 'does not include'):
            self.run_job(replacement=str(edited), originalInclude=str(self.output/'Material.cginc'))

    def test_changes_to_identity_or_settings_are_rejected_including_hidden_entry_changes(self):
        self.baseline()
        for change in (dict(stage='vert'), dict(keywords='OTHER'), dict(optimized=False),
                       dict(dualStage=False), dict(platform='D3D11'), dict(maliCore='Mali-G76')):
            with self.assertRaisesRegex(ValueError, 'changed'):
                self.run_job(**change)
        copy = self.output/'Edit.shader'
        for original, changed in [('LOD 300', 'LOD 100'), ('Forward', 'Outline'),
                                  ('Game/Cloth', 'Game/Hair'), ('fragment Pixel', 'fragment New')]:
            copy.write_text(self.shader.read_text(encoding='utf8').replace(original, changed),
                            encoding='utf8')
            with self.assertRaisesRegex(ValueError, 'changed'):
                self.run_job(replacement=str(copy))
        inc = self.output/'Helper.hlsl'
        inc.write_text('#pragma target 4.5\n', encoding='utf8')
        with self.assertRaisesRegex(ValueError, 'changed'):
            self.run_job(replacement=str(inc))
        self.assertEqual(self.mali.call_count, 2)

    def test_empty_ambiguous_or_unrelated_replacement_fails_clearly(self):
        self.baseline()
        with self.assertRaisesRegex(ValueError, 'baseline'):
            self.run_job(baselineContextId='')
        extra = self.shader.parent/'Material.cginc'
        extra.write_text('float Extra;\n', encoding='utf8')
        self.shader.write_text(self.shader.read_text(encoding='utf8').replace(
            'HLSLPROGRAM', 'HLSLPROGRAM\n#include "Material.cginc"'), encoding='utf8')
        copy = self.output/'Material.cginc'
        copy.write_text('float Ambiguous;\n', encoding='utf8')
        with self.assertRaisesRegex(ValueError, 'unique matching'):
            self.run_job(replacement=str(copy))
        self.run_job(replacement=str(self.material))
        empty = self.output/'empty.shader'
        empty.touch()
        with self.assertRaisesRegex(ValueError, 'non-empty'):
            self.run_job(replacement=str(empty))
        with self.assertRaisesRegex(ValueError, 'Expected'):
            self.run_job(replacement=str(self.compiler))

    def test_missing_mali_does_not_drop_counts_but_peer_failure_prevents_partial_diff(self):
        self.mali.side_effect = OSError('Unavailable')
        base = self.baseline()
        self.assertEqual(base['stages'][0]['mali']['status'], 'error')
        self.assertEqual(base['stages'][0]['ops']['functionOps'], 5)
        self.fail = 'peer.spv'
        with self.assertRaisesRegex(ValueError, 'Failed'):
            self.run_job()


if __name__ == '__main__':
    unittest.main()
