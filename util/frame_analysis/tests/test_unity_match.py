"""Only user-selected Assets and Packages supply match candidates."""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import unity_match


class UnityMatchTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name).resolve()
        self.project = self.base/'中文 Project'
        (self.project/'Assets').mkdir(parents=True)
        self.root = self.base/'frame_analysis'

    def shader(self, path, name):
        path = self.project/path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('''// Shader "Ignore"
/* Shader "Ignore" */
Shader "%s" {
SubShader { LOD 300
Pass { Name "Forward"
HLSLPROGRAM
#pragma vertex Vertex
#pragma fragment Pixel
ENDHLSL
} } }
''' % name, encoding='utf-8-sig')
        return path

    def query(self, label, **kwargs):
        job = dict(project=str(self.project), captureShader=label)
        job.update(kwargs)
        return unity_match.match(job, self.root)['matches']

    def test_declared_label_then_short_name_and_filename_in_packages(self):
        label = 'Valkyria/Chara/Chara_SilkStockings_V2'
        first = self.shader('Assets/模型/SomeOtherName.shader', label)
        second = self.shader('Packages/com.sample@1.0/Other.shader', 'Other/Chara_SilkStockings_V2')
        third = self.shader('Assets/Chara_SilkStockings_V2.shader', 'Hidden/Other')
        self.shader('Library/PackageCache/Elsewhere.shader', label)
        self.shader('Other/Ignore.shader', label)
        result = self.query(label)
        self.assertEqual([x['source'] for x in result],
                         [x.as_posix() for x in (first, second, third)])
        self.assertEqual(result[0]['name'], label)
        self.assertEqual(result[0]['passes'][0]['frag'], 'Pixel')
        self.assertEqual(result[0]['passes'][0]['lod'], 300)
        self.assertEqual(result[0]['preferredPass'], 0)
        self.assertEqual(result[0]['fallbackPass'], -1)
        self.assertEqual(result[0]['passReason'], 'single')
        self.assertEqual(len(self.query('chara_silkstockings_v2.SHADER')), 3)
        self.assertEqual(self.query('Chara_Silk'), [])

    def test_ignores_arbitrary_capture_paths_and_job_overrides(self):
        chosen = self.shader('Assets/Chara_Cloth_V2.shader', 'Game/Cloth')
        foreign = self.shader('../Other/Cloth.shader', 'Game/Cloth')
        for label in ('../Other/Cloth.shader', str(foreign), 'C:\\data\\Cloth',
                      '/Other/Cloth', r'\\example\share\Cloth', '*', '', None):
            self.assertEqual(self.query(label), [])
        results = self.query('Chara_Cloth_V2', source=str(foreign), host=str(foreign))
        self.assertEqual([x['source'] for x in results], [chosen.as_posix()])

    def test_unsupported_candidate_does_not_hide_valid_shader(self):
        (self.project/'Assets/Legacy.shader').write_text('Shader "Game/Cloth" {}', encoding='utf8')
        source = self.shader('Assets/Other.shader', 'Game/Cloth')
        self.assertEqual([x['source'] for x in self.query('Game/Cloth')], [source.as_posix()])

    def test_refuses_no_project_or_relative_project(self):
        for project in ('', '.', 'Assets', str(self.base)):
            with self.assertRaises(ValueError):
                self.query('Cloth', project=project)

    def test_windows_junction_is_ignored(self):
        entry = mock.Mock()
        entry.is_symlink.return_value = False
        entry.stat.return_value.st_file_attributes = 0x410
        self.assertTrue(unity_match._linked(entry))

    def test_external_symlink_is_ignored(self):
        foreign = self.shader('../Other/Cloth.shader', 'Game/Cloth')
        try:
            (self.project/'Assets/Linked').symlink_to(foreign.parent, target_is_directory=True)
            (self.project/'Assets/File.shader').symlink_to(foreign)
        except (NotImplementedError, OSError):
            self.skipTest('Symlinks not available on this system')
        self.assertEqual(self.query('Game/Cloth'), [])


class PassHintTests(unittest.TestCase):
    def setUp(self):
        self.passes = [
            dict(name=name, lod=300, vert='vert', frag='frag') for name in
            ('TransparentDepthPrepass', 'UniversalForward', 'MotionVectors', 'ShadowCaster',
             'Outline', 'DepthOnly', 'PlanarShadow', 'DepthNormals')]
        self.groups = 'UniversalRenderPipeline.RenderSingleCameraInternal / DrawOpaqueObjects / RenderLoop.Draw'

    def hint(self, context='', **kwargs):
        job = dict(captureContext=context, captureStage='frag')
        job.update(kwargs)
        return unity_match._pass_hint(self.passes, job)

    def test_exact_pass_name_has_priority_over_low_confidence_context(self):
        self.assertEqual(self.hint(self.groups, capturePass='outline'), (4, -1, 'exact'))
        self.assertEqual(self.hint(self.groups, capturePass='Forward'), (-1, -1, 'conflict'))
        self.assertEqual(self.hint(self.groups, captureLOD=200), (-1, -1, 'conflict'))

    def test_forward_groups_do_not_select_depth_prepass(self):
        for group in (self.groups, 'DrawTransparentObjects', 'Draw Opaque Objects'):
            self.assertEqual(self.hint(group), (1, -1, 'context'))
        self.passes.pop(1)
        self.assertEqual(self.hint(self.groups), (-1, -1, 'conflict'))

    def test_specific_pass_boundaries(self):
        for name, index in (('TransparentDepthPrepass', 0), ('MotionVectors', 2),
                            ('MainLightShadowCasterPass', 3), ('Outline', 4),
                            ('Depth Prepass', 5), ('PlanarShadow', 6), ('DepthNormals', 7)):
            self.assertEqual(self.hint(self.groups + ' / ' + name), (index, -1, 'context'))
        for name in ('RenderLoop.Draw', 'DrawOpaqueObjects / ScreenSpaceShadows',
                     'DrawOpaqueObjects / MotionVectors / Outline'):
            self.assertEqual(self.hint(name), (-1, -1, 'unknown'))

    def test_custom_marker_selects_exact_hair_pass_and_keeps_lod_ambiguity(self):
        self.passes.extend(dict(self.passes[1], name=key, lod=lod) for lod in (300, 100)
                           for key in ('Fringe', 'FringeOuter'))
        self.assertEqual(self.hint('Main Camera / Fringe / RenderLoop.Draw'), (-1, 8, 'ambiguous'))
        self.assertEqual(self.hint(self.groups + ' / FringeOuter'), (-1, 9, 'ambiguous'))
        self.assertEqual(self.hint('Fringe', captureLOD=100), (10, -1, 'context'))
        self.assertEqual(self.hint('OtherFringe'), (-1, -1, 'unknown'))
        self.assertEqual(self.hint('Fringe', capturePass='Outline'), (4, -1, 'exact'))

    def test_stage_constraints_and_lod_fallback(self):
        self.passes.append(dict(self.passes[1], lod=100))
        self.assertEqual(self.hint(self.groups), (-1, 1, 'ambiguous'))
        self.assertEqual(self.hint(capturePass='UniversalForward'), (-1, 1, 'ambiguous'))
        self.assertEqual(self.hint(self.groups, captureLOD=100), (8, -1, 'context'))
        self.assertEqual(self.hint(capturePass='UniversalForward', captureLOD=300), (1, -1, 'exact'))
        self.assertEqual(self.hint(self.groups, captureStage='comp'), (-1, -1, 'conflict'))
        self.passes.append(dict(self.passes[1]))
        self.assertEqual(self.hint(self.groups), (-1, -1, 'ambiguous'))
        self.passes[1]['frag'] = ''
        self.assertEqual(self.hint(self.groups, captureLOD=300), (9, -1, 'context'))


if __name__ == '__main__':
    unittest.main()
