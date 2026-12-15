#!/bin/busybox sh
# SPDX-License-Identifier: GPL-2.0-only
/bin/busybox --install -s /bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
echo "=== guest: Linux $(uname -r), $(grep -c ^processor /proc/cpuinfo) CPUs"
insmod /fki.ko || { echo "=== RESULT: fki did not load"; poweroff -f; }
insmod /xnu86.ko cpu=1 cmdline=xnulinux-x86_64:hello-from-the-boot-args || echo "=== xnu86 did not load"
sleep 4
dmesg | grep -E "xnu86:|xnu:|fki:"
echo "=== kernel complaints:"
dmesg | grep -v "ommand line" | grep -iE "bug:|warning:|oops|general protection|double fault" || echo "(none)"
rmmod xnu86; rmmod fki
dmesg | grep -q "xnu: Darwin Kernel Version" && echo "=== RESULT: FIRST LIGHT" || echo "=== RESULT: no light yet"
poweroff -f
