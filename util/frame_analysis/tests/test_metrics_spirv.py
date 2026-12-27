"""Static SPIR-V and source-location accounting, independent of a replay device."""
import struct
import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from metrics import instruction_count, spirv, spirv_details


HEADER = struct.pack('<5I', 0x07230203, 0x10000, 0, 300, 0)


def op(code, *args):
    return struct.pack('<HH{}I'.format(len(args)), code, len(args) + 1, *args)


def string(code, ident, name):
    text = name.encode('utf8') + b'\0'
    text += bytes(-len(text) % 4)
    return struct.pack('<HHI', code, 2 + len(text) // 4, ident) + text


def function(*instructions):
    return op(54, 1, 2, 0, 3) + op(248, 4) + b''.join(instructions) + op(56)


class ShaderMetricsTests(unittest.TestCase):
    def counts(self, program, stage='', **expected):
        result = spirv(HEADER + program, stage=stage)
        categories = result['instructionCategories']
        self.assertEqual({k: n for k, n in categories.items() if n}, expected)
        self.assertEqual(categories['wait'], 0)
        accesses = result['memoryBreakdown']
        for action in ('Load', 'Store'):
            self.assertEqual(sum(accesses[key + action] for key in ('temporary', 'resource', 'other')),
                             categories['memory' + action])
        self.assertEqual(sum(expected.values()), result['instructionCategoryTotal'])
        self.assertEqual(sum(expected.values()), result['functionOps'])
        functions = result['instructionFunctions']
        self.assertEqual(sum(f['count'] for f in functions), result['functionOps'])
        for key, count in categories.items():
            self.assertEqual(sum(f['categories'][key] for f in functions), count)
        for row in result['instructionLines'] + functions:
            self.assertEqual(set(row['categories']), set(categories))
            self.assertEqual(row['count'], sum(row['categories'].values()))
            self.assertEqual(set(row['memoryBreakdown']), set(accesses))
            for action in ('Load', 'Store'):
                self.assertEqual(sum(row['memoryBreakdown'][k] for k in accesses if k.endswith(action)),
                                 row['categories']['memory' + action])
        for key, count in accesses.items():
            self.assertEqual(sum(f['memoryBreakdown'][key] for f in functions), count)
        return result

    def test_mapped_memory_and_live_values_exclude_pointers_handles_and_constants(self):
        code = (HEADER + string(7, 10, 'input.frag') + op(22, 5, 32) + op(23, 6, 5, 4) +
                op(32, 11, 2, 6) + op(32, 12, 7, 6) + op(59, 11, 21, 2) +
                op(59, 13, 22, 0) + op(43, 5, 23, 0) + function(
                    op(59, 12, 24, 7), op(8, 10, 7, 0), op(65, 11, 25, 21, 23),
                    op(61, 6, 26, 25), op(62, 24, 26), op(61, 14, 27, 22),
                    op(8, 10, 8, 0), op(61, 6, 28, 24), op(129, 6, 29, 28, 26),
                    op(8, 10, 9, 0), op(87, 6, 30, 27, 29), op(62, 25, 30),
                    op(317), op(62, 24, 23), op(253)))
        result = spirv(code, generated_glsl=True, stage='frag')
        a, b, c = result['instructionLines']
        self.assertEqual([r['pressurePeak'] for r in (a, b, c)], [1, 2, 1])
        self.assertEqual((result['pressurePeak'], result['risk']), (2, 1))
        self.assertEqual(a['memoryBreakdown'], dict(temporaryLoad=0, temporaryStore=1,
                         resourceLoad=2, resourceStore=0, otherLoad=0, otherStore=0))
        self.assertEqual(b['memoryBreakdown']['temporaryLoad'], 1)
        self.assertEqual(c['memoryBreakdown']['resourceStore'], 1)
        self.assertEqual(c['categories']['memorySample'], 1)
        self.assertEqual(sum(c['memoryBreakdown'].values()), 1)
        self.assertEqual(result['memoryBreakdown']['temporaryStore'], 2)  # Includes unmapped LS.

    def test_phi_inputs_live_on_their_own_edges_and_loop_backedge(self):
        code = (HEADER + string(7, 10, 'a.hlsl') + op(22, 5, 32) + op(20, 6) + function(
            op(8, 10, 1, 0), op(61, 6, 11, 7), op(250, 11, 12, 13),
            op(248, 12), op(8, 10, 2, 0), op(61, 5, 14, 8), op(249, 15),
            op(248, 13), op(8, 10, 3, 0), op(61, 5, 16, 9), op(249, 15),
            op(248, 15), op(8, 10, 4, 0), op(245, 5, 17, 14, 12, 16, 13), op(249, 18),
            op(248, 18), op(8, 10, 5, 0), op(245, 5, 19, 17, 15, 20, 21),
            op(61, 6, 22, 7), op(250, 22, 21, 23),
            op(248, 21), op(8, 10, 6, 0), op(129, 5, 20, 19, 19), op(249, 18),
            op(248, 23), op(8, 10, 7, 0), op(254, 19)))
        result = spirv(code)
        self.assertEqual([r['pressurePeak'] for r in result['instructionLines']], [1, 1, 1, 1, 2, 1, 1])

    def test_literals_masks_and_debug_records_cannot_resurrect_a_dead_value(self):
        program = (HEADER + op(22, 5, 32) + op(23, 6, 5, 4) +
                   string(11, 8, 'GLSL.std.450') + string(11, 9, 'NonSemantic.Shader.DebugInfo.100') +
                   function(op(61, 5, 16, 11), op(62, 12, 16), op(61, 6, 17, 11),
                            op(79, 6, 18, 17, 17, 16), op(81, 5, 19, 18, 16),
                            op(12, 5, 20, 8, 16, 19), op(12, 1, 21, 9, 1, 16),
                            op(87, 6, 22, 11, 20, 16, 12), op(62, 12, 22, 2, 16),
                            op(250, 13, 23, 24, 16, 17),
                            op(248, 23), op(253), op(248, 24), op(253)))
        self.assertEqual(spirv(program)['pressurePeak'], 1)

    def test_pressure_bands_count_whole_vectors_and_include_function_parameters(self):
        prefix = (HEADER + op(22, 5, 32) + op(23, 6, 5, 4) + op(54, 1, 2, 0, 3) +
                  op(55, 6, 7) + op(248, 4))
        for peak, risk in ((1, 1), (15, 1), (16, 2), (31, 2), (32, 3)):
            with self.subTest(peak=peak):
                values = range(20, 20 + peak - 1)
                code = (prefix + b''.join(op(61, 6, v, 8) for v in values) +
                        op(57, 1, 9, 10, 7, *values) + op(253) + op(56))
                result = spirv(code)
                self.assertEqual((result['pressurePeak'], result['risk']), (peak, risk))

    def test_wide_switch_selectors_and_unknown_pressure_fallback(self):
        prefix = HEADER + string(7, 10, 'x') + op(21, 5, 64, 0)
        code = prefix + function(op(8, 10, 2, 1), op(61, 5, 11, 7),
                                 op(251, 11, 12, 0, 99, 13, 1, 42, 14),
                                 op(248, 12), op(253), op(248, 13), op(253), op(248, 14), op(253))
        self.assertEqual(spirv(code)['pressurePeak'], 1)
        for unknown in (op(65534, 5, 11, 7) + op(253), op(249, 90)):
            bad = spirv(code + function(op(8, 10, 2, 1), op(61, 5, 15, 7), unknown))
            for row in (bad, bad['instructionLines'][0], bad['instructionFunctions'][1]):
                self.assertEqual((row['pressurePeak'], row['risk']), (None, 0))
                self.assertGreater(row['memoryBreakdown']['otherLoad'], 0)
            self.assertEqual(bad['instructionFunctions'][0]['pressurePeak'], 1)

    def test_sample_fetch_read_write_and_atomics_do_not_overlap(self):
        program = (op(32, 20, 1, 5) + op(59, 20, 21, 1) + function(
            op(61, 5, 22, 21), op(62, 21, 22), op(63, 21, 12),
            op(87, 5, 24, 6, 7), op(95, 5, 25, 6, 7), op(96, 5, 26, 6, 7, 8),
            op(98, 5, 27, 6, 7), op(99, 6, 7, 8), op(313, 5, 28, 6, 7),
            op(315, 5, 29, 6, 7, 8), op(320, 5, 30, 6, 7),
            op(227, 5, 31, 21, 1, 2), op(228, 21, 1, 2, 31), op(234, 5, 32, 21, 1, 2, 31)))
        result = self.counts(program, memorySample=3, memoryLoad=6, memoryStore=5)
        self.assertEqual(result['imageOps87to99'], 5)
        self.assertEqual(result['instructionLines'], [])

    def test_pointer_storage_classes_and_derived_pointers(self):
        program = (op(32, 10, 6, 5) + op(32, 11, 7, 5) + op(32, 12, 2, 5) +
                   op(32, 13, 12, 5) + op(59, 10, 20, 6) + op(59, 12, 21, 2) +
                   op(59, 13, 22, 12) + op(54, 1, 2, 0, 3) + op(55, 11, 23) +
                   op(248, 4) + op(59, 11, 24, 7) + op(61, 5, 25, 20) +
                   op(62, 23, 25) + op(62, 24, 25) + op(65, 12, 26, 21, 30) +
                   op(61, 5, 27, 26) + op(83, 13, 28, 22) + op(62, 28, 27) +
                   op(63, 20, 21) + op(56))
        result = self.counts(program, memoryLoad=2, memoryStore=4, other=3)
        self.assertEqual(result['memoryBreakdown'], dict(temporaryLoad=1, temporaryStore=3,
                         resourceLoad=1, resourceStore=1, otherLoad=0, otherStore=0))

    def test_resource_image_atomic_shared_unknown_and_non_ls(self):
        program = (op(32, 10, 11, 5) + op(32, 11, 4, 5) + op(59, 11, 20, 4) +
                   op(59, 12, 21, 9) + op(59, 13, 22, 0) + op(59, 14, 23, 3) +
                   function(op(60, 10, 24, 22, 6, 7), op(234, 5, 25, 24, 1, 2, 3),
                            op(227, 5, 26, 20, 1, 2), op(228, 20, 1, 2, 3),
                            op(61, 5, 27, 21), op(61, 5, 28, 22), op(62, 23, 27),
                            op(95, 5, 29, 28, 6), op(99, 28, 6, 7),
                            op(87, 5, 30, 28, 6), op(61, 5, 31, 999), op(62)))
        result = self.counts(program, memoryLoad=5, memoryStore=5, other=1, memorySample=1)
        self.assertEqual(result['memoryBreakdown'], dict(temporaryLoad=0, temporaryStore=0,
                         resourceLoad=3, resourceStore=2, otherLoad=2, otherStore=3))

    def test_only_fragment_user_locations_are_interpolation(self):
        program = (op(32, 20, 1, 6) + op(71, 21, 30, 0) + op(59, 20, 21, 1) +
                   op(32, 22, 1, 6) + op(71, 23, 11, 15) + op(59, 22, 23, 1) +
                   function(op(61, 6, 24, 21), op(61, 6, 25, 23)))
        self.counts(program, stage='frag', aluInputInterpolation=1, memoryLoad=1)
        self.counts(program, stage='vert', memoryLoad=2)
        self.counts(program, memoryLoad=2)

    def test_fragment_flat_and_derived_pointers_preserve_body_counts(self):
        program = (op(71, 21, 30, 0) + op(71, 22, 30, 1) + op(71, 22, 14) +
                   op(32, 20, 1, 6) + op(59, 20, 21, 1) + op(59, 20, 22, 1) +
                   function(op(59, 25, 26, 7), op(65, 20, 23, 21, 30),
                            op(83, 20, 24, 23), op(61, 6, 27, 24), op(61, 6, 28, 22)))
        self.counts(program, stage='frag', aluInputInterpolation=1, memoryLoad=1, other=3)

    def test_typed_alu_vector_matrix_and_extended_math(self):
        program = (op(22, 6, 16) + op(23, 7, 6, 4) + op(24, 8, 7, 4) + op(22, 9, 32) +
                   op(21, 10, 16, 1) + string(11, 11, 'GLSL.std.450') + function(
                       op(129, 6, 20, 1, 2), op(133, 7, 21, 1, 2), op(146, 8, 22, 1, 2),
                       op(129, 9, 23, 1, 2), op(128, 10, 24, 1, 2), op(191, 5, 25, 1, 2),
                       op(12, 7, 26, 11, 50, 1, 2, 3), op(12, 9, 27, 11, 37, 1, 2),
                       op(12, 10, 28, 11, 39, 1, 2), op(12, 9, 29, 11, 13, 1),
                       op(12, 9, 30, 11, 78, 1, 2)))
        self.counts(program, aluHalf=4, aluFloat=2, aluInteger=2, aluBoolean=1,
                    aluComplex=1, aluInputInterpolation=1)

    def test_unknown_extensions_control_flow_and_no_wait_estimate(self):
        program = (string(11, 11, 'NonSemantic.Shader.DebugInfo.100') +
                   string(11, 12, 'other.library') + function(
                       op(0), op(12, 1, 13, 11, 13), op(12, 1, 14, 12, 13),
                       op(224, 1, 2, 3), op(225, 2, 3), op(81, 6, 15, 7, 0),
                       op(250, 1, 3, 4), op(248, 3), op(253)))
        result = self.counts(program, other=5, controlFlow=2)
        self.assertEqual(result['moduleOps'], 14)

    def test_file_line_aggregates_and_location_boundaries(self):
        program = (string(7, 10, '角色/a.frag') + string(7, 11, 'inc.hlsl') + function(
            op(8, 10, 9, 2), op(61, 6, 7, 8), op(129, 6, 12, 7, 7),
            op(8, 11, 9, 0), op(62, 8, 7), op(317), op(129, 6, 13, 7, 7),
            op(8, 10, 9, 5), op(249, 5), op(248, 5), op(253)) + function(
                op(8, 999, 9, 0), op(61, 6, 14, 8), op(8, 10, 0, 0), op(253)))
        result = self.counts(program, memoryLoad=2, memoryStore=1, aluFloat=2, controlFlow=3)
        rows = result['instructionLines']
        self.assertEqual([(r['file'], r['line'], r['count']) for r in rows],
                         [('inc.hlsl', 9, 1), ('角色/a.frag', 9, 3)])
        self.assertEqual(rows[1]['categories']['controlFlow'], 1)
        self.assertEqual(rows[1]['categories']['aluFloat'], 1)
        self.assertEqual(rows[1]['categories']['memoryLoad'], 1)

    def test_function_names_and_debug_locations_do_not_merge_or_leak(self):
        program = (string(7, 10, '角色/a.frag') + string(7, 11, 'inc.hlsl') +
                   string(5, 2, '着色(vf3;') + string(5, 5, '着色(vf3;') +
                   op(8, 10, 4, 0) + function(op(8, 11, 12, 0), op(61, 6, 12, 8), op(253)) +
                   op(54, 1, 5, 0, 3) + op(248, 13) + op(62, 8, 12) +
                   op(8, 10, 8, 0) + op(129, 6, 14, 12, 12) + op(8, 11, 2, 0) + op(253) + op(56) +
                   op(54, 1, 19, 0, 3) + op(248, 20) + op(253) + op(56))
        result = self.counts(program, memoryLoad=1, memoryStore=1, aluFloat=1, controlFlow=3)
        rows = result['instructionFunctions']
        self.assertEqual([(r['name'], r['file'], r['line'], r['count']) for r in rows],
                         [('着色(vf3;', '角色/a.frag', 4, 2), ('着色(vf3;', '角色/a.frag', 8, 3),
                          ('%19', '', 0, 1)])
        self.assertEqual(rows[0]['categories']['memoryLoad'], 1)
        self.assertEqual(rows[1]['categories']['memoryStore'], 1)
        self.assertEqual(rows[1]['categories']['aluFloat'], 1)
        self.assertEqual(rows[2]['categories']['controlFlow'], 1)

    def test_function_declarations_and_unmapped_instructions(self):
        declaration = op(54, 1, 5, 0, 3) + op(55, 1, 6) + op(56)
        self.assertEqual(self.counts(declaration)['instructionFunctions'], [])
        program = (string(5, 2, '') + string(5, 7, 'not-a-filename') +
                   string(7, 10, 'source.frag') + declaration +
                   function(op(8, 7, 2, 0), op(57, 1, 8, 5), op(8, 10, 6, 0), op(317), op(253)))
        result = self.counts(program, controlFlow=2)
        self.assertEqual(result['instructionLines'], [])
        self.assertEqual(result['instructionFunctions'],
                         [dict(name='%2', file='', line=0, count=2,
                               categories=result['instructionCategories'],
                               memoryBreakdown=result['memoryBreakdown'], pressurePeak=0, risk=1)])

    def test_generated_glsl_debug_records_preserve_original_module_count(self):
        code = HEADER + string(7, 17, 'input.frag') + function(op(8, 17, 4, 0), op(253))
        self.assertEqual(spirv(code)['moduleOps'], 6)
        generated = spirv(code, generated_glsl=True)
        self.assertEqual(generated['moduleOps'], 4)
        self.assertEqual(generated['instructionLines'][0]['file'], 'input.frag')
        self.assertEqual(generated['instructionFunctions'][0]['line'], 4)

    def test_details_use_binary_offsets_and_preserve_scope(self):
        blob = bytearray(HEADER)
        printed = []

        def append(record, text):
            printed.append('{}    ; 0x{:08x}\r\n'.format(text, len(blob)))
            blob.extend(record)

        append(string(7, 9, 'src.frag'), '%9 = OpString "src.frag"')
        append(op(54, 1, 21, 0, 3), '%21 = OpFunction %1 None %3')
        append(op(56), 'OpFunctionEnd')  # Declaration has no function index.
        append(op(54, 1, 2, 0, 3), '%2 = OpFunction %1 None %3')
        append(op(248, 4), '%4 = OpLabel')
        append(op(8, 9, 7, 0), 'OpLine %9 7 0')
        append(op(61, 6, 12, 8), '%12 = OpLoad %6 %8')
        append(op(249, 5), 'OpBranch %5')
        append(op(248, 5), '%5 = OpLabel')
        append(op(253), 'OpReturn')
        append(op(56), 'OpFunctionEnd')
        append(op(54, 1, 22, 0, 3), '%22 = OpFunction %1 None %3')
        append(op(248, 23), '%23 = OpLabel')
        append(op(8, 9, 16, 0), 'OpLine %9 16 0')
        append(op(253), 'OpReturn')
        append(op(56), 'OpFunctionEnd')
        with mock.patch('metrics.Path.is_file', return_value=True), \
                mock.patch('metrics.subprocess.run') as run:
            base = instruction_count(bytes(blob), 'frag', 'SPIRV', Path('glslang.exe'))
            run.assert_not_called()
            self.assertNotIn('instructionAsm', base)
            self.assertNotIn('instructionBlocks', base)
            run.return_value.returncode = 0
            run.return_value.stdout = ('OpSource GLSL 450 "a\nOpReturn\n"\n' +
                                       ''.join(printed)).encode('utf8')
            detailed = instruction_count(bytes(blob), 'frag', 'SPIRV', Path('glslang.exe'), detail=True)
            self.assertIn('--offsets', run.call_args[0][0])
            self.assertIn('--raw-id', run.call_args[0][0])
            self.assertEqual(run.call_args[1]['input'], bytes(blob))
        asm = detailed.pop('instructionAsm')
        blocks = detailed.pop('instructionBlocks')
        self.assertEqual(base, detailed)
        self.assertEqual(len(asm), base['functionOps'])
        self.assertEqual([(i['text'], i['category'], i['function'], i['block'], i['line']) for i in asm],
                         [('%12 = OpLoad %6 %8', 'memoryLoad', 0, 0, 7),
                          ('OpBranch %5', 'controlFlow', 0, 0, 7),
                          ('OpReturn', 'controlFlow', 0, 1, 0), ('OpReturn', 'controlFlow', 1, 2, 16)])
        self.assertEqual([(b['name'], b['function'], b['count'], b['file'], b['line']) for b in blocks],
                         [('%4', 0, 2, 'src.frag', 7), ('%5', 0, 1, '', 0), ('%23', 1, 1, 'src.frag', 16)])
        self.assertEqual(asm[0]['memoryClass'], 'otherLoad')
        self.assertNotIn('memoryClass', asm[1])
        self.assertEqual(blocks[0]['memoryBreakdown']['otherLoad'], 1)
        self.assertEqual(blocks[0]['pressurePeak'], max(r['pressurePeak'] for r in asm[:2]))
        for key, count in base['instructionCategories'].items():
            self.assertEqual(sum(b['categories'][key] for b in blocks), count)

    def test_missing_block_and_disassembly_fallbacks(self):
        blob = HEADER + op(54, 1, 2, 0, 3) + op(253) + op(56)
        compiler = Path('glslang.exe')
        with mock.patch('metrics.Path.is_file', return_value=False), \
                mock.patch('metrics.subprocess.run') as run:
            result = spirv_details(blob, 'vert', compiler)
            run.assert_not_called()
            self.assertEqual(result['instructionAsm'], [])
            self.assertEqual(result['instructionBlocks'], [])
            self.assertEqual(result['functionOps'], 1)
            labeled = spirv_details(HEADER + function(op(253)), 'vert', compiler)
            self.assertEqual(labeled['instructionBlocks'][0]['name'], '%4')
        with mock.patch('metrics.Path.is_file', return_value=True), \
                mock.patch('metrics.subprocess.run') as run:
            run.return_value.returncode = 0
            printed = b'OpReturn ; 0x00000028\n'
            run.return_value.stdout = printed
            asm = spirv_details(blob, 'vert', compiler)['instructionAsm']
            self.assertEqual(asm[0]['block'], -1)
            for output in (b'', printed * 2, b'OpReturn ; 0x00000027\n'):
                run.return_value.stdout = output
                self.assertEqual(spirv_details(blob, 'vert', compiler), result)
            run.return_value.returncode = 1
            run.return_value.stdout = printed
            self.assertEqual(spirv_details(blob, 'vert', compiler), result)
            for error in (OSError(), subprocess.TimeoutExpired('spirv-dis.exe', 30)):
                run.side_effect = error
                self.assertEqual(spirv_details(blob, 'vert', compiler), result)

    def test_invalid_instruction_data(self):
        for invalid in (op(5, 2), op(5, 2, 0xffffffff), op(7, 5), op(7, 5, 0xffffffff),
                        op(8, 5, 2), op(317, 1), op(54, 1, 2, 0) + op(56), op(56),
                        op(54, 1, 2, 0, 3) + op(56, 1), function(function(op(253))),
                        function(op(12, 1, 2, 3)), op(54, 1, 2, 0, 3)):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                spirv(HEADER + invalid)


if __name__ == '__main__':
    unittest.main()
