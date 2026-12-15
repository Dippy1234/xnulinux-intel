#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# make of the xnu-12377 tree for x86_64 macOS (x86/xnu-build/env.sh), into $X/build/xnu/$OBJ-{obj,sym,dst}.
#   build.sh [make target, default: build]     CONFIG=RELEASE|DEVELOPMENT  OBJ=name  JOBS=n  TREE=path (default: the k27 tree)
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
. "$HERE/env.sh"
TARGET=${1:-build}
OBJ=${OBJ:-x86}
TREE=${TREE:-$DVM/out/k27/xnu}
# XNULINUX_X86 reaches the assembly too through RC_NONARCH_CFLAGS (SFLAGS_GEN has no CFLAGS_EXTRA): seg.h's selectors.
# XNU_NATIVE_CS_HASH_CACHE: macOS 26's user space is signed with 16 KiB code-signing pages; the tree's hash cache
# (macOS-DroidVM's) validates them on this 4 KiB-page kernel, as Apple's own Intel kernel does.
# Upstream LLVM 21 is newer than the Apple clang this source expects: warnings it adds are not errors here
W="-DXNULINUX_X86=1 -DXNU_NATIVE_CS_HASH_CACHE=1 -Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override \
 -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding ${XNU_EXTRA_CFLAGS:-}"
cd "$X"
make -C "$TREE" "$TARGET" SDKROOT=macosx ARCH_CONFIGS=X86_64 KERNEL_CONFIGS=${CONFIG:-DEVELOPMENT} KDKROOT=$X/kdk \
  CFLAGS_EXTRA="$W" RC_NONARCH_CFLAGS="-DXNULINUX_X86=1" RC_DARWIN_KERNEL_VERSION=25.5.0 RC_ProjectSourceVersion=12377.121.6 \
  BUILD_LTO=0 BOUND_CHECKS=0 BUILD_WERROR=0 MAKEJOBS=-j${JOBS:-4} ${KEEP_GOING:+-k} \
  OBJROOT=$X/build/xnu/$OBJ-obj SYMROOT=$X/build/xnu/$OBJ-sym DSTROOT=$X/build/xnu/$OBJ-dst
