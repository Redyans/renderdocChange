"""Pass discovery, isolated source preparation and original-line navigation."""
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import unity_source as worker


class UnitySourceTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.tmp = Path(temp.name).resolve()
        self.project = self.tmp/'Unity 项目'
        self.root = self.tmp/'frame_analysis'
        self.write('ProjectSettings/ProjectVersion.txt', 'm_EditorVersion: 2022.3.62f3\n')
        self.source = self.write('Assets/Cloth.hlsl', 'float gain() { return 1; }\n')
        package = 'Packages/com.example.render@2.1/'
        self.write(package+'package.json', json.dumps({'name': 'com.example.render'}))
        self.write(package+'Key.hlsl', '#pragma multi_compile _ _MRT\n#pragma target 4.5 _MRT\n')
        self.shader = self.write('Assets/Test.shader', '''Shader "Game/Cloth" {
// Pass { Name "Disabled" HLSLPROGRAM ENDHLSL }
HLSLINCLUDE
#include "Cloth.hlsl"
ENDHLSL
SubShader {
LOD 300
Pass { Tags { "LightMode" = "Forward" }
Stencil { Pass Replace }
HLSLPROGRAM
#pragma vertex Vert
#pragma fragment Frag
#include_with_pragmas "Packages/com.example.render/Key.hlsl"
#pragma shader_feature_local_fragment _ _RIM
#if SHADER_API_XBOXONE
#include "Missing.hlsl"
#endif
float4 Frag() : SV_Target { return gain(); }
ENDHLSL
} }
SubShader { LOD 100
Pass { Name "DepthOnly" HLSLPROGRAM
#pragma vertex Depth
ENDHLSL
} } }
''')
        self.job = dict(source=str(self.shader), project=str(self.project), stage='frag',
                        passIndex=0, platform='GLES3', keywords='_MRT')
        self.compiler = self.root/'rga_tool/utils/dx12/dxc/dxc.exe'
        self.compiler.parent.mkdir(parents=True)
        self.compiler.touch()

    def write(self, name, text):
        path = self.project/name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding='utf8')
        return path

    def test_scoped_passes_lod_and_package_pragmas(self):
        first, second = worker.describe(self.job, self.root)['passes']
        self.assertEqual((first['name'], first['lod'], first['vert'], first['frag']),
                         ('Forward', 300, 'Vert', 'Frag'))
        self.assertEqual(first['keywords'], ['_RIM', '_MRT'])
        self.assertEqual(first['target'], 25)
        self.assertEqual((second['name'], second['lod'], second['vert'], second['keywords']),
                         ('DepthOnly', 100, 'Depth', []))

    def test_include_requires_host_or_explicit_entry(self):
        job = dict(self.job, source=str(self.source))
        with self.assertRaisesRegex(ValueError, 'host'):
            worker.describe(job, self.root)
        self.assertEqual(worker.describe(dict(job, entry='gain'), self.root)['passes'][0]['frag'], 'gain')
        self.assertEqual(worker.describe(dict(job, host=str(self.shader)), self.root)['passes'][0]['frag'], 'Frag')

    def test_nested_includes_use_shader_host_for_staging_and_pass_pragmas(self):
        host = self.write('Assets/Character/Hair.shader', '''Shader "Game/Hair" { SubShader { Pass {
HLSLPROGRAM
#pragma vertex vert
#pragma fragment frag
#include_with_pragmas "Hair/Forward.hlsl"
ENDHLSL
} } }
''')
        shared = self.write('Assets/Character/Hair/Forward.hlsl',
                            '#include_with_pragmas "Common/Keywords.hlsl"\n'
                            '#include "Hair/Bindings.hlsl"\n#include "Local.hlsl"\n')
        keys = self.write('Assets/Character/Common/Keywords.hlsl', '#pragma multi_compile _ _HAIR\n')
        self.write('Assets/Common/Keywords.hlsl', '#pragma multi_compile _ _WRONG\n')
        binding = self.write('Assets/Character/Hair/Bindings.hlsl', '#include "Common/BRDF.hlsl"\n')
        brdf = self.write('Assets/Character/Common/BRDF.hlsl', 'float3 Diffuse;\n')
        local = self.write('Assets/Character/Hair/Local.hlsl', 'float3 Specular;\n')
        self.write('Assets/Character/Local.hlsl', '#error local include should win\n')
        data = worker._Input(dict(self.job, source=str(shared), host=str(host)))
        self.assertEqual(data.programs[0][0]['keywords'], ['_HAIR'])
        staged = worker._Staged(data, self.tmp, True)
        staged.write(host, data.programs[0][1])
        expected = {host, shared, keys, binding, brdf, local}
        self.assertEqual(set(staged.aliases), expected)
        self.assertEqual(data.stage.unresolved, [])
        # BreadFrames batch staging must resolve the same files as the source explorer.
        batch = worker.unity_stage.Stage(self.tmp/'Batch', self.project, host, self.tmp/'Unity.exe')
        batch.prepare(host)
        self.assertEqual(set(batch.copied), expected)
        self.assertEqual(batch.unresolved, [])

    def test_host_fallback_preserves_project_paths_and_rejects_escape(self):
        host = self.write('Assets/Character/Hair.shader', self.shader.read_text(encoding='utf8'))
        data = worker._Input(dict(self.job, source=str(host)))
        nested = host.parent/'Hair'
        self.write('Assets/Character/Packages/com.example.render/Key.hlsl', '#error wrong package')
        self.write('Assets/Character/Assets/Cloth.hlsl', '#error wrong asset')
        self.assertEqual(data.locate('Packages/com.example.render/Key.hlsl', nested),
                         self.project/'Packages/com.example.render@2.1/Key.hlsl')
        self.assertEqual(data.locate('Assets/Cloth.hlsl', nested), self.source)
        (self.tmp/'External.hlsl').touch()
        with self.assertRaisesRegex(ValueError, 'outside'):
            data.locate('../../../External.hlsl', nested)
        with self.assertRaisesRegex(ValueError, 'Absolute'):
            data.locate((self.tmp/'External.hlsl').as_posix(), nested)

    def test_explicit_paths_never_fall_back_to_shadow_assets_or_packages(self):
        folder = self.project/'Assets/Character'
        self.write('Assets/Character/Assets/Cloth.hlsl', '#error wrong asset')
        self.write('Assets/Character/Packages/com.missing/Key.hlsl', '#error wrong package')
        data = worker._Input(self.job)
        self.assertEqual(data.locate('Assets/Cloth.hlsl', folder), self.source)
        self.assertIsNone(data.locate('Packages/com.missing/Key.hlsl', folder))

    def test_locked_cache_hash_must_match_one_package_and_local_packages_use_logical_paths(self):
        name = 'com.game.lighting'
        local = 'com.game.local'
        lock = {'dependencies': {
            name: {'hash': 'abcdef0123456789', 'version': 'git+https://example.invalid/test'},
            local: {'version': 'file:../../Shared'},
        }}
        self.write('Packages/packages-lock.json', json.dumps(lock))
        external = self.tmp/'Shared'
        external.mkdir()
        (external/'package.json').write_text(json.dumps({'name': local}), encoding='utf8')
        (external/'Common.hlsl').touch()
        for key in ('abcdef0123', '00000000'):
            folder = 'Library/PackageCache/' + name + '@' + key + '/'
            self.write(folder + 'package.json', json.dumps({'name': name}))
            self.write(folder + 'Key.hlsl', 'float cache;')
        data = worker._Input(self.job)
        for package, filename, physical in ((name, 'Key.hlsl', 'abcdef0123'),
                                             (local, 'Common.hlsl', 'Shared')):
            logical = 'Packages/' + package + '/' + filename
            path = data.locate(logical, self.project)
            self.assertIn(physical, path.as_posix())
            self.assertEqual(data.stage.logical_path(path), logical)
        extra = 'Library/PackageCache/' + name + '@abcdef01/'
        self.write(extra+'package.json', json.dumps({'name': name}))
        self.write(extra+'Key.hlsl', 'float ambiguous;')
        self.assertIsNone(worker._Input(self.job).locate('Packages/'+name+'/Key.hlsl', self.project))

    def test_aliased_staging_and_original_paths_for_all_views(self):
        before = {p: p.read_bytes() for p in self.project.rglob('*') if p.is_file()}

        def compile_shader(cmd, cwd, **options):
            self.assertIn('-DSHADER_TARGET=45', cmd)
            self.assertIn('-DSHADER_API_GLES3=1', cmd)
            self.assertIn('-DSHADER_STAGE_FRAGMENT=1', cmd)
            self.assertIn('-D_MRT=1', cmd)
            self.assertIn('-O3', cmd)
            folder = Path(cwd)
            self.assertNotIn(self.project, folder.parents)
            text = (folder/'Source.hlsl').read_text(encoding='utf-8-sig')
            self.assertIn('#line 10 "Source.hlsl"', text)
            self.assertIn('#include "Dep0001.hlsl"', text)
            self.assertNotIn('include_with_pragmas', text)
            self.assertIn('#error Missing Unity include: Missing.hlsl', text)
            self.assertNotIn('DepthOnly', text)
            (folder/'module.spv').write_bytes(b'compiled')
            return mock.Mock(returncode=0, stdout=b'')

        ops = dict(instructionLines=[dict(file='Source.hlsl', line=18)],
                   instructionFunctions=[dict(file='./Dep0001.hlsl', line=1)],
                   instructionBlocks=[dict(file='Dep0001.hlsl', line=1)],
                   instructionAsm=[dict(file='.\\Dep0001.hlsl', line=1)])
        with mock.patch.object(worker.subprocess, 'run', side_effect=compile_shader), \
             mock.patch.object(worker.metrics, 'spirv_details', return_value=ops):
            result = worker.profile(dict(self.job, host=str(self.shader), source=str(self.source)),
                                    self.root, self.tmp)
        self.assertEqual(result['entry'], 'Frag')
        self.assertEqual(result['sources'][0]['file'], self.source.as_posix())
        text = {s['file']: s['text'] for s in result['sources']}
        for key in ('instructionFunctions', 'instructionAsm', 'instructionBlocks', 'instructionLines'):
            row = ops[key][0]
            self.assertIn('gain()', text[row['file']].splitlines()[row['line'] - 1])
        self.assertEqual(before, {p: p.read_bytes() for p in self.project.rglob('*') if p.is_file()})

    def test_compute_kernel_selection(self):
        path = self.write('Assets/Test.compute', '#pragma kernel First MODE=1\n#pragma kernel Next MODE=2\n')
        job = dict(self.job, stage='comp', source=str(path))
        self.assertEqual([x['comp'] for x in worker.describe(job, self.root)['passes']], ['First', 'Next'])
        self.assertEqual(worker._Input(job).programs[1][3], ['MODE=2'])

    def test_standard_dxc_without_amd_tools(self):
        self.compiler.unlink()
        bundled = self.root.parent/'replaylab/tools/dxc/bin/dxc.exe'
        bundled.parent.mkdir(parents=True)
        bundled.touch()
        with mock.patch.object(worker.subprocess, 'run', side_effect=RuntimeError('selected')) as run:
            with self.assertRaisesRegex(RuntimeError, 'selected'):
                worker.profile(self.job, self.root, self.tmp)
        args = run.call_args[0][0]
        self.assertEqual(Path(args[0]), bundled)
        self.assertIn('-O3', args)

    def test_invalid_requests_do_not_start_compiler(self):
        with mock.patch.object(worker.subprocess, 'run') as run:
            for bad in (dict(passIndex=-1), dict(stage='geom'), dict(keywords='-Fo'),
                        dict(platform='Other'), dict(entry='not valid')):
                with self.assertRaises(ValueError):
                    worker.profile(dict(self.job, **bad), self.root, self.tmp)
            run.assert_not_called()

    def test_include_outside_project_is_rejected(self):
        (self.tmp/'External.hlsl').touch()
        for directive in ('#include "../../External.hlsl"', '#include MACRO'):
            self.source.write_text(directive, encoding='utf8')
            with self.assertRaisesRegex(ValueError, 'outside|literal'):
                worker.profile(self.job, self.root, self.tmp)


if __name__ == '__main__':
    unittest.main()
