"""Physical-line aggregation is independent of compiler inlining and overload names."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from source_functions import spans


def line(number, count=1, key='aluFloat', file='input.frag'):
    return dict(file=file, line=number, count=count, categories={key: count})


def collect(source, *items):
    return spans([dict(file='input.frag', text=source)], dict(instructionLines=items))


class SourceFunctionsTests(unittest.TestCase):
    def test_span_memory_adds_and_pressure_peaks_without_summing(self):
        source = 'float f(float v) {\n  float w = a[v];\n  return w;\n}'
        a, b, c = (line(1), line(2, 3, 'memoryLoad'), line(3, 1, 'memoryLoad'))
        for row, peak, risk, temp, resource in [(a, 1, 1, 0, 0), (b, 35, 3, 1, 2), (c, 23, 2, 1, 0)]:
            row.update(pressurePeak=peak, risk=risk, memoryBreakdown=dict(
                temporaryLoad=temp, temporaryStore=0, resourceLoad=resource, resourceStore=0,
                otherLoad=0, otherStore=0))
        span = collect(source, a, b, c)[0]
        self.assertEqual((span['pressurePeak'], span['risk']), (35, 3))
        self.assertEqual(span['memoryBreakdown'], dict(temporaryLoad=2, temporaryStore=0,
                         resourceLoad=2, resourceStore=0, otherLoad=0, otherStore=0))
        c.update(pressurePeak=None, risk=0)
        unknown = collect(source, a, b, c)[0]
        self.assertEqual((unknown['pressurePeak'], unknown['risk']), (None, 0))
        self.assertEqual(unknown['memoryBreakdown'], span['memoryBreakdown'])

    def test_overload_key_ignores_arg_names_semantics_spacing_and_comments(self):
        def key(args):
            item = dict(line(1), pressurePeak=1, risk=1)
            rows = collect('float f(' + args + ') : SV_Target { return 1; }', item)
            return rows[0]['signature']
        basic = key('float3 p : POSITION, inout vector<float, 3> color[4]')
        self.assertRegex(basic, r'^[0-9a-f]{16}$')
        self.assertEqual(basic, key('float3 x, inout vector<float,3> L /* n */ [4]'))
        self.assertNotEqual(basic, key('float4 x, inout vector<float,3> L[4]'))
        self.assertNotEqual(basic, key('float3 x, inout vector<float,3> L[2]'))

    def test_shaderlab_multiline_hlsl_attributes_parameters_and_semantics(self):
        source = '\r\n'.join([
            'Shader "Project/Character" {',
            'Pass { HLSLPROGRAM',
            '#pragma fragment frag',
            'static inline',
            'float3 EvaluateLayer(',
            '  half3 normal,',
            '  TEXTURE2D_PARAM(base, sampler_base))',
            '{',
            '  if (normal.x > 0) { return normal; }',
            '  return 0;',
            '}',
            'float4 frag (Varyings i) :',
            '  SV_Target0',
            '{',
            '  return float4(EvaluateLayer(i.n, tex, samp), 1);',
            '}',
            'ENDHLSL } }'])
        rows = collect(source, line(15, 3), line(9, 2), line(5, 1, 'other'),
                       line(10, 4), line(3, 5), line(16, 1, 'controlFlow'))
        self.assertEqual(rows, [
            dict(file='input.frag', name='EvaluateLayer', line=4, last=11, count=7,
                 categories={'aluFloat': 6, 'other': 1}),
            dict(file='input.frag', name='frag', line=12, last=16, count=4,
                 categories={'aluFloat': 3, 'controlFlow': 1})])

    def test_overloads_and_inlined_code_stay_separate(self):
        source = ('int op_not(int x) { return -x-1; }\n'
                  'ivec2 op_not(ivec2 x) { return ivec2(op_not(x.x), op_not(x.y)); }\n'
                  'void main() { color = op_not(ivec2(1)); }\n')
        ops = dict(instructionLines=[line(1, 2), line(2, 4), line(3)],
                   instructionFunctions=[dict(name='main', count=7)])
        rows = spans([dict(file='input.frag', text=source)], ops)
        self.assertEqual([(r['name'], r['line'], r['count']) for r in rows],
                         [('op_not', 1, 2), ('op_not', 2, 4), ('main', 3, 1)])

    def test_comments_directives_prototypes_and_nonfunction_scopes(self):
        source = '\n'.join([
            '// float fake() {',
            '/* } */ /* half4 hidden() { return 0; } */',
            '#define BODY(x) ' + '\\',
            '  float Macro(float x) {',
            'float prototype(float x);',
            'layout(binding=0) uniform Block { vec4 unused; };',
            'cbuffer Data : register(b0) { float4 v; };',
            'float real() {',
            '  // }',
            '  /* } { ',
            '     } */',
            '  const char* message = "} //";',
            '  return 0;',
            '}',
            'float unterminated() {'])
        rows = collect(source, *(line(n) for n in range(1, 16)))
        self.assertEqual([(r['name'], r['line'], r['last']) for r in rows],
                         [('real', 8, 14)])

    def test_same_line_ambiguous_boundaries_are_not_double_counted(self):
        source = ('float first() {\n'
                  '  return 1;\n'
                  '} float second() {\n'
                  '  return 2;\n'
                  '}\n'
                  'void a() {} void b() {}')
        rows = collect(source, line(2), line(3, 20), line(4, 3), line(6, 40))
        self.assertEqual([(r['name'], r['count']) for r in rows], [('first', 1), ('second', 3)])

    def test_source_identity_and_duplicate_entries(self):
        source = dict(file='D:/Shaders/角色/a.hlsl', text='float foo() { return 1; }')
        other = dict(file='D:/Shaders/场景/a.hlsl', text='float foo() { return 2; }')
        item = line(1, 3, file=r'd:\shaders\角色\a.hlsl')
        ops = dict(instructionLines=[item, item, line(1, 5, file='a.hlsl'),
                                     line(1, 4, file=other['file'])])
        rows = spans([source, source, other], ops)
        self.assertEqual([(r['file'], r['count']) for r in rows],
                         [(source['file'], 3), (other['file'], 4)])

    def test_missing_and_unattributable_lines(self):
        source = '[numthreads(8, 8, 1)]\nvoid CSMain(uint3 id : SV_DispatchThreadID) {}'
        self.assertEqual(collect(source), [])
        self.assertEqual(collect(source, line(0), line(1), line(3), line(2, 0)), [])
        self.assertEqual(collect(source, line(2))[0]['name'], 'CSMain')
        self.assertEqual(collect('TEMPLATE_2_REAL(PositivePow, x, y, return pow(x, y))', line(1)), [])


if __name__ == '__main__':
    unittest.main()
