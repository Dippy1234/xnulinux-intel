// SPDX-License-Identifier: APSL-2.0
/*
 * XnuBluetooth: exposes Linux's Bluetooth HCI (over /dev/xnu-chan1, x86/tools/xnu-bt.c)
 * as an IOSerialDriverSync + IOSerialStreamSync nub named "BLTH" so IOSerialBSDClient
 * creates /dev/cu.BLTH for macOS bluetoothd (with MacBookPro16,2 board-id UART transport).
 */
#undef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 0
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <mach/kmod.h>

#include "IOSerialSync.h"

extern "C" long xnulinux_chan_control(int op, unsigned int channel);
extern "C" long xnulinux_chan_read(unsigned int channel, void *buffer, unsigned long size);
extern "C" long xnulinux_chan_write(unsigned int channel, const void *bytes, unsigned long length);

static constexpr unsigned int kBtChan = 1;
static constexpr uint32_t kRxRingSize = 16384;
static constexpr UInt32 kDefaultState =
    PD_S_TX_ENABLE | PD_S_RX_ENABLE | PD_S_TXQ_LOWAT | PD_S_TXQ_EMPTY | PD_S_RXQ_EMPTY |
    PD_RS232_S_CAR | PD_RS232_S_CTS | PD_RS232_S_DTR | PD_RS232_S_RTS;

class XnuBluetooth : public IOSerialDriverSync {
	OSDeclareDefaultStructors(XnuBluetooth);

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;

	IOReturn acquirePort(bool sleep, void *refCon) override;
	IOReturn releasePort(void *refCon) override;
	IOReturn setState(UInt32 state, UInt32 mask, void *refCon) override;
	UInt32 getState(void *refCon) override;
	IOReturn watchState(UInt32 *state, UInt32 mask, void *refCon) override;
	UInt32 nextEvent(void *refCon) override;
	IOReturn executeEvent(UInt32 event, UInt32 data, void *refCon) override;
	IOReturn requestEvent(UInt32 event, UInt32 *data, void *refCon) override;
	IOReturn enqueueEvent(UInt32 event, UInt32 data, bool sleep, void *refCon) override;
	IOReturn dequeueEvent(UInt32 *event, UInt32 *data, bool sleep, void *refCon) override;
	IOReturn enqueueData(UInt8 *buffer, UInt32 size, UInt32 *count, bool sleep, void *refCon) override;
	IOReturn dequeueData(UInt8 *buffer, UInt32 size, UInt32 *count, UInt32 min, void *refCon) override;

private:
	static void rxThreadEntry(void *arg, wait_result_t);
	void rxLoop();
	void updateRxStateLocked();

	IOSerialStreamSync *fNub = nullptr;
	IOLock *fLock = nullptr;
	UInt32 fState = kDefaultState;
	bool fOpen = false;
	bool fActive = false;
	bool fStopping = false;
	bool fRxRunning = false;

	UInt8 *fRing = nullptr;
	UInt32 fHead = 0;
	UInt32 fTail = 0;
	UInt32 fUsed = 0;

	/* Last serial settings requested by IOSerialBSDClient (stored per-event category) */
	UInt32 fEventKeys[16] = {};
	UInt32 fEventVals[16] = {};
	UInt32 fEventCount = 0;
};

OSDefineMetaClassAndStructors(XnuBluetooth, IOSerialDriverSync);

void XnuBluetooth::updateRxStateLocked()
{
	if (fUsed > 0) {
		fState |= PD_S_RX_EVENT;
		fState &= ~PD_S_RXQ_EMPTY;
	} else {
		fState &= ~PD_S_RX_EVENT;
		fState |= PD_S_RXQ_EMPTY;
	}
}

void XnuBluetooth::rxThreadEntry(void *arg, wait_result_t)
{
	static_cast<XnuBluetooth *>(arg)->rxLoop();
	thread_terminate(current_thread());
}

void XnuBluetooth::rxLoop()
{
	UInt8 tmp[512];

	while (!fStopping) {
		long n = xnulinux_chan_read(kBtChan, tmp, sizeof(tmp));
		if (n > 0) {
			IOLockLock(fLock);
			if (fOpen) {
				UInt32 room = kRxRingSize - fUsed;
				UInt32 take = (UInt32)n < room ? (UInt32)n : room;
				for (UInt32 i = 0; i < take; i++) {
					fRing[fHead] = tmp[i];
					fHead = (fHead + 1) % kRxRingSize;
				}
				fUsed += take;
				updateRxStateLocked();
				IOLockWakeup(fLock, &fState, false);
				IOLockWakeup(fLock, &fUsed, false);
			}
			IOLockUnlock(fLock);
			continue;
		}
		IOSleep(2);
	}
	fRxRunning = false;
}

bool XnuBluetooth::start(IOService *provider)
{
	if (!IOSerialDriverSync::start(provider))
		return false;
	if (xnulinux_chan_control(0, kBtChan)) {
		IOLog("XnuBluetooth: channel %u unavailable\n", kBtChan);
		return false;
	}
	fLock = IOLockAlloc();
	fRing = (UInt8 *)IOMalloc(kRxRingSize);
	if (!fLock || !fRing)
		return false;

	fNub = new IOSerialStreamSync;
	if (!fNub || !fNub->init(nullptr, nullptr)) {
		OSSafeReleaseNULL(fNub);
		return false;
	}
	fNub->setProperty("IOTTYBaseName", "BLTH");
	fNub->setProperty("IOTTYSuffix", "");
	fNub->setProperty("IOTTYDevice", "BLTH");
	fNub->setProperty("IOSerialBSDClientType", "IOSerialStream");
	fNub->setProperty("HiddenPort", false);

	if (!fNub->attach(this)) {
		OSSafeReleaseNULL(fNub);
		return false;
	}

	fRxRunning = true;
	thread_t t;
	if (kernel_thread_start(rxThreadEntry, this, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	} else {
		fRxRunning = false;
	}

	fNub->registerService();
	registerService();
	IOLog("XnuBluetooth: published serial port BLTH on channel %u\n", kBtChan);
	return true;
}

void XnuBluetooth::stop(IOService *provider)
{
	fStopping = true;
	if (fLock) {
		IOLockLock(fLock);
		fOpen = false;
		fActive = false;
		fState &= ~(PD_S_ACTIVE | PD_S_ACQUIRED);
		IOLockWakeup(fLock, &fState, false);
		IOLockWakeup(fLock, &fUsed, false);
		IOLockUnlock(fLock);
	}
	for (int i = 0; i < 50 && fRxRunning; i++)
		IOSleep(5);
	xnulinux_chan_control(1, kBtChan);
	if (fNub) {
		fNub->detach(this);
		OSSafeReleaseNULL(fNub);
	}
	IOSerialDriverSync::stop(provider);
}

void XnuBluetooth::free()
{
	if (fRing) {
		IOFree(fRing, kRxRingSize);
		fRing = nullptr;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOSerialDriverSync::free();
}

IOReturn XnuBluetooth::acquirePort(bool sleep, void *)
{
	IOLockLock(fLock);
	if (fOpen) {
		if (!sleep) {
			IOLockUnlock(fLock);
			return kIOReturnBusy;
		}
		while (fOpen && !fStopping) {
			if (IOLockSleep(fLock, &fOpen, THREAD_INTERRUPTIBLE) != THREAD_AWAKENED) {
				IOLockUnlock(fLock);
				return kIOReturnAborted;
			}
		}
	}
	if (fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnAborted;
	}
	fOpen = true;
	fActive = true;
	fHead = fTail = fUsed = 0;
	fState = PD_S_ACQUIRED | PD_S_ACTIVE | kDefaultState;
	/* Drain any stale bytes already queued on channel 1 before port opened */
	UInt8 drain[256];
	while (xnulinux_chan_read(kBtChan, drain, sizeof(drain)) > 0)
		;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn XnuBluetooth::releasePort(void *)
{
	IOLockLock(fLock);
	fOpen = false;
	fActive = false;
	fHead = fTail = fUsed = 0;
	fState = kDefaultState;
	IOLockWakeup(fLock, &fOpen, false);
	IOLockWakeup(fLock, &fState, false);
	IOLockWakeup(fLock, &fUsed, false);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn XnuBluetooth::setState(UInt32 state, UInt32 mask, void *)
{
	IOLockLock(fLock);
	/* Keep TX always ready when active and CAR always high while port is open */
	UInt32 writable = mask & ~(PD_S_ACTIVE | PD_S_ACQUIRED);
	fState = (fState & ~writable) | (state & writable);
	if (fOpen)
		fState = (fState & ~PD_S_TX_BUSY) | PD_S_TXQ_LOWAT | PD_S_TXQ_EMPTY | PD_RS232_S_CAR;
	updateRxStateLocked();
	IOLockWakeup(fLock, &fState, false);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

UInt32 XnuBluetooth::getState(void *)
{
	IOLockLock(fLock);
	UInt32 s = fState;
	IOLockUnlock(fLock);
	return s;
}

IOReturn XnuBluetooth::watchState(UInt32 *state, UInt32 mask, void *)
{
	if (!state)
		return kIOReturnBadArgument;

	IOReturn ret = kIOReturnSuccess;
	UInt32 desired = *state;

	IOLockLock(fLock);
	for (;;) {
		if (!fOpen || !fActive || fStopping) {
			ret = kIOReturnNotOpen;
			break;
		}
		if (((~(fState ^ desired)) & mask) != 0)
			break;
		wait_result_t wr = IOLockSleep(fLock, &fState, THREAD_INTERRUPTIBLE);
		if (wr != THREAD_AWAKENED) {
			ret = kIOReturnAborted;
			break;
		}
	}
	*state = fState;
	IOLockUnlock(fLock);
	return ret;
}

UInt32 XnuBluetooth::nextEvent(void *)
{
	return 0;
}

IOReturn XnuBluetooth::executeEvent(UInt32 event, UInt32 data, void *)
{
	IOLockLock(fLock);
	if (event == 5) {
		/* PD_E_ACTIVE: killThreads() passes executeEvent(5, 0) to abort blocked workers */
		fActive = (data != 0);
		if (fActive)
			fState |= PD_S_ACTIVE;
		else
			fState &= ~PD_S_ACTIVE;
		IOLockWakeup(fLock, &fState, false);
		IOLockWakeup(fLock, &fUsed, false);
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	UInt32 key = event & ~3U;
	bool found = false;
	for (UInt32 i = 0; i < fEventCount; i++) {
		if (fEventKeys[i] == key) {
			fEventVals[i] = data;
			found = true;
			break;
		}
	}
	if (!found && fEventCount < 16) {
		fEventKeys[fEventCount] = key;
		fEventVals[fEventCount] = data;
		fEventCount++;
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn XnuBluetooth::requestEvent(UInt32 event, UInt32 *data, void *)
{
	if (!data)
		return kIOReturnBadArgument;
	IOLockLock(fLock);
	if (!fOpen || !fActive || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotOpen;
	}
	if (event == 0x23) {
		/* PD_E_TXQ_AVAILABLE: txload() skips enqueueData() if 0 is returned */
		*data = 4096;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	UInt32 key = event & ~3U;
	UInt32 val = 0;
	for (UInt32 i = 0; i < fEventCount; i++) {
		if (fEventKeys[i] == key) {
			val = fEventVals[i];
			break;
		}
	}
	*data = val;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn XnuBluetooth::enqueueEvent(UInt32, UInt32, bool, void *)
{
	return kIOReturnSuccess;
}

IOReturn XnuBluetooth::dequeueEvent(UInt32 *event, UInt32 *data, bool, void *)
{
	if (event) *event = 0;
	if (data) *data = 0;
	return kIOReturnSuccess;
}

IOReturn XnuBluetooth::enqueueData(UInt8 *buffer, UInt32 size, UInt32 *count, bool sleep, void *)
{
	if (count) *count = 0;
	if (!buffer && size)
		return kIOReturnBadArgument;
	if (!fOpen || fStopping)
		return kIOReturnNotOpen;
	if (!size)
		return kIOReturnSuccess;

	UInt32 done = 0;
	bool peer = (xnulinux_chan_control(4, kBtChan) & 1) != 0;

	if (!peer) {
		/* No Linux xnu-bt peer connected: accept TX so bluetoothd does not spin */
		done = size;
	} else {
		int tries = sleep ? 100 : 1;
		while (done < size && fOpen && !fStopping) {
			long w = xnulinux_chan_write(kBtChan, buffer + done, size - done);
			if (w > 0) {
				done += (UInt32)w;
				continue;
			}
			if (--tries <= 0)
				break;
			IOSleep(1);
		}
	}

	if (count) *count = done;
	IOLockLock(fLock);
	if (fOpen) {
		fState = (fState & ~PD_S_TX_BUSY) | PD_S_TXQ_LOWAT | PD_S_TXQ_EMPTY;
		IOLockWakeup(fLock, &fState, false);
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn XnuBluetooth::dequeueData(UInt8 *buffer, UInt32 size, UInt32 *count, UInt32 min, void *)
{
	if (count) *count = 0;
	if (!buffer && size)
		return kIOReturnBadArgument;
	if (min > size)
		min = size;

	IOReturn ret = kIOReturnSuccess;
	IOLockLock(fLock);
	while (fOpen && fActive && !fStopping && fUsed < min) {
		wait_result_t wr = IOLockSleep(fLock, &fUsed, THREAD_INTERRUPTIBLE);
		if (wr != THREAD_AWAKENED) {
			ret = kIOReturnAborted;
			break;
		}
	}
	if (!fOpen || !fActive || fStopping) {
		ret = fUsed ? kIOReturnSuccess : kIOReturnNotOpen;
	}
	UInt32 take = fUsed < size ? fUsed : size;
	for (UInt32 i = 0; i < take; i++) {
		buffer[i] = fRing[fTail];
		fTail = (fTail + 1) % kRxRingSize;
	}
	fUsed -= take;
	updateRxStateLocked();
	IOLockWakeup(fLock, &fState, false);
	IOLockUnlock(fLock);

	if (count) *count = take;
	return ret;
}
