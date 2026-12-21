"""Local batch entry point. Run with BreadFrames.exe [--batch plan.json | capture.rdc]."""
import json
import os
import sys
import time
import traceback
from pathlib import Path

HERE = Path(__file__).resolve().parent


def write(file, data):
    tmp = file.with_suffix('.tmp')
    with tmp.open('w', encoding='utf8') as stream:
        json.dump(data, stream, ensure_ascii=False, allow_nan=False, separators=(',',':'))
    tmp.replace(file)


def load(file):
    return json.loads(Path(file).read_text(encoding='utf-8-sig'))


def image_metrics(a, b, tolerance):
    from PySide2.QtGui import QImage
    # Compare all RGB pixels at native size. Qt normalises different PNG scanline formats.
    import ctypes
    aa, bb = [QImage(str(p)).convertToFormat(QImage.Format_RGB32) for p in (a,b)]
    if aa.isNull() or bb.isNull():
        raise RuntimeError('PNG decode failed')
    if aa.size() != bb.size():
        return {'status':'resolution-mismatch','a':[aa.width(),aa.height()],'b':[bb.width(),bb.height()]}
    import array
    def pixels(img):
        buf = img.constBits()
        return array.array('I', ctypes.string_at(buf,img.byteCount()) if isinstance(buf,int) else bytes(buf))
    l, r = pixels(aa), pixels(bb)
    if not len(l)==len(r)==aa.width()*aa.height():
        raise ValueError('Unexpected pixel count')
    error = count = peak = 0
    for u,v in zip(l,r):
        if u==v:
            continue
        x,y,z = abs((u&255)-(v&255)),abs(((u>>8)&255)-((v>>8)&255)),abs((u>>16)-(v>>16))
        m = max(x,y,z)
        peak = max(peak,m)
        count += int(m > tolerance)
        error += x+y+z
    return dict(status='measured',pixels=len(l),changed=count,ratio=count/len(l),
                meanAbs=error/(len(l)*3),peak=peak,tolerance=tolerance)


def collect(rd, item, folder, options, progress):
    from replay import inspect
    path = Path(item['file']).resolve()
    target = item.get('target','local')
    meta = {'file':str(path),'target':target,'bytes':path.stat().st_size,
            'label':item.get('label') or path.stem, 'build':item.get('build','')}
    cap = remote = controller = android = None
    try:
        cap = rd.OpenCaptureFile()
        check(cap.OpenFile(str(path),'',None))
        meta['driver'] = cap.DriverName()
        thumb = cap.GetThumbnail(rd.FileType.PNG,1024)
        if thumb.data:
            (folder/'thumbnail.png').write_bytes(thumb.data)
            meta['thumbnail'] = 'thumbnail.png'
        if target == 'thumbnail':
            return dict(meta, events=[], shaders={}, warnings=['Thumbnail only'],output=None,
                        passes={},combinations={},measured=0,gpuMs=None)
        if target != 'local':
            cap.Shutdown()
            cap = None
            if not target.startswith('adb://'):
                raise ValueError('Select a connected Android device')
            android = rd.GetDeviceProtocolController('adb')
            if target[6:] not in android.GetDevices():
                raise RuntimeError('Android device offline: '+target)
            progress('Connect '+target)
            check(android.StartRemoteServer(target))
            status,remote = rd.CreateRemoteServerConnection(target)
            check(status)
            start = time.perf_counter()
            name = remote.CopyCaptureToRemote(str(path),None)
            if not name:
                raise RuntimeError('Upload failed')
            meta['uploadSeconds'] = time.perf_counter()-start
            progress('Open '+path.name)
            start = time.perf_counter()
            status,controller = remote.OpenCapture(rd.RemoteServer.NoPreference,name,rd.ReplayOptions(),None)
        else:
            start = time.perf_counter()
            status,controller = cap.OpenCapture(rd.ReplayOptions(),None)
        check(status)
        meta['openSeconds'] = time.perf_counter()-start
        meta.update(inspect(controller,folder,dict(options,edits=item.get('edits',options.get('edits',[]))),progress))
        return meta
    finally:
        try:
            if controller:
                if remote:
                    remote.CloseCapture(controller)
                else:
                    controller.Shutdown()
        finally:
            if cap:
                cap.Shutdown()
            if remote:
                remote.ShutdownConnection()
                android.GetDevices()


def check(status):
    if not status.OK():
        raise RuntimeError(str(status))


def run(plan):
    import renderdoc as rd
    import metrics
    from report import render
    root = Path(plan['out']).resolve()
    root.mkdir(parents=True,exist_ok=False)
    def progress(msg):
        with (root/'progress.log').open('a',encoding='utf8') as s:
            s.write(msg+'\n')
    options = plan.get('options',{})
    threshold = int(options.get('tolerance',3))
    ratio = float(options.get('maxChanged',0.01))
    if not 0 <= threshold <= 255 or not 0 <= ratio <= 1:
        raise ValueError('Invalid image thresholds')
    results = dict(schema=1,frames=[],comparisons=[],sources=[],errors=[],maxChanged=ratio,
                   tolerance=threshold,options=options)
    for source in plan.get('sources',[]):
        try:
            groups = metrics.variant_groups(Path(source).read_text(encoding='utf-8-sig'))
            results['sources'].append(dict(file=source,programs=groups))
        except Exception as err:
            results['errors'].append(str(err))
    rd.InitialiseReplay(rd.GlobalEnvironment(),[])
    try:
        results['core'] = rd.GetVersionString()
        items = plan.get('frames',[])
        cached_ops = {}
        compiler = HERE.parent/'replaylab'/'tools'/'glslang.exe'
        for i,item in enumerate(items):
            name = 'frame-{:03d}'.format(i+1)
            folder = root/name
            folder.mkdir()
            progress('{}/{} {}'.format(i+1,len(items),item['file']))
            try:
                f = collect(rd,item,folder,options,progress)
                f['dir'] = name
                progress('Shader statistics')
                for key, shader in f['shaders'].items():
                    if key not in cached_ops:
                        try:
                            cached_ops[key] = metrics.instruction_count((folder/shader['file']).read_bytes(),
                                shader['stage'], shader['encoding'], compiler)
                        except Exception as ex:
                            cached_ops[key] = {'unavailable':str(ex)}
                    shader['ops'] = cached_ops[key]
                for edit in f.get('replacements',[]):
                    if edit.get('success'):
                        edit['delta'] = image_metrics(folder/f['output'],folder/edit['output'],threshold)
                        edit['changed'] = edit['delta'].get('changed',0)>0
                write(folder/'frame.json', f)
                results['frames'].append(f)
                if i==0:
                    base = f
                elif results['frames'][0].get('dir')=='frame-001':
                    diff = dict(a=base['dir'], b=name, rows=metrics.compare(base,f),status='review')
                    if base.get('output') and f.get('output'):
                        diff['image'] = delta = image_metrics(root/base['dir']/base['output'],
                                                              folder/f['output'],threshold)
                        if (delta.get('status')=='measured' and not base['warnings'] and not f['warnings']
                            and base.get('build') and base['build']==f.get('build')
                            and base['driver']==f['driver'] and base['events'] and f['events']
                            and options.get('parameters',True) and not options.get('materialOnly')):
                            diff['status'] = 'image-fail' if delta['ratio']>ratio else 'image-pass'
                            if diff['status']=='image-pass' and any(r['match'] in ('added','removed') or
                                r['changes'] for r in diff['rows']):
                                diff['status']='review'
                    results['comparisons'].append(diff)
            except Exception:
                error = traceback.format_exc()
                progress(error)
                results['errors'].append(item['file']+'\n'+error)
    finally:
        rd.ShutdownReplay()
    write(root/'results.json',results)
    render(root,results)
    progress('Complete')
    if results['errors'] or not (results['frames'] or results['sources']):
        return 1
    if any(not e.get('success') for f in results['frames'] for e in f.get('replacements',[])):
        return 2
    if any(d['status']=='image-fail' for d in results['comparisons']):
        return 3
    if any(d['status']=='review' for d in results['comparisons']) or (len(items)>1 and not results['comparisons']):
        return 4
    return 0


def main():
    if len(sys.argv)==3 and sys.argv[1]=='--batch':
        return run(load(sys.argv[2]))
    from panel import show
    return show(sys.argv[1:])


if __name__=='__main__':
    try:
        sys.exit(main())
    except Exception:
        import tempfile
        Path(tempfile.gettempdir(),'BreadFrames-error-{}.log'.format(os.getpid())).write_text(
            traceback.format_exc(),encoding='utf8')
        raise
