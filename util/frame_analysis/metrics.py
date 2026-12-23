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


# Numeric IDs from the SPIR-V core and GLSL.std.450 grammars. Each body
# instruction contributes to one bucket. Wait is a compatibility field only:
# barriers, atomics and group synchronization cannot measure hardware stalls.
_CATEGORIES = ('aluFloat', 'aluInputInterpolation', 'aluComplex', 'aluBoolean',
               'aluHalf', 'aluInteger', 'memorySample', 'memoryStore', 'memoryLoad',
               'controlFlow', 'other', 'wait')
# Sampling and gathering use the sampler. Fetch, read and write are separate.
_SAMPLE = {*range(87, 95), 96, 97, *range(305, 313), 314, 315, 4480, 4481, 4545}
_LOAD = {61, 95, 98, 227, 274, 276, 313, 320, 4457, 5302, 5359, 5367,
         5577, 5580, 5946, 6231, 6232, 6233, 6258}
# Copies and read-modify-write atomics are counted once, by their write effect.
_STORE = {62, 63, 64, 99, *range(228, 243), 259, 275, 277,
          318, 319, 4458, 5303, 5360, 5368, 5578, 5581,
          5614, 5615, 5947, 6035, 6235, 6259}
_TERMINATORS = {*range(249, 256), 4416, 4448, 4449, 5294, 5335, 5336}
_CONTROL = {57, 245, 246, 247, 5380} | _TERMINATORS
_BOOLEAN = {*range(154, 192), 261, 262, 316, *range(333, 337), 362, 363, 364}
_INTEGER = {109, 110, 113, 114, 118, 119, 126, 128, 130, 132, 134, 135, 137, 138,
            139, *range(149, 153), *range(194, 206), 264, 267, 268, 270, 271, 349,
            351, 353, 354, 356, 357, 359, 360, 361, *range(4450, 4456)}
_FLOAT = {111, 112, 115, 116, 127, 129, 131, 133, 136, *range(140, 149),
          *range(207, 216), 265, 266, 269, 350, 352, 355, 358}
_GLSL_INT = {5, 7, 38, 39, 41, 42, 44, 45, 47, 73, 74, 75}
_GLSL_FLOAT = {1, 2, 3, 4, 6, *range(8, 13), 35, 36, 37, 40, 43, 46, *range(48, 54),
               68, 70, 71, 79, 80, 81}
_GLSL_COMPLEX = {*range(13, 35), 66, 67, 69, 72}


def _category(op, blob, pos, size, extensions, half_types, varying_pointers):
    if op in _SAMPLE:
        return 'memorySample'
    if op == 61 and size >= 4 and struct.unpack_from('<I', blob, pos + 12)[0] in varying_pointers:
        return 'aluInputInterpolation'
    if op in _LOAD:
        return 'memoryLoad'
    if op in _STORE:
        return 'memoryStore'
    if op in _CONTROL:
        return 'controlFlow'
    if op in _BOOLEAN:
        return 'aluBoolean'
    if op in _INTEGER:
        return 'aluInteger'
    if op in (12, 4433):  # OpExtInst / OpExtInstWithForwardRefsKHR
        if size < 5:
            raise ValueError('Truncated SPIR-V extended instruction')
        library, code = struct.unpack_from('<II', blob, pos + 12)
        name = extensions.get(library, '')
        # Unknown sets (including non-semantic debug records) still count as
        # body instructions, but their IDs are unrelated to GLSL opcodes.
        if name != 'GLSL.std.450':
            return 'other'
        if code in (76, 77, 78):
            return 'aluInputInterpolation'
        if code in _GLSL_COMPLEX:
            return 'aluComplex'
        if code in _GLSL_INT:
            return 'aluInteger'
        if code not in _GLSL_FLOAT:
            return 'other'
    elif op not in _FLOAT:
        return 'other'
    if size > 1 and struct.unpack_from('<I', blob, pos + 4)[0] in half_types:
        return 'aluHalf'
    return 'aluFloat'


def spirv(blob, generated_glsl=False, stage=''):
    """Count the whole module, including functions not reached by a given entry."""
    if len(blob) < 20 or len(blob) % 4 or blob[:4] != b'\x03\x02#\x07':
        raise ValueError('Invalid SPIR-V header')
    pos, module, texture = 20, 0, 0
    in_function = False
    location = None
    strings, extensions, half_types = {}, {}, set()
    locations, flat_inputs, varying_pointers = set(), set(), set()
    categories = dict.fromkeys(_CATEGORIES, 0)
    lines = collections.defaultdict(lambda: dict.fromkeys(_CATEGORIES, 0))
    while pos < len(blob):
        op, size = struct.unpack_from('<HH', blob, pos)
        end = pos + size * 4
        if not size or end > len(blob):
            raise ValueError('Malformed SPIR-V instruction at {}'.format(pos))
        # For GLSL, omit only debug records added by our own -g switch.
        # A captured SPIR-V module always retains its full instruction count.
        if not generated_glsl or op not in (2, 7, 8, 317):
            module += 1
        if op in (7, 11):  # OpString / OpExtInstImport
            if size < 3:
                raise ValueError('Truncated SPIR-V string')
            ident = struct.unpack_from('<I', blob, pos + 4)[0]
            text, nul, _ = bytes(blob[pos + 8:end]).partition(b'\0')
            if not nul:
                raise ValueError('Unterminated SPIR-V string')
            table = strings if op == 7 else extensions
            table[ident] = text.decode('utf8', 'replace')
        elif op == 8:  # OpLine (file id, line, column)
            if size != 4:
                raise ValueError('Malformed SPIR-V OpLine')
            file_id, line = struct.unpack_from('<II', blob, pos + 4)
            filename = strings.get(file_id)
            location = (filename, line) if filename and line else None
        elif op == 317:  # OpNoLine
            if size != 1:
                raise ValueError('Malformed SPIR-V OpNoLine')
            location = None
        elif op in (22, 23, 24) and size >= 3:
            # Only an actual OpTypeFloat 16 or its vector/matrix constitutes
            # half arithmetic. RelaxedPrecision and 16-bit integers do not.
            ident, component = struct.unpack_from('<II', blob, pos + 4)
            if (component == 16 if op == 22 else component in half_types):
                half_types.add(ident)
        elif op == 71 and size >= 3 and stage == 'frag':
            target, decoration = struct.unpack_from('<II', blob, pos + 4)
            if decoration == 30 and size >= 4:  # Location
                locations.add(target)
            elif decoration == 14:  # Flat
                flat_inputs.add(target)
        elif op == 59 and size >= 4 and not in_function:  # OpVariable Input
            # Non-flat fragment varyings are a static interpolation proxy.
            # Builtins and vertex attributes remain ordinary loads.
            ident, storage = struct.unpack_from('<II', blob, pos + 8)
            if storage == 1 and ident in locations and ident not in flat_inputs:
                varying_pointers.add(ident)
        elif op == 54:  # OpFunction
            if in_function:
                raise ValueError('Nested SPIR-V function')
            in_function = True
        elif op == 56:  # OpFunctionEnd
            in_function = False
            location = None
        elif in_function and op not in (0, 55, 248):  # Nop, parameter, label
            if varying_pointers and op in (65, 66, 67, 70, 83) and size >= 4:
                # Access chains and copies can propagate a varying pointer.
                result, base = struct.unpack_from('<II', blob, pos + 8)
                if base in varying_pointers:
                    varying_pointers.add(result)
            category = _category(op, blob, pos, size, extensions, half_types, varying_pointers)
            texture += int(87 <= op <= 99)  # Preserve this literal opcode range.
            categories[category] += 1
            if location:
                lines[location][category] += 1
            if op in _TERMINATORS:
                location = None
        pos = end
    if in_function:
        raise ValueError('Unclosed SPIR-V function')
    body = sum(categories.values())
    mapped = [dict(file=file, line=line, count=sum(counts.values()), categories=counts)
              for (file, line), counts in sorted(lines.items())]
    return dict(moduleOps=module, functionOps=body, imageOps87to99=texture,
                instructionCategories=categories, instructionCategoryTotal=body,
                instructionLines=mapped)


def instruction_count(blob, stage, encoding, compiler, unity_gles=False):
    if blob[:4] == b'\x03\x02#\x07':
        return dict(source='SPIR-V', **spirv(blob, stage=stage))
    if encoding != 'GLSL' or not compiler.is_file():
        return {'unavailable': encoding}
    # Never resolve includes from a capture against local user files.
    if re.search(rb'#\s*include|GL_GOOGLE_include_directive', blob):
        return {'unavailable': 'GLSL include'}
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / ('input.' + stage)
        src.write_bytes(blob.rstrip(b'\0'))
        out = Path(tmp) / 'module.spv'
        # Keep the generated GLSL filename stable for OpString / OpLine.
        cmd = [str(compiler), '-G', '-g', '--auto-map-bindings', '--auto-map-locations',
               '-o', str(out), src.name]
        source = 'GLSL → glslang -G SPIR-V'
        if unity_gles and re.search(rb'(?m)^\s*#version\s+300\s+es\b', blob):
            # glslang requires ES 3.1 to produce SPIR-V. This option applies
            # only to instruction counting. MOC receives Unity's original GLSL.
            cmd[1:1] = ['--glsl-version', '310es']
            source = 'GLSL ES 300 → glslang 310es -G SPIR-V'
        p = subprocess.run(cmd, cwd=tmp, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=30, creationflags=0x08000000)
        if p.returncode or not out.exists():
            return {'unavailable': p.stdout.decode('utf8', 'replace')[:500]}
        return dict(source=source, **spirv(out.read_bytes(), generated_glsl=True, stage=stage))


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
