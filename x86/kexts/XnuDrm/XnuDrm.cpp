// SPDX-License-Identifier: APSL-2.0
// XnuDrm: the hosted macOS's door to the Linux host's GPU (the DRM bridge, gpu/xnu-drm). A process opens a user client
// (libxnudrm, inside Mesa's Venus driver); each of its requests is one host call (linux64_hostcall -> xnu86 -> fki_hostcall)
// answered by xnudrmd, the Linux service that serves Intel or NVIDIA via virglrenderer Venus. Buffer mappings come back as
// the physical pages Linux mapped, which this kext maps into the calling task: the process and the GPU share the memory.
//
// Methods (IOConnectCallScalarMethod):
//   0 call(in_ptr, in_len, out_ptr, out_max) -> reply_len   a message for xnudrmd (xnudrm_proto.h), client id filled in
//   1 map(gem_handle, size) -> (user address, map id)        XNUDRM_MAP, then the pages mapped into the task
//   2 unmap(map id)
//   3 setCaps(struct)   what the Metal device can do, for the processes that start later (property "XnuMetalCaps")
//   4 guestBlob(user address, size) -> (gem_handle, resource id)   the task's own pages, wired, as a resource of the GPU
//     (XNUDRM_GUEST_BLOB): gone with the handle's GEM_CLOSE or the client; unwired once Linux holds them no more
#undef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 0
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <libkern/copyio.h>
#include <sys/kauth.h>
#include "../../../gpu/xnu-drm/xnudrm_proto.h"

extern "C" long linux64_hostcall(const void *req, unsigned long len, void *reply, unsigned long max);

static IOLock *gCallLock;	// one host call at a time (the bounce buffers are shared)
static uint8_t *gIn, *gOut;	// XNUDRM_MAX_MSG + header each

// A message to xnudrmd and its reply (both in gIn/gOut, under gCallLock). Returns the reply's length or -errno.
static long hostcall(unsigned long len)
{
	long r = linux64_hostcall(gIn, len, gOut, sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG);
	if (r >= 0 && ((size_t)r < sizeof(xnudrm_hdr) || ((xnudrm_hdr *)gOut)->magic != XNUDRM_MAGIC)) r = -EPROTO;
	return r;
}

// The physical ranges of md's `size` bytes into rg (at most `max`), their count in *nr.
static IOReturn blobRanges(IOMemoryDescriptor *md, uint64_t size, xnudrm_range *rg, uint64_t max, uint64_t *nr)
{
	uint64_t off = 0;
	*nr = 0;
	while (off < size) {
		IOByteCount len = 0;
		addr64_t pa = md->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
		if (!pa || !len || ((pa | len) & 0xfff)) return kIOReturnVMError;
		if (len > size - off) len = size - off;
		if (*nr && rg[*nr - 1].pa + rg[*nr - 1].len == pa) rg[*nr - 1].len += len;
		else if (*nr == max) return kIOReturnNoSpace;
		else rg[(*nr)++] = (xnudrm_range){ pa, len };
		off += len;
	}
	return kIOReturnSuccess;
}

// The wiring of one set of pages, shared by the guest blobs over them. After the last blob is gone it stays until the
// host says it holds none of the pages (XNUDRM_GUEST_BLOB_HELD, asked then and every 100 ms): a driver's import can
// outlive the resource.
struct Wiring { IOMemoryDescriptor *md; xnudrm_range *rg; uint64_t nr; unsigned blobs; Wiring *next; };
static IOLock *gWiringLock;	// taken inside gCallLock, never around it
static Wiring *gWirings;

// A use of the wiring of md's pages (the nr ranges at rg): the one there is, or a new one. md is prepared, and the
// caller's reference goes with it.
static Wiring *wiringUse(IOMemoryDescriptor *md, const xnudrm_range *rg, uint64_t nr)
{
	Wiring *n = (Wiring *)IOMallocData(sizeof(Wiring));
	xnudrm_range *copy = (xnudrm_range *)IOMallocData(nr * sizeof(*rg));
	Wiring *w = nullptr;
	IOLockLock(gWiringLock);
	for (w = gWirings; w; w = w->next) if (w->nr == nr && !memcmp(w->rg, rg, nr * sizeof(*rg))) break;
	if (w) {
		w->blobs++;
	} else if (n && copy) {
		memcpy(copy, rg, nr * sizeof(*rg));
		*n = (Wiring){ md, copy, nr, 1, gWirings };
		gWirings = w = n;
		n = nullptr; copy = nullptr; md = nullptr;
	}
	IOLockUnlock(gWiringLock);
	if (n) IOFreeData(n, sizeof(Wiring));
	if (copy) IOFreeData(copy, nr * sizeof(*rg));
	if (md) { md->complete(); md->release(); }	// the pages are wired by the one found, or nothing took them
	return w;
}

static void wiringDrop(Wiring *w)
{
	IOLockLock(gWiringLock);
	if (!--w->blobs) IOLockWakeup(gWiringLock, &gWirings, true);
	IOLockUnlock(gWiringLock);
}

static bool hostHolds(const Wiring *w)
{
	IOLockLock(gCallLock);
	xnudrm_hdr *h = (xnudrm_hdr *)gIn;
	*h = (xnudrm_hdr){ .magic = XNUDRM_MAGIC, .op = XNUDRM_GUEST_BLOB_HELD, .payload_len = (uint32_t)(w->nr * sizeof(xnudrm_range)) };
	memcpy(gIn + sizeof(*h), w->rg, h->payload_len);
	long n = hostcall(sizeof(*h) + h->payload_len);
	const xnudrm_hdr *r = (const xnudrm_hdr *)gOut;
	bool held = n < 0 || r->status || r->arg0;	// no answer: held
	IOLockUnlock(gCallLock);
	return held;
}

static bool wiringUnused()
{
	for (Wiring *w = gWirings; w; w = w->next) if (!w->blobs) return true;
	return false;
}

// Only this thread takes a wiring off the list, so one it looks at stays while the lock is dropped.
static void wiringThread(void *, wait_result_t)
{
	IOLockLock(gWiringLock);
	for (;;) {
		while (!wiringUnused()) IOLockSleep(gWiringLock, &gWirings, THREAD_UNINT);
		for (Wiring *w = gWirings, *next; w; w = next) {
			bool held = true;
			if (!w->blobs) {
				IOLockUnlock(gWiringLock);
				held = hostHolds(w);
				IOLockLock(gWiringLock);
			}
			next = w->next;
			if (held || w->blobs) continue;
			for (Wiring **pp = &gWirings; *pp; pp = &(*pp)->next) if (*pp == w) { *pp = next; break; }
			IOLockUnlock(gWiringLock);
			w->md->complete();
			w->md->release();
			IOFreeData(w->rg, w->nr * sizeof(xnudrm_range));
			IOFreeData(w, sizeof(Wiring));
			IOLockLock(gWiringLock);
		}
		if (wiringUnused()) {
			IOLockUnlock(gWiringLock);
			IOSleep(100);
			IOLockLock(gWiringLock);
		}
	}
}

class XnuDrm : public IOService {
	OSDeclareDefaultStructors(XnuDrm)
public:
	bool start(IOService *provider) override;
};

class AGXDeviceUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AGXDeviceUserClient)
	task_t fTask = nullptr;
	uint32_t fClient = 0;		// xnudrmd's client id (0: not open)
	uint32_t fSlot = 0;		// GPU slot (0: iGPU, 1: dGPU)
	struct Slot { uint64_t id; IOMemoryMap *map; IOMemoryDescriptor *md; };
	IOLock *fLock = nullptr;	// fSlots, fBlobs
	Slot *fSlots = nullptr;
	unsigned fNSlots = 0;
	long simple(uint32_t op, uint64_t a0, uint64_t a1, xnudrm_hdr *reply);
	IOReturn doCall(IOExternalMethodArguments *a);
	IOReturn doMap(IOExternalMethodArguments *a);
	IOReturn doUnmap(IOExternalMethodArguments *a);
	IOReturn doSetCaps(IOExternalMethodArguments *a);
	struct Blob { uint64_t handle; Wiring *w; };
	Blob *fBlobs = nullptr;
	unsigned fNBlobs = 0;
	IOReturn doGuestBlob(IOExternalMethodArguments *a);
	Wiring *takeBlob(uint64_t handle);
public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
	bool start(IOService *provider) override;
	IOReturn clientClose() override;
	void free() override;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
	    OSObject *target, void *reference) override;
};

OSDefineMetaClassAndStructors(XnuDrm, IOService)
OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient)

static bool bridgeInit()
{
	if (gCallLock) return true;
	gIn = (uint8_t *)IOMallocData(sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG);
	gOut = (uint8_t *)IOMallocData(sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG);
	gWiringLock = IOLockAlloc();
	thread_t thread;
	if (!gIn || !gOut || !gWiringLock || kernel_thread_start(wiringThread, nullptr, &thread) != KERN_SUCCESS) return false;
	thread_deallocate(thread);
	gCallLock = IOLockAlloc();
	return gCallLock != nullptr;
}

static bool gpuDrmEnabled()
{
	const char *paths[] = { "/chosen/xnulinux-gpu", "/chosen/xnulinux-dgpu" };
	for (unsigned i = 0; i < 2; i++) {
		IORegistryEntry *node = IORegistryEntry::fromPath(paths[i], gIODTPlane);
		if (!node) continue;
		OSData *drm = OSDynamicCast(OSData, node->getProperty("drm"));
		uint32_t on = 0;
		if (drm && drm->getLength() == sizeof(on)) memcpy(&on, drm->getBytesNoCopy(), sizeof(on));
		node->release();
		if (on != 0) return true;
	}
	return false;
}

bool XnuDrm::start(IOService *provider)
{
	if (!IOService::start(provider)) return false;
	if (!gpuDrmEnabled()) {
		IOLog("XnuDrm: disabled (no /chosen/xnulinux-gpu drm)\n");
		return false;
	}
	if (!bridgeInit()) return false;
	setProperty("IOUserClientClass", "AGXDeviceUserClient");
	registerService();
	IOLog("XnuDrm: GPU bridge ready\n");
	return true;
}

bool AGXDeviceUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	// only libxnudrm's opens (type 'XNDR'): Metal or anything else opening the accelerator gets no bridge client
	if (type != XNUDRM_CONNECT_TYPE) return false;
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
	if (!bridgeInit()) return false;	// opened on the accelerator before XnuDrm started
	if (!(fLock = IOLockAlloc())) return false;
	fTask = owningTask;
	return true;
}

bool AGXDeviceUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) return false;
	fSlot = 0;
	if (provider) {
		if (OSNumber *sn = OSDynamicCast(OSNumber, provider->getProperty("XnuGpuSlot")))
			fSlot = sn->unsigned32BitValue();
	}
	xnudrm_hdr r;
	long n = simple(XNUDRM_OPEN, XNUDRM_VERSION, fSlot, &r);
	if (n < 0 || r.status) {
		IOLog("XnuDrm: xnudrmd did not open a client for slot %u (%ld, %d)\n", fSlot, n, n < 0 ? 0 : r.status);
		return false;
	}
	fClient = r.client;
	return true;
}

// A message without payload; the reply's header into *reply.
long AGXDeviceUserClient::simple(uint32_t op, uint64_t a0, uint64_t a1, xnudrm_hdr *reply)
{
	IOLockLock(gCallLock);
	xnudrm_hdr *h = (xnudrm_hdr *)gIn;
	*h = (xnudrm_hdr){ .magic = XNUDRM_MAGIC, .op = op, .client = fClient, .arg0 = a0, .arg1 = a1 };
	long n = hostcall(sizeof(*h));
	if (n >= 0) *reply = *(xnudrm_hdr *)gOut;
	IOLockUnlock(gCallLock);
	return n;
}

IOReturn AGXDeviceUserClient::doCall(IOExternalMethodArguments *a)
{
	user_addr_t in = a->scalarInput[0], out = a->scalarInput[2];
	uint64_t inlen = a->scalarInput[1], outmax = a->scalarInput[3];
	if (inlen < sizeof(xnudrm_hdr) || inlen > sizeof(xnudrm_hdr) + XNUDRM_MAX_MSG) return kIOReturnBadArgument;
	IOLockLock(gCallLock);
	IOReturn ret = kIOReturnSuccess;
	xnudrm_hdr *h = (xnudrm_hdr *)gIn;
	long n = -1;
	uint64_t closed = 0;
	if (copyin(in, gIn, inlen)) { ret = kIOReturnVMError; goto out; }
	h->magic = XNUDRM_MAGIC;
	h->client = fClient;
	h->payload_len = (uint32_t)(inlen - sizeof(*h));
	if (h->op != XNUDRM_IOCTL && h->op != XNUDRM_FENCE_WAIT && h->op != XNUDRM_FENCE_CLOSE) { ret = kIOReturnUnsupported; goto out; }
	n = hostcall(inlen);
	if (n < 0) { IOLog("XnuDrm: host call failed (%ld)\n", n); ret = kIOReturnNotResponding; goto out; }
	if (h->op == XNUDRM_IOCTL && (h->arg0 & 0xff) == 0x09 && h->payload_len >= 4 && !((xnudrm_hdr *)gOut)->status)
		closed = *(uint32_t *)(gIn + sizeof(*h));	// DRM_IOCTL_GEM_CLOSE's handle
	if ((uint64_t)n > outmax) { ret = kIOReturnNoSpace; goto out; }
	if (copyout(gOut, out, n)) { ret = kIOReturnVMError; goto out; }
	a->scalarOutput[0] = n;
out:
	IOLockUnlock(gCallLock);
	if (closed) {
		Wiring *w = takeBlob(closed);
		if (w) wiringDrop(w);
	}
	return ret;
}

// The client's guest blob of this GEM handle, out of its table.
Wiring *AGXDeviceUserClient::takeBlob(uint64_t handle)
{
	Wiring *w = nullptr;
	IOLockLock(fLock);
	for (unsigned i = 0; i < fNBlobs && !w; i++) {
		if (fBlobs[i].w && fBlobs[i].handle == handle) {
			w = fBlobs[i].w;
			fBlobs[i] = (Blob){};
		}
	}
	IOLockUnlock(fLock);
	return w;
}

IOReturn AGXDeviceUserClient::doMap(IOExternalMethodArguments *a)
{
	uint64_t handle = a->scalarInput[0], size = a->scalarInput[1];
	bool blob = false;
	IOLockLock(fLock);
	for (unsigned i = 0; i < fNBlobs && !blob; i++) blob = fBlobs[i].w && fBlobs[i].handle == handle;
	IOLockUnlock(fLock);
	if (blob) return kIOReturnNotPermitted;	// the task has these pages already; a second mapping would outlive their wiring
	IOLockLock(gCallLock);
	xnudrm_hdr *h = (xnudrm_hdr *)gIn;
	*h = (xnudrm_hdr){ .magic = XNUDRM_MAGIC, .op = XNUDRM_MAP, .client = fClient, .arg0 = handle, .arg1 = size };
	long n = hostcall(sizeof(*h));
	xnudrm_hdr *r = (xnudrm_hdr *)gOut;
	if (n < (long)sizeof(xnudrm_hdr) || r->status) {
		int rstatus = (n >= (long)sizeof(xnudrm_hdr)) ? r->status : 0;
		IOLockUnlock(gCallLock);
		IOLog("XnuDrm: map of handle %llu failed (%ld, %d)\n", handle, n, rstatus);
		return kIOReturnNoMemory;
	}
	uint64_t id = r->arg0;
	const bool cached = (r->flags & XNUDRM_MAP_CACHED) != 0;
	size_t avail = (size_t)n - sizeof(xnudrm_hdr);
	if (r->payload_len != avail || r->payload_len == 0 || (r->payload_len % sizeof(xnudrm_range)) != 0) {
		IOLockUnlock(gCallLock);
		xnudrm_hdr ur;
		simple(XNUDRM_UNMAP, id, 0, &ur);
		return kIOReturnBadArgument;
	}
	uint32_t nr = r->payload_len / sizeof(xnudrm_range);
	IOAddressRange *ranges = (IOAddressRange *)IOMallocData(nr * sizeof(IOAddressRange));
	if (!ranges) {
		IOLockUnlock(gCallLock);
		xnudrm_hdr ur;
		simple(XNUDRM_UNMAP, id, 0, &ur);
		return kIOReturnNoMemory;
	}
	const xnudrm_range *rg = (const xnudrm_range *)(gOut + sizeof(xnudrm_hdr));
	for (uint32_t i = 0; i < nr; i++) ranges[i] = (IOAddressRange){ rg[i].pa, rg[i].len };
	IOLockUnlock(gCallLock);

	// Linux's pages, outside of XNU's own memory: cached only where Linux maps them so (write-combined and device memory
	// stays uncached: the GPU need not see what sits in a CPU's cache). Not kIOMapCopybackCache: XNU takes that for "the
	// default", which is uncached for memory it does not manage.
	IOOptionBits opts = kIODirectionInOut;
	opts |= kIOMemoryTypePhysical64;
	opts |= kIOMemoryMapperNone;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRanges(ranges, nr, opts, nullptr);
	IOFreeData(ranges, nr * sizeof(IOAddressRange));
	IOMemoryMap *map = md ? md->createMappingInTask(fTask, 0, kIOMapAnywhere |
	    (cached ? kIOMapCopybackInnerCache : kIOMapInhibitCache)) : nullptr;
	if (!map) {
		if (md) md->release();
		xnudrm_hdr ur;
		simple(XNUDRM_UNMAP, id, 0, &ur);
		return kIOReturnNoMemory;
	}
	unsigned i;
	IOLockLock(fLock);
	for (i = 0; i < fNSlots && fSlots[i].map; i++) ;
	if (i == fNSlots) {
		unsigned nn = fNSlots ? fNSlots * 2 : 64;
		Slot *s = (Slot *)IOMallocZeroData(nn * sizeof(Slot));
		if (!s) {
			IOLockUnlock(fLock);
			map->release();
			md->release();
			xnudrm_hdr ur;
			simple(XNUDRM_UNMAP, id, 0, &ur);
			return kIOReturnNoMemory;
		}
		if (fSlots) { memcpy(s, fSlots, fNSlots * sizeof(Slot)); IOFreeData(fSlots, fNSlots * sizeof(Slot)); }
		fSlots = s; fNSlots = nn;
	}
	fSlots[i] = (Slot){ id, map, md };
	IOLockUnlock(fLock);
	a->scalarOutput[0] = map->getAddress();
	a->scalarOutput[1] = id;
	return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::doUnmap(IOExternalMethodArguments *a)
{
	uint64_t id = a->scalarInput[0];
	Slot found = {};
	IOLockLock(fLock);
	for (unsigned i = 0; i < fNSlots && !found.map; i++) {
		if (fSlots[i].map && fSlots[i].id == id) {
			found = fSlots[i];
			fSlots[i] = (Slot){};
		}
	}
	IOLockUnlock(fLock);
	if (!found.map) return kIOReturnBadArgument;
	found.map->release();	// unmaps from the task before Linux lets go of the pages
	found.md->release();
	xnudrm_hdr r;
	simple(XNUDRM_UNMAP, id, 0, &r);
	return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::doGuestBlob(IOExternalMethodArguments *a)
{
	uint64_t va = a->scalarInput[0], size = a->scalarInput[1];
	const uint64_t maxr = XNUDRM_MAX_MSG / sizeof(xnudrm_range);
	if (!size || ((va | size) & 0xfff) || size > (1ull << 30)) return kIOReturnBadArgument;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(va, size, kIODirectionInOut, fTask);
	if (!md) return kIOReturnNoMemory;
	if (md->prepare() != kIOReturnSuccess) { md->release(); return kIOReturnVMError; }
	IOLockLock(gCallLock);
	xnudrm_hdr *h = (xnudrm_hdr *)gIn;
	xnudrm_range *rg = (xnudrm_range *)(gIn + sizeof(*h));
	uint64_t nr = 0;
	IOReturn ret = blobRanges(md, size, rg, maxr, &nr);
	if (ret != kIOReturnSuccess) {
		IOLockUnlock(gCallLock);
		md->complete();
		md->release();
		return ret;
	}
	Wiring *w = wiringUse(md, rg, nr);
	// its slot, taken before the host knows the pages (handle 0: no GEM handle yet)
	unsigned slot = 0;
	IOLockLock(fLock);
	if (w) for (; slot < fNBlobs && fBlobs[slot].w; slot++) ;
	if (w && slot == fNBlobs) {
		unsigned nn = fNBlobs ? fNBlobs * 2 : 64;
		Blob *b = (Blob *)IOMallocZeroData(nn * sizeof(Blob));
		if (b) {
			if (fBlobs) { memcpy(b, fBlobs, fNBlobs * sizeof(Blob)); IOFreeData(fBlobs, fNBlobs * sizeof(Blob)); }
			fBlobs = b; fNBlobs = nn;
		}
	}
	if (w && slot < fNBlobs) fBlobs[slot] = (Blob){ 0, w };
	else ret = kIOReturnNoMemory;
	IOLockUnlock(fLock);
	if (ret != kIOReturnSuccess) {
		IOLockUnlock(gCallLock);
		if (w) wiringDrop(w);
		return ret;
	}
	*h = (xnudrm_hdr){ .magic = XNUDRM_MAGIC, .op = XNUDRM_GUEST_BLOB, .client = fClient,
	    .payload_len = (uint32_t)(nr * sizeof(xnudrm_range)) };
	long n = hostcall(sizeof(*h) + h->payload_len);
	xnudrm_hdr r = {};
	if (n >= 0) r = *(xnudrm_hdr *)gOut;
	IOLockUnlock(gCallLock);
	if (n < 0 || r.status) {
		IOLog("XnuDrm: guest blob of %llu bytes failed (%ld, %d)\n", size, n, n < 0 ? 0 : r.status);
		IOLockLock(fLock);
		fBlobs[slot] = (Blob){};
		IOLockUnlock(fLock);
		wiringDrop(w);	// the host may have taken the pages before it failed
		return kIOReturnNotResponding;
	}
	IOLockLock(fLock);
	fBlobs[slot].handle = r.arg0;
	IOLockUnlock(fLock);
	a->scalarOutput[0] = r.arg0;
	a->scalarOutput[1] = r.arg1;
	return kIOReturnSuccess;
}

// What the Metal device can do (a blob the Metal plugin makes and reads: gpu/xnu-cpu-metal, XcmCaps), kept on the service
// the client was opened on as the property "XnuMetalCaps". The first process to open the GPU after a boot (WindowServer)
// leaves it here once it has the device; a process that starts later takes it from the registry and does not wait for
// its own device to answer. Written once a boot, by WindowServer's user or root: it says what every later process will
// believe of the GPU.
IOReturn AGXDeviceUserClient::doSetCaps(IOExternalMethodArguments *a)
{
	if (!a->structureInput || a->structureInputSize < 16 || a->structureInputSize > 4096) return kIOReturnBadArgument;
	uid_t uid = kauth_cred_getuid(kauth_cred_get());
	if (uid != 0 && uid != 88) return kIOReturnNotPermitted;	// 88: _windowserver
	IOService *sv = getProvider();
	if (!sv) return kIOReturnNotAttached;
	OSData *d = OSData::withBytes(a->structureInput, a->structureInputSize);
	if (!d) return kIOReturnNoMemory;
	IOLockLock(gCallLock);	// written once: of two callers at once, one finds it there
	IOReturn ret = kIOReturnExclusiveAccess;
	if (!sv->getProperty("XnuMetalCaps")) ret = sv->setProperty("XnuMetalCaps", d) ? kIOReturnSuccess : kIOReturnNoMemory;
	IOLockUnlock(gCallLock);
	d->release();
	return ret;
}

IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
    OSObject *, void *)
{
	switch (selector) {
	case 0: if (a->scalarInputCount != 4 || a->scalarOutputCount != 1) return kIOReturnBadArgument; return doCall(a);
	case 1: if (a->scalarInputCount != 2 || a->scalarOutputCount != 2) return kIOReturnBadArgument; return doMap(a);
	case 2: if (a->scalarInputCount != 1) return kIOReturnBadArgument; return doUnmap(a);
	case 3: return doSetCaps(a);
	case 4: if (a->scalarInputCount != 2 || a->scalarOutputCount != 2) return kIOReturnBadArgument; return doGuestBlob(a);
	}
	return kIOReturnUnsupported;
}

IOReturn AGXDeviceUserClient::clientClose()
{
	IOLockLock(fLock);
	for (unsigned i = 0; i < fNSlots; i++) {
		if (fSlots[i].map) { fSlots[i].map->release(); fSlots[i].md->release(); fSlots[i] = (Slot){}; }
	}
	IOLockUnlock(fLock);
	if (fClient) {
		xnudrm_hdr r;
		simple(XNUDRM_CLOSE, 0, 0, &r);	// xnudrmd drops the client's mappings, fences and DRM file
		fClient = 0;
	}
	for (unsigned i = 0; i < fNBlobs; i++) {
		IOLockLock(fLock);
		Wiring *w = fBlobs[i].w;
		fBlobs[i] = (Blob){};
		IOLockUnlock(fLock);
		if (w) wiringDrop(w);
	}
	terminate();
	return kIOReturnSuccess;
}

void AGXDeviceUserClient::free()
{
	if (fSlots) IOFreeData(fSlots, fNSlots * sizeof(Slot));
	if (fBlobs) IOFreeData(fBlobs, fNBlobs * sizeof(Blob));
	if (fLock) IOLockFree(fLock);
	IOUserClient::free();
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
