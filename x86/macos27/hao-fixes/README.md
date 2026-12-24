# Four fixes to hao's translator, by Long0823-1, on macOS 27 on Linux

macOS 27 has programs that exist only for Apple silicon. [hao](https://github.com/lythka/hao)'s translator (`libhao.dylib`)
runs them on Intel. [Long0823-1](https://github.com/Long0823-1/Linux-Subsystem-for-macOS-ARM-Support) runs macOS 27 with hao in
a virtual machine and published fixes to it (MIT). These are four of them, put into the hao release this project uses.

All the credit for finding and fixing these goes to Long0823-1. Their originals are in `long0823-original/`, as published;
their licence is `LICENSE`.

## What they fix

| Fix | The problem |
|---|---|
| `export-trie-empty-edge` | A library's list of names stores `_foo` beside `_foobar` with an empty branch. hao's walks of that list skipped empty branches, so names like `_foo` were "not found" (VLC: 596 missing, GOG Galaxy's OpenSSL too). |
| `narrowret-iconservices` | `_ISProcessIsRoot` answers yes/no in one byte with rubbish above it; the ARM caller read the whole register, so icon helpers thought they were root and refused everyone: blank icons. |
| `narrowret-rendering` | 55 more yes/no functions in CoreGraphics, QuartzCore and SkyLight with the same fault: "no" looked like "yes" (a black wallpaper in their tests). |
| `probe-mask-query` | hao's careful memory reads trusted their own record of the signal mask. When the record was wrong, a thread waited at the read for ever (Zed at 800 % CPU). Now they ask the kernel. Cost by their measurement: 307 -> 1176 ns for such a call. |

## Fitted to the release macOS 27.2.1 uses here

The macOS 27.2.1 payload this project runs was built from hao-runtime commit `497f126`, which is not public. The closest public
version is the release `v0.0.1-beta.1` (`a2e29a4`): built here, it exports the same 729 names as the installed library and uses
the same formats (saved translations v8, interface units v2). Long0823-1's fixes were made for the later `d25585f`, so:

- `0001-*.patch`: export-trie-empty-edge and both narrowret fixes. Two of bridge.c's walks that export-trie-empty-edge changes
  (`trie_has`, `hao_native_exported`) do not exist in this release; the other two walks and macho.c's lookup got the fix.
- `0002-*.patch`: probe-mask-query, fitted by hand to this release's older `hao_probe_safe`. Its new fields go at the end of
  `hao_thread` so the fields before keep their offsets. As before, a native handler that blocks the signals still turns the
  careful reads off.

A newer hao (`d25585f`) saves translations in format 10: the installed ones would all be refused. That is why the release
was used.

## Building

On Linux, with clang and a macOS SDK (26.1 here; it lacks one name that the 27 SDK has):

```
git clone https://github.com/lythka/hao-runtime && cd hao-runtime && git checkout a2e29a4
git am /path/to/x86/macos27/hao-fixes/000*.patch
make CC="clang -target x86_64-apple-macosx26.0 -isysroot SDK -fuse-ld=lld -DLC_LAZY_LOAD_DYLIB_INFO=0x3a" \
     AR=llvm-ar RANLIB=llvm-ranlib build/libhao.dylib
```

The Makefile ends with `codesign` and an `otool` check: on Linux, give it stand-ins (`llvm-otool` as `otool`, and sign the
library again with `codesign -f -s -` on macOS).

Installing it means replacing `/usr/lib/hao/libhao.dylib` in macOS 27 and removing the old saved translations in
`/private/var/db/hao`: saved translations work only with the exact library that made them. hao's own `hao.aot` service makes
them again about two minutes after the next sign-in.

## Tests and what was seen

- `export_trie_test.c`: hao's lookup taken out of `src/macho.c` (from `static uint64_t read_uleb(` up to
  `int hao_image_export_info(`, compiled with `-DLOOKUP='"that-part.inc"'`), on Long0823-1's three tables, a GOG-style `_BIO_new` / `_BIO_new_file` table and broken tables.
  The release as published fails 4 of 5; with the fix, 0 of 5.
- In the test machine (QEMU with the laptop's settings, a copy of the laptop's macOS 27.2.1 disk, 24 December 2026): login
  screen, sign-in, desktop, Dock icons, widgets and Safari; no panic. hao's service made the saved translations again:
  966 programs, 0 failed, in about two minutes.
- On the laptop (Razer Blade 15, 24 December 2026): installed as an update; the owner used it and reports it looks good.
  That first run lasted about two minutes, with no panic. Not measured yet: whether the menu-bar crash, a helper that keeps
  a core busy, or blank icons improve, and how long the saved translations take to be made again on the laptop.

Long0823-1's other fixes (VLC/Electron/Homebrew, a VideoToolbox callback, 16 KB slides, bare dlopen, app identities, code
written while running) are not compared yet. Their AVX-512 fix is not needed on hardware that has AVX-512BW.
