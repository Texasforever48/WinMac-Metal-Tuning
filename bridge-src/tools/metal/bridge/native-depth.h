// CPU recognition of complete mode-0 depth copies emitted by
// MetalTexture::record_twin_sync. Never sample a texture on the CPU.
#pragma once
#include <stdint.h>
static inline int native_depth_span(const uint64_t *cmd, uint64_t left, uint64_t n) {
    // K_SYNC_DEPTH = 23, length = 6, mode 0 = R16Uint -> depth.
    if ((n != 1 && n != 3 && n != 6) || left < 6*n) return 0;
    if (!cmd[4] || !cmd[5] || cmd[4] > 16384 || cmd[5] > 16384 ||
        cmd[4] * cmd[5] * n < (n == 3 || n == 6 ? 98304 : 262144)) return 0;
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t *p = cmd + 6*i;
        if (p[0] != (23u | (6u << 16)) || p[1] || !p[2] || !p[3] ||
            p[4] != cmd[4] || p[5] != cmd[5]) return 0;
    }
    return 1;
}
// Called only after validating a full depth upload, including all layers
// and the matching mode 4 when paired. Accept only emit_clear's complete
// standalone K_PASS + K_END_PASS, never a draw pass, view, or barrier.
static inline int native_depth_clear_after(const uint64_t *next, uint64_t left,
        uint64_t root, uint64_t width, uint64_t height, uint64_t layers, int paired) {
    if (left < 54 || next[0] != (5u | (53u << 16)) || next[53] != (6u | (1u << 16)) ||
        !root || !width || !height || (layers != 1 && layers != 3 && layers != 6)) return 0;
    const uint64_t *p = next + 1;
    if (p[40] != root || p[41] || p[42] != 1 || p[48] != width || p[49] != height ||
        p[50] != 1 || p[51] != layers) return 0;
    if (paired ? (layers != 1 || p[44] != root || p[45] || p[46] != 1) :
                 (p[44] || p[45] || p[46] || p[47])) return 0;
    for (int i = 0; i < 40; ++i) if (p[i]) return 0;
    return 1;
}

// Only for a complete mode 1+5 pair accepted by native_read_pair_ok.
// Two adjacent texels per lane, with no tail access or bounds branch.
static inline int native_depth_dual_shape(uint64_t mode, uint64_t width, uint64_t height) {
    return mode == 1 && width && !(width & 1u) && height &&
        width <= 16384 && height <= 16384 && width * height >= 262144;
}

#ifdef __OBJC__
static inline int native_depth_source_ok(id<MTLTexture> s, id<MTLTexture> d) {
    if (!s || !d || s == d || s.parentTexture || d.parentTexture ||
        s.sampleCount != 1 || d.sampleCount != 1 ||
        s.storageMode != MTLStorageModePrivate || d.storageMode != MTLStorageModePrivate ||
        s.buffer || d.buffer || s.iosurface || d.iosurface ||
        (s.heap && s.heap == d.heap) ||
        !(s.usage & MTLTextureUsageShaderRead) || !(d.usage & MTLTextureUsageRenderTarget) ||
        s.pixelFormat != MTLPixelFormatR16Uint || s.swizzle.red != MTLTextureSwizzleRed ||
        s.mipmapLevelCount != 1 || d.mipmapLevelCount != 1) return 0;
    return 1;
}

enum { NATIVE_D16 = 0, NATIVE_D16_ARRAY = 1, NATIVE_D32S8 = 2 };
// A complete ordered run is mandatory: no intermediate barrier, missing
// layer, different level or unrecognized alias. Shadow blits in V17 read
// the *parent* and ignore view swizzles. Keep that convention here.
static inline int native_depth_route(const uint64_t *cmd, uint64_t left,
    id<MTLTexture> src, id<MTLTexture> dst)
{
    NSUInteger n = src.arrayLength;
    if (!native_depth_span(cmd, left, n) || n != dst.arrayLength ||
        !native_depth_source_ok(src, dst) ||
        src.width != cmd[4] || src.height != cmd[5] ||
        dst.width != cmd[4] || dst.height != cmd[5]) return -1;
    const BOOL ds = dst.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    if (!ds && dst.pixelFormat != MTLPixelFormatDepth16Unorm) return -1;
    if (ds && n != 1) return -1;
    MTLTextureType expected = n > 1 ? MTLTextureType2DArray : MTLTextureType2D;
    if (src.textureType != expected || dst.textureType != expected) return -1;
    for (NSUInteger i = 0; i < n; ++i) {
        __unsafe_unretained id<MTLTexture> s = OBJ(cmd[6*i + 2]), d = OBJ(cmd[6*i + 3]);
        if ((s.parentTexture ?: s) != src || (d.parentTexture ?: d) != dst ||
            s.textureType != MTLTextureType2D || d.textureType != MTLTextureType2D ||
            s.pixelFormat != src.pixelFormat || d.pixelFormat != dst.pixelFormat ||
            s.swizzle.red != MTLTextureSwizzleRed || d.swizzle.red != MTLTextureSwizzleRed ||
            s.parentRelativeLevel || d.parentRelativeLevel ||
            s.parentRelativeSlice != i || d.parentRelativeSlice != i) return -1;
    }
    return ds ? NATIVE_D32S8 : n > 1 ? NATIVE_D16_ARRAY : NATIVE_D16;
}

// Reverse direction. The engine emits one 2D view per slice. Validate the
// same ordered, complete run as the forward path, including view parents
// and level zero. Swapping only the CPU metadata leaves all texture data live.
static inline unsigned native_shadow_read_run(const uint64_t *cmd, uint64_t left,
    id<MTLTexture> depth, id<MTLTexture> twin)
{
    NSUInteger n = depth.arrayLength;
    if ((n != 3 && n != 6) || left < 6*n || depth.pixelFormat != MTLPixelFormatDepth16Unorm ||
        !(depth.usage & MTLTextureUsageShaderRead) || !(twin.usage & MTLTextureUsageShaderWrite) ||
        depth.swizzle.red != MTLTextureSwizzleRed) return 0;
    uint64_t rev[6*6];
    for (NSUInteger i = 0; i < n; ++i) {
        const uint64_t *a = cmd + 6*i;
        if (a[0] != (23u | (6u << 16)) || a[1] != 1) return 0;
        uint64_t *b = rev + 6*i;
        b[0] = a[0]; b[1] = 0; b[2] = a[3]; b[3] = a[2]; b[4] = a[4]; b[5] = a[5];
    }
    return native_depth_route(rev, 6*n, twin, depth) == NATIVE_D16_ARRAY ? (unsigned)n : 0;
}

static id<MTLComputePipelineState> native_shadow_read_pipeline(void)
{
    static dispatch_once_t once;
    static id<MTLComputePipelineState> state;
    dispatch_once(&once, ^{
        // Same normalized read, rounding and integer write as depth_to_u16.
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void shadow_array(texture2d_array<float,access::read> src [[texture(0)]],\n"
        "    texture2d_array<uint,access::write> dst [[texture(1)]], uint3 p [[thread_position_in_grid]]) {\n"
        "    float z = src.read(p.xy,p.z).x;\n"
        "    dst.write(uint4(uint(saturate(z)*65535.0f + 0.5f),0,0,0),p.xy,p.z);\n"
        "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"shadow_array"];
        id<MTLComputePipelineState> p = fn ? [device newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (p && p.maxTotalThreadsPerThreadgroup >= 128) state = p;
        else fprintf(stderr,"winmac_metal: shadow array fallback: %s\n",err.localizedDescription.UTF8String ?: "unsupported");
    });
    return state;
}

// A full-screen triangle covers every sample in a single-sampled image.
// D16 gets the same quarter-code bias as mtl4_make_render_pass_desc to
// survive both truncate and nearest conversion. D32S8 uses the original
// exact 0x37800080 multiplier. Never normalize a 32-bit integer twin.
static id<MTLRenderPipelineState> native_depth_pipeline(int route,
    id<MTLDepthStencilState> *depth, id<MTL4ArgumentTable> *table) API_AVAILABLE(macos(26.0))
{
    static id<MTLRenderPipelineState> made[3];
    static id<MTLDepthStencilState> ds;
    static id<MTL4ArgumentTable> at;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSError *error = nil;
        NSString *source = @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "float4 pos(uint i) { return float4(i==1?3.f:-1.f,i==2?3.f:-1.f,0.f,1.f); }\n"
        "struct V { float4 p [[position]]; };\n"
        "struct Layer { float4 p [[position]]; uint slice [[render_target_array_index]]; float sid [[user(locn0)]]; };\n"
        "struct LIn { float4 p [[position]]; float sid [[user(locn0)]]; };\n"
        "struct Z { float z [[depth(any)]]; };\n"
        "vertex V ndepth_v(uint i [[vertex_id]]) { return V{pos(i)}; }\n"
        "vertex Layer ndepth_array(uint i [[vertex_id]], uint j [[instance_id]]) { return Layer{pos(i),j,float(j)}; }\n"
        "float code(uint v) { return v==0u?0.f:v==65535u?1.f:(float(v)+0.25f)*(1.f/65535.f); }\n"
        "fragment Z ndepth_16(V v [[stage_in]], texture2d<uint,access::read> s [[texture(0)]]) {\n"
        "    return Z{code(s.read(uint2(v.p.xy)).x)}; }\n"
        "fragment Z ndepth_layers(LIn v [[stage_in]], texture2d_array<uint,access::read> s [[texture(0)]]) {\n"
        "    return Z{code(s.read(uint2(v.p.xy),uint(v.sid+0.5f)).x)}; }\n"
        "fragment Z ndepth_32(V v [[stage_in]], texture2d<uint,access::read> s [[texture(0)]]) {\n"
        "    return Z{float(s.read(uint2(v.p.xy)).x)*as_type<float>(0x37800080u)}; }\n";
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = YES;
        ds = [device newDepthStencilStateWithDescriptor:dd];
        at = mtl4_make_arg_table(1, 1, 0, NO);
        NSArray *names = @[@"ndepth_16", @"ndepth_layers", @"ndepth_32"];
        for (int i = 0; lib && ds && at && i < 3; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:i == NATIVE_D16_ARRAY ? @"ndepth_array" : @"ndepth_v"];
            pd.fragmentFunction = [lib newFunctionWithName:names[i]];
            // Layered rendering requires an explicit primitive topology.
            pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
            pd.depthAttachmentPixelFormat = i == NATIVE_D32S8 ?
                MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth16Unorm;
            if (i == NATIVE_D32S8) pd.stencilAttachmentPixelFormat = pd.depthAttachmentPixelFormat;
            if (pd.vertexFunction && pd.fragmentFunction)
                made[i] = [device newRenderPipelineStateWithDescriptor:pd error:&error];
            if (!made[i]) fprintf(stderr, "winmac_metal: direct depth fallback %d: %s\n", i,
                error.localizedDescription.UTF8String ?: "missing shader");
        }
        if (!lib || !ds || !at)
            fprintf(stderr, "winmac_metal: direct depth fallback: %s\n", error.localizedDescription.UTF8String ?: "unsupported");
    });
    *depth = ds;
    *table = at;
    return made[route];
}

// Only after native_depth_route has validated a complete single D32S8
// write. The next command must replace every stencil byte of the same
// level and slice. The original R8 blit ignores swizzles and reads the
// underlying root. Accept only the engine's identity-mapped 2D source.
static inline id<MTLTexture> native_pair_stencil(const uint64_t *w, uint64_t left,
        id<MTLTexture> target) {
    const uint64_t op = 23u | (6u << 16);
    if (left < 12 || w[0] != op || w[1] != 0 || !w[2] || !w[3] ||
        w[6] != op || w[7] != 4 || !w[8] || !w[9] ||
        w[4] != w[10] || w[5] != w[11] ||
        w[4] != target.width || w[5] != target.height ||
        target.pixelFormat != MTLPixelFormatDepth32Float_Stencil8 ||
        target.arrayLength != 1 || target.mipmapLevelCount != 1 ||
        target.textureType != MTLTextureType2D || target.sampleCount != 1 ||
        target.parentTexture || OBJ(w[3]) != target) return nil;
    __unsafe_unretained id<MTLTexture> src = OBJ(w[8]), view = OBJ(w[9]);
    if (!src || !view || src == target || src == OBJ(w[2]) ||
        view.parentTexture != target || view.pixelFormat != MTLPixelFormatX32_Stencil8 ||
        view.parentRelativeLevel || view.parentRelativeSlice ||
        view.width != w[4] || view.height != w[5] ||
        view.textureType != MTLTextureType2D || view.mipmapLevelCount != 1 ||
        view.sampleCount != 1 || view.arrayLength != 1 ||
        src.parentTexture || src.pixelFormat != MTLPixelFormatR8Uint ||
        src.textureType != MTLTextureType2D || src.arrayLength != 1 ||
        src.width != w[4] || src.height != w[5] ||
        src.mipmapLevelCount != 1 || src.sampleCount != 1 ||
        src.buffer || src.iosurface || src.storageMode != MTLStorageModePrivate ||
        src.swizzle.red != MTLTextureSwizzleRed || !(src.usage & MTLTextureUsageShaderRead) ||
        (src.heap && src.heap == target.heap)) return nil;
    return src;
}

// A fragment supplies the dynamic stencil reference. Both tests always
// pass, and both faces replace all eight bits. A separate library, depth
// state and argument table leave all V18 paths intact on any failure.
static id<MTLRenderPipelineState> native_pair_pipeline(
    id<MTLDepthStencilState> *depth, id<MTL4ArgumentTable> *table) API_AVAILABLE(macos(26.0))
{
    static id<MTLRenderPipelineState> state;
    static id<MTLDepthStencilState> ds;
    static id<MTL4ArgumentTable> at;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSError *error=nil;
        NSString *source = @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct V { float4 p [[position]]; };\n"
        "struct ZS { float z [[depth(any)]]; uint s [[stencil]]; };\n"
        "vertex V pair_v(uint i [[vertex_id]]) {\n"
        "    return V{float4(i==1?3.f:-1.f,i==2?3.f:-1.f,0.f,1.f)}; }\n"
        "fragment ZS pair_zs(V v [[stage_in]], texture2d<uint,access::read> depthData [[texture(0)]],\n"
        "    texture2d<uint,access::read> bytes [[texture(1)]]) {\n"
        "    uint2 p = uint2(v.p.xy);\n"
        "    return ZS{float(depthData.read(p).x)*as_type<float>(0x37800080u),bytes.read(p).x}; }\n";
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
        sd.stencilCompareFunction = MTLCompareFunctionAlways;
        sd.depthStencilPassOperation = MTLStencilOperationReplace;
        sd.readMask = 255;
        sd.writeMask = 255;
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = YES;
        dd.frontFaceStencil = sd;
        dd.backFaceStencil = sd;
        ds = [device newDepthStencilStateWithDescriptor:dd];
        at = mtl4_make_arg_table(1, 2, 0, NO);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"pair_v"];
        pd.fragmentFunction = [lib newFunctionWithName:@"pair_zs"];
        pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        if (pd.vertexFunction && pd.fragmentFunction && sd && dd && ds && at)
            state = [device newRenderPipelineStateWithDescriptor:pd error:&error];
        if (!state)
            fprintf(stderr, "winmac_metal: depth pair fallback: %s\n",error.localizedDescription.UTF8String ?: "unsupported");
    });
    if (state) { *depth = ds; *table = at; }
    return state;
}

// The reverse of the D32S8 upload uses two read-only views of the depth
// attachment. Only the two independent, non-aliased twins are writable.
static inline int native_read_plane(id<MTLTexture> t, MTLPixelFormat fmt,
        NSUInteger width, NSUInteger height, MTLTextureUsage usage)
{
    return t && t.pixelFormat == fmt && t.textureType == MTLTextureType2D &&
        t.width == width && t.height == height && t.sampleCount == 1 &&
        t.arrayLength == 1 && t.mipmapLevelCount == 1 &&
        t.storageMode == MTLStorageModePrivate && !t.buffer && !t.iosurface &&
        t.swizzle.red == MTLTextureSwizzleRed && (t.usage & usage) == usage;
}

// 1 or 3 followed immediately by 5. No intervening dependency or partial
// mip, slice, edge or region can be absorbed. The last fully validated
// pair keeps both original outer barriers and discards only the middle one.
static inline int native_read_pair_ok(const uint64_t *w, uint64_t left)
{
    const uint64_t op = 23u | (6u << 16);
    if (left < 12 || w[0] != op || (w[1] != 1 && w[1] != 3) ||
        w[6] != op || w[7] != 5 || !w[2] || !w[3] || !w[8] || !w[9] ||
        !w[4] || !w[5] || w[4] > 16384 || w[5] > 16384 ||
        w[4] != w[10] || w[5] != w[11] || w[4]*w[5] < 262144) return 0;
    __unsafe_unretained id<MTLTexture> z = OBJ(w[2]), d = OBJ(w[3]), v = OBJ(w[8]), s = OBJ(w[9]);
    MTLPixelFormat df = w[1] == 1 ? MTLPixelFormatR16Uint : MTLPixelFormatR32Uint;
    if (!native_read_plane(z, MTLPixelFormatDepth32Float_Stencil8, w[4], w[5], MTLTextureUsageShaderRead) ||
        !native_read_plane(v, MTLPixelFormatX32_Stencil8, w[4], w[5], MTLTextureUsageShaderRead) ||
        !native_read_plane(d, df, w[4], w[5], MTLTextureUsageShaderWrite) ||
        !native_read_plane(s, MTLPixelFormatR8Uint, w[4], w[5], MTLTextureUsageShaderWrite) ||
        z.parentTexture || d.parentTexture || s.parentTexture ||
        v.parentTexture != z || v.parentRelativeLevel || v.parentRelativeSlice ||
        (z.heap && (z.heap == d.heap || z.heap == s.heap))) return 0;
    // alloc_private_texture puts both non-render-target outputs in its
    // automatic heap. Live, non-aliasable root allocations there are
    // distinct. A placement heap can overlap even without makeAliasable.
    if (d.heap && d.heap == s.heap &&
        (d.heap.type != MTLHeapTypeAutomatic || [d isAliasable] || [s isAliasable]))
        return 0;
    return 1;
}

static id<MTLComputePipelineState> native_read_pair_pipeline(unsigned is32) {
    static id<MTLComputePipelineState> state[2];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        // Match depth_to_u16, depth_to_u32 and u8_copy. Exact-size
        // dispatchThreads only, including odd widths and heights.
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void read16(texture2d<float,access::read> z [[texture(0)]],\n"
        "   texture2d<uint,access::write> d [[texture(1)]],texture2d<uint,access::read> v [[texture(2)]],\n"
        "   texture2d<uint,access::write> s [[texture(3)]],uint2 p [[thread_position_in_grid]]) {\n"
        "   uint stencil = v.read(p).x; float depth = z.read(p).x;\n"
        "   d.write(uint4(uint(saturate(depth)*65535.0f + 0.5f),0,0,0),p);\n"
        "   s.write(uint4(stencil,0,0,0),p); }\n"
        "kernel void read32(texture2d<float,access::read> z [[texture(0)]],\n"
        "   texture2d<uint,access::write> d [[texture(1)]],texture2d<uint,access::read> v [[texture(2)]],\n"
        "   texture2d<uint,access::write> s [[texture(3)]],uint2 p [[thread_position_in_grid]]) {\n"
        "   uint stencil = v.read(p).x; float depth = z.read(p).x;\n"
        "   d.write(uint4(as_type<uint>(depth),0,0,0),p);\n"
        "   s.write(uint4(stencil,0,0,0),p); }\n";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        for (int i = 0; i < 2; ++i) {
            id<MTLFunction> fn = [lib newFunctionWithName:i ? @"read32" : @"read16"];
            id<MTLComputePipelineState> ps = fn ? [device newComputePipelineStateWithFunction:fn error:&error] : nil;
            if (ps && ps.maxTotalThreadsPerThreadgroup >= 128) state[i] = ps;
            else fprintf(stderr, "winmac_metal: depth read pair fallback %d: %s\n", i,
                    error.localizedDescription.UTF8String ?: "unsupported");
        }
    });
    return state[is32 != 0];
}

// One 16x8 threadgroup covers a 32x8 region. Make both independent
// fetches available before the first conversion. Keep V21's scalar
// float arithmetic, stencil width and write types for both texels.
// Compile separately so a failure cannot disable either V21 pipeline.
static id<MTLComputePipelineState> native_depth_dual_pipeline(void) {
    static id<MTLComputePipelineState> state;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void depth_dual16(texture2d<float,access::read> z [[texture(0)]],\n"
        "   texture2d<uint,access::write> d [[texture(1)]],texture2d<uint,access::read> v [[texture(2)]],\n"
        "   texture2d<uint,access::write> s [[texture(3)]],uint2 tid [[thread_position_in_grid]]) {\n"
        "   uint2 p = uint2(tid.x*2u, tid.y), q = p + uint2(1u,0u);\n"
        "   uint a = v.read(p).x; float x = z.read(p).x;\n"
        "   uint b = v.read(q).x; float y = z.read(q).x;\n"
        "   d.write(uint4(uint(saturate(x)*65535.0f + 0.5f),0,0,0),p);\n"
        "   s.write(uint4(a,0,0,0),p);\n"
        "   d.write(uint4(uint(saturate(y)*65535.0f + 0.5f),0,0,0),q);\n"
        "   s.write(uint4(b,0,0,0),q); }\n";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLFunction> fn = [lib newFunctionWithName:@"depth_dual16"];
        id<MTLComputePipelineState> p = fn ? [device newComputePipelineStateWithFunction:fn error:&error] : nil;
        if (p && p.threadExecutionWidth == 32 && p.maxTotalThreadsPerThreadgroup >= 128) state = p;
        else fprintf(stderr, "winmac_metal: depth dual fallback: %s\n",
                     error.localizedDescription.UTF8String ?: "unsupported");
    });
    return state;
}
#endif
