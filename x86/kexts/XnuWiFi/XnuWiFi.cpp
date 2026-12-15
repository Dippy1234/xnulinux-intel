// SPDX-License-Identifier: GPL-2.0-only
/*
 * A Wi-Fi card for the hosted macOS whose radio is Linux's: macOS sees an Apple card (IO80211Family of macOS 26, its WCL
 * layer) and its scans, joins and frames go through a byte channel (/dev/xnu-chan3, xnulinux_chan_*) to
 * x86/tools/xnu-wifi.c, which does them with Linux's own driver.
 *
 * How a driver talks to the WCL layer (which calls it makes, the events it waits for and their layouts, wcl.hpp) is
 * AirportItlwm's, of OpenIntelWireless and laobamac (github.com/laobamac/itlwm, GPL-2.0).
 */
#define AIRPORT 1
#define AIRPORT_WCL 1
#define IO80211FAMILY_V2 1
#define __PRIVATE_SPI__ 1
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#undef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 0
#include <Availability.h>
#include <libkern/libkern.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
typedef u_int32_t ifnet_ctl_cmd_t;
#define __MAC_15_2 150200
#undef __MAC_26_0
#define __MAC_26_0 260000
#define __IO80211_TARGET __MAC_26_0
#define ifnet_init_eparams airport_ifnet_init_eparams
#include <Airport/apple_private_spi.h>
#undef ifnet_init_eparams
#include <Airport/Apple80211.h>
#include <Airport/macOS26/FaultReporter.h>
#include <IOKit/network/IOOutputQueue.h>
#include <kern/thread.h>
#include "wcl.hpp"
#include "link.h"

extern "C" long xnulinux_chan_control(int op, unsigned int channel);
extern "C" long xnulinux_chan_read(unsigned int channel, void *buffer, unsigned long size);
extern "C" long xnulinux_chan_write(unsigned int channel, const void *bytes, unsigned long length);

#define SAY(fmt, ...) IOLog("XnuWiFi: " fmt "\n", ##__VA_ARGS__)

// Keys do not stay behind in memory: the compiler may not leave this out
static void wipe(void *p, size_t n)
{
    bzero(p, n);
    asm volatile("" : : "r"(p) : "memory");
}

class XnuWiFiInterface;
class XnuWiFiBSD;

// What the card hangs from. It has the card's work queue: IONetworkController::start gives a queue of the card alone to the
// scheduler by its thread, and an IO80211WorkQueue has none to give.
class XnuWiFiNub : public IOService {
    OSDeclareDefaultStructors(XnuWiFiNub)
public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider) || !(queue = IO80211WorkQueue::workQueue()))
            return false;
        registerService();
        return true;
    }
    IOWorkLoop *getWorkLoop() const override { return queue; }
    IO80211WorkQueue *queue = nullptr;
};

class XnuWiFi : public IO80211Controller {
    OSDeclareDefaultStructors(XnuWiFi)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    bool createWorkQueue() override { return fQueue != nullptr; }
    IOWorkLoop *getWorkLoop() const override { return fQueue; }
    IO80211WorkQueue *getWorkQueue() const override { return fQueue; }
    CCLogStream *getLogger() const override { return fLogger; }
    CommonFaultReporter *getFaultReporterFromDriver() override { return fReporter; }
    bool getLogPipes(CCPipe **log, CCPipe **events, CCPipe **snapshots) override;
    IONetworkInterface *createInterface() override;
    bool configureInterface(IONetworkInterface *interface) override;
    IOReturn getHardwareAddress(IOEthernetAddress *a) override { *a = fAddress; return kIOReturnSuccess; }
    IOReturn setHardwareAddress(const void *address, UInt32 length) override;
    IOReturn getPacketFilters(const OSSymbol *group, UInt32 *filters) const override;
    IOReturn setPromiscuousMode(IOEnetPromiscuousMode) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(IOEnetMulticastMode) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    const OSString *newVendorString() const override { return OSString::withCString("Apple"); }
    const OSString *newModelString() const override { return OSString::withCString("Linux Wi-Fi"); }
    IOReturn selectMedium(const IONetworkMedium *m) override { setSelectedMedium(m); return kIOReturnSuccess; }
    UInt32 outputPacket(mbuf_t packet, void *) override;
    IOReturn outputStart(IONetworkInterface *, IOOptionBits) override;
    IOReturn networkInterfaceNotification(IONetworkInterface *, uint32_t, void *) override { return kIOReturnSuccess; }
    bool requiresExplicitMBufRelease() override { return false; }
    bool flowIdSupported() override { return false; }
    SInt32 monitorModeSetEnabled(bool, UInt) override { return 0; }
    IOReturn requestQueueSizeAndTimeout(unsigned short *, unsigned short *) override { return kIOReturnSuccess; }
    SInt32 enableFeature(IO80211FeatureCode code, void *) override { return code == kIO80211Feature80211n ? 0 : 102; }
    bool isCommandProhibited(int) override { return false; }
    SInt32 handleCardSpecific(IO80211SkywalkInterface *, unsigned long, void *, bool) override { return 0; }
    IOReturn getDRIVER_VERSION(IO80211SkywalkInterface *, apple80211_version_data *) override;
    IOReturn getHARDWARE_VERSION(IO80211SkywalkInterface *i, apple80211_version_data *d) override { return getDRIVER_VERSION(i, d); }
    IOReturn getCARD_CAPABILITIES(IO80211SkywalkInterface *, apple80211_capability_data *) override;
    IOReturn getPOWER(IO80211SkywalkInterface *, apple80211_power_data *) override;
    IOReturn setPOWER(IO80211SkywalkInterface *, apple80211_power_data *) override;
    IOReturn getCOUNTRY_CODE(IO80211SkywalkInterface *, apple80211_country_code_data *) override;
    IOReturn setCOUNTRY_CODE(IO80211SkywalkInterface *, apple80211_country_code_data *) override { return kIOReturnSuccess; }
    IOReturn setGET_DEBUG_INFO(IO80211SkywalkInterface *, apple80211_debug_command *) override { return kIOReturnSuccess; }

    IOReturn gated(int what, void *arg = nullptr);
    void post(uint32_t message, const void *data, size_t size);
    bool tell(uint16_t type, const void *body, size_t size);
    IOEthernetAddress fAddress = {{0x02, 0x58, 0x4e, 0x55, 0x00, 0x02}};
    char fCountry[3] = {'U', 'S', 0};
    uint32_t fPower = 0;
    xw_channel fChannels[64];
    unsigned fChannelCount = 0;
    IOCommandGate *fGate = nullptr;
    XnuWiFiBSD *fBSD = nullptr;
    enum { kPowerChanged, kScan, kScanAbort, kFromLinux, kLinuxCame, kLinuxWent, kJoin, kJoinAbort, kLeave,
           kGetBeacon, kGetBSS, kGetExtendedBSS, kGetChannel, kGetRate, kGetRSSI };

private:
    bool pipes();
    static IOReturn gateAction(OSObject *, void *, void *, void *, void *);
    IOReturn doGated(int what, void *arg);
    void announce(IOTimerEventSource *);
    void scanTimeout(IOTimerEventSource *);
    void finishScan(IOReturn status);
    void beacon(const xw_beacon *b, size_t size);
    static void listen(void *self, wait_result_t);
    bool send(const void *message, size_t size);
    IOReturn join(void *request);
    void joinDone(uint16_t status, uint16_t reason, IOReturn result);
    void joinTimeout(IOTimerEventSource *);
    void unlink(bool tellLinux);
    void linked(const xw_beacon *b);
    void receive(const uint8_t *frame, size_t size);
    IOReturn answer(int what, void *d);

    IO80211WorkQueue *fQueue = nullptr;
    XnuWiFiInterface *fInterface = nullptr;
    IOTimerEventSource *fAnnounce = nullptr, *fScanTimer = nullptr;
    CCPipe *fLog = nullptr, *fEvents = nullptr, *fSnapshots = nullptr;
    CCLogStream *fLogger = nullptr;
    CCStream *fFaults = nullptr;
    CCFaultReporter *fCoreReporter = nullptr;
    IO80211FaultReporter *fReporter = nullptr;
    IOTimerEventSource *fJoinTimer = nullptr;
    IONetworkStats *fStats = nullptr;
    IOLock *fSendLock = nullptr;
    uint8_t fOut[sizeof(xw_head) + 1516];       // under fSendLock
    // The join: asked for; Linux has connected, its beacon is awaited; macOS has the link
    enum { kNone, kAsked, kConnected, kUp } fJoin = kNone;
    uint32_t fJoinNumber = 0;
    uint8_t fPeer[6] = {};
    uint64_t fConnectedAt = 0;
    struct { AirportWCL::BeaconMetadata m; uint8_t ies[XW_IES]; } fBSS;
    xw_signal fSignal = {};
    bool fScanning = false, fLinux = false;
    unsigned fFound = 0;
    static constexpr size_t kIn = 16 * XW_MAX;
    uint8_t *fIn = nullptr;                     // kIn bytes, the listening thread's
};

// The card as macOS 26 sees it
class XnuWiFiInterface : public IO80211InfraProtocol {
    OSDeclareDefaultStructors(XnuWiFiInterface)
public:
    bool init(IOService *provider);
    IOReturn setMacAddress(mloAddrArray &a) override { return fCard->setHardwareAddress(&a, 6); }
    IOReturn getSUPPORTED_CHANNELS(apple80211_sup_channel_data *) override;
    IOReturn getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *d) override { return getSUPPORTED_CHANNELS(d); }
    IOReturn getCHANNELS_INFO(apple80211_channels_info *) override;
    IOReturn getWCL_CHANNELS_INFO(apple80211ChannelInfo *) override;
    IOReturn getHW_ADDR(apple80211_hw_mac_address *) override;
    IOReturn getOP_MODE(apple80211_opmode_data *d) override { d->version = 1; d->op_mode = APPLE80211_M_STA; return 0; }
    IOReturn getPOWERSAVE(apple80211_powersave_data *d) override { d->version = 1; d->powersave_level = 0; return 0; }
    IOReturn getNSS(apple80211_nss_data *d) override { bzero(d, sizeof(*d)); d->version = 1; d->nss = 2; return 0; }
    IOReturn getWCL_LOW_LATENCY_INFO(apple80211_low_latency_info *d) override { bzero(d, 4); return 0; }
    IOReturn getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters *) override;
    IOReturn setWCL_UPDATE_FAST_LANE(apple80211_fastlane *) override { return 0; }     // an error here ends the link
    IOReturn setWCL_SET_SCAN_HOME_AWAY_TIME(scanHomeAndAwayTime *) override { return 0; }
    IOReturn setCLEAR_PMKSA_CACHE(void *) override { return 0; }
    IOReturn setWCL_SCAN_REQ(apple80211ScanRequest *r) override { return fCard->gated(XnuWiFi::kScan, r); }
    IOReturn setWCL_SCAN_ABORT(void *) override { return fCard->gated(XnuWiFi::kScanAbort); }
    IOReturn setWCL_ASSOCIATE(apple80211AssocCandidates *c) override { return fCard->gated(XnuWiFi::kJoin, c); }
    IOReturn setWCL_JOIN_ABORT(apple80211_wcl_abort_join *) override { return fCard->gated(XnuWiFi::kJoinAbort); }
    IOReturn setWCL_LEAVE_NETWORK(apple80211_leave_network *) override { return fCard->gated(XnuWiFi::kLeave); }
    IOReturn setWCL_LINK_UP_DONE(void *) override { return 0; }
    IOReturn getBEACON_INFO(apple80211_beacon_info_t *d) override { return fCard->gated(XnuWiFi::kGetBeacon, d); }
    IOReturn getWCL_BSS_INFO(apple80211_beacon_msg *d) override { return fCard->gated(XnuWiFi::kGetBSS, d); }
    IOReturn getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info *d) override { return fCard->gated(XnuWiFi::kGetExtendedBSS, d); }
    IOReturn getCHANNEL(apple80211_channel_data *d) override { return fCard->gated(XnuWiFi::kGetChannel, d); }
    IOReturn getRATE(apple80211_rate_data *d) override { return fCard->gated(XnuWiFi::kGetRate, d); }
    IOReturn getRSSI(apple80211_rssi_data *d) override { return fCard->gated(XnuWiFi::kGetRSSI, d); }
#include "unsupported.h"
private:
    XnuWiFi *fCard = nullptr;
};

// Its BSD interface (en1)
class XnuWiFiBSD : public IOEthernetInterface {
    OSDeclareDefaultStructors(XnuWiFiBSD)
public:
    bool init(IONetworkController *card, IO80211SkywalkInterface *interface);
    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override;
    void detachFromDataLinkLayer(IOOptionBits options, void *parameter) override;
    // IOSkywalkFamily casts the provider to its own interface class and panics on another
    IOService *getProvider() const override { return fAttached ? fInterface : IOEthernetInterface::getProvider(); }
private:
    static IOReturn prepare(OSObject *, void *, void *, void *, void *);
    IO80211SkywalkInterface *fInterface = nullptr;
    bool fAttached = false;
};

OSDefineMetaClassAndStructors(XnuWiFiNub, IOService)
OSDefineMetaClassAndStructors(XnuWiFi, IO80211Controller)
OSDefineMetaClassAndStructors(XnuWiFiInterface, IO80211InfraProtocol)
OSDefineMetaClassAndStructors(XnuWiFiBSD, IOEthernetInterface)

// ---- the BSD interface

bool XnuWiFiBSD::init(IONetworkController *card, IO80211SkywalkInterface *interface)
{
    fInterface = interface;
    return IOEthernetInterface::init(card);
}

IOReturn XnuWiFiBSD::prepare(OSObject *, void *a, void *, void *, void *)
{
    XnuWiFiBSD *me = static_cast<XnuWiFiBSD *>(a);
    return me->fInterface->prepareBSDInterface(me->getIfnet(), 0);
}

IOReturn XnuWiFiBSD::attachToDataLinkLayer(IOOptionBits options, void *parameter)
{
    if (!setInterfaceSubType(3))        // Wi-Fi
        return kIOReturnNotReady;
    IOReturn r = IOEthernetInterface::attachToDataLinkLayer(options, parameter);
    if (r != kIOReturnSuccess)
        return r;
    char name[IFNAMSIZ];
    snprintf(name, sizeof(name), "%s%u", ifnet_name(getIfnet()), ifnet_unit(getIfnet()));
    fInterface->setProperty("IOInterfaceName", name);
    fInterface->setProperty(kIOInterfaceUnit, ifnet_unit(getIfnet()), 8);
    fInterface->setProperty(kIOInterfaceNamePrefix, ifnet_name(getIfnet()));
    XnuWiFi *card = OSDynamicCast(XnuWiFi, getController());
    setProperty(kIOMACAddress, card->fAddress.bytes, 6);
    r = card->fGate->runAction(prepare, this);
    SAY("%s attached: 0x%x", name, r);
    if (r != kIOReturnSuccess) {
        IOEthernetInterface::detachFromDataLinkLayer(options, parameter);
        return r;
    }
    fAttached = true;
    fInterface->registerService();
    return r;
}

void XnuWiFiBSD::detachFromDataLinkLayer(IOOptionBits options, void *parameter)
{
    IOEthernetInterface::detachFromDataLinkLayer(options, parameter);
    fAttached = false;
}

// ---- the card's answers

bool XnuWiFiInterface::init(IOService *provider)
{
    if (!IO80211InfraInterface::init() || !(fCard = OSDynamicCast(XnuWiFi, provider)))
        return false;
    IOEthernetAddress a = fCard->fAddress;
    return IO80211SkywalkInterface::init(provider, reinterpret_cast<ether_addr *>(&a));
}

IOReturn XnuWiFiInterface::getSUPPORTED_CHANNELS(apple80211_sup_channel_data *d)
{
    if (!d)
        return kIOReturnBadArgument;
    d->version = APPLE80211_VERSION;
    d->num_channels = 0;
    for (unsigned i = 0; i < fCard->fChannelCount && i < APPLE80211_MAX_CHANNELS; i++) {
        apple80211_channel &c = d->supported_channels[d->num_channels++];
        c.version = APPLE80211_VERSION;
        c.channel = fCard->fChannels[i].number;
        c.flags = (c.channel > 14 ? APPLE80211_C_FLAG_5GHZ : APPLE80211_C_FLAG_2GHZ) | APPLE80211_C_FLAG_ACTIVE | APPLE80211_C_FLAG_20MHZ;
    }
    return kIOReturnSuccess;
}

IOReturn XnuWiFiInterface::getCHANNELS_INFO(apple80211_channels_info *d)
{
    if (!d)
        return kIOReturnBadArgument;
    auto info = reinterpret_cast<AirportWCL::NativeChannelInfo *>(d);
    bzero(info, sizeof(*info));
    for (unsigned i = 0; i < fCard->fChannelCount; i++) {
        const xw_channel &c = fCard->fChannels[i];
        AirportWCL::appendChannel(*info, c.number, c.number > 14, c.flags & XW_DFS, c.flags & XW_PASSIVE, true, c.number > 14);
    }
    memcpy(info->country, fCard->fCountry, 3);
    return kIOReturnSuccess;
}

IOReturn XnuWiFiInterface::getWCL_CHANNELS_INFO(apple80211ChannelInfo *d)
{
    if (!d)
        return kIOReturnBadArgument;
    auto info = reinterpret_cast<AirportWCL::ChannelInfo *>(d);
    bzero(info, sizeof(*info));
    for (unsigned i = 0; i < fCard->fChannelCount; i++) {
        const xw_channel &c = fCard->fChannels[i];
        auto &e = info->channels[info->count++];
        e.channel = c.number;
        e.channelSpec = uint16_t(c.number | (c.number > 14 ? 0xd000 : 0x1000));
        e.flags = (c.flags & XW_DFS ? 2 : 0) | (c.flags & XW_PASSIVE ? 4 : 0);
    }
    memcpy(info->country, fCard->fCountry, 3);
    return kIOReturnSuccess;
}

IOReturn XnuWiFiInterface::getHW_ADDR(apple80211_hw_mac_address *d)
{
    AirportWCL::HardwareAddress a;
    if (!d || !AirportWCL::copyHardwareAddress(fCard->fAddress.bytes, a))
        return kIOReturnBadArgument;
    memcpy(d, &a, sizeof(a));
    return kIOReturnSuccess;
}

IOReturn XnuWiFiInterface::getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters *d)
{
    static const uint64_t none[4] = {};
    uint64_t t;
    if (!d)
        return kIOReturnBadArgument;
    absolutetime_to_nanoseconds(mach_absolute_time(), &t);
    const auto c = AirportWCL::makeTrafficCounters(none, none, t);
    memcpy(d, &c, sizeof(c));
    return kIOReturnSuccess;
}

IOReturn XnuWiFi::getDRIVER_VERSION(IO80211SkywalkInterface *, apple80211_version_data *d)
{
    d->version = APPLE80211_VERSION;
    strlcpy(d->string, "XnuWiFi 1.0, Linux's Wi-Fi", sizeof(d->string));
    d->string_len = (u_int16_t)strlen(d->string);
    return kIOReturnSuccess;
}

IOReturn XnuWiFi::getCARD_CAPABILITIES(IO80211SkywalkInterface *, apple80211_capability_data *d)
{
    bzero(d, sizeof(*d));
    d->version = APPLE80211_VERSION;
    d->capabilities[0] = (1 << APPLE80211_CAP_AES_CCM) | (1 << APPLE80211_CAP_TKIP);
    d->capabilities[1] = (1 << (APPLE80211_CAP_SHSLOT - 8)) | (1 << (APPLE80211_CAP_SHPREAMBLE - 8)) |
                         (1 << (APPLE80211_CAP_WPA2 - 8)) | (1 << (APPLE80211_CAP_TKIPMIC - 8));
    d->capabilities[2] = (1 << (APPLE80211_CAP_WME - 16)) | (1 << (APPLE80211_CAP_SHORT_GI_40MHZ - 16)) |
                         (1 << (APPLE80211_CAP_SHORT_GI_20MHZ - 16));
    d->capabilities[5] = 0x40;          // it says when a scan is done
    return kIOReturnSuccess;
}

IOReturn XnuWiFi::getCOUNTRY_CODE(IO80211SkywalkInterface *, apple80211_country_code_data *d)
{
    d->version = APPLE80211_VERSION;
    memcpy(d->cc, fCountry, sizeof(d->cc));
    return kIOReturnSuccess;
}

IOReturn XnuWiFi::getPOWER(IO80211SkywalkInterface *, apple80211_power_data *d)
{
    d->version = APPLE80211_VERSION;
    d->num_radios = 4;
    for (int i = 0; i < 4; i++)
        d->power_state[i] = fPower;
    return kIOReturnSuccess;
}

IOReturn XnuWiFi::setPOWER(IO80211SkywalkInterface *, apple80211_power_data *d)
{
    if (!d || !d->num_radios)
        return kIOReturnBadArgument;
    if (fPower != d->power_state[0]) {
        fPower = d->power_state[0];
        SAY("macOS turns Wi-Fi %s", fPower ? "on" : "off");
        if (fAnnounce)
            fAnnounce->setTimeoutMS(10);        // from the work queue's thread, not in this call
    }
    return kIOReturnSuccess;
}

IOReturn XnuWiFi::setHardwareAddress(const void *address, UInt32 length)
{
    auto plan = AirportWCL::planMacUpdate(fAddress.bytes, static_cast<const uint8_t *>(address), length, false);
    if (plan == AirportWCL::MacUpdate::Invalid)
        return kIOReturnBadArgument;
    if (!fBSD || !fBSD->getIfnet())
        return kIOReturnNotReady;
    if (ifnet_set_lladdr(fBSD->getIfnet(), address, length))
        return kIOReturnError;
    memcpy(fAddress.bytes, address, 6);
    fBSD->setProperty(kIOMACAddress, fAddress.bytes, 6);
    return kIOReturnSuccess;
}

IOReturn XnuWiFi::getPacketFilters(const OSSymbol *group, UInt32 *filters) const
{
    if (group != gIONetworkFilterGroup)
        return IOEthernetController::getPacketFilters(group, filters);
    *filters = kIOPacketFilterMulticast | kIOPacketFilterPromiscuous;
    return kIOReturnSuccess;
}

// ---- start

bool XnuWiFi::getLogPipes(CCPipe **log, CCPipe **events, CCPipe **snapshots)
{
    if (log)
        *log = fLog;
    if (events)
        *events = fEvents;
    if (snapshots)
        *snapshots = fSnapshots;
    return log || events || snapshots;
}

// CoreCapture's log pipes: the family does not start without them
bool XnuWiFi::pipes()
{
    static const char owner[] = "org.xnulinux.driver.XnuWiFi";
    CCPipeOptions o = {};
    o.log_data_type = 1;
    o.pipe_size = 0x200000;
    o.min_log_size_notify = 0xccccc;
    o.notify_threshold = 1000;
    strlcpy(o.file_name, "XnuWiFi_Logs", sizeof(o.file_name));
    strlcpy(o.name, "wlan0", sizeof(o.name));
    strlcpy(o.directory_name, "WiFi", sizeof(o.directory_name));
    o.pad9 = 0x1000000;
    o.pad10 = 2;
    fLog = CCPipe::withOwnerNameCapacity(this, owner, "DriverLogs", &o);
    if (!fLog || !fLog->CCPipe::startPipe())
        return false;
    CCStreamOptions so = {};
    fLogger = OSDynamicCast(CCLogStream, CCStream::withPipeAndName(fLog, "XnuWiFi", &so));
    bzero(&o, sizeof(o));
    o.pipe_size = 0x200000;
    o.min_log_size_notify = 0xccccc;
    o.notify_threshold = 1000;
    strlcpy(o.file_name, "XnuWiFi_Datapath", sizeof(o.file_name));
    strlcpy(o.directory_name, "WiFi", sizeof(o.directory_name));
    o.pad9 = 2;
    o.pad10 = 0x2800000;
    fEvents = CCPipe::withOwnerNameCapacity(this, owner, "DatapathEvents", &o);
    if (!fLogger || !fEvents || !fEvents->CCPipe::startPipe())
        return false;
    bzero(&o, sizeof(o));
    o.pipe_type = 0x200000001;
    o.log_data_type = 2;
    strlcpy(o.file_name, "StateSnapshots", sizeof(o.file_name));
    strlcpy(o.name, "0", sizeof(o.name));
    strlcpy(o.directory_name, "WiFi", sizeof(o.directory_name));
    o.pipe_size = 128;
    fSnapshots = CCPipe::withOwnerNameCapacity(this, owner, "StateSnapshots", &o);
    if (!fSnapshots || !fSnapshots->CCPipe::startPipe())
        return false;
    so.stream_type = 1;
    so.console_level = 0xFFFFFFFFFFFFFFFF;
    fFaults = CCStream::withPipeAndName(fSnapshots, "FaultReporter", &so);
    CCDataStream *data = OSDynamicCast(CCDataStream, fFaults);
    if (!data || !(fCoreReporter = CCFaultReporter::withStreamWorkloop(data, fQueue)))
        return false;
    fReporter = IO80211FaultReporter::allocWithParams(fCoreReporter);
    return fReporter != nullptr;
}

bool XnuWiFi::start(IOService *provider)
{
    static const uint8_t numbers[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 36, 40, 44, 48, 149, 153, 157, 161, 165};
    for (uint8_t n : numbers)                   // until Linux says which it has
        fChannels[fChannelCount++].number = n;
    UInt8 no = 0;
    setProperty("built-in", &no, 1);
    setProperty("DriverKitDriver", kOSBooleanFalse);
    XnuWiFiNub *nub = OSDynamicCast(XnuWiFiNub, provider);
    if (!nub || !(fQueue = nub->queue) || !pipes()) {
        SAY("no log pipes");
        return false;
    }
    if (!IO80211Controller::start(provider)) {
        SAY("the family did not start");
        return false;
    }
    fGate = IOCommandGate::commandGate(this);
    fAnnounce = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &XnuWiFi::announce));
    fScanTimer = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &XnuWiFi::scanTimeout));
    fJoinTimer = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &XnuWiFi::joinTimeout));
    fSendLock = IOLockAlloc();
    fIn = static_cast<uint8_t *>(IOMallocZero(kIn));
    if (!fIn || !fSendLock || !fJoinTimer || fQueue->addEventSource(fJoinTimer))
        return false;
    if (!fGate || !fAnnounce || !fScanTimer || fQueue->addEventSource(fGate) || fQueue->addEventSource(fAnnounce) ||
        fQueue->addEventSource(fScanTimer))
        return false;
    OSDictionary *media = OSDictionary::withCapacity(2);
    IONetworkMedium *m = IONetworkMedium::medium(kIOMediumIEEE80211, 54000000), *none = IONetworkMedium::medium(kIOMediumIEEE80211None, 0);
    IONetworkMedium::addMedium(media, m);
    IONetworkMedium::addMedium(media, none);
    if (!publishMediumDictionary(media) || !setCurrentMedium(m) || !setSelectedMedium(m))
        return false;
    m->release();
    none->release();
    media->release();

    fInterface = new XnuWiFiInterface;
    if (!fInterface || !fInterface->init(this)) {
        SAY("no interface");
        return false;
    }
    fInterface->setInterfaceRole(1);
    fInterface->setInterfaceId(1);
    if (!fInterface->attach(this) || !attachInterface(fInterface, this)) {
        SAY("the interface does not attach");
        return false;
    }
    if (!IONetworkController::attachInterface(reinterpret_cast<IONetworkInterface **>(&fBSD), false)) {
        SAY("the BSD interface does not attach");
        return false;
    }
    IOSkywalkEthernetInterface::RegistrationInfo info;
    bzero(&info, sizeof(info));
    if (!fInterface->initRegistrationInfo(&info, 1, sizeof(info)))
        return false;
    auto a = static_cast<IOSkywalkNetworkInterface::RegistrationInfo *>(IOMalloc(sizeof(IOSkywalkNetworkInterface::RegistrationInfo)));
    auto b = static_cast<IOSkywalkEthernetInterface::RegistrationInfo *>(IOMalloc(sizeof(IOSkywalkEthernetInterface::RegistrationInfo)));
    if (!a || !b)
        return false;
    memcpy(a, &info, sizeof(*a));
    memcpy(b, &info, sizeof(*b));
    fInterface->mExpansionData->fRegistrationInfo = a;
    fInterface->mExpansionData2->fRegistrationInfo = b;
    fInterface->deferBSDAttach(true);
    if (!fInterface->start(this)) {
        SAY("the interface does not start");
        return false;
    }
    setLinkStatus(kIONetworkLinkValid);
    if (IONetworkData *data = fBSD->getNetworkData(kIONetworkStatsKey))
        fStats = static_cast<IONetworkStats *>(const_cast<void *>(data->getBuffer()));
    fBSD->registerService();
    registerService();
    xnulinux_chan_control(0, XW_CHANNEL);
    thread_t t;
    if (kernel_thread_start(listen, this, &t) == KERN_SUCCESS)
        thread_deallocate(t);
    SAY("the Wi-Fi card is up");
    return true;
}

void XnuWiFi::stop(IOService *provider)
{
    IO80211Controller::stop(provider);
}

IONetworkInterface *XnuWiFi::createInterface()
{
    XnuWiFiBSD *i = new XnuWiFiBSD;
    if (i && !i->init(this, fInterface))
        OSSafeReleaseNULL(i);
    return i;
}

bool XnuWiFi::configureInterface(IONetworkInterface *i)
{
    return IO80211Controller::configureInterface(i) &&
           i->configureOutputPullModel(512, kIONetworkWorkLoopSynchronous, 0, IOEthernetInterface::kOutputPacketSchedulingModelNormal, 0) == kIOReturnSuccess;
}

// ---- events, all behind the gate of the work queue

IOReturn XnuWiFi::gated(int what, void *arg)
{
    return fGate ? fGate->runAction(gateAction, (void *)(uintptr_t)what, arg) : kIOReturnNotReady;
}

IOReturn XnuWiFi::gateAction(OSObject *me, void *what, void *arg, void *, void *)
{
    return static_cast<XnuWiFi *>(me)->doGated((int)(uintptr_t)what, arg);
}

void XnuWiFi::post(uint32_t message, const void *data, size_t size)
{
    postMessage(fInterface, message, const_cast<void *>(data), size, true);
}

// The radio is there or gone: the WCL layer scans and joins only after this
void XnuWiFi::announce(IOTimerEventSource *)
{
    bool on = fPower != 0;
    if (!on) {
        finishScan(kIOReturnOffline);
        joinDone(1, 0, kIOReturnOffline);
        unlink(true);
    }
    uint32_t reset = on;
    if (on)
        post(AirportWCL::ResetInterface, &reset, sizeof(reset));
    AirportWCL::DriverAvailability e = {};
    e.version = 3;
    e.available = on;
    e.reason = on ? 0xe0821803 : 0xe0821804;
    post(AirportWCL::DriverAvailable, &e, sizeof(e));
}

void XnuWiFi::scanTimeout(IOTimerEventSource *) { finishScan(fLinux ? kIOReturnTimeout : kIOReturnSuccess); }

void XnuWiFi::finishScan(IOReturn status)
{
    if (!fScanning)
        return;
    fScanning = false;
    fScanTimer->cancelTimeout();
    static int said;
    if (said++ < 20)
        SAY("scan over: %u networks, 0x%x", fFound, status);
    post(AirportWCL::ScanDone, &status, sizeof(status));
}

void XnuWiFi::beacon(const xw_beacon *b, size_t size)
{
    if (size < sizeof(*b) || b->ieLength != size - sizeof(*b) || b->ieLength > XW_IES || !AirportWCL::validIEs(b->ies, b->ieLength) ||
        !b->channel || b->channel > 196)
        return;
    bool mine = fJoin == kConnected && !memcmp(b->bssid, fPeer, 6);
    if (!mine && !fScanning)
        return;
    decltype(fBSS) *e;
    if (!(e = static_cast<decltype(e)>(IOMallocZero(sizeof(*e)))))
        return;
    for (const uint8_t *p = b->ies; p < b->ies + b->ieLength; p += p[1] + 2)
        if (p[0] == 0 && p[1] <= 32) {
            e->m.ssidLength = p[1];
            memcpy(e->m.ssid, p + 2, p[1]);
            break;
        }
    e->m.channel = b->channel;
    e->m.channelSpec = uint16_t(b->channel | (b->channel > 14 ? 0xd000 : 0x1000));
    memcpy(e->m.bssid, b->bssid, 6);
    e->m.rssi = b->rssi;
    e->m.interval = b->interval;
    e->m.capability = b->capability;
    e->m.flags = AirportWCL::SSIDPresent | AirportWCL::RSSIValid;
    memcpy(e->ies, b->ies, b->ieLength);
    e->m.ieLength = (uint32_t)AirportWCL::selectWPA2TransitionMode(e->ies, b->ieLength);
    if (mine)
        memcpy(&fBSS, e, sizeof(fBSS));
    post(AirportWCL::ScanResult, e, sizeof(e->m) + e->m.ieLength);
    fFound++;
    IOFree(e, sizeof(*e));
    if (mine)
        linked(b);
}

// ---- joins: Linux's wpa_supplicant makes the connection (with the key macOS made of the password), macOS hears of it

IOReturn XnuWiFi::join(void *request)
{
    AirportWCL::JoinRequest j;
    if (!AirportWCL::decodeJoin(request, 0x2cc, j))
        return kIOReturnBadArgument;
    auto auth = AirportWCL::classifyLegacyAuth(j);
    IOReturn r = kIOReturnSuccess;
    if (auth != AirportWCL::LegacyAuth::Open && auth != AirportWCL::LegacyAuth::Personal) {
        SAY("a network of a kind not supported yet (auth %u/0x%x, key %u bytes of type %u)", j.lowerAuth, j.upperAuth, j.keyLength, j.keyCipher);
        r = kIOReturnUnsupported;
    } else if (!fPower || !fLinux) {
        r = kIOReturnNotReady;
    } else if (fJoin == kAsked || fJoin == kConnected) {
        r = kIOReturnBusy;
    } else {
        unlink(false);
        xw_join q = {};
        q.number = ++fJoinNumber;
        memcpy(q.own, fAddress.bytes, 6);
        memcpy(q.bssid, j.bssid, 6);
        memcpy(q.ssid, j.ssid, 32);
        q.ssidLength = (uint8_t)j.ssidLength;
        q.security = auth == AirportWCL::LegacyAuth::Personal ? XW_PSK : XW_OPEN;
        if (q.security == XW_PSK)
            memcpy(q.key, j.key, 32);
        memcpy(fPeer, j.bssid, 6);
        fJoin = kAsked;
        if (tell(XW_JOIN, &q, sizeof(q))) {
            fJoinTimer->setTimeoutMS(30000);
            SAY("macOS joins a network");
        } else {
            fJoin = kNone;
            r = kIOReturnNotReady;
        }
        wipe(&q, sizeof(q));
    }
    wipe(&j, sizeof(j));
    return r;
}

void XnuWiFi::joinTimeout(IOTimerEventSource *)
{
    joinDone(1, 1004, kIOReturnTimeout);
    unlink(true);
}

// The end of a join macOS waits for; status 0: the link is up
void XnuWiFi::joinDone(uint16_t status, uint16_t reason, IOReturn result)
{
    if (fJoin != kAsked && fJoin != kConnected)
        return;
    fJoinTimer->cancelTimeout();
    if (status && fJoin == kAsked) {            // an access point that refused: told as the association's end too
        AirportWCL::AssociationEvent a = {};
        a.status = status;
        a.reason = reason;
        memcpy(a.bssid, fPeer, 6);
        a.driverStatus = result;
        post(AirportWCL::AssocComplete, &a, sizeof(a));
    }
    fJoin = status ? kNone : kUp;
    AirportWCL::ConnectionEvent e = {};
    e.status = status;
    e.reason = reason;
    memcpy(e.peers[0].bssid, fPeer, 6);
    e.peers[0].driverStatus = result;
    post(AirportWCL::ConnectComplete, &e, sizeof(e));
    SAY("the join is over: status %u, reason %u, 0x%x", status, reason, result);
}

// Linux has connected and this is the network's beacon: macOS's layer hears of the link in the order a card has it
void XnuWiFi::linked(const xw_beacon *)
{
    AirportWCL::LinkStatusEvent l = {};
    memcpy(l.bssid, fPeer, 6);
    l.up = 1;
    l.reason = 255;
    post(AirportWCL::LinkStatus, &l, sizeof(l));
    AirportWCL::FirstBeaconEvent f = {};
    memcpy(f.peer.bssid, fPeer, 6);
    post(AirportWCL::FirstBeacon, &f, sizeof(f));
    setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, getCurrentMedium());
    ifnet_t i = fBSD->getIfnet();
    ifnet_set_flags(i, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
    joinDone(0, 0, kIOReturnSuccess);
    fBSD->startOutputThread();
    fInterface->setLQM(100);
}

// No link, no join. Linux lets go of the station when told to; it has already when the news came from there
void XnuWiFi::unlink(bool tellLinux)
{
    bool was = fJoin == kUp, any = fJoin != kNone;
    fJoin = kNone;
    fJoinTimer->cancelTimeout();
    if (tellLinux && any)
        tell(XW_LEAVE, nullptr, 0);
    if (!was)
        return;
    fBSD->stopOutputThread();
    fBSD->flushOutputQueue();
    setLinkStatus(kIONetworkLinkValid);
    ifnet_set_flags(fBSD->getIfnet(), 0, IFF_RUNNING);
    AirportWCL::LinkStatusEvent l = {};
    memcpy(l.bssid, fPeer, 6);
    l.reason = 255;
    post(AirportWCL::LinkStatus, &l, sizeof(l));
    fInterface->setLQM((unsigned long long)-2ll);
    wipe(&fSignal, sizeof(fSignal));
    SAY("the link is down");
}

// What macOS asks about the network it is on
IOReturn XnuWiFi::answer(int what, void *d)
{
    if (!d)
        return kIOReturnBadArgument;
    if (what == kGetChannel || what == kGetRate || what == kGetRSSI ? fJoin != kUp : fJoin != kUp && !(fJoin == kConnected && fBSS.m.channel))
        return kIOReturnNotReady;
    auto bytes = static_cast<uint8_t *>(d);
    const uint32_t version = APPLE80211_VERSION;
    switch (what) {
    case kGetChannel: {
        auto c = static_cast<apple80211_channel_data *>(d);
        bzero(c, sizeof(*c));
        c->version = c->channel.version = version;
        c->channel.channel = fBSS.m.channel;
        c->channel.flags = (fBSS.m.channel > 14 ? APPLE80211_C_FLAG_5GHZ : APPLE80211_C_FLAG_2GHZ) | APPLE80211_C_FLAG_ACTIVE | APPLE80211_C_FLAG_20MHZ;
        return kIOReturnSuccess;
    }
    case kGetRate: {
        auto r = static_cast<apple80211_rate_data *>(d);
        bzero(r, sizeof(*r));
        r->version = version;
        r->num_radios = 1;
        r->rate[0] = fSignal.rate;
        return kIOReturnSuccess;
    }
    case kGetRSSI: {
        auto r = static_cast<apple80211_rssi_data *>(d);
        bzero(r, sizeof(*r));
        r->version = version;
        r->num_radios = 1;
        r->rssi_unit = APPLE80211_UNIT_DBM;
        r->rssi[0] = r->aggregate_rssi = r->rssi_ext[0] = r->aggregate_rssi_ext = fSignal.rssi ? fSignal.rssi : fBSS.m.rssi;
        return kIOReturnSuccess;
    }
    case kGetBSS: {
        size_t n = sizeof(fBSS.m) + fBSS.m.ieLength;
        if (n > 0x844)
            return kIOReturnNoSpace;
        bzero(d, 0x844);
        memcpy(d, &fBSS, n);
        return kIOReturnSuccess;
    }
    case kGetBeacon: {                          // a length and the beacon as the air had it, with the time since the join for its clock
        bzero(d, 0x804);
        uint32_t n = 36 + fBSS.m.ieLength;
        if (n > 0x800)
            return kIOReturnNoSpace;
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time() - fConnectedAt, &ns);
        ns /= 1000;
        memcpy(bytes, &n, 4);
        uint8_t *f = bytes + 4;
        f[0] = 0x80;
        memset(f + 4, 0xff, 6);
        memcpy(f + 10, fPeer, 6);
        memcpy(f + 16, fPeer, 6);
        memcpy(f + 24, &ns, 8);
        memcpy(f + 32, &fBSS.m.interval, 2);
        memcpy(f + 34, &fBSS.m.capability, 2);
        memcpy(f + 36, fBSS.ies, fBSS.m.ieLength);
        return kIOReturnSuccess;
    }
    case kGetExtendedBSS: {                     // the network's rates, from its beacon
        static_assert(sizeof(apple80211_rate_set_data) == 0xbc && sizeof(apple80211_mcs_index_set_data) == 0x10, "the layout macOS 26 has");
        bzero(d, 0x214);
        auto r = static_cast<apple80211_rate_set_data *>(d);
        auto m = reinterpret_cast<apple80211_mcs_index_set_data *>(bytes + 0xbc);
        uint16_t none = 0xffff;
        r->version = m->version = version;
        memcpy(bytes + 0xcc, &version, 4);
        memcpy(bytes + 0xd0, &none, 2);
        memcpy(bytes + 0xd4, &version, 4);
        memcpy(bytes + 0xd8, &none, 2);
        for (const uint8_t *p = fBSS.ies, *end = p + fBSS.m.ieLength; p + 2 <= end; p += p[1] + 2) {
            if (p[0] == 1 || p[0] == 50)
                for (int i = 0; i < p[1] && r->num_rates < APPLE80211_MAX_RATES; i++) {
                    r->rates[r->num_rates].version = version;
                    r->rates[r->num_rates++].rate = p[2 + i] & 0x7f;
                }
            if (p[0] == 45 && p[1] >= 26)
                memcpy(m->mcs_set_map, p + 5, IOMin(sizeof(m->mcs_set_map), (size_t)10));
            if (p[0] == 191 && p[1] >= 12)
                memcpy(bytes + 0xd0, p + 6, 2);
            if (p[0] == 48 && p[1] + 2 <= 0x214 - 0x113)
                memcpy(bytes + 0x113, p, p[1] + 2);
        }
        return kIOReturnSuccess;
    }
    }
    return kIOReturnUnsupported;
}

// ---- frames

UInt32 XnuWiFi::outputPacket(mbuf_t packet, void *)
{
    size_t size = mbuf_pkthdr_len(packet);
    bool sent = false;
    if (fJoin == kUp && size >= ETHER_HDR_LEN && size <= 1514) {
        IOLockLock(fSendLock);
        auto h = reinterpret_cast<xw_head *>(fOut);
        h->length = (uint32_t)(sizeof(*h) + size);
        h->type = XW_FRAME;
        h->zero = 0;
        memset(fOut + sizeof(*h) + size, 0, IOMin(sizeof(fOut) - sizeof(*h) - size, (size_t)3));
        sent = mbuf_copydata(packet, 0, size, fOut + sizeof(*h)) == 0 && send(fOut, h->length);
        IOLockUnlock(fSendLock);
    }
    if (fStats)
        ++(sent ? fStats->outputPackets : fStats->outputErrors);
    freePacket(packet);
    return kIOReturnOutputSuccess;
}

IOReturn XnuWiFi::outputStart(IONetworkInterface *interface, IOOptionBits)
{
    mbuf_t m;
    while (interface->dequeueOutputPackets(32, &m) == kIOReturnSuccess && m)
        while (m) {
            mbuf_t next = mbuf_nextpkt(m);
            mbuf_setnextpkt(m, nullptr);
            outputPacket(m, nullptr);
            m = next;
        }
    return kIOReturnSuccess;
}

// From the listening thread alone, not behind the gate: the family wants one caller at a time
void XnuWiFi::receive(const uint8_t *frame, size_t size)
{
    mbuf_t m;
    if (fJoin != kUp || size < ETHER_HDR_LEN || size > 1514 || !(m = allocatePacket((UInt32)size)))
        return;
    if (mbuf_copyback(m, 0, size, frame, MBUF_DONTWAIT)) {
        freePacket(m);
        return;
    }
    fBSD->inputPacket(m, (UInt32)size);
}

IOReturn XnuWiFi::doGated(int what, void *arg)
{
    switch (what) {
    case kScan: {
        AirportWCL::ScanRequest r;
        if (!AirportWCL::decodeScan(arg, 0x1550, r))
            return kIOReturnBadArgument;
        if (!fPower)
            return kIOReturnNotReady;
        if (fScanning)
            return kIOReturnBusy;
        fScanning = true;
        fFound = 0;
        xw_scan s = {};
        s.ssidLength = r.type == 2 ? 0 : (uint8_t)r.ssidLength;
        memcpy(s.ssid, r.ssid, sizeof(s.ssid));
        memcpy(s.channels, r.channels, sizeof(s.channels));
        s.restricted = r.channelCount != 0;
        bool told = tell(XW_SCAN, &s, sizeof(s));
        fScanTimer->setTimeoutMS(told ? 15000 : 300);
        return kIOReturnSuccess;
    }
    case kScanAbort:
        finishScan(kIOReturnAborted);
        return kIOReturnSuccess;
    case kJoin:
        return arg ? join(arg) : kIOReturnBadArgument;
    case kJoinAbort:
        unlink(true);
        post(AirportWCL::JoinAbortComplete, nullptr, 0);
        return kIOReturnSuccess;
    case kLeave:
        unlink(true);
        return kIOReturnSuccess;
    case kGetBeacon:
    case kGetBSS:
    case kGetExtendedBSS:
    case kGetChannel:
    case kGetRate:
    case kGetRSSI:
        return answer(what, arg);
    case kLinuxCame:
    case kLinuxWent:
        fLinux = what == kLinuxCame;
        SAY("Linux %s", fLinux ? "answers" : "is gone");
        if (fLinux) {
            tell(XW_HELLO, nullptr, 0);
        } else {
            finishScan(kIOReturnSuccess);
            joinDone(1, 0, kIOReturnOffline);
            unlink(false);
        }
        return kIOReturnSuccess;
    case kFromLinux: {
        auto h = static_cast<const xw_head *>(arg);
        size_t size = h->length - sizeof(*h);
        if (h->type == XW_BEACON) {
            beacon(reinterpret_cast<const xw_beacon *>(h + 1), size);
        } else if (h->type == XW_SCANNED) {
            finishScan(kIOReturnSuccess);
        } else if (h->type >= XW_JOINED && h->type <= XW_LOST && size >= sizeof(xw_link)) {
            auto l = reinterpret_cast<const xw_link *>(h + 1);
            if (l->number != fJoinNumber)
                return kIOReturnSuccess;        // about a join that macOS has given up
            if (h->type == XW_JOINED && fJoin == kAsked) {
                AirportWCL::AssociationEvent a = {};
                memcpy(a.bssid, fPeer, 6);
                post(AirportWCL::AssocComplete, &a, sizeof(a));
                fJoin = kConnected;
                fBSS.m.channel = 0;
                fConnectedAt = mach_absolute_time();
            } else if (h->type == XW_FAILED) {
                SAY("Linux could not join: why %u, reason %u", l->why, l->reason);
                if (l->why == XW_WHY_KEY) {     // the handshake failed, after an association that went well
                    AirportWCL::AssociationEvent a = {};
                    memcpy(a.bssid, fPeer, 6);
                    post(AirportWCL::AssocComplete, &a, sizeof(a));
                    fJoin = kConnected;
                    AirportWCL::DeauthEvent d = {};
                    d.reason = 15;              // the four-way handshake timed out
                    memcpy(d.bssid, fPeer, 6);
                    post(AirportWCL::Deauth, &d, sizeof(d));
                }
                joinDone(1, l->reason, l->why == XW_WHY_TIMEOUT ? kIOReturnTimeout : kIOReturnError);
            } else if (h->type == XW_LOST) {
                AirportWCL::DeauthEvent d = {};
                d.reason = l->reason;
                memcpy(d.bssid, fPeer, 6);
                post(AirportWCL::Deauth, &d, sizeof(d));
                joinDone(1, l->reason, kIOReturnOffline);
                unlink(false);
            }
        } else if (h->type == XW_SIGNAL && size >= sizeof(xw_signal) && fJoin == kUp) {
            auto g = reinterpret_cast<const xw_signal *>(h + 1);
            AirportWCL::LqmBeaconUpdate u;
            if (g->number != fJoinNumber)
                return kIOReturnSuccess;
            if (AirportWCL::makeBeaconUpdate(g->beacons - fSignal.beacons, u))
                post(AirportWCL::LqmUpdate, &u, sizeof(u));
            fSignal = *g;
            fInterface->setLQM(g->rssi >= -70 ? 100 : g->rssi >= -85 ? 50 : 20);
        } else if (h->type == XW_RADIO && size >= sizeof(xw_radio)) {
            auto r = reinterpret_cast<const xw_radio *>(h + 1);
            if (r->count && r->count <= 64 && size == sizeof(*r) + r->count * sizeof(xw_channel)) {
                memcpy(fChannels, r->channels, r->count * sizeof(xw_channel));
                fChannelCount = r->count;
                memcpy(fCountry, r->country, 2);
                SAY("Linux's radio: %u channels, country %s", fChannelCount, fCountry);
            }
        }
        return kIOReturnSuccess;
    }
    }
    return kIOReturnUnsupported;
}

// ---- the channel to Linux

bool XnuWiFi::tell(uint16_t type, const void *body, size_t size)
{
    struct { xw_head h; uint8_t b[512]; } m = {};
    if (!fLinux || size > sizeof(m.b))
        return false;
    m.h.length = (uint32_t)(sizeof(m.h) + size);
    m.h.type = type;
    if (size)
        memcpy(m.b, body, size);
    IOLockLock(fSendLock);
    bool sent = send(&m, m.h.length);
    IOLockUnlock(fSendLock);
    wipe(&m, sizeof(m));              // a join has the network's key in it
    return sent;
}

// One message, padded to a multiple of 4, all of it or (when there is no room for its start) none; fSendLock is held
bool XnuWiFi::send(const void *message, size_t size)
{
    size_t all = (size + 3) & ~(size_t)3, done = 0;
    for (int tries = 0; done < all && (done || tries < 20); tries++) {
        long n = xnulinux_chan_write(XW_CHANNEL, static_cast<const uint8_t *>(message) + done, all - done);
        if (n > 0)
            done += (size_t)n;
        else if (!(xnulinux_chan_control(4, XW_CHANNEL) & 1))
            return false;                       // Linux's end is closed
        else
            IOSleep(1);
    }
    return done == all;
}

void XnuWiFi::listen(void *self, wait_result_t)
{
    XnuWiFi *me = static_cast<XnuWiFi *>(self);
    size_t have = 0;
    unsigned quiet = 0;                         // 1 ms polls for a second after any frame, as XnuEthernet
    for (;;) {
        bool there = xnulinux_chan_control(4, XW_CHANNEL) & 1;
        if (there != me->fLinux) {
            have = 0;
            me->gated(there ? kLinuxCame : kLinuxWent);
        }
        long n = there ? xnulinux_chan_read(XW_CHANNEL, me->fIn + have, kIn - have) : 0;
        if (n <= 0) {
            IOSleep(!there ? 100 : quiet++ < 1000 ? 1 : 5);
            continue;
        }
        have += (size_t)n;
        size_t at = 0;
        while (have - at >= sizeof(xw_head)) {
            auto h = reinterpret_cast<xw_head *>(me->fIn + at);
            if (h->length < sizeof(*h) || h->length > XW_MAX) {
                SAY("a message of %u bytes from Linux: dropped", h->length);
                at = have;
                break;
            }
            size_t all = (h->length + 3) & ~3u;     // messages start at multiples of 4
            if (have - at < all)
                break;
            if (h->type == XW_FRAME) {
                me->receive(reinterpret_cast<const uint8_t *>(h + 1), h->length - sizeof(*h));
                quiet = 0;
            } else {
                me->gated(kFromLinux, h);
            }
            at += all;
        }
        memmove(me->fIn, me->fIn + at, have - at);
        have -= at;
    }
}

#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
