// SPDX-License-Identifier: APSL-2.0
// XnuCpuMetal: the hosted macOS's Metal device & IOAccelDisplayPipe scanout accelerator (written for xnulinux, clean room).
// Metal.framework finds GPUs by watching IOServiceMatching("IOAccelerator") and loads the plugin bundle named by the service's
// MetalPluginName from /Library/GPUBundles, taking MetalPluginClassName (an IOGPUMetalDevice subclass) as the device class.
// On x86_64 macOS 26, IOGraphicsFamily's IOAccelerator has the same 267-slot vtable layout as IOService (only its destructor
// and getMetaClass differ), so subclassing IOAccelerator directly against this kernel's IOService requires no vtable patching.
//
// User clients on XnuCpuMetalAccelerator:
//   type 'XNDR' (0x584e4452): delegated to IOService::newUserClient -> AGXDeviceUserClient (XnuDrm Venus GPU bridge)
//   type 0 (IOAccelSurface): handled by XnuIntelSurfaceClient (surface API used by WindowServer)
//   type 4 (IOAccelDisplayPipe): handled by XnuDisplayPipeUserClient (CoreDisplay compositor scanout)
#undef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 0
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/graphics/IOAccelClientConnect.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include "XnuIntelSurfaceClient.h"
#include <kern/clock.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" task_t kernel_task;

static constexpr uint32_t kXnuDrmConnectType = 0x584e4452u; // 'XNDR'
static constexpr uint32_t kDisplayPipeConnectType = 4;
static constexpr uint32_t kDefaultRefreshHz = 144;

// FourCC pixel formats produced by WindowServer / CoreDisplay Metal compositor.
static constexpr uint32_t kFormatBGRA = 0x42475241u;         // 'BGRA'
static constexpr uint32_t kFormatRGBA = 0x52474241u;         // 'RGBA'
static constexpr uint32_t kFormatLosslessBGRA = 0x26424741u; // '&BGA'
static constexpr uint32_t kFormatL10R = 0x6c313072u;         // 'l10r' (BGR10A2)
static constexpr uint32_t kFormatB3A8 = 0x62336138u;         // 'b3a8' (extended-range BGR10A2)
static constexpr uint32_t kFormatRGhA = 0x52476841u;         // 'RGhA' (half-float RGBA)

// Kernel interfaces exported by com.apple.iokit.IOSurface (verified against 25G342 IOSurface.kext).
class IOSurfaceRoot;
class IOSurface;
IOSurface *ioSurfaceRootLookup(IOSurfaceRoot *, uint32_t, task_t) __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
uint64_t ioSurfaceWidth(const IOSurface *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t ioSurfaceHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t ioSurfaceBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint32_t ioSurfacePixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint32_t ioSurfacePlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfacePlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface23getPlaneBytesPerElementEj");
OSObject *ioSurfaceCopyValue(const IOSurface *, const char *, uint32_t *) __asm("__ZNK9IOSurface9copyValueEPKcPj");
int ioSurfaceSetValue(IOSurface *, const char *, const OSMetaClassBase *, uint32_t *)
    __asm("__ZN9IOSurface8setValueEPKcPK15OSMetaClassBasePj");

static uint8_t halfToByte(uint16_t h)
{
	if (h & 0x8000u) return 0; // negative
	uint32_t exp = (h >> 10) & 0x1fu;
	uint32_t mant = h & 0x3ffu;
	if (exp >= 15) return 255; // >= 1.0 or NaN/Inf
	if (exp == 0) return 0;    // subnormal (< 6e-5)
	uint32_t shift = 15 - exp;
	if (shift > 10) return 0;
	uint32_t val = ((1024u | mant) * 255u) >> (10 + shift);
	return val > 255u ? 255u : (uint8_t)val;
}

class IOAccelerator : public IOService {
	OSDeclareAbstractStructors(IOAccelerator)
};

struct AGDCClientState_t;

class AppleGraphicsDeviceControl : public IOService {
	OSDeclareAbstractStructors(AppleGraphicsDeviceControl)
public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	bool terminate(IOOptionBits options = 0) override;
	IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) override;

	virtual IOReturn doDeviceAttribute(UInt32 attribute, unsigned long *in, unsigned long inSize,
	    unsigned long *out, unsigned long *outSize) = 0;
	virtual IOReturn vendor_doDeviceAttribute(UInt32 attribute, unsigned long *in, unsigned long inSize,
	    unsigned long *out, unsigned long *outSize, AGDCClientState_t *state);
	OSMetaClassDeclareReservedUnused(AppleGraphicsDeviceControl, 0);
	OSMetaClassDeclareReservedUnused(AppleGraphicsDeviceControl, 1);
	OSMetaClassDeclareReservedUnused(AppleGraphicsDeviceControl, 2);
	OSMetaClassDeclareReservedUnused(AppleGraphicsDeviceControl, 3);
	OSMetaClassDeclareReservedUnused(AppleGraphicsDeviceControl, 4);
	OSMetaClassDeclareReservedUnused(AppleGraphicsDeviceControl, 5);
	OSMetaClassDeclareReservedUnused(AppleGraphicsDeviceControl, 6);
	OSMetaClassDeclareReservedUnused(AppleGraphicsDeviceControl, 7);

protected:
	uint8_t fAGDCPad[0x110 - sizeof(IOService)];
};
static_assert(sizeof(AppleGraphicsDeviceControl) == 0x110, "AGDC size mismatch");

class XnuAGDC : public AppleGraphicsDeviceControl {
	OSDeclareDefaultStructors(XnuAGDC)
public:
	bool init(OSDictionary *dictionary = nullptr) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	bool terminate(IOOptionBits options = 0) override;
	IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;
	void free() override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) override;
	IOReturn doDeviceAttribute(UInt32 attribute, unsigned long *in, unsigned long inSize,
	    unsigned long *out, unsigned long *outSize) override;
	IOReturn vendor_doDeviceAttribute(UInt32 attribute, unsigned long *in, unsigned long inSize,
	    unsigned long *out, unsigned long *outSize, AGDCClientState_t *state) override;

private:
	IOService *lookupFramebuffer();

	IOService *fProvider = nullptr;
	IOService *fFbService = nullptr;
	uint32_t fGpuState = 0x7; // bits 0|1 required by AppleGPUWrangler (0x536b), bit 2 = online/active
	uint32_t fAttrLogs = 0;
};

class XnuCpuMetalAccelerator : public IOAccelerator {
	OSDeclareDefaultStructors(XnuCpuMetalAccelerator)
public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
	bool setUserSurface(const XnuIntelSurfaceBacking *backing, IOMemoryDescriptor *memory, IOMemoryMap *map);
	void removeUserSurface(uint32_t windowID);
	void copyUserSurfaceToScanout(uint8_t *scanout, uint32_t width, uint32_t height, uint64_t rowBytes);
	// An IOSurface frame went to the scanout (a display pipe's transaction): the IOAccelSurface poll stays off
	// from then on, or it would paint the user surface (which the GPU path does not draw, so black) over the frame. Not
	// only for a while: a desktop where nothing changes sends no frames.
	void noteIOSurfaceScanout() { fIOSurfaceScanout = true; }
	volatile bool fIOSurfaceScanout = false;
	// XnuDisplay says which size the screen has now ("XnuDisplaySize": width, height); 0 until it has: the framebuffer's
	IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
	using IOAccelerator::callPlatformFunction;
	// CoreDisplay's pipe that has swapped a frame itself: the frames XnuCpuMetal.bundle guesses are not shown then
	void *volatile fSwapper = nullptr;
	volatile uint32_t fScreenSize = 0;      // width << 16 | height, in one piece
	IOLock *fDrawnLock = nullptr;
	uint64_t fDrawnGen = 0;
	void signalDrawn() {
		if (!fDrawnLock) return;
		IOLockLock(fDrawnLock);
		fDrawnGen++;
		IOLockWakeup(fDrawnLock, &fDrawnGen, false);
		IOLockUnlock(fDrawnLock);
	}

private:
	XnuAGDC *fAGDC = nullptr;
	bool fIsDGPU = false;
	uint32_t fUnsupportedLogs = 0;
	IOLock *fSurfaceLock = nullptr;
	IOMemoryDescriptor *fUserSurfaceMemory = nullptr;
	IOMemoryMap *fUserSurfaceMap = nullptr;
	XnuIntelSurfaceBacking fUserSurface {};
	bool fUserSurfaceOwnerClosed = false;
	uint64_t fUserSurfaceCopyCount = 0;
};

class XnuDisplayPipeUserClient : public IOUserClient {
	OSDeclareDefaultStructors(XnuDisplayPipeUserClient)
public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn clientClose() override;
	void free() override;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

private:
	struct SurfaceMap {
		IOSurface *surface;
		IOMemoryDescriptor *memory;
		IOMemoryMap *map;
		uint64_t used;
	};
	static constexpr unsigned kSurfaceMapSlots = 6;

	IOReturn doSetPipeIndex(IOExternalMethodArguments *args);
	IOReturn doGetCapabilitiesData(IOExternalMethodArguments *args);
	IOReturn doRequestNotify(IOExternalMethodArguments *args);
	IOReturn doTransactionBegin(IOExternalMethodArguments *args);
	IOReturn doTransactionEnd(IOExternalMethodArguments *args);
	void scanoutSurfaceID(uint32_t surfaceID);
	void takeScreenSize();
	void copySurface(IOSurface *surface);
	bool waitDrawn(uint32_t surfaceID);
	// What -doTransactionEnd took, in order, and fSwapLoop's thread shows: WindowServer draws its next frame meanwhile.
	struct Swap { uint32_t surface; uint32_t id; uint64_t block; };
	static constexpr uint32_t kMaxSwaps = 8;
	Swap fSwaps[kMaxSwaps] {};
	uint32_t fSwapCount = 0;
	IOWorkLoop *fSwapLoop = nullptr;
	IOInterruptEventSource *fSwapSource = nullptr;
	static void swapsQueued(OSObject *owner, IOInterruptEventSource *sender, int count);
	uint32_t fOverdrawn = 0;                        // drawn into again while they were shown
	const uint8_t *mapSurface(IOSurface *surface, IOMemoryDescriptor *memory);
	void releaseSurfaceMaps();
	static void vblTimerFired(OSObject *owner, IOTimerEventSource *sender);
	void fireVBL();
	void armVBLTimer();

	task_t fTask = nullptr;
	XnuCpuMetalAccelerator *fAccel = nullptr;
	IOSurfaceRoot *fSurfaceRoot = nullptr;
	IOLock *fLock = nullptr;

	PE_Video fVideo {};             // the framebuffer, in the size the screen has now (takeScreenSize)
	unsigned long fFullWidth = 0, fFullHeight = 0;
	IOMemoryDescriptor *fScanoutMD = nullptr;
	IOMemoryMap *fScanoutMap = nullptr;
	uint8_t *fScanout = nullptr;
	struct XnuFbHdr {
		uint32_t magic;
		uint32_t version;
		uint32_t slotStride;
		uint32_t activeSlot;
		uint32_t activeW;
		uint32_t activeH;
		uint64_t frameSeq;
	};
	static constexpr uint32_t kXnuFbMagic = 0x42444246u; // "FBDB"
	uint64_t fFbSlotStride = 0;
	volatile XnuFbHdr *fFbHdr = nullptr;
	bool fTimerArmed = false;
	uint32_t fFramesWhy[4] = {};
	// Since the last log line: the gaps between frames (under 20, 40, 80, 250 ms; a longer one is a still desktop), and
	// how long the frames took from their first drawing to here, as the bundle says.
	uint32_t fGaps[4] = {};
	uint32_t fTook = 0, fTookMaxUs = 0;
	uint64_t fTookUs = 0, fLastFrameTime = 0;
	uint32_t *fLineBuf = nullptr;
	uint8_t *fHalfToByte = nullptr;
	uint8_t fXr10ToByte[1024] {};

	SurfaceMap fSurfaceMaps[kSurfaceMapSlots] {};
	uint64_t fSurfaceMapClock = 0;

	uint32_t fRefreshHz = kDefaultRefreshHz;
	uint32_t fLastSurface = 0, fSameAgain = 0;      // frames sent from the surface the one before came from
	static constexpr uint64_t kDrawnTimeoutNs = 500000000ULL;
	uint64_t fPendingNs = 0, fPendingMaxNs = 0;     // waited for the GPU in waitDrawn
	uint32_t fNotDrawn = 0;
	uint64_t fVBLPeriodNs = 0;
	uint32_t fScanoutPollDivider = 0;
	AbsoluteTime fVBLDelta = 0;
	IOWorkLoop *fWorkLoop = nullptr;
	IOTimerEventSource *fVBLTimer = nullptr;
	uint64_t fTimerFireCount = 0;
	uint32_t fTimerArmLogCount = 0;

	bool fVBLArmed = false;
	OSAsyncReference64 fVBLAsyncRef {};
	uint64_t fVBLUserArg = 0;
	uint64_t fVBLCallback = 0;
	static constexpr uint32_t kMaxShown = 8;
	struct { uint64_t block; uint32_t id; } fShown[kMaxShown] {};   // swapped, their clients not told yet
	uint32_t fShownCount = 0;
	void completeShown(uint32_t n);

	bool fTxNotifyRegistered = false;
	OSAsyncReference64 fTxAsyncRef {};

	uint32_t fNextTxID = 0;
	uint32_t fCurrentTxID = 0;
	uint32_t fLastFormat = 0;
	uint64_t fFrames = 0;
	uint64_t fVBLCount = 0;
	uint64_t fCopyNsTotal = 0;
	uint64_t fCopyMaxNs = 0;
	uint64_t fLastLogTime = 0;
	uint32_t fExtLogCount = 0;
	bool fClosed = false;
};

OSDefineMetaClassAndStructors(XnuCpuMetalAccelerator, IOAccelerator)
OSDefineMetaClassAndStructors(XnuDisplayPipeUserClient, IOUserClient)
OSDefineMetaClassAndStructors(XnuAGDC, AppleGraphicsDeviceControl)

bool XnuAGDC::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	bzero(fAGDCPad, sizeof(fAGDCPad));
	return true;
}

IOService *XnuAGDC::lookupFramebuffer()
{
	if (fFbService) return fFbService;
	OSDictionary *match = IOService::serviceMatching("XnuAppleIntelFramebuffer");
	if (!match) return nullptr;
	OSIterator *it = IOService::getMatchingServices(match);
	match->release();
	if (it) {
		IOService *fb = OSDynamicCast(IOService, it->getNextObject());
		if (fb) {
			fb->retain();
			fFbService = fb;
		}
		it->release();
	}
	return fFbService;
}

bool XnuAGDC::start(IOService *provider)
{
	fProvider = provider;
	if (!IOService::start(provider)) return false;
	setProperty("IOUserClientClass", "AppleGraphicsDeviceControlClient");
	registerService();
	IOService *fb = lookupFramebuffer();
	IOLog("xnuagdc: published on %s (fb=%p regID=0x%llx)\n",
	    provider ? provider->getName() : "(null)", fb,
	    fb ? (unsigned long long)fb->getRegistryEntryID() : 0ULL);
	return true;
}

void XnuAGDC::stop(IOService *provider)
{
	IOService::stop(provider);
}

bool XnuAGDC::terminate(IOOptionBits options)
{
	return IOService::terminate(options);
}

IOReturn XnuAGDC::message(UInt32 type, IOService *provider, void *argument)
{
	return IOService::message(type, provider, argument);
}

void XnuAGDC::free()
{
	OSSafeReleaseNULL(fFbService);
	IOService::free();
}

IOReturn XnuAGDC::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	IOReturn ret = AppleGraphicsDeviceControl::newUserClient(owningTask, securityID, type, properties, handler);
	IOLog("xnuagdc: newUserClient type=%u -> 0x%x (uc=%p)\n",
	    (unsigned)type, (unsigned)ret, handler ? *handler : nullptr);
	return ret;
}

IOReturn XnuAGDC::vendor_doDeviceAttribute(UInt32 attribute, unsigned long *in, unsigned long inSize,
    unsigned long *out, unsigned long *outSize, AGDCClientState_t *state)
{
	if (attribute == 0x2001) { // IOPresentment client-set declaration; passive 32-bit value, no output.
		uint32_t value = 0;
		if (!in || inSize != sizeof(value) || (outSize && *outSize != 0)) {
			return kIOReturnBadArgument;
		}
		memcpy(&value, in, sizeof(value));
		if (outSize) *outSize = 0;
		if (fAttrLogs < 64) {
			fAttrLogs++;
			IOLog("xnuagdc: client-set 0x2001 value=0x%x state=%s -> 0x0\n",
			    value, state ? "user" : "kernel");
		}
		return kIOReturnSuccess;
	}
	if (!state) {
		// In-kernel caller (e.g. AppleGPUWrangler): return Unsupported so Wrangler does not hijack sgx
		// without AppleGraphicsDevicePolicy.kext. User-space clients via AppleGraphicsDeviceControlClient
		// always pass a non-null AGDCClientState_t*.
		if (fAttrLogs < 40) {
			fAttrLogs++;
			IOLog("xnuagdc: kernel attr=0x%x ignored (no AGDP)\n", (unsigned)attribute);
		}
		return kIOReturnUnsupported;
	}
	return doDeviceAttribute(attribute, in, inSize, out, outSize);
}

IOReturn XnuAGDC::doDeviceAttribute(UInt32 attribute, unsigned long *in, unsigned long inSize,
    unsigned long *out, unsigned long *outSize)
{
	IOReturn ret = kIOReturnUnsupported;
	uint32_t capFlag = 0;
	size_t outCap = outSize ? (size_t)*outSize : 0;

	switch (attribute) {
	case 0x1: { // kAGDCVendorInfo
		if (!out || !outSize || outCap < 0x2c) {
			ret = kIOReturnBadArgument;
			break;
		}
		uint8_t *dst = (uint8_t *)out;
		bzero(dst, 0x2c);
		uint32_t apiVer = 0x00010000u;
		uint32_t vendorID = 0x8086u; // Intel IG so IOPresentment & CoreDisplay enable IOP + WSAA
		uint32_t version = 2u;       // Version 2 skips Apple board-id whitelist
		memcpy(dst + 0x00, &apiVer, sizeof(apiVer));
		strlcpy((char *)(dst + 0x04), "AppleIntelFramebufferController", 0x20);
		memcpy(dst + 0x24, &vendorID, sizeof(vendorID));
		memcpy(dst + 0x28, &version, sizeof(version));
		*outSize = 0x2c;
		ret = kIOReturnSuccess;
		break;
	}
	case 0x3: { // kAGDCGPUState (AppleGPUWrangler GET/SET)
		if (in && inSize >= sizeof(uint32_t)) {
			uint32_t v = 0;
			memcpy(&v, in, sizeof(v));
			fGpuState = v | 0x3u;
		}
		if (out && outSize && outCap >= sizeof(uint32_t)) {
			memcpy(out, &fGpuState, sizeof(fGpuState));
			*outSize = sizeof(fGpuState);
		}
		capFlag = fGpuState;
		ret = kIOReturnSuccess;
		break;
	}
	case 0x980: { // kAGDCGPUCapability
		if (!out || !outSize || outCap < 0x48) {
			ret = kIOReturnBadArgument;
			break;
		}
		uint8_t *dst = (uint8_t *)out;
		bzero(dst, outCap);
		uint32_t capVer = 2u;
		uint32_t capFlags = 3u;
		memcpy(dst + 0x28, &capVer, sizeof(capVer));
		memcpy(dst + 0x2c, &capFlags, sizeof(capFlags));
		if (fProvider) {
			// filtered_doDeviceAttribute(0x980) converts kernel IORegistryEntry* at +0x34 and +0x3c.. to registry IDs.
			uint64_t provPtr = (uint64_t)(uintptr_t)fProvider;
			memcpy(dst + 0x34, &provPtr, sizeof(provPtr));
		}
		IOService *fb = lookupFramebuffer();
		if (fb) {
			uint32_t numFB = 1;
			uint64_t fbPtr = (uint64_t)(uintptr_t)fb;
			memcpy(dst + 0x30, &numFB, sizeof(numFB));
			memcpy(dst + 0x3c, &fbPtr, sizeof(fbPtr));
		}
		ret = kIOReturnSuccess;
		break;
	}
	case 0x921: { // kAGDCLogicalDeviceCapabilities: the panel's timing now
		// The mode's IODetailedTimingInformationV2 from +4 on; bit 0 of the word at +8 says that it is driven.
		// IOPresentment makes the display pipe's end point of it (size, refresh time): without one CoreDisplay
		// refuses the pipe for each frame ("Invalid end point size").
		static_assert(offsetof(IODetailedTimingInformationV2, pixelClock) == 0x28 &&
		    offsetof(IODetailedTimingInformationV2, horizontalActive) == 0x40 &&
		    offsetof(IODetailedTimingInformationV2, numLinks) == 0x80, "the timing as IOPresentment reads it");
		IODetailedTimingInformationV2 timing;
		IOService *fb = lookupFramebuffer();
		if (!out || outCap != 0xb0) {
			ret = kIOReturnBadArgument;
			break;
		}
		bzero(&timing, sizeof(timing));
		if (!fb) {
			ret = kIOReturnNotReady;
			break;
		}
		ret = fb->callPlatformFunction("XnuDisplayTiming", false, &timing, nullptr, nullptr, nullptr);
		if (ret != kIOReturnSuccess) break;
		timing.horizontalScaled = timing.horizontalActive;
		timing.verticalScaled = timing.verticalActive;
		uint8_t *dst = (uint8_t *)out;
		const uint32_t driven = 1;
		bzero(dst, outCap);
		memcpy(dst + 4, &timing, sizeof(timing) < 0xa0 ? sizeof(timing) : 0xa0);
		memcpy(dst + 8, &driven, sizeof(driven));
		break;
	}
	case 0x711: { // kAGDCDisplayPipelineCapabilities
		if (!in || inSize < 0x08 || !out || !outSize || outCap < 0x1d8) {
			ret = kIOReturnBadArgument;
			break;
		}
		const uint8_t *src = (const uint8_t *)in;
		uint8_t *dst = (uint8_t *)out;
		uint32_t fbIndex = 0;
		memcpy(&fbIndex, src + 0x00, sizeof(fbIndex));
		memcpy(&capFlag, src + 0x04, sizeof(capFlag));
		if (capFlag == 0x40) {
			// The inline buffer, which this pipe has none of. An answer without an entry makes IOPresentment publish an
			// empty InlineBufferDictionary, for which it refuses all of the pipe's capabilities
			// (IOPRESENTMENT_CAPABILITIES_MALFORMED): CoreDisplay then knows no plane and never swaps a frame.
			ret = kIOReturnUnsupported;
			break;
		}
		if (capFlag == 1 || capFlag == 2 || capFlag == 4 || capFlag == 8) {
			// WindowServer also asks for color matrix, gamma, linearization, and pipeline-scaler
			// capabilities. Returning Unsupported for these leaves the Intel display pipe open
			// but prevents the compositor from submitting frames. Advertise one conservative plane.
			bzero(dst, outCap);
			uint32_t count = 1;
			memcpy(dst + 0x00, &fbIndex, sizeof(fbIndex));
			memcpy(dst + 0x04, &capFlag, sizeof(capFlag));
			memcpy(dst + 0x08, &count, sizeof(count));
			uint8_t *entry = dst + 0x0c;
			auto put32 = [entry](size_t offset, uint32_t value) {
				memcpy(entry + offset, &value, sizeof(value));
			};
			if (capFlag == 1) { // color matrix: one plane, coefficients in [-2, 2]
				put32(0x000, 0x00080004); put32(0x004, 1);
				put32(0x010, 1); put32(0x024, 0xc0000000); put32(0x028, 0x40000000);
			} else if (capFlag == 2) { // gamma LUT: 1024 entries, range [0, 1]
				put32(0x000, 0x00080004); put32(0x004, 1);
				put32(0x010, 0x200); put32(0x024, 0x3f800000); put32(0x028, 1024);
			} else if (capFlag == 4) { // linearization LUT: 1024 entries, range [0, 1]
				put32(0x000, 0x00100000); put32(0x00c, 0x41855555);
				put32(0x010, 8); put32(0x024, 0x3f800000); put32(0x028, 1024);
			} else { // pipeline scaler: advertise supported ratios; the presenter does no scaling
				put32(0x000, 0x000000c5); put32(0x01c, 1);
				put32(0x024, 64); put32(0x028, 64); put32(0x02c, 4096); put32(0x030, 4096);
				put32(0x034, 0x301); put32(0x038, 2);
				put32(0x1a4, 1); put32(0x1ac, 64); put32(0x1b0, 64);
				put32(0x1b4, 4096); put32(0x1b8, 4096); put32(0x1bc, 0x301); put32(0x1c0, 2);
			}
			ret = kIOReturnSuccess;
			break;
		}
		if (capFlag != 0x10) {
			// Unknown display-pipeline capability query: advertise success with
			// minimal data so WindowServer/CoreDisplay proceeds instead of aborting
			// frame submission. Returning Unsupported here keeps the pipe open but
			// prevents the compositor from submitting frames (zero frames, black screen).
			bzero(dst, outCap);
			memcpy(dst + 0x00, &fbIndex, sizeof(fbIndex));
			memcpy(dst + 0x04, &capFlag, sizeof(capFlag));
			ret = kIOReturnSuccess;
			break;
		}
		bzero(dst, outCap);
		memcpy(dst + 0x00, &fbIndex, sizeof(fbIndex));
		memcpy(dst + 0x04, &capFlag, sizeof(capFlag));
		uint32_t numPlanes = 1;
		memcpy(dst + 0x08, &numPlanes, sizeof(numPlanes));
		uint8_t *plane = dst + 0x0c;
		uint32_t extFlags = 0x000a01c4u;
		uint64_t blendType = 1ULL;
		uint64_t numEntries = 1ULL;
		memcpy(plane + 0x00, &extFlags, sizeof(extFlags));
		memcpy(plane + 0x04, &blendType, sizeof(blendType));
		memcpy(plane + 0x1c, &numEntries, sizeof(numEntries));
		memcpy(plane + 0x1a4, &numEntries, sizeof(numEntries));

		uint32_t h = 4320u;
		uint32_t w = 5120u;
		uint32_t pixFmtMask = 0x01030003u; // BGRA, BGRX, w30r, l10r, BGRh
		uint32_t filterType = 2u;          // bilinear
		uint64_t ratios = 0ULL;
		const size_t entryOffsets[2] = { 0x24, 0x1ac };
		for (size_t off : entryOffsets) {
			uint8_t *entry = plane + off;
			memcpy(entry + 0x00, &h, sizeof(h));
			memcpy(entry + 0x04, &w, sizeof(w));
			memcpy(entry + 0x08, &h, sizeof(h));
			memcpy(entry + 0x0c, &w, sizeof(w));
			memcpy(entry + 0x10, &pixFmtMask, sizeof(pixFmtMask));
			memcpy(entry + 0x14, &filterType, sizeof(filterType));
			memcpy(entry + 0x18, &ratios, sizeof(ratios));
		}
		ret = kIOReturnSuccess;
		break;
	}
	case 0x925:
	case 0x988:
	case 0x713: {
		if (out && outCap) bzero(out, outCap);
		ret = kIOReturnSuccess;
		break;
	}
	default:
		ret = kIOReturnUnsupported;
		break;
	}

	if (fAttrLogs < 64) {
		fAttrLogs++;
		IOLog("xnuagdc: attr=0x%x cap=0x%x inSz=%lu outSz=%lu -> 0x%x\n",
		    (unsigned)attribute, (unsigned)capFlag, inSize, outSize ? *outSize : 0UL, (unsigned)ret);
	}
	return ret;
}

bool XnuCpuMetalAccelerator::start(IOService *provider)
{
	if (!IOService::start(provider)) return false;
	const char *pname = provider ? provider->getName() : nullptr;
	OSNumber *slotNum = provider ? OSDynamicCast(OSNumber, provider->getProperty("XnuGpuSlot")) : nullptr;
	fIsDGPU = (slotNum && slotNum->unsigned32BitValue() != 0);
	fSurfaceLock = IOLockAlloc();
	fDrawnLock = IOLockAlloc();
	if (!fSurfaceLock || !fDrawnLock) {
		if (fSurfaceLock) { IOLockFree(fSurfaceLock); fSurfaceLock = nullptr; }
		if (fDrawnLock) { IOLockFree(fDrawnLock); fDrawnLock = nullptr; }
		IOService::stop(provider);
		return false;
	}
	setProperty("MetalPluginName", "XnuCpuMetal");
	setProperty("MetalPluginClassName", "XnuCpuMetalDevice");
	setProperty("IOAccelRevision", 2ULL, 32);
	setProperty("IOAccelIndex", fIsDGPU ? 1ULL : 0ULL, 32);
	setProperty("XnuGpuSlot", fIsDGPU ? 1ULL : 0ULL, 32);
	setProperty("XnuLowPower", fIsDGPU ? kOSBooleanFalse : kOSBooleanTrue);
	{
		uint32_t accelCaps = 0x1;
		setProperty("AccelCaps", &accelCaps, sizeof(accelCaps));
	}
	if (!fIsDGPU) {
		if (OSDictionary *caps = OSDictionary::withCapacity(2)) {
			caps->setObject("DisplayPipeSupported", kOSBooleanTrue);
			caps->setObject("TransactionsSupported", kOSBooleanTrue);
			setProperty("IOAccelDisplayPipeCapabilities", caps);
			caps->release();
		}
	}
	// No "Removable" / "SafeEjectRequested": Metal (-[MTLIOAccelService initWithAcceleratorPort:deviceClass:]) skips
	// a service on which either is present at all, whatever the value.
	{
		// the host GPU's name (the node's "model") and its PCI vendor
		char name[64] = "XnuCpuMetal (lavapipe)";
		OSData *m = OSDynamicCast(OSData, provider->getProperty("model"));
		if (m && m->getLength() > 1 && m->getLength() <= sizeof(name)) {
			memcpy(name, m->getBytesNoCopy(), m->getLength());
			name[sizeof(name) - 1] = 0;
		}
		setProperty("model", name);
		uint32_t vendor = !strncmp(name, "NVIDIA", 6) ? 0x10de : !strncmp(name, "AMD", 3) ? 0x1002 :
		    !strncmp(name, "Intel", 5) ? 0x8086 : !strncmp(name, "Apple", 5) ? 0x106b : 0;
		if (vendor) setProperty("vendor-id", &vendor, sizeof(vendor));
		uint32_t vramMB = (fIsDGPU || vendor == 0x10de) ? 8192u : 1536u;
		uint64_t vramBytes = (uint64_t)vramMB << 20;
		setProperty("VRAM,totalMB", vramMB, 32);
		setProperty("VRAM,totalsize", &vramBytes, sizeof(vramBytes));
	}
	// The GPU bridge's user client (XnuDrm) hangs off this service for type 'XNDR': the sandbox's system-graphics
	// rules let processes that draw open user clients of an IOAccelerator ((iokit-connection "IOAccelerator")).
	setProperty("IOUserClientClass", "AGXDeviceUserClient");
	registerService();

	if (!fIsDGPU) {
		if (XnuAGDC *agdc = new XnuAGDC) {
			if (agdc->init() && agdc->attach(provider) && agdc->start(provider)) {
				fAGDC = agdc;
			} else {
				agdc->detach(provider);
				agdc->release();
			}
		}
	}

	IOLog("xnucpumetal: Metal accelerator%s published on %s (slot %u)\n",
	    fIsDGPU ? "" : " + DisplayPipe", pname ? pname : "?", fIsDGPU ? 1u : 0u);
	return true;
}

void XnuCpuMetalAccelerator::stop(IOService *provider)
{
	if (fAGDC) {
		fAGDC->stop(provider);
		fAGDC->detach(provider);
		OSSafeReleaseNULL(fAGDC);
	}
	IOService::stop(provider);
}

void XnuCpuMetalAccelerator::free()
{
	if (fUserSurfaceMap) {
		fUserSurfaceMap->release();
		fUserSurfaceMap = nullptr;
	}
	if (fUserSurfaceMemory) {
		fUserSurfaceMemory->complete();
		fUserSurfaceMemory->release();
		fUserSurfaceMemory = nullptr;
	}
	if (fSurfaceLock) {
		IOLockFree(fSurfaceLock);
		fSurfaceLock = nullptr;
	}
	if (fDrawnLock) {
		IOLockFree(fDrawnLock);
		fDrawnLock = nullptr;
	}
	OSSafeReleaseNULL(fAGDC);
	IOService::free();
}

IOReturn XnuCpuMetalAccelerator::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
	if (name && name->isEqualTo("XnuDisplaySize")) {
		fScreenSize = (uint32_t)(uintptr_t)p1 << 16 | ((uint32_t)(uintptr_t)p2 & 0xffff);
		return kIOReturnSuccess;
	}
	return IOAccelerator::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

bool XnuCpuMetalAccelerator::setUserSurface(const XnuIntelSurfaceBacking *backing,
	IOMemoryDescriptor *memory, IOMemoryMap *map)
{
	if (!backing || !memory || !map || !fSurfaceLock || !map->getVirtualAddress()) return false;
	IOMemoryDescriptor *oldMemory = nullptr;
	IOMemoryMap *oldMap = nullptr;
	const uint64_t newArea = (uint64_t)(uint16_t)backing->bounds.w * (uint64_t)(uint16_t)backing->bounds.h;
	bool accepted = false;
	uint32_t keptID = 0;
	int32_t keptWidth = 0, keptHeight = 0;
	IOLockLock(fSurfaceLock);
	const uint64_t oldArea = (uint64_t)(uint16_t)fUserSurface.bounds.w * (uint64_t)(uint16_t)fUserSurface.bounds.h;
	// WindowServer briefly reshapes retired IOSurfaces to 1x1 while tearing down its
	// compositor surfaces. Do not let that same-window update replace the full-screen
	// backing: the VBL scanout poll would then copy a single pixel and leave the display
	// black. Keep the largest live backing until its owning surface client closes.
	if (!fUserSurfaceMap || newArea >= oldArea) {
		oldMemory = fUserSurfaceMemory;
		oldMap = fUserSurfaceMap;
		fUserSurfaceMemory = memory;
		fUserSurfaceMap = map;
		fUserSurface = *backing;
		fUserSurfaceOwnerClosed = false;
		accepted = true;
	}
	keptID = fUserSurface.windowID;
	keptWidth = fUserSurface.bounds.w;
	keptHeight = fUserSurface.bounds.h;
	IOLockUnlock(fSurfaceLock);
	if (oldMap) oldMap->release();
	if (oldMemory) {
		oldMemory->complete();
		oldMemory->release();
	}
	if (accepted) {
		IOLog("xnucpumetal: scanout backing selected id=%u mode=0x%x %dx%d row=%u bytes=%llu\n",
		    backing->windowID, backing->mode, (int)backing->bounds.w, (int)backing->bounds.h,
		    backing->rowBytes, (unsigned long long)backing->length);
	} else if (newArea < oldArea) {
		IOLog("xnucpumetal: ignored smaller scanout backing id=%u %dx%d; keeping id=%u %dx%d\n",
		    backing->windowID, (int)backing->bounds.w, (int)backing->bounds.h,
		    keptID, (int)keptWidth, (int)keptHeight);
	}
	return accepted;
}

void XnuCpuMetalAccelerator::removeUserSurface(uint32_t windowID)
{
	if (!fSurfaceLock) return;
	bool retained = false;
	int32_t keptWidth = 0, keptHeight = 0;
	IOLockLock(fSurfaceLock);
	if (fUserSurfaceMap && fUserSurface.windowID == windowID) {
		// IOAccelSurface clients can close while WindowServer is recycling its
		// IOSurfaces. The prepared memory descriptor pins the backing, so keep the
		// last full-size scanout available until a newer surface replaces it.
		if (!fUserSurfaceOwnerClosed) {
			fUserSurfaceOwnerClosed = true;
			keptWidth = fUserSurface.bounds.w;
			keptHeight = fUserSurface.bounds.h;
			retained = true;
		}
	}
	IOLockUnlock(fSurfaceLock);
	if (retained)
		IOLog("xnucpumetal: retaining scanout backing id=%u %dx%d after client close\n",
		    windowID, (int)keptWidth, (int)keptHeight);
}

void XnuCpuMetalAccelerator::copyUserSurfaceToScanout(uint8_t *scanout, uint32_t width,
	uint32_t height, uint64_t dstRowBytes)
{
	if (!scanout || !fSurfaceLock || dstRowBytes < (uint64_t)width * 4) return;
	if (fIOSurfaceScanout) return;
	IOLockLock(fSurfaceLock);
	const uint32_t depth = fUserSurface.mode & 0x0fu;
	if (!fUserSurfaceMap || !fUserSurfaceMemory || (depth != 4 && depth != 10)) {
		IOLockUnlock(fSurfaceLock);
		return;
	}
	const uint8_t *src = (const uint8_t *)fUserSurfaceMap->getVirtualAddress();
	const uint64_t srcLength = fUserSurface.length;
	const uint64_t srcRowBytes = fUserSurface.rowBytes;
	const IOAccelBounds bounds = fUserSurface.bounds;
	const uint32_t rectCount = fUserSurface.rectCount;
	uint64_t copiedBytes = 0;
	for (uint32_t i = 0; i < (rectCount ? rectCount : 1); i++) {
		const IOAccelBounds rect = rectCount ? fUserSurface.rects[i] : bounds;
		int32_t left = rect.x > bounds.x ? rect.x : bounds.x;
		int32_t top = rect.y > bounds.y ? rect.y : bounds.y;
		int32_t right = (int32_t)rect.x + rect.w;
		int32_t bottom = (int32_t)rect.y + rect.h;
		if (right > (int32_t)bounds.x + bounds.w) right = (int32_t)bounds.x + bounds.w;
		if (bottom > (int32_t)bounds.y + bounds.h) bottom = (int32_t)bounds.y + bounds.h;
		if (left < 0) left = 0;
		if (top < 0) top = 0;
		if (right > (int32_t)width) right = (int32_t)width;
		if (bottom > (int32_t)height) bottom = (int32_t)height;
		if (right <= left || bottom <= top) continue;
		const uint64_t copyBytes = (uint64_t)(right - left) * 4;
		const uint64_t srcX = (uint64_t)(left - bounds.x);
		for (int32_t y = top; y < bottom; y++) {
			const uint64_t srcY = (uint64_t)(y - bounds.y);
			const uint64_t srcOffset = srcY * srcRowBytes + srcX * 4;
			const uint64_t dstOffset = (uint64_t)y * dstRowBytes + (uint64_t)left * 4;
			if (srcOffset > srcLength || copyBytes > srcLength - srcOffset) break;
			memcpy(scanout + dstOffset, src + srcOffset, (size_t)copyBytes);
			copiedBytes += copyBytes;
		}
	}
	const uint64_t copyCount = ++fUserSurfaceCopyCount;
	if (copyCount == 1 || (copyCount % 60) == 0) {
		uint32_t src00 = 0, srcCenter = 0, dstCenter = 0;
		if (srcLength >= sizeof(src00)) memcpy(&src00, src, sizeof(src00));
		const int32_t sampleX = (int32_t)width / 2;
		const int32_t sampleY = (int32_t)height / 2;
		if (sampleX >= bounds.x && sampleX < (int32_t)bounds.x + bounds.w &&
		    sampleY >= bounds.y && sampleY < (int32_t)bounds.y + bounds.h) {
			const uint64_t srcSample = (uint64_t)(sampleY - bounds.y) * srcRowBytes +
			    (uint64_t)(sampleX - bounds.x) * 4;
			if (srcSample <= srcLength && sizeof(srcCenter) <= srcLength - srcSample)
				memcpy(&srcCenter, src + srcSample, sizeof(srcCenter));
		}
		const uint64_t dstSample = (uint64_t)sampleY * dstRowBytes + (uint64_t)sampleX * 4;
		memcpy(&dstCenter, scanout + dstSample, sizeof(dstCenter));
		IOLog("xnucpumetal: scanout copy=%llu id=%u bounds=%dx%d rects=%u bytes=%llu src00=%08x srcCenter=%08x fbCenter=%08x\n",
		    (unsigned long long)copyCount, fUserSurface.windowID, (int)bounds.w, (int)bounds.h,
		    rectCount, (unsigned long long)copiedBytes, src00, srcCenter, dstCenter);
	}
	IOLockUnlock(fSurfaceLock);
}

extern "C" bool xnuCpuMetalSetUserSurface(IOService *provider,
	const XnuIntelSurfaceBacking *backing, IOMemoryDescriptor *memory, IOMemoryMap *map)
{
	XnuCpuMetalAccelerator *accel = OSDynamicCast(XnuCpuMetalAccelerator, provider);
	return accel && accel->setUserSurface(backing, memory, map);
}

extern "C" void xnuCpuMetalRemoveUserSurface(IOService *provider, uint32_t windowID)
{
	XnuCpuMetalAccelerator *accel = OSDynamicCast(XnuCpuMetalAccelerator, provider);
	if (accel) accel->removeUserSurface(windowID);
}

IOReturn XnuCpuMetalAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
	if (type == kXnuDrmConnectType) {
		return IOService::newUserClient(owningTask, securityID, type, handler);
	}
	if (type == kIOAccelSurfaceClientType) {
		XnuIntelSurfaceClient *uc = new XnuIntelSurfaceClient;
		if (!uc) return kIOReturnNoMemory;
		if (!uc->initWithTask(owningTask, securityID, type) || !uc->attach(this) || !uc->start(this)) {
			uc->detach(this);
			uc->release();
			return kIOReturnError;
		}
		*handler = uc;
		IOLog("xnucpumetal: opened IOAccelSurface client for task %p\n", owningTask);
		return kIOReturnSuccess;
	}
	if (type == kDisplayPipeConnectType) {
		if (fIsDGPU) return kIOReturnUnsupported;
		XnuDisplayPipeUserClient *uc = new XnuDisplayPipeUserClient;
		if (!uc) return kIOReturnNoMemory;
		if (!uc->initWithTask(owningTask, securityID, type) || !uc->attach(this) || !uc->start(this)) {
			uc->detach(this);
			uc->release();
			return kIOReturnError;
		}
		*handler = uc;
		return kIOReturnSuccess;
	}
	if (fUnsupportedLogs < 16) {
		fUnsupportedLogs++;
		IOLog("xnucpumetal: newUserClient type=%u (0x%x) unsupported\n", (unsigned)type, (unsigned)type);
	}
	return kIOReturnUnsupported;
}

bool XnuDisplayPipeUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
	fTask = owningTask;
	fLock = IOLockAlloc();
	if (!fLock) return false;

	uint32_t hz = kDefaultRefreshHz;
	if (PE_parse_boot_argn("xnulinux_hz", &hz, sizeof(hz))) {
		if (hz < 30) hz = 30;
		if (hz > 240) hz = 240;
	}
	fRefreshHz = hz;
	fVBLPeriodNs = 1000000000ULL / fRefreshHz;
	nanoseconds_to_absolutetime(fVBLPeriodNs, &fVBLDelta);
	for (uint32_t v = 0; v < 1024; v++) {
		fXr10ToByte[v] = v <= 384 ? 0 : v >= 894 ? 255 : (uint8_t)((v - 384) * 255 / 510);
	}
	return true;
}

bool XnuDisplayPipeUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) return false;
	fAccel = OSDynamicCast(XnuCpuMetalAccelerator, provider);
	if (!fAccel) return false;

	IOPlatformExpert *platform = getPlatform();
	if (platform && platform->getConsoleInfo(&fVideo) == kIOReturnSuccess &&
	    fVideo.v_baseAddr != 0 && fVideo.v_width != 0 && fVideo.v_height != 0) {
		fVideo.v_baseAddr &= ~3ULL;
		fFullWidth = fVideo.v_width;
		fFullHeight = fVideo.v_height;
		const IOByteCount fbBytes = (IOByteCount)fVideo.v_rowBytes * fVideo.v_height;
		const IOByteCount slot = (fbBytes + 4095ULL) & ~4095ULL;
		const IOByteCount totalBytes = 2ULL * slot + 4096ULL;
		fScanoutMD = IOMemoryDescriptor::withPhysicalAddress(fVideo.v_baseAddr, totalBytes, kIODirectionInOut);
		if (fScanoutMD) {
			// Linux allocates fbmem as cacheable RAM. kIOMapCopybackCache would not do: XNU takes it for "the default",
			// which is uncached for memory it does not manage. kIOMapCopybackInnerCache reaches the pmap as copyback.
			fScanoutMap = fScanoutMD->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackInnerCache);
			if (fScanoutMap) {
				fScanout = (uint8_t *)fScanoutMap->getVirtualAddress();
				volatile XnuFbHdr *hdr = (volatile XnuFbHdr *)(fScanout + 2ULL * slot);
				if (hdr->magic == kXnuFbMagic && hdr->version == 1 && hdr->slotStride == slot) {
					fFbHdr = hdr;
					fFbSlotStride = slot;
				}
			} else {
				OSSafeReleaseNULL(fScanoutMD);
			}
		}
		if (!fScanout) {
			fScanoutMD = IOMemoryDescriptor::withPhysicalAddress(fVideo.v_baseAddr, fbBytes, kIODirectionInOut);
			if (fScanoutMD) {
				fScanoutMap = fScanoutMD->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackInnerCache);
				if (fScanoutMap) fScanout = (uint8_t *)fScanoutMap->getVirtualAddress();
			}
		}
	}

	if (OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot")) {
		IOService *root = IOService::waitForMatchingService(match, 2ULL * kSecondScale);
		fSurfaceRoot = reinterpret_cast<IOSurfaceRoot *>(root);
	}

	fWorkLoop = IOWorkLoop::workLoop();
	if (fWorkLoop) {
		fVBLTimer = IOTimerEventSource::timerEventSource(this, vblTimerFired);
		if (fVBLTimer) fWorkLoop->addEventSource(fVBLTimer);
	}
	fSwapLoop = IOWorkLoop::workLoop();
	fSwapSource = fSwapLoop ? IOInterruptEventSource::interruptEventSource(this, swapsQueued) : nullptr;
	if (!fSwapSource || fSwapLoop->addEventSource(fSwapSource) != kIOReturnSuccess) {
		IOLog("xnudisplaypipe: no thread to show frames from\n");
		return false;
	}
	IOLockLock(fLock);
	fTimerArmed = true;
	IOLockUnlock(fLock);
	armVBLTimer();

	IOLog("xnudisplaypipe: opened (%lux%lu @ %u Hz, scanout=%p, dblbuf=%s, surfaceRoot=%p)\n",
	    fVideo.v_width, fVideo.v_height, fRefreshHz, fScanout, fFbHdr ? "yes" : "no", fSurfaceRoot);
	return true;
}

void XnuDisplayPipeUserClient::stop(IOService *provider)
{
	IOLog("xnudisplaypipe: stop (timerTicks=%llu)\n",
	    (unsigned long long)fTimerFireCount);
	if (fLock) {
		IOLockLock(fLock);
		if (fAccel && fAccel->fSwapper == this) fAccel->fSwapper = nullptr;
		fClosed = true;
		fTimerArmed = false;
		fVBLArmed = false;
		fTxNotifyRegistered = false;
		IOLockUnlock(fLock);
	}
	if (fVBLTimer) {
		fVBLTimer->cancelTimeout();
		if (fWorkLoop) fWorkLoop->removeEventSource(fVBLTimer);
		OSSafeReleaseNULL(fVBLTimer);
	}
	OSSafeReleaseNULL(fWorkLoop);
	if (fSwapSource) {
		fSwapLoop->removeEventSource(fSwapSource);      // returns when its thread is out of -swapsQueued
		OSSafeReleaseNULL(fSwapSource);
	}
	OSSafeReleaseNULL(fSwapLoop);
	releaseSurfaceMaps();
	IOUserClient::stop(provider);
}

IOReturn XnuDisplayPipeUserClient::clientClose()
{
	IOLog("xnudisplaypipe: clientClose (frames=%llu, vbls=%llu)\n",
	    (unsigned long long)fFrames, (unsigned long long)fVBLCount);
	if (fLock) {
		IOLockLock(fLock);
		if (fAccel && fAccel->fSwapper == this) fAccel->fSwapper = nullptr;
		fClosed = true;
		fTimerArmed = false;
		fVBLArmed = false;
		fTxNotifyRegistered = false;
		IOLockUnlock(fLock);
	}
	if (fVBLTimer) fVBLTimer->cancelTimeout();
	if (!isInactive()) terminate();
	return kIOReturnSuccess;
}

void XnuDisplayPipeUserClient::free()
{
	releaseSurfaceMaps();
	if (fLineBuf) {
		IOFreeData(fLineBuf, fFullWidth * sizeof(uint32_t));
		fLineBuf = nullptr;
	}
	if (fHalfToByte) {
		IOFreeData(fHalfToByte, 16384);
		fHalfToByte = nullptr;
	}
	OSSafeReleaseNULL(fScanoutMap);
	OSSafeReleaseNULL(fScanoutMD);
	if (fSurfaceRoot) {
		reinterpret_cast<OSObject *>(fSurfaceRoot)->release();
		fSurfaceRoot = nullptr;
	}
	OSSafeReleaseNULL(fVBLTimer);
	OSSafeReleaseNULL(fWorkLoop);
	if (fLock) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOUserClient::free();
}

IOReturn XnuDisplayPipeUserClient::doSetPipeIndex(IOExternalMethodArguments *args)
{
	if (args->scalarInputCount < 1 || args->scalarOutputCount < 1) {
		IOLog("xnudisplaypipe: setPipeIndex bad counts in=%u out=%u\n",
		    args->scalarInputCount, args->scalarOutputCount);
		return kIOReturnBadArgument;
	}
	uint32_t pipeIdx = (uint32_t)args->scalarInput[0];
	args->scalarOutput[0] = 1; // 1 hardware plane (plane 0)
	IOLog("xnudisplaypipe: setPipeIndex(%u) -> maxPlanes=1\n", pipeIdx);
	return kIOReturnSuccess;
}

IOReturn XnuDisplayPipeUserClient::doGetCapabilitiesData(IOExternalMethodArguments *args)
{
	uint8_t *dst = (uint8_t *)args->structureOutput;
	uint64_t cap = args->structureOutputSize;
	IOMemoryMap *outMap = nullptr;
	if (args->structureOutputDescriptor) {
		outMap = args->structureOutputDescriptor->map();
		if (!outMap) return kIOReturnNoMemory;
		dst = (uint8_t *)outMap->getVirtualAddress();
		cap = args->structureOutputDescriptor->getLength();
	}
	if (!dst || cap == 0) {
		OSSafeReleaseNULL(outMap);
		return kIOReturnBadArgument;
	}
	OSObject *capsObj = fAccel ? fAccel->copyProperty("IOAccelDisplayPipeCapabilities") : nullptr;
	if (!capsObj) {
		OSSafeReleaseNULL(outMap);
		return kIOReturnUnsupported;
	}
	OSSerialize *s = OSSerialize::withCapacity((unsigned int)(cap > 65536 ? 65536 : cap));
	IOReturn ret = kIOReturnNoMemory;
	if (s) {
		s->clearText();
		if (capsObj->serialize(s)) {
			uint32_t len = s->getLength();
			if (len <= cap) {
				memcpy(dst, s->text(), len);
				if (outMap) args->structureOutputDescriptorSize = len;
				else args->structureOutputSize = len;
				ret = kIOReturnSuccess;
			} else {
				ret = kIOReturnOverrun;
			}
		} else {
			ret = kIOReturnUnsupported;
		}
		s->release();
	}
	capsObj->release();
	OSSafeReleaseNULL(outMap);
	return ret;
}

void XnuDisplayPipeUserClient::armVBLTimer()
{
	if (!fVBLTimer || !fVBLPeriodNs) return;
	AbsoluteTime now = 0;
	clock_get_uptime(&now);
	uint64_t nowNs = 0;
	absolutetime_to_nanoseconds(now, &nowNs);
	uint64_t rem = fVBLPeriodNs - (nowNs % fVBLPeriodNs);
	if (rem < 500000ULL) rem += fVBLPeriodNs;
	IOReturn ret = fVBLTimer->setTimeout((UInt32)rem, kNanosecondScale);
	if (fTimerArmLogCount < 4 || ret != kIOReturnSuccess) {
		fTimerArmLogCount++;
		IOLog("xnudisplaypipe: timer arm #%u delayNs=%llu -> 0x%x\n",
		    fTimerArmLogCount, (unsigned long long)rem, (unsigned)ret);
	}
}

void XnuDisplayPipeUserClient::vblTimerFired(OSObject *owner, IOTimerEventSource *)
{
	XnuDisplayPipeUserClient *self = OSDynamicCast(XnuDisplayPipeUserClient, owner);
	if (self) self->fireVBL();
}

// with fLock held: the size and pitch that Linux reads the framebuffer with
void XnuDisplayPipeUserClient::takeScreenSize()
{
	const uint32_t size = fAccel ? fAccel->fScreenSize : 0, w = size >> 16, h = size & 0xffff;
	if (!w || !h || w > fFullWidth || h > fFullHeight || (w == fVideo.v_width && h == fVideo.v_height)) return;
	fVideo.v_width = w;
	fVideo.v_height = h;
	fVideo.v_rowBytes = w * 4;
	IOLog("xnudisplaypipe: frames of %ux%u from here on\n", w, h);
}

void XnuDisplayPipeUserClient::fireVBL()
{
	OSAsyncReference64 ref {};
	uint64_t callback = 0, userArg = 0;
	bool fire = false, active = false, pollSurface = false;

	IOLockLock(fLock);
	fTimerArmed = false;
	active = !fClosed;
	takeScreenSize();
	if (active) {
		const uint32_t every = fRefreshHz > 60 ? (fRefreshHz + 59) / 60 : 1;
		pollSurface = (++fScanoutPollDivider % every) == 0;
	}
	if (fShownCount) completeShown(fShownCount);
	if (active && fVBLArmed) {
		memcpy(ref, fVBLAsyncRef, sizeof(ref));
		callback = fVBLCallback;
		userArg = fVBLUserArg;
		fVBLArmed = false; // VBL notify is one-shot per request_notify(type=0)
		fire = true;
		fVBLCount++;
	}
	const bool needArm = active && (!fAccel || !fAccel->fIOSurfaceScanout || fVBLArmed || fShownCount > 0);
	if (needArm) fTimerArmed = true;
	IOLockUnlock(fLock);
	const uint64_t tick = ++fTimerFireCount;
	if (tick <= 4)
		IOLog("xnudisplaypipe: timer tick=%llu active=%d poll=%d\n",
		    (unsigned long long)tick, active ? 1 : 0, pollSurface ? 1 : 0);

	if (pollSurface && fAccel && fScanout) {
		fAccel->copyUserSurfaceToScanout(fScanout, (uint32_t)fVideo.v_width,
		    (uint32_t)fVideo.v_height, (uint64_t)fVideo.v_rowBytes);
	}
	if (!fire) {
		if (needArm) armVBLTimer();
		return;
	}

	AbsoluteTime now = 0;
	clock_get_uptime(&now);
	io_user_reference_t asyncArgs[6];
	asyncArgs[0] = callback;
	asyncArgs[1] = userArg;
	asyncArgs[2] = (uint32_t)(now & 0xffffffffULL);
	asyncArgs[3] = (uint32_t)(now >> 32);
	asyncArgs[4] = (uint32_t)(fVBLDelta & 0xffffffffULL);
	asyncArgs[5] = (uint32_t)(fVBLDelta >> 32);
	sendAsyncResult64(ref, kIOReturnSuccess, asyncArgs, 6);
	if (needArm) armVBLTimer();
}

IOReturn XnuDisplayPipeUserClient::doRequestNotify(IOExternalMethodArguments *args)
{
	if (!args->asyncReference || !args->structureInput || args->structureInputSize < 0x18)
		return kIOReturnBadArgument;

	struct RequestNotifyArgs {
		uint64_t userArg;
		uint64_t callback;
		uint32_t notifyType; // 0 = VBL (one-shot), 1 = transaction completion (persistent)
		uint32_t reserved;
	};
	const RequestNotifyArgs *req = (const RequestNotifyArgs *)args->structureInput;
	if (req->notifyType > 1) return kIOReturnBadArgument;

	IOLockLock(fLock);
	if (req->notifyType == 0) {
		memcpy(fVBLAsyncRef, args->asyncReference, sizeof(fVBLAsyncRef));
		fVBLUserArg = req->userArg;
		fVBLCallback = req->callback;
		fVBLArmed = true;
		const bool needArm = !fClosed && !fTimerArmed;
		if (needArm) fTimerArmed = true;
		IOLockUnlock(fLock);
		if (needArm) armVBLTimer();
		return kIOReturnSuccess;
	}
	memcpy(fTxAsyncRef, args->asyncReference, sizeof(fTxAsyncRef));
	fTxNotifyRegistered = true;
	IOLockUnlock(fLock);
	IOLog("xnudisplaypipe: transaction completion notifications registered\n");
	return kIOReturnSuccess;
}

IOReturn XnuDisplayPipeUserClient::doTransactionBegin(IOExternalMethodArguments *args)
{
	if (args->scalarOutputCount < 1) return kIOReturnBadArgument;
	IOLockLock(fLock);
	uint32_t id = ++fNextTxID;
	fCurrentTxID = id;
	IOLockUnlock(fLock);
	args->scalarOutput[0] = id;
	return kIOReturnSuccess;
}

const uint8_t *XnuDisplayPipeUserClient::mapSurface(IOSurface *surface, IOMemoryDescriptor *memory)
{
	SurfaceMap *slot = &fSurfaceMaps[0];
	for (SurfaceMap &entry : fSurfaceMaps) {
		if (entry.surface == surface && entry.memory == memory) {
			entry.used = ++fSurfaceMapClock;
			return (const uint8_t *)entry.map->getVirtualAddress();
		}
		if (entry.used < slot->used) slot = &entry;
	}
	if (slot->surface) {
		slot->map->release();
		slot->memory->complete();
		slot->memory->release();
		reinterpret_cast<OSObject *>(slot->surface)->release();
		*slot = {};
	}
	if (memory->prepare() != kIOReturnSuccess) return nullptr;
	IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (!map) {
		memory->complete();
		return nullptr;
	}
	memory->retain();
	reinterpret_cast<OSObject *>(surface)->retain();
	*slot = { surface, memory, map, ++fSurfaceMapClock };
	return (const uint8_t *)map->getVirtualAddress();
}

void XnuDisplayPipeUserClient::releaseSurfaceMaps()
{
	for (SurfaceMap &entry : fSurfaceMaps) {
		if (!entry.surface) continue;
		entry.map->release();
		entry.memory->complete();
		entry.memory->release();
		reinterpret_cast<OSObject *>(entry.surface)->release();
		entry = {};
	}
}

// Without fLock, which the refresh timer takes: waits until XnuCpuMetal.bundle has the GPU's pixels of this frame in the
// surface. "XnuDisplayFence" tells the bundle that its frames are waited for here, "XnuDisplayPending" is true from a frame's
// commit until it is drawn. False: not drawn in time, and not to be shown: half a frame is windows without their content.
bool XnuDisplayPipeUserClient::waitDrawn(uint32_t surfaceID)
{
	if (!fSurfaceRoot || !fTask || surfaceID == 0) return false;
	IOSurface *surface = ioSurfaceRootLookup(fSurfaceRoot, surfaceID, fTask);
	if (!surface) return false;
	uint32_t unused = 0;
	OSObject *fence = ioSurfaceCopyValue(surface, "XnuDisplayFence", &unused);
	if (fence != kOSBooleanTrue) ioSurfaceSetValue(surface, "XnuDisplayFence", kOSBooleanTrue, &unused);
	OSSafeReleaseNULL(fence);

	const uint64_t t0 = mach_absolute_time();
	uint64_t waited = 0;
	bool pending;
	for (;;) {
		uint64_t gen = 0;
		if (fAccel && fAccel->fDrawnLock) {
			IOLockLock(fAccel->fDrawnLock);
			gen = fAccel->fDrawnGen;
			IOLockUnlock(fAccel->fDrawnLock);
		}
		OSObject *value = ioSurfaceCopyValue(surface, "XnuDisplayPending", &unused);
		pending = value == kOSBooleanTrue;
		OSSafeReleaseNULL(value);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &waited);
		if (!pending || waited >= kDrawnTimeoutNs) break;
		if (fAccel && fAccel->fDrawnLock) {
			AbsoluteTime deadline = 0;
			clock_interval_to_deadline(2, kMillisecondScale, &deadline);
			IOLockLock(fAccel->fDrawnLock);
			if (fAccel->fDrawnGen == gen) {
				IOLockSleepDeadline(fAccel->fDrawnLock, &fAccel->fDrawnGen, deadline, THREAD_UNINT);
			}
			IOLockUnlock(fAccel->fDrawnLock);
		} else {
			IOSleep(1);
		}
	}
	reinterpret_cast<OSObject *>(surface)->release();
	IOLockLock(fLock);
	fPendingNs += waited;
	if (waited > fPendingMaxNs) fPendingMaxNs = waited;
	if (pending) fNotDrawn++;
	IOLockUnlock(fLock);
	if (pending) IOLog("xnudisplaypipe: surface 0x%x not drawn after %llu ms: not shown\n", surfaceID, (unsigned long long)(waited / 1000000ULL));
	return !pending;
}

void XnuDisplayPipeUserClient::copySurface(IOSurface *surface)
{
	if (!fScanout || !surface) return;

	uint64_t width = ioSurfaceWidth(surface);
	uint64_t height = ioSurfaceHeight(surface);
	uint64_t rowBytes = ioSurfaceBytesPerRow(surface);
	uint64_t base = ioSurfaceBaseOffset(surface);
	uint32_t format = ioSurfacePixelFormat(surface);
	IOMemoryDescriptor *memory = ioSurfaceMemory(surface);

	if (format != fLastFormat || fFrames < 3) {
		IOLog("xnudisplaypipe: frame %llu surface %llux%llu row=%llu off=%llu fmt='%c%c%c%c' (0x%x)\n",
		    (unsigned long long)fFrames, (unsigned long long)width, (unsigned long long)height,
		    (unsigned long long)rowBytes, (unsigned long long)base,
		    (char)(format >> 24), (char)(format >> 16), (char)(format >> 8), (char)format, format);
		fLastFormat = format;
	}

	if (format == kFormatLosslessBGRA || format == kFormatB3A8) {
		if (ioSurfacePlaneCount(surface) >= 1 && ioSurfacePlaneBytesPerElement(surface, 0) == 4) {
			base = ioSurfacePlaneOffset(surface, 0);
			rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
			if (format == kFormatLosslessBGRA) format = kFormatBGRA;
		}
	}

	uint64_t bpp = (format == kFormatRGhA) ? 8 : 4;
	if (!memory || width == 0 || height == 0 || rowBytes < width * bpp) return;
	uint64_t copyW = width < fVideo.v_width ? width : fVideo.v_width;
	uint64_t copyH = height < fVideo.v_height ? height : fVideo.v_height;
	if (base + copyH * rowBytes > memory->getLength()) return;

	uint64_t t0 = mach_absolute_time();
	const uint8_t *srcBase = mapSurface(surface, memory);
	if (!srcBase) return;
	const uint32_t nextSlot = fFbHdr ? (1u - (__atomic_load_n(&fFbHdr->activeSlot, __ATOMIC_RELAXED) & 1u)) : 0;
	uint8_t *dstBase = fFbHdr ? (fScanout + (size_t)nextSlot * fFbSlotStride) : fScanout;
	if (fFrames < 3 && format == kFormatBGRA) {
		// Which side of the copy is slow, if one is: 1 MiB read from the surface, then written to the screen.
		const size_t probe = 1024 * 1024;
		uint8_t *buf = copyH * rowBytes >= probe && rowBytes == fVideo.v_rowBytes ? (uint8_t *)IOMallocData(probe) : nullptr;
		if (buf) {
			uint64_t a = mach_absolute_time(), rd = 0, wr = 0;
			memcpy(buf, srcBase + base, probe);
			uint64_t b = mach_absolute_time();
			memcpy(dstBase, buf, probe);
			uint64_t c = mach_absolute_time();
			absolutetime_to_nanoseconds(b - a, &rd);
			absolutetime_to_nanoseconds(c - b, &wr);
			IOLog("xnudisplaypipe: 1 MiB read from the surface in %llu us, written to the screen in %llu us\n",
			    (unsigned long long)(rd / 1000), (unsigned long long)(wr / 1000));
			IOFreeData(buf, probe);
		}
	}

	if (format == kFormatBGRA) {
		if (rowBytes == fVideo.v_rowBytes && copyW == fVideo.v_width) {
			memcpy(dstBase, srcBase + base, copyH * rowBytes);
		} else {
			size_t lineBytes = (size_t)copyW * 4;
			for (uint64_t y = 0; y < copyH; y++) {
				memcpy(dstBase + y * fVideo.v_rowBytes, srcBase + base + y * rowBytes, lineBytes);
			}
		}
	} else {
		if (!fLineBuf) fLineBuf = (uint32_t *)IOMallocData(fFullWidth * sizeof(uint32_t));
		if (!fLineBuf) return;
		if (format == kFormatRGhA && !fHalfToByte) {
			fHalfToByte = (uint8_t *)IOMallocData(16384);
			if (fHalfToByte) {
				for (uint32_t i = 0; i < 16384; i++) {
					fHalfToByte[i] = halfToByte((uint16_t)((i << 2) | 2));
				}
			}
		}
		for (uint64_t y = 0; y < copyH; y++) {
			const uint8_t *src = srcBase + base + y * rowBytes;
			uint8_t *dst = dstBase + y * fVideo.v_rowBytes;
			if (format == kFormatRGBA) {
				const uint32_t *s32 = (const uint32_t *)src;
				for (uint64_t x = 0; x < copyW; x++) {
					uint32_t p = s32[x];
					fLineBuf[x] = (p & 0xff00ff00u) | ((p & 0x00ff0000u) >> 16) | ((p & 0x000000ffu) << 16);
				}
			} else if (format == kFormatL10R) {
				const uint32_t *s32 = (const uint32_t *)src;
				for (uint64_t x = 0; x < copyW; x++) {
					uint32_t p = s32[x];
					uint32_t r = ((p >> 20) & 1023u) >> 2;
					uint32_t g = ((p >> 10) & 1023u) >> 2;
					uint32_t b = (p & 1023u) >> 2;
					fLineBuf[x] = 0xff000000u | (r << 16) | (g << 8) | b;
				}
			} else if (format == kFormatB3A8) {
				const uint32_t *s32 = (const uint32_t *)src;
				for (uint64_t x = 0; x < copyW; x++) {
					uint32_t p = s32[x];
					fLineBuf[x] = 0xff000000u |
					    ((uint32_t)fXr10ToByte[(p >> 20) & 1023u] << 16) |
					    ((uint32_t)fXr10ToByte[(p >> 10) & 1023u] << 8) |
					    (uint32_t)fXr10ToByte[p & 1023u];
				}
			} else if (format == kFormatRGhA && fHalfToByte) {
				const uint16_t *s16 = (const uint16_t *)src;
				for (uint64_t x = 0; x < copyW; x++) {
					uint32_t r = fHalfToByte[(s16[x * 4 + 0] >> 2) & 0x3fffu];
					uint32_t g = fHalfToByte[(s16[x * 4 + 1] >> 2) & 0x3fffu];
					uint32_t b = fHalfToByte[(s16[x * 4 + 2] >> 2) & 0x3fffu];
					fLineBuf[x] = 0xff000000u | (r << 16) | (g << 8) | b;
				}
			} else {
				return;
			}
			memcpy(dst, fLineBuf, (size_t)copyW * 4);
		}
	}
	if (fFbHdr) {
		__atomic_store_n(&fFbHdr->activeW, (uint32_t)fVideo.v_width, __ATOMIC_RELAXED);
		__atomic_store_n(&fFbHdr->activeH, (uint32_t)fVideo.v_height, __ATOMIC_RELAXED);
		__atomic_store_n(&fFbHdr->activeSlot, nextSlot, __ATOMIC_RELEASE);
		__atomic_store_n(&fFbHdr->frameSeq,
		    __atomic_load_n(&fFbHdr->frameSeq, __ATOMIC_RELAXED) + 1ULL, __ATOMIC_RELEASE);
	}

	uint64_t t1 = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	fFrames++;
	fCopyNsTotal += ns;
	if (ns > fCopyMaxNs) fCopyMaxNs = ns;
	if (fLastFrameTime) {
		uint64_t gap = 0;
		absolutetime_to_nanoseconds(t1 - fLastFrameTime, &gap);
		gap /= 1000000ULL;
		if (gap < 250) fGaps[gap < 20 ? 0 : gap < 40 ? 1 : gap < 80 ? 2 : 3]++;
	}
	fLastFrameTime = t1;

	uint64_t sinceNs = 0;
	if (fLastLogTime) absolutetime_to_nanoseconds(t1 - fLastLogTime, &sinceNs);
	if (fFrames == 1 || sinceNs >= 5000000000ULL) {
		IOLog("xnudisplaypipe: %llu frames (%u copied, %u next, %u quiet), %llu VBLs, copy avg %llu us max %llu us\n",
		    (unsigned long long)fFrames, fFramesWhy[1], fFramesWhy[2], fFramesWhy[3], (unsigned long long)fVBLCount,
		    (unsigned long long)(fCopyNsTotal / (fFrames ? fFrames : 1) / 1000ULL),
		    (unsigned long long)(fCopyMaxNs / 1000ULL));
		IOLog("xnudisplaypipe: gaps <20ms %u <40ms %u <80ms %u <250ms %u, frames took avg %llu us max %u us, %u from the same surface again, waited %llu us\n",
		    fGaps[0], fGaps[1], fGaps[2], fGaps[3], (unsigned long long)(fTook ? fTookUs / fTook : 0), fTookMaxUs,
		    fSameAgain, (unsigned long long)(fPendingNs / 1000ULL));
		IOLog("xnudisplaypipe: waited at most %llu us, %u never drawn, %u drawn into while shown\n",
		    (unsigned long long)(fPendingMaxNs / 1000ULL), fNotDrawn, fOverdrawn);
		fSameAgain = 0;
		fPendingNs = fPendingMaxNs = 0;
		for (int i = 0; i < 4; i++) fGaps[i] = 0;
		fTook = fTookMaxUs = 0;
		fTookUs = 0;
		fLastLogTime = t1;
	}
}

void XnuDisplayPipeUserClient::scanoutSurfaceID(uint32_t surfaceID)
{
	if (!fSurfaceRoot || !fTask || surfaceID == 0) return;
	takeScreenSize();
	IOSurface *surf = ioSurfaceRootLookup(fSurfaceRoot, surfaceID, fTask);
	if (!surf) return;
	// Only a frame of the whole screen: any other size is a window or an offscreen image, not the display's surface.
	if (ioSurfaceWidth(surf) != fVideo.v_width || ioSurfaceHeight(surf) != fVideo.v_height) {
		reinterpret_cast<OSObject *>(surf)->release();
		return;
	}
	if (surfaceID == fLastSurface) fSameAgain++;
	fLastSurface = surfaceID;
	copySurface(surf);
	uint32_t unused = 0;
	OSObject *again = ioSurfaceCopyValue(surf, "XnuDisplayPending", &unused);
	if (again == kOSBooleanTrue) fOverdrawn++;
	OSSafeReleaseNULL(again);
	if (fAccel) fAccel->noteIOSurfaceScanout();
	reinterpret_cast<OSObject *>(surf)->release();
}

// With fLock held: the first `n` transactions are on the screen. Told at the refresh after the one that swapped, as a
// display does: CoreDisplay still takes note of a transaction when its submission returns, and loses one that completed before.
void XnuDisplayPipeUserClient::completeShown(uint32_t n)
{
	AbsoluteTime now = 0;
	clock_get_uptime(&now);
	for (uint32_t i = 0; i < n && fTxNotifyRegistered && !fClosed; i++) {
		// What IOAccelerator.framework's transaction callback takes: 11 words; the client's block, the transaction
		// in the high half of the second (the low half its status), when it was shown in the fourth, and in the
		// ninth the action (bit 0: completed).
		io_user_reference_t words[11] {};
		words[0] = fShown[i].block;
		words[1] = (uint64_t)fShown[i].id << 32;
		words[3] = now;
		words[8] = 1;
		sendAsyncResult64(fTxAsyncRef, kIOReturnSuccess, words, 11);
	}
	fShownCount -= n;
	memmove(fShown, fShown + n, fShownCount * sizeof(fShown[0]));
}

// On fSwapLoop's thread
void XnuDisplayPipeUserClient::swapsQueued(OSObject *owner, IOInterruptEventSource *, int)
{
	XnuDisplayPipeUserClient *self = OSDynamicCast(XnuDisplayPipeUserClient, owner);
	if (!self) return;
	IOLockLock(self->fLock);
	while (self->fSwapCount && !self->fClosed) {
		const Swap swap = self->fSwaps[0];
		self->fSwapCount--;
		memmove(self->fSwaps, self->fSwaps + 1, self->fSwapCount * sizeof(Swap));
		IOLockWakeup(self->fLock, &self->fSwapCount, false);
		bool newerSurface = false;
		if (swap.surface) {
			for (uint32_t i = 0; i < self->fSwapCount; i++) {
				if (self->fSwaps[i].surface) {
					newerSurface = true;
					break;
				}
			}
		}
		if (swap.surface && !newerSurface) {
			IOLockUnlock(self->fLock);
			const bool drawn = self->waitDrawn(swap.surface);
			IOLockLock(self->fLock);
			if (drawn && !self->fClosed) self->scanoutSurfaceID(swap.surface);
		}
		if (swap.block) {
			if (self->fShownCount == kMaxShown) self->completeShown(1);
			self->fShown[self->fShownCount++] = { swap.block, swap.id };
		}
	}
	const bool needArm = !self->fClosed && !self->fTimerArmed && (self->fShownCount > 0 || self->fVBLArmed);
	if (needArm) self->fTimerArmed = true;
	IOLockUnlock(self->fLock);
	if (needArm) self->armVBLTimer();
}

IOReturn XnuDisplayPipeUserClient::doTransactionEnd(IOExternalMethodArguments *args)
{
	if (!args->structureInput || args->structureInputSize < 0x118) return kIOReturnBadArgument;

	const uint8_t *in = (const uint8_t *)args->structureInput;
	uint64_t dirtyMask = 0;
	uint64_t txBlock = 0;
	uint32_t planeType = 0, surfaceID = 0;
	memcpy(&dirtyMask, in + 0x00, sizeof(dirtyMask));
	memcpy(&planeType, in + 0x18, sizeof(planeType));
	memcpy(&surfaceID, in + 0x20, sizeof(surfaceID));
	memcpy(&txBlock, in + 0x100, sizeof(txBlock));

	if ((dirtyMask != 0 || fFrames < 3) && fExtLogCount < 40) {
		IOLog("xnudisplaypipe: txEnd dirty=0x%llx plane=%u surf=0x%x txBlock=0x%llx\n",
		    (unsigned long long)dirtyMask, planeType, surfaceID, (unsigned long long)txBlock);
	}

	if ((dirtyMask & 1ULL) && planeType == 1 && surfaceID != 0) {
		uint32_t tag[2];	// XnuCpuMetal.bundle's: why it shows this frame (its kFrameCopied, kFrameNext, kFrameQuiet)
		memcpy(tag, in + 0x110, sizeof(tag));
		IOLockLock(fLock);
		const bool guessed = tag[0] == 0x58434d50u;
		if (guessed && fAccel && fAccel->fSwapper) {
			IOLockUnlock(fLock);
			return kIOReturnSuccess;
		}
		if (!guessed && fAccel && fAccel->fSwapper != this) {
			fAccel->fSwapper = this;
			IOLog("xnudisplaypipe: CoreDisplay swaps its frames itself\n");
		}
		if (guessed && (tag[1] & 0xff) < 4) {
			uint32_t us = tag[1] >> 8;
			fFramesWhy[tag[1] & 0xff]++;
			if (us) {
				fTook++;
				fTookUs += us;
				if (us > fTookMaxUs) fTookMaxUs = us;
			}
		}
		IOLockUnlock(fLock);
	} else {
		surfaceID = 0;
	}
	if (surfaceID == 0 && txBlock == 0) return kIOReturnSuccess;

	IOLockLock(fLock);
	while (fSwapCount == kMaxSwaps && !fClosed) {
		AbsoluteTime deadline = 0;
		clock_interval_to_deadline(2, kMillisecondScale, &deadline);
		IOLockSleepDeadline(fLock, &fSwapCount, deadline, THREAD_UNINT);
	}
	if (!fClosed) {
		fSwaps[fSwapCount++] = { surfaceID, fCurrentTxID, txBlock };
		fSwapSource->interruptOccurred(nullptr, nullptr, 0);
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn XnuDisplayPipeUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *, OSObject *, void *)
{
	IOReturn ret = kIOReturnUnsupported;
	switch (selector) {
	case 0:  ret = doSetPipeIndex(args); break;
	case 1:  ret = kIOReturnUnsupported; break; // get_display_mode_scaler
	case 2:  ret = doGetCapabilitiesData(args); break;
	case 3:  ret = doRequestNotify(args); break;
	case 4:  ret = doTransactionBegin(args); break;
	case 5:  // transaction_set_plane_gamma_table
	case 6:  // transaction_set_pipe_pregamma_table
	case 7:  // transaction_set_pipe_postgamma_table
	case 10: // transaction_set_pipe_precsclinearization_vid
	case 11: // transaction_set_pipe_postcscgamma_vid
		ret = kIOReturnSuccess;
		break;
	case 8:  ret = doTransactionEnd(args); break;
	case 9:  ret = kIOReturnSuccess; break; // transaction_wait
	case 12: ret = kIOReturnSuccess; break; // copy_surface
	case 13: ret = kIOReturnUnsupported; break; // triage
	case 20: // display_write_done: wake waitDrawn immediately
		if (fAccel) fAccel->signalDrawn();
		return kIOReturnSuccess;
	default:
		IOLog("xnudisplaypipe: unknown selector %u\n", selector);
		ret = kIOReturnUnsupported;
		break;
	}
	if (fExtLogCount < 40) {
		fExtLogCount++;
		IOLog("xnudisplaypipe: sel=%u scIn=%u(%llu) scOut=%u stIn=%u stOut=%u async=%d -> 0x%x\n",
		    selector, args->scalarInputCount,
		    args->scalarInputCount ? (unsigned long long)args->scalarInput[0] : 0ULL,
		    args->scalarOutputCount, args->structureInputSize, args->structureOutputSize,
		    args->asyncReference ? 1 : 0, (unsigned)ret);
	}
	return ret;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
