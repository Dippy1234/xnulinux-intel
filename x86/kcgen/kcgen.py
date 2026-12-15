#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
kcgen: an Intel boot kernel collection (MH_FILESET) from a built XNU kernel and kexts, for x86/xnu86.

What Apple's kmutil does for an Intel BootKC, as far as hosted XNU needs it:
  - the kernel's segments stay at their link addresses; the kexts follow, each moved to its place in the collection;
  - every image's __LINKEDIT goes into one collection-wide __LINKEDIT at the end (XNU's fileset convention);
  - the kexts are linked: their own pointers moved to where they sit, their undefined symbols bound to the kernel's
    and the other kexts' exports (x86_64 kexts carry classic relocations: no chained fixups to build);
  - __PRELINK_INFO holds the kexts' Info.plist dictionaries with where each one is (_PrelinkInfoDictionary);
  - the collection's MH_FILESET header lists its segments and one LC_FILESET_ENTRY per image.

The file is flat (file offset = address - the lowest address), unslid, with no chained fixups: xnu86 slides the
pointers the list at the end names (kernel and kexts alike), as Apple's booter does for the kernel; XNU itself slides
the Mach-O headers and symbol tables (i386_slide_and_rebase_image), as for any fileset.

  kcgen.py -k kernel.development -o BootKC.kc [-s System.kext] KEXT.kext ...
"""
import bisect, argparse, os, plistlib, struct, sys, uuid

LC_SEGMENT_64, LC_SYMTAB, LC_DYSYMTAB, LC_UUID = 0x19, 0x2, 0xb, 0x1b
LC_CODE_SIGNATURE, LC_SEGMENT_SPLIT_INFO, LC_FUNCTION_STARTS, LC_DATA_IN_CODE = 0x1d, 0x1e, 0x26, 0x29
LC_DYLIB_CODE_SIGN_DRS, LC_LINKER_OPTIMIZATION_HINT = 0x2b, 0x2e
LC_FILESET_ENTRY = 0x80000035
LINKEDIT_DATA = {LC_SEGMENT_SPLIT_INFO, LC_FUNCTION_STARTS, LC_DATA_IN_CODE, LC_DYLIB_CODE_SIGN_DRS,
                 LC_LINKER_OPTIMIZATION_HINT}
MH_FILESET, MH_DYLIB_IN_CACHE = 0xc, 0x80000000
N_STAB, N_TYPE, N_EXT, N_SECT, N_ABS, N_WEAK_REF = 0xe0, 0x0e, 0x01, 0x0e, 0x02, 0x40
PAGE = 0x1000
SIDE_MAGIC, TRAILER_MAGIC = b'XNU86KCS', b'XNU86KC\0'


def die(msg):
    sys.exit('kcgen: ' + msg)


def align(x, a=PAGE):
    return (x + a - 1) & ~(a - 1)


def thin_x86_64(data, path):
    """The x86_64 slice of a (possibly universal) Mach-O."""
    magic = struct.unpack_from('>I', data, 0)[0]
    if magic == 0xcafebabe:
        n = struct.unpack_from('>I', data, 4)[0]
        for i in range(n):
            cpu, _, off, size, _ = struct.unpack_from('>iiIII', data, 8 + 20 * i)
            if cpu == 0x01000007:
                return data[off:off + size]
        die(f'{path}: no x86_64 slice')
    if struct.unpack_from('<I', data, 0)[0] != 0xfeedfacf or struct.unpack_from('<i', data, 4)[0] != 0x01000007:
        die(f'{path}: not an x86_64 Mach-O')
    return data


class MachO:
    """Enough of a 64-bit Mach-O to move it into a collection."""

    def __init__(self, data, path):
        self.data, self.path = bytearray(data), path
        _, _, _, self.filetype, self.ncmds, self.sizeofcmds, self.flags, _ = struct.unpack_from('<IiiIIIII', data, 0)
        self.cmds = []          # (cmd, offset, size)
        self.segs = []          # dicts
        off = 32
        for _ in range(self.ncmds):
            cmd, size = struct.unpack_from('<II', data, off)
            self.cmds.append((cmd, off, size))
            if cmd == LC_SEGMENT_64:
                name = data[off + 8:off + 24].rstrip(b'\0').decode()
                vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, flags = \
                    struct.unpack_from('<QQQQiiII', data, off + 24)
                sects = []
                for j in range(nsects):
                    so = off + 72 + 80 * j
                    sname = data[so:so + 16].rstrip(b'\0').decode()
                    addr, ssize, soff, salign, reloff, nreloc, sflags = struct.unpack_from('<QQIIIII', data, so + 32)
                    sects.append(dict(name=sname, addr=addr, size=ssize, offset=soff, flags=sflags, at=so))
                self.segs.append(dict(name=name, vmaddr=vmaddr, vmsize=vmsize, fileoff=fileoff, filesize=filesize,
                                      maxprot=maxprot, initprot=initprot, sects=sects, at=off))
            elif cmd == LC_SYMTAB:
                self.symoff, self.nsyms, self.stroff, self.strsize = struct.unpack_from('<IIII', data, off + 8)
            elif cmd == LC_DYSYMTAB:
                self.dysym = list(struct.unpack_from('<18I', data, off + 8))
            off += size

    def seg(self, name):
        return next((s for s in self.segs if s['name'] == name), None)

    def symbols(self):
        """(index, name, type, sect, desc, value) of the symbol table."""
        out = []
        for i in range(self.nsyms):
            strx, ntype, nsect, ndesc, value = struct.unpack_from('<IBBHQ', self.data, self.symoff + 16 * i)
            end = self.data.index(b'\0', self.stroff + strx)
            out.append((i, self.data[self.stroff + strx:end].decode(errors='replace'), ntype, nsect, ndesc, value))
        return out

    def relocs(self, off, n):
        for i in range(n):
            addr, info = struct.unpack_from('<iI', self.data, off + 8 * i)
            yield addr, info & 0xffffff, (info >> 24) & 1, (info >> 25) & 3, (info >> 27) & 1, info >> 28


class Image:
    """One image of the collection: the kernel or a kext, where it goes and what it exports."""

    def __init__(self, ident, macho, info=None, bundle=None, relpath=None):
        self.ident, self.m, self.info, self.bundle, self.relpath = ident, macho, info, bundle, relpath
        self.shift = 0          # collection address - link address


ARCHES = ('_x86_64', '_i386', '_arm64', '_arm64e', '_armv7', '_arm')


def arch_keys(info):
    """An Info.plist as x86_64 sees it: KEY_x86_64 in place of KEY, other architectures' keys gone (kextd's rule)."""
    out = {k: v for k, v in info.items() if not k.endswith(ARCHES)}
    for k, v in info.items():
        if k.endswith('_x86_64'):
            out[k[:-len('_x86_64')]] = v
    return out


def load_kext(bundle):
    plist = os.path.join(bundle, 'Contents', 'Info.plist')
    if not os.path.exists(plist):
        plist = os.path.join(bundle, 'Info.plist')     # System.kext's plug-ins are flat bundles
    info = arch_keys(plistlib.load(open(plist, 'rb')))
    exe = info.get('CFBundleExecutable')
    relpath = None
    if exe:
        for rel in (os.path.join('Contents', 'MacOS', exe), exe):
            if os.path.exists(os.path.join(bundle, rel)):
                relpath = rel
                break
    return info, relpath


def main():
    ap = argparse.ArgumentParser(description='Intel boot kernel collection for x86/xnu86')
    ap.add_argument('-k', '--kernel', required=True)
    ap.add_argument('-o', '--out', required=True)
    ap.add_argument('-p', '--patch', action='append', default=[], metavar='IDENT',
                    help="a kext built for other macOS versions: patch its vtables in full, as kxld does")
    ap.add_argument('-s', '--system-kext', help="System.kext: its KPI plug-ins go in as code-less kexts")
    ap.add_argument('-e', '--extensions', help='a folder of kexts (an Extensions folder) to take missing '
                    'OSBundleLibraries from, recursively')
    ap.add_argument('-d', '--detour', action='append', default=[], metavar='IDENT:FUNCTION=WRAPPER,ORIGINAL',
                    help="send calls of kext IDENT's FUNCTION to WRAPPER; ORIGINAL (32 bytes of 0xcc in a kext's text) "
                    "becomes the way into the real one")
    ap.add_argument('-v', '--verbose', action='store_true')
    ap.add_argument('kexts', nargs='*')
    a = ap.parse_args()

    kdata = thin_x86_64(open(a.kernel, 'rb').read(), a.kernel)
    kernel = Image('com.apple.kernel', MachO(kdata, a.kernel))
    km = kernel.m
    if km.filetype != 2:
        die('the kernel is not MH_EXECUTE')
    base = min(s['vmaddr'] for s in km.segs if s['vmsize'] and s['name'] != '__LINKEDIT')
    if km.segs[0]['name'] != '__TEXT' or km.segs[0]['fileoff'] != 0:
        die("the kernel's first segment must be __TEXT with its Mach-O header (XNU slides from it)")

    # the kexts with code; code-less ones (System.kext's plug-ins, Info.plist only) only go in __PRELINK_INFO
    images, codeless = [kernel], []
    bundles = list(a.kexts)
    if a.extensions:
        bundles = with_dependencies(bundles, a.extensions)
    if a.system_kext:
        plugins = os.path.join(a.system_kext, 'PlugIns')
        bundles += [os.path.join(plugins, p) for p in sorted(os.listdir(plugins))
                    if p.endswith('.kext') and p not in ('Kasan.kext',)]
    for b in bundles:
        b = b.rstrip('/')
        info, relpath = load_kext(b)
        ident = info['CFBundleIdentifier']
        bundle_path = '/System/Library/Extensions/' + (
            'System.kext/PlugIns/' + os.path.basename(b) if a.system_kext and b.startswith(a.system_kext) else
            os.path.basename(b))
        if relpath is None or info.get('OSKernelResource') or info.get('OSBundleIsInterface'):
            codeless.append((ident, info, bundle_path))
            continue
        data = thin_x86_64(open(os.path.join(b, relpath), 'rb').read(), relpath)
        m = MachO(data, os.path.join(b, relpath))
        if m.filetype != 0xb:
            die(f'{ident}: not a kext bundle (MH_KEXT_BUNDLE)')
        images.append(Image(ident, m, info, bundle_path, relpath))

    # ---- layout: the kernel where it is linked, then the kexts, the info plist, the collection's header, LINKEDIT
    regions = []        # (address, bytes, name) of the flat image
    for s in km.segs:
        if s['name'] != '__LINKEDIT' and s['vmsize']:
            regions.append((s['vmaddr'], s['vmsize'], 'kernel ' + s['name']))
    cur = align(max(addr + size for addr, size, _ in regions))
    kernel_end = cur
    for im in images[1:]:
        segs = [s for s in im.m.segs if s['name'] != '__LINKEDIT']
        if segs[0]['vmaddr'] != 0 or segs[0]['fileoff'] != 0:
            die(f'{im.ident}: the first segment is not at 0 with the header')
        im.shift = cur
        im.size = align(max(s['vmaddr'] + s['vmsize'] for s in segs))
        cur += im.size
    kexts_end = cur

    # ---- the symbols images export to kexts: the kernel's, then the kexts'
    exports = {}
    for im in images:
        for _, name, ntype, nsect, ndesc, value in im.m.symbols():
            if ntype & N_STAB or not ntype & N_EXT:
                continue
            t = ntype & N_TYPE
            if t == N_SECT:
                exports.setdefault(name, value + im.shift)
            elif t == N_ABS:
                exports.setdefault(name, value)

    # ---- the flat image: segments copied, kexts linked
    hdr_va = cur
    # header size: segments (4) + one fileset entry per image, rounded to pages
    ncmd_bytes = 4 * 72 + 80 + 16 + sum(align(32 + len(im.ident) + 1, 8) for im in images)
    hdr_size = align(32 + ncmd_bytes + 72 * 2)
    info_va = hdr_va + hdr_size
    # the info plist needs every kext's address, all known now
    kext_dicts = []
    for im in images[1:]:
        d = dict(im.info)
        kmod = exports_local(im, '_kmod_info')
        if kmod is None:
            die(f'{im.ident}: no _kmod_info')
        d.update({'_PrelinkBundlePath': im.bundle, '_PrelinkExecutableRelativePath': im.relpath,
                  '_PrelinkExecutableLoadAddr': im.shift, '_PrelinkExecutableSize': im.size,
                  '_PrelinkKmodInfo': kmod})
        kext_dicts.append(d)
    for ident, info, bundle_path in codeless:
        d = dict(info)
        d['_PrelinkBundlePath'] = bundle_path
        kext_dicts.append(d)
    kc_uuid = uuid.uuid4().bytes
    info_xml = plist_xml({'_PrelinkInfoDictionary': kext_dicts, '_PrelinkKCID': kc_uuid}) + b'\0'
    info_size = align(len(info_xml))
    linkedit_va = info_va + info_size
    # each image's LINKEDIT, back to back
    le_blobs, le_cur = [], linkedit_va
    for im in images:
        le = im.m.seg('__LINKEDIT')
        blob = bytearray(im.m.data[le['fileoff']:le['fileoff'] + le['filesize']])
        im.le_old, im.le_va, im.le_blob = le['fileoff'], le_cur, blob
        le_blobs.append((le_cur, blob))
        le_cur = align(le_cur + len(blob))
    end_va = align(le_cur)
    size = end_va - base
    img = bytearray(size)

    def put(va, b):
        img[va - base:va - base + len(b)] = b

    rebases = []        # offsets of pointers to slide (bit 31: a 32-bit one)

    # the kernel: copied as it is; its local relocations become rebases (x86_64: from the first writable segment)
    for s in km.segs:
        if s['name'] != '__LINKEDIT' and s['filesize']:
            put(s['vmaddr'], km.data[s['fileoff']:s['fileoff'] + s['filesize']])
    rbase = next(s['vmaddr'] for s in km.segs if s['initprot'] & 2)
    for addr, _, pcrel, length, ext, rtype in km.relocs(km.dysym[16], km.dysym[17]):
        if pcrel:
            continue
        if ext or rtype:
            die('kernel: unexpected relocation')
        o = rbase + addr - base
        rebases.append(o if length == 3 else o | 0x80000000)

    # the kexts: moved and linked
    unresolved, weak_missing = {}, {}
    slots = {}          # offset in img of each pointer a kext has another image's symbol in -> (image, symbol, address or None)
    for im in images[1:]:
        m = im.m
        for s in m.segs:
            if s['name'] != '__LINKEDIT' and s['filesize']:
                put(s['vmaddr'] + im.shift, m.data[s['fileoff']:s['fileoff'] + s['filesize']])
        writable = [(s['vmaddr'], s['vmaddr'] + s['vmsize']) for s in m.segs if s['initprot'] & 2]

        def loc(addr):
            if not any(lo <= addr < hi for lo, hi in writable):
                die(f'{im.ident}: relocation at {addr:#x} outside its writable segments')
            return addr + im.shift - base

        for addr, _, pcrel, length, ext, rtype in m.relocs(m.dysym[16], m.dysym[17]):      # local
            if pcrel or ext or rtype or length != 3:
                die(f'{im.ident}: unexpected local relocation at {addr:#x}')
            o = loc(addr)
            struct.pack_into('<Q', img, o, struct.unpack_from('<Q', img, o)[0] + im.shift)
            rebases.append(o)
        syms = m.symbols()
        for addr, symnum, pcrel, length, ext, rtype in m.relocs(m.dysym[14], m.dysym[15]):    # external
            pcrel32 = pcrel and length == 2 and rtype in (1, 2, 6, 7, 8)    # SIGNED(_1/_2/_4), BRANCH
            if not ext or not (pcrel32 or (not pcrel and not rtype and length == 3)):
                die(f'{im.ident}: unexpected external relocation at {addr:#x} (pcrel {pcrel} type {rtype})')
            _, name, ntype, nsect, ndesc, value = syms[symnum]
            target = exports.get(name)
            if target is None:
                if ndesc & N_WEAK_REF:
                    target = 0
                    weak_missing.setdefault(im.ident, set()).add(name)
                elif not pcrel32 and '_RESERVED' in name:
                    slots[loc(addr)] = (im, name, None)     # a vtable's: its parent's, below
                    continue
                else:
                    unresolved.setdefault(im.ident, set()).add(name)
                    continue
            if pcrel32:
                # a call or a %rip-relative access (ld -kext leaves the addend; kxld's rule: S + A - (P + 4)); the
                # collection slides as a whole, so nothing to slide
                o = addr + im.shift - base
                if not any(s['vmaddr'] <= addr < s['vmaddr'] + s['vmsize'] for s in m.segs):
                    die(f'{im.ident}: relocation at {addr:#x} outside its segments')
                disp = target + struct.unpack_from('<i', img, o)[0] - (addr + im.shift + 4)
                if not -(1 << 31) <= disp < (1 << 31):
                    die(f'{im.ident}: {name} out of reach of a 32-bit displacement')
                struct.pack_into('<i', img, o, disp)
                continue
            o = loc(addr)
            struct.pack_into('<Q', img, o, struct.unpack_from('<Q', img, o)[0] + target)
            if target:
                rebases.append(o)
                slots[o] = (im, name, target)
    for ident, names in weak_missing.items():
        print(f'kcgen: {ident}: weak, not in the kernel (0): ' + ' '.join(sorted(names)), file=sys.stderr)

    # The kexts' vtables, as kxld patches them: a slot the class does not define itself (its entry is another image's
    # function) is its parent's entry there. A kext built against headers older or poorer than the family it runs with has
    # the family's reserved functions where the family has new ones. Those slots are patched in every kext; the others
    # (a parent that has come to override what the kext was built to inherit from further up) in those -p names.
    values = {}
    for im in images:
        for _, name, ntype, _, _, value in im.m.symbols():
            if ntype & 0x0e == 0x0e and not ntype & 0xe0 and name.startswith('__Z'):
                values.setdefault(name, value + im.shift)
    starts = sorted(set(values.values()))
    parent_of = {}
    for o, (im, name, target) in slots.items():
        if name.endswith('10gMetaClassE'):
            parent_of[o + base] = name[len('__ZN'):-len('10gMetaClassE')]
    done, patched = set(), {}

    def patch_vtable(cls):
        if cls in done:
            return
        done.add(cls)
        parent = parent_of.get(values.get(f'__ZN{cls}10superClassE'))
        vt, pvt = values.get(f'__ZTV{cls}'), values.get(f'__ZTV{parent}')
        if not vt or not pvt:
            return
        patch_vtable(parent)
        end = starts[bisect.bisect_right(starts, pvt)]
        for i in range(16, end - pvt, 8):
            want, = struct.unpack_from('<Q', img, pvt + i - base)
            o = vt + i - base
            if not want:
                break
            if o not in slots or slots[o][2] == want:
                continue
            im, name, target = slots[o]
            if name == '___cxa_pure_virtual' or (target is not None and im.ident not in a.patch):
                continue
            struct.pack_into('<Q', img, o, want)
            if target is None:
                rebases.append(o)
            slots[o] = (im, name, want)
            patched.setdefault(im.ident, []).append(f'{cls}+{i:#x} {name}')

    for name in list(values):
        if name.startswith('__ZTV') and not name.startswith('__ZTVN'):
            patch_vtable(name[len('__ZTV'):])
    for ident, what in patched.items():
        print(f'kcgen: {ident}: {len(what)} vtable slots from the parent class: ' + ', '.join(what[:6]) +
              (' ...' if len(what) > 6 else ''), file=sys.stderr)
    for im, name, target in slots.values():
        if target is None:
            unresolved.setdefault(im.ident, set()).add(name)
    if unresolved:
        for ident, names in unresolved.items():
            print(f'kcgen: {ident}: {len(names)} unresolved: ' + ' '.join(sorted(names)[:40]), file=sys.stderr)
        die('unresolved symbols')

    for spec in a.detour:
        detour(spec, images, exports, img, base)

    # ---- every image's Mach-O header, rewritten for its place in the collection
    for im in images:
        le_delta = (im.le_va - base) - im.le_old
        # the LINKEDIT copy: symbol values moved with the image
        blob = im.le_blob
        so = im.m.symoff - im.le_old
        for i in range(im.m.nsyms):
            ntype = blob[so + 16 * i + 4]
            if not ntype & N_STAB and ntype & N_TYPE == N_SECT and im.shift:
                v = struct.unpack_from('<Q', blob, so + 16 * i + 8)[0]
                struct.pack_into('<Q', blob, so + 16 * i + 8, v + im.shift)
        put(im.le_va, blob)
        hdr = rewrite_header(im, base, le_delta)
        put(im.shift if im is not kernel else km.segs[0]['vmaddr'], hdr)

    # ---- the collection's own header
    lcs = []
    kc_segs = [('__TEXT', hdr_va, hdr_size, 5, []),
               ('__PRELINK_INFO', info_va, info_size, 3, [('__info', info_va, len(info_xml))]),
               ('__KERNEL', base, kernel_end - base, 7, []),
               ('__KEXTS', kernel_end, kexts_end - kernel_end, 7, []),
               ('__LINKEDIT', linkedit_va, end_va - linkedit_va, 1, [])]
    for name, va, vsz, prot, sects in kc_segs:
        if not vsz:
            continue
        c = struct.pack('<II16sQQQQiiII', LC_SEGMENT_64, 72 + 80 * len(sects), name.encode(), va, vsz,
                        va - base, vsz, prot, prot, len(sects), 0)
        for sname, sva, ssz in sects:
            c += struct.pack('<16s16sQQIIIIIIII', sname.encode(), name.encode(), sva, ssz, sva - base, 0, 0, 0, 0,
                             0, 0, 0)
        lcs.append(c)
    lcs.append(struct.pack('<II16s', LC_UUID, 24, kc_uuid))
    for im in images:
        mh_va = km.segs[0]['vmaddr'] if im is kernel else im.shift
        name = im.ident.encode() + b'\0'
        csize = align(32 + len(name), 8)
        lcs.append(struct.pack('<IIQQII', LC_FILESET_ENTRY, csize, mh_va, mh_va - base, 32, 0) +
                   name.ljust(csize - 32, b'\0'))
    cmds = b''.join(lcs)
    if 32 + len(cmds) > hdr_size:
        die('collection header too big')
    put(hdr_va, struct.pack('<IiiIIIII', 0xfeedfacf, 0x01000007, 3, MH_FILESET, len(lcs), len(cmds),
                            0x1 | 0x200000, 0) + cmds)
    put(info_va, info_xml)

    # ---- xnu86's part: where things are, and the pointers to slide
    vstart = exports.get('_vstart')
    host = next((v for _, n, t, _, _, v in km.symbols() if n == '_xnulinux_host' and t & N_TYPE == N_SECT), None)
    if vstart is None or host is None:
        die('kernel: no _vstart or _xnulinux_host')
    side = SIDE_MAGIC + struct.pack('<6Q', base, size, hdr_va, vstart, host, len(rebases)) + \
        struct.pack(f'<{len(rebases)}I', *sorted(rebases))
    with open(a.out, 'wb') as f:
        f.write(img)
        f.write(side)
        f.write(TRAILER_MAGIC + struct.pack('<QQQ', len(img), len(side), 0))
    print(f'kcgen: {a.out}: {len(images)} images ({len(images) - 1} kexts with code, {len(codeless)} code-less), '
          f'{size / 1048576:.1f} MiB at {base:#x}, header at {hdr_va:#x}, {len(rebases)} pointers to slide')
    if a.verbose:
        for im in images:
            print(f'  {im.shift or km.segs[0]["vmaddr"]:#x} {im.ident}')


def kext_index(root):
    """CFBundleIdentifier -> bundle, for the kexts in an Extensions folder and their plug-ins."""
    index = {}
    for dirpath, dirs, _ in os.walk(root):
        for d in list(dirs):
            if d.endswith('.kext'):
                b = os.path.join(dirpath, d)
                try:
                    index.setdefault(load_kext(b)[0]['CFBundleIdentifier'], b)
                except (OSError, KeyError, plistlib.InvalidFileException):
                    pass
    return index


def with_dependencies(bundles, root):
    """The kexts asked for and every library they need, from root (the kernel's own interfaces aside)."""
    index = kext_index(root)
    out, seen, todo = [], set(), [b.rstrip('/') for b in bundles]
    while todo:
        b = todo.pop(0)
        info = load_kext(b)[0]
        ident = info['CFBundleIdentifier']
        if ident in seen:
            continue
        seen.add(ident)
        out.append(b)
        for lib in info.get('OSBundleLibraries', {}):
            if lib in seen or lib.startswith('com.apple.kpi.') or lib.startswith('com.apple.kernel'):
                continue
            if lib not in index:
                die(f'{ident} needs {lib}, which is not in {root}')
            todo.append(index[lib])
    return [b for b in out if '/System.kext/' not in b]


# the instructions a function may begin with for a detour: none depends on its own address
PROLOGUE = (b'\x55', b'\x48\x89\xe5', b'\x41\x57', b'\x41\x56', b'\x41\x55', b'\x41\x54', b'\x53')


def detour(spec, images, exports, img, base):
    """FUNCTION's first instructions moved to ORIGINAL, which goes on behind them, and a jump to WRAPPER in their place."""
    try:
        where, names = spec.split('=')
        ident, function = where.split(':')
        wrapper, original = names.split(',')
    except ValueError:
        die(f'--detour {spec}: not IDENT:FUNCTION=WRAPPER,ORIGINAL')
    im = next((i for i in images if i.ident == ident), None)
    at = exports_local(im, function) if im else None
    for name, va in ((where, at), (wrapper, exports.get(wrapper)), (original, exports.get(original))):
        if va is None:
            die(f'--detour {spec}: no {name}')

    def jump(src, dst):
        return b'\xe9' + struct.pack('<i', dst - (src + 5))

    n = 0
    while n < 5:
        step = next((len(p) for p in PROLOGUE if img.startswith(p, at - base + n)), 0)
        if not step and img[at - base + n] == 0xb8:     # mov $imm32, %eax
            step = 5
        if not step:
            die(f'--detour {spec}: {function} begins with an instruction that cannot be moved')
        n += step
    o, room = exports[original] - base, 32
    if img[o:o + room] != b'\xcc' * room:
        die(f'--detour {spec}: {original} is not {room} bytes of 0xcc')
    moved = bytes(img[at - base:at - base + n])
    img[o:o + n + 5] = moved + jump(exports[original] + n, at + n)
    img[at - base:at - base + n] = jump(at, exports[wrapper]).ljust(n, b'\x90')
    print(f'kcgen: {ident}: {function} goes to {wrapper}', file=sys.stderr)


def exports_local(im, name):
    for _, n, ntype, _, _, value in im.m.symbols():
        if n == name and ntype & N_TYPE == N_SECT:
            return value + im.shift
    return None


def rewrite_header(im, base, le_delta):
    """The image's header and load commands, moved: segments and sections at their collection addresses (file
    offsets flat), LINKEDIT data at its new place, relocations gone (applied), no code signature."""
    m = im.m
    out = []
    for cmd, off, size in m.cmds:
        c = bytearray(m.data[off:off + size])
        if cmd == LC_SEGMENT_64:
            name = c[8:24].rstrip(b'\0').decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', c, 24)
            nsects = struct.unpack_from('<I', c, 64)[0]
            if name == '__LINKEDIT':
                va = im.le_va
                struct.pack_into('<QQQQ', c, 24, va, align(len(im.le_blob)), va - base, len(im.le_blob))
            else:
                va = vmaddr + im.shift
                struct.pack_into('<QQQQ', c, 24, va, vmsize, va - base if vmsize else 0, vmsize)
            for j in range(nsects):
                so = 72 + 80 * j
                addr, ssize, soff = struct.unpack_from('<QQI', c, so + 32)
                sflags = struct.unpack_from('<I', c, so + 64)[0]
                zerofill = (sflags & 0xff) in (0x1, 0xc, 0x12)
                struct.pack_into('<QQI', c, so + 32, addr + im.shift, ssize, 0 if zerofill else addr + im.shift - base)
                struct.pack_into('<II', c, so + 56, 0, 0)          # reloff, nreloc
        elif cmd == LC_SYMTAB:
            symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', c, 8)
            struct.pack_into('<IIII', c, 8, symoff + le_delta, nsyms, stroff + le_delta, strsize)
        elif cmd == LC_DYSYMTAB:
            d = list(struct.unpack_from('<18I', c, 8))
            for k in (6, 8, 10, 12):            # tocoff, modtaboff, extrefsymoff, indirectsymoff
                if d[k]:
                    d[k] += le_delta
            d[14] = d[15] = d[16] = d[17] = 0   # relocations: applied
            struct.pack_into('<18I', c, 8, *d)
        elif cmd in LINKEDIT_DATA:
            dataoff, datasize = struct.unpack_from('<II', c, 8)
            if datasize:
                struct.pack_into('<I', c, 8, dataoff + le_delta)
        elif cmd == LC_CODE_SIGNATURE:
            continue
        out.append(bytes(c))
    cmds = b''.join(out)
    if len(cmds) > m.sizeofcmds:
        die(f'{im.ident}: load commands grew')
    hdr = bytearray(m.data[0:32])
    struct.pack_into('<II', hdr, 16, len(out), len(cmds))
    struct.pack_into('<I', hdr, 24, m.flags | MH_DYLIB_IN_CACHE)
    return bytes(hdr) + cmds + b'\0' * (m.sizeofcmds - len(cmds))


def plist_xml(obj):
    """XML plist the way XNU's OSUnserializeXML reads it (integers in lowercase hex with a size)."""
    from base64 import b64encode
    from xml.sax.saxutils import escape

    def enc(o):
        if isinstance(o, bool):
            return '<true/>' if o else '<false/>'
        if isinstance(o, int):
            return f'<integer size="64">0x{o & 0xffffffffffffffff:x}</integer>'
        if isinstance(o, str):
            return f'<string>{escape(o)}</string>'
        if isinstance(o, bytes):
            return f'<data>{b64encode(o).decode()}</data>'
        if isinstance(o, float):
            return f'<real>{o!r}</real>'
        if isinstance(o, dict):
            return '<dict>' + ''.join(f'<key>{escape(str(k))}</key>{enc(v)}' for k, v in o.items()) + '</dict>'
        if isinstance(o, (list, tuple)):
            return '<array>' + ''.join(enc(v) for v in o) + '</array>'
        if hasattr(o, 'isoformat'):
            return f'<date>{o.isoformat()}</date>'
        die(f'plist: cannot encode {type(o)}')

    return ('<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0">' + enc(obj) + '</plist>\n').encode()


if __name__ == '__main__':
    main()
