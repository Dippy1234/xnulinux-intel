#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
add_dylib.py IN DYLIB_PATH OUT_HEAD OUT_X86: gives the x86_64 slice of a universal program one more library to load.

OUT_X86 is the changed slice, still to be signed (codesign -f -s - --preserve-metadata=...); OUT_HEAD the program without
it. OUT_HEAD + the signed slice is the new program, once the slice's size is in the fat header: the offset of that 32-bit
big-endian field is printed. The other slices stay as they are.
"""
import struct
import sys

X86 = 0x01000007
LC_SEGMENT_64, LC_LOAD_DYLIB = 0x19, 0xc


def add(s, path):
    s = bytearray(s)
    assert struct.unpack_from('<I', s)[0] == 0xfeedfacf, 'not a 64-bit Mach-O'
    ncmds, size = struct.unpack_from('<II', s, 16)
    assert path.encode() + b'\0' not in s[32:32 + size], 'already added'
    first, p = len(s), 32
    for _ in range(ncmds):
        cmd, n = struct.unpack_from('<II', s, p)
        if cmd == LC_SEGMENT_64:
            for k in range(struct.unpack_from('<I', s, p + 64)[0]):
                off = struct.unpack_from('<I', s, p + 72 + 80 * k + 48)[0]
                first = min(first, off or first)
        p += n
    name = path.encode() + b'\0'
    n = (24 + len(name) + 7) & ~7
    assert 32 + size + n <= first, 'no room in the header'
    assert not any(s[32 + size:32 + size + n]), 'the room in the header is in use'
    s[32 + size:32 + size + n] = (struct.pack('<IIIIII', LC_LOAD_DYLIB, n, 24, 2, 0x10000, 0x10000) + name).ljust(n, b'\0')
    struct.pack_into('<II', s, 16, ncmds + 1, size + n)
    return bytes(s)


def main():
    src, path, out_head, out_x86 = sys.argv[1:]
    d = open(src, 'rb').read()
    magic, n = struct.unpack_from('>II', d)
    assert magic == 0xcafebabe, 'not a universal program'
    arch = [list(struct.unpack_from('>iiIII', d, 8 + 20 * i)) for i in range(n)]
    i = next(i for i, a in enumerate(arch) if a[0] == X86)
    x86 = add(d[arch[i][2]:arch[i][2] + arch[i][3]], path)
    head = bytearray(16384)
    for j, a in enumerate(arch):
        if j != i:
            body = d[a[2]:a[2] + a[3]]
            a[2] = len(head)
            head += body + bytes(-len(body) % 16384)
    arch[i][2], arch[i][3], arch[i][4] = len(head), len(x86), 14
    struct.pack_into('>II', head, 0, magic, n)
    for j, a in enumerate(arch):
        struct.pack_into('>iiIII', head, 8 + 20 * j, *a)
    open(out_head, 'wb').write(head)
    open(out_x86, 'wb').write(x86)
    print(8 + 20 * i + 12)


if __name__ == '__main__':
    main()
