"""Single-shader analysis for the native Shader Viewer. No replay or Qt initialization."""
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
            raw, stage, encoding, root.parent/'replaylab'/'tools'/'glslang.exe')
    except Exception as err:
        result['ops'] = {'unavailable': str(err)}

    result['maliCores'] = _targets(mali.list_cores, moc)
    result['mali'] = _analyze(mali.analyze, moc, source, api, core, entry, request.parent)
    if vulkan:
        result['amdAsics'] = _targets(rga.list_asics, amd)
        if len(entries) > 1:
            result['rga'] = {'status': 'unsupported',
                             'reason': 'RGA offline mode cannot select a SPIR-V entry point'}
        else:
            result['rga'] = _analyze(rga.analyze, amd, source, api, stage, asic, request.parent)
    return result
