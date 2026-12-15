// SPDX-License-Identifier: APSL-2.0
#pragma once
#undef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 0

#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelSurfaceConnect.h>

class IOAccelEvent;
class IOAccelResource2;
class IOAccelSysMemory;
class IOService;
class IOMemoryDescriptor;
class IOMemoryMap;
class OSSet;
enum eLockType : unsigned int;

// The WindowServer's type-0 surface client supplies backing as a task virtual
// range. XnuCpuMetal keeps the largest current surface mapped for scanout.
struct XnuIntelSurfaceBacking {
	uint32_t windowID;
	uint32_t mode;
	uint32_t rowBytes;
	uint64_t length;
	IOAccelBounds bounds;
	uint32_t rectCount;
	IOAccelBounds rects[256];
};

extern "C" bool xnuCpuMetalSetUserSurface(IOService *, const XnuIntelSurfaceBacking *,
	IOMemoryDescriptor *, IOMemoryMap *);
extern "C" void xnuCpuMetalRemoveUserSurface(IOService *, uint32_t windowID);

// Private IOAcceleratorFamily2 ABI used by type kIOAccelSurfaceClientType.
// The class layout and virtual order match the macOS 26.1 family interface.
class IOAccelSurface : public IOUserClient {
	OSDeclareAbstractStructors(IOAccelSurface)
public:
	IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override;
	virtual bool copyFromBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *,
	    IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int) = 0;
	virtual bool copyToBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *,
	    IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int) = 0;
	virtual void submitSwapCopy(IOAccelEvent *, IOAccelResource2 *, IOAccelResource2 *) = 0;
	virtual void surfaceStart();
	virtual void surfaceStop();
	virtual bool isSurfaceSizeSupported(short, short);
	virtual void shapeSurface(unsigned int, unsigned short, unsigned short) = 0;
	virtual UInt32 getDirtyBufferBitsFromPrivateModeBits(unsigned long long) = 0;
	virtual void orphanClientMappings(OSSet *);
	virtual void _RESERVEDIOAccelSurface0();
	virtual void _RESERVEDIOAccelSurface1();
	virtual void _RESERVEDIOAccelSurface2();
	virtual void _RESERVEDIOAccelSurface3();
	virtual void _RESERVEDIOAccelSurface4();
	virtual void _RESERVEDIOAccelSurface5();
	virtual void update_shape();
	virtual void prune_buffers();
	virtual void reset_req_bits();
	virtual void set_scaling(unsigned int, IOAccelSurfaceScaling *);
	virtual void add_context_to_list(class IOAccelContext2 *);
	virtual void remove_context_from_list(class IOAccelContext2 *);
	virtual void set_id_mode(unsigned int, unsigned int);
	virtual void set_shape(eIOAccelSurfaceShapeBits, unsigned int, IOAccelDeviceRegion *, unsigned long long);
	virtual void set_shape_backing_length_ext(eIOAccelSurfaceShapeBits, unsigned int, unsigned long long,
	    unsigned int, unsigned long long, IOAccelDeviceRegion *, unsigned long long);
	virtual void surface_lock_options(eLockType, unsigned int, IOAccelSurfaceInformation *, unsigned long long);
	virtual void surface_unlock_options(eLockType, unsigned int);
	virtual void surface_control_with_lock(unsigned int, unsigned int, unsigned int *);

private:
	UInt8 fFamilyStorage[0x1338 - sizeof(IOUserClient)];
};
static_assert(sizeof(IOAccelSurface) == 0x1338, "IOAccelSurface ABI size mismatch");

// This hosted implementation provides the public surface user-client dispatch.
// It has no IOAccelResource2 backing of its own, so resource copies remain unsupported.
class XnuIntelSurfaceClient : public IOAccelSurface {
	OSDeclareDefaultStructors(XnuIntelSurfaceClient)
public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
	bool start(IOService *provider) override;
	IOReturn clientClose() override;
	void free() override;
	IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override;
	bool copyFromBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *,
	    IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int) override;
	bool copyToBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *,
	    IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int) override;
	void submitSwapCopy(IOAccelEvent *, IOAccelResource2 *, IOAccelResource2 *) override;
	void shapeSurface(unsigned int, unsigned short, unsigned short) override;
	UInt32 getDirtyBufferBitsFromPrivateModeBits(unsigned long long) override;
	void set_id_mode(unsigned int, unsigned int) override;

private:
	task_t fTask = nullptr;
	IOService *fProvider = nullptr;
	uint32_t fWindowID = 0;
	uint32_t fMode = 0;
};
