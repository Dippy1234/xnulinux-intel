#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# apfs-mac.sh [LAUNCHD]: on a Mac, the APFS counterpart of disk.sh: a 64 MiB GPT disk image with one APFS volume
# (TestRoot) that holds LAUNCHD (default ./launchd, hello-init from build.sh) as /sbin/launchd, and /dev for devfs.
# Leaves apfs-test.cdr.gz (raw, gzipped) here; gunzip it on Linux for  insmod xnu86.ko disk=apfs-test.cdr xargs=rd=disk1s1
# (disk0s1 is the partition, disk1 the APFS container on it, disk1s1 the volume). Linux has no APFS writer of its own.
set -eu
LAUNCHD=${1:-launchd}
hdiutil detach /Volumes/TestRoot 2>/dev/null || true
rm -f apfs-test.dmg apfs-test.cdr apfs-test.cdr.gz
hdiutil create -size 64m -fs APFS -volname TestRoot -layout GPTSPUD apfs-test.dmg
hdiutil attach apfs-test.dmg
mkdir -p /Volumes/TestRoot/sbin /Volumes/TestRoot/dev
cp "$LAUNCHD" /Volumes/TestRoot/sbin/launchd
chmod 755 /Volumes/TestRoot/sbin/launchd
xattr -c /Volumes/TestRoot/sbin/launchd
hdiutil detach /Volumes/TestRoot
hdiutil convert apfs-test.dmg -format UDTO -o apfs-test
gzip -9 apfs-test.cdr
rm -f apfs-test.dmg
ls -lh apfs-test.cdr.gz
