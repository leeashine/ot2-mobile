// Replay/retirement ordering against the real cache and a tiny Metal texture.
#include "../m3_routea_nvn_mtl.m"
#include <assert.h>
#include "t_m3_runtime_stubs.h"
extern const tex_t *test_retire_texture_snapshot(int);
extern void test_reap_texture_snapshots(uint64_t);
extern void test_owned_submission(void);
extern void test_buffer_abi(void);
extern void test_command_memory(void);

module_t *module_of(const void *p) { (void)p; return NULL; }

static size_t append_record(uint8_t *dst, uint32_t op, const void *payload, size_t payload_size) {
    size_t size = (sizeof(op_hdr) + payload_size + 7) & ~(size_t)7;
    op_hdr header = {op, (uint32_t)size};
    memset(dst, 0, size);
    memcpy(dst, &header, sizeof header);
    if (payload_size) memcpy(dst + sizeof header, payload, payload_size);
    return size;
}

static void exec_records(const uint8_t *records, size_t size) {
    uint64_t control = ctl_e(CTL_CHUNK, records, size) | CTL_LAST;
    mtl_exec((const uint8_t *)&control);
}

static void wait_gpu(uint64_t fence) {
    assert(mtl_wait(fence, 2000000000ull) && !mtl_last_commit_error());
}

static id<MTLTexture> resolve_view(int tid) {
    pthread_mutex_lock(&g_rmu);
    id<MTLTexture> texture = tex_by_id(tid);
    pthread_mutex_unlock(&g_rmu);
    return texture;
}

static void check_rotating_views(void) {
    __weak id<MTLTexture> retired;
    @autoreleasepool {
        g_tier1_args = 1;
        tex_t t = {.serial = nvn_new_serial(), .d = {.format = NVN_FORMAT_RGBA8}};
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:YES];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base = [g_dev newTextureWithDescriptor:d];
        assert(base);
        retired = base;
        serial_put(t.serial, base);
        view_t v = {.set_levels = 1, .base_level = 1, .nlevels = 1, .set_swizzle = 1,
                    .swizzle = NVN_TEXTURE_SWIZZLE_B | NVN_TEXTURE_SWIZZLE_G << 3 |
                               NVN_TEXTURE_SWIZZLE_R << 6 | NVN_TEXTURE_SWIZZLE_A << 9};
        mtl_reg_tex(7, &t, &v);
        id<MTLTexture> first = resolve_view(7);
        assert(first.parentTexture == base && first.width == 2 && first.swizzle.red == MTLTextureSwizzleBlue);
        mtl_reg_tex(7, &t, &v);
        assert(resolve_view(7) == first && "registering the same mip and swizzle should not create a new Metal view");
        mtl_reg_tex(8, &t, &v);
        assert(resolve_view(8) == first && "rotating descriptor IDs should reuse the original view");
        v.base_level = 0;
        mtl_reg_tex(7, &t, &v);
        assert(resolve_view(7).width == 4 && resolve_view(8).width == 2);
        v.base_level = 1;
        v.swizzle = NVN_TEXTURE_SWIZZLE_R | NVN_TEXTURE_SWIZZLE_G << 3 |
                    NVN_TEXTURE_SWIZZLE_B << 6 | NVN_TEXTURE_SWIZZLE_A << 9;
        mtl_reg_tex(7, &t, &v);
        assert(resolve_view(7).swizzle.red == MTLTextureSwizzleRed);
        assert(resolve_view(8).swizzle.red == MTLTextureSwizzleBlue);
        id<MTLTexture> replacement = [g_dev newTextureWithDescriptor:d];
        assert(replacement);
        serial_put(t.serial, replacement);
        assert(resolve_view(8).parentTexture == replacement);
        mtl_reg_tex(7, NULL, NULL);
        mtl_reg_tex(8, NULL, NULL);
        mtl_tex_release(&t);
        defer_drain();
    }
    assert(!retired && "view reuse must not pin the retired base texture");
}

static void check_tier1_arguments(uint8_t *mem, int direct) {
    mtl_pool_add(mem, 256);
    mtl_pool_add(mem + 256, 512);
    void *first, *second;
    uint64_t off, a, b;
    NSUInteger metal_off;
    assert(mtl_gpu_addr((uintptr_t)mem, 16, &first, &off, &a) && off == 0);
    assert(mtl_gpu_addr((uintptr_t)mem + 256, 16, &second, &off, &b) && off == 256);
    assert(first != second && a != b && m3_buf(b, &metal_off) == (__bridge id<MTLBuffer>)second && metal_off == 256);
    assert(!mtl_addr((uintptr_t)mem + 240, 32, &second, &off));
    const float red[4] = {1, 0, 0, 0}, green[4] = {0, 1, 0, 0}, blue[4] = {0, 0, 1, 1};
    memcpy(mem, red, sizeof red); memcpy(mem + 256, green, sizeof green); memcpy(mem + 512, blue, sizeof blue);

    NSError *error = nil;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "struct Args { constant float4 *color [[id(0)]]; constant float4 *add [[id(2)]]; };\n"
         "vertex float4 vs(uint i [[vertex_id]]) { return float4(i == 1 ? 3.f : -1.f, i == 2 ? 3.f : -1.f, 0, 1); }\n"
         "fragment float4 fs(constant Args &a [[buffer(0)]]) { return *a.color + *a.add; }\n"
         "fragment float4 fs_direct(constant float4 *color [[buffer(0)]], constant float4 *add [[buffer(2)]]) { return *color + *add; }\n"
        options:nil error:&error];
    if (!lib) fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
    assert(lib);
    NvShader *f = [NvShader new];
    f->direct = direct;
    f->fn = [lib newFunctionWithName:direct ? @"fs_direct" : @"fs"];
    if (!direct) f->ae = [f->fn newArgumentEncoderWithBufferIndex:0];
    f->arg_len = f->ae.encodedLength; f->rf.nb = 2;
    f->rf.b[0] = (nvn_rbind){.kind = NVN_RB_CBUF, .reg = 0, .aid = 0};
    f->rf.b[1] = (nvn_rbind){.kind = NVN_RB_CBUF, .reg = 1, .aid = 2};
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = f->fn;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pipeline = [g_dev newRenderPipelineStateWithDescriptor:pd error:&error];
    assert(pipeline && (direct ? direct_layout_ok(&f->rf) : f->arg_len != 0));
    unsigned width = direct ? 6 : 4;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:width height:1 mipmapped:NO];
    td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> output = [g_dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
    rp.colorAttachments[0].texture = output; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;

    mtl_sub_begin();
    g_pass.serial++;
    RENC enc = g_enc = enc_r_begin(rp);
    [enc setRenderPipelineState:pipeline];
    S.ubo[1][0] = (p_bind_buf){.addr = (uintptr_t)mem, .size = 16};
    S.ubo[1][1] = (p_bind_buf){.addr = (uintptr_t)mem + 512, .size = 16};
    uint64_t replayed = g_stat_args_enc;
    for (unsigned i = 0; i < 3; i++) {
        if (i == 1) { S.ubo[1][0].addr = (uintptr_t)mem + 256; args_dirty_ubo(1, 0); }
        if (i == 2) { S.ubo[1][4] = S.ubo[1][0]; args_dirty_ubo(1, 4); }
        assert(encode_args(enc, f, 1, 0));
        [enc setScissorRect:(MTLScissorRect){i, 0, 1, 1}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    if (direct) {
        // The argument-buffer path overwrites slot 0. Returning to the
        // same direct shader must restore its bindings even without a
        // new NVN bind or resource generation.
        NvShader *legacy = [NvShader new];
        legacy->rf = f->rf; legacy->fn = [lib newFunctionWithName:@"fs"];
        legacy->ae = [legacy->fn newArgumentEncoderWithBufferIndex:0];
        legacy->arg_len = legacy->ae.encodedLength;
        pd.fragmentFunction = legacy->fn;
        id<MTLRenderPipelineState> legacy_ps = [g_dev newRenderPipelineStateWithDescriptor:pd error:&error];
        assert(legacy_ps);
        [enc setRenderPipelineState:legacy_ps];
        assert(encode_args(enc, legacy, 1, 0));
        [enc setScissorRect:(MTLScissorRect){3, 0, 1, 1}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:pipeline];
        assert(encode_args(enc, f, 1, 0));
        [enc setScissorRect:(MTLScissorRect){4, 0, 1, 1}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [enc endEncoding];
    g_enc = nil;
    // The same immutable argument block must be bound again on a fresh
    // encoder, even though its buffer and offset match the previous draw.
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    enc = g_enc = enc_r_begin(rp);
    [enc setRenderPipelineState:pipeline];
    if (direct) assert(encode_args(enc, f, 1, 0));
    else {
        [enc useResource:m3_buf(b, &metal_off) usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        bind_args(enc, 1, 0, f->ab_buf, f->ab_gpu, f->ab_off, f->rf.abi);
    }
    [enc setScissorRect:(MTLScissorRect){width - 1, 0, 1, 1}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    g_enc = nil;
    wait_gpu(mtl_sub_commit());
    const uint8_t expected[24] = {255,0,255,255, 0,255,255,255, 0,255,255,255,
                                  0,255,255,255, 0,255,255,255, 0,255,255,255};
    uint8_t pixels[sizeof expected] = {0};
    [output getBytes:pixels bytesPerRow:width * 4 fromRegion:MTLRegionMake2D(0, 0, width, 1) mipmapLevel:0];
    assert(!memcmp(pixels, expected, width * 4) && g_stat_args_enc - replayed == (direct ? 5u : 2u));
    mtl_pool_del(mem);
    mtl_pool_del(mem + 256);
}

static void check_tier1_argument_slots(int direct) {
    const uint32_t colors[2][2] = {{0xff0000ff, 0xff00ff00}, {0xffff0000, 0xffff0000}};
    tex_t t[2] = {0};
    for (int i = 0; i < 2; i++) {
        t[i].serial = nvn_new_serial();
        t[i].d.format = NVN_FORMAT_RGBA8;
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:1 mipmapped:NO];
        d.storageMode = MTLStorageModeShared; d.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> base = [g_dev newTextureWithDescriptor:d]; assert(base);
        [base replaceRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0 withBytes:colors[i] bytesPerRow:8];
        serial_put(t[i].serial, base);
        mtl_reg_tex(8 + i, &t[i], NULL);
    }
    const samp_par nearest = {.lod_max = 1, .aniso = 1}, linear = {.minf = 1, .magf = 1, .lod_max = 1, .aniso = 1};
    mtl_reg_samp(1, &nearest); mtl_reg_samp(2, &linear);
    NSError *error = nil;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "struct Args { texture2d<float> tex [[id(0)]]; sampler samp [[id(1)]]; };\n"
         "vertex float4 vs(uint i [[vertex_id]]) { return float4(i == 1 ? 3.f : -1.f, i == 2 ? 3.f : -1.f, 0, 1); }\n"
         "fragment float4 fs(constant Args &a [[buffer(0)]]) { return a.tex.sample(a.samp, float2(0.375, 0.5)); }\n"
         "fragment float4 fs_direct(texture2d<float> tex [[texture(0)]], sampler samp [[sampler(1)]]) { return tex.sample(samp, float2(0.375, 0.5)); }\n"
        options:nil error:&error];
    assert(lib);
    NvShader *sh = [NvShader new];
    sh->direct = direct;
    sh->fn = [lib newFunctionWithName:direct ? @"fs_direct" : @"fs"];
    if (!direct) sh->ae = [sh->fn newArgumentEncoderWithBufferIndex:0];
    sh->arg_len = sh->ae.encodedLength; sh->rf.nb = 2;
    sh->rf.b[0] = (nvn_rbind){.kind = NVN_RB_TEX, .reg = 34, .aid = 0};
    sh->rf.b[1] = (nvn_rbind){.kind = NVN_RB_SAMP, .reg = 7, .aid = 1};
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = sh->fn;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> ps = [g_dev newRenderPipelineStateWithDescriptor:pd error:&error];
    assert(ps && (direct ? direct_layout_ok(&sh->rf) : sh->arg_len != 0));
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:7 height:1 mipmapped:NO];
    td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> output = [g_dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
    rp.colorAttachments[0].texture = output; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;

    mtl_sub_begin(); g_pass.serial++;
    RENC enc = g_enc = enc_r_begin(rp);
    [enc setRenderPipelineState:ps];
    assert(state_op(OP_BIND_TEX, &(p_bind_handles){.stage = 1, .first = 34, .n = 1, .h = {8}}));
    assert(state_op(OP_BIND_SAMP, &(p_bind_handles){.stage = 1, .first = 7, .n = 1, .h = {1ull << 20}}));
    uint64_t encoded = g_stat_args_enc;
    for (unsigned i = 0; i < 7; i++) {
        if (i == 1) assert(state_op(OP_BIND_TEX, &(p_bind_handles){.stage = 1, .first = 50, .n = 1, .h = {9}}));
        if (i == 2) assert(state_op(OP_BIND_SAMP, &(p_bind_handles){.stage = 1, .first = 7, .n = 1, .h = {2ull << 20}}));
        if (i == 3) assert(state_op(OP_BIND_IMG, &(p_bind_handles){.stage = 1, .first = 2, .n = 1, .h = {9}}));
        if (i == 4) assert(state_op(OP_BIND_SAMP, &(p_bind_handles){.stage = 1, .first = 8, .n = 1, .h = {1ull << 20}}));
        if (i == 5) assert(state_op(OP_BIND_IMG, &(p_bind_handles){.stage = 1, .first = 2, .n = 1, .h = {0}}));
        if (i == 6) mtl_reg_tex(8, &t[1], NULL);
        assert(encode_args(enc, sh, 1, 0));
        [enc setScissorRect:(MTLScissorRect){i, 0, 1, 1}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [enc endEncoding]; g_enc = nil;
    wait_gpu(mtl_sub_commit());
    uint8_t pixels[7][4];
    [output getBytes:pixels bytesPerRow:sizeof pixels fromRegion:MTLRegionMake2D(0, 0, 7, 1) mipmapLevel:0];
    for (int i = 0; i < 7; i++) {
        if (i == 2 || i == 5) {
            assert(pixels[i][0] >= 191 && pixels[i][0] <= 192 && pixels[i][1] >= 63 && pixels[i][1] <= 64 && pixels[i][2] == 0 && pixels[i][3] == 255);
        } else assert(!memcmp(pixels[i], &colors[i < 2 ? 0 : 1][0], 4));
    }
    assert(g_stat_args_enc - encoded == 5 && "unreferenced texture and sampler slots must not trigger argument encoding");
    for (int i = 0; i < 2; i++) { mtl_reg_tex(8 + i, NULL, NULL); mtl_tex_release(&t[i]); }
}

static void check_pool_cache_and_uniform_update(uint8_t *mem) {
    mtl_pool_add(mem, 512);
    mtl_sub_begin();
    void *first, *found;
    uint64_t off;
    assert(mtl_addr((uintptr_t)mem + 192, 16, &first, &off) && off == 192);
    assert(mtl_addr((uintptr_t)mem + 320, 16, &found, &off) && found == first && off == 320);
    // A new overlapping pool cannot change the first-match rule, but
    // removing the first pool must invalidate the cached resource.
    mtl_pool_add(mem + 128, 384);
    assert(mtl_addr((uintptr_t)mem + 192, 16, &found, &off) && found == first);
    mtl_pool_del(mem);
    assert(mtl_addr((uintptr_t)mem + 192, 16, &found, &off) && found != first && off == 192);
    assert(!mtl_addr((uintptr_t)mem + 496, 32, &found, &off));
    assert(!mtl_addr((uintptr_t)mem + 64, 16, &found, &off));

    const uint32_t a = 0x12345678u, b = 0xaabbccddu;
    struct { uint64_t addr, size; uint32_t value; } payload = {(uintptr_t)mem + 192, 4, a};
    _Alignas(8) uint8_t record[64];
    size_t n = append_record(record, OP_UPDATE_UB, &payload, 20);
    exec_records(record, n);
    mtl_sub_copy((uintptr_t)mem + 192, (uintptr_t)mem + 256, 4);
    payload.value = b;
    n = append_record(record, OP_UPDATE_UB, &payload, 20);
    exec_records(record, n);
    memset(record, 0, sizeof record); // command memory is immediately reusable
    mtl_pool_del(mem + 128);
    assert(!mtl_addr((uintptr_t)mem + 192, 4, &found, &off));
    wait_gpu(mtl_sub_commit());
    assert(*(uint32_t *)(mem + 192) == b && *(uint32_t *)(mem + 256) == a);
}

static void check_high_vertex_streams(uint8_t *mem) {
    const float positions[6] = {-1, -1, 3, -1, -1, 3};
    const float colors[4] = {1, 0.5, 0, 1};
    memcpy(mem, positions, sizeof positions);
    memcpy(mem + 64, colors, sizeof colors);
    mtl_pool_add(mem, 256);
    NSError *error = nil;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "struct In { float2 p [[attribute(0)]]; float4 c [[attribute(1)]]; float4 z [[attribute(2)]]; };\n"
         "struct Out { float4 p [[position]]; float4 c; };\n"
         "vertex Out vs(In i [[stage_in]]) { return {float4(i.p,0,1),i.c+i.z}; }\n"
         "fragment float4 fs(Out i [[stage_in]]) { return i.c; }\n"
        options:nil error:&error];
    assert(lib);
    NvShader *vs = [NvShader new], *fs = [NvShader new];
    vs->fn = [lib newFunctionWithName:@"vs"]; fs->fn = [lib newFunctionWithName:@"fs"];
    vs->rf.nv = 3;
    for (unsigned i = 0; i < 3; i++) vs->rf.v[i].loc = vs->rf.v[i].nvn = i;
    memset(&S, 0, sizeof S);
    S.nattr = 2;
    S.attr[0] = (va_st){.fmt = NVN_FORMAT_RG32F, .stream = 14};
    S.attr[1] = (va_st){.fmt = NVN_FORMAT_RGBA32F, .stream = 15};
    S.stream[14].stride = 8;
    S.vbuf[14] = (NVNbufferRange){.address = (uintptr_t)mem, .size = sizeof positions};
    S.vbuf[15] = (NVNbufferRange){.address = (uintptr_t)mem + 64, .size = sizeof colors};
    S.chmask.mask = 0xf;
    uint32_t cf[8] = {MTLPixelFormatRGBA8Unorm};
    pso_key key;
    pso_key_fill(&key, vs, fs, cf, 0, 0, 1);
    id<MTLRenderPipelineState> pipeline = [g_dev newRenderPipelineStateWithDescriptor:pso_desc(&key, vs, fs) error:&error];
    if (!pipeline) fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
    assert(pipeline);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
    td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [g_dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    mtl_sub_begin();
    RENC enc = g_enc = enc_r_begin(rp);
    [enc setRenderPipelineState:pipeline];
    assert(bind_vertex_streams(enc, vertex_stream_mask(&vs->rf)));
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding]; g_enc = nil;
    wait_gpu(mtl_sub_commit());
    uint8_t pixel[4];
    [target getBytes:pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(pixel[0] == 255 && (pixel[1] == 127 || pixel[1] == 128) && !pixel[2] && pixel[3] == 255);
    mtl_pool_del(mem);
    memset(&S, 0, sizeof S);
}

static void check_idle_staging(void) {
    mtl_sub_begin();
    size_t offset;
    id<MTLBuffer> storage = up_alloc(256, &offset, MTLStorageModeShared);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
    td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [g_dev newTextureWithDescriptor:td];
    *(uint32_t *)((uint8_t *)storage.contents + offset) = 0xff00ff00u;
    up_blit_add(storage, offset, 256, 256, MTLSizeMake(1, 1, 1), tex, 0, 0);
    [g_up_refs addObject:tex];
    unsigned slot = (g_up_seq - 1) % UP_SLOTS;
    assert(g_up_staging[slot] == storage);
    g_mem_clock += 31000000000ull;
    mtl_trim_memory(0);
    assert(g_up_staging[slot] == storage && "an open upload batch cannot be reclaimed");
    wait_gpu(mtl_sub_commit());
    (void)q_cb(); // Drains submitted uploads before returning.
    g_mem_clock += 3000000000ull;
    mtl_trim_memory(0);
    assert(!g_up_staging[slot] && "completed idle staging is released without memory pressure");
    uint32_t pixel = 0;
    [tex getBytes:&pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    assert(pixel == 0xff00ff00u);
}

static void check_gpu_indices(uint8_t *mem, size_t page) {
    memset(mem, 7, 16);
    memset(mem + 256, 11, 16);
    mtl_pool_add(mem, page);
    id<MTLSharedEvent> gate = [g_dev newSharedEvent];
    mtl_sub_begin();
    [g_cb encodeWaitForEvent:gate value:1];
    mtl_sub_clear_buffer((uintptr_t)mem + 256, 16, 0x05050505);
    uint64_t write = mtl_sub_commit();
    mtl_sub_begin();
    size_t off;
    p_draw_idx indices = {.count = 8, .ibuf = (uintptr_t)mem};
    id<MTLBuffer> unrelated = widen_indices(&indices, &off);
    assert(((uint16_t *)((uint8_t *)unrelated.contents + off))[7] == 7);
    indices.ibuf = (uintptr_t)mem + 257;   // Deliberately unaligned source byte offset.
    id<MTLBuffer> widened = widen_indices(&indices, &off);
    assert(widened && g_done < write);
    uint64_t read = mtl_sub_commit();
    gate.signaledValue = 1;
    wait_gpu(read);
    const uint16_t *result = (const uint16_t *)((const uint8_t *)widened.contents + off);
    for (int i = 0; i < 8; i++) assert(result[i] == 5);
    mtl_pool_del(mem);
}

static uint32_t texel(id<MTLTexture> texture, NSUInteger level) {
    id<MTLBuffer> out = [g_dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [g_q commandBuffer];
    id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
    [enc copyFromTexture:texture sourceSlice:0 sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(1, 1, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256];
    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted);
    return *(uint32_t *)out.contents;
}

static void check_linear_stream(uint8_t *mem, size_t bytes) {
    pool_t pool = {.mem = mem, .size = bytes};
    tex_t t = {.magic = MAGIC('T', 'E', 'X', 0), .serial = nvn_new_serial(), .pool = &pool,
               .d = {.target = NVN_TEXTURE_TARGET_2D, .flags = NVN_TEXTURE_FLAGS_LINEAR, .format = NVN_FORMAT_RGBA8,
                     .width = 12, .height = 8, .depth = 1, .levels = 1, .stride = 64}};
    nvn_tex_layout(&t.d, &t.L);
    nvn_dirty_add_range(mem, bytes);
    mtl_pool_add(mem, bytes);
    mtl_reg_tex(8, &t, NULL);
    uint64_t protect0 = 0, pages, ns;
    id<MTLTexture> frame = nil;
    for (unsigned frame_no = 0; frame_no < 7; frame_no++) {
        if (frame_no == 4) nvn_dirty_mp_stats(&protect0, &pages, &ns);
        uint32_t color = 0xff443300 | frame_no;
        dm_guest_write_prepare(mem, sizeof color);
        memcpy(mem, &color, sizeof color);
        mtl_sub_begin();
        uint64_t prior = mtl_upload_bytes();
        frame = resolve_view(8);
        assert(frame && resolve_view(8) == frame && mtl_upload_bytes() - prior == t.L.size);
        wait_gpu(mtl_sub_commit());
        assert(texel(frame, 0) == color);
    }
    uint64_t protect1;
    nvn_dirty_mp_stats(&protect1, &pages, &ns);
    assert(protect1 == protect0 && "a hot stream should keep its pixels fresh without re-protecting its pages");

    for (unsigned i = 0; i < LINEAR_IDLE_SUBS; i++) { mtl_sub_begin(); wait_gpu(mtl_sub_commit()); }
    mtl_sub_begin();
    assert(resolve_view(8) == frame);
    wait_gpu(mtl_sub_commit());
    uint64_t bytes_before = mtl_upload_bytes();
    mtl_sub_begin();
    assert(resolve_view(8) == frame);
    wait_gpu(mtl_sub_commit());
    assert(mtl_upload_bytes() == bytes_before && texel(frame, 0) == 0xff443306);

    mtl_reg_tex(8, NULL, NULL);
    mtl_tex_release(&t);
    nvn_dirty_remove_range(mem);
    mtl_pool_del(mem);
}

static void sample_linear_args(NvShader *shader, id<MTLComputePipelineState> pipeline, uint8_t *out) {
    S.tex[5][0] = 8;
    S.ssbo[5][0] = (p_bind_buf){.addr = (uintptr_t)out, .size = 16};
    rp_pool_boundary();
    linear_prepare(shader, 5, nil, 0);
    if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    CENC enc = enc_c_begin(NULL);
    enc_c_pso(enc, pipeline);
    assert(encode_args(enc, shader, 5, 0));
    enc_c_dispatch(enc, MTLSizeMake(1, 1, 1), MTLSizeMake(4, 1, 1));
    enc_c_end(enc);
}

static void check_packaged(uint8_t *mem, size_t bytes) {
    pool_t pool = {.mem = mem, .size = bytes};
    tex_t t = {.magic = MAGIC('T', 'E', 'X', 0), .serial = nvn_new_serial(), .pool = &pool, .off = 512,
               .d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .width = 128, .height = 128,
                     .depth = 1, .levels = 2, .pkg_block_h = 1}};
    nvn_tex_layout(&t.d, &t.L);
    assert(t.L.size + t.off < bytes);
    memset(mem, 0x11, bytes);
    nvn_dirty_add_range(mem, bytes);
    mtl_pool_add(mem, bytes);
    mtl_reg_tex(8, &t, NULL);
    mtl_sub_begin();
    id<MTLTexture> original = resolve_view(8);
    wait_gpu(mtl_sub_commit());
    assert(original && texel(original, 0) == 0x11111111 && texel(original, 1) == 0x11111111);

    dm_guest_write_prepare(mem, 1); mem[0] = 0x44;
    mtl_sub_begin();
    assert(resolve_view(8) == original && resolve_view(8) == original);
    wait_gpu(mtl_sub_commit());
    uint8_t *pixels = mem + t.off;
    dm_guest_write_prepare(pixels, 1); pixels[0] = 0x77;
    uint64_t before = mtl_upload_bytes();
    mtl_sub_begin();
    id<MTLTexture> updated = resolve_view(8);
    wait_gpu(mtl_sub_commit());
    assert(updated != original && texel(updated, 0) == 0x11111177 && texel(updated, 1) == 0x11111111);
    assert(mtl_upload_bytes() - before == 128 * 128 * 4);

    // A periodic collection cannot retire a texture used by an open
    // submission, even if the idle clock has advanced beyond the limit.
    mtl_sub_begin();
    assert(resolve_view(8) == updated);
    g_mem_clock += 31000000000ull;
    mtl_trim_memory(0);
    assert(((NvPkg *)serial_get(t.serial))->tex);
    wait_gpu(mtl_sub_commit());
    g_mem_clock += 3000000000ull;
    mtl_trim_memory(0);
    mtl_sub_begin();
    id<MTLTexture> rehydrated = resolve_view(8);
    wait_gpu(mtl_sub_commit());
    assert(rehydrated != updated && texel(rehydrated, 0) == 0x11111177 && texel(rehydrated, 1) == 0x11111111);
    mtl_reg_tex(8, NULL, NULL);
    mtl_tex_release(&t);
    nvn_dirty_remove_range(mem);
    mtl_pool_del(mem);
}

static void check_linear_target_alias(uint8_t *mem, size_t bytes) {
    const uint32_t red = 0xff0000ff, blue = 0xffff0000, green = 0xff00ff00;
    pool_t pool = {.mem = mem, .size = bytes};
    tex_t t = {.magic = MAGIC('T', 'E', 'X', 0), .serial = nvn_new_serial(), .pool = &pool,
               .d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
                     .flags = NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET,
                     .width = 2, .height = 2, .depth = 1, .levels = 1, .stride = 128,
                     .swizzle = {NVN_TEXTURE_SWIZZLE_R, NVN_TEXTURE_SWIZZLE_G,
                                 NVN_TEXTURE_SWIZZLE_B, NVN_TEXTURE_SWIZZLE_A}}};
    nvn_tex_layout(&t.d, &t.L);
    memset(mem, 0x51, bytes);
    nvn_dirty_add_range(mem, bytes);
    mtl_pool_add(mem, bytes);
    mtl_reg_tex(8, &t, NULL);

    p_clear_tex clear = {
        .tex = &t, .r = {.width = 2, .height = 2, .depth = 1},
        .mask = 15, .c.f = {1, 0, 0, 1},
    };
    uint8_t clear_records[sizeof(op_hdr) + sizeof clear + 8] __attribute__((aligned(8)));
    size_t clear_size = append_record(clear_records, OP_CLEAR_TEX, &clear, sizeof clear);
    uint8_t *alias_copy = mem + 512;
    mtl_sub_begin();
    exec_records(clear_records, clear_size);
    mtl_sub_copy((uintptr_t)mem, (uintptr_t)alias_copy, t.L.size);
    wait_gpu(mtl_sub_commit());
    assert(((uint32_t *)mem)[0] == red && ((uint32_t *)mem)[1] == red &&
           *(uint32_t *)(mem + 128) == red && mem[8] == 0x51);
    assert(!memcmp(alias_copy, mem, t.L.size) && "a same-submission buffer read must see the GPU clear");

    dm_guest_write_prepare(mem + 4, sizeof blue);
    memcpy(mem + 4, &blue, sizeof blue);
    mtl_sub_begin();
    id<MTLTexture> src = resolve_view(8);
    wait_gpu(mtl_sub_commit());
    assert(src && !src.buffer && "this case must exercise the misaligned shadow");

    NSError *error = nil;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void sample_rt(texture2d<float> t [[texture(0)]], device uchar4 *out [[buffer(0)]], "
         "uint i [[thread_position_in_grid]]) { constexpr sampler s(coord::pixel, filter::nearest); "
         "out[i] = uchar4(round(t.sample(s, float2(0.5 + (i & 1), 0.5 + (i >> 1))) * 255.0)); }\n"
         "\nstruct Bindings { texture2d<float> t [[id(0)]]; device uchar4 *out [[id(1)]]; };\n"
         "kernel void sample_args(constant Bindings &a [[buffer(0)]], uint i [[thread_position_in_grid]]) { "
         "constexpr sampler s(coord::pixel, filter::nearest); "
         "a.out[i] = uchar4(round(a.t.sample(s, float2(0.5 + (i & 1), 0.5 + (i >> 1))) * 255.0)); }\n"
         "struct VertexArgs { device atomic_uint *out [[id(0)]]; };\n"
         "vertex float4 discard_vs(uint id [[vertex_id]], constant VertexArgs &a [[buffer(0)]]) { "
         "atomic_fetch_add_explicit(a.out,1,memory_order_relaxed); return float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1); }\n"
         "fragment float4 discard_fs() { return float4(1, 0, 0, 1); }\n"
        options:nil error:&error];
    if (!lib) fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
    assert(lib);
    id<MTLComputePipelineState> ps = [g_dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sample_rt"] error:&error];
    assert(ps);
    id<MTLBuffer> pixels = [g_dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [g_q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:ps]; [enc setTexture:src atIndex:0]; [enc setBuffer:pixels offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
    const uint32_t expected[] = {red, blue, red, red};
    assert(cb.status == MTLCommandBufferStatusCompleted && !memcmp(pixels.contents, expected, sizeof expected));

    p_set_rt targets = {.n = 1, .color = {&t}};
    p_clear_color clear_color = {.index = 0, .mask = 15, .rgba = {0, 1, 0, 1}};
    uint8_t pass_records[sizeof(op_hdr) * 2 + sizeof targets + sizeof clear_color + 16] __attribute__((aligned(8)));
    size_t pass_size = append_record(pass_records, OP_SET_RT, &targets, sizeof targets);
    pass_size += append_record(pass_records + pass_size, OP_CLEAR_COLOR, &clear_color, sizeof clear_color);
    mtl_sub_begin();
    exec_records(pass_records, pass_size);
    size_t wide_offset;
    p_draw_idx indices = {.count = 4, .ibuf = (uintptr_t)mem};
    id<MTLBuffer> widened = widen_indices(&indices, &wide_offset);
    mtl_sub_copy((uintptr_t)mem, (uintptr_t)alias_copy, t.L.size);
    wait_gpu(mtl_sub_commit());
    assert(*(uint32_t *)alias_copy == green && *(uint32_t *)(alias_copy + 128) == green && alias_copy[8] == 0x51);
    assert(widened);
    const uint16_t expected_indices[] = {0, 255, 0, 255};
    assert(!memcmp((const uint8_t *)widened.contents + wide_offset, expected_indices, sizeof expected_indices));

    NvShader *discard_vs = [NvShader new], *discard_fs = [NvShader new];
    discard_vs->fn = [lib newFunctionWithName:@"discard_vs"];
    discard_fs->fn = [lib newFunctionWithName:@"discard_fs"];
    assert(discard_vs->fn && discard_fs->fn);
    discard_vs->ae = [discard_vs->fn newArgumentEncoderWithBufferIndex:0];
    discard_vs->arg_len = discard_vs->ae.encodedLength;
    discard_vs->rf.nb = 1;
    discard_vs->rf.b[0] = (nvn_rbind){.kind = NVN_RB_SBUFP, .reg = 0, .aid = 0, .rw = 1};
    uint32_t *vertex_count = (uint32_t *)(mem + 1024);
    dm_guest_write_prepare(vertex_count, sizeof *vertex_count);
    *vertex_count = 0;
    S.ssbo[0][0] = (p_bind_buf){.addr = (uintptr_t)vertex_count, .size = sizeof *vertex_count};
    discard_vs->stage = 0; discard_fs->stage = 1;
    strcpy(discard_vs->key, "test-discard-vs");
    strcpy(discard_fs->key, "test-discard-fs");
    NvProg *discard_program = [NvProg new];
    discard_program->sh[0] = discard_vs;
    discard_program->sh[1] = discard_fs;
    prog_t discard_guest = {.serial = nvn_new_serial()};
    serial_put(discard_guest.serial, discard_program);
    S.prog = &discard_guest;

    uint8_t discard_records[2048] __attribute__((aligned(8)));
    uint32_t enabled = 1, disabled = 0;
    p_draw discard_draw = {.prim = 4, .count = 3, .instances = 1};
    size_t discard_size = append_record(discard_records, OP_SET_RT, &targets, sizeof targets);
    discard_size += append_record(discard_records + discard_size, OP_RAST_DISCARD, &enabled, sizeof enabled);
    discard_size += append_record(discard_records + discard_size, OP_DRAW, &discard_draw, sizeof discard_draw);
    discard_size += append_record(discard_records + discard_size, OP_RAST_DISCARD, &disabled, sizeof disabled);
    uint64_t draws_before = g_stat_draw;
    mtl_sub_begin();
    exec_records(discard_records, discard_size);
    assert(!S.rast_discard && "raster state must restore when disabled");
    mtl_sub_copy((uintptr_t)mem, (uintptr_t)alias_copy, t.L.size);
    wait_gpu(mtl_sub_commit());
    assert(g_stat_draw == draws_before + 1 && "discarded rasterization must still encode the vertex draw");
    assert(*vertex_count == 3 && "discarding fragments must preserve vertex shader side effects");
    assert(*(uint32_t *)alias_copy == green && *(uint32_t *)(alias_copy + 128) == green &&
           "raster discard must not modify color attachments");
    S.prog = NULL;
    S.ssbo[0][0] = (p_bind_buf){0};
    serial_del(discard_guest.serial);

    NvShader *shader = [NvShader new];
    shader->fn = [lib newFunctionWithName:@"sample_args"];
    shader->ae = [shader->fn newArgumentEncoderWithBufferIndex:0];
    shader->arg_len = shader->ae.encodedLength;
    shader->rf.nb = 2;
    shader->rf.b[0] = (nvn_rbind){.kind = NVN_RB_TEX, .reg = 0, .aid = 0};
    shader->rf.b[1] = (nvn_rbind){.kind = NVN_RB_SBUFP, .reg = 0, .aid = 1, .rw = 1};
    id<MTLComputePipelineState> args_ps = [g_dev newComputePipelineStateWithFunction:shader->fn error:&error];
    assert(args_ps && shader->arg_len);

    // One command buffer: an old sample, ordered buffer writes, then a new
    // sample of the SAME private texture. An upload submitted before the
    // main buffer would make either the old or the new sample incorrect.
    uint8_t *old = mem + 1024, *new = old + 16, *again = new + 16;
    mtl_sub_begin();
    sample_linear_args(shader, args_ps, old);
    mtl_sub_clear_buffer((uintptr_t)mem, 4, blue);
    mtl_sub_copy((uintptr_t)alias_copy, (uintptr_t)mem + 4, 4);
    sample_linear_args(shader, args_ps, new);
    uint64_t uploaded = mtl_upload_bytes();
    sample_linear_args(shader, args_ps, again);
    wait_gpu(mtl_sub_commit());
    const uint32_t all_green[] = {green, green, green, green};
    const uint32_t after_buffer_write[] = {blue, green, green, green};
    assert(!memcmp(old, all_green, sizeof all_green));
    assert(!memcmp(new, after_buffer_write, sizeof after_buffer_write));
    assert(!memcmp(again, after_buffer_write, sizeof after_buffer_write));
    assert(mtl_upload_bytes() == uploaded && "unrelated GPU buffer writes must not refresh the shadow again");

    // The next consumer must also observe writes whose fence is already
    // completed, even though no CPU write fault has occurred.
    mtl_sub_begin();
    mtl_sub_clear_buffer((uintptr_t)mem + 4, 4, red);
    wait_gpu(mtl_sub_commit());
    mtl_sub_begin();
    sample_linear_args(shader, args_ps, new);
    wait_gpu(mtl_sub_commit());
    const uint32_t after_fence[] = {blue, red, green, green};
    assert(!memcmp(new, after_fence, sizeof after_fence));

    // The shadow is discardable only after its pool writeback completes.
    // Rehydration must use the GPU-updated pool, not stale CPU bytes.
    mtl_sub_begin();
    id<MTLTexture> before_trim = resolve_view(8);
    wait_gpu(mtl_sub_commit());
    g_mem_clock += 35000000000ull;
    mtl_trim_memory(DISPATCH_MEMORYPRESSURE_WARN);
    mtl_sub_begin();
    id<MTLTexture> rehydrated = resolve_view(8);
    sample_linear_args(shader, args_ps, new);
    wait_gpu(mtl_sub_commit());
    assert(rehydrated && rehydrated != before_trim && !memcmp(new, after_fence, sizeof after_fence));
    memset(&R, 0, sizeof R);
    memset(&S, 0, sizeof S);

    mtl_reg_tex(8, NULL, NULL);
    mtl_tex_release(&t);
    nvn_dirty_remove_range(mem);
    mtl_pool_del(mem);
}

static void check_image_retention(uint8_t *mem, size_t bytes) {
    pool_t pool = {.mem = mem, .size = bytes};
    tex_t t = {.magic = MAGIC('T', 'E', 'X', 0), .serial = nvn_new_serial(), .pool = &pool,
               .d = {.target = NVN_TEXTURE_TARGET_2D, .flags = NVN_TEXTURE_FLAGS_IMAGE, .format = NVN_FORMAT_RGBA8,
                     .width = 16, .height = 16, .depth = 1, .levels = 1, .pkg_block_h = 1,
                     .swizzle = {NVN_TEXTURE_SWIZZLE_B, NVN_TEXTURE_SWIZZLE_G, NVN_TEXTURE_SWIZZLE_R, NVN_TEXTURE_SWIZZLE_A}}};
    nvn_tex_layout(&t.d, &t.L);
    assert(t.L.size <= bytes);
    memset(mem, 0, bytes);
    nvn_dirty_add_range(mem, bytes);
    mtl_pool_add(mem, bytes);
    mtl_reg_tex(8, &t, NULL);
    NSError *error = nil;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "struct Args { texture2d<float, access::write> image [[id(0)]]; };\n"
         "kernel void paint(constant Args &a [[buffer(0)]]) { a.image.write(float4(1,0,0,1), uint2(0)); }\n"
        options:nil error:&error];
    if (!lib) fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
    assert(lib);
    NvShader *shader = [NvShader new];
    shader->fn = [lib newFunctionWithName:@"paint"];
    shader->ae = [shader->fn newArgumentEncoderWithBufferIndex:0];
    shader->arg_len = shader->ae.encodedLength;
    shader->rf.nb = 1;
    shader->rf.b[0] = (nvn_rbind){.kind = NVN_RB_IMG, .reg = 0, .aid = 0, .rw = 1};
    id<MTLComputePipelineState> ps = [g_dev newComputePipelineStateWithFunction:shader->fn error:&error];
    assert(ps && shader->arg_len == 8);
    mtl_sub_begin();
    id<MTLTexture> original = resolve_view(8);
    assert(original.parentTexture && original.swizzle.red == MTLTextureSwizzleBlue);
    S.img[5][0] = 8;
    CENC enc = enc_c_begin(NULL);
    enc_c_pso(enc, ps);
    assert(encode_args(enc, shader, 5, 0));
    enc_c_dispatch(enc, MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1));
    enc_c_end(enc);
    wait_gpu(mtl_sub_commit());
    assert(texel(original.parentTexture, 0) == 0xff0000ff);
    g_mem_clock += 31000000000ull;
    mtl_trim_memory(DISPATCH_MEMORYPRESSURE_WARN);
    mtl_sub_begin();
    id<MTLTexture> retained = resolve_view(8);
    wait_gpu(mtl_sub_commit());
    assert(retained == original && texel(original.parentTexture, 0) == 0xff0000ff);
    mtl_reg_tex(8, NULL, NULL);
    mtl_tex_release(&t);
    nvn_dirty_remove_range(mem);
    mtl_pool_del(mem);
}


int main(int argc, char **argv) { @autoreleasepool {
    int images = argc == 2 && !strcmp(argv[1], "--images");
    if (!images) setenv("DM_TEST_TIER1", "1", 1);
    else unsetenv("DM_TEST_TIER1");
    setenv("DM_TBUF_ALIGN", "256", 1);
    mtl_init();
    if (images) {
        if (g_tier1_args) { puts("SKIP: writable texture argument buffers require Tier 2"); return 0; }
        size_t bytes = 4 * (size_t)getpagesize();
        uint8_t *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        assert(mem != MAP_FAILED);
        check_image_retention(mem, bytes);
        defer_drain();
        munmap(mem, bytes);
        puts("PASS: GPU-written packaged image survives pressure and its sampled swizzle is preserved");
        return 0;
    }
    test_buffer_abi();
    const tex_t *snapshot = test_retire_texture_snapshot(-1);
    uint64_t serial = snapshot->serial;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:NO];
    id<MTLTexture> resource = [g_dev newTextureWithDescriptor:d]; assert(resource);
    // CPU Finalize ran before this already-recorded command reached replay.
    serial_put(serial, resource); resource = nil;
    assert(g_by_serial.n == 1);
    const tex_t *registered = test_retire_texture_snapshot(3);
    uint64_t registered_serial = registered->serial;
    resource = [g_dev newTextureWithDescriptor:d]; assert(resource);
    serial_put(registered_serial, resource); resource = nil;
    test_reap_texture_snapshots(7);
    assert(g_by_serial.n == 2 && "queued references must survive the grace period");
    test_reap_texture_snapshots(8);
    assert(!serial_get(serial) && "retired snapshots must not orphan a cache created after CPU Finalize");
    assert(serial_get(registered_serial) && "descriptors outlive the CPU texture object");
    mtl_reg_tex(3, NULL, NULL);
    assert(serial_get(registered_serial) && "another descriptor still owns the texture");
    mtl_reg_tex(4, NULL, NULL);
    assert(g_by_serial.n == 0 && "the last descriptor releases a retired texture");
    tex_t live = {.magic = MAGIC('T', 'E', 'X', 0), .serial = nvn_new_serial()};
    resource = [g_dev newTextureWithDescriptor:d]; assert(resource);
    serial_put(live.serial, resource); resource = nil;
    mtl_reg_tex(5, &live, NULL); mtl_reg_tex(5, NULL, NULL);
    assert(serial_get(live.serial) && "a live CPU texture must keep its rendered contents");
    mtl_tex_release(&live);
    assert(g_by_serial.n == 0);
    assert(g_texture_retired.n == 0 && g_texture_descriptor_refs.n == 0);
    g_done = UINT64_MAX; defer_drain();
    assert(g_deferred.count == 0);
    puts("PASS: queued texture replay cannot retain a finalized texture indefinitely");
    check_rotating_views();
    puts("PASS: rotating descriptors reuse real Metal views without pinning old textures");
    g_done = 0;
    test_owned_submission();
    test_command_memory();
    puts("PASS: copied commands survive caller reuse; live storage references stay synchronous");
    size_t page = (size_t)getpagesize(), bytes = 8 * page;
    uint8_t *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(mem != MAP_FAILED);
    check_tier1_arguments(mem, 0);
    check_tier1_arguments(mem, 1);
    check_tier1_argument_slots(0);
    check_tier1_argument_slots(1);
    check_pool_cache_and_uniform_update(mem);
    check_high_vertex_streams(mem);
    check_idle_staging();
    check_gpu_indices(mem, page);
    check_packaged(mem, bytes);
    check_linear_stream(mem, bytes);
    check_linear_target_alias(mem, bytes);
    puts("PASS: linear shadows observe ordered GPU writes, survive CPU patches and rehydrate from the updated pool");
    defer_drain();
    munmap(mem, bytes);
    puts("PASS: Tier 1 binding, ordered index reads, partial mip uploads, and linear streaming verified on Metal");
} }
