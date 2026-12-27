"""Single-shader analysis for the native Shader Viewer. No replay or Qt initialization."""
import base64
import json
import re
from pathlib import Path

import mali
import metrics
import rga
from vk_static import entry_points, STAGES


def _tool(root, name, locations):
    # Only the installation's own settings can select executables, never capture data.
    try:
        settings = json.loads((root/(name + '.json')).read_text(encoding='utf-8-sig'))
    except (ValueError, OSError):
        settings = {}
    if not isinstance(settings, dict):
        settings = {}
    exe = name + '.exe'
    paths = [root/str(settings.get('executable') or ''), root/exe]
    paths.extend(root/folder/exe for folder in locations)
    for path in paths:
        if path.name.lower() == exe and path.is_file():
            return path, settings
    return root/exe, settings


def _targets(listing, exe):
    try:
        return listing(exe, timeout=5)
    except Exception:
        # Listing may fail on older tool versions even when compilation works.
        return []


def _analyze(analyze, *args):
    try:
        return analyze(*args, timeout=45)
    except Exception as err:
        return {'status': 'error', 'reason': str(err)}


def profile(request, root):
    job = json.loads(request.read_text(encoding='utf-8-sig'))
    if job.get('operation') == 'rdcDrawSnapshot':
        return _draw_snapshot(job, request, root)
    if job.get('operation') == 'shaderExport':
        import shader_export
        _complete_capture(job, request, root)
        return shader_export.export(job, request.parent)
    if job.get('operation') == 'hotspotExport':
        import shader_export
        return shader_export.export_hotspots(job, request.parent)
    if job.get('operation') == 'unityMatch':
        import unity_match
        return unity_match.match(job, root)
    if job.get('operation') in ('unityBaseline', 'unityRevision'):
        import unity_diff
        moc, settings = _tool(root, 'malioc', ['mali_offline_compiler'])
        core = str(job.get('maliCore') or settings.get('core') or 'Mali-G78').strip()
        job.setdefault('optimized', True)
        return unity_diff.profile(job, root, request.parent, moc, core)
    if job.get('operation') in ('unityDescribe', 'unityCompile'):
        import unity_source
        if job['operation'] == 'unityDescribe':
            return unity_source.describe(job, root)
        job.setdefault('optimized', True)
        # Unity compilation maps both stages while the staged files and module IDs are available.
        return unity_source.profile(job, root, request.parent)

    return _profile_shader(job, request, root)


def _draw_snapshot(job, request, root):
    '''Keep only measurements from the selected event. Never persist shader text or paths.'''
    cap, draw = job.get('capture') or {}, job.get('draw') or {}
    eid = draw.get('eid')
    stage = cap.get('captureStage')
    if not eid or cap.get('captureEID') != eid or stage not in ('vert', 'frag', 'comp'):
        raise ValueError('Select a bound draw or compute dispatch.')
    _complete_capture(job, request, root)
    fields = ('eid', 'frameNumber', 'api', 'replayTarget', 'replayDevice', 'replayVendor',
              'gpuMs', 'gpuPercent', 'vertexCount', 'triangleCount', 'instanceCount',
              'indexCount', 'topology', 'markers', 'captureName')
    result = dict(schema='bread-draw/v1', draw={k: draw[k] for k in fields if k in draw},
                  maliCore=cap.get('maliCore'), stages=[])
    for s in (cap, cap.get('peer') or {}):
        key = s.get('captureStage')
        if not s or s.get('captureEID') != eid or key not in ('vert', 'frag', 'comp'):
            continue
        ops = s.get('ops') or {}
        if 'functionOps' not in ops:
            continue
        compact = {k: ops[k] for k in ('moduleOps', 'functionOps', 'imageOps87to99',
                   'instructionCategories', 'memoryBreakdown', 'pressurePeak', 'risk', 'source') if k in ops}
        m = s.get('mali') or {}
        # Preserve each variant and bound path, exclude diagnostics, commands and artifact names.
        shaders = [{'variants': item.get('variants', [])}
                   for item in (m.get('data') or {}).get('shaders', [])]
        row = {k: s[k] for k in ('entry', 'capturePass', 'captureKeywords', 'captureLOD',
               'captureShader', 'capturePlatform', 'sha256') if k in s}
        row.update(stage=key, ops=compact, mali={'status': m.get('status'), 'data': {'shaders': shaders}})
        result['stages'].append(row)
    if not result['stages']:
        raise ValueError('No comparable stages for this draw.')
    return result


def _complete_capture(job, request, root):
    """Analyze only the companion bound at the captured event, without replaying the frame."""
    capture = job.get('capture')
    peer = job.pop('peerInput', None)
    if not isinstance(capture, dict) or capture.get('peer'):
        return
    other = {'vert': 'frag', 'frag': 'vert'}.get(capture.get('captureStage'))
    eid = capture.get('captureEID')
    if other is None or not eid:
        return
    capture['peerError'] = True
    if not isinstance(peer, dict) or peer.get('captureEID') != eid or peer.get('captureStage') != other:
        return
    encoding = peer.get('encoding')
    if encoding not in ('GLSL', 'SPIRV'):
        return
    try:
        # Never take a path or executable from an event. Use the same compiler validation
        # as the primary stage. No embedded strings or payloads are copied to the report.
        payload = base64.b64decode(peer['bytes'], validate=True)
        if not 0 < len(payload) <= 16 * 1024 * 1024:
            return
        source = request.with_name('paired.' + other)
        with source.open('xb') as f:
            f.write(payload)
        settings = dict(source=str(source), stage=other, entry=peer.get('entry') or 'main',
                        encoding=encoding, detail=True, embedded=peer.get('embedded'),
                        api='Vulkan' if encoding == 'SPIRV' else 'OpenGL',
                        maliCore=capture.get('maliCore'), amdAsic=capture.get('amdAsic'))
        result = _profile_shader(settings, request, root, list_targets=False)
        if not ('functionOps' in result['ops'] or result['mali'].get('status') == 'ok'
                or result['rga'].get('status') == 'ok'):
            return
        for name in ('captureShader', 'captureEID', 'captureStage', 'capturePlatform',
                     'capturePass', 'captureLOD', 'captureKeywords', 'entry'):
            if name in peer:
                result[name] = peer[name]
        capture['peer'] = result
        del capture['peerError']
    except (OSError, ValueError, TypeError, KeyError, IndexError, AttributeError):
        # An invalid/missing second shader must not discard the primary stage or timings.
        return


def _profile_shader(job, request, root, list_targets=True):
    source = Path(job['source'])
    if not source.is_absolute() or source.resolve().parent != request.resolve().parent:
        raise ValueError('Shader input must be beside the request')
    stage = job['stage']
    if stage not in STAGES.values():
        raise ValueError('Unsupported shader stage')
    raw = source.read_bytes()
    entry = job.get('entry') or 'main'
    api = job['api']
    encoding = job['encoding'].upper().replace('-', '')
    moc, arm = _tool(root, 'malioc', ['mali_offline_compiler'])
    amd, radeon = _tool(root, 'rga', ['rga_tool', 'rga_tool/bin'])
    core = str(job.get('maliCore') or arm.get('core') or 'Mali-G78').strip()
    asic = str(job.get('amdAsic') or radeon.get('asic') or 'gfx1100').strip()
    unsupported = {'status': 'unsupported', 'reason': 'Unsupported shader format or API'}
    result = dict(sha256=metrics.digest(raw), maliCore=core, amdAsic=asic,
                  mali=unsupported, rga=unsupported, ops={'unavailable': encoding},
                  maliCores=[], amdAsics=[])
    if encoding == 'GLSL' and api in ('OpenGL', 'OpenGL ES', 'OpenGLES', 'GLES'):
        if source.suffix.lower() != '.' + stage:
            raise ValueError('GLSL filename must match its stage')
        # Reject include directives before invoking either compiler. Do not let an
        # imported shader read local files through a preprocessor.
        joined = re.sub(rb'\\\r?\n', b'', raw)
        joined = re.sub(rb'/\*.*?\*/', b' ', joined, flags=re.S)
        if (raw.startswith(mali.SPIRV_MAGIC) or
                re.search(rb'#\s*include|GL_GOOGLE_include_directive', joined)):
            raise ValueError('Expected standalone GLSL without includes')
        vulkan = False
    elif encoding == 'SPIRV' and api == 'Vulkan':
        entries = list(entry_points(raw))
        if (stage, entry) not in entries:
            raise ValueError('Requested entry and stage do not match this SPIR-V module')
        vulkan = True
    else:
        return result

    try:
        result['ops'] = metrics.instruction_count(
            raw, stage, encoding, root.parent/'replaylab'/'tools'/'glslang.exe',
            detail=bool(job.get('detail')))
    except Exception as err:
        result['ops'] = {'unavailable': str(err)}

    if job.get('detail') and vulkan and job.get('embedded'):
        # Match only the source bytes supplied by the capture. OpLine filenames are labels.
        import source_functions
        embedded = job['embedded']
        aliases = {}
        for row in result['ops'].get('instructionLines', []):
            path = row['file']
            if not path or path in aliases:
                continue
            key = path.replace('\\', '/').casefold()
            matches = [f for f in embedded if f['file'].replace('\\', '/').casefold() == key]
            if not matches:
                matches = [f for f in embedded if f['file'].replace('\\', '/').casefold().split('/')[-1]
                           == key.split('/')[-1]]
            if len(matches) == 1:
                aliases[path] = dict(file=path, text=matches[0]['text'])
        if aliases:
            result['sources'] = list(aliases.values())
            result['spans'] = source_functions.spans(result['sources'], result['ops'])

    if job.get('detail') and not vulkan:
        import source_functions
        result['sources'] = [dict(file='input.' + stage,
                                  text=raw.rstrip(b'\0').decode('utf-8-sig', 'replace'))]
        result['spans'] = source_functions.spans(result['sources'], result['ops'])

    if list_targets:
        result['maliCores'] = _targets(mali.list_cores, moc)
    result['mali'] = _analyze(mali.analyze, moc, source, api, core, entry, request.parent)
    if vulkan:
        if list_targets:
            result['amdAsics'] = _targets(rga.list_asics, amd)
        if len(entries) > 1:
            result['rga'] = {'status': 'unsupported',
                             'reason': 'RGA offline mode cannot select a SPIR-V entry point'}
        else:
            result['rga'] = _analyze(rga.analyze, amd, source, api, stage, asic, request.parent)
    return result
