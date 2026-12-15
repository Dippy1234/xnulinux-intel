# kcgen: the boot kernel collection for hosted Intel XNU

Intel XNU boots from a kernel collection (an `MH_FILESET`: the kernel and its kexts, `KCFormatFileset`), which Apple
makes with `kmutil` on a Mac. `kcgen.py` makes one on Linux for x86/xnu86, from the kernel x86/xnu-build builds and
kexts: Apple's, from the Kernel Debug Kit, and xnulinux's own (x86/kexts).

| | |
|---|---|
| `kdk-kexts.py` | takes `System/Library/Extensions` out of the KDK that x86/xnu-build/setup.sh fetched |
| `kcgen.py` | the collection: kernel, kexts (with every library they need, `-e`), System.kext's KPI interfaces |

```sh
DVM=~/w/dvm python3 x86/kcgen/kdk-kexts.py ~/kdk-x86-kexts
# or the KDK of the macOS build the collection boots (its kexts and its user space go together), e.g. 26.7.3:
#   github.com/dortania/KdkSupportPkg/releases/download/25G342/Kernel_Debug_Kit_26.7.3_build_25G342.dmg
DVM=~/w/dvm python3 x86/kcgen/kdk-kexts.py ~/kdk-x86-kexts-25G342 Kernel_Debug_Kit_26.7.3_build_25G342.dmg
E=~/kdk-x86-kexts/System/Library/Extensions; X=~/w/dvm/out/x12377
python3 x86/kexts/build.py /tmp/x86kexts x86/kexts/XnuPlatform
python3 x86/kcgen/kcgen.py -k $X/build/xnu/x86-obj/DEVELOPMENT_X86_64/kernel.development \
  -s $E/System.kext -e $E -o /lib/firmware/xnu86/BootKC.kc \
  $E/corecrypto.kext $E/AppleImage4.kext $E/AppleMobileFileIntegrity.kext $E/Sandbox.kext $E/pthread.kext \
  /tmp/x86kexts/XnuPlatform.kext
sudo insmod x86/xnu86/xnu86.ko kernel=/lib/firmware/xnu86/BootKC.kc
```

What it does, as far as hosted XNU needs it of `kmutil`:

- the kernel's segments stay at their link addresses; each kext follows, moved whole to its place;
- the kexts are linked: their own pointers moved with them, their undefined symbols bound to the kernel's and the other
  kexts' exports (x86_64 kexts carry classic relocations: 64-bit pointers, and 32-bit `%rip`-relative calls and
  accesses, kxld's rule `S + A - (P + 4)`);
- every image's `__LINKEDIT` goes into one collection-wide `__LINKEDIT` at the end, with the symbol values moved;
- `__PRELINK_INFO` holds the kexts' Info.plists (their `_x86_64` keys in place of the plain ones) with where each one
  is (`_PrelinkExecutableLoadAddr`, `_PrelinkKmodInfo`, ...), written the way XNU's `OSUnserializeXML` reads it;
- the collection's `MH_FILESET` header lists its segments and one `LC_FILESET_ENTRY` per image, each image's header
  marked `MH_DYLIB_IN_CACHE`.

The file is flat (file offset = address - the lowest address) and unslid, with no chained fixups: a list of the
pointers to slide and a trailer follow the image. xnu86 copies the image, slides those pointers (the booter's part)
and passes the header's physical address in `KC_hdrs_vaddr`; XNU slides the Mach-O headers and symbol tables itself
(`i386_slide_and_rebase_image`, `kernel_collection_adjust_mh_addrs`).

`-d IDENT:FUNCTION=WRAPPER,ORIGINAL` sends a function of any image to a kext's WRAPPER, while the collection is made:
FUNCTION's first instructions move to ORIGINAL (32 bytes of `0xcc` in a kext's text), which goes on behind them. Nothing
is patched at run time; a function that begins with an instruction that cannot be moved is refused. The collection for
macOS 27 needs it (`x86/kexts/XnuDarwin27`).

C++ vtables: a reserved slot the parent class now uses is patched in every kext, all inherited slots with `-p IDENT`.
Not done yet: split-segment kexts,
an auxiliary collection.
