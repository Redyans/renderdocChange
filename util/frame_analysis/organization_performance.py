"""Optional, offline comparison of two standalone Shader organization snapshots."""
import json
import sys
import tempfile
from pathlib import Path

import metrics
import shader_profile
from report_markdown import number, table, text
from unity_compare import _delta, _mali_metrics
from unity_report import _CATEGORIES, _METRICS, _cycles


_STAGES = {'vertex': 'vert', 'vert': 'vert', 'pixel': 'frag', 'fragment': 'frag',
           'frag': 'frag', 'compute': 'comp', 'comp': 'comp'}
_STATUS = {'ok': '已完成', 'partial': '部分可比', 'unavailable': '无可比数据'}


def _sample(source, stage, language, root, label, notes):
    raw = source.read_bytes()
    result = dict(file=source.name, sha256=metrics.digest(raw), ops={}, variants=[])
    if language != 'glsl':
        return result
    # Keep compiler outputs out of the editor workspace. Reuse the viewer's include
    # checks, timeouts and installed compiler settings, never paths from the job.
    with tempfile.TemporaryDirectory(prefix='bread-compare-') as folder:
        shader = Path(folder) / ('input.' + stage)
        shader.write_bytes(raw)
        request = shader.with_name('request.json')
        request.write_text(json.dumps(dict(source=str(shader), stage=stage, entry='main',
                                           api='OpenGL ES', encoding='GLSL')), encoding='utf8')
        try:
            data = shader_profile.profile(request, root)
        except ValueError as exc:
            notes.append('{} · {}'.format(label, exc))
            return result
    ops = data['ops']
    if 'functionOps' in ops:
        result['compiler'] = ops.get('source')
        result['ops'] = {k: ops.get(k) for k in ('functionOps', 'moduleOps', 'imageOps87to99')}
        result['ops'].update((k, v) for k, v in ops.get('instructionCategories', {}).items()
                             if k != 'wait')
    else:
        reason = ops.get('unavailable')
        if reason == 'GLSL':
            reason = '未找到 glslang.exe'
        notes.append('{} · SPIR-V · {}'.format(label, reason or '指令统计不可用'))
    mali = data['mali']
    shaders = mali.get('data', {}).get('shaders', [])
    if mali['status'] != 'ok':
        errors = [str(error) for shader in shaders for error in shader.get('errors', [])]
        reason = mali.get('reason') or ' '.join(errors) or mali.get('diagnostic') or mali['status']
        notes.append('{} · Mali · {}'.format(label, str(reason)[:600]))
        return result
    for shader in shaders:
        for variant in shader.get('variants', []):
            result['variants'].append(dict(
                core=shader.get('core'), revision=shader.get('revision'), name=variant.get('name'),
                metrics=_mali_metrics(variant),
                bound={row[0]: row[-1] for row in _cycles(variant)}))
    return result


def _differences(before, after):
    values = _delta(before, after)
    for row in values.values():
        row['percent'] = 100.0 * row['delta'] / row['before'] if row['before'] else None
    return values


def _index(sample):
    variants = {}
    for item in sample['variants']:
        key = (item['core'], item['revision'], item['name'])
        # A duplicate target is ambiguous. Never match variants by list position.
        variants[key] = item if key[0] and key not in variants else None
    return variants


def compare(before, after, stage, language, root):
    notes = []
    if language != 'glsl':
        notes.append('仅支持独立 GLSL 源码。其他语言需要对应的编译环境，未进行估算。')
    old = _sample(before, stage, language, root, '修改前', notes)
    new = _sample(after, stage, language, root, '修改后', notes)
    instructions = {}
    if old.get('compiler') == new.get('compiler'):
        instructions = _differences(old['ops'], new['ops'])
    else:
        notes.append('缺少同一编译方式的两份 SPIR-V 统计。')
    left, right = _index(old), _index(new)
    mali = []
    for key, a in left.items():
        b = right.get(key)
        if a and b:
            values = _differences(a['metrics'], b['metrics'])
            if values:
                mali.append(dict(core=a['core'], revision=a['revision'], name=a['name'],
                                 beforeBound=a['bound'], afterBound=b['bound'], metrics=values))
    if len(mali) != len(set(left) | set(right)):
        notes.append('部分 Mali 数据缺失或无法唯一匹配目标核心、修订版和变体，已跳过。')
    status = 'unavailable'
    if instructions or mali:
        status = 'ok' if instructions and mali and not notes else 'partial'
    return dict(status=status, stage=stage, language=language, before=old, after=new,
                instructions=instructions, mali=mali, notes=notes)


def _table(lines, values):
    rows = []
    for key, row in values.items():
        name = _METRICS.get(key, _CATEGORIES.get(key, key))
        rows.append([text(name), number(row['before'], 6), number(row['after'], 6),
                     number(row['delta'], 6), number(row['percent'])])
    table(lines, ['指标', '修改前', '修改后', '差值', '变化 %'], rows)


def markdown(report):
    lines = ['# Shader 修改前后静态对比', '',
             '{} · {} · {}'.format(text(report['language']), report['stage'], _STATUS[report['status']]),
             '', '差值为修改后减去修改前。基准为零时不计算百分比。'
             '静态指令和估算周期不代表手机 GPU 耗时，也无法验证画面是否一致。', '']
    for label, key in [('修改前', 'before'), ('修改后', 'after')]:
        sample = report[key]
        lines.extend(['{} · {} · SHA-256 `{}`'.format(label, text(sample['file']), sample['sha256']), ''])
    for note in report['notes']:
        lines.extend(['> ' + text(note), ''])
    if report['instructions']:
        lines.extend(['## SPIR-V 静态指令', '', text(report['before']['compiler']),
                      '', '分类只统计函数体指令。模块指令含声明等，不能等同于 GPU 原生 ISA 指令。', ''])
        _table(lines, report['instructions'])
    for item in report['mali']:
        lines.extend(['## Mali Offline Compiler · {} · {} · {}'.format(
            text(item['core']), text(item['revision']), text(item['name'])), '',
            '各流水线可并行，周期不可相加。瓶颈单元由编译器报告。', ''])
        table(lines, ['路径', '修改前瓶颈', '修改后瓶颈'],
              ([path, text(value), text(item['afterBound'].get(path))]
               for path, value in item['beforeBound'].items()))
        _table(lines, item['metrics'])
    return '\n'.join(lines)


def run(request, root=None):
    try:
        request = Path(request).resolve()
        job = json.loads(request.read_text(encoding='utf-8-sig'))
        if not isinstance(job, dict) or not all(isinstance(job.get(k), str) and job[k].strip()
                                               for k in ('before', 'after', 'out', 'stage')):
            raise ValueError('Expected before, after, stage and out')
        before, after, out = (request.parent / job[k] for k in ('before', 'after', 'out'))
        stage = _STAGES[job['stage'].strip().lower()]
        language = str(job.get('language') or before.suffix[1:]).strip().lower()
        if language in ('vert', 'frag', 'comp'):
            language = 'glsl'
        out.mkdir(parents=True, exist_ok=True)
        targets = [out / name for name in ('performance.md', 'performance.json')]
        for target in targets:
            if target.exists() and any(target.samefile(p) for p in (before, after, request)):
                raise ValueError('Report would overwrite an input')
        data = compare(before, after, stage, language, root or Path(__file__).resolve().parent)
        # Publish JSON last so the caller can use it as the completion signal.
        with tempfile.TemporaryDirectory(dir=str(out)) as temp:
            for target, content in zip(targets, (markdown(data), json.dumps(
                    data, indent=2, allow_nan=False, ensure_ascii=False))):
                path = Path(temp) / target.name
                path.write_text(content, encoding='utf8')
                path.replace(target)
        return 0
    except (OSError, KeyError, ValueError, TypeError) as exc:
        print('Shader comparison failed: {}'.format(exc), file=sys.stderr)
        return 1
