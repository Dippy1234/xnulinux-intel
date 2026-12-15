#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Launches xnudrmd's lazy discrete-GPU Venus worker inside nvdriver (nvidia_rs) namespace.
set -eu

ICD="/run/xnu-nv580-icd.json"
LAUNCHER="/opt/nvidia-580/tools/rmapi_namespace_launcher.py"
DRMD="${XNUDRMD:-$(dirname "$0")/../xnudrmd}"

cat > "$ICD" <<'EOF'
{
  "file_format_version": "1.0.1",
  "ICD": {
    "library_path": "/opt/nvidia-580/lib/libGLX_nvidia.so.0",
    "api_version": "1.4.312"
  }
}
EOF

grep -q "^nvidia_rs " /proc/modules || modprobe nvidia_rs

for _ in $(seq 30); do
	[ -e /dev/nvidia-rs-rmapi-gpu0 ] && break
	sleep 0.1
done
[ -e /dev/nvidia-rs-rmapi-gpu0 ] || { echo "xnu-dgpu-worker: /dev/nvidia-rs-rmapi-gpu0 missing" >&2; exit 1; }

exec python3 "$LAUNCHER" \
	--gpu-node 0=/dev/nvidia-rs-rmapi-gpu0 \
	--bdf 0=0000:01:00.0 \
	-- /usr/bin/env \
	LD_LIBRARY_PATH=/opt/nvidia-580/lib \
	VK_ICD_FILENAMES="$ICD" \
	VK_DRIVER_FILES="$ICD" \
	"$DRMD" --virgl --worker 3 4
