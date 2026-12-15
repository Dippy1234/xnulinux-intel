#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
ubt_sym.py LOG CACHE NAME...: the user backtraces (xnulinux_threads' "ubt" lines, patch 0018) of the processes NAME...
in a boot log, each address with its dylib and function from the dyld shared cache CACHE (dsc_sym.py; the boot with
-disable_aslr, so unslid). Addresses outside the cache (the program's own code) are printed as they are.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dsc_sym  # noqa: E402

THREAD = re.compile(r'xnulinux: thread \S+ tid (\d+) state (\S+) wait \S+ cont \S+ ?(.*) pid (-?\d+) (.*?)\s*$')


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    log, cache_path, names = sys.argv[1], sys.argv[2], set(sys.argv[3:])
    cache = dsc_sym.Cache(cache_path)
    cur = None
    for line in open(log, errors='replace'):
        m = THREAD.search(line)
        if m:
            tid, state, tname, pid, pname = m.groups()
            cur = (tid, state, tname.strip(), pid, pname) if pname in names else None
            continue
        if cur and 'xnulinux:   ubt ' in line:
            tid, state, tname, pid, pname = cur
            print(f'{pname} (pid {pid}) thread {tid} {tname} state {state}:')
            for a in line.split('ubt ', 1)[1].split():
                v = int(a, 16)
                if v == 0:
                    break
                r = cache.lookup(v)
                where = None
                if r:
                    name, seg, mh, sym, nxt = r
                    where = (f'{os.path.basename(name)}: {sym[1]} + {v - sym[0]:#x}' if sym
                             else f'{os.path.basename(name)} {seg}')
                print(f'    {v:#x}  {where or "(not in the shared cache)"}')
            cur = None


if __name__ == '__main__':
    main()
