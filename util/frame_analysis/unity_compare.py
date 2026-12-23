"""Pair compiled Unity shader variants by identity, not compilation order."""
import csv
import math
import ntpath
from collections import defaultdict


_REGISTERS = ('work_registers_used', 'uniform_registers_used', 'stack_spill_bytes',
              'thread_occupancy', 'fp16_arithmetic', 'stack_size', 'shared_storage_size')
_CYCLES = (('total', 'total_cycles'), ('shortest', 'shortest_path_cycles'),
           ('longest', 'longest_path_cycles'))
_AMD = {'USED_SGPRS': 'amdSGPR', 'USED_VGPRS': 'amdVGPR', 'SGPR_SPILLS': 'amdSGPRSpills',
        'VGPR_SPILLS': 'amdVGPRSpills', 'USED_LDS_BYTES': 'amdLDSBytes',
        'SCRATCH_MEM': 'amdScratchBytes', 'ISA_SIZE': 'amdISABytes'}


def _mali_metrics(variant):
    props = variant.get('properties') or {}
    metrics = {k: props[k] for k in _REGISTERS if k in props}
    for label, field in _CYCLES:
        cycles = (variant.get('pipelines') or {}).get(field) or {}
        for pipeline, value in (cycles.get('byPipeline') or {}).items():
            metrics[label + '.' + pipeline] = value
    return metrics


def _amd_metrics(rga, asic):
    metrics = {'amdISA': rga.get('instructions')}
    for record in csv.DictReader((rga.get('statistics') or '').splitlines()):
        record = {str(k).strip().upper(): v for k, v in record.items()}
        if (record.get('DEVICE') or '').strip().lower() != asic.lower():
            continue
        for key, name in _AMD.items():
            try:
                metrics[name] = int(record[key])
            except (TypeError, ValueError, KeyError):
                pass
        break
    return metrics


def _groups(source):
    # One compilation may be analyzed on several GPUs. Instructions and AMD metrics
    # repeated across Mali cores must not be summed or paired with a different ASIC.
    groups = {}
    for row in source.get('rows', []):
        keywords = row.get('keywords') or []
        if isinstance(keywords, str):
            keywords = keywords.split()
        identity = (row.get('lod'), row.get('pass'), row.get('passOrdinal'),
                    row.get('stage'), row.get('entry'), row.get('kernel', ''),
                    tuple(sorted(set(keywords))), row.get('backend'))
        targets = groups.setdefault(identity, {})

        def add(kind, gpu, variant, values, compatible=True):
            key = (kind, gpu, variant)
            # Never guess which result was intended for conflicting duplicate keys.
            record = (row.get('sha256'), values) if compatible else None
            if key in targets and targets[key] != record:
                record = None
            targets[key] = record

        ok = row.get('status') == 'ok'
        ops = row.get('ops') or {}
        counts = ('moduleOps', 'functionOps', 'imageOps87to99')
        origin = ops.get('source') or ('GLSL → SPIR-V' if row.get('backend') == 'GLES3' else 'SPIR-V')
        add(origin, '', '', {k: ops.get(k) for k in counts} if ok else {})
        mali = row.get('mali') or {}
        core = row.get('core') or ''
        if core or mali:
            found = False
            if ok and mali.get('status') == 'ok':
                for shader in (mali.get('data') or {}).get('shaders', []):
                    actual = shader.get('core') or core
                    for var in shader.get('variants', []):
                        found = True
                        add('Mali', actual, var.get('name') or '', _mali_metrics(var),
                            bool(actual) and (not core or core == actual))
            if not found:
                add('Mali', core, None, {})
        rga = row.get('rga') or {}
        asic = row.get('asic') or ''
        if asic or rga:
            actual = rga.get('core') or asic
            if ok and rga.get('status') == 'ok':
                add('RGA', actual, '', _amd_metrics(rga, actual),
                    bool(actual) and (not asic or asic == actual))
            else:
                add('RGA', actual, '', {})
    return groups


def _delta(left, right):
    def numeric(n):
        return type(n) in (float, int) and math.isfinite(n)
    return {key: dict(before=a, after=right[key], delta=right[key]-a)
            for key, a in left.items() if numeric(a) and numeric(right.get(key))}


def _row(old, new, key, status, metrics=None):
    return dict(before=old.get('file', ''), after=new.get('file', ''), key=key,
                status=status, metrics=metrics or {})


def _compare_pair(old, new, same_editor):
    a, b = _groups(old), _groups(new)
    if not a or not b:
        return [_row(old, new, 'Unity', 'unavailable')]
    result = []
    identities = {key[:-1] for key in a} & {key[:-1] for key in b}
    # Unity cannot tell us the entry point when it fails to compile a pass.
    # Keep one unavailable record for that stage, even for multiple entry points.
    keys = list(dict.fromkeys(list(a) + list(b)))
    missing_entry = {key[:4] + key[5:] for key in keys if not key[4]}
    reported = set()
    for key in keys:
        lod, name, ordinal, stage, entry, kernel, keywords, backend = key
        scope = key[:4] + key[5:]
        location = ('Kernel ' + kernel if kernel else
                    'LOD {} / {}#{}'.format(lod, name, ordinal))
        label = '{} / {} {} / {} / {}'.format(
            location, stage, '—' if scope in missing_entry else entry, ' '.join(keywords) or '-', backend)
        if scope in missing_entry:
            if scope not in reported:
                result.append(_row(old, new, label, 'unavailable'))
                reported.add(scope)
            continue
        left, right = a.get(key, {}), b.get(key, {})
        if not same_editor or not backend:
            result.append(_row(old, new, label, 'incompatible'))
            continue
        if not left or not right:
            status = 'removed' if left else 'added'
            if key[:-1] in identities:
                status = 'incompatible'
            result.append(_row(old, new, label, status))
            continue

        for target in dict.fromkeys(list(left) + list(right)):
            kind, gpu, variant = target
            title = ' / '.join(v for v in (label, kind, gpu, variant) if v)
            metrics = {}
            if target not in left or target not in right:
                opposite = right if target in left else left
                same_gpu = [v for k, g, v in opposite if k == kind and g == gpu]
                if variant is None or None in same_gpu:
                    status = 'unavailable'
                elif same_gpu:
                    status = 'removed' if target in left else 'added'
                else:
                    status = 'incompatible' if any(k == kind for k, _, _ in opposite) else 'unavailable'
            elif left[target] is None or right[target] is None:
                status = 'incompatible'
            else:
                metrics = _delta(left[target][1], right[target][1])
                status = 'matched' if metrics else 'unavailable'
            result.append(_row(old, new, title, status, metrics))
    return result


def _source_keys(source):
    path = source.get('file') or ''
    return (ntpath.normcase(ntpath.normpath(path)) if path else '',
            ntpath.basename(path).lower(), source.get('name') or '')


def _history_pairs(old, new):
    # Exact paths take priority. For moved files prefer unique ShaderLab names
    # over basenames (two files may have exchanged names between revisions).
    remaining = [dict(enumerate(old)), dict(enumerate(new))]
    pairs = {}
    for field in (0, 2, 1):
        indices = [defaultdict(list), defaultdict(list)]
        for group, index in zip(remaining, indices):
            for i, source in group.items():
                value = _source_keys(source)[field]
                if value:
                    index[value].append(i)
        for key, ids in indices[0].items():
            if len(ids) == len(indices[1].get(key, [])) == 1:
                pairs[ids[0]] = (remaining[0].pop(ids[0]), remaining[1].pop(indices[1][key][0]), '')
    for i in sorted(pairs):
        yield pairs[i]
    for side in (0, 1):
        for source in remaining[side].values():
            status = 'added' if side else 'removed'
            if any(x and x == y for other in remaining[1-side].values()
                   for x, y in zip(_source_keys(source), _source_keys(other))):
                status = 'incompatible'
            yield ({} if side else source), (source if side else {}), status


def compare(unity, baseline=None):
    """Return signed deltas after minus before, never treating absent samples as zero."""
    current = unity.get('sources', [])
    if baseline is None:
        pairs = ((current[0], source, '') for source in current[1:])
        same_editor = True
    else:
        pairs = _history_pairs(baseline.get('sources', []), current)
        same_editor = baseline.get('editorVersion') == unity.get('editorVersion')
    result = []
    for old, new, status in pairs:
        if status:
            result.append(_row(old, new, 'Unity', status))
        else:
            result.extend(_compare_pair(old, new, same_editor))
    return result
