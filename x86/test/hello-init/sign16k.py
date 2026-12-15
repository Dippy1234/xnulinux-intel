#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
sign16k.py IN OUT [SHIFT]: an ad-hoc code signature with 16 KiB code-signing pages (SHIFT 14, the default; 12 for
4 KiB, to compare) (pageSize 14), as macOS 26's own binaries
have, for a test of the kernel's hash cache (XNU_NATIVE_CS_HASH_CACHE). IN must already have an LC_CODE_SIGNATURE
with room (codesign_allocate -a x86_64 SIZE); the CodeDirectory (SHA-256, version 0x20400) and an empty requirements
blob go there.
"""
import hashlib
import struct
import sys

LC_SEGMENT_64, LC_CODE_SIGNATURE = 0x19, 0x1d
SHIFT = int(sys.argv[3]) if len(sys.argv) > 3 else 14
PAGE = 1 << SHIFT


def main():
    data = bytearray(open(sys.argv[1], 'rb').read())
    ncmds = struct.unpack_from('<I', data, 16)[0]
    o, sig, text = 32, None, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, o)
        if cmd == LC_CODE_SIGNATURE:
            sig = struct.unpack_from('<II', data, o + 8)
        if cmd == LC_SEGMENT_64 and data[o + 8:o + 24].rstrip(b'\0') == b'__TEXT':
            text = struct.unpack_from('<QQ', data, o + 40)        # fileoff, filesize
        o += size
    if not sig or not text:
        sys.exit('sign16k: no LC_CODE_SIGNATURE or __TEXT')
    dataoff, datasize = sig
    limit = dataoff
    ident = b'hello-init\0'
    reqs = struct.pack('>III', 0xfade0c01, 12, 0)
    nspecial, ncode = 2, (limit + PAGE - 1) // PAGE
    hdr = 88                                   # CodeDirectory through execSegFlags (version 0x20400)
    ident_off = hdr
    hash_off = ident_off + len(ident) + nspecial * 32
    cd_len = hash_off + ncode * 32
    cd = bytearray(cd_len)
    struct.pack_into('>IIIIIIIIIBBBBIIIIQQQQ', cd, 0,
                     0xfade0c02, cd_len, 0x20400, 0x2, hash_off, ident_off, nspecial, ncode, limit,
                     32, 2, 0, SHIFT,                # hashSize, hashType SHA-256, platform, pageSize
                     0, 0, 0, 0,                     # spare2, scatterOffset, teamOffset, spare3
                     0, text[0], text[1], 1)         # codeLimit64, execSeg base, limit, flags (main binary)
    cd[ident_off:ident_off + len(ident)] = ident
    special = [b'\0' * 32, hashlib.sha256(reqs).digest()]      # slot -2 (requirements), slot -1 (Info.plist)
    for i, h in enumerate(special):
        cd[hash_off - (2 - i) * 32:hash_off - (1 - i) * 32] = h
    for i in range(ncode):
        cd[hash_off + i * 32:hash_off + (i + 1) * 32] = hashlib.sha256(data[i * PAGE:min((i + 1) * PAGE, limit)]).digest()
    count = 2
    sb_hdr = 12 + 8 * count
    blob = struct.pack('>III', 0xfade0cc0, sb_hdr + len(cd) + len(reqs), count)
    blob += struct.pack('>II', 0, sb_hdr) + struct.pack('>II', 2, sb_hdr + len(cd))
    blob += bytes(cd) + reqs
    if len(blob) > datasize:
        sys.exit(f'sign16k: signature {len(blob)} bytes, room for {datasize}')
    data[dataoff:dataoff + len(blob)] = blob
    open(sys.argv[2], 'wb').write(data)
    print(f'sign16k: {ncode} pages of {PAGE} bytes, {limit} bytes signed')


if __name__ == '__main__':
    main()
