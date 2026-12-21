"""Metrics with explicit scope. No API handles or replay state are cached across captures."""
import collections
import hashlib
import itertools
import re
import struct
import subprocess
import tempfile
from pathlib import Path


def digest(blob):
    return hashlib.sha256(blob).hexdigest()


def spirv(blob):
    if len(blob) < 20 or len(blob) % 4 or blob[:4] != b'\x03\x02#\x07':
        raise ValueError('Invalid SPIR-V header')
    pos, module, body, texture = 20, 0, 0, 0
    in_function = False
    while pos < len(blob):
        op, size = struct.unpack_from('<HH', blob, pos)
        if not size or pos + size * 4 > len(blob):
            raise ValueError('Malformed SPIR-V instruction at {}'.format(pos))
        module += 1
        if op == 56:
            in_function = False
        if in_function and op not in (0, 8, 55, 248, 317):
            body += 1
            texture += int(87 <= op <= 99)
        if op == 54:
            in_function = True
        pos += size * 4
    if in_function:
        raise ValueError('Unclosed SPIR-V function')
    return dict(moduleOps=module, functionOps=body, imageOps87to99=texture)


def instruction_count(blob, stage, encoding, compiler):
    if blob[:4] == b'\x03\x02#\x07':
        return dict(source='SPIR-V', **spirv(blob))
    if encoding != 'GLSL' or not compiler.is_file():
        return {'unavailable': encoding}
    # Never resolve includes from a capture against local user files.
    if re.search(rb'#\s*include|GL_GOOGLE_include_directive', blob):
        return {'unavailable': 'GLSL include'}
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / ('input.' + stage)
        src.write_bytes(blob.rstrip(b'\0'))
        out = Path(tmp) / 'module.spv'
        cmd = [str(compiler), '-G', '--auto-map-bindings', '--auto-map-locations',
               '-o', str(out), str(src)]
        p = subprocess.run(cmd, cwd=tmp, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=30, creationflags=0x08000000)
        if p.returncode or not out.exists():
            return {'unavailable': p.stdout.decode('utf8', 'replace')[:500]}
        return dict(source='GLSL → glslang -G SPIR-V', **spirv(out.read_bytes()))


def defines(src):
    return sorted(set(re.findall(r'^\s*#\s*define\s+([A-Za-z_]\w*(?:[ \t]+[\w.+-]+)?)',
                                 src, re.M)))


def variant_groups(source, limit=256):
    """Count explicit Unity pragma groups by program. Excludes engine-generated permutations."""
    source = re.sub(r'/\*.*?\*/|//[^\n]*', '', source.replace('\\\n', ''), flags=re.S)
    shared = '\n'.join(re.findall(r'\b(?:HLSL|CG)INCLUDE\b(.*?)\bEND(?:HLSL|CG)\b', source, re.S))
    programs = re.findall(r'\b(?:HLSL|CG)PROGRAM\b(.*?)\bEND(?:HLSL|CG)\b', source, re.S) or [source]
    result = []
    for program in programs:
        groups, skip, ignored = [], set(), []
        for pragma in re.findall(r'^\s*#\s*pragma\s+([^\n]+)', shared + '\n' + program, re.M):
            fields = pragma.split()
            if not fields:
                continue
            name, options = fields[0], fields[1:]
            if name == 'skip_variants':
                skip.update(options)
            elif re.fullmatch(r'(multi_compile|shader_feature)(?:_local)?(?:_(vertex|fragment|hull|domain|geometry|raytracing))?', name) and options:
                if name.startswith('shader_feature') and len(options) == 1:
                    options.insert(0, '_')
                groups.append((name, list(dict.fromkeys('_' if not s.strip('_') else s for s in options))))
            elif name.startswith(('multi_compile', 'shader_feature')):
                ignored.append(pragma)
        n = 1
        choices = []
        for name, options in groups:
            choices.append([v for v in options if v not in skip])
            n *= len(choices[-1])
        examples = [' '.join(sorted(set(c) - {'_'})) or '∅'
                    for c in itertools.islice(itertools.product(*choices), limit)]
        result.append(dict(groups=groups, skipped=sorted(skip), excluded=ignored, count=str(n),
                           combinations=examples, truncated=n > limit))
    return result


def statistics(frame):
    draws = frame['events']
    valid = [d for d in draws if d.get('gpuMs') is not None]
    total = sum(d['gpuMs'] for d in valid)
    variants, passes = {}, {}
    for d in draws:
        d['gpuPercent'] = 100 * d['gpuMs'] / total if total and d.get('gpuMs') is not None else None
        combo = '|'.join(k + ':' + v for k, v in sorted(d['shaders'].items()))
        d['combo'] = combo
        for group, key in [(passes, d['pass']), (variants, combo)]:
            if not key:
                continue
            row = group.setdefault(key, dict(events=0, measured=0, gpuMs=None, gpuPercent=None))
            row['events'] += 1
            if d['gpuPercent'] is not None:
                row['measured'] += 1
                for metric in ['gpuMs', 'gpuPercent']:
                    row[metric] = (row[metric] or 0) + d[metric]
    frame.update(combinations=variants, passes=passes, measured=len(valid), gpuMs=total or None)


def align(base, cur):
    # Order is only used within a pass. Prefer unique exact shader+geometry keys.
    def key(e):
        # A quality tier can swap URP renderers. Keep the camera and pass names and flag
        # the changed parent path in the result, even when draw geometry is identical.
        path = re.sub(r'(?<= / )ScriptableRenderer\.Execute: [^/]+ / ', '', e['pass'])
        return (path, e['kind'])
    def detail(e):
        return key(e) + (e['combo'], e['indices'], e['instances'], e['topology'])
    a = base['events']
    b = cur['events']
    left, right = collections.Counter(map(detail, a)), collections.Counter(map(detail, b))
    matches = {detail(e): i for i, e in enumerate(b)
               if e['combo'] and left[detail(e)] == right[detail(e)] == 1}
    rest = collections.defaultdict(collections.deque)
    for i, e in enumerate(b):
        if detail(e) not in matches:
            rest[key(e)].append(i)
    used = set()
    for e in a:
        j = matches.get(detail(e))
        how = 'pass+shader+geometry'
        if j is None and rest[key(e)]:
            j, how = rest[key(e)].popleft(), 'pass+order'
        if j is None:
            yield e, None, 'removed'
        else:
            used.add(j)
            if e['pass'] != b[j]['pass']:
                how += ' (renderer changed)'
            yield e, b[j], how
    for j, e in enumerate(b):
        if j not in used:
            yield None, e, 'added'


def compare(a, b):
    rows = []
    for old, new, mode in align(a, b):
        item = dict(a=old and old['eid'], b=new and new['eid'], match=mode,
                    label=(new or old)['pass'], changes={})
        if old and new:
            for field in ['pass','combo', 'indices', 'instances', 'topology', 'outputs', 'dispatch']:
                if old.get(field) != new.get(field):
                    item['changes'][field] = [old.get(field), new.get(field)]
            for field in ['parameters', 'textures']:
                l, r = old[field], new[field]
                for name in sorted(set(l) | set(r)):
                    if l.get(name) != r.get(name):
                        item['changes'][field + '.' + name] = [l.get(name), r.get(name)]
            if old.get('gpuMs') is not None and new.get('gpuMs') is not None:
                item['deltaMs'] = new['gpuMs'] - old['gpuMs']
        rows.append(item)
    return rows
