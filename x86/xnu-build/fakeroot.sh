#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# The headers-only SDK root the x86_64 kernel compiles and links against ($FAKEROOT): AvailabilityVersions, libplatform's
# and libdispatch's kernel headers, the tree's own installhdrs for X86_64, and libfirehose_kernel.a for x86_64.
# The x86_64 counterpart of macOS-DroidVM's setup-env.py fakeroot() (arm64e, iPhoneOS).
set -eu
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
. "$HERE/env.sh"
JOBS=${JOBS:-4}
LOGS=$X/build/fakeroot-x86-logs
mkdir -p "$LOGS" "$FAKEROOT"
if [ ! -e "$FAKEROOT/usr/local/libexec/availability.pl" ]; then
  make -C $X/refer-AvailabilityVersions install -j$JOBS OBJROOT=$X/build/availability-x86 SYMROOT=$X/build/availability-x86 \
    DSTROOT=$FAKEROOT CMAKE=/usr/bin/cmake NINJA=/usr/bin/ninja > $LOGS/availability.log 2>&1
fi
# xnu's make reads availability.pl from SDKROOT (bsd/sys/make_symbol_aliasing.sh)
mkdir -p $SDK/usr/local/libexec
cp -p $FAKEROOT/usr/local/libexec/availability.pl $SDK/usr/local/libexec/
mkdir -p $FAKEROOT/usr/local/include/os $FAKEROOT/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform
cp -a $X/refer-libplatform/include/. $X/refer-libplatform/private/. $FAKEROOT/usr/local/include/
cp -a $X/refer-libplatform/private/platform/. $FAKEROOT/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform/
for h in $X/refer-libdispatch/os/*.h; do
  unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 -UOS_VOUCHER_ACTIVITY_SPI "$h" > $FAKEROOT/usr/local/include/os/$(basename $h) || [ $? = 1 ]
done
mkdir -p $FAKEROOT/AppleInternal
# The tree's exported headers. Its iig outputs come from macOS-DroidVM's k27/iig (Apple's iig is Xcode's, not public),
# newer than their sources so make keeps them.
# (the same outputs for X86_64: iig's C++ does not depend on the architecture)
for O in $X/build/xnu/hdrsx86-obj $X/build/xnu/x86-obj; do
  mkdir -p $O/DEVELOPMENT_X86_64 $O/RELEASE_X86_64
  cp -r --no-preserve=timestamps $DVM/k27/iig/DEVELOPMENT_ARM64_BCM2837/. $O/DEVELOPMENT_X86_64/
  cp -r --no-preserve=timestamps $DVM/k27/iig/DEVELOPMENT_ARM64_BCM2837/. $O/RELEASE_X86_64/
  [ -d $O/RELEASE_X86_64/iokit/DEVELOPMENT ] && cp -r --no-preserve=timestamps $O/RELEASE_X86_64/iokit/DEVELOPMENT/. $O/RELEASE_X86_64/iokit/RELEASE/ 2>/dev/null || true
done
OBJ=hdrsx86 bash "$HERE/build.sh" installhdrs > $LOGS/installhdrs.log 2>&1 || { tail -30 $LOGS/installhdrs.log; exit 1; }
cp -a $X/build/xnu/hdrsx86-dst/. $FAKEROOT/
# libfirehose_kernel.a for x86_64
K=$FAKEROOT/System/Library/Frameworks/Kernel.framework/Versions/A
mkdir -p $X/build/firehose-x86_64 $FAKEROOT/usr/local/lib/kernel
xcrun clang -target x86_64-apple-macos26.0 -isysroot $SDK -ffreestanding -nostdinc -fno-stack-protector -mno-implicit-float \
  -mkernel -fblocks -O2 -std=gnu11 -DKERNEL=1 -DDISPATCH_USE_DTRACE=0 -DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1 \
  -DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0 -Wno-packed -Wno-deprecated-declarations -I $X/refer-libdispatch \
  -I $K/PrivateHeaders -I $K/Headers -I $FAKEROOT/usr/local/include/os -I $FAKEROOT/usr/local/include/firehose \
  -I $X/xnu-m/EXTERNAL_HEADERS -I $SDK/usr/include -I $(xcrun clang -print-resource-dir)/include \
  -c $X/refer-libdispatch/src/firehose/firehose_buffer.c -o $X/build/firehose-x86_64/firehose_buffer.o
rm -f $FAKEROOT/usr/local/lib/kernel/libfirehose_kernel.a
xcrun ar rcs $FAKEROOT/usr/local/lib/kernel/libfirehose_kernel.a $X/build/firehose-x86_64/firehose_buffer.o
echo "fakeroot ready: $FAKEROOT"
