// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * A sound card for the hosted macOS: one stereo output, 48 kHz, 16 bits. What the mixer writes is taken from the ring
 * by a timer, at the pace of the Mach clock, and goes to Linux as raw samples through a byte channel (/dev/xnu-chan2,
 * xnulinux_chan_*), where x86/tools/xnu-sound.c plays it. With nobody on the Linux side it is dropped, and macOS plays on.
 *
 * And a microphone, an engine of its own: Linux sends what it hears through /dev/xnu-chan5 while macOS asks for it (a
 * 32-bit 1 that way starts it, a 0 stops it: the laptop's microphone is off as long as no program here listens).
 *
 * The kernel is built without floating point registers: the mixer's float samples are turned into integers by their bits.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioToggleControl.h>
#include <IOKit/audio/IOAudioDefines.h>
#include "gain.h"

extern "C" long xnulinux_chan_control(int op, unsigned int channel);
extern "C" long xnulinux_chan_read(unsigned int channel, void *buffer, unsigned long size);
extern "C" long xnulinux_chan_write(unsigned int channel, const void *bytes, unsigned long length);

static const unsigned int kChan = 2, kMicChan = 5;
static const uint32_t kRate = 48000, kFrames = 16384, kFrameBytes = 4, kTimerMs = 4;

class XnuAudioEngine : public IOAudioEngine {
    OSDeclareDefaultStructors(XnuAudioEngine)
public:
    bool initHardware(IOService *provider) override;
    void free() override;
    IOReturn performAudioEngineStart() override;
    IOReturn performAudioEngineStop() override;
    UInt32 getCurrentSampleFrame() override;
    IOReturn performFormatChange(IOAudioStream *, const IOAudioStreamFormat *, const IOAudioSampleRate *) override;
    IOReturn clipOutputSamples(const void *mix, void *out, UInt32 first, UInt32 count, const IOAudioStreamFormat *,
                               IOAudioStream *) override;
    uint32_t gain = 65536;
    bool muted = false;
private:
    void tick(IOTimerEventSource *);
    void push(uint64_t upTo);
    int16_t *fBuffer = nullptr;
    IOTimerEventSource *fTimer = nullptr;
    uint64_t fStart = 0;                // Mach time of frame 0
    volatile uint64_t fSent = 0;        // frames taken from the ring since then
    uint64_t fLoops = 0;
    bool fRuns = false, fSaid = false;
};
OSDefineMetaClassAndStructors(XnuAudioEngine, IOAudioEngine)

bool XnuAudioEngine::initHardware(IOService *provider)
{
    if (!IOAudioEngine::initHardware(provider))
        return false;
    IOAudioSampleRate rate = {kRate, 0};
    setDescription("Laptop Speakers");
    setSampleRate(&rate);
    setNumSampleFramesPerBuffer(kFrames);
    setSampleOffset(kRate / 1000 * kTimerMs * 2);   // the mixer stays this far ahead of the timer
    setSampleLatency(kRate / 25);                   // what Linux keeps in hand
    fBuffer = (int16_t *)IOMallocAligned(kFrames * kFrameBytes, PAGE_SIZE);
    if (!fBuffer)
        return false;
    bzero(fBuffer, kFrames * kFrameBytes);
    IOAudioStream *s = new IOAudioStream;
    if (!s || !s->initWithAudioEngine(this, kIOAudioStreamDirectionOutput, 1)) {
        OSSafeReleaseNULL(s);
        return false;
    }
    IOAudioStreamFormat f = {2, kIOAudioStreamSampleFormatLinearPCM, kIOAudioStreamNumericRepresentationSignedInt, 16, 16,
                             kIOAudioStreamAlignmentHighByte, kIOAudioStreamByteOrderLittleEndian, true, 0};
    s->setSampleBuffer(fBuffer, kFrames * kFrameBytes);
    s->addAvailableFormat(&f, &rate, &rate);
    s->setFormat(&f);
    IOReturn r = addAudioStream(s);
    s->release();
    if (r != kIOReturnSuccess)
        return false;
    fTimer = IOTimerEventSource::timerEventSource(
        this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &XnuAudioEngine::tick));
    return fTimer && getWorkLoop() && getWorkLoop()->addEventSource(fTimer) == kIOReturnSuccess;
}

void XnuAudioEngine::free()
{
    if (fTimer) {
        fTimer->cancelTimeout();
        if (getWorkLoop())
            getWorkLoop()->removeEventSource(fTimer);
        OSSafeReleaseNULL(fTimer);
    }
    if (fBuffer)
        IOFreeAligned(fBuffer, kFrames * kFrameBytes);
    fBuffer = nullptr;
    IOAudioEngine::free();
}

IOReturn XnuAudioEngine::performAudioEngineStart()
{
    fSent = fLoops = 0;
    clock_get_uptime(&fStart);
    takeTimeStamp(false);
    fRuns = true;
    fTimer->setTimeoutMS(kTimerMs);
    return kIOReturnSuccess;
}

IOReturn XnuAudioEngine::performAudioEngineStop()
{
    fRuns = false;
    fTimer->cancelTimeout();
    return kIOReturnSuccess;
}

// What was taken, not where the clock is: the frames before it are erased
UInt32 XnuAudioEngine::getCurrentSampleFrame()
{
    return (UInt32)(fSent % kFrames);
}

IOReturn XnuAudioEngine::performFormatChange(IOAudioStream *, const IOAudioStreamFormat *, const IOAudioSampleRate *rate)
{
    return !rate || rate->whole == kRate ? kIOReturnSuccess : kIOReturnUnsupported;
}

void XnuAudioEngine::push(uint64_t upTo)
{
    while (fSent < upTo) {
        uint32_t at = (uint32_t)(fSent % kFrames), n = kFrames - at;
        if (n > upTo - fSent)
            n = (uint32_t)(upTo - fSent);
        long r = xnulinux_chan_write(kChan, fBuffer + at * 2, n * kFrameBytes);
        if (r > 0 && !fSaid) {
            fSaid = true;
            IOLog("XnuAudio: Linux plays the sound\n");
        }
        fSent += n;
    }
}

void XnuAudioEngine::tick(IOTimerEventSource *)
{
    if (!fRuns)
        return;
    uint64_t now, ns;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now - fStart, &ns);
    uint64_t frames = ns / 1000000000ULL * kRate + ns % 1000000000ULL * kRate / 1000000000ULL;
    if (frames - fSent > kFrames / 2)
        fSent = frames - kFrames / 2;   // the timer was held up: what it missed is lost
    push(frames);
    // the time the ring went round, as the clock says, not when the timer noticed
    while (fSent / kFrames > fLoops) {
        fLoops++;
        uint64_t at, f = fLoops * kFrames;
        nanoseconds_to_absolutetime(f / kRate * 1000000000ULL + f % kRate * 1000000000ULL / kRate, &at);
        AbsoluteTime t = fStart + at;
        takeTimeStamp(true, &t);
    }
    fTimer->setTimeoutMS(kTimerMs);
}

class XnuMicEngine : public IOAudioEngine {
    OSDeclareDefaultStructors(XnuMicEngine)
public:
    bool initHardware(IOService *provider) override;
    void free() override;
    IOReturn performAudioEngineStart() override;
    IOReturn performAudioEngineStop() override;
    UInt32 getCurrentSampleFrame() override { return (UInt32)(fDone % kFrames); }
    IOReturn performFormatChange(IOAudioStream *, const IOAudioStreamFormat *, const IOAudioSampleRate *) override;
    IOReturn convertInputSamples(const void *buf, void *to, UInt32 first, UInt32 count, const IOAudioStreamFormat *,
                                 IOAudioStream *) override;
    uint32_t gain = 65536;
    bool muted = false;
private:
    void tick(IOTimerEventSource *);
    void drain();
    void listen(uint32_t on);
    static const uint32_t kHeld = 8192;         // frames, a power of two
    static const uint32_t kWant = kRate / 25;   // frames in hand: 40 ms
    uint32_t *fBuffer = nullptr;                // a frame: two 16-bit samples
    uint32_t *fHeld = nullptr;                  // what came from Linux and is not in the ring yet
    uint32_t fHead = 0, fTail = 0, fPart = 0;   // fPart: bytes of a frame that came without its rest
    uint32_t fLast = 0;
    uint32_t fAsked = 0;
    uint32_t fGiven = 0;                        // the loudest float macOS was given, its bits
    int32_t fLoudest = 0;                       // of this listening, for the log
    IOTimerEventSource *fTimer = nullptr;
    uint64_t fStart = 0, fLoops = 0;
    volatile uint64_t fDone = 0;                // frames put in the ring since fStart
    bool fRuns = false, fFlows = false, fSaid = false;
};
OSDefineMetaClassAndStructors(XnuMicEngine, IOAudioEngine)

bool XnuMicEngine::initHardware(IOService *provider)
{
    if (!IOAudioEngine::initHardware(provider))
        return false;
    IOAudioSampleRate rate = {kRate, 0};
    setDescription("Laptop Microphone");
    setSampleRate(&rate);
    setNumSampleFramesPerBuffer(kFrames);
    setSampleOffset(kRate / 1000 * kTimerMs * 2);   // readers stay this far behind the timer
    setSampleLatency(kWant);
    fBuffer = (uint32_t *)IOMallocAligned(kFrames * kFrameBytes, PAGE_SIZE);
    fHeld = (uint32_t *)IOMallocAligned(kHeld * kFrameBytes, PAGE_SIZE);
    if (!fBuffer || !fHeld)
        return false;
    bzero(fBuffer, kFrames * kFrameBytes);
    IOAudioStream *s = new IOAudioStream;
    if (!s || !s->initWithAudioEngine(this, kIOAudioStreamDirectionInput, 1)) {
        OSSafeReleaseNULL(s);
        return false;
    }
    IOAudioStreamFormat f = {2, kIOAudioStreamSampleFormatLinearPCM, kIOAudioStreamNumericRepresentationSignedInt, 16, 16,
                             kIOAudioStreamAlignmentHighByte, kIOAudioStreamByteOrderLittleEndian, true, 0};
    s->setSampleBuffer(fBuffer, kFrames * kFrameBytes);
    s->addAvailableFormat(&f, &rate, &rate);
    s->setFormat(&f);
    IOReturn r = addAudioStream(s);
    s->release();
    if (r != kIOReturnSuccess)
        return false;
    fTimer = IOTimerEventSource::timerEventSource(
        this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &XnuMicEngine::tick));
    return fTimer && getWorkLoop() && getWorkLoop()->addEventSource(fTimer) == kIOReturnSuccess;
}

void XnuMicEngine::free()
{
    if (fTimer) {
        fTimer->cancelTimeout();
        if (getWorkLoop())
            getWorkLoop()->removeEventSource(fTimer);
        OSSafeReleaseNULL(fTimer);
    }
    if (fBuffer)
        IOFreeAligned(fBuffer, kFrames * kFrameBytes);
    if (fHeld)
        IOFreeAligned(fHeld, kHeld * kFrameBytes);
    fBuffer = fHeld = nullptr;
    IOAudioEngine::free();
}

void XnuMicEngine::listen(uint32_t on)
{
    if (xnulinux_chan_write(kMicChan, &on, sizeof(on)) != sizeof(on) && on)
        IOLog("XnuAudio: Linux gives no microphone\n");
}

IOReturn XnuMicEngine::performAudioEngineStart()
{
    char old[256];
    while (xnulinux_chan_read(kMicChan, old, sizeof(old)) > 0) {
    }
    fHead = fTail = fPart = fLast = 0;
    fLoudest = 0;
    fGiven = fAsked = 0;
    fDone = fLoops = 0;
    fFlows = false;
    listen(1);
    clock_get_uptime(&fStart);
    takeTimeStamp(false);
    fRuns = true;
    fTimer->setTimeoutMS(kTimerMs);
    return kIOReturnSuccess;
}

IOReturn XnuMicEngine::performAudioEngineStop()
{
    fRuns = false;
    fTimer->cancelTimeout();
    listen(0);
    IOLog("XnuAudio: the microphone was on for %llu ms, loudest %d of 32767, given to macOS as 0x%08x (%u times, gain %u%s)\n",
          fDone * 1000 / kRate, fLoudest, fGiven, fAsked, gain, muted ? ", muted" : "");
    bzero(fBuffer, kFrames * kFrameBytes);
    return kIOReturnSuccess;
}

IOReturn XnuMicEngine::performFormatChange(IOAudioStream *, const IOAudioStreamFormat *, const IOAudioSampleRate *rate)
{
    return !rate || rate->whole == kRate ? kIOReturnSuccess : kIOReturnUnsupported;
}

// What Linux has sent, into fHeld; with no room there the oldest goes
void XnuMicEngine::drain()
{
    for (;;) {
        uint32_t at = fHead % kHeld, room = (kHeld - at) * kFrameBytes - fPart;
        long r = xnulinux_chan_read(kMicChan, (uint8_t *)(fHeld + at) + fPart, room);
        if (r <= 0)
            break;
        fPart += (uint32_t)r;
        fHead += fPart / kFrameBytes;
        fPart %= kFrameBytes;       // (its bytes lie where the next read goes on)
        if (fHead - fTail > kHeld - 1)
            fTail = fHead - (kHeld - 1);
    }
}

void XnuMicEngine::tick(IOTimerEventSource *)
{
    if (!fRuns)
        return;
    uint64_t now, ns;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now - fStart, &ns);
    uint64_t frames = ns / 1000000000ULL * kRate + ns % 1000000000ULL * kRate / 1000000000ULL;
    if (frames - fDone > kFrames / 2)
        fDone = frames - kFrames / 2;
    drain();
    uint32_t have = fHead - fTail;
    if (!fFlows && have >= kWant) {
        fFlows = true;
        fTail = fHead - kWant;
        if (!fSaid)
            IOLog("XnuAudio: the microphone's sound comes from Linux\n");
        fSaid = true;
    } else if (fFlows && have > kWant * 3) {
        fTail = fHead - kWant;      // far behind: to the present
    } else if (fFlows && have > kWant + kRate / 50) {
        fTail++;                    // the two clocks differ: a frame less now and then
    } else if (fFlows && have > 0 && have < kWant / 2) {
        fBuffer[fDone++ % kFrames] = fHeld[fTail % kHeld];      // a frame more
    }
    while (fDone < frames) {
        if (fFlows && fTail != fHead) {
            fLast = fHeld[fTail++ % kHeld];
            int32_t v = (int16_t)fLast;
            if ((v < 0 ? -v : v) > fLoudest)
                fLoudest = v < 0 ? -v : v;
        }
        else {
            fFlows = false;         // ran dry: silence, until there is enough in hand again
            fLast = 0;
        }
        fBuffer[fDone % kFrames] = fLast;
        fDone++;
    }
    while (fDone / kFrames > fLoops) {
        fLoops++;
        uint64_t at, f = fLoops * kFrames;
        nanoseconds_to_absolutetime(f / kRate * 1000000000ULL + f % kRate * 1000000000ULL / kRate, &at);
        AbsoluteTime t = fStart + at;
        takeTimeStamp(true, &t);
    }
    fTimer->setTimeoutMS(kTimerMs);
}

// A 16-bit sample times a 16.16 factor, as a float's bits (32768 is 1.0)
static inline uint32_t floatBits(int16_t s, uint32_t gain)
{
    int64_t v = ((int64_t)s * gain + (1 << 7)) >> 8;        // 1.0 is 1 << 23
    uint32_t sign = v < 0 ? 1u << 31 : 0, m = (uint32_t)(v < 0 ? -v : v);
    if (!m)
        return 0;
    if (m >= 1u << 23)
        return sign | 127u << 23;
    int lz = __builtin_clz(m);                              // 9 and more
    return sign | (uint32_t)(127 + 8 - lz) << 23 | (m << (lz - 8) & 0x7fffff);
}

IOReturn XnuMicEngine::convertInputSamples(const void *buf, void *to, UInt32 first, UInt32 count, const IOAudioStreamFormat *f,
                                           IOAudioStream *)
{
    const int16_t *in = (const int16_t *)buf + (size_t)first * f->fNumChannels;
    uint32_t *out = (uint32_t *)to, g = muted ? 0 : gain;
    fAsked++;
    for (UInt32 i = 0; i < count * f->fNumChannels; i++)
        if (((out[i] = floatBits(in[i], g)) & 0x7fffffff) > fGiven)
            fGiven = out[i] & 0x7fffffff;
    return kIOReturnSuccess;
}

// A float's bits (-1.0 .. 1.0) times a 16.16 factor, as a 16-bit sample
static inline int16_t sample(uint32_t bits, uint32_t gain)
{
    int e = (int)(bits >> 23 & 0xff) - 127;
    if (e < -20 || !gain)
        return 0;
    int64_t v;
    if (e >= 0)
        v = e == 128 && (bits & 0x7fffff) ? 0 : 1 << 23;    // 1.0 and over: full scale (not a number: silence)
    else
        v = (int64_t)(bits & 0x7fffff | 0x800000) >> -e;
    v = (v * gain + (1 << 23)) >> 24;                       // 1 << 23 is 1.0: to 1 << 15
    if (bits >> 31)
        v = -v;
    return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

IOReturn XnuAudioEngine::clipOutputSamples(const void *mix, void *out, UInt32 first, UInt32 count, const IOAudioStreamFormat *f,
                                           IOAudioStream *)
{
    const uint32_t *in = (const uint32_t *)mix + (size_t)first * f->fNumChannels;
    int16_t *to = (int16_t *)out + (size_t)first * f->fNumChannels;
    uint32_t g = muted ? 0 : gain;
    for (UInt32 i = 0; i < count * f->fNumChannels; i++)
        to[i] = sample(in[i], g);
    return kIOReturnSuccess;
}

class XnuAudio : public IOAudioDevice {
    OSDeclareDefaultStructors(XnuAudio)
public:
    bool initHardware(IOService *provider) override;
    void free() override;
private:
    static IOReturn volume(OSObject *target, IOAudioControl *, SInt32, SInt32 value);
    static IOReturn mute(OSObject *target, IOAudioControl *, SInt32, SInt32 value);
    static IOReturn micVolume(OSObject *target, IOAudioControl *, SInt32, SInt32 value);
    static IOReturn micMute(OSObject *target, IOAudioControl *, SInt32, SInt32 value);
    void addMicrophone();
    XnuAudioEngine *fEngine = nullptr;
    XnuMicEngine *fMic = nullptr;
};
OSDefineMetaClassAndStructors(XnuAudio, IOAudioDevice)

bool XnuAudio::initHardware(IOService *provider)
{
    if (!IOAudioDevice::initHardware(provider))
        return false;
    long err = xnulinux_chan_control(0, kChan);
    if (err) {
        IOLog("XnuAudio: no channel to Linux (%ld): no sound card\n", err);
        return false;
    }
    setDeviceName("Laptop Speakers");
    setDeviceShortName("Speakers");
    setManufacturerName("xnulinux");
    setDeviceModelName("XnuAudio");
    setDeviceTransportType(kIOAudioDeviceTransportTypeBuiltIn);
    fEngine = new XnuAudioEngine;
    if (!fEngine || !fEngine->init(nullptr))
        return false;
    const SInt32 start = 52;
    fEngine->gain = kGain[start];
    IOAudioControl *v = IOAudioLevelControl::createVolumeControl(start, 0, 64, -64 << 16, 0, kIOAudioControlChannelIDAll,
                                                                 kIOAudioControlChannelNameAll, 0, kIOAudioControlUsageOutput);
    IOAudioControl *m = IOAudioToggleControl::createMuteControl(false, kIOAudioControlChannelIDAll,
                                                                kIOAudioControlChannelNameAll, 0, kIOAudioControlUsageOutput);
    if (v) {
        v->setValueChangeHandler(volume, this);
        fEngine->addDefaultAudioControl(v);
        v->release();
    }
    if (m) {
        m->setValueChangeHandler(mute, this);
        fEngine->addDefaultAudioControl(m);
        m->release();
    }
    IOReturn r = activateAudioEngine(fEngine);
    IOLog("XnuAudio: the sound card is %s\n", r == kIOReturnSuccess ? "up" : "not up");
    if (r == kIOReturnSuccess)
        addMicrophone();
    return r == kIOReturnSuccess;
}

// the card works without it
void XnuAudio::addMicrophone()
{
    if (xnulinux_chan_control(0, kMicChan))
        return;
    fMic = new XnuMicEngine;
    if (!fMic || !fMic->init(nullptr)) {
        OSSafeReleaseNULL(fMic);
        return;
    }
    // 0 dB in the middle: the laptop's digital microphones are faint
    IOAudioControl *v = IOAudioLevelControl::createVolumeControl(64, 0, 84, -64 << 16, 20 << 16, kIOAudioControlChannelIDAll,
                                                                 kIOAudioControlChannelNameAll, 0, kIOAudioControlUsageInput);
    IOAudioControl *m = IOAudioToggleControl::createMuteControl(false, kIOAudioControlChannelIDAll,
                                                                kIOAudioControlChannelNameAll, 0, kIOAudioControlUsageInput);
    if (v) {
        v->setValueChangeHandler(micVolume, this);
        fMic->addDefaultAudioControl(v);
        v->release();
    }
    if (m) {
        m->setValueChangeHandler(micMute, this);
        fMic->addDefaultAudioControl(m);
        m->release();
    }
    IOReturn r = activateAudioEngine(fMic);
    IOLog("XnuAudio: the microphone is %s\n", r == kIOReturnSuccess ? "up" : "not up");
}

IOReturn XnuAudio::micVolume(OSObject *target, IOAudioControl *, SInt32, SInt32 value)
{
    XnuAudio *me = OSDynamicCast(XnuAudio, target);
    if (!me || !me->fMic)
        return kIOReturnBadArgument;
    // over 0 dB: 20 dB is ten times, and what is 20 dB under that
    IOLog("XnuAudio: microphone volume %d\n", (int)value);
    me->fMic->gain = value <= 0 ? 0 : value <= 64 ? kGain[value] : value >= 84 ? 655360 : kGain[value - 20] * 10;
    return kIOReturnSuccess;
}

IOReturn XnuAudio::micMute(OSObject *target, IOAudioControl *, SInt32, SInt32 value)
{
    XnuAudio *me = OSDynamicCast(XnuAudio, target);
    if (!me || !me->fMic)
        return kIOReturnBadArgument;
    IOLog("XnuAudio: microphone mute %d\n", (int)value);
    me->fMic->muted = value != 0;
    return kIOReturnSuccess;
}

void XnuAudio::free()
{
    OSSafeReleaseNULL(fMic);
    OSSafeReleaseNULL(fEngine);
    IOAudioDevice::free();
}

IOReturn XnuAudio::volume(OSObject *target, IOAudioControl *, SInt32, SInt32 value)
{
    XnuAudio *me = OSDynamicCast(XnuAudio, target);
    if (!me || !me->fEngine)
        return kIOReturnBadArgument;
    me->fEngine->gain = kGain[value < 0 ? 0 : value > 64 ? 64 : value];
    return kIOReturnSuccess;
}

IOReturn XnuAudio::mute(OSObject *target, IOAudioControl *, SInt32, SInt32 value)
{
    XnuAudio *me = OSDynamicCast(XnuAudio, target);
    if (!me || !me->fEngine)
        return kIOReturnBadArgument;
    me->fEngine->muted = value != 0;
    return kIOReturnSuccess;
}
