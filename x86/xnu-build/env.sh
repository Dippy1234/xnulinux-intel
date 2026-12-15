# SPDX-License-Identifier: GPL-2.0-only
# Sourced: the environment for building XNU (xnu-12377) for x86_64 macOS on Linux, on top of a macOS-DroidVM workspace
# ($DVM) whose `setup-env.py toolchain` and kernel tree (out/k27/xnu) are in place (x86/xnu-build/setup.sh).
DVM=${DVM:-$HOME/w/dvm}
X=$DVM/out/x12377
TC=$DVM/toolchains/linux
SDK=$DVM/toolchains/sdks/MacOSX26.1.sdk
FAKEROOT=$X/fakeroot-x86
export TMPDIR=$DVM/out/linux/tmp XDG_CACHE_HOME=$DVM/out/linux/cache
mkdir -p "$TMPDIR" "$XDG_CACHE_HOME"
LLVM21_BIN=${LLVM21_BIN:-$([ -x /usr/lib/llvm-21/bin/clang ] && echo /usr/lib/llvm-21/bin || echo /usr/lib64/llvm21/bin)}
export PATH=$DVM/compat/droidvm-linux/shims:$TC/binx86:$LLVM21_BIN:$PATH
export PYTHONPATH=$DVM/compat/droidvm-linux/pyhook:$TC/python-deps
export GUNYAH_APPLE_TARGET=x86_64-apple-macos26.0 GUNYAH_LINUX_BIN=$TC/binx86
export GUNYAH_LINUX=1 GUNYAH_LINUX_MAKEFILE=$X/gunyah-linux-x86.mk GUNYAH_LINUX_C_SUPPORT=0
export GUNYAH_LINUX_CC=$TC/binx86/target-clang GUNYAH_LINUX_CXX=$TC/binx86/target-clang++
export KERNEL_SDKROOT=$FAKEROOT
