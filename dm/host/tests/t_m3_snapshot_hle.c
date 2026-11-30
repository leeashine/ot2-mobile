// Synthetic host metadata; no guest binary or captured commands.
#include "../m3_routea_hle_nvn.c"
const tex_t *test_retire_texture_snapshot(int descriptor) {
    NVNtexture texture = {0};
    tex_t *t = TX(&texture);
    t->magic = MAGIC('T', 'E', 'X', 0); t->serial = nvn_new_serial();
    if (descriptor >= 0) { mtl_reg_tex(descriptor, t, NULL); mtl_reg_tex(descriptor + 1, t, NULL); }
    const tex_t *copy = snap_tex(&texture);
    h_nvnTextureFinalize(&texture);
    return copy;
}
void test_reap_texture_snapshots(uint64_t completed_submit) { snap_tick(completed_submit); }

void test_buffer_abi(void) {
    uint8_t memory[512];
    NVNmemoryPool pool = {0}; ((pool_t *)&pool)->mem = memory;
    NVNbufferBuilder b = {0};
    NVNbuffer buffer = {0};
    h_nvnBufferBuilderSetStorage(&b, &pool, 128, 224);
    assert(h_nvnBufferInitialize(&buffer, &b));
    uint64_t off, size;
    memcpy(&off, (const uint8_t *)&buffer + 0x18, sizeof off);
    memcpy(&size, (const uint8_t *)&buffer + 0x20, sizeof size);
    assert(off == 128 && size == 224 && h_nvnBufferMap(&buffer) == memory + off &&
           h_nvnBufferGetAddress(&buffer) == (uintptr_t)(memory + off));
}

// Deterministic regression for the DM_NVN_ASYNC_SUBMIT ownership seam.
// The parent Objective-C test calls this public helper.
void test_owned_submission(void) {
    static const uint8_t expected_async_safe[OP_COUNT_] = {
        [OP_VIEWPORTS] = 1,
        [OP_SCISSOR] = 1,
        [OP_DEPTH_RANGE] = 1,
        [OP_BIND_STATE] = 1,
        [OP_BIND_VATTR] = 1,
        [OP_BIND_VSTREAM] = 1,
        [OP_STENCIL] = 1,
        [OP_POLY_OFFSET] = 1,
        [OP_COPY_STRIDE] = 1,
        [OP_BLEND_COLOR] = 1,
        [OP_COPY_IMAGE_STRIDE] = 1,
        [OP_DEPTH_CLAMP] = 1,
    };
    for (uint32_t op = 0; op < OP_COUNT_; op++)
        assert(x_op_async_safe(op) == expected_async_safe[op]);
    assert(!x_op_async_safe(OP_COUNT_) && !x_op_async_safe(UINT32_MAX));
    assert(!x_op_async_safe(OP_BIND_PROGRAM));
    assert(!x_op_async_safe(OP_SET_RT));
    assert(!x_op_async_safe(OP_COPY_T2T));
    assert(!x_op_async_safe(OP_FENCE_SYNC));
    assert(!x_op_async_safe(OP_CLEAR_COLOR));
    assert(!x_op_async_safe(OP_CLEAR_DS));
    assert(!x_op_async_safe(OP_CLEAR_TEX));
    uint8_t called[48] = {0}, jumped[40] = {0}, root[40] = {0};
    put_hdr(called, OP_BEGIN, 8);
    put_hdr(called + 8, OP_UPDATE_UB, 32);
    uint64_t dst = 0x12340000, count = 4;
    uint32_t inline_value = 0x11223344;
    memcpy(called + 16, &dst, 8);
    memcpy(called + 24, &count, 8);
    memcpy(called + 32, &inline_value, 4);
    put_hdr(called + 40, OP_END, 8);

    put_hdr(jumped, OP_CLEAR_COLOR, 32);
    p_clear_color clear = {.index = 3, .mask = 15, .rgba = {0.25f, 0.5f, 0.75f, 1.0f}};
    memcpy(jumped + 8, &clear, sizeof clear);
    put_hdr(jumped + 32, OP_END, 8);

    put_hdr(root, OP_BEGIN, 8);
    put_hdr(root + 8, OP_CALL, 16);
    uint64_t called_handle = (uintptr_t)called;
    memcpy(root + 16, &called_handle, 8);
    put_hdr(root + 24, OP_JUMP, 16);
    uint64_t jumped_handle = (uintptr_t)jumped;
    memcpy(root + 32, &jumped_handle, 8);

    NVNcommandHandle handle = (NVNcommandHandle)root;
    assert(x_owned_can_async(1, &handle) == 0);
    xowned *owned = x_owned_build(1, &handle);
    assert(owned && !owned->async_safe && owned->n == 1);
    memset(root, 0xa5, sizeof root);
    memset(called, 0xa5, sizeof called);
    memset(jumped, 0xa5, sizeof jumped);

    const uint8_t *p = owned->blocks[0];
    op_hdr h;
    memcpy(&h, p, sizeof h);
    assert(h.op == OP_UPDATE_UB && h.size == 32);
    uint64_t got_dst, got_count;
    uint32_t got_value;
    memcpy(&got_dst, p + 8, 8);
    memcpy(&got_count, p + 16, 8);
    memcpy(&got_value, p + 24, 4);
    assert(got_dst == dst && got_count == count && got_value == inline_value);
    p += h.size;
    memcpy(&h, p, sizeof h);
    assert(h.op == OP_CLEAR_COLOR && h.size == 32);
    p_clear_color got_clear;
    memcpy(&got_clear, p + 8, sizeof got_clear);
    assert(!memcmp(&got_clear, &clear, sizeof clear));
    p += h.size;
    memcpy(&h, p, sizeof h);
    assert(h.op == OP_END && h.size == 8);
    x_owned_free(owned);

    uint8_t clear_only[48] = {0};
    put_hdr(clear_only, OP_BEGIN, 8);
    put_hdr(clear_only + 8, OP_CLEAR_COLOR, 32);
    memcpy(clear_only + 16, &clear, sizeof clear);
    put_hdr(clear_only + 40, OP_END, 8);
    handle = (NVNcommandHandle)clear_only;
    assert(x_owned_can_async(1, &handle) == 0);
    owned = x_owned_build(1, &handle);
    assert(owned && !owned->async_safe);
    x_owned_free(owned);

    uint8_t pure[72] = {0};
    p_scissor scissor = {1, 2, 640, 360};
    p_depth_range depth_range = {0.125f, 0.875f};
    uint32_t depth_clamp = 1;
    put_hdr(pure, OP_BEGIN, 8);
    put_hdr(pure + 8, OP_SCISSOR, 24);
    memcpy(pure + 16, &scissor, sizeof scissor);
    put_hdr(pure + 32, OP_DEPTH_RANGE, 16);
    memcpy(pure + 40, &depth_range, sizeof depth_range);
    put_hdr(pure + 48, OP_DEPTH_CLAMP, 16);
    memcpy(pure + 56, &depth_clamp, sizeof depth_clamp);
    put_hdr(pure + 64, OP_END, 8);
    handle = (NVNcommandHandle)pure;
    assert(x_owned_can_async(1, &handle) == 1);
    owned = x_owned_build(1, &handle);
    assert(owned && owned->async_safe);
    memset(pure, 0xa5, sizeof pure);
    p = owned->blocks[0];
    memcpy(&h, p, sizeof h);
    assert(h.op == OP_SCISSOR && h.size == 24);
    p_scissor got_scissor;
    memcpy(&got_scissor, p + 8, sizeof got_scissor);
    assert(!memcmp(&got_scissor, &scissor, sizeof scissor));
    x_owned_free(owned);

    // Simulate mutation between the allocation-free scan and the owned flatten.
    // The second classification must prevent this copy from being enqueued.
    memset(pure, 0, sizeof pure);
    put_hdr(pure, OP_BEGIN, 8);
    put_hdr(pure + 8, OP_SCISSOR, 24);
    memcpy(pure + 16, &scissor, sizeof scissor);
    put_hdr(pure + 32, OP_END, 8);
    handle = (NVNcommandHandle)pure;
    assert(x_owned_can_async(1, &handle) == 1);
    put_hdr(pure + 8, OP_BIND_PROGRAM, 24);
    owned = x_owned_build(1, &handle);
    assert(owned && !owned->async_safe);
    x_owned_free(owned);
}
