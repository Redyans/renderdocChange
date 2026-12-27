"""Shader ranking, category and source-line report contracts."""
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from report import render
from unity_report import build


def ops(module, body, categories, lines=None):
    return dict(moduleOps=module, functionOps=body, imageOps87to99=categories.get('memorySample', 0),
                instructionCategories=categories, instructionCategoryTotal=sum(categories.values()),
                instructionLines=lines or [])


class OverviewReportTests(unittest.TestCase):
    def test_unity_sections_keep_shader_row_identity_after_sorting(self):
        data = dict(editorVersion='2022.3', sources=[dict(file='Assets/Test.shader',
            name='Test', rows=[
                dict(lod=300, **{'pass': 'Forward'}, passIndex=0, passOrdinal=0, sub=0, stage='frag',
                     entry='main', keywords=['A'], backend='Vulkan', status='ok', sha256='b' * 64,
                     ops=ops(40, 20, {'aluFloat': 15, 'memorySample': 5},
                             [dict(file='Test.shader', line=12, count=5,
                                   categories={'memorySample': 4, 'aluFloat': 1})]),
                     file='unity/shaders/b.spv'),
                dict(lod=300, **{'pass': 'Forward'}, passIndex=0, passOrdinal=1, sub=0, stage='frag',
                     entry='main', keywords=['B'], backend='Vulkan', status='ok', sha256='a' * 64,
                     ops=ops(80, 40, {'aluFloat': 10, 'memoryLoad': 30}),
                     file='unity/shaders/a.spv')])])
        sections = build(data)
        by_title = {section['title']: section for section in sections}
        ranking = by_title['Unity Shader 静态排行']['rows']
        self.assertEqual(ranking[0][0], 'aaaaaaaaaaaa')
        self.assertEqual(ranking[0][1], '1 · Test.shader')
        self.assertEqual(ranking[0][2], '300')
        self.assertEqual(ranking[0][3], 'Forward')
        categories = by_title['Unity Shader 指令类别']['rows']
        self.assertEqual(categories[0][0], 'aaaaaaaaaaaa')
        self.assertEqual(categories[0][3], 'Forward')
        lines = by_title['Unity Shader 源码行明细']['rows']
        self.assertEqual(lines[0][0], 'bbbbbbbbbbbb')
        self.assertEqual(lines[0][1], '1 · Test.shader')
        self.assertEqual(lines[0][2], '300')
        self.assertEqual(lines[0][3], 'Forward')
        self.assertEqual(lines[0][6], 'Test.shader')

    def test_markdown_and_html_export_categories_and_line_mapping(self):
        frame_dir = Path(tempfile.mkdtemp())
        shader = dict(stage='frag', entry='main', sha256='a' * 64, file='shaders/a.frag',
                      ops=ops(10, 4, {'aluFloat': 3, 'memorySample': 1},
                              [dict(file='a.frag', line=7, count=2,
                                    categories={'aluFloat': 1, 'memorySample': 1})]),
                      events=[1], drawPercent=100.0)
        data = dict(frames=[dict(dir='.', label='test', file='test.rdc', driver='Vulkan',
                                target='local', draws=1, dispatches=0, events=[dict(eid=1, gpuMs=1.0)],
                                passes={}, combinations={}, measured=1, gpuMs=1.0,
                                shaders={'frag-a': shader})], comparisons=[], tolerance=3,
                    maxChanged=0.01)
        render(frame_dir, data)
        markdown = (frame_dir / 'report.md').read_text(encoding='utf8')
        html = (frame_dir / 'index.html').read_text(encoding='utf8')
        self.assertIn('Shader 指令类别', markdown)
        self.assertIn('Shader 源码行明细', markdown)
        self.assertIn('Shader 排行与着色器指令', html)
        self.assertIn('function shaderTables', html)
        self.assertIn('instructionLines', html)


if __name__ == '__main__':
    unittest.main()
