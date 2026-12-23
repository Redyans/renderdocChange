"""Static SPIR-V and source-location accounting, independent of a replay device."""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from metrics import spirv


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
        self.assertEqual(sum(expected.values()), result['instructionCategoryTotal'])
        self.assertEqual(sum(expected.values()), result['functionOps'])
        for row in result['instructionLines']:
            self.assertEqual(set(row['categories']), set(categories))
            self.assertEqual(row['count'], sum(row['categories'].values()))
        return result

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

    def test_generated_glsl_debug_records_preserve_original_module_count(self):
        code = HEADER + string(7, 17, 'input.frag') + function(op(8, 17, 4, 0), op(253))
        self.assertEqual(spirv(code)['moduleOps'], 6)
        generated = spirv(code, generated_glsl=True)
        self.assertEqual(generated['moduleOps'], 4)
        self.assertEqual(generated['instructionLines'][0]['file'], 'input.frag')

    def test_invalid_instruction_data(self):
        for invalid in (op(7, 5), op(7, 5, 0xffffffff), op(8, 5, 2), op(317, 1),
                        function(op(12, 1, 2, 3)), op(54, 1, 2, 0, 3)):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                spirv(HEADER + invalid)


if __name__ == '__main__':
    unittest.main()
