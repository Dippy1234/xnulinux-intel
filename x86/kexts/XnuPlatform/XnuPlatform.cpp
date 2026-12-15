// SPDX-License-Identifier: APSL-2.0
/*
 * XnuPlatform: the platform expert of XNU hosted by Linux on x86_64 (docs/x86_64-boot.md, stage 6), where an Intel
 * Mac has AppleACPIPlatformExpert. It matches the device tree root x86/xnu86 makes ("xnulinux,x86_64") and is the
 * platform IOKit needs to go on: no ACPI, interrupt controller, NVRAM or SMC (Linux owns the machine). Apple's protected
 * programs need DSMOS's page transform, which this repository does not include (docs/x86_64-boot.md).
 */
#undef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 0
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <kern/clock.h>
#include <mach/kmod.h>

#include "files.h"

extern "C" {
/* the kernel's (osfmk/i386): the CPUs x86/xnu86 gives XNU, and the count XNU waits for (ml_wait_max_cpus) */
extern unsigned int max_cpus_from_firmware;
void ml_set_max_cpus(unsigned int max_cpus);
}

class XnuPlatform : public IOPlatformExpert {
	OSDeclareDefaultStructors(XnuPlatform);

public:
	bool start(IOService *provider) override;
	bool getMachineName(char *name, int maxLength) override;
	bool getModelName(char *name, int maxLength) override;
	bool getTargetName(char *name, int maxLength) override;
	bool getProductName(char *name, int maxLength) override;
	void getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs) override;

private:
	uint64_t utcSecs = 0, utcNsecs = 0;
};

OSDefineMetaClassAndStructors(XnuPlatform, IOPlatformExpert);

static void xnu_import_nvram(IORegistryEntry *options);
static void xnu_import_files(void);
static void xnu_publish_display(IOPlatformExpert *platform, bool hasGpuNub);
static bool xnu_publish_gpu(IOPlatformExpert *platform);
static void xnu_publish_dgpu(IOPlatformExpert *platform);

static bool xnu_platform_string(IOService *root, const char *key, char *name, int maxLength);

bool
XnuPlatform::start(IOService *provider)
{
	if (!IOPlatformExpert::start(provider)) {
		return false;
	}
	/* Publish board-id matching model (used by bluetoothd to select UART vs PCIe transport) */
	char modelName[64] = "";
	if (provider && !provider->getProperty("board-id") &&
	    xnu_platform_string(provider, "model", modelName, sizeof(modelName)) &&
	    strcmp(modelName, "MacBookPro16,2") == 0) {
		if (OSData *bid = OSData::withBytes("Mac-5F9802EFE386AA28", 21)) {
			provider->setProperty("board-id", bid);
			bid->release();
			IOLog("XnuPlatform: board-id Mac-5F9802EFE386AA28\n");
		}
	}
	/* on a Mac the CPU kexts (IOCPU) say how many CPUs there are; the commpage and others wait for it */
	ml_set_max_cpus(max_cpus_from_firmware ? max_cpus_from_firmware : 1);

	/* the time of day when x86/xnu86 loaded XNU: the clock (IORTC) XNU's calendar starts from */
	if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
		if (OSData *utc = OSDynamicCast(OSData, chosen->getProperty("xnulinux,utc"))) {
			if (utc->getLength() == 2 * sizeof(uint64_t)) {
				const uint64_t *v = (const uint64_t *)utc->getBytesNoCopy();
				utcSecs = v[0];
				utcNsecs = v[1];
			}
		}
		chosen->release();
	}
	publishResource("IORTC", this);

	/*
	 * NVRAM: IODTNVRAM on the device tree's /options, then (Intel) the platform UUID and the IONVRAM resource. With no
	 * /options from the loader (AppleImage4, started before this, reads properties of it that its Intel expert has no
	 * name for), an empty one goes in now: kexts such as AppleSystemPolicy wait for an IODTNVRAM before they start,
	 * and the boot waits for them. Its variables live in memory only (no NVRAM controller).
	 */
	if (IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane)) {
		options->release();
	} else if (IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane)) {
		IORegistryEntry *entry = new IORegistryEntry;
		if (entry && entry->init()) {
			entry->setName("options");
			entry->attachToParent(root, gIODTPlane);
		}
		OSSafeReleaseNULL(entry);
		root->release();
	}
	publishNVRAM();
	registerNVRAMController(NULL);
	if (IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane)) {
		xnu_import_nvram(options);
		options->release();
	}

	xnu_import_files();
	bool hasGpuNub = xnu_publish_gpu(this);
	xnu_publish_dgpu(this);
	xnu_publish_display(this, hasGpuNub);

	IOLog("XnuPlatform: hosted by Linux, %u CPU(s)\n", max_cpus_from_firmware);
	registerService();

	/*
	 * No sleep: XNU's CPUs are not IOCPUs here (no CPU kext), so a sleep panics in IOCPUSleepKernel ("Attempting to
	 * sleep before all CPUS are registered"), and Linux, not macOS, owns the machine's power. macOS's idle sleep came
	 * after about 13 minutes on the Razer; the display's sleep is Linux's screen program's business too.
	 */
	if (IOPMrootDomain *root = getPMRootDomain()) {
		IOPMDriverAssertionID id = root->createPMAssertion(
			kIOPMDriverAssertionPreventSystemIdleSleepBit | kIOPMDriverAssertionPreventDisplaySleepBit,
			kIOPMDriverAssertionLevelOn, this, "xnulinux: Linux owns the machine's sleep");
		IOLog("XnuPlatform: idle and display sleep prevented (assertion %#llx)\n", (unsigned long long)id);
	}
	return true;
}

/*
 * NVRAM variables a booter sets in the firmware's store before XNU starts, those of a GUID other than Apple's own
 * (Apple's secure boot GUID: the Image4 environment AppleImage4 verifies the system volume's root hash manifest in,
 * ApBoardID, ApChipID, ApECID, ...). x86/xnu86 hands them over in /chosen/xnulinux-nvram, the GUID in its "guid"
 * property (a device tree property's name has 31 characters at most); they go into IODTNVRAM as "<guid>:<name>".
 * Its CHRP image, from the loader, keeps Apple's own GUID only.
 */
static void
xnu_import_nvram(IORegistryEntry *options)
{
	IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	OSIterator *children = chosen ? chosen->getChildIterator(gIODTPlane) : NULL;
	unsigned int count = 0, failed = 0;

	while (IORegistryEntry *node = children ? OSDynamicCast(IORegistryEntry, children->getNextObject()) : NULL) {
		const char *nodeName = node->getName(gIODTPlane);
		OSData *guid = OSDynamicCast(OSData, node->getProperty("guid"));

		if (nodeName == NULL || strcmp(nodeName, "xnulinux-nvram") != 0 || guid == NULL || guid->getLength() != 37 ||
		    ((const char *)guid->getBytesNoCopy())[36] != 0) {
			continue;
		}
		OSDictionary *props = node->dictionaryWithProperties();
		OSCollectionIterator *keys = props ? OSCollectionIterator::withCollection(props) : NULL;
		while (const OSSymbol *key = keys ? OSDynamicCast(OSSymbol, keys->getNextObject()) : NULL) {
			OSData *value = OSDynamicCast(OSData, props->getObject(key));
			char full[128];

			if (value == NULL || key->isEqualTo("name") || key->isEqualTo("guid")) {
				continue;
			}
			snprintf(full, sizeof(full), "%s:%s", (const char *)guid->getBytesNoCopy(), key->getCStringNoCopy());
			const OSSymbol *fullKey = OSSymbol::withCString(full);
			if (fullKey && options->setProperty(fullKey, value)) {
				count++;
			} else {
				failed++;
				IOLog("XnuPlatform: NVRAM did not take %s\n", full);
			}
			OSSafeReleaseNULL(fullKey);
		}
		OSSafeReleaseNULL(keys);
		OSSafeReleaseNULL(props);
	}
	OSSafeReleaseNULL(children);
	OSSafeReleaseNULL(chosen);
	if (count || failed) {
		IOLog("XnuPlatform: %u NVRAM variable(s) from the loader, %u refused\n", count, failed);
	}
}

/*
 * The screen (x86/xnu86's fb=): a nub for the boot framebuffer, which a Mac's firmware leaves in boot_args' Video and
 * a graphics driver takes over. Here there is no graphics card: IOGraphics' own IOBootFramebuffer (this kext's
 * personality, its class Apple's) drives it, a framebuffer at one mode with no acceleration, as WindowServer's
 * display. "AAPL,boot-display" makes it the console's.
 */
static void
xnu_publish_display(IOPlatformExpert *platform, bool hasGpuNub)
{
	PE_Video video;
	IOPlatformDevice *nub;

	/*
	 * say when the screen's drivers come up: its IOFramebuffer, the display IOGraphics finds on it, and the GPU
	 * wrangler WindowServer waits for (GPUWranglerOpenWithTimeout) before it opens a display; and the HID event
	 * drivers that take XnuHID's keyboard and pointer
	 */
	static const char *const watched[] = {
		"IOFramebuffer", "IODisplay", "AppleGPUWrangler", "IOAccelerator", "XnuDrm", "IOHIDEventDriver"
	};
	for (const char *cls : watched) {
		IOService::addMatchingNotification(gIOFirstPublishNotification, IOService::serviceMatching(cls),
		    [](void *, void *, IOService *svc, IONotifier *) -> bool {
			IOLog("XnuPlatform: %s is up\n", svc->getMetaClass()->getClassName());
			return true;
		}, NULL, NULL, 0);
	}
	if (platform->getConsoleInfo(&video) != kIOReturnSuccess || video.v_baseAddr == 0 || video.v_display != 1) {
		IOLog("XnuPlatform: no screen from the loader (fb=)\n");
		return;
	}
	if (hasGpuNub) {
		/* GPU mode: XnuFramebuffer attaches to the same sgx nub under IOResources as XnuCpuMetalAccelerator */
		IOLog("XnuPlatform: screen %lux%lu, %lu bits, at 0x%llx (shared with sgx)\n",
		    video.v_width, video.v_height, video.v_depth, (unsigned long long)video.v_baseAddr);
		return;
	}
	nub = new IOPlatformDevice;
	if (nub == NULL || !nub->init()) {
		OSSafeReleaseNULL(nub);
		return;
	}
	nub->setName("xnulinux-display");
	nub->setProperty("AAPL,boot-display", kOSBooleanTrue);
	if (IODeviceMemory *mem = IODeviceMemory::withRange(video.v_baseAddr & ~3ULL,
	    (IOByteCount)video.v_rowBytes * video.v_height)) {
		if (OSArray *ranges = OSArray::withObjects((const OSObject **)&mem, 1)) {
			nub->setDeviceMemory(ranges);
			ranges->release();
		}
		mem->release();
	}
	uint32_t test = 0;
	if (PE_parse_boot_argn("xnulinux_fbtest", &test, sizeof(test)) && test) {
		/* a test pattern, to see the screen reach Linux before any driver draws: bands of red, green, blue, white */
		IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(video.v_baseAddr & ~3ULL,
		    (IOByteCount)video.v_rowBytes * video.v_height, kIODirectionInOut);
		IOMemoryMap *map = md ? md->map(kIOMapWriteCombineCache) : NULL;
		if (map) {
			static const uint32_t colors[4] = { 0x00ff0000, 0x0000ff00, 0x000000ff, 0x00ffffff };
			for (unsigned long y = 0; y < video.v_height; y++) {
				uint32_t *row = (uint32_t *)(map->getVirtualAddress() + y * video.v_rowBytes);
				for (unsigned long x = 0; x < video.v_width; x++) {
					row[x] = colors[(y * 4 / video.v_height + x * 4 / video.v_width) % 4];
				}
			}
			IOLog("XnuPlatform: test pattern on the screen\n");
		}
		OSSafeReleaseNULL(map);
		OSSafeReleaseNULL(md);
	}
	if (nub->attach(platform)) {
		nub->registerService();
		IOLog("XnuPlatform: screen %lux%lu, %lu bits, at 0x%llx\n", video.v_width, video.v_height, video.v_depth,
		    (unsigned long long)video.v_baseAddr);
	}
	nub->release();
}

/*
 * The host GPU (x86/xnu86's gpu_model=, /chosen/xnulinux-gpu): an IOPlatformDevice named "sgx" attached under
 * IOResources so AppleGPUWrangler groups both XnuCpuMetalAccelerator (IOAccelerator) and XnuFramebuffer
 * (IOFramebuffer) into one GPU object, letting CoreDisplay attach its Metal compositor and DisplayPipe scanout.
 */
static bool
xnu_publish_gpu_node(IOPlatformExpert *platform, const char *dtPath, const char *nubName, const char *compatStr, uint32_t slot, bool primary)
{
	IORegistryEntry *node = IORegistryEntry::fromPath(dtPath, gIODTPlane);
	OSData *model = node ? OSDynamicCast(OSData, node->getProperty("model")) : NULL;

	if (model == NULL || model->getLength() <= 1) {
		OSSafeReleaseNULL(node);
		return false;
	}
	IOService *nub = new IOService;
	if (nub == NULL || !nub->init()) {
		OSSafeReleaseNULL(nub);
		OSSafeReleaseNULL(node);
		return false;
	}
	nub->setName(nubName);
	nub->setLocation(primary ? "0" : "1");
	if (OSData *compat = OSData::withBytes(compatStr, (unsigned int)strlen(compatStr) + 1)) {
		nub->setProperty("compatible", compat);
		compat->release();
	}
	nub->setProperty("model", model);
	static const uint8_t displayClassCode[4] = {0x00, 0x00, 0x03, 0x00};
	if (OSData *cc = OSData::withBytes(displayClassCode, sizeof(displayClassCode))) {
		nub->setProperty("class-code", cc);
		cc->release();
	}
	nub->setProperty("XnuGpuSlot", (unsigned long long)slot, 32);
	if (primary) {
		PE_Video video;
		if (platform->getConsoleInfo(&video) == kIOReturnSuccess && video.v_baseAddr != 0 && video.v_display == 1) {
			nub->setProperty("AAPL,boot-display", kOSBooleanTrue);
		}
	}
	if (IORegistryEntry *dtRoot = IORegistryEntry::fromPath("/", gIODTPlane)) {
		nub->attachToParent(dtRoot, gIODTPlane);
		dtRoot->release();
	}
	IOService *parent = IOService::getResourceService();
	if (!parent) parent = platform;
	bool attached = nub->attach(parent);
	if (attached) {
		nub->registerService();
		IOLog("XnuPlatform: %s nub published on %s (%.*s, slot %u)\n",
		    primary ? "GPU+display" : "Discrete GPU", parent->getName(),
		    (int)model->getLength(), (const char *)model->getBytesNoCopy(), (unsigned)slot);
	}
	nub->release();
	node->release();
	return attached;
}

static bool
xnu_publish_gpu(IOPlatformExpert *platform)
{
	return xnu_publish_gpu_node(platform, "/chosen/xnulinux-gpu", "sgx", "xnulinux,gpu", 0, true);
}

static void
xnu_publish_dgpu(IOPlatformExpert *platform)
{
	xnu_publish_gpu_node(platform, "/chosen/xnulinux-dgpu", "sgx", "xnulinux,dgpu", 1, false);
}

/*
 * The names sysctl gives (hw.machine, hw.model, hw.product, hw.target) are an Intel Mac's: the architecture, the
 * model x86/xnu86 puts in the device tree (model=, MacPro7,1 by default), and the bridge (T2) model, of which a
 * Mac without a T2 has none. launchd's libignition reads hw.target first and gives up when it fails ("failed to query
 * hardware target"), as IOPlatformExpert's own answer does.
 */
static bool
xnu_platform_string(IOService *root, const char *key, char *name, int maxLength)
{
	OSData *prop = root ? OSDynamicCast(OSData, root->getProperty(key)) : NULL;

	if (prop == NULL || prop->getLength() == 0 || maxLength <= 0) {
		return false;
	}
	unsigned int n = prop->getLength() + 1;     /* the property's bytes, NUL or not */

	strlcpy(name, (const char *)prop->getBytesNoCopy(), n < (unsigned int)maxLength ? n : (unsigned int)maxLength);
	return true;
}

bool
XnuPlatform::getMachineName(char *name, int maxLength)
{
	strlcpy(name, "x86_64", maxLength);
	return true;
}

bool
XnuPlatform::getModelName(char *name, int maxLength)
{
	if (!xnu_platform_string(getProvider(), "model", name, maxLength)) {
		strlcpy(name, "XnuLinux1,1", maxLength);
	}
	return true;
}

bool
XnuPlatform::getProductName(char *name, int maxLength)
{
	return getModelName(name, maxLength);
}

bool
XnuPlatform::getTargetName(char *name, int maxLength)
{
	if (!xnu_platform_string(getProvider(), "bridge-model", name, maxLength)) {
		strlcpy(name, "", maxLength);
	}
	return true;
}

void
XnuPlatform::getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs)
{
	/* the loader's time of day plus the time since (XNU's uptime starts close enough to it) */
	uint64_t up;
	absolutetime_to_nanoseconds(mach_absolute_time(), &up);
	up += utcNsecs;
	*secs = (clock_sec_t)(utcSecs + up / NSEC_PER_SEC);
	*nsecs = (clock_nsec_t)(up % NSEC_PER_SEC);
}

/*
 * haltRestart is IOPlatformExpert's: there is no PE_halt_restart, so a halt or a restart is left to XNU, whose
 * halt_all_cpus hands the CPU back to Linux when hosted.
 */

static kern_return_t
xnu_platform_start(kmod_info_t *, void *)
{
	return KERN_SUCCESS;
}

static kern_return_t
xnu_platform_stop(kmod_info_t *, void *)
{
	return KERN_SUCCESS;
}

extern "C" {
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.xnulinux.driver.XnuPlatform, "1.0.0",
    xnu_platform_start, xnu_platform_stop)
}

/*
 * The loader's files for macOS's Data volume (/chosen/xnulinux-files: "plist", the physical address of x86/xnu86's
 * files= copy, and "size"): an XML plist, an array of dicts with "path" (relative to the Data volume, as
 * x86/tools/macos-files.py writes it), "data", "uid", "gid" and "mode". files.cpp writes them once their folders exist.
 * The parsed plist stays for the kext's life: the files' bytes are its.
 */
static bool
xnu_file_path_ok(const char *p)
{
	size_t n = strlen(p);

	if (n == 0 || p[0] == '/' || p[n - 1] == '/' || n + sizeof("/System/Volumes/Data/") > XNU_FILE_PATH) {
		return false;
	}
	for (size_t i = 0; i + 1 < n; i++) {
		if ((p[i] == '.' && p[i + 1] == '.') || (p[i] == '/' && p[i + 1] == '/')) {
			return false;
		}
	}
	return true;
}

static void
xnu_import_files(void)
{
	IORegistryEntry *node = IORegistryEntry::fromPath("/chosen/xnulinux-files", gIODTPlane);
	OSData *pap = node ? OSDynamicCast(OSData, node->getProperty("plist")) : NULL;
	OSData *sizep = node ? OSDynamicCast(OSData, node->getProperty("size")) : NULL;
	uint64_t pa = 0;
	uint32_t size = 0;

	if (pap && sizep && pap->getLength() == sizeof(pa) && sizep->getLength() == sizeof(size)) {
		memcpy(&pa, pap->getBytesNoCopy(), sizeof(pa));
		memcpy(&size, sizep->getBytesNoCopy(), sizeof(size));
	}
	OSSafeReleaseNULL(node);
	if (pa == 0 || size == 0) {
		return;         /* no files= */
	}

	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, size + 1, kIODirectionIn);
	IOMemoryMap *map = md ? md->map(kIOMapCopybackCache) : NULL;
	char *xml = (char *)IOMalloc(size + 1);
	OSObject *obj = NULL;
	OSString *error = NULL;

	if (map && xml) {
		memcpy(xml, (const void *)map->getVirtualAddress(), size);
		xml[size] = 0;
		obj = OSUnserializeXML(xml, size + 1, &error);
	}
	if (xml) {
		IOFree(xml, size + 1);
	}
	OSSafeReleaseNULL(map);
	OSSafeReleaseNULL(md);

	OSArray *list = OSDynamicCast(OSArray, obj);
	if (list == NULL) {
		IOLog("XnuPlatform: the loader's files (%u bytes at 0x%llx) are not a plist array: %s\n", size,
		    (unsigned long long)pa, error ? error->getCStringNoCopy() : "not mapped");
		OSSafeReleaseNULL(error);
		OSSafeReleaseNULL(obj);
		return;
	}
	OSSafeReleaseNULL(error);

	unsigned int n = list->getCount(), used = 0;
	struct xnu_file *files = n ? (struct xnu_file *)IOMallocZero(n * sizeof(*files)) : NULL;
	if (files == NULL) {
		obj->release();
		return;
	}
	for (unsigned int i = 0; i < n; i++) {
		OSDictionary *d = OSDynamicCast(OSDictionary, list->getObject(i));
		OSString *path = d ? OSDynamicCast(OSString, d->getObject("path")) : NULL;
		OSData *data = d ? OSDynamicCast(OSData, d->getObject("data")) : NULL;
		OSNumber *uid = d ? OSDynamicCast(OSNumber, d->getObject("uid")) : NULL;
		OSNumber *gid = d ? OSDynamicCast(OSNumber, d->getObject("gid")) : NULL;
		OSNumber *mode = d ? OSDynamicCast(OSNumber, d->getObject("mode")) : NULL;
		const char *p = path ? path->getCStringNoCopy() : NULL;

		/* a path inside the Data volume: relative, no "..", no empty part */
		if (p == NULL || data == NULL || uid == NULL || gid == NULL || mode == NULL || !xnu_file_path_ok(p)) {
			IOLog("XnuPlatform: the loader's file %u is not a path, data, uid, gid and mode: left out\n", i);
			continue;
		}
		struct xnu_file *f = &files[used++];
		snprintf(f->path, sizeof(f->path), "/System/Volumes/Data/%s", p);
		f->data = data->getBytesNoCopy();
		f->len = data->getLength();
		f->uid = uid->unsigned32BitValue();
		f->gid = gid->unsigned32BitValue();
		f->mode = mode->unsigned32BitValue();
	}
	IOLog("XnuPlatform: %u file(s) from the loader for the Data volume\n", used);
	if (used == 0) {
		IOFree(files, n * sizeof(*files));
		obj->release();
		return;
	}
	xnu_files_start(files, used);   /* files and the plist stay: the writer's */
}
