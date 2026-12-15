// SPDX-License-Identifier: APSL-2.0
/*
 * Minimal x86_64 declarations for Apple's IOSerialFamily classes
 * (com.apple.iokit.IOSerialFamily), matching its 26.7/25G342 DWARF layout.
 */
#ifndef XNULINUX_IOSERIALSYNC_H
#define XNULINUX_IOSERIALSYNC_H

#include <IOKit/IOService.h>

class IOSerialStreamSync;

/* State & event constants verified against macOS 27 IOSerialFamily */
enum {
	PD_RS232_S_DTR   = 0x00000002U,
	PD_RS232_S_RTS   = 0x00000004U,
	PD_RS232_S_CTS   = 0x00000020U,
	PD_RS232_S_CAR   = 0x00000040U,

	PD_S_RX_EVENT    = 0x00100000U,
	PD_S_RXQ_EMPTY   = 0x00400000U,
	PD_S_RX_ENABLE   = 0x01000000U,
	PD_S_TX_ENABLE   = 0x02000000U,
	PD_S_TXQ_EMPTY   = 0x04000000U,
	PD_S_TXQ_LOWAT   = 0x08000000U,
	PD_S_TX_BUSY     = 0x10000000U,
	PD_S_ACTIVE      = 0x40000000U,
	PD_S_ACQUIRED    = 0x80000000U,
};

class IOSerialDriverSync : public IOService {
	OSDeclareAbstractStructors(IOSerialDriverSync);

public:
	virtual IOReturn acquirePort(bool sleep, void *refCon) = 0;
	virtual IOReturn releasePort(void *refCon) = 0;
	virtual IOReturn setState(UInt32 state, UInt32 mask, void *refCon) = 0;
	virtual UInt32 getState(void *refCon) = 0;
	virtual IOReturn watchState(UInt32 *state, UInt32 mask, void *refCon) = 0;
	virtual UInt32 nextEvent(void *refCon) = 0;
	virtual IOReturn executeEvent(UInt32 event, UInt32 data, void *refCon) = 0;
	virtual IOReturn requestEvent(UInt32 event, UInt32 *data, void *refCon) = 0;
	virtual IOReturn enqueueEvent(UInt32 event, UInt32 data, bool sleep, void *refCon) = 0;
	virtual IOReturn dequeueEvent(UInt32 *event, UInt32 *data, bool sleep, void *refCon) = 0;
	virtual IOReturn enqueueData(UInt8 *buffer, UInt32 size, UInt32 *count, bool sleep, void *refCon) = 0;
	virtual IOReturn dequeueData(UInt8 *buffer, UInt32 size, UInt32 *count, UInt32 min, void *refCon) = 0;

	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 0);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 1);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 2);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 3);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 4);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 5);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 6);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 7);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 8);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 9);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 10);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 11);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 12);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 13);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 14);
	OSMetaClassDeclareReservedUnused(IOSerialDriverSync, 15);
};

class IOSerialStreamSync : public IOService {
	OSDeclareDefaultStructors(IOSerialStreamSync);

protected:
	IOSerialDriverSync *fProvider;
	void *fRefCon;

public:
	virtual IOReturn acquirePort(bool sleep);
	virtual IOReturn releasePort(void);
	virtual IOReturn setState(UInt32 state, UInt32 mask);
	virtual UInt32 getState(void);
	virtual IOReturn watchState(UInt32 *state, UInt32 mask);
	virtual UInt32 nextEvent(void);
	virtual IOReturn executeEvent(UInt32 event, UInt32 data);
	virtual IOReturn requestEvent(UInt32 event, UInt32 *data);
	virtual IOReturn enqueueEvent(UInt32 event, UInt32 data, bool sleep);
	virtual IOReturn dequeueEvent(UInt32 *event, UInt32 *data, bool sleep);
	virtual IOReturn enqueueData(UInt8 *buffer, UInt32 size, UInt32 *count, bool sleep);
	virtual IOReturn dequeueData(UInt8 *buffer, UInt32 size, UInt32 *count, UInt32 min);

	virtual bool init(OSDictionary *dictionary = nullptr, void *refCon = nullptr);
	virtual void *getRefCon(void) const;

	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 0);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 1);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 2);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 3);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 4);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 5);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 6);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 7);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 8);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 9);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 10);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 11);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 12);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 13);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 14);
	OSMetaClassDeclareReservedUnused(IOSerialStreamSync, 15);
};

#endif
