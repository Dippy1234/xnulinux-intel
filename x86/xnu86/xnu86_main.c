// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu86: loads XNU's x86_64 kernel (x86/xnu-build) and runs it in the foreign world of x86/fxk's world switch, on one
 * CPU, next to Linux (docs/x86_64-boot.md, 4b and on).
 *
 *   insmod fki.ko && insmod xnu86.ko [kernel=/lib/firmware/xnu86/kernel.development] [cpu=1] [mb=512] [cmdline="..."]
 *
 * The kernel goes where an Intel Mac's booter would put it, relative to itself: physical = virtual - 0xffffff8000000000
 * plus a slide, below 4 GiB. The slide is where the contiguous block it is given starts. XNU's first CR3 is what
 * pstart would have built, inside Linux: Linux's kernel half; XNU's static region in slot 511 merged with Linux's
 * second-level entries there; the block identity-mapped in slot 0 (XNU reads its boot args by physical address); the
 * world switch's window in slot 256.
 */
#include <linux/completion.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/ioport.h>
#include <linux/kernel_read_file.h>
#include <linux/kthread.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/topology.h>
#include <linux/uuid.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/hash.h>
#include <linux/hrtimer.h>
#include <linux/irq_work.h>
#include <asm/cacheflush.h>
#include <linux/math64.h>
#include <linux/version.h>
#include <asm/apic.h>
#include <asm/tsc.h>
#include <asm/desc.h>
#include <asm/nmi.h>
#include <asm/segment.h>
#include <asm/trapnr.h>
#include "fki.h"
#include "fxk.h"
#include "xnulinux_x86_host.h"

#define PTE_P	0x001ULL
#define PTE_W	0x002ULL
#define PTE_PS	0x080ULL
#define PTE_NX	(1ULL << 63)
#define PTE_ADDR 0x000ffffffffff000ULL

#define XNU_STATIC_BASE	0xffffff8000000000ULL	/* physical = virtual - this (+ slide), as on an Intel Mac */
#define BA_SIZE		4096			/* struct boot_args (pexpert/i386/boot.h, version 2) */
#define BA_COMMANDLINE	8
#define BA_KADDR	1080
#define BA_KSIZE	1084
#define BA_KSLIDE	1108
#define BA_PHYSMEM	1144
#define BA_MEMMAP	1032	/* MemoryMap, MemoryMapSize, MemoryMapDescriptorSize, MemoryMapDescriptorVersion */
#define BA_DT		1072	/* deviceTreeP, deviceTreeLength */
#define ARV_PAGES	2		/* each of the system volume's root hash and its manifest, at most */
#define BOOT_PAGES	(2 + 20 + 2 * ARV_PAGES)	/* after the image: the boot args, the memory map, the device tree (NVRAM's
						 * image is 64 KiB of it), the root hash, its manifest */
#define BA_ARV		1264	/* arvRootHashStart, arvRootHashSize, arvManifestStart, arvManifestSize (u64 each) */
#define BA_FLAGS	6	/* kBootArgsFlag* */
#define BA_VIDEO	1192	/* Video (Boot_Video): v_display, v_rowBytes, v_width, v_height, v_depth, ..., v_baseAddr at 48 */
#define BA_CSR		1176	/* csrActiveConfig, csrCapabilities */
#define BA_FLAG_HIDPI			(1 << 1)
#define BA_FLAG_CSR_ACTIVE_CONFIG	(1 << 3)
#define BA_FLAG_BLACK_BG		(1 << 6)
#define BA_KC_HDRS	1256	/* KC_hdrs_vaddr (revision 1): the boot kernel collection's MH_FILESET header, physical */
#define EFI_DESC_SIZE	48

static char *kernel = "/lib/firmware/xnu86/kernel.development";
module_param(kernel, charp, 0444);
MODULE_PARM_DESC(kernel, "a bare kernel, or a boot kernel collection from x86/kcgen");
static int cpu = -1;
module_param(cpu, int, 0444);
static uint ncpus = 1;
module_param(ncpus, uint, 0444);
MODULE_PARM_DESC(ncpus, "number of CPUs to give XNU (1..16, default 1)");
static uint mb = 512;
module_param(mb, uint, 0444);
MODULE_PARM_DESC(mb, "XNU's memory in MiB, contiguous below 4 GiB (APFS sizes its buffers to it: 64 is too little)");

/*
 * More memory, anywhere in the machine's RAM: the block above holds the kernel and its boot structures (32-bit
 * physical addresses), the rest of XNU's memory need not be below 4 GiB or in one piece. Taken as chunks of up to
 * 1 GiB (smaller when Linux has no free run that long), each an EfiConventionalMemory range of XNU's memory map.
 */
static uint extra_mb;
module_param(extra_mb, uint, 0444);
MODULE_PARM_DESC(extra_mb, "more memory for XNU in MiB, anywhere in RAM, in up to 32 pieces (default 0)");
static uint timeout = 20;
module_param(timeout, uint, 0444);
MODULE_PARM_DESC(timeout, "seconds XNU may run before an NMI takes it out (0: never)");

static uint stall = 5;
module_param(stall, uint, 0444);
MODULE_PARM_DESC(stall, "seconds XNU may go without coming back to Linux (no interrupt, upcall or disk transfer) before an NMI takes it out (0: never)");
/* debug=0x8: kprintf to the (hosted) serial console; XNU's PCIDs would be Linux's, so none; keepsyms=1: a collection keeps its symbols (backtraces) */
static char *bootargs = "debug=0x8 serial=3 -v -pmap_pcid_disable keepsyms=1";
module_param(bootargs, charp, 0444);
static char *model = "MacPro7,1";
module_param(model, charp, 0444);
MODULE_PARM_DESC(model, "the Mac model XNU sees (the device tree root's model)");
/*
 * /options in the device tree from the start, as on a Mac: AppleImage4 then takes its Intel ("cpl0") expert, which can
 * write NVRAM (launchd's ignition failure keys go there); its dump asks for a nameless property, which patch 0011 makes
 * harmless. Off: XnuPlatform adds /options after AppleImage4 has started, and AppleImage4's NVRAM writes fail (78).
 */
static bool dt_options = true;
module_param_named(options, dt_options, bool, 0444);
static char *disk;
module_param(disk, charp, 0444);
MODULE_PARM_DESC(disk, "a file on Linux that is XNU's disk (XnuDisk), a whole disk with its partition table");
static char *xargs = "";
module_param(xargs, charp, 0444);
MODULE_PARM_DESC(xargs, "boot-args after bootargs, commas for spaces (insmod splits on spaces)");
/*
 * What an Intel Mac's booter puts in /chosen for an APFS boot: the boot UUID, which names the volume group's folder in
 * the Preboot volume (kern.bootobjectspath, kern.apfsprebootuuid: launchd's libignition looks for the boot objects and
 * the OS cryptex there). On an Intel Mac both are the volume group's UUID.
 */
static char *boot_uuid = "";
module_param(boot_uuid, charp, 0444);
MODULE_PARM_DESC(boot_uuid, "/chosen boot-uuid: the system's APFS volume group UUID (8-4-4-4-12 hex digits)");
static char *preboot_uuid = "";
module_param(preboot_uuid, charp, 0444);
MODULE_PARM_DESC(preboot_uuid, "/chosen apfs-preboot-uuid (default: boot_uuid)");

/*
 * With boot-uuid in /chosen, IOFindBSDRoot roots by it and waits for APFS's boot-uuid-media, which needs the volume
 * group tree a booter's Mac has set up; root-matching comes before it: root= names the root by its BSD name, as rd=.
 */
static char *root = "";
module_param(root, charp, 0444);
MODULE_PARM_DESC(root, "/chosen root-matching by BSD name (e.g. disk1s4), ahead of boot-uuid");

/*
 * A Mac's booter names the sealed system volume's snapshot to root from in /chosen root-snapshot-name; APFS then mounts
 * that snapshot. Without it, APFS on a disk that is not virtual gives up and panics ("The global payload bytes pointer
 * is NULL"), as a Mac would without its booter. The name is the volume's com.apple.os.update-... snapshot.
 */
static char *root_snapshot = "";
module_param(root_snapshot, charp, 0444);
MODULE_PARM_DESC(root_snapshot, "/chosen root-snapshot-name: the system volume's snapshot to root from (com.apple.os.update-...)");

/*
 * A Mac's booter hands XNU the sealed system volume's root hash and its Image4 manifest (boot_args arvRootHash*,
 * arvManifest*: Preboot's <volume group>/usr/standalone/OS.dmg.root_hash and OS.dmg.root_hash.<board>.im4m), and
 * APFS authenticates the sealed snapshot it roots from with them: without them it panics, "could not authenticate
 * personalized root hash". arv_root_hash= and arv_manifest= are those two files, copied out of Preboot.
 */
static char *arv_root_hash = "";
module_param(arv_root_hash, charp, 0444);
MODULE_PARM_DESC(arv_root_hash, "file: the system volume's root hash, as a booter passes it (Preboot's usr/standalone/OS.dmg.root_hash)");
static char *arv_manifest = "";
module_param(arv_manifest, charp, 0444);
MODULE_PARM_DESC(arv_manifest, "file: its Image4 manifest (Preboot's usr/standalone/OS.dmg.root_hash.<board>.im4m, x86legacyap without a T2)");

/*
 * The SMBIOS system UUID, which a Mac's firmware (or OpenCore's PlatformInfo) passes in /efi/platform "system-id": the
 * platform expert derives IOPlatformUUID from it and publishes it, and gethostuuid() waits for that forever without
 * (kernelmanagerd, opendirectoryd and other daemons do). Default: this computer's DMI product UUID.
 */
static char *system_id = "";
module_param(system_id, charp, 0444);
MODULE_PARM_DESC(system_id, "/efi/platform system-id (8-4-4-4-12 hex digits; default: this computer's DMI product UUID)");

static u8 sysid[16];

static void get_system_id(void)
{
	const char *s = *system_id ? system_id : dmi_get_system_info(DMI_PRODUCT_UUID);
	uuid_t u;

	if (s && !uuid_parse(s, &u)) {
		memcpy(sysid, &u, sizeof(sysid));
		pr_info("xnu86: system-id from %s\n", *system_id ? "system_id=" : "DMI");
		return;
	}
	if (*system_id)
		pr_warn("xnu86: system_id=%s is not a UUID: a random one this run\n", system_id);
	else
		pr_info("xnu86: no DMI product UUID: a random system-id this run\n");
	get_random_bytes(sysid, sizeof(sysid));
}

/*
 * files=: files for macOS's Data volume, which XnuPlatform writes through macOS's own file system once the volume is
 * mounted (/chosen/xnulinux-files: "plist", its physical address, and "size"). The file is an XML plist from
 * x86/tools/macos-files.py: an array of dicts, each a path relative to the Data volume, the file's bytes, its owner,
 * group and mode. Linux never writes the disk; macOS's own APFS does, as it would for any program of its own.
 */
static char *files = "";
module_param(files, charp, 0444);
MODULE_PARM_DESC(files, "file: an XML plist of files for macOS's Data volume, from x86/tools/macos-files.py");

static char *gpu_model = "";
module_param(gpu_model, charp, 0444);
MODULE_PARM_DESC(gpu_model, "GPU model string for /chosen/xnulinux-gpu (e.g. Intel or NVIDIA; empty disables GPU node)");
static bool gpu_drm = true;
module_param(gpu_drm, bool, 0444);
MODULE_PARM_DESC(gpu_drm, "advertise XnuDrm bridge alongside gpu_model (default on)");
static char *gpu_dgpu_model = "";
module_param(gpu_dgpu_model, charp, 0444);
MODULE_PARM_DESC(gpu_dgpu_model, "Discrete GPU model string for /chosen/xnulinux-dgpu (empty disables dual-GPU)");

static struct fki_region files_mem;	/* physically contiguous (fki_contig_alloc_any), as XnuPlatform maps it */
static u32 files_size;

static int get_files(void)
{
	void *buf = NULL;
	size_t size = 0;
	unsigned long alloc_sz;
	ssize_t n;
	int err;

	if (!*files)
		return 0;
	n = kernel_read_file_from_path(files, 0, &buf, SZ_128M, &size, READING_FIRMWARE);
	if (n < 0) {
		pr_err("xnu86: cannot read %s (%zd)\n", files, n);
		return n;
	}
	alloc_sz = roundup_pow_of_two(max_t(unsigned long, (unsigned long)n + 1, PAGE_SIZE));
	err = fki_contig_alloc_any(alloc_sz, &files_mem);
	if (err) {
		vfree(buf);
		pr_err("xnu86: no %lu KiB for %s (%d)\n", alloc_sz >> 10, files, err);
		return err;
	}
	memset((void *)files_mem.va, 0, alloc_sz);
	memcpy((void *)files_mem.va, buf, n);
	files_size = n;
	vfree(buf);
	pr_info("xnu86: %zd bytes of files for macOS's Data volume from %s (at %#llx)\n", n, files, files_mem.pa);
	return 0;
}

/* a booter's file into the boot pages at off (ARV_PAGES at most), its physical address and size into boot_args at ba_field */
static int put_arv(const char *path, u8 *ba, u64 ba_pa, u32 off, u32 ba_field)
{
	void *buf = NULL;
	size_t size = 0;
	ssize_t n;

	if (!*path)
		return 0;
	n = kernel_read_file_from_path(path, 0, &buf, ARV_PAGES * PAGE_SIZE, &size, READING_FIRMWARE);
	if (n < 0) {
		pr_err("xnu86: cannot read %s (%zd)\n", path, n);
		return n;
	}
	memcpy(ba + off, buf, n);
	*(u64 *)(ba + ba_field) = ba_pa + off;
	*(u64 *)(ba + ba_field + 8) = n;
	vfree(buf);
	pr_info("xnu86: %s: %zd bytes for the booter's ARV data\n", path, n);
	return 0;
}

/*
 * The Image4 environment a booter that does Apple secure boot (boot.efi, OpenCore's SecureBootModel) leaves in NVRAM,
 * under Apple's secure boot GUID: an Intel Mac's AppleImage4 reads the chip's identity from there (ApBoardID, ApChipID,
 * ApECID, ...) and imposes a manifest's properties on it. Without them it cannot ("property failed to impose on
 * environment: BORD: 2"), the root hash manifest does not verify, and APFS will not root from the sealed snapshot.
 * The values are the root hash manifest's own (macOS's installer had it personalized for the Mac it installed on);
 * what the manifest does not say is what OpenCore sets for x86legacy, the identity of a Mac without a T2 or a VM.
 */
#define IMG4_GUID	"94B73556-2197-4702-82A8-3E1337DAFBFB"
#define FOURCC(a, b, c, d) ((u32)(a) << 24 | (u32)(b) << 16 | (u32)(c) << 8 | (u32)(d))

static struct img4_env {
	bool set;			/* a manifest came: the variables go to NVRAM */
	u64 ecid;
	u32 bord, chip, sdom, cepo;
	u8 mpro, msec, epro, esec, iuob;
	bool has_epro, has_esec;
} img4 = { .bord = 0xf0, .chip = 0x8012, .sdom = 1, .cepo = 2, .mpro = 1, .msec = 1, .epro = 1, .esec = 1, .iuob = 1 };

struct der {
	const u8 *p, *end;
};

/* the next DER element: its class and constructed bits (0xe0 of the identifier), its tag number, its contents */
static bool der_next(struct der *d, u32 *cls, u64 *num, struct der *val)
{
	const u8 *p = d->p;
	u64 n, len;
	int i;

	if (p >= d->end)
		return false;
	*cls = *p & 0xe0;
	n = *p++ & 0x1f;
	if (n == 0x1f) {		/* a high tag number, base 128 (Image4's are four characters) */
		for (n = 0, i = 0;; i++) {
			if (p >= d->end || i == 5)
				return false;
			n = n << 7 | (*p & 0x7f);
			if (!(*p++ & 0x80))
				break;
		}
	}
	if (p >= d->end)
		return false;
	len = *p++;
	if (len & 0x80) {
		i = len & 0x7f;
		if (i == 0 || i > 4)
			return false;
		for (len = 0; i; i--) {
			if (p >= d->end)
				return false;
			len = len << 8 | *p++;
		}
	}
	if (len > (u64)(d->end - p))
		return false;
	*num = n;
	val->p = p;
	val->end = p + len;
	d->p = p + len;
	return true;
}

/* an Image4 property, [PRIVATE name] { SEQUENCE { IA5String name, value } }: its name, the value's tag and contents */
static bool img4_next_prop(struct der *set, u32 *name, u32 *vtag, struct der *value)
{
	struct der outer, seq, s;
	u32 cls;
	u64 num;

	if (!der_next(set, &cls, &num, &outer) || cls != 0xe0 || num > 0xffffffffULL)
		return false;
	*name = num;
	if (!der_next(&outer, &cls, &num, &seq) || cls != 0x20 || num != 0x10)
		return false;
	if (!der_next(&seq, &cls, &num, &s) || cls != 0 || num != 0x16)
		return false;
	if (!der_next(&seq, &cls, &num, value) || num > 0x1e)
		return false;
	*vtag = cls | num;
	return true;
}

static bool der_uint(struct der v, u64 *x)
{
	size_t n = v.end - v.p;

	if (n == 0 || n > 9 || (n == 9 && v.p[0]))
		return false;
	for (*x = 0; v.p < v.end; v.p++)
		*x = *x << 8 | *v.p;
	return true;
}

/* IM4M: SEQUENCE { "IM4M", version, SET { MANB { SET { MANP { SET { properties } }, objects } } }, signature, certs } */
static void img4_from_manifest(const u8 *m, size_t n)
{
	struct der d = { m, m + n }, seq, s, set, body, props, v;
	char line[320];
	int len = 0;
	u32 cls, name, vt;
	u64 num, x;
	bool found = false;

	if (!der_next(&d, &cls, &num, &seq) || num != 0x10 ||
	    !der_next(&seq, &cls, &num, &s) || num != 0x16 || s.end - s.p != 4 || memcmp(s.p, "IM4M", 4) ||
	    !der_next(&seq, &cls, &num, &s) || num != 2 ||
	    !der_next(&seq, &cls, &num, &set) || num != 0x11 ||
	    !img4_next_prop(&set, &name, &vt, &body) || name != FOURCC('M', 'A', 'N', 'B') || vt != 0x31) {
		pr_warn("xnu86: the root hash manifest is not an Image4 manifest; NVRAM gets x86legacy's environment\n");
		return;
	}
	while (!found && img4_next_prop(&body, &name, &vt, &props))
		found = name == FOURCC('M', 'A', 'N', 'P') && vt == 0x31;
	if (!found) {
		pr_warn("xnu86: the root hash manifest has no MANP; NVRAM gets x86legacy's environment\n");
		return;
	}
	while (img4_next_prop(&props, &name, &vt, &v)) {
		bool b = vt == 0x01 && v.end - v.p == 1 && v.p[0];
		bool i = vt == 0x02 && der_uint(v, &x);

		if (len < sizeof(line) - 40)
			len += scnprintf(line + len, sizeof(line) - len, " %c%c%c%c=", name >> 24, name >> 16 & 0xff,
					 name >> 8 & 0xff, name & 0xff);
		if (len < sizeof(line) - 40)
			len += i ? scnprintf(line + len, sizeof(line) - len, "%#llx", x) :
			       vt == 0x01 ? scnprintf(line + len, sizeof(line) - len, "%d", b) :
			       scnprintf(line + len, sizeof(line) - len, "(%zu bytes)", (size_t)(v.end - v.p));
		switch (name) {
		case FOURCC('B', 'O', 'R', 'D'): if (i) img4.bord = x; break;
		case FOURCC('C', 'H', 'I', 'P'): if (i) img4.chip = x; break;
		case FOURCC('E', 'C', 'I', 'D'): if (i) img4.ecid = x; break;
		case FOURCC('S', 'D', 'O', 'M'): if (i) img4.sdom = x; break;
		case FOURCC('C', 'E', 'P', 'O'): if (i) img4.cepo = x; break;
		case FOURCC('C', 'P', 'R', 'O'):
		case FOURCC('m', 'p', 'r', 'o'): if (vt == 0x01) img4.mpro = b; break;
		case FOURCC('C', 'S', 'E', 'C'):
		case FOURCC('m', 's', 'e', 'c'): if (vt == 0x01) img4.msec = b; break;
		case FOURCC('E', 'P', 'R', 'O'): if (vt == 0x01) { img4.epro = b; img4.has_epro = true; } break;
		case FOURCC('E', 'S', 'E', 'C'): if (vt == 0x01) { img4.esec = b; img4.has_esec = true; } break;
		case FOURCC('i', 'u', 'o', 'b'): if (vt == 0x01) img4.iuob = b; break;
		}
	}
	if (!img4.has_epro)
		img4.epro = img4.mpro;
	if (!img4.has_esec)
		img4.esec = img4.msec;
	pr_info("xnu86: the root hash manifest's chip:%s\n", line);
}

static bool uuid_ok(const char *s)
{
	int i;

	for (i = 0; i < 36; i++) {
		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (s[i] != '-')
				return false;
		} else if (!isxdigit(s[i])) {
			return false;
		}
	}
	return s[36] == 0;
}
static unsigned int csr = 0x67;
module_param(csr, uint, 0444);
MODULE_PARM_DESC(csr, "System Integrity Protection's csr-active-config, as a booter passes it (default 0x67: off, as csrutil disable)");

static struct xnulinux_x86_host host;
/*
 * The screen: what a Mac's firmware leaves XNU in boot_args' Video (its GOP framebuffer), here memory of Linux's,
 * w x h at 32 bits per pixel (x8r8g8b8). XNU's console draws on it, and IOGraphics' IOBootFramebuffer (which
 * XnuPlatform matches to it) gives it to WindowServer. Linux reads it through /dev/xnu86-fb (x86/tools/fbshot.py).
 * Not in XNU's memory map: to XNU it is a device's memory, as a graphics card's would be.
 */
static char *fb = "";
module_param(fb, charp, 0444);
MODULE_PARM_DESC(fb, "the screen, WIDTHxHEIGHT (e.g. 2560x1440; default none)");

/*
 * A Mac's booter draws the Apple logo before XNU starts, and XNU draws its progress bar under it when it boots in
 * graphics mode (no -v). The picture comes from the macOS being booted: x86/tools/applelogo.py makes the file from
 * macOS's own boot resources ("XLOG", width, height, scale as little-endian u32s, then x8r8g8b8 pixels on black).
 */
static char *logo = "";
module_param(logo, charp, 0444);
MODULE_PARM_DESC(logo, "a boot logo for the screen, from x86/tools/applelogo.py (default none: a black screen)");

#define XNU86_FB_HDR_MAGIC 0x42444246u /* "FBDB" */
struct xnu86_fb_hdr {
	u32 magic;
	u32 version;
	u32 slot_stride;
	u32 active_slot;
	u32 active_w;
	u32 active_h;
	u64 frame_seq;
};

static struct fki_region fbmem;
static u32 fb_w, fb_h;
static size_t fb_slot_bytes, fb_total_bytes;
static u32 logo_scale;		/* the logo's scale (2: HiDPI, as boot_args' kBootArgsFlagHiDPI), 0 for no logo */
static bool run_over;		/* XNU's run has ended: xnu86-screen gives the laptop back */

static ssize_t xnu86_fb_read(struct file *f, char __user *buf, size_t len, loff_t *pos)
{
	size_t size = fb_total_bytes;

	if (READ_ONCE(run_over))
		return -ENODEV;
	if (*pos >= size)
		return 0;
	len = min_t(size_t, len, size - *pos);
	clflush_cache_range((u8 *)fbmem.va + *pos, len);	/* XNU writes it through its own, uncached mapping */
	if (copy_to_user(buf, (u8 *)fbmem.va + *pos, len))
		return -EFAULT;
	*pos += len;
	return len;
}

static int xnu86_fb_mmap(struct file *f, struct vm_area_struct *vma)
{
	size_t size = fb_total_bytes;
	unsigned long len = vma->vm_end - vma->vm_start;
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;

	if (READ_ONCE(run_over))
		return -ENODEV;
	if (!fbmem.va || (vma->vm_flags & VM_WRITE))
		return -EACCES;
	if (off >= size || len > size - off)
		return -EINVAL;
	return remap_pfn_range(vma, vma->vm_start, (fbmem.pa + off) >> PAGE_SHIFT, len, vma->vm_page_prot);
}

static const struct file_operations xnu86_fb_fops = {
	.owner = THIS_MODULE,
	.read = xnu86_fb_read,
	.mmap = xnu86_fb_mmap,
	.llseek = default_llseek,
};

static struct miscdevice xnu86_fb_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu86-fb",
	.fops = &xnu86_fb_fops,
	.mode = 0444,
};
static bool fb_registered;

/*
 * Keyboard and pointer: HID reports from Linux (x86/tools/xnu86-screen.c, which reads the laptop's keyboard and
 * touchpad) to XnuHID in XNU, through a ring in one page of Linux's memory, which XNU maps write-back as Linux does
 * (/chosen/xnulinux-input "ring", "size"). Linux writes entries and then head; XnuHID reads them and then tail.
 * Each entry is 16 bytes: the device (0 keyboard, 1 pointer), the report's length, the report.
 */
#define HID_RING_MAGIC	0x44494858	/* "XHID" */
#define HID_RING_HEAD	64
#define HID_RING_TAIL	128
#define HID_RING_SLOTS	256
#define HID_RING_SLOT	16
#define HID_RING_NSLOTS	((PAGE_SIZE - HID_RING_SLOTS) / HID_RING_SLOT)

static u8 *hid_ring;
static u64 hid_ring_drops;

static ssize_t xnu86_input_write(struct file *f, const char __user *buf, size_t len, loff_t *pos)
{
	size_t done = 0;

	if (READ_ONCE(run_over))
		return -ENODEV;
	if (len % HID_RING_SLOT)
		return -EINVAL;
	while (done < len) {
		u32 head = READ_ONCE(*(u32 *)(hid_ring + HID_RING_HEAD));
		u32 tail = READ_ONCE(*(u32 *)(hid_ring + HID_RING_TAIL));
		u8 e[HID_RING_SLOT];

		if (copy_from_user(e, buf + done, HID_RING_SLOT))
			return done ? done : -EFAULT;
		done += HID_RING_SLOT;
		if (e[0] > 4 || e[1] == 0 || e[1] > HID_RING_SLOT - 2)
			continue;
		if (head - tail >= HID_RING_NSLOTS) {
			hid_ring_drops++;		/* XNU is not reading: drop, the next report says it all again */
			continue;
		}
		memcpy(hid_ring + HID_RING_SLOTS + (head % HID_RING_NSLOTS) * HID_RING_SLOT, e, HID_RING_SLOT);
		smp_wmb();
		WRITE_ONCE(*(u32 *)(hid_ring + HID_RING_HEAD), head + 1);
	}
	return done;
}

static const struct file_operations xnu86_input_fops = {
	.owner = THIS_MODULE,
	.write = xnu86_input_write,
};

static struct miscdevice xnu86_input_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu86-input",
	.fops = &xnu86_input_fops,
	.mode = 0600,
};
static bool input_registered;

static int get_input(void)
{
	int err;

	hid_ring = (u8 *)get_zeroed_page(GFP_KERNEL);
	if (!hid_ring)
		return -ENOMEM;
	*(u32 *)hid_ring = HID_RING_MAGIC;
	*(u32 *)(hid_ring + 4) = HID_RING_NSLOTS;
	err = misc_register(&xnu86_input_dev);
	if (err)
		return err;
	input_registered = true;
	return 0;
}

/* logo=, centred on the screen; a logo that cannot be read is left out (the screen stays black), not an error */
static void paint_logo(void)
{
	void *buf = NULL;
	size_t size = 0;
	ssize_t n;
	u32 w, h, sc, y;
	const u8 *p;

	if (!*logo)
		return;
	n = kernel_read_file_from_path(logo, 0, &buf, 64 << 20, &size, READING_FIRMWARE);
	if (n < 16 || memcmp(buf, "XLOG", 4)) {
		pr_warn("xnu86: logo=%s: not read or not from applelogo.py (%zd); no logo\n", logo, n);
		vfree(buf);
		return;
	}
	p = buf;
	w = get_unaligned_le32(p + 4);
	h = get_unaligned_le32(p + 8);
	sc = get_unaligned_le32(p + 12);
	if (!w || !h || w > fb_w || h > fb_h || (sc != 1 && sc != 2) || (size_t)n < 16 + (size_t)w * h * 4) {
		pr_warn("xnu86: logo=%s: %ux%u (scale %u) does not fit the %ux%u screen; no logo\n", logo, w, h, sc, fb_w, fb_h);
		vfree(buf);
		return;
	}
	for (y = 0; y < h; y++)
		memcpy((u8 *)fbmem.va + ((size_t)(fb_h - h) / 2 + y) * fb_w * 4 + (size_t)(fb_w - w) / 2 * 4,
		       p + 16 + (size_t)y * w * 4, (size_t)w * 4);
	logo_scale = sc;
	vfree(buf);
	pr_info("xnu86: boot logo %ux%u (scale %u) from %s\n", w, h, sc, logo);
}

static int get_fb(void)
{
	unsigned long size;
	int err;

	if (!*fb)
		return 0;
	if (sscanf(fb, "%ux%u", &fb_w, &fb_h) != 2 || fb_w < 640 || fb_h < 480 || fb_w > 8192 || fb_h > 8192) {
		pr_err("xnu86: fb=%s: WIDTHxHEIGHT, from 640x480 to 8192x8192\n", fb);
		return -EINVAL;
	}
	fb_slot_bytes = PAGE_ALIGN((size_t)fb_w * 4 * fb_h);
	fb_total_bytes = 2 * fb_slot_bytes + PAGE_SIZE;
	size = roundup_pow_of_two(max_t(unsigned long, fb_total_bytes, SZ_2M));
	err = fki_contig_alloc_any(size, &fbmem);
	if (err) {
		pr_err("xnu86: no %lu KiB for the screen (%d)\n", size >> 10, err);
		return err;
	}
	memset((void *)fbmem.va, 0, fb_total_bytes);	/* black, as a Mac's screen is when its booter starts */
	paint_logo();
	{
		struct xnu86_fb_hdr *hdr = (struct xnu86_fb_hdr *)((u8 *)fbmem.va + 2 * fb_slot_bytes);
		hdr->magic = XNU86_FB_HDR_MAGIC;
		hdr->version = 1;
		hdr->slot_stride = (u32)fb_slot_bytes;
		hdr->active_slot = 0;
		hdr->active_w = fb_w;
		hdr->active_h = fb_h;
		hdr->frame_seq = 0;
	}
	clflush_cache_range((void *)fbmem.va, fb_total_bytes);	/* XNU draws on it uncached */
	err = misc_register(&xnu86_fb_dev);
	if (err)
		return err;
	fb_registered = true;
	pr_info("xnu86: framebuffer %ux%u at %#llx (/dev/xnu86-fb)\n", fb_w, fb_h, fbmem.pa);
	return 0;
}

static struct fki_region block;		/* the kernel, its boot args and what it allocates first */
#define EXTRA_MAX	80
static struct fki_region extra[EXTRA_MAX];	/* extra_mb's pieces */
static int nextra;

static u64 host_ram_top(void)
{
	struct resource *r;
	u64 top = 0;

	for (r = iomem_resource.child; r; r = r->sibling) {
		if ((r->flags & IORESOURCE_SYSTEM_RAM) == IORESOURCE_SYSTEM_RAM &&
		    r->end + 1 > top)
			top = PAGE_ALIGN(r->end + 1);
	}
	return top;
}

/* The whole GiBs of extra_mb=, by several workers */
#define EXTRA_WORKERS	12
static atomic_t extra_next;
static int extra_whole;

static void extra_work(struct work_struct *w)
{
	int i;

	while ((i = atomic_fetch_inc(&extra_next)) < extra_whole)
		if (fki_contig_alloc_any_raw(SZ_1G, &extra[i]))
			extra[i].size = 0;
}

static u64 get_extra_whole(void)
{
	struct work_struct w[EXTRA_WORKERS];
	u64 got = 0;
	int i;

	extra_whole = min_t(int, extra_mb >> 10, EXTRA_MAX - 8);
	for (i = 0; i < EXTRA_WORKERS; i++) {
		INIT_WORK_ONSTACK(&w[i], extra_work);
		queue_work(system_unbound_wq, &w[i]);
	}
	for (i = 0; i < EXTRA_WORKERS; i++) {
		flush_work(&w[i]);
		destroy_work_on_stack(&w[i]);
	}
	for (i = 0; i < extra_whole; i++)
		if (extra[i].size) {
			extra[nextra++] = extra[i];
			got += SZ_1G;
		}
	return got;
}

/* extra_mb= in chunks of 1 GiB down to 32 MiB: those Linux can give at once */
static int get_extra(void)
{
	u64 want = (u64)extra_mb << 20, got = get_extra_whole();
	unsigned long chunk = SZ_1G;

	while (got < want && nextra < EXTRA_MAX) {
		unsigned long size = chunk;

		while (size / 2 >= want - got && size > SZ_32M)
			size /= 2;
		if (fki_contig_alloc_any_raw(size, &extra[nextra])) {
			if (chunk == SZ_32M)
				break;
			chunk /= 2;
			continue;
		}
		got += extra[nextra++].size;
	}
	if (want)
		pr_info("xnu86: %llu MiB more for XNU in %d piece(s)%s\n", got >> 20, nextra,
			got < want ? ", less than extra_mb= (Linux had no more in long enough runs)" : "");
	return 0;
}
#define MAX_XNU_CPUS	16

struct xnu_vcpu {
	unsigned int idx;		/* XNU logical CPU number 0..active_ncpus-1 */
	int lcpu;			/* Linux CPU id */
	struct fxk_cpu *c;
	struct page *kstack, *xsave, *nmi_stack;
	unsigned int xsave_order;
	void *thread;
	struct task_struct *task;
	struct completion start_comp;
	struct hrtimer timer;
	struct irq_work kick_work;
	call_single_data_t ipi_csd[MAX_XNU_CPUS];	/* [dst]: owned exclusively by this sender vCPU */
	call_single_data_t kick_csd;
	int in_world;
	int start_ready;
	int start_spinning;
	int idling;
	int bail_request;
	int bail_taken;
	atomic_t nmi_ours;
	u64 nmi_cr3, nmi_ip;
	u64 hr_late_tsc;
	long result;
};

static unsigned int active_ncpus = 1;
unsigned int xnu86_ncpus = 1;
struct fxk_cpu *xnu86_cpus[MAX_XNU_CPUS];
static struct xnu_vcpu vcpus[MAX_XNU_CPUS];
static struct xnu_vcpu *vcpu_by_lcpu[FXK_MAX_LCPUS];
static int wd_cpu;
static volatile int stop_all;
static atomic_t aps_ready = ATOMIC_INIT(0);
static DEFINE_RAW_SPINLOCK(prof_lock);

static gate_desc *idt;
static u64 *pml4, *pdpt511, *pd511, *pdpt0, *pd0, *pdpt_w, *pd_w, *pt_w;
static const u64 *linux_pdpt[2];	/* Linux's second-level tables of slots 510 and 511 */
static long result = -EINPROGRESS;

void xnu86_up_log(void *p);
void xnu86_host_puts(const char *line);
void xnu86_host_stop(unsigned long long code) __attribute__((noreturn));
void xnu86_bail(void);
void xnu86_host_set_timer(unsigned long long tsc_deadline);
void xnu86_host_send_ipi(unsigned int cpu, unsigned int icr);
void xnu86_host_set_syscall(unsigned long long entry);
unsigned int xnu86_host_cpu_id(void);
void xnu86_host_set_kernel_gs(unsigned long long gs);
void xnu86_host_set_fault_stack(unsigned long long stack_top);
void xnu86_host_start_cpu(unsigned int cpu_num, unsigned long long entry, unsigned long long arg,
			  unsigned long long cr3);

/* The window words XNU's user-boundary code uses (xnulinux_x86_host.h) are fxk's */
static_assert(XNULINUX_X86_WIN_VA == FXK_PCPU_VA);
static_assert(XNULINUX_X86_WIN_LINUX_GS_OFF == FXK_C_LINUX_GS);
static_assert(XNULINUX_X86_WIN_KERNEL_GS_OFF == FXK_C_FOR_GS);
static_assert(XNULINUX_X86_WIN_LINUX_GS == FXK_PCPU_VA + FXK_C_LINUX_GS);
static_assert(XNULINUX_X86_WIN_KERNEL_GS == FXK_PCPU_VA + FXK_C_FOR_GS);
static_assert(XNULINUX_X86_WIN_SCRATCH == FXK_PCPU_VA + FXK_C_SCRATCH);
static_assert(offsetof(struct fxk_cpu, stop) == FXK_C_STOP);
long long xnu86_host_disk_io(int op, unsigned long long length, unsigned long long offset);
long long xnu86_host_call(unsigned long long len, unsigned long long max);
long long xnu86_host_net_send(unsigned long long length);
long long xnu86_host_net_recv(void);
void xnu86_up_net_send(void *p);
void xnu86_up_net_recv(void *p);
long long xnu86_host_chan(int op, unsigned int channel, unsigned long long length);
void xnu86_up_chan(void *p);
void xnu86_up_disk(void *p);
void xnu86_up_hostcall(void *p);
void xnu86_up_timer(void *p);
void xnu86_up_idle(void *p);
void xnu86_up_ipi(void *p);
void xnu86_up_start_cpu(void *p);
void xnu86_up_sync_cpu(void *p);
void xnu86_host_idle(void);
long xnu86_enter(struct fxk_cpu *c);

/* ---- called in Linux's world ---- */

/* The disk: the file, and the buffer both worlds see that XNU's requests move data through (host.disk_io) */
#define DISK_BOUNCE	(1 << 20)	/* of one slot */
#define DISK_SLOTS	8
#define DISK_FLUSH	DISK_SLOTS	/* disk_req[]'s last: flushes */
static struct file *disk_file;
static void *disk_bounce;
#define HC_BOUNCE	((8UL << 20) + 4096)
static void *hc_bounce;		/* host calls: the request, then the reply */

/* how much XNU's run waited on its disk: requests, bytes and time per kind (read, write, flush), for the run's summary */
static u64 disk_n[3], disk_bytes[3], disk_ns[3], disk_max_ns[3];
static DEFINE_SPINLOCK(disk_count_lock);
static u64 disk_sync_calls, disk_sync_max_ns;	/* those that stopped XNU's CPU meanwhile, and the longest */

static uint disk_test_ms;
module_param(disk_test_ms, uint, 0444);
MODULE_PARM_DESC(disk_test_ms, "for tests: every 100th disk request takes this much longer (ms; default 0)");

static long xnu86_disk_do(int op, unsigned int slot, u64 len, loff_t pos)
{
	void *buf = disk_bounce + slot * DISK_BOUNCE;
	static atomic_t count = ATOMIC_INIT(0);
	u64 t0 = ktime_get_ns(), ns;
	long r;

	if (disk_test_ms && atomic_inc_return(&count) % 100 == 0)
		fki_msleep(disk_test_ms);
	switch (op) {
	case 0:
		r = kernel_read(disk_file, buf, len, &pos);
		break;
	case 1:
		r = kernel_write(disk_file, buf, len, &pos);
		break;
	case 2:
		r = vfs_fsync(disk_file, 0);
		break;
	default:
		return -EINVAL;
	}
	ns = ktime_get_ns() - t0;
	spin_lock(&disk_count_lock);
	disk_n[op]++;
	disk_bytes[op] += r > 0 && op < 2 ? r : 0;
	disk_ns[op] += ns;
	disk_max_ns[op] = max(disk_max_ns[op], ns);
	spin_unlock(&disk_count_lock);
	if (ns > 200 * NSEC_PER_MSEC)
		pr_info("xnu86: a slow disk request: op %d, %llu bytes, %llu ms\n", op, len, ns / NSEC_PER_MSEC);
	return r;
}

/*
 * A request that does not stop XNU's CPU: disk_io(8 + op) hands it to a thread on a CPU XNU does not have, and
 * disk_io(16) (reads and writes) or disk_io(17) (flushes) says how it went, -EINPROGRESS until it is done. One for each
 * slot at a time, and one flush (XNU's locks). An XNU CPU that waits for the disk in Linux's world takes no interrupts of XNU's, and
 * XNU panics when one does not answer another within a quarter of a second.
 */
static struct disk_req {
	struct kthread_work work;
	struct kthread_worker *worker;
	int op, busy;
	u64 len;
	loff_t off;
	long ret;
} disk_req[DISK_SLOTS + 1];

static void xnu86_disk_work(struct kthread_work *w)
{
	struct disk_req *q = container_of(w, struct disk_req, work);

	q->ret = xnu86_disk_do(q->op, q->op == 2 ? 0 : q - disk_req, q->len, q->off);
	smp_store_release(&q->busy, 0);
}

/*
 * A host call that does not stop XNU's CPU, as the disk's: hostcall(XNULINUX_X86_HC_START | len, max) hands it to a
 * thread, hostcall(XNULINUX_X86_HC_POLL, 0) is its result, -EINPROGRESS until then. The GPU's service takes as long as
 * the GPU's driver does: one call of 0.4 s was seen, and XNU's panic for the CPU that waited for it.
 */
static struct hc_req {
	struct kthread_work work;
	struct kthread_worker *worker;
	int busy;
	u64 len, max;
	long ret;
} hc_req;

static void xnu86_hc_work(struct kthread_work *w);

static void xnu86_disk_workers_stop(void)
{
	int i;

	if (hc_req.worker)
		kthread_destroy_worker(hc_req.worker);
	hc_req.worker = NULL;

	for (i = 0; i <= DISK_SLOTS; i++) {
		if (disk_req[i].worker)
			kthread_destroy_worker(disk_req[i].worker);	/* finishes what it has */
		disk_req[i].worker = NULL;
	}
}

/*
 * Keeps a new worker off XNU's CPUs. Since Linux 6.14 a thread that starts is given the CPUs it prefers, all of them when
 * none were named: set_cpus_allowed_ptr() before that is undone.
 */
static void xnu86_worker_cpus(struct kthread_worker *k, const struct cpumask *spare)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
	int err = kthread_affine_preferred(k->task, spare);
#else
	int err = set_cpus_allowed_ptr(k->task, spare);
#endif

	if (err)
		pr_warn("xnu86: %s may run on XNU's CPUs: %d\n", k->task->comm, err);
}

/* Without them (no CPU to spare, or an error) XNU's requests are served as before, its CPU stopped */
static void xnu86_disk_workers_start(void)
{
	static cpumask_t spare;
	unsigned int i;

	cpumask_copy(&spare, cpu_online_mask);
	for (i = 0; i < active_ncpus; i++)
		cpumask_clear_cpu(vcpus[i].lcpu, &spare);
	if (cpumask_empty(&spare))
		return;
	for (i = 0; i <= DISK_SLOTS; i++) {
		struct kthread_worker *k = kthread_create_worker(0, "xnu86-disk%u", i);

		if (IS_ERR(k)) {
			xnu86_disk_workers_stop();
			return;
		}
		xnu86_worker_cpus(k, &spare);
		kthread_init_work(&disk_req[i].work, xnu86_disk_work);
		disk_req[i].busy = 0;
		disk_req[i].worker = k;
	}
	if (hc_bounce) {
		struct kthread_worker *k = kthread_create_worker(0, "xnu86-hostcall");

		if (IS_ERR(k))
			return;
		xnu86_worker_cpus(k, &spare);
		kthread_init_work(&hc_req.work, xnu86_hc_work);
		hc_req.busy = 0;
		hc_req.worker = k;
	}
}

static void xnu86_disk_body(void *p)
{
	struct fxk_cpu *c = p;
	u64 t0 = ktime_get_ns();
	long r;

	/* with interrupts and preemption on, as a sleeping I/O needs (fki_yield's way: the thread stays on this CPU) */
	local_irq_enable();
	preempt_enable();
	r = xnu86_disk_do(c->disk_op & 0xff, c->disk_op >> XNULINUX_X86_DISK_SLOT_SHIFT, c->disk_len, c->disk_off);
	preempt_disable();
	local_irq_disable();
	c->disk_ret = r;
	disk_sync_calls++;
	disk_sync_max_ns = max(disk_sync_max_ns, ktime_get_ns() - t0);
}

/* XNU's disk request (xnu86_host_disk_io in xnu86_foreign.c), in Linux's world */
void xnu86_up_disk(void *p)
{
	struct fxk_cpu *c = p;
	unsigned int op = c->disk_op & 0xff, slot = c->disk_op >> XNULINUX_X86_DISK_SLOT_SHIFT;

	if (!disk_file || c->disk_len > DISK_BOUNCE || slot >= DISK_SLOTS) {
		c->disk_ret = -EINVAL;
		return;
	}
	if (op >= 8) {
		bool poll = op >= 16;
		struct disk_req *q = &disk_req[op == 17 || op == 10 ? DISK_FLUSH : slot];

		if (!q->worker || op > 17 || (!poll && op > 10)) {
			c->disk_ret = -EINVAL;
		} else if (smp_load_acquire(&q->busy)) {
			c->disk_ret = poll ? -EINPROGRESS : -EBUSY;
		} else if (poll) {
			c->disk_ret = q->ret;
		} else {
			q->op = op - 8;
			q->len = c->disk_len;
			q->off = c->disk_off;
			q->busy = 1;
			kthread_queue_work(q->worker, &q->work);
			c->disk_ret = 0;
		}
		return;
	}
	fki_linux_runs_ext(xnu86_disk_body, c);
}

/* Host calls (fki_hostcall, /dev/xnu-hostcall): buffer mapped in both worlds, served by xnudrmd */
static u64 hc_calls, hc_ns, hc_max_ns;

static void xnu86_hc_count(u64 t0)
{
	u64 ns = ktime_get_ns() - t0;

	hc_calls++;
	hc_ns += ns;
	hc_max_ns = max(hc_max_ns, ns);
	if (ns > NSEC_PER_SEC)
		pr_info("xnu86: a hostcall took %llu ms\n", ns / NSEC_PER_MSEC);
}

static void xnu86_hc_work(struct kthread_work *w)
{
	u64 t0 = ktime_get_ns();

	hc_req.ret = fki_hostcall_thread(hc_bounce, hc_req.len, hc_bounce, hc_req.max);
	xnu86_hc_count(t0);
	smp_store_release(&hc_req.busy, 0);
}

void xnu86_up_hostcall(void *p)
{
	struct fxk_cpu *c = p;
	u64 t0 = ktime_get_ns(), len = c->hc_len & ~XNULINUX_X86_HC_START;

	if (c->hc_len == XNULINUX_X86_HC_POLL) {
		c->hc_ret = !hc_req.worker ? -EINVAL : smp_load_acquire(&hc_req.busy) ? -EINPROGRESS : hc_req.ret;
		return;
	}
	if (c->hc_len & XNULINUX_X86_HC_START) {
		if (!hc_req.worker || len > HC_BOUNCE || c->hc_max > HC_BOUNCE) {
			c->hc_ret = -EINVAL;
		} else if (smp_load_acquire(&hc_req.busy)) {
			c->hc_ret = -EBUSY;
		} else {
			hc_req.len = len;
			hc_req.max = c->hc_max;
			hc_req.busy = 1;
			kthread_queue_work(hc_req.worker, &hc_req.work);
			c->hc_ret = 0;
		}
		return;
	}
	if (!hc_bounce || c->hc_len > HC_BOUNCE || c->hc_max > HC_BOUNCE) {
		c->hc_ret = -EINVAL;
		return;
	}
	c->hc_ret = fki_hostcall(hc_bounce, c->hc_len, hc_bounce, c->hc_max);
	xnu86_hc_count(t0);
}

/* The Ethernet link (fki's netdev xnu0): a page each way, mapped in both worlds */
#define NET_BOUNCE	PAGE_SIZE
static void *net_bounce;	/* to Linux, then from Linux */
static atomic64_t net_tx_frames, net_rx_frames;

void xnu86_up_net_send(void *p)
{
	struct fxk_cpu *c = p;

	c->net_ret = net_bounce && c->net_len <= NET_BOUNCE ? fki_net_send(net_bounce, c->net_len) : -EINVAL;
	if (c->net_ret > 0)
		atomic64_inc(&net_tx_frames);
}

void xnu86_up_net_recv(void *p)
{
	struct fxk_cpu *c = p;

	c->net_ret = net_bounce ? fki_net_recv(net_bounce + NET_BOUNCE, NET_BOUNCE) : -EINVAL;
	if (c->net_ret > 0)
		atomic64_inc(&net_rx_frames);
}

/* Byte channels (fki_chan_*) */
#define CHAN_BOUNCE	(64UL << 10)
static void *chan_bounce;

void xnu86_up_chan(void *p)
{
	struct fxk_cpu *c = p;
	unsigned long in, out;

	c->chan_ret = -EINVAL;
	if (!chan_bounce || c->chan_len > CHAN_BOUNCE)
		return;
	switch (c->chan_op) {
	case 0:
		c->chan_ret = fki_chan_open(c->chan_nr);
		break;
	case 1:
		fki_chan_close(c->chan_nr);
		c->chan_ret = 0;
		break;
	case 2:
		c->chan_ret = fki_chan_read(c->chan_nr, chan_bounce, c->chan_len);
		break;
	case 3:
		c->chan_ret = fki_chan_write(c->chan_nr, chan_bounce, c->chan_len);
		break;
	case 4:
		in = fki_chan_state(c->chan_nr, &in, &out);
		c->chan_ret = (in & FKI_CHAN_OPEN ? 1 : 0) | (in & FKI_CHAN_HUP ? 2 : 0);
		break;
	}
}

void xnu86_up_log(void *p)
{
	pr_info("xnu: %s\n", ((struct fxk_cpu *)p)->logbuf);
}

/*
 * XNU's local APIC timer (a TSC deadline, xnu86_host_set_timer): due, it is delivered on the way back from the next
 * interrupt Linux takes on XNU's CPU while XNU runs its user code or its kernel with interrupts on (fxk_world.S jumps to
 * XNU's handler for vector 0xdd). An hrtimer pinned to that CPU is that interrupt: XNU's set_timer arms it (an upcall)
 * when its deadline is earlier than the one the hrtimer has, and the way back from an interrupt arms it again when it
 * is not pending for the current deadline. Linux's own tick does not come on a CPU that runs one task with nohz_full,
 * or on Fedora's kernel on the Razer while XNU runs: without the upcall XNU's timer waited for some other interrupt.
 */
#define XNU_TIMER_VECTOR	0xdd	/* LAPIC_DEFAULT_INTERRUPT_BASE + LAPIC_TIMER_INTERRUPT */

static u64 xnu_vectors[256];	/* XNU's handlers, by vector (filled in by XNU: hosted_idt_load) */
static u64 xnu_timer_user;	/* deliveries into XNU's user mode */
static u64 xnu_timer_late;	/* deliveries more than a millisecond after the deadline */
static u64 xnu_ipi_delivered;	/* XNU IPIs injected into target CPUs */

static inline bool xnu86_has_pending_ipi(struct fxk_cpu *c)
{
	return (READ_ONCE(c->pending_ipis[0]) | READ_ONCE(c->pending_ipis[1]) |
		READ_ONCE(c->pending_ipis[2]) | READ_ONCE(c->pending_ipis[3])) != 0;
}

static int xnu86_pop_pending_ipi(struct fxk_cpu *c)
{
	int w;

	for (w = 3; w >= 0; w--) {
		u64 mask = READ_ONCE(c->pending_ipis[w]);

		while (mask) {
			int bit = __fls(mask);
			u64 bitmask = 1ULL << bit;
			u64 old = atomic64_fetch_andnot(bitmask, (atomic64_t *)&c->pending_ipis[w]);

			if (old & bitmask)
				return (w << 6) | bit;
			mask = READ_ONCE(c->pending_ipis[w]);
		}
	}
	return -1;
}

/*
 * How long until XNU's deadline, for the hrtimer, at most 100 ms: the hrtimer then comes at least ten times a second
 * while XNU has a deadline, and its handler looks again, so no way of missing a deadline lasts.
 */
static bool fix_deadline = true;
module_param(fix_deadline, bool, 0444);
MODULE_PARM_DESC(fix_deadline, "arm the local APIC's TSC deadline for XNU's timer when Linux has not (default on)");

static u64 xnu86_timer_ns(u64 deadline)
{
	u64 now = rdtsc();

	if (deadline <= now)
		return 1;
	return mul_u64_u32_div(min(deadline - now, (u64)tsc_khz * 100), 1000000, tsc_khz) + 1;
}

/* In Linux's world, interrupts off: the hrtimer for XNU's deadline (c->timer_armed says which, 0 for none) */
/*
 * The local APIC's TSC deadline after an hrtimer was started for XNU (Linux's world, XNU's CPU, interrupts off).
 * On the Razer it read 0, nothing armed, in 97 % of the samples right after hrtimer_start for a deadline ~2 ms ahead
 * (the LVT in TSC-deadline mode, unmasked, nothing in service): Linux took the hardware as armed for an earlier
 * event whose interrupt never came, so it did not program it again, and XNU's tick waited for some other interrupt.
 * When it is not armed by the time asked (with 100 us to spare), it is armed here for it: the interrupt that comes
 * is Linux's timer interrupt as any, hrtimer_interrupt runs the hrtimers due and programs the next event itself.
 * (QEMU's Linux runs its local APIC timer in one-shot mode, where none of this is seen.)
 */
static u64 tsc_dl_forced, tsc_dl_checks;

static void xnu86_ensure_deadline(u64 deadline)
{
	u64 cur = 0;

	if (!deadline || !this_cpu_has(X86_FEATURE_TSC_DEADLINE_TIMER) ||
	    (apic->read(APIC_LVTT) & (APIC_LVT_TIMER_TSCDEADLINE | APIC_LVT_MASKED)) != APIC_LVT_TIMER_TSCDEADLINE)
		return;
	tsc_dl_checks++;
	rdmsrq_safe(MSR_IA32_TSC_DEADLINE, &cur);
	if (cur && cur <= deadline + tsc_khz / 10)
		return;
	tsc_dl_forced++;
	wrmsrq(MSR_IA32_TSC_DEADLINE, deadline);
}

static void xnu86_arm_timer(struct fxk_cpu *c, u64 deadline)
{
	struct xnu_vcpu *v = &vcpus[c->xnu_cpu];

	c->timer_armed = deadline;
	hrtimer_start(&v->timer, ktime_add_ns(ktime_get(), xnu86_timer_ns(deadline)), HRTIMER_MODE_ABS_PINNED_HARD);
	if (fix_deadline)
		xnu86_ensure_deadline(deadline);
}

/* XNU's set_timer, through an upcall (xnu86_foreign.c) */
/*
 * A profile of XNU's CPU from its interrupts (each one Linux takes while XNU runs says where XNU was: its user mode or
 * its kernel, and where), and of how late the hrtimer's interrupt came: one that comes over a millisecond after its
 * expiry found the CPU unable to take it, mostly XNU with its interrupts off, and the place XNU was when it came is
 * just after where XNU turned them on again. Every 10 s a line of the counts; at the end of the run both kinds of
 * place, most seen first. (Sampling by NMI froze QEMU's guest: an NMI can land anywhere in the world switch.)
 *
 * The watchdog's own NMIs are counted (v->nmi_ours), so the handler claims exactly those and Linux does not report them
 * as unknown ("Dazed and confused") when they land in Linux's world.
 */
static struct {
	u64 user, kernel, late1, late10, late100;
} prof, prof_last;
#define PROF_N 1024
static u64 prof_ip[PROF_N], late_ip[PROF_N];
static u32 prof_hits[PROF_N], late_hits[PROF_N];

static void prof_add(u64 *ips, u32 *hits, u64 ip)
{
	unsigned int i = hash_64(ip, 10), n;

	if (!raw_spin_trylock(&prof_lock))
		return;
	for (n = 0; n < 16; n++, i = (i + 1) & (PROF_N - 1)) {
		if (ips[i] == ip || !ips[i]) {
			ips[i] = ip;
			hits[i]++;
			break;
		}
	}
	raw_spin_unlock(&prof_lock);
}

static void xnu86_nmi_send(struct xnu_vcpu *v)
{
	atomic_inc(&v->nmi_ours);
	apic->send_IPI(v->lcpu, NMI_VECTOR);
}

static void prof_top(const char *what, u64 *ips, u32 *hits)
{
	unsigned int k, i, best;

	pr_info("xnu86: %s:\n", what);
	for (k = 0; k < 20; k++) {
		for (best = PROF_N, i = 0; i < PROF_N; i++)
			if (ips[i] && hits[i] && (best == PROF_N || hits[i] > hits[best]))
				best = i;
		if (best == PROF_N)
			break;
		pr_info("xnu86:   %#llx %u\n", ips[best], hits[best]);
		hits[best] = 0;
	}
}

/* the run's end */
static void prof_report(void)
{
	pr_info("xnu86: profile of the run: interrupts in XNU's user mode %llu, in its kernel %llu; the hrtimer over 1 ms late %llu times (over 10 ms %llu, over 100 ms %llu)\n",
		prof.user, prof.kernel, prof.late1, prof.late10, prof.late100);
	prof_top("XNU's kernel where interrupts found it, most first", prof_ip, prof_hits);
	prof_top("XNU where a late hrtimer's interrupt found it (just after interrupts went on again), most first", late_ip, late_hits);
}

/*
 * What XNU's timer does, for a line every 10 s while XNU runs (xnu86_watchdog): how far ahead XNU asks, how often
 * the hrtimer comes and in which case, and how late the ticks are delivered.
 */
static struct {
	u64 upcalls, ahead_us;		/* set_timer's upcalls, and the sum of how far ahead their deadlines were (us) */
	u64 fn, fn_due, fn_early, fn_none;	/* the hrtimer's handler: in all, deadline due, not yet due, no deadline */
	u64 masked;			/* an interrupt in XNU's kernel with its interrupts off and the deadline due */
	u64 late[5];			/* deliveries by lateness: <0.1 ms, <1 ms, <10 ms, <100 ms, more */
	u64 sets;			/* XNU's set_timer calls (c->timer_sets), copied when a line is written */
	u64 idles, idle_us;		/* XNU's idle calls, and the time Linux waited in them (us) */
	u64 idle_ipi, idle_due;		/* of them: did not wait, an IPI pending or the deadline past */
	u64 idle_len[4];		/* the waits by length: <5 us, <50 us, <500 us, more */
	u64 idle_end[3];		/* what ended them: an IPI, the deadline, neither */
	u64 idle_lost;			/* the interrupt that ends the idle did not arrive within 20 us */
	/*
	 * The local APIC as XNU's CPU has it, every 16th timer upcall (Linux's world, interrupts off, just after the
	 * hrtimer is armed): samples; with a vector in service (none should be, between interrupts); with the timer's LVT
	 * masked; with no TSC deadline armed; with the TSC deadline more than 1 ms past the one just asked for; with the
	 * processor priority above 0.
	 */
	u64 apic_n, apic_isr, apic_masked, apic_nodl, apic_dl_far, apic_ppr;
} ts, ts_last;
static u32 apic_isr_seen[8];	/* the vectors seen in service, OR-ed */
static u32 apic_lvtt_seen, apic_lvtpc_seen, apic_ppr_seen;

/* see ts.apic_*: in Linux's world on XNU's CPU, interrupts off */
static void xnu86_apic_sample(u64 deadline)
{
	u64 dl = 0;
	u32 isr_any = 0, lvtt, ppr;
	int i;

	ts.apic_n++;
	for (i = 0; i < 8; i++) {
		u32 v = apic->read(APIC_ISR + i * 0x10);

		apic_isr_seen[i] |= v;
		isr_any |= v;
	}
	lvtt = apic->read(APIC_LVTT);
	apic_lvtpc_seen = apic->read(APIC_LVTPC);
	ppr = apic->read(APIC_PROCPRI);
	apic_lvtt_seen = lvtt;
	apic_ppr_seen |= ppr;
	if (this_cpu_has(X86_FEATURE_TSC_DEADLINE_TIMER))
		rdmsrq_safe(MSR_IA32_TSC_DEADLINE, &dl);
	ts.apic_isr += !!isr_any;
	/*
	 * A vector in service here is stuck: between interrupts, in an upcall from XNU, Linux is in no handler. One that
	 * never had its EOI blocks every interrupt of its priority class and below, the local APIC timer's (0xec) among
	 * them; an EOI ends the highest in service.
	 */
	if (isr_any)
		apic->eoi();
	ts.apic_masked += !!(lvtt & APIC_LVT_MASKED);
	ts.apic_nodl += !dl;
	ts.apic_dl_far += dl && deadline && dl > deadline + tsc_khz;
	ts.apic_ppr += !!ppr;
}

/*
 * XNU's idle (host.idle, from machine_idle in place of its sti; hlt): Linux waits with its own idle until XNU's timer
 * deadline, at most 100 ms, and when the deadline is due comes back with an interrupt pending (a self-IPI, irq_work's),
 * which XNU takes at once with interrupts on: fxk_after_irq then delivers XNU's tick. On the Razer XNU's hlt was woken
 * by the local APIC timer late or not at all (12 ticks a second where XNU asked for hundreds). idle=0: XNU halts.
 */
static bool idle = true;
module_param(idle, bool, 0444);
MODULE_PARM_DESC(idle, "XNU's idle waits in Linux (default on); 0: XNU halts in its own world");

static void xnu86_kick_fn(struct irq_work *w)
{
}

static void xnu86_ipi_csd_fn(void *unused)
{
}

static void xnu86_kick_vcpu_ipi(struct xnu_vcpu *src, struct xnu_vcpu *tv)
{
	smp_mb();
	if (!READ_ONCE(tv->in_world))
		return;
	if (READ_ONCE(tv->idling)) {
		struct task_struct *t = READ_ONCE(tv->task);

		if (t)
			wake_up_process(t);
	}
	smp_call_function_single_async(tv->lcpu, &src->ipi_csd[tv->idx]);
}

void xnu86_up_ipi(void *p)
{
	struct fxk_cpu *c = p;
	struct xnu_vcpu *src = &vcpus[c->xnu_cpu];
	unsigned int target = c->ipi_target;

	if (target == c->xnu_cpu) {
		irq_work_queue(&src->kick_work);
		return;
	}
	if (target < active_ncpus) {
		xnu86_kick_vcpu_ipi(src, &vcpus[target]);
	} else {
		unsigned int i;

		for (i = 0; i < active_ncpus; i++) {
			if (!xnu86_has_pending_ipi(vcpus[i].c))
				continue;
			if (i == c->xnu_cpu)
				irq_work_queue(&src->kick_work);
			else
				xnu86_kick_vcpu_ipi(src, &vcpus[i]);
		}
	}
}

void xnu86_up_start_cpu(void *p)
{
	struct fxk_cpu *c = p;
	unsigned int idx = c->start_target;

	if (idx == 0 || idx >= active_ncpus)
		return;
	vcpus[idx].c->entry = c->start_entry;
	vcpus[idx].c->entry_arg = c->start_arg;
	vcpus[idx].c->for_cr3 = c->start_cr3;
	smp_wmb();
	WRITE_ONCE(vcpus[idx].start_ready, 1);
	smp_mb();
	if (!READ_ONCE(vcpus[idx].start_spinning))
		complete(&vcpus[idx].start_comp);
}

void xnu86_up_sync_cpu(void *p)
{
	/* fxk_to_foreign syncs PER_CPU_VAR(fxk_xnu_for_gs) and TSS.IST7 on return */
}

static void xnu86_idle_body(void *p)
{
	struct fxk_cpu *c = p;
	struct xnu_vcpu *v = &vcpus[c->xnu_cpu];
	u64 deadline = READ_ONCE(c->timer_deadline), t0 = ktime_get_ns();

	local_irq_enable();
	preempt_enable();
	if (xnu86_has_pending_ipi(c)) {
		ts.idle_ipi++;
	} else if (deadline && deadline <= rdtsc()) {
		ts.idle_due++;
	} else if (!READ_ONCE(stop_all)) {
		u64 w0 = ktime_get_ns(), w;
		ktime_t t = ns_to_ktime(deadline ? xnu86_timer_ns(deadline) : 100 * NSEC_PER_MSEC);

		if (fix_deadline) {
			local_irq_disable();
			xnu86_ensure_deadline(deadline ? deadline : rdtsc() + (u64)tsc_khz * 100);
			local_irq_enable();
		}
		WRITE_ONCE(v->idling, 1);
		set_current_state(TASK_IDLE);
		smp_mb();
		if (!READ_ONCE(stop_all) && !xnu86_has_pending_ipi(c) && (!deadline || deadline > rdtsc()))
			schedule_hrtimeout_range(&t, 20 * NSEC_PER_USEC, HRTIMER_MODE_REL);
		__set_current_state(TASK_RUNNING);
		WRITE_ONCE(v->idling, 0);
		w = ktime_get_ns() - w0;
		ts.idle_len[w < 5000 ? 0 : w < 50000 ? 1 : w < 500000 ? 2 : 3]++;
		ts.idle_end[xnu86_has_pending_ipi(c) ? 0 : deadline && rdtsc() >= deadline ? 1 : 2]++;
	}
	preempt_disable();
	local_irq_disable();
	ts.idles++;
	ts.idle_us += div_u64(ktime_get_ns() - t0, 1000);
}

/*
 * The self-IPI must have reached the local APIC before XNU has the CPU back: after its idle XNU turns interrupts on for
 * two instructions only, and would miss one still on its way and idle again.
 */
static void xnu86_idle_settle(void)
{
	u64 end = rdtsc() + tsc_khz / 50;	/* 20 us: it takes about 1 */

	while (!(apic->read(APIC_IRR + IRQ_WORK_VECTOR / 32 * 0x10) & BIT(IRQ_WORK_VECTOR % 32))) {
		if (rdtsc() > end) {
			ts.idle_lost++;
			return;
		}
		cpu_relax();
	}
}

void xnu86_up_idle(void *p)
{
	struct fxk_cpu *c = p;
	u64 deadline;

	fki_linux_runs_ext(xnu86_idle_body, p);
	/*
	 * Only here, with interrupts off from now until XNU has the CPU: fki_linux_runs_ext turns them on once more after
	 * the body. An interrupt raised in the body was Linux's then, XNU idled again with its IPI or tick still pending,
	 * and its CPUs spun some 20 times for each instead of resting.
	 */
	deadline = READ_ONCE(c->timer_deadline);
	if (xnu86_has_pending_ipi(c) || (deadline && rdtsc() >= deadline)) {
		irq_work_queue(&vcpus[c->xnu_cpu].kick_work);	/* pending until XNU turns interrupts on: then fxk_after_irq delivers */
		xnu86_idle_settle();
	}
}

void xnu86_up_timer(void *p)
{
	struct fxk_cpu *c = p;
	u64 deadline = READ_ONCE(c->timer_deadline), now = rdtsc();

	ts.upcalls++;
	if (deadline > now)
		ts.ahead_us += div_u64(deadline - now, tsc_khz / 1000);
	if (deadline) {
		xnu86_arm_timer(c, deadline);
		if (c->xnu_cpu == 0 && ts.upcalls % 16 == 0)
			xnu86_apic_sample(deadline);
	}
}

static enum hrtimer_restart xnu86_timer_fn(struct hrtimer *t)
{
	struct xnu_vcpu *v = container_of(t, struct xnu_vcpu, timer);
	struct fxk_cpu *c = v->c;
	u64 deadline = READ_ONCE(c->timer_deadline);
	s64 late = ktime_to_ns(ktime_sub(ktime_get(), hrtimer_get_expires(t)));

	if (READ_ONCE(stop_all) || !READ_ONCE(v->in_world)) {
		c->timer_armed = 0;
		return HRTIMER_NORESTART;
	}
	if (late > NSEC_PER_MSEC) {
		prof.late1++;
		prof.late10 += late > 10 * NSEC_PER_MSEC;
		prof.late100 += late > 100 * NSEC_PER_MSEC;
		v->hr_late_tsc = rdtsc();
	}
	ts.fn++;
	if (!deadline) {
		ts.fn_none++;
		c->timer_armed = 0;
		return HRTIMER_NORESTART;
	}
	c->timer_armed = deadline;
	if (rdtsc() >= deadline ? (ts.fn_due++, true) : (ts.fn_early++, false))
		hrtimer_forward_now(t, ns_to_ktime(50 * NSEC_PER_USEC));
	else
		hrtimer_set_expires(t, ktime_add_ns(ktime_get(), xnu86_timer_ns(deadline)));
	return HRTIMER_RESTART;
}

void fxk_after_irq(struct fxk_cpu *c, u64 vector)
{
	struct xnu_vcpu *v = &vcpus[c->xnu_cpu];
	bool resched = need_resched();
	bool can_inject;
	u64 deadline, now;

#ifdef TIF_NEED_RESCHED_LAZY
	resched |= test_thread_flag(TIF_NEED_RESCHED_LAZY);
#endif
	c->last_vector = vector;
	if (c->fwd_cs & 3) {
		prof.user++;
	} else {
		prof.kernel++;
		prof_add(prof_ip, prof_hits, c->fwd_rip);
	}
	if (v->hr_late_tsc && rdtsc() - v->hr_late_tsc < (u64)tsc_khz / 10) {
		prof_add(late_ip, late_hits, (c->fwd_cs & 3) ? 1 : c->fwd_rip);	/* 0x1: its user mode */
		v->hr_late_tsc = 0;
	}
	if (resched)
		fki_yield();

	can_inject = (c->fwd_cs & 3) || (c->fwd_rflags & X86_EFLAGS_IF);

	/* Deliver pending inter-processor interrupts first */
	if (xnu86_has_pending_ipi(c)) {
		if (can_inject) {
			int vec = xnu86_pop_pending_ipi(c);

			if (vec >= 0 && xnu_vectors[vec]) {
				c->inject = xnu_vectors[vec];
				xnu_ipi_delivered++;
				deadline = READ_ONCE(c->timer_deadline);
				if (xnu86_has_pending_ipi(c) || (deadline && rdtsc() >= deadline))
					irq_work_queue(&v->kick_work);
				return;
			}
		} else {
			/* Pending in APIC IRR: fires immediately when XNU executes sti */
			irq_work_queue(&v->kick_work);
		}
	}

	deadline = READ_ONCE(c->timer_deadline);
	if (!deadline || !xnu_vectors[XNU_TIMER_VECTOR])
		return;
	now = rdtsc();
	if (now >= deadline) {
		if (can_inject) {
			c->timer_deadline = 0;		/* one-shot, as the TSC deadline */
			c->timer_armed = 0;
			c->inject = xnu_vectors[XNU_TIMER_VECTOR];
			c->timer_fired++;
			xnu_timer_user += c->fwd_cs & 3 ? 1 : 0;
			xnu_timer_late += now - deadline > (u64)tsc_khz ? 1 : 0;
			ts.late[now - deadline < tsc_khz / 10 ? 0 : now - deadline < tsc_khz ? 1 :
				now - deadline < (u64)tsc_khz * 10 ? 2 : now - deadline < (u64)tsc_khz * 100 ? 3 : 4]++;
		} else {
			ts.masked++;
			irq_work_queue(&v->kick_work);
		}
		return;
	}
	if (deadline != c->timer_armed || !hrtimer_is_queued(&v->timer))
		xnu86_arm_timer(c, deadline);	/* a new deadline, or the hrtimer came a little early */
}

/* ---- the device tree XNU's platform expert reads (pexpert/pexpert/device_tree.h's flattened form) ---- */

static u8 *dt_prop(u8 *p, const char *name, const void *value, u32 len)
{
	memset(p, 0, 32);
	strscpy((char *)p, name, 32);
	*(u32 *)(p + 32) = len;
	memcpy(p + 36, value, len);
	memset(p + 36 + len, 0, ALIGN(len, 4) - len);
	return p + 36 + ALIGN(len, 4);
}

static u8 *dt_node(u8 *p, u32 nprops, u32 nchildren)
{
	((u32 *)p)[0] = nprops;
	((u32 *)p)[1] = nchildren;
	return p + 8;
}

/*
 * / (its model: AMFI and others look for it, as on a Mac whose platform expert sets it), /chosen (a random seed, the
 * time of day for XnuPlatform's clock, NVRAM's bank and empty image, the input ring), /efi/platform
 * (the bus and TSC frequencies, the system UUID), /product, and /options (where IODTNVRAM keeps NVRAM variables; with
 * options=0 XnuPlatform adds it, after AppleImage4 has started): what Intel XNU looks up early. Nothing is kept across
 * runs yet.
 */
static u8 nvram_image[0x10000];

/* A CHRP partition header: 16 bytes, its length in 16-byte blocks, its checksum over signature, length and name */
static void nvram_chrp(u8 *h, u8 sig, u32 len, const char *name)
{
	u32 sum = sig, i;

	h[0] = sig;
	*(u16 *)(h + 2) = len / 16;
	memset(h + 4, 0, 12);
	memcpy(h + 4, name, strlen(name));
	for (i = 2; i < 16; i++)
		sum += h[i];
	while (sum > 0xff)
		sum = (sum & 0xff) + (sum >> 8);
	h[1] = sum;
}

/*
 * NVRAM's image as a Mac's firmware would hand it over, empty (IONVRAMCHRPHandler, version 1): the Apple header
 * ("nvram", with an Adler-32 of all that follows its generation), a "system" and a "common" partition. A blank image
 * fails its checks and IODTNVRAM goes on without one, to a fault.
 */
static void nvram_format(void)
{
	u8 *b = nvram_image;
	u32 lo = 1, hi = 0, i;

	memset(b, 0, sizeof(nvram_image));
	nvram_chrp(b, 0x5a, 0x20, "nvram");
	*(u32 *)(b + 0x14) = 1;					/* generation */
	nvram_chrp(b + 0x20, 0x70, 0x2000 - 0x20, "system");
	nvram_chrp(b + 0x2000, 0x70, sizeof(nvram_image) - 0x2000, "common");
	for (i = 0x14; i < sizeof(nvram_image); i++) {
		lo = (lo + b[i]) % 65521;
		hi = (hi + lo) % 65521;
	}
	*(u32 *)(b + 0x10) = hi << 16 | lo;			/* adler */
}

/*
 * /chosen/xnulinux-nvram: NVRAM variables of one GUID ("guid") that XnuPlatform sets in IODTNVRAM, as a booter sets them
 * in the firmware's store. A device tree property's name has 31 characters at most, a GUID-qualified variable's more;
 * and the CHRP image IODTNVRAM reads here keeps Apple's own GUID only.
 */
static u8 *dt_img4_nvram(u8 *p)
{
	static const char digest[16] = "sha2-384";
	bool legacy = img4.bord == 0xf0 && img4.chip == 0x8012;
	u8 cepo = img4.cepo, zero = 0;

	p = dt_node(p, 14 + legacy, 0);
	p = dt_prop(p, "name", "xnulinux-nvram", 15);
	p = dt_prop(p, "guid", IMG4_GUID, sizeof(IMG4_GUID));
	p = dt_prop(p, "ApECID", &img4.ecid, 8);
	p = dt_prop(p, "ApChipID", &img4.chip, 4);
	p = dt_prop(p, "ApBoardID", &img4.bord, 4);
	p = dt_prop(p, "ApSecurityDomain", &img4.sdom, 4);
	p = dt_prop(p, "CertificateEpoch", &cepo, 1);
	p = dt_prop(p, "ApProductionStatus", &img4.mpro, 1);
	p = dt_prop(p, "ApSecurityMode", &img4.msec, 1);
	p = dt_prop(p, "EffectiveProductionStatus", &img4.epro, 1);
	p = dt_prop(p, "EffectiveSecurityMode", &img4.esec, 1);
	p = dt_prop(p, "InternalUseOnlyUnit", &img4.iuob, 1);
	p = dt_prop(p, "MixNMatchPreventionStatus", &zero, 1);
	p = dt_prop(p, "CryptoDigestMethod", digest, sizeof(digest));
	if (legacy)
		p = dt_prop(p, "HardwareModel", "x86legacyap", 12);
	return p;
}

static u32 build_dt(u8 *p)
{
	static const u32 nvram_size = sizeof(nvram_image), one = 1, zero = 0;
	u8 *start = p, seed[64];
	u64 fsb = 100000000ULL, tsc = fki_counter_frequency();
	struct timespec64 now;
	u64 utc[2];

	get_random_bytes(seed, sizeof(seed));
	ktime_get_real_ts64(&now);
	utc[0] = now.tv_sec;
	utc[1] = now.tv_nsec;
	p = dt_node(p, 3, 3 + !!dt_options);
	p = dt_prop(p, "name", "device-tree", 12);
	p = dt_prop(p, "compatible", "xnulinux,x86_64", 16);
	p = dt_prop(p, "model", model, strlen(model) + 1);
	{
		const char *pre = *preboot_uuid ? preboot_uuid : boot_uuid;

		char rm[160];

		snprintf(rm, sizeof(rm), "<dict><key>IOProviderClass</key><string>IOService</string>"
			 "<key>BSD Name</key><string>%s</string></dict>", root);
		p = dt_node(p, 7 + !!*boot_uuid + !!*pre + !!*root + !!*root_snapshot,
			    img4.set + !!files_size + !!*gpu_model + !!*gpu_dgpu_model + 1);
		p = dt_prop(p, "name", "chosen", 7);
		if (*root)
			p = dt_prop(p, "root-matching", rm, strlen(rm) + 1);
		if (*root_snapshot)
			p = dt_prop(p, "root-snapshot-name", root_snapshot, strlen(root_snapshot) + 1);
		if (*boot_uuid)
			p = dt_prop(p, "boot-uuid", boot_uuid, 37);
		if (*pre)
			p = dt_prop(p, "apfs-preboot-uuid", pre, 37);
	}
	p = dt_prop(p, "random-seed", seed, sizeof(seed));
	p = dt_prop(p, "xnulinux,utc", utc, sizeof(utc));	/* seconds, nanoseconds */
	/* NVRAM as a booter hands it over (IODTNVRAM): one bank, an empty CHRP store, kept in memory only */
	p = dt_prop(p, "nvram-bank-size", &nvram_size, 4);
	p = dt_prop(p, "nvram-bank-count", &one, 4);
	p = dt_prop(p, "nvram-current-bank", &zero, 4);
	nvram_format();
	p = dt_prop(p, "nvram-proxy-data", nvram_image, sizeof(nvram_image));
	if (img4.set)
		p = dt_img4_nvram(p);
	{
		u64 ring = virt_to_phys(hid_ring);
		u32 size = PAGE_SIZE;

		p = dt_node(p, 3, 0);
		p = dt_prop(p, "name", "xnulinux-input", 15);
		p = dt_prop(p, "ring", &ring, sizeof(ring));
		p = dt_prop(p, "size", &size, sizeof(size));
	}
	if (files_size) {
		u64 pa = files_mem.pa;

		p = dt_node(p, 3, 0);
		p = dt_prop(p, "name", "xnulinux-files", 15);
		p = dt_prop(p, "plist", &pa, sizeof(pa));
		p = dt_prop(p, "size", &files_size, sizeof(files_size));
	}
	if (*gpu_model) {
		u32 drm_on = gpu_drm ? 1 : 0;

		p = dt_node(p, 3, 0);
		p = dt_prop(p, "name", "xnulinux-gpu", 13);
		p = dt_prop(p, "model", gpu_model, strlen(gpu_model) + 1);
		p = dt_prop(p, "drm", &drm_on, sizeof(drm_on));
	}
	if (*gpu_dgpu_model) {
		u32 drm_on = gpu_drm ? 1 : 0;
		u32 slot = 1;

		p = dt_node(p, 4, 0);
		p = dt_prop(p, "name", "xnulinux-dgpu", 14);
		p = dt_prop(p, "model", gpu_dgpu_model, strlen(gpu_dgpu_model) + 1);
		p = dt_prop(p, "drm", &drm_on, sizeof(drm_on));
		p = dt_prop(p, "slot", &slot, sizeof(slot));
	}
	p = dt_node(p, 1, 1);
	p = dt_prop(p, "name", "efi", 4);
	p = dt_node(p, 4, 0);
	p = dt_prop(p, "name", "platform", 9);
	p = dt_prop(p, "FSBFrequency", &fsb, 8);
	p = dt_prop(p, "TSCFrequency", &tsc, 8);
	p = dt_prop(p, "system-id", sysid, sizeof(sysid));
	p = dt_node(p, 2, 0);
	p = dt_prop(p, "name", "product", 8);
	p = dt_prop(p, "product-name", "xnulinux", 9);
	if (dt_options) {
		p = dt_node(p, 1, 0);
		p = dt_prop(p, "name", "options", 8);
	}
	return p - start;
}

/* ---- the kernel image ---- */

struct seg {
	char name[17];
	u64 vmaddr, vmsize, fileoff, filesize;
	int prot;
};

static int load_kernel(const u8 *f, size_t len, u64 slide, u64 *end_off, u64 *vstart, u64 *hostp)
{
	const u32 *h = (const u32 *)f;
	static struct seg segs[24];
	int nseg = 0, i;
	u32 ncmds, off = 32, locreloff = 0, nlocrel = 0, symoff = 0, nsyms = 0, stroff = 0, strsize = 0;
	u64 base = 0, end = 0;

	if (len < 32 || h[0] != 0xfeedfacf || h[1] != 0x01000007 || h[3] != 2)
		return -ENOEXEC;	/* MH_MAGIC_64, CPU_TYPE_X86_64, MH_EXECUTE */
	ncmds = h[4];
	for (i = 0; i < ncmds; i++) {
		u32 cmd, size;

		if (off + 8 > len)
			return -ENOEXEC;
		cmd = *(u32 *)(f + off);
		size = *(u32 *)(f + off + 4);
		if (cmd == 0x19 && nseg < ARRAY_SIZE(segs)) {	/* LC_SEGMENT_64 */
			struct seg *s = &segs[nseg++];

			memcpy(s->name, f + off + 8, 16);
			s->name[16] = 0;
			s->vmaddr = *(u64 *)(f + off + 24);
			s->vmsize = *(u64 *)(f + off + 32);
			s->fileoff = *(u64 *)(f + off + 40);
			s->filesize = *(u64 *)(f + off + 48);
			s->prot = *(int *)(f + off + 60);
		} else if (cmd == 0xb) {			/* LC_DYSYMTAB */
			locreloff = *(u32 *)(f + off + 8 + 16 * 4);
			nlocrel = *(u32 *)(f + off + 8 + 17 * 4);
		} else if (cmd == 0x2) {			/* LC_SYMTAB */
			symoff = *(u32 *)(f + off + 8);
			nsyms = *(u32 *)(f + off + 12);
			stroff = *(u32 *)(f + off + 16);
			strsize = *(u32 *)(f + off + 20);
		}
		off += size;
	}
	for (i = 0; i < nseg; i++) {
		struct seg *s = &segs[i];
		u64 o = s->vmaddr - XNU_STATIC_BASE;

		if (!s->vmsize)
			continue;
		if (s->vmaddr < XNU_STATIC_BASE || o + s->vmsize > block.size || s->fileoff + s->filesize > len ||
		    s->filesize > s->vmsize)
			return -E2BIG;
		memcpy((u8 *)block.va + o, f + s->fileoff, s->filesize);
		memset((u8 *)block.va + o + s->filesize, 0, s->vmsize - s->filesize);
		end = max(end, o + s->vmsize);
		if (!base && (s->prot & 2))
			base = s->vmaddr;	/* x86_64: local relocations count from the first writable segment */
	}
	/* slide: 64-bit pointers (and the 32-bit boot code's 32-bit ones) */
	for (i = 0; i < nlocrel; i++) {
		s32 addr = *(s32 *)(f + locreloff + 8 * i);
		u32 info = *(u32 *)(f + locreloff + 8 * i + 4);
		u8 *p = (u8 *)block.va + (base + addr - XNU_STATIC_BASE);

		if ((info >> 24) & 1)	/* pcrel */
			continue;
		if ((info >> 27) & 1 || (info >> 28))
			return -ENOEXEC;	/* extern or not X86_64_RELOC_UNSIGNED */
		if (((info >> 25) & 3) == 3)
			*(u64 *)p += slide;
		else
			*(u32 *)p += (u32)slide;
	}
	/*
	 * The in-memory Mach-O header (at the start of __TEXT) with its segments and sections slid, as the booter leaves it:
	 * XNU finds its own segments through it (getsegbynamefromheader: the double map, the kext linker)
	 */
	for (i = 0; i < nseg; i++) {
		if (!strcmp(segs[i].name, "__TEXT") && segs[i].fileoff == 0) {
			u8 *mh = (u8 *)block.va + (segs[i].vmaddr - XNU_STATIC_BASE);
			u32 o = 32, k;

			for (k = 0; k < ncmds; k++) {
				u32 cmd = *(u32 *)(mh + o), size = *(u32 *)(mh + o + 4);

				if (cmd == 0x19) {
					u32 nsects = *(u32 *)(mh + o + 64), j;

					*(u64 *)(mh + o + 24) += slide;				/* vmaddr */
					for (j = 0; j < nsects; j++)
						*(u64 *)(mh + o + 72 + 80 * j + 32) += slide;	/* section addr */
				}
				o += size;
			}
		}
	}
	*vstart = *hostp = 0;
	for (i = 0; i < nsyms; i++) {
		const u8 *n = f + symoff + 16 * i;
		u32 strx = *(u32 *)n;
		u64 value = *(u64 *)(n + 8);
		const char *name = (const char *)f + stroff + strx;

		if (strx >= strsize)
			continue;
		if (!strcmp(name, "_vstart"))
			*vstart = value + slide;
		else if (!strcmp(name, "_xnulinux_host"))
			*hostp = value;
	}
	*end_off = end;
	pr_info("xnu86: %d segments, %u relocations, image ends at +%#llx\n", nseg, nlocrel, end);
	return *vstart && *hostp ? 0 : -ENOENT;
}

/*
 * A boot kernel collection from x86/kcgen: a flat image of the kernel and its kexts (file offset = address - its
 * lowest address), then the list of pointers to slide, then a trailer. Unlike a bare kernel, the Mach-O headers stay
 * unslid: XNU slides them, with the symbol tables, from KC_hdrs_vaddr (i386_slide_and_rebase_image).
 */
struct kc_side {
	char magic[8];
	u64 base, size, header, vstart, host, nrebase;
	u32 rebase[];	/* offsets from base; bit 31: a 32-bit pointer (the 32-bit boot code's) */
};

static int load_kc(const u8 *f, size_t len, u64 slide, u64 *end_off, u64 *vstart, u64 *hostp, u64 *kc_hdr)
{
	const u64 *t = (const u64 *)(f + len - 32);
	const struct kc_side *sd;
	u64 ilen, slen, o, i;
	u8 *img;

	if (len < 32 || memcmp(t, "XNU86KC\0", 8))
		return -ENOENT;	/* not a collection */
	ilen = t[1];
	slen = t[2];
	if (ilen + slen + 32 != len || slen < sizeof(*sd))
		return -ENOEXEC;
	sd = (const struct kc_side *)(f + ilen);
	if (memcmp(sd->magic, "XNU86KCS", 8) || sd->size != ilen || sizeof(*sd) + 4 * sd->nrebase > slen ||
	    sd->base < XNU_STATIC_BASE)
		return -ENOEXEC;
	o = sd->base - XNU_STATIC_BASE;
	if (o + ilen > block.size)
		return -E2BIG;
	img = (u8 *)block.va + o;
	memcpy(img, f, ilen);
	for (i = 0; i < sd->nrebase; i++) {
		u32 r = sd->rebase[i];
		u8 *p = img + (r & 0x7fffffff);

		if ((r & 0x7fffffff) + 8 > ilen)
			return -ENOEXEC;
		if (r & 0x80000000)
			*(u32 *)p += (u32)slide;
		else
			*(u64 *)p += slide;
	}
	*end_off = o + ilen;
	*vstart = sd->vstart + slide;
	*hostp = sd->host;
	*kc_hdr = sd->header - XNU_STATIC_BASE + slide;	/* physical */
	pr_info("xnu86: kernel collection: %llu MiB at %#llx, %llu pointers slid, its header at %#llx\n",
		ilen >> 20, sd->base + slide, sd->nrebase, *kc_hdr);
	return 0;
}

/* ---- the watchdog: an NMI out of a foreign kernel that does not come back ---- */

static u64 kicks;	/* XNU's due ticks/IPIs kicked from another CPU (xnu86_kicker) */
static atomic_t nmi_other = ATOMIC_INIT(0);	/* non-watchdog NMIs on XNU's CPUs (e.g. PMU) */
static bool nmi_registered;
static struct hrtimer watchdog;

static int xnu86_nmi(unsigned int type, struct pt_regs *regs)
{
	int lcpu = smp_processor_id();
	struct xnu_vcpu *v;
	struct fxk_cpu *c;
	u64 cr3;
	bool in_xnu;
	int i;

	if (lcpu >= FXK_MAX_LCPUS || !(v = vcpu_by_lcpu[lcpu]))
		return NMI_DONE;
	c = v->c;
	if (!atomic_add_unless(&v->nmi_ours, -1, 0)) {
		atomic_inc(&nmi_other);
		return NMI_DONE;
	}
	cr3 = __read_cr3();
	WRITE_ONCE(v->nmi_cr3, cr3);
	WRITE_ONCE(v->nmi_ip, regs->ip);
	in_xnu = (cr3 & CR3_ADDR_MASK) != (c->linux_cr3 & CR3_ADDR_MASK);
	/*
	 * Only from XNU's own kernel code (0xffffff80'00000000 up to Linux's kernel and modules at 0xffffffff'80000000):
	 * XNU's CR3 is also loaded in the world switch's own code, on its way in or out, and a bail from there hangs.
	 */
	if (!READ_ONCE(v->bail_request) || READ_ONCE(v->bail_taken) || !in_xnu || user_mode(regs) ||
	    regs->ip < 0xffffff8000000000ULL || regs->ip >= 0xffffffff80000000ULL ||
	    regs->sp < 0xffffff8000000000ULL)
		return NMI_HANDLED;	/* ours, at a moment it cannot bail: the next one */
	WRITE_ONCE(v->bail_request, 0);
	WRITE_ONCE(v->bail_taken, 1);	/* never twice: a second one would land in xnu86_bail's own way out */
	c->bail_rip = regs->ip;
	c->bail_rsp = regs->sp;
	/*
	 * XNU's IDT routes #PF to XNU's IST7 handler (which expects XNU's GS_BASE, not Linux's): switch to Linux's IDT
	 * around copy_from_kernel_nofault() so any fault on the stack read reaches Linux's fixup_exception() cleanly.
	 */
	{
		struct desc_ptr saved_idtr;

		store_idt(&saved_idtr);
		native_load_idt((const struct desc_ptr *)c->linux_idtr);
		for (i = 0; i < ARRAY_SIZE(c->bail_stack); i++)
			if (copy_from_kernel_nofault(&c->bail_stack[i], (void *)(regs->sp + 8 * i), 8))
				break;
		native_load_idt(&saved_idtr);
	}
	regs->ip = (unsigned long)xnu86_bail;
	regs->flags &= ~X86_EFLAGS_IF;
	/*
	 * An NMI from kernel mode returns through its "iret" frame, a copy of pt_regs' (the "outermost" one) just above
	 * it on the NMI stack (arch/x86/entry/entry_64.S, nested NMIs): that copy is what has to change.
	 */
	{
		u64 *iret = (u64 *)(regs + 1);

		if (iret[0] == c->bail_rip && iret[3] == c->bail_rsp) {
			iret[0] = regs->ip;
			iret[2] &= ~X86_EFLAGS_IF;
		}
	}
	return NMI_HANDLED;
}

static u64 wd_seconds, wd_last_progress, wd_still, wd_ticks;

static u64 xnu86_progress(void)
{
	u64 sum = disk_n[0] + disk_n[1] + disk_n[2];
	unsigned int i;

	for (i = 0; i < active_ncpus; i++) {
		struct fxk_cpu *c = vcpus[i].c;

		if (c)
			sum += c->fwd_kernel + c->fwd_user + c->timer_sets + c->timer_fired;
	}
	return sum;
}

static bool xnu86_any_in_world(void)
{
	unsigned int i;

	for (i = 0; i < active_ncpus; i++)
		if (READ_ONCE(vcpus[i].in_world))
			return true;
	return false;
}

static void xnu86_bail_all(void)
{
	unsigned int i;

	WRITE_ONCE(stop_all, 1);
	for (i = 0; i < active_ncpus; i++) {
		struct xnu_vcpu *v = &vcpus[i];
		struct task_struct *t;

		if (i > 0)
			complete_all(&v->start_comp);
		if (!READ_ONCE(v->in_world) || READ_ONCE(v->bail_taken))
			continue;
		WRITE_ONCE(v->bail_request, 1);
		t = READ_ONCE(v->task);
		if (READ_ONCE(v->idling) && t)
			wake_up_process(t);
		xnu86_nmi_send(v);
	}
}

static enum hrtimer_restart xnu86_watchdog(struct hrtimer *t)
{
	u64 p, total_sets = 0;
	unsigned int i;
	bool any_bailing = false;

	if (!xnu86_any_in_world())
		return HRTIMER_NORESTART;
	if (READ_ONCE(stop_all)) {
		if (++wd_ticks % 50 == 0) {
			for (i = 0; i < active_ncpus; i++) {
				struct xnu_vcpu *v = &vcpus[i];

				if (READ_ONCE(v->in_world) && !READ_ONCE(v->bail_taken))
					pr_warn("xnu86: NMI cpu%u (lcpu %d): CR3 %#llx, Linux's %#llx, at %pS (other NMIs %d)\n",
						i, v->lcpu, READ_ONCE(v->nmi_cr3), v->c->linux_cr3,
						(void *)READ_ONCE(v->nmi_ip), atomic_read(&nmi_other));
			}
		}
		for (i = 0; i < active_ncpus; i++) {
			struct xnu_vcpu *v = &vcpus[i];
			struct task_struct *tsk;

			if (!READ_ONCE(v->in_world) || READ_ONCE(v->bail_taken))
				continue;
			any_bailing = true;
			WRITE_ONCE(v->bail_request, 1);
			tsk = READ_ONCE(v->task);
			if (READ_ONCE(v->idling) && tsk)
				wake_up_process(tsk);
			xnu86_nmi_send(v);
		}
		if (!any_bailing)
			return HRTIMER_NORESTART;
		hrtimer_forward_now(t, ms_to_ktime(10));
		return HRTIMER_RESTART;
	}
	wd_seconds++;
	if (wd_seconds % 10 == 0) {
		u64 up = ts.upcalls - ts_last.upcalls;

		for (i = 0; i < active_ncpus; i++)
			total_sets += vcpus[i].c->timer_sets;
		ts.sets = total_sets;
		pr_info("xnu86: timer, last 10 s: %llu set, %llu upcalls (%llu us ahead on average), hrtimer %llu (%llu due, %llu early, %llu none), %llu due while masked, delivered %llu/%llu/%llu/%llu/%llu (<0.1/<1/<10/<100/more ms late); idle %llu times, %llu ms; IPIs %llu\n",
			ts.sets - ts_last.sets, up, up ? div64_u64(ts.ahead_us - ts_last.ahead_us, up) : 0,
			ts.fn - ts_last.fn, ts.fn_due - ts_last.fn_due, ts.fn_early - ts_last.fn_early,
			ts.fn_none - ts_last.fn_none, ts.masked - ts_last.masked,
			ts.late[0] - ts_last.late[0], ts.late[1] - ts_last.late[1], ts.late[2] - ts_last.late[2],
			ts.late[3] - ts_last.late[3], ts.late[4] - ts_last.late[4],
			ts.idles - ts_last.idles, div_u64(ts.idle_us - ts_last.idle_us, 1000),
			xnu_ipi_delivered);
		pr_info("xnu86: idle, last 10 s: no wait %llu (IPI pending) %llu (deadline past); waits %llu/%llu/%llu/%llu (<5/<50/<500/more us), ended by %llu IPI, %llu deadline, %llu neither; %llu interrupts not seen\n",
			ts.idle_ipi - ts_last.idle_ipi, ts.idle_due - ts_last.idle_due,
			ts.idle_len[0] - ts_last.idle_len[0], ts.idle_len[1] - ts_last.idle_len[1],
			ts.idle_len[2] - ts_last.idle_len[2], ts.idle_len[3] - ts_last.idle_len[3],
			ts.idle_end[0] - ts_last.idle_end[0], ts.idle_end[1] - ts_last.idle_end[1],
			ts.idle_end[2] - ts_last.idle_end[2], ts.idle_lost - ts_last.idle_lost);
		pr_info("xnu86: local APIC, last 10 s: %llu samples: %llu with a vector in service (an EOI sent for each), %llu timer masked, %llu no TSC deadline, %llu deadline over 1 ms late, %llu priority above 0 (LVTT %#x, LVTPC %#x, other NMIs %d, in service ever %08x %08x %08x %08x, priority ever %#x); TSC deadline armed by xnu86 %llu times of %llu; kicks from another CPU %llu\n",
			ts.apic_n - ts_last.apic_n, ts.apic_isr - ts_last.apic_isr, ts.apic_masked - ts_last.apic_masked,
			ts.apic_nodl - ts_last.apic_nodl, ts.apic_dl_far - ts_last.apic_dl_far, ts.apic_ppr - ts_last.apic_ppr,
			apic_lvtt_seen, apic_lvtpc_seen, atomic_read(&nmi_other),
			apic_isr_seen[7], apic_isr_seen[6], apic_isr_seen[5], apic_isr_seen[4], apic_ppr_seen,
			tsc_dl_forced, tsc_dl_checks, kicks);
		ts_last = ts;
		pr_info("xnu86: profile, last 10 s: interrupts in XNU's user mode %llu, in its kernel %llu; the hrtimer over 1 ms late %llu times (over 10 ms %llu, over 100 ms %llu)\n",
			prof.user - prof_last.user, prof.kernel - prof_last.kernel, prof.late1 - prof_last.late1,
			prof.late10 - prof_last.late10, prof.late100 - prof_last.late100);
		prof_last = prof;
	}
	p = xnu86_progress();
	wd_still = p == wd_last_progress ? wd_still + 1 : 0;
	wd_last_progress = p;
	if ((timeout && wd_seconds >= timeout) || (stall && wd_still >= stall)) {
		if (timeout && wd_seconds >= timeout)
			pr_warn("xnu86: XNU has not come back in %u s: NMI to %u CPU(s)\n", timeout, active_ncpus);
		else
			pr_warn("xnu86: XNU has not come back to Linux for %llu s (stuck with interrupts off?): NMI to %u CPU(s)\n",
				wd_still, active_ncpus);
		xnu86_bail_all();
		hrtimer_forward_now(t, ms_to_ktime(10));
		return HRTIMER_RESTART;
	}
	hrtimer_forward_now(t, ms_to_ktime(1000));
	return HRTIMER_RESTART;
}

static uint kick_us = 1000;
module_param(kick_us, uint, 0444);
MODULE_PARM_DESC(kick_us, "how often another CPU checks XNU's timer deadline and kicks its CPU when due (us; default 1000, 0: never)");

static struct hrtimer kicker;

static void xnu86_kick_remote_fn(void *unused)
{
}

static enum hrtimer_restart xnu86_kicker(struct hrtimer *t)
{
	u64 now;
	unsigned int i;

	if (!xnu86_any_in_world())
		return HRTIMER_NORESTART;
	now = rdtsc();
	for (i = 0; i < active_ncpus; i++) {
		struct xnu_vcpu *v = &vcpus[i];
		struct fxk_cpu *c = v->c;
		u64 deadline;
		bool need;

		if (!READ_ONCE(v->in_world) || READ_ONCE(v->bail_taken))
			continue;
		deadline = READ_ONCE(c->timer_deadline);
		need = READ_ONCE(stop_all) || (deadline && now >= deadline) || xnu86_has_pending_ipi(c);
		if (!need)
			continue;
		if (READ_ONCE(v->idling)) {
			struct task_struct *tsk = READ_ONCE(v->task);

			if (tsk)
				wake_up_process(tsk);
		}
		if (!smp_call_function_single_async(v->lcpu, &v->kick_csd))
			kicks++;
	}
	hrtimer_forward_now(t, us_to_ktime(kick_us));
	return HRTIMER_RESTART;
}

static void xnu86_watchdog_arm(void *unused)
{
	wd_seconds = wd_still = wd_ticks = 0;
	wd_last_progress = xnu86_progress();
	hrtimer_start(&watchdog, ms_to_ktime(1000), HRTIMER_MODE_REL_PINNED_HARD);
	if (kick_us)
		hrtimer_start(&kicker, us_to_ktime(kick_us), HRTIMER_MODE_REL_PINNED_HARD);
}

/* ---- XNU's first CR3 and the world switch around it ---- */

static u64 *zpage(void)
{
	return (u64 *)get_zeroed_page(GFP_KERNEL);
}

static void build_idt(void)
{
	struct desc_ptr dt;
	gate_desc *lin;
	int v;

	store_idt(&dt);
	lin = (gate_desc *)dt.address;
	for (v = 0; v < 256; v++) {
		if (v == X86_TRAP_NMI || v == X86_TRAP_DF || v == X86_TRAP_MC || v == X86_TRAP_VE || v == X86_TRAP_VC) {
			if ((v + 1) * 16 - 1 <= dt.size)
				idt[v] = lin[v];
			continue;
		}
		pack_gate(&idt[v], GATE_INTERRUPT,
			  (unsigned long)(v < 32 ? fxk_exc_stubs : fxk_fwd_stubs) + 16 * v, 0, 0, __KERNEL_CS);
	}
}

/* 2 MiB pages: va -> pa for len, in the slot whose second-level table is pdpt; one first-level table per GiB touched */
static int map_2m(u64 *pdpt, u64 **pd_out, u64 va, u64 pa, u64 len)
{
	u64 o;

	for (o = 0; o < len; o += SZ_2M) {
		u64 v = va + o, i3 = (v >> 30) & 511, i2 = (v >> 21) & 511;
		u64 *pd;

		if (!(pdpt[i3] & PTE_P)) {
			pd = *pd_out ? *pd_out : zpage();
			if (!pd)
				return -ENOMEM;
			*pd_out = pd;
			pdpt[i3] = __pa(pd) | PTE_P | PTE_W;
		} else if (__pa(*pd_out) != (pdpt[i3] & PTE_ADDR)) {
			return -EBUSY;	/* a second-level entry Linux uses, or a second GiB (not needed below 64 MiB) */
		}
		pd = *pd_out;
		pd[i2] = (pa + o) | PTE_P | PTE_W | PTE_PS;
	}
	return 0;
}

static int xnu86_pick_cpus(void)
{
	unsigned int want = ncpus ? ncpus : 1;
	unsigned int max_avail = num_online_cpus() > 1 ? num_online_cpus() - 1 : 1;
	unsigned int picked = 0, i;
	cpumask_t used;
	char buf[128];
	int lcpu, sib, len = 0;

	if (want > MAX_XNU_CPUS)
		want = MAX_XNU_CPUS;
	if (want > max_avail)
		want = max_avail;
	active_ncpus = want;
	xnu86_ncpus = want;
	wd_cpu = cpumask_first(cpu_online_mask);

	if (want == 1) {
		int c0 = cpu >= 0 ? cpu : (num_online_cpus() > 1 ? 1 : 0);

		if (c0 < 0 || c0 >= FXK_MAX_LCPUS || !cpu_online(c0))
			return -EINVAL;
		vcpus[0].idx = 0;
		vcpus[0].lcpu = c0;
		if (wd_cpu == c0)
			wd_cpu = cpumask_last(cpu_online_mask);
		pr_info("xnu86: 1 XNU CPU on Linux CPU %d (watchdog on CPU %d)\n", c0, wd_cpu);
		return 0;
	}

	cpumask_clear(&used);
	/* Keep watchdog CPU (and its SMT sibling if enough other CPUs exist) free for Linux */
	cpumask_copy(&used, topology_sibling_cpumask(wd_cpu));
	if (num_online_cpus() - cpumask_weight(&used) < want) {
		cpumask_clear(&used);
		cpumask_set_cpu(wd_cpu, &used);
	}

	for_each_online_cpu(lcpu) {
		if (picked >= want)
			break;
		if (lcpu >= FXK_MAX_LCPUS || cpumask_test_cpu(lcpu, &used))
			continue;
		/* Add this physical core's SMT siblings as adjacent XNU CPU pairs (0,1), (2,3), ... */
		for_each_cpu(sib, topology_sibling_cpumask(lcpu)) {
			if (picked >= want)
				break;
			if (sib >= FXK_MAX_LCPUS || !cpu_online(sib) || cpumask_test_cpu(sib, &used))
				continue;
			vcpus[picked].idx = picked;
			vcpus[picked].lcpu = sib;
			cpumask_set_cpu(sib, &used);
			picked++;
		}
	}
	if (picked < want) {
		active_ncpus = picked;
		xnu86_ncpus = picked;
	}
	if (active_ncpus == 0)
		return -EINVAL;
	for (i = 0; i < active_ncpus && len < sizeof(buf) - 8; i++)
		len += scnprintf(buf + len, sizeof(buf) - len, "%s%d", i ? "," : "", vcpus[i].lcpu);
	pr_info("xnu86: %u XNU CPU(s) on Linux CPUs [%s] (watchdog on CPU %d)\n", active_ncpus, buf, wd_cpu);
	return 0;
}

static int build_world(u64 slide, const struct fki_x86_host *h, unsigned long caps)
{
	struct desc_ptr *idtr;
	u64 *linux511;
	unsigned int v, j, xsave_order = get_order(h->xsave_size);
	int i, err;

	pml4 = zpage();
	pdpt511 = zpage();
	pdpt0 = zpage();
	pdpt_w = zpage();
	pd_w = zpage();
	pt_w = zpage();
	idt = (gate_desc *)zpage();
	if (!pml4 || !pdpt511 || !pdpt0 || !pdpt_w || !pd_w || !pt_w || !idt)
		return -ENOMEM;
	build_idt();

	fki_x86_kernel_top(&pml4[256]);
	if (pml4[256])
		return -EBUSY;	/* the window's slot */
	if (pml4[509]) {
		pr_err("xnu86: Linux uses top-level slot 509, which XNU's physical map needs\n");
		return -EBUSY;
	}
	for (i = 257; i < 272 && pml4[i]; i++)
		;
	if (i == 272) {
		pr_err("xnu86: Linux's guard hole (top-level slots 257..271) is full; XNU's double map needs one\n");
		return -EBUSY;
	}
	linux_pdpt[0] = (const u64 *)__va(pml4[510] & PTE_ADDR);
	linux_pdpt[1] = (const u64 *)__va(pml4[511] & PTE_ADDR);
	/* slot 511, shared: Linux's second-level entries, with XNU's static region added where Linux has none */
	linux511 = (u64 *)__va(pml4[511] & PTE_ADDR);
	memcpy(pdpt511, linux511, PAGE_SIZE);
	pml4[511] = __pa(pdpt511) | (pml4[511] & ~PTE_ADDR);
	err = map_2m(pdpt511, &pd511, XNU_STATIC_BASE + slide, block.pa, block.size);
	if (err)
		return err;
	/* slot 0: the block identity-mapped, for the boot args XNU reads by physical address */
	pml4[0] = __pa(pdpt0) | PTE_P | PTE_W;
	err = map_2m(pdpt0, &pd0, block.pa, block.pa, block.size);
	if (err)
		return err;
	/* slot 256: the world switch's window (pt_w[lcpu] = struct fxk_cpu; pt_w[64..] = per-vCPU boot kstacks) */
	pml4[256] = __pa(pdpt_w) | PTE_P | PTE_W;
	pdpt_w[0] = __pa(pd_w) | PTE_P | PTE_W;
	pd_w[0] = __pa(pt_w) | PTE_P | PTE_W;

	for (v = 0; v < active_ncpus; v++) {
		struct xnu_vcpu *vc = &vcpus[v];
		struct fxk_cpu *c;
		unsigned int kstack_base = FXK_MAX_LCPUS + v * FXK_KSTACK_STRIDE + 1;

		vc->c = c = (struct fxk_cpu *)zpage();
		vc->kstack = alloc_pages(GFP_KERNEL | __GFP_ZERO, 3);
		vc->xsave_order = xsave_order;
		vc->xsave = alloc_pages(GFP_KERNEL | __GFP_ZERO, xsave_order);
		vc->nmi_stack = alloc_pages(GFP_KERNEL | __GFP_ZERO, 2);
		if (!c || !vc->kstack || !vc->xsave || !vc->nmi_stack)
			return -ENOMEM;

		pt_w[vc->lcpu] = __pa(c) | PTE_P | PTE_W | PTE_NX;
		for (j = 0; j < FXK_KSTACK_PAGES; j++)
			pt_w[kstack_base + j] = (page_to_phys(vc->kstack) + j * PAGE_SIZE) | PTE_P | PTE_W | PTE_NX;

		c->self = (u64)c;
		c->for_gs = (u64)c;
		c->xnu_cpu = v;
		c->cpu = vc->lcpu;
		c->stop = &stop_all;
		c->for_cr3 = __pa(pml4);
		c->for_lstar = (u64)fxk_syscall_entry;
		c->kstack_top = FXK_WIN_BASE + (kstack_base + FXK_KSTACK_PAGES) * PAGE_SIZE;
		c->for_sp0 = c->kstack_top;
		c->for_tos = (u64)page_address(vc->nmi_stack) + (PAGE_SIZE << 2);
		idtr = (struct desc_ptr *)c->for_idtr;
		idtr->size = 256 * 16 - 1;
		idtr->address = (unsigned long)idt;
		*(u32 *)((u8 *)page_address(vc->xsave) + 24) = 0x1f80;
		c->xsave = (u64)page_address(vc->xsave);
		if (caps & FKI_CAP_X86_IBT)
			c->flags |= FXK_FL_IBT;
		if (caps & FKI_CAP_X86_SHSTK)
			c->flags |= FXK_FL_SHSTK;
		if (caps & FKI_CAP_X86_PCID)
			c->flags |= FXK_FL_PCID;
		if (__read_cr4() & X86_CR4_UMIP)
			c->flags |= FXK_FL_UMIP;
		c->tsc_per_ms = fki_counter_frequency() / 1000;

		xnu86_cpus[v] = c;
		vcpu_by_lcpu[vc->lcpu] = vc;
		vc->start_ready = 0;
		vc->start_spinning = 0;
		vc->in_world = 0;
		vc->idling = 0;
		init_completion(&vc->start_comp);
		hrtimer_setup(&vc->timer, xnu86_timer_fn, CLOCK_MONOTONIC, HRTIMER_MODE_ABS_PINNED_HARD);
		vc->kick_work = (struct irq_work)IRQ_WORK_INIT_HARD(xnu86_kick_fn);
		for (j = 0; j < MAX_XNU_CPUS; j++)
			INIT_CSD(&vc->ipi_csd[j], xnu86_ipi_csd_fn, NULL);
		INIT_CSD(&vc->kick_csd, xnu86_kick_remote_fn, NULL);
		atomic_set(&vc->nmi_ours, 0);
		vc->result = -EINPROGRESS;
	}
	return 0;
}

static int xnu86_thread(void *p)
{
	struct xnu_vcpu *v = p;
	struct fxk_cpu *c = v->c;
	struct fki_x86_host h;
	unsigned long cookie;
	u32 saved_lvtpc = 0;
	bool masked_lvtpc = false;
	long rc = 0;

	WRITE_ONCE(v->task, current);
	preempt_disable();
	rc = fki_x86_host(&h);
	if (rc) {
		pr_err("xnu86: cpu%u fki_x86_host failed: %ld\n", v->idx, rc);
		preempt_enable();
		if (v->idx > 0)
			atomic_inc(&aps_ready);
		goto done;
	}

	c->tss_sp0 = h.tss_sp0;
	c->tos_ptr = h.top_of_stack;
	c->cpu = smp_processor_id();

	if (v->idx > 0) {
		unsigned long deadline = jiffies + 2 * HZ;

		WRITE_ONCE(v->start_spinning, 1);
		smp_wmb();
		atomic_inc(&aps_ready);
		while (!READ_ONCE(v->start_ready) &&
		       !READ_ONCE(stop_all) &&
		       !fki_thread_should_stop() &&
		       time_before(jiffies, deadline))
			cpu_relax();
		if (READ_ONCE(v->start_ready)) {
			WRITE_ONCE(v->start_spinning, 0);
			if (READ_ONCE(stop_all) || fki_thread_should_stop() || !c->entry) {
				preempt_enable();
				goto done;
			}
			pr_info("xnu86: entering XNU cpu%u at %#llx on Linux CPU %d\n", v->idx, c->entry, c->cpu);
			WRITE_ONCE(v->bail_taken, 0);
			WRITE_ONCE(v->bail_request, 0);
			WRITE_ONCE(v->in_world, 1);
			cookie = fki_enter(NULL, NULL);
			preempt_enable();
			goto enter_world;
		}
		WRITE_ONCE(v->start_spinning, 0);
		smp_mb();
		preempt_enable();
		while (!READ_ONCE(v->start_ready)) {
			if (READ_ONCE(stop_all) || fki_thread_should_stop())
				goto done;
			wait_for_completion_interruptible_timeout(&v->start_comp, msecs_to_jiffies(50));
		}
		if (READ_ONCE(stop_all) || fki_thread_should_stop() || !c->entry)
			goto done;
	} else {
		unsigned long deadline = jiffies + 5 * HZ;

		preempt_enable();
		while (atomic_read(&aps_ready) < (int)(active_ncpus - 1)) {
			if (READ_ONCE(stop_all) || fki_thread_should_stop() || time_after(jiffies, deadline))
				break;
			usleep_range(500, 1000);
		}
		if (atomic_read(&aps_ready) < (int)(active_ncpus - 1))
			pr_warn("xnu86: only %d/%u APs ready before BSP start\n",
				atomic_read(&aps_ready), active_ncpus - 1);
	}

	pr_info("xnu86: entering XNU cpu%u at %#llx on Linux CPU %d\n", v->idx, c->entry, c->cpu);
	WRITE_ONCE(v->bail_taken, 0);
	WRITE_ONCE(v->bail_request, 0);
	WRITE_ONCE(v->in_world, 1);
	if (v->idx == 0 && (timeout || stall))
		smp_call_function_single(wd_cpu, xnu86_watchdog_arm, NULL, 1);

	cookie = fki_enter(NULL, NULL);
enter_world:
	saved_lvtpc = apic->read(APIC_LVTPC);
	apic_lvtpc_seen = saved_lvtpc;
	if (!(saved_lvtpc & APIC_LVT_MASKED)) {
		/* Mask PMU NMI delivery while XNU runs (XNU telemetry PMU counters would otherwise fire NMIs) */
		apic->write(APIC_LVTPC, saved_lvtpc | APIC_LVT_MASKED);
		apic_lvtpc_seen = apic->read(APIC_LVTPC);
		masked_lvtpc = true;
	}
	rc = fxk_world_run(c, xnu86_enter);
	if (masked_lvtpc)
		apic->write(APIC_LVTPC, saved_lvtpc);
	fki_leave(cookie, NULL);
	WRITE_ONCE(v->in_world, 0);
	hrtimer_cancel(&v->timer);
	irq_work_sync(&v->kick_work);

	if (masked_lvtpc && v->idx == 0)
		pr_info("xnu86: masked CPU %d APIC LVTPC (%#x -> %#x) during run\n",
			c->cpu, saved_lvtpc, saved_lvtpc | APIC_LVT_MASKED);

	/* If any CPU left the foreign world (stop, panic, fault, timeout), stop all CPUs cleanly */
	xnu86_bail_all();

done:
	v->result = rc;
	if (v->idx == 0) {
		unsigned int i, wait_ms = 0;
		u64 tot_tsets = 0, tot_tfired = 0, tot_ipis = 0, tot_fwdk = 0, tot_fwdu = 0;

		while (xnu86_any_in_world() && wait_ms < 5000) {
			fki_msleep(20);
			wait_ms += 20;
		}
		if (xnu86_any_in_world())
			pr_warn("xnu86: some XNU CPUs are still in XNU's world; the watchdog keeps sending NMIs\n");
		else
			hrtimer_cancel(&watchdog);
		hrtimer_cancel(&kicker);
		result = rc;
		for (i = 0; i < active_ncpus; i++) {
			struct fxk_cpu *vc = vcpus[i].c;

			if (!vc)
				continue;
			tot_tsets += vc->timer_sets;
			tot_tfired += vc->timer_fired;
			tot_ipis += vc->ipis;
			tot_fwdk += vc->fwd_kernel;
			tot_fwdu += vc->fwd_user;
		}
		pr_info("xnu86: XNU's timer armed %llu times, delivered %llu times (%llu in its user mode, %llu over 1 ms late); %llu IPIs sent (%llu delivered); interrupts to Linux: %llu from XNU's kernel, %llu from its user mode\n",
			tot_tsets, tot_tfired, xnu_timer_user, xnu_timer_late, tot_ipis, xnu_ipi_delivered, tot_fwdk, tot_fwdu);
		if (hid_ring_drops)
			pr_info("xnu86: %llu keyboard or pointer report(s) dropped: XNU did not read them\n", hid_ring_drops);
		if (disk_file)
			pr_info("xnu86: XNU's disk: %llu reads (%llu MiB, %llu ms), %llu writes (%llu MiB, %llu ms), %llu flushes (%llu ms); longest %llu/%llu/%llu ms; %llu stopped XNU's CPU (longest %llu ms)\n",
				disk_n[0], disk_bytes[0] >> 20, disk_ns[0] / NSEC_PER_MSEC, disk_n[1], disk_bytes[1] >> 20,
				disk_ns[1] / NSEC_PER_MSEC, disk_n[2], disk_ns[2] / NSEC_PER_MSEC,
				disk_max_ns[0] / NSEC_PER_MSEC, disk_max_ns[1] / NSEC_PER_MSEC, disk_max_ns[2] / NSEC_PER_MSEC,
				disk_sync_calls, disk_sync_max_ns / NSEC_PER_MSEC);
		if (hc_calls)
			pr_info("xnu86: XNU's hostcalls: %llu calls (%llu ms), longest %llu ms\n", hc_calls, hc_ns / NSEC_PER_MSEC,
				hc_max_ns / NSEC_PER_MSEC);
		pr_info("xnu86: XNU's Ethernet: %lld frames out, %lld in\n", atomic64_read(&net_tx_frames),
			atomic64_read(&net_rx_frames));
		prof_report();
		for (i = 0; i < active_ncpus; i++) {
			struct fxk_cpu *vc = vcpus[i].c;
			int k;

			if (!vc)
				continue;
			if ((vcpus[i].result == -ETIME && vc->bail_rsp) || (vc->err && vc->bail_rsp)) {
				pr_err("xnu86: XNU cpu%u %s at %#llx, stack %#llx:\n", i,
				       vcpus[i].result == -ETIME ? "taken out by the watchdog" : "faulted",
				       vc->bail_rip, vc->bail_rsp);
				for (k = 0; k < ARRAY_SIZE(vc->bail_stack); k += 4)
					pr_err("xnu86:   %016llx %016llx %016llx %016llx\n", vc->bail_stack[k],
					       vc->bail_stack[k + 1], vc->bail_stack[k + 2], vc->bail_stack[k + 3]);
			}
			if (vc->err)
				pr_err("xnu86: XNU cpu%u faulted: vector %llu, error code %#llx, at %#llx (cs %#llx), cr2 %#llx%s%pS\n",
				       i, vc->err_vector, vc->err_code, vc->err_rip, vc->err_cs, vc->err_cr2,
				       vc->err_rip >= MODULES_VADDR ? ": " : "",
				       vc->err_rip >= MODULES_VADDR ? (void *)vc->err_rip : NULL);
		}
		pr_info("xnu86: XNU's run ended: %ld\n", rc);
		WRITE_ONCE(run_over, true);	/* the screen and the input devices say so from now on (-ENODEV) */
	}
	WRITE_ONCE(v->task, NULL);
	while (!fki_thread_should_stop())
		fki_msleep(100);
	return 0;
}

static void xnu86_free(void)
{
	unsigned int i;

	xnu86_disk_workers_stop();
	if (disk_file)
		filp_close(disk_file, NULL);
	disk_file = NULL;
	kvfree(disk_bounce);
	disk_bounce = NULL;
	kvfree(hc_bounce);
	hc_bounce = NULL;
	kvfree(net_bounce);
	net_bounce = NULL;
	for (int ch = 2; chan_bounce && ch < FKI_CHANNELS; ch++)
		fki_chan_close(ch);	/* XNU has not: its run just ends */
	kvfree(chan_bounce);
	chan_bounce = NULL;
	free_page((unsigned long)pml4);
	free_page((unsigned long)pdpt511);
	free_page((unsigned long)pd511);
	free_page((unsigned long)pdpt0);
	free_page((unsigned long)pd0);
	free_page((unsigned long)pdpt_w);
	free_page((unsigned long)pd_w);
	free_page((unsigned long)pt_w);
	free_page((unsigned long)idt);
	pml4 = pdpt511 = pd511 = pdpt0 = pd0 = pdpt_w = pd_w = pt_w = NULL;
	idt = NULL;
	for (i = 0; i < MAX_XNU_CPUS; i++) {
		free_page((unsigned long)vcpus[i].c);
		vcpus[i].c = NULL;
		xnu86_cpus[i] = NULL;
		if (vcpus[i].kstack)
			__free_pages(vcpus[i].kstack, 3);
		vcpus[i].kstack = NULL;
		if (vcpus[i].xsave)
			__free_pages(vcpus[i].xsave, vcpus[i].xsave_order);
		vcpus[i].xsave = NULL;
		if (vcpus[i].nmi_stack)
			__free_pages(vcpus[i].nmi_stack, 2);
		vcpus[i].nmi_stack = NULL;
	}
	memset(vcpu_by_lcpu, 0, sizeof(vcpu_by_lcpu));
	if (block.va)
		fki_contig_free(&block);
	while (nextra > 0)
		fki_contig_free(&extra[--nextra]);
	if (input_registered)
		misc_deregister(&xnu86_input_dev);
	input_registered = false;
	free_page((unsigned long)hid_ring);
	hid_ring = NULL;
	if (fb_registered)
		misc_deregister(&xnu86_fb_dev);
	fb_registered = false;
	if (fbmem.va)
		fki_contig_free(&fbmem);
	fbmem.va = NULL;
	if (files_mem.va)
		fki_contig_free(&files_mem);
	files_mem.va = NULL;
	files_size = 0;
}

static int __init xnu86_init(void)
{
	unsigned long caps = fki_caps();
	struct fki_x86_host h;
	void *file = NULL;
	size_t flen = 0;
	ssize_t n;
	u64 slide, end, vstart, hostsym, ba_off, kc_hdr = 0;
	u8 *ba;
	int err, i;

	if (!(caps & FKI_CAP_X86_64))
		return -ENODEV;
	if (strlen(root) > 32 || strpbrk(root, "<>&")) {
		pr_err("xnu86: root= takes a BSD name, such as disk1s4\n");
		return -EINVAL;
	}
	if (strlen(root_snapshot) > 255 || strpbrk(root_snapshot, " /")) {
		pr_err("xnu86: root_snapshot takes a snapshot name, such as com.apple.os.update-<hex>\n");
		return -EINVAL;
	}
	if ((*boot_uuid && !uuid_ok(boot_uuid)) || (*preboot_uuid && !uuid_ok(preboot_uuid))) {
		pr_err("xnu86: boot_uuid and preboot_uuid take 8-4-4-4-12 hexadecimal digits\n");
		return -EINVAL;
	}
	preempt_disable();
	err = fki_x86_host(&h);
	preempt_enable();
	if (err)
		return err;
	if (disk) {
		disk_file = filp_open(disk, O_RDWR | O_LARGEFILE, 0);
		if (IS_ERR(disk_file)) {
			err = PTR_ERR(disk_file);
			disk_file = NULL;
			pr_err("xnu86: cannot open the disk %s (%d)\n", disk, err);
			return err;
		}
		disk_bounce = kvmalloc(DISK_SLOTS * DISK_BOUNCE, GFP_KERNEL);
		if (!disk_bounce) {
			filp_close(disk_file, NULL);
			disk_file = NULL;
			return -ENOMEM;
		}
		pr_info("xnu86: disk %s, %lld MiB\n", disk, i_size_read(disk_file->f_mapping->host) >> 20);
	}
	hc_bounce = kvmalloc(HC_BOUNCE, GFP_KERNEL);
	net_bounce = kvmalloc(2 * NET_BOUNCE, GFP_KERNEL);
	chan_bounce = kvmalloc(CHAN_BOUNCE, GFP_KERNEL);
	if (!hc_bounce || !net_bounce || !chan_bounce) {
		xnu86_free();
		return -ENOMEM;
	}
	n = kernel_read_file_from_path(kernel, 0, &file, 512 << 20, &flen, READING_FIRMWARE);
	if (n < 0) {
		pr_err("xnu86: cannot read %s (%zd)\n", kernel, n);
		xnu86_free();
		return n;
	}
	err = fki_contig_alloc((unsigned long)mb << 20, &block);
	if (err)
		goto out;
	if (block.pa + block.size > (1ULL << 32) || (block.pa & (SZ_2M - 1))) {
		pr_err("xnu86: the block at %#llx is not 2 MiB-aligned below 4 GiB\n", block.pa);
		err = -ERANGE;
		goto out;
	}
	get_extra();
	err = get_fb();
	if (!err)
		err = get_input();
	if (err)
		goto out;
	slide = block.pa;	/* __HIB, linked at 0xffffff8000100000, lands at block.pa + 1 MiB */
	err = load_kc(file, flen, slide, &end, &vstart, &hostsym, &kc_hdr);
	if (err == -ENOENT)
		err = load_kernel(file, flen, slide, &end, &vstart, &hostsym);
	if (err)
		goto out;

	/* after the image: the boot args, the memory map, the device tree; XNU allocates from the page after them */
	ba_off = ALIGN(end, PAGE_SIZE);
	if (ba_off + BOOT_PAGES * PAGE_SIZE > block.size) {
		err = -E2BIG;
		goto out;
	}
	ba = (u8 *)block.va + ba_off;
	memset(ba, 0, BOOT_PAGES * PAGE_SIZE);
	*(u16 *)ba = kc_hdr ? 1 : 0;	/* Revision: 1 has KC_hdrs_vaddr */
	*(u16 *)(ba + 2) = 2;		/* Version */
	ba[4] = 64;			/* efiMode */
	{
		char *cl = ba + BA_COMMANDLINE, *p;

		snprintf(cl, 1024, "%s%s%s", bootargs, *xargs ? " " : "", xargs);
		for (p = cl; *p; p++)
			if (*p == ',')
				*p = ' ';
	}
	get_system_id();
	err = get_files();
	if (!err)
		err = put_arv(arv_root_hash, ba, block.pa + ba_off, 22 * PAGE_SIZE, BA_ARV);
	if (!err)
		err = put_arv(arv_manifest, ba, block.pa + ba_off, (22 + ARV_PAGES) * PAGE_SIZE, BA_ARV + 16);
	if (err)
		goto out;
	if (*arv_manifest) {
		/* the manifest says which chip it is for: that goes to NVRAM (/chosen/xnulinux-nvram) */
		img4.set = true;
		img4_from_manifest(ba + (22 + ARV_PAGES) * PAGE_SIZE, *(u64 *)(ba + BA_ARV + 24));
	}
	*(u32 *)(ba + BA_DT) = block.pa + ba_off + 2 * PAGE_SIZE;
	*(u32 *)(ba + BA_DT + 4) = build_dt(ba + 2 * PAGE_SIZE);
	{
		/*
		 * EFI memory map, by address: what holds the kernel and these pages, then the rest of the block, free, and
		 * extra_mb's pieces, free
		 */
		u8 *map = ba + PAGE_SIZE, *d = map;
		u64 used = ba_off + BOOT_PAGES * PAGE_SIZE;
		u64 max_end = block.pa + block.size;
		u64 ram_top;
		int i, j, n;

		*(u32 *)d = 2;					/* EfiLoaderData */
		*(u64 *)(d + 8) = block.pa;
		*(u64 *)(d + 24) = used >> PAGE_SHIFT;
		d += EFI_DESC_SIZE;
		*(u32 *)d = 7;					/* EfiConventionalMemory */
		*(u64 *)(d + 8) = block.pa + used;
		*(u64 *)(d + 24) = (block.size - used) >> PAGE_SHIFT;
		d += EFI_DESC_SIZE;
		for (i = 0; i < nextra; i++, d += EFI_DESC_SIZE) {
			*(u32 *)d = 7;
			*(u64 *)(d + 8) = extra[i].pa;
			*(u64 *)(d + 24) = extra[i].size >> PAGE_SHIFT;
			if (extra[i].pa + extra[i].size > max_end)
				max_end = extra[i].pa + extra[i].size;
		}
		n = 2 + nextra;
		ram_top = host_ram_top();
		if (ram_top > max_end && n < PAGE_SIZE / EFI_DESC_SIZE) {
			/*
			 * Cover the full host RAM so XNU's physmap can access any Linux-backed buffer (e.g. XnuDrm / GPU
			 * memory) without claiming Linux's pages as free memory.
			 */
			*(u32 *)d = 0;				/* EfiReservedMemoryType */
			*(u64 *)(d + 8) = ram_top;
			*(u64 *)(d + 24) = 1;
			d += EFI_DESC_SIZE;
			n++;
			pr_info("xnu86: host RAM top %#llx (physmap cover)\n", ram_top);
		}
		for (i = 1; i < n; i++)				/* insertion sort on PhysicalStart */
			for (j = i; j > 0 && *(u64 *)(map + j * EFI_DESC_SIZE + 8) < *(u64 *)(map + (j - 1) * EFI_DESC_SIZE + 8); j--) {
				u8 t[EFI_DESC_SIZE];

				memcpy(t, map + j * EFI_DESC_SIZE, EFI_DESC_SIZE);
				memcpy(map + j * EFI_DESC_SIZE, map + (j - 1) * EFI_DESC_SIZE, EFI_DESC_SIZE);
				memcpy(map + (j - 1) * EFI_DESC_SIZE, t, EFI_DESC_SIZE);
			}
		*(u32 *)(ba + BA_MEMMAP) = block.pa + ba_off + PAGE_SIZE;
		*(u32 *)(ba + BA_MEMMAP + 4) = n * EFI_DESC_SIZE;
		*(u32 *)(ba + BA_MEMMAP + 8) = EFI_DESC_SIZE;
		*(u32 *)(ba + BA_MEMMAP + 12) = 1;
	}
	*(u32 *)(ba + BA_KADDR) = block.pa + SZ_1M;
	*(u32 *)(ba + BA_KSIZE) = ba_off + BOOT_PAGES * PAGE_SIZE - SZ_1M;
	*(u32 *)(ba + BA_KSLIDE) = slide;
	*(u64 *)(ba + BA_KC_HDRS) = kc_hdr;
	*(u64 *)(ba + BA_PHYSMEM) = block.size;
	for (i = 0; i < nextra; i++)
		*(u64 *)(ba + BA_PHYSMEM) += extra[i].size;
	if (fbmem.va) {
		*(u32 *)(ba + BA_VIDEO) = 1;			/* GRAPHICS_MODE */
		*(u32 *)(ba + BA_VIDEO + 4) = fb_w * 4;
		*(u32 *)(ba + BA_VIDEO + 8) = fb_w;
		*(u32 *)(ba + BA_VIDEO + 12) = fb_h;
		*(u32 *)(ba + BA_VIDEO + 16) = 32;
		*(u64 *)(ba + BA_VIDEO + 48) = fbmem.pa;
		/* with a logo: XNU's progress bar white on black (and at twice the size for a HiDPI logo), as under a Mac's */
		if (logo_scale)
			*(u16 *)(ba + BA_FLAGS) |= BA_FLAG_BLACK_BG | (logo_scale == 2 ? BA_FLAG_HIDPI : 0);
	}
	*(u16 *)(ba + BA_FLAGS) |= BA_FLAG_CSR_ACTIVE_CONFIG;
	*(u32 *)(ba + BA_CSR) = csr;
	*(u32 *)(ba + BA_CSR + 4) = 0x1fff;	/* csrCapabilities: every flag this XNU knows (CSR_VALID_FLAGS) */

	host.magic = XNULINUX_X86_HOST_MAGIC;
	host.version = XNULINUX_X86_HOST_VERSION;
	host.puts = xnu86_host_puts;
	host.stop = xnu86_host_stop;
	*(u64 *)((u8 *)block.va + (hostsym - XNU_STATIC_BASE)) = (u64)&host;

	err = xnu86_pick_cpus();
	if (err)
		goto out;
	err = build_world(slide, &h, caps);
	if (err)
		goto out;
	host.ncpus = active_ncpus;
	host.set_timer = xnu86_host_set_timer;
	host.send_ipi = xnu86_host_send_ipi;
	host.set_syscall = xnu86_host_set_syscall;
	host.idle = idle ? xnu86_host_idle : NULL;
	host.cpu_id = xnu86_host_cpu_id;
	host.set_kernel_gs = xnu86_host_set_kernel_gs;
	host.set_fault_stack = xnu86_host_set_fault_stack;
	host.start_cpu = xnu86_host_start_cpu;
	if (disk_file) {
		xnu86_disk_workers_start();
		host.disk_size = i_size_read(disk_file->f_mapping->host);	/* a block device's size is its bdev inode's */
		host.disk_bounce = disk_bounce;
		host.disk_bounce_size = DISK_BOUNCE;
		host.disk_slots = DISK_SLOTS;
		host.disk_io = xnu86_host_disk_io;
	}
	if (hc_bounce) {
		host.hostcall_bounce = hc_bounce;
		host.hostcall_bounce_size = HC_BOUNCE;
		host.hostcall = xnu86_host_call;
	}
	if (chan_bounce) {
		host.chan_bounce = chan_bounce;
		host.chan_bounce_size = CHAN_BOUNCE;
		host.chan = xnu86_host_chan;
	}
	if (net_bounce) {
		host.net_tx = net_bounce;
		host.net_rx = net_bounce + NET_BOUNCE;
		host.net_size = NET_BOUNCE;
		host.net_send = xnu86_host_net_send;
		host.net_recv = xnu86_host_net_recv;
	}
	host.idt = idt;
	host.vectors = xnu_vectors;
	host.fault_stack = (unsigned long long *)(FXK_PCPU_VA + ((u64)vcpus[0].lcpu << 12) + offsetof(struct fxk_cpu, for_ist7));
	host.kernel_top = &pml4[256];
	host.linux_pdpt511 = linux_pdpt[1];
	host.linux_pdpt510 = linux_pdpt[0];
	vcpus[0].c->entry = vstart;
	vcpus[0].c->entry_arg = block.pa + ba_off;
	pr_info("xnu86: kernel at %#llx (slide %#llx), boot args at %#llx, %u MiB, %u CPU(s)\n", block.pa + SZ_1M, slide,
		vcpus[0].c->entry_arg, mb, active_ncpus);
	hrtimer_setup(&watchdog, xnu86_watchdog, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
	hrtimer_setup(&kicker, xnu86_kicker, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
	nmi_registered = !register_nmi_handler(NMI_LOCAL, xnu86_nmi, NMI_FLAG_FIRST, "xnu86");
	atomic_set(&aps_ready, 0);
	/* Start AP threads first so they are parked on their CPUs before BSP boots XNU */
	for (i = (int)active_ncpus - 1; i >= 0; i--) {
		char tname[16];

		snprintf(tname, sizeof(tname), "xnu86/%d", i);
		vcpus[i].thread = fki_thread_start(xnu86_thread, &vcpus[i], vcpus[i].lcpu, tname);
		if (!vcpus[i].thread) {
			err = -ENOMEM;
			break;
		}
	}
	if (err) {
		xnu86_bail_all();
		for (i = 0; i < (int)active_ncpus; i++) {
			if (vcpus[i].thread) {
				fki_thread_stop(vcpus[i].thread);
				vcpus[i].thread = NULL;
			}
		}
		if (nmi_registered) {
			unregister_nmi_handler(NMI_LOCAL, "xnu86");
			nmi_registered = false;
		}
	}
out:
	vfree(file);
	if (err)
		xnu86_free();
	return err;
}

static void __exit xnu86_exit(void)
{
	unsigned int i;

	xnu86_bail_all();
	for (i = 0; i < active_ncpus; i++) {
		if (vcpus[i].thread) {
			fki_thread_stop(vcpus[i].thread);
			vcpus[i].thread = NULL;
		}
	}
	hrtimer_cancel(&watchdog);
	hrtimer_cancel(&kicker);
	for (i = 0; i < active_ncpus; i++)
		smp_call_function_single(vcpus[i].lcpu, xnu86_kick_remote_fn, NULL, 1);
	if (nmi_registered)
		unregister_nmi_handler(NMI_LOCAL, "xnu86");
	xnu86_free();
}

module_init(xnu86_init);
module_exit(xnu86_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("xnulinux x86_64: XNU's kernel loaded and run next to Linux");
