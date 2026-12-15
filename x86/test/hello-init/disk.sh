#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# disk.sh OUT.img: a 256 MiB GPT disk with one HFS+ volume (TestRoot) that holds hello-init as /sbin/launchd, and /dev
# for devfs: XNU's root for  insmod xnu86.ko disk=OUT.img xargs=rd=disk0s1 ...  (LAUNCHD=file: that program instead)
#
# Needs mkfs.hfsplus (hfsprogs) and sgdisk. Copying the program in needs a Linux that mounts HFS+ (root, loop
# devices, the hfsplus module: Fedora has them), or else VM=dir, the QEMU test's directory (root/boot/vmlinuz-*,
# initrd-xnu/bin/busybox), and the copy happens in a guest.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$1
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

if [ -n "${LAUNCHD:-}" ]; then
	cp "$LAUNCHD" "$T/launchd"		# a hello-init built (and signed, sign16k.py) beforehand
else
	"$HERE/build.sh" "$T/launchd" 2>&1 | grep -v "directory not found" || true
fi
rm -f "$OUT"
truncate -s 256M "$OUT"
sgdisk -o -n 1:2048:0 -t 1:AF00 -c 1:TestRoot "$OUT" >/dev/null
SECTORS=$(sgdisk -i 1 "$OUT" | sed -n "s/^Partition size: \([0-9]*\) sectors.*/\1/p")
[ -n "$SECTORS" ] || { echo "disk.sh: no partition"; exit 1; }
truncate -s $((SECTORS * 512)) "$T/part"
mkfs.hfsplus -v TestRoot "$T/part" >/dev/null
dd if="$T/part" of="$OUT" bs=1M seek=1 conv=notrunc status=none
rm -f "$T/part"

if L=$(losetup -f --show -P "$OUT" 2>/dev/null) && mkdir -p "$T/mnt" && mount -t hfsplus "${L}p1" "$T/mnt" 2>/dev/null; then
	mkdir -p "$T/mnt/sbin" "$T/mnt/dev"
	cp "$T/launchd" "$T/mnt/sbin/launchd"
	chmod 755 "$T/mnt/sbin/launchd"
	umount "$T/mnt"
	losetup -d "$L"
elif [ -n "${VM:-}" ]; then
	[ -n "${L:-}" ] && losetup -d "$L" 2>/dev/null
	K=$(ls "$VM"/root/boot/vmlinuz-* | head -1)
	M=$(ls -d "$VM"/root/lib/modules/* | head -1)
	mkdir -p "$T/ird/bin" "$T/ird/proc" "$T/ird/sys" "$T/ird/dev" "$T/ird/mnt"
	cp "$VM/initrd-xnu/bin/busybox" "$T/ird/bin/"
	cp "$T/launchd" "$T/ird/"
	zstd -dqf "$M/kernel/fs/nls/nls_utf8.ko.zst" -o "$T/ird/nls_utf8.ko"
	zstd -dqf "$M/kernel/fs/hfsplus/hfsplus.ko.zst" -o "$T/ird/hfsplus.ko"
	cat > "$T/ird/init" <<'EOF'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
insmod /nls_utf8.ko; insmod /hfsplus.ko
mount -t hfsplus /dev/vda1 /mnt && mkdir -p /mnt/sbin /mnt/dev && cp /launchd /mnt/sbin/launchd &&
  chmod 755 /mnt/sbin/launchd && umount /mnt && sync && echo "=== RESULT: COPIED"
poweroff -f
EOF
	chmod +x "$T/ird/init"
	(cd "$T/ird" && find . | cpio -o -H newc 2>/dev/null | gzip -1 > "$T/ird.cpio.gz")
	timeout 120 qemu-system-x86_64 -accel tcg -cpu max -m 1G -kernel "$K" -initrd "$T/ird.cpio.gz" \
	  -append "console=ttyS0 panic=-1 loglevel=3" -drive file="$OUT",if=virtio,format=raw -display none \
	  -serial file:"$T/log" -no-reboot
	grep -aq "=== RESULT: COPIED" "$T/log" || { echo "disk.sh: the guest could not copy hello-init in"; exit 1; }
else
	[ -n "${L:-}" ] && losetup -d "$L" 2>/dev/null
	echo "disk.sh: cannot mount HFS+ here; run as root on a Linux with hfsplus, or set VM= (see the top of this script)"
	exit 1
fi
echo "disk.sh: $OUT: /sbin/launchd is hello-init"
