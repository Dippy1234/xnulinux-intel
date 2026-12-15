// SPDX-License-Identifier: GPL-2.0-or-later
// A window drawn with Metal 4's command model alone: a turning cube, lit, with depth. The title and stdout say how many
// frames a second, and what went wrong if anything did. An argument: for how many seconds (0: until it is closed).
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <simd/simd.h>

static NSString *const kSource = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct U { float4x4 m; float3x3 n; float t; };\nstruct V { float4 p [[position]]; float3 n; float2 uv; float3 c; };\n"
"vertex V vtx(uint i [[vertex_id]], constant U &u [[buffer(0)]]) {\n"
"  const float2 q[6] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}}; uint f = i / 6; float2 a = q[i % 6]; float s = f & 1 ? -1 : 1;\n"
"  float3 p = f < 2 ? float3(a.x * s, a.y, s) : f < 4 ? float3(s, a.y, -a.x * s) : float3(a.x, s, -a.y * s);\n"
"  float3 n = f < 2 ? float3(0, 0, s) : f < 4 ? float3(s, 0, 0) : float3(0, s, 0);\n"
"  V v; v.p = u.m * float4(p, 1); v.n = u.n * n; v.uv = a; v.c = 0.55 + 0.45 * cos(float3(0, 2, 4) + f * 1.05 + u.t * 0.3); return v; }\n"
"fragment float4 frag(V v [[stage_in]]) { float l = 0.25 + 0.75 * saturate(dot(normalize(v.n), normalize(float3(0.4, 0.7, 0.8))));\n"
"  float2 e = smoothstep(1.0, 0.94, abs(v.uv)); return float4(v.c * l * mix(0.35, 1.0, e.x * e.y), 1); }\n";
struct U { simd_float4x4 m; simd_float3x3 n; float t; };

@interface App : NSObject <NSApplicationDelegate, NSWindowDelegate> {
    NSWindow *_window; CAMetalLayer *_layer; CADisplayLink *_link;
    id<MTLDevice> _d; id<MTL4CommandQueue> _q; id<MTL4CommandBuffer> _cb; id<MTL4CommandAllocator> _al[3]; id<MTL4ArgumentTable> _at;
    id<MTLRenderPipelineState> _rp; id<MTLDepthStencilState> _ds; id<MTLTexture> _depth; id<MTLBuffer> _u; id<MTLResidencySet> _rs;
    dispatch_semaphore_t _free; NSUInteger _frame, _counted; CFTimeInterval _start, _since; double _for; NSString *_error;
}
@end
@implementation App
- (void)applicationDidFinishLaunching:(NSNotification *)n {
    if (NSProcessInfo.processInfo.arguments.count > 1) _for = NSProcessInfo.processInfo.arguments[1].doubleValue;
    NSError *e = nil;
    _d = MTLCreateSystemDefaultDevice(); _q = [_d newMTL4CommandQueue]; _cb = [_d newCommandBuffer];
    for (int i = 0; i < 3; i++) _al[i] = [_d newCommandAllocator];
    id<MTL4Compiler> c = [_d newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&e];
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new]; ld.source = kSource;
    id<MTLLibrary> lib = [c newLibraryWithDescriptor:ld error:&e];
    MTL4LibraryFunctionDescriptor *v = [MTL4LibraryFunctionDescriptor new], *f = [MTL4LibraryFunctionDescriptor new];
    v.library = f.library = lib; v.name = @"vtx"; f.name = @"frag";
    MTL4RenderPipelineDescriptor *rd = [MTL4RenderPipelineDescriptor new];
    rd.vertexFunctionDescriptor = v; rd.fragmentFunctionDescriptor = f; rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    _rp = lib ? [c newRenderPipelineStateWithDescriptor:rd compilerTaskOptions:nil error:&e] : nil;
    if (!_rp) { printf("no pipeline: %s\n", e.localizedDescription.UTF8String); exit(1); }
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new]; dd.depthCompareFunction = MTLCompareFunctionLess; dd.depthWriteEnabled = YES;
    _ds = [_d newDepthStencilStateWithDescriptor:dd];
    MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new]; ad.maxBufferBindCount = 1;
    _at = [_d newArgumentTableWithDescriptor:ad error:&e];
    _u = [_d newBufferWithLength:3 * 256 options:MTLResourceStorageModeShared];
    _rs = [_d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&e]; [_rs addAllocation:_u]; [_rs commit]; [_q addResidencySet:_rs];
    _free = dispatch_semaphore_create(3);
    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 600) styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable backing:NSBackingStoreBuffered defer:NO];
    _window.releasedWhenClosed = NO; _window.delegate = self; _window.title = @"Metal 4"; [_window center];
    _layer = [CAMetalLayer layer]; _layer.device = _d; _layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    _window.contentView.layer = _layer; _window.contentView.wantsLayer = YES;
    [self windowDidResize:nil]; [_window makeKeyAndOrderFront:nil]; [NSApp activateIgnoringOtherApps:YES];
    _start = _since = CACurrentMediaTime();
    _link = [_window.contentView displayLinkWithTarget:self selector:@selector(draw)]; [_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}
- (void)windowDidResize:(NSNotification *)n {
    NSSize s = _window.contentView.bounds.size; CGFloat k = _window.backingScaleFactor; _layer.contentsScale = k; _layer.drawableSize = CGSizeMake(s.width * k, s.height * k);
}
- (void)windowWillClose:(NSNotification *)n { [NSApp terminate:nil]; }
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a { return YES; }
- (void)draw {
    if (dispatch_semaphore_wait(_free, DISPATCH_TIME_NOW)) return;     // three frames under way
    id<CAMetalDrawable> w = [_layer nextDrawable];
    if (!w) { dispatch_semaphore_signal(_free); return; }
    id<MTLTexture> t = w.texture;
    if (_depth.width != t.width || _depth.height != t.height) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:t.width height:t.height mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate; _depth = [_d newTextureWithDescriptor:td];
    }
    double now = CACurrentMediaTime(); NSUInteger i = _frame++ % 3; float a = now - _start, as = (float)t.width / t.height;
    simd_float4x4 r = simd_mul(simd_matrix4x4(simd_quaternion(0.5f, simd_make_float3(1, 0, 0))), simd_matrix4x4(simd_quaternion(a, simd_normalize(simd_make_float3(0.2, 1, 0)))));
    float f = 2.2, zn = 0.1, zf = 20; simd_float4x4 p = { simd_make_float4(f / as, 0, 0, 0), simd_make_float4(0, f, 0, 0), simd_make_float4(0, 0, zf / (zn - zf), -1), simd_make_float4(0, 0, zn * zf / (zn - zf), 0) };
    simd_float4x4 m = r; m.columns[3].z = -6;
    U *u = (U *)((char *)_u.contents + i * 256); u->m = simd_mul(p, m); u->t = a; u->n = simd_matrix(r.columns[0].xyz, r.columns[1].xyz, r.columns[2].xyz);
    [_al[i] reset]; [_cb beginCommandBufferWithAllocator:_al[i]];
    MTL4RenderPassDescriptor *pd = [MTL4RenderPassDescriptor new];
    pd.colorAttachments[0].texture = t; pd.colorAttachments[0].loadAction = MTLLoadActionClear; pd.colorAttachments[0].storeAction = MTLStoreActionStore; pd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.10, 1);
    pd.depthAttachment.texture = _depth; pd.depthAttachment.loadAction = MTLLoadActionClear; pd.depthAttachment.storeAction = MTLStoreActionDontCare; pd.depthAttachment.clearDepth = 1;
    id<MTL4RenderCommandEncoder> e = [_cb renderCommandEncoderWithDescriptor:pd];
    [_at setAddress:_u.gpuAddress + i * 256 atIndex:0]; [e setArgumentTable:_at atStages:MTLRenderStageVertex];
    [e setRenderPipelineState:_rp]; [e setDepthStencilState:_ds]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:36];
    [e endEncoding]; [_cb endCommandBuffer];
    MTL4CommitOptions *o = [MTL4CommitOptions new]; dispatch_semaphore_t s = _free;
    [o addFeedbackHandler:^(id<MTL4CommitFeedback> fb) { if (fb.error) { NSString *x = fb.error.localizedDescription; dispatch_async(dispatch_get_main_queue(), ^{ self->_error = x; }); } dispatch_semaphore_signal(s); }];
    [_q waitForDrawable:w]; [_q commit:&_cb count:1 options:o]; [_q signalDrawable:w]; [w present];
    _counted++;
    if (now - _since >= 2) {
        _window.title = [NSString stringWithFormat:@"Metal 4: %.0f frames a second%@", _counted / (now - _since), _error ? [@", but " stringByAppendingString:_error] : @""];
        printf("%s\n", _window.title.UTF8String); fflush(stdout); _since = now; _counted = 0;
    }
    if (_for && now - _start > _for) [NSApp terminate:nil];
}
@end
int main() { @autoreleasepool { NSApplication *a = NSApplication.sharedApplication; App *d = [App new]; a.delegate = d; [a setActivationPolicy:NSApplicationActivationPolicyRegular]; [a run]; } }
