// SPDX-License-Identifier: APSL-2.0
// XnuDisplay: x86_64 IOFramebuffer for xnulinux, replacing Apple's software-only IOBootFramebuffer.
// Publishes the hosted panel at its native resolution and refresh rate (default 144 Hz, overrideable with
// xnulinux_hz=), drives a VBL timer, and links IOFBDependentID / IOFBDependentIndex to XnuCpuMetalAccelerator
// so CoreDisplay / WindowServer can attach its Metal compositor and IOAccelDisplayPipe scanout.
#undef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 0
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <kern/clock.h>
#include <libkern/c++/OSNumber.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

static constexpr unsigned int kLinuxChan = 4;     // to x86/tools/xnu86-screen.c: the backlight's level, the mode's size
/*
 * The sizes macOS may draw at; at twice the size (HiDPI) they look like half that: 1152x648, 1280x720, 1440x810,
 * 1600x900 and 1920x1080. Linux fits whichever is on to the panel. Only those the loader's framebuffer (fb=) has room
 * for, and that one's own size, are offered. A mode's ID is its place here plus one, and 100 for the framebuffer's own.
 */
static constexpr struct { uint16_t w, h; } kSizes[] = {
	{1920, 1080}, {2304, 1296}, {2560, 1440}, {2880, 1620}, {3200, 1800}, {3840, 2160},
};
static constexpr uint32_t kSizeCount = sizeof(kSizes) / sizeof(kSizes[0]);
static constexpr IODisplayModeID kOwnModeID = 100;
static constexpr uint16_t kDefaultWidth = 2560, kPanelWidth = 2560;
static constexpr uint32_t kDefaultRefreshHz = 144;
static constexpr uint16_t kPanelWidthMM = 344;   // 15.6-inch 16:9 built-in panel
static constexpr uint16_t kPanelHeightMM = 194;

extern "C" long xnulinux_chan_control(int op, unsigned int channel);
extern "C" long xnulinux_chan_write(unsigned int channel, const void *bytes, unsigned long length);

/*
 * The panel's backlight. IOGraphicsFamily looks for a service named "backlight": with one, a built-in LCD gets Apple's
 * AppleBacklightDisplay, and that asks this for the brightness (0 to 1024). It goes to x86/tools/xnu86-screen.c through
 * a byte channel (/dev/xnu-chan4), 4 bytes a change, and from there to Linux's backlight.
 */
class XnuBacklight : public IODisplayParameterHandler {
	OSDeclareDefaultStructors(XnuBacklight)
	static constexpr unsigned int kChan = kLinuxChan;
	static constexpr SInt32 kMax = 1024;
	IODisplay *fDisplay = nullptr;      // not retained: it tells when it goes
	const OSSymbol *fParams = nullptr, *fBrightness = nullptr, *fLinear = nullptr;
	SInt32 fValue = 768;
	bool fSaid = false;
	void publish();
public:
	bool start(IOService *provider) override;
	void free() override;
	bool setDisplay(IODisplay *display) override;
	bool doIntegerSet(OSDictionary *params, const OSSymbol *name, UInt32 value) override;
	bool doDataSet(const OSSymbol *, OSData *) override { return false; }
	bool doUpdate() override;
};

OSDefineMetaClassAndStructors(XnuBacklight, IODisplayParameterHandler)

bool XnuBacklight::start(IOService *provider)
{
	if (!IOService::start(provider)) return false;
	fParams = OSSymbol::withCString(kIODisplayParametersKey);
	fBrightness = OSSymbol::withCString(kIODisplayBrightnessKey);
	fLinear = OSSymbol::withCString(kIODisplayLinearBrightnessKey);
	if (!fParams || !fBrightness || !fLinear) return false;
	long err = xnulinux_chan_control(0, kChan);
	if (err) {
		IOLog("XnuDisplay: no channel to Linux's backlight (%ld)\n", err);
		return false;
	}
	setName("backlight");
	registerService(kIOServiceSynchronous);
	return true;
}

void XnuBacklight::free()
{
	OSSafeReleaseNULL(fParams);
	OSSafeReleaseNULL(fBrightness);
	OSSafeReleaseNULL(fLinear);
	IODisplayParameterHandler::free();
}

// the parameters in the display's dictionary, which user space reads their ranges and values from
void XnuBacklight::publish()
{
	if (!fDisplay) return;
	OSObject *have = fDisplay->copyProperty(fParams);
	OSDictionary *old = OSDynamicCast(OSDictionary, have);
	OSDictionary *d = old ? OSDictionary::withDictionary(old) : OSDictionary::withCapacity(2);
	if (d) {
		const OSSymbol *names[2] = {fBrightness, fLinear};
		for (const OSSymbol *name : names) {
			IODisplay::addParameter(d, name, 0, kMax);
			IODisplay::setParameter(d, name, fValue);
		}
		fDisplay->setProperty(fParams, d);
		d->release();
	}
	OSSafeReleaseNULL(have);
}

bool XnuBacklight::setDisplay(IODisplay *display)
{
	if (display && !OSDynamicCast(IOBacklightDisplay, display)) return false;
	fDisplay = display;
	if (display) {
		publish();
		IOLog("XnuDisplay: the brightness control is up\n");
	}
	return true;
}

bool XnuBacklight::doUpdate()
{
	publish();
	return true;
}

bool XnuBacklight::doIntegerSet(OSDictionary *, const OSSymbol *name, UInt32 value)
{
	if (name != fBrightness && name != fLinear) return false;
	uint32_t v = value > (UInt32)kMax ? (uint32_t)kMax : value;
	if (v) fValue = (SInt32)v;      // 0 is the display going to sleep, not what the user chose
	long r = xnulinux_chan_write(kChan, &v, sizeof(v));
	if (r == sizeof(v) && !fSaid) {
		fSaid = true;
		IOLog("XnuDisplay: Linux sets the backlight\n");
	}
	return true;
}

class XnuAppleIntelFramebuffer : public IOFramebuffer {
	OSDeclareDefaultStructors(XnuAppleIntelFramebuffer)
public:
	bool start(IOService *provider) override;
	IOReturn getAppleSense(IOIndex connectIndex, UInt32 *senseType, UInt32 *primary, UInt32 *extended,
	    UInt32 *displayType) override;
	IOReturn enableController() override;
	void stop(IOService *provider) override;
	void free() override;

	IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
	IODeviceMemory *getVRAMRange() override;
	const char *getPixelFormats() override;
	IOItemCount getDisplayModeCount() override;
	IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) override;
	IOReturn getInformationForDisplayMode(IODisplayModeID displayMode, IODisplayModeInformation *info) override;
	UInt64 getPixelFormatsForDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
	IOReturn getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
	    IOPixelAperture aperture, IOPixelInformation *pixelInfo) override;
	IOReturn getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) override;
	IOReturn getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) override;
	IOReturn setDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
	IOReturn setStartupDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
	IOReturn getTimingInfoForDisplayMode(IODisplayModeID displayMode, IOTimingInformation *info) override;

	IOItemCount getConnectionCount() override;
	IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override;
	IOReturn setAttribute(IOSelect attribute, uintptr_t value) override;
	IOReturn getAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t *value) override;
	IOReturn setAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t value) override;
	IOReturn connectFlags(IOIndex connectIndex, IODisplayModeID displayMode, IOOptionBits *flags) override;
	IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, void *data) override;
	IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, void *data, bool syncToVBL) override;
	bool isConsoleDevice() override;
	// "XnuDisplayTiming": the current mode's timing, into the IODetailedTimingInformationV2 that p1 points to
	using IOFramebuffer::callPlatformFunction;
	IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;

	void getVBLTime(AbsoluteTime *time, AbsoluteTime *delta) override;
	IOReturn registerForInterruptType(IOSelect interruptType, IOFBInterruptProc proc,
	    OSObject *target, void *ref, void **interruptRef) override;
	IOReturn unregisterInterrupt(void *interruptRef) override;
	IOReturn setInterruptState(void *interruptRef, UInt32 state) override;

private:
	static void vblTimerFired(OSObject *owner, IOTimerEventSource *sender);
	void armVBLTimer();

	// the mode's size; false: there is no such mode
	bool sizeOf(IODisplayModeID mode, uint32_t *w, uint32_t *h) const;
	void tellSize();

	PE_Video fVideo {};             // the loader's framebuffer: the largest mode
	IODisplayModeID fMode = kOwnModeID;
	bool fManySizes = false;        // Linux listens, and will follow a change of size
	IOService *fAccel = nullptr;
	uint32_t fRefreshHz = kDefaultRefreshHz;
	uint64_t fVBLPeriodNs = 0;
	AbsoluteTime fVBLDelta = 0;
	bool fAccelerated = false;
	bool fPoweredOn = true;

	IOWorkLoop *fVBLWorkLoop = nullptr;
	IOTimerEventSource *fVBLTimer = nullptr;
	IOFBInterruptProc fVBLProc = nullptr;
	OSObject *fVBLTarget = nullptr;
	void *fVBLRef = nullptr;
	bool fVBLEnabled = false;
	uint64_t fVBLCount = 0;
};

OSDefineMetaClassAndStructors(XnuAppleIntelFramebuffer, IOFramebuffer)

bool XnuAppleIntelFramebuffer::start(IOService *provider)
{
	if (provider) {
		OSNumber *slotNum = OSDynamicCast(OSNumber, provider->getProperty("XnuGpuSlot"));
		if (slotNum && slotNum->unsigned32BitValue() != 0) return false;
	}
	// before IOFramebuffer looks for a backlight (once, when it opens)
	XnuBacklight *light = new XnuBacklight;
	// (attached here: IODisplay looks for parameter handlers among the framebuffer's children)
	if (light && light->init() && light->attach(this) && !light->start(this))
		light->detach(this);
	OSSafeReleaseNULL(light);
	return IOFramebuffer::start(provider);
}

// A flat panel: what AppleBacklightDisplay asks of a built-in display
IOReturn XnuAppleIntelFramebuffer::getAppleSense(IOIndex connectIndex, UInt32 *senseType, UInt32 *primary,
    UInt32 *extended, UInt32 *displayType)
{
	if (connectIndex != 0) return kIOReturnBadArgument;
	if (senseType) *senseType = 0;
	if (primary) *primary = 0;
	if (extended) *extended = 0;
	if (displayType) *displayType = 20;     // kGenericLCD
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::enableController()
{
	IOPlatformExpert *platform = getPlatform();
	if (!platform || platform->getConsoleInfo(&fVideo) != kIOReturnSuccess ||
	    fVideo.v_baseAddr == 0 || fVideo.v_width == 0 || fVideo.v_height == 0) {
		IOLog("XnuDisplay: no console framebuffer available\n");
		return kIOReturnNoDevice;
	}
	fVideo.v_baseAddr &= ~3ULL;

	uint32_t hz = kDefaultRefreshHz;
	if (PE_parse_boot_argn("xnulinux_hz", &hz, sizeof(hz))) {
		if (hz < 30) hz = 30;
		if (hz > 240) hz = 240;
	}
	fRefreshHz = hz;
	fVBLPeriodNs = 1000000000ULL / fRefreshHz;
	nanoseconds_to_absolutetime(fVBLPeriodNs, &fVBLDelta);

	// Link to XnuCpuMetalAccelerator (slot 0 primary) when the host GPU is enabled so CoreDisplay attaches Metal + DisplayPipe.
	if (IORegistryEntry *gpuNode = IORegistryEntry::fromPath("/chosen/xnulinux-gpu", gIODTPlane)) {
		gpuNode->release();
		OSDictionary *match = IOService::serviceMatching("XnuCpuMetalAccelerator");
		if (match) {
			if (OSDictionary *pm = OSDictionary::withCapacity(1)) {
				if (OSNumber *slotZero = OSNumber::withNumber(0ULL, 32)) {
					pm->setObject("XnuGpuSlot", slotZero);
					slotZero->release();
				}
				match->setObject("IOPropertyMatch", pm);
				pm->release();
			}
		}
		IOService *accel = match ? IOService::waitForMatchingService(match, 5ULL * kSecondScale) : nullptr;
		if (accel) {
			uint64_t regID = accel->getRegistryEntryID();
			setProperty(kIOFBDependentIDKey, regID, 64);
			setProperty(kIOFBDependentIndexKey, 0ULL, 32);
			setProperty("IOAccelRevision", 2ULL, 32);
			fAccelerated = true;
			fAccel = accel;
			fAccel->retain();
			IOLog("XnuDisplay: linked to %s (IOFBDependentID=0x%llx, index=0)\n",
			    accel->getMetaClass()->getClassName(), (unsigned long long)regID);
			accel->release();
		} else {
			IOLog("XnuDisplay: XnuCpuMetalAccelerator not found within timeout; running unlinked\n");
		}
	}

	fManySizes = (xnulinux_chan_control(4, kLinuxChan) & 1) != 0 && fVideo.v_rowBytes == fVideo.v_width * 4;
	fMode = kOwnModeID;
	for (uint32_t i = 0; i < kSizeCount; i++) {
		uint32_t w, h;
		if (kSizes[i].w == kDefaultWidth && sizeOf((IODisplayModeID)i + 1, &w, &h)) fMode = (IODisplayModeID)i + 1;
	}
	tellSize();

	// Boot display marker; IOGraphics/AppleDisplay populates IOFBConfig and display properties itself.
	setProperty("AAPL,boot-display", kOSBooleanTrue);

	fVBLWorkLoop = IOWorkLoop::workLoop();
	if (fVBLWorkLoop) {
		fVBLTimer = IOTimerEventSource::timerEventSource(this, vblTimerFired);
		if (fVBLTimer) fVBLWorkLoop->addEventSource(fVBLTimer);
	}

	IOLog("XnuDisplay: %lux%lu @ %u Hz (pitch %lu, phys 0x%llx, accel=%d)\n",
	    fVideo.v_width, fVideo.v_height, fRefreshHz, fVideo.v_rowBytes,
	    (unsigned long long)fVideo.v_baseAddr, fAccelerated ? 1 : 0);
	return kIOReturnSuccess;
}

void XnuAppleIntelFramebuffer::stop(IOService *provider)
{
	fVBLEnabled = false;
	if (fVBLTimer) {
		fVBLTimer->cancelTimeout();
		if (fVBLWorkLoop) fVBLWorkLoop->removeEventSource(fVBLTimer);
		OSSafeReleaseNULL(fVBLTimer);
	}
	OSSafeReleaseNULL(fVBLWorkLoop);
	IOFramebuffer::stop(provider);
}

void XnuAppleIntelFramebuffer::free()
{
	OSSafeReleaseNULL(fAccel);
	OSSafeReleaseNULL(fVBLTimer);
	OSSafeReleaseNULL(fVBLWorkLoop);
	IOFramebuffer::free();
}

bool XnuAppleIntelFramebuffer::sizeOf(IODisplayModeID mode, uint32_t *w, uint32_t *h) const
{
	uint32_t tw = (uint32_t)fVideo.v_width, th = (uint32_t)fVideo.v_height;
	if (mode == kOwnModeID) {
		// one of the list's own sizes goes by its place there
		for (uint32_t i = 0; fManySizes && i < kSizeCount; i++)
			if (kSizes[i].w == tw && kSizes[i].h == th) return false;
	} else {
		if (!fManySizes || mode < 1 || mode > (IODisplayModeID)kSizeCount) return false;
		uint32_t mw = kSizes[mode - 1].w, mh = kSizes[mode - 1].h;
		if (mw > tw || mh > th || (uint64_t)mw * th != (uint64_t)mh * tw) return false;
		tw = mw;
		th = mh;
	}
	*w = tw;
	*h = th;
	return true;
}

// the size that is on, to what copies the frames here (XnuCpuMetal's display pipe) and to what shows them (Linux)
void XnuAppleIntelFramebuffer::tellSize()
{
	uint32_t w = 0, h = 0;
	if (!sizeOf(fMode, &w, &h)) return;
	if (fAccel)
		fAccel->callPlatformFunction("XnuDisplaySize", false, (void *)(uintptr_t)w, (void *)(uintptr_t)h, nullptr, nullptr);
	if (fManySizes) {
		uint32_t v = 1u << 31 | w << 14 | h;
		long r = xnulinux_chan_write(kLinuxChan, &v, sizeof(v));
		if (r != sizeof(v)) IOLog("XnuDisplay: Linux did not hear of the new size (%ld)\n", r);
	}
	IOLog("XnuDisplay: the screen is %ux%u\n", w, h);
}

IODeviceMemory *XnuAppleIntelFramebuffer::getApertureRange(IOPixelAperture aperture)
{
	uint32_t w = 0, h = 0;
	if (aperture != kIOFBSystemAperture || !sizeOf(fMode, &w, &h)) return nullptr;
	return IODeviceMemory::withRange(fVideo.v_baseAddr, (IOByteCount)w * 4 * h);
}

IODeviceMemory *XnuAppleIntelFramebuffer::getVRAMRange()
{
	return IODeviceMemory::withRange(fVideo.v_baseAddr, (IOByteCount)fVideo.v_rowBytes * fVideo.v_height);
}

const char *XnuAppleIntelFramebuffer::getPixelFormats()
{
	return IO32BitDirectPixels "\0\0";
}

IOItemCount XnuAppleIntelFramebuffer::getDisplayModeCount()
{
	uint32_t w, h;
	IOItemCount n = sizeOf(kOwnModeID, &w, &h) ? 1 : 0;
	for (uint32_t i = 0; i < kSizeCount; i++)
		if (sizeOf((IODisplayModeID)i + 1, &w, &h)) n++;
	return n;
}

IOReturn XnuAppleIntelFramebuffer::getDisplayModes(IODisplayModeID *allDisplayModes)
{
	if (!allDisplayModes) return kIOReturnBadArgument;
	uint32_t w, h;
	for (uint32_t i = 0; i < kSizeCount; i++)
		if (sizeOf((IODisplayModeID)i + 1, &w, &h)) *allDisplayModes++ = (IODisplayModeID)i + 1;
	if (sizeOf(kOwnModeID, &w, &h)) *allDisplayModes = kOwnModeID;
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::getInformationForDisplayMode(IODisplayModeID displayMode, IODisplayModeInformation *info)
{
	uint32_t w = 0, h = 0;
	if (!info || !sizeOf(displayMode, &w, &h)) return kIOReturnBadArgument;
	bzero(info, sizeof(*info));
	info->nominalWidth = w;
	info->nominalHeight = h;
	info->refreshRate = (IOFixed1616)(fRefreshHz << 16);
	info->maxDepthIndex = 0;
	IOOptionBits flags = 0;
	connectFlags(0, displayMode, &flags);
	info->flags = flags | kDisplayModeAlwaysShowFlag;
	info->imageWidth = kPanelWidthMM;
	info->imageHeight = kPanelHeightMM;
	return kIOReturnSuccess;
}

UInt64 XnuAppleIntelFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex)
{
	return 0;
}

IOReturn XnuAppleIntelFramebuffer::getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
    IOPixelAperture aperture, IOPixelInformation *pixelInfo)
{
	uint32_t w = 0, h = 0;
	if (!sizeOf(displayMode, &w, &h) || depth != 0 || aperture != kIOFBSystemAperture || !pixelInfo)
		return kIOReturnBadArgument;
	bzero(pixelInfo, sizeof(*pixelInfo));
	pixelInfo->bytesPerRow = w == (uint32_t)fVideo.v_width ? (UInt32)fVideo.v_rowBytes : w * 4;
	pixelInfo->bytesPerPlane = 0;
	pixelInfo->bitsPerPixel = 32;
	pixelInfo->pixelType = kIORGBDirectPixels;
	pixelInfo->componentCount = 3;
	pixelInfo->bitsPerComponent = 8;
	pixelInfo->componentMasks[0] = 0x00ff0000;
	pixelInfo->componentMasks[1] = 0x0000ff00;
	pixelInfo->componentMasks[2] = 0x000000ff;
	strlcpy(pixelInfo->pixelFormat, IO32BitDirectPixels, sizeof(pixelInfo->pixelFormat));
	pixelInfo->flags = kFramebufferSupportsCopybackCache;
	pixelInfo->activeWidth = w;
	pixelInfo->activeHeight = h;
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth)
{
	if (displayMode) *displayMode = fMode;
	if (depth) *depth = 0;
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth)
{
	return getCurrentDisplayMode(displayMode, depth);
}

IOReturn XnuAppleIntelFramebuffer::setDisplayMode(IODisplayModeID displayMode, IOIndex depth)
{
	uint32_t w = 0, h = 0;
	if (depth != 0 || !sizeOf(displayMode, &w, &h)) return kIOReturnBadArgument;
	if (displayMode != fMode) {
		fMode = displayMode;
		tellSize();
	}
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::setStartupDisplayMode(IODisplayModeID displayMode, IOIndex depth)
{
	uint32_t w, h;
	return depth == 0 && sizeOf(displayMode, &w, &h) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn XnuAppleIntelFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID displayMode, IOTimingInformation *info)
{
	uint32_t w = 0, h = 0;
	if (!info || !sizeOf(displayMode, &w, &h)) return kIOReturnBadArgument;
	bzero(info, sizeof(*info));
	info->appleTimingID = 0;
	info->flags = kIODetailedTimingValid;

	IODetailedTimingInformationV2 &t = info->detailedInfo.v2;
	uint32_t hblank = 80;
	uint32_t vblank = 80;
	uint64_t pclk = (uint64_t)(w + hblank) * (uint64_t)(h + vblank) * fRefreshHz;

	t.signalConfig = kIODigitalSignal;
	t.pixelClock = pclk;
	t.minPixelClock = pclk;
	t.maxPixelClock = pclk;
	t.horizontalActive = w;
	t.horizontalBlanking = hblank;
	t.horizontalSyncOffset = 8;
	t.horizontalSyncPulseWidth = 32;
	t.verticalActive = h;
	t.verticalBlanking = vblank;
	t.verticalSyncOffset = 3;
	t.verticalSyncPulseWidth = 5;
	t.horizontalSyncConfig = kIOSyncPositivePolarity;
	t.verticalSyncConfig = kIOSyncPositivePolarity;
	t.numLinks = 1;
	t.pixelEncoding = kIOPixelEncodingRGB444;
	t.bitsPerColorComponent = kIOBitsPerColorComponent8;
	t.colorimetry = kIOColorimetrysRGB;
	t.dynamicRange = kIODynamicRangeSDR;
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
	if (name && name->isEqualTo("XnuDisplayTiming")) {
		IOTimingInformation info;
		IOReturn ret = p1 ? getTimingInfoForDisplayMode(fMode, &info) : kIOReturnBadArgument;
		if (ret == kIOReturnSuccess) *(IODetailedTimingInformationV2 *)p1 = info.detailedInfo.v2;
		return ret;
	}
	return IOFramebuffer::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

IOItemCount XnuAppleIntelFramebuffer::getConnectionCount()
{
	return 1;
}

IOReturn XnuAppleIntelFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value)
{
	if (!value) return kIOReturnBadArgument;
	switch (attribute) {
	case kIOHardwareCursorAttribute:
		*value = 0;
		return kIOReturnSuccess;
	case kIOPowerAttribute:
	case kIODriverPowerAttribute:
		*value = fPoweredOn ? 1 : 0;
		return kIOReturnSuccess;
	case kIOClamshellStateAttribute:
		*value = 0;
		return kIOReturnSuccess;
	case kIOFBVariableRefreshRate:
		*value = 0;
		return kIOReturnSuccess;
	default:
		return IOFramebuffer::getAttribute(attribute, value);
	}
}

IOReturn XnuAppleIntelFramebuffer::setAttribute(IOSelect attribute, uintptr_t value)
{
	switch (attribute) {
	case kIOPowerAttribute:
	case kIODriverPowerAttribute:
		fPoweredOn = (value != 0);
		return kIOReturnSuccess;
	case kIOWindowServerActiveAttribute:
	case 0x77736161u: // 'wsaa' (kIOWSAA)
		return kIOReturnSuccess;
	default:
		return IOFramebuffer::setAttribute(attribute, value);
	}
}

IOReturn XnuAppleIntelFramebuffer::getAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t *value)
{
	if (connectIndex != 0 || !value) return kIOReturnBadArgument;
	switch (attribute) {
	case kConnectionFlags:
		*value = kIOConnectionBuiltIn;
		return kIOReturnSuccess;
	case kConnectionEnable:
	case kConnectionCheckEnable:
		*value = 1;
		return kIOReturnSuccess;
	case kConnectionColorDepthsSupported:
		*value = kIODisplayRGBColorComponentBits8;
		return kIOReturnSuccess;
	case kConnectionControllerDepthsSupported:
		*value = kIODisplayRGBColorComponentBits8;
		return kIOReturnSuccess;
	case kConnectionControllerColorDepth:
		*value = kIODisplayRGBColorComponentBits8;
		return kIOReturnSuccess;
	default:
		return IOFramebuffer::getAttributeForConnection(connectIndex, attribute, value);
	}
}

IOReturn XnuAppleIntelFramebuffer::setAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t value)
{
	if (connectIndex != 0) return kIOReturnBadArgument;
	switch (attribute) {
	case kConnectionPower:
	case kConnectionEnable:
	case kConnectionSyncEnable:
		return kIOReturnSuccess;
	default:
		return IOFramebuffer::setAttributeForConnection(connectIndex, attribute, value);
	}
}

IOReturn XnuAppleIntelFramebuffer::connectFlags(IOIndex connectIndex, IODisplayModeID displayMode, IOOptionBits *flags)
{
	uint32_t w = 0, h = 0, dw = 0;
	if (connectIndex != 0 || !flags || !sizeOf(displayMode, &w, &h)) return kIOReturnBadArgument;
	// the default: 2560x1440, or the framebuffer's own size where that does not fit
	dw = fManySizes && fVideo.v_width >= kDefaultWidth ? kDefaultWidth : (uint32_t)fVideo.v_width;
	*flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeBuiltInFlag |
	    (w == dw ? kDisplayModeDefaultFlag : 0) | (w == kPanelWidth || !fManySizes ? kDisplayModeNativeFlag : 0) |
	    (fAccelerated ? kDisplayModeAcceleratorBackedFlag : 0);
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::setGammaTable(UInt32, UInt32, UInt32, void *)
{
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::setGammaTable(UInt32, UInt32, UInt32, void *, bool)
{
	return kIOReturnSuccess;
}

bool XnuAppleIntelFramebuffer::isConsoleDevice()
{
	return getProvider() && getProvider()->getProperty("AAPL,boot-display") != nullptr;
}

void XnuAppleIntelFramebuffer::getVBLTime(AbsoluteTime *time, AbsoluteTime *delta)
{
	AbsoluteTime now = 0;
	clock_get_uptime(&now);
	uint64_t nowNs = 0;
	absolutetime_to_nanoseconds(now, &nowNs);
	uint64_t lastNs = fVBLPeriodNs ? (nowNs - (nowNs % fVBLPeriodNs)) : nowNs;
	if (time) nanoseconds_to_absolutetime(lastNs, time);
	if (delta) *delta = fVBLDelta;
}

void XnuAppleIntelFramebuffer::armVBLTimer()
{
	if (!fVBLTimer || !fVBLEnabled) return;
	uint64_t nowNs = 0;
	AbsoluteTime now = 0;
	clock_get_uptime(&now);
	absolutetime_to_nanoseconds(now, &nowNs);
	uint64_t rem = fVBLPeriodNs - (nowNs % fVBLPeriodNs);
	if (rem < 500000ULL) rem += fVBLPeriodNs;
	fVBLTimer->setTimeout((UInt32)rem, kNanosecondScale);
}

void XnuAppleIntelFramebuffer::vblTimerFired(OSObject *owner, IOTimerEventSource *)
{
	XnuAppleIntelFramebuffer *self = OSDynamicCast(XnuAppleIntelFramebuffer, owner);
	if (!self || !self->fVBLEnabled) return;
	self->fVBLCount++;
	if (self->fVBLProc) self->fVBLProc(self->fVBLTarget, self->fVBLRef);
	self->armVBLTimer();
}

IOReturn XnuAppleIntelFramebuffer::registerForInterruptType(IOSelect interruptType, IOFBInterruptProc proc,
    OSObject *target, void *ref, void **interruptRef)
{
	if (interruptType != kIOFBVBLInterruptType) return kIOReturnUnsupported;
	fVBLProc = proc;
	fVBLTarget = target;
	fVBLRef = ref;
	if (interruptRef) *interruptRef = (void *)1;
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::unregisterInterrupt(void *interruptRef)
{
	if (interruptRef != (void *)1) return kIOReturnBadArgument;
	fVBLEnabled = false;
	if (fVBLTimer) fVBLTimer->cancelTimeout();
	fVBLProc = nullptr;
	fVBLTarget = nullptr;
	fVBLRef = nullptr;
	return kIOReturnSuccess;
}

IOReturn XnuAppleIntelFramebuffer::setInterruptState(void *interruptRef, UInt32 state)
{
	if (interruptRef != (void *)1) return kIOReturnBadArgument;
	fVBLEnabled = (state != 0);
	if (fVBLEnabled) {
		armVBLTimer();
	} else if (fVBLTimer) {
		fVBLTimer->cancelTimeout();
	}
	return kIOReturnSuccess;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
