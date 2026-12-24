# Credits

Based on **[xnulinux](https://github.com/AFK-surf/xnulinux)** by Heyang Zhou and contributors.

## The macOS kernel

- **[XNU](https://github.com/apple-oss-distributions/xnu)**, Apple's open-source kernel (APSL-2.0). This port builds
  `xnu-12377.121.6` (the macOS 26.5 source, the newest Apple has published) for Intel, and runs **macOS 27.2.1** on it.
  This repository's changes to XNU are patch files under `x86/xnu-build/patches/`.
  macOS itself, its kexts and its system disk are Apple's and are not included: you bring them from your own Mac.
- **[macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM)**, whose toolchain and XNU tree the kernel is built
  with, and whose display, Ethernet and input kexts this project's kexts started from.

- **[hao](https://github.com/lythka/hao)** (MIT), which builds macOS 27 for Intel Macs: its translation for macOS 27's
  Apple-silicon-only programs, its sandbox-profile table and its display fixes are what let macOS 27 run here.
- **[Linux Subsystem for macOS (ARM Support)](https://github.com/Long0823-1/Linux-Subsystem-for-macOS-ARM-Support)** by
  Long0823-1 (MIT): four fixes to hao's translator (names in a library's list, yes/no answers, careful reads), in
  `x86/macos27/hao-fixes` with their licence.

## The NVIDIA GPU

- **[nvdriver](https://github.com/nvdriver/nvdriver)** (`nvidia_rs`), a clean-room Rust Linux kernel driver for NVIDIA
  GPUs, Maxwell to Blackwell (MIT). It drives the RTX 3080 Laptop on Linux. This project's discrete-GPU worker
  (`x86/tools/xnu-dgpu-worker.sh`) runs on top of it; none of nvdriver's code is copied here. Thanks to its
  contributors and to the RTX 3080 Laptop report in their issue tracker, which gave the working options.

## Graphics

- **[metal2vulkan](https://github.com/steelbrain/metal2vulkan)** (GPL-2.0-or-later / LGPL-3.0-or-later): Metal's API and
  shaders on Vulkan, the heart of the Metal device. Fetched and patched at build time.
- **[Mesa](https://mesa3d.org)** (MIT): the Venus Vulkan driver used inside macOS.
- **[virglrenderer](https://gitlab.freedesktop.org/virgl/virglrenderer)** (MIT): runs Venus's commands on the Linux side.
- **[UniXNU/AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)** (BSD-2-Clause-Patent): the Metal plugin's shim.
- **[Vulkan-Loader](https://github.com/KhronosGroup/Vulkan-Loader)** (Apache-2.0) and **[LLVM](https://github.com/llvm/llvm-project)**.

## Others

- **[Mbed TLS](https://github.com/Mbed-TLS/mbedtls)** for the corecrypto kext.
- **Linux**, whose drivers do the real work: Wi-Fi, sound, input, storage and the GPUs.
- akinazuki, for contributions to this project.
- Much of the x86_64 port was written with Claude (Anthropic), at the direction of this project's owner.

Apple, macOS, Metal and XNU are trademarks of Apple Inc. NVIDIA and GeForce RTX are trademarks of NVIDIA Corporation.
This project is not affiliated with or endorsed by Apple, NVIDIA or Razer.
