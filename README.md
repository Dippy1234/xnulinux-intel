# xnulinux-intel

**macOS 27 on an Intel laptop, hosted by the Linux kernel.**

This project runs **macOS 27.2.1** on a Razer Blade 15 laptop with Linux as the only operating system underneath: no virtual machine, no Hackintosh
bootloader. Apple's kernel, XNU, is loaded into Linux as a kernel module. macOS's programs then run directly on the
CPU, beside Linux's own, and Linux's drivers do the hardware.

![macOS 27 on the Razer: the desktop, Safari, and a window drawn with Metal 4](docs/images/macos27-razer.png)

*macOS 27.2.1: the desktop, Safari, and a test window drawn with Metal 4 on the Intel GPU. Taken in the QEMU test
machine used to try each change before the laptop; on the laptop, macOS runs with no virtual machine.*

> **Experimental.** It works on one laptop, its owner's. Expect crashes; keep backups.
> **No Apple software is included**, and neither is the part that unlocks Apple's protected programs: see
> [Unlocking Apple's protected programs](docs/x86_64-boot.md#unlocking-apples-protected-programs). This is not a
> download that installs macOS. Not affiliated with Apple, NVIDIA or Razer.

## Built with Claude

This project was built with [Claude](https://claude.com/claude-code), Anthropic's AI. The laptop's owner does not
program: they set the goals, ran every test on the real machine and decided what to keep, and Claude wrote, built and
tested the code. You can use Claude the same way to build on this.

## The machine

| | |
|---|---|
| Laptop | Razer Blade 15 Advanced (2021): Core i7-11800H, 64 GB of memory |
| Linux | Arch Linux or Fedora, Linux 7.3 (macOS 27 runs on Arch Linux; Fedora ran the earlier macOS 26 stages) |
| macOS | 27.2.1 (26B131), on Apple's XNU `xnu-12377.121.6` (the macOS 26.5 source) built for Intel |
| Display | the laptop's panel through the Intel UHD Graphics, up to 240 Hz |
| Second GPU | RTX 3080 Laptop, available to apps through [nvdriver](https://github.com/nvdriver/nvdriver) |

## What works

- Start to the sign-in screen in about 30 seconds, then the desktop, Finder, Dock, Spotlight, Safari, Maps, YouTube with
  sound, internet, keyboard and touchpad.
- Metal on the Intel GPU, through Vulkan: the desktop and apps' windows are drawn by the GPU. Most of Metal 4's
  API works too (its command queues, argument tables, residency sets, the compiler, mesh and tile shaders).
- **Metal 4 on the Intel GPU is not full Metal 4.** macOS is told the GPU supports Metal 3 and Metal 4, so apps take
  those paths, but ray tracing and Apple's machine-learning encoders are not there (this Intel GPU has no ray tracing
  hardware for Vulkan), and not every Metal 3/4 requirement of Apple's is met. An app that needs a missing part gets an
  error or may not work.
- 48 GB of the laptop's memory for macOS.

Not yet: joining Wi-Fi from macOS's own menu, Bluetooth, sleep and wake, and the full speed of a real Mac (the desktop
draws at about 17 frames a second in a heavy test at 1080p; making each drawing call cheaper is the next step).

## How it works

In order, each step tested in QEMU before the laptop (the full log, with what failed and why: [`docs/x86_64-boot.md`](docs/x86_64-boot.md)):

1. **Two kernels on one CPU.** A small stand-in kernel (`x86/fxk`) proved that Linux can hand an Intel CPU to a foreign
   kernel, with its own page tables, interrupts and system calls, and take it back.
2. **XNU built on Linux.** Apple's XNU source, built for Intel with upstream LLVM and macOS-DroidVM's ports of Apple's
   linker (`x86/xnu-build`), with this repository's patches.
3. **XNU inside Linux.** `x86/xnu86` places XNU in the top of the address space beside Linux, gives it CPUs, memory,
   timers and a disk, and catches it when it stops. `x86/kcgen` makes the kernel collection Intel XNU boots from,
   without a Mac.
4. **To process 1.** XNU mounted a disk from Linux, then an APFS volume, and started its first program; then macOS 26's
   own launchd, the kexts a Mac's userland expects (`x86/kexts`), NVRAM, and the platform's identity.
5. **The login screen, then the desktop.** A screen for WindowServer, the keyboard and touchpad on the panel, the lost
   timer ticks fixed, sign-in, a boot logo.
6. **macOS 27.** Apple ships 27 without Intel kernel extensions, so it runs on 26's kexts, with
   [hao](https://github.com/lythka/hao)'s translation for its Apple-silicon-only programs, and fixes for what changed
   between 26 and 27 (sandbox profiles, process spawning, displays). Then a missing method that crashed Spotlight, and
   misaligned SSE instructions that crashed Maps, emulated in the kernel.
   Four fixes to hao's translator by [Long0823-1](https://github.com/Long0823-1/Linux-Subsystem-for-macOS-ARM-Support),
   fitted to the hao release used here: `x86/macos27/hao-fixes` (tested in the test machine, not yet on the laptop).
7. **The GPU.** Metal calls go to `XnuCpuMetal.bundle`, through [metal2vulkan](https://github.com/steelbrain/metal2vulkan)
   and Mesa's Venus driver, to `xnudrmd` on Linux and the Intel GPU. WindowServer's surfaces are drawn in the GPU's own
   layout (six times faster than rows of pixels), and one copy a frame instead of two.
8. **Faster and smoother.** Signature checks, disk reads and memory set up in parallel: the sign-in screen came in about
   20 seconds instead of 67. The thread that waits for the GPU sleeps instead of spinning.
9. **Metal 4 and the RTX 3080.** Most of Metal 4's API on the same bridge (not all of it), and the RTX 3080, woken only when an app
   needs it, through nvdriver.

## Trying it

It works on **Fedora** and **Arch Linux** (Linux 7.3). The kernel modules are built against the running kernel, so
install its headers first: `sudo dnf install kernel-devel` on Fedora, `sudo pacman -S linux-headers` on Arch.

You need an Intel CPU that is not affected by Meltdown (`/sys/devices/system/cpu/vulnerabilities/meltdown` says "Not
affected"), 4-level paging, Secure Boot off (or modules you sign yourself), and your own copy of macOS 27 and of
Apple's kexts from a macOS 26 Kernel Debug Kit. Where to start:

- [`x86/README.md`](x86/README.md): the host checks and the first test, on two CPUs.
- [`x86/xnu-build/README.md`](x86/xnu-build/README.md): building XNU for Intel on Linux.
- [`x86/kcgen/README.md`](x86/kcgen/README.md): the kernel collection.
- [`gpu/xnu-cpu-metal/README.md`](gpu/xnu-cpu-metal/README.md): the Metal device.
- [`docs/x86_64-boot.md`](docs/x86_64-boot.md): everything that was needed, step by step.

## Licenses and credits

The Linux side is GPL and the XNU side APSL-2.0, kept apart: [`LICENSE`](LICENSE) says which directory is under which
license. Credits: [`CREDITS.md`](CREDITS.md), among them Apple's [XNU](https://github.com/apple-oss-distributions/xnu),
[nvdriver](https://github.com/nvdriver/nvdriver), [hao](https://github.com/lythka/hao) and
[metal2vulkan](https://github.com/steelbrain/metal2vulkan).

Based on [xnulinux](https://github.com/AFK-surf/xnulinux) by Heyang Zhou and contributors.

**Making your own version?** You are welcome to. Please give it a new name, say that you changed it, and credit both
"xnulinux by Heyang Zhou and contributors" and "xnulinux-intel by [Dippy](https://github.com/Dippy1234/xnulinux-intel)".
This is a request; the licenses above decide what is allowed and required.

The screenshot shows Apple's macOS interface, which is Apple's. Apple, macOS, Metal and XNU are trademarks of Apple Inc.
