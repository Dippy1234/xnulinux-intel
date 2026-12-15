# xnulinux on x86_64: macOS 26 (Intel) hosted on Linux

Goal: the same thing xnulinux does on arm64, on an Intel PC: Apple's macOS 26 (Tahoe, the last macOS for Intel) running
natively next to Linux on the same CPUs, with no hypervisor, using Linux's drivers for disk, network, input and GPU.

Target machine: Razer Blade 15 Advanced (2021), Intel Core i7-11800H (Tiger Lake-H), Intel Iris Xe + NVIDIA RTX 3080,
64 GB RAM, Fedora (kernel 6.17 or later).

## Why this is a port and not a version change

The kernel xnulinux builds is already the macOS 26 kernel (`xnu-12377.121.6`, run with a macOS 27 userland by
`xnu-patches/0004`). What ties the project to arm64 is everything around that source:

| Piece | arm64 today | x86_64 |
|---|---|---|
| `xnu-patches/0001` (12,400 lines) | the LINUX64 machine layer in `osfmk/arm64` | a new machine layer patch set on `osfmk/i386` and `osfmk/x86_64` |
| `xnu-ko/world.S` | switches TTBR0, PAC keys, TPIDR | switches CR3, IDT, IA32_LSTAR, GS base (this document) |
| `fki-ko/fki_arm64.c` | arm64 backend | `fki-ko/fki_x86_64.c` (done) |
| `xnu-ko/macho.c`, `xnu_main.c` | arm64e chained fixups (PAC signing), ARM device tree | x86_64 fileset fixups, `boot_args` instead of a device tree |
| Apple's kexts | from the macOS 27 arm64 kernelcache in the IPSW | from the Intel macOS 26 install's `BootKernelExtensions.kc` |
| `kexts/XnuDisplay` | an `IOMobileFramebuffer` (Apple silicon's display ABI) | an `IOFramebuffer` (Intel macOS's) |
| `kexts/XnuCPU` | one `IOCPU` per ARM device-tree CPU node | the same idea, without ACPI |
| `gpu/xnu-cpu-metal` | Metal plugin built for arm64 macOS | the same plugin built for x86_64 macOS |

What carries over unchanged: `fki_common.c`, `fki_chan.c`, `fki_hostcall.c` (they build for x86_64 as they are), the
host-side services (`xnudrmd`, Venus/virglrenderer on the Linux GPU driver), the disk, network and channel designs, and
the kexts' IOKit sources (rebuilt for x86_64).

## The world switch (milestone 1, done)

Proven by `x86/fxk`: a small foreign kernel that runs next to Linux the way XNU will. Each CPU that hosts it is a Linux
kernel thread bound to that CPU, inside `fki_enter()` (no preemption, interrupts off, the FPU handed over).

What each world loads while it runs:

| | Linux's world | The foreign world |
|---|---|---|
| CR3 | Linux's (its PCID, restored with NOFLUSH) | the foreign top-level table, PCID 0 (Linux never uses PCID 0) |
| Top-level slots 256..511 | Linux's kernel half | the same entries, copied: Linux stays mapped |
| Top-level slots 256..271 | empty (Linux's guard hole) | the foreign kernel's own (16 × 512 GiB) |
| Slots 0..255 | the current task | the foreign user address space |
| IDT | Linux's | the foreign one; its NMI, #DF and #MC gates are Linux's own, on Linux's IST stacks |
| GDT, TSS | Linux's | Linux's, kept loaded (the foreign kernel uses Linux's selectors) |
| TSS.RSP0 | Linux's entry stack | the foreign kernel stack while foreign user code runs |
| IA32_LSTAR | `entry_SYSCALL_64` | the foreign SYSCALL entry |
| GS base, kernel mode | Linux's per-CPU area | the foreign kernel's per-CPU data |
| KERNEL_GS_BASE, foreign user mode | — | Linux's per-CPU area, so Linux's NMI entry works from foreign user mode |
| `cpu_current_top_of_stack` | the kernel thread's stack top | a stack of the foreign world's own (see below) |
| IA32_S_CET | Linux's (IBT enforced on Fedora) | ENDBR_EN off (XNU has no ENDBR64 landing pads) |
| IA32_U_CET | — | 0 before foreign user code |
| FPU/AVX state | Linux forgets it at `fki_enter()` | XSAVEd before every excursion into Linux, XRSTORed after |

How each kind of event reaches its owner:

- **Hardware interrupts** (vectors 32..255) arrive at the foreign IDT. The stub saves the foreign state, loads Linux's
  world on the kernel thread's stack, and raises the same vector again with `int $n` through Linux's IDT. The local
  APIC still has it in service; Linux's handler ends it. Then, if Linux wants the CPU (`need_resched`), the foreign world
  yields (`fki_yield`), which keeps RCU and the soft-lockup watchdog happy. Then the foreign world resumes.
- **NMI, #DF, #MC** go straight to Linux's handlers on Linux's IST stacks, from either world, at any instruction. With
  FSGSBASE, Linux's paranoid entry saves and restores whatever GS base it finds, so a foreign GS is fine.
- **Exceptions, SYSCALL** from foreign code go to the foreign kernel's own handlers.
- **Upcalls**: the foreign kernel calls Linux (idle, file I/O, network, a yield) by switching to Linux's world on the
  kernel thread's stack, calling the `fki_*` function, and switching back. Linux may switch tasks inside; the
  foreign world re-reads Linux's CR3 every time it comes back, as `world.S` does with TTBR0 on arm64.

Two things the test showed that the arm64 design did not need:

1. **The top-of-stack word.** When an NMI or #MC arrives in foreign user mode, Linux's entry code takes it as a user-mode
   event of the current task and builds its frame at the top of that task's kernel stack. The current task is the
   kernel thread whose stack holds the live frames of the world switch, so the foreign world points
   `cpu_current_top_of_stack` at a stack of its own while it runs, and puts Linux's value back before Linux runs.
2. **The FPU.** Linux's interrupt code may use SIMD (crypto, checksums in softirqs) and does not save a kernel
   thread's registers first, so every excursion into Linux saves the foreign XSAVE state.

What the host must be (`fki_arch_init()` refuses the others):

| Requirement | On the Razer (i7-11800H, Fedora) |
|---|---|
| No page-table isolation (PTI): Linux's entry code would switch CR3 on NMIs | Tiger Lake is not affected by Meltdown: PTI is off by default |
| No FRED (events must go through an IDT) | Tiger Lake has no FRED |
| 4-level paging | Tiger Lake has no LA57 |
| FSGSBASE, XSAVE | yes |
| No `retbleed=stuff` (call-depth tracking puts `%gs` accesses in every call) | Tiger Lake uses eIBRS, not call-depth tracking |

### Test results (QEMU TCG, Ubuntu's Linux 7.0.0-44-generic, 2 CPUs)

| Test | Result |
|---|---|
| Foreign world on CPU 1, 20 s | 15 user runs, 15,060 system calls, 930 page faults, 13,185 interrupts handed to Linux from foreign user mode, 0 errors |
| Foreign worlds on CPUs 0 and 1 at once, 30 s | 31 user runs, 0 errors; Linux's own processes kept running on both CPUs |
| 40 NMIs injected while running | 12 landed in foreign user mode, 1 in the foreign kernel, 27 in Linux: all handled, 0 errors |
| Soak, both CPUs, 90 s (past the 21 s RCU stall limit) | 84 user runs, 84,336 system calls, 5,208 page faults, 89,305 interrupts handed to Linux, 0 errors, no RCU stall or lockup warning |

### On the Razer (i7-11800H, Fedora 45, Linux 7.3.6-300.fc45)

Foreign worlds on CPUs 2 and 3 for 30 s: 304 user runs on each, 305,216 system calls and 18,848 page faults on each,
0 errors, no kernel complaint, clean unload. Host capabilities `0x1f00`: kernel IBT, user shadow stacks, PCID and PKU
all on, XCR0 `0x2e7` (AVX-512 and PKRU in a 2,696-byte XSAVE area). This exercised what QEMU could not: the S_CET swap,
U_CET clearing, Linux's CR3 restored with NOFLUSH, AVX-512 state across excursions into Linux.

Two Fedora fixes came out of it: `<asm/cpuid/api.h>` (Linux 7.3 no longer includes it through `processor.h`), and
calling kallsyms-resolved kernel functions without an indirect branch (`fki_call_raw`), because kernel IBT faulted on
`kallsyms_lookup_name`, whose ENDBR64 Linux had sealed.

## Milestones

1. **The world switch** (done): `fki-ko/fki_x86_64.c`, `x86/fxk`.
2. **The world switch on the Razer** under Fedora (done): `x86/README.md`.
3. **XNU builds for x86_64 on Linux** (done): `xnu-12377.121.6` (macOS 26.5), `X86_64`, upstream LLVM 21 and
   macOS-DroidVM's Linux ld64, no Mac (`x86/xnu-build/`). It exports 24,792 symbols to the 24,822 of Apple's own Intel
   kernel from the 26.5.2 KDK; the 376 missing are Apple's closed-source parts (Tightbeam, Intel CPU power management).
   The macOS on the Razer is 26.7.3: its kexts may want a newer tag when Apple publishes one (milestone 7).
4. **The LINUX64 x86 machine layer** (`x86/xnu-build/patches/`, plan in `docs/x86_64-boot.md`), the counterpart of patch 0001:
   - XNU's address space shares slots 510 and 511 with Linux one level down (done: the kernel map ends below Linux's
     part of slot 511), instead of moving into the guard hole;
   - Linux's GDT, TSS and selectors (`KERNEL64_CS` 0x10, `KERNEL_DS` 0x18, `USER64_CS` 0x33, `USER_DS` 0x2b);
   - the entry stubs in `osfmk/x86_64/idt64.s` on the convention above (swapgs to Linux's base, then XNU's);
   - external interrupts forwarded to Linux; no LAPIC, I/O APIC, HPET or PIT programming;
   - the timer through `fki_idle_until` deadlines; the TSC stays XNU's timebase, as on real Intel Macs;
   - IPIs and TLB shootdowns through `fki_kick_cpu`; CPUs started as Linux kernel threads, not with INIT/SIPI;
   - no PCID in XNU's pmap; cache attributes mapped onto Linux's PAT; no writes to CR0, CR4, EFER, PAT or
     model-specific MSRs Linux owns; no ACPI, EFI runtime services or microcode;
   - spinlocks that tolerate a preempted holder (as `0005-linux64-pv-ticket-locks` on arm64).

   Done so far, in QEMU (`docs/x86_64-boot.md`, 4a–4d): hosted, XNU boots through `kernel_bootstrap` to its scheduler,
   `kernel_bootstrap_thread`, IOKit's start and the beginning of `bsd_init`, where it first needs a kext (corecrypto).
   Linux's selectors, the in-memory local APIC, Linux's PAT/MTRRs/EFI untouched, and XCR0/CR0.TS kept per world are in.
5. **xnu.ko for x86_64**: x86_64 fileset fixups (no PAC), a `boot_args` page (memory map of the carve-out, command
   line, framebuffer) instead of a device tree, entry in 64-bit mode.
6. **Platform kexts**: an `XnuPlatform` expert in place of `AppleACPIPlatformExpert` (CPUs, the Mac identity), an SMC
   stand-in, `XnuDisplay` as an `IOFramebuffer`, and the disk, input, Ethernet and channel kexts built for x86_64.
7. **The kernel collection and the disk**: Apple's Intel kexts from the Razer's own macOS 26 install
   (`/System/Library/KernelCollections/BootKernelExtensions.kc`) linked with the built kernel; the system disk copied from
   that install. No Apple binaries in the repository, as now.
8. **Boot to the desktop** (CPU rendering).
9. **The GPU**: the Metal plugin built for x86_64 macOS, Venus over Linux's Vulkan driver: the Iris Xe (ANV) for
   "Battery", the RTX 3080 for "Power".

Milestones 3 to 8 are the bulk of the work: kernel engineering of the kind the arm64 port took (250 commits).

## Risks

- ~~Apple's Intel kexts are linked for slots 510..511 and would have to slide by about 127 TiB~~: gone, XNU keeps its own
  addresses and shares those slots with Linux (`docs/x86_64-boot.md`).
- Intel XNU wants its image and boot structures below 4 GiB physical: the host reserves a low area at boot.
- AMFI and the platform version, as on arm64 (`scripts/kc-amfi-platform.py` is arm64 code).
- Intel macOS expects ACPI, an SMC and an EFI-booted platform in many places beyond the kernel.
- WindowServer on Intel wants a Metal GPU: without milestone 9, the desktop is slow.
- The XNU source tag must match the macOS 26 build whose kexts are used (the kernel/kext ABI).
