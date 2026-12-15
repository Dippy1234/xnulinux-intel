#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The kernel's SHA-256 (osfmk/i386/sha256_ni.c, patch 0032) against Python's: sizes around every block and page edge, at
odd addresses, with the vector registers in use by the thread and not. Needs a CPU with the SHA instructions and clang.
  python3 sha256_ni_test.py XNU"""
import ctypes
import hashlib
import pathlib
import random
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
HEADERS = ["i386/cpuid.h", "i386/proc_reg.h", "i386/machine_routines.h", "kern/cpu_number.h", "kern/cpu_data.h"]

with tempfile.TemporaryDirectory() as tmp:
    for name in HEADERS:
        path = pathlib.Path(tmp, name)
        path.parent.mkdir(exist_ok=True)
        path.write_text("")
    state = pathlib.Path(tmp, "state.c")
    state.write_text("int ts, interrupts = 1, preemption, wrong;\n")
    lib = pathlib.Path(tmp, "sha.so")
    subprocess.run(["clang", "-O2", "-Wall", "-Werror", "-shared", "-fPIC", "-DXNULINUX_X86=1", f"-I{tmp}", "-include",
                    HERE / "kernel.h", pathlib.Path(sys.argv[1], "osfmk/i386/sha256_ni.c"), state, "-o", lib], check=True)
    sha = ctypes.CDLL(str(lib))
    sha.xnulinux_sha256.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p]
    ts, interrupts, preemption, wrong = (ctypes.c_int.in_dll(sha, n) for n in ("ts", "interrupts", "preemption", "wrong"))
    rng = random.Random(27)
    sizes = sorted({*range(300), *(n + d for n in (4096, 8192, 16384) for d in range(-70, 71)), 1 << 20})
    bad = 0
    for size in sizes:
        for free in (0, 1):
            at = rng.randrange(16)
            data = ctypes.create_string_buffer(rng.randbytes(at + size), at + size + 1)
            digest = ctypes.create_string_buffer(32)
            ts.value = free
            if not sha.xnulinux_sha256(ctypes.addressof(data) + at, size, digest):
                sys.exit("this CPU has no SHA instructions")
            bad += digest.raw != hashlib.sha256(data.raw[at:at + size]).digest()
            bad += (ts.value, interrupts.value, preemption.value) != (free, 1, 0)
    print(f"{2 * len(sizes)} digests, {bad} wrong, {wrong.value} register uses that an interrupt could spoil")
    sys.exit(bool(bad or wrong.value))
