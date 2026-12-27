"""Compare two read-only Unity dependency trees or a detached single-file overlay."""
import json
import os
import re
from pathlib import Path

import mali
import metrics
import source_functions
import unity_source
import unity_stage


_INCLUDES = ('.hlsl', '.cginc', '.hlsli', '.inc', '.cg', '.h', '.glslinc')
_SCHEMA = 'bread-unity-diff/v1'


def _project_name(project):
    if not project:
        return ''
    # E.g. a pair of <checkout>/<game>/Client directories shares both trailing names.
    if project.name.casefold() in ('client', 'unity', 'unityproject', 'game') and project.parent.name:
        project = project.parent
        if project.parent.name.casefold().startswith(project.name.casefold()):
            project = project.parent
    return project.name


def _pass_files(job, original):
    # Reuse the compiler's recursive resolver without writing any staged files.
    index = int(job.get('passIndex', 0))
    if not 0 <= index < len(original.programs):
        raise ValueError('Select an available pass.')
    staged = unity_source._Staged(original, None, False)
    staged.write(original.host, original.programs[index][1])
    return [p for p in staged.aliases if p != original.host]


def _project_revision(job, original, replacement, project, replace_host):
    # Recreate the whole input in B, including its package manifest and lock.
    # Never substitute a file from A when a counterpart is missing in B.
    if replace_host and original.source == original.host:
        return unity_source._Input(dict(job, project=project, host=replacement, source=replacement))
    stage = unity_stage.Stage(None, project, replacement, original.stage.editor)

    def counterpart(path):
        relative = original.stage.logical_path(path)
        target = stage.locate(relative, project)
        if not target:
            raise ValueError('Missing source in the selected Unity project: ' + relative)
        return target

    host = replacement if replace_host else counterpart(original.host)
    source = host if original.source == original.host else counterpart(original.source)
    if not replace_host:
        relative = stage.logical_path(replacement)
        matches = [p for p in _pass_files(job, original) if
                   Path(original.stage.logical_path(p)) == Path(relative)]
        selected = job.get('originalInclude')
        if (len(matches) != 1 or (selected and Path(selected).resolve() != matches[0])
                or counterpart(matches[0]) != replacement):
            raise ValueError('Select the same project-relative include from the original pass: '
                             + relative)
    data = unity_source._Input(dict(job, project=project, host=host, source=source))
    data.required_paths.add(replacement)
    return data


def _revision(job, original):
    replacement = Path(job.get('replacement') or '')
    if not replacement.is_absolute() or not replacement.is_file():
        raise ValueError('Select a modified Unity shader or include file.')
    replacement = replacement.resolve()
    suffix = replacement.suffix.lower()
    if suffix not in ('.shader', '.compute') + _INCLUDES:
        raise ValueError('Expected .shader, .compute or HLSL include text.')
    if replacement.stat().st_size > 16 * 1024 * 1024:
        raise ValueError('The replacement source is larger than 16 MiB.')
    replace_host = suffix == original.host.suffix.lower() and not job.get('originalInclude')
    if not replace_host and suffix not in _INCLUDES:
        raise ValueError('Select a revision of the same shader type.')
    text = unity_stage.read(replacement)
    if not text.strip() or '\0' in text:
        raise ValueError('Expected a non-empty UTF-8 source file.')
    project = unity_stage.project_of(replacement)
    if project and (project != original.stage.project or (replace_host and replacement != original.host)):
        return _project_revision(job, original, replacement, project, replace_host)
    if replace_host:
        target = original.host
    elif job.get('originalInclude'):
        target = Path(job['originalInclude']).resolve()
        if target == original.host or target.suffix.lower() not in _INCLUDES:
            raise ValueError('Select an include from the original pass.')
    else:
        matches = [p for p in _pass_files(job, original)
                   if p.name.casefold() == replacement.name.casefold()]
        if replacement in matches:
            target = replacement
        elif len(matches) == 1:
            target = matches[0]
        else:
            raise ValueError('No unique matching include. Select the original include in this pass.')
    if replacement == target:
        original.required_paths.add(target)
        return original
    return unity_source._Input(job, {target: text})


def _fingerprint(path):
    if not path.is_file():
        return None
    stat = path.stat()
    return [path.name, stat.st_size, stat.st_mtime_ns]


def _mali(moc, path, core, entry):
    # All stages emit SPIR-V, even with GLES macros. MOC must use its Vulkan frontend.
    try:
        result = mali.analyze(moc, path, 'Vulkan', core, entry, path.parent, timeout=45)
    except Exception as exc:
        return {'status': 'error', 'reason': str(exc)[:1000]}
    return {key: result[key] for key in ('status', 'reason', 'data') if key in result}


def _hotspots(data, staged, ops):
    sources = staged.map_sources(ops)
    paths = {s['file']: data.stage.logical_path(Path(s['file'])) for s in sources}
    spans = source_functions.spans(sources, ops)
    lines = ops['instructionLines']
    for group in (spans, lines):
        for row in group:
            row['file'] = paths[row['file']]
            row['categories'] = {k: v for k, v in row['categories'].items() if v}
    return spans, lines


def profile(job, root, scratch, moc, core):
    original = data = unity_source._Input(job)
    revision = job['operation'] == 'unityRevision'
    if revision:
        if not job.get('baselineContextId'):
            raise ValueError('Save a baseline before comparing a revision.')
        data = _revision(job, data)
    shader = re.search(r'^\s*Shader\s*"([^"]+)"', unity_source._clean(data.text), re.I | re.M)
    result = dict(schema=_SCHEMA, shaderName=shader[1] if shader else data.host.stem,
                  maliCore=core, maliApi='Vulkan')
    stages = []

    def analyze(meta, blob, path, staged, compiler):
        if data.source not in staged.aliases:
            raise ValueError('The selected pass does not include ' + data.source.name)
        if not stages:
            for key in ('passName', 'passIndex', 'lod', 'platform', 'keywords', 'target',
                        'compiler', 'optimization'):
                result[key] = meta[key]
            info = data.programs[meta['passIndex']][0]
            # Anchor to the original logical selection, not an absolute checkout path.
            # The actual compiler, target, declarations and defines must still match.
            context = dict(result, host=os.path.normcase(original.stage.logical_path(original.host)),
                           source=os.path.normcase(original.stage.logical_path(original.source)),
                           unityVersion=data.version, dualStage=job.get('dualStage') is True,
                           stage=meta['stage'], entry=meta['entry'], defines=meta['defines'],
                           declared=[info[s] for s in ('vert', 'frag', 'comp')],
                           frontend=_fingerprint(compiler), moc=_fingerprint(moc))
            if compiler.name == 'dxc.exe':
                context['dxc'] = _fingerprint(compiler.parent/'dxcompiler.dll')
            result['contextId'] = metrics.digest(json.dumps(context, sort_keys=True).encode('utf8'))
            if revision and job['baselineContextId'] != result['contextId']:
                raise ValueError('Shader, pass, LOD, stage, keywords, platform or compiler settings '
                                 'changed. Restore the original selection or save a new baseline.')
            result['includes'] = sorted(p.as_posix() for p in staged.aliases if p != data.host
                                        and p.suffix.lower() in _INCLUDES)
        ops = metrics.spirv(blob, stage=meta['stage'])
        compact = {key: ops[key] for key in ('moduleOps', 'functionOps', 'imageOps87to99',
                                             'instructionCategories', 'memoryBreakdown')}
        compact.update(pressurePeak=ops.get('pressurePeak'), risk=ops.get('risk', 0))
        hotspots, lines = _hotspots(data, staged, ops)
        stages.append(dict(stage=meta['stage'], entry=meta['entry'], sha256=meta['sha256'],
                           hotspots=hotspots, hotspotLines=lines,
                           ops=compact, mali=_mali(moc, path, core, meta['entry'])))
        return {}

    unity_source.profile(job, root, scratch, data=data, analyze=analyze)
    project = data.stage.project
    result.update(projectName=_project_name(project), projectRoot=project.as_posix() if project else '',
                  dependencyMode='overlay' if data.overrides else 'project' if project else 'standalone')
    result['stages'] = stages
    return result
