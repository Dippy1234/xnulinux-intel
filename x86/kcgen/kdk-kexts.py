#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Apple's Intel kexts for a boot kernel collection: the Kernel Debug Kit that x86/xnu-build/setup.sh fetched (through
macOS-DroidVM's setup-env.py, into $DVM/out/x12377/kdk-cache) carries every kext of macOS 26 as a standalone bundle,
the x86_64 slice next to arm64e. This takes System/Library/Extensions out of it; nothing of it is kept in this
repository.

  DVM=~/w/dvm kdk-kexts.py OUTDIR [KDK.dmg]      -> OUTDIR/System/Library/Extensions/*.kext

KDK.dmg, if given, is another Kernel Debug Kit (Dortania's KdkSupportPkg releases have one per macOS build): the
kexts should be the build of the macOS whose user space they serve (its Sandbox profiles, APFS ioctls, ...).
"""
import importlib.util, os, sys, tempfile
from pathlib import Path


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    x = Path(os.environ.get('DVM', Path.home() / 'w/dvm')) / 'out/x12377'
    dmgs = sorted((x / 'kdk-cache').glob('Kernel_Debug_Kit_*.dmg'))
    if not dmgs or not (x / 'kdk-headers.py').exists():
        sys.exit(f'kdk-kexts: no KDK under {x} (run x86/xnu-build/setup.sh first)')
    dmg = Path(sys.argv[2]) if len(sys.argv) == 3 else dmgs[-1]
    spec = importlib.util.spec_from_file_location('kdk_headers', x / 'kdk-headers.py')
    kh = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(kh)
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=os.environ.get('TMPDIR')) as work:
        pkg = kh.copy_pkg(dmg.resolve(), Path(work))
        offset, length, _ = kh.xar_entries(pkg)['KDK.pkg/Payload']
        with open(pkg, 'rb') as handle:
            handle.seek(offset)
            n = kh.extract_cpio(kh.Stream(kh.pbzx_chunks(handle, length)), ('System/Library/Extensions/',), out)
    print(f'kdk-kexts: {n} files from {dmg.name} in {out}')


if __name__ == '__main__':
    main()
