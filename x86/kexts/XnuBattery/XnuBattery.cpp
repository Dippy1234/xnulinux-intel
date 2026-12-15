// SPDX-License-Identifier: APSL-2.0
/*
 * XnuBattery: exposes the Linux host's AC adapter and battery (/sys/class/power_supply)
 * as an IOPMPowerSource over byte channel 0 (/dev/xnu-chan0, x86/tools/xnu-battery.c).
 */
#undef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 0
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>

#include "battery_proto.h"

extern "C" long xnulinux_chan_control(int op, unsigned int channel);
extern "C" long xnulinux_chan_read(unsigned int channel, void *buffer, unsigned long size);

class XnuBattery : public IOPMPowerSource {
	OSDeclareDefaultStructors(XnuBattery);

public:
	bool init(OSDictionary *dict) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;

private:
	static constexpr uint32_t kPollMs = 1000;

	void pollTimer(IOTimerEventSource *sender);
	bool pollChannel();
	void applyState(const xbat_state &st);
	void setNumPS(const char *key, uint32_t val, unsigned int bits);
	void setBoolPS(const char *key, bool val);

	IOWorkLoop *fWorkLoop = nullptr;
	IOTimerEventSource *fTimer = nullptr;
	uint8_t fBuf[sizeof(xbat_state) * 2] = {};
	size_t fFill = 0;
	bool fHavePacket = false;
	bool fLoggedUp = false;
};

OSDefineMetaClassAndStructors(XnuBattery, IOPMPowerSource);

bool XnuBattery::init(OSDictionary *dict)
{
	if (!IOPMPowerSource::init())
		return false;
	if (dict)
		setPropertyTable(dict);
	return true;
}

void XnuBattery::setNumPS(const char *keyName, uint32_t val, unsigned int bits)
{
	const OSSymbol *sym = OSSymbol::withCString(keyName);
	OSNumber *num = OSNumber::withNumber(val, bits);
	if (sym && num)
		setPSProperty(sym, num);
	OSSafeReleaseNULL(num);
	OSSafeReleaseNULL(sym);
}

void XnuBattery::setBoolPS(const char *keyName, bool val)
{
	const OSSymbol *sym = OSSymbol::withCString(keyName);
	if (sym)
		setPSProperty(sym, val ? kOSBooleanTrue : kOSBooleanFalse);
	OSSafeReleaseNULL(sym);
}

void XnuBattery::applyState(const xbat_state &st)
{
	bool ac = (st.flags & XBAT_AC_ONLINE) != 0;
	bool present = (st.flags & XBAT_BATT_PRESENT) != 0;
	bool charging = (st.flags & XBAT_CHARGING) != 0;
	bool full = (st.flags & XBAT_FULLY_CHARGED) != 0;

	setExternalConnected(ac);
	setExternalChargeCapable(ac);
	setBatteryInstalled(present);
	setIsCharging(charging);
	setAtWarnLevel(present && !ac && st.pct <= 10);
	setAtCriticalLevel(present && !ac && st.pct <= 5);

	uint32_t cur = st.max_mah ? st.current_mah : st.pct;
	uint32_t max = st.max_mah ? st.max_mah : 100;
	setCurrentCapacity(cur);
	setMaxCapacity(max);
	setVoltage(st.voltage_mv);
	setAmperage(st.amperage_ma);
	setTimeRemaining(st.time_min >= 0 ? st.time_min : 0);
	setCycleCount(st.cycle_count);
	setLocation(kIOPMPSLocationLeft);

	setBoolPS("FullyCharged", full);
	setNumPS("DesignCapacity", st.design_mah ? st.design_mah : max, 32);
	setNumPS("NominalChargeCapacity", max, 32);
	setNumPS("AppleRawCurrentCapacity", cur, 32);
	setNumPS("AppleRawMaxCapacity", max, 32);

	if (st.mfg[0]) {
		char tmp[17];
		memcpy(tmp, st.mfg, 16);
		tmp[16] = '\0';
		if (const OSSymbol *s = OSSymbol::withCString(tmp)) {
			setManufacturer(const_cast<OSSymbol *>(s));
			s->release();
		}
	}
	if (st.model[0]) {
		char tmp[17];
		memcpy(tmp, st.model, 16);
		tmp[16] = '\0';
		if (const OSSymbol *s = OSSymbol::withCString(tmp)) {
			setModel(const_cast<OSSymbol *>(s));
			if (const OSSymbol *dn = OSSymbol::withCString("DeviceName")) {
				setPSProperty(dn, const_cast<OSSymbol *>(s));
				dn->release();
			}
			s->release();
		}
	}
	if (st.serial[0]) {
		char tmp[25];
		memcpy(tmp, st.serial, 24);
		tmp[24] = '\0';
		if (const OSSymbol *s = OSSymbol::withCString(tmp)) {
			setSerial(const_cast<OSSymbol *>(s));
			s->release();
		}
	}

	if (OSDictionary *legacy = OSDictionary::withCapacity(6)) {
		uint32_t legacyFlags = (ac ? 1u : 0u) | (charging ? 2u : 0u) | (present ? 4u : 0u);
		auto putNum = [legacy](const char *k, uint64_t v) {
			if (OSNumber *n = OSNumber::withNumber(v, 32)) {
				legacy->setObject(k, n);
				n->release();
			}
		};
		putNum("Amperage", (uint32_t)st.amperage_ma);
		putNum("Capacity", max);
		putNum("Current", cur);
		putNum("Cycle Count", st.cycle_count);
		putNum("Flags", legacyFlags);
		putNum("Voltage", st.voltage_mv);
		setLegacyIOBatteryInfo(legacy);
		legacy->release();
	}

	updateStatus();
	if (!fLoggedUp) {
		fLoggedUp = true;
		IOLog("XnuBattery: %s, %u%% (%u/%u mAh), %s\n",
		      ac ? "AC" : "Battery", st.pct, cur, max,
		      charging ? "charging" : full ? "charged" : "discharging");
	}
}

bool XnuBattery::pollChannel()
{
	xbat_state latest;
	bool got = false;
	long n;

	while ((n = xnulinux_chan_read(XBAT_CHAN, fBuf + fFill, sizeof(fBuf) - fFill)) > 0) {
		fFill += (size_t)n;
		size_t off = 0;
		while (fFill - off >= sizeof(xbat_state)) {
			xbat_state cand;
			memcpy(&cand, fBuf + off, sizeof(cand));
			if (cand.magic == XBAT_MAGIC) {
				latest = cand;
				got = true;
				off += sizeof(xbat_state);
			} else {
				/* resynchronize on XBAT_MAGIC */
				off++;
			}
		}
		if (off > 0) {
			if (fFill > off)
				memmove(fBuf, fBuf + off, fFill - off);
			fFill -= off;
		}
	}
	if (got) {
		fHavePacket = true;
		applyState(latest);
	}
	return got;
}

void XnuBattery::pollTimer(IOTimerEventSource *)
{
	pollChannel();
	if (fTimer)
		fTimer->setTimeoutMS(kPollMs);
}

bool XnuBattery::start(IOService *provider)
{
	if (!IOPMPowerSource::start(provider))
		return false;
	if (xnulinux_chan_control(0, XBAT_CHAN)) {
		IOLog("XnuBattery: channel %u unavailable\n", XBAT_CHAN);
		return false;
	}

	if (!pollChannel()) {
		/* Conservative initial state until xnu-battery sends real host metrics */
		xbat_state def = {};
		def.magic = XBAT_MAGIC;
		def.flags = XBAT_AC_ONLINE;
		def.pct = 100;
		def.current_mah = 100;
		def.max_mah = 100;
		def.design_mah = 100;
		def.voltage_mv = 15000;
		def.time_min = -1;
		memcpy(def.mfg, "xnulinux", 9);
		applyState(def);
	}

	if (IOPMrootDomain *root = getPMRootDomain()) {
		attachToParent(root, gIOPowerPlane);
		root->publishFeature("DisplayDims");
	}

	fWorkLoop = IOWorkLoop::workLoop();
	if (fWorkLoop) {
		fTimer = IOTimerEventSource::timerEventSource(
		    this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &XnuBattery::pollTimer));
		if (fTimer && fWorkLoop->addEventSource(fTimer) == kIOReturnSuccess)
			fTimer->setTimeoutMS(kPollMs);
	}

	registerService();
	IOLog("XnuBattery: started on channel %u\n", XBAT_CHAN);
	return true;
}

void XnuBattery::stop(IOService *provider)
{
	if (fTimer) {
		fTimer->cancelTimeout();
		if (fWorkLoop)
			fWorkLoop->removeEventSource(fTimer);
		OSSafeReleaseNULL(fTimer);
	}
	OSSafeReleaseNULL(fWorkLoop);
	xnulinux_chan_control(1, XBAT_CHAN);
	IOPMPowerSource::stop(provider);
}

void XnuBattery::free()
{
	IOPMPowerSource::free();
}
