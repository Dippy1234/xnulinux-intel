// SPDX-License-Identifier: APSL-2.0
// XnuDisk: the hosted macOS's internal disk, a block storage device whose blocks are a file on the Linux side.
//
// The file is a whole disk as macOS makes one: a GUID partition table and an APFS container (System and Data volumes),
// built on a macOS host with Apple's own tools (scripts/mk-macvm-disk.sh). IOStorageFamily's IOBlockStorageDriver takes
// this device, publishes its media, the GUID partition scheme finds the container partition and APFS mounts its volumes,
// as on a Mac's internal SSD. I/O goes through the host: xnu.ko disk=, LINUX64_CALL_DISK_RW and _SIZE in
// bsd/kern/linux64_host.c, through a bounce buffer (the host reads and writes the file in Linux context). A request waits in
// a queue for one of kWorkers threads, so its sender goes on meanwhile and several are served at once, as by an SSD.
// A write returns once it is in Linux's page cache; a flush (doSynchronize: DKIOCSYNCHRONIZE, which F_FULLFSYNC and the file
// systems' barriers come down to) has the host fsync the file, LINUX64_CALL_DISK_SYNC.
// IOBlockStorageDevice.h declares some of its virtual methods (doLockUnlockMedia, reportLockability,
// reportPollRequirements, doDiscard) only under TARGET_OS_OSX; the collection's IOStorageFamily is the macOS one, so
// without it this class's vtable is three slots short of the family's and the family's calls land on the wrong methods
// (a PAC failure at the first, reportRemovability, from IOBlockStorageDriver::handleStart).
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <kern/thread.h>

extern "C" uint64_t linux64_disk_size(void);
extern "C" long linux64_disk_rw(int write, void *buffer, unsigned long length, unsigned long offset);
extern "C" long linux64_disk_sync(void);

namespace {
constexpr UInt64 kBlockSize = 512;          // the partition table's LBA size as the host tools wrote it
constexpr IOByteCount kBounce = 1024 * 1024; // the largest piece one upcall moves
constexpr unsigned kWorkers = 8;             // (xnulinux_x86_host.h, disk_slots)
constexpr unsigned kRequests = 128;          // waiting or served; a sender of more waits for a free one

struct DiskRequest {
    DiskRequest *next;
    IOMemoryDescriptor *buffer;              // retained, prepared
    UInt64 offset;
    IOByteCount total;
    bool write;
    IOStorageCompletion completion;
};
}

class XnuDisk : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(XnuDisk)
    UInt64 fBlocks = 0, fBlockSize = kBlockSize;
    IOLock *fLock = nullptr;                 // the two lists
    DiskRequest *fRequests = nullptr, *fFree = nullptr, *fFirst = nullptr, *fLast = nullptr;
    uint8_t *fBounce[kWorkers] = {};
    SInt32 fWorkersUp = 0;
    char fVendor[8] = "Apple", fProduct[24] = "xnulinux Disk", fRevision[8] = "1.0", fInfo[4] = "";

public:
    bool start(IOService *provider) override;
    static void publishAfterBSD(void *self, wait_result_t);
    static void worker(void *self, wait_result_t);
    void serve(DiskRequest *, uint8_t *bounce);
    void free() override;
    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 max) const override
    {
        if (capacities && max)
            capacities[0] = fBlocks * fBlockSize;
        return 1;
    }
    char *getVendorString() override { return fVendor; }
    char *getProductString() override { return fProduct; }
    char *getRevisionString() override { return fRevision; }
    char *getAdditionalDeviceInfoString() override { return fInfo; }
    IOReturn reportBlockSize(UInt64 *size) override { *size = fBlockSize; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *ejectable) override { *ejectable = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *block) override { *block = fBlocks - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override
    {
        *present = true;
        if (changed)
            *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *removable) override { *removable = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *protect) override { *protect = false; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *enabled) override { *enabled = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnSuccess; }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override;
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks, IOStorageAttributes *attributes,
                              IOStorageCompletion *completion) override;
};

OSDefineMetaClassAndStructors(XnuDisk, IOBlockStorageDevice)

bool XnuDisk::start(IOService *provider)
{
    UInt64 bytes = linux64_disk_size();
    if (bytes < 2 * 4096 || !IOBlockStorageDevice::start(provider))
        return false;
    fLock = IOLockAlloc();
    fRequests = IONewZero(DiskRequest, kRequests);
    if (!fLock || !fRequests)
        return false;
    for (unsigned i = 0; i < kRequests; i++) {
        fRequests[i].next = fFree;
        fFree = &fRequests[i];
    }
    for (unsigned i = 0; i < kWorkers; i++)
        if (!(fBounce[i] = (uint8_t *)IOMallocData(kBounce)))
            return false;
    // ... or 4096, when the GPT header (LBA 1) is at byte 4096 and not at 512
    uint8_t *head = fBounce[0];
    if (linux64_disk_rw(0, head, 8, 4096) == 8 && !memcmp(head, "EFI PART", 8) &&
        !(linux64_disk_rw(0, head, 8, 512) == 8 && !memcmp(head, "EFI PART", 8)))
        fBlockSize = 4096;
    fBlocks = bytes / fBlockSize;
    /*
     * An internal PCI Express disk, as a Mac's own SSD: APFS and the system treat the container on it as the boot
     * disk's. Not "Virtual Interface": APFS then calls the container virtual (nx_is_virtual, which its device-info
     * fsctl reports), and launchd's libignition takes a root on a virtual device for a disk-image boot (its
     * "disk image" boot spec), which looks for the shared cache on the root volume and grafts no OS cryptex.
     * And solid state, as that SSD and the Linux file under this disk are: without "Medium Type" DKIOCISSOLIDSTATE says
     * rotational, and XNU throttles low-priority I/O with a hard disk's periods (40/85/200 ms against 5/15/25), which
     * in a boot full of background daemons kept dozens of threads in throttle_lowpri_io.
     */
    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSDictionary *device = OSDictionary::withCapacity(3);
    if (protocol && device) {
        OSString *interconnect = OSString::withCString(kIOPropertyPhysicalInterconnectTypePCIExpress);
        OSString *internal = OSString::withCString(kIOPropertyInternalKey);
        OSString *product = OSString::withCString(fProduct);
        OSString *vendor = OSString::withCString(fVendor);
        OSString *medium = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
        protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, interconnect);
        protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, internal);
        device->setObject(kIOPropertyProductNameKey, product);
        device->setObject(kIOPropertyVendorNameKey, vendor);
        device->setObject(kIOPropertyMediumTypeKey, medium);
        setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
        setProperty(kIOPropertyDeviceCharacteristicsKey, device);
        OSSafeReleaseNULL(interconnect);
        OSSafeReleaseNULL(internal);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(vendor);
        OSSafeReleaseNULL(medium);
    }
    OSSafeReleaseNULL(protocol);
    OSSafeReleaseNULL(device);
    /*
     * The disk is published once the IOBSD resource is (bsd_init's IOKitBSDInit publishes it, then waits for the root
     * disk). Published earlier, it can deadlock the boot: APFS starts the first container's volumes holding its lock and
     * waits there for IOBSD on IOResources, while IOResources' own matching (re-run when IOBSD is published) probes
     * an APFS personality that needs that lock; the main container is never probed and bsd_init waits for its root
     * volume forever (often, on one CPU). A Mac's internal disk sits under its PCIe controller and
     * appears in its own time; ours hangs off IOResources and appears at once.
     */
    thread_t thread;
    for (unsigned i = 0; i < kWorkers; i++) {       // they never end, nor does this object
        retain();
        if (kernel_thread_start(&XnuDisk::worker, this, &thread) != KERN_SUCCESS) {
            release();
            if (i == 0)
                return false;
            break;
        }
        thread_deallocate(thread);
    }
    retain();
    if (kernel_thread_start(&XnuDisk::publishAfterBSD, this, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        release();
        registerService();
    }
    IOLog("XnuDisk: %llu blocks of %llu bytes (%llu MB)\n", fBlocks, fBlockSize, bytes >> 20);
    return true;
}

void XnuDisk::publishAfterBSD(void *arg, wait_result_t)
{
    XnuDisk *self = (XnuDisk *)arg;
    OSDictionary *match = IOService::resourceMatching("IOBSD");
    IOService *bsd = match ? IOService::waitForMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    OSSafeReleaseNULL(bsd);
    self->registerService();
    IOLog("XnuDisk: published after IOBSD\n");
    self->release();
    thread_terminate(current_thread());
}

void XnuDisk::free()
{
    for (uint8_t *bounce : fBounce)
        if (bounce)
            IOFreeData(bounce, kBounce);
    if (fRequests)
        IODelete(fRequests, DiskRequest, kRequests);
    if (fLock)
        IOLockFree(fLock);
    IOBlockStorageDevice::free();
}

IOReturn XnuDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks, IOStorageAttributes *,
                                   IOStorageCompletion *completion)
{
    if (!buffer || block + nblks > fBlocks)
        return kIOReturnBadArgument;
    IOReturn status = buffer->prepare();
    if (status != kIOReturnSuccess) {
        IOStorage::complete(completion, status, 0);
        return kIOReturnSuccess;
    }
    buffer->retain();
    IOLockLock(fLock);
    while (!fFree)
        IOLockSleep(fLock, &fFree, THREAD_UNINT);
    DiskRequest *request = fFree;
    fFree = request->next;
    request->next = nullptr;
    request->buffer = buffer;
    request->offset = block * fBlockSize;
    request->total = nblks * fBlockSize;
    request->write = buffer->getDirection() == kIODirectionOut;
    request->completion = completion ? *completion : IOStorageCompletion {};
    if (fLast)
        fLast->next = request;
    else
        fFirst = request;
    fLast = request;
    IOLockWakeup(fLock, &fFirst, true);
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

void XnuDisk::worker(void *arg, wait_result_t)
{
    XnuDisk *self = (XnuDisk *)arg;
    uint8_t *bounce = self->fBounce[OSIncrementAtomic(&self->fWorkersUp)];

    for (;;) {
        IOLockLock(self->fLock);
        while (!self->fFirst)
            IOLockSleep(self->fLock, &self->fFirst, THREAD_UNINT);
        DiskRequest *request = self->fFirst;
        self->fFirst = request->next;
        if (!self->fFirst)
            self->fLast = nullptr;
        IOLockUnlock(self->fLock);
        self->serve(request, bounce);
    }
}

void XnuDisk::serve(DiskRequest *request, uint8_t *bounce)
{
    IOMemoryDescriptor *buffer = request->buffer;
    IOByteCount total = request->total, done = 0;
    IOReturn status = kIOReturnSuccess;

    while (done < total) {
        IOByteCount piece = total - done < kBounce ? total - done : kBounce;
        if (request->write && buffer->readBytes(done, bounce, piece) != piece) {
            status = kIOReturnIOError;
            break;
        }
        long moved = linux64_disk_rw(request->write, bounce, piece, request->offset + done);
        if (moved != (long)piece) {
            IOLog("XnuDisk: %s of %llu bytes at %llu failed (%ld)\n", request->write ? "write" : "read", (UInt64)piece,
                  request->offset + done, moved);
            status = kIOReturnIOError;
            break;
        }
        if (!request->write && buffer->writeBytes(done, bounce, piece) != piece) {
            status = kIOReturnIOError;
            break;
        }
        done += piece;
    }
    buffer->complete();
    buffer->release();
    IOStorageCompletion completion = request->completion;
    IOLockLock(fLock);
    request->next = fFree;
    fFree = request;
    IOLockWakeup(fLock, &fFree, true);
    IOLockUnlock(fLock);
    IOStorage::complete(&completion, status, done);
}

// The whole file to stable storage, whatever range was asked (an fsync has no smaller unit). No lock: the bounce buffer is
// not used, and reads and writes may go on meanwhile.
IOReturn XnuDisk::doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions)
{
    long status = linux64_disk_sync();
    if (status == 0)
        return kIOReturnSuccess;
    IOLog("XnuDisk: the host could not flush the disk (%ld)\n", status);
    return kIOReturnIOError;
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
