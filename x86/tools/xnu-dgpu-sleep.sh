#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Returns the NVIDIA discrete GPU to runtime suspend (0W) after the lazy worker exits.
set -u

if [ -e /sys/bus/pci/drivers/nvidia_rs/0000:01:00.0 ]; then
	echo "0000:01:00.0" > /sys/bus/pci/drivers/nvidia_rs/unbind 2>/dev/null || true
fi
for m in nvidia_rs_drm nvidia_rs_modeset nvidia_rs_peermem nvidia_rs; do
	if grep -q "^${m} " /proc/modules; then
		modprobe -r "$m" 2>/dev/null || rmmod "$m" 2>/dev/null || true
	fi
done
rm -f /run/xnu-nv580-icd.json
