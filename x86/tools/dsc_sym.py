#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
dsc_sym.py: which dylib and function of an x86_64 dyld shared cache an address is in, for hosted XNU's crash reports
(docs/x86_64-boot.md). Reads the cache files as dyld's include/mach-o/dyld_cache_format.h lays them out: the main
file, its subcaches (.01, .02, ...) and .symbols (the local symbols the cache builder took out of the dylibs).

  dsc_sym.py [--slide S] [--dump DIR] CACHE ADDR...

CACHE is the main file (Cryptexes/OS/System/Library/dyld/dyld_shared_cache_x86_64h). ADDR are hex addresses as the
crash printed them; --slide is the shared cache's slide (0 with XNU's boot-arg -disable_aslr). With --dump, each
address's function (from its symbol to the next, 16 KiB at most) goes to DIR/<address>.bin, its start address in
DIR/index.txt, for a disassembler.
"""
import argparse
import bisect
import mmap
import os
import struct
import sys

LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2


class Cache:
    def __init__(self, path):
        self.files = []        # (path, mmap)
        self.maps = []         # (address, size, file index, file offset)
        self.base = None
        main = self._open(path)
        hdr = main[1]
        magic = hdr[:16].rstrip(b'\0').decode('ascii', 'replace')
        if not magic.startswith('dyld_v1'):
            sys.exit(f'{path}: not a dyld shared cache ({magic!r})')
        self.magic = magic
        self._mappings(0)
        self.base = self.maps[0][0]
        mapping_off = struct.unpack_from('<I', hdr, 0x10)[0]
        sub_off, sub_count = struct.unpack_from('<II', hdr, 0x188) if mapping_off > 0x18c else (0, 0)
        entry_size = 56 if mapping_off > 0x1c8 else 24
        for i in range(sub_count):
            e = sub_off + i * entry_size
            suffix = ''
            if entry_size == 56:
                suffix = hdr[e + 24:e + 56].split(b'\0')[0].decode('ascii', 'replace')
            if not suffix:
                suffix = '.%d' % (i + 1)
            sp = path + suffix
            if not os.path.exists(sp):
                print(f'  (subcache {sp} missing)', file=sys.stderr)
                continue
            self._open(sp)
            self._mappings(len(self.files) - 1)
        self.maps.sort()
        self.map_starts = [m[0] for m in self.maps]
        self.symbols = None
        sym_path = path + '.symbols'
        if os.path.exists(sym_path):
            self.symbols = self._open(sym_path)[1]
        img_off, img_count = struct.unpack_from('<II', hdr, 0x1c0) if mapping_off > 0x1c4 else (0, 0)
        if img_count == 0:
            img_off, img_count = struct.unpack_from('<II', hdr, 0x18)
        self.images = []
        for i in range(img_count):
            addr, _, _, path_off = struct.unpack_from('<QQQI', hdr, img_off + i * 32)
            name = hdr[path_off:hdr.find(b'\0', path_off)].decode('utf-8', 'replace')
            self.images.append((addr, name))
        print(f'{self.magic}: {len(self.files)} files, {len(self.maps)} mappings, {len(self.images)} dylibs, '
              f'base {self.base:#x}, local symbols {"yes" if self.symbols else "no (.symbols missing)"}',
              file=sys.stderr)
        self.segments = []     # (start, end, image index, segment name)
        for idx, (addr, _) in enumerate(self.images):
            for seg in self.segs(addr):
                self.segments.append((seg[1], seg[1] + seg[2], idx, seg[0]))
        self.segments.sort()
        self.seg_starts = [s[0] for s in self.segments]
        self._locals = None

    def _open(self, path):
        f = open(path, 'rb')
        m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        self.files.append((path, m))
        return self.files[-1]

    def _mappings(self, fi):
        m = self.files[fi][1]
        off, count = struct.unpack_from('<II', m, 0x10)
        for i in range(count):
            addr, size, foff = struct.unpack_from('<QQQ', m, off + i * 32)
            self.maps.append((addr, size, fi, foff))

    def read(self, addr, n):
        i = bisect.bisect_right(self.map_starts, addr) - 1
        if i < 0:
            return None
        start, size, fi, foff = self.maps[i]
        if addr + n > start + size:
            n = start + size - addr
            if n <= 0:
                return None
        o = foff + addr - start
        return self.files[fi][1][o:o + n]

    def segs(self, mh):
        """(name, vmaddr, vmsize, fileoff) of the dylib whose mach_header is at mh, and its LC_SYMTAB"""
        h = self.read(mh, 32)
        if not h or struct.unpack_from('<I', h)[0] != 0xfeedfacf:
            return []
        ncmds, size = struct.unpack_from('<II', h, 16)
        lc = self.read(mh + 32, size) or b''
        out, o = [], 0
        for _ in range(ncmds):
            if o + 8 > len(lc):
                break
            cmd, csize = struct.unpack_from('<II', lc, o)
            if cmd == LC_SEGMENT_64:
                name = lc[o + 8:o + 24].split(b'\0')[0].decode()
                vmaddr, vmsize, fileoff = struct.unpack_from('<QQQ', lc, o + 24)
                out.append((name, vmaddr, vmsize, fileoff))
            if csize == 0:
                break
            o += csize
        return out

    def symtab(self, mh):
        h = self.read(mh, 32)
        ncmds, size = struct.unpack_from('<II', h, 16)
        lc = self.read(mh + 32, size)
        link, st, o = None, None, 0
        for _ in range(ncmds):
            cmd, csize = struct.unpack_from('<II', lc, o)
            if cmd == LC_SEGMENT_64 and lc[o + 8:o + 24].split(b'\0')[0] == b'__LINKEDIT':
                link = struct.unpack_from('<QQQ', lc, o + 24)
            if cmd == LC_SYMTAB:
                st = struct.unpack_from('<IIII', lc, o + 8)
            o += csize
        if not link or not st:
            return []
        lvm, _, lfo = link
        symoff, nsyms, stroff, strsize = st
        nl = self.read(lvm + symoff - lfo, nsyms * 16) or b''
        strs = self.read(lvm + stroff - lfo, strsize) or b''
        return self._nlists(nl, strs, len(nl) // 16)

    @staticmethod
    def _nlists(nl, strs, count):
        out = []
        for i in range(count):
            strx, ntype, sect, _, value = struct.unpack_from('<IBBHQ', nl, i * 16)
            if ntype & 0xe0 or (ntype & 0x0e) != 0x0e or value == 0:
                continue        # stabs, and symbols that are not in a section
            end = strs.find(b'\0', strx)
            out.append((value, strs[strx:end].decode('utf-8', 'replace')))
        return out

    def local_symbols(self, mh):
        if not self.symbols:
            return []
        if self._locals is None:
            s = self.symbols
            off, size = struct.unpack_from('<QQ', s, 0x48)
            info = struct.unpack_from('<IIIIII', s, off)
            nl_off, nl_count, str_off, str_size, ent_off, ent_count = info
            self._locals = {}
            for i in range(ent_count):
                dylib_off, start, count = struct.unpack_from('<QII', s, off + ent_off + i * 16)
                self._locals[dylib_off] = (start, count)
            self._loc = (off, nl_off, str_off, str_size)
        ent = self._locals.get(mh - self.base)
        if not ent:
            return []
        off, nl_off, str_off, str_size = self._loc
        start, count = ent
        s = self.symbols
        nl = s[off + nl_off + start * 16:off + nl_off + (start + count) * 16]
        strs = s[off + str_off:off + str_off + str_size]
        return self._nlists(nl, strs, count)

    def lookup(self, addr):
        i = bisect.bisect_right(self.seg_starts, addr) - 1
        if i < 0 or addr >= self.segments[i][1]:
            return None
        _, _, idx, seg = self.segments[i]
        mh, name = self.images[idx]
        syms = sorted(set(self.symtab(mh) + self.local_symbols(mh)))
        values = [v for v, _ in syms]
        j = bisect.bisect_right(values, addr) - 1
        sym = syms[j] if j >= 0 else None
        nxt = next((v for v in values[j + 1:] if v > addr), None) if j >= 0 else None
        return name, seg, mh, sym, nxt


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--slide', default='0')
    ap.add_argument('--dump')
    ap.add_argument('cache')
    ap.add_argument('addrs', nargs='+')
    a = ap.parse_args()
    slide = int(a.slide, 16)
    c = Cache(a.cache)
    if a.dump:
        os.makedirs(a.dump, exist_ok=True)
        index = open(os.path.join(a.dump, 'index.txt'), 'w')
    for s in a.addrs:
        addr = int(s, 16)
        unslid = addr - slide
        r = c.lookup(unslid)
        if not r:
            print(f'{addr:#x}: not in the shared cache')
            continue
        name, seg, mh, sym, nxt = r
        where = f'{sym[1]} + {unslid - sym[0]:#x}' if sym else '(no symbol)'
        print(f'{addr:#x}: {os.path.basename(name)} {seg} {where}   [{name}, mach_header {mh:#x}]')
        if a.dump and sym:
            start = sym[0]
            end = min(nxt or start + 0x4000, start + 0x4000)
            data = c.read(start, end - start) or b''
            out = os.path.join(a.dump, f'{addr:x}.bin')
            open(out, 'wb').write(data)
            index.write(f'{addr:x}.bin {start:#x} {len(data):#x} {os.path.basename(name)} {sym[1]}\n')


if __name__ == '__main__':
    main()
