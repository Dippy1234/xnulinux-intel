# x86_64: macOS 26 (Intel) on Linux — work in progress

The plan, the design and the milestones are in [`docs/x86_64-port.md`](../docs/x86_64-port.md). What is here today is
milestone 1: the x86_64 world switch, proven with a small stand-in kernel (`fxk/`) instead of XNU.

| Path | What |
|---|---|
| `../fki-ko/fki_x86_64.c` | FKI for x86_64: what Linux lends a foreign kernel on Intel/AMD (builds into `fki.ko`) |
| `fxk/` | the proof: a foreign kernel with its own CR3, IDT and SYSCALL entry, a ring-3 program, Linux on the same CPUs |
| `test/` | the QEMU test (Linux 7.0 in an emulated 2-CPU machine) |

## Run it on the Razer (milestone 2)

Under Fedora, on the external-SSD install. It writes nothing to disk, but a bug in a kernel module can freeze the
machine: save your work first, and hold the power button if it hangs.

```sh
# 1. Check the host: all three should say what is shown
cat /sys/devices/system/cpu/vulnerabilities/meltdown      # Not affected   (so no page-table isolation)
grep -c la57 /proc/cpuinfo                                # 0              (4-level paging)
mokutil --sb-state                                        # SecureBoot disabled (or sign the modules)

# 2. Build
sudo dnf install -y kernel-devel-$(uname -r) gcc make elfutils-libelf-devel
make -C /lib/modules/$(uname -r)/build M=$PWD/fki-ko modules
make -C /lib/modules/$(uname -r)/build M=$PWD/x86/fxk KBUILD_EXTRA_SYMBOLS=$PWD/fki-ko/Module.symvers modules

# 3. Run on two CPUs for 30 s, then read the result
sudo insmod fki-ko/fki.ko
sudo insmod x86/fxk/fxk.ko cpus=2,3 seconds=30
sleep 35
sudo dmesg | grep -E "fki:|fxk:"
sudo rmmod fxk fki
```

A pass is a line per CPU like:

```
fxk: cpu2: done: worlds 40, user runs 160 ok 160, syscalls 160640, ..., errors 0
```

and no `BUG:`, `WARNING:`, `Oops` or RCU stall in `dmesg`. This run exercises what the emulated CPU could not: PCID,
kernel IBT (Fedora enforces it on Tiger Lake), AVX-512 state, and the real NMI watchdog.

`fki` refuses to load, with the reason in `dmesg`, on a host it cannot support (page-table isolation, FRED, 5-level
paging, `retbleed=stuff`).

## Run the QEMU test

On any x86_64 Linux with QEMU, a kernel image and its headers (Ubuntu: `qemu-system-x86 busybox-static
linux-headers-generic-hwe-24.04`, plus that kernel's `linux-image-unsigned` and `linux-modules` packages unpacked into
`root/`):

```sh
# build fki.ko and fxk.ko against that kernel's headers, then:
mkdir -p initrd/bin && cp /usr/bin/busybox initrd/bin/ && cp x86/test/initrd-init.sh initrd/init
cp fki-ko/fki.ko x86/fxk/fxk.ko initrd/ && (cd initrd && find . | cpio -o -H newc | gzip -1 > ../initrd.cpio.gz)
TAG=both x86/test/run-qemu.sh 30 0,1     # 30 s on CPUs 0 and 1; the serial log is out-both.log
grep RESULT out-both.log
```
