"""Unity Android source compilation and static analysis. No replay initialization."""
import json
import tempfile
from pathlib import Path

import mali
import metrics
import rga
import unity_binary
import unity_compare
import unity_stage
from shader_profile import _tool
from vk_static import entry_points


HERE = Path(__file__).resolve().parent


def _stage_rows(root, output, record, settings):
    row = dict(record)
    row.pop('index')
    filename = row.pop('file', '')
    kernel = row.get('kernel') or ''
    backend = 'Vulkan' if kernel else settings.get('api', 'Vulkan')
    row.update(backend=backend, status='error')
    stages = set(settings.get('stages') or ['vert', 'frag', 'comp'])
    requested = stages & ({'comp'} if kernel else {'vert', 'frag'})
    if not requested:
        return []
    # Keep one diagnostic per requested stage, including when a linked pass fails.
    def failed(reason):
        return [dict(row, stage=s, error=reason) for s in sorted(requested)]
    if row.get('error') or not filename:
        return failed(row.get('error') or 'Unity did not return a compiled program')
    try:
        artifact = (output/filename).resolve()
        if output.resolve() not in artifact.parents or not artifact.is_file():
            raise ValueError('Missing or invalid Unity artifact')
        helper = HERE/'smolv'/'BreadSmolv.exe'
        modules = (unity_binary.unpack(artifact, backend, helper, kernel=kernel) if kernel else
                   unity_binary.unpack(artifact, backend, helper))
        rows = []
        folder = root/'unity'/'shaders'
        folder.mkdir(parents=True, exist_ok=True)
        for stage, entry, blob, encoding in modules:
            if stage not in requested:
                continue
            sha = metrics.digest(blob)
            # Entry points are metadata. Keep filenames independent of entry text.
            path = folder/(sha + '.' + stage + ('.spv' if encoding == 'SPIRV' else ''))
            if not path.exists():
                path.write_bytes(blob)
            count = len(list(entry_points(blob))) if encoding == 'SPIRV' else 1
            rows.append(dict(row, status='ok', entry=entry, stage=stage, sha256=sha, encoding=encoding,
                             entryCount=count, file=path.relative_to(root).as_posix()))
        missing = requested.difference(r['stage'] for r in rows)
        rows.extend(dict(row, stage=s, error='Missing requested stage in Unity program') for s in sorted(missing))
        return rows
    except Exception as exc:
        return failed(str(exc))


def _analyze(rows, root, options, progress):
    arm, amd = options.get('mali') or {}, options.get('rga') or {}
    moc, defaults = _tool(HERE, 'malioc', ['mali_offline_compiler'])
    radeon, rga_defaults = _tool(HERE, 'rga', ['rga_tool', 'rga_tool/bin'])
    targets = options['unity'].get('cores') or [arm.get('core') or defaults.get('core') or 'Mali-G78']
    cores = list(dict.fromkeys(targets)) if arm.get('enabled') else [None]
    asic = amd.get('asic') or rga_defaults.get('asic') or 'gfx1100'
    compiler = HERE.parent/'replaylab'/'tools'/'glslang.exe'
    cache = {}

    def cached(key, action):
        if key not in cache:
            try:
                cache[key] = action()
            except Exception as error:
                cache[key] = dict(status='error', reason=str(error), unavailable=str(error))
        return cache[key]

    for src in rows:
        analyzed = []
        for row in src['rows']:
            if row['status'] != 'ok':
                analyzed.append(row)
                continue
            path = root/row['file']
            stage, entry, backend = row['stage'], row['entry'], row['backend']
            key = (backend, stage, entry, row['sha256'])
            progress('{} · {} · {} · {} {}'.format(Path(src['file']).name, row.get('pass'),
                                                   stage, row.get('keywords', ''), row['sha256'][:10]))
            row['ops'] = cached(('ops', key), lambda: metrics.instruction_count(
                path.read_bytes(), stage, row['encoding'], compiler, unity_gles=backend == 'GLES3'))
            if amd.get('enabled'):
                row['asic'] = asic
                def run_rga():
                    if row['entryCount'] != 1 or backend != 'Vulkan':
                        return dict(status='unsupported', reason='RGA requires single-entry Vulkan SPIR-V')
                    folder = root/'unity'/'rga'
                    result = rga.analyze(amd.get('executable') or radeon, path, backend, stage,
                                         asic, folder, int(amd.get('timeout', 180)))
                    result['artifacts'] = {k: (folder/v).relative_to(root).as_posix()
                                           for k, v in result.get('artifacts', {}).items()}
                    return result
                row['rga'] = cached(('rga', key, asic), run_rga)
            for i, core in enumerate(cores):
                target = dict(row)
                if core is not None:
                    def run_mali():
                        # Isolate identical module names on different cores/entries.
                        folder = root/'unity'/'mali'/('core-{:02d}'.format(i+1))
                        if row['entryCount'] > 1:
                            folder = folder/metrics.digest(entry.encode('utf8'))[:16]
                        result = mali.analyze(arm.get('executable') or moc, path, backend, core, entry,
                                              folder, int(arm.get('timeout', 120)))
                        if result.get('report'):
                            result['report'] = (folder/result['report']).relative_to(root).as_posix()
                        return result
                    target.update(core=core, mali=cached(('mali', key, core), run_mali))
                analyzed.append(target)
        src['rows'] = analyzed


def analyze(root, files, options, progress):
    settings = options['unity']
    files = [Path(p).resolve() for p in files]
    sources = [dict(file=str(p), name='', rows=[], errors=[], warnings=[]) for p in files]
    unity = dict(editorVersion='', api=settings.get('api', 'Vulkan'), sources=sources,
                 warnings=[], comparisons=[])
    # Keep Unity's generated Library and project out of the selected output location.
    try:
        # Unity can leave its cache-server and package workers alive briefly
        # after batchmode exits. Do not turn a successful compile into a
        # report failure because TemporaryDirectory cleanup races that lock.
        work = Path(tempfile.mkdtemp(prefix='BreadUnity-'))
        try:
            compiled = unity_stage.compile_batch(work, files, sources, settings, root, progress)
            unity['editorVersion'] = compiled['version']
            for record in compiled['records']:
                index = record['index']
                if type(index) is not int or not 0 <= index < len(sources):
                    raise ValueError('Invalid Unity source index')
                src = sources[index]
                if record.get('name') and not record.get('kernel'):
                    src['name'] = record['name']
                if record.get('kernel'):
                    src['name'] = files[index].stem
                src['rows'].extend(_stage_rows(root, work/'Project'/'Compiled', record, settings))
        finally:
            # Best-effort cleanup. Locked Unity files remain under the system
            # temp directory and are harmless for the next analysis.
            try:
                import shutil
                shutil.rmtree(str(work), ignore_errors=True)
            except OSError:
                pass
    except Exception as exc:
        unity['warnings'].append(str(exc))
        progress(str(exc))
        for src in sources:
            if not src['rows'] and not src['errors']:
                src['errors'].append(str(exc))
    _analyze(sources, root, options, progress)
    # Deltas require the completed tool results, including the requested cores.
    if settings.get('compare'):
        try:
            baseline = None
            if settings.get('baseline'):
                baseline = json.loads(unity_stage.read(Path(settings['baseline']))).get('unity')
                if not baseline or not baseline.get('sources') or not baseline.get('editorVersion'):
                    raise ValueError('Select results.json with Unity compilation results')
            elif len(sources) < 2:
                raise ValueError('Select two sources or an earlier Unity report')
            unity['comparisons'] = unity_compare.compare(unity, baseline)
        except Exception as exc:
            unity['warnings'].append(str(exc))
    return unity


def status(unity):
    if not unity:
        return 0
    rows = [r for s in unity['sources'] for r in s['rows']]
    if not any(r['status'] == 'ok' for r in rows):
        return 1
    if (unity['warnings'] or any(s['errors'] or not s['rows'] for s in unity['sources'])
            or any(r['status'] != 'ok' or 'unavailable' in r.get('ops', {}) or
                   any(k in r and r[k].get('status') != 'ok' for k in ('mali', 'rga')) for r in rows)
            or any(c['status'] != 'matched' for c in unity['comparisons'])):
        return 4
    return 0
