// A texture streaming burst must finish its uploads without waiting for the open render pass.
#include "../m3_routea_nvn_mtl.m"
#include <assert.h>

static const char seed_msl[] =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void seed(device uint *dst [[buffer(0)]], constant uint &word [[buffer(1)]]) { dst[0] = word; dst[1] = 0; }\n";
static id<MTLComputePipelineState> seed;

static size_t live_bytes(NSHashTable *buffers) { @autoreleasepool {
    size_t bytes = 0;
    for (id<MTLBuffer> b in buffers.allObjects) bytes += b.length;
    return bytes;
} }

static void check_budget(NSHashTable *buffers, size_t limit, const char *phase) {
    size_t bytes = live_bytes(buffers);
    if (bytes > limit) fprintf(stderr, "%s retained %zu MiB (limit %zu MiB); driver allocated %zu MiB\n",
                               phase, bytes >> 20, limit >> 20, g_dev.currentAllocatedSize >> 20);
    assert(bytes <= limit);
}

static id<MTLTexture> upload(NSHashTable *buffers, size_t bytes, MTLStorageMode storage, uint32_t word, bool bc) { @autoreleasepool {
    unsigned side = bc ? 4 : 1;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:side height:side mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    if (bc) d.usage = MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
    id<MTLTexture> t = [g_dev newTextureWithDescriptor:d];
    assert(t);
    size_t off;
    id<MTLBuffer> stage = up_alloc(bytes, &off, storage);
    [buffers addObject:stage];
    if (storage == MTLStorageModeShared) {
        memcpy((uint8_t *)stage.contents + off, &word, sizeof word);
    } else {
        [g_up_ce setComputePipelineState:seed];
        [g_up_ce setBuffer:stage offset:off atIndex:0];
        [g_up_ce setBytes:&word length:sizeof word atIndex:1];
        [g_up_ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    }
    if (bc) {
        id<MTLTexture> view = [t newTextureViewWithPixelFormat:t.pixelFormat];
        assert(view);
        size_t poff;
        id<MTLBuffer> params = up_param_alloc(&poff);
        uint32_t p[] = {(uint32_t)off, 8, side, side, 1};
        memcpy((uint8_t *)params.contents + poff, p, sizeof p);
        if (g_nup_decs == g_up_deccap) {
            g_up_deccap += 16;
            g_up_decs = realloc(g_up_decs, g_up_deccap * sizeof *g_up_decs);
        }
        g_up_decs[g_nup_decs++] = (up_dec){stage, params, 0, poff, 1, 1, view};
        [g_up_refs addObject:view];
    } else {
        up_blit_add(stage, off, 256, 256, MTLSizeMake(1, 1, 1), t, 0, 0);
    }
    [g_up_refs addObject:t];
    return t;
} }

static void check_pixels(id<MTLTexture> t, uint32_t expected) {
    uint32_t pixels[16] = {0};
    [t getBytes:pixels bytesPerRow:t.width * 4 fromRegion:MTLRegionMake2D(0, 0, t.width, t.height) mipmapLevel:0];
    for (size_t i = 0; i < t.width * t.height; i++) assert(pixels[i] == expected);
}

int main(void) { @autoreleasepool {
    g_dev = MTLCreateSystemDefaultDevice();
    g_q = [g_dev newCommandQueue];
    assert(g_q);
    g_tier1_args = getenv("DM_TEST_TIER1") != NULL;
    if (!g_tier1_args) {
        g_res = [g_dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:NULL];
        assert(g_res);
        [g_q addResidencySet:g_res];
    }
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:@(seed_msl) options:nil error:NULL];
    seed = [g_dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"seed"] error:NULL];
    assert(seed);
    NSHashTable *buffers = [NSHashTable weakObjectsHashTable];
    NSMutableArray<id<MTLTexture>> *textures = [NSMutableArray new];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [g_dev newTextureWithDescriptor:d];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    id<MTLCommandBuffer> draw = [g_q commandBuffer];
    g_cb = draw;
    id<MTLRenderCommandEncoder> enc = [draw renderCommandEncoderWithDescriptor:pass];
    size_t peak = 0;
    for (unsigned i = 0; i < 14; i++) {
        bool bc = i % 2 == 1;
        uint32_t word = bc ? 0xf800u : 0xff500000u | i;
        [textures addObject:upload(buffers, 32u << 20, MTLStorageModePrivate, word, bc)];
        peak = MAX(peak, live_bytes(buffers));
    }
    assert(peak <= (96u << 20) && "a streaming burst cannot exceed three 32 MiB blocks");
    id<MTLTexture> large = upload(buffers, 36u << 20, MTLStorageModeShared, 0xffffffffu, false);
    check_budget(buffers, 36u << 20, "Oversized upload");
    id<MTLTexture> small = upload(buffers, 256, MTLStorageModeShared, 0xff302010u, false);
    check_budget(buffers, 4u << 20, "After oversized upload");
    id<MTLTexture> next = upload(buffers, 256, MTLStorageModeShared, 0xff123456u, false);
    up_flush();
    [enc endEncoding];
    [draw commit];
    [draw waitUntilCompleted];
    assert(draw.status == MTLCommandBufferStatusCompleted);
    check_pixels(target, 0xffff0000u);
    for (unsigned i = 0; i < textures.count; i++)
        check_pixels(textures[i], i % 2 ? 0xff0000ffu : 0xff500000u | i);
    check_pixels(large, 0xffffffffu);
    check_pixels(small, 0xff302010u);
    check_pixels(next, 0xff123456u);
    printf("PASS: classic upload burst peaked at %zu MiB; blits, BC1 decoding and the open render pass are intact\n", peak >> 20);
} }
