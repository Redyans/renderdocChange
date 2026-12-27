"""Unity Android source staging. Only shader text crosses into the temporary project."""
import json
import os
import re
import shutil
import subprocess
from pathlib import Path

import metrics

INCLUDE = re.compile(r'(?m)^([ \t]*#[ \t]*include(?:_with_pragmas)?[ \t]*[<"])([^>"\r\n]+)([>"])')
KERNEL = re.compile(r'(?m)^[ \t]*#[ \t]*pragma[ \t]+kernel[ \t]+(\w+)([^\r\n]*)')
TEXT = {'.hlsl', '.cginc', '.hlsli', '.glslinc', '.glsl', '.inc', '.cg', '.compute', '.shader', '.h'}
HERE = Path(__file__).resolve().parent


def read(path):
    return path.read_text(encoding='utf-8-sig')


def project_of(path):
    return next((p for p in path.parents if (p/'ProjectSettings/ProjectVersion.txt').is_file()), None)


def unity_editor(settings, projects):
    versions = set()
    for project in projects:
        if project:
            match = re.search(r'm_EditorVersion:\s*([\w.]+)', read(project/'ProjectSettings/ProjectVersion.txt'))
            if match:
                versions.add(match.group(1))
    if len(versions) > 1:
        raise ValueError('Use one Unity editor version per batch: ' + ', '.join(sorted(versions)))
    version = next(iter(versions), '')
    if settings.get('editor'):
        editors = [Path(settings['editor']).resolve()]
    else:
        hub = Path(os.environ.get('ProgramFiles', 'C:/Program Files'))/'Unity/Hub/Editor'
        editors = [hub/version/'Editor/Unity.exe'] if version else sorted(hub.glob('2022.3.*/Editor/Unity.exe'),
            key=lambda p: tuple(map(int, re.findall(r'\d+', p.parents[1].name))), reverse=True)
    for editor in editors:
        if editor.is_file() and editor.name.lower() == 'unity.exe':
            if not (editor.parent/'Data/PlaybackEngines/AndroidPlayer').is_dir():
                raise RuntimeError('Install Android Build Support for ' + str(editor))
            return editor, version or editor.parents[1].name
    raise FileNotFoundError('Select Unity.exe in Unity shader analysis. Project version: ' + version)


class Stage:
    def __init__(self, base, project, source, editor):
        self.base = base
        self.project = project
        self.source = source
        self.editor = editor
        self.allowed_roots = [Path(project).resolve() if project else source.parent.resolve()]
        self.cg = editor.parent/'Data/CGIncludes'
        self.copied = {}
        self.packages = {}
        self.unresolved = []
        self.dependencies = {}
        self.lock = {}
        self.manifest = {}
        if project and (project/'Packages/packages-lock.json').exists():
            self.lock = json.loads(read(project/'Packages/packages-lock.json')).get('dependencies', {})
        if project and (project/'Packages/manifest.json').exists():
            self.manifest = json.loads(read(project/'Packages/manifest.json')).get('dependencies', {})

    @staticmethod
    def _package_info(path):
        descriptor = path/'package.json'
        if descriptor.is_file():
            try:
                info = json.loads(read(descriptor))
                return info if isinstance(info, dict) else {}
            except (OSError, ValueError):
                pass
        return {}

    def logical_path(self, path):
        """A stable Unity path for matching sources across projects and package versions."""
        for name, root in self.packages.items():
            if root and root in path.parents:
                return 'Packages/' + name + '/' + path.relative_to(root).as_posix()
        if self.project and self.project in path.parents:
            parts = path.relative_to(self.project).parts
            package_index = (1 if parts[0] == 'Packages' else
                             2 if parts[:2] == ('Library', 'PackageCache') else None)
            if package_index and len(parts) > package_index + 1:
                root = self.project.joinpath(*parts[:package_index + 1])
                name = self._package_info(root).get('name')
                if isinstance(name, str) and name and self._package_root(name) == root:
                    return 'Packages/' + name + '/' + path.relative_to(root).as_posix()
            return path.relative_to(self.project).as_posix()
        cg = self.cg.resolve()
        if cg in path.parents:
            return 'CGIncludes/' + path.relative_to(cg).as_posix()
        if not self.project and self.source.parent in path.parents:
            return path.relative_to(self.source.parent).as_posix()
        return path.name

    def _package_root(self, package):
        if package in self.packages:
            return self.packages[package]
        if not self.project or not re.fullmatch(r'[a-zA-Z0-9][\w.-]*', package):
            self.packages[package] = None
            return None

        item = self.lock.get(package, {})
        declared = str(self.manifest.get(package, ''))
        version = str(item.get('version') or declared)
        package_hash = str(item.get('hash', ''))
        packages_dir = self.project/'Packages'
        candidates = [packages_dir/package]

        # Embedded and local packages are represented in packages-lock by a
        # manifest-relative file: URI. Resolve that path before looking in the
        # PackageCache, since embedded package directory names can include a
        # version suffix (for example universal@14.0.12).
        for value in dict.fromkeys((version, declared)):
            if value.lower().startswith('file:'):
                relative = value[5:].split('#', 1)[0]
                candidate = Path(relative)
                if not candidate.is_absolute():
                    candidate = packages_dir/candidate
                candidates.append(candidate)

        embedded = sorted(packages_dir.glob(package+'@*'))
        if not version.lower().startswith('file:'):
            if version:
                candidates.extend(p for p in embedded if p.name == package+'@'+version)
            elif len(embedded) == 1:
                candidates.extend(embedded)

        cache = self.project/'Library/PackageCache'
        if re.fullmatch(r'[\w.+-]+', version):
            candidates.append(cache/(package+'@'+version))
        if re.fullmatch(r'[\w.+-]+', package_hash):
            candidates.append(cache/(package+'@'+package_hash))

        # An unresolved lock may still have a single cached copy. If multiple
        # versions are present, do not silently compile against an arbitrary
        # one. Resolve candidates by package.json name and the locked version
        # where the folder name does not identify a version itself.
        cached = sorted(cache.glob(package+'@*'))
        named, matching = [], []
        for candidate in cached:
            info = self._package_info(candidate)
            if info.get('name') == package:
                named.append(candidate)
                if (package_hash and candidate.name.startswith(package+'@') and
                        re.fullmatch(r'[a-fA-F0-9]{7,}', candidate.name.split('@', 1)[1]) and
                        package_hash.startswith(candidate.name.split('@', 1)[1])):
                    matching.append(candidate)
                elif version and info.get('version') == version and not package_hash:
                    matching.append(candidate)
        if not version and not package_hash:
            matching = named
        if len(matching) == 1:
            candidates.extend(matching)

        selected = None
        seen = set()
        for candidate in candidates:
            try:
                candidate = candidate.resolve()
            except OSError:
                continue
            if candidate in seen or not candidate.is_dir():
                continue
            seen.add(candidate)
            package_name = self._package_info(candidate).get('name')
            if package_name and package_name != package:
                continue
            # A plain embedded folder may lack a descriptor. For suffixed or
            # cached folders require an exact match on the declared package name.
            if package_name == package or candidate.name == package:
                selected = candidate
                break

        if selected:
            self.allowed_roots.append(selected)
        self.packages[package] = selected
        return selected

    def locate(self, name, parent):
        name = name.replace('\\', '/')
        if name.startswith('/') or ':' in name or name.startswith('//'):
            raise ValueError('Absolute include path not supported: ' + name)
        candidates = [parent/name]
        # A nested include can use paths relative to the owning ShaderLab file.
        # Prefer its own siblings, then the host, before generic project roots.
        # Explicit Unity paths retain their existing asset and package resolution.
        if parent != self.source.parent and not name.startswith(('Assets/', 'Packages/')):
            candidates.append(self.source.parent/name)
        if self.project:
            if name.startswith('Packages/'):
                candidates = []
                package, separator, relative = name[9:].partition('/')
                if separator:
                    root = self._package_root(package)
                    if root:
                        candidates.append(root/relative)
            elif name.startswith('Assets/'):
                candidates = [self.project/name]
            else:
                candidates.extend([self.project/name, self.project/'Assets'/name])
        for path in candidates:
            path = Path(os.path.abspath(str(path)))
            if path.suffix.lower() not in TEXT or not path.is_file():
                continue
            resolved = path.resolve()
            if not any(root == resolved or root in resolved.parents for root in self.allowed_roots):
                raise ValueError('Include outside source root: ' + name)
            return resolved
        if not (self.cg/name).is_file() and name not in self.unresolved:
            self.unresolved.append(name)
        return None

    def prepare(self, path, text=None):
        if path in self.copied:
            return self.copied[path]
        index = len(self.copied)
        dest = self.base/('Source' + path.suffix.lower() if index == 0 else 'Dep%04d.hlsl' % index)
        self.copied[path] = dest
        if text is None:
            text = read(path)
        self.dependencies[str(path)] = metrics.digest(text.encode('utf8'))
        def replace(m):
            dep = self.locate(m.group(2), path.parent)
            if not dep:
                return m.group(0)
            return m.group(1) + self.prepare(dep).name + m.group(3)
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(INCLUDE.sub(replace, text), encoding='utf8')
        return dest


def keyword_sets(settings):
    sets = ['']
    for group in settings.get('keywords', []):
        keys = sorted(set(k for k in group.split() if k.strip('_')))
        if any(not re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*', k) for k in keys):
            raise ValueError('Invalid shader keyword set: ' + group)
        sets.append(' '.join(keys))
    return list(dict.fromkeys(sets))


def compute_inputs(file, job, index, work):
    # One kernel and one variant per asset, so no bundle ordering assumptions are needed.
    text = read(file)
    clean = re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.S)
    groups = metrics.variant_groups(clean, job['variantLimit'])[0]
    combos = list(job['keywords'])
    if job['variantLimit'] > 1:
        combos += [k if k != '∅' else '' for k in groups['combinations']]
    kernels = list(KERNEL.finditer(clean))
    if not kernels:
        raise ValueError('No #pragma kernel in ' + file.name)
    selected = 0
    for pos, kernel in enumerate(kernels):
        name = kernel.group(1)
        if job['passes'] and name.lower() not in [s.lower() for s in job['passes']] and str(pos) not in job['passes']:
            continue
        for keys in dict.fromkeys(combos):
            if set(keys.split()).intersection(groups['skipped']):
                continue
            source = KERNEL.sub('', clean)
            source = re.sub(r'(?m)^[ \t]*#\s*pragma[ \t]+(?:multi_compile\w*|shader_feature\w*|skip_variants)\b[^\r\n]*','',source)
            # Unity supports per-kernel defines following the kernel name.
            source = '#pragma kernel {} {} {}\n'.format(name, kernel.group(2).strip(), keys) + source
            asset = file.with_name('Kernel%04d.compute' % selected)
            asset.write_text(source, encoding='utf8')
            selected += 1
            yield dict(index=index, asset=asset.relative_to(work).as_posix(), kernel=name, keywords=keys)
    if not selected:
        raise ValueError('No matching compute kernel')
    file.unlink()


def compile_batch(work, files, sources, settings, output, progress):
    projects = [project_of(p) for p in files]
    editor, version = unity_editor(settings, projects)
    project = work/'Project'
    (project/'Assets/Editor').mkdir(parents=True)
    (project/'Packages').mkdir()
    (project/'ProjectSettings').mkdir()
    (project/'Packages/manifest.json').write_text('{"dependencies":{}}', encoding='utf8')
    (project/'ProjectSettings/ProjectVersion.txt').write_text('m_EditorVersion: '+version+'\n',encoding='utf8')
    shutil.copyfile(str(HERE/'BreadUnityCompiler.cs'),str(project/'Assets/Editor/BreadUnityCompiler.cs'))
    stages = settings.get('stages') or ['vert','frag','comp']
    job = dict(inputs=[], api=settings.get('api') or 'Vulkan', keywords=keyword_sets(settings),
               passes=[str(s) for s in settings.get('passes',[])], lods=settings.get('lods',[]),
               variantLimit=max(1,min(256,int(settings.get('variantLimit',1)))))
    if job['api'] not in ('Vulkan','GLES3'):
        raise ValueError('Expected Vulkan or GLES3')
    for index,(file,root,src) in enumerate(zip(files,projects,sources)):
        try:
            compute = file.suffix.lower()=='.compute'
            if not set(stages).intersection(['comp'] if compute else ['vert','frag']):
                src['warnings'].append('No selected stages for this file')
                continue
            if not file.is_file():
                raise FileNotFoundError(str(file))
            stage = Stage(project/'Assets'/('Source%03d' % index), root, file, editor)
            src['sha256'] = metrics.digest(file.read_bytes())
            asset = stage.prepare(file)
            src['dependencies'] = stage.dependencies
            src['unresolvedIncludes'] = stage.unresolved
            if compute:
                job['inputs'].extend(list(compute_inputs(asset,job,index,project)))
            else:
                job['inputs'].append(dict(index=index,asset=asset.relative_to(project).as_posix(),
                                          kernel='',keywords=''))
            progress('Staged {} ({} source files)'.format(file.name,len(stage.copied)))
        except Exception as exc:
            src['errors'].append(str(exc))
    if not job['inputs']:
        return dict(version=version,records=[])
    (project/'Job.json').write_text(json.dumps(job,ensure_ascii=False),encoding='utf8')
    log=output/'Unity.log'
    args=[str(editor),'-batchmode','-nographics','-quit','-projectPath',str(project),
          '-buildTarget','Android','-executeMethod','BreadUnityCompiler.Run','-logFile',str(log)]
    progress('Unity Android {} · {} · {}'.format(job['api'],version,log))
    # Background Unity services can outlive the Editor and lock an inherited
    # working directory. Give them the stable editor directory.
    run = subprocess.run(args,cwd=str(editor.parent),creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),
                         timeout=1800,stdout=subprocess.DEVNULL,stderr=subprocess.STDOUT)
    result = project/'Compiled/index.json'
    if run.returncode or not result.is_file():
        raise RuntimeError('Unity failed ({}). See {}'.format(run.returncode, log))
    return json.loads(read(result))
