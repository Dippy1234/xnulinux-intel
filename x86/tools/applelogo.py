#!/usr/bin/env python3
"""The boot logo for xnu86's logo=, from the user's own macOS.

A Mac's booter draws the Apple logo before XNU starts; xnu86 does that job, but the picture has to come from the macOS
being booted, as a booter's does (this project ships none). This finds the PNG pictures in a file of macOS's (an EFI
resource archive such as /usr/standalone/i386/EfiLoginUI/appleLogo.efires, or a PNG), takes the largest (--scale 2,
for a HiDPI screen) or the smallest (--scale 1), makes it white on black as a Mac draws it at startup, and writes it as
xnu86 reads it: "XLOG", width, height, scale (little-endian u32s), then width x height pixels, x8r8g8b8.

  applelogo.py SOURCE OUT [--scale 1|2] [--list]

Standard library only (zlib), so it runs on any Linux with Python 3.
"""
import struct
import sys
import zlib

PNG_SIG = b"\x89PNG\r\n\x1a\n"


def pngs_in(data):
    """Every complete PNG inside data, as (offset, bytes)."""
    out, pos = [], 0
    while True:
        i = data.find(PNG_SIG, pos)
        if i < 0:
            return out
        j = i + 8
        ok = False
        while j + 8 <= len(data):
            n, kind = struct.unpack(">I4s", data[j:j + 8])
            j += 12 + n
            if kind == b"IEND":
                ok = j <= len(data)
                break
        if ok:
            out.append((i, data[i:j]))
            pos = j
        else:
            pos = i + 8


def efires_names(data):
    """Names of an EFI resource archive's entries, by offset (u16 revision, u16 count, then name[64], offset, size)."""
    names = {}
    if len(data) < 4:
        return names
    count = struct.unpack_from("<H", data, 2)[0]
    if not 0 < count < 256 or 4 + count * 72 > len(data):
        return names
    for k in range(count):
        raw, off, size = struct.unpack_from("<64sII", data, 4 + k * 72)
        name = raw.split(b"\0")[0].decode("ascii", "replace")
        if name and off + size <= len(data):
            names[off] = name
    return names


def decode_png(png):
    """(width, height, rows of RGBA bytes) for 8-bit, non-interlaced greyscale, RGB, palette or with-alpha PNGs."""
    pos, idat, plte, trns = 8, b"", None, None
    w = h = depth = ctype = interlace = None
    while pos < len(png):
        n, kind = struct.unpack(">I4s", png[pos:pos + 8])
        body = png[pos + 8:pos + 8 + n]
        pos += 12 + n
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, interlace = struct.unpack(">IIBBBBB", body)
        elif kind == b"PLTE":
            plte = body
        elif kind == b"tRNS":
            trns = body
        elif kind == b"IDAT":
            idat += body
        elif kind == b"IEND":
            break
    if depth != 8 or interlace != 0 or ctype not in (0, 2, 3, 4, 6):
        raise ValueError("PNG kind not handled: depth %s, colour type %s, interlace %s" % (depth, ctype, interlace))
    bpp = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    raw = zlib.decompress(idat)
    stride = w * bpp
    prev = bytearray(stride)
    rows = []
    p = 0
    for _ in range(h):
        f = raw[p]
        line = bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1:
                line[x] = (line[x] + a) & 255
            elif f == 2:
                line[x] = (line[x] + b) & 255
            elif f == 3:
                line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        prev = line
        rgba = bytearray(w * 4)
        for x in range(w):
            if ctype == 6:
                rgba[x * 4:x * 4 + 4] = line[x * 4:x * 4 + 4]
            elif ctype == 2:
                rgba[x * 4:x * 4 + 4] = line[x * 3:x * 3 + 3] + b"\xff"
            elif ctype == 0:
                rgba[x * 4:x * 4 + 4] = bytes((line[x],) * 3) + b"\xff"
            elif ctype == 4:
                rgba[x * 4:x * 4 + 4] = bytes((line[x * 2],) * 3) + bytes((line[x * 2 + 1],))
            else:
                k = line[x]
                alpha = trns[k] if trns and k < len(trns) else 255
                rgba[x * 4:x * 4 + 4] = plte[k * 3:k * 3 + 3] + bytes((alpha,))
        rows.append(rgba)
    return w, h, rows


def main():
    args = sys.argv[1:]
    scale = 2
    if "--scale" in args:
        i = args.index("--scale")
        scale = int(args[i + 1])
        del args[i:i + 2]
    listing = "--list" in args
    args = [a for a in args if a != "--list"]
    if len(args) != (1 if listing else 2) or scale not in (1, 2):
        sys.exit(__doc__)
    data = open(args[0], "rb").read()
    found = pngs_in(data)
    if not found:
        sys.exit("applelogo.py: no PNG pictures in %s" % args[0])
    names = efires_names(data)
    sizes = []
    for off, png in found:
        w, h = struct.unpack(">II", png[16:24])
        sizes.append((w * h, w, h, off, png))
        print("applelogo.py: %s %dx%d" % (names.get(off, "picture at %#x" % off), w, h))
    if listing:
        return
    sizes.sort()
    _, w, h, off, png = sizes[-1] if scale == 2 else sizes[0]
    w, h, rows = decode_png(png)

    # how bright the drawn part is: a dark logo (for a light background) becomes white, for black, as at a Mac's startup
    lum = n = 0
    for r in rows:
        for x in range(w):
            al = r[x * 4 + 3]
            if al > 128:
                lum += (r[x * 4] * 3 + r[x * 4 + 1] * 6 + r[x * 4 + 2]) // 10
                n += 1
    invert = n and lum / n < 128
    out = bytearray(b"XLOG" + struct.pack("<III", w, h, scale))
    for r in rows:
        for x in range(w):
            R, G, B, al = r[x * 4:x * 4 + 4]
            if invert:
                R, G, B = 255 - R, 255 - G, 255 - B
            out += bytes((B * al // 255, G * al // 255, R * al // 255, 0))
    open(args[1], "wb").write(out)
    print("applelogo.py: %s: %dx%d (scale %d)%s from %s" % (args[1], w, h, scale, ", made white" if invert else "",
                                                          names.get(off, "the picture at %#x" % off)))


if __name__ == "__main__":
    main()
