#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# run.sh HWSIM.ko XNU-WIFI: joins in a small QEMU Linux (this machine's kernel) with mac80211_hwsim's simulated radios:
# wlan0 is Linux's, wlan1 the access point's, and jointest stands in for macOS. Nothing here touches the machine's own radio.
set -eu
H=$(realpath "$1"); W=$(realpath "$2"); here=$(cd "$(dirname "$0")" && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
K=$(uname -r); I=$T/i; mkdir -p "$I"/{bin,lib64,proc,sys,dev/pts,tmp,run,mods,usr,etc}; ln -s ../lib64 "$I/usr/lib64"; ln -s bin "$I/sbin"
python3 - "$T" <<'P'
import hashlib,sys
k=hashlib.pbkdf2_hmac('sha1',b'correct horse',b'xnu test',4096,32)
open(sys.argv[1]+'/pmk.h','w').write('static const uint8_t pmk[32] = {'+','.join(map(str,k))+'};\n')
open(sys.argv[1]+'/i/pmk.txt','w').write(k.hex())
P
cc -O1 -Wall -I"$T" -o "$I/bin/jointest" "$here/jointest.c"; cp "$W" "$I/bin/xnu-wifi"; cp "$H" "$I/mods/mac80211_hwsim.ko"
for m in rfkill libarc4 cfg80211 mac80211; do f=$(modinfo -n $m); case $f in *.xz) xz -dc "$f";; *.zst) zstd -dcq "$f";; *) cat "$f";; esac > "$I/mods/$m.ko"; done
for b in bash mount ip insmod sleep grep pgrep pkill cat dmesg wpa_supplicant poweroff ls mkdir iw; do
  p=$(command -v $b); cp -L "$p" "$I/bin/"; ldd "$p" | awk '$3~/^\//{print $3} $1~/^\/lib64/{print $1}' | while read -r l; do cp -Ln "$l" "$I/lib64/" 2>/dev/null || true; done
done
ln -s bash "$I/bin/sh"
cat > "$I/etc/ap.conf" <<'X'
network={
 ssid="xnu test"
 mode=2
 frequency=2437
 key_mgmt=WPA-PSK
 proto=RSN
 pairwise=CCMP
 psk="correct horse"
}
X
cat > "$I/init" <<'X'
#!/bin/bash
export PATH=/bin
mount -t proc p /proc; mount -t sysfs s /sys; mount -t devtmpfs d /dev; mkdir -p /dev/pts; mount -t devpts d /dev/pts; mount -t tmpfs t /run
dmesg -n 3
for m in rfkill libarc4 cfg80211 mac80211; do insmod /mods/$m.ko; done; insmod /mods/mac80211_hwsim.ko radios=2 channels=2
ip link set lo up; ip link set wlan0 up
wpa_supplicant -B -q -Dnl80211 -iwlan1 -c/etc/ap.conf; ip addr add 10.9.0.1/24 dev wlan1
sleep 3; jointest /bin/xnu-wifi wlan0
dmesg | grep -iE "BUG|WARNING|Oops"
poweroff -f
X
chmod +x "$I/init"; (cd "$I"; find . | cpio -o -H newc --quiet) > "$T/i.cpio"
timeout 300 qemu-system-x86_64 -accel kvm -cpu host -smp 4 -m 2G -kernel /boot/vmlinuz-"$K" -initrd "$T/i.cpio" \
  -append "console=ttyS0 panic=-1 loglevel=3" -nic none -display none -serial stdio -monitor none -no-reboot
