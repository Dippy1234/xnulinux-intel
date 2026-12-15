#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Prepares a macOS-DroidVM workspace ($DVM, default ~/w/dvm) to build XNU for x86_64 macOS on an x86_64 Linux host:
#   1. macOS-DroidVM's toolchain (cctools-port's ld64, MIG) and its xnu-12377.121.6 tree (out/k27/xnu), as its
#      setup-env.py makes them, without Apple's compiler (upstream LLVM 21 compiles: /usr/lib/llvm-21/bin)
#   2. compiler adapters for x86_64-apple-macos against the macOS 26.1 SDK (toolchains/linux/binx86)
#   3. the Linux build overrides for it (out/x12377/gunyah-linux-x86.mk)
#   4. the compiler-runtime stand-in (rt/kernel_rt.c), this directory's patches on the tree, the headers root (fakeroot.sh)
# Then: build.sh  (CONFIG=DEVELOPMENT by default) makes out/x12377/build/xnu/x86-obj/DEVELOPMENT_X86_64/kernel.development
set -eu
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DVM=${DVM:-$HOME/w/dvm}
JOBS=${JOBS:-$(nproc)}
LLVM21_BIN=${LLVM21_BIN:-$([ -x /usr/lib/llvm-21/bin/clang ] && echo /usr/lib/llvm-21/bin || echo /usr/lib64/llvm21/bin)}
[ -x "$LLVM21_BIN/clang" ] || { echo "LLVM 21 is needed in /usr/lib/llvm-21 or /usr/lib64/llvm21 (clang21 + llvm21)"; exit 1; }
export PATH="$LLVM21_BIN:$PATH"
if [ ! -d "$DVM" ]; then
  git clone -q https://github.com/Droid-VM/macOS-DroidVM "$DVM"
fi
cd "$DVM"
# 1. as xnulinux's scripts/vm-xnu-build.sh: no Darling/AppleClang; honour $LLVM21_BIN (Fedora uses /usr/lib64/llvm21/bin)
python3 - "$LLVM21_BIN" <<'PY'
import sys
llvm_bin = sys.argv[1]
p='scripts/setup-env.py'; s=open(p).read()
a=s.find("    apple = linux / 'appleclang'"); b=s.find("    # bin26: the kernel's adapters")
if a>0 and b>a:
    s=s[:a]+"    # (xnulinux) no Darling/AppleClang: native_compile builds the kernel with host LLVM\n"+s[b:]
s = s.replace("    llvm = LOCK['host']['llvm']['bin']", f"    llvm = '{llvm_bin}'")
open(p,'w').write(s)
PY
[ -e toolchains/linux/bin26/linux-toolchain.json ] || python3 scripts/setup-env.py toolchain --jobs $JOBS
python3 -c "
import importlib.util as u
s = u.spec_from_file_location('setup_env', 'scripts/setup-env.py'); m = u.module_from_spec(s); s.loader.exec_module(m)
m.X.mkdir(parents=True, exist_ok=True)
for name in ('refer-libdispatch', 'refer-libplatform', 'refer-AvailabilityVersions'):
    m.git_pinned(m.LOCK['git'][name])
m.kernel_tree(); m.gunyah_mk(); m.kdk()
"
. "$HERE/env.sh"
# 2. the adapters: macOS-DroidVM's darwin-tool.py, also answering for the macosx SDK
mkdir -p $TC/binx86
sed 's/if sdk not in ("iphoneos", config\["sdk"\]):/if sdk not in ("iphoneos", "macosx", config["sdk"]):/' \
  $DVM/compat/xnu-linux/linux/darwin-tool.py > $TC/binx86/darwin-tool.py
chmod +x $TC/binx86/darwin-tool.py
for n in xcrun target-clang target-clang++ target-iig plutil ditto; do ln -sfn darwin-tool.py $TC/binx86/$n; done
# 3. the overrides, and 4. the runtime stand-in they link
mkdir -p $X/build/x86-rt
RT=$X/build/x86-rt/libxnulinux_kernel_rt.a
python3 - "$DVM" "$RT" "$LLVM21_BIN" <<'PY'
import json, sys
from pathlib import Path
R = Path(sys.argv[1]); TC = R / 'toolchains/linux'; rt = sys.argv[2]; llvm_bin = sys.argv[3]
c = json.loads((TC / 'bin26/linux-toolchain.json').read_text())
sdk = R / 'toolchains/sdks/MacOSX26.1.sdk'
c['sdk'] = str(sdk); c['sdk_version'] = json.loads((sdk / 'SDKSettings.json').read_text())['Version']
c['tools']['clang'] = str(TC / 'binx86/target-clang'); c['tools']['clang++'] = str(TC / 'binx86/target-clang++')
(TC / 'binx86/linux-toolchain.json').write_text(json.dumps(c, indent=2) + '\n')
mk = (R / 'out/x12377/gunyah-linux.mk').read_text()
mk = mk.replace(str(TC / 'bin26'), str(TC / 'binx86')).replace(str(R / 'toolchains/sdks/ios-sdks/iPhoneOS26.5.sdk'), str(sdk)).replace('/usr/lib/llvm-21/bin', llvm_bin)
if not Path('/usr/lib/x86_64-linux-gnu/libbsd.a').exists():
    mk = mk.replace('/usr/lib/x86_64-linux-gnu/libbsd.a /usr/lib/x86_64-linux-gnu/libmd.a', '-lbsd')
out = []
for line in mk.splitlines():
    if line.startswith('override SDKVERSION :='):
        line = 'override SDKVERSION := ' + c['sdk_version']
    elif line.startswith('override PLATFORM :='):
        line = 'override PLATFORM := MacOSX'
    elif line.startswith('override LD_KERNEL_LIBS :='):
        line = 'override LD_KERNEL_LIBS := ' + rt
    out.append(line)
(R / 'out/x12377/gunyah-linux-x86.mk').write_text('\n'.join(out) + '\n')
PY
xcrun clang -target x86_64-apple-macos26.0 -mkernel -ffreestanding -O2 -isysroot $SDK -c "$HERE/rt/kernel_rt.c" -o $X/build/x86-rt/kernel_rt.o
rm -f $RT && xcrun ar rcs $RT $X/build/x86-rt/kernel_rt.o
# the hosted interface shared with the loader, where the tree's sources find it
mkdir -p $DVM/out/k27/xnu/EXTERNAL_HEADERS/xnulinux_x86
cp "$HERE"/../include/xnulinux_x86_host.h $DVM/out/k27/xnu/EXTERNAL_HEADERS/xnulinux_x86/
# the tree's x86_64 fixes (macOS-DroidVM's series is arm64-only in places) and the hosted machine layer
for p in "$HERE"/patches/*.patch; do
  git -C $DVM/out/k27/xnu apply --reverse --check "$p" 2>/dev/null && continue	# applied already
  git -C $DVM/out/k27/xnu apply "$p" && echo "applied $(basename "$p")"
done
bash "$HERE/fakeroot.sh"
echo "ready: $HERE/build.sh"
