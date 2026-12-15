// SPDX-License-Identifier: APSL-2.0
// XnuHID: the hosted macOS's keyboard and pointer. Linux reads the laptop's own (x86/tools/xnu86-screen.c, from evdev)
// and writes HID reports into a ring in a page of Linux's memory (x86/xnu86: /dev/xnu86-input, /chosen/xnulinux-input
// "ring" and "size"). XnuHIDHub maps that page write-back, as Linux has it, looks at it every few milliseconds, and hands
// each report to one of two IOHIDDevices: a keyboard (the boot keyboard report: modifiers and six keys) and a pointer
// (three buttons, relative x and y, a wheel and a horizontal wheel). IOHIDFamily's event driver takes them from there,
// as for any USB keyboard and mouse; WindowServer gets their events through hidd and IOHIDSystem.
//
// The laptop's touchpad comes twice: as that pointer's reports (slot type 3), and as frames of its fingers (type 2, one
// slot a finger). The fingers go to VoodooInput (acidanthera's, a kext of its own in the collection), which makes a Magic
// Trackpad of them that Apple's own driver takes, with macOS's gestures. The pointer's are used until that driver is there.
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <kern/clock.h>

namespace {
constexpr uint32_t kRingMagic = 0x44494858;    // "XHID", x86/xnu86's HID_RING_*
constexpr uint32_t kRingHead = 64, kRingTail = 128, kRingSlots = 256, kSlot = 16;
constexpr uint32_t kPollMS = 2, kActivePollMS = 1;
constexpr uint32_t kMaxFingers = 10;
// a finger's slot: 14 bytes after the type and length, as x86/tools/xnu86-screen.c writes them
enum { kTouchDown = 1, kTouchButton = 2 };
struct TouchSlot {
	uint8_t index, count;       // of the fingers in this frame; count 0: nothing touches any more
	uint8_t id, flags;
	uint16_t x, y;              // 0 to kTouchMax, from the touchpad's top left
	uint16_t ms;                // Linux's time of the frame
	uint8_t reserved[4];
} __attribute__((packed));
static_assert(sizeof(TouchSlot) == kSlot - 2, "a slot's payload");
constexpr uint32_t kTouchMax = 32767;
constexpr uint32_t kTouchWidth = 12400, kTouchHeight = 7600;    // the Razer Blade's, in 0.01 mm

// VoodooInput 1.1.7's interface (VoodooInputMessages.h, VoodooInputEvent.h, VoodooInputTransducer.h)
constexpr uint32_t kVoodooInputMessage = 12345;
struct VoodooCoordinates {
	UInt32 x, y;
	UInt8 pressure, width;
};
struct VoodooTransducer {
	AbsoluteTime timestamp;
	int fingerType;             // 1 the thumb, 2 to 5 the fingers
	UInt32 secondaryId;
	int type;                   // 0 a stylus, 1 a finger
	bool isValid, isPhysicalButtonDown, isTransducerActive, supportsPressure;
	VoodooCoordinates current, previous;
	UInt32 maxPressure;
};
struct VoodooEvent {
	UInt8 contact_count;
	AbsoluteTime timestamp;
	VoodooTransducer transducers[kMaxFingers];
};
static_assert(sizeof(VoodooTransducer) == 56 && sizeof(VoodooEvent) == 16 + 56 * kMaxFingers, "VoodooInput's layout");

// the USB HID boot keyboard (modifiers, a reserved byte, six key codes; five LEDs out)
const uint8_t kKeyboardDescriptor[] = {
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
	0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
	0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
	0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x81, 0x00,
	0xc0,
};
// a mouse: three buttons, then x, y, the wheel (signed bytes, relative) and AC Pan (the horizontal wheel)
const uint8_t kPointerDescriptor[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
	0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x03,
	0x81, 0x06, 0x05, 0x0c, 0x0a, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81,
	0x06, 0xc0, 0xc0,
};
// the keys that are no keyboard usage (brightness): one consumer usage at a time, 16 bits, 0 for none
const uint8_t kConsumerDescriptor[] = {
	0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x15, 0x00, 0x26, 0xff, 0x03, 0x19, 0x00, 0x2a, 0xff, 0x03,
	0x75, 0x10, 0x95, 0x01, 0x81, 0x00, 0xc0,
};
}

class XnuHIDDevice : public IOHIDDevice {
	OSDeclareDefaultStructors(XnuHIDDevice)
	const uint8_t *fDescriptor = nullptr;
	size_t fDescriptorSize = 0;
	uint32_t fUsage = 0, fPage = kHIDPage_GenericDesktop;
	const char *fProduct = "";
	uint32_t fProductID = 0;
	IOBufferMemoryDescriptor *fReport = nullptr;
public:
	bool initWith(const uint8_t *descriptor, size_t size, uint32_t usage, const char *product, uint32_t productID);
	void free() override;
	IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
	OSString *newTransportString() const override { return OSString::withCString("SPI"); }
	OSString *newManufacturerString() const override { return OSString::withCString("xnulinux"); }
	OSString *newProductString() const override { return OSString::withCString(fProduct); }
	OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x1209, 32); }
	OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(fProductID, 32); }
	OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(fPage, 32); }
	OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(fUsage, 32); }
	OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x58484944 + fProductID, 32); }
	IOReturn setReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits) override { return kIOReturnSuccess; }
	void deliver(const uint8_t *bytes, size_t length);
};

OSDefineMetaClassAndStructors(XnuHIDDevice, IOHIDDevice);

bool
XnuHIDDevice::initWith(const uint8_t *descriptor, size_t size, uint32_t usage, const char *product, uint32_t productID)
{
	if (!IOHIDDevice::init(nullptr)) {
		return false;
	}
	fDescriptor = descriptor;
	fDescriptorSize = size;
	fUsage = usage & 0xffff;
	fPage = usage >> 16 ? usage >> 16 : (uint32_t)kHIDPage_GenericDesktop;
	fProduct = product;
	fProductID = productID;
	fReport = IOBufferMemoryDescriptor::withCapacity(kSlot, kIODirectionOutIn);
	setProperty(kIOHIDBuiltInKey, kOSBooleanTrue);
	/*
	 * IOHIDFamily's MatchPropertyTable passes a personality that names HIDDefaultBehavior (as the in-kernel
	 * IOHIDEventDriver ones do) only to a device that has the property; a Mac's transports set it, and without
	 * it every in-kernel event driver is refused ("family specific matching fails").
	 */
	setProperty("HIDDefaultBehavior", "");
	return fReport != nullptr;
}

void
XnuHIDDevice::free()
{
	OSSafeReleaseNULL(fReport);
	IOHIDDevice::free();
}

IOReturn
XnuHIDDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
	IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::withBytes(fDescriptor, fDescriptorSize, kIODirectionOutIn);
	if (d == nullptr) {
		return kIOReturnNoMemory;
	}
	*descriptor = d;
	return kIOReturnSuccess;
}

void
XnuHIDDevice::deliver(const uint8_t *bytes, size_t length)
{
	fReport->setLength(length);
	fReport->writeBytes(0, bytes, length);
	handleReport(fReport, kIOHIDReportTypeInput, 0);
}

// What VoodooInput attaches to: it matches the property, opens this, and takes messages.
class XnuTouchpad : public IOService {
	OSDeclareDefaultStructors(XnuTouchpad)
	IOService *fVoodoo = nullptr;
	VoodooEvent fEvent = {};        // the newest frame
	uint64_t fLastNs = 0, fFrames = 0;
	uint16_t fLastMs = 0;
	uint8_t fGot = 0;               // the fingers of the next frame that have come
	bool fDriverUp = false;
	VoodooEvent fNext = {};
	static bool has(IORegistryEntry *entry, const char *name, int depth);
	void send(uint64_t ns);
public:
	bool start(IOService *provider) override;
	bool handleOpen(IOService *client, IOOptionBits options, void *arg) override;
	void handleClose(IOService *client, IOOptionBits options) override;
	bool handleIsOpen(const IOService *client) const override;
	void slot(const TouchSlot &t);
	void repeat();
	bool look();                    // is Apple's trackpad driver on VoodooInput's device?
	bool driverUp() const { return fDriverUp && fVoodoo; }
	bool touched() const { return fEvent.contact_count != 0; }
};

OSDefineMetaClassAndStructors(XnuTouchpad, IOService);

bool
XnuTouchpad::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty("IOFBTransform", 0ULL, 8);
	setProperty("Logical Max X", kTouchMax, 32);
	setProperty("Logical Max Y", kTouchMax, 32);
	setProperty("Physical Max X", kTouchWidth, 32);
	setProperty("Physical Max Y", kTouchHeight, 32);
	setProperty("VoodooInputSupported", kOSBooleanTrue);
	registerService();
	return true;
}

bool
XnuTouchpad::handleOpen(IOService *client, IOOptionBits, void *)
{
	if (fVoodoo || !client || !client->getProperty("VoodooInput Instance")) {
		return false;
	}
	client->retain();
	fVoodoo = client;
	IOLog("XnuHID: VoodooInput has the touchpad\n");
	return true;
}

void
XnuTouchpad::handleClose(IOService *client, IOOptionBits)
{
	if (client == fVoodoo) {
		fDriverUp = false;
		OSSafeReleaseNULL(fVoodoo);
	}
}

bool
XnuTouchpad::handleIsOpen(const IOService *client) const
{
	return client ? client == fVoodoo : fVoodoo != nullptr;
}

bool
XnuTouchpad::has(IORegistryEntry *entry, const char *name, int depth)
{
	bool found = false;
	OSIterator *it = entry->getChildIterator(gIOServicePlane);

	while (it && !found) {
		IORegistryEntry *child = OSDynamicCast(IORegistryEntry, it->getNextObject());
		if (!child) {
			break;
		}
		found = !strcmp(child->getMetaClass()->getClassName(), name) || (depth > 0 && has(child, name, depth - 1));
	}
	OSSafeReleaseNULL(it);
	return found;
}

bool
XnuTouchpad::look()
{
	if (!fDriverUp && fVoodoo && has(fVoodoo, "AppleMultitouchTrackpadHIDEventDriver", 4)) {
		fDriverUp = true;
		IOLog("XnuHID: Apple's trackpad driver is up: the touchpad goes to it\n");
	}
	return fDriverUp;
}

void
XnuTouchpad::send(uint64_t ns)
{
	AbsoluteTime t;

	if (ns <= fLastNs) {
		ns = fLastNs + 1000000;
	}
	fLastNs = ns;
	nanoseconds_to_absolutetime(ns, &t);
	fEvent.timestamp = t;
	for (uint32_t i = 0; i < fEvent.contact_count; i++) {
		fEvent.transducers[i].timestamp = t;
	}
	if (fVoodoo) {
		messageClient(kVoodooInputMessage, fVoodoo, &fEvent, sizeof(fEvent));
	}
}

// One finger of a frame. The frame goes when its last has come; one that lost a slot (a full ring) does not.
void
XnuTouchpad::slot(const TouchSlot &t)
{
	uint64_t now, ns;

	if (t.count == 0 || t.count > kMaxFingers || t.index >= t.count || t.index != fGot) {
		fGot = 0;
		if (t.index != 0 || t.count == 0 || t.count > kMaxFingers) {
			return;
		}
	}
	VoodooTransducer &f = fNext.transducers[t.index];
	bzero(&f, sizeof(f));
	f.fingerType = 2 + t.index % 4;
	f.secondaryId = t.id;
	f.type = 1;
	f.isValid = true;
	f.isTransducerActive = t.flags & kTouchDown;
	f.isPhysicalButtonDown = t.flags & kTouchButton;
	f.current.x = t.x < kTouchMax ? t.x : kTouchMax;
	f.current.y = t.y < kTouchMax ? t.y : kTouchMax;
	if (++fGot < t.count) {
		return;
	}
	fGot = 0;
	fNext.contact_count = t.count;
	fEvent = fNext;
	// frames that were read together keep Linux's times between them, or the fingers would seem to leap
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	ns = fLastNs + (uint64_t)(uint16_t)(t.ms - fLastMs) * 1000000ULL;
	if (ns > now || ns + 30000000ULL < now) {
		ns = now;
	}
	fLastMs = t.ms;
	send(ns);
	// what has lifted is said once
	uint8_t n = 0;
	for (uint32_t i = 0; i < fEvent.contact_count; i++) {
		if (fEvent.transducers[i].isTransducerActive) {
			fEvent.transducers[n++] = fEvent.transducers[i];
		}
	}
	fEvent.contact_count = n;
	fFrames++;
}

// Linux says nothing while the fingers rest; a trackpad goes on reporting them (macOS takes their speed from that).
void
XnuTouchpad::repeat()
{
	uint64_t now;

	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	if (fEvent.contact_count && now >= fLastNs + 12000000ULL) {
		fLastMs += (uint16_t)((now - fLastNs) / 1000000ULL);
		send(now);
	}
}

class XnuHIDHub : public IOService {
	OSDeclareDefaultStructors(XnuHIDHub)
	IOMemoryDescriptor *fRingDesc = nullptr;
	IOMemoryMap *fRingMap = nullptr;
	volatile uint8_t *fRing = nullptr;
	volatile uint32_t *fWords = nullptr;        // the ring's header, as 32-bit words
	uint32_t fSlots = 0;
	IOTimerEventSource *fTimer = nullptr;
	XnuHIDDevice *fDevices[3] = {};             // the keyboard, the pointer, the brightness keys
	XnuTouchpad *fTouchpad = nullptr;
	uint64_t fStartNs = 0, fLastEventNs = 0;
	uint64_t fLooked = 0;
	uint64_t fReports = 0;
	uint32_t fLoggedDriversMask = 0;
	void logDrivers();
	static void poll(OSObject *owner, IOTimerEventSource *sender);
public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(XnuHIDHub, IOService);

bool
XnuHIDHub::start(IOService *provider)
{
	IORegistryEntry *node = IORegistryEntry::fromPath("/chosen/xnulinux-input", gIODTPlane);
	OSData *ring = node ? OSDynamicCast(OSData, node->getProperty("ring")) : nullptr;
	OSData *size = node ? OSDynamicCast(OSData, node->getProperty("size")) : nullptr;
	uint64_t pa = 0;
	uint32_t len = 0;

	if (ring && ring->getLength() == sizeof(pa)) {
		memcpy(&pa, ring->getBytesNoCopy(), sizeof(pa));
	}
	if (size && size->getLength() == sizeof(len)) {
		memcpy(&len, size->getBytesNoCopy(), sizeof(len));
	}
	OSSafeReleaseNULL(node);
	if (pa == 0 || len < 4096 || !IOService::start(provider)) {
		IOLog("XnuHID: no input ring from the loader\n");
		return false;
	}
	fRingDesc = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
	fRingMap = fRingDesc ? fRingDesc->map(kIOMapCopybackCache) : nullptr;
	if (fRingMap == nullptr) {
		IOLog("XnuHID: cannot map the input ring at 0x%llx\n", pa);
		return false;
	}
	fRing = (volatile uint8_t *)fRingMap->getVirtualAddress();
	fWords = (volatile uint32_t *)fRingMap->getVirtualAddress();
	if (fWords[0] != kRingMagic) {
		IOLog("XnuHID: the input ring at 0x%llx has no magic\n", pa);
		return false;
	}
	fSlots = fWords[1];

	static const struct {
		const uint8_t *d;
		size_t n;
		uint32_t usage;
		const char *name;
	} kinds[3] = {
		{ kKeyboardDescriptor, sizeof(kKeyboardDescriptor), kHIDUsage_GD_Keyboard, "xnulinux Keyboard" },
		{ kPointerDescriptor, sizeof(kPointerDescriptor), kHIDUsage_GD_Mouse, "xnulinux Pointer" },
		{ kConsumerDescriptor, sizeof(kConsumerDescriptor), kHIDPage_Consumer << 16 | kHIDUsage_Csmr_ConsumerControl,
		  "xnulinux Keys" },
	};
	for (int i = 0; i < 3; i++) {
		XnuHIDDevice *dev = new XnuHIDDevice;
		if (dev == nullptr || !dev->initWith(kinds[i].d, kinds[i].n, kinds[i].usage, kinds[i].name, (uint32_t)i + 1) ||
		    !dev->attach(this)) {
			OSSafeReleaseNULL(dev);
			continue;
		}
		if (!dev->start(this)) {
			dev->detach(this);
			OSSafeReleaseNULL(dev);
			continue;
		}
		fDevices[i] = dev;
	}

	fTouchpad = new XnuTouchpad;
	if (fTouchpad && (!fTouchpad->init() || !fTouchpad->attach(this))) {
		OSSafeReleaseNULL(fTouchpad);
	} else if (fTouchpad && !fTouchpad->start(this)) {
		fTouchpad->detach(this);
		OSSafeReleaseNULL(fTouchpad);
	}

	fTimer = IOTimerEventSource::timerEventSource(this, &XnuHIDHub::poll);
	if (fTimer == nullptr || getWorkLoop()->addEventSource(fTimer) != kIOReturnSuccess) {
		return false;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &fStartNs);
	fTimer->setTimeoutMS(kPollMS);
	registerService();
	IOLog("XnuHID: keyboard %s, pointer %s, input ring at 0x%llx (%u reports)\n", fDevices[0] ? "up" : "missing",
	    fDevices[1] ? "up" : "missing", pa, fSlots);
	return true;
}

void
XnuHIDHub::poll(OSObject *owner, IOTimerEventSource *sender)
{
	XnuHIDHub *self = (XnuHIDHub *)owner;
	volatile uint8_t *r = self->fRing;
	volatile uint32_t *w = self->fWords;
	uint32_t head = __atomic_load_n(&w[kRingHead / 4], __ATOMIC_ACQUIRE);
	uint32_t tail = w[kRingTail / 4];
	XnuTouchpad *pad = self->fTouchpad;
	bool native = pad && pad->driverUp();

	bool hadEvents = (tail != head);
	while (tail != head) {
		uint8_t e[kSlot];
		for (uint32_t i = 0; i < kSlot; i++) {
			e[i] = r[kRingSlots + (tail % self->fSlots) * kSlot + i];
		}
		tail++;
		__atomic_store_n(&w[kRingTail / 4], tail, __ATOMIC_RELEASE);
		if (e[0] == 2) {
			if (native && e[1] == sizeof(TouchSlot)) {
				TouchSlot t;
				memcpy(&t, &e[2], sizeof(t));
				pad->slot(t);
			}
			continue;
		}
		if (e[0] == 3) {
			if (native) {
				continue;       // the touchpad as a pointer: Apple's driver has its fingers
			}
			e[0] = 1;
		} else if (e[0] == 4) {
			e[0] = 2;               // the brightness keys
		}
		if (e[0] < 3 && self->fDevices[e[0]] && e[1] > 0 && e[1] <= kSlot - 2) {
			self->fDevices[e[0]]->deliver(&e[2], e[1]);
			if (self->fReports++ == 0) {
				IOLog("XnuHID: the first report from Linux (%s)\n", e[0] == 1 ? "pointer" : "keys");
			}
		}
	}
	if (native) {
		pad->repeat();
	}
	uint64_t now;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	if (hadEvents) {
		self->fLastEventNs = now;
	}
	/* each second until Apple's driver is there; not between a finger's touch and its lift, which would lose one of them */
	if (pad && !native && tail == w[kRingHead / 4] && now - self->fLooked > 1000000000ULL) {
		self->fLooked = now;
		pad->look();
	}
	/* what is on the two devices at 2 s, and again at 30 s and 120 s, after kernelmanagerd has sent the DriverKit personalities */
	const uint64_t elapsed = now - self->fStartNs;
	static const uint64_t kLogAtNs[3] = { 2000000000ULL, 30000000000ULL, 120000000000ULL };
	for (uint32_t i = 0; i < 3; i++) {
		const uint32_t bit = 1u << i;
		if (!(self->fLoggedDriversMask & bit) && elapsed >= kLogAtNs[i]) {
			self->fLoggedDriversMask |= bit;
			self->logDrivers();
		}
	}
	const bool active = (pad && pad->touched()) || (self->fLastEventNs && now - self->fLastEventNs < 50000000ULL);
	sender->setTimeoutMS(active ? kActivePollMS : kPollMS);
}

/* two seconds in: what IOHIDFamily has put on the two devices (an IOHIDInterface, and the event driver on that) */
void
XnuHIDHub::logDrivers()
{
	for (XnuHIDDevice *dev : fDevices) {
		char line[256];
		size_t n = 0;

		if (dev == nullptr) {
			continue;
		}
		line[0] = 0;
		if (OSIterator *it = dev->getChildIterator(gIOServicePlane)) {
			while (IORegistryEntry *child = OSDynamicCast(IORegistryEntry, it->getNextObject())) {
				n += snprintf(line + n, n < sizeof(line) ? sizeof(line) - n : 0, " %s", child->getMetaClass()->getClassName());
				if (OSIterator *it2 = child->getChildIterator(gIOServicePlane)) {
					while (IORegistryEntry *gc = OSDynamicCast(IORegistryEntry, it2->getNextObject())) {
						n += snprintf(line + n, n < sizeof(line) ? sizeof(line) - n : 0, " > %s",
						    gc->getMetaClass()->getClassName());
					}
					it2->release();
				}
			}
			it->release();
		}
		IOLog("XnuHID: %s (0x%llx):%s\n", dev == fDevices[0] ? "keyboard" : dev == fDevices[1] ? "pointer" : "keys", dev->getRegistryEntryID(),
		    line[0] ? line : " no driver");
	}
}

void
XnuHIDHub::stop(IOService *provider)
{
	if (fTimer) {
		fTimer->cancelTimeout();
		getWorkLoop()->removeEventSource(fTimer);
		OSSafeReleaseNULL(fTimer);
	}
	for (auto &dev : fDevices) {
		if (dev) {
			dev->terminate();
			OSSafeReleaseNULL(dev);
		}
	}
	if (fTouchpad) {
		fTouchpad->terminate();
		OSSafeReleaseNULL(fTouchpad);
	}
	OSSafeReleaseNULL(fRingMap);
	OSSafeReleaseNULL(fRingDesc);
	IOService::stop(provider);
}
