# Building XNU for x86_64 macOS on Linux (milestone 3)

The macOS 26 kernel (`xnu-12377.121.6`, macOS 26.5) built for Intel, on an x86_64 Linux machine, with no Mac and no
Apple compiler: upstream LLVM 21, and macOS-DroidVM's Linux ports of Apple's linker and Mach-O tools.

```sh
# LLVM 21 in /usr/lib/llvm-21 (apt.llvm.org, or llvm-project's LLVM-21.x-Linux-X64 release unpacked and linked there)
DVM=~/w/dvm x86/xnu-build/setup.sh      # macOS-DroidVM's toolchain and tree, the x86_64 adapters and headers (~10 min)
DVM=~/w/dvm x86/xnu-build/build.sh      # the kernel (~15 min on 4 cores)
# -> ~/w/dvm/out/x12377/build/xnu/x86-obj/DEVELOPMENT_X86_64/kernel.development
```

| File | What |
|---|---|
| `setup.sh` | macOS-DroidVM's toolchain and xnu tree without Darling/AppleClang; `binx86/` compiler adapters for `x86_64-apple-macos26.0` against the macOS 26.1 SDK; `gunyah-linux-x86.mk`, the Linux build overrides; then `fakeroot.sh` |
| `fakeroot.sh` | the headers-only SDK root the kernel builds against: AvailabilityVersions, libplatform and libdispatch kernel headers, the tree's X86_64 `installhdrs`, `libfirehose_kernel.a` for x86_64 |
| `build.sh` | `make` of the tree for `ARCH_CONFIGS=X86_64` (`CONFIG=DEVELOPMENT` or `RELEASE`), with `XNULINUX_X86` for C and assembly |
| `env.sh` | the environment the three share |
| `rt/kernel_rt.c` | the two functions the kernel takes from Apple's (non-public) compiler runtime `libclang_rt.cc_kext.a`: LLVM profile buffers, never filled here |
| `patches/` | 0001–0003: the tree's x86_64 fixes (two of macOS-DroidVM's arm64 bring-up diagnostics, guarded for arm64; the kernel map below Linux's part of slot 511). 0004–0021: the hosted machine layer, under `XNULINUX_X86` and live only when the loader passes `xnulinux_host`, but for the user-mode entries in `idt64.s`, which are always hosted (`docs/x86_64-boot.md`). 0028: macOS 27's longer `posix_spawnattr`, told by its size. 0029: a host call no longer stops XNU's CPU. 0030: the kernel does SSE instructions whose 16-byte operand is misaligned (x86_64 code of macOS 27 that only Rosetta runs on Apple's machines; `xnulinux_sse=0` turns it off; test: `x86/test/sse_align`). 0031: disk requests at the same time. 0032: the code signature checks with the CPU's SHA instructions, large files by several threads (test: `x86/test/sha256_ni`) |

## The result

`kernel.development`: Mach-O x86_64, Darwin Kernel Version 25.5.0, 68,108 symbols, the same segment layout as Apple's
(`__HIB` at `0xffffff8000100000`, `__TEXT` at `0xffffff8000200000`).

Against Apple's own Intel `kernel.development` from the 26.5.2 KDK (`xnu_development-12377.121.10`), the kernel exports
24,792 symbols to Apple's 24,822. Of Apple's, 376 are missing here, all from Apple's closed-source parts: Tightbeam IPC
(`tb_*`, 213), Intel CPU power management (`xcpm_*` and C-state tables, 124 plus a few), vectorised `crc32`/`adler32`,
the work-interval machine hooks, Skywalk's flow-prefix-delegation (`fsw_fpd_*`). These are what milestone 7 has to
supply, stub or leave out when Apple's Intel kexts are linked with this kernel.
