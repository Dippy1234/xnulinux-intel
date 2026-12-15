#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
xnulinux's own x86_64 kexts, built on Linux: each source compiled with the hosted kernel's own compile record (the
x86-obj tree of x86/xnu-build: its target, flags and include paths, C++ with -fapple-kext), then linked by
macOS-DroidVM's ld64 into an MH_KEXT_BUNDLE, as x86/kcgen/kcgen.py takes it, with the kext's Info.plist beside it.

  DVM=~/w/dvm build.py OUTDIR KEXTDIR...      -> OUTDIR/<name>.kext/Contents/{Info.plist,MacOS/<name>}

LLVM21_BIN (as in x86/xnu-build/env.sh): the directory of the clang to use in place of the record's.
"""
import json, os, plistlib, shutil, subprocess, sys
from pathlib import Path

DVM = Path(os.environ.get('DVM', Path.home() / 'w/dvm'))
OBJ = DVM / 'out/x12377/build/xnu/x86-obj/DEVELOPMENT_X86_64'
LD = DVM / 'toolchains/linux/toolchain/bin/aarch64-apple-darwin-ld'
RECIPES = {'.cpp': OBJ / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json', '.c': OBJ / 'osfmk/DEVELOPMENT/kmod.o.json'}
# the families' headers (IOKit/storage, ...) are the SDK's, after the kernel's own
SDK_KERNEL = DVM / 'toolchains/sdks/MacOSX26.1.sdk/System/Library/Frameworks/Kernel.framework/Headers'
KMOD_INFO = '''#include <mach/kmod.h>
%(decls)s
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(%(id)s, "%(version)s", %(start)s, %(stop)s)
'''


def recipe(path):
    return json.JSONDecoder().raw_decode(path.read_text())[0]


def compile_one(src, dst, first=()):
    r = recipe(RECIPES[src.suffix])
    args, cmd, i = r['arguments'], [], 0
    while i < len(args):
        v = args[i]
        if v == r['file']:
            cmd.append(str(src))
        elif v == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif v in ('-MF', '-MJ', '-MT', '-MQ'):
            i += 1
        elif v in ('-MD', '-MMD', '-Werror'):
            pass
        else:
            cmd.append(v)
        i += 1
    if 'LLVM21_BIN' in os.environ:
        cmd[0] = os.path.join(os.environ['LLVM21_BIN'], 'clang++' if src.suffix == '.cpp' else 'clang')
    cmd[1:1] = [a for d in first for a in ('-I', d)]
    cmd += ['-idirafter', str(SDK_KERNEL)]
    p = subprocess.run(cmd, cwd=r['directory'], capture_output=True, text=True)
    if p.returncode:
        sys.exit(f'build.py: {src}:\n{p.stderr}')


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out = Path(sys.argv[1]).resolve()
    for d in sys.argv[2:]:
        d = Path(d).resolve()
        info = plistlib.load(open(d / 'Info.plist', 'rb'))
        name = info['CFBundleExecutable']
        work = out / 'obj' / name
        work.mkdir(parents=True, exist_ok=True)
        objs, texts = [], ''
        first = []          # the include directories a kext asks for, before the kernel's own
        if (d / 'include-dirs').exists():
            first = [os.path.expanduser(v) for v in (d / 'include-dirs').read_text().split('\n') if v and v[0] != '#']
        for src in sorted(d.iterdir()):
            if src.suffix in RECIPES:
                o = work / (src.stem + '.o')
                compile_one(src.resolve(), o, first)
                objs.append(str(o))
                texts += src.read_text(errors='replace')
        if 'KMOD_EXPLICIT_DECL' not in texts:
            # the kext's kmod_info: its start and stop the arm64 port's (native_kext_*), or ones that do nothing
            native = 'native_kext_start' in texts
            start, stop = ('native_kext_start', 'native_kext_stop') if native else ('kext_start', 'kext_stop')
            decls = ('extern kern_return_t native_kext_start(kmod_info_t *, void *);\n'
                     'extern kern_return_t native_kext_stop(kmod_info_t *, void *);') if native else (
                'static kern_return_t kext_start(kmod_info_t *k, void *d) { (void)k; (void)d; return KERN_SUCCESS; }\n'
                'static kern_return_t kext_stop(kmod_info_t *k, void *d) { (void)k; (void)d; return KERN_SUCCESS; }')
            src = work / 'kmod_info.c'
            src.write_text(KMOD_INFO % dict(decls=decls, id=info['CFBundleIdentifier'],
                                            version=info['CFBundleVersion'], start=start, stop=stop))
            o = work / 'kmod_info.o'
            compile_one(src, o)
            objs.append(str(o))
        bundle = out / f'{name}.kext' / 'Contents'
        (bundle / 'MacOS').mkdir(parents=True, exist_ok=True)
        shutil.copy(d / 'Info.plist', bundle / 'Info.plist')
        exe = bundle / 'MacOS' / name
        p = subprocess.run([str(LD), '-arch', 'x86_64', '-kext', '-platform_version', 'macos', '26.0', '26.0',
                            '-o', str(exe)] + objs, capture_output=True, text=True)
        if p.returncode:
            sys.exit(f'build.py: linking {name}:\n{p.stderr}')
        print(f'build.py: {out / (name + ".kext")}')


if __name__ == '__main__':
    main()
