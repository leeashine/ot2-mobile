// Future commands must not leak replay state into the current draw.
#include "../m3_routea_nvn_mtl.m"
#include "t_m3_runtime_stubs.h"
#include <assert.h>

int ot2_nvn_hle_enabled(void) { return 0; }

static size_t append_record(uint8_t *dst, uint32_t op, const void *payload, size_t payload_size) {
    size_t size = (sizeof(op_hdr) + payload_size + 7) & ~(size_t)7;
    op_hdr header = {op, (uint32_t)size};
    memset(dst, 0, size);
    memcpy(dst, &header, sizeof header);
    if (payload_size) memcpy(dst + sizeof header, payload, payload_size);
    return size;
}

static void set_future(const uint8_t *records, size_t size, uint64_t *control) {
    *control = ctl_e(CTL_CHUNK, records, size) | CTL_LAST;
    g_exec_next = nvn_cmd_begin(control);
    g_exec_has_next = 1;
}

static void clear_future(void) {
    g_exec_has_next = 0;
}

static int check_scissor(int enabled) {
    uint8_t future[64] __attribute__((aligned(8)));
    const p_scissor small = {0, 0, 32, 32};
    const p_scissor tiny = {0, 0, 1, 1};
    size_t size = append_record(future, OP_SCISSOR, &small, sizeof small);
    size += append_record(future + size, OP_SCISSOR, &tiny, sizeof tiny);
    uint64_t control;
    const p_scissor current = {7, 11, 1920, 1080};
    R.sc = current;
    R.has_sc = enabled;
    set_future(future, size, &control);
    pso_predict_rest();
    clear_future();
    if (R.has_sc != enabled || R.sc.x != current.x || R.sc.y != current.y ||
        R.sc.w != current.w || R.sc.h != current.h) {
        fprintf(stderr, "FAIL: lookahead changed current scissor (enabled=%d): %d,%d %dx%d enabled=%d\n",
                enabled, R.sc.x, R.sc.y, R.sc.w, R.sc.h, R.has_sc);
        return 1;
    }
    return 0;
}

static void check_malformed_lookahead(void) {
    tex_t depth = {0};
    R.rt.depth = &depth;
    R.clear_d = R.clear_s = 0;
    S.ds = (ds_st){0};
    S.rast_discard = 0;
    g_exec_next = nvn_cmd_begin(NULL);
    g_exec_has_next = 1;
    assert(pass_ds_need() == 3 && "malformed lookahead must keep both depth/stencil planes");
    clear_future();
    R.rt.depth = NULL;
}

static void check_attachment_predictions(void) {
    g_dev = MTLCreateSystemDefaultDevice();
    assert(g_dev);
    NSError *error = nil;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "vertex float4 vs(uint id [[vertex_id]]) { return float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1); }"
        options:nil error:&error];
    assert(lib);
    NvShader *vs = [NvShader new];
    vs->fn = [lib newFunctionWithName:@"vs"];
    assert(vs->fn);
    NvProg *program = [NvProg new];
    program->sh[0] = vs;
    prog_t guest = {.serial = 12345};
    serial_put(guest.serial, program);
    S.prog = &guest;
    g_pass.dfmt = MTLPixelFormatDepth32Float;
    g_pass.samples = 1;
    p_draw draw = {.prim = 4, .count = 3, .instances = 1};
    uint8_t future[32] __attribute__((aligned(8)));
    size_t size = append_record(future, OP_DRAW, &draw, sizeof draw);
    uint64_t control;

    uint64_t before = g_pp_kicked;
    set_future(future, size, &control);
    pso_predict_rest();
    clear_future();
    assert(g_pp_kicked == before + 1);
    pso_key depth_key;
    pso_key_fill(&depth_key, vs, nil, g_pass.cfmt, g_pass.dfmt, 0, 1);
    assert(pso_pend_take(&depth_key) && "the actual depth-only pipeline must still compile");

    memset(g_pass.cfmt, 0, sizeof g_pass.cfmt);
    S.rast_discard = 1;
    before = g_pp_kicked;
    set_future(future, size, &control);
    pso_predict_rest();
    clear_future();
    assert(g_pp_kicked == before + 1);
    static const uint32_t no_colors[8];
    pso_key discard_key;
    pso_key_fill(&discard_key, vs, nil, no_colors, 0, 0, 1);
    assert(discard_key.rast && !discard_key.fs && discard_key.cfmt[0] == MTLPixelFormatRGBA8Unorm &&
           !discard_key.dfmt && !discard_key.sfmt && !discard_key.chmask);
    assert(pso_pend_take(&discard_key) && "raster discard must predict the isolated vertex-only pipeline");
    S.rast_discard = 0;
    S.prog = NULL;
}

int main(void) { @autoreleasepool {
    int failed = check_scissor(0) | check_scissor(1);
    if (!failed) puts("PASS: future pass scissors cannot leak into the current draw, enabled or disabled");
    check_attachment_predictions();
    check_malformed_lookahead();
    puts("PASS: depth-only and raster-discard prediction use actual attachments; malformed scans stay conservative");
    return failed;
} }
