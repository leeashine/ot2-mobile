// Replay/retirement ordering against the real cache and a tiny Metal texture.
#include "../m3_routea_nvn_mtl.m"
#include <assert.h>
#include "t_m3_runtime_stubs.h"
extern const tex_t *test_retire_texture_snapshot(int);
extern void test_reap_texture_snapshots(uint64_t);
extern void test_owned_submission(void);
extern void test_buffer_abi(void);

module_t *module_of(const void *p) { (void)p; return NULL; }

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

static void check_tier1_arguments(uint8_t *mem) {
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
        options:nil error:&error];
    if (!lib) fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
    assert(lib);
    NvShader *f = [NvShader new];
    f->fn = [lib newFunctionWithName:@"fs"]; f->ae = [f->fn newArgumentEncoderWithBufferIndex:0];
    f->arg_len = f->ae.encodedLength; f->rf.nb = 2;
    f->rf.b[0] = (nvn_rbind){.kind = NVN_RB_CBUF, .reg = 0, .aid = 0};
    f->rf.b[1] = (nvn_rbind){.kind = NVN_RB_CBUF, .reg = 1, .aid = 2};
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = f->fn;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pipeline = [g_dev newRenderPipelineStateWithDescriptor:pd error:&error];
    assert(pipeline && f->arg_len);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:1 mipmapped:NO];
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
    [enc endEncoding];
    g_enc = nil;
    // The same immutable argument block must be bound again on a fresh
    // encoder, even though its buffer and offset match the previous draw.
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    enc = g_enc = enc_r_begin(rp);
    [enc setRenderPipelineState:pipeline];
    [enc useResource:m3_buf(b, &metal_off) usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    bind_args(enc, 1, 0, f->ab_buf, f->ab_gpu, f->ab_off, f->rf.abi);
    [enc setScissorRect:(MTLScissorRect){3, 0, 1, 1}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    g_enc = nil;
    wait_gpu(mtl_sub_commit());
    const uint8_t expected[16] = {255,0,255,255, 0,255,255,255, 0,255,255,255, 0,255,255,255};
    uint8_t pixels[sizeof expected];
    [output getBytes:pixels bytesPerRow:sizeof pixels fromRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0];
    assert(!memcmp(pixels, expected, sizeof pixels) && g_stat_args_enc - replayed == 2);
    mtl_pool_del(mem);
    mtl_pool_del(mem + 256);
}

static void check_tier1_argument_slots(void) {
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
        options:nil error:&error];
    assert(lib);
    NvShader *sh = [NvShader new];
    sh->fn = [lib newFunctionWithName:@"fs"]; sh->ae = [sh->fn newArgumentEncoderWithBufferIndex:0];
    sh->arg_len = sh->ae.encodedLength; sh->rf.nb = 2;
    sh->rf.b[0] = (nvn_rbind){.kind = NVN_RB_TEX, .reg = 34, .aid = 0};
    sh->rf.b[1] = (nvn_rbind){.kind = NVN_RB_SAMP, .reg = 7, .aid = 1};
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = sh->fn;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> ps = [g_dev newRenderPipelineStateWithDescriptor:pd error:&error];
    assert(ps && sh->arg_len);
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

    g_mem_clock += 31000000000ull;
    mtl_trim_memory(DISPATCH_MEMORYPRESSURE_WARN);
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

    struct { op_hdr h; p_clear_tex clear; op_hdr end; } clear = {
        .h = {OP_CLEAR_TEX, 8 + sizeof(p_clear_tex)}, .end = {OP_END, 8},
        .clear = {.tex = &t, .r = {.width = 2, .height = 2, .depth = 1},
                  .mask = 15, .c.f = {1, 0, 0, 1}},
    };
    uint8_t *alias_copy = mem + 512;
    mtl_sub_begin();
    mtl_exec((const uint8_t *)&clear);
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

    struct { op_hdr h; p_set_rt targets; op_hdr ch; p_clear_color clear; op_hdr end; } pass = {
        .h = {OP_SET_RT, 8 + sizeof(p_set_rt)}, .targets = {.n = 1, .color = {&t}},
        .ch = {OP_CLEAR_COLOR, 8 + sizeof(p_clear_color)}, .clear = {.index = 0, .mask = 15, .rgba = {0, 1, 0, 1}},
        .end = {OP_END, 8},
    };
    mtl_sub_begin();
    mtl_exec((const uint8_t *)&pass);
    size_t wide_offset;
    p_draw_idx indices = {.count = 4, .ibuf = (uintptr_t)mem};
    id<MTLBuffer> widened = widen_indices(&indices, &wide_offset);
    mtl_sub_copy((uintptr_t)mem, (uintptr_t)alias_copy, t.L.size);
    wait_gpu(mtl_sub_commit());
    assert(*(uint32_t *)alias_copy == green && *(uint32_t *)(alias_copy + 128) == green && alias_copy[8] == 0x51);
    assert(widened);
    const uint16_t expected_indices[] = {0, 255, 0, 255};
    assert(!memcmp((const uint8_t *)widened.contents + wide_offset, expected_indices, sizeof expected_indices));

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
    puts("PASS: copied commands survive caller reuse; live storage references stay synchronous");
    size_t page = (size_t)getpagesize(), bytes = 8 * page;
    uint8_t *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(mem != MAP_FAILED);
    check_tier1_arguments(mem);
    check_tier1_argument_slots();
    check_gpu_indices(mem, page);
    check_packaged(mem, bytes);
    check_linear_stream(mem, bytes);
    check_linear_target_alias(mem, bytes);
    puts("PASS: linear shadows observe ordered GPU writes, survive CPU patches and rehydrate from the updated pool");
    defer_drain();
    munmap(mem, bytes);
    puts("PASS: Tier 1 binding, ordered index reads, partial mip uploads, and linear streaming verified on Metal");
} }
