"""Match a captured program label to a user-selected Unity project's ShaderLab assets."""
import os
import re
import threading
from pathlib import Path
from queue import Queue

import unity_source


_DECLARATION = re.compile(r'^\s*Shader\s*"([^"\r\n]+)"', re.I)
_HEADER_BYTES = 65536
_FORWARD = ('universalforward', 'universalforwardonly', 'forwardlit', 'forwardbase',
            'forward', 'srpdefaultunlit')
_FAMILIES = (
    (('transparentdepthprepass',), ('transparentdepthprepass',)),
    (('depthnormalsprepass', 'depthnormals', 'depthnormalsonly'), ('depthnormals', 'depthnormalsonly')),
    (('depthonly', 'depthprepass'), ('depthonly',)),
    (('planarshadow',), ('planarshadow',)),
    (('shadowcaster', 'drawshadows', 'mainlightshadow', 'additionallightshadow',
      'shadowmap', 'shadowpass'), ('shadowcaster',)),
    (('motionvector', 'objectmotion'), ('motionvectors', 'motionvector')),
    (('outline',), ('outline',)),
    (('gbuffer',), ('universalgbuffer', 'gbuffer')),
)


def _pass_key(value):
    return re.sub(r'[\s_.-]+', '', value.casefold()) if isinstance(value, str) else ''


def _context_names(context):
    # A more specific rendering operation supersedes its parent opaque/transparent group.
    labels = [_pass_key(s) for s in re.split(r'[/\\>|:]', context[:8192])]
    operations = [names for words, names in _FAMILIES
                  if any(word in tag for tag in labels for word in words)]
    if operations:
        # TransparentDepthPrepass is also a lexical match for DepthPrepass.
        if ('transparentdepthprepass',) in operations and ('depthonly',) in operations:
            operations.remove(('depthonly',))
        return operations[0] if len(operations) == 1 else ()
    if any(word in tag for tag in labels for word in ('shadow', 'motion', 'depth', 'deferred')):
        return ()
    if any(tag in _FORWARD or tag.startswith(('drawopaqueobjects', 'drawtransparentobjects'))
           for tag in labels):
        return _FORWARD
    return None


def _pass_hint(passes, job):
    stage = job.get('captureStage') or ''
    lod = job.get('captureLOD')
    explicit = job.get('capturePass')
    context = job.get('captureContext') or ''
    conflict = (-1, -1, 'conflict')
    if (not isinstance(stage, str) or not isinstance(context, str)
            or (explicit and not isinstance(explicit, str))):
        return conflict
    stage = stage.strip().lower()
    if lod in ('', 0, -1):
        lod = None
    if lod is not None and (not isinstance(lod, (float, int)) or not 0 < lod <= 2147483647
                            or lod != int(lod)):
        return conflict
    if stage and stage not in ('vert', 'frag', 'comp'):
        return conflict
    eligible = [i for i, p in enumerate(passes)
                if (not stage or p.get(stage)) and (lod is None or p.get('lod') == lod)]
    if not eligible:
        return conflict
    if explicit:
        # A captured pass name is stronger evidence than a parent marker or a guessed family.
        wanted = explicit.strip().casefold()
        eligible = [i for i in eligible if passes[i]['name'].strip().casefold() == wanted]
        if not eligible:
            return conflict
        reason = 'exact'
    else:
        names = _context_names(context)
        # User-defined renderer features can name a marker after their exact ShaderLab
        # pass. Prefer the nearest complete component to a generic forward group.
        if names is None or names == _FORWARD:
            declared = {_pass_key(p['name']) for p in passes}
            labels = re.split(r'[/\\>|:]', context[:8192])
            for label in reversed(labels):
                key = _pass_key(label)
                if key and key not in _FORWARD and key in declared:
                    names = (key,)
                    break
        if names is None:
            return (eligible[0], -1, 'single') if len(eligible) == 1 else (-1, -1, 'unknown')
        if not names:
            return -1, -1, 'unknown'
        eligible = [i for i in eligible if _pass_key(passes[i]['name']) in names]
        if not eligible:
            return conflict
        reason = 'context'
    if len(eligible) == 1:
        return eligible[0], -1, reason
    # Source order gives a preview candidate only, never evidence of the captured variant.
    names = {passes[i]['name'].casefold() for i in eligible}
    levels = {passes[i].get('lod', 0) for i in eligible}
    fallback = (eligible[0] if lod is None and len(names) == 1 and len(levels) == len(eligible)
                and all(levels) else -1)
    return -1, fallback, 'ambiguous'


def _label(value):
    # This is a label, never a filesystem path, glob, or regular expression.
    if not isinstance(value, str) or len(value) > 2048:
        return ''
    label = value.strip().replace('\\', '/')
    if (not label or ':' in label or any(ord(c) < 32 for c in label)
            or any(part in ('', '.', '..') for part in label.split('/'))):
        return ''
    if label.casefold().endswith('.shader'):
        label = label[:-7]
    return label.casefold()


def _linked(entry):
    # is_symlink alone misses NTFS junctions on the embedded Python 3.6.
    if entry.is_symlink():
        return True
    status = entry.lstat() if isinstance(entry, Path) else entry.stat(follow_symlinks=False)
    return bool(getattr(status, 'st_file_attributes', 0) & 0x400)


def _name(path):
    with open(path, 'rb') as stream:
        header = stream.read(4096)
        text = header.decode('utf-8-sig', 'replace')
        found = _DECLARATION.match(text) or _DECLARATION.match(unity_source._clean(text))
        if not found and len(header) == 4096:
            header += stream.read(_HEADER_BYTES - len(header))
            found = _DECLARATION.match(unity_source._clean(header.decode('utf-8-sig', 'replace')))
    return found[1] if found else ''


def _scan(folder, label, leaf):
    nested, found = [], []
    try:
        with os.scandir(folder) as entries:
            for entry in entries:
                try:
                    if entry.is_dir(follow_symlinks=False):
                        if not _linked(entry) and not entry.name.startswith('.'):
                            nested.append(entry.path)
                        continue
                    if (not entry.name.lower().endswith('.shader') or
                            not entry.is_file(follow_symlinks=False) or _linked(entry)):
                        continue
                    name = _name(entry.path)
                    key = name.casefold()
                    stem = entry.name[:-7].casefold()
                    if key == label or key.rsplit('/', 1)[-1] == leaf or stem == leaf:
                        # Exact ShaderLab labels first. Keep alternative candidates for review.
                        rank = 0 if key == label else 1 if key.rsplit('/', 1)[-1] == leaf else 2
                        found.append((rank, entry.path, name))
                except OSError:
                    continue  # A concurrent asset import can replace a directory entry.
    except OSError:
        pass
    return nested, found


def _candidates(folders, label, leaf):
    # Portable Python lacks _socket (required by concurrent.futures). A bounded
    # set of local readers overlaps directory I/O without retaining a stale index.
    pending, found, errors = Queue(), [], []
    for folder in folders:
        pending.put(folder)

    def read_dirs():
        while True:
            folder = pending.get()
            try:
                if folder is None:
                    return
                nested, matches = _scan(folder, label, leaf)
                found.extend(matches)
                for child in nested:
                    pending.put(child)
            except Exception as exc:
                errors.append(exc)
            finally:
                pending.task_done()

    threads = [threading.Thread(target=read_dirs) for _ in range(4)]
    for thread in threads:
        thread.start()
    pending.join()
    for thread in threads:
        pending.put(None)
    for thread in threads:
        thread.join()
    if errors:
        raise errors[0]
    return sorted(found)


def match(job, root):
    raw = job.get('project')
    if not raw or not Path(raw).is_absolute():
        raise ValueError('Select an absolute Unity project folder containing Assets.')
    project = Path(raw).resolve()
    if not (project/'Assets').is_dir():
        raise ValueError('Select a Unity project folder containing Assets.')
    label = _label(job.get('captureShader'))
    if not label:
        return {'matches': []}
    leaf = label.rsplit('/', 1)[-1]
    folders = []
    for item in ('Assets', 'Packages'):
        folder = project/item
        if folder.is_dir() and not _linked(folder):
            folders.append(str(folder))
    matches = []
    for _, path, name in _candidates(folders, label, leaf):
        try:
            source = Path(path).resolve()
            if not any(project/item in source.parents for item in ('Assets', 'Packages')):
                continue
            # Never forward capture-supplied host, source, editor, or other options.
            info = unity_source.describe(dict(project=str(project), source=str(source)), root)
            preferred, fallback, reason = _pass_hint(info['passes'], job)
            matches.append(dict(source=source.as_posix(), name=name or source.stem,
                                passes=info['passes'], preferredPass=preferred,
                                fallbackPass=fallback, passReason=reason))
        except (OSError, ValueError):
            # A fixed-function/unsupported shader must not hide a usable second candidate.
            continue
    return {'matches': matches}
