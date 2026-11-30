// Exercise Horizon's heap ABI against a real VM mapping and a Metal no-copy buffer.
#include "game_profile.h"
#undef DM_GAME_MEM_RESERVE
#undef DM_GAME_MEM_ALIAS
#undef DM_GAME_MEM_STACK
#undef DM_GAME_APP_POOL
#define DM_GAME_MEM_RESERVE 0x1a000000ull
#define DM_GAME_MEM_ALIAS  0x02000000ull
#define DM_GAME_MEM_STACK  0x02000000ull
#define DM_GAME_APP_POOL   0x06000000ull
#include "../hle_svc.c"
#import <Metal/Metal.h>
#include <assert.h>
#include <mach/mach.h>

module_t g_mod[MAX_MOD];
int g_nmod;
struct dm_flags g_flag;
int svc_thread(int num, uint64_t *regs) { (void)num; (void)regs; return 0; }
void hlecount_svc(int num) { (void)num; }
void dm_backtrace(uint64_t fp) { (void)fp; }
module_t *module_of(const void *p) { (void)p; return NULL; }
uint64_t dm_entropy64(void) { return 1; }
int thr_limit_used(void) { return 0; }
void guest_clock_read_wait(void) {}
uint64_t guest_ns(void) { return 0; }
void dm_ue_memory_report(void) { abort(); }
uint32_t thr_cur_handle(void) { abort(); }
void dm_host_shutdown(const char *why) { fprintf(stderr, "Unexpected shutdown: %s\n", why); abort(); }

static uint64_t info(unsigned id) {
    uint64_t regs[31] = {0}; regs[1] = id;
    svc_dispatch(0x29, regs, 0);
    assert(regs[0] == 0);
    return regs[1];
}

static uint8_t *resize(size_t bytes) {
    uint64_t regs[31] = {0, bytes};
    svc_dispatch(0x01, regs, 0);
    assert(regs[0] == 0);
    return (uint8_t *)(uintptr_t)regs[1];
}

static size_t open_heap_size(uint8_t *heap) {
    uint64_t memory_info[5] = {0};
    uint64_t regs[31] = {(uintptr_t)memory_info, 0, (uintptr_t)heap};
    svc_dispatch(0x06, regs, 0);
    assert(regs[0] == 0 && memory_info[0] == (uintptr_t)heap);
    return (size_t)memory_info[1];
}

static int file_backed(const void *address) {
    vm_address_t a = (vm_address_t)address;
    vm_size_t size = 0;
    natural_t depth = 0;
    for (;;) {
        vm_region_submap_info_data_64_t region;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        assert(vm_region_recurse_64(mach_task_self(), &a, &size, &depth, (vm_region_recurse_info_t)&region, &count) == KERN_SUCCESS);
        assert(a <= (vm_address_t)address && (vm_address_t)address - a < size);
        if (!region.is_submap) return region.external_pager;
        depth++;
    }
}

static uint32_t backing_object(const void *address) {
    vm_address_t a = (vm_address_t)address;
    vm_size_t size = 0;
    natural_t depth = 0;
    for (;;) {
        vm_region_submap_info_data_64_t region;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        assert(vm_region_recurse_64(mach_task_self(), &a, &size, &depth, (vm_region_recurse_info_t)&region, &count) == KERN_SUCCESS);
        assert(a <= (vm_address_t)address && (vm_address_t)address - a < size);
        if (!region.is_submap) return region.object_id;
        depth++;
    }
}
static void test_heap_file_guard(void) {
    assert(heap_file_guard_decide(400, 10, 100, 250, 100, 0, 0) == HEAP_FILE_GUARD_CONTINUE);
    assert(heap_file_guard_decide(300, 10, 100, 201, 100, 0, 0) == HEAP_FILE_GUARD_REFRESH_DIRTY &&
           "one byte beyond the stale exposed-peak boundary must refresh dirty state");
    assert(heap_file_guard_decide(300, 50, 250, 250, 100, 1, 0) == HEAP_FILE_GUARD_CONTINUE);
    assert(heap_file_guard_decide(300, 200, 250, 250, 100, 1, 0) == HEAP_FILE_GUARD_CONTINUE &&
           "exactly preserving the configured margin is safe");
    assert(heap_file_guard_decide(300, 201, 250, 250, 100, 1, 0) == HEAP_FILE_GUARD_STOP_LOW_SPACE);
    assert(heap_file_guard_decide(300, 60, 100, 250, 100, 1, 0) == HEAP_FILE_GUARD_STOP_LOW_SPACE &&
           "new exposure during a scan must be treated as potentially dirty");
    assert(heap_file_guard_decide(50, 0, 0, 0, 100, 1, 0) == HEAP_FILE_GUARD_STOP_LOW_SPACE);
    assert(heap_file_guard_decide(1, UINT64_MAX, 0, SIZE_MAX, 0, 0, 0) == HEAP_FILE_GUARD_CONTINUE &&
           "a zero margin explicitly disables the low-space guard");
    assert(heap_file_guard_decide(UINT64_MAX, 0, 0, 0, 0, 1, 1) == HEAP_FILE_GUARD_STOP_ERROR &&
           "monitoring errors must stop even when the low-space margin is disabled");
}


int main(void) { @autoreleasepool {
    test_heap_file_guard();
    const bool file = getenv("DM_GUEST_FILE") && !strcmp(getenv("DM_GUEST_FILE"), "1");
    const bool low_space = getenv("DM_GUEST_FILE_TEST_LOW_SPACE") != NULL;
    const size_t page = (size_t)getpagesize(), chunk = 64u << 20, opened = chunk + 2 * page;
    if (file) {
        setenv("DM_GUEST_FILE_CHUNK", "64M", 1);
        setenv("DM_GUEST_FILE_MIN_FREE", low_space ? "17592186044415M" : "0", 1);
    }
    const uint64_t pool = info(I_TotalMem);
    uint8_t *heap = resize(low_space ? page : opened);
    dm_guest_file_stats stats;
    memset(&stats, 0xff, sizeof stats);
    int active = svc_guest_file_stats(&stats);
    if (low_space) {
        assert(file && !active && !file_backed(heap));
        assert(!stats.allocated && !stats.dirty && !stats.free_bytes && !stats.read_bytes &&
               !stats.written_bytes && !stats.pageins && !stats.external &&
               "startup low-space fallback must publish anonymous-mode statistics");
        puts("PASS: low startup disk space keeps the guest heap anonymous");
        return 0;
    }
    assert(active == file);
    if (file) assert(stats.free_bytes > 0);
    else assert(!stats.allocated && !stats.dirty && !stats.free_bytes && !stats.read_bytes &&
                !stats.written_bytes && !stats.pageins && !stats.external);
    assert(pool == 0x06000000 && info(I_HeapAddr) == (uintptr_t)heap && info(I_HeapSize) == 0x06000000);
    assert(open_heap_size(heap) == opened);
    assert(file_backed(heap) == file && file_backed(heap + chunk - 1) == file && file_backed(heap + chunk) == file &&
           "every chunk must retain the heap's selected backing mode at the same contiguous address");
    if (file) assert(backing_object(heap + chunk - 1) != backing_object(heap + chunk) &&
                     "the configured boundary must separate sparse backing files");
    assert(!file_backed((void *)(uintptr_t)info(I_StackAddr)) && !file_backed((void *)(uintptr_t)info(I_AliasAddr)));
    assert(heap[0] == 0 && heap[opened - 1] == 0);
    memset(heap, 0x55, page);
    memset(heap + chunk - page, 0x3a, 2 * page);
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLBuffer> direct = [dev newBufferWithBytesNoCopy:heap length:page options:MTLResourceStorageModeShared deallocator:nil];
        id<MTLBuffer> spanning = [dev newBufferWithBytesNoCopy:heap length:opened options:MTLResourceStorageModeShared deallocator:nil];
        id<MTLBuffer> out = [dev newBufferWithLength:3 * page options:MTLResourceStorageModeShared];
        assert(queue && direct.contents == heap && spanning.contents == heap && out);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
        [enc copyFromBuffer:direct sourceOffset:0 toBuffer:out destinationOffset:0 size:page];
        [enc copyFromBuffer:spanning sourceOffset:chunk - page toBuffer:out destinationOffset:page size:2 * page];
        [enc fillBuffer:direct range:NSMakeRange(0, page) value:0x6c];
        [enc fillBuffer:spanning range:NSMakeRange(chunk - page, 2 * page) value:0x7a];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusCompleted);
        const uint8_t *copy = out.contents;
        for (size_t i = 0; i < page; i++) assert(copy[i] == 0x55 && heap[i] == 0x6c);
        for (size_t i = 0; i < 2 * page; i++)
            assert(copy[page + i] == 0x3a && heap[chunk - page + i] == 0x7a &&
                   "one Metal operation must read and write across the backing-file boundary");
    }
    const uint8_t across[] = {0x31, 0x32, 0x33, 0x34};
    memcpy(heap + chunk - 2, across, sizeof across);
    heap[chunk - page - 1] = 0x21;
    heap[opened - 1] = 7;
    assert(!memcmp(heap + chunk - 2, across, sizeof across));
    assert(resize(chunk - page) == heap && open_heap_size(heap) == chunk - page);
    assert(resize(opened) == heap && open_heap_size(heap) == opened);
    assert(heap[0] == 0x6c && heap[chunk - page - 1] == 0x21);
    if (file) {
        for (size_t i = 0; i < sizeof across; i++) assert(heap[chunk - 2 + i] == 0);
        assert(heap[opened - 1] == 0 && "a reopened file-backed range must not expose bytes from either chunk");
    } else {
        assert(!memcmp(heap + chunk - 2, across, sizeof across));
        assert(heap[opened - 1] == 7 && "anonymous shrink/regrow keeps its established backing contract");
    }
    puts(file ? "PASS: chunked file-backed guest heap keeps its ABI and Metal no-copy access" : "PASS: anonymous guest heap keeps its ABI and Metal no-copy access");
} }
