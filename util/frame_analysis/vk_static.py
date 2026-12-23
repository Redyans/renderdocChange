"""Read Vulkan SPIR-V modules from an RDC without executing GPU commands."""
import struct
from metrics import digest, spirv


# SPIR-V ExecutionModel values for the six stages understood by BreadFrames.
STAGES = {0:'vert', 1:'tesc', 2:'tese', 3:'geom', 4:'frag', 5:'comp'}


def entry_points(blob):
    spirv(blob)  # Validate header and instruction lengths before walking words.
    pos = 20
    while pos < len(blob):
        op, words = struct.unpack_from('<HH', blob, pos)
        end = pos + words * 4
        if op == 15:  # OpEntryPoint, followed by execution model, ID and literal name.
            if words < 4:
                raise ValueError('Truncated SPIR-V entry point')
            model = struct.unpack_from('<I', blob, pos + 4)[0]
            name = blob[pos+12:end].split(b'\0', 1)
            if len(name) != 2 or not name[0]:
                raise ValueError('Invalid SPIR-V entry point')
            yield STAGES.get(model), name[0].decode('utf8')
        pos = end


def extract(cap, folder, meta, progress, replay_error=None):
    if meta['driver'] != 'Vulkan':
        raise ValueError('Offline SPIR-V analysis requires a Vulkan RDC')
    progress('Reading Vulkan shader modules without GPU replay')
    sd = cap.GetStructuredData()
    buffers = sd.buffers
    shaders, warnings = {}, []
    (folder/'shaders').mkdir(exist_ok=True)
    for chunk in sd.chunks:
        if chunk.name != 'vkCreateShaderModule':
            continue
        info = chunk.FindChild('CreateInfo')
        code = info.FindChild('pCode') if info is not None else None
        size = info.FindChild('codeSize') if info is not None else None
        if code is None or size is None or code.data.basic.u >= len(buffers):
            warnings.append('Missing Vulkan shader module data')
            continue
        blob = buffers[code.data.basic.u]
        if len(blob) != size.data.basic.u:
            warnings.append('Vulkan shader module length mismatch')
            continue
        try:
            entries = list(entry_points(blob))
        except ValueError as err:
            warnings.append(str(err))
            continue
        h = digest(blob)
        for i, (stage, entry) in enumerate(entries):
            if not stage:
                warnings.append('Unsupported execution model in ' + h)
                continue
            key = stage + '-' + h + '-' + entry
            if key in shaders:
                continue
            # Names inside a capture are data, never filesystem paths.
            filename = 'shaders/{}-{}.{}.spv'.format(h, i, stage)
            (folder/filename).write_bytes(blob)
            shaders[key] = dict(stage=stage, entry=entry, sha256=h, encoding='SPIRV',
                                file=filename, events=[], defines=[], entryCount=len(entries))
    if not shaders:
        raise RuntimeError('No supported vkCreateShaderModule SPIR-V entries found. ' +
                           (replay_error or ''))
    if replay_error:
        warnings.insert(0, replay_error)
    progress('Static SPIR-V entries: {}'.format(len(shaders)))
    return dict(meta, api='Vulkan', staticOnly=True, replayError=replay_error,
                shaders=shaders, warnings=warnings, events=[], output=None, gpuMs=None,
                measured=0, passes={}, combinations={}, replacements=[])
