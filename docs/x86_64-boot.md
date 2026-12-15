# Stage 4: XNU's x86_64 machine layer on Linux

How the Intel kernel built in stage 3 (`x86/xnu-build/`) is changed to run inside Linux the way `x86/fxk` does
(`docs/x86_64-port.md`). Every XNU change is guarded by `XNULINUX_X86` (`build.sh` defines it) and kept as a patch in
`x86/xnu-build/patches/`.

## Where XNU lives: sharing slots 510 and 511 (4a, done)

Intel XNU's address space, by top-level (PML4) slot, against Linux's 4-level layout:

| Slot | XNU | Linux | Result |
|---|---|---|---|
| 511 | kernel image and kernel map, `0xffffff8000000000`.. | kernel text, modules, fixmap, vsyscall in the top 2 GiB (second-level entries 510, 511); EFI runtime from `0xffffffef00000000`, in its own EFI page tables | shared one level down: XNU's kernel map ends at `0xffffffeeffffefff` (patch 0003), XNU uses second-level entries 0..443, Linux 510..511 |
| 510 | kexts ("basement"), its top 2 GiB | ESPFIX stacks, at its bottom | shared one level down |
| 509 .. 496 | the physical map (one slot per 512 GiB of RAM: one on the Razer) | unused (KASAN shadow only on KASAN kernels) | XNU's |
| 495, 494 | KASAN (KASAN builds only) | unused | XNU's |
| 493 | the double map (entry trampolines, descriptor tables) | unused | XNU's |
| 256 .. 492 | — | direct map, vmalloc, vmemmap, CPU entry area (508) | Linux's |

The first plan (`x86_64-port.md`) moved all of XNU into the guard hole (256..271). Sharing is better: XNU keeps the
addresses Apple's Intel kexts are linked for (no 127 TiB slide of the kernel collection) and the top-512-GiB assumption
of its packed pointers (`VM_KERNEL_POINTER_SIGNIFICANT_BITS` 39) still holds.

What it asks of the loader (4b): XNU's second-level tables for slots 510 and 511 carry copies of Linux's entries there
(Linux pre-allocates them at boot and never changes them; the levels below are shared), XNU's other slots are checked
empty in Linux at load, and the kernel-half slots XNU does not use are copied from Linux as `fxk` does.

## Boot path: what runs and what changes

Apple's EFI booter enters `pstart` (`osfmk/x86_64/start.s`) in 32-bit mode with a `boot_args` page; `pstart` builds
the boot page tables, enters long mode and calls `vstart(boot_args)` (`osfmk/i386/i386_init.c`). xnu.ko enters at
`vstart` directly, in 64-bit mode, in the foreign world.

| Step | Upstream | Hosted |
|---|---|---|
| `boot_args` | the booter's: EFI memory map, flattened device tree, command line, kernel and boot structures below 4 GiB (32-bit fields) | xnu.ko's: one memory-map entry for the carve-out, a small device tree (`/chosen`: random seed, boot-args; `/efi/platform`: TSC/FSB frequencies), the command line |
| `vstart_idt_init` | a temporary IDT | the hosted IDT (Linux's NMI/#DF/#MC gates, hardware vectors forwarded) |
| `pal_serial_init`, `kprintf` | COM1 by port I/O | an FKI log upcall: the first visible milestone |
| `PE_init_platform` | device tree, video from the booter | the same, from xnu.ko's tree |
| `Idle_PTs_init` | builds the physical map, loads CR3 | the same, with Linux's entries merged (above) |
| `cpu_desc_init`, `cpu_desc_load` | XNU's GDT, LDT, TSS, IDT | Linux's GDT and TSS kept; selectors are Linux's (`KERNEL64_CS` 0x10, `KERNEL_DS` 0x18, `USER64_CS` 0x33, `USER_DS` 0x2b) |
| `cpu_syscall_init` | LSTAR, STAR, FMASK, EFER.SCE | LSTAR through the world switch; STAR, FMASK, EFER stay Linux's |
| `i386_init` | ACPI, LAPIC, HPET, TSC calibration, `machine_startup` | no ACPI or APIC programming; TSC rate from Linux; an in-memory local APIC whose timer and IPIs go to the host |
| `i386_init_slave` | APs started by INIT/SIPI | each CPU a Linux kernel thread, entering at `i386_init_slave` |

Two Intel-specific constraints to handle in 4b:

- **Below 4 GiB.** XNU's `boot_args` holds 32-bit physical addresses, and `ID_MAP_VTOP` (17 uses) takes a static
  kernel address's physical address as its low 32 bits: the kernel image, boot args and device tree must sit below
  4 GiB physical, at physical = virtual − `0xffffff8000000000` (+ slide). Linux owns that memory, so the host reserves
  a low contiguous area at boot (`cma=512M@0-4G`, which fki's `reserve_mb` takes from) for the image and early
  structures; XNU's other memory comes from the carve-out through the physical map.
- **XNU's own page-table isolation** (its double map, a CR3 switch on every user entry) must stay off: Linux's NMI entry
  from user mode expects one CR3. Tiger Lake is not affected by Meltdown, so XNU turns it off by itself; the hosted
  build forces it.

## Sub-steps, each testable in the QEMU test (`x86/test`) before the Razer

| | Goal | Proof |
|---|---|---|
| 4a | XNU's kernel map below Linux's part of slot 511 (done) | the built kernel's `VM_MAX_KERNEL_ADDRESS` is `0xffffffeeffffefff` |
| 4b | `x86/xnu86`: loads `kernel.development` below 4 GiB with a slide, applies its 146,994 relocations, builds `boot_args` and XNU's first CR3 (Linux's half, XNU's static region merged into slot 511, the block identity-mapped, the world window), enters `vstart` through the `fxk` world switch (done) | XNU runs its first instructions in the foreign world and comes back |
| 4c | **First light** (done): patch 0004's hosted entry in `vstart` prints through the loader's host functions | `xnu: Darwin Kernel Version 25.5.0: ...` and the command line from the boot args in Linux's `dmesg` (QEMU, Linux 7.0, any slide) |
| 4d | `vstart` and `i386_init` through `pmap_bootstrap` and `kernel_bootstrap` on one CPU, `kprintf` itself through the host (done: patch 0005) | XNU's own boot log up to the scheduler starting: `kernel_bootstrap_thread` runs, IOKit and BSD start (`PE_init_iokit`, `early_boot`) |
| 4e | XNU's IDT with forwarding, its SYSCALL entry on the hosted GS convention, timers and idle through FKI (done) | XNU's first kernel threads run, Linux keeps running; then its first user process |
| 4f | more CPUs as kernel threads | XNU sees and schedules on several CPUs |

After 4f XNU reaches the point where it looks for its root disk: stage 5 (the platform kexts) and stage 7 (Apple's
kexts and the disk) take over.

## 4d: what it took (QEMU, Linux 7.0, one CPU)

XNU now runs `vstart`, `i386_init`, `pmap_bootstrap`, `vm_mem_bootstrap`, zalloc and kmem, `machine_init`, the
scheduler, `kernel_bootstrap_thread` (idle thread, thread calls, clock service, kdp, sysctl), `PE_init_iokit` and the
start of `bsd_init`. On the way:

| Where | What XNU did | Hosted |
|---|---|---|
| `i386_init` | counted CPUs in ACPI's MADT through the EFI system table | `max_cpus_from_firmware` is the host's `ncpus` (header version 3) |
| `kalloc_type_view_parse` | panicked: a bare kernel is no kernel collection (`KCFormatDynamic`) | xnu's own `__kalloc_type` section, as for a static kernel cache |
| panics | `int3` into XNU's debugger trap | `handle_debugger_trap` called directly; `halt_all_cpus` and `panic_spin_forever` give the panic log line by line to Linux and stop the run (`XNU's run ended: 57005`) |
| `efi_init` | reads the EFI system table | skipped: EFI's runtime services are Linux's |
| `lapic_init`, `lapic_configure` | takes over the local APIC (x2APIC switch, MMIO map) | an in-memory local APIC: registers kept, the timer (count or TSC deadline) and the ICR go to the host (`set_timer`, `send_ipi`, header version 4); the TSC-deadline `rtc_timer` always |
| `i386_smp_init` | copies the INIT/SIPI trampoline to physical 0x2000 | skipped: that page is Linux's (4f starts CPUs through the host) |
| `mtrr_init`, `pat_init` | rewrites the PAT (PA6 to write-combining) with caches off | skipped: the MTRRs and the PAT are Linux's; XNU's write-combining is uncached-minus |
| `init_fpu` | sets XCR0 to its own set (x87, SSE, AVX) and uses CR0.TS for its lazy FPU switch | the world switch keeps each world's XCR0 (`xsetbv` when they differ; XSTATE_BV masked to the foreign XCR0 before `xrstor`) and the foreign CR0.TS (cleared for Linux, set again on the way back) |
| `load_context`, `ml_cpu_set_ldt` | `lldt` of XNU's LDT selector; kernel/user tests on XNU's selectors | XNU is built with Linux's selectors (`seg.h`, also for the assembly: `RC_NONARCH_CFLAGS`); no LDT loads |
| `read_random` | calls the kernel PRNG that corecrypto.kext installs | the early DRBG until a PRNG is installed |

It stops at `vm_map_store_crypto_init` → `crypto_random_kmem_ctx_size`: `g_crypto_funcs`, which corecrypto.kext
registers, is NULL. That and the rest of the boot (IOKit's platform, APFS for the root disk) need kexts: stage 5.
The 26.5.2 KDK has every Intel kext as a standalone `MH_KEXT_BUNDLE` (x86_64 slice: `__TEXT`, `__DATA`, classic
relocations through `LC_DYSYMTAB`, no chained fixups), so the loader can link them against this kernel into an
`MH_FILESET` kernel collection, the format Intel XNU boots from (`KC_hdrs_vaddr`, `KCFormatFileset`).

XNU's timer is armed (8 times by this point) but not yet delivered: that is 4e, with XNU's own IDT. The loader also has
a watchdog: an NMI from a hard-irq timer on another CPU takes XNU out after `timeout=` seconds (default 20) and prints
where it was.

## 4e, 5 and the start of 6: XNU from a kernel collection, to its root disk (QEMU, one CPU)

XNU now boots from a boot kernel collection (`x86/kcgen`: this kernel and Apple's Intel kexts from the 26.5.2 KDK,
linked on Linux) through `kernel_bootstrap_thread`, IOKit, the MAC policies and all of `bsd_init`, and waits in
`setconf` for its root disk, the point stage 7 starts from.

| Step | What it took |
|---|---|
| a kernel collection | `x86/kcgen/kcgen.py`; xnu86 loads it (`kernel=...BootKC.kc`), slides its pointers and passes `KC_hdrs_vaddr`: XNU takes the fileset path (`[MH] Sliding new-style KC`) |
| XNU's own IDT (4e) | XNU's exception handlers (its IST1 ones on IST7, which Linux leaves unused; the world switch swaps TSS.IST7 with RSP0), the host's gates for NMI, #DF, #MC, #VE, #VC and every hardware interrupt (forwarded to Linux); XNU keeps the vectors it raises itself (0x7f, 0x80-0x82, 0xff). Page faults are XNU's: pageable kernel memory works |
| XNU's timer (4e) | XNU's in-memory local APIC gives its TSC deadline to the host; when it is due, the way back from a Linux interrupt on XNU's CPU with XNU in its kernel and interrupts on enters XNU's handler for 0xdd instead (the handler's address where the error code was, then `ret`); an hrtimer pinned to that CPU makes that interrupt come in time. XNU's software timer interrupt (`int $0xdd`) is a due deadline instead |
| the watchdog | an NMI from a hard-irq timer pinned to another CPU; Linux returns from a kernel-mode NMI through the "iret" copy of the frame just above `pt_regs`, which is what it changes |
| corecrypto | starts from the collection and passes all its FIPS self-tests (integrity HMAC included) |
| AppleImage4, AMFI, Sandbox | the trust cache wants both interfaces; Sandbox's start registers AMFI's (`amfi_register_mac_policy`); AMFI wants the device tree root's `model` (xnu86: `model=`, default MacPro7,1) |
| kalloc_type | kexts' views carry Apple's type signatures, this kernel's do not: one heap policy for both (macOS-DroidVM's, now also for `XNULINUX_X86`), and the zone budget code guarded against the divisions by zero and the walk past its array that the mix leads to |
| XnuPlatform (6) | `x86/kexts`: the platform expert for `xnulinux,x86_64`. It sets the CPU count (`ml_set_max_cpus`: the commpage waits for it), is the clock (`IORTC`, the loader's time of day in `/chosen`), publishes `IONVRAM` |
| pthread | `bsd_init` wants pthread.kext |

Left for later: vectors 0x7f/0x81/0x82, which Linux could give
to a device on XNU's CPU; more CPUs (4f).

## 7, first part: a disk on Linux, mounted as XNU's root (QEMU, one CPU)

XNU now mounts its root file system from a disk image Linux holds (xnu86 `disk=`, any file or block device), and runs
`bsd_init` to `load_init_program`: on an empty HFS+ volume that ends in XNU's own panic, `Process 1 exec of
/sbin/launchd failed, errno 2`, which is where user mode starts.

| Step | What it took |
|---|---|
| the disk (host header version 6) | xnu86 opens the file and gives XNU its size, a 1 MiB buffer both worlds see, and `disk_io` (read, write, flush). `disk_io` is an upcall: Linux runs `kernel_read`/`kernel_write`/`vfs_fsync` with interrupts and preemption on (fki's `fki_linux_runs_ext`, now exported), so the I/O can sleep |
| XnuDisk | the arm64 port's kext (`kexts/XnuDisk`), built for x86_64 by `x86/kexts/build.py` against IOStorageFamily: it publishes the disk after `IOBSD`, IOKit's GPT scheme finds the partitions, `rd=disk0s1` names the root |
| `linux64_disk_*` (patch 0007) | XNU's side of the arm64 interface, through the host's buffer, one request at a time (since header version 13, patch 0031, up to 8, each with its own 1 MiB buffer) |
| a task's page tables (patch 0007) | `pmap_create` copies XNU's kernel half (slots 256..511, Linux's too) into every new task's top level: the first interrupt under a task's CR3 must reach Linux |
| AMFI (patch 0007) | macOS 26's AMFI registers interface version 4: the trust cache interface has no `queryWithLength`, so `amfi_t` keeps 26's layout |
| HFS | HFS.kext from the KDK mounts the test volume (a GPT disk with one HFS+ partition) |

## User mode: XNU's first process (QEMU, one CPU)

XNU now runs process 1 from its root volume: `x86/test/hello-init`, a static x86_64 Mach-O built on Linux (no dyld, no
libSystem) that `disk.sh` puts on a fresh HFS+ test disk as `/sbin/launchd`. It opens `/dev/console`, prints, spends
five stretches of user time in a busy loop, and exits; XNU then panics `initproc failed to start ... exit status 0`
(it never set `kern.initproc_spawned`, as launchd's `main` does), the end of the test. On the way the timer comes into
user mode about 270 times and Linux takes about 2,400 of its interrupts there.

| Step | What it took |
|---|---|
| the GS convention (patch 0008, host header 7) | while XNU's user code runs, `KERNEL_GS_BASE` holds Linux's per-CPU base, not XNU's `cpu_data`: Linux's NMI and #MC entries and the host's interrupt gates swapgs to it from user mode. XNU's entries from user mode (`idt64.s`: SYSCALL, the common dispatch, #DB, #PF's cache-line path, the system call gates) set XNU's GS base after their swapgs, and its exits to user mode put Linux's in the GS base before theirs. Both go through the world switch's window, at the same address in every CR3 of XNU's, with `movabs` and a scratch word there: no register is free at SYSCALL, and the flags have to stay |
| XNU's SYSCALL entry | `host.set_syscall`: the host swaps `IA32_LSTAR` with each world, so XNU gives its entry (`hi64_syscall`, double-mapped) to the host instead of writing the MSR. STAR and FMASK stay Linux's: the same selectors, and FMASK clears what XNU's does and more |
| user page tables (patch 0008) | XNU's user CR3 (the double map's user half) gets the kernel half too, as the task's kernel CR3 already has: an interrupt or Linux's NMI from user mode runs Linux's code before XNU switches CR3 |
| the timer in user mode | `fxk_after_irq` delivers XNU's timer on the way back to user mode too; the world switch first sets the user-mode GS state (the user's base live, Linux's in `KERNEL_GS_BASE`), so XNU's handler sees an ordinary entry from user mode |
| SIP (xnu86 `csr=`) | the boot args now carry a `csr-active-config`, as a booter passes it; the default 0x67 is SIP off (as `csrutil disable`). With SIP on, AMFI refuses the unsigned process 1 (`namespace 9 code 0x8`, the exec's security policy) |
| the console (patch 0008) | the console's serial line went to XNU's UART driver, which hosted XNU never sets up: what XNU's `printf` and user programs write to `/dev/console` now goes to the host with `kprintf`'s output |

A kernel built with `XNULINUX_X86` runs user code only hosted: its user-mode entries read the window.

## APFS: the same process 1 from an APFS volume (QEMU, one CPU)

Linux has no APFS writer of its own, so the test disk is made on a Mac (`x86/test/hello-init/apfs-mac.sh`: a 64 MiB GPT
disk image with one APFS volume, hello-init as `/sbin/launchd`, converted to a raw image). With apfs.kext from the
26.5.2 KDK in the kernel collection (its dependencies come along: AppleEFINVRAM, AppleEffaceableStorage), IOKit's GPT
scheme finds the APFS partition (disk0s1), APFS's container scheme makes the container (disk1) and its volume
(disk1s1), and `rd=disk1s1` mounts it as root: hello-init runs as on HFS+.

| Step | What it took |
|---|---|
| memory (xnu86 `mb=`, now 512 by default) | APFS sizes its buffers to the machine: with 64 MiB (the kernel collection takes 30) its container scheme waited in `vm_page_wait` for good, inside `IOMalloc`, and the root disk never came |
| a thread dump (patch 0009) | boot-arg `xnulinux_threads=N`: every thread's state, wait event and kernel backtrace N seconds into the boot, which is how the wait above showed (the addresses are slid: xnu86 prints the slide) |
| the root hash | apfs.kext looks for the sealed system volume's root hash in the boot args (`authenticate_efi_forwarded_roothash`: none, error 22) and goes on: the test volume is not sealed |

### The kexts a macOS userland wants, and NVRAM

The boot kernel collection now also takes the KDK kexts a real macOS 26 userland expects in the kernel, and the boot
still reaches hello-init on the APFS volume (in 8 s): AppleFSCompressionTypeZlib and AppleFSCompressionTypeDataless
(system binaries are compressed), Quarantine, AppleSystemPolicy, EndpointSecurity, IOSurface, IOHIDFamily,
AppleKeyStore, AppleCredentialManager, ALF and lifs, with corecrypto, AppleImage4, AppleMobileFileIntegrity,
CoreTrust, CoreAnalyticsFamily, Sandbox, pthread, HFS, IOStorageFamily, apfs, XnuPlatform and XnuDisk.

| Step | What it took |
|---|---|
| NVRAM | AppleSystemPolicy waits for an `IODTNVRAM` before it starts, and the boot waits 30 s for it (`IOFindBSDRoot`). IODTNVRAM lives on the device tree's `/options` and reads its store from `/chosen`: xnu86 now gives `/chosen` the bank properties and an empty CHRP image (the Apple header with its Adler-32, a "system" and a "common" partition; a blank image fails its checks and IODTNVRAM faults), and XnuPlatform adds `/options` once AppleImage4 has started (with `/options` there at its start, AppleImage4's Intel expert reads a property it has no name for). Variables live in memory only |
| room for the device tree | xnu86 now lays out the boot args, the memory map and 20 pages of device tree (NVRAM's image is 64 KiB of it) |

## On the Razer (Linux 7.3, Fedora)

The same run on the real machine (a Razer Blade 15 with Fedora; fki and xnu86 built against Fedora's 7.3 kernel with no
changes): from `insmod` to hello-init's exit in 0.3 s, 43 kexts included, with the same log as in QEMU and nothing
from Linux. One difference: XNU's timer came once in the whole run, never in user mode. Linux's tick did not come on
XNU's CPU (11 interrupts from XNU's kernel, 2 from its user mode), and xnu86 only moved the hrtimer for XNU's deadline
on the way back from an interrupt, so XNU's timer waited for some other one. QEMU shows the same with `nohz_full=1`
(8 deliveries in user mode instead of about 270). Now XNU's `set_timer` arms the hrtimer itself (an upcall) when its
deadline is earlier than the hrtimer's, and the way back from an interrupt arms it again when it is not pending: with
`nohz_full=1`, 238 deliveries in user mode.

## macOS 26's own launchd (the Razer, an existing macOS VM's disk)

An existing macOS VM's macOS 26 disk (qcow2, through `qemu-nbd --snapshot`: read-only underneath) boots as far as Apple's
launchd: XNU finds the six APFS volumes, mounts the sealed system volume read-only as root (with a shadow root for the
volume group's firmlinks), and execs `/sbin/launchd`, all in 0.15 s. launchd's libignition then gives up and launchd
reboots (`reboot: pid 1 launchd`; xnu86 hands the reboot back to Linux). Its failure keys go to NVRAM through
AppleImage4, which fails (error 78), so the log does not say why; what an Intel Mac's booter gives and xnu86 did not is
the boot UUID in `/chosen`, which names the volume group's folder in Preboot (`kern.bootobjectspath`), where
libignition finds the boot objects and the OS cryptex. xnu86 now takes `boot_uuid=` and `preboot_uuid=`, and `root=`
(`/chosen` root-matching by BSD name), because with a boot UUID IOFindBSDRoot roots by it and waits for APFS's
`boot-uuid-media`.

Two things the next Razer run hit, fixed in patch 0010:

| Problem | What it took |
|---|---|
| `xnu86: Linux uses top-level slot 493, which XNU needs` | XNU's double map (its entry trampolines) lives in top-level slot 493, inside the range where Linux randomizes its direct map, vmalloc and vmemmap at each boot; one boot of the Razer's put Linux there. Hosted XNU now puts the double map in the first free slot of Linux's guard hole, 257..271 (256 is the world switch's window; Linux keeps the hole for a hypervisor). XNU boot-arg `xnulinux_dblmap=N` picks another free slot |
| a page fault in `commpage_update_mach_approximate_time`, one boot in three | an XNU race the working timer exposed: `commpage_allocate`'s `vm_protect` leaves the kernel's alias of each commpage read-only until a write faults it back, and the timer interrupt writes the 32-bit commpage as soon as `commPagePtr32` is set, often while `commpage_populate`'s first write is still in `vm_fault`. Hosted, `commpage_allocate` writes each page once before returning. Found with a page-table walk at the panic (the alias's entry present, read-only and clean) and a trace of the pmap's write-protects |

With the boot UUID in `/chosen` launchd's libignition still gives up at once, and the reason is in the failure keys it
asks AppleImage4 to write to NVRAM (`ignition-failure-stage`, `-code`, `-reason`), which failed with error 78: with no
`/options` at its start, AppleImage4 took an expert with no NVRAM. Patch 0011 lets the device tree have `/options`
from the start again (xnu86 `options=` now defaults to on): `IORegistryEntry::getProperty(const char *)` finds nothing
for a NULL name instead of faulting, which is what AppleImage4's Intel expert asked for in its dump. And hosted,
`IODTNVRAM` logs every variable set (`xnulinux: nvram GUID:name = value`), since the store goes nowhere.

With `/options` from the start the failure keys still fail with 78, and AppleImage4's code says why: the ignition
failure trap writes them through its specialist expert, and on this machine that is `darwin_cpl0`, whose read, write
and sync of storage are stubs that return `ENOSYS` (78). The NVRAM route (`darwin_write_nvram`, which goes to
`IODTNVRAM::setProperties`) belongs to another expert. So these keys reach no NVRAM here, hosted or not, and libignition
does not need them to. Patch 0012 gets the reason another way:

| XNU boot-arg | What it prints |
|---|---|
| (always, hosted) | the blob launchd hands AppleImage4 through `security.mac.img4.ignition_failure_blob` (the boot, stage, code, volume and reason the keys would carry), as hex and text, at `sysctl_handle_opaque` |
| `xnulinux_trace=N` | launchd's (pid 1's) first N system calls and Mach traps, then up to 1000 more that fail: number, name, first four arguments, error and result, the path or name a call carries (open, stat, mount, graftdmg, sysctlbyname, `__mac_syscall`'s policy, ...) and `sysctl`'s numeric name |

The next Razer run gave the reason. libignition's first stage asks AppleImage4 for its ignition blob, then sysctl
for `hw.osenvironment` (no such thing outside Recovery: `EINVAL`, which it accepts), a `kern` value and `hw.target`, and
`hw.target` failed with `EINVAL`. The failure blob says the same: code 22, "failed to query hardware target: 22", for
the volume group FF6E70F3-... XnuPlatform was an `IOPlatformExpert`, whose `getTargetName` says no. It now answers
as an Intel Mac's platform expert does:

| sysctl | XnuPlatform | An Intel Mac |
|---|---|---|
| `hw.target` | the device tree root's `bridge-model`, else empty | the T2's model (e.g. J160), empty without a T2 |
| `hw.model`, `hw.product` | the device tree root's `model` (xnu86 `model=`, MacPro7,1) | the Mac's model |
| `hw.machine` | x86_64 | x86_64 |

hello-init prints the four (`hello-init: hw.target = `), and the trace now names what a sysctl name lookup asks for.

With `hw.target` answered (libignition calls it `x86legacyap`), libignition prints its whole configuration and gets
to its second stage, and the boot-args send it the wrong way: it reads `rd=disk1s4` from `kern.bootargs`, chooses
the boot spec "disk image" (three stages: hello, dylib_cache, ...), and looks for the dyld shared cache on the
system volume (`System/Library/dyld/`, ENOENT). Since macOS 13 the cache is in the OS cryptex (Preboot's
`<UUID>/cryptex1/current/os.dmg`, mounted at `/System/Volumes/Preboot/Cryptexes/OS`), and on a Mac `rd=` means a
disk-image root. dyld then finds no cache and launchd stops at `Library not loaded: /usr/lib/libSystem.B.dylib`.
The root comes from `/chosen`'s root-matching alone (xnu86 `root=`), so the Razer boots without `rd=`. That was
not the cause: without it libignition prints `rd: n/a` and still chooses "disk image" and the system volume. What
chooses it is in libignition, which dyld links in (`ignite()` in dyld's `DyldProcessConfig.cpp`, Apple's open
dyld source; libignition itself is not published): the next step reads it in the VM disk's `/usr/lib/dyld`.

The VM disk's Preboot volume (read with Fedora's apfs-fuse, through `qemu-nbd --snapshot`) has what an Intel Mac's
libignition grafts: `<volume group UUID>/cryptex1/current/os.dmg` (2.5 GB, the OS cryptex with the shared cache)
and `os.clone.dmg`, `app.dmg`, their root hashes and trust caches, and empty mount points `Cryptexes/OS`, `App`,
`Incoming`. Its manifests are per board, with an `x86legacyap` one for each object (the Intel Mac without a T2,
the hardware target libignition reported): `usr/standalone/OS.dmg.root_hash.x86legacyap.im4m`,
`.mtree.x86legacyap.im4m`, `System/Library/KernelCollections/BootKernelExtensions.kc.x86legacyap.im4m`, ...

The VM disk's `/usr/lib/dyld` (macOS 26.7.3, 25G342; its libignition keeps its symbols) says how the boot spec is
chosen (`_boot_select_spec`): after the ramdisk, NeRD and restore cases, a root whose "root device info" has bit 0
set gets `__boot_spec_remote_dmg` ("disk image": hello, dylib cache, goodbye), and otherwise `__boot_spec_local`
(eight stages: hello, the Preboot volume, its group directory, the OS cryptex, ..., dylib cache, goodbye). The root
device info is APFS's device-info fsctl on `/` (0x40084a6a, `handle_get_dev_info`), which is `nx_is_virtual`: the
container's media says "Virtual Interface" in its Protocol Characteristics. XnuDisk said exactly that. It now says
"PCI-Express" (internal), as a Mac's SSD does.

That moved the next stop into the kernel. On a disk that is not virtual APFS roots a sealed system volume from its
sealed snapshot, as on a Mac, and finds it by `/chosen` root-snapshot-name, which the booter sets
(`fs_lookup_root_snapshot_name`), or else by the root hash the booter forwards (`gARV_payload_bytes`, the snapshot
being `com.apple.os.update-<root hash>`). With neither, and without CSR_ALLOW_APPLE_INTERNAL, it panics: "The global
payload bytes pointer is NULL". (On the virtual disk it had skipped this and mounted the live volume.) xnu86 takes
`root_snapshot=` for it; the VM disk's snapshot is `com.apple.os.update-C504F817...9A00C` (xid 308).

With it APFS roots from snapshot 308 and then authenticates its root hash. For a sealed "Root Volume"
(`is_root_hash_authentication_required`) that is required even with SIP's CSR_ALLOW_UNAUTHENTICATED_ROOT; only a
volume rooted to another xid ("Root Volume (other)", `apfs_root_to_xid` set) skips it. It checks the root hash and
Image4 manifest the booter passed in boot_args (`arvRootHashStart`/`Size`, `arvManifestStart`/`Size`, read by
`IOGetARVRootHashData`/`IOGetARVManifestData`) with AppleImage4, and with none it panics: "could not authenticate
personalized root hash! (0) (0, 0)". A Mac's boot.efi reads them from Preboot, `<volume group>/usr/standalone/
OS.dmg.root_hash` and `OS.dmg.root_hash.<board>.im4m` (`x86legacyap` for a Mac without a T2). xnu86 takes the two
files (`arv_root_hash=`, `arv_manifest=`) into two more boot pages each and sets those boot_args fields; QEMU shows
APFS reading them (`populate_value_from_memory_descriptor ... copied into arv blob`) and AppleImage4 judging them.

AppleImage4 then failed the trust evaluation: "property failed to impose on environment: BORD: 2". It evaluates a
manifest in an environment, the chip's identity, against which it imposes the manifest's properties (BORD, CHIP,
ECID, SDOM, CEPO, ...). An Intel Mac's expert (`darwin_cpl0`) reads that identity from NVRAM, from `/options` in the
device tree (IODTNVRAM), under Apple's secure boot GUID: `94B73556-2197-4702-82A8-3E1337DAFBFB:ApBoardID`, `ApChipID`,
`ApECID`, `ApSecurityDomain`, `CertificateEpoch`, `ApProductionStatus`, `ApSecurityMode`, `EffectiveProductionStatus`,
`EffectiveSecurityMode`, `InternalUseOnlyUnit` (error 2: no such variable). On a Mac the booter sets them (boot.efi;
OpenCore's `SecureBootModel`, which for `x86legacy`, a Mac without a T2 or a VM, sets board 0xF0, chip 0x8012). Here
xnu86 does: with `arv_manifest=` it reads the manifest's own properties (MANB's MANP: the installer had it
personalized for the machine it installed on, so its BORD, CHIP and ECID are that machine's), fills in x86legacy's
values for what it does not say, logs them ("the root hash manifest's chip: BORD=..."), and hands them over in
`/chosen/xnulinux-nvram` (with a `guid` property: a device tree property's name has 31 characters at most). XnuPlatform
sets them in IODTNVRAM as `<guid>:<name>` right after publishing it, before any volume is mounted. They live in memory
only: the CHRP image the loader gives IODTNVRAM keeps Apple's own NVRAM GUID only. QEMU, with a made-up manifest, shows
the thirteen variables set (`xnulinux: nvram 94B73556-...:ApBoardID = 4 bytes f0000000`).

On the Razer that was it: AppleImage4 validated the manifest, APFS the snapshot's root hash ("successfully validated
on-disk root hash"), and launchd ran libignition's local boot spec to the end: it mounted Preboot, grafted the OS, App
and pre-reboot OS cryptexes (each `graftdmg` with its own Image4 manifest, `apticket.x86legacyap.im4m`, validated),
found the shared cache in `Cryptexes/OS/System/Library/dyld`, and said "ignition sequence complete". dyld then mapped
the shared cache (`shared_region_map_and_slide_2_np`) and launchd's libSystem initialised: the first macOS user code
that is not ours.

It died two seconds later of SIGSEGV ("initproc failed to start -- exit reason namespace 2 subcode 0xb"), in the
shared cache. libsystem reads the CPU number with `sidt` (`_os_cpu_number`, libsyscall's `os/tsd.h`): XNU keeps it in
its IDT's limit (`0x1000 + cpu_number`, `cpu_desc_load`), and libmalloc, among others, picks its per-CPU magazine with
it. Hosted, that went wrong twice. Linux turns on UMIP (CR4.UMIP, User-Mode Instruction Prevention) where the CPU has
it, as Tiger Lake does, and with it `sidt` in user mode is a #GP, which XNU makes a SIGSEGV. And the hosted IDT's limit
was its size (0xfff), which would have read as CPU 4095. The world switch now clears CR4.UMIP while the foreign world
runs and sets it again for Linux (`FXK_FL_UMIP`, set by xnu86 when Linux has UMIP on), and the hosted IDT's limit is
`0x1000 + cpu_number`, as XNU's own. hello-init now does what libsystem does and prints the result: QEMU's guest
Linux has UMIP on too, and the test died of the same SIGSEGV before the fix and prints "cpu number (sidt) = 0x000"
after it.

With that, launchd started: "hello, launchd", "Darwin Bootstrapper Version 7.0.0", "entering ondemand mode", and its
boot tasks one by one. exclaves-boot passed; fsck ran `fsck_apfs` on the system volume ("QUICKCHECK ONLY; FILESYSTEM
CLEAN"), launchd's first child process to run and exit cleanly. The next task, mount-phase-1, ran `/sbin/mount`, which
died of SIGSEGV with RIP and RBP 0 and its stack pointer only a page below the top of its stack: a jump to address 0
early in the process. launchd runs its boot tasks with panic-on-crash, so XNU panicked: "mount[4] exited -- exit
reason namespace 2 subcode 0xb".

The registers alone do not say who jumped. Three aids for that: with `xnulinux_trace`, XNU prints every user crash
with its faulting address and the top of its stack (after a call to 0, the first word is the caller's return
address; patch 0013); `xnulinux_trace_name=mount` traces mount's system calls as launchd's are; and
`x86/tools/dsc_sym.py` names the shared cache function an address is in. With `-disable_aslr` (DEVELOPMENT kernels)
the addresses are the cache's own.

The next run went further, and moved the crash: mount worked, launchd ran mount-phase-2, enable-swap, fips and a dozen
more boot tasks, and then applekeystored (keystore-init) jumped to 0 the same way, RIP and RBP 0. A crash that moves
from one program to another between runs is ours, not theirs. It was the world switch: on an interrupt in the foreign
world's user mode it handed the CPU to Linux and back without noting the foreign CR3, and restored the one it had
noted the last time the foreign kernel itself was interrupted (or called the host). XNU switches tasks in its kernel
and returns to user mode itself, so after a switch the next interrupt in user mode put the new process back in the
previous one's address space. With one process (hello-init) that never shows. `fxk_fwd_common` now notes the CR3 on
interrupts from user mode too. hello-init's new last test forks and has both processes spin checking that their own
memory holds their own pid while XNU switches between them: in QEMU one saw the other's within half a second before
the fix, and neither did in 6.6 s of switching (about 9,400 interrupts in user mode) after it.

The same run also stalled for its last 100 s: XNU was writing applekeystored's core dump, its whole 35 GB address
space, to the data volume launchd had just mounted. Hosted XNU now writes no core dumps unless `xnulinux_coredump=1`
(patch 0014); the user-fault report says where a process crashed. And the data-protection boot task failed with
"posix_spawn(): 86: Bad CPU type in executable", which did not stop the boot; that is for later.

With that fix the boot went through the same tasks without a stray crash, to keystore-init, where applekeystored
stopped itself (SIGABRT): "sandbox initialization failed: Invalid argument". Its sandbox library hands the Sandbox kext a
compiled profile, and the kext refused it. The kexts in the collection were the 26.5.2 KDK's (25F84) while the macOS on
the disk is 26.7.3 (25G342), and user space and kexts that share private formats (Sandbox profiles, APFS ioctls, AMFI,
AppleKeyStore) are built together: the disk's APFS says it was last written by `apfs_kext (2811.160.7.702.4)`, the
collection's was 2811.121.1. The disk's own kexts do not help: since macOS 11 the bundles in
`/System/Library/Extensions` hold only their Info.plists and signatures, their code is in the prebuilt kernel
collections. Dortania's KdkSupportPkg has a KDK for every build, 25G342's included; `kdk-kexts.py OUTDIR KDK.dmg` now
takes a given one. Its kexts' Info.plists are the disk's, byte for byte, and all 43 link against this kernel (xnu
12377.121.6) with nothing unresolved. QEMU: APFS 2811.160.7.702.4 loads and mounts the test volume, and hello-init's
tests pass as before.

With the 26.7.3 kexts the sandbox took applekeystored's profile, keystore-init passed, and launchd ran every boot task
left (cache-start, dirs_cleaner, xpcroleaccountd, init_featureflags, EndpointSecurity, rc.server, tzinit, dirhelper,
rootless-init, systemstats, prng_seedctl, ...) and said "Early boot complete. Continuing system boot.". Then it started
macOS's daemons from their launchd plists: distnoted, coreservicesd, UserEventAgent, keybagd, powerexperienced,
ReportCrash, automount, kextload and more, past pid 180. Two tasks fail without stopping the boot, as they would on an
Intel Mac: data-protection and init-exclavekit run programs built for Apple silicon only ("Bad CPU type").

Three things in that run, in order of what stops the boot:

- watchdogd crashes on purpose (trap 6, `ud2`, at 0x10000ce92 of its own binary) right after it starts. launchd starts
  it again twice, then with panic-on-crash, and the third crash panics XNU ("watchdogd[187] exited -- exit reason
  namespace 2 subcode 0x4"). Its binary will say what it misses.
- "disallowing unsupported code signature page shift: 14", three times: macOS 26 signs some of its programs with 16 KiB
  code-signing pages, which a 4 KiB-page kernel rejects (`cs_validate_codedirectory`), so their signatures, and with
  them their entitlements, do not count. macOS-DroidVM's tree has the cure, a per-blob cache of 4 KiB hashes derived
  from the signed 16 KiB ones (`XNU_NATIVE_CS_HASH_CACHE`, off unless defined); x86/xnu-build/build.sh now defines it.
  `x86/test/hello-init/sign16k.py` signs hello-init that way (ad hoc, SHA-256, page size 14): in QEMU the old kernel
  says "disallowing unsupported code signature page shift: 14", the new one takes the signature, and AMFI then judges
  it as it does the same program signed with 4 KiB pages (ad hoc, in no trust cache).
- "Waiting for DSMOS...": a program protected by "Don't Steal Mac OS X" (Apple's encrypted binaries: the Finder, the
  Dock and some daemons) waits for the kext that decrypts it, which reads its key from the SMC. Neither is here yet.

With the hash cache the next run had no "page shift" messages. watchdogd's binary said the rest: its trap is
`connect_to_kext() unexpectedly failed - unable to lookup watchdog KEXT service`. It looks for the IOWatchdog service
(launchd also starts it on that service's IOKit match); with none, it checks `kern.hv_vmm_present` and, under a VMM,
logs "detected virtual machine environment and no watchdog KEXT found, exiting..." and exits, and on real hardware
crashes on purpose. On an Intel Mac AppleSMC creates the service (watchdog.kext's IOWatchdogx86; AppleSMC links
against it): there is no SMC here, so no AppleSMC and no IOWatchdog, and the Razer is real hardware, so
`kern.hv_vmm_present` was 0. The tree already answers that sysctl per process name on one of macOS-DroidVM's boards
(`vmm-hidden=`); patch 0015 adds the other way round when hosted: the processes `vmm-shown=NAME[,NAME...]` names,
watchdogd by default, read 1. hello-init prints the sysctl: in QEMU with the hypervisor bit hidden (`-cpu ...,-hypervisor`)
it reads 0, with `vmm-shown=launchd` 1, and with the bit shown 1. A real IOWatchdog (with its own panics when
watchdogd stops checking in) can come with an SMC.

### 120 s in: idle, waiting on a UUID and on DSMOS

The next run had no crash and no panic: XNU ran until the loader's `timeout=120` took it out, idle (in
`machine_idle`). The thread dump (`xnulinux_threads=100`) said what everyone waited for:

- seven processes in `gethostuuid` → `IOBSDGetPlatformUUID` → `waitForService(IOPlatformUUID)`. An Intel platform
  expert derives `IOPlatformUUID` from `/efi/platform`'s `system-id` (the SMBIOS system UUID a Mac's firmware, or
  OpenCore's PlatformInfo, passes: SHA-1 of a namespace and it, as a version 5 UUID) and publishes it as a resource;
  with no `system-id` it never does, and `gethostuuid()` with no timeout waits forever. kernelmanagerd was most likely
  among them: IOKit kept the registry busy for it ("busy timeout[0], (60s): registry root held busy, kernelmanagerd has
  not checked in", "KextLog: kernelmanagerd is not active"), and WindowServer and another waited in `waitQuiet` behind
  that. xnu86 now gives `/efi/platform` a `system-id`: `system_id=` (8-4-4-4-12), by default the computer's DMI
  product UUID, else a random one per run. hello-init now calls `gethostuuid` (2 s to wait) and prints the UUID's
  first bytes: in QEMU with `system_id=12345678-9abc-def0-1234-56789abcdef0` it reads b688ef7d-..., the SHA-1
  derivation of that system-id, where it failed before.
- two processes faulting on a protected page again and again. A program whose `__TEXT` has `SG_PROTECTED_VERSION_1` is
  mapped through the apple_protect pager with `dsmos_page_transform` (crypt_ops 0x2e69cf40); with no hook it says
  "Waiting for DSMOS..." once and fails the page, and the pager has the thread sleep 10 ms and fault again, forever
  (`apple_protect_pager_data_request` in their backtraces). On a Mac, Apple's "Dont Steal Mac OS X" kext gives the
  hook, with the key it reads from the SMC (OSK0 and OSK1, 64 bytes; a VM's `isa-applesmc` takes it as `osk=`). Its
  kext needs AppleSMC, and AppleSMC talks to the SMC's I/O ports, which on the Razer are the real machine's: not here.
  **This repository does not include a replacement for that kext, nor any key** (see "Unlocking Apple's protected
  programs" below): without one, those programs wait for ever and macOS does not reach its desktop.

The thread dump also names each thread's process now (patch 0016: `pid N name`), so a stuck thread says whose it is.

### 180 s in: about 120 processes, loginwindow and WindowServer among them, all short of memory and disk

With a page transform and the owner's key added locally (not part of this repository), two protected programs on the
volume, SystemUIServer and loginwindow, ran: XNU said "DSMOS has arrived", and there was no "Waiting for DSMOS..." again. With a system-id nothing waited in `gethostuuid`:
kernelmanagerd started ("kernelmanagerd is active"; its Pageable KC, `SystemKernelExtensions.kc.development`, is not on
the disk, which has only the release one), the registry stopped being held busy, and loginwindow and WindowServer
started. At the dump (150 s) about 120 processes were up and launchd's idle daemons were exiting on their own. The
dump also showed why everything went slowly: dozens of threads, WindowServer's, mds's and mds_stores' (Spotlight
indexing the volume) among them, in `throttle_lowpri_io` under `vm_fault`, paging their code back in. Three causes,
each with a change:

- 512 MiB for all of macOS: pages are evicted and read again. The block below 4 GiB holds the kernel and its boot
  structures (32-bit physical addresses); the rest of XNU's memory need not. xnu86's `extra_mb=` takes more from
  anywhere in RAM, in pieces of up to 1 GiB (fki's `fki_contig_alloc_any`, no zone limit), each an
  EfiConventionalMemory range of XNU's memory map, sorted by address, and adds them to the memory size. The physmap
  covered only the memory's size plus 4 GiB; patch 0017 has it reach the memory map's top when hosted. hello-init now
  prints `hw.memsize` and, from 1 GiB, maps half of it and writes and reads back every page: in QEMU (5 GiB) with
  `extra_mb=1536` XNU had 2048 MiB in three ranges, one at 4.5 GiB, and 1024 MiB read back page by page.
- the disk called itself rotational: XnuDisk set no "Medium Type", so `DKIOCISSOLIDSTATE` said no and XNU throttled
  low-priority I/O with a hard disk's periods (40/85/200 ms against 5/15/25). It now says "Solid State", as the
  SSD under the Linux file is; spec_open logs "isssd is (1)".
- every disk request stops XNU: XnuDisk's I/O is a synchronous call into Linux, with XNU's one CPU waiting. xnu86 now
  counts them: the run's summary says how many reads, writes and flushes, how much and how long XNU was stopped for
  them, so the next run says how much of its time the disk took. More CPUs (4f) and asynchronous disk requests are the
  answer if it is most.

### 180 s with 8 GiB: idle, and a screen for WindowServer

With `extra_mb=7680` XNU had 8 GiB in nine ranges, no thread waited in `throttle_lowpri_io` any more, and XNU's disk
took 14 of the 180 s (37938 reads, 565 MiB, 11.1 s; 220 flushes, 3.1 s). About 130 processes ran, loginwindow and
WindowServer among them, and at the end XNU was idle, in `machine_idle`: WindowServer had nothing to draw on.

A screen (4g): a Mac's firmware leaves XNU its GOP framebuffer in boot_args' `Video`, and a graphics driver takes it
over. xnu86's `fb=WIDTHxHEIGHT` takes memory for one (anywhere in RAM, not in XNU's memory map: to XNU it is a device's)
and puts it in `Video` (graphics mode, 32 bits, x8r8g8b8); XNU's console draws on it (the boot progress bar). Linux
reads it through `/dev/xnu86-fb` (flushing the cache lines first: XNU writes through an uncached or write-combining
mapping), and `x86/tools/fbshot.py` turns it into PNG files, once or every few seconds for a run. For IOKit,
XnuPlatform publishes an IOPlatformDevice `xnulinux-display` with "AAPL,boot-display" and the framebuffer as its
device memory, and a personality of its own gives it IOGraphicsFamily's IOBootFramebuffer (Apple's class, in the open
IOGraphics source: one mode, the boot display's, no acceleration). IOGraphicsFamily goes in the collection; its library
IOPCIFamily comes with it and starts nothing, as no PCI bridge is published. In QEMU (`fb=1024x768`, the QEMU monitor's
`pmemsave` for a screenshot): "IOBootFramebuffer started on the screen", and with `xnulinux_fbtest=1` XnuPlatform's
test pattern reaches Linux with its colours right, the kernel's progress bar drawn over it.

On the Razer (`fb=2560x1440`) IOBootFramebuffer started too, and the screen stayed black for the whole run: one
screenshot. IOGraphics creates a framebuffer's display (IODisplayConnect, then AppleDisplay) when WindowServer opens it
(`newUserClient`, kIOFBServerConnectType, then `open()`), and no IODisplay appeared: WindowServer never opened it. Its
three threads, and loginwindow's four, waited in `mach_msg` receive: for some other process, in user space. The kernel
backtraces cannot say which, so the thread dump now has user backtraces too (patch 0018: a user thread's saved rip,
then the return addresses along its frame pointers, read from its task's map: `ubt` lines), and
`x86/tools/ubt_sym.py LOG CACHE NAME...` gives those of the named processes their dylibs and functions from the dyld
shared cache (unslid with -disable_aslr).

With the dyld shared cache copied out (Fedora's apfs-fuse, from 2020, cannot read the cache's LZBITMAP-compressed
files; a newer upstream build can), `ubt_sym.py` said what they wait for. loginwindow waits for WindowServer, in
SkyLight's `SLSessionOwnerCreateNewSessionWithAuditSessionID`. WindowServer's main thread is in `WSInitialize` →
CoreDisplay's `CGXDisplayDriverInitialize` → `CGXMappedDisplayStart` → `GPUWranglerOpenWithTimeout`, sleeping and
retrying: it waits for the AppleGPUWrangler service (AppleGraphicsControl.kext's plug-in, matched on IOResources,
software only: it keeps track of GPUs) before it opens any display. The collection now has it and its library
AppleGraphicsDeviceControl (no personalities of its own); in QEMU "AppleGPUWrangler is up" before the framebuffer.

### The login screen

With AppleGPUWrangler, WindowServer went on: its main thread was in SkyLight's `server_loop`, CoreDisplay's mach
servers and the Core Animation render server were up, and loginwindow ran its event loop (AppKit `_DPSNextEvent`)
with `_normal_auth_at_loginwindow` asking authd for rights. The screenshots (`fb=2560x1440`, every 10 s) show it: black,
then the pointer, then macOS 26's login screen, drawn in software on IOBootFramebuffer: the account's wallpaper, the
date and a clock that ticks from one screenshot to the next, the account's picture and name, the password field with
its cursor blinking, and the input-menu and power icons at the top right. The next steps are to show the framebuffer
on the laptop's own panel and to give macOS a keyboard and a pointer.

### On the panel, with a keyboard and a pointer

`x86/tools/xnu86-screen.c` (run as root while XNU runs, built with the kernel's headers alone) moves to a free virtual
terminal, as Ctrl+Alt+F3 would, so the desktop gives up the display; becomes DRM master of the card that drives the
built-in panel (eDP first); puts a dumb buffer of the panel's preferred mode on its CRTC; and copies XNU's framebuffer
into it, centred, FPS times a second (pread on `/dev/xnu86-fb`, which flushes the cache lines first). It grabs the
keyboards, mice and touchpads (EVIOCGRAB) and turns their events into HID reports: a boot keyboard report (Alt is
Command and the Windows key Option, as the keys sit on a Mac; macOS repeats keys itself) and a mouse report (one
finger on the touchpad moves the pointer, two scroll, a press clicks, a two-finger press is the right button). They go
through `/dev/xnu86-input` into a ring in a page of Linux's memory (`/chosen/xnulinux-input`), which XnuHID (a kext of
its own) maps write-back and reads every 8 ms, handing each report to one of its two IOHIDDevices. Ctrl+Alt+Backspace,
the end of XNU's run (both devices then fail with ENODEV), `-t`'s time limit or a signal gives everything back and
returns to the terminal it came from.

The collection takes IOHIDFamily's plug-ins IOHIDEventDriver, IOHIDSystem and IOHIDUserClient (code-less: their
personalities, for IOHIDFamily's classes): without them nothing drives an IOHIDInterface, and hidd has no user client.
Their keyboard and pointer personalities have IOMatchDefer, so they match after kernelmanagerd's deferred rematching,
not in a boot without it. In QEMU (bochs DRM, a 1280x800 display): the program takes the display and shows XNU's
1024x768 framebuffer centred, the keyboard's keys arrive in XnuHID, and Ctrl+Alt+Backspace and the run's end both
bring the terminal back.


### Drivers for the keyboard and the pointer at boot

On the Razer the screen program found the touchpad and the keyboards and the reports reached XnuHID, but the login
screen did not react: the password field's cursor blinked and nothing was typed. Neither IOHIDInterface had an event
driver at boot. When kernelmanagerd came up, its DriverKit personalities put AppleUserHIDEventDriver (a dext, in
user space) on one of the two, and kernelmanagerd then stalled for minutes on IOUserResources ("IOKit Daemon
(kernelmanagerd) stall[0], (60s): 'IOUserResources'").

With `io=0x17` (IOKit's attach, probe, start and match logging; IOMATCHDEBUG is on in this kernel) every in-kernel
personality on the two IOHIDInterfaces ends in "family specific matching fails". IOHIDInterface hands matching to its
IOHIDDevice, and IOHIDFamily's MatchPropertyTable refuses a personality that names `HIDDefaultBehavior` (all of the
in-kernel IOHIDEventDriver ones do) unless the device has that property, which a Mac's transports set. XnuHIDDevice
now sets it, and XnuHID's Info.plist has an IOHIDEventDriver personality of its own: Apple's keyboard one without
IOMatchDefer and DeviceUsagePairs, matching our devices (`VendorID` 0x1209, `Manufacturer` xnulinux) at score
10000. Both devices then get the in-kernel IOHIDEventDriver as soon as they register, before kernelmanagerd starts,
with no DriverKit server needed. In QEMU XnuHID's check at 2 s shows `keyboard: IOHIDInterface > IOHIDEventDriver`
and `pointer: IOHIDInterface > IOHIDEventDriver`; it logs again at 30 s and 120 s, after kernelmanagerd.

### Logged in; the timer's lost ticks; the boot logo

With the drivers in the kernel the Razer's run went through: the password went in as dots, the login screen gave way
to the user's session (its menu bar with the input menu and a clock that ticked on), and the run's ten minutes ran out
while the Dock and the Finder were still starting. Everything was slow, the pointer most of all, and the run's
summary said why: XNU had asked for its timer 1.6 million times but been given it 10,920 times, 18 a second.

XNU's timer is an hrtimer on its CPU; its interrupt, taken while XNU runs, delivers XNU's tick on the way back
(fxk_after_irq). Taken while Linux's world runs, during an upcall (each of XNU's ~100,000 disk transfers, a host
call, a yield), it has no way back into XNU, and the tick waited for whatever interrupt came next; on Fedora's kernel,
whose tick does not come on XNU's CPU, that was often tens of milliseconds, so every timeout in XNU (its scheduler's,
XnuHID's 8 ms poll, WindowServer's frames) ran late. The hrtimer's handler now comes again every 50 us while the
deadline is due and not delivered, as a local APIC holds its timer interrupt pending, and the summary counts the ticks
delivered more than a millisecond late.

A Mac's booter draws the Apple logo, and XNU draws its progress bar under it when the screen is in graphics mode (no
`-v`). xnu86's `logo=` takes a picture made by `x86/tools/applelogo.py` from the booted macOS's own boot resources (an
EFI resource archive or a PNG: the largest picture for HiDPI, made white for a black screen, as xnu86 reads it), clears
the framebuffer and draws it centred before XNU starts, and sets boot_args' kBootArgsFlagBlackBg (a white bar) and,
for a 2x picture, kBootArgsFlagHiDPI (the bar at twice the size). Without `-v` XNU's log still reaches Linux's. In
QEMU, with a test picture: the picture in the middle and XNU's bar near the bottom, filling as XNU starts.

xnu86-screen now reads XNU's framebuffer into a copy, compares it with the last frame's row by row, and writes only
the rows that changed to the panel's buffer (write-combined, slow to write), with them as DIRTYFB's damage; a still
screen with a moving pointer costs a few rows a frame, not the whole 14 MiB.

The Razer's next run showed the Apple logo and XNU's bar, the login and the session's blurred desktop for fifteen
minutes, and a timer that was worse, not better: 12,657 ticks delivered in 1200 s, 10 a second, of 1.37 million asked
for. The cause was the hrtimer's bookkeeping, not its delivery: XNU's set_timer moves the hrtimer only for a deadline
earlier than `timer_armed`, and an hrtimer that had fired (in Linux's world, with nothing to deliver, or delivered)
left `timer_armed` at its passed deadline, so each later deadline looked covered and was never armed; XNU's tick then
came with whatever interrupt Linux took next. The handler now clears `timer_armed` when it does not come again, and
set_timer also arms the hrtimer when the deadline it holds has passed. In QEMU a boot does not show it (XNU idles in
`hlt`, and the interrupt that wakes it delivers the tick); a busy XNU, as a desktop starting, does.

That run froze the whole laptop twelve minutes in. Its log, from the next boot's journal, ends with XNU's routine
APFS lines and, 38 s later, `watchdog: BUG: soft lockup - CPU#9 stuck for 22s! [worker:...]`: a Linux CPU spinning,
as one does waiting for another CPU to answer an IPI. XNU's CPU had dropped from 4.5 GHz to 0.8 GHz (cpufreq.log):
halted, and with interrupts off, since it did not answer. The run's 20-minute watchdog came too late for a Linux
whose CPUs were all, one after another, waiting for that one. The watchdog now looks every second and takes XNU out
after `stall=` seconds (default 5) in which none of its interrupts, upcalls, timer settings or disk transfers moved,
with XNU's place and stack in the log.

The stall watchdog's first catch (round c87663d, 920 s in, the desktop still blurred): XNU at `machine_idle+0x1ec`,
just after its `sti; hlt`, halted with interrupts on and no interrupt for five seconds, though XnuHID's poll alone
asks for one every 8 ms. Every earlier run's watchdog had found it in the same place. The hrtimer had stopped for
good whenever it came before XNU's deadline (XNU had moved the deadline later, or the hrtimer was early) while Linux's
world ran, during one of XNU's ~80,000 disk upcalls: with nothing queued, XNU halted until some other interrupt.
Delivered ticks were 17 a second, 37 % of them over a millisecond late. The hrtimer's handler now follows XNU's
deadline itself: due and undelivered, again in 50 us; not yet due, again for the deadline; and never more than 100 ms
ahead, so a missed case corrects itself. It stops only when XNU has no deadline. In QEMU (Linux's tick off XNU's CPU,
`nohz_full=1`) 108 ticks a second are delivered, 0.4 % late.

That changed nothing on the Razer: 13,090 ticks in 1200 s, and XnuHID's 30 s check (3,750 polls of 8 ms) came
315 s after its start, 12 polls a second (294 s the round before). XNU's CPU was at 0.8 GHz in 109 of 123 samples:
idle, in `hlt`, most of the time. So XNU's 8 ms timer comes about every 80 ms, on the Razer only (QEMU delivers 108
ticks a second, and XnuHID's 30 s check comes at 37 s), and a desktop waits on something besides the CPU.
Two things for the next run. The watchdog writes a line every 10 s while XNU runs: XNU's set_timer calls, its
upcalls and how far ahead their deadlines were, the hrtimer's handler by case (due, early, no deadline), interrupts
taken with the deadline due while XNU had interrupts off, and the deliveries by lateness. And DriverKit is off
(boot-arg `dk=0`, IOService's `kIODKEnable`): every run, IOUserResources stays busy with a dext whose server never
comes, and kernelmanagerd stalls on it for the whole run ("IOKit Daemon (kernelmanagerd) stall[3], (240s):
'IOUserResources'"); the keyboard and pointer are the kernel's IOHIDEventDriver's now, and nothing else here needs
a dext.

The report settled it. In the Razer's quiet stretches XNU set its timer ~200 times a second, ~1 ms ahead each time,
and nearly every one went to Linux (an hrtimer armed for a deadline that had passed without firing): the hrtimer then
fired 3 to 5 times a second, and most ticks came over 100 ms late. In busy stretches it fired as asked. So the local
APIC timer did not wake XNU's `sti; hlt` on real hardware (it does under QEMU); why, this does not say, but Linux's
own idle is not affected. With `dk=0` kernelmanagerd no longer stalled, the login screen came a minute after the
start, and the session's blurred desktop stayed until, 13 minutes in, macOS put itself to sleep ("Sleep Reason: Idle
Sleep") and panicked in IOCPUSleepKernel: "Attempting to sleep before all CPUS are registered".

So XNU no longer halts. Its `machine_idle` calls the host's new `idle` (host interface version 8, patch 0019): Linux
waits with its own idle (`schedule_hrtimeout_range`, TASK_IDLE) until XNU's timer deadline, at most 100 ms, and when
the deadline is due comes back with an interrupt pending (irq_work's self-IPI), which XNU takes at once in a moment
with interrupts on (`sti; nop; nop; cli`) and fxk_after_irq turns into XNU's tick. While XNU idles its CPU is Linux's.
`idle=0` keeps the old hlt. The 10 s report counts the idle calls and the time in them. In QEMU (`nohz_full=1`):
about 87 % of the time in Linux's idle, 100 ticks a second. And XnuPlatform holds a power assertion against idle and
display sleep: Linux owns the machine's power, and XNU's CPUs are not IOCPUs here.

The interrupt that ends this idle is raised in `xnu86_up_idle` after `fki_linux_runs_ext`, which turns interrupts on once
more after its body. Raised in the body, as it was at first, Linux took it there; XNU idled again with its IPI or tick
still pending, some 20 times for each. The "idle, last 10 s" line in the log counts the idles that did not wait: in QEMU
about 50,000 in 10 s before and 100 after (on the Razer up to 470,000 idle calls a second before).

With the idle call the login screen came sooner, but the desktop stayed blurred for the whole run, and the report
said the idle call was a small part of it: in the session's stretches XNU idled ~500 times a second for ~0.1 ms each,
about 5 % of the time, set its timer ~2 ms ahead, and still got ~15 ticks a second, many over 100 ms late. Linux's
"Dazed and confused, but trying to continue" at the run's end was the watchdog's NMI landing in Linux's world (XNU
waiting in its idle there), which the handler left to Linux as unknown; and the watchdog's bail took 188 s.

So the next run carries a profile. Each interrupt Linux takes while XNU runs records where XNU was (its user mode, or
the kernel address), and the hrtimer's handler measures how late it came: one over a millisecond after its expiry
found the CPU unable to take it, mostly XNU with interrupts off, and where the next interrupt finds XNU is just after
the place it turned them on again. Every 10 s a line of the counts; at the run's end the 20 kernel places seen most
of each kind (`x86/tools/sym.py`). (Sampling by NMI, tried first, froze QEMU's guest: an NMI lands anywhere in the
world switch.) The watchdog's NMIs are counted, so the handler claims exactly those; it bails only from XNU's own
kernel code (an NMI in the world switch's code, with XNU's CR3 loaded, hung the bail), only once, and retries every
10 ms instead of 500.

The profile answered the question it was asked, and turned it round. Of the hrtimer's interrupts that came over 1 ms
late (3,306 in the run, 500 over 100 ms), the most (322 of those placed) found XNU in its user mode, where interrupts
are always on: so nothing of XNU's held them off; the local APIC timer's interrupt itself did not come when its
deadline passed. Where interrupts found XNU's kernel looks ordinary: ml_set_interrupts_enabled (the moment they go
on), user_trap, bcopy and memmove, ccsha256 (code signatures), the system-call entry; half the samples are in user
mode. The next run looks at the local APIC itself, from XNU's CPU in every 16th timer upcall: a vector in service
(none should be between interrupts; one that never had its EOI blocks the timer's 0xec and everything of its class
and below, and the run sends an EOI for it), the timer's LVT masked, no TSC deadline armed, the deadline more than
1 ms past the one just asked for, the processor priority. In QEMU: none in service, LVT 0xec in one-shot mode.

The local APIC samples found it. On XNU's CPU the LVT timer is in TSC-deadline mode (0x400ec), unmasked, with
nothing in service and the priority at 0x10; and right after hrtimer_start for a deadline ~2 ms ahead, the
TSC-deadline MSR read 0, nothing armed, in 97 % of the samples. Linux took the hardware as armed for an earlier event
(its `expires_next`) whose interrupt had not come, so hrtimer_reprogram did not program it again, and nothing woke
XNU's CPU until some other interrupt, often 100 ms or more later. QEMU's Linux runs the local APIC timer in one-shot
mode (TCG offers no TSC deadline), which is why it never showed there. Why the earlier event's interrupt is lost is
still open; meanwhile xnu86 checks the MSR after each hrtimer it starts for XNU (and before Linux waits in XNU's idle)
and, when it is not armed by XNU's deadline (100 us to spare), arms it itself (`fix_deadline=`, default on). The
interrupt that comes is Linux's timer interrupt like any other: hrtimer_interrupt runs what is due and programs the
next event itself. The 10 s report counts how often xnu86 had to.

With the TSC deadline armed, the Razer's run delivered 64,838 ticks in 1200 s (3 % over 1 ms late), and XnuHID's
30 s check came 45 s after its start (300 s before). The desktop still did not come in 20 minutes; the thread dump at
540 s (`xnulinux_threads=540`, symbolized by `ubt_sym.py`) said why: nothing was stuck. loginwindow's main thread
waited for events, WindowServer's main thread was compositing in software (SkyLight's CompositorSW at 2560x1440), and
417 processes were up, the user session's agents among them (WindowManager, ControlCenter, NotificationCenter,
WallpaperAgent, Siri's, Photos' and the App Store's), but not yet the Dock, the Finder or SystemUIServer. A first login
on one CPU, with every run a first login again (the disk is a snapshot), and every pixel of a 2560x1440 screen drawn
by the CPU. (The run also ended frozen: GNOME's power manager suspended the laptop after 15 minutes without input,
since xnu86-screen holds the keyboard and touchpad, and a suspend with XNU on a CPU does not come back. The Razer's run
script now inhibits sleep and idle suspend for each run.)

Two changes for that. xnu86-screen shows a framebuffer half the panel's size at twice the size (each pixel as four),
so macOS can draw at 1280x720 on the 2560x1440 panel, a quarter of the pixels, as a Retina Mac's "looks like" size,
with the touchpad's pointer speed halved to match. And the Razer's runs keep macOS's changes: a qcow2 overlay on
Fedora over the VM's disk, which stays read-only (qemu-img's backing file, opened read-only), so the first login's
work (caches, Spotlight, the agents' setup) is done once.

The first run at 1280x720 with the overlay got to the session's blurred desktop and stayed there; XNU never called
its idle (busy throughout), and its timer still came over 100 ms late several times every 10 s, though xnu86 armed the
TSC deadline itself half the time. Linux's own tick did not run on XNU's CPU either: the clock speed Linux reports for
it stayed at a stale 800 MHz, the value cpufreq falls back to when no tick has sampled the CPU. The local APIC timer of
the CPU XNU runs on is not to be relied on, for reasons not yet found. So XNU's ticks now also come from another CPU:
the watchdog's CPU looks at XNU's deadline every millisecond (`kick_us=`, default 1000) and, when it is due and not
delivered, sends XNU's CPU an IPI (`smp_call_function_single_async`, whose function does nothing); it comes into
XNU's world like any interrupt and fxk_after_irq delivers the tick. A tick is then at most about a millisecond late
whatever XNU's CPU's timer does. The 10 s report counts the kicks.

How the arm64 machine layer does it (xnulinux upstream, patch 0001 `ml_set_interrupts_enabled_with_debug` and
`cpu_idle`): it never relies on a timer interrupt reaching XNU. XNU's kernel runs with the host's interrupts masked and
a virtual interrupt flag; XNU's timer is delivered by XNU itself, from `cpu_idle` (the host sleeps until the deadline,
then `rtclock_intr`) and from where XNU turns its interrupts back on (if `rtcPop` has passed, `rtclock_intr`), and in
user mode a host interrupt preempts and the timer is delivered on the way back. The x86 port now does the same where
XNU enables interrupts (patch 0020): in hosted `ml_set_interrupts_enabled(TRUE)`, out of interrupt context, a due
hosted TSC deadline is disarmed (set_timer(0), no upcall) and `timer_intr` runs there, preemption off, as the local
APIC's interrupt would just after the sti. The idle call already delivers at the deadline (via its self-IPI); user
mode has the kicker's IPI from another CPU. Together XNU's ticks no longer depend on the local APIC timer of its CPU.

With XNU delivering its own due timer the Razer's run delivered 266,886 ticks in 1200 s, 447 of them over 1 ms
late: XNU's clock is right now. The desktop still stayed at the session's blurred wallpaper, XNU busy all the run
(its idle call hardly used), mostly in user mode. So the next run says who is busy: boot-arg `xnulinux_top=N`
(patch 0021) prints every N seconds the processes whose threads used the CPU most in that time (recount time, the
idle threads left out) and how many processes have threads; whether the Dock has started shows there too. And,
with macOS's changes kept on the overlay, macOS's own crash reports and logs are read from it after the run.

### Who is busy: WindowServer, and a Setup Assistant that never shows

The `xnulinux_top=30` run (Razer, 1200 s) answered it. For the first two minutes the busy ones were the boot's and the
login's own (launchd, SecurityAgent while the password was typed, opendirectoryd, dasd, the session's agents), and
among them, 30 s after the login, `Setup Assistant`. From the third minute to the end WindowServer alone used 26.8 to
29.7 s of every 30 s, everything else a few milliseconds; Setup Assistant stayed (1 to 2 ms each 30 s), and no Dock,
Finder or SystemUIServer ever appeared among the 400-odd processes. The screen: the session's blurred wallpaper and a
menu bar with only the input menu and the clock, which is Setup Assistant's first-login backdrop (MiniBuddy, the
panes macOS shows after an update or on a new Mac), with no window of its own on it.

Upstream xnulinux met the same on arm64 and says why in `tools/hosted/gui-user.py`: Setup Assistant compares the
user's `com.apple.SetupAssistant.plist` (the panes seen, the last version and build seen) with the running system,
starts MiniBuddy at login when they differ or are missing, and loginwindow holds the Dock and the Finder until it
ends; and with MiniBuddy, loginwindow stores a keychain item through LocalAuthentication, which never returns in the
hosted system, so the session never gets to the Dock. Upstream marks it all done in the image it makes. Here the disk
is the VM's, already set up there (as an iMac20,1, with the VM's platform UUID; the hosted runs said MacPro7,1
and the Razer's own UUID, so the disk saw a new Mac).

Linux has no safe way to write APFS, and the VM's image stays read-only anyway. So macOS writes it: x86/xnu86's
`files=` takes an XML plist (an array of dicts: `path` relative to the Data volume, `data`, `uid`, `gid`, `mode`),
copies it into a page-aligned buffer and passes it in the device tree (`/chosen/xnulinux-files`: `plist`, its physical
address, and `size`); XnuPlatform maps it, parses it with OSUnserializeXML (paths with `..`, `//`, a leading or
trailing `/` are left out), and a kernel thread of its own writes each file through VFS's KPIs (`vnode_open`,
`VNOP_WRITE`, then `vnode_setattr` for the size, owner, group and mode) under `/System/Volumes/Data/` once the
folder it goes in exists, once a second for up to half an hour (EROFS while the root is still read-only is retried).
In QEMU, on an HFS+ test root with the Data folders (`hello-init` remounting it read-write for the test), the three
files were written a second after the remount, an older longer file cut to its new size, owners and modes as given.

`x86/tools/macos-files.py DATA OUT.plist` makes the plist from the Data volume mounted read-only (apfs-fuse): for each
user, Setup Assistant's panes marked seen and this macOS's version and build as the last seen (the user's own keys
kept, upstream's merged in), loginwindow's `MiniBuddyLaunch` off, `~/.skipbuddy`; and xnulinux's keyboard as ANSI for
Keyboard Setup Assistant. Owners come from the users' records in dslocal. It prints what it found: each user's Setup
Assistant state before, the platform UUIDs the disk knows (keychain and ByHost folders), the network configuration's
model and names, and `system-id: UUID` when the disk's own platform UUID is clear, for xnu86's `system_id=`. With it
and `model=iMac20,1` the hosted system is the Mac the disk was set up on.

## macOS 27's user space (QEMU)

macOS 27.2.1 (26B131) has no Intel kernel extensions, but its IPSW has an x86_64 dyld shared cache (the Rosetta cryptex)
and mostly universal programs. The programs that are arm64e only, launchd among them, get an x86_64 stub from hao-runtime
(github.com/lythka/hao), which translates them. Booted here on this kernel (xnu-12377) with the 26.7.3 kexts, from an
unsealed System volume. What it needed beyond that:

- **Sandbox profiles.** 27's libsandbox numbers 204 operations, Tahoe's Sandbox kext 200, and refuses the count:
  notifyd and every other sandboxed daemon ended with "Invalid argument", and the rest waited for notifyd. The kext
  `XnuDarwin27` (only in macOS 27's collection) renumbers each profile before `profile_init` sees it, and answers the
  new call 0x108 that dirhelper makes for `/var/folders`. The translation and the table's generator are hao's (MIT).
- **`posix_spawnattr`.** 27's is 0x100 bytes, 26's 0xf8: what follows the launch type moved by 8. Read as 26's, the
  throttle timeout (10 s for most daemons, 1 s for lsd) was taken as the hard limit of kqworkloops, and cfprefsd,
  trustd, lsd and others were killed ("SIGKILL, sent by" themselves) for one too many. Patch 0028 reads the moved
  fields from their new places when the size is 27's.
- **The OS cryptex.** 39 libraries that are not in the shared cache (libLaunchServicesSupport, which loginwindow needs)
  have their x86_64 half in the Rosetta cryptex and their arm64e half in the SystemOS one. They have to be joined.

- **The arm64e shared cache.** hao takes the libraries that Apple ships for Apple silicon only from the OS cryptex's
  `dyld_shared_cache_arm64e`. Without it suhelperd crashed in a loop (OAHSoftwareUpdate), and loginwindow waited for it.

- **The list of displays.** 27's x86_64 CoreDisplay writes the display system state without a byte that every client
  reads, so programs see no display (and the Language Chooser, which takes `NSScreen.mainScreen` for granted, stops with
  SIGILL). hao's `display-state-shim` and `golden-gate-windowserver-filter` (MIT), loaded by WindowServer, repair that
  and two crashes of its drawing.
- **Our kexts must be the current ones.** An older XnuCpuMetal.kext answers the inline buffer question (0x711, 0x40)
  with an empty entry, and CoreDisplay refuses the display pipe (`IOPRESENTMENT_CAPABILITIES_MALFORMED`).
- **Command queues have a limit.** The Metal plugin ignored `maxCommandBufferCount`. VideoToolbox scales a picture in
  one command buffer per tile, each with 44 MB of temporary textures, and had 15 GB of them in flight when the host ran
  out of memory. `-commandBuffer` now waits as Metal's does (64 unless the queue was made with another number).

- **Presenting a drawable.** The command buffer had no `-presentDrawable:` (nor its two timed forms), and the plugin's
  stand-in for unknown methods took the call and did nothing: an application that shows its frames that way drew them
  for nobody. Not only a macOS 27 matter.

- **Disk images.** The collection had neither of Apple's two drivers (AppleDiskImages2.kext; IOHDIXController.kext with
  its plug-ins), so no .dmg could be attached, and the Setup Assistant, whose user has its home in one, ended and the
  Language Chooser came back. This is so for macOS 26's collection too. On 27 the disk-image services have to be Tahoe's
  as well (`diskimagesiod` with its three launchd jobs, `diskimagescontroller.xpc`): the driver speaks ABI version 9 and
  27's services 11 ("Create device call failed", error 153). hao swaps the same files.

With these, `sw_vers` says 27.2.1 (26B131), Metal draws on the host's Intel GPU (xnudrmd in the test machine's Linux, Venus
over QEMU's virtio-gpu, the laptop's Vulkan driver), and the Language Chooser plays its "hello" over the
picture of the Golden Gate Bridge, at 3.7 GB of GPU memory at most. With a keyboard and a pointer
(reports written to `/dev/xnu86-input`), the Setup Assistant goes through its pages to the **desktop**: Finder, the Dock
with its widgets, System Settings and Safari's start page come up, also after a restart and a new sign-in.

- **A host call must not stop XNU's CPU.** A GPU request waited in Linux with its XNU CPU, which answers no TLB shootdown
  meanwhile: one slow enough is "IPI timeout, unresponsive CPU" (a service held still for 2 s gave it at once). Patch
  0029 asks xnu86 to start the call in a thread of Linux's and waits with interrupts on, as for the disk (0026). Holds
  of 2 and 5 s pass; a call takes 46 us on average (86 before). xnu86 reports every call longer than a second.
- **The helper threads' CPUs.** Since Linux 6.14 a thread's affinity set before it first runs is undone when it does, so
  the disk's threads could run on XNU's CPUs. xnu86 now uses `kthread_affine_preferred()`.
- In the test machine, do not send pictures over the serial port: its interrupts keep one Linux CPU for seconds, and a
  thread that waits there looks like a GPU request of 3 to 10 s.

- **Spotlight.** The x86_64 SpotlightDaemon sends `-compiledRankingFactsConfiguration` to a class of CoreSpotlight that has
  no such method in the x86_64 cache, so corespotlightd ended at every search. `x86/macos27/spotlight_fix.c`, loaded by it
  and by managedcorespotlightd (`x86/macos27/add_dylib.py` adds the load command; then sign the slice again), gives the
  class the method. The crash looked like a fault in `_Unwind_RaiseException` because this cache's libdispatch has a wrong
  personality pointer in `__eh_frame` (the only one of 746): an exception that leaves a dispatch block ends a program with
  SIGSEGV, not with "unrecognized selector".

- **Maps.** VectorKit (`md::MercatorCameraContext` and others) reads doubles with `movapd` at addresses that are not a
  multiple of 16: an Intel processor refuses. Patch 0030: on that general protection fault the kernel does the instruction
  itself, for any program (`osfmk/i386/sse_align.h`, checked against the processor by `x86/test/sse_align`). Maps opens,
  searches, zooms and shows satellite pictures (QEMU); about 65,000 such instructions in the first 90 seconds.

It runs on the laptop itself too (2026-12-13, 10 CPUs, 3840x2160, internet through Linux).

- **Start-up: the shared cache's check.** It is signed in 16 KiB pages; XNU on x86_64 has 4 KiB ones, so at registration the
  kernel reads all 6.9 GB, checks every 16 KiB hash and derives the 4 KiB ones. With the general SHA-256 in one thread
  that held launchd up for 36 s on the laptop. Patch 0032: the CPU's SHA instructions (`osfmk/i386/sha256_ni.c`, test:
  `x86/test/sha256_ni`) and up to 7 threads more. The way out of an interrupt sets CR0.TS from the thread's save area:
  kernel code that uses the vector registers of a thread without one must keep interrupts off, or it loses them.
- **The disk, eight requests at a time.** XnuDisk queues requests for 8 threads, and xnu86 serves each with a thread of
  its own (host header 13, patch 0031; an older XnuDisk works as before). With both, the check ends 5.5 s after XNU
  starts in the test machine, 41 s before.
- **48 GB for XNU** were cleared twice, by one CPU: the pages come cleared (`__GFP_ZERO`), from six workers at once.
- **`-nomt_core`.** XNU reads two performance counters at every entry and exit of the kernel. Linux owns them, and in a
  virtual machine each read is an exit: a small system call took 12 us, 2 us with this boot-arg of XNU's own.
- **The lid.** Linux asleep while macOS runs does not wake up. The start script holds a `handle-lid-switch` lock.

Open: the sign-in that the assistant starts for a new account waits for ever in `AuthorizationCopyRights` (after a restart
it goes on from the terms and conditions); the page after Screen Time waits for Apple's account service when there is a
network without internet (ending `akd` lets it go on); IOMFB_bics_daemon crashes. The kernel with patches 0028 to 0032, the modules with the changes above
and the plugin with the last two changes have not been run with macOS 26 yet.

## Unlocking Apple's protected programs

Some of macOS's own programs (the Finder, the Dock, loginwindow, SystemUIServer and a few daemons) are stored
encrypted ("Don't Steal Mac OS X", DSMOS). On a Mac, Apple's DSMOS kext decrypts their pages with a 64-byte key it reads
from the Mac's System Management Controller (SMC keys OSK0 and OSK1). The hosted system has no SMC, so it needs two
things this repository deliberately does not ship:

1. **The key, from your own Mac.** It is the same on every Intel Mac, and it belongs to Apple: copy it only from Apple
   hardware you own, and never publish it. Virtual machine tools take the same key (QEMU's `isa-applesmc` device as its
   `osk=` option; see QEMU's documentation of that device), so if you already run macOS in a VM on your own Mac, you
   already have it. Keep it in a file only you can read (`chmod 600`).
2. **A page transform**: a kext that registers XNU's `dsmos_page_transform_hook` (in Apple's own XNU source,
   `osfmk/kern/page_decrypt.h`) and decrypts each protected page with the key, as Apple's DSMOS kext does. How the
   scheme works has been publicly described for years (Amit Singh, *Mac OS X Internals*, and later write-ups of
   macOS 10.6 and newer).

Until both are in place, the kernel log says "Waiting for DSMOS..." and the protected programs never start. Check the
laws of your country and Apple's software license before you do this: circumventing a copy protection, or running
macOS on hardware that is not Apple's, may not be allowed where you live.

