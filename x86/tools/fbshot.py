#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Screenshots of XNU's screen (x86/xnu86's fb=WIDTHxHEIGHT), as PNG files.

  fbshot.py OUT.png                  now, from /dev/xnu86-fb (the size from xnu86's fb parameter)
  fbshot.py --every SECS DIR         for a whole run: waits for /dev/xnu86-fb, then DIR/shot-NNN.png every SECS seconds
                                     (only when the screen changed) until the device goes away with the module
  fbshot.py --raw FILE WxH OUT.png   from a raw copy of the framebuffer (QEMU's pmemsave)

The pixels are 32-bit x8r8g8b8 (little-endian: blue, green, red, unused), WIDTH * 4 bytes a row.
"""
import hashlib
import os
import struct
import sys
import time
import zlib

DEV = '/dev/xnu86-fb'
PARAM = '/sys/module/xnu86/parameters/fb'


def size_from_param():
    w, h = open(PARAM).read().strip().lower().split('x')
    return int(w), int(h)


def png(raw, w, h, out):
    rows = bytearray()
    for y in range(h):
        line = raw[y * w * 4:(y + 1) * w * 4]
        rgb = bytearray(w * 3)
        rgb[0::3] = line[2::4]
        rgb[1::3] = line[1::4]
        rgb[2::3] = line[0::4]
        rows += b'\0' + rgb

    def chunk(kind, data):
        c = struct.pack('>I', len(data)) + kind + data
        return c + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)
    data = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(bytes(rows), 6)) + chunk(b'IEND', b''))
    tmp = out + '.tmp'
    open(tmp, 'wb').write(data)
    os.replace(tmp, out)


FBDB_MAGIC = 0x42444246


def read_dev(w, h, dev=DEV):
    slot = (w * h * 4 + 4095) & ~4095
    with open(dev, 'rb') as f:
        f.seek(2 * slot)
        hdr = f.read(32)
        if len(hdr) >= 24:
            magic, ver, stride, active_slot, aw, ah = struct.unpack('<6I', hdr[:24])
            if magic == FBDB_MAGIC and ver == 1 and stride == slot and 640 <= aw <= w and 480 <= ah <= h:
                f.seek((active_slot & 1) * slot)
                raw = f.read(aw * ah * 4)
                if len(raw) == aw * ah * 4:
                    return raw, aw, ah
        f.seek(0)
        return f.read(w * h * 4), w, h


def every(secs, outdir):
    os.makedirs(outdir, exist_ok=True)
    while not os.path.exists(DEV):
        time.sleep(0.5)
    w, h = size_from_param()
    n, last = 0, None
    while os.path.exists(DEV):
        try:
            raw, rw, rh = read_dev(w, h)
        except OSError:
            break
        digest = hashlib.sha1(raw).digest()
        if len(raw) == rw * rh * 4 and digest != last:
            n += 1
            out = os.path.join(outdir, 'shot-%03d.png' % n)
            png(raw, rw, rh, out)
            print('fbshot:', out, flush=True)
            last = digest
        time.sleep(secs)
    print(f'fbshot: {n} screenshot(s) in {outdir}')


def main():
    a = sys.argv[1:]
    if len(a) == 1 and not a[0].startswith('-'):
        w, h = size_from_param()
        raw, rw, rh = read_dev(w, h)
        png(raw, rw, rh, a[0])
    elif len(a) == 3 and a[0] == '--every':
        every(float(a[1]), a[2])
    elif len(a) == 4 and a[0] == '--raw':
        w, h = (int(v) for v in a[2].lower().split('x'))
        png(open(a[1], 'rb').read(w * h * 4), w, h, a[3])
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
