#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# run-qemu.sh SECONDS CPUS [extra kernel args...]  -> serial log in out-<tag>.log
S=${1:-20}; C=${2:-1}; shift 2; TAG=${TAG:-run}
rm -f /tmp/mon-$TAG.sock
timeout $((S + 240)) qemu-system-x86_64 -accel tcg,thread=multi -cpu max,la57=off -smp 2 -m 2G \
  -kernel root/boot/vmlinuz-7.0.0-44-generic -initrd initrd.cpio.gz \
  -append "console=ttyS0 pti=off no5lvl panic=-1 loglevel=6 fxk.seconds=$S fxk.cpus=$C $*" \
  -display none -serial file:out-$TAG.log -monitor unix:/tmp/mon-$TAG.sock,server,nowait -no-reboot
echo "qemu exit $?" >> out-$TAG.log
