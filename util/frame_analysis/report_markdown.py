"""Portable Markdown companion to the interactive BreadFrames report."""
from pathlib import Path
from urllib.parse import quote

from unity_report import CATEGORY_NOTE, LINE_NOTE, add_instruction_rows


def text(value):
    if value is None:
        return '—'
    value = ' '.join(str(value).split())
    return ''.join('&#{};'.format(ord(c)) if c in '&<>|[]`*\\' else c for c in value)


def number(value, digits=2):
    return '—' if value is None else ('%.*f' % (digits, value)).rstrip('0').rstrip('.')


def table(lines, labels, rows):
    lines.extend(['| ' + ' | '.join(labels) + ' |', '|' + '---|' * len(labels)])
    for row in rows:
        lines.append('| ' + ' | '.join(map(str, row)) + ' |')
    lines.append('')


def frame_section(lines, frame, index):
    folder = frame['dir']
    shaders = list(frame['shaders'].values())
    static = frame.get('staticOnly')
    shaders.sort(key=lambda s: (-(s.get('drawPercent') or 0) if not static else 0,
                                -(s['ops'].get('functionOps') or 0)))
    lines.extend(['## {}. {}'.format(index, text(frame['label'])), '',
                  '文件 {} · API {} · 目标 {} · [帧数据]({}/frame.json)'.format(
                      text(Path(frame['file']).name), text(frame['driver']),
                      text(frame['target']), folder), ''])
    if static:
        lines.extend(['**仅离线分析**。共 {} 个 SPIR-V 入口。未回放，无法确认实际调用、材质绑定或 GPU 耗时。'.format(len(shaders)), ''])
    elif frame['target'] == 'thumbnail':
        lines.extend(['仅提取抓帧缩略图，未执行回放。', ''])
    else:
        lines.extend(['绘制 {} 次，计算调度 {} 次。共 {} 个着色器入口，{} 种实测阶段组合。'.format(
            frame.get('draws'), frame.get('dispatches'), len(shaders), len(frame['combinations'])), '',
            'GPU 计时覆盖 {}/{} 个事件，计时合计 {} ms。占比以有效绘制与调度计时之和为分母，不能用来推算帧率。'.format(
                frame['measured'], len(frame['events']), number(frame['gpuMs'], 6)), ''])
    for warning in frame.get('warnings', []):
        lines.extend(['> ' + text(warning), ''])
    preview = frame.get('output') or frame.get('thumbnail')
    if preview:
        lines.extend(['![{}]({}/{})'.format('回放输出' if frame.get('output') else '抓帧缩略图',
                                             folder, quote(preview)), ''])
    passes = sorted(frame['passes'].items(), key=lambda p: -(p[1].get('gpuMs') or 0))
    if passes:
        lines.extend(['### 渲染通道耗时', ''])
        top, timing = passes[0]
        if timing.get('gpuMs') is not None:
            lines.extend(['计时最高的通道是 **{}**，合计 {} ms，占有效计时的 {}%。'.format(
                text(top.split(' / ')[-1]), number(timing['gpuMs'], 6), number(timing['gpuPercent'])), ''])
        table(lines, ['通道', '事件', '有计时', 'GPU ms', '占比 %'],
              ((text(k), p['events'], p['measured'], number(p['gpuMs'], 6), number(p['gpuPercent']))
               for k, p in passes))
    if not shaders:
        return
    lines.extend(['### Shader 排行与着色器指令', '',
                  '点击指纹查看产物。关联耗时覆盖绑定该阶段的整次绘制或调度，跨阶段不可相加。'
                  '静态占比按各入口的模块函数体指令数计算，多入口模块会按入口重复计入。'
                  'GLSL 经 glslang 转换后统计。缺少行号映射时，已映射列显示破折号。', ''])
    durations = {e['eid']: e['gpuMs'] for e in frame.get('events', []) if e.get('gpuMs') is not None}
    total_body = sum(s['ops'].get('functionOps') or 0 for s in shaders)
    rows, variants, amd, failures = [], [], [], []
    categories, locations = [], []
    for s in shaders:
        ident = s['sha256'][:12]
        link = '[{}]({}/{})'.format(ident, folder, quote(s['file']))
        ops = s['ops']
        prefix = [ident, s['stage'], s['entry']]
        mapped = add_instruction_rows(ops, prefix, categories, locations)
        body = ops.get('functionOps')
        timed = [durations[eid] for eid in s.get('events', []) if eid in durations] if not static else []
        rows.append((link, text(s['stage']), text(s['entry']),
                     '—' if static else len(s['events']), '—' if static else len(timed),
                     number(sum(timed), 6) if timed else '—',
                     number(s.get('drawPercent'), 4) if timed else '—',
                     text(ops.get('moduleOps')), text(body), text(ops.get('imageOps87to99')),
                     number(100 * body / total_body, 4) if total_body and body is not None else '—',
                     text(mapped)))
        for key in ('mali', 'rga'):
            tool = s.get(key)
            if tool and tool['status'] != 'ok':
                reason = tool.get('diagnosis') or tool.get('reason') or tool['status']
                failures.append((ident, key.upper(), text(reason[:350])))
        m = s.get('mali', {})
        for sh in m.get('data', {}).get('shaders', []):
            for v in sh['variants']:
                p = v['properties']
                cycles = v['pipelines']['longest_path_cycles']['byPipeline']
                variants.append(('[{}]({}/mali/{})'.format(ident, folder, quote(m['report'])),
                    text(sh['core']), text(v['name']), text(p.get('work_registers_used')),
                    text(p.get('uniform_registers_used')), text(p.get('stack_spill_bytes')),
                    text(p.get('fp16_arithmetic'))) + tuple(number(cycles.get(k), 4) for k in
                        ('arith_total','load_store','varying','texture')))
        r = s.get('rga', {})
        if r.get('status') == 'ok':
            links = ['[{}]({}/rga/{})'.format(text(k), folder, quote(v))
                     for k,v in r['artifacts'].items()]
            amd.append((ident, text(r['core']), text(r['instructions']), ' · '.join(links)))
    table(lines, ['指纹', '阶段', '入口', '调用', '有效计时', '关联 GPU ms', '关联占比 %',
                  '模块', '函数体', '图像操作', '静态占比 %', '已映射指令'], rows)
    for title, note, labels, records, sort_by in (
            ('Shader 指令类别', CATEGORY_NOTE, ['类别', '指令数', '分类总数', '类别占比 %'], categories, -1),
            ('Shader 源码行明细', LINE_NOTE, ['源文件', '行号', '指令数', '行占比 %', '行内分类'], locations, -2)):
        if records:
            records.sort(key=lambda row: -row[sort_by])
            lines.extend(['### ' + title, '', note, ''])
            table(lines, ['指纹', '阶段', '入口'] + labels,
                  ([number(v, 4) if isinstance(v, float) else text(v) for v in row] for row in records))
    if variants:
        lines.extend(['### Mali 离线估算', '', '共 {} 条编译器变体记录。周期取最长路径，各流水线可并行。点击指纹查看 Arm 原始 JSON。'.format(len(variants)), ''])
        table(lines, ['指纹','GPU','变体','工作寄存器','Uniform 寄存器','溢出 B','FP16 %',
                      '算术周期','访存周期','插值周期','纹理周期'], variants)
    if amd:
        lines.extend(['### AMD 离线编译', '', '共 {} 条成功记录，ISA 指令数仅适用于所选 AMD 目标。'.format(len(amd)), ''])
        table(lines, ['指纹','ASIC','ISA 指令','原始文件'], amd)
    if failures:
        lines.extend(['### 未完成的静态分析', ''])
        table(lines, ['指纹','工具','诊断摘要'], failures)


def unity_section(lines, section):
    labels = section['columns']
    lines.extend(['## ' + text(section['title']), '', text(section['note']), ''])
    def rows():
        for row in section['rows']:
            bound = (row[-1] or '').split(' + ') if section['bound'] else ()
            values = []
            for label, value in zip(labels, row):
                cell = number(value, 6) if isinstance(value, float) else text(value)
                code = label.rsplit('(', 1)[-1].rstrip(')')
                values.append('**' + cell + '**' if code in bound else cell)
            if section['links']:
                values.append(' · '.join('[{}]({})'.format(text(k), v)
                                         for k, v in row[-1].items()) or '—')
            yield values
    table(lines, labels + (['文件链接'] if section['links'] else []), rows())


def write_markdown(root, data):
    lines = ['# BreadFrames 着色器与渲染性能报告', '',
             '[交互报告](index.html) · [完整数据](results.json)', '']
    for error in data.get('errors', []):
        lines.extend(['> 分析失败。' + text(error), ''])
    for pair in data.get('comparisons', []):
        delta = pair.get('image', {})
        ratio = delta.get('ratio')
        lines.extend(['## {} 与 {} 对比'.format(pair['a'], pair['b']), '',
            '状态 {}。变化像素占比 {}，匹配后有差异的事件 {} 个。'.format(text(pair['status']),
                '不可用' if ratio is None else number(100*ratio, 4)+'%',
                sum(bool(r['changes']) for r in pair['rows'])), ''])
    for i,frame in enumerate(data.get('frames', []),1):
        frame_section(lines, frame, i)
    for section in data.get('unityTables', []):
        unity_section(lines, section)
    for source in data.get('sources', []):
        lines.extend(['## Unity 变体估算 · ' + text(Path(source['file']).name), '',
                      '仅按显式 pragma 估算，未计入平台和构建裁剪。', ''])
        for i,group in enumerate(source['programs'],1):
            lines.append('- 程序 {} 共 {} 种组合'.format(i, text(group['count'])))
        lines.append('')
    (root/'report.md').write_text('\n'.join(lines), encoding='utf8')
