# XnuCpuMetal: a CPU Metal device for the hosted macOS

`XnuCpuMetal.bundle` is a Metal plugin (`/Library/GPUBundles`) whose device runs in the calling process:
Metal API → `XnuCpuMetalDevice` (an `IOGPUMetalDevice` subclass) → metal2vulkan (AIR → SPIR-V, Metal runtime on Vulkan) →
Vulkan loader → Mesa lavapipe (llvmpipe JIT on the CPU). The kernel side is `kexts/XnuCpuMetal` (an `IOAccelerator` naming the plugin).
It gives the hosted macOS a working `MTLCreateSystemDefaultDevice()` with no GPU and no window server: enough for Xcode's
build-time renderers (`ictool`/Icon Composer, `actool`, CoreImage).

## What is here (ours) and what is fetched
- `src/xnu-cpu-metal-bundle/`: the plugin (Objective-C++); `XnuCpuMetalShim.h` adapts UniXNU/AdrenoMetal's shim (BSD-2-Clause-Patent).
- `src/xnu-m2v-bridge/`: the Rust C-ABI bridge over metal2vulkan (`libxnu_m2v.dylib`).
- `scripts/`: builds (arm64 and arm64e), host-side tests.
- `scripts/fetch-sources.sh` fetches, at pinned revisions and **never committed**: metal2vulkan (GPL-2.0-or-later / LGPL-3.0-or-later),
  Vulkan-Loader (Apache-2.0), Mesa 26.3.1 (lavapipe, MIT), LLVM 22.1.8. None of it goes into XNU or the Linux kernel.

## Build (on an Apple silicon Mac with Xcode, Homebrew and rustup)
Once, the tools (what `.github/workflows/metal-plugin.yml` installs):

    brew install meson ninja cmake pkgconf bison flex glslang zstd python3 llvm@22
    brew unlink spirv-tools             # it comes with glslang; Mesa must not link Homebrew's SPIRV-Tools into the bundle
    rustup toolchain install 1.100.0 --profile minimal
    rustup toolchain install nightly-2026-11-03-aarch64-apple-darwin --profile minimal --component rust-src

Then, in this order (each step uses what the ones before it left under `build/` and `dist/`):

    scripts/fetch-sources.sh
    scripts/setup-deps.sh                                           # build/pyvenv, build/vk-deps: Python, bison, flex, Vulkan headers
    scripts/build-vkloader-arm64e.sh                                # the Vulkan loader, arm64 and arm64e
    scripts/build-lavapipe.sh && scripts/build-m2v.sh               # arm64
    scripts/build-llvm-arm64e.sh                                    # LLVM for the arm64e llvmpipe JIT: about 40 minutes
    scripts/build-lavapipe-arm64e.sh && scripts/build-m2v-arm64e.sh # arm64e
    ../venus/build-darwin.sh                                        # optional: the Venus driver, taken into the bundle when built
    scripts/build-bundle-universal.sh                               # -> dist/XnuCpuMetal.bundle
Install: `scripts/mk-macvm-disk.sh` (repo root) puts the bundle on the system disk; the hosted kernel needs the boot-arg `lp-sip0=2`.

## Hosted-system findings (what Metal requires of a plugin, beyond the host tests)
- The accelerator service must not carry `Removable` / `SafeEjectRequested` at all (Metal skips a service on which either exists).
- `/Library/GPUBundles` is trusted only with `CSR_ALLOW_UNRESTRICTED_FS` (boot-arg `lp-sip0=2` in the hosted kernel).
- The device class must conform to `MTLDeviceSPI` (`MTLAddDevice` asserts it).
- `targetDeviceArchitecture` must be an `MTLTargetDeviceArchitecture` (the AIR type here), or binary archives assert.
- A browser's GPU process (Chrome's) may write no file but the system Metal cache's own, by name, so no directory takes
  the shader cache: the device then opens with its shaders kept in memory (`patches/metal2vulkan/0006`), and says so
  once. Its sandbox lets it open the bridge's user client because that hangs off an `IOAccelerator`.
- That process is arm64e (Chrome's "Aperitif" helpers) and draws through ANGLE, Dawn and Skia Graphite, which need what
  CoreAnimation does not: multisample passes that resolve into a texture, store actions set by the encoder, depth bias,
  indirect draws, the copies with `options:`, the device's own answer to `supportsTextureSampleCount:`
  (`scripts/test-render-ci.sh` draws each and reads it back).
- The accelerator's parent must not carry the host GPU's `vendor-id`: ANGLE's Metal backend refuses a Mac whose GPU is
  NVIDIA's ("unsupported due to scarcity of the hardware"), looks for the vendor from the device's parent upwards, and
  Chrome then falls back to software for everything. Without one Dawn logs "Failed to find vendor id" and goes on.
- NVIDIA's shader compiler (580.178.04) ends the host's render worker on one comparison of metal2vulkan's flat-grid
  kernels (ANGLE's index conversion); `patches/metal2vulkan/0007` asks the same question another way.
- A texture's swizzle (its descriptor's, or a view's) reaches metal2vulkan: ANGLE reads a depth texture as
  `(d, 0, 0, 1)` through a view swizzled `(red, zero, zero, one)`, where the unswizzled read is Metal's `(d, d, d, 1)`.
- A GLSL sampler array indexed by a loop's variable is, in ANGLE's Metal shader, an array of texture and sampler
  addresses read at a run-time index. `patches/metal2vulkan/0008` keeps the two members' addresses apart there (each
  access is at its member's offset modulo the element's size), so a texture is still one of the textures.

## Metal 4's command model
`XcmMetal4.inc.mm` (part of the plugin's one source file) gives the device `MTL4CommandQueue`, `MTL4CommandBuffer`, argument
tables (with dynamic vertex strides), residency sets, `MTL4Compiler`, `MTL4CounterHeap`, `MTL4Archive`,
`MTL4PipelineDataSetSerializer`, `MTL4BinaryFunction`, `MTLDynamicLibrary`, `MTLTensor`, `MTLIndirectCommandBuffer`,
`MTLRasterizationRateMap`, `MTLHeap` (automatic/placement/sparse), `MTLResourceStateCommandEncoder`, and `MTLLogState`
over `libxnu_m2v.dylib`. Render, compute, copy, object/mesh and tile stages, indirect command buffers (compute and render),
indirect thread dispatches, delayed render pipeline specialization, stitched functions, vertex amplification, depth bounds
testing (Vulkan `depthBounds`), logical-to-physical color attachment mapping, custom MSAA sample positions, rasterization
rate maps (VRS), placement sparse textures and buffers, shader log states, suspended passes, fences, barriers, events
between queues, commit feedback, function constants and pipelines made behind the caller work. What remains unsupported on
Intel UHD GT1 fails cleanly with an error and runs nothing: ray tracing (acceleration structures, which Intel UHD GT1 lacks
Vulkan hardware extensions for) and Apple's machine learning pipelines/encoders.

- **This is not full Metal 4.** The device answers YES to `supportsFamily:` for `MTLGPUFamilyMetal3` and `MTLGPUFamilyMetal4` (so macOS System Information
  reports `Metal Support: Metal 4` and apps take Metal 4 paths), while ray tracing and ML encoder calls still return clean
  unsupported errors on Intel UHD GT1.
- `-signalDrawable:` waits on the CPU until the queue's work is done; a program that calls it behind a `-waitForEvent:` of
  an event that same thread signals later waits for ever.
- The feedback's GPU times and counter heap timestamps are host `CLOCK_UPTIME_RAW` timestamps ordered around GPU work completion.

`test/test_metal4.mm` computes, copies and draws with it (64 checks) and compares what it reads back; `test/metal4_window.mm`
draws a window with it alone. Both are for the hosted macOS.

## Drawing the screen's surfaces in the GPU's own layout

A surface whose pages the GPU draws in place is rows of pixels, and an Intel GPU draws such an image a pixel a clock: one
full 3840x2160 layer takes 5.8 ms, 0.9 ms in the GPU's own layout (UHD Graphics, TGL GT1). WindowServer's large BGRA
surfaces are therefore drawn in a twin of that layout, and each command buffer ends with a pass that copies what it drew to
the surface, four pixels to one of 128 bits (2.9 ms). Between two frames CoreDisplay brings the next framebuffer up to
date in a command buffer of its own: that copy is put off, as the next frame's does for both (after 150 ms without one it
is made). A command buffer that draws anything besides the last frame is a frame itself, and is copied at once: with one
window changing, CoreDisplay does both in one, and the screen went back to old frames while those were put off. A surface that someone else writes loses its twin and is drawn in
place from then on. Two files, looked at when a program first draws, are for comparing:

- `/var/tmp/xnu-cpu-metal-no-twin`: no twins.
- `/var/tmp/xnu-cpu-metal-emulate-in-place`: where the GPU does not import pages (a test machine), surfaces are drawn in
  buffers of their layout, with CPU copies between: slower, and the same drawing.

Measured in such a test machine, six runs each, alternating: the wait for the GPU went from 42.9 to 26.4 ms a frame.
