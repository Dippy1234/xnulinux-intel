#!/bin/busybox sh
# SPDX-License-Identifier: GPL-2.0-only
/bin/busybox --install -s /bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
arg() { sed -n "s/.*fxk\.$1=\([^ ]*\).*/\1/p" /proc/cmdline; }
SECS=$(arg seconds); SECS=${SECS:-20}
CPUS=$(arg cpus); CPUS=${CPUS:-1}
echo "=== guest: Linux $(uname -r), $(grep -c ^processor /proc/cpuinfo) CPUs, cmdline: $(cat /proc/cmdline)"
echo "=== CPU flags: $(grep -m1 '^flags' /proc/cpuinfo | tr ' ' '\n' | grep -xE 'fsgsbase|pcid|smep|smap|pku|ospke|xsave|avx|avx2|la57|pti|rdpid|ibt|user_shstk|fred' | tr '\n' ' ')"
loc() { awk '/LOC:/{print $3}' /proc/interrupts; }
insmod /fki.ko || { echo "=== RESULT: fki did not load"; poweroff -f; }
# Linux keeps working on every CPU while the foreign world runs: forks, execs, page faults, TLB shootdowns, IPIs
( while :; do ls -R /sys/kernel >/dev/null 2>&1; done ) &
( while :; do taskset 2 sh -c 'cat /proc/self/maps >/dev/null'; done ) 2>/dev/null &
( i=0; while :; do i=$((i+1)); echo $i > /tmp/count; sleep 0.2; done ) &
L0=$(loc); C0=0
insmod /fxk.ko seconds=$SECS cpus=$CPUS || { echo "=== RESULT: fxk did not load"; dmesg | tail -20; poweroff -f; }
sleep $((SECS + 3))
L1=$(loc); C1=$(cat /tmp/count)
echo "=== CPU1 local timer interrupts during the run: $((L1 - L0)); the Linux user loop on CPU0 counted to $C1"
rmmod fxk; rmmod fki
dmesg | grep -E "fki:|fxk:"
echo "=== kernel complaints:"
dmesg | grep -v "ommand line" | grep -iE "bug:|warning:|stall|oops|panic|lockup|general protection|double fault|unknown reason|uhhuh|dazed" || echo "(none)"
if dmesg | grep -q "fxk: cpu.*: done:.*errors 0$" && ! dmesg | grep -qiE "bug:|warning:|stall|oops|lockup|general protection"; then echo "=== RESULT: PASS"; else echo "=== RESULT: FAIL"; fi
poweroff -f
