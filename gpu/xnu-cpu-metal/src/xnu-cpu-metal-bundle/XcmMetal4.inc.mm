// SPDX-License-Identifier: GPL-2.0-or-later
// Metal 4's command model (MTL4CommandQueue, MTL4CommandBuffer, argument tables, MTL4Compiler, residency sets) over this
// plugin's Metal 3 objects. Part of XnuCpuMetalPlugin.mm, which includes it.
//
// What is different here from a driver of Metal 4's own:
// - Metal 4 orders nothing by itself, and leaves that to barriers. The bridge orders every use of a tracked resource, as
//   Metal 3 does, which is more than Metal 4 asks; its barriers order the untracked ones, through one fence (gM4Barrier).
// - A Metal 4 command buffer has no queue until it is committed, and a Metal 3 one is made by its queue: all of them are
//   of one queue (xcm4Queue). What a Metal 4 queue waits for before its next commits is waited for on the CPU, so that
//   one queue's wait does not hold another's work, which may be what it waits for.
// - What has no counterpart (ray tracing, mesh and tile stages, indirect command buffers, tensors, counter heaps) fails
//   its command buffer, with the reason in the commit's feedback. Nothing is left out silently.

/* ======================== Resources by GPU address and resource ID ======================== */

// Only what was asked for its address or ID is here: nothing for the programs that never ask.
static std::mutex gM4ObjectsLock;
static std::map<uint64_t, __weak id> gM4Buffers;                    // by GPU address
static std::unordered_map<uint64_t, __weak id> gM4Textures, gM4Samplers, gM4Tensors;    // by MTLResourceID

static void xcm4NoteObject(id object, uint64_t key) {
    if (!key) return;
    std::lock_guard<std::mutex> lk(gM4ObjectsLock);
    if ([object isKindOfClass:[XcmBuffer class]]) gM4Buffers[key] = object;
    else if ([object isKindOfClass:[XcmTexture class]]) gM4Textures[key] = object;
    else if ([object isKindOfClass:[XcmSampler class]]) gM4Samplers[key] = object;
    else gM4Tensors[key] = object;
}
// From the object's dealloc, before its handle goes: the address may be another's right after.
static void xcm4ForgetBuffer(uint64_t key) { std::lock_guard<std::mutex> lk(gM4ObjectsLock); gM4Buffers.erase(key); }
static void xcm4ForgetTexture(uint64_t key) { std::lock_guard<std::mutex> lk(gM4ObjectsLock); gM4Textures.erase(key); }
static void xcm4ForgetSampler(uint64_t key) { std::lock_guard<std::mutex> lk(gM4ObjectsLock); gM4Samplers.erase(key); }
static void xcm4ForgetTensor(uint64_t key) { std::lock_guard<std::mutex> lk(gM4ObjectsLock); gM4Tensors.erase(key); }

static XcmBuffer *xcm4BufferAt(uint64_t address, uint64_t *offset) {
    std::lock_guard<std::mutex> lk(gM4ObjectsLock);
    auto it = gM4Buffers.upper_bound(address);
    if (it == gM4Buffers.begin()) return nil;
    --it;
    XcmBuffer *b = it->second;
    if (!b || address - it->first >= b->_length) return nil;
    *offset = address - it->first;
    return b;
}
static id xcm4ObjectFor(std::unordered_map<uint64_t, __weak id> &objects, uint64_t key) {
    std::lock_guard<std::mutex> lk(gM4ObjectsLock);
    auto it = objects.find(key);
    return it == objects.end() ? nil : it->second;
}

static NSError *xcm4Error(NSString *text) {
    return [NSError errorWithDomain:MTL4CommandQueueErrorDomain code:MTL4CommandQueueErrorInternal
                           userInfo:@{NSLocalizedDescriptionKey: text}];
}

// The queue of every Metal 4 command buffer, and the fence of the barriers between encoders (per device).
static XcmQueue *xcm4Queue(id device) {
    XcmDeviceState *st = xcmState(device);
    return st ? st->m4Queue : nil;
}
static id<MTLFence> xcm4Barrier(id device) {
    XcmDeviceState *st = xcmState(device);
    return st ? st->m4Barrier : nil;
}
static void xcm4Open(id device) {
    XcmDeviceState *st = xcmState(device);
    if (!st) return;
    std::lock_guard<std::mutex> lk(st->m4OpenLock);
    if (st->m4Queue) return;
    Xm2vDevice *xd = xcmDeviceHandle(device);
    Xm2vQueue *q = xd ? xm2v_queue_new(xd) : nullptr;
    // Metal 4 has no limit of command buffers in flight
    if (q) st->m4Queue = [[XcmQueue alloc] initWithHandle:q device:device maxCommandBuffers:65536];
    st->m4Barrier = [(id<MTLDevice>)device newFence];
}

/* ======================== Residency sets ======================== */

// All memory is resident here. What a set tells is which resources a shader may reach through an address or ID that no
// binding names, and each encoder names them to the bridge.
@interface Xcm4ResidencySet : XcmObject {
@public
    id _device;
    NSMutableOrderedSet *_next;     // as edited
    NSArray *_now;                  // as committed
}
@end
@implementation Xcm4ResidencySet
- (id<MTLDevice>)device { return _device; }
- (uint64_t)allocatedSize {
    uint64_t n = 0;
    for (id a in self.allAllocations) n += [a allocatedSize];
    return n;
}
- (void)requestResidency {}
- (void)endResidency {}
- (void)addAllocation:(id)a { if (a) @synchronized(self) { [_next addObject:a]; } }
- (void)addAllocations:(const id *)a count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self addAllocation:a[i]]; }
- (void)removeAllocation:(id)a { if (a) @synchronized(self) { [_next removeObject:a]; } }
- (void)removeAllocations:(const id *)a count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self removeAllocation:a[i]]; }
- (void)removeAllAllocations { @synchronized(self) { [_next removeAllObjects]; } }
- (BOOL)containsAllocation:(id)a { @synchronized(self) { return [_next containsObject:a]; } }
- (NSArray *)allAllocations { @synchronized(self) { return _next.array.copy; } }
- (NSUInteger)allocationCount { @synchronized(self) { return _next.count; } }
- (void)commit { @synchronized(self) { _now = _next.array.copy; } }
- (NSArray *)committed { @synchronized(self) { return _now; } }
@end

// The sets of the queues: a command buffer is encoded before its queue is known, so each has every queue's (per device).
static std::mutex gM4SetsLock;

static void xcm4EachResident(id device, NSArray *ownSets, void (^use)(id<MTLResource>)) {
    NSMutableOrderedSet *sets = [NSMutableOrderedSet orderedSetWithArray:ownSets];
    {
        std::lock_guard<std::mutex> lk(gM4SetsLock);
        XcmDeviceState *st = xcmState(device);
        if (st && st->m4QueueSets) {
            for (id s in st->m4QueueSets) [sets addObject:s];
        }
    }
    for (Xcm4ResidencySet *s in sets) {
        for (id a in [s committed])
            if ([a isKindOfClass:[XcmBuffer class]] || [a isKindOfClass:[XcmTexture class]]) use(a);
    }
}

/* ======================== Counter heaps & Tensors ======================== */

@interface Xcm4CounterHeap : XcmObject {
@public
    id _device;
    MTL4CounterHeapType _type;
    NSUInteger _count;
    XcmBuffer *_buf;
}
- (void)writeNowAtIndex:(NSUInteger)index;
@end
@implementation Xcm4CounterHeap
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)count { return _count; }
- (MTL4CounterHeapType)type { return _type; }
- (void)writeNowAtIndex:(NSUInteger)index {
    if (index >= _count || !_buf) return;
    uint64_t *p = (uint64_t *)[_buf contents];
    if (p) p[index] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
- (void)invalidateCounterRange:(NSRange)range {
    if (!_buf || range.location > _count || range.length > _count - range.location) return;
    uint64_t *p = (uint64_t *)[_buf contents];
    if (p) memset(p + range.location, 0, range.length * sizeof(uint64_t));
}
- (NSData *)resolveCounterRange:(NSRange)range {
    if (!_buf || range.location > _count || range.length > _count - range.location) return nil;
    uint64_t *p = (uint64_t *)[_buf contents];
    if (!p) return nil;
    return [NSData dataWithBytes:p + range.location length:range.length * sizeof(uint64_t)];
}
@end

static NSUInteger xcm4TensorElementBytes(MTLTensorDataType dt) {
    switch (dt) {
        case MTLTensorDataTypeFloat32:
        case MTLTensorDataTypeInt32:
        case MTLTensorDataTypeUInt32: return 4;
        case MTLTensorDataTypeFloat16:
        case MTLTensorDataTypeBFloat16:
        case MTLTensorDataTypeInt16:
        case MTLTensorDataTypeUInt16: return 2;
        case MTLTensorDataTypeInt8:
        case MTLTensorDataTypeUInt8: return 1;
        default: return 0;
    }
}

static BOOL xcm4TensorLayout(MTLTensorDescriptor *d, std::vector<NSInteger> &dims, std::vector<NSInteger> &strides,
                             NSUInteger &elemBytes, NSUInteger &byteSize, NSUInteger &align, NSString **why) {
    elemBytes = xcm4TensorElementBytes(d.dataType);
    if (!elemBytes) { if (why) *why = @"unsupported tensor data type"; return NO; }
    MTLTensorExtents *ext = d.dimensions;
    NSUInteger rank = ext ? ext.rank : 0;
    if (rank > MTL_TENSOR_MAX_RANK) { if (why) *why = @"tensor rank exceeds maximum"; return NO; }
    dims.resize(rank);
    for (NSUInteger i = 0; i < rank; i++) {
        NSInteger v = [ext extentAtDimensionIndex:i];
        if (v <= 0) { if (why) *why = @"tensor dimension must be positive"; return NO; }
        dims[i] = v;
    }
    align = (d.usage & MTLTensorUsageMachineLearning) ? 64 : MAX(elemBytes, (NSUInteger)16);
    strides.resize(rank);
    if (d.strides) {
        if (d.strides.rank != rank) { if (why) *why = @"tensor strides rank does not match dimensions"; return NO; }
        for (NSUInteger i = 0; i < rank; i++) {
            NSInteger s = [d.strides extentAtDimensionIndex:i];
            if (s <= 0) { if (why) *why = @"tensor stride must be positive"; return NO; }
            if (i == 0 && s < 1) { if (why) *why = @"first tensor stride must be >= 1"; return NO; }
            if (i > 0 && s < strides[i - 1] * dims[i - 1]) { if (why) *why = @"tensor strides overlap"; return NO; }
            strides[i] = s;
        }
    } else if (rank > 0) {
        strides[0] = 1;
        for (NSUInteger i = 1; i < rank; i++) {
            NSInteger s = strides[i - 1] * dims[i - 1];
            if (i == 1 && (d.usage & MTLTensorUsageMachineLearning)) {
                NSInteger a = (NSInteger)((64 + elemBytes - 1) / elemBytes);
                s = ((s + a - 1) / a) * a;
            }
            strides[i] = s;
        }
    }
    if (rank == 0) {
        byteSize = elemBytes;
    } else {
        uint64_t elems = 1;
        for (NSUInteger i = 0; i < rank; i++) elems += (uint64_t)(dims[i] - 1) * (uint64_t)strides[i];
        byteSize = (NSUInteger)(elems * elemBytes);
    }
    return YES;
}

@interface Xcm4Tensor : XcmObject {
@public
    id _device;
    XcmBuffer *_backing;         // always non-nil; holds the tensor bytes
    XcmBuffer *_exposedBuffer;   // non-nil only when created from a caller's MTLBuffer
    NSUInteger _bufferOffset;
    MTLTensorExtents *_dimensions;
    MTLTensorExtents *_strides;
    MTLTensorDataType _dataType;
    MTLTensorUsage _usage;
    MTLResourceOptions _options;
    MTLPurgeableState _purgeable;
    std::vector<NSInteger> _dimsVec, _stridesVec;
    NSUInteger _elemBytes, _byteSize;
    uint64_t _resourceID;
}
@end
@implementation Xcm4Tensor
- (void)dealloc {
    if (_resourceID) xcm4ForgetTensor(_resourceID);
}
- (id<MTLDevice>)device { return _device; }
- (id<MTLBuffer>)buffer { return (id<MTLBuffer>)_exposedBuffer; }
- (NSUInteger)bufferOffset { return _exposedBuffer ? _bufferOffset : 0; }
- (MTLTensorExtents *)dimensions { return _dimensions; }
- (MTLTensorExtents *)strides { return _exposedBuffer ? _strides : nil; }
- (MTLTensorDataType)dataType { return _dataType; }
- (MTLTensorUsage)usage { return _usage; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift); }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return _byteSize; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    MTLPurgeableState prev = _purgeable;
    if (state != MTLPurgeableStateKeepCurrent) _purgeable = state;
    return prev;
}
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
- (NSArray *)auxiliaryPlanes { return @[]; }
- (void)replaceSliceOrigin:(MTLTensorExtents *)sliceOrigin sliceDimensions:(MTLTensorExtents *)sliceDimensions
                     plane:(NSInteger)plane withBytes:(const void *)bytes strides:(MTLTensorExtents *)strides {
    (void)plane;
    [self replaceSliceOrigin:sliceOrigin sliceDimensions:sliceDimensions withBytes:bytes strides:strides];
}
- (void)getBytes:(void *)bytes strides:(MTLTensorExtents *)strides
 fromSliceOrigin:(MTLTensorExtents *)sliceOrigin sliceDimensions:(MTLTensorExtents *)sliceDimensions plane:(NSInteger)plane {
    (void)plane;
    [self getBytes:bytes strides:strides fromSliceOrigin:sliceOrigin sliceDimensions:sliceDimensions];
}
- (MTLResourceID)gpuResourceID {
    if (!_resourceID && _backing) {
        _resourceID = [_backing gpuAddress] + _bufferOffset;
        if (_resourceID) xcm4NoteObject(self, _resourceID);
    }
    return MTLResourceID{_resourceID};
}
static void xcm4TensorWalk(const std::vector<NSInteger> &sliceDims, const std::vector<NSInteger> &aStrides,
                           const std::vector<NSInteger> &bStrides, NSUInteger elemBytes,
                           uint64_t aBase, uint64_t bBase,
                           void (^span)(uint64_t aByteOff, uint64_t bByteOff, NSUInteger bytes)) {
    NSUInteger rank = sliceDims.size();
    if (rank == 0) { span(aBase, bBase, elemBytes); return; }
    std::vector<NSInteger> idx(rank, 0);
    bool contiguousInner = (aStrides[0] == 1 && bStrides[0] == 1);
    NSUInteger innerCount = contiguousInner ? (NSUInteger)sliceDims[0] : 1;
    NSUInteger outerStart = contiguousInner ? 1 : 0;
    for (;;) {
        uint64_t aOff = aBase, bOff = bBase;
        for (NSUInteger d = outerStart; d < rank; d++) {
            aOff += (uint64_t)idx[d] * (uint64_t)aStrides[d] * elemBytes;
            bOff += (uint64_t)idx[d] * (uint64_t)bStrides[d] * elemBytes;
        }
        span(aOff, bOff, innerCount * elemBytes);
        NSUInteger d = outerStart;
        while (d < rank) {
            idx[d]++;
            if (idx[d] < sliceDims[d]) break;
            idx[d] = 0;
            d++;
        }
        if (d >= rank) break;
    }
}
- (void)copySliceOrigin:(MTLTensorExtents *)origin sliceDimensions:(MTLTensorExtents *)sliceDims
                  bytes:(void *)bytes strides:(MTLTensorExtents *)extStrides writeToTensor:(BOOL)toTensor {
    uint8_t *base = (uint8_t *)[_backing contents];
    if (!base || !bytes) return;
    NSUInteger rank = _dimsVec.size();
    if ((origin && origin.rank != rank) || (sliceDims && sliceDims.rank != rank) || (extStrides && extStrides.rank != rank)) return;
    std::vector<NSInteger> sDims(rank), uStrides(rank);
    uint64_t tOff = _bufferOffset;
    for (NSUInteger i = 0; i < rank; i++) {
        NSInteger o = [origin extentAtDimensionIndex:i];
        NSInteger s = [sliceDims extentAtDimensionIndex:i];
        NSInteger st = [extStrides extentAtDimensionIndex:i];
        if (o < 0 || s <= 0 || o + s > _dimsVec[i] || st <= 0) return;
        sDims[i] = s;
        uStrides[i] = st;
        tOff += (uint64_t)o * (uint64_t)_stridesVec[i] * _elemBytes;
    }
    uint8_t *user = (uint8_t *)bytes;
    xcm4TensorWalk(sDims, _stridesVec, uStrides, _elemBytes, tOff, 0, ^(uint64_t tByte, uint64_t uByte, NSUInteger n) {
        if (toTensor) memcpy(base + tByte, user + uByte, n);
        else memcpy(user + uByte, base + tByte, n);
    });
}
- (void)replaceSliceOrigin:(MTLTensorExtents *)sliceOrigin sliceDimensions:(MTLTensorExtents *)sliceDimensions
                 withBytes:(const void *)bytes strides:(MTLTensorExtents *)strides {
    [self copySliceOrigin:sliceOrigin sliceDimensions:sliceDimensions bytes:(void *)bytes strides:strides writeToTensor:YES];
}
- (void)getBytes:(void *)bytes strides:(MTLTensorExtents *)strides
 fromSliceOrigin:(MTLTensorExtents *)sliceOrigin sliceDimensions:(MTLTensorExtents *)sliceDimensions {
    [self copySliceOrigin:sliceOrigin sliceDimensions:sliceDimensions bytes:bytes strides:strides writeToTensor:NO];
}
@end

static id xcm4MakeTensor(id device, XcmBuffer *fromBuffer, NSUInteger offset, MTLTensorDescriptor *d, NSError **error) NS_RETURNS_RETAINED;
static id xcm4MakeTensor(id device, XcmBuffer *fromBuffer, NSUInteger offset, MTLTensorDescriptor *d, NSError **error) {
    if (!d) {
        if (error) *error = [NSError errorWithDomain:MTLTensorDomain code:MTLTensorErrorInvalidDescriptor
                                            userInfo:@{NSLocalizedDescriptionKey: @"missing tensor descriptor"}];
        return nil;
    }
    std::vector<NSInteger> dims, strides;
    NSUInteger elemBytes = 0, byteSize = 0, align = 16;
    NSString *why = nil;
    if (!xcm4TensorLayout(d, dims, strides, elemBytes, byteSize, align, &why)) {
        if (error) *error = [NSError errorWithDomain:MTLTensorDomain code:MTLTensorErrorInvalidDescriptor
                                            userInfo:@{NSLocalizedDescriptionKey: why ?: @"invalid tensor descriptor"}];
        return nil;
    }
    XcmBuffer *backing = fromBuffer;
    if (fromBuffer) {
        if (offset > fromBuffer->_length || byteSize > fromBuffer->_length - offset) {
            if (error) *error = [NSError errorWithDomain:MTLTensorDomain code:MTLTensorErrorInvalidDescriptor
                                                userInfo:@{NSLocalizedDescriptionKey: @"tensor exceeds buffer length"}];
            return nil;
        }
    } else {
        backing = (XcmBuffer *)[(id<MTLDevice>)device newBufferWithLength:MAX(byteSize, (NSUInteger)16) options:MTLResourceStorageModeShared];
        if (!backing) {
            if (error) *error = [NSError errorWithDomain:MTLTensorDomain code:MTLTensorErrorInternalError
                                                userInfo:@{NSLocalizedDescriptionKey: @"failed to allocate tensor storage"}];
            return nil;
        }
    }
    Xcm4Tensor *t = [Xcm4Tensor new];
    t->_device = device;
    t->_backing = backing;
    t->_exposedBuffer = fromBuffer;
    t->_bufferOffset = fromBuffer ? offset : 0;
    t->_dimensions = [[MTLTensorExtents alloc] initWithRank:dims.size() values:dims.empty() ? nullptr : dims.data()];
    t->_strides = [[MTLTensorExtents alloc] initWithRank:strides.size() values:strides.empty() ? nullptr : strides.data()];
    t->_dimsVec = std::move(dims);
    t->_stridesVec = std::move(strides);
    t->_dataType = d.dataType;
    t->_usage = d.usage;
    t->_options = fromBuffer ? fromBuffer->_options : d.resourceOptions;
    t->_purgeable = MTLPurgeableStateNonVolatile;
    t->_elemBytes = elemBytes;
    t->_byteSize = byteSize;
    Protocol *p = objc_getProtocol("MTLTensor");
    if (p) class_addProtocol([Xcm4Tensor class], p);
    return t;
}

@implementation XcmBuffer (Xcm4Tensor)
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor offset:(NSUInteger)offset error:(NSError **)error {
    return xcm4MakeTensor(_device, self, offset, descriptor, error);
}
@end

/* ======================== Dynamic Libraries & Indirect Command Buffers ======================== */

@interface Xcm4DynamicLibrary : XcmObject {
@public
    id _device;
    Xm2vDynamicLibrary *_handle;
}
@end
@implementation Xcm4DynamicLibrary
- (void)dealloc { if (_handle) { xm2v_dynamic_library_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (NSString *)installName {
    if (!_handle) return @"";
    char buf[1024] = {};
    size_t n = xm2v_dynamic_library_install_name(_handle, buf, sizeof(buf));
    return n > 0 ? [NSString stringWithUTF8String:buf] : @"";
}
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
    if (!_handle || !url) { if (error) *error = xcm4Error(@"invalid dynamic library or URL"); return NO; }
    if (!xm2v_dynamic_library_serialize(_handle, url.fileSystemRepresentation)) {
        if (error) *error = xcm4Error([NSString stringWithFormat:@"serialize dynamic library: %s", xm2v_last_error() ?: "?"]);
        return NO;
    }
    return YES;
}
@end

@class Xcm4IndirectCommandBuffer;

@interface Xcm4IndirectComputeCommand : NSObject {
@public
    Xcm4IndirectCommandBuffer *_icb;
    NSUInteger _index;
}
@end

@interface Xcm4IndirectRenderCommand : NSObject {
@public
    Xcm4IndirectCommandBuffer *_icb;
    NSUInteger _index;
}
@end

@interface Xcm4IndirectCommandBuffer : XcmObject {
@public
    id _device;
    Xm2vIcb *_handle;
    MTLResourceOptions _options;
    MTLPurgeableState _purgeable;
}
@end

@implementation Xcm4IndirectComputeCommand
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipelineState {
    if ([(id)pipelineState isKindOfClass:[XcmComputePipeline class]])
        xm2v_icb_compute_set_pipeline(_icb->_handle, _index, ((XcmComputePipeline *)pipelineState)->_handle);
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    Xm2vBuffer *bh = [(id)buffer isKindOfClass:[XcmBuffer class]] ? ((XcmBuffer *)buffer)->_handle : nullptr;
    xm2v_icb_compute_set_buffer(_icb->_handle, _index, bh, offset, (uint32_t)index);
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    (void)stride;
    [self setKernelBuffer:buffer offset:offset atIndex:index];
}
- (void)concurrentDispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    xm2v_icb_compute_dispatch_threadgroups(_icb->_handle, _index,
        threadgroupsPerGrid.width, threadgroupsPerGrid.height, threadgroupsPerGrid.depth,
        threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth);
}
- (void)concurrentDispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    xm2v_icb_compute_dispatch_threads(_icb->_handle, _index,
        threadsPerGrid.width, threadsPerGrid.height, threadsPerGrid.depth,
        threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth);
}
- (void)setBarrier { xm2v_icb_compute_set_barrier(_icb->_handle, _index); }
- (void)clearBarrier { xm2v_icb_compute_clear_barrier(_icb->_handle, _index); }
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { (void)width; (void)height; }
- (void)reset { xm2v_icb_compute_reset(_icb->_handle, _index); }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    xm2v_icb_compute_set_tg_mem(_icb->_handle, _index, (uint32_t)length, (uint32_t)index);
}
- (void)setStageInRegion:(MTLRegion)region { (void)region; }
@end

@implementation Xcm4IndirectRenderCommand
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState {
    if ([(id)pipelineState isKindOfClass:[XcmRenderPipeline class]])
        xm2v_icb_render_set_pipeline(_icb->_handle, _index, ((XcmRenderPipeline *)pipelineState)->_handle);
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    Xm2vBuffer *bh = [(id)buffer isKindOfClass:[XcmBuffer class]] ? ((XcmBuffer *)buffer)->_handle : nullptr;
    xm2v_icb_render_set_vertex_buffer(_icb->_handle, _index, bh, offset, (uint32_t)index);
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    Xm2vBuffer *bh = [(id)buffer isKindOfClass:[XcmBuffer class]] ? ((XcmBuffer *)buffer)->_handle : nullptr;
    xm2v_icb_render_set_vertex_buffer_stride(_icb->_handle, _index, bh, offset, stride, (uint32_t)index);
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    Xm2vBuffer *bh = [(id)buffer isKindOfClass:[XcmBuffer class]] ? ((XcmBuffer *)buffer)->_handle : nullptr;
    xm2v_icb_render_set_fragment_buffer(_icb->_handle, _index, bh, offset, (uint32_t)index);
}
- (void)setObjectBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    Xm2vBuffer *bh = [(id)buffer isKindOfClass:[XcmBuffer class]] ? ((XcmBuffer *)buffer)->_handle : nullptr;
    xm2v_icb_render_set_object_buffer(_icb->_handle, _index, bh, offset, (uint32_t)index);
}
- (void)setMeshBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    Xm2vBuffer *bh = [(id)buffer isKindOfClass:[XcmBuffer class]] ? ((XcmBuffer *)buffer)->_handle : nullptr;
    xm2v_icb_render_set_mesh_buffer(_icb->_handle, _index, bh, offset, (uint32_t)index);
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { (void)length; (void)index; }
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance {
    xm2v_icb_render_draw_primitives(_icb->_handle, _index, primitiveType, vertexStart, vertexCount, instanceCount, baseInstance);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance {
    Xm2vBuffer *ib = [(id)indexBuffer isKindOfClass:[XcmBuffer class]] ? ((XcmBuffer *)indexBuffer)->_handle : nullptr;
    if (ib) xm2v_icb_render_draw_indexed_primitives(_icb->_handle, _index, primitiveType, indexCount, indexType, ib, indexBufferOffset, instanceCount, baseVertex, baseInstance);
}
- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
   threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    xm2v_icb_render_draw_mesh_threadgroups(_icb->_handle, _index,
        threadgroupsPerGrid.width, threadgroupsPerGrid.height, threadgroupsPerGrid.depth,
        threadsPerObjectThreadgroup.width, threadsPerObjectThreadgroup.height, threadsPerObjectThreadgroup.depth,
        threadsPerMeshThreadgroup.width, threadsPerMeshThreadgroup.height, threadsPerMeshThreadgroup.depth);
}
- (void)drawMeshThreads:(MTLSize)threadsPerGrid threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    xm2v_icb_render_draw_mesh_threads(_icb->_handle, _index,
        threadsPerGrid.width, threadsPerGrid.height, threadsPerGrid.depth,
        threadsPerObjectThreadgroup.width, threadsPerObjectThreadgroup.height, threadsPerObjectThreadgroup.depth,
        threadsPerMeshThreadgroup.width, threadsPerMeshThreadgroup.height, threadsPerMeshThreadgroup.depth);
}
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount
    patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
       instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance
tessellationFactorBuffer:(id<MTLBuffer>)buffer tessellationFactorBufferOffset:(NSUInteger)offset
tessellationFactorBufferInstanceStride:(NSUInteger)instanceStride {
    (void)numberOfPatchControlPoints; (void)patchStart; (void)patchCount; (void)patchIndexBuffer; (void)patchIndexBufferOffset;
    (void)instanceCount; (void)baseInstance; (void)buffer; (void)offset; (void)instanceStride;
}
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance
  tessellationFactorBuffer:(id<MTLBuffer>)buffer tessellationFactorBufferOffset:(NSUInteger)offset
tessellationFactorBufferInstanceStride:(NSUInteger)instanceStride {
    (void)numberOfPatchControlPoints; (void)patchStart; (void)patchCount; (void)patchIndexBuffer; (void)patchIndexBufferOffset;
    (void)controlPointIndexBuffer; (void)controlPointIndexBufferOffset; (void)instanceCount; (void)baseInstance;
    (void)buffer; (void)offset; (void)instanceStride;
}
- (void)reset { xm2v_icb_render_reset(_icb->_handle, _index); }
@end

@implementation Xcm4IndirectCommandBuffer
- (void)dealloc { if (_handle) { xm2v_icb_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)size { return _handle ? (NSUInteger)xm2v_icb_size(_handle) : 0; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{_handle ? xm2v_icb_gpu_resource_id(_handle) : 0}; }
- (void)resetWithRange:(NSRange)range { if (_handle) xm2v_icb_reset_range(_handle, range.location, range.length); }
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)commandIndex {
    Xcm4IndirectComputeCommand *c = [Xcm4IndirectComputeCommand new];
    c->_icb = self; c->_index = commandIndex;
    Protocol *p = objc_getProtocol("MTLIndirectComputeCommand");
    if (p) class_addProtocol([Xcm4IndirectComputeCommand class], p);
    return (id<MTLIndirectComputeCommand>)c;
}
- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)commandIndex {
    Xcm4IndirectRenderCommand *c = [Xcm4IndirectRenderCommand new];
    c->_icb = self; c->_index = commandIndex;
    Protocol *p = objc_getProtocol("MTLIndirectRenderCommand");
    if (p) class_addProtocol([Xcm4IndirectRenderCommand class], p);
    return (id<MTLIndirectRenderCommand>)c;
}
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift); }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return self.size * 256; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    MTLPurgeableState prev = _purgeable;
    if (state != MTLPurgeableStateKeepCurrent) _purgeable = state;
    return prev;
}
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity { (void)identity; return KERN_SUCCESS; }
@end

/* ======================== Argument tables ======================== */

@interface Xcm4ArgumentTable : XcmObject {
@public
    id _device;
    BOOL _supportStrides;
    std::vector<uint64_t> _buffers, _strides, _textures, _samplers;
    std::atomic<uint64_t> _edits;
}
@end
@implementation Xcm4ArgumentTable
- (id<MTLDevice>)device { return _device; }
- (void)set:(uint64_t)value in:(std::vector<uint64_t> &)v at:(NSUInteger)i {
    if (i >= v.size()) {
        NSLog(@"XnuCpuMetal: argument table %@: index %lu of %zu", self.label ?: @"", (unsigned long)i, v.size());
        return;
    }
    if (v[i] != value) { v[i] = value; _edits++; }
}
- (void)setAddress:(MTLGPUAddress)a atIndex:(NSUInteger)i {
    if (i >= _buffers.size()) { [self set:a in:_buffers at:i]; return; }
    if (_buffers[i] != a || _strides[i] != UINT64_MAX) { _buffers[i] = a; _strides[i] = UINT64_MAX; _edits++; }
}
- (void)setAddress:(MTLGPUAddress)a attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    if (i >= _buffers.size()) { [self set:a in:_buffers at:i]; return; }
    uint64_t s = _supportStrides ? (uint64_t)stride : UINT64_MAX;
    if (_buffers[i] != a || _strides[i] != s) { _buffers[i] = a; _strides[i] = s; _edits++; }
}
- (void)setResource:(MTLResourceID)r atBufferIndex:(NSUInteger)i {
    id obj = r._impl ? xcm4ObjectFor(gM4Tensors, r._impl) : nil;
    if ([obj isKindOfClass:[Xcm4Tensor class]]) {
        Xcm4Tensor *t = (Xcm4Tensor *)obj;
        [self setAddress:[t->_backing gpuAddress] + t->_bufferOffset atIndex:i];
        return;
    }
    uint64_t off = 0;
    if (r._impl && xcm4BufferAt(r._impl, &off)) {
        [self setAddress:r._impl atIndex:i];
        return;
    }
    NSLog(@"XnuCpuMetal: argument table %@: a resource in a buffer's place is not supported", self.label ?: @"");
}
- (void)setTexture:(MTLResourceID)r atIndex:(NSUInteger)i { [self set:r._impl in:_textures at:i]; }
- (void)setSamplerState:(MTLResourceID)r atIndex:(NSUInteger)i { [self set:r._impl in:_samplers at:i]; }
@end

// What an encoder's stage has bound, against the table it is to have bound at the next draw or dispatch
struct Xcm4Bound {
    Xcm4ArgumentTable *table = nil;
    uint64_t edits = 0;
    std::vector<uint64_t> buffers, strides, textures, samplers;
    void forget() { edits = ~0ull; buffers.clear(); strides.clear(); textures.clear(); samplers.clear(); }

    // Binds what changed. Nil, or what the table names that is not there.
    NSString *apply(void (^buffer)(XcmBuffer *, uint64_t, uint64_t, NSUInteger), void (^texture)(XcmTexture *, NSUInteger),
                    void (^sampler)(XcmSampler *, NSUInteger)) {
        if (!table || edits == table->_edits) return nil;
        edits = table->_edits;
        NSString *missing = nil;
        buffers.resize(table->_buffers.size());
        strides.resize(table->_strides.size(), UINT64_MAX);
        textures.resize(table->_textures.size());
        samplers.resize(table->_samplers.size());
        for (NSUInteger i = 0; i < buffers.size(); i++) {
            uint64_t a = table->_buffers[i], st = table->_strides[i], offset = 0;
            if (a == buffers[i] && st == strides[i]) continue;
            XcmBuffer *b = a ? xcm4BufferAt(a, &offset) : nil;
            if (a && !b) missing = [NSString stringWithFormat:@"no buffer at GPU address %#llx (index %lu)", a, (unsigned long)i];
            buffer(b, offset, st, i);
            buffers[i] = a;
            strides[i] = st;
        }
        for (NSUInteger i = 0; i < textures.size(); i++) {
            uint64_t id_ = table->_textures[i];
            if (id_ == textures[i]) continue;
            XcmTexture *t = id_ ? xcm4ObjectFor(gM4Textures, id_) : nil;
            if (id_ && !t) missing = [NSString stringWithFormat:@"no texture with resource ID %#llx (index %lu)", id_, (unsigned long)i];
            texture(t, i);
            textures[i] = id_;
        }
        for (NSUInteger i = 0; i < samplers.size(); i++) {
            uint64_t id_ = table->_samplers[i];
            if (id_ == samplers[i]) continue;
            XcmSampler *s = id_ ? xcm4ObjectFor(gM4Samplers, id_) : nil;
            if (id_ && !s) missing = [NSString stringWithFormat:@"no sampler with resource ID %#llx (index %lu)", id_, (unsigned long)i];
            sampler(s, i);
            samplers[i] = id_;
        }
        return missing;
    }
};

/* ======================== Command buffers ======================== */

@interface Xcm4CommandAllocator : XcmObject { @public id _device; }
@end
@implementation Xcm4CommandAllocator
- (id<MTLDevice>)device { return _device; }
- (uint64_t)allocatedSize { return 0; }     // the bridge's command buffers have their own memory
- (void)reset {}
@end

@interface Xcm4CommandBuffer : XcmObject {
@public
    id _device;
    XcmCommandBuffer *_cb;          // current Metal 3 command buffer while encoding
    NSMutableArray *_steps;         // ordered XcmCommandBuffer* and void(^)(void) timestamp steps
    BOOL _ended;
    id _encoder;
    NSMutableArray *_sets;
    id _logState;
    NSString *_failure;             // the first thing in it that could not be done
}
- (void)failed:(NSString *)why;
- (void)recordTimestamp:(id)heap atIndex:(NSUInteger)index beforeCurrent:(BOOL)beforeCurrent;
@end

@interface Xcm4Encoder : XcmObject {
@public
    Xcm4CommandBuffer *_owner;
    NSMutableArray<id<MTLFence>> *_updates;
    BOOL _ended;
}
@end
@implementation Xcm4Encoder
- (id)commandBuffer { return _owner; }
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}
// Every encoder ends with gM4Barrier, so one that waits for it comes after all before it.
- (void)barrierAfterStages:(MTLStages)a beforeQueueStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v { (void)a; (void)b; (void)v; }
- (void)doesNotDo:(NSString *)what { [_owner failed:[what stringByAppendingString:@" is not supported by this device"]]; }
@end

@interface Xcm4ComputeEncoder : Xcm4Encoder {
@public
    // Metal 4's compute encoder dispatches and copies; Metal 3 has an encoder for each, and one at a time is open.
    XcmComputeEncoder *_compute;
    XcmBlitEncoder *_blit;
    NSMutableArray<id<MTLFence>> *_waits;       // of the next encoder that opens
    id<MTLComputePipelineState> _pipeline;
    std::map<NSUInteger, NSUInteger> _memory;
    Xcm4Bound _bound;
}
@end
@implementation Xcm4ComputeEncoder
- (void)close {
    [_compute endEncoding]; _compute = nil;
    [_blit endEncoding]; _blit = nil;
}
- (XcmComputeEncoder *)compute {
    if (!_compute && _owner->_cb && !_ended) {
        [self close];
        _compute = (XcmComputeEncoder *)[_owner->_cb computeCommandEncoder];
        for (id<MTLFence> f in _waits) [_compute waitForFence:f];
        [_waits removeAllObjects];
        if (_pipeline) [_compute setComputePipelineState:_pipeline];
        for (auto &m : _memory) [_compute setThreadgroupMemoryLength:m.second atIndex:m.first];
        _bound.forget();
        XcmComputeEncoder *c = _compute;
        xcm4EachResident(_owner->_device, _owner->_sets, ^(id<MTLResource> r) {
            MTLResourceUsage u = MTLResourceUsageRead | MTLResourceUsageWrite;
            if ([r isKindOfClass:[XcmTexture class]] && !(((XcmTexture *)r)->_usage & MTLTextureUsageShaderWrite)) u = MTLResourceUsageRead;
            [c useResource:r usage:u];
        });
    }
    return _compute;
}
- (XcmBlitEncoder *)blit {
    if (!_blit && _owner->_cb && !_ended) {
        [self close];
        _blit = (XcmBlitEncoder *)[_owner->_cb blitCommandEncoder];
        for (id<MTLFence> f in _waits) [_blit waitForFence:f];
        [_waits removeAllObjects];
    }
    return _blit;
}
- (XcmComputeEncoder *)ready {
    XcmComputeEncoder *c = [self compute];
    if (!_pipeline) { [_owner failed:@"a dispatch without a pipeline"]; return nil; }
    NSString *missing = _bound.apply(^(XcmBuffer *b, uint64_t o, uint64_t st, NSUInteger i) { (void)st; [c setBuffer:(id)b offset:o atIndex:i]; },
                                     ^(XcmTexture *t, NSUInteger i) { [c setTexture:(id)t atIndex:i]; },
                                     ^(XcmSampler *s, NSUInteger i) { [c setSamplerState:(id)s atIndex:i]; });
    if (missing) { [_owner failed:missing]; return nil; }
    return c;
}
- (MTLStages)stages { return MTLStageDispatch | MTLStageBlit; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)p { _pipeline = p; if (p) [_compute setComputePipelineState:p]; }
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { _memory[i] = n; [_compute setThreadgroupMemoryLength:n atIndex:i]; }
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h { [self doesNotDo:@"an imageblock in a compute encoder"]; }
- (void)setArgumentTable:(Xcm4ArgumentTable *)t { _bound.table = t; _bound.edits = ~0ull; }
- (void)dispatchThreads:(MTLSize)n threadsPerThreadgroup:(MTLSize)g { [[self ready] dispatchThreads:n threadsPerThreadgroup:g]; }
- (void)dispatchThreadgroups:(MTLSize)n threadsPerThreadgroup:(MTLSize)g { [[self ready] dispatchThreadgroups:n threadsPerThreadgroup:g]; }
- (void)dispatchThreadgroupsWithIndirectBuffer:(MTLGPUAddress)a threadsPerThreadgroup:(MTLSize)g {
    uint64_t o = 0;
    XcmBuffer *b = xcm4BufferAt(a, &o);
    if (!b) { [_owner failed:@"indirect arguments at an address of no buffer"]; return; }
    [[self ready] dispatchThreadgroupsWithIndirectBuffer:(id)b indirectBufferOffset:o threadsPerThreadgroup:g];
}
- (void)dispatchThreadsWithIndirectBuffer:(MTLGPUAddress)a {
    uint64_t o = 0;
    XcmBuffer *b = xcm4BufferAt(a, &o);
    if (!b) { [_owner failed:@"indirect arguments at an address of no buffer"]; return; }
    XcmComputeEncoder *c = [self ready];
    if (!c) return;
    [_owner->_cb retainResource:b];
    if (!xm2v_compute_encoder_dispatch_threads_indirect(c->_handle, b->_handle, o))
        [_owner failed:[NSString stringWithFormat:@"dispatchThreadsWithIndirectBuffer: %s", xm2v_last_error() ?: "?"]];
}
- (void)executeCommandsInBuffer:(id)b withRange:(NSRange)r {
    if (![b isKindOfClass:[Xcm4IndirectCommandBuffer class]]) { [_owner failed:@"invalid indirect command buffer"]; return; }
    XcmComputeEncoder *c = [self compute];
    if (!c) return;
    if (_bound.table) {
        NSString *missing = _bound.apply(^(XcmBuffer *buf, uint64_t o, uint64_t st, NSUInteger i) { (void)st; [c setBuffer:(id)buf offset:o atIndex:i]; },
                                         ^(XcmTexture *t, NSUInteger i) { [c setTexture:(id)t atIndex:i]; },
                                         ^(XcmSampler *s, NSUInteger i) { [c setSamplerState:(id)s atIndex:i]; });
        if (missing) { [_owner failed:missing]; return; }
    }
    [_owner->_cb retainResource:b];
    if (!xm2v_compute_encoder_execute_icb(c->_handle, ((Xcm4IndirectCommandBuffer *)b)->_handle, r.location, r.length))
        [_owner failed:[NSString stringWithFormat:@"executeCommandsInBuffer: %s", xm2v_last_error() ?: "?"]];
}
- (void)executeCommandsInBuffer:(id)b indirectBuffer:(MTLGPUAddress)a {
    if (![b isKindOfClass:[Xcm4IndirectCommandBuffer class]]) { [_owner failed:@"invalid indirect command buffer"]; return; }
    uint64_t o = 0;
    XcmBuffer *rb = xcm4BufferAt(a, &o);
    if (!rb) { [_owner failed:@"indirect range at an address of no buffer"]; return; }
    XcmComputeEncoder *c = [self compute];
    if (!c) return;
    if (_bound.table) {
        NSString *missing = _bound.apply(^(XcmBuffer *buf, uint64_t off, uint64_t st, NSUInteger i) { (void)st; [c setBuffer:(id)buf offset:off atIndex:i]; },
                                         ^(XcmTexture *t, NSUInteger i) { [c setTexture:(id)t atIndex:i]; },
                                         ^(XcmSampler *s, NSUInteger i) { [c setSamplerState:(id)s atIndex:i]; });
        if (missing) { [_owner failed:missing]; return; }
    }
    [_owner->_cb retainResource:b]; [_owner->_cb retainResource:rb];
    if (!xm2v_compute_encoder_execute_icb_indirect(c->_handle, ((Xcm4IndirectCommandBuffer *)b)->_handle, rb->_handle, o))
        [_owner failed:[NSString stringWithFormat:@"executeCommandsInBuffer indirect: %s", xm2v_last_error() ?: "?"]];
}
- (void)resetCommandsInBuffer:(id)b withRange:(NSRange)r {
    if (![b isKindOfClass:[Xcm4IndirectCommandBuffer class]]) { [_owner failed:@"invalid indirect command buffer"]; return; }
    XcmBlitEncoder *bl = [self blit];
    if (!bl) return;
    [_owner->_cb retainResource:b];
    if (!xm2v_blit_encoder_reset_icb(bl->_handle, ((Xcm4IndirectCommandBuffer *)b)->_handle, r.location, r.length))
        [_owner failed:[NSString stringWithFormat:@"resetCommandsInBuffer: %s", xm2v_last_error() ?: "?"]];
}
- (void)copyIndirectCommandBuffer:(id)s sourceRange:(NSRange)r destination:(id)d destinationIndex:(NSUInteger)i {
    if (![s isKindOfClass:[Xcm4IndirectCommandBuffer class]] || ![d isKindOfClass:[Xcm4IndirectCommandBuffer class]]) {
        [_owner failed:@"invalid indirect command buffer"]; return;
    }
    XcmBlitEncoder *bl = [self blit];
    if (!bl) return;
    [_owner->_cb retainResource:s]; [_owner->_cb retainResource:d];
    if (!xm2v_blit_encoder_copy_icb(bl->_handle, ((Xcm4IndirectCommandBuffer *)s)->_handle, r.location, r.length,
                                    ((Xcm4IndirectCommandBuffer *)d)->_handle, i))
        [_owner failed:[NSString stringWithFormat:@"copyIndirectCommandBuffer: %s", xm2v_last_error() ?: "?"]];
}
- (void)optimizeIndirectCommandBuffer:(id)b withRange:(NSRange)r {
    if (![b isKindOfClass:[Xcm4IndirectCommandBuffer class]]) { [_owner failed:@"invalid indirect command buffer"]; return; }
    XcmBlitEncoder *bl = [self blit];
    if (!bl) return;
    [_owner->_cb retainResource:b];
    if (!xm2v_blit_encoder_optimize_icb(bl->_handle, ((Xcm4IndirectCommandBuffer *)b)->_handle, r.location, r.length))
        [_owner failed:[NSString stringWithFormat:@"optimizeIndirectCommandBuffer: %s", xm2v_last_error() ?: "?"]];
}
- (void)copyFromTensor:(id)s sourceOrigin:(MTLTensorExtents *)so sourceDimensions:(MTLTensorExtents *)sd
              toTensor:(id)d destinationOrigin:(MTLTensorExtents *)dO destinationDimensions:(MTLTensorExtents *)dd {
    if (![s isKindOfClass:[Xcm4Tensor class]] || ![d isKindOfClass:[Xcm4Tensor class]]) {
        [_owner failed:@"invalid tensor in copyFromTensor:"]; return;
    }
    Xcm4Tensor *st = (Xcm4Tensor *)s, *dt = (Xcm4Tensor *)d;
    NSUInteger rank = st->_dimsVec.size();
    if (st->_dataType != dt->_dataType || dt->_dimsVec.size() != rank ||
        (so && so.rank != rank) || (sd && sd.rank != rank) || (dO && dO.rank != rank) || (dd && dd.rank != rank)) {
        [_owner failed:@"tensor copy dimensions or types do not match"]; return;
    }
    std::vector<NSInteger> sDims(rank);
    uint64_t sBase = st->_bufferOffset, dBase = dt->_bufferOffset;
    for (NSUInteger i = 0; i < rank; i++) {
        NSInteger o0 = [so extentAtDimensionIndex:i], n0 = [sd extentAtDimensionIndex:i];
        NSInteger o1 = [dO extentAtDimensionIndex:i], n1 = [dd extentAtDimensionIndex:i];
        if (o0 < 0 || n0 <= 0 || o0 + n0 > st->_dimsVec[i] || o1 < 0 || n1 != n0 || o1 + n1 > dt->_dimsVec[i]) {
            [_owner failed:@"tensor copy slice out of bounds"]; return;
        }
        sDims[i] = n0;
        sBase += (uint64_t)o0 * (uint64_t)st->_stridesVec[i] * st->_elemBytes;
        dBase += (uint64_t)o1 * (uint64_t)dt->_stridesVec[i] * dt->_elemBytes;
    }
    XcmBlitEncoder *bl = [self blit];
    if (!bl) return;
    xcm4TensorWalk(sDims, st->_stridesVec, dt->_stridesVec, st->_elemBytes, sBase, dBase,
                   ^(uint64_t sOff, uint64_t dOff, NSUInteger bytes) {
                       [bl copyFromBuffer:(id)st->_backing sourceOffset:(NSUInteger)sOff
                                 toBuffer:(id)dt->_backing destinationOffset:(NSUInteger)dOff size:bytes];
                   });
}
// macOS 27's
- (void)copyFromTensor:(id)s sourceOrigin:(id)so sourceDimensions:(id)sd sourcePlane:(NSInteger)sp toTensor:(id)d destinationOrigin:(id)dO
 destinationDimensions:(id)dd destinationPlane:(NSInteger)dp {
    (void)sp; (void)dp;
    [self copyFromTensor:s sourceOrigin:so sourceDimensions:sd toTensor:d destinationOrigin:dO destinationDimensions:dd];
}
- (void)buildAccelerationStructure:(id)a descriptor:(id)d scratchBuffer:(MTL4BufferRange)s { [self doesNotDo:@"an acceleration structure"]; }
- (void)refitAccelerationStructure:(id)a descriptor:(id)d destination:(id)t scratchBuffer:(MTL4BufferRange)s { [self doesNotDo:@"an acceleration structure"]; }
- (void)refitAccelerationStructure:(id)a descriptor:(id)d destination:(id)t scratchBuffer:(MTL4BufferRange)s
                           options:(MTLAccelerationStructureRefitOptions)o { [self doesNotDo:@"an acceleration structure"]; }
- (void)copyAccelerationStructure:(id)a toAccelerationStructure:(id)b { [self doesNotDo:@"an acceleration structure"]; }
- (void)copyAndCompactAccelerationStructure:(id)a toAccelerationStructure:(id)b { [self doesNotDo:@"an acceleration structure"]; }
- (void)writeCompactedAccelerationStructureSize:(id)a toBuffer:(MTL4BufferRange)b { [self doesNotDo:@"an acceleration structure"]; }
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)g intoHeap:(id)h atIndex:(NSUInteger)i {
    (void)g;
    [self close];
    [_owner recordTimestamp:h atIndex:i beforeCurrent:NO];
}

- (void)copyFromTexture:(id<MTLTexture>)s toTexture:(id<MTLTexture>)d { [[self blit] copyFromTexture:s toTexture:d]; }
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id<MTLTexture>)d
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)sn levelCount:(NSUInteger)ln {
    [[self blit] copyFromTexture:s sourceSlice:ss sourceLevel:sl toTexture:d destinationSlice:ds destinationLevel:dl sliceCount:sn levelCount:ln];
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so
             sourceSize:(MTLSize)n toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)dO {
    [[self blit] copyFromTexture:s sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:n toTexture:d destinationSlice:ds destinationLevel:dl destinationOrigin:dO];
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so
             sourceSize:(MTLSize)n toBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)o destinationBytesPerRow:(NSUInteger)r
destinationBytesPerImage:(NSUInteger)im {
    [[self blit] copyFromTexture:s sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:n toBuffer:d destinationOffset:o destinationBytesPerRow:r destinationBytesPerImage:im];
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so
             sourceSize:(MTLSize)n toBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)o destinationBytesPerRow:(NSUInteger)r
destinationBytesPerImage:(NSUInteger)im options:(MTLBlitOption)opt {
    [[self blit] copyFromTexture:s sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:n toBuffer:d destinationOffset:o destinationBytesPerRow:r destinationBytesPerImage:im options:opt];
}
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)o size:(NSUInteger)n {
    [[self blit] copyFromBuffer:s sourceOffset:so toBuffer:d destinationOffset:o size:n];
}
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)r sourceBytesPerImage:(NSUInteger)im
            sourceSize:(MTLSize)n toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dO {
    [[self blit] copyFromBuffer:s sourceOffset:so sourceBytesPerRow:r sourceBytesPerImage:im sourceSize:n toTexture:d destinationSlice:ds destinationLevel:dl destinationOrigin:dO];
}
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)r sourceBytesPerImage:(NSUInteger)im
            sourceSize:(MTLSize)n toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dO
               options:(MTLBlitOption)opt {
    [[self blit] copyFromBuffer:s sourceOffset:so sourceBytesPerRow:r sourceBytesPerImage:im sourceSize:n toTexture:d destinationSlice:ds destinationLevel:dl destinationOrigin:dO options:opt];
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)t { [[self blit] generateMipmapsForTexture:t]; }
- (void)fillBuffer:(id<MTLBuffer>)b range:(NSRange)r value:(uint8_t)v { [[self blit] fillBuffer:b range:r value:v]; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t { [[self blit] optimizeContentsForGPUAccess:t]; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l { [[self blit] optimizeContentsForGPUAccess:t slice:s level:l]; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)t { [[self blit] optimizeContentsForCPUAccess:t]; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l { [[self blit] optimizeContentsForCPUAccess:t slice:s level:l]; }

// A serial compute encoder and a blit encoder run their commands in order already.
- (void)barrierAfterEncoderStages:(MTLStages)a beforeEncoderStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v { (void)a; (void)b; (void)v; }
- (void)waitForFence:(id<MTLFence>)f beforeEncoderStages:(MTLStages)b {
    (void)b;
    [self close];       // a fence is waited for where an encoder starts
    if (f) [_waits addObject:f];
}
- (void)barrierAfterQueueStages:(MTLStages)a beforeStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v {
    (void)a; (void)v;
    [self waitForFence:xcm4Barrier(_owner->_device) beforeEncoderStages:b];
}
- (void)updateFence:(id<MTLFence>)f afterEncoderStages:(MTLStages)a { (void)a; if (f) [_updates addObject:f]; }
- (void)endEncoding {
    if (_ended) return;
    id last = _compute ?: (_blit ?: (id)(_waits.count || _updates.count ? [self blit] : nil));
    for (id<MTLFence> f in _updates) [last updateFence:f];
    [last updateFence:xcm4Barrier(_owner->_device)];
    [self close];
    _ended = YES;
    if (_owner->_encoder == self) _owner->_encoder = nil;
}
@end

/* ======================== Render pipelines ======================== */

// A Metal 4 pipeline does not say which depth and stencil formats it is drawn with; the Metal 3 one and Vulkan's do. The
// first is made when the program asks, so that what is wrong with its shaders is told there; the others with the first
// pass that has those formats.
@interface Xcm4RenderPipeline : XcmRenderPipeline {
@public
    MTLRenderPipelineDescriptor *_desc;
    MTL4RenderPipelineDescriptor *_m4desc;
    MTL4RenderPipelineDynamicLinkingDescriptor *_m4dyn;
    MTL4MeshRenderPipelineDescriptor *_meshDesc;
    id<MTLFunction> _objFn, _meshFn, _fragFn;
    BOOL _isMesh, _isTile;
    BOOL _supportIcb;
    uint32_t _maxAmp;
    BOOL _hasUnspecialized;
    BOOL _wasSpecialized;
    BOOL _hasUnspecializedFormat;
    MTL4LogicalToPhysicalColorAttachmentMappingState _colorMappingState;
    NSMutableDictionary<id, id> *_made;
}
- (id<MTLRenderPipelineState>)forDepth:(MTLPixelFormat)depth stencil:(MTLPixelFormat)stencil error:(NSError **)error;
- (id<MTLRenderPipelineState>)forColorFormats:(const MTLPixelFormat *)colorFmts depth:(MTLPixelFormat)depth stencil:(MTLPixelFormat)stencil error:(NSError **)error;
@end
static id xcmDev_newRenderPSO(id self, SEL, MTLRenderPipelineDescriptor *desc, NSError **error) NS_RETURNS_RETAINED;
static Xm2vRenderPipeline *xcm4MakeMeshPSO(id device, MTL4MeshRenderPipelineDescriptor *d, id<MTLFunction> ofn, id<MTLFunction> mfn,
                                           id<MTLFunction> ffn, MTLPixelFormat depth, MTLPixelFormat stencil, NSError **error) {
    Xm2vDevice *xd = xcmDeviceHandle(device);
    if (!xd || ![mfn isKindOfClass:[XcmFunction class]] || !((XcmFunction *)mfn)->_handle) {
        if (error) *error = xcm4Error(@"invalid mesh function");
        return nullptr;
    }
    Xm2vMeshPipelineDesc md = {};
    if ([ofn isKindOfClass:[XcmFunction class]]) md.object_function = ((XcmFunction *)ofn)->_handle;
    md.mesh_function = ((XcmFunction *)mfn)->_handle;
    if ([ffn isKindOfClass:[XcmFunction class]]) md.fragment_function = ((XcmFunction *)ffn)->_handle;
    md.color_attachment_count = 8;
    for (int i = 0; i < 8; i++) {
        MTL4RenderPipelineColorAttachmentDescriptor *a = d.colorAttachments[i];
        if (a && a.pixelFormat != MTLPixelFormatInvalid && a.pixelFormat != MTLPixelFormatUnspecialized) {
            md.color_attachments[i].pixel_format = (uint64_t)a.pixelFormat;
            md.color_attachments[i].blending_enabled = (a.blendingState == MTL4BlendStateEnabled);
            md.color_attachments[i].rgb_blend_op = (uint64_t)a.rgbBlendOperation;
            md.color_attachments[i].alpha_blend_op = (uint64_t)a.alphaBlendOperation;
            md.color_attachments[i].src_rgb_blend = (uint64_t)a.sourceRGBBlendFactor;
            md.color_attachments[i].dst_rgb_blend = (uint64_t)a.destinationRGBBlendFactor;
            md.color_attachments[i].src_alpha_blend = (uint64_t)a.sourceAlphaBlendFactor;
            md.color_attachments[i].dst_alpha_blend = (uint64_t)a.destinationAlphaBlendFactor;
            md.color_attachments[i].write_mask = (uint64_t)a.writeMask;
        }
    }
    md.depth_attachment_pixel_format = (uint64_t)depth;
    md.stencil_attachment_pixel_format = (uint64_t)stencil;
    md.sample_count = MAX(d.rasterSampleCount, 1ul);
    md.alpha_to_coverage = (d.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled);
    md.alpha_to_one = (d.alphaToOneState == MTL4AlphaToOneStateEnabled);
    md.rasterization_enabled = d.rasterizationEnabled;
    md.support_indirect_command_buffers = (d.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled);
    md.payload_memory_length = (uint32_t)d.payloadMemoryLength;
    md.max_total_threads_per_object_threadgroup = (uint32_t)d.maxTotalThreadsPerObjectThreadgroup;
    md.max_total_threads_per_mesh_threadgroup = (uint32_t)d.maxTotalThreadsPerMeshThreadgroup;
    md.max_total_threadgroups_per_mesh_grid = (uint32_t)d.maxTotalThreadgroupsPerMeshGrid;
    md.object_tg_multiple_of_width = d.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth;
    md.mesh_tg_multiple_of_width = d.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth;
    Xm2vRenderPipeline *pso = xm2v_mesh_pipeline_new(xd, &md);
    if (!pso && error) *error = xcm4Error([NSString stringWithFormat:@"mesh pipeline: %s", xm2v_last_error() ?: "?"]);
    return pso;
}
static Xm2vRenderPipeline *xcm4MakeRenderPSOEx(id device, MTLRenderPipelineDescriptor *desc,
                                               MTL4RenderPipelineDynamicLinkingDescriptor *dyn,
                                               BOOL supportIcb, uint32_t maxAmp, NSError **error) {
    Xm2vDevice *xd = xcmDeviceHandle(device);
    if (!xd || !desc || ![desc.vertexFunction isKindOfClass:[XcmFunction class]] || !((XcmFunction *)desc.vertexFunction)->_handle) {
        if (error) *error = xcm4Error(@"invalid render pipeline descriptor");
        return nullptr;
    }
    Xm2vRenderPipelineDesc rd = {};
    rd.vertex_function = ((XcmFunction *)desc.vertexFunction)->_handle;
    if (desc.fragmentFunction && [desc.fragmentFunction isKindOfClass:[XcmFunction class]])
        rd.fragment_function = ((XcmFunction *)desc.fragmentFunction)->_handle;
    std::vector<Xm2vFunction *> vPub, vPriv, fPub, fPriv;
    auto pushFns = [](NSArray<id<MTLFunction>> *arr, std::vector<Xm2vFunction *> &dst) {
        for (id fn in arr)
            if ([fn isKindOfClass:[XcmFunction class]] && ((XcmFunction *)fn)->_handle)
                dst.push_back(((XcmFunction *)fn)->_handle);
    };
    if (desc.vertexLinkedFunctions) {
        pushFns(desc.vertexLinkedFunctions.functions, vPub);
        pushFns(desc.vertexLinkedFunctions.binaryFunctions, vPub);
        pushFns(desc.vertexLinkedFunctions.privateFunctions, vPriv);
    }
    if (desc.fragmentLinkedFunctions) {
        pushFns(desc.fragmentLinkedFunctions.functions, fPub);
        pushFns(desc.fragmentLinkedFunctions.binaryFunctions, fPub);
        pushFns(desc.fragmentLinkedFunctions.privateFunctions, fPriv);
    }
    rd.vertex_linked_functions = vPub.empty() ? nullptr : vPub.data();
    rd.vertex_linked_function_count = (uint32_t)vPub.size();
    rd.vertex_private_linked_functions = vPriv.empty() ? nullptr : vPriv.data();
    rd.vertex_private_linked_function_count = (uint32_t)vPriv.size();
    rd.fragment_linked_functions = fPub.empty() ? nullptr : fPub.data();
    rd.fragment_linked_function_count = (uint32_t)fPub.size();
    rd.fragment_private_linked_functions = fPriv.empty() ? nullptr : fPriv.data();
    rd.fragment_private_linked_function_count = (uint32_t)fPriv.size();
    rd.color_attachment_count = 8;
    for (int i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (ca && ca.pixelFormat != MTLPixelFormatInvalid) {
            rd.color_attachments[i].pixel_format = (uint64_t)ca.pixelFormat;
            rd.color_attachments[i].blending_enabled = ca.isBlendingEnabled;
            rd.color_attachments[i].rgb_blend_op = (uint64_t)ca.rgbBlendOperation;
            rd.color_attachments[i].alpha_blend_op = (uint64_t)ca.alphaBlendOperation;
            rd.color_attachments[i].src_rgb_blend = (uint64_t)ca.sourceRGBBlendFactor;
            rd.color_attachments[i].dst_rgb_blend = (uint64_t)ca.destinationRGBBlendFactor;
            rd.color_attachments[i].src_alpha_blend = (uint64_t)ca.sourceAlphaBlendFactor;
            rd.color_attachments[i].dst_alpha_blend = (uint64_t)ca.destinationAlphaBlendFactor;
            rd.color_attachments[i].write_mask = (uint64_t)ca.writeMask;
        }
    }
    rd.depth_attachment_pixel_format = (uint64_t)desc.depthAttachmentPixelFormat;
    rd.stencil_attachment_pixel_format = (uint64_t)desc.stencilAttachmentPixelFormat;
    rd.sample_count = desc.rasterSampleCount;
    rd.alpha_to_coverage = desc.isAlphaToCoverageEnabled;
    rd.alpha_to_one = desc.isAlphaToOneEnabled;
    rd.rasterization_enabled = desc.isRasterizationEnabled;
    rd.input_primitive_topology = (uint64_t)desc.inputPrimitiveTopology;
    std::vector<Xm2vVertexAttribute> vattrs;
    std::vector<Xm2vVertexLayout> vlayouts;
    if (MTLVertexDescriptor *vd = desc.vertexDescriptor) {
        for (NSUInteger i = 0; i < 31; i++) {
            MTLVertexAttributeDescriptor *a = vd.attributes[i];
            if (a && a.format != MTLVertexFormatInvalid) {
                Xm2vVertexAttribute xa = {(uint32_t)i, (uint64_t)a.format, (uint32_t)a.offset, (uint32_t)a.bufferIndex};
                vattrs.push_back(xa);
            }
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
            if (l && (l.stride != 0 || l.stride == MTLBufferLayoutStrideDynamic)) {
                Xm2vVertexLayout xl = {};
                xl.index = (uint32_t)i;
                xl.dynamic_stride = (l.stride == MTLBufferLayoutStrideDynamic);
                xl.stride = xl.dynamic_stride ? 0 : (uint64_t)l.stride;
                xl.step_function = (uint64_t)l.stepFunction;
                xl.step_rate = (uint32_t)l.stepRate;
                vlayouts.push_back(xl);
            }
        }
    }
    rd.vertex_attributes = vattrs.empty() ? nullptr : vattrs.data();
    rd.vertex_attribute_count = (uint32_t)vattrs.size();
    rd.vertex_layouts = vlayouts.empty() ? nullptr : vlayouts.data();
    rd.vertex_layout_count = (uint32_t)vlayouts.size();
    std::vector<Xm2vDynamicLibrary *> vPre, fPre;
    for (id dl in dyn.vertexLinkingDescriptor.preloadedLibraries)
        if ([dl isKindOfClass:[Xcm4DynamicLibrary class]] && ((Xcm4DynamicLibrary *)dl)->_handle)
            vPre.push_back(((Xcm4DynamicLibrary *)dl)->_handle);
    for (id dl in dyn.fragmentLinkingDescriptor.preloadedLibraries)
        if ([dl isKindOfClass:[Xcm4DynamicLibrary class]] && ((Xcm4DynamicLibrary *)dl)->_handle)
            fPre.push_back(((Xcm4DynamicLibrary *)dl)->_handle);
    Xm2vRenderPipeline *pso = xm2v_render_pipeline_new_ex(
        xd, &rd,
        vPre.empty() ? nullptr : vPre.data(), (uint32_t)vPre.size(),
        fPre.empty() ? nullptr : fPre.data(), (uint32_t)fPre.size(),
        supportIcb, maxAmp ? maxAmp : 1);
    if (!pso && error) *error = xcm4Error([NSString stringWithFormat:@"render pipeline: %s", xm2v_last_error() ?: "?"]);
    return pso;
}
@implementation Xcm4RenderPipeline
- (BOOL)supportIndirectCommandBuffers { return _supportIcb; }
- (id<MTLRenderPipelineState>)forDepth:(MTLPixelFormat)depth stencil:(MTLPixelFormat)stencil error:(NSError **)error {
    return [self forColorFormats:nullptr depth:depth stencil:stencil error:error];
}
- (id<MTLRenderPipelineState>)forColorFormats:(const MTLPixelFormat *)colorFmts depth:(MTLPixelFormat)depth stencil:(MTLPixelFormat)stencil error:(NSError **)error {
    if (_isTile) return (id<MTLRenderPipelineState>)self;
    if (!colorFmts && !depth && !stencil) return (id<MTLRenderPipelineState>)self;
    id key = nil;
    if (colorFmts) {
        key = [NSString stringWithFormat:@"%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu|%lu,%lu",
               (unsigned long)colorFmts[0], (unsigned long)colorFmts[1], (unsigned long)colorFmts[2], (unsigned long)colorFmts[3],
               (unsigned long)colorFmts[4], (unsigned long)colorFmts[5], (unsigned long)colorFmts[6], (unsigned long)colorFmts[7],
               (unsigned long)depth, (unsigned long)stencil];
    } else {
        key = @((uint64_t)depth << 32 | stencil);
    }
    @synchronized(self) {
        id p = _made[key];
        if (!p) {
            if (_isMesh) {
                MTL4MeshRenderPipelineDescriptor *md = [_meshDesc copy];
                if (colorFmts) {
                    for (NSUInteger i = 0; i < 8; i++) {
                        md.colorAttachments[i].pixelFormat = colorFmts[i];
                        if (colorFmts[i] == MTLPixelFormatInvalid) {
                            md.colorAttachments[i].blendingState = MTL4BlendStateDisabled;
                            md.colorAttachments[i].writeMask = MTLColorWriteMaskNone;
                        }
                    }
                }
                Xm2vRenderPipeline *h = xcm4MakeMeshPSO(_device, md, _objFn, _meshFn, _fragFn, depth, stencil, error);
                if (h) p = [[XcmRenderPipeline alloc] initWithHandle:h device:_device];
            } else {
                MTLRenderPipelineDescriptor *d = [_desc copy];
                d.depthAttachmentPixelFormat = depth;
                d.stencilAttachmentPixelFormat = stencil;
                if (colorFmts) {
                    for (NSUInteger i = 0; i < 8; i++) {
                        d.colorAttachments[i].pixelFormat = colorFmts[i];
                        if (colorFmts[i] == MTLPixelFormatInvalid) {
                            d.colorAttachments[i].blendingEnabled = NO;
                            d.colorAttachments[i].writeMask = MTLColorWriteMaskNone;
                        }
                    }
                }
                if (_supportIcb || _maxAmp > 1 || _m4dyn) {
                    Xm2vRenderPipeline *h = xcm4MakeRenderPSOEx(_device, d, _m4dyn, _supportIcb, _maxAmp, error);
                    if (h) p = [[XcmRenderPipeline alloc] initWithHandle:h device:_device];
                } else {
                    p = xcmDev_newRenderPSO(_device, nullptr, d, error);
                }
            }
            if (p) _made[key] = p;
        }
        return p;
    }
}
@end

/* ======================== Render encoders ======================== */

@interface Xcm4RenderEncoder : Xcm4Encoder {
@public
    XcmRenderEncoder *_render;
    MTLRenderPassDescriptor *_passDesc;
    MTLRenderPassColorAttachmentDescriptor *_physColor[8];
    MTLStoreAction _finalColorStore[8];
    MTLStoreAction _finalDepthStore, _finalStencilStore;
    NSUInteger _physMap[8];     // currently open Metal 3 encoder's logical -> physical map
    NSUInteger _pendingMap[8];  // requested logical -> physical map from setColorAttachmentMap:
    MTLPixelFormat _depth, _stencil;
    id _rawPipeline;
    id _pipeline;
    Xcm4Bound _vertex, _fragment, _object, _mesh, _tile;
    BOOL _drew;
    NSMutableArray *_endTimestamps;
    // Mirrored dynamic state so re-opening Metal 3 encoder on colorAttachmentMap changes keeps state intact:
    std::vector<MTLViewport> _viewports;
    std::vector<MTLScissorRect> _scissors;
    BOOL _hasCull; MTLCullMode _cullMode;
    BOOL _hasWinding; MTLWinding _winding;
    BOOL _hasDepthClip; MTLDepthClipMode _depthClipMode;
    BOOL _hasFill; MTLTriangleFillMode _fillMode;
    BOOL _hasDepthBias; float _dbBias, _dbSlope, _dbClamp;
    BOOL _hasBlendColor; float _bcR, _bcG, _bcB, _bcA;
    id<MTLDepthStencilState> _depthStencil;
    BOOL _hasStencilRef; uint32_t _stFront, _stBack;
    BOOL _hasDepthBounds; float _dbMin, _dbMax;
    BOOL _hasVis; MTLVisibilityResultMode _visMode; NSUInteger _visOff;
    BOOL _hasAmp; NSUInteger _ampCount; std::vector<MTLVertexAmplificationViewMapping> _ampMappings;
}
@end
@implementation Xcm4RenderEncoder
- (instancetype)init {
    if ((self = [super init])) {
        for (NSUInteger i = 0; i < 8; i++) { _physMap[i] = i; _pendingMap[i] = i; }
        _dbMin = 0.0f; _dbMax = 1.0f;
    }
    return self;
}
- (NSUInteger)tileWidth { return _render && _render->_handle ? (NSUInteger)xm2v_render_encoder_tile_width(_render->_handle) : 0; }
- (NSUInteger)tileHeight { return _render && _render->_handle ? (NSUInteger)xm2v_render_encoder_tile_height(_render->_handle) : 0; }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)p {
    _pipeline = nil;
    _rawPipeline = nil;
    if (![(id)p isKindOfClass:[XcmRenderPipeline class]]) { [_owner failed:@"a render pipeline of another device"]; return; }
    if ([p isKindOfClass:[Xcm4RenderPipeline class]] && ((Xcm4RenderPipeline *)p)->_hasUnspecializedFormat) {
        [_owner failed:@"a render pipeline with an unspecialized pixel format must be specialized before drawing"]; return;
    }
    _rawPipeline = p;
    [_owner->_cb retainResource:p];
    BOOL inherited = [p isKindOfClass:[Xcm4RenderPipeline class]] &&
                     ((Xcm4RenderPipeline *)p)->_colorMappingState == MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
    if (!inherited) {
        NSError *e = nil;
        _pipeline = [p isKindOfClass:[Xcm4RenderPipeline class]] ? [(Xcm4RenderPipeline *)p forDepth:_depth stencil:_stencil error:&e] : p;
        if (!_pipeline) { [_owner failed:[NSString stringWithFormat:@"render pipeline %@: %@", p.label ?: @"", e.localizedDescription]]; return; }
        [_render setRenderPipelineState:_pipeline];
    }
}
- (BOOL)ensureMappedForDraw {
    if (!_rawPipeline) { [_owner failed:@"a draw without a pipeline"]; return NO; }
    BOOL inherited = [_rawPipeline isKindOfClass:[Xcm4RenderPipeline class]] &&
                     ((Xcm4RenderPipeline *)_rawPipeline)->_colorMappingState == MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
    NSUInteger eff[8];
    for (NSUInteger i = 0; i < 8; i++) eff[i] = inherited ? _pendingMap[i] : i;
    BOOL mapDiff = NO;
    for (NSUInteger i = 0; i < 8; i++) if (eff[i] != _physMap[i]) { mapDiff = YES; break; }
    if (mapDiff && _passDesc) {
        // Close current Metal 3 render encoder preserving all physical attachments (clears & earlier draws).
        for (NSUInteger i = 0; i < 8; i++) {
            if (_physMap[i] < 8 && _physColor[_physMap[i]].texture)
                [_render setColorStoreAction:MTLStoreActionStore atIndex:i];
        }
        if (_passDesc.depthAttachment.texture) [_render setDepthStoreAction:MTLStoreActionStore];
        if (_passDesc.stencilAttachment.texture) [_render setStencilStoreAction:MTLStoreActionStore];
        [_render updateFence:xcm4Barrier(_owner->_device) afterStages:MTLRenderStageVertex | MTLRenderStageFragment];
        [_render endEncoding];
        // Build new Metal 3 pass with physical attachments placed at logical indices eff[L].
        MTLRenderPassDescriptor *rp = [_passDesc copy];
        for (NSUInteger i = 0; i < 8; i++) {
            NSUInteger phys = eff[i];
            if (phys < 8 && _physColor[phys].texture) {
                MTLRenderPassColorAttachmentDescriptor *ca = [_physColor[phys] copy];
                ca.loadAction = MTLLoadActionLoad;
                ca.storeAction = MTLStoreActionStore;
                ca.resolveTexture = nil;
                rp.colorAttachments[i] = ca;
            } else {
                MTLRenderPassColorAttachmentDescriptor *empty = [MTLRenderPassColorAttachmentDescriptor new];
                rp.colorAttachments[i] = empty;
            }
        }
        if (rp.depthAttachment.texture) {
            rp.depthAttachment.loadAction = MTLLoadActionLoad;
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.resolveTexture = nil;
        }
        if (rp.stencilAttachment.texture) {
            rp.stencilAttachment.loadAction = MTLLoadActionLoad;
            rp.stencilAttachment.storeAction = MTLStoreActionStore;
            rp.stencilAttachment.resolveTexture = nil;
        }
        XcmRenderEncoder *nr = (XcmRenderEncoder *)[_owner->_cb renderCommandEncoderWithDescriptor:rp];
        if (!nr) { [_owner failed:[NSString stringWithFormat:@"colorAttachmentMap pass: %s", xm2v_last_error() ?: "?"]]; return NO; }
        [nr waitForFence:xcm4Barrier(_owner->_device) beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
        _render = nr;
        for (NSUInteger i = 0; i < 8; i++) _physMap[i] = eff[i];
        // Re-apply all mirrored dynamic state on the newly opened Metal 3 encoder.
        if (!_viewports.empty()) [_render setViewports:_viewports.data() count:_viewports.size()];
        if (!_scissors.empty()) [_render setScissorRects:_scissors.data() count:_scissors.size()];
        if (_hasCull) [_render setCullMode:_cullMode];
        if (_hasWinding) [_render setFrontFacingWinding:_winding];
        if (_hasDepthClip) [_render setDepthClipMode:_depthClipMode];
        if (_hasFill) [_render setTriangleFillMode:_fillMode];
        if (_hasDepthBias) [_render setDepthBias:_dbBias slopeScale:_dbSlope clamp:_dbClamp];
        if (_hasBlendColor) [_render setBlendColorRed:_bcR green:_bcG blue:_bcB alpha:_bcA];
        if (_depthStencil) [_render setDepthStencilState:_depthStencil];
        if (_hasStencilRef) [_render setStencilFrontReferenceValue:_stFront backReferenceValue:_stBack];
        if (_hasDepthBounds && _render->_handle) xm2v_render_encoder_set_depth_bounds(_render->_handle, _dbMin, _dbMax);
        if (_hasVis) [_render setVisibilityResultMode:_visMode offset:_visOff];
        if (_hasAmp && _render->_handle) {
            std::vector<Xm2vVertexAmpMapping> v(_ampMappings.size());
            for (size_t i = 0; i < _ampMappings.size(); i++) {
                v[i].viewport_array_index_offset = _ampMappings[i].viewportArrayIndexOffset;
                v[i].render_target_array_index_offset = _ampMappings[i].renderTargetArrayIndexOffset;
            }
            xm2v_render_encoder_set_vertex_amplification_count(_render->_handle, _ampCount, v.empty() ? nullptr : v.data(), (uint32_t)v.size());
        }
        _vertex.edits = ~0ull; _fragment.edits = ~0ull; _object.edits = ~0ull; _mesh.edits = ~0ull; _tile.edits = ~0ull;
        _pipeline = nil;
    }
    if (inherited) {
        MTLPixelFormat fmts[8];
        for (NSUInteger i = 0; i < 8; i++) {
            NSUInteger phys = eff[i];
            fmts[i] = (phys < 8 && _physColor[phys].texture) ? _physColor[phys].texture.pixelFormat : MTLPixelFormatInvalid;
        }
        NSError *e = nil;
        id resolved = [(Xcm4RenderPipeline *)_rawPipeline forColorFormats:fmts depth:_depth stencil:_stencil error:&e];
        if (!resolved) { [_owner failed:[NSString stringWithFormat:@"mapped render pipeline: %@", e.localizedDescription]]; return NO; }
        if (resolved != _pipeline) {
            _pipeline = resolved;
            [_render setRenderPipelineState:_pipeline];
        }
    } else if (!_pipeline) {
        NSError *e = nil;
        _pipeline = [_rawPipeline isKindOfClass:[Xcm4RenderPipeline class]]
            ? [(Xcm4RenderPipeline *)_rawPipeline forDepth:_depth stencil:_stencil error:&e] : _rawPipeline;
        if (!_pipeline) { [_owner failed:[NSString stringWithFormat:@"render pipeline: %@", e.localizedDescription]]; return NO; }
        [_render setRenderPipelineState:_pipeline];
    }
    return _pipeline != nil;
}
- (void)setArgumentTable:(Xcm4ArgumentTable *)t atStages:(MTLRenderStages)stages {
    if (stages & MTLRenderStageVertex) { _vertex.table = t; _vertex.edits = ~0ull; }
    if (stages & MTLRenderStageFragment) { _fragment.table = t; _fragment.edits = ~0ull; }
    if (stages & MTLRenderStageObject) { _object.table = t; _object.edits = ~0ull; }
    if (stages & MTLRenderStageMesh) { _mesh.table = t; _mesh.edits = ~0ull; }
    if (stages & MTLRenderStageTile) { _tile.table = t; _tile.edits = ~0ull; }
}
- (XcmRenderEncoder *)ready {
    if (![self ensureMappedForDraw]) return nil;
    XcmRenderEncoder *r = _render;
    NSString *missing = _vertex.apply(^(XcmBuffer *b, uint64_t o, uint64_t st, NSUInteger i) {
        if (st != UINT64_MAX && r->_handle) {
            if (b) [_owner->_cb retainResource:b];
            xm2v_render_encoder_set_vertex_buffer_with_stride(r->_handle, b ? b->_handle : nullptr, o, st, (uint32_t)i);
        } else {
            [r setVertexBuffer:(id)b offset:o atIndex:i];
        }
    }, ^(XcmTexture *t, NSUInteger i) { [r setVertexTexture:(id)t atIndex:i]; },
       ^(XcmSampler *s, NSUInteger i) { [r setVertexSamplerState:(id)s atIndex:i]; });
    NSString *more = _fragment.apply(^(XcmBuffer *b, uint64_t o, uint64_t st, NSUInteger i) { (void)st; [r setFragmentBuffer:(id)b offset:o atIndex:i]; },
                                     ^(XcmTexture *t, NSUInteger i) { [r setFragmentTexture:(id)t atIndex:i]; },
                                     ^(XcmSampler *s, NSUInteger i) { [r setFragmentSamplerState:(id)s atIndex:i]; });
    missing = missing ?: more;
    if (missing) { [_owner failed:missing]; return nil; }
    _drew = YES;
    return r;
}
- (XcmRenderEncoder *)readyMesh {
    if (![self ensureMappedForDraw]) return nil;
    XcmRenderEncoder *r = _render;
    XcmCommandBuffer *cb = _owner->_cb;
    NSString *m1 = _object.apply(^(XcmBuffer *b, uint64_t o, uint64_t st, NSUInteger i) {
        (void)st; if (b) [cb retainResource:b];
        xm2v_render_encoder_set_object_buffer(r->_handle, b ? b->_handle : nullptr, o, (uint32_t)i);
    }, ^(XcmTexture *t, NSUInteger i) {
        if (t) [cb retainResource:t];
        xm2v_render_encoder_set_object_texture(r->_handle, t ? t->_handle : nullptr, (uint32_t)i);
    }, ^(XcmSampler *s, NSUInteger i) {
        if (s) [cb retainResource:s];
        xm2v_render_encoder_set_object_sampler(r->_handle, s ? s->_handle : nullptr, (uint32_t)i);
    });
    NSString *m2 = _mesh.apply(^(XcmBuffer *b, uint64_t o, uint64_t st, NSUInteger i) {
        (void)st; if (b) [cb retainResource:b];
        xm2v_render_encoder_set_mesh_buffer(r->_handle, b ? b->_handle : nullptr, o, (uint32_t)i);
    }, ^(XcmTexture *t, NSUInteger i) {
        if (t) [cb retainResource:t];
        xm2v_render_encoder_set_mesh_texture(r->_handle, t ? t->_handle : nullptr, (uint32_t)i);
    }, ^(XcmSampler *s, NSUInteger i) {
        if (s) [cb retainResource:s];
        xm2v_render_encoder_set_mesh_sampler(r->_handle, s ? s->_handle : nullptr, (uint32_t)i);
    });
    NSString *m3 = _fragment.apply(^(XcmBuffer *b, uint64_t o, uint64_t st, NSUInteger i) { (void)st; [r setFragmentBuffer:(id)b offset:o atIndex:i]; },
                                   ^(XcmTexture *t, NSUInteger i) { [r setFragmentTexture:(id)t atIndex:i]; },
                                   ^(XcmSampler *s, NSUInteger i) { [r setFragmentSamplerState:(id)s atIndex:i]; });
    NSString *missing = m1 ?: (m2 ?: m3);
    if (missing) { [_owner failed:missing]; return nil; }
    _drew = YES;
    return r;
}
- (XcmRenderEncoder *)readyTile {
    XcmRenderEncoder *r = _render;
    if (!_pipeline) { [_owner failed:@"a tile dispatch without a pipeline"]; return nil; }
    XcmCommandBuffer *cb = _owner->_cb;
    NSString *missing = _tile.apply(^(XcmBuffer *b, uint64_t o, uint64_t st, NSUInteger i) {
        (void)st; if (b) [cb retainResource:b];
        xm2v_render_encoder_set_tile_buffer(r->_handle, b ? b->_handle : nullptr, o, (uint32_t)i);
    }, ^(XcmTexture *t, NSUInteger i) {
        if (t) [cb retainResource:t];
        xm2v_render_encoder_set_tile_texture(r->_handle, t ? t->_handle : nullptr, (uint32_t)i);
    }, ^(XcmSampler *s, NSUInteger i) {
        if (s) [cb retainResource:s];
        xm2v_render_encoder_set_tile_sampler(r->_handle, s ? s->_handle : nullptr, (uint32_t)i);
    });
    if (missing) { [_owner failed:missing]; return nil; }
    _drew = YES;
    return r;
}
- (void)setColorAttachmentMap:(MTLLogicalToPhysicalColorAttachmentMap *)m {
    if (!m) {
        for (NSUInteger i = 0; i < 8; i++) _pendingMap[i] = i;
    } else {
        for (NSUInteger i = 0; i < 8; i++) _pendingMap[i] = [m getPhysicalIndexForLogicalIndex:i];
    }
}
- (void)setVertexAmplificationCount:(NSUInteger)n viewMappings:(const MTLVertexAmplificationViewMapping *)m {
    _hasAmp = YES; _ampCount = n;
    _ampMappings.clear();
    if (m && n > 0) _ampMappings.assign(m, m + n);
    if (!_render || !_render->_handle) return;
    std::vector<Xm2vVertexAmpMapping> v;
    if (m && n > 0) {
        v.resize(n);
        for (NSUInteger i = 0; i < n; i++) {
            v[i].viewport_array_index_offset = m[i].viewportArrayIndexOffset;
            v[i].render_target_array_index_offset = m[i].renderTargetArrayIndexOffset;
        }
    }
    if (!xm2v_render_encoder_set_vertex_amplification_count(_render->_handle, n, v.empty() ? nullptr : v.data(), (uint32_t)v.size()))
        [_owner failed:[NSString stringWithFormat:@"setVertexAmplificationCount: %s", xm2v_last_error() ?: "?"]];
}
- (void)setDepthTestMinBound:(float)a maxBound:(float)b {
    _hasDepthBounds = YES; _dbMin = a; _dbMax = b;
    if (_render && _render->_handle) {
        if (!xm2v_render_encoder_set_depth_bounds(_render->_handle, a, b))
            [_owner failed:[NSString stringWithFormat:@"setDepthTestMinBound: %s", xm2v_last_error() ?: "?"]];
    }
}
- (void)setViewport:(MTLViewport)v { _viewports.assign(1, v); [_render setViewport:v]; }
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)n { _viewports.assign(v, v + n); [_render setViewports:v count:n]; }
- (void)setCullMode:(MTLCullMode)m { _hasCull = YES; _cullMode = m; [_render setCullMode:m]; }
- (void)setDepthClipMode:(MTLDepthClipMode)m { _hasDepthClip = YES; _depthClipMode = m; [_render setDepthClipMode:m]; }
- (void)setDepthBias:(float)b slopeScale:(float)s clamp:(float)c { _hasDepthBias = YES; _dbBias = b; _dbSlope = s; _dbClamp = c; [_render setDepthBias:b slopeScale:s clamp:c]; }
- (void)setScissorRect:(MTLScissorRect)r { _scissors.assign(1, r); [_render setScissorRect:r]; }
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)n { _scissors.assign(r, r + n); [_render setScissorRects:r count:n]; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)m { _hasFill = YES; _fillMode = m; [_render setTriangleFillMode:m]; }
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a { _hasBlendColor = YES; _bcR = r; _bcG = g; _bcB = b; _bcA = a; [_render setBlendColorRed:r green:g blue:b alpha:a]; }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)s { _depthStencil = s; [_render setDepthStencilState:s]; }
- (void)setStencilReferenceValue:(uint32_t)v { _hasStencilRef = YES; _stFront = v; _stBack = v; [_render setStencilReferenceValue:v]; }
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b { _hasStencilRef = YES; _stFront = f; _stBack = b; [_render setStencilFrontReferenceValue:f backReferenceValue:b]; }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)m offset:(NSUInteger)o { _hasVis = YES; _visMode = m; _visOff = o; [_render setVisibilityResultMode:m offset:o]; }
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i { if (i < 8) _finalColorStore[i] = a; [_render setColorStoreAction:a atIndex:i]; }
- (void)setDepthStoreAction:(MTLStoreAction)a { _finalDepthStore = a; [_render setDepthStoreAction:a]; }
- (void)setStencilStoreAction:(MTLStoreAction)a { _finalStencilStore = a; [_render setStencilStoreAction:a]; }
- (void)setFrontFacingWinding:(MTLWinding)w { _hasWinding = YES; _winding = w; [_render setFrontFacingWinding:w]; }
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n {
    [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:1 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i {
    [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:i baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
    [[self ready] drawPrimitives:p vertexStart:s vertexCount:n instanceCount:i baseInstance:b];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(MTLGPUAddress)a indexBufferLength:(NSUInteger)l {
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:a indexBufferLength:l instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(MTLGPUAddress)a indexBufferLength:(NSUInteger)l
                instanceCount:(NSUInteger)i {
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:a indexBufferLength:l instanceCount:i baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(MTLGPUAddress)a indexBufferLength:(NSUInteger)l
                instanceCount:(NSUInteger)i baseVertex:(NSInteger)v baseInstance:(NSUInteger)b {
    uint64_t o = 0;
    XcmBuffer *ib = xcm4BufferAt(a, &o);
    if (!ib) { [_owner failed:@"indices at an address of no buffer"]; return; }
    if (n * (t == MTLIndexTypeUInt32 ? 4 : 2) > l) { [_owner failed:@"more indices than their buffer's length"]; return; }
    [[self ready] drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:(id)ib indexBufferOffset:o instanceCount:i baseVertex:v baseInstance:b];
}
- (void)drawPrimitives:(MTLPrimitiveType)p indirectBuffer:(MTLGPUAddress)a {
    uint64_t o = 0;
    XcmBuffer *b = xcm4BufferAt(a, &o);
    if (!b) { [_owner failed:@"indirect arguments at an address of no buffer"]; return; }
    [[self ready] drawPrimitives:p indirectBuffer:(id)b indirectBufferOffset:o];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexType:(MTLIndexType)t indexBuffer:(MTLGPUAddress)a indexBufferLength:(NSUInteger)l indirectBuffer:(MTLGPUAddress)args {
    uint64_t o = 0, ao = 0;
    XcmBuffer *ib = xcm4BufferAt(a, &o), *ab = xcm4BufferAt(args, &ao);
    if (!ib || !ab) { [_owner failed:@"indices or indirect arguments at an address of no buffer"]; return; }
    [[self ready] drawIndexedPrimitives:p indexType:t indexBuffer:(id)ib indexBufferOffset:o indirectBuffer:(id)ab indirectBufferOffset:ao];
}
- (void)executeCommandsInBuffer:(id)b withRange:(NSRange)r {
    if (![b isKindOfClass:[Xcm4IndirectCommandBuffer class]]) { [_owner failed:@"invalid indirect command buffer"]; return; }
    if (!_render || !_render->_handle) return;
    if (_vertex.table || _fragment.table) {
        XcmRenderEncoder *rr = _render;
        _vertex.apply(^(XcmBuffer *buf, uint64_t o, uint64_t st, NSUInteger i) {
            if (st != UINT64_MAX) xm2v_render_encoder_set_vertex_buffer_with_stride(rr->_handle, buf ? buf->_handle : nullptr, o, st, (uint32_t)i);
            else [rr setVertexBuffer:(id)buf offset:o atIndex:i];
        }, ^(XcmTexture *t, NSUInteger i) { [rr setVertexTexture:(id)t atIndex:i]; },
           ^(XcmSampler *s, NSUInteger i) { [rr setVertexSamplerState:(id)s atIndex:i]; });
        _fragment.apply(^(XcmBuffer *buf, uint64_t o, uint64_t st, NSUInteger i) { (void)st; [rr setFragmentBuffer:(id)buf offset:o atIndex:i]; },
                        ^(XcmTexture *t, NSUInteger i) { [rr setFragmentTexture:(id)t atIndex:i]; },
                        ^(XcmSampler *s, NSUInteger i) { [rr setFragmentSamplerState:(id)s atIndex:i]; });
    }
    [_owner->_cb retainResource:b];
    if (!xm2v_render_encoder_execute_icb(_render->_handle, ((Xcm4IndirectCommandBuffer *)b)->_handle, r.location, r.length))
        [_owner failed:[NSString stringWithFormat:@"render executeCommandsInBuffer: %s", xm2v_last_error() ?: "?"]];
    _drew = YES;
}
- (void)executeCommandsInBuffer:(id)b indirectBuffer:(MTLGPUAddress)a {
    if (![b isKindOfClass:[Xcm4IndirectCommandBuffer class]]) { [_owner failed:@"invalid indirect command buffer"]; return; }
    uint64_t o = 0;
    XcmBuffer *rb = xcm4BufferAt(a, &o);
    if (!rb) { [_owner failed:@"indirect range at an address of no buffer"]; return; }
    if (!_render || !_render->_handle) return;
    [_owner->_cb retainResource:b]; [_owner->_cb retainResource:rb];
    if (!xm2v_render_encoder_execute_icb_indirect(_render->_handle, ((Xcm4IndirectCommandBuffer *)b)->_handle, rb->_handle, o))
        [_owner failed:[NSString stringWithFormat:@"render executeCommandsInBuffer indirect: %s", xm2v_last_error() ?: "?"]];
    _drew = YES;
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i {
    if (_render && _render->_handle && !xm2v_render_encoder_set_object_tg_mem(_render->_handle, n, (uint32_t)i))
        [_owner failed:[NSString stringWithFormat:@"setObjectThreadgroupMemoryLength: %s", xm2v_last_error() ?: "?"]];
}
- (void)drawMeshThreadgroups:(MTLSize)n threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m {
    XcmRenderEncoder *r = [self readyMesh];
    if (!r || !r->_handle) return;
    if (!xm2v_render_encoder_draw_mesh_threadgroups(r->_handle, n.width, n.height, n.depth, o.width, o.height, o.depth, m.width, m.height, m.depth))
        [_owner failed:[NSString stringWithFormat:@"drawMeshThreadgroups: %s", xm2v_last_error() ?: "?"]];
}
- (void)drawMeshThreads:(MTLSize)n threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m {
    XcmRenderEncoder *r = [self readyMesh];
    if (!r || !r->_handle) return;
    if (!xm2v_render_encoder_draw_mesh_threads(r->_handle, n.width, n.height, n.depth, o.width, o.height, o.depth, m.width, m.height, m.depth))
        [_owner failed:[NSString stringWithFormat:@"drawMeshThreads: %s", xm2v_last_error() ?: "?"]];
}
- (void)drawMeshThreadgroupsWithIndirectBuffer:(MTLGPUAddress)a threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m {
    uint64_t off = 0;
    XcmBuffer *b = xcm4BufferAt(a, &off);
    if (!b) { [_owner failed:@"mesh indirect arguments at an address of no buffer"]; return; }
    XcmRenderEncoder *r = [self readyMesh];
    if (!r || !r->_handle) return;
    [_owner->_cb retainResource:b];
    if (!xm2v_render_encoder_draw_mesh_threadgroups_indirect(r->_handle, b->_handle, off, o.width, o.height, o.depth, m.width, m.height, m.depth))
        [_owner failed:[NSString stringWithFormat:@"drawMeshThreadgroupsWithIndirectBuffer: %s", xm2v_last_error() ?: "?"]];
}
- (void)dispatchThreadsPerTile:(MTLSize)n {
    XcmRenderEncoder *r = [self readyTile];
    if (!r || !r->_handle) return;
    if (!xm2v_render_encoder_dispatch_threads_per_tile(r->_handle, n.width, n.height, n.depth))
        [_owner failed:[NSString stringWithFormat:@"dispatchThreadsPerTile: %s", xm2v_last_error() ?: "?"]];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)n offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (_render && _render->_handle && !xm2v_render_encoder_set_tile_tg_mem(_render->_handle, n, o, (uint32_t)i))
        [_owner failed:[NSString stringWithFormat:@"setThreadgroupMemoryLength: %s", xm2v_last_error() ?: "?"]];
}
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)g afterStage:(MTLRenderStages)s intoHeap:(id)h atIndex:(NSUInteger)i {
    (void)g; (void)s;
    if (!_drew) {
        [_owner recordTimestamp:h atIndex:i beforeCurrent:YES];
    } else {
        if (!_endTimestamps) _endTimestamps = [NSMutableArray array];
        [_endTimestamps addObject:@[h ?: (id)[NSNull null], @(i)]];
    }
}

static MTLRenderStages xcm4RenderStages(MTLStages s) {
    MTLRenderStages r = (s & MTLStageVertex ? MTLRenderStageVertex : 0) | (s & MTLStageFragment ? MTLRenderStageFragment : 0);
    return r ?: (MTLRenderStageVertex | MTLRenderStageFragment);
}
- (void)barrierAfterQueueStages:(MTLStages)a beforeStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v {
    (void)a; (void)v;
    [_render waitForFence:xcm4Barrier(_owner->_device) beforeStages:xcm4RenderStages(b)];
}
- (void)barrierAfterEncoderStages:(MTLStages)a beforeEncoderStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v {
    (void)v;
    [_render memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures afterStages:xcm4RenderStages(a) beforeStages:xcm4RenderStages(b)];
}
- (void)updateFence:(id<MTLFence>)f afterEncoderStages:(MTLStages)a { if (f) [_render updateFence:f afterStages:xcm4RenderStages(a)]; }
- (void)waitForFence:(id<MTLFence>)f beforeEncoderStages:(MTLStages)b { if (f) [_render waitForFence:f beforeStages:xcm4RenderStages(b)]; }
- (void)endEncoding {
    if (_ended) return;
    [_render updateFence:xcm4Barrier(_owner->_device) afterStages:MTLRenderStageVertex | MTLRenderStageFragment];
    [_render endEncoding];
    _ended = YES;
    if (_owner->_encoder == self) _owner->_encoder = nil;
    for (NSArray *ts in _endTimestamps) {
        id h = ts[0] == (id)[NSNull null] ? nil : ts[0];
        [_owner recordTimestamp:h atIndex:[ts[1] unsignedIntegerValue] beforeCurrent:NO];
    }
    [_endTimestamps removeAllObjects];
}
@end

@implementation Xcm4CommandBuffer
- (id<MTLDevice>)device { return _device; }
- (void)failed:(NSString *)why {
    if (_failure) return;
    _failure = why;
    os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: Metal 4 command buffer %{public}s: %{public}s", self.label.UTF8String ?: "", why.UTF8String);
}
- (void)beginCommandBufferWithAllocator:(id)a { [self beginCommandBufferWithAllocator:a options:nil]; }
- (void)beginCommandBufferWithAllocator:(id)a options:(MTL4CommandBufferOptions *)o {
    _cb = (XcmCommandBuffer *)[xcm4Queue(_device) commandBuffer];
    _steps = [NSMutableArray array];
    if (_cb) [_steps addObject:_cb];
    _ended = NO;
    _encoder = nil;
    _failure = nil;
    _sets = [NSMutableArray array];
    _logState = o ? o.logState : nil;
    if (!_cb) [self failed:@"no command buffer"];
}
- (void)recordTimestamp:(id)heap atIndex:(NSUInteger)index beforeCurrent:(BOOL)beforeCurrent {
    if (![heap isKindOfClass:[Xcm4CounterHeap class]]) { [self failed:@"invalid counter heap"]; return; }
    Xcm4CounterHeap *h = (Xcm4CounterHeap *)heap;
    if (h->_type != MTL4CounterHeapTypeTimestamp || index >= h->_count) {
        [self failed:@"counter heap type or index out of range"]; return;
    }
    void (^writeBlock)(void) = [^{ [h writeNowAtIndex:index]; } copy];
    if (beforeCurrent && _cb && _steps.count > 0) {
        NSUInteger pos = [_steps indexOfObjectIdenticalTo:_cb];
        if (pos != NSNotFound) { [_steps insertObject:writeBlock atIndex:pos]; return; }
    }
    [_steps addObject:writeBlock];
    _cb = (XcmCommandBuffer *)[xcm4Queue(_device) commandBuffer];
    if (_cb) [_steps addObject:_cb];
    else [self failed:@"no command buffer"];
}
- (void)endCommandBuffer { [_encoder endEncoding]; _ended = YES; }
- (id)open:(Xcm4Encoder *)e {
    [_encoder endEncoding];
    if (!_cb || _ended) { NSLog(@"XnuCpuMetal: an encoder of a Metal 4 command buffer that is not being encoded"); return nil; }
    e->_owner = self;
    e->_updates = [NSMutableArray array];
    _encoder = e;
    return e;
}
- (id)computeCommandEncoder {
    Xcm4ComputeEncoder *e = [self open:[Xcm4ComputeEncoder new]];
    if (e) e->_waits = [NSMutableArray array];
    return e;
}
- (id)machineLearningCommandEncoder { [self failed:@"machine learning is not supported by this device"]; return nil; }
- (id)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)d { return [self renderCommandEncoderWithDescriptor:d options:MTL4RenderEncoderOptionNone]; }
- (id)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)d options:(MTL4RenderEncoderOptions)o {
    if (!d) return nil;
    Xcm4RenderEncoder *e = [self open:[Xcm4RenderEncoder new]];
    if (!e) return nil;
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    NSMutableSet *drawn = [NSMutableSet set];
    // A pass cut into encoders keeps its attachments between them
    auto cut = [&](MTLRenderPassAttachmentDescriptor *a) {
        if (a.texture) [drawn addObject:a.texture];
        if (a.resolveTexture) [drawn addObject:a.resolveTexture];
        if (!a.texture) return;
        if (o & MTL4RenderEncoderOptionResuming) a.loadAction = MTLLoadActionLoad;
        if (o & MTL4RenderEncoderOptionSuspending) { a.storeAction = MTLStoreActionStore; a.resolveTexture = nil; }
    };
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *a = [d.colorAttachments[i] copy];
        cut(a);
        p.colorAttachments[i] = a;
        e->_physColor[i] = [a copy];
        e->_finalColorStore[i] = a.storeAction;
    }
    MTLRenderPassDepthAttachmentDescriptor *da = [d.depthAttachment copy];
    MTLRenderPassStencilAttachmentDescriptor *sa = [d.stencilAttachment copy];
    cut(da); cut(sa);
    p.depthAttachment = da;
    p.stencilAttachment = sa;
    e->_finalDepthStore = da.storeAction;
    e->_finalStencilStore = sa.storeAction;
    p.renderTargetArrayLength = d.renderTargetArrayLength;
    p.renderTargetWidth = d.renderTargetWidth;
    p.renderTargetHeight = d.renderTargetHeight;
    p.defaultRasterSampleCount = d.defaultRasterSampleCount;
    p.visibilityResultBuffer = d.visibilityResultBuffer;
    p.tileWidth = d.tileWidth;
    p.tileHeight = d.tileHeight;
    p.imageblockSampleLength = d.imageblockSampleLength;
    p.threadgroupMemoryLength = d.threadgroupMemoryLength;
    p.rasterizationRateMap = d.rasterizationRateMap;
    MTLSamplePosition sp[16] = {};
    NSUInteger spn = [d getSamplePositions:nullptr count:0];
    if (spn > 0 && spn <= 16) {
        [d getSamplePositions:sp count:spn];
        [p setSamplePositions:sp count:spn];
    }
    e->_passDesc = [p copy];
    e->_depth = da.texture.pixelFormat;
    e->_stencil = sa.texture.pixelFormat;
    e->_render = (XcmRenderEncoder *)[_cb renderCommandEncoderWithDescriptor:p];
    if (!e->_render) [self failed:[NSString stringWithFormat:@"render pass: %s", xm2v_last_error() ?: "?"]];
    XcmRenderEncoder *r = e->_render;
    xcm4EachResident(_device, _sets, ^(id<MTLResource> x) {
        if ([drawn containsObject:x]) return;
        MTLResourceUsage u = MTLResourceUsageRead;
        if (![x isKindOfClass:[XcmTexture class]] || (((XcmTexture *)x)->_usage & MTLTextureUsageShaderWrite)) u |= MTLResourceUsageWrite;
        [r useResource:x usage:u stages:MTLRenderStageVertex | MTLRenderStageFragment];
    });
    return e;
}
- (void)useResidencySet:(id)s { if (s) [_sets addObject:s]; }
- (void)useResidencySets:(const id *)s count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self useResidencySet:s[i]]; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}
- (void)writeTimestampIntoHeap:(id)h atIndex:(NSUInteger)i {
    [_encoder endEncoding];
    [self recordTimestamp:h atIndex:i beforeCurrent:NO];
}
- (void)resolveCounterHeap:(id)h withRange:(NSRange)r intoBuffer:(MTL4BufferRange)b waitFence:(id)w updateFence:(id)u {
    [_encoder endEncoding];
    if (![h isKindOfClass:[Xcm4CounterHeap class]]) { [self failed:@"invalid counter heap"]; return; }
    Xcm4CounterHeap *ch = (Xcm4CounterHeap *)h;
    if (r.location > ch->_count || r.length > ch->_count - r.location) {
        [self failed:@"counter heap resolve range out of bounds"]; return;
    }
    if (!r.length) return;
    uint64_t dstOff = 0;
    XcmBuffer *dst = xcm4BufferAt(b.bufferAddress, &dstOff);
    NSUInteger bytes = r.length * sizeof(uint64_t);
    if (!dst || b.length < bytes || dstOff + bytes > dst->_length) {
        [self failed:@"resolve buffer range invalid or too small"]; return;
    }
    XcmBlitEncoder *bl = (XcmBlitEncoder *)[_cb blitCommandEncoder];
    if (!bl) { [self failed:@"no blit encoder for counter resolve"]; return; }
    if (w) [bl waitForFence:w];
    [bl copyFromBuffer:(id)ch->_buf sourceOffset:r.location * sizeof(uint64_t)
              toBuffer:(id)dst destinationOffset:(NSUInteger)dstOff size:bytes];
    if (u) [bl updateFence:u];
    [bl updateFence:xcm4Barrier(_device)];
    [bl endEncoding];
}
@end

/* ======================== Queues ======================== */

// When a batch began and ended as the CPU saw it: the bridge reads no GPU clock.
@interface Xcm4CommitFeedback : NSObject
@property (nonatomic) NSError *error;
@property (nonatomic) NSArray *logs;        // (Metal's own has them, for shader logging)
@property (nonatomic) CFTimeInterval GPUStartTime, GPUEndTime;
@end
@implementation Xcm4CommitFeedback
@end

// What Metal keeps of -[MTL4CommitOptions addFeedbackHandler:]
@interface NSObject (XcmCommitFeedbackDispatch)
- (void)executeBlocksWithCommitFeedback:(id<MTL4CommitFeedback>)feedback;
@end
@interface MTL4CommitOptions (XcmCommitFeedbackDispatch)
- (id)commitFeedbackDispatch;       // nil without a handler
@end

static double xcm4Now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

// The highest value of each event that work handed to the GPU will signal: work after it, on the same queue of the
// bridge's, needs no wait for it. And what waits for an event nothing has signaled yet.
static std::mutex gM4EventsLock;
static NSMapTable *gM4Signaled;         // weak event -> NSNumber
static NSMapTable *gM4Waiters;          // weak event -> array of @[value, block]
static void xcm4EventsOpen() {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        gM4Signaled = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
                                            valueOptions:NSPointerFunctionsStrongMemory];
        gM4Waiters = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsStrongMemory | NSPointerFunctionsObjectPointerPersonality
                                           valueOptions:NSPointerFunctionsStrongMemory];
    });
}
// Work that signals `value` was handed to the GPU, or the event has it.
static void xcm4EventReaches(id event, uint64_t value) {
    if (!gM4Signaled) return;       // no Metal 4 queue in this process
    NSMutableArray *ready = [NSMutableArray array];
    {
        std::lock_guard<std::mutex> lk(gM4EventsLock);
        if ([[gM4Signaled objectForKey:event] unsignedLongLongValue] < value) [gM4Signaled setObject:@(value) forKey:event];
        NSMutableArray *waiters = [gM4Waiters objectForKey:event];
        for (NSArray *w in waiters.copy)
            if ([w[0] unsignedLongLongValue] <= value) { [ready addObject:w[1]]; [waiters removeObject:w]; }
        if (waiters && !waiters.count) [gM4Waiters removeObjectForKey:event];
    }
    for (void (^go)(void) in ready) go();
}

@interface Xcm4Queue : XcmObject {
@public
    id _device;
    dispatch_queue_t _feedback;
    dispatch_queue_t _work;         // commits, signals and waits in the order they were made
    NSHashTable *_drawnBy;          // its command buffers the GPU may still have
    NSCountedSet *_sets;
}
@end
@implementation Xcm4Queue
- (instancetype)init {
    if ((self = [super init])) {
        _work = dispatch_queue_create("xcm4.queue", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        _drawnBy = [NSHashTable weakObjectsHashTable];
        _sets = [NSCountedSet set];
        xcm4EventsOpen();
    }
    return self;
}
- (void)dealloc { for (id s in _sets.allObjects) while ([_sets containsObject:s]) [self removeResidencySet:s]; }
- (id<MTLDevice>)device { return _device; }
- (void)commit:(const id *)buffers count:(NSUInteger)n { [self commit:buffers count:n options:nil]; }
- (void)commit:(const id *)buffers count:(NSUInteger)n options:(MTL4CommitOptions *)options {
    id handlers = [options commitFeedbackDispatch];
    NSMutableArray *steps = [NSMutableArray array];
    NSMutableArray<XcmCommandBuffer *> *cbs = [NSMutableArray array];
    NSString *failure = nil;
    for (NSUInteger i = 0; i < n; i++) {
        Xcm4CommandBuffer *b = buffers[i];
        if (!b->_cb || !b->_ended) failure = failure ?: @"a command buffer that was not begun and ended";
        failure = failure ?: b->_failure;
        if (b->_cb && b->_ended) {
            for (id s in b->_steps) {
                [steps addObject:s];
                if ([s isKindOfClass:[XcmCommandBuffer class]]) [cbs addObject:s];
            }
        }
        b->_cb = nil;       // the program may begin it again at once
        b->_steps = nil;
    }
    if (failure) {
        // None of it: a frame with a part missing is worse than none
        Xcm4CommitFeedback *f = [Xcm4CommitFeedback new];
        f.error = xcm4Error(failure);
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: Metal 4 commit not done: %{public}s", failure.UTF8String);
        dispatch_async(_work, ^{ dispatch_async(_feedback, ^{ [handlers executeBlocksWithCommitFeedback:(id)f]; }); });
        return;
    }
    @synchronized(_drawnBy) { for (id cb in cbs) [_drawnBy addObject:cb]; }
    dispatch_queue_t feedback = _feedback;
    dispatch_async(_work, ^{
        dispatch_group_t done = handlers ? dispatch_group_create() : nil;
        const double start = xcm4Now();
        XcmCommandBuffer *lastCb = nil;
        for (id step in steps) {
            if ([step isKindOfClass:[XcmCommandBuffer class]]) {
                XcmCommandBuffer *cb = (XcmCommandBuffer *)step;
                if (done) {
                    dispatch_group_enter(done);
                    [cb addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_group_leave(done); }];
                }
                [cb commit];
                lastCb = cb;
            } else {
                if (lastCb) [lastCb waitUntilCompleted];
                ((void (^)(void))step)();
            }
        }
        if (done) dispatch_group_notify(done, feedback, ^{
            Xcm4CommitFeedback *f = [Xcm4CommitFeedback new];
            f.GPUStartTime = start;
            f.GPUEndTime = xcm4Now();
            for (XcmCommandBuffer *cb in cbs) f.error = f.error ?: cb.error;
            [handlers executeBlocksWithCommitFeedback:(id)f];
        });
    });
}
- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    dispatch_async(_work, ^{
        XcmCommandBuffer *cb = (XcmCommandBuffer *)[xcm4Queue(_device) commandBuffer];
        [cb encodeSignalEvent:event value:value];
        [cb commit];
    });
}
- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    dispatch_queue_t work = _work;
    dispatch_async(_work, ^{
        BOOL shared = [(id)event isKindOfClass:[XcmSharedEvent class]];
        if (shared && ((XcmSharedEvent *)event).signaledValue >= value) return;
        {
            std::lock_guard<std::mutex> lk(gM4EventsLock);
            if ([[gM4Signaled objectForKey:event] unsignedLongLongValue] >= value) return;
            NSMutableArray *waiters = [gM4Waiters objectForKey:event];
            if (!waiters) [gM4Waiters setObject:(waiters = [NSMutableArray array]) forKey:event];
            dispatch_suspend(work);     // after this block: nothing more of this queue until the event is there
            [waiters addObject:@[@(value), ^{ dispatch_resume(work); }]];
        }
        if (shared) {                   // signaled by the CPU or another process
            XcmSharedEvent *e = (XcmSharedEvent *)event;
            static MTLSharedEventListener *listener;
            static dispatch_once_t once;
            dispatch_once(&once, ^{ listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_queue_create("xcm4.events", DISPATCH_QUEUE_SERIAL)]; });
            [e notifyListener:listener atValue:value block:^(id<MTLSharedEvent> ev, uint64_t v) { xcm4EventReaches(ev, v); }];
        }
    });
}
- (void)waitForDrawable:(id)d { (void)d; }      // its texture is the program's alone from -nextDrawable on
// The drawable is shown as soon as the program presents it, which it may from here on: its pixels have to be there.
- (void)signalDrawable:(id)d {
    (void)d;
    dispatch_sync(_work, ^{});
    NSArray *all;
    @synchronized(_drawnBy) { all = _drawnBy.allObjects; [_drawnBy removeAllObjects]; }
    for (XcmCommandBuffer *cb in all) [cb waitUntilCompleted];
}
- (void)addResidencySet:(id)s {
    if (!s) return;
    std::lock_guard<std::mutex> lk(gM4SetsLock);
    XcmDeviceState *st = xcmState(_device);
    if (!st) return;
    if (!st->m4QueueSets) st->m4QueueSets = [NSCountedSet set];
    [_sets addObject:s];
    [st->m4QueueSets addObject:s];
}
- (void)addResidencySets:(const id *)s count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self addResidencySet:s[i]]; }
- (void)removeResidencySet:(id)s {
    if (!s) return;
    std::lock_guard<std::mutex> lk(gM4SetsLock);
    if (![_sets containsObject:s]) return;
    [_sets removeObject:s];
    XcmDeviceState *st = xcmState(_device);
    if (st && st->m4QueueSets) [st->m4QueueSets removeObject:s];
}
- (void)removeResidencySets:(const id *)s count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self removeResidencySet:s[i]]; }
- (void)updateTextureMappings:(id)t heap:(id)h operations:(const MTL4UpdateSparseTextureMappingOperation *)ops count:(NSUInteger)n {
    if (!n || !ops || ![t isKindOfClass:[XcmTexture class]]) return;
    XcmTexture *xt = (XcmTexture *)t;
    std::vector<MTL4UpdateSparseTextureMappingOperation> copy(ops, ops + n);
    dispatch_async(_work, ^{
        (void)h;
        XcmCommandBuffer *cb = (XcmCommandBuffer *)[xcm4Queue(_device) commandBuffer];
        if (!cb) return;
        id<MTLResourceStateCommandEncoder> rse = [cb resourceStateCommandEncoder];
        if (!rse) return;
        [rse waitForFence:xcm4Barrier(_device)];
        for (const auto &op : copy) {
            [rse updateTextureMapping:(id<MTLTexture>)xt mode:op.mode region:op.textureRegion
                             mipLevel:op.textureLevel slice:op.textureSlice];
        }
        [rse updateFence:xcm4Barrier(_device)];
        [rse endEncoding];
        [cb commit];
    });
}
- (void)copyTextureMappingsFromTexture:(id)s toTexture:(id)d operations:(const MTL4CopySparseTextureMappingOperation *)ops count:(NSUInteger)n {
    if (!n || !ops || ![s isKindOfClass:[XcmTexture class]] || ![d isKindOfClass:[XcmTexture class]]) return;
    XcmTexture *src = (XcmTexture *)s, *dst = (XcmTexture *)d;
    std::vector<MTL4CopySparseTextureMappingOperation> copy(ops, ops + n);
    dispatch_async(_work, ^{
        XcmCommandBuffer *cb = (XcmCommandBuffer *)[xcm4Queue(_device) commandBuffer];
        if (!cb) return;
        // 1. Map destination tiles (source tiles stay mapped per Metal 4 spec).
        id<MTLResourceStateCommandEncoder> rse = [cb resourceStateCommandEncoder];
        if (rse) {
            [rse waitForFence:xcm4Barrier(_device)];
            for (const auto &op : copy) {
                MTLRegion dstReg = MTLRegionMake3D(op.destinationOrigin.x, op.destinationOrigin.y, op.destinationOrigin.z,
                                                   op.sourceRegion.size.width, op.sourceRegion.size.height, op.sourceRegion.size.depth);
                [rse updateTextureMapping:(id<MTLTexture>)dst mode:MTLSparseTextureMappingModeMap region:dstReg
                                 mipLevel:op.destinationLevel slice:op.destinationSlice];
            }
            [rse updateFence:xcm4Barrier(_device)];
            [rse endEncoding];
        }
        // 2. Copy tile pixel data from source to destination on the GPU.
        uint64_t tw = 1, th = 1, td = 1;
        NSInteger page = dst->_placementSparsePageSize ? dst->_placementSparsePageSize : 101;
        xm2v_device_sparse_tile_size(xcmDeviceHandle(_device), (uint64_t)dst->_textureType, (uint64_t)dst->_pixelFormat,
                                     MAX(dst->_sampleCount, 1ul), (uint64_t)page, &tw, &th, &td);
        XcmBlitEncoder *bl = (XcmBlitEncoder *)[cb blitCommandEncoder];
        if (bl) {
            [bl waitForFence:xcm4Barrier(_device)];
            for (const auto &op : copy) {
                NSUInteger srcW = MAX(1ul, src->_width >> op.sourceLevel);
                NSUInteger srcH = MAX(1ul, src->_height >> op.sourceLevel);
                NSUInteger srcD = MAX(1ul, src->_depth >> op.sourceLevel);
                NSUInteger sx = op.sourceRegion.origin.x * tw, sy = op.sourceRegion.origin.y * th, sz = op.sourceRegion.origin.z * td;
                NSUInteger dx = op.destinationOrigin.x * tw, dy = op.destinationOrigin.y * th, dz = op.destinationOrigin.z * td;
                NSUInteger cw = MIN(op.sourceRegion.size.width * tw, srcW > sx ? srcW - sx : 0);
                NSUInteger ch = MIN(op.sourceRegion.size.height * th, srcH > sy ? srcH - sy : 0);
                NSUInteger cd = MIN(op.sourceRegion.size.depth * td, srcD > sz ? srcD - sz : 0);
                if (cw && ch && cd) {
                    [bl copyFromTexture:(id<MTLTexture>)src sourceSlice:op.sourceSlice sourceLevel:op.sourceLevel
                           sourceOrigin:MTLOriginMake(sx, sy, sz) sourceSize:MTLSizeMake(cw, ch, cd)
                              toTexture:(id<MTLTexture>)dst destinationSlice:op.destinationSlice destinationLevel:op.destinationLevel
                      destinationOrigin:MTLOriginMake(dx, dy, dz)];
                }
            }
            [bl updateFence:xcm4Barrier(_device)];
            [bl endEncoding];
        }
        [cb commit];
    });
}
- (void)updateBufferMappings:(id)b heap:(id)h operations:(const MTL4UpdateSparseBufferMappingOperation *)ops count:(NSUInteger)n {
    if (!n || !ops || ![b isKindOfClass:[XcmBuffer class]]) return;
    XcmBuffer *xb = (XcmBuffer *)b;
    XcmHeap *xh = [h isKindOfClass:[XcmHeap class]] ? (XcmHeap *)h : nil;
    std::vector<MTL4UpdateSparseBufferMappingOperation> copy(ops, ops + n);
    dispatch_async(_work, ^{
        uint64_t pageBytes = xm2v_device_sparse_tile_size_in_bytes(xcmDeviceHandle(_device), (uint64_t)(xb->_placementSparsePageSize ?: 101));
        if (!pageBytes) pageBytes = 16384;
        XcmCommandBuffer *cb = (XcmCommandBuffer *)[xcm4Queue(_device) commandBuffer];
        if (!cb) return;
        XcmBlitEncoder *bl = (XcmBlitEncoder *)[cb blitCommandEncoder];
        if (!bl) return;
        [bl waitForFence:xcm4Barrier(_device)];
        for (const auto &op : copy) {
            uint64_t off = op.bufferRange.location * pageBytes;
            uint64_t len = op.bufferRange.length * pageBytes;
            if (off >= xb->_length) continue;
            if (len > xb->_length - off) len = xb->_length - off;
            if (!len) continue;
            if (op.mode == MTLSparseTextureMappingModeUnmap) {
                [bl fillBuffer:(id<MTLBuffer>)xb range:NSMakeRange((NSUInteger)off, (NSUInteger)len) value:0];
            } else if (xh) {
                XcmBuffer *hb = [xh ensureSparseBackingBuffer];
                uint64_t hoff = op.heapOffset * pageBytes;
                if (hb && hoff < hb->_length) {
                    uint64_t clen = MIN(len, hb->_length - hoff);
                    [bl copyFromBuffer:(id<MTLBuffer>)hb sourceOffset:(NSUInteger)hoff
                              toBuffer:(id<MTLBuffer>)xb destinationOffset:(NSUInteger)off size:(NSUInteger)clen];
                }
            }
        }
        [bl updateFence:xcm4Barrier(_device)];
        [bl endEncoding];
        [cb commit];
    });
}
- (void)copyBufferMappingsFromBuffer:(id)s toBuffer:(id)d operations:(const MTL4CopySparseBufferMappingOperation *)ops count:(NSUInteger)n {
    if (!n || !ops || ![s isKindOfClass:[XcmBuffer class]] || ![d isKindOfClass:[XcmBuffer class]]) return;
    XcmBuffer *src = (XcmBuffer *)s, *dst = (XcmBuffer *)d;
    std::vector<MTL4CopySparseBufferMappingOperation> copy(ops, ops + n);
    dispatch_async(_work, ^{
        uint64_t pageBytes = xm2v_device_sparse_tile_size_in_bytes(xcmDeviceHandle(_device), (uint64_t)(src->_placementSparsePageSize ?: 101));
        if (!pageBytes) pageBytes = 16384;
        XcmCommandBuffer *cb = (XcmCommandBuffer *)[xcm4Queue(_device) commandBuffer];
        if (!cb) return;
        XcmBlitEncoder *bl = (XcmBlitEncoder *)[cb blitCommandEncoder];
        if (!bl) return;
        [bl waitForFence:xcm4Barrier(_device)];
        for (const auto &op : copy) {
            uint64_t soff = op.sourceRange.location * pageBytes;
            uint64_t doff = op.destinationOffset * pageBytes;
            uint64_t len = op.sourceRange.length * pageBytes;
            if (soff >= src->_length || doff >= dst->_length) continue;
            len = MIN(len, MIN(src->_length - soff, dst->_length - doff));
            if (len) {
                [bl copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
                          toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff size:(NSUInteger)len];
            }
        }
        [bl updateFence:xcm4Barrier(_device)];
        [bl endEncoding];
        [cb commit];
    });
}
@end

/* ======================== Binary functions, Serializers & Archives ======================== */

@interface Xcm4BinaryFunction : XcmObject {
@public
    id _device;
    id<MTLFunction> _fn;
    NSString *_name;
    MTLFunctionType _functionType;
    MTL4BinaryFunctionOptions _options;
}
@end
@implementation Xcm4BinaryFunction
- (NSString *)name { return _name; }
- (MTLFunctionType)functionType { return _functionType; }
@end

@interface Xcm4FunctionHandle : NSObject {
@public
    id _device;
    NSString *_name;
    MTLFunctionType _functionType;
    uint64_t _resourceID;
}
@end
@implementation Xcm4FunctionHandle
- (id<MTLDevice>)device { return _device; }
- (NSString *)name { return _name; }
- (MTLFunctionType)functionType { return _functionType; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{_resourceID}; }
@end

@interface Xcm4PipelineDataSetSerializer : XcmObject {
@public
    id _device;
    MTL4PipelineDataSetSerializerConfiguration _config;
    NSMutableArray<NSData *> *_metallibs;
    NSMutableDictionary<NSString *, NSDictionary *> *_entries;   // key -> metadata dict
}
- (void)captureFunction:(id<MTLFunction>)fn kind:(NSString *)kind label:(NSString *)label extra:(NSDictionary *)extra;
@end
@implementation Xcm4PipelineDataSetSerializer
- (NSNumber *)internMetallib:(NSData *)data {
    if (!data.length) return nil;
    for (NSUInteger i = 0; i < _metallibs.count; i++) {
        if ([_metallibs[i] isEqualToData:data]) return @(i);
    }
    NSUInteger idx = _metallibs.count;
    [_metallibs addObject:[data copy]];
    return @(idx);
}
- (void)captureFunction:(id<MTLFunction>)fn kind:(NSString *)kind label:(NSString *)label extra:(NSDictionary *)extra {
    if (!fn) return;
    @synchronized(self) {
        NSMutableDictionary *entry = [NSMutableDictionary dictionaryWithDictionary:extra ?: @{}];
        entry[@"kind"] = kind;
        if (label) entry[@"label"] = label;
        if (fn.name) entry[@"fnName"] = fn.name;
        if ([fn isKindOfClass:[XcmFunction class]]) {
            XcmFunction *xf = (XcmFunction *)fn;
            NSData *ml = xf->_library ? xf->_library->_metallibData : nil;
            NSNumber *libIdx = [self internMetallib:ml];
            if (libIdx) entry[@"libIdx"] = libIdx;
        }
        NSString *key = [NSString stringWithFormat:@"%@:%@", kind, label ?: (fn.name ?: @"")];
        _entries[key] = entry;
    }
}
- (BOOL)serializeAsArchiveAndFlushToURL:(NSURL *)url error:(NSError **)error {
    if (!url) {
        if (error) *error = xcm4Error(@"missing archive URL");
        return NO;
    }
    if (!(_config & MTL4PipelineDataSetSerializerConfigurationCaptureBinaries)) {
        if (error) *error = xcm4Error(@"serializer was not configured with CaptureBinaries");
        return NO;
    }
    NSDictionary *payload;
    @synchronized(self) {
        payload = @{
            @"magic": @"XCM4ARC1",
            @"metallibs": [_metallibs copy],
            @"entries": [_entries copy],
        };
    }
    NSError *e = nil;
    NSData *bin = [NSPropertyListSerialization dataWithPropertyList:payload format:NSPropertyListBinaryFormat_v1_0 options:0 error:&e];
    if (!bin) { if (error) *error = e; return NO; }
    BOOL ok = [bin writeToURL:url options:NSDataWritingAtomic error:&e];
    if (!ok && error) *error = e;
    return ok;
}
- (NSData *)serializeAsPipelinesScriptWithError:(NSError **)error {
    if (!(_config & MTL4PipelineDataSetSerializerConfigurationCaptureDescriptors)) {
        if (error) *error = xcm4Error(@"serializer was not configured with CaptureDescriptors");
        return nil;
    }
    NSDictionary *payload;
    @synchronized(self) {
        payload = @{
            @"magic": @"XCM4SCR1",
            @"entries": [_entries copy],
        };
    }
    return [NSJSONSerialization dataWithJSONObject:payload options:0 error:error];
}
@end

@class Xcm4Compiler;

@interface Xcm4Archive : XcmObject {
@public
    id _device;
    Xcm4Compiler *_compiler;
    NSArray<id<MTLLibrary>> *_libraries;
    NSDictionary<NSString *, NSDictionary *> *_entries;
    NSMutableDictionary<NSString *, id> *_cache;
}
@end

/* ======================== Compiler ======================== */

@interface Xcm4CompilerTask : NSObject {
@public
    id _compiler;
    dispatch_group_t _group;
    std::atomic<long> _status;
}
@end
@implementation Xcm4CompilerTask
- (id)compiler { return _compiler; }
- (MTL4CompilerTaskStatus)status { return (MTL4CompilerTaskStatus)_status.load(); }
- (void)waitUntilCompleted { dispatch_group_wait(_group, DISPATCH_TIME_FOREVER); }
@end

@interface Xcm4Compiler : XcmObject {
@public
    id _device;
    Xcm4PipelineDataSetSerializer *_serializer;
}
@end
@implementation Xcm4Compiler
- (id<MTLDevice>)device { return _device; }
- (id)pipelineDataSetSerializer { return _serializer; }
static NSError *xcm4CannotCompile(NSString *what) {
    return [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
                           userInfo:@{NSLocalizedDescriptionKey: [what stringByAppendingString:@" is not supported by this device"]}];
}
static id<MTLFunction> xcm4Function(id device, MTL4FunctionDescriptor *d, NSError **error) NS_RETURNS_RETAINED;
static id<MTLFunction> xcm4Function(id device, MTL4FunctionDescriptor *d, NSError **error) {
    MTLFunctionConstantValues *constants = nil;
    NSString *special = nil;
    if ([d isKindOfClass:[MTL4SpecializedFunctionDescriptor class]]) {
        constants = ((MTL4SpecializedFunctionDescriptor *)d).constantValues;
        special = ((MTL4SpecializedFunctionDescriptor *)d).specializedName;
        d = ((MTL4SpecializedFunctionDescriptor *)d).functionDescriptor;
    }
    if ([d isKindOfClass:[MTL4StitchedFunctionDescriptor class]]) {
        MTL4StitchedFunctionDescriptor *sd = (MTL4StitchedFunctionDescriptor *)d;
        if (!sd.functionGraph || !sd.functionDescriptors.count) {
            if (error) *error = xcm4Error(@"stitched function descriptor requires a graph and functions");
            return nil;
        }
        NSMutableArray<id<MTLFunction>> *fns = [NSMutableArray array];
        for (MTL4FunctionDescriptor *sub in sd.functionDescriptors) {
            id<MTLFunction> sf = xcm4Function(device, sub, error);
            if (!sf) return nil;
            [fns addObject:sf];
        }
        MTLStitchedLibraryDescriptor *sld = [MTLStitchedLibraryDescriptor new];
        sld.functionGraphs = @[sd.functionGraph];
        sld.functions = fns;
        id<MTLLibrary> slib = [(id<MTLDevice>)device newLibraryWithStitchedDescriptor:sld error:error];
        if (!slib) return nil;
        NSString *gname = sd.functionGraph.functionName;
        id<MTLFunction> f = nil;
        if (constants || special) {
            MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
            fd.name = gname; fd.specializedName = special; fd.constantValues = constants;
            f = [slib newFunctionWithDescriptor:fd error:error];
        } else {
            f = [slib newFunctionWithName:gname];
        }
        if (!f && error && !*error)
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound
                                     userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"no stitched function %@", gname]}];
        return f;
    }
    if (![d isKindOfClass:[MTL4LibraryFunctionDescriptor class]]) {
        if (error) *error = xcm4CannotCompile([NSString stringWithFormat:@"a function from a %@", d ? NSStringFromClass([d class]) : @"missing descriptor"]);
        return nil;
    }
    MTL4LibraryFunctionDescriptor *l = (MTL4LibraryFunctionDescriptor *)d;
    id<MTLFunction> f = nil;
    if (constants || special) {
        MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
        fd.name = l.name; fd.specializedName = special; fd.constantValues = constants;
        f = [l.library newFunctionWithDescriptor:fd error:error];
    } else {
        f = [l.library newFunctionWithName:l.name];
    }
    if (!f && error && !*error)
        *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound
                                 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"no function %@ in the library", l.name]}];
    return f;
}
static MTLLinkedFunctions *xcm4Linked(id device, MTL4StaticLinkingDescriptor *d, MTL4PipelineStageDynamicLinkingDescriptor *dyn, NSError **error) {
    if (!d.functionDescriptors.count && !d.privateFunctionDescriptors.count && !dyn.binaryLinkedFunctions.count) return nil;
    NSMutableArray *pub = [NSMutableArray array], *priv = [NSMutableArray array], *bin = [NSMutableArray array];
    for (MTL4FunctionDescriptor *f in d.functionDescriptors) { id x = xcm4Function(device, f, error); if (!x) return nil; [pub addObject:x]; }
    for (MTL4FunctionDescriptor *f in d.privateFunctionDescriptors) { id x = xcm4Function(device, f, error); if (!x) return nil; [priv addObject:x]; }
    for (id bf in dyn.binaryLinkedFunctions) {
        if (![bf isKindOfClass:[Xcm4BinaryFunction class]] || !((Xcm4BinaryFunction *)bf)->_fn) {
            if (error) *error = xcm4Error(@"invalid binary function in dynamic linking descriptor");
            return nil;
        }
        [bin addObject:((Xcm4BinaryFunction *)bf)->_fn];
    }
    MTLLinkedFunctions *l = [MTLLinkedFunctions linkedFunctions];
    if (pub.count) l.functions = pub;
    if (priv.count) l.privateFunctions = priv;
    if (bin.count) l.binaryFunctions = bin;
    if (d.groups.count && error) *error = xcm4CannotCompile(@"a group of linked functions");
    return l;
}
- (id)task:(void (^)(void))work NS_RETURNS_RETAINED {
    Xcm4CompilerTask *t = [Xcm4CompilerTask new];
    t->_compiler = self;
    t->_group = dispatch_group_create();
    t->_status = MTL4CompilerTaskStatusScheduled;
    dispatch_group_async(t->_group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        t->_status = MTL4CompilerTaskStatusCompiling;
        work();
        t->_status = MTL4CompilerTaskStatusFinished;
    });
    return t;
}

- (id)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)d error:(NSError **)error { return [_device newLibraryWithSource:d.source options:d.options error:error]; }
- (id)newDynamicLibrary:(id)l error:(NSError **)error {
    Xm2vDevice *xd = xcmDeviceHandle(_device);
    if (!xd || ![l isKindOfClass:[XcmLibrary class]] || !((XcmLibrary *)l)->_handle) {
        if (error) *error = xcm4Error(@"invalid library for dynamic library");
        return nil;
    }
    Xm2vDynamicLibrary *h = xm2v_dynamic_library_new(xd, ((XcmLibrary *)l)->_handle);
    if (!h) {
        if (error) *error = xcm4Error([NSString stringWithFormat:@"newDynamicLibrary: %s", xm2v_last_error() ?: "?"]);
        return nil;
    }
    Xcm4DynamicLibrary *dl = [Xcm4DynamicLibrary new];
    dl->_device = _device; dl->_handle = h;
    Protocol *p = objc_getProtocol("MTLDynamicLibrary");
    if (p) class_addProtocol([Xcm4DynamicLibrary class], p);
    return dl;
}
- (id)newDynamicLibraryWithURL:(NSURL *)u error:(NSError **)error {
    Xm2vDevice *xd = xcmDeviceHandle(_device);
    if (!xd || !u) {
        if (error) *error = xcm4Error(@"invalid URL for dynamic library");
        return nil;
    }
    Xm2vDynamicLibrary *h = xm2v_dynamic_library_new_with_url(xd, u.fileSystemRepresentation);
    if (!h) {
        if (error) *error = xcm4Error([NSString stringWithFormat:@"newDynamicLibraryWithURL: %s", xm2v_last_error() ?: "?"]);
        return nil;
    }
    Xcm4DynamicLibrary *dl = [Xcm4DynamicLibrary new];
    dl->_device = _device; dl->_handle = h;
    Protocol *p = objc_getProtocol("MTLDynamicLibrary");
    if (p) class_addProtocol([Xcm4DynamicLibrary class], p);
    return dl;
}

- (id)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d compilerTaskOptions:(id)o error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:d dynamicLinkingDescriptor:nil compilerTaskOptions:o error:error];
}
- (id)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)dyn
                        compilerTaskOptions:(MTL4CompilerTaskOptions *)o error:(NSError **)error {
    for (id<MTL4Archive> arc in o.lookupArchives) {
        NSError *ae = nil;
        id hit = dyn ? [arc newComputePipelineStateWithDescriptor:d dynamicLinkingDescriptor:dyn error:&ae]
                     : [arc newComputePipelineStateWithDescriptor:d error:&ae];
        if (hit) return hit;
    }
    NSError *e = nil;
    id<MTLFunction> f = xcm4Function(_device, d.computeFunctionDescriptor, &e);
    MTLLinkedFunctions *linked = e ? nil : xcm4Linked(_device, d.staticLinkingDescriptor, dyn, &e);
    BOOL supportIcb = (d.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled);
    std::vector<Xm2vDynamicLibrary *> pre;
    for (id dl in dyn.preloadedLibraries)
        if ([dl isKindOfClass:[Xcm4DynamicLibrary class]] && ((Xcm4DynamicLibrary *)dl)->_handle)
            pre.push_back(((Xcm4DynamicLibrary *)dl)->_handle);
    id p = nil;
    if (f && !e) {
        if (supportIcb || !pre.empty()) {
            std::vector<Xm2vFunction *> pub, priv;
            auto pushF = [](NSArray<id<MTLFunction>> *arr, std::vector<Xm2vFunction *> &dst) {
                for (id x in arr)
                    if ([x isKindOfClass:[XcmFunction class]] && ((XcmFunction *)x)->_handle)
                        dst.push_back(((XcmFunction *)x)->_handle);
            };
            if (linked) { pushF(linked.functions, pub); pushF(linked.binaryFunctions, pub); pushF(linked.privateFunctions, priv); }
            Xm2vComputePipeline *h = xm2v_compute_pipeline_new_ex(
                xcmDeviceHandle(_device), ((XcmFunction *)f)->_handle,
                pub.empty() ? nullptr : pub.data(), (uint32_t)pub.size(),
                priv.empty() ? nullptr : priv.data(), (uint32_t)priv.size(),
                pre.empty() ? nullptr : pre.data(), (uint32_t)pre.size(), supportIcb);
            if (!h) e = xcm4Error([NSString stringWithFormat:@"compute pipeline: %s", xm2v_last_error() ?: "?"]);
            else { p = [[XcmComputePipeline alloc] initWithHandle:h device:_device]; [p setLabel:d.label]; }
        } else {
            MTLComputePipelineDescriptor *c = [MTLComputePipelineDescriptor new];
            if (d.label) c.label = d.label;     // (Metal's descriptor asserts that it is not nil)
            c.computeFunction = f;
            c.threadGroupSizeIsMultipleOfThreadExecutionWidth = d.threadGroupSizeIsMultipleOfThreadExecutionWidth;
            c.maxTotalThreadsPerThreadgroup = d.maxTotalThreadsPerThreadgroup;
            if (linked) c.linkedFunctions = linked;
            p = [_device newComputePipelineStateWithDescriptor:c options:MTLPipelineOptionNone reflection:nil error:&e];
            [p setLabel:d.label];
        }
        if (p && _serializer) [_serializer captureFunction:f kind:@"compute" label:d.label extra:nil];
    }
    if (error) *error = p ? nil : e;
    return p;
}

- (id)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)d compilerTaskOptions:(id)o error:(NSError **)error {
    return [self newRenderPipelineStateWithDescriptor:d dynamicLinkingDescriptor:nil compilerTaskOptions:o error:error];
}
- (id)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)pd dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)dyn
                       compilerTaskOptions:(MTL4CompilerTaskOptions *)o error:(NSError **)error {
    for (id<MTL4Archive> arc in o.lookupArchives) {
        NSError *ae = nil;
        id hit = dyn ? [arc newRenderPipelineStateWithDescriptor:pd dynamicLinkingDescriptor:dyn error:&ae]
                     : [arc newRenderPipelineStateWithDescriptor:pd error:&ae];
        if (hit) return hit;
    }
    NSError *e = nil;
    // Mesh render pipeline
    if ([pd isKindOfClass:[MTL4MeshRenderPipelineDescriptor class]]) {
        MTL4MeshRenderPipelineDescriptor *md = (MTL4MeshRenderPipelineDescriptor *)pd;
        id<MTLFunction> ofn = md.objectFunctionDescriptor ? xcm4Function(_device, md.objectFunctionDescriptor, &e) : nil;
        id<MTLFunction> mfn = e ? nil : xcm4Function(_device, md.meshFunctionDescriptor, &e);
        id<MTLFunction> ffn = (!e && md.fragmentFunctionDescriptor) ? xcm4Function(_device, md.fragmentFunctionDescriptor, &e) : nil;
        id p = nil;
        if (!e && mfn) {
            Xm2vRenderPipeline *h = xcm4MakeMeshPSO(_device, md, ofn, mfn, ffn, MTLPixelFormatInvalid, MTLPixelFormatInvalid, &e);
            if (h) {
                Xcm4RenderPipeline *x = [[Xcm4RenderPipeline alloc] initWithHandle:h device:_device];
                x->_isMesh = YES;
                x->_meshDesc = [md copy];
                x->_objFn = ofn; x->_meshFn = mfn; x->_fragFn = ffn;
                x->_supportIcb = (md.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled);
                x->_colorMappingState = md.colorAttachmentMappingState;
                x->_made = [NSMutableDictionary dictionary];
                x.label = md.label;
                p = x;
            }
        }
        if (error) *error = p ? nil : e;
        return p;
    }
    // Tile render pipeline
    if ([pd isKindOfClass:[MTL4TileRenderPipelineDescriptor class]]) {
        MTL4TileRenderPipelineDescriptor *td = (MTL4TileRenderPipelineDescriptor *)pd;
        id<MTLFunction> tfn = xcm4Function(_device, td.tileFunctionDescriptor, &e);
        id p = nil;
        if (!e && [tfn isKindOfClass:[XcmFunction class]] && ((XcmFunction *)tfn)->_handle) {
            Xm2vTilePipelineDesc xtd = {};
            xtd.tile_function = ((XcmFunction *)tfn)->_handle;
            xtd.color_attachment_count = 8;
            for (NSUInteger i = 0; i < 8; i++) {
                MTLTileRenderPipelineColorAttachmentDescriptor *ca = td.colorAttachments[i];
                if (ca && ca.pixelFormat != MTLPixelFormatInvalid) xtd.color_formats[i] = (uint64_t)ca.pixelFormat;
            }
            xtd.sample_count = MAX(td.rasterSampleCount, 1ul);
            xtd.threadgroup_size_matches_tile_size = td.threadgroupSizeMatchesTileSize;
            xtd.max_total_threads_per_threadgroup = (uint32_t)td.maxTotalThreadsPerThreadgroup;
            Xm2vRenderPipeline *h = xm2v_tile_pipeline_new(xcmDeviceHandle(_device), &xtd);
            if (!h) e = xcm4Error([NSString stringWithFormat:@"tile pipeline: %s", xm2v_last_error() ?: "?"]);
            else {
                Xcm4RenderPipeline *x = [[Xcm4RenderPipeline alloc] initWithHandle:h device:_device];
                x->_isTile = YES;
                x->_made = [NSMutableDictionary dictionary];
                x.label = td.label;
                p = x;
            }
        }
        if (error) *error = p ? nil : e;
        return p;
    }
    MTL4RenderPipelineDescriptor *d = [pd isKindOfClass:[MTL4RenderPipelineDescriptor class]] ? (MTL4RenderPipelineDescriptor *)pd : nil;
    if (!d) e = xcm4CannotCompile(@"an unknown pipeline descriptor");
    BOOL supportIcb = (d.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled);
    uint32_t maxAmp = (uint32_t)MAX(d.maxVertexAmplificationCount, 1ul);
    MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
    BOOL hasUnspec = NO, hasUnspecFormat = NO;
    for (NSUInteger i = 0; d && i < 8; i++) {
        MTL4RenderPipelineColorAttachmentDescriptor *a = d.colorAttachments[i];
        MTLRenderPipelineColorAttachmentDescriptor *b = r.colorAttachments[i];
        if (a.pixelFormat == MTLPixelFormatUnspecialized) {
            hasUnspec = YES;
            hasUnspecFormat = YES;
            b.pixelFormat = MTLPixelFormatBGRA8Unorm; // validate shader signature now; refused at draw until specialized
        } else {
            b.pixelFormat = a.pixelFormat;
        }
        if (a.blendingState == MTL4BlendStateUnspecialized) {
            hasUnspec = YES;
            b.blendingEnabled = NO; // per Metal 4 spec: behaves as Disabled until specialized
        } else {
            b.blendingEnabled = a.blendingState == MTL4BlendStateEnabled;
        }
        b.sourceRGBBlendFactor = a.sourceRGBBlendFactor; b.destinationRGBBlendFactor = a.destinationRGBBlendFactor; b.rgbBlendOperation = a.rgbBlendOperation;
        b.sourceAlphaBlendFactor = a.sourceAlphaBlendFactor; b.destinationAlphaBlendFactor = a.destinationAlphaBlendFactor; b.alphaBlendOperation = a.alphaBlendOperation;
        b.writeMask = a.writeMask;
    }
    if (!e) r.vertexFunction = xcm4Function(_device, d.vertexFunctionDescriptor, &e);
    if (!e && d.fragmentFunctionDescriptor) r.fragmentFunction = xcm4Function(_device, d.fragmentFunctionDescriptor, &e);
    MTLLinkedFunctions *vl = e ? nil : xcm4Linked(_device, d.vertexStaticLinkingDescriptor, dyn.vertexLinkingDescriptor, &e);
    MTLLinkedFunctions *fl = e ? nil : xcm4Linked(_device, d.fragmentStaticLinkingDescriptor, dyn.fragmentLinkingDescriptor, &e);
    id p = nil;
    if (!e) {
        if (d.label) r.label = d.label;
        if (vl) r.vertexLinkedFunctions = vl;
        if (fl) r.fragmentLinkedFunctions = fl;
        r.vertexDescriptor = d.vertexDescriptor;
        r.rasterSampleCount = MAX(d.rasterSampleCount, 1ul);
        r.alphaToCoverageEnabled = d.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
        r.alphaToOneEnabled = d.alphaToOneState == MTL4AlphaToOneStateEnabled;
        r.rasterizationEnabled = d.rasterizationEnabled;
        r.inputPrimitiveTopology = d.inputPrimitiveTopology;
        BOOL useEx = supportIcb || maxAmp > 1 || dyn.vertexLinkingDescriptor.preloadedLibraries.count || dyn.fragmentLinkingDescriptor.preloadedLibraries.count;
        Xm2vRenderPipeline *rawHandle = nullptr;
        XcmRenderPipeline *first = nil;
        if (useEx) {
            rawHandle = xcm4MakeRenderPSOEx(_device, r, dyn, supportIcb, maxAmp, &e);
        } else {
            first = xcmDev_newRenderPSO(_device, nullptr, r, &e);
            if (first) { rawHandle = first->_handle; first->_handle = nullptr; }
        }
        if (rawHandle) {
            Xcm4RenderPipeline *x = [[Xcm4RenderPipeline alloc] initWithHandle:rawHandle device:_device];
            if (first) { x->_vName = first->_vName; x->_fName = first->_fName; x->_blendEnabled = first->_blendEnabled; x->_writeMask = first->_writeMask; }
            x->_desc = r;
            x->_m4desc = [d copy];
            x->_m4dyn = [dyn copy];
            x->_supportIcb = supportIcb;
            x->_maxAmp = maxAmp;
            x->_hasUnspecialized = hasUnspec;
            x->_hasUnspecializedFormat = hasUnspecFormat;
            x->_colorMappingState = d.colorAttachmentMappingState;
            x->_made = [NSMutableDictionary dictionary];
            x.label = d.label;
            p = x;
            if (_serializer && r.vertexFunction) {
                NSMutableDictionary *extra = [NSMutableDictionary dictionary];
                if (r.fragmentFunction.name) extra[@"fragName"] = r.fragmentFunction.name;
                [_serializer captureFunction:r.vertexFunction kind:@"render" label:d.label extra:extra];
                if (r.fragmentFunction) [_serializer captureFunction:r.fragmentFunction kind:@"renderFrag" label:d.label extra:nil];
            }
        }
    }
    if (error) *error = p ? nil : e;
    return p;
}
- (id)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)pd pipeline:(id<MTLRenderPipelineState>)pipeline error:(NSError **)error {
    if (![pipeline isKindOfClass:[Xcm4RenderPipeline class]]) {
        if (error) *error = xcm4Error(@"pipeline is not a Metal 4 render pipeline");
        return nil;
    }
    Xcm4RenderPipeline *src = (Xcm4RenderPipeline *)pipeline;
    if (!src->_hasUnspecialized || src->_wasSpecialized) {
        if (error) *error = xcm4Error(@"pipeline has no unspecialized properties or was already specialized");
        return nil;
    }
    if (![pd isKindOfClass:[MTL4RenderPipelineDescriptor class]]) {
        if (error) *error = xcm4CannotCompile(@"specialization of a non-render pipeline");
        return nil;
    }
    MTL4RenderPipelineDescriptor *spec = (MTL4RenderPipelineDescriptor *)pd;
    MTL4RenderPipelineDescriptor *merged = [src->_m4desc copy];
    if (spec.label) merged.label = spec.label;
    for (NSUInteger i = 0; i < 8; i++) {
        MTL4RenderPipelineColorAttachmentDescriptor *orig = src->_m4desc.colorAttachments[i];
        MTL4RenderPipelineColorAttachmentDescriptor *s = spec.colorAttachments[i];
        MTL4RenderPipelineColorAttachmentDescriptor *m = merged.colorAttachments[i];
        if (orig.pixelFormat == MTLPixelFormatUnspecialized) {
            m.pixelFormat = (s.pixelFormat == MTLPixelFormatUnspecialized) ? MTLPixelFormatInvalid : s.pixelFormat;
        }
        if (orig.blendingState == MTL4BlendStateUnspecialized) {
            if (s.blendingState == MTL4BlendStateEnabled) {
                m.blendingState = MTL4BlendStateEnabled;
                m.sourceRGBBlendFactor = s.sourceRGBBlendFactor; m.destinationRGBBlendFactor = s.destinationRGBBlendFactor; m.rgbBlendOperation = s.rgbBlendOperation;
                m.sourceAlphaBlendFactor = s.sourceAlphaBlendFactor; m.destinationAlphaBlendFactor = s.destinationAlphaBlendFactor; m.alphaBlendOperation = s.alphaBlendOperation;
                m.writeMask = s.writeMask;
            } else {
                m.blendingState = MTL4BlendStateDisabled;
            }
        }
    }
    Xcm4RenderPipeline *out = [self newRenderPipelineStateWithDescriptor:merged dynamicLinkingDescriptor:src->_m4dyn compilerTaskOptions:nil error:error];
    if (out) {
        out->_wasSpecialized = YES;
        out->_hasUnspecialized = NO;
        out->_hasUnspecializedFormat = NO;
    }
    return out;
}
- (id)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)d compilerTaskOptions:(MTL4CompilerTaskOptions *)o error:(NSError **)error {
    for (id<MTL4Archive> arc in o.lookupArchives) {
        NSError *ae = nil;
        id hit = [arc newBinaryFunctionWithDescriptor:d error:&ae];
        if (hit) return hit;
    }
    if (!d || !d.functionDescriptor) {
        if (error) *error = xcm4Error(@"binary function descriptor missing functionDescriptor");
        return nil;
    }
    NSError *e = nil;
    id<MTLFunction> f = xcm4Function(_device, d.functionDescriptor, &e);
    if (!f) { if (error) *error = e; return nil; }
    Xcm4BinaryFunction *bf = [Xcm4BinaryFunction new];
    bf->_device = _device;
    bf->_fn = f;
    bf->_name = [d.name ?: f.name copy];
    bf->_functionType = f.functionType;
    bf->_options = d.options;
    Protocol *p = objc_getProtocol("MTL4BinaryFunction");
    if (p) class_addProtocol([Xcm4BinaryFunction class], p);
    if (_serializer) [_serializer captureFunction:f kind:@"binary" label:bf->_name extra:nil];
    return bf;
}
- (id)newMachineLearningPipelineStateWithDescriptor:(id)d error:(NSError **)error { if (error) *error = xcm4CannotCompile(@"machine learning"); return nil; }

// The same, behind the caller
- (id)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)d completionHandler:(void (^)(id, NSError *))h {
    d = [d copy];
    return [self task:^{ NSError *e = nil; id r = [self newLibraryWithDescriptor:d error:&e]; h(r, r ? nil : e); }];
}
- (id)newDynamicLibrary:(id)l completionHandler:(void (^)(id, NSError *))h {
    return [self task:^{ NSError *e = nil; id r = [self newDynamicLibrary:l error:&e]; h(r, r ? nil : e); }];
}
- (id)newDynamicLibraryWithURL:(NSURL *)u completionHandler:(void (^)(id, NSError *))h {
    return [self task:^{ NSError *e = nil; id r = [self newDynamicLibraryWithURL:u error:&e]; h(r, r ? nil : e); }];
}
- (id)newComputePipelineStateWithDescriptor:(id)d compilerTaskOptions:(id)o completionHandler:(void (^)(id, NSError *))h {
    return [self newComputePipelineStateWithDescriptor:d dynamicLinkingDescriptor:nil compilerTaskOptions:o completionHandler:h];
}
- (id)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d dynamicLinkingDescriptor:(id)dyn compilerTaskOptions:(id)o
                          completionHandler:(void (^)(id, NSError *))h {
    d = [d copy]; dyn = [dyn copy];
    return [self task:^{ NSError *e = nil; id r = [self newComputePipelineStateWithDescriptor:d dynamicLinkingDescriptor:dyn compilerTaskOptions:o error:&e]; h(r, e); }];
}
- (id)newRenderPipelineStateWithDescriptor:(id)d compilerTaskOptions:(id)o completionHandler:(void (^)(id, NSError *))h {
    return [self newRenderPipelineStateWithDescriptor:d dynamicLinkingDescriptor:nil compilerTaskOptions:o completionHandler:h];
}
- (id)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)d dynamicLinkingDescriptor:(id)dyn compilerTaskOptions:(id)o
                         completionHandler:(void (^)(id, NSError *))h {
    d = [d copy]; dyn = [dyn copy];
    return [self task:^{ NSError *e = nil; id r = [self newRenderPipelineStateWithDescriptor:d dynamicLinkingDescriptor:dyn compilerTaskOptions:o error:&e]; h(r, e); }];
}
- (id)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)d pipeline:(id)p completionHandler:(void (^)(id, NSError *))h {
    d = [d copy];
    return [self task:^{ NSError *e = nil; id r = [self newRenderPipelineStateBySpecializationWithDescriptor:d pipeline:p error:&e]; h(r, e); }];
}
- (id)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)d compilerTaskOptions:(id)o completionHandler:(void (^)(id, NSError *))h {
    d = [d copy];
    return [self task:^{ NSError *e = nil; id r = [self newBinaryFunctionWithDescriptor:d compilerTaskOptions:o error:&e]; h(r, e); }];
}
- (id)newMachineLearningPipelineStateWithDescriptor:(id)d completionHandler:(void (^)(id, NSError *))h {
    return [self task:^{ h(nil, xcm4CannotCompile(@"machine learning")); }];
}
@end

@implementation Xcm4Archive
- (id<MTLLibrary>)libraryForEntryKey:(NSString *)key fnName:(NSString **)outName {
    NSDictionary *entry = _entries[key];
    if (!entry) return nil;
    NSNumber *idx = entry[@"libIdx"];
    if (!idx || idx.unsignedIntegerValue >= _libraries.count) return nil;
    if (outName) *outName = entry[@"fnName"];
    return _libraries[idx.unsignedIntegerValue];
}
- (MTL4FunctionDescriptor *)patchFunctionDesc:(MTL4FunctionDescriptor *)fd withLibrary:(id<MTLLibrary>)lib fallbackName:(NSString *)fallback {
    if (!lib) return fd;
    if (!fd && fallback) {
        MTL4LibraryFunctionDescriptor *lf = [MTL4LibraryFunctionDescriptor new];
        lf.library = lib; lf.name = fallback;
        return lf;
    }
    if ([fd isKindOfClass:[MTL4LibraryFunctionDescriptor class]]) {
        MTL4LibraryFunctionDescriptor *lf = [fd copy];
        if (!lf.library) lf.library = lib;
        if (!lf.name) lf.name = fallback;
        return lf;
    }
    if ([fd isKindOfClass:[MTL4SpecializedFunctionDescriptor class]]) {
        MTL4SpecializedFunctionDescriptor *sf = [fd copy];
        sf.functionDescriptor = [self patchFunctionDesc:sf.functionDescriptor withLibrary:lib fallbackName:fallback];
        return sf;
    }
    return fd;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:d dynamicLinkingDescriptor:nil error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d
                                            dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)dyn
                                                               error:(NSError **)error {
    NSString *key = [NSString stringWithFormat:@"compute:%@", d.label ?: @""];
    NSString *fnName = nil;
    id<MTLLibrary> lib = [self libraryForEntryKey:key fnName:&fnName];
    if (!lib && [d.computeFunctionDescriptor isKindOfClass:[MTL4LibraryFunctionDescriptor class]]) {
        NSString *n = ((MTL4LibraryFunctionDescriptor *)d.computeFunctionDescriptor).name;
        if (n) lib = [self libraryForEntryKey:[NSString stringWithFormat:@"compute:%@", n] fnName:&fnName];
    }
    if (!lib) {
        if (error) *error = xcm4Error(@"compute pipeline not found in archive");
        return nil;
    }
    MTL4ComputePipelineDescriptor *cd = [d copy];
    cd.computeFunctionDescriptor = [self patchFunctionDesc:cd.computeFunctionDescriptor withLibrary:lib fallbackName:fnName];
    return [_compiler newComputePipelineStateWithDescriptor:cd dynamicLinkingDescriptor:dyn compilerTaskOptions:nil error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)pd error:(NSError **)error {
    return [self newRenderPipelineStateWithDescriptor:pd dynamicLinkingDescriptor:nil error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)pd
                                          dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)dyn
                                                             error:(NSError **)error {
    if (![pd isKindOfClass:[MTL4RenderPipelineDescriptor class]]) {
        if (error) *error = xcm4CannotCompile(@"a mesh or tile pipeline");
        return nil;
    }
    MTL4RenderPipelineDescriptor *d = (MTL4RenderPipelineDescriptor *)pd;
    NSString *vKey = [NSString stringWithFormat:@"render:%@", d.label ?: @""];
    NSString *vName = nil, *fName = nil;
    id<MTLLibrary> vLib = [self libraryForEntryKey:vKey fnName:&vName];
    id<MTLLibrary> fLib = [self libraryForEntryKey:[NSString stringWithFormat:@"renderFrag:%@", d.label ?: @""] fnName:&fName];
    if (!vLib) {
        if (error) *error = xcm4Error(@"render pipeline not found in archive");
        return nil;
    }
    MTL4RenderPipelineDescriptor *rd = [d copy];
    rd.vertexFunctionDescriptor = [self patchFunctionDesc:rd.vertexFunctionDescriptor withLibrary:vLib fallbackName:vName];
    if (rd.fragmentFunctionDescriptor || fLib)
        rd.fragmentFunctionDescriptor = [self patchFunctionDesc:rd.fragmentFunctionDescriptor withLibrary:fLib ?: vLib fallbackName:fName];
    return [_compiler newRenderPipelineStateWithDescriptor:rd dynamicLinkingDescriptor:dyn compilerTaskOptions:nil error:error];
}
- (id<MTL4BinaryFunction>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)d error:(NSError **)error {
    NSString *key = [NSString stringWithFormat:@"binary:%@", d.name ?: @""];
    NSString *fnName = nil;
    id<MTLLibrary> lib = [self libraryForEntryKey:key fnName:&fnName];
    if (!lib) {
        if (error) *error = xcm4Error(@"binary function not found in archive");
        return nil;
    }
    MTL4BinaryFunctionDescriptor *bd = [d copy];
    bd.functionDescriptor = [self patchFunctionDesc:bd.functionDescriptor withLibrary:lib fallbackName:fnName];
    return [_compiler newBinaryFunctionWithDescriptor:bd compilerTaskOptions:nil error:error];
}
@end

/* ======================== The device's part ======================== */

// The objects say they are what Metal's protocols say, for the programs that ask.
template <class T> static T *xcm4Make(id device, NSString *label, const char *protocol) {
    xcm4Open(device);
    T *o = [T new];
    o->_device = device;
    o.label = label;
    Protocol *p = objc_getProtocol(protocol);
    if (p) class_addProtocol([T class], p);
    return o;
}
static id xcmDev4_queueDesc(id self, SEL, MTL4CommandQueueDescriptor *d, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev4_queueDesc(id self, SEL, MTL4CommandQueueDescriptor *d, NSError **error) {
    if (!xcmDeviceHandle(self)) return nil;
    Xcm4Queue *q = xcm4Make<Xcm4Queue>(self, d.label, "MTL4CommandQueue");
    q->_feedback = d.feedbackQueue ?: dispatch_queue_create("xcm4.feedback", DISPATCH_QUEUE_SERIAL);
    if (!xcm4Queue(self)) { if (error) *error = xcm4Error(@"no command queue"); return nil; }
    return q;
}
static id xcmDev4_queue(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev4_queue(id self, SEL) { return xcmDev4_queueDesc(self, nullptr, nil, nullptr); }
static id xcmDev4_allocatorDesc(id self, SEL, MTL4CommandAllocatorDescriptor *d, NSError **) NS_RETURNS_RETAINED;
static id xcmDev4_allocatorDesc(id self, SEL, MTL4CommandAllocatorDescriptor *d, NSError **) { return xcm4Make<Xcm4CommandAllocator>(self, d.label, "MTL4CommandAllocator"); }
static id xcmDev4_allocator(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev4_allocator(id self, SEL) { return xcm4Make<Xcm4CommandAllocator>(self, nil, "MTL4CommandAllocator"); }
static id xcmDev4_commandBuffer(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev4_commandBuffer(id self, SEL) { return xcm4Make<Xcm4CommandBuffer>(self, nil, "MTL4CommandBuffer"); }
static id xcmDev4_argumentTable(id self, SEL, MTL4ArgumentTableDescriptor *d, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev4_argumentTable(id self, SEL, MTL4ArgumentTableDescriptor *d, NSError **error) {
    NSString *wrong = d.maxBufferBindCount > 31 || d.maxTextureBindCount > 128 || d.maxSamplerStateBindCount > 16
        ? @"more bindings than a table has (31, 128, 16)" : nil;
    if (wrong) { if (error) *error = xcm4Error(wrong); return nil; }
    Xcm4ArgumentTable *t = xcm4Make<Xcm4ArgumentTable>(self, d.label, "MTL4ArgumentTable");
    t->_supportStrides = d.supportAttributeStrides;
    t->_buffers.resize(d.maxBufferBindCount);
    t->_strides.resize(d.maxBufferBindCount, UINT64_MAX);
    t->_textures.resize(d.maxTextureBindCount);
    t->_samplers.resize(d.maxSamplerStateBindCount);
    t->_edits = 1;
    return t;
}
static id xcmDev4_compiler(id self, SEL, MTL4CompilerDescriptor *d, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev4_compiler(id self, SEL, MTL4CompilerDescriptor *d, NSError **error) {
    if (d.pipelineDataSetSerializer && ![(id)d.pipelineDataSetSerializer isKindOfClass:[Xcm4PipelineDataSetSerializer class]]) {
        if (error) *error = xcm4Error(@"pipeline data set serializer belongs to another device");
        return nil;
    }
    Xcm4Compiler *c = xcm4Make<Xcm4Compiler>(self, d.label, "MTL4Compiler");
    c->_serializer = (Xcm4PipelineDataSetSerializer *)d.pipelineDataSetSerializer;
    return c;
}
static id xcmDev4_residencySet(id self, SEL, MTLResidencySetDescriptor *d, NSError **) NS_RETURNS_RETAINED;
static id xcmDev4_residencySet(id self, SEL, MTLResidencySetDescriptor *d, NSError **) {
    Xcm4ResidencySet *s = xcm4Make<Xcm4ResidencySet>(self, d.label, "MTLResidencySet");
    s->_next = [NSMutableOrderedSet orderedSet];
    s->_now = @[];
    return s;
}
static id xcmDev4_serializer(id self, SEL, MTL4PipelineDataSetSerializerDescriptor *d) NS_RETURNS_RETAINED;
static id xcmDev4_serializer(id self, SEL, MTL4PipelineDataSetSerializerDescriptor *d) {
    Xcm4PipelineDataSetSerializer *s = xcm4Make<Xcm4PipelineDataSetSerializer>(self, nil, "MTL4PipelineDataSetSerializer");
    s->_config = d ? d.configuration : MTL4PipelineDataSetSerializerConfigurationCaptureDescriptors;
    s->_metallibs = [NSMutableArray array];
    s->_entries = [NSMutableDictionary dictionary];
    return s;
}
static id xcmDev4_archive(id self, SEL, NSURL *url, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev4_archive(id self, SEL, NSURL *url, NSError **error) {
    if (!url) { if (error) *error = xcm4Error(@"missing archive URL"); return nil; }
    NSError *e = nil;
    NSData *bin = [NSData dataWithContentsOfURL:url options:0 error:&e];
    if (!bin) { if (error) *error = e; return nil; }
    id obj = [NSPropertyListSerialization propertyListWithData:bin options:0 format:nullptr error:&e];
    if (![obj isKindOfClass:[NSDictionary class]] || ![((NSDictionary *)obj)[@"magic"] isEqual:@"XCM4ARC1"]) {
        if (error) *error = e ?: xcm4Error(@"invalid Metal 4 archive file");
        return nil;
    }
    NSDictionary *dict = (NSDictionary *)obj;
    NSArray *mlDatas = dict[@"metallibs"];
    NSMutableArray<id<MTLLibrary>> *libs = [NSMutableArray array];
    for (NSData *ml in mlDatas) {
        dispatch_data_t dd = dispatch_data_create(ml.bytes, ml.length, dispatch_get_main_queue(), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        id<MTLLibrary> lib = [(id<MTLDevice>)self newLibraryWithData:dd error:&e];
        if (!lib) { if (error) *error = e ?: xcm4Error(@"failed to load library from archive"); return nil; }
        [libs addObject:lib];
    }
    Xcm4Archive *arc = xcm4Make<Xcm4Archive>(self, nil, "MTL4Archive");
    arc->_compiler = xcm4Make<Xcm4Compiler>(self, nil, "MTL4Compiler");
    arc->_libraries = libs;
    arc->_entries = dict[@"entries"] ?: @{};
    arc->_cache = [NSMutableDictionary dictionary];
    return arc;
}
static id xcmDev4_counterHeap(id self, SEL, MTL4CounterHeapDescriptor *d, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev4_counterHeap(id self, SEL, MTL4CounterHeapDescriptor *d, NSError **error) {
    if (!d || d.type != MTL4CounterHeapTypeTimestamp || d.count == 0) {
        if (error) *error = xcm4Error(@"counter heap requires timestamp type and non-zero count");
        return nil;
    }
    XcmBuffer *buf = (XcmBuffer *)[(id<MTLDevice>)self newBufferWithLength:d.count * sizeof(uint64_t) options:MTLResourceStorageModeShared];
    if (!buf) { if (error) *error = xcm4Error(@"failed to allocate counter heap buffer"); return nil; }
    if (buf.contents) memset(buf.contents, 0, d.count * sizeof(uint64_t));
    Xcm4CounterHeap *h = xcm4Make<Xcm4CounterHeap>(self, nil, "MTL4CounterHeap");
    h->_type = d.type;
    h->_count = d.count;
    h->_buf = buf;
    return h;
}
static NSUInteger xcmDev4_counterHeapEntrySize(id, SEL, MTL4CounterHeapType type) {
    return type == MTL4CounterHeapTypeTimestamp ? sizeof(MTL4TimestampHeapEntry) : 0;
}
static id xcmDev4_functionHandle(id self, SEL, id<MTL4BinaryFunction> bf) NS_RETURNS_RETAINED;
static id xcmDev4_functionHandle(id self, SEL, id<MTL4BinaryFunction> bf) {
    if (![bf isKindOfClass:[Xcm4BinaryFunction class]]) return nil;
    Xcm4BinaryFunction *x = (Xcm4BinaryFunction *)bf;
    Xcm4FunctionHandle *h = [Xcm4FunctionHandle new];
    h->_device = self;
    h->_name = x->_name;
    h->_functionType = x->_functionType;
    h->_resourceID = (uint64_t)(uintptr_t)((__bridge void *)x);
    Protocol *p = objc_getProtocol("MTLFunctionHandle");
    if (p) class_addProtocol([Xcm4FunctionHandle class], p);
    return h;
}
static MTLSizeAndAlign xcmDev4_tensorSizeAndAlign(id, SEL, MTLTensorDescriptor *d) {
    if (!d) return MTLSizeAndAlign{0, 0};
    std::vector<NSInteger> dims, strides;
    NSUInteger elemBytes = 0, byteSize = 0, align = 16;
    if (!xcm4TensorLayout(d, dims, strides, elemBytes, byteSize, align, nullptr)) return MTLSizeAndAlign{0, 0};
    return MTLSizeAndAlign{byteSize, align};
}
static id xcmDev4_tensor(id self, SEL, MTLTensorDescriptor *d, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev4_tensor(id self, SEL, MTLTensorDescriptor *d, NSError **error) {
    return xcm4MakeTensor(self, nil, 0, d, error);
}
static id xcmDev4_icb(id self, SEL, MTLIndirectCommandBufferDescriptor *d, NSUInteger maxCount, MTLResourceOptions opts) NS_RETURNS_RETAINED;
static id xcmDev4_icb(id self, SEL, MTLIndirectCommandBufferDescriptor *d, NSUInteger maxCount, MTLResourceOptions opts) {
    Xm2vDevice *xd = xcmDeviceHandle(self);
    if (!xd || !d) return nil;
    Xm2vIcbDesc idesc = {};
    idesc.command_types = (uint64_t)d.commandTypes;
    idesc.inherit_pipeline_state = d.inheritPipelineState;
    idesc.inherit_buffers = d.inheritBuffers;
    idesc.max_vertex_buffer_bind_count = (uint32_t)d.maxVertexBufferBindCount;
    idesc.max_fragment_buffer_bind_count = (uint32_t)d.maxFragmentBufferBindCount;
    idesc.max_object_buffer_bind_count = (uint32_t)d.maxObjectBufferBindCount;
    idesc.max_mesh_buffer_bind_count = (uint32_t)d.maxMeshBufferBindCount;
    idesc.max_kernel_buffer_bind_count = (uint32_t)d.maxKernelBufferBindCount;
    idesc.max_kernel_threadgroup_memory_bind_count = (uint32_t)d.maxKernelThreadgroupMemoryBindCount;
    idesc.max_object_threadgroup_memory_bind_count = (uint32_t)d.maxObjectThreadgroupMemoryBindCount;
    idesc.support_dynamic_attribute_stride = d.supportDynamicAttributeStride;
    Xm2vIcb *h = xm2v_icb_new(xd, &idesc, maxCount, (uint64_t)opts);
    if (!h) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newIndirectCommandBuffer failed: %{public}s", xm2v_last_error() ?: "?");
        return nil;
    }
    Xcm4IndirectCommandBuffer *icb = xcm4Make<Xcm4IndirectCommandBuffer>(self, nil, "MTLIndirectCommandBuffer");
    icb->_handle = h;
    icb->_options = opts;
    icb->_purgeable = MTLPurgeableStateNonVolatile;
    return icb;
}
static id xcmDev4_dynLib(id self, SEL, id<MTLLibrary> lib, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev4_dynLib(id self, SEL, id<MTLLibrary> lib, NSError **error) {
    Xcm4Compiler *c = xcm4Make<Xcm4Compiler>(self, nil, "MTL4Compiler");
    return [c newDynamicLibrary:lib error:error];
}
static id xcmDev4_dynLibUrl(id self, SEL, NSURL *url, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev4_dynLibUrl(id self, SEL, NSURL *url, NSError **error) {
    Xcm4Compiler *c = xcm4Make<Xcm4Compiler>(self, nil, "MTL4Compiler");
    return [c newDynamicLibraryWithURL:url error:error];
}

static const struct { const char *sel; IMP imp; const char *types; } kXcm4Methods[] = {
    {"newMTL4CommandQueue", (IMP)xcmDev4_queue, "@16@0:8"},
    {"newMTL4CommandQueueWithDescriptor:error:", (IMP)xcmDev4_queueDesc, "@32@0:8@16^@24"},
    {"newCommandAllocator", (IMP)xcmDev4_allocator, "@16@0:8"},
    {"newCommandAllocatorWithDescriptor:error:", (IMP)xcmDev4_allocatorDesc, "@32@0:8@16^@24"},
    {"newCommandBuffer", (IMP)xcmDev4_commandBuffer, "@16@0:8"},
    {"newArgumentTableWithDescriptor:error:", (IMP)xcmDev4_argumentTable, "@32@0:8@16^@24"},
    {"newCompilerWithDescriptor:error:", (IMP)xcmDev4_compiler, "@32@0:8@16^@24"},
    {"newResidencySetWithDescriptor:error:", (IMP)xcmDev4_residencySet, "@32@0:8@16^@24"},
    {"newPipelineDataSetSerializerWithDescriptor:", (IMP)xcmDev4_serializer, "@24@0:8@16"},
    {"newArchiveWithURL:error:", (IMP)xcmDev4_archive, "@32@0:8@16^@24"},
    {"newCounterHeapWithDescriptor:error:", (IMP)xcmDev4_counterHeap, "@32@0:8@16^@24"},
    {"sizeOfCounterHeapEntry:", (IMP)xcmDev4_counterHeapEntrySize, "Q24@0:8q16"},
    {"functionHandleWithBinaryFunction:", (IMP)xcmDev4_functionHandle, "@24@0:8@16"},
    {"tensorSizeAndAlignWithDescriptor:", (IMP)xcmDev4_tensorSizeAndAlign, "{?=QQ}24@0:8@16"},
    {"newTensorWithDescriptor:error:", (IMP)xcmDev4_tensor, "@32@0:8@16^@24"},
    {"newIndirectCommandBufferWithDescriptor:maxCommandCount:options:", (IMP)xcmDev4_icb, "@40@0:8@16Q24Q32"},
    {"newDynamicLibrary:error:", (IMP)xcmDev4_dynLib, "@32@0:8@16^@24"},
    {"newDynamicLibraryWithURL:error:", (IMP)xcmDev4_dynLibUrl, "@32@0:8@16^@24"},
};
