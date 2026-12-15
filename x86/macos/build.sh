#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# build.sh OUT.plist: builds xnu-hidpi for macOS and puts it, its LaunchDaemon and its LaunchAgent in a list of files for
# x86/xnu86's files= (written to /Library by macOS itself at the next start).
set -eu
DVM=${DVM:-$HOME/w/dvm}; SDK=$DVM/toolchains/sdks/MacOSX26.1.sdk; H=$(cd "$(dirname "$0")" && pwd); W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
clang -target x86_64-apple-macos13 -isysroot "$SDK" -O2 -Wall -Wno-deprecated-declarations -c "$H/xnu-hidpi.c" -o "$W/o"
ld64.lld -arch x86_64 -platform_version macos 13.0 26.1 -syslibroot "$SDK" -lSystem -framework CoreGraphics -framework CoreFoundation -adhoc_codesign -o "$W/xnu-hidpi" "$W/o"
python3 - "$W/xnu-hidpi" "$1" <<'PY'
import plistlib, sys
P = '/Library/Application Support/xnu-hidpi'
job = lambda **k: plistlib.dumps(dict(Label='org.xnulinux.hidpi', ProgramArguments=[P], RunAtLoad=True, **k))
f = [(P[1:], open(sys.argv[1], 'rb').read(), 0o755), ('Library/LaunchDaemons/org.xnulinux.hidpi.plist', job(), 0o644),
     ('Library/LaunchAgents/org.xnulinux.hidpi.plist', job(LimitLoadToSessionType='Aqua'), 0o644),
     ('Library/Application Support/.xnu-hidpi-pad', bytes(3 << 20), 0o644)]    # the loader hands over 4 MiB or more
plistlib.dump([dict(path=p, data=d, mode=m, uid=0, gid=0) for p, d, m in f], open(sys.argv[2], 'wb'))
PY
