// SPDX-License-Identifier: APSL-2.0
#include "XnuIntelSurfaceClient.h"

OSDefineMetaClassAndStructors(XnuIntelSurfaceClient, IOAccelSurface)

extern "C" task_t kernel_task;

static volatile SInt32 gSurfaceMethodLogCount = 0;

bool XnuIntelSurfaceClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
	fTask = owningTask;
	return true;
}

bool XnuIntelSurfaceClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) return false;
	fProvider = provider;
	return true;
}

IOReturn XnuIntelSurfaceClient::clientClose()
{
	if (fProvider && fWindowID) xnuCpuMetalRemoveUserSurface(fProvider, fWindowID);
	if (!isInactive()) terminate();
	return IOUserClient::clientClose();
}

void XnuIntelSurfaceClient::free()
{
	if (fProvider && fWindowID) xnuCpuMetalRemoveUserSurface(fProvider, fWindowID);
	fProvider = nullptr;
	fTask = nullptr;
	IOUserClient::free();
}

IOReturn XnuIntelSurfaceClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	IOReturn ret;
	if (selector == kIOAccelSurfaceSetIDMode) {
		if (!args || args->scalarInputCount < 2 || !args->scalarInput) {
			ret = kIOReturnBadArgument;
		} else {
			fWindowID = (uint32_t)args->scalarInput[0];
			fMode = (uint32_t)args->scalarInput[1];
			ret = kIOReturnSuccess;
		}
	} else if (selector == kIOAccelSurfaceSetShapeBackingAndLength) {
		// WindowServer passes this surface's task virtual address, stride, length,
		// and visible device region. Keep the backing mapped so the software display
		// pipe can copy the compositor's pixels into the host framebuffer.
		if (!args || args->scalarInputCount < 5 || !args->scalarInput ||
		    !args->structureInput || args->structureInputSize < sizeof(IOAccelDeviceRegion)) {
			ret = kIOReturnBadArgument;
		} else {
			const auto *region = static_cast<const IOAccelDeviceRegion *>(args->structureInput);
			const size_t baseSize = sizeof(IOAccelDeviceRegion);
			const size_t extraRects = args->structureInputSize - baseSize;
			const uint64_t address = args->scalarInput[2];
			const uint64_t rowBytes = args->scalarInput[3];
			const uint64_t length = args->scalarInput[4];
			const uint32_t depth = fMode & 0x0fu;
			const uint32_t bytesPerPixel = depth == 3 ? 2 : 4;
			const uint64_t minRow = region->bounds.w > 0
			    ? (uint64_t)(uint16_t)region->bounds.w * bytesPerPixel : UINT64_MAX;
			const bool regionValid = region->num_rects <= extraRects / sizeof(IOAccelBounds);
			const uint32_t maxRects = sizeof(XnuIntelSurfaceBacking::rects) / sizeof(IOAccelBounds);
			const bool shapeValid = region->bounds.w > 0 && region->bounds.h > 0 &&
			    rowBytes >= minRow && rowBytes <= 256ULL * 1024 * 1024 &&
			    length >= rowBytes * (uint64_t)(uint16_t)region->bounds.h &&
			    length <= 512ULL * 1024 * 1024;
			if (!regionValid || !shapeValid || !address || !fTask || !fProvider) {
				ret = kIOReturnBadArgument;
			} else if (region->num_rects > maxRects || args->scalarInput[1] != 0 ||
			    (depth != 4 && depth != 10)) {
				// This surface shim drives one scanout head and copies four-byte pixels.
				ret = kIOReturnUnsupported;
			} else {
				IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(
				    (mach_vm_address_t)address, (mach_vm_size_t)length, kIODirectionIn, fTask);
				if (!memory) {
					ret = kIOReturnNoMemory;
				} else if (memory->prepare() != kIOReturnSuccess) {
					memory->release();
					ret = kIOReturnNotReadable;
				} else {
					IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0,
					    kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
					if (!map) {
						memory->complete();
						memory->release();
						ret = kIOReturnNoMemory;
					} else {
						XnuIntelSurfaceBacking backing {};
						backing.windowID = fWindowID;
						backing.mode = fMode;
						backing.rowBytes = (uint32_t)rowBytes;
						backing.length = length;
						backing.bounds = region->bounds;
						backing.rectCount = region->num_rects;
						if (backing.rectCount) {
							memcpy(backing.rects, region->rect,
							    backing.rectCount * sizeof(IOAccelBounds));
						}
						if (xnuCpuMetalSetUserSurface(fProvider, &backing, memory, map)) {
							// The accelerator owns these references and the prepared descriptor.
							ret = kIOReturnSuccess;
						} else {
						map->release();
						memory->complete();
						memory->release();
						ret = kIOReturnNotAttached;
					}
					}
				}
			}
			if (OSIncrementAtomic(&gSurfaceMethodLogCount) <= 128) {
				IOLog("xnucpumetal: surface backing id=%u mode=0x%x fb=%llu addr=0x%llx row=%llu len=%llu "
				    "bounds=%d,%d %dx%d rects=%u -> 0x%x\n",
				    fWindowID, fMode, (unsigned long long)args->scalarInput[1],
				    (unsigned long long)address, (unsigned long long)rowBytes, (unsigned long long)length,
				    (int)region->bounds.x, (int)region->bounds.y, (int)region->bounds.w, (int)region->bounds.h,
				    (unsigned)region->num_rects, (unsigned)ret);
			}
		}
	} else {
		ret = IOAccelSurface::externalMethod(selector, args, dispatch, target, reference);
	}
	if (OSIncrementAtomic(&gSurfaceMethodLogCount) <= 128) {
		IOLog("xnucpumetal: surface selector=%u scalarIn=%u structIn=%llu -> 0x%x\n",
		    selector, args ? args->scalarInputCount : 0,
		    (unsigned long long)(args ? args->structureInputSize : 0), (unsigned)ret);
	}
	return ret;
}

bool XnuIntelSurfaceClient::copyFromBuffer(int, int, int, int, unsigned int, unsigned int,
    IOAccelEvent *, IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int)
{
	return false;
}

bool XnuIntelSurfaceClient::copyToBuffer(int, int, int, int, unsigned int, unsigned int,
    IOAccelEvent *, IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int)
{
	return false;
}

void XnuIntelSurfaceClient::submitSwapCopy(IOAccelEvent *, IOAccelResource2 *, IOAccelResource2 *)
{
}

void XnuIntelSurfaceClient::shapeSurface(unsigned int, unsigned short, unsigned short)
{
}

UInt32 XnuIntelSurfaceClient::getDirtyBufferBitsFromPrivateModeBits(unsigned long long)
{
	return 0;
}

void XnuIntelSurfaceClient::set_id_mode(unsigned int, unsigned int)
{
	// The family implementation expects private surface state initialized by its
	// accelerator factory. This hosted client has no such backing, so avoid the
	// base implementation's dereference of that missing state.
}
