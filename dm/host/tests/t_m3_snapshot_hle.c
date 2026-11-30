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

typedef struct {
    NVNmemoryPool command_pool[3];
    uint8_t *command_memory[3];
    uint8_t *control_memory;
    int next_command, command_calls, control_calls;
} command_callback_fixture;

static void command_memory_callback(NVNcommandBuffer *command, NVNcommandBufferMemoryEvent event, size_t need, void *data) {
    command_callback_fixture *fixture = data;
    if (event == NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY) {
        assert(need == 16 && fixture->next_command < 3);
        fixture->command_calls++;
        int index = fixture->next_command++;
        ((pool_t *)&fixture->command_pool[index])->mem = fixture->command_memory[index];
        h_nvnCommandBufferAddCommandMemory(command, &fixture->command_pool[index], 0, 16);
    } else {
        assert(event == NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_CONTROL_MEMORY && need == 16);
        fixture->control_calls++;
        h_nvnCommandBufferAddControlMemory(command, fixture->control_memory, 64);
    }
}

static void command_buffer_memory(NVNcommandBuffer *command, NVNmemoryPool *pool, uint8_t *records, size_t record_bytes,
                                  uint8_t *control, size_t control_bytes) {
    memset(command, 0, sizeof *command);
    memset(pool, 0, sizeof *pool);
    ((pool_t *)pool)->mem = records;
    assert(h_nvnCommandBufferInitialize(command, NULL));
    h_nvnCommandBufferAddCommandMemory(command, pool, 0, record_bytes);
    h_nvnCommandBufferAddControlMemory(command, control, control_bytes);
}

static int command_records(NVNcommandHandle handle, uint32_t *ops, size_t capacity) {
    nvn_cmd_cursor cursor = nvn_cmd_begin((const void *)(uintptr_t)handle);
    const uint8_t *record; op_hdr header; int count = 0, next;
    while ((next = nvn_cmd_next(&cursor, &record, &header)) > 0) {
        if ((size_t)count < capacity) ops[count] = header.op;
        count++;
    }
    assert(next == 0);
    return count;
}

// Public command-memory behavior: exact byte accounting, control links and
// callback switches, copy/call ownership, persistent overflow, and fence scans.
void test_command_memory(void) {
    _Alignas(8) uint8_t records[256], control[128];
    memset(records, 0xa5, sizeof records); memset(control, 0, sizeof control);
    NVNcommandBuffer command; NVNmemoryPool pool;
    command_buffer_memory(&command, &pool, records, sizeof records, control, sizeof control);
    assert(h_nvnCommandBufferGetCommandMemorySize(&command) == sizeof records);
    assert(h_nvnCommandBufferGetCommandMemoryUsed(&command) == 0);
    assert(h_nvnCommandBufferGetCommandMemoryFree(&command) == sizeof records);
    assert(h_nvnCommandBufferGetControlMemorySize(&command) == sizeof control);
    assert(h_nvnCommandBufferGetControlMemoryUsed(&command) == 0);
    h_nvnCommandBufferBeginRecording(&command);
    h_nvnCommandBufferSetScissor(&command, 1, 2, 320, 180);
    h_nvnCommandBufferSetDepthRange(&command, 0.25f, 0.75f);
    NVNcommandHandle adjacent = h_nvnCommandBufferEndRecording(&command);
    assert(h_nvnCommandBufferGetCommandMemoryUsed(&command) == 40);
    assert(h_nvnCommandBufferGetCommandMemoryFree(&command) == sizeof records - 40);
    assert(h_nvnCommandBufferGetControlMemoryUsed(&command) == 8);
    for (size_t i = 40; i < sizeof records; i++) assert(records[i] == 0xa5);
    uint32_t ops[4] = {0};
    assert(command_records(adjacent, ops, 4) == 2 && ops[0] == OP_SCISSOR && ops[1] == OP_DEPTH_RANGE);
    _Alignas(8) uint8_t bad_record[8] = {0};
    _Alignas(8) uint64_t bad_list[1];
    put_hdr(bad_record, OP_RESERVED_0, sizeof bad_record);
    bad_list[0] = ctl_e(CTL_CHUNK, bad_record, sizeof bad_record) | CTL_LAST;
    nvn_cmd_cursor bad_cursor = nvn_cmd_begin(bad_list);
    const uint8_t *bad_pointer; op_hdr bad_header;
    assert(nvn_cmd_next(&bad_cursor, &bad_pointer, &bad_header) == -1);
    _Alignas(8) uint8_t next_grant[64];
    ((pool_t *)&pool)->mem = next_grant;
    h_nvnCommandBufferAddCommandMemory(&command, &pool, 0, sizeof next_grant);
    assert(h_nvnCommandBufferGetCommandMemorySize(&command) == sizeof next_grant);
    assert(h_nvnCommandBufferGetCommandMemoryUsed(&command) == 0);
    assert(h_nvnCommandBufferGetCommandMemoryFree(&command) == sizeof next_grant);

    _Alignas(8) uint8_t first_records[24], more0[16], more1[16], first_control[16], linked_control[64];
    NVNcommandBuffer linked; NVNmemoryPool first_pool;
    memset(first_control, 0, sizeof first_control); memset(linked_control, 0, sizeof linked_control);
    command_buffer_memory(&linked, &first_pool, first_records, sizeof first_records, first_control, sizeof first_control);
    command_callback_fixture callback = {.command_memory = {more0, more1}, .control_memory = linked_control};
    h_nvnCommandBufferSetMemoryCallback(&linked, command_memory_callback);
    h_nvnCommandBufferSetMemoryCallbackData(&linked, &callback);
    h_nvnCommandBufferBeginRecording(&linked);
    h_nvnCommandBufferSetScissor(&linked, 0, 0, 64, 64);
    h_nvnCommandBufferSetDepthRange(&linked, 0, 1);
    h_nvnCommandBufferSetRasterizerDiscard(&linked, 1);
    NVNcommandHandle linked_handle = h_nvnCommandBufferEndRecording(&linked);
    assert(callback.command_calls == 2 && callback.control_calls == 1);
    assert(h_nvnCommandBufferGetControlMemorySize(&linked) == sizeof linked_control);
    assert(h_nvnCommandBufferGetControlMemoryUsed(&linked) == 16);
    assert(h_nvnCommandBufferGetControlMemoryFree(&linked) == sizeof linked_control - 16);
    assert(h_nvnCommandBufferGetCommandMemorySize(&linked) == 16);
    assert(h_nvnCommandBufferGetCommandMemoryUsed(&linked) == 16);
    assert(h_nvnCommandBufferGetCommandMemoryFree(&linked) == 0);
    uint64_t link_entry; memcpy(&link_entry, first_control + 8, 8);
    assert(ctl_kind(link_entry) == CTL_LINK && ctl_addr(link_entry) == linked_control);
    assert(command_records(linked_handle, ops, 4) == 3 &&
           ops[0] == OP_SCISSOR && ops[1] == OP_DEPTH_RANGE && ops[2] == OP_RAST_DISCARD);

    _Alignas(8) uint8_t disabled_records[8], disabled_control[8];
    NVNcommandBuffer disabled; NVNmemoryPool disabled_pool;
    command_buffer_memory(&disabled, &disabled_pool, disabled_records, sizeof disabled_records, disabled_control, sizeof disabled_control);
    command_callback_fixture disabled_callback = {0};
    h_nvnCommandBufferSetMemoryCallback(&disabled, command_memory_callback);
    h_nvnCommandBufferSetMemoryCallbackData(&disabled, &disabled_callback);
    h_nvnCommandBufferSetCommandMemoryCallbackEnabled(&disabled, 0);
    h_nvnCommandBufferSetControlMemoryCallbackEnabled(&disabled, 0);
    h_nvnCommandBufferAddControlMemory(&disabled, NULL, 0);
    h_nvnCommandBufferBeginRecording(&disabled);
    h_nvnCommandBufferSetScissor(&disabled, 0, 0, 1, 1);
    NVNcommandHandle disabled_handle = h_nvnCommandBufferEndRecording(&disabled);
    assert(h_nvnCommandBufferGetCommandMemorySize(&disabled) == sizeof disabled_records);
    assert(h_nvnCommandBufferGetCommandMemoryUsed(&disabled) == 24);
    assert(disabled_callback.command_calls == 0 && disabled_callback.control_calls == 0);
    assert(command_records(disabled_handle, ops, 4) == 1 && ops[0] == OP_SCISSOR);

    _Alignas(8) uint8_t source_records[64], source_control[32], caller_control[32], caller_records[32];
    NVNcommandBuffer source, caller; NVNmemoryPool source_pool, caller_pool;
    command_buffer_memory(&source, &source_pool, source_records, sizeof source_records, source_control, sizeof source_control);
    command_buffer_memory(&caller, &caller_pool, caller_records, sizeof caller_records, caller_control, sizeof caller_control);
    h_nvnCommandBufferBeginRecording(&source);
    h_nvnCommandBufferSetScissor(&source, 3, 4, 5, 6);
    NVNcommandHandle source_handle = h_nvnCommandBufferEndRecording(&source);
    h_nvnCommandBufferBeginRecording(&caller);
    h_nvnCommandBufferCallCommands(&caller, 1, &source_handle);
    h_nvnCommandBufferAddControlMemory(&source, source_control, sizeof source_control);
    h_nvnCommandBufferBeginRecording(&source);
    h_nvnCommandBufferSetDepthRange(&source, 0, 1);
    (void)h_nvnCommandBufferEndRecording(&source);
    NVNcommandHandle called = h_nvnCommandBufferEndRecording(&caller);
    assert(command_records(called, ops, 4) == 1 && ops[0] == OP_SCISSOR);

    _Alignas(8) uint8_t copy_records[64], copy_control[32];
    NVNcommandBuffer copy; NVNmemoryPool copy_pool;
    command_buffer_memory(&copy, &copy_pool, copy_records, sizeof copy_records, copy_control, sizeof copy_control);
    h_nvnCommandBufferAddControlMemory(&source, source_control, sizeof source_control);
    h_nvnCommandBufferAddCommandMemory(&source, &source_pool, 0, sizeof source_records);
    h_nvnCommandBufferBeginRecording(&source);
    h_nvnCommandBufferSetScissor(&source, 7, 8, 9, 10);
    source_handle = h_nvnCommandBufferEndRecording(&source);
    h_nvnCommandBufferBeginRecording(&copy);
    h_nvnCommandBufferCopyCommands(&copy, 1, &source_handle);
    NVNcommandHandle copied = h_nvnCommandBufferEndRecording(&copy);
    h_nvnCommandBufferAddCommandMemory(&source, &source_pool, 0, sizeof source_records);
    h_nvnCommandBufferBeginRecording(&source);
    h_nvnCommandBufferSetDepthRange(&source, 0.1f, 0.9f);
    (void)h_nvnCommandBufferEndRecording(&source);
    assert(command_records(copied, ops, 4) == 1 && ops[0] == OP_SCISSOR);

    _Alignas(8) uint8_t overflow_origin0[8], overflow_origin1[8], overflow_ctl0[32], overflow_ctl1[32];
    NVNcommandBuffer overflow0, overflow1; NVNmemoryPool overflow_pool0, overflow_pool1;
    command_buffer_memory(&overflow0, &overflow_pool0, overflow_origin0, sizeof overflow_origin0, overflow_ctl0, sizeof overflow_ctl0);
    uint64_t saved_frame = g_frame;
    h_nvnCommandBufferBeginRecording(&overflow0);
    h_nvnCommandBufferSetScissor(&overflow0, 11, 12, 13, 14);
    NVNcommandHandle overflow_handle0 = h_nvnCommandBufferEndRecording(&overflow0);
    nvn_cmd_cursor overflow_cursor = nvn_cmd_begin((const void *)(uintptr_t)overflow_handle0);
    const uint8_t *overflow_record0; op_hdr overflow_header;
    assert(nvn_cmd_next(&overflow_cursor, &overflow_record0, &overflow_header) == 1);
    uint8_t saved_record[24]; memcpy(saved_record, overflow_record0, sizeof saved_record);
    g_frame += 9;
    command_buffer_memory(&overflow1, &overflow_pool1, overflow_origin1, sizeof overflow_origin1, overflow_ctl1, sizeof overflow_ctl1);
    h_nvnCommandBufferBeginRecording(&overflow1);
    h_nvnCommandBufferSetScissor(&overflow1, 21, 22, 23, 24);
    (void)h_nvnCommandBufferEndRecording(&overflow1);
    assert(!memcmp(overflow_record0, saved_record, sizeof saved_record));
    int still_busy = 0;
    for (size_t i = 0; i < g_nhostseg; i++)
        if (overflow_record0 >= g_hostseg[i].mem && overflow_record0 < g_hostseg[i].mem + g_hostseg[i].n) still_busy = g_hostseg[i].busy;
    assert(still_busy);
    g_frame = saved_frame;

    _Alignas(8) uint8_t fence_records[64], fence_control[32];
    NVNcommandBuffer fence_command; NVNmemoryPool fence_pool; NVNsync sync = {0};
    command_buffer_memory(&fence_command, &fence_pool, fence_records, sizeof fence_records, fence_control, sizeof fence_control);
    assert(h_nvnSyncInitialize(&sync, NULL));
    h_nvnCommandBufferBeginRecording(&fence_command);
    h_nvnCommandBufferFenceSync(&fence_command, &sync, (NVNsyncCondition)0, 0);
    NVNcommandHandle fence_handle = h_nvnCommandBufferEndRecording(&fence_command);
    bind_command_fences((const void *)(uintptr_t)fence_handle, 77);
    assert(((sync_t *)&sync)->fenced == 1 && ((sync_t *)&sync)->fence == 77);

    _Alignas(8) uint8_t raster_records[32], raster_control[16];
    NVNcommandBuffer raster; NVNmemoryPool raster_pool;
    command_buffer_memory(&raster, &raster_pool, raster_records, sizeof raster_records, raster_control, sizeof raster_control);
    h_nvnCommandBufferBeginRecording(&raster);
    h_nvnCommandBufferSetDepthBounds(&raster, 0, 0, 1);
    h_nvnCommandBufferSetConservativeRasterEnable(&raster, 0);
    h_nvnCommandBufferSetRasterizerDiscard(&raster, 1);
    NVNcommandHandle raster_handle = h_nvnCommandBufferEndRecording(&raster);
    nvn_cmd_cursor raster_cursor = nvn_cmd_begin((const void *)(uintptr_t)raster_handle);
    const uint8_t *raster_record;
    assert(nvn_cmd_next(&raster_cursor, &raster_record, &overflow_header) == 1 &&
           overflow_header.op == OP_RAST_DISCARD && overflow_header.size == 16);
    uint32_t enabled; memcpy(&enabled, raster_record + 8, sizeof enabled);
    assert(enabled == 1 && nvn_cmd_next(&raster_cursor, &raster_record, &overflow_header) == 0);
}

// Deterministic regression for the DM_NVN_ASYNC_SUBMIT ownership seam.
void test_owned_submission(void) {
    static const uint8_t expected_async_safe[OP_COUNT_] = {
        [OP_VIEWPORTS] = 1, [OP_SCISSOR] = 1, [OP_DEPTH_RANGE] = 1,
        [OP_BIND_STATE] = 1, [OP_BIND_VATTR] = 1, [OP_BIND_VSTREAM] = 1,
        [OP_STENCIL] = 1, [OP_POLY_OFFSET] = 1, [OP_COPY_STRIDE] = 1,
        [OP_BLEND_COLOR] = 1, [OP_COPY_IMAGE_STRIDE] = 1, [OP_DEPTH_CLAMP] = 1,
        [OP_RAST_DISCARD] = 1,
    };
    for (uint32_t op = 0; op < OP_COUNT_; op++) assert(x_op_async_safe(op) == expected_async_safe[op]);
    assert(!x_op_async_safe(OP_COUNT_) && !x_op_async_safe(UINT32_MAX));

    _Alignas(8) uint8_t update[32] = {0}, clear_record[32] = {0};
    put_hdr(update, OP_UPDATE_UB, sizeof update);
    uint64_t dst = 0x12340000, count = 4; uint32_t inline_value = 0x11223344;
    memcpy(update + 8, &dst, 8); memcpy(update + 16, &count, 8); memcpy(update + 24, &inline_value, 4);
    p_clear_color clear = {.index = 3, .mask = 15, .rgba = {0.25f, 0.5f, 0.75f, 1.0f}};
    put_hdr(clear_record, OP_CLEAR_COLOR, sizeof clear_record); memcpy(clear_record + 8, &clear, sizeof clear);
    _Alignas(8) uint64_t mixed_list[2] = {
        ctl_e(CTL_CHUNK, update, sizeof update),
        ctl_e(CTL_CHUNK, clear_record, sizeof clear_record) | CTL_LAST,
    };
    NVNcommandHandle handle = (NVNcommandHandle)(uintptr_t)mixed_list;
    assert(x_owned_can_async(1, &handle) == 0);
    xowned *owned = x_owned_build(1, &handle);
    assert(owned && !owned->async_safe && owned->n == 1);
    memset(update, 0xa5, sizeof update); memset(clear_record, 0xa5, sizeof clear_record);
    nvn_cmd_cursor cursor = nvn_cmd_begin((const void *)(uintptr_t)owned->handles[0]);
    const uint8_t *record; op_hdr header;
    assert(nvn_cmd_next(&cursor, &record, &header) == 1 && header.op == OP_UPDATE_UB);
    uint64_t got_dst, got_count; uint32_t got_value;
    memcpy(&got_dst, record + 8, 8); memcpy(&got_count, record + 16, 8); memcpy(&got_value, record + 24, 4);
    assert(got_dst == dst && got_count == count && got_value == inline_value);
    assert(nvn_cmd_next(&cursor, &record, &header) == 1 && header.op == OP_CLEAR_COLOR);
    p_clear_color got_clear; memcpy(&got_clear, record + 8, sizeof got_clear);
    assert(!memcmp(&got_clear, &clear, sizeof clear) && nvn_cmd_next(&cursor, &record, &header) == 0);
    x_owned_free(owned);

    _Alignas(8) uint8_t pure[56] = {0}; _Alignas(8) uint64_t pure_list[1];
    p_scissor scissor = {1, 2, 640, 360}; p_depth_range depth_range = {0.125f, 0.875f}; uint32_t enabled = 1;
    put_hdr(pure, OP_SCISSOR, 24); memcpy(pure + 8, &scissor, sizeof scissor);
    put_hdr(pure + 24, OP_DEPTH_RANGE, 16); memcpy(pure + 32, &depth_range, sizeof depth_range);
    put_hdr(pure + 40, OP_RAST_DISCARD, 16); memcpy(pure + 48, &enabled, sizeof enabled);
    pure_list[0] = ctl_e(CTL_CHUNK, pure, sizeof pure) | CTL_LAST;
    handle = (NVNcommandHandle)(uintptr_t)pure_list;
    assert(x_owned_can_async(1, &handle) == 1);
    owned = x_owned_build(1, &handle);
    assert(owned && owned->async_safe);
    memset(pure, 0xa5, sizeof pure);
    cursor = nvn_cmd_begin((const void *)(uintptr_t)owned->handles[0]);
    assert(nvn_cmd_next(&cursor, &record, &header) == 1 && header.op == OP_SCISSOR);
    p_scissor got_scissor; memcpy(&got_scissor, record + 8, sizeof got_scissor);
    assert(!memcmp(&got_scissor, &scissor, sizeof scissor));
    x_owned_free(owned);

    memset(pure, 0, sizeof pure);
    put_hdr(pure, OP_SCISSOR, 24); memcpy(pure + 8, &scissor, sizeof scissor);
    pure_list[0] = ctl_e(CTL_CHUNK, pure, 24) | CTL_LAST;
    assert(x_owned_can_async(1, &handle) == 1);
    put_hdr(pure, OP_BIND_PROGRAM, 24);
    owned = x_owned_build(1, &handle);
    assert(owned && !owned->async_safe);
    x_owned_free(owned);
}
