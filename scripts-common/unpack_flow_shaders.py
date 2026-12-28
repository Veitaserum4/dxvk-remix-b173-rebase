"""Unpacks the SPIR-V headers of NVIDIA Flow's shaders from the JaneX submodule (submodules/janex/flow/prebuilt).

Usage: unpack_flow_shaders.py <submodules/janex/flow> <output folder> <stamp file>

Next to them it writes NvFlowTypes.h without dllexport, which the Flow library force-includes, so that d3d9.dll does not
export Flow's functions.
"""
import shutil
import sys
import tarfile
from pathlib import Path


def main():
    flow, output, stamp = (Path(argument) for argument in sys.argv[1:4])
    archive = flow / 'prebuilt/vulkan-shaders.tar.xz'
    if output.exists():
        shutil.rmtree(output)
    output.mkdir(parents=True)
    with tarfile.open(archive) as tar:
        for member in tar.getmembers():
            name = Path(member.name)
            if not member.isfile() or name.is_absolute() or '..' in name.parts:
                sys.exit(f'{archive}: unexpected entry {member.name}')
            target = output / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(tar.extractfile(member).read())

    text = (flow / 'include/nvflow/NvFlowTypes.h').read_text(encoding='utf-8')
    text = text.replace('__declspec(dllexport)', '')
    shader_types = (flow / 'include/nvflow/shaders/NvFlowShaderTypes.h').resolve().as_posix()
    text = text.replace('#include "shaders/NvFlowShaderTypes.h"', f'#include "{shader_types}"')
    (output / 'NvFlowTypes.h').write_text(text, encoding='utf-8')
    stamp.write_text('// Written by scripts-common/unpack_flow_shaders.py.\n', encoding='utf-8')


if __name__ == '__main__':
    main()
