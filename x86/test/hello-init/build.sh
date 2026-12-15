#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# hello-init: a static x86_64 Mach-O, built on Linux with the toolchain of x86/xnu-build/env.sh  ->  $1 (default ./launchd)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
DVM=${DVM:-$HOME/w/dvm}
TC=$DVM/toolchains/linux
OUT=${1:-$HERE/launchd}
"$TC"/binx86/target-clang -target x86_64-apple-macos26.0 -c "$HERE/hello.s" -o "$OUT.o"
"$TC"/toolchain/bin/aarch64-apple-darwin-ld -arch x86_64 -static -e start -platform_version macos 26.0 26.0 -o "$OUT" "$OUT.o"
rm -f "$OUT.o"
