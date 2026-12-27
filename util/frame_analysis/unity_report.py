"""Shared, display-only Unity tables for the interactive and Markdown reports."""
from pathlib import PureWindowsPath
from urllib.parse import quote

from unity_compare import _amd_metrics


_PATHS = (('total_cycles', '总周期'), ('shortest_path_cycles', '最短路径'),
          ('longest_path_cycles', '最长路径'))
_PIPES = (('arith_total', 'A'), ('load_store', 'LS'), ('varying', 'V'), ('texture', 'T'),
          ('arith_fma', 'FMA'), ('arith_cvt', 'CVT'), ('arith_sfu', 'SFU'))
_PIPE_NAMES = ('算术 (A)', '访存 (LS)', '插值 (V)', '采样 (T)', '融合乘加 (FMA)', '类型转换 (CVT)', '特殊函数 (SFU)')
_METRICS = dict(moduleOps='模块指令', functionOps='函数体指令', imageOps87to99='图像操作',
                work_registers_used='工作寄存器', uniform_registers_used='Uniform 寄存器',
                stack_spill_bytes='寄存器溢出 B', thread_occupancy='线程占用 %',
                fp16_arithmetic='FP16 %', stack_size='栈大小 B', shared_storage_size='共享内存 B',
                amdISA='AMD ISA 指令', amdSGPR='SGPR', amdVGPR='VGPR', amdSGPRSpills='SGPR 溢出',
                amdVGPRSpills='VGPR 溢出', amdLDSBytes='LDS B', amdScratchBytes='Scratch B',
                amdISABytes='AMD ISA B')
for _prefix, (_, _path) in zip(('total', 'shortest', 'longest'), _PATHS):
    for (_field, _), _name in zip(_PIPES, _PIPE_NAMES):
        _METRICS[_prefix + '.' + _field] = _path + ' · ' + _name
_FLAGS = (('has_uniform_computation', 'Uniform 计算'), ('has_side_effects', '副作用'),
          ('modifies_coverage', '修改覆盖率'), ('uses_late_zs_test', '延迟深度模板测试'),
          ('uses_late_zs_update', '延迟深度模板写入'), ('reads_color_buffer', '读取颜色缓冲'))
_STATUS = dict(matched='已匹配', added='仅本次样本', removed='仅基准样本', unavailable='数据缺失',
               incompatible='不可比', ok='成功', compiled='已编译待拆解',
               error='失败')
_FINGERPRINT = '产物指纹（SHA-256前12位）'
_CATEGORIES = dict(aluFloat='浮点 (ALU Float)', aluHalf='半精度 (ALU Half)',
                   aluInteger='整数 (ALU Integer)', aluBoolean='布尔 (ALU Boolean)',
                   aluComplex='复杂运算 (ALU Complex)', aluInputInterpolation='输入 / 插值 (Input)',
                   memorySample='纹理采样 (Sample)', memoryStore='写入 (Store)',
                   memoryLoad='读取 (Load)', controlFlow='控制流 (Flow)', other='其他 (Other)')
CATEGORY_NOTE = ('按 SPIR-V 静态指令占比降序排列。类别占比以该模块的分类总数为分母。'
                 '各指令按一条计数，无法据此推算硬件耗时或等待周期。')
LINE_NOTE = ('行占比以整个模块的函数体指令数为分母，分类明细括号内的百分比以该行指令数为分母。'
             '只列出带文件和行号的映射，未映射的指令仍计入分母。编译产物中的行号可能对应生成代码。')
_CYCLES_NOTE = ('周期来自目标 Mali 的静态估算，不能相加或换算为手机 GPU 毫秒。'
                'A 算术，LS 访存，V 插值，T 纹理。FMA 乘加、CVT 转换、SFU 特殊函数属于算术细分。'
                '加粗表示编译器报告的瓶颈，可能并列。破折号表示没有估算值。')


def _links(**files):
    links = {}
    for label, path in files.items():
        if not path:
            continue
        path = str(path).replace('\\', '/')
        if ':' in path or any(p in ('', '.', '..') for p in path.split('/')):
            continue
        links[label] = quote(path)
    return links


def _cycles(variant):
    for key, label in _PATHS:
        path = (variant.get('pipelines') or {}).get(key) or {}
        numbers = dict(path.get('byPipeline') or {})
        numbers.setdefault('arith_total', numbers.get('arithmetic'))
        bound = set(path.get('boundPipelines') or [])
        if 'arithmetic' in bound:
            bound.add('arith_total')
        cells, names = [], []
        for field, abbreviation in _PIPES:
            value = numbers.get(field)
            if type(value) not in (int, float):
                value = None
            elif field in bound:
                names.append(abbreviation)
            cells.append(value)
        yield [label] + cells + [' + '.join(names) or None]


def _diagnosis(tool):
    if not tool or tool.get('status') == 'ok':
        return ''
    return tool.get('diagnosis') or tool.get('reason') or tool.get('diagnostic') or tool.get('status')


def _section(title, note, columns, rows, filters=(), links=False, bound=False):
    return dict(title=title, note=note, columns=columns, rows=rows,
                filters=[columns.index(name) for name in filters], links=links, bound=bound)


def _counts(categories):
    for key, count in sorted((categories or {}).items(), key=lambda item: -(item[1] or 0)):
        if key != 'wait' and count and count > 0:
            yield _CATEGORIES.get(key, key), count


def add_instruction_rows(ops, prefix, categories, locations):
    """Share denominators and labels between Unity exports and the RDC Markdown tables."""
    counts = list(_counts(ops.get('instructionCategories')))
    total = ops.get('instructionCategoryTotal') or sum(n for _, n in counts)
    body = ops.get('functionOps')
    if total:
        for label, count in counts:
            categories.append(prefix + [label, count, total, 100.0 * count / total])
    mapped = 0
    for loc in ops.get('instructionLines') or []:
        count = loc.get('count')
        if not (count and count > 0 and loc.get('file') and (loc.get('line') or 0) > 0):
            continue
        mapped += count
        mix = ' · '.join('{} {} ({:.2f}%)'.format(label, n, 100.0 * n / count)
                         for label, n in _counts(loc.get('categories')))
        locations.append(prefix + [loc['file'], loc['line'], count,
                                   100.0 * count / body if body else None, mix or None])
    return mapped or None


def build(unity):
    """Keep row ids stable across tables and both formats, even after sorting in HTML."""
    overview, compiled, registers, cycles, amd, diagnoses, differences = [], [], [], [], [], [], []
    properties = []
    entries = {}
    entry_context = {}
    for message in unity.get('warnings', []):
        diagnoses.append([None, None, 'Unity', message])
    for index, src in enumerate(unity.get('sources', []), 1):
        file = src.get('file') or ''
        name = '{} · {}'.format(index, PureWindowsPath(file).name)
        rows = src.get('rows', [])
        hashes = set(row.get('sha256') for row in rows if row.get('sha256'))
        overview.append([name, src.get('name'), len(rows),
                         sum(r.get('status') == 'ok' for r in rows), len(hashes),
                         (src.get('sha256') or '')[:12], file])
        for key, label in [('errors', '错误'), ('warnings', '警告'), ('unresolvedIncludes', '未解析的 include')]:
            for message in src.get(key, []):
                diagnoses.append([name, None, label, message])
        for row in rows:
            rid = len(compiled) + 1
            keys = row.get('keywords') or []
            if not isinstance(keys, str):
                keys = ' '.join(keys)
            kernel = row.get('kernel')
            identity = [rid, name, None if kernel else row.get('lod'), kernel or row.get('pass'),
                        row.get('stage'), keys or '∅']
            ops, mali, rga = (row.get(k) or {} for k in ('ops', 'mali', 'rga'))
            core = row.get('core')
            asic = rga.get('core') or row.get('asic')
            status = row.get('status')
            ok = status == 'ok'
            if ok and row.get('sha256') and ops.get('functionOps') is not None:
                # A second Mali target, keyword or pass can reuse the same compiled shader.
                key = (row.get('backend'), row.get('stage'), row.get('entry'), row['sha256'])
                entries.setdefault(key, (ops, []))[1].append(str(rid))
                context = entry_context.setdefault(key, {'files': [], 'lods': [], 'passes': []})
                for field, value in (
                        ('files', name),
                        ('lods', None if kernel else row.get('lod')),
                        ('passes', kernel or row.get('pass') or '<Unnamed Pass>')):
                    if value is not None:
                        value = str(value)
                        if value not in context[field]:
                            context[field].append(value)
            compiled.append(identity + [row.get('backend'), _STATUS.get(status, status),
                            row.get('entry'), core, asic, ops.get('moduleOps'),
                            ops.get('functionOps'), ops.get('imageOps87to99'), ops.get('source'),
                            row.get('sub'), row.get('passIndex'), row.get('passOrdinal'),
                            (row.get('sha256') or '')[:12], _links(**{'产物': row.get('file')})])
            for label, msg in [('编译', row.get('error')), ('警告', row.get('warnings')),
                               ('指令统计', ops.get('unavailable')), ('Mali', _diagnosis(mali)),
                               ('RGA', _diagnosis(rga))]:
                if msg:
                    diagnoses.append([name, rid, label, msg])
            for shader in (mali.get('data') or {}).get('shaders', []):
                for field in ('errors', 'warnings'):
                    for msg in shader.get(field, []):
                        diagnoses.append([name, rid, 'Mali', msg])
                if not ok or mali.get('status') != 'ok':
                    continue
                for variant in shader.get('variants', []):
                    target = identity + [shader.get('core') or core, variant.get('name')]
                    props = variant.get('properties') or {}
                    properties.append(target + [shader.get('architecture'), shader.get('revision')] +
                                      [{True: '是', False: '否'}.get(props.get(k)) for k, _ in _FLAGS])
                    registers.append(target + [props.get(k) for k in (
                        'work_registers_used', 'uniform_registers_used', 'stack_spill_bytes',
                        'thread_occupancy', 'fp16_arithmetic')] + [_links(MOC=mali.get('report'))])
                    for path in _cycles(variant):
                        cycles.append(target + path)
            if ok and rga.get('status') == 'ok':
                values = _amd_metrics(rga, asic or '')
                artifacts = rga.get('artifacts') or {}
                amd.append(identity + [asic] + [values.get(k) for k in (
                    'amdISA', 'amdSGPR', 'amdVGPR', 'amdSGPRSpills', 'amdVGPRSpills',
                    'amdLDSBytes', 'amdScratchBytes')] +
                    [_links(ISA=artifacts.get('isa'), CSV=artifacts.get('statistics'))])

    pairs = unity.get('comparisons', [])
    files = {pair.get(side) for pair in pairs for side in ('before', 'after') if pair.get(side)}
    basenames = {}
    for file in files:
        basenames.setdefault(PureWindowsPath(file).name.lower(), []).append(file)

    def short_name(file):
        if not file:
            return None
        name = PureWindowsPath(file).name
        return name if len(basenames[name.lower()]) == 1 else file

    changes = 0
    for pair in pairs:
        status = pair.get('status')
        prefix = [short_name(pair.get('before')), short_name(pair.get('after')), pair.get('key')]
        metrics = pair.get('metrics') if status == 'matched' else None
        if metrics:
            for field, values in metrics.items():
                before, after, delta = values['before'], values['after'], values['delta']
                changes += int(delta != 0)
                direction = '增加' if delta > 0 else '减少' if delta < 0 else '相同'
                differences.append(prefix + [direction, _METRICS.get(field, field), before, after,
                                              delta, round(100.0 * delta / before, 2) if before else None])
        else:
            differences.append(prefix + [_STATUS.get(status, status)] + [None] * 5)
    differences.sort(key=lambda r: r[3] == '相同')

    base = ['编号', '文件', 'LOD', 'Pass / Kernel', '阶段', '关键词']
    targets = base + ['Mali', '变体']
    shader = [_FINGERPRINT, '来源文件', 'LOD', 'Pass / Kernel', '阶段', '入口']
    ranks, categories, locations = [], [], []
    total = sum(ops['functionOps'] for ops, _ in entries.values())
    for key, (ops, ids) in entries.items():
        backend, stage, entry, sha = key
        context = entry_context.get(key, {})
        prefix = [sha[:12],
                  ' / '.join(context.get('files') or []) or '—',
                  ' / '.join(context.get('lods') or []) or '—',
                  ' / '.join(context.get('passes') or []) or '—',
                  stage, entry]
        mapped = add_instruction_rows(ops, prefix, categories, locations)
        count = ops['functionOps']
        ranks.append(prefix + [backend, count, 100.0 * count / total if total else None,
                               mapped, ', '.join(ids)])
    ranks.sort(key=lambda row: -(row[-4] or 0))
    stage_index = len(shader) - 2
    entry_index = len(shader) - 1
    categories.sort(key=lambda row: (-row[-1], -row[-3], row[0], row[stage_index]))
    locations.sort(key=lambda row: (-(row[-2] if row[-2] is not None else -1),
                                    row[0], row[stage_index], row[entry_index]))
    sections = [
        _section('Unity 源码分析', 'Unity {} · Android。每行对应一个阶段、关键词组合与分析目标。'
                 '同一编译产物可能对应多个目标，不能按行数推算打包变体数。'.format(
                     unity.get('editorVersion') or '版本未知'),
                 ['文件', 'Shader', '记录', '编译成功', '去重产物', '源码指纹', '源码路径'], overview),
        _section('分析诊断', '用编号关联下方的编译记录。', ['文件', '编号', '来源', '信息'],
                 diagnoses, ['来源']),
        _section('Unity 修改前后对比', '{} 项数值有变化，{} 条记录未匹配。差值为修改后减去修改前，'
                 '基准为零时不计算变化率。增减仅表示静态指标变化，不能直接推断耗时。'
                 '仅一侧有样本时请核对 LOD、Pass、阶段和变体筛选范围。'.format(
                     changes, sum(p.get('status') != 'matched' for p in pairs)),
                 ['基准文件', '当前文件', '匹配条件', '状态', '指标', '修改前', '修改后', '差值', '变化率 %'],
                 differences, ['当前文件', '状态', '指标']),
        _section('Unity 编译记录', 'Vulkan 直接统计 SPIR-V，GLES3 统计经 glslang 转换的 SPIR-V。'
                 '图像操作对应操作码 87–99。'
                 '编号在本报告内唯一，SubShader、Pass 和同名序号从 0 开始。',
                 base + ['后端', '编译', '入口', 'Mali', 'AMD', '模块', '函数体', '图像操作', '统计来源',
                         'SubShader', 'Pass 索引', '同名序号', _FINGERPRINT],
                 compiled, ['文件', 'LOD', '阶段', '后端', '编译'], links=True),
        _section('Unity Shader 静态排行', '按后端、阶段、入口和完整产物指纹去重。表中直接显示来源文件、LOD 和 Pass / Kernel，'
                 '多个编译记录共用同一产物时用“ / ”合并。静态占比按各入口的模块函数体指令数计算，'
                 '多入口模块会按入口重复计入。编译编号对应上表。无行号映射时，已映射列显示破折号。',
                 shader + ['后端', '函数体指令', '静态占比 %', '已映射指令', '编译编号'],
                 ranks, ['阶段', '后端']),
        _section('Unity Shader 指令类别', CATEGORY_NOTE,
                 shader + ['类别', '指令数', '分类总数', '类别占比 %'], categories, ['阶段', '类别']),
        _section('Unity Shader 源码行明细', LINE_NOTE,
                 shader + ['源文件', '行号', '指令数', '行占比 %', '行内分类'], locations, ['阶段', '源文件']),
        _section('Mali 流水线周期', _CYCLES_NOTE,
                 targets + ['路径'] + list(_PIPE_NAMES) + ['瓶颈 (Bound)'],
                 cycles, ['文件', 'LOD', '阶段', 'Mali', '路径'], bound=True),
        _section('Mali 寄存器与占用', '点击 MOC 查看原始编译器 JSON。',
                 targets + ['工作寄存器', 'Uniform 寄存器', '寄存器溢出 B', '线程占用 %', 'FP16 %'],
                 registers, ['文件', 'LOD', '阶段', 'Mali'], links=True),
        _section('Mali 着色器属性', '仅展示编译器可见的属性。破折号表示该属性未报告。',
                 targets + ['架构', '版本'] + [name for _, name in _FLAGS],
                 properties, ['文件', 'LOD', '阶段', 'Mali']),
        _section('AMD 离线编译', 'ISA 与资源统计仅适用于表中的目标 ASIC。多核对照时相同产物的 AMD 结果可能重复。',
                 base + ['ASIC', 'ISA 指令', 'SGPR', 'VGPR', 'SGPR 溢出', 'VGPR 溢出', 'LDS B', 'Scratch B'],
                 amd, ['文件', 'LOD', '阶段', 'ASIC'], links=True)]
    return [s for s in sections if s['rows']]
