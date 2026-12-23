"""Focused tests for the optional Radeon GPU Analyzer adapter."""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import rga


class RgaAdapterTests(unittest.TestCase):
    def make_inputs(self, root, suffix='.bin'):
        exe = root / 'AMD tools with spaces' / 'rga.exe'
        exe.parent.mkdir(parents=True)
        exe.write_bytes(b'test executable placeholder')
        source = root / 'capture shader.spv'
        source.write_bytes(rga.SPIRV_MAGIC + b'\0' * 16)
        return exe, source

    def test_validates_vulkan_spirv_stage_and_asic(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            exe, source = self.make_inputs(root)
            self.assertIsNone(rga._validate(source, 'Vulkan', 'frag', 'gfx1030'))
            self.assertIn('Vulkan', rga._validate(source, 'OpenGL ES', 'frag', 'gfx1030'))
            source.write_bytes(b'GLSL')
            self.assertIn('SPIR-V', rga._validate(source, 'Vulkan', 'frag', 'gfx1030'))
            source.write_bytes(rga.SPIRV_MAGIC + b'\0' * 16)
            self.assertIn('ASIC', rga._validate(source, 'Vulkan', 'frag', 'Mali-G78'))
            self.assertIn('stage', rga._validate(source, 'Vulkan', 'task', 'gfx1030'))

    def test_lists_deduplicated_asic_codenames(self):
        with tempfile.TemporaryDirectory() as temp:
            exe, _ = self.make_inputs(Path(temp))
            with mock.patch.object(rga.subprocess, 'run') as run:
                run.return_value = mock.Mock(returncode=0, stdout=(
                    b'Known GPU codenames\n gfx1030\n GFX1030\n gfx1100\n'),
                    stderr=b'')
                self.assertEqual(rga.list_asics(exe), ['gfx1030', 'gfx1100'])
                self.assertIn('vk-spv-offline', run.call_args.args[0])

    def test_collects_isa_and_resource_statistics_without_machine_paths(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            exe, source = self.make_inputs(root)

            def fake_run(command, **kwargs):
                cwd = Path(kwargs['cwd'])
                isa_index = command.index('--isa')
                stats_index = command.index('--analysis')
                (cwd / 'gfx1030_frag_shader-isa.amdisa').write_text(
                    's_mov_b32 v0, 1 // 000000000000: F0000000\n'
                    's_endpgm // 000000000004: BFB00000\n', encoding='utf-8')
                (cwd / 'gfx1030_frag_shader-stats_stats.csv').write_text(
                    'VGPR,SGPR\n8,12\n', encoding='utf-8')
                self.assertEqual(command[-2], '--frag')
                self.assertEqual(Path(command[-1]).parent, cwd)
                self.assertTrue(str(exe) in command[0])
                return mock.Mock(returncode=0, stdout=b'', stderr=b'')

            with mock.patch.object(rga.subprocess, 'run', side_effect=fake_run):
                result = rga.analyze(exe, source, 'Vulkan', 'frag', 'gfx1030', root / 'out')
            self.assertEqual(result['status'], 'ok')
            self.assertEqual(result['isaLines'], 2)
            self.assertEqual(result['instructions'], 2)
            self.assertIn('VGPR', result['statistics'])
            self.assertEqual(set(result['artifacts']), {'isa', 'statistics'})
            self.assertNotIn(str(exe), repr(result))
            for name in result['artifacts'].values():
                self.assertTrue((root / 'out' / name).is_file())

    def test_reports_missing_tool_unsupported_shader_and_compiler_error(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _, source = self.make_inputs(root)
            missing = rga.analyze(root / 'missing.exe', source, 'Vulkan', 'frag', 'gfx1030', root / 'out')
            self.assertEqual(missing['status'], 'unavailable')
            exe, _ = self.make_inputs(root / 'other')
            unsupported = rga.analyze(exe, source, 'OpenGL ES', 'frag', 'gfx1030', root / 'out')
            self.assertEqual(unsupported['status'], 'unsupported')
            with mock.patch.object(rga.subprocess, 'run') as run:
                run.return_value = mock.Mock(returncode=1, stdout=b'bad target', stderr=b'')
                failed = rga.analyze(exe, source, 'Vulkan', 'frag', 'gfx1030', root / 'out')
            self.assertEqual(failed['status'], 'error')
            self.assertIn('bad target', failed['reason'])

    def test_reports_rga_timeout(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            exe, source = self.make_inputs(root)
            with mock.patch.object(rga.subprocess, 'run') as run:
                run.side_effect = rga.subprocess.TimeoutExpired(['rga.exe'], 0.01)
                result = rga.analyze(exe, source, 'Vulkan', 'frag', 'gfx1030', root / 'out', 0.01)
            self.assertEqual(result['status'], 'timeout')
            self.assertIn('<exported shader.spv>', result['command'])
            self.assertNotIn(str(exe), repr(result))
            self.assertNotIn(temp, repr(result))


if __name__ == '__main__':
    unittest.main()
