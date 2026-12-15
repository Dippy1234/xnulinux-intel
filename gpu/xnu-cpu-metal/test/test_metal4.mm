// SPDX-License-Identifier: GPL-2.0-or-later
// Metal 4's command model on the default device: what it computes, copies and draws, read back and compared. One line a
// check; the last line counts them. Exit status 0: all right.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <unistd.h>

static int gBad, gChecks;
static void check(bool ok, NSString *what) {
    gChecks++;
    if (!ok) gBad++;
    printf("%s %s\n", ok ? "ok  " : "FAIL", what.UTF8String);
}
#define CHECK(ok, ...) check(ok, [NSString stringWithFormat:__VA_ARGS__])

static NSString *const kSource = @"#include <metal_stdlib>\nusing namespace metal;\n"
"kernel void add(device const uint *a [[buffer(0)]], device const uint *b [[buffer(1)]], device uint *o [[buffer(2)]], uint i [[thread_position_in_grid]]) { o[i] = a[i] + b[i]; }\n"
"constant uint factor [[function_constant(0)]];\n"
"kernel void scale(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] *= factor; }\n"
"struct Args { device uint *out; texture2d<float> t; sampler s; };\n"
"kernel void through(device const Args &a [[buffer(0)]], uint i [[thread_position_in_grid]]) { a.out[i] = uint(a.t.sample(a.s, float2(0.5)).g * 255.0 + 0.5) + i; }\n"
"struct V { float4 p [[position]]; float2 uv; };\n"
"vertex V vtx(uint i [[vertex_id]], uint n [[instance_id]], device const float4 *pos [[buffer(0)]], constant float &z [[buffer(1)]]) {\n"
"  V v; v.p = float4(pos[i].xy, z + 0.25 * n, 1); v.uv = pos[i].zw; return v; }\n"
"fragment float4 frag(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant float4 &tint [[buffer(0)]]) { return t.sample(s, v.uv) * tint; }\n"
"[[visible]] uint vis_double(uint x) { return x * 2; }\n"
"[[stitchable]] uint st_add5(uint x) { return x + 5; }\n"
"kernel void inc_tensor(device float *p [[buffer(0)]], uint i [[thread_position_in_grid]]) { p[i] += 10.0f; }\n"
"struct StrideIn { float2 pos [[attribute(0)]]; };\n"
"struct StrideOut { float4 p [[position]]; };\n"
"vertex StrideOut vtx_stride(StrideIn in [[stage_in]]) { StrideOut o; o.p = float4(in.pos, 0, 1); return o; }\n"
"fragment float4 frag_solid(constant float4 &c [[buffer(0)]]) { return c; }\n"
"struct MeshPayload { float4 color; };\n"
"struct MeshV { float4 p [[position]]; float4 c; };\n"
"using TriMesh = metal::mesh<MeshV, void, 3, 1, metal::topology::triangle>;\n"
"[[object]] void obj_tri(object_data MeshPayload &pay [[payload]], mesh_grid_properties mgp, constant float4 &col [[buffer(0)]]) {\n"
"  pay.color = col; mgp.set_threadgroups_per_grid(uint3(1, 1, 1)); }\n"
"[[mesh]] void mesh_tri(TriMesh out, const object_data MeshPayload &pay [[payload]], uint tid [[thread_index_in_threadgroup]]) {\n"
"  if (tid == 0) {\n"
"    out.set_primitive_count(1);\n"
"    out.set_vertex(0, MeshV{float4(-1, -1, 0, 1), pay.color});\n"
"    out.set_vertex(1, MeshV{float4( 3, -1, 0, 1), pay.color});\n"
"    out.set_vertex(2, MeshV{float4(-1,  3, 0, 1), pay.color});\n"
"    out.set_index(0, 0); out.set_index(1, 1); out.set_index(2, 2);\n"
"  }\n"
"}\n"
"fragment float4 frag_mesh(MeshV v [[stage_in]]) { return v.c; }\n"
"kernel void tile_count(device atomic_uint *cnt [[buffer(0)]], uint2 tid [[thread_position_in_threadgroup]]) {\n"
"  if (tid.x == 0 && tid.y == 0) atomic_fetch_add_explicit(cnt, 1, memory_order_relaxed); }\n";

static id<MTLTexture> texture(id<MTLDevice> d, MTLPixelFormat f, NSUInteger size, MTLTextureUsage usage, MTLStorageMode mode) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:size height:size mipmapped:NO];
    t.usage = usage; t.storageMode = mode;
    return [d newTextureWithDescriptor:t];
}
static uint32_t pixel(id<MTLTexture> t, NSUInteger x, NSUInteger y) {
    uint32_t v = 0;
    [t getBytes:&v bytesPerRow:t.width * 4 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0];
    return v;
}
// What this macOS's protocol requires and the object does not have
static void complete(id object, const char *name) {
    Protocol *p = objc_getProtocol(name);
    NSMutableArray *missing = [NSMutableArray array];
    NSMutableArray *todo = [NSMutableArray array];
    if (p) [todo addObject:p];
    while (todo.count) {
        Protocol *q = todo.lastObject; [todo removeLastObject];
        unsigned n = 0;
        struct objc_method_description *m = protocol_copyMethodDescriptionList(q, YES, YES, &n);
        for (unsigned i = 0; i < n; i++) if (![object respondsToSelector:m[i].name]) [missing addObject:NSStringFromSelector(m[i].name)];
        free(m);
        Protocol *__unsafe_unretained *up = protocol_copyProtocolList(q, &n);
        for (unsigned i = 0; i < n; i++) [todo addObject:up[i]];
        free(up);
    }
    CHECK(object && p && !missing.count, @"%s has all its methods%s%@", name, missing.count ? ", but " : "", missing.count ? [missing componentsJoinedByString:@" "] : @"");
}

int main() { @autoreleasepool {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    if (!d) { printf("FAIL no Metal device\n"); return 1; }
    printf("device %s, says Metal 3 %d, Metal 4 %d\n", d.name.UTF8String, [d supportsFamily:MTLGPUFamilyMetal3], [d supportsFamily:MTLGPUFamilyMetal4]);
    NSError *e = nil;
    id<MTL4CommandQueue> q = [d newMTL4CommandQueue], q2 = [d newMTL4CommandQueue];
    id<MTL4CommandAllocator> al = [d newCommandAllocator];
    id<MTL4CommandBuffer> cb = [d newCommandBuffer];
    id<MTL4Compiler> comp = [d newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&e];
    MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
    ad.maxBufferBindCount = 4; ad.maxTextureBindCount = 2; ad.maxSamplerStateBindCount = 1;
    id<MTL4ArgumentTable> at = [d newArgumentTableWithDescriptor:ad error:&e], ft = [d newArgumentTableWithDescriptor:ad error:&e];
    id<MTLResidencySet> rs = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&e];
    if (!q || !q2 || !al || !cb || !comp || !at || !ft || !rs) { printf("FAIL an object was not made: %s\n", e.localizedDescription.UTF8String); return 1; }
    complete(q, "MTL4CommandQueue"); complete(al, "MTL4CommandAllocator"); complete(cb, "MTL4CommandBuffer");
    complete(comp, "MTL4Compiler"); complete(at, "MTL4ArgumentTable"); complete(rs, "MTLResidencySet");
    [cb beginCommandBufferWithAllocator:al];
    complete([cb computeCommandEncoder], "MTL4ComputeCommandEncoder");
    [cb endCommandBuffer];

    __block int fed = 0;
    __block NSError *said = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    // Commits and waits for the feedback: nil, or what went wrong
    NSError *(^run)(id<MTL4CommandQueue>, id<MTL4CommandBuffer>) = ^NSError *(id<MTL4CommandQueue> on, id<MTL4CommandBuffer> b) {
        MTL4CommitOptions *o = [MTL4CommitOptions new];
        [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) { fed++; said = f.error; dispatch_semaphore_signal(done); }];
        [on commit:&b count:1 options:o];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC))) return [NSError errorWithDomain:@"no feedback in 20 s" code:1 userInfo:nil];
        return said;
    };

    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kSource;
    id<MTLLibrary> lib = [comp newLibraryWithDescriptor:ld error:&e];
    CHECK(lib, @"library from source %@", e.localizedDescription ?: @"");
    if (!lib) return 1;
    MTL4LibraryFunctionDescriptor *(^fn)(NSString *) = ^(NSString *n) { MTL4LibraryFunctionDescriptor *f = [MTL4LibraryFunctionDescriptor new]; f.library = lib; f.name = n; return f; };

    // Compute, with tables that change between dispatches
    MTL4ComputePipelineDescriptor *cd = [MTL4ComputePipelineDescriptor new];
    cd.computeFunctionDescriptor = fn(@"add");
    id<MTLComputePipelineState> add = [comp newComputePipelineStateWithDescriptor:cd compilerTaskOptions:nil error:&e];
    CHECK(add, @"compute pipeline %@", e.localizedDescription ?: @"");
    MTL4SpecializedFunctionDescriptor *sf = [MTL4SpecializedFunctionDescriptor new];
    uint32_t seven = 7;
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
    [cv setConstantValue:&seven type:MTLDataTypeUInt atIndex:0];
    sf.functionDescriptor = fn(@"scale"); sf.constantValues = cv;
    cd.computeFunctionDescriptor = sf;
    __block id<MTLComputePipelineState> scale = nil;
    id<MTL4CompilerTask> task = [comp newComputePipelineStateWithDescriptor:cd compilerTaskOptions:nil completionHandler:^(id<MTLComputePipelineState> p, NSError *x) { scale = p; }];
    [task waitUntilCompleted];
    CHECK(scale && task.status == MTL4CompilerTaskStatusFinished, @"specialized pipeline made behind the caller");
    const NSUInteger n = 1000;
    id<MTLBuffer> a = [d newBufferWithLength:n * 8 options:0], o = [d newBufferWithLength:n * 8 options:0], copy = [d newBufferWithLength:n * 8 options:0];
    uint32_t *av = (uint32_t *)a.contents, *ov = (uint32_t *)o.contents, *cv2 = (uint32_t *)copy.contents;
    for (uint32_t i = 0; i < n * 2; i++) av[i] = i * 3;
    [cb beginCommandBufferWithAllocator:al];
    id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:add];
    [ce setArgumentTable:at];
    [at setAddress:a.gpuAddress atIndex:0]; [at setAddress:a.gpuAddress + n * 4 atIndex:1]; [at setAddress:o.gpuAddress atIndex:2];
    [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [at setAddress:a.gpuAddress + 4 atIndex:0]; [at setAddress:o.gpuAddress + n * 4 atIndex:2];
    [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [ce barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    [ce setComputePipelineState:scale];
    [at setAddress:o.gpuAddress atIndex:0];
    [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [ce copyFromBuffer:o sourceOffset:0 toBuffer:copy destinationOffset:0 size:n * 8];
    [ce fillBuffer:copy range:NSMakeRange(0, 4) value:0xab];
    [ce endEncoding];
    [cb endCommandBuffer];
    NSError *x = run(q, cb);
    CHECK(!x, @"a commit of dispatches and copies %@", x ?: (id)@"");
    unsigned bad = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = (i * 3 + (i + n) * 3) * 7, v = (i + 1) * 3 + (i + n) * 3;
        if (ov[i] != w || ov[n + i] != v || cv2[i] != (i ? w : 0xabababab) || cv2[n + i] != v) bad++;
    }
    CHECK(!bad, @"sums, scaled and copied: %u of %lu wrong", bad, (unsigned long)n);

    // Drawn with depth, indices and instances
    id<MTLTexture> checker = texture(d, MTLPixelFormatBGRA8Unorm, 2, MTLTextureUsageShaderRead, MTLStorageModeShared);
    uint32_t four[4] = {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff};     // red, green / blue, white
    [checker replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:four bytesPerRow:8];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.supportArgumentBuffers = YES;
    id<MTLSamplerState> smp = [d newSamplerStateWithDescriptor:sd];
    MTL4RenderPipelineDescriptor *rd = [MTL4RenderPipelineDescriptor new];
    rd.vertexFunctionDescriptor = fn(@"vtx"); rd.fragmentFunctionDescriptor = fn(@"frag");
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rp = [comp newRenderPipelineStateWithDescriptor:rd compilerTaskOptions:nil error:&e];
    CHECK(rp, @"render pipeline %@", e.localizedDescription ?: @"");
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess; dd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> ds = [d newDepthStencilStateWithDescriptor:dd];
    id<MTLTexture> color = texture(d, MTLPixelFormatBGRA8Unorm, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModeShared);
    id<MTLTexture> depth = texture(d, MTLPixelFormatDepth32Float, 64, MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    const float quad[16] = {-1, -1, 0, 1,  1, -1, 1, 1,  -1, 1, 0, 0,  1, 1, 1, 0};
    const uint16_t idx[8] = {9, 9, 0, 1, 2, 2, 1, 3};
    const float uni[12] = {0.5, 0, 0, 0,  1, 1, 1, 1,  0.5, 0.5, 0.5, 1};
    float uniforms[128] = {}; memcpy(uniforms, uni, 4); memcpy(uniforms + 64, uni + 4, 16); uniforms[32] = 0.2; memcpy(uniforms + 96, uni + 8, 16);
    id<MTLBuffer> vb = [d newBufferWithBytes:quad length:64 options:0], ib = [d newBufferWithBytes:idx length:16 options:0], ub = [d newBufferWithBytes:uniforms length:512 options:0];
    auto pass = ^{
        MTL4RenderPassDescriptor *p = [MTL4RenderPassDescriptor new];
        p.colorAttachments[0].texture = color; p.colorAttachments[0].loadAction = MTLLoadActionClear; p.colorAttachments[0].storeAction = MTLStoreActionStore;
        p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        p.depthAttachment.texture = depth; p.depthAttachment.loadAction = MTLLoadActionClear; p.depthAttachment.storeAction = MTLStoreActionStore; p.depthAttachment.clearDepth = 1;
        return p;
    };
    auto draw = ^(id<MTL4RenderCommandEncoder> re, NSUInteger z, NSUInteger tint, NSUInteger instances) {
        [at setAddress:vb.gpuAddress atIndex:0]; [at setAddress:ub.gpuAddress + z atIndex:1];
        [ft setAddress:ub.gpuAddress + tint atIndex:0]; [ft setTexture:checker.gpuResourceID atIndex:0]; [ft setSamplerState:smp.gpuResourceID atIndex:0];
        [re setRenderPipelineState:rp]; [re setDepthStencilState:ds];
        [re setArgumentTable:at atStages:MTLRenderStageVertex]; [re setArgumentTable:ft atStages:MTLRenderStageFragment];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib.gpuAddress + 4 indexBufferLength:12 instanceCount:instances];
    };
    [cb beginCommandBufferWithAllocator:al];
    id<MTL4RenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass()];
    complete(re, "MTL4RenderCommandEncoder");
    draw(re, 0, 256, 2);                                   // at 0.5 and, hidden, 0.75
    [re setScissorRect:MTLScissorRect{32, 0, 32, 64}];
    draw(re, 128, 384, 1);                                 // at 0.2, darker, on the right half
    [re endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    CHECK(!x, @"a commit of draws %@", x ?: (id)@"");
    CHECK(pixel(color, 8, 8) == 0xffff0000 && pixel(color, 8, 56) == 0xff0000ff, @"the left half as drawn first: %08x %08x", pixel(color, 8, 8), pixel(color, 8, 56));
    CHECK((pixel(color, 56, 8) & 0xfefefefe) == (0xff008000 & 0xfefefefe) && (pixel(color, 56, 56) & 0xfefefefe) == (0xff808080 & 0xfefefefe), @"the right half as drawn over it: %08x %08x", pixel(color, 56, 8), pixel(color, 56, 56));

    // A pass in two encoders
    [cb beginCommandBufferWithAllocator:al];
    re = [cb renderCommandEncoderWithDescriptor:pass() options:MTL4RenderEncoderOptionSuspending];
    draw(re, 128, 256, 1);
    [re endEncoding];
    re = [cb renderCommandEncoderWithDescriptor:pass() options:MTL4RenderEncoderOptionResuming];
    draw(re, 0, 384, 1);                                   // behind the first: nothing of it shows
    [re endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    CHECK(!x && pixel(color, 8, 8) == 0xffff0000 && pixel(color, 56, 56) == 0xffffffff, @"a suspended pass goes on: %08x %08x %@", pixel(color, 8, 8), pixel(color, 56, 56), x ?: (id)@"");

    // Through addresses and IDs in memory that no binding names
    cd.computeFunctionDescriptor = fn(@"through");
    id<MTLComputePipelineState> through = [comp newComputePipelineStateWithDescriptor:cd compilerTaskOptions:nil error:&e];
    CHECK(through, @"pipeline that reads an argument buffer %@", e.localizedDescription ?: @"");
    id<MTLTexture> green = texture(d, MTLPixelFormatBGRA8Unorm, 2, MTLTextureUsageShaderRead, MTLStorageModeShared);
    uint32_t g4[4] = {0xff006400, 0xff006400, 0xff006400, 0xff006400};
    [green replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:g4 bytesPerRow:8];
    struct { uint64_t out; MTLResourceID t, s; } args = { o.gpuAddress, green.gpuResourceID, smp.gpuResourceID };
    id<MTLBuffer> argb = [d newBufferWithBytes:&args length:sizeof(args) options:0];
    [rs addAllocation:o]; [rs addAllocation:green]; [rs commit]; [rs requestResidency];
    [q addResidencySet:rs];
    memset(ov, 0, n * 8);
    [cb beginCommandBufferWithAllocator:al];
    ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:through];
    [at setAddress:argb.gpuAddress atIndex:0]; [ce setArgumentTable:at];
    [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [ce endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    bad = 0;
    for (uint32_t i = 0; i < n; i++) if (ov[i] != 100 + i) bad++;
    CHECK(!x && !bad, @"pointer, texture and sampler from memory: %u of %lu wrong (%u) %@", bad, (unsigned long)n, ov[0], x ?: (id)@"");

    // One queue waits for what another has not even begun; a shared event by the CPU; a fence and a barrier between
    id<MTLEvent> ev = [d newEvent];
    id<MTLSharedEvent> se = [d newSharedEvent];
    id<MTL4CommandBuffer> cb2 = [d newCommandBuffer];
    id<MTL4CommandAllocator> al2 = [d newCommandAllocator];
    id<MTLFence> fence = [d newFence];
    for (uint32_t i = 0; i < n; i++) ov[i] = 1;
    [cb beginCommandBufferWithAllocator:al];                // copies what cb2 makes
    ce = [cb computeCommandEncoder];
    [ce barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    [ce copyFromBuffer:o sourceOffset:0 toBuffer:copy destinationOffset:0 size:n * 4];
    [ce updateFence:fence afterEncoderStages:MTLStageBlit];
    [ce endEncoding];
    [cb endCommandBuffer];
    [cb2 beginCommandBufferWithAllocator:al2];
    ce = [cb2 computeCommandEncoder];
    [ce setComputePipelineState:scale];
    id<MTL4ArgumentTable> t2 = [d newArgumentTableWithDescriptor:ad error:&e];
    [t2 setAddress:o.gpuAddress atIndex:0]; [ce setArgumentTable:t2];
    [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [ce endEncoding];
    [cb2 endCommandBuffer];
    [q waitForEvent:ev value:1];
    MTL4CommitOptions *opt = [MTL4CommitOptions new];
    [opt addFeedbackHandler:^(id<MTL4CommitFeedback> f) { said = f.error; dispatch_semaphore_signal(done); }];
    [q commit:&cb count:1 options:opt];
    [q signalEvent:se value:5];
    usleep(100000);
    CHECK(se.signaledValue == 0, @"a queue waits for an event");
    [q2 waitForEvent:se value:2];
    [q2 commit:&cb2 count:1];
    [q2 signalEvent:ev value:1];
    usleep(100000);
    CHECK(ov[0] == 1 && se.signaledValue == 0, @"another waits for the CPU");
    se.signaledValue = 2;
    bool late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) != 0;
    CHECK(!late && !said && cv2[0] == 7 && cv2[n - 1] == 7, @"both went on, in order: %u %@", cv2[0], said ?: (id)@"");
    CHECK([se waitUntilSignaledValue:5 timeoutMS:20000], @"the event a queue signals");

    // Counter heaps (timestamps written on command buffer & render encoder, resolved on CPU and GPU)
    CHECK([d sizeOfCounterHeapEntry:MTL4CounterHeapTypeTimestamp] == sizeof(MTL4TimestampHeapEntry), @"counter heap entry size");
    MTL4CounterHeapDescriptor *chd = [MTL4CounterHeapDescriptor new];
    chd.type = MTL4CounterHeapTypeTimestamp; chd.count = 4;
    id<MTL4CounterHeap> ch = [d newCounterHeapWithDescriptor:chd error:&e];
    complete(ch, "MTL4CounterHeap");
    id<MTLBuffer> tsOut = [d newBufferWithLength:32 options:MTLResourceStorageModeShared];
    memset(tsOut.contents, 0, 32);
    [cb beginCommandBufferWithAllocator:al];
    [cb writeTimestampIntoHeap:ch atIndex:0];
    ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:scale];
    [at setAddress:o.gpuAddress atIndex:0]; [ce setArgumentTable:at];
    [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [ce writeTimestampWithGranularity:MTL4TimestampGranularityPrecise intoHeap:ch atIndex:1];
    [ce endEncoding];
    re = [cb renderCommandEncoderWithDescriptor:pass()];
    [re writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed afterStage:MTLRenderStageVertex intoHeap:ch atIndex:2];
    draw(re, 0, 256, 1);
    [re writeTimestampWithGranularity:MTL4TimestampGranularityPrecise afterStage:MTLRenderStageFragment intoHeap:ch atIndex:3];
    [re endEncoding];
    [cb resolveCounterHeap:ch withRange:NSMakeRange(0, 4) intoBuffer:MTL4BufferRangeMake(tsOut.gpuAddress, 32) waitFence:nil updateFence:nil];
    [cb endCommandBuffer];
    x = run(q, cb);
    NSData *tsCpu = [ch resolveCounterRange:NSMakeRange(0, 4)];
    const uint64_t *cpuT = (const uint64_t *)tsCpu.bytes;
    const uint64_t *gpuT = (const uint64_t *)tsOut.contents;
    CHECK(!x && tsCpu.length == 32 && cpuT[0] > 0 && cpuT[1] >= cpuT[0] && cpuT[2] >= cpuT[1] && cpuT[3] >= cpuT[2] && memcmp(cpuT, gpuT, 32) == 0,
          @"counter heap timestamps (CPU & GPU resolve): %llu <= %llu <= %llu <= %llu", cpuT[0], cpuT[1], cpuT[2], cpuT[3]);
    [ch invalidateCounterRange:NSMakeRange(0, 2)];
    NSData *tsInv = [ch resolveCounterRange:NSMakeRange(0, 4)];
    const uint64_t *invT = (const uint64_t *)tsInv.bytes;
    CHECK(invT[0] == 0 && invT[1] == 0 && invT[2] == cpuT[2], @"counter heap invalidate range");

    // Delayed render pipeline specialization (unspecialized pixel format + blend state)
    MTL4RenderPipelineDescriptor *urd = [MTL4RenderPipelineDescriptor new];
    urd.vertexFunctionDescriptor = fn(@"vtx"); urd.fragmentFunctionDescriptor = fn(@"frag");
    urd.colorAttachments[0].pixelFormat = MTLPixelFormatUnspecialized;
    urd.colorAttachments[0].blendingState = MTL4BlendStateUnspecialized;
    id<MTLRenderPipelineState> unspecPso = [comp newRenderPipelineStateWithDescriptor:urd compilerTaskOptions:nil error:&e];
    CHECK(unspecPso != nil, @"unspecialized render pipeline created %@", e.localizedDescription ?: @"");
    // Drawing with an unspecialized pixel format must fail cleanly
    [cb beginCommandBufferWithAllocator:al];
    re = [cb renderCommandEncoderWithDescriptor:pass()];
    [re setRenderPipelineState:unspecPso];
    [re endEncoding];
    [cb endCommandBuffer];
    CHECK(run(q, cb) != nil, @"drawing with unspecialized pixel format is refused");
    // Specialize with BGRA8Unorm and additive blending
    MTL4RenderPipelineDescriptor *srd = [MTL4RenderPipelineDescriptor new];
    srd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    srd.colorAttachments[0].blendingState = MTL4BlendStateEnabled;
    srd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    srd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
    srd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    srd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    srd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
    srd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    srd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    id<MTLRenderPipelineState> specPso = [comp newRenderPipelineStateBySpecializationWithDescriptor:srd pipeline:unspecPso error:&e];
    CHECK(specPso != nil, @"specialized render pipeline created %@", e.localizedDescription ?: @"");
    CHECK([comp newRenderPipelineStateBySpecializationWithDescriptor:srd pipeline:specPso error:&e] == nil, @"re-specializing an already specialized pipeline is refused");
    // Draw blue clear + additive darker tint (0.5) over red/blue checker -> left top should become (0.5 red, 0, 0.5 blue)
    [cb beginCommandBufferWithAllocator:al];
    MTL4RenderPassDescriptor *bp = pass();
    bp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0.5, 1);
    re = [cb renderCommandEncoderWithDescriptor:bp];
    [at setAddress:vb.gpuAddress atIndex:0]; [at setAddress:ub.gpuAddress atIndex:1];
    [ft setAddress:ub.gpuAddress + 384 atIndex:0]; [ft setTexture:checker.gpuResourceID atIndex:0]; [ft setSamplerState:smp.gpuResourceID atIndex:0];
    [re setRenderPipelineState:specPso]; [re setDepthStencilState:ds];
    [re setArgumentTable:at atStages:MTLRenderStageVertex]; [re setArgumentTable:ft atStages:MTLRenderStageFragment];
    [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib.gpuAddress + 4 indexBufferLength:12];
    [re endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    uint32_t bp0 = pixel(color, 8, 8); // red*0.5 + blue*0.5 = 0xff800080 (BGRA: B=0x80, G=0, R=0x80, A=0xff)
    CHECK(!x && ((bp0 >> 16) & 0xff) >= 0x7c && ((bp0 >> 16) & 0xff) <= 0x84 && (bp0 & 0xff) >= 0x7c && (bp0 & 0xff) <= 0x84,
          @"specialized additive blend drew: %08x %@", bp0, x ?: (id)@"");

    // Binary function, function handle, stitched function, serializer & archive
    MTL4BinaryFunctionDescriptor *bfd = [MTL4BinaryFunctionDescriptor new];
    bfd.name = @"vis_double_bin";
    bfd.functionDescriptor = fn(@"vis_double");
    id<MTL4BinaryFunction> bf = [comp newBinaryFunctionWithDescriptor:bfd compilerTaskOptions:nil error:&e];
    complete(bf, "MTL4BinaryFunction");
    id<MTLFunctionHandle> fh = [d functionHandleWithBinaryFunction:bf];
    complete(fh, "MTLFunctionHandle");
    CHECK(bf && [bf.name isEqualToString:@"vis_double_bin"] && fh && [fh.name isEqualToString:@"vis_double_bin"], @"binary function and handle");

    MTLFunctionStitchingInputNode *in0 = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0];
    MTLFunctionStitchingFunctionNode *fnNode = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"st_add5" arguments:@[in0] controlDependencies:@[]];
    MTLFunctionStitchingGraph *sgraph = [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"stitched_add5" nodes:@[] outputNode:fnNode attributes:@[]];
    MTL4StitchedFunctionDescriptor *sfd = [MTL4StitchedFunctionDescriptor new];
    sfd.functionGraph = sgraph; sfd.functionDescriptors = @[fn(@"st_add5")];
    MTL4BinaryFunctionDescriptor *sbfd = [MTL4BinaryFunctionDescriptor new];
    sbfd.name = @"stitched_bin"; sbfd.functionDescriptor = sfd;
    e = nil;
    id<MTL4BinaryFunction> sbf = [comp newBinaryFunctionWithDescriptor:sbfd compilerTaskOptions:nil error:&e];
    CHECK(sbf != nil, @"stitched function descriptor compiled %@", e.localizedDescription ?: @"");

    MTL4PipelineDataSetSerializerDescriptor *serd = [MTL4PipelineDataSetSerializerDescriptor new];
    serd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureDescriptors | MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
    id<MTL4PipelineDataSetSerializer> ser = [d newPipelineDataSetSerializerWithDescriptor:serd];
    complete(ser, "MTL4PipelineDataSetSerializer");
    MTL4CompilerDescriptor *scd = [MTL4CompilerDescriptor new];
    scd.pipelineDataSetSerializer = ser;
    id<MTL4Compiler> scomp = [d newCompilerWithDescriptor:scd error:&e];
    MTL4ComputePipelineDescriptor *acd = [MTL4ComputePipelineDescriptor new];
    acd.label = @"arc_add"; acd.computeFunctionDescriptor = fn(@"add");
    id<MTLComputePipelineState> ap0 = [scomp newComputePipelineStateWithDescriptor:acd compilerTaskOptions:nil error:&e];
    NSData *script = [ser serializeAsPipelinesScriptWithError:&e];
    NSURL *arcUrl = [NSURL fileURLWithPath:@"/tmp/test_m4.mtlarc"];
    BOOL wroteArc = [ser serializeAsArchiveAndFlushToURL:arcUrl error:&e];
    id<MTL4Archive> arc = wroteArc ? [d newArchiveWithURL:arcUrl error:&e] : nil;
    complete(arc, "MTL4Archive");
    MTL4ComputePipelineDescriptor *acdNoLib = [MTL4ComputePipelineDescriptor new];
    acdNoLib.label = @"arc_add";
    id<MTLComputePipelineState> apFromArc = [arc newComputePipelineStateWithDescriptor:acdNoLib error:&e];
    CHECK(ap0 && script.length > 0 && wroteArc && arc && apFromArc, @"serializer and archive round-trip %@", e.localizedDescription ?: @"");

    // Tensors: creation, CPU slice upload/readback, GPU copyFromTensor, and shader binding via setResource:atBufferIndex:
    NSInteger tDims[2] = {4, 3};
    MTLTensorDescriptor *td = [MTLTensorDescriptor new];
    td.dataType = MTLTensorDataTypeFloat32;
    td.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:tDims];
    td.usage = MTLTensorUsageCompute;
    MTLSizeAndAlign tsa = [d tensorSizeAndAlignWithDescriptor:td];
    id<MTLTensor> ten1 = [d newTensorWithDescriptor:td error:&e];
    id<MTLBuffer> tBacking = [d newBufferWithLength:tsa.size + 64 options:MTLResourceStorageModeShared];
    id<MTLTensor> ten2 = [tBacking newTensorWithDescriptor:td offset:64 error:&e];
    complete(ten1, "MTLTensor");
    float inVals[12], outVals[12] = {};
    for (int i = 0; i < 12; i++) inVals[i] = (float)(i + 1);
    NSInteger zero2[2] = {0, 0}, str2[2] = {1, 4};
    MTLTensorExtents *eZero = [[MTLTensorExtents alloc] initWithRank:2 values:zero2];
    MTLTensorExtents *eFull = [[MTLTensorExtents alloc] initWithRank:2 values:tDims];
    MTLTensorExtents *eStr = [[MTLTensorExtents alloc] initWithRank:2 values:str2];
    [ten1 replaceSliceOrigin:eZero sliceDimensions:eFull withBytes:inVals strides:eStr];
    MTL4ComputePipelineDescriptor *tcd = [MTL4ComputePipelineDescriptor new];
    tcd.computeFunctionDescriptor = fn(@"inc_tensor");
    id<MTLComputePipelineState> incPso = [comp newComputePipelineStateWithDescriptor:tcd compilerTaskOptions:nil error:&e];
    [cb beginCommandBufferWithAllocator:al];
    ce = [cb computeCommandEncoder];
    [ce copyFromTensor:ten1 sourceOrigin:eZero sourceDimensions:eFull toTensor:ten2 destinationOrigin:eZero destinationDimensions:eFull];
    [ce barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
    [ce setComputePipelineState:incPso];
    [at setResource:ten2.gpuResourceID atBufferIndex:0];
    [ce setArgumentTable:at];
    [ce dispatchThreads:MTLSizeMake(12, 1, 1) threadsPerThreadgroup:MTLSizeMake(12, 1, 1)];
    [ce endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    [ten2 getBytes:outVals strides:eStr fromSliceOrigin:eZero sliceDimensions:eFull];
    unsigned tBad = 0;
    for (int i = 0; i < 12; i++) if (outVals[i] != inVals[i] + 10.0f) tBad++;
    CHECK(!x && tsa.size >= 48 && ten1 && ten2 && ten2.buffer == tBacking && ten2.bufferOffset == 64 && !tBad,
          @"tensor create, GPU copy, shader compute & readback: %u wrong (out[0]=%.1f) %@", tBad, outVals[0], x ?: (id)@"");

    // Phase 3: Dynamic vertex attribute stride in argument table
    MTL4ArgumentTableDescriptor *sad = [MTL4ArgumentTableDescriptor new];
    sad.maxBufferBindCount = 4; sad.supportAttributeStrides = YES;
    id<MTL4ArgumentTable> sat = [d newArgumentTableWithDescriptor:sad error:&e];
    MTLVertexDescriptor *svd = [MTLVertexDescriptor vertexDescriptor];
    svd.attributes[0].format = MTLVertexFormatFloat2; svd.attributes[0].offset = 0; svd.attributes[0].bufferIndex = 0;
    svd.layouts[0].stride = MTLBufferLayoutStrideDynamic;
    MTL4RenderPipelineDescriptor *strRd = [MTL4RenderPipelineDescriptor new];
    strRd.vertexFunctionDescriptor = fn(@"vtx_stride"); strRd.fragmentFunctionDescriptor = fn(@"frag_solid");
    strRd.vertexDescriptor = svd; strRd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> strPso = [comp newRenderPipelineStateWithDescriptor:strRd compilerTaskOptions:nil error:&e];
    // 3 vertices spaced 32 bytes apart (8 floats each, only first 2 floats are position)
    const float strVerts[24] = {-1, -1, 0,0,0,0,0,0,  3, -1, 0,0,0,0,0,0,  -1, 3, 0,0,0,0,0,0};
    const float greenCol[4] = {0, 1, 0, 1};
    id<MTLBuffer> strVb = [d newBufferWithBytes:strVerts length:sizeof(strVerts) options:0];
    id<MTLBuffer> greenCb = [d newBufferWithBytes:greenCol length:16 options:0];
    [cb beginCommandBufferWithAllocator:al];
    re = [cb renderCommandEncoderWithDescriptor:pass()];
    [re setRenderPipelineState:strPso];
    [sat setAddress:strVb.gpuAddress attributeStride:32 atIndex:0];
    [ft setAddress:greenCb.gpuAddress atIndex:0];
    [re setArgumentTable:sat atStages:MTLRenderStageVertex];
    [re setArgumentTable:ft atStages:MTLRenderStageFragment];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    CHECK(!x && sat && strPso && pixel(color, 32, 32) == 0xff00ff00, @"dynamic vertex attribute stride drew green: %08x %@", pixel(color, 32, 32), x ?: (id)@"");

    // Phase 3: Indirect dispatch of threads (dispatchThreadsWithIndirectBuffer:)
    MTLDispatchThreadsIndirectArguments dtArgs = {{16, 1, 1}, {8, 1, 1}};
    id<MTLBuffer> dtBuf = [d newBufferWithBytes:&dtArgs length:sizeof(dtArgs) options:0];
    id<MTLBuffer> dtOut = [d newBufferWithLength:64 options:0];
    float *dtp = (float *)dtOut.contents;
    for (int i = 0; i < 16; i++) dtp[i] = (float)i;
    [cb beginCommandBufferWithAllocator:al];
    ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:incPso];
    [at setAddress:dtOut.gpuAddress atIndex:0]; [ce setArgumentTable:at];
    [ce dispatchThreadsWithIndirectBuffer:dtBuf.gpuAddress];
    [ce endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    unsigned dtBad = 0;
    for (int i = 0; i < 16; i++) if (dtp[i] != (float)i + 10.0f) dtBad++;
    CHECK(!x && !dtBad, @"indirect dispatch of threads: %u of 16 wrong (out[0]=%.1f) %@", dtBad, dtp[0], x ?: (id)@"");

    // Phase 3: Indirect Command Buffers (compute ICB + copy/optimize/reset + render ICB)
    MTL4ComputePipelineDescriptor *icbCd = [MTL4ComputePipelineDescriptor new];
    icbCd.computeFunctionDescriptor = fn(@"inc_tensor");
    icbCd.supportIndirectCommandBuffers = MTL4IndirectCommandBufferSupportStateEnabled;
    id<MTLComputePipelineState> icbCpso = [comp newComputePipelineStateWithDescriptor:icbCd compilerTaskOptions:nil error:&e];
    MTLIndirectCommandBufferDescriptor *icbd = [MTLIndirectCommandBufferDescriptor new];
    icbd.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
    icbd.inheritPipelineState = NO; icbd.inheritBuffers = NO; icbd.maxKernelBufferBindCount = 4;
    id<MTLIndirectCommandBuffer> cicb = [d newIndirectCommandBufferWithDescriptor:icbd maxCommandCount:4 options:0];
    id<MTLIndirectCommandBuffer> cicb2 = [d newIndirectCommandBufferWithDescriptor:icbd maxCommandCount:4 options:0];
    id<MTLBuffer> icbBuf = [d newBufferWithLength:64 options:0];
    float *ibp = (float *)icbBuf.contents;
    for (int i = 0; i < 16; i++) ibp[i] = 1.0f;
    id<MTLIndirectComputeCommand> ic0 = [cicb indirectComputeCommandAtIndex:0];
    [ic0 setComputePipelineState:icbCpso]; [ic0 setKernelBuffer:icbBuf offset:0 atIndex:0];
    [ic0 concurrentDispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    id<MTLIndirectComputeCommand> ic1 = [cicb indirectComputeCommandAtIndex:1];
    [ic1 setBarrier];
    [ic1 setComputePipelineState:icbCpso]; [ic1 setKernelBuffer:icbBuf offset:0 atIndex:0];
    [ic1 concurrentDispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [cb beginCommandBufferWithAllocator:al];
    ce = [cb computeCommandEncoder];
    [ce copyIndirectCommandBuffer:cicb sourceRange:NSMakeRange(0, 2) destination:cicb2 destinationIndex:0];
    [ce optimizeIndirectCommandBuffer:cicb2 withRange:NSMakeRange(0, 2)];
    [ce barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
    [ce executeCommandsInBuffer:cicb2 withRange:NSMakeRange(0, 2)];
    [ce resetCommandsInBuffer:cicb withRange:NSMakeRange(0, 2)];
    [ce endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    CHECK(!x && icbCpso && cicb && ibp[0] == 21.0f && ibp[15] == 21.0f, @"compute ICB copy, optimize, execute & reset: out=%.1f %@", ibp[0], x ?: (id)@"");

    MTL4RenderPipelineDescriptor *icbRd = [MTL4RenderPipelineDescriptor new];
    icbRd.vertexFunctionDescriptor = fn(@"vtx_stride"); icbRd.fragmentFunctionDescriptor = fn(@"frag_solid");
    MTLVertexDescriptor *rvd = [MTLVertexDescriptor vertexDescriptor];
    rvd.attributes[0].format = MTLVertexFormatFloat2; rvd.attributes[0].offset = 0; rvd.attributes[0].bufferIndex = 0;
    rvd.layouts[0].stride = 32;
    icbRd.vertexDescriptor = rvd; icbRd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    icbRd.supportIndirectCommandBuffers = MTL4IndirectCommandBufferSupportStateEnabled;
    id<MTLRenderPipelineState> icbRpso = [comp newRenderPipelineStateWithDescriptor:icbRd compilerTaskOptions:nil error:&e];
    MTLIndirectCommandBufferDescriptor *ricbd = [MTLIndirectCommandBufferDescriptor new];
    ricbd.commandTypes = MTLIndirectCommandTypeDraw;
    ricbd.inheritPipelineState = NO; ricbd.inheritBuffers = NO;
    ricbd.maxVertexBufferBindCount = 2; ricbd.maxFragmentBufferBindCount = 2;
    id<MTLIndirectCommandBuffer> ricb = [d newIndirectCommandBufferWithDescriptor:ricbd maxCommandCount:2 options:0];
    const float blueCol[4] = {0, 0, 1, 1};
    id<MTLBuffer> blueCb = [d newBufferWithBytes:blueCol length:16 options:0];
    id<MTLIndirectRenderCommand> ir0 = [ricb indirectRenderCommandAtIndex:0];
    [ir0 setRenderPipelineState:icbRpso];
    [ir0 setVertexBuffer:strVb offset:0 atIndex:0];
    [ir0 setFragmentBuffer:blueCb offset:0 atIndex:0];
    [ir0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    [cb beginCommandBufferWithAllocator:al];
    re = [cb renderCommandEncoderWithDescriptor:pass()];
    [re executeCommandsInBuffer:ricb withRange:NSMakeRange(0, 1)];
    [re endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    CHECK(!x && icbRpso && ricb && pixel(color, 32, 32) == 0xff0000ff, @"render ICB drew blue: %08x %@", pixel(color, 32, 32), x ?: (id)@"");

    // Phase 3: Object + Mesh shaders (emulated/native on Intel UHD!)
    MTL4MeshRenderPipelineDescriptor *mpd = [MTL4MeshRenderPipelineDescriptor new];
    mpd.objectFunctionDescriptor = fn(@"obj_tri");
    mpd.meshFunctionDescriptor = fn(@"mesh_tri");
    mpd.fragmentFunctionDescriptor = fn(@"frag_mesh");
    mpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    e = nil;
    id<MTLRenderPipelineState> meshPso = [comp newRenderPipelineStateWithDescriptor:mpd compilerTaskOptions:nil error:&e];
    CHECK(meshPso != nil, @"mesh render pipeline created %@", e.localizedDescription ?: @"");
    const float yellowCol[4] = {1, 1, 0, 1};
    id<MTLBuffer> yellowCb = [d newBufferWithBytes:yellowCol length:16 options:0];
    [cb beginCommandBufferWithAllocator:al];
    re = [cb renderCommandEncoderWithDescriptor:pass()];
    [re setRenderPipelineState:meshPso];
    [at setAddress:yellowCb.gpuAddress atIndex:0];
    [re setArgumentTable:at atStages:MTLRenderStageObject];
    [re drawMeshThreadgroups:MTLSizeMake(1, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
    [re endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    CHECK(!x && pixel(color, 32, 32) == 0xffffff00, @"object + mesh shader drew yellow: %08x %@", pixel(color, 32, 32), x ?: (id)@"");

    // Phase 3: Tile shader in a render pass
    MTL4TileRenderPipelineDescriptor *tpd = [MTL4TileRenderPipelineDescriptor new];
    tpd.tileFunctionDescriptor = fn(@"tile_count");
    tpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    e = nil;
    id<MTLRenderPipelineState> tilePso = [comp newRenderPipelineStateWithDescriptor:tpd compilerTaskOptions:nil error:&e];
    CHECK(tilePso != nil, @"tile render pipeline created %@", e.localizedDescription ?: @"");
    id<MTLBuffer> tileCntBuf = [d newBufferWithLength:16 options:0];
    memset(tileCntBuf.contents, 0, 16);
    MTL4RenderPassDescriptor *tilePass = pass();
    tilePass.tileWidth = 16; tilePass.tileHeight = 16;
    [cb beginCommandBufferWithAllocator:al];
    re = [cb renderCommandEncoderWithDescriptor:tilePass];
    NSUInteger tw = re.tileWidth, th = re.tileHeight;
    [re setRenderPipelineState:tilePso];
    [at setAddress:tileCntBuf.gpuAddress atIndex:0];
    [re setArgumentTable:at atStages:MTLRenderStageTile];
    [re dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
    [re endEncoding];
    [cb endCommandBuffer];
    x = run(q, cb);
    uint32_t tileHits = *(uint32_t *)tileCntBuf.contents;
    CHECK(!x && tw == 16 && th == 16 && tileHits == 16, @"tile shader ran across 64x64 / 16x16 = 16 tiles: got %u (tile %lux%lu) %@", tileHits, (unsigned long)tw, (unsigned long)th, x ?: (id)@"");

    // Phase 3: Dynamic libraries (compile, serialize, reload by URL)
    MTLCompileOptions *dlOpts = [MTLCompileOptions new];
    dlOpts.libraryType = MTLLibraryTypeDynamic;
    dlOpts.installName = @"/tmp/test_m4_dyn.metallib";
    MTL4LibraryDescriptor *dld = [MTL4LibraryDescriptor new];
    dld.source = @"#include <metal_stdlib>\nusing namespace metal;\nextern int dyn_mul3(int x);\nint dyn_mul3(int x) { return x * 3; }\n";
    dld.options = dlOpts;
    e = nil;
    id<MTLLibrary> dlSrc = [comp newLibraryWithDescriptor:dld error:&e];
    id<MTLDynamicLibrary> dlib = dlSrc ? [comp newDynamicLibrary:dlSrc error:&e] : nil;
    complete(dlib, "MTLDynamicLibrary");
    NSURL *dlUrl = [NSURL fileURLWithPath:@"/tmp/test_m4_dyn.metallib"];
    BOOL dlWrote = dlib && [dlib serializeToURL:dlUrl error:&e];
    id<MTLDynamicLibrary> dlib2 = dlWrote ? [comp newDynamicLibraryWithURL:dlUrl error:&e] : nil;
    CHECK(dlib && dlib2 && [dlib.installName isEqualToString:@"/tmp/test_m4_dyn.metallib"] && [dlib2.installName isEqualToString:@"/tmp/test_m4_dyn.metallib"],
          @"dynamic library create, serialize & load by URL %@", e.localizedDescription ?: @"");

    // Phase 4: Metal 4 & Metal 3 family reporting
    CHECK([d supportsFamily:MTLGPUFamilyMetal4] && [d supportsFamily:MTLGPUFamilyMetal3],
          @"supportsFamily reports Metal 3 and Metal 4");

    // Phase 4: Real Vulkan depth bounds testing (setDepthTestMinBound:maxBound:)
    {
        MTLTextureDescriptor *dcTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        dcTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dbColor = [d newTextureWithDescriptor:dcTd];
        MTLTextureDescriptor *ddTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        ddTd.usage = MTLTextureUsageRenderTarget;
        ddTd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dbDepth = [d newTextureWithDescriptor:ddTd];

        MTL4LibraryDescriptor *dbLd = [MTL4LibraryDescriptor new];
        dbLd.source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                       "struct VOut { float4 p [[position]]; };\n"
                       "vertex VOut db_vs(uint id [[vertex_id]]) {\n"
                       "  float2 q[3] = { {-1,-1}, {3,-1}, {-1,3} };\n"
                       "  return { float4(q[id], 0.5, 1.0) };\n"
                       "}\n"
                       "fragment float4 db_fs(constant float4 &col [[buffer(0)]]) { return col; }\n";
        e = nil;
        id<MTLLibrary> dbLib = [comp newLibraryWithDescriptor:dbLd error:&e];
        MTL4LibraryFunctionDescriptor *dbVs = [MTL4LibraryFunctionDescriptor new]; dbVs.library = dbLib; dbVs.name = @"db_vs";
        MTL4LibraryFunctionDescriptor *dbFs = [MTL4LibraryFunctionDescriptor new]; dbFs.library = dbLib; dbFs.name = @"db_fs";
        MTL4RenderPipelineDescriptor *dbPd = [MTL4RenderPipelineDescriptor new];
        dbPd.vertexFunctionDescriptor = dbVs; dbPd.fragmentFunctionDescriptor = dbFs;
        dbPd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> dbPso = [comp newRenderPipelineStateWithDescriptor:dbPd compilerTaskOptions:nil error:&e];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways;
        dsd.depthWriteEnabled = NO;
        id<MTLDepthStencilState> dsNoWrite = [d newDepthStencilStateWithDescriptor:dsd];

        float green[4] = {0, 1, 0, 1}, blue[4] = {0, 0, 1, 1};
        id<MTLBuffer> gBuf = [d newBufferWithBytes:green length:16 options:0];
        id<MTLBuffer> bBuf = [d newBufferWithBytes:blue length:16 options:0];

        auto dbPass = [&](BOOL clear) {
            MTL4RenderPassDescriptor *rp = [MTL4RenderPassDescriptor new];
            rp.colorAttachments[0].texture = dbColor;
            rp.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1); // red
            rp.depthAttachment.texture = dbDepth;
            rp.depthAttachment.loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = 0.5;
            return rp;
        };

        // Pass 1: depth cleared to 0.5, bounds [0.6, 0.9] -> green quad rejected, pixel stays red (0xff0000ff)
        [cb beginCommandBufferWithAllocator:al];
        re = [cb renderCommandEncoderWithDescriptor:dbPass(YES)];
        [re setRenderPipelineState:dbPso];
        [re setDepthStencilState:dsNoWrite];
        [re setDepthTestMinBound:0.6f maxBound:0.9f];
        [at setAddress:gBuf.gpuAddress atIndex:0];
        [re setArgumentTable:at atStages:MTLRenderStageFragment];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb endCommandBuffer];
        x = run(q, cb);
        uint32_t pxReject = pixel(dbColor, 32, 32);

        // Pass 2: depth still 0.5, bounds [0.4, 0.6] -> blue quad accepted, pixel becomes blue (0xffff0000)
        [cb beginCommandBufferWithAllocator:al];
        re = [cb renderCommandEncoderWithDescriptor:dbPass(NO)];
        [re setRenderPipelineState:dbPso];
        [re setDepthStencilState:dsNoWrite];
        [re setDepthTestMinBound:0.4f maxBound:0.6f];
        [at setAddress:bBuf.gpuAddress atIndex:0];
        [re setArgumentTable:at atStages:MTLRenderStageFragment];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb endCommandBuffer];
        NSError *x2 = run(q, cb);
        uint32_t pxAccept = pixel(dbColor, 32, 32);
        CHECK(!x && !x2 && pxReject == 0xff0000ff && pxAccept == 0xffff0000,
              @"depth bounds test rejects outside [0.6,0.9] (0x%08x) and accepts inside [0.4,0.6] (0x%08x) %@ %@",
              pxReject, pxAccept, x ?: (id)@"", x2 ?: (id)@"");
    }

    // Phase 4: Color attachment mapping (MTLLogicalToPhysicalColorAttachmentMap)
    {
        MTLTextureDescriptor *cmTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        cmTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> phys0 = [d newTextureWithDescriptor:cmTd];
        id<MTLTexture> phys1 = [d newTextureWithDescriptor:cmTd];
        MTL4LibraryDescriptor *cmLd = [MTL4LibraryDescriptor new];
        cmLd.source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                       "struct VOut { float4 p [[position]]; };\n"
                       "struct FOut { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; };\n"
                       "vertex VOut cm_vs(uint id [[vertex_id]]) {\n"
                       "  float2 q[3] = { {-1,-1}, {3,-1}, {-1,3} };\n"
                       "  return { float4(q[id], 0, 1) };\n"
                       "}\n"
                       "fragment FOut cm_fs() { return { float4(1,0,0,1), float4(0,1,0,1) }; }\n";
        e = nil;
        id<MTLLibrary> cmLib = [comp newLibraryWithDescriptor:cmLd error:&e];
        MTL4LibraryFunctionDescriptor *cmVs = [MTL4LibraryFunctionDescriptor new]; cmVs.library = cmLib; cmVs.name = @"cm_vs";
        MTL4LibraryFunctionDescriptor *cmFs = [MTL4LibraryFunctionDescriptor new]; cmFs.library = cmLib; cmFs.name = @"cm_fs";
        MTL4RenderPipelineDescriptor *cmPd = [MTL4RenderPipelineDescriptor new];
        cmPd.vertexFunctionDescriptor = cmVs; cmPd.fragmentFunctionDescriptor = cmFs;
        cmPd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        cmPd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        cmPd.colorAttachmentMappingState = MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
        id<MTLRenderPipelineState> cmPso = [comp newRenderPipelineStateWithDescriptor:cmPd compilerTaskOptions:nil error:&e];

        MTL4RenderPassDescriptor *cmPass = [MTL4RenderPassDescriptor new];
        cmPass.supportColorAttachmentMapping = YES;
        cmPass.colorAttachments[0].texture = phys0;
        cmPass.colorAttachments[0].loadAction = MTLLoadActionClear; cmPass.colorAttachments[0].storeAction = MTLStoreActionStore;
        cmPass.colorAttachments[1].texture = phys1;
        cmPass.colorAttachments[1].loadAction = MTLLoadActionClear; cmPass.colorAttachments[1].storeAction = MTLStoreActionStore;

        MTLLogicalToPhysicalColorAttachmentMap *cam = [MTLLogicalToPhysicalColorAttachmentMap new];
        [cam setPhysicalIndex:1 forLogicalIndex:0]; // logical 0 (red) -> physical 1
        [cam setPhysicalIndex:0 forLogicalIndex:1]; // logical 1 (green) -> physical 0

        [cb beginCommandBufferWithAllocator:al];
        re = [cb renderCommandEncoderWithDescriptor:cmPass];
        [re setColorAttachmentMap:cam];
        [re setRenderPipelineState:cmPso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb endCommandBuffer];
        x = run(q, cb);
        uint32_t p0 = pixel(phys0, 16, 16), p1 = pixel(phys1, 16, 16);
        CHECK(!x && cmPso && p0 == 0xff00ff00 && p1 == 0xff0000ff,
              @"colorAttachmentMap swapped outputs: phys0=0x%08x (green) phys1=0x%08x (red) %@", p0, p1, x ?: (id)@"");
    }

    // Phase 4: Custom MSAA sample positions
    {
        MTLSamplePosition def4[4] = {};
        [d getDefaultSamplePositions:def4 count:4];
        BOOL defOk = (def4[0].x > 0 && def4[0].x < 1 && def4[3].y > 0 && def4[3].y < 1);
        BOOL progSup = [d areProgrammableSamplePositionsSupported];
        MTLTextureDescriptor *msTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        msTd.textureType = MTLTextureType2DMultisample;
        msTd.sampleCount = 4;
        msTd.storageMode = MTLStorageModePrivate;
        msTd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> msTex = [d newTextureWithDescriptor:msTd];
        MTLTextureDescriptor *resTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        resTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> resTex = [d newTextureWithDescriptor:resTd];

        MTL4LibraryDescriptor *msLd = [MTL4LibraryDescriptor new];
        msLd.source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                       "struct VOut { float4 p [[position]]; };\n"
                       "vertex VOut ms_vs(uint id [[vertex_id]]) {\n"
                       "  float2 q[3] = { {-1,-1}, {3,-1}, {-1,3} };\n"
                       "  return { float4(q[id], 0, 1) };\n"
                       "}\n"
                       "fragment float4 ms_fs() { return float4(0, 1, 1, 1); }\n";
        e = nil;
        id<MTLLibrary> msLib = [comp newLibraryWithDescriptor:msLd error:&e];
        MTL4LibraryFunctionDescriptor *msVs = [MTL4LibraryFunctionDescriptor new]; msVs.library = msLib; msVs.name = @"ms_vs";
        MTL4LibraryFunctionDescriptor *msFs = [MTL4LibraryFunctionDescriptor new]; msFs.library = msLib; msFs.name = @"ms_fs";
        MTL4RenderPipelineDescriptor *msPd = [MTL4RenderPipelineDescriptor new];
        msPd.vertexFunctionDescriptor = msVs; msPd.fragmentFunctionDescriptor = msFs;
        msPd.rasterSampleCount = 4;
        msPd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> msPso = [comp newRenderPipelineStateWithDescriptor:msPd compilerTaskOptions:nil error:&e];

        MTL4RenderPassDescriptor *msPass = [MTL4RenderPassDescriptor new];
        msPass.colorAttachments[0].texture = msTex;
        msPass.colorAttachments[0].resolveTexture = resTex;
        msPass.colorAttachments[0].loadAction = MTLLoadActionClear;
        msPass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        if (progSup) {
            MTLSamplePosition custom4[4] = {
                MTLSamplePositionMake(0.125f, 0.125f), MTLSamplePositionMake(0.375f, 0.125f),
                MTLSamplePositionMake(0.125f, 0.375f), MTLSamplePositionMake(0.375f, 0.375f),
            };
            [msPass setSamplePositions:custom4 count:4];
        }
        [cb beginCommandBufferWithAllocator:al];
        re = [cb renderCommandEncoderWithDescriptor:msPass];
        [re setRenderPipelineState:msPso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb endCommandBuffer];
        x = run(q, cb);
        uint32_t msPx = pixel(resTex, 16, 16);
        CHECK(!x && defOk && msPso && msPx == 0xffffff00,
              @"MSAA 4x custom sample positions (prog=%d) resolved cyan 0x%08x %@", (int)progSup, msPx, x ?: (id)@"");
    }

    // Phase 4: Rasterization rate maps (VRS)
    {
        BOOL rmSup = [d supportsRasterizationRateMapWithLayerCount:1];
        float hRates[2] = {1.0f, 0.5f}, vRates[2] = {1.0f, 0.5f};
        MTLRasterizationRateLayerDescriptor *rl = [[MTLRasterizationRateLayerDescriptor alloc]
            initWithSampleCount:MTLSizeMake(2, 2, 0) horizontal:hRates vertical:vRates];
        MTLRasterizationRateMapDescriptor *rmd = [MTLRasterizationRateMapDescriptor
            rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(64, 64, 0) layer:rl];
        rmd.label = @"test-vrs";
        id<MTLRasterizationRateMap> rmap = [d newRasterizationRateMapWithDescriptor:rmd];
        MTLSize physSz = rmap ? [rmap physicalSizeForLayer:0] : MTLSizeMake(0, 0, 0);
        MTLSizeAndAlign psa = rmap ? rmap.parameterBufferSizeAndAlign : MTLSizeAndAlign{0, 0};
        id<MTLBuffer> pbuf = (psa.size > 0) ? [d newBufferWithLength:psa.size options:MTLResourceStorageModeShared] : nil;
        if (rmap && pbuf) [rmap copyParameterDataToBuffer:pbuf offset:0];
        MTLCoordinate2D pc = rmap ? [rmap mapScreenToPhysicalCoordinates:MTLCoordinate2DMake(32, 32) forLayer:0] : MTLCoordinate2DMake(0, 0);
        MTLCoordinate2D sc = rmap ? [rmap mapPhysicalToScreenCoordinates:pc forLayer:0] : MTLCoordinate2DMake(0, 0);

        MTLTextureDescriptor *rmTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:MAX(physSz.width, 1ul) height:MAX(physSz.height, 1ul) mipmapped:NO];
        rmTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rmTex = [d newTextureWithDescriptor:rmTd];

        MTL4LibraryDescriptor *rmLd = [MTL4LibraryDescriptor new];
        rmLd.source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                       "struct VOut { float4 p [[position]]; };\n"
                       "vertex VOut rm_vs(uint id [[vertex_id]]) {\n"
                       "  float2 q[3] = { {-1,-1}, {3,-1}, {-1,3} };\n"
                       "  return { float4(q[id], 0, 1) };\n"
                       "}\n"
                       "fragment float4 rm_fs() { return float4(1, 0, 1, 1); }\n";
        e = nil;
        id<MTLLibrary> rmLib = [comp newLibraryWithDescriptor:rmLd error:&e];
        MTL4LibraryFunctionDescriptor *rmVs = [MTL4LibraryFunctionDescriptor new]; rmVs.library = rmLib; rmVs.name = @"rm_vs";
        MTL4LibraryFunctionDescriptor *rmFs = [MTL4LibraryFunctionDescriptor new]; rmFs.library = rmLib; rmFs.name = @"rm_fs";
        MTL4RenderPipelineDescriptor *rmPd = [MTL4RenderPipelineDescriptor new];
        rmPd.vertexFunctionDescriptor = rmVs; rmPd.fragmentFunctionDescriptor = rmFs;
        rmPd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rmPso = [comp newRenderPipelineStateWithDescriptor:rmPd compilerTaskOptions:nil error:&e];

        MTL4RenderPassDescriptor *rmPass = [MTL4RenderPassDescriptor new];
        rmPass.rasterizationRateMap = rmap;
        rmPass.renderTargetWidth = 64;
        rmPass.renderTargetHeight = 64;
        rmPass.colorAttachments[0].texture = rmTex;
        rmPass.colorAttachments[0].loadAction = MTLLoadActionClear;
        rmPass.colorAttachments[0].storeAction = MTLStoreActionStore;

        [cb beginCommandBufferWithAllocator:al];
        re = [cb renderCommandEncoderWithDescriptor:rmPass];
        [re setRenderPipelineState:rmPso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb endCommandBuffer];
        x = run(q, cb);
        uint32_t rmPx = pixel(rmTex, 4, 4);
        CHECK(rmSup && rmap && physSz.width > 0 && physSz.width <= 64 && psa.size > 0 && sc.x >= 30.0f && !x && rmPx == 0xffff00ff,
              @"rasterizationRateMap (phys %lux%lu param=%lu sc=%.1f,%.1f) rendered magenta 0x%08x %@",
              (unsigned long)physSz.width, (unsigned long)physSz.height, (unsigned long)psa.size, sc.x, sc.y, rmPx, x ?: (id)@"");
    }

    // Phase 4: Placement sparse textures & buffers via MTL4CommandQueue
    {
        MTLSize st = [d sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:MTLPixelFormatRGBA8Unorm sampleCount:1];
        NSUInteger stBytes = [d sparseTileSizeInBytes];
        CHECK(st.width > 0 && st.height > 0 && stBytes == 16384,
              @"sparseTileSize=%lux%lux%lu bytes=%lu", (unsigned long)st.width, (unsigned long)st.height, (unsigned long)st.depth, (unsigned long)stBytes);

        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.type = MTLHeapTypePlacement;
        hd.storageMode = MTLStorageModePrivate;
        hd.size = 256 * 1024;
        hd.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize16;
        id<MTLHeap> pHeap = [d newHeapWithDescriptor:hd];

        MTLTextureDescriptor *spTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:128 height:128 mipmapped:NO];
        spTd.storageMode = MTLStorageModePrivate;
        spTd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        spTd.placementSparsePageSize = MTLSparsePageSize16;
        id<MTLTexture> spA = [d newTextureWithDescriptor:spTd];
        id<MTLTexture> spB = [d newTextureWithDescriptor:spTd];
        CHECK(pHeap && spA && spB && spA.isSparse && spB.isSparse,
              @"placement sparse textures created (isSparse=%d,%d)", (int)spA.isSparse, (int)spB.isSparse);

        MTL4UpdateSparseTextureMappingOperation mapOp = {};
        mapOp.mode = MTLSparseTextureMappingModeMap;
        mapOp.textureRegion = MTLRegionMake2D(0, 0, 1, 1);
        mapOp.textureLevel = 0; mapOp.textureSlice = 0; mapOp.heapOffset = 0;
        [q updateTextureMappings:spA heap:pHeap operations:&mapOp count:1];

        // Fill tile (0,0) of spA via render clear to cyan, then copy mapping (0,0) -> spB (0,0)
        MTL4RenderPassDescriptor *spPass = [MTL4RenderPassDescriptor new];
        spPass.colorAttachments[0].texture = spA;
        spPass.colorAttachments[0].loadAction = MTLLoadActionClear;
        spPass.colorAttachments[0].storeAction = MTLStoreActionStore;
        spPass.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 1, 1); // cyan
        [cb beginCommandBufferWithAllocator:al];
        re = [cb renderCommandEncoderWithDescriptor:spPass];
        [re endEncoding];
        [cb endCommandBuffer];
        x = run(q, cb);

        MTL4CopySparseTextureMappingOperation cpOp = {};
        cpOp.sourceRegion = MTLRegionMake2D(0, 0, 1, 1);
        cpOp.sourceLevel = 0; cpOp.sourceSlice = 0;
        cpOp.destinationOrigin = MTLOriginMake(0, 0, 0);
        cpOp.destinationLevel = 0; cpOp.destinationSlice = 0;
        [q copyTextureMappingsFromTexture:spA toTexture:spB operations:&cpOp count:1];

        // Read back mapped (4,4) and unmapped (120,120) from spA and mapped (4,4) from spB
        id<MTLBuffer> rbA = [d newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> rbAu = [d newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> rbB = [d newBufferWithLength:16 options:MTLResourceStorageModeShared];
        [cb beginCommandBufferWithAllocator:al];
        ce = [cb computeCommandEncoder];
        [ce copyFromTexture:spA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,4,0) sourceSize:MTLSizeMake(1,1,1)
                   toBuffer:rbA destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
        [ce copyFromTexture:spA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(120,120,0) sourceSize:MTLSizeMake(1,1,1)
                   toBuffer:rbAu destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
        [ce copyFromTexture:spB sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,4,0) sourceSize:MTLSizeMake(1,1,1)
                   toBuffer:rbB destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
        [ce endEncoding];
        [cb endCommandBuffer];
        NSError *xSp = run(q, cb);
        uint32_t vA = *(uint32_t *)rbA.contents, vAu = *(uint32_t *)rbAu.contents, vB = *(uint32_t *)rbB.contents;

        // Unmap tile (0,0) of spA -> reads 0
        mapOp.mode = MTLSparseTextureMappingModeUnmap;
        [q updateTextureMappings:spA heap:nil operations:&mapOp count:1];
        [cb beginCommandBufferWithAllocator:al];
        ce = [cb computeCommandEncoder];
        [ce copyFromTexture:spA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,4,0) sourceSize:MTLSizeMake(1,1,1)
                   toBuffer:rbA destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
        [ce endEncoding];
        [cb endCommandBuffer];
        NSError *xUn = run(q, cb);
        uint32_t vAun = *(uint32_t *)rbA.contents;
        CHECK(!x && !xSp && !xUn && vA == 0xffffff00 && vB == 0xffffff00 && vAu == 0 && vAun == 0,
              @"sparse texture map/copy/unmap: mappedA=0x%08x copiedB=0x%08x unmappedA=0x%08x afterUnmapA=0x%08x",
              vA, vB, vAu, vAun);

        // Placement sparse buffers: map, fill, copy mapping, unmap
        id<MTLBuffer> sbA = [d newBufferWithLength:65536 options:MTLResourceStorageModePrivate placementSparsePageSize:MTLSparsePageSize16];
        id<MTLBuffer> sbB = [d newBufferWithLength:65536 options:MTLResourceStorageModePrivate placementSparsePageSize:MTLSparsePageSize16];
        MTL4UpdateSparseBufferMappingOperation bmOp = { MTLSparseTextureMappingModeMap, NSMakeRange(0, 1), 0 };
        [q updateBufferMappings:sbA heap:pHeap operations:&bmOp count:1];
        [cb beginCommandBufferWithAllocator:al];
        ce = [cb computeCommandEncoder];
        [ce fillBuffer:sbA range:NSMakeRange(0, 16384) value:0xAB];
        [ce endEncoding];
        [cb endCommandBuffer];
        x = run(q, cb);

        MTL4CopySparseBufferMappingOperation bcOp = { NSMakeRange(0, 1), 1 }; // tile 0 -> tile 1
        [q copyBufferMappingsFromBuffer:sbA toBuffer:sbB operations:&bcOp count:1];
        bmOp.mode = MTLSparseTextureMappingModeUnmap;
        [q updateBufferMappings:sbA heap:nil operations:&bmOp count:1];

        id<MTLBuffer> sbRead = [d newBufferWithLength:32768 options:MTLResourceStorageModeShared];
        id<MTLBuffer> sbReadA = [d newBufferWithLength:16 options:MTLResourceStorageModeShared];
        [cb beginCommandBufferWithAllocator:al];
        ce = [cb computeCommandEncoder];
        [ce copyFromBuffer:sbB sourceOffset:0 toBuffer:sbRead destinationOffset:0 size:32768];
        [ce copyFromBuffer:sbA sourceOffset:0 toBuffer:sbReadA destinationOffset:0 size:16];
        [ce endEncoding];
        [cb endCommandBuffer];
        NSError *xSb = run(q, cb);
        const uint8_t *bBytes = (const uint8_t *)sbRead.contents;
        const uint8_t *aBytes = (const uint8_t *)sbReadA.contents;
        CHECK(!x && !xSb && sbA && sbB && bBytes[0] == 0x00 && bBytes[16384] == 0xAB && aBytes[0] == 0x00,
              @"sparse buffer map/copy/unmap: dstTile0=0x%02x dstTile1=0x%02x unmappedSrc=0x%02x",
              bBytes[0], bBytes[16384], aBytes[0]);
    }

    // Phase 4: Shader logging (MTLLogState + MTL4CommandBufferOptions.logState)
    {
        MTLLogStateDescriptor *lsd = [MTLLogStateDescriptor new];
        lsd.level = MTLLogLevelInfo;
        lsd.bufferSize = 512; // too small (< 1024)
        e = nil;
        id<MTLLogState> badLs = [d newLogStateWithDescriptor:lsd error:&e];
        lsd.bufferSize = 4096;
        NSError *e2 = nil;
        id<MTLLogState> ls = [d newLogStateWithDescriptor:lsd error:&e2];
        if (ls) [ls addLogHandler:^(NSString *sub, NSString *cat, MTLLogLevel lvl, NSString *msg) { (void)sub; (void)cat; (void)lvl; (void)msg; }];
        MTL4CommandBufferOptions *cbo = [MTL4CommandBufferOptions new];
        cbo.logState = ls;
        [cb beginCommandBufferWithAllocator:al options:cbo];
        [cb endCommandBuffer];
        x = run(q, cb);
        CHECK(!badLs && e && ls && !e2 && !x, @"MTLLogState validates bufferSize and runs cleanly on MTL4CommandBuffer");
    }

    // What is genuinely not supported (ML encoder) still fails cleanly without crashing
    [cb beginCommandBufferWithAllocator:al];
    id mlEnc = [cb machineLearningCommandEncoder];
    [cb endCommandBuffer];
    x = run(q, cb);
    CHECK(!mlEnc && x != nil, @"unsupported ML encoder fails cleanly: %@", x.localizedDescription);

    // Many frames: as fast as they go
    const int frames = 600;
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    for (int i = 0; i < frames; i++) @autoreleasepool {
        [cb beginCommandBufferWithAllocator:al];
        re = [cb renderCommandEncoderWithDescriptor:pass()];
        for (int k = 0; k < 20; k++) draw(re, k & 1 ? 128 : 0, k & 1 ? 256 : 384, 1);
        [re endEncoding];
        [cb endCommandBuffer];
        [al reset];
        if (i == frames - 1) x = run(q, cb);
        else [q commit:&cb count:1];
    }
    double s = CFAbsoluteTimeGetCurrent() - t0;
    CHECK(!x && pixel(color, 56, 56) == 0xffffffff, @"%d frames of 20 draws: %.0f a second", frames, frames / s);
    printf("%d of %d checks right\n", gChecks - gBad, gChecks);
    return gBad ? 1 : 0;
} }
