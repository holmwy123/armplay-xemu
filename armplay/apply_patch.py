#!/usr/bin/env python3
"""ArmPlay's changes to xemu (izzy2lost's Android port) before building it as a libretro core.

Run from the root of the xemu checkout:  python3 <this repo>/armplay/apply_patch.py <this repo>
Each change fails loudly if the code it expects has moved.
"""
import pathlib, shutil, sys

ours = pathlib.Path(sys.argv[1]).resolve()
root = pathlib.Path('.').resolve()
CPP = 'android/app/src/main/cpp'

def edit(rel, old, new, count=1):
    p = root / rel
    s = p.read_text()
    n = s.count(old)
    if n < count:
        sys.exit(f'apply_patch: {rel}: expected text not found:\n{old}')
    p.write_text(s.replace(old, new))
    print(f'patched {rel} ({n}x)')

# 1. The port's adrenotools patch (for its second, hakuX core) isn't in its repository: build adrenotools as it is
edit(f'{CPP}/CMakeLists.txt',
     '    PATCH_COMMAND git reset -q --hard && git clean -fdq && git apply\n'
     '      "${CMAKE_CURRENT_SOURCE_DIR}/../../../../hakux/patches/adrenotools-kgsl-context-priority.patch"\n',
     '')

# 2. The libretro front end, built beside the port's own library when ARMPLAY_LIBRETRO is on
lib = ours / 'armplay' / 'libretro'
if lib.exists():
    shutil.copytree(lib, root / CPP / 'armplay_libretro', dirs_exist_ok=True)
    p = root / CPP / 'CMakeLists.txt'
    p.write_text(p.read_text() + '\nif(ARMPLAY_LIBRETRO AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/armplay_libretro/CMakeLists.txt")\n'
                 '  include("${CMAKE_CURRENT_LIST_DIR}/armplay_libretro/CMakeLists.txt")\nendif()\n')
    print('added armplay_libretro')
