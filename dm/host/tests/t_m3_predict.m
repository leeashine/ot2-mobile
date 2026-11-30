// Future passes must not change the scissor used by the current draw.
#include "../m3_routea_nvn_mtl.m"
#include "t_m3_runtime_stubs.h"
#include <assert.h>

int ot2_nvn_hle_enabled(void) { return 0; }

static int check_scissor(int enabled) {
    struct {
        op_hdr first;
        p_scissor small;
        op_hdr second;
        p_scissor tiny;
        op_hdr end;
    } future = {
        .first = {OP_SCISSOR, sizeof(op_hdr) + sizeof(p_scissor)},
        .small = {0, 0, 32, 32},
        .second = {OP_SCISSOR, sizeof(op_hdr) + sizeof(p_scissor)},
        .tiny = {0, 0, 1, 1},
        .end = {OP_END, sizeof(op_hdr)},
    };
    const p_scissor current = {7, 11, 1920, 1080};
    R.sc = current;
    R.has_sc = enabled;
    g_exec_next = (const uint8_t *)&future;
    pso_predict_rest();
    g_exec_next = NULL;
    if (R.has_sc != enabled || R.sc.x != current.x || R.sc.y != current.y ||
        R.sc.w != current.w || R.sc.h != current.h) {
        fprintf(stderr, "FAIL: lookahead changed current scissor (enabled=%d): %d,%d %dx%d enabled=%d\n",
                enabled, R.sc.x, R.sc.y, R.sc.w, R.sc.h, R.has_sc);
        return 1;
    }
    return 0;
}

static void check_depth_only_prediction(void) {
    g_dev = MTLCreateSystemDefaultDevice();
    assert(g_dev);
    NSError *error = nil;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "vertex float4 vs(uint id [[vertex_id]]) { return float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1); }"
        options:nil error:&error];
    assert(lib);
    NvShader *vs = [NvShader new]; vs->fn = [lib newFunctionWithName:@"vs"];
    assert(vs->fn);
    NvProg *program = [NvProg new]; program->sh[0] = vs;
    prog_t guest = {.serial = 12345};
    serial_put(guest.serial, program);
    S.prog = &guest;
    g_pass.dfmt = MTLPixelFormatDepth32Float;
    g_pass.samples = 1;
    struct { op_hdr h; p_draw draw; op_hdr end; } future = {
        .h = {OP_DRAW, sizeof(op_hdr) + sizeof(p_draw)}, .draw = {.count = 3},
        .end = {OP_END, sizeof(op_hdr)}
    };
    uint64_t before = g_pp_kicked;
    g_exec_next = (const uint8_t *)&future;
    pso_predict_rest();
    g_exec_next = NULL;
    // There is one real depth-only attachment set. Omitting the depth
    // attachment would speculatively create an invalid all-empty pipeline.
    assert(g_pp_kicked == before + 1);
    pso_key key;
    pso_key_fill(&key, vs, nil, g_pass.cfmt, g_pass.dfmt, 0, 1, 0);
    assert(pso_pend_take(&key) && "the actual depth-only pipeline must still compile");
    S.prog = NULL;
}

int main(void) { @autoreleasepool {
    int failed = check_scissor(0) | check_scissor(1);
    if (!failed) puts("PASS: future pass scissors cannot leak into the current draw, enabled or disabled");
    check_depth_only_prediction();
    puts("PASS: depth-only prediction submits a real pipeline, never an attachmentless guess");
    return failed;
} }
