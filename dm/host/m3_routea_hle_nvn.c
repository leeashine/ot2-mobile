// Local classic-Metal snapshot: ot2-ios-route-a host/nvn_hle/nvn/hle_nvn.c
// Commit daff9d0d3be6a8c388c137dbc52a3baf2ce029dd; original d2r-mobile source below.
// Original implementation: Copyright (c) 2026 jhaizhou, MIT.
// Copyright (c) 2026 seedds. SPDX-License-Identifier: MIT; see THIRD-PARTY-NOTICES.md.
// Source: d2r-mobile/dm/gfx/nvn/hle_nvn.c; commit 9393b00ea9aca52d9254214da93738f26582562f; MIT.
// NVN 接口层：接管 main 导入的 nvnBootstrapLoader，sdk 里的 NVN 驱动整块不执行。
// 523 个 NVN 名字一律返回计数跳板（nvn_thunks.S），跳板再转到这里的实现：
//   · 有语义的（设备 / 内存池 / 贴图与采样器 / 队列 / 窗口 / 同步 / 事件 / 命令缓冲内存）按 NVN 语义实现，对象是真的；
//   · 只改 GPU 状态、没有 CPU 可见结果的（状态对象、绑定、绘制、清除…）录成命令，提交时回放；
//   · 其余（main 只加载不调用的 307 个 + 头文件无原型的）接 nvn_unimpl_entry：被调到即报红打印名字。
// GPU 地址 = CPU 地址（内存池用游戏给的真内存，同时建成零拷贝 MTLBuffer）。命令录进游戏给的命令内存，提交时回放成
// Metal 命令缓冲（nvn_mtl.m）：缓冲拷贝 / uniform 更新走 blit（GPU 时序），事件写值 / 计数器在 GPU 完成后写；
// 同步对象 = 提交栅栏值，等待只在 GPU 完成后放行。
// 每个实现都按 nvn_protos.h 的原型做编译期签名检查（NVNboolean 参数按 uint32_t 收、只看低 8 位）。
// 环境开关：DM_NVN_FRAMES=N 前 N 帧逐帧打印调用表（默认 3）；DM_NVN_TSV=路径 每帧调用表与计时写 TSV（DM_NVN_TSV_CALLS=0 只写计时）；DM_SLOWFRAME=1 只把掉帧的逐帧分项写进日志；DM_NVN_LOG=1 记对象创建。
// NVN interface layer: takes over the nvnBootstrapLoader imported by main; the NVN driver in sdk is not executed at all.
// All 523 NVN names return counting thunks (nvn_thunks.S), and the thunks forward to the implementations here:
//   - those with semantics (device / memory pools / textures and samplers / queue / window / sync / events / command buffer memory) are implemented per NVN semantics, and the objects are real;
//   - those that only change GPU state and have no CPU-visible result (state objects, bindings, draws, clears...) are recorded as commands and replayed at submit;
//   - the rest (the 307 that main only loads but never calls + those without a prototype in the header) go to nvn_unimpl_entry: reports a failure and prints the name when called.
// GPU address = CPU address (memory pools use the real memory given by the game, also built as zero-copy MTLBuffer). Commands are recorded into the command memory given by the game and replayed at submit into a
// Metal command buffer (nvn_mtl.m): buffer copies / uniform updates go through blit (GPU ordering), event value writes / counters are written after the GPU completes;
// sync object = submit fence value, and waits are released only after the GPU completes.
// Every implementation gets a compile-time signature check against the prototypes in nvn_protos.h (NVNboolean parameters are received as uint32_t, only the low 8 bits are looked at).
// Environment switches: DM_NVN_FRAMES=N prints the call table per frame for the first N frames (default 3); DM_NVN_TSV=path writes the per-frame call table and timing to a TSV (DM_NVN_TSV_CALLS=0 writes timing only); DM_SLOWFRAME=1 writes only the per-frame breakdown of dropped frames to the log; DM_NVN_LOG=1 logs object creation.
// DM_NVN_ASYNC_SUBMIT=1 asynchronously replays only copied value-only state submissions; DM_NVN_SYNC=1 forces synchronous comparison; DM_FPS_TARGET=30 enables 30-FPS guest acquire pacing (an explicit DM_PRESENT_HZ wins).
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include "gthread.h"
#include "hle.h"

#include "nvn/../dm.h"
#include "nvn_protos.h"
#include "nvn_count.h"
#include "nvn_tex.h"
#include "nvn_mtl.h"
#include "nvn_pace.h"
#include "nvn/../front.h"
#include "nvn_dirty.h"
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <TargetConditionals.h>
#include <unistd.h>
#if TARGET_OS_OSX
#define DM_MEM_CAP_DEFAULT_GB 24
#else
#define DM_MEM_CAP_DEFAULT_GB 0
#endif
#include <pthread/qos.h>
#include <sys/resource.h>
#include <mach/thread_policy.h>
#include <assert.h>
#include <stdatomic.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <sys/stat.h>
#include <mach/mach_vm.h>
#include <CommonCrypto/CommonDigest.h>
int ot2_nvn_hle_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *value = getenv("OT2_NVN_HLE");
        enabled = value && !strcmp(value, "1");
    }
    return enabled;
}

// ---------- 槽表、跳板、未实现桩 ----------
// ---------- Slot table, thunks, unimplemented stubs ----------
typedef struct { _Atomic uint64_t cnt; void *fn; } nvn_slot_t;
nvn_slot_t nvn_slot[NVN_NFUNC];                 // 跳板按 i*16 访问，布局不可改 | The thunk accesses it by i*16; the layout must not change
_Static_assert(sizeof(nvn_slot_t) == 16, "跳板按 16 字节步长寻址");
extern void *nvn_thunk[NVN_NFUNC];
extern const char *nvn_names[NVN_NFUNC];
extern void nvn_unimpl_entry(void);
extern void nvn_prof_entry(void);
extern void nvn_framechk_entry(void);
void *nvn_real[NVN_NFUNC];               // DM_NVN_PROF：计时包装调用的真实现 | DM_NVN_PROF: the real implementation called by the timing wrapper
_Atomic uint64_t nvn_prof_ticks[NVN_NFUNC]; // DM_NVN_PROF：各函数累计耗时（cntvct 计数） | DM_NVN_PROF: cumulative time of each function (cntvct counts)
static uint8_t g_unimpl_seen[NVN_NFUNC];

uint64_t nvn_unimpl_c(nvn_slot_t *slot, uint64_t x0, uint64_t x1, uint64_t x2) {
    unsigned i = (unsigned)(slot - nvn_slot);
    if (!g_unimpl_seen[i]++) LOG("【红】NVN 未实现被调用：%s (x0=%#llx x1=%#llx x2=%#llx)", nvn_names[i], x0, x1, x2);
    return 0;
}

typedef struct { const char *name; void *fn; } nvn_impl;
#define NVN(name, ret, ...)                                                                       \
    static ret h_##name(__VA_ARGS__);                                                             \
    static const NVNT_##name chk_##name __attribute__((unused)) = h_##name;                       \
    __attribute__((used, section("__DATA,swnvn"))) static const nvn_impl e_##name = {#name, (void *)h_##name}; \
    static ret h_##name(__VA_ARGS__)
// 无原型的新版接口：不做签名检查
// Newer interfaces without prototypes: no signature check
#define NVN_NOPROTO(name, ret, ...)                                                               \
    static ret h_##name(__VA_ARGS__);                                                             \
    __attribute__((used, section("__DATA,swnvn"))) static const nvn_impl e_##name = {#name, (void *)h_##name}; \
    static ret h_##name(__VA_ARGS__)

// Newer optional proc lookups absent from this D2R-derived 523-name thunk table.
// The vendored h1k421 nvn.h omits these declarations; these scalar/no-op ABI shapes are inferred.
static void h_nvnDeviceSetAutomaticCheckpointsMask(NVNdevice *, uint32_t);
static int h_nvnProgramGetSubtileSize(const NVNprogram *);
static void h_nvnCommandBufferOverrideSubtileSize(NVNcommandBuffer *, int);
static ptrdiff_t h_nvnTextureBuilderGetViewOffset(const NVNtextureBuilder *, const NVNtextureView *);
static void h_nvnCommandBufferSetControlMemoryCallbackEnabled(NVNcommandBuffer *, uint32_t);
typedef struct { const char *name; void *fn; } nvn_extra_proc;
static const nvn_extra_proc nvn_extra_procs[] = {
    {"nvnDeviceSetAutomaticCheckpointsMask", (void *)h_nvnDeviceSetAutomaticCheckpointsMask},
    {"nvnProgramGetSubtileSize", (void *)h_nvnProgramGetSubtileSize},
    {"nvnCommandBufferOverrideSubtileSize", (void *)h_nvnCommandBufferOverrideSubtileSize},
    {"nvnTextureBuilderGetViewOffset", (void *)h_nvnTextureBuilderGetViewOffset},
    {"nvnCommandBufferSetControlMemoryCallbackEnabled", (void *)h_nvnCommandBufferSetControlMemoryCallbackEnabled},
};
static int g_log;
static int g_bindtrace;
static _Atomic uint64_t g_bindtrace_seq;
uint64_t nvn_new_serial(void) { static _Atomic uint64_t n; return ++n; }
static unsigned g_nsem;                          // 语义实现个数（nvn_init_slots 填） | Number of semantic implementations (filled by nvn_init_slots)
#define OLOG(...) do { if (g_log) LOG("[nvn] " __VA_ARGS__); } while (0)

static void nvn_init_slots(void) {
    static int done; if (done) return; done = 1;
    g_log = getenv("DM_NVN_LOG") != NULL;
    const char *bindtrace = getenv("DM_NVN_BINDTRACE");
    g_bindtrace = bindtrace && atoi(bindtrace) != 0;
    unsigned long sz;
    const nvn_impl *im = (const nvn_impl *)getsectiondata(&_mh_execute_header, "__DATA", "swnvn", &sz);
    unsigned nim = im ? (unsigned)(sz / sizeof *im) : 0, hit = 0;
    for (unsigned i = 0; i < NVN_NFUNC; i++) nvn_slot[i].fn = (void *)nvn_unimpl_entry;
    for (unsigned k = 0; k < nim; k++) {
        unsigned i = 0;
        while (i < NVN_NFUNC && strcmp(nvn_names[i], im[k].name)) i++;
        if (i == NVN_NFUNC) die("NVN 实现 %s 不在 main 的名字表里", im[k].name);
        nvn_slot[i].fn = im[k].fn; hit++;
    }
    g_nsem = hit;
}

static void *nvn_lookup(const char *name) {
    nvn_init_slots();
    for (unsigned i = 0; i < NVN_NFUNC; i++)
        if (!strcmp(nvn_names[i], name)) return nvn_thunk[i];
    for (unsigned i = 0; i < sizeof nvn_extra_procs / sizeof *nvn_extra_procs; i++)
        if (!strcmp(nvn_extra_procs[i].name, name)) {
            LOG("[nvn] optional proc %s uses a local compatibility implementation", name);
            return nvn_extra_procs[i].fn;
        }
    LOG("【红】NVN 取址未知名字：%s", name ? name : "(null)");
    return NULL;
}

// nvnBootstrapLoader 由 main 导入（sdk 定义）；强制接管后 sdk 的 NVN 驱动不再被引用
// nvnBootstrapLoader is imported by main (defined in sdk); after it is forcibly taken over, the NVN driver in sdk is no longer referenced
HLE("nvnBootstrapLoader", void *, h_nvnBootstrapLoader, const char *name) { return nvn_lookup(name); }

// ---------- 布尔参数：Switch 调用方不扩展，只看低 8 位 ----------
// ---------- Boolean parameters: Switch callers do not extend them, only look at the low 8 bits ----------
#define B(x) ((x) & 0xff)

#include "nvn_obj.h"
static void h_nvnDeviceSetAutomaticCheckpointsMask(NVNdevice *device, uint32_t mask) {
    (void)device;
    (void)mask;
}
static int h_nvnProgramGetSubtileSize(const NVNprogram *program) {
    (void)program;
    return 0;
}
static void h_nvnCommandBufferOverrideSubtileSize(NVNcommandBuffer *command_buffer, int size) {
    (void)command_buffer;
    (void)size;
}
static ptrdiff_t h_nvnTextureBuilderGetViewOffset(const NVNtextureBuilder *builder, const NVNtextureView *view) {
    (void)builder;
    (void)view;
    return 0;
}
// Project-original diagnostic instrumentation; not part of the vendored D2R NVN implementation.
typedef struct {
    uint64_t guest_fp, guest_lr;
    uint64_t args[8];
    uint64_t slot, arg_x8, before_valid, before[2], after_fp, after_valid, after[2];
    uint64_t result_x[2], guard;
    uint64_t qargs[8][2], qreturns[4][2];
} nvn_framechk_record;
_Static_assert(offsetof(nvn_framechk_record, args) == 16, "NVN frame-check arg offset");
_Static_assert(offsetof(nvn_framechk_record, before_valid) == 96, "NVN frame-check before-valid offset");
_Static_assert(offsetof(nvn_framechk_record, before) == 104, "NVN frame-check before-pair offset");
_Static_assert(offsetof(nvn_framechk_record, after_fp) == 120, "NVN frame-check after-FP offset");
_Static_assert(offsetof(nvn_framechk_record, after) == 136, "NVN frame-check after-pair offset");
_Static_assert(offsetof(nvn_framechk_record, result_x) == 152, "NVN frame-check result offset");
_Static_assert(offsetof(nvn_framechk_record, qargs) == 176, "NVN frame-check vector-arg offset");
_Static_assert(offsetof(nvn_framechk_record, qreturns) == 304, "NVN frame-check vector-result offset");
_Static_assert(sizeof(nvn_framechk_record) == 368, "NVN frame-check assembly frame size");

static _Atomic int g_framechk_sample_logged;
static void nvn_framechk_log_sample(uint64_t readable) {
    if (!atomic_exchange_explicit(&g_framechk_sample_logged, 1, memory_order_relaxed))
        LOG("[nvn] DM_NVN_FRAMECHK saved-frame reads %s", readable ? "available" : "unavailable");
}
uint64_t nvn_framechk_read_pair(uint64_t fp, uint64_t words[2]) {
    if (!fp || (fp & 7) || fp > UINT64_MAX - 16) {
        nvn_framechk_log_sample(0);
        return 0;
    }
    mach_vm_size_t copied = 0;
    kern_return_t kr = mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)fp, 16,
                                               (mach_vm_address_t)(uintptr_t)words, &copied);
    uint64_t readable = kr == KERN_SUCCESS && copied == 16;
    nvn_framechk_log_sample(readable);
    return readable;
}

typedef struct {
    const char *prefix, *type;
    size_t host_size, reserved_size;
} nvn_framechk_object;
#define NVN_FRAMECHK_OBJECT(prefix_, type_, host_, abi_) \
    { prefix_, type_, sizeof(host_), sizeof(abi_) }
static const nvn_framechk_object nvn_framechk_objects[] = {
    NVN_FRAMECHK_OBJECT("nvnDeviceBuilder", "dev_builder_t", dev_builder_t, NVNdeviceBuilder),
    NVN_FRAMECHK_OBJECT("nvnDevice", "dev_t_", dev_t_, NVNdevice),
    NVN_FRAMECHK_OBJECT("nvnQueueBuilder", "queue_builder_t", queue_builder_t, NVNqueueBuilder),
    NVN_FRAMECHK_OBJECT("nvnQueue", "queue_t", queue_t, NVNqueue),
    NVN_FRAMECHK_OBJECT("nvnMemoryPoolBuilder", "pool_builder_t", pool_builder_t, NVNmemoryPoolBuilder),
    NVN_FRAMECHK_OBJECT("nvnMemoryPool", "pool_t", pool_t, NVNmemoryPool),
    NVN_FRAMECHK_OBJECT("nvnTexturePool", "dpool_t", dpool_t, NVNtexturePool),
    NVN_FRAMECHK_OBJECT("nvnSamplerPool", "dpool_t", dpool_t, NVNsamplerPool),
    NVN_FRAMECHK_OBJECT("nvnTextureBuilder", "tex_builder_t", tex_builder_t, NVNtextureBuilder),
    NVN_FRAMECHK_OBJECT("nvnTextureView", "view_t", view_t, NVNtextureView),
    NVN_FRAMECHK_OBJECT("nvnTexture", "tex_t", tex_t, NVNtexture),
    NVN_FRAMECHK_OBJECT("nvnSamplerBuilder", "samp_builder_t", samp_builder_t, NVNsamplerBuilder),
    NVN_FRAMECHK_OBJECT("nvnSampler", "samp_t", samp_t, NVNsampler),
    NVN_FRAMECHK_OBJECT("nvnProgram", "prog_t", prog_t, NVNprogram),
    NVN_FRAMECHK_OBJECT("nvnSync", "sync_t", sync_t, NVNsync),
    NVN_FRAMECHK_OBJECT("nvnEventBuilder", "ev_builder_t", ev_builder_t, NVNeventBuilder),
    NVN_FRAMECHK_OBJECT("nvnEvent", "ev_t", ev_t, NVNevent),
    NVN_FRAMECHK_OBJECT("nvnWindowBuilder", "win_builder_t", win_builder_t, NVNwindowBuilder),
    NVN_FRAMECHK_OBJECT("nvnWindow", "win_t", win_t, NVNwindow),
    NVN_FRAMECHK_OBJECT("nvnCommandBuffer", "cmd_t", cmd_t, NVNcommandBuffer),
    NVN_FRAMECHK_OBJECT("nvnBlendState", "blend_st", blend_st, NVNblendState),
    NVN_FRAMECHK_OBJECT("nvnColorState", "color_st", color_st, NVNcolorState),
    NVN_FRAMECHK_OBJECT("nvnChannelMaskState", "chmask_st", chmask_st, NVNchannelMaskState),
    NVN_FRAMECHK_OBJECT("nvnMultisampleState", "ms_st", ms_st, NVNmultisampleState),
    NVN_FRAMECHK_OBJECT("nvnPolygonState", "poly_st", poly_st, NVNpolygonState),
    NVN_FRAMECHK_OBJECT("nvnDepthStencilState", "ds_st", ds_st, NVNdepthStencilState),
    NVN_FRAMECHK_OBJECT("nvnVertexAttribState", "va_st", va_st, NVNvertexAttribState),
    NVN_FRAMECHK_OBJECT("nvnVertexStreamState", "vs_st", vs_st, NVNvertexStreamState),
};
#undef NVN_FRAMECHK_OBJECT

static const nvn_framechk_object *nvn_framechk_object_for(const char *name) {
    for (size_t i = 0; i < sizeof nvn_framechk_objects / sizeof *nvn_framechk_objects; i++)
        if (!strncmp(name, nvn_framechk_objects[i].prefix, strlen(nvn_framechk_objects[i].prefix)))
            return &nvn_framechk_objects[i];
    return NULL;
}

void nvn_framechk_verify(const nvn_framechk_record *r) {
    int bad_fp = r->guest_fp != r->after_fp;
    int bad_pair = r->before_valid != r->after_valid ||
                   (r->before_valid && memcmp(r->before, r->after, sizeof r->before));
    int bad_guard = r->guard != UINT64_MAX;
    if (!bad_fp && !bad_pair && !bad_guard) return;
    const char *name = r->slot < NVN_NFUNC ? nvn_names[r->slot] : "<invalid-slot>";
    const nvn_framechk_object *obj = nvn_framechk_object_for(name);
    LOG("【红】DM_NVN_FRAMECHK API=%s args=[%#llx,%#llx,%#llx,%#llx,%#llx,%#llx,%#llx,%#llx] x8=%#llx call-lr=%#llx "
        "fp=%#llx→%#llx saved=[%#llx,%#llx]→[%#llx,%#llx] readable=%llu/%llu guard=%s "
        "object=%s host=%zu reserved=%zu",
        name,
        (unsigned long long)r->args[0], (unsigned long long)r->args[1],
        (unsigned long long)r->args[2], (unsigned long long)r->args[3],
        (unsigned long long)r->args[4], (unsigned long long)r->args[5],
        (unsigned long long)r->args[6], (unsigned long long)r->args[7], (unsigned long long)r->arg_x8,
        (unsigned long long)r->guest_lr,
        (unsigned long long)r->guest_fp, (unsigned long long)r->after_fp,
        (unsigned long long)r->before[0], (unsigned long long)r->before[1],
        (unsigned long long)r->after[0], (unsigned long long)r->after[1],
        (unsigned long long)r->before_valid, (unsigned long long)r->after_valid,
        bad_guard ? "CORRUPTED" : "intact", obj ? obj->type : "unknown",
        obj ? obj->host_size : 0, obj ? obj->reserved_size : 0);
    abort();
}


// ---------- 设备 ----------
// ---------- Device ----------
NVN(nvnDeviceBuilderSetDefaults, void, NVNdeviceBuilder *b) { memset(b, 0, sizeof(dev_builder_t)); }
NVN(nvnDeviceBuilderSetFlags, void, NVNdeviceBuilder *b, int f) { ((dev_builder_t *)b)->flags = f; }
NVN(nvnDeviceInitialize, NVNboolean, NVNdevice *d, const NVNdeviceBuilder *b) {
    dev_t_ *o = (dev_t_ *)d; memset(o, 0, sizeof *o);
    o->magic = MAGIC('D', 'E', 'V', 0); o->flags = ((const dev_builder_t *)b)->flags;
    OLOG("DeviceInitialize %p flags=%#x", (void *)d, o->flags);
    return 1;
}
NVN(nvnDeviceFinalize, void, NVNdevice *d) { ((dev_t_ *)d)->magic = 0; }
NVN(nvnDeviceGetProcAddress, PFNNVNGENERICFUNCPTRPROC, const NVNdevice *d, const char *name) {
    (void)d; return (PFNNVNGENERICFUNCPTRPROC)nvn_lookup(name);
}

// 设备属性：Tegra X1 实测值（nnheaders nvn_DeviceConstantsNX.h，在 SMO 上逐项调 nvnDeviceGetInteger 得到）
// Device properties: values measured on Tegra X1 (nnheaders nvn_DeviceConstantsNX.h, obtained by calling nvnDeviceGetInteger item by item on SMO)
static const int g_devinfo[] = {
    [0x00] = 53, [0x01] = 311,   // API 版本：游戏读了不比较（main 0x173cbd8），此值未核 | API version: the game reads it without comparing (main 0x173cbd8); this value is unverified
    [0x02] = 14, [0x03] = 65536, [0x04] = 256, [0x05] = 8, [0x06] = 16, [0x07] = 4, [0x08] = 16, [0x09] = 32,
    [0x0A] = 16, [0x0B] = 4, [0x0C] = 4, [0x0D] = 4, [0x0E] = 16, [0x0F] = 32, [0x10] = 32, [0x11] = 256, [0x12] = 256,
    [0x13] = 4, [0x14] = 8, [0x15] = 512, [0x16] = 256, [0x17] = 2, [0x18] = 256, [0x19] = 4096, [0x1A] = 131072,
    [0x1B] = 16, [0x1C] = 1536, [0x1D] = 1024, [0x1E] = 64, [0x1F] = 1536, [0x20] = 65535, [0x21] = 65535, [0x22] = 65535,
    [0x23] = 8, [0x24] = 1048576, [0x25] = 4096, [0x26] = 16, [0x27] = 4096, [0x28] = 1, [0x29] = 1, [0x2A] = 1,
    [0x2B] = 262144, [0x2C] = 15, [0x2D] = 2048, [0x2E] = 1, [0x2F] = 1, [0x30] = 14, [0x31] = 5, [0x32] = 1, [0x33] = 8,
    [0x34] = 8, [0x35] = 4, [0x36] = 32, [0x37] = 128, [0x38] = 32, [0x39] = 128, [0x3A] = 65536, [0x3B] = 1, [0x3C] = 4,
    [0x3D] = 16384, [0x3E] = 134217728, [0x3F] = 2048, [0x40] = 16384, [0x41] = 16384, [0x42] = 1, [0x43] = 1, [0x44] = 1,
    [0x45] = 1, [0x46] = 5, [0x47] = 1, [0x48] = 1, [0x49] = 1, [0x4A] = 1, [0x4B] = 1, [0x4C] = 1, [0x4D] = 16,
    [0x4E] = 1024, [0x4F] = 32, [0x50] = 4096, [0x51] = 65536, [0x52] = 65536, [0x53] = 256, [0x54] = 16384,
    [0x55] = 262144, [0x56] = 4096, [0x57] = 1, [0x58] = 4, [0x59] = 2, [0x5A] = 0, [0x5B] = 4096, [0x5C] = 16384,
    [0x5D] = 4096, [0x5E] = 128, [0x5F] = 4096,
};
NVN(nvnDeviceGetInteger, void, const NVNdevice *d, NVNdeviceInfo what, int *out) {
    (void)d;
    unsigned w = (unsigned)what;
    // 0x5F 分离采样器绑定数、0x60/0x61 在 SMO 实测表里没有：0x5F 按采样器池上限给 4096 未核，0x60/0x61 报红给 0
    // 0x5F separate sampler binding count and 0x60/0x61 are not in the table measured on SMO: 0x5F is given 4096 per the sampler pool limit, unverified; 0x60/0x61 report a failure and return 0
    if (w >= sizeof g_devinfo / sizeof *g_devinfo) { LOG("【红】nvnDeviceGetInteger 未知项 %#x，给 0", w); *out = 0; return; }
    *out = g_devinfo[w];
    OLOG("DeviceGetInteger %#x -> %d", w, *out);
}
NVN(nvnDeviceGetImageHandle, NVNimageHandle, const NVNdevice *d, int id) { (void)d; return (NVNimageHandle)id; }
// 分离贴图 / 采样器句柄：值 = 描述符号（采样器号放 20 位以上，与组合句柄的位布局一致）
// Separate texture / sampler handles: value = descriptor index (the sampler index goes in bit 20 and above, consistent with the bit layout of combined handles)
NVN(nvnDeviceGetSeparateTextureHandle, NVNseparateTextureHandle, const NVNdevice *d, int id) { (void)d; return (NVNseparateTextureHandle){(uint64_t)id}; }
NVN(nvnDeviceGetSeparateSamplerHandle, NVNseparateSamplerHandle, const NVNdevice *d, int id) { (void)d; return (NVNseparateSamplerHandle){(uint64_t)id << 20}; }
NVN(nvnDeviceGetTextureHandle, NVNtextureHandle, const NVNdevice *d, int tex, int samp) {
    (void)d; return (NVNtextureHandle)((uint64_t)(uint32_t)tex | (uint64_t)(uint32_t)samp << 20);
}
NVN(nvnDeviceInstallDebugCallback, void, NVNdevice *d, const PFNNVNDEBUGCALLBACKPROC cb, void *data, uint32_t enable) {
    dev_t_ *o = (dev_t_ *)d; o->dbg_cb = B(enable) ? (void *)cb : NULL; o->dbg_data = data;
}
NVN(nvnDeviceSetWindowOriginMode, void, NVNdevice *d, NVNwindowOriginMode m) { ((dev_t_ *)d)->origin = m; LOG("[nvn] 窗口原点 %s", m ? "左上（同 D3D / Metal）" : "左下（GL）"); }
void mtl_set_depth_zero(int on);
NVN(nvnDeviceSetDepthMode, void, NVNdevice *d, NVNdepthMode m) { ((dev_t_ *)d)->depth_mode = m; mtl_set_depth_zero(m != 0); LOG("[nvn] 深度模式 %s", m ? "近=0（同 D3D / Metal）" : "近=-w（GL）"); }
NVN(nvnDeviceRegisterFastClearColor, NVNboolean, NVNdevice *d, const float *rgba, NVNformat f) {
    (void)d; (void)rgba; (void)f; LOG("[nvn] DeviceRegisterFastClearColor 暂不实现"); return 0;
}
NVN(nvnDeviceRegisterFastClearDepth, NVNboolean, NVNdevice *d, float depth) {
    (void)d; (void)depth; LOG("[nvn] DeviceRegisterFastClearDepth 暂不实现"); return 0;
}
NVN(nvnDeviceFinalizeCommandHandle, void, NVNdevice *d, NVNcommandHandle h) { (void)d; (void)h; }

static void x_drain(void);
static void x_drain_for(const char *waiter);

// ---------- 内存池 ----------
// ---------- Memory pools ----------
enum { NVN_SHADER_PREFIX_MAX = 64 * 1024 };
typedef struct nvn_shader_pool_ref {
    const pool_t *pool;
    uintptr_t base;
    uint64_t size;
    struct nvn_shader_pool_ref *next;
} nvn_shader_pool_ref;
static nvn_shader_pool_ref *g_shader_pools;
static pthread_mutex_t g_shader_pool_mu = PTHREAD_MUTEX_INITIALIZER;

static void nvn_shader_pool_register(const pool_t *pool) {
    if (!pool->mem || !pool->size || pool->size > UINTPTR_MAX - (uintptr_t)pool->mem) return;
    pthread_mutex_lock(&g_shader_pool_mu);
    for (nvn_shader_pool_ref *r = g_shader_pools; r; r = r->next) {
        if (r->pool == pool) {
            r->base = (uintptr_t)pool->mem;
            r->size = pool->size;
            pthread_mutex_unlock(&g_shader_pool_mu);
            return;
        }
    }
    nvn_shader_pool_ref *r = malloc(sizeof *r);
    if (r) {
        *r = (nvn_shader_pool_ref){pool, (uintptr_t)pool->mem, pool->size, g_shader_pools};
        g_shader_pools = r;
    }
    pthread_mutex_unlock(&g_shader_pool_mu);
    if (!r) LOG("【红】NVN shader pool registry allocation failed");
}

static void nvn_shader_pool_unregister(const pool_t *pool) {
    pthread_mutex_lock(&g_shader_pool_mu);
    nvn_shader_pool_ref **link = &g_shader_pools;
    while (*link) {
        if ((*link)->pool == pool) {
            nvn_shader_pool_ref *old = *link;
            *link = old->next;
            free(old);
            break;
        }
        link = &(*link)->next;
    }
    pthread_mutex_unlock(&g_shader_pool_mu);
}

static int nvn_shader_pool_remaining(uint64_t address, uintptr_t *base, size_t *remaining) {
    if (!address || address > UINTPTR_MAX) return 0;
    uintptr_t p = (uintptr_t)address;
    uint64_t best = 0;
    uintptr_t best_base = 0;
    pthread_mutex_lock(&g_shader_pool_mu);
    for (nvn_shader_pool_ref *r = g_shader_pools; r; r = r->next) {
        uintptr_t end = r->base + (uintptr_t)r->size;
        if (p < r->base || p >= end) continue;
        uint64_t n = (uint64_t)(end - p);
        if (!best || n < best) { best = n; best_base = r->base; }
    }
    pthread_mutex_unlock(&g_shader_pool_mu);
    if (!best) return 0;
    *base = best_base;
    *remaining = best > SIZE_MAX ? SIZE_MAX : (size_t)best;
    return 1;
}

static size_t nvn_shader_read_prefix(uint64_t address, uint8_t *dst, size_t limit, kern_return_t *result) {
    size_t page = (size_t)getpagesize();
    if (!page) page = 4096;
    size_t copied = 0;
    *result = KERN_SUCCESS;
    while (copied < limit) {
        mach_vm_address_t src = (mach_vm_address_t)(address + copied);
        size_t chunk = page - (size_t)(src % page);
        if (chunk > limit - copied) chunk = limit - copied;
        mach_vm_size_t out = 0;
        kern_return_t kr = mach_vm_read_overwrite(mach_task_self(), src, (mach_vm_size_t)chunk,
            (mach_vm_address_t)(uintptr_t)(dst + copied), &out);
        if (kr != KERN_SUCCESS || out != chunk) {
            *result = kr == KERN_SUCCESS ? KERN_FAILURE : kr;
            break;
        }
        copied += chunk;
    }
    return copied;
}
static void nvn_shader_sha256_hex(const void *bytes, size_t size, char out[CC_SHA256_DIGEST_LENGTH * 2 + 1]) {
    static const char hex[] = "0123456789abcdef";
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes, (CC_LONG)size, digest);
    for (size_t i = 0; i < sizeof digest; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 15];
    }
    out[sizeof digest * 2] = '\0';
}

static int nvn_shader_write_all(int fd, const void *data, size_t size) {
    const uint8_t *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        p += n;
        size -= (size_t)n;
    }
    return 1;
}

static int nvn_shader_ensure_dir(const char *path) {
    if (mkdir(path, 0700) && errno != EEXIST) return 0;
    struct stat st;
    return !stat(path, &st) && S_ISDIR(st.st_mode);
}


static void nvn_shader_capture_prefix(uint64_t address, const void *control, uint64_t serial, int index,
                                      uintptr_t program_address, int program_shader_count) {
    const char *work_root = getenv("OT2_WORK");
    static _Atomic int missing_work_warned;
    if (!work_root || !*work_root) {
        if (!atomic_exchange(&missing_work_warned, 1))
            LOG("【红】OT2_WORK 未设置，跳过 NVN shader pair 捕获");
        return;
    }

    enum { CONTROL_MIN_BYTES = 0x708, CONTROL_CAPTURE_BYTES = 0x880 };
    uintptr_t pool_base;
    size_t pool_remaining;
    if (!nvn_shader_pool_remaining(address, &pool_base, &pool_remaining)) {
        LOG("【红】shader pair 未捕获：data=%#llx 不在已登记的 NVN memory pool 内",
            (unsigned long long)address);
        return;
    }
    if (!control) {
        LOG("【红】shader pair 未捕获：data=%#llx control=null", (unsigned long long)address);
        return;
    }

    uint8_t control_bytes[CONTROL_CAPTURE_BYTES];
    kern_return_t control_result;
    size_t control_captured = nvn_shader_read_prefix((uint64_t)(uintptr_t)control, control_bytes,
        sizeof control_bytes, &control_result);
    if (control_captured < CONTROL_MIN_BYTES) {
        LOG("【红】shader pair 未捕获：control=%p 仅安全读取 %zu/%u 字节，mach read=%d",
            control, control_captured, CONTROL_MIN_BYTES, control_result);
        return;
    }

    uint32_t c1_offset, instruction_bytes, data_magic;
    memcpy(&c1_offset, control_bytes + 0x700, sizeof c1_offset);
    memcpy(&instruction_bytes, control_bytes + 0x704, sizeof instruction_bytes);
    kern_return_t magic_result;
    if (nvn_shader_read_prefix(address, (uint8_t *)&data_magic, sizeof data_magic, &magic_result) != sizeof data_magic) {
        LOG("【红】shader pair 未捕获：无法读取 data 头，mach read=%d", magic_result);
        return;
    }
    size_t data_header_bytes = data_magic == 0x12345678 ? 0x30 : 0;
    if (!instruction_bytes || c1_offset > instruction_bytes ||
        data_header_bytes > pool_remaining || instruction_bytes > pool_remaining - data_header_bytes) {
        LOG("【红】shader pair 未捕获：control 长度字段无效 c1=%u total=%u header=%zu pool_remaining=%zu",
            c1_offset, instruction_bytes, data_header_bytes, pool_remaining);
        return;
    }
    size_t data_limit = (size_t)instruction_bytes + data_header_bytes;
    uint8_t *bytes = malloc(data_limit);
    if (!bytes) {
        LOG("【红】shader pair 未捕获：分配 data=%zu 字节失败", data_limit);
        return;
    }
    kern_return_t data_result;
    size_t captured = nvn_shader_read_prefix(address, bytes, data_limit, &data_result);
    if (captured != data_limit) {
        LOG("【红】shader pair 未捕获：data=%#llx 安全读取 %zu/%zu 字节，mach read=%d",
            (unsigned long long)address, captured, data_limit, data_result);
        free(bytes);
        return;
    }
    char work[PATH_MAX], shaders[PATH_MAX], pending[PATH_MAX], stem[96];
    char bin[PATH_MAX], control_bin[PATH_MAX], meta[PATH_MAX];
    int work_len = snprintf(work, sizeof work, "%s", work_root);
    int shaders_len = snprintf(shaders, sizeof shaders, "%s/shaders", work);
    int pending_len = snprintf(pending, sizeof pending, "%s/pending", shaders);
    int stem_len = snprintf(stem, sizeof stem, "%d-%016llx-%d", getpid(), (unsigned long long)serial, index);
    int bin_len = snprintf(bin, sizeof bin, "%s/%s.prefix.bin", pending, stem);
    int control_len = snprintf(control_bin, sizeof control_bin, "%s/%s.control.bin", pending, stem);
    int meta_len = snprintf(meta, sizeof meta, "%s/%s.meta.json", pending, stem);
    if (work_len < 0 || (size_t)work_len >= sizeof work ||
        shaders_len < 0 || (size_t)shaders_len >= sizeof shaders ||
        pending_len < 0 || (size_t)pending_len >= sizeof pending ||
        stem_len < 0 || (size_t)stem_len >= sizeof stem ||
        bin_len < 0 || (size_t)bin_len >= sizeof bin ||
        control_len < 0 || (size_t)control_len >= sizeof control_bin ||
        meta_len < 0 || (size_t)meta_len >= sizeof meta) {
        LOG("【红】shader pair 未捕获：OT2_WORK 或路径无效");
        free(bytes);
        return;
    }
    if (!nvn_shader_ensure_dir(work) || !nvn_shader_ensure_dir(shaders) || !nvn_shader_ensure_dir(pending)) {
        LOG("【红】shader pair 未捕获：无法建立仓库外输出目录");
        free(bytes);
        return;
    }

    int bfd = open(bin, O_WRONLY | O_CREAT | O_EXCL, 0600);
    int cfd = open(control_bin, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (bfd < 0 || cfd < 0) {
        if (bfd >= 0) close(bfd);
        if (cfd >= 0) close(cfd);
        if (bfd >= 0) unlink(bin);
        if (cfd >= 0) unlink(control_bin);
        LOG("【红】shader pair 未捕获：无法创建仓库外快照文件");
        free(bytes);
        return;
    }
    int bin_ok = nvn_shader_write_all(bfd, bytes, captured) && !fsync(bfd);
    if (close(bfd)) bin_ok = 0;
    int control_ok = nvn_shader_write_all(cfd, control_bytes, control_captured) && !fsync(cfd);
    if (close(cfd)) control_ok = 0;
    if (!bin_ok || !control_ok) {
        unlink(bin);
        unlink(control_bin);
        LOG("【红】shader pair 未捕获：data/control 写入失败");
        free(bytes);
        return;
    }

    char control_sha256[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    nvn_shader_sha256_hex(control_bytes, control_captured, control_sha256);
    char json[1024];
    int json_len = snprintf(json, sizeof json,
        "{\"schemaVersion\":2,\"dataBytes\":%zu,\"dataHeaderBytes\":%zu,"
        "\"instructionAreaBytes\":%u,\"c1Offset\":%u,\"poolBase\":\"0x%llx\","
        "\"poolRemaining\":%zu,\"dataAddress\":\"0x%llx\",\"controlAddress\":\"0x%llx\","
        "\"controlBytes\":%zu,\"controlExpectedBytes\":%u,\"controlSha256\":\"%s\","
        "\"programAddress\":\"0x%llx\",\"programShaderCount\":%d,\"shaderIndex\":%d,"
        "\"dataComplete\":true,\"controlComplete\":%s,\"dataReadResult\":%d,\"controlReadResult\":%d}\n",
        captured, data_header_bytes, instruction_bytes, c1_offset,
        (unsigned long long)pool_base, pool_remaining, (unsigned long long)address,
        (unsigned long long)(uintptr_t)control, control_captured, CONTROL_CAPTURE_BYTES,
        control_sha256, (unsigned long long)program_address, program_shader_count, index,
        control_captured == CONTROL_CAPTURE_BYTES ? "true" : "false",
        data_result, control_result);
    int mfd = json_len > 0 && (size_t)json_len < sizeof json ? open(meta, O_WRONLY | O_CREAT | O_EXCL, 0600) : -1;
    int meta_ok = mfd >= 0;
    if (meta_ok) meta_ok = nvn_shader_write_all(mfd, json, (size_t)json_len) && !fsync(mfd);
    if (mfd >= 0 && close(mfd)) meta_ok = 0;
    if (!meta_ok) {
        if (mfd >= 0) unlink(meta);
        unlink(bin);
        unlink(control_bin);
        LOG("【红】shader pair 未捕获：写入元数据失败");
    } else {
        if (control_captured == CONTROL_CAPTURE_BYTES)
            mtl_prog_record_control(serial, index, control_sha256);
        LOG("[nvn] shader pair captured id=%s data=%zu header=%zu control=%zu control_sha256=%s instruction_bytes=%u c1=%u",
            stem, captured, data_header_bytes, control_captured, control_sha256, instruction_bytes, c1_offset);
    }
    free(bytes);
}

// Diagnostic logical ownership, not extra physical memory: alias-backed pools
// overlap the SVC page ledger. Cumulative fields are sampled, not a global transaction.
enum { POOL_DIAG_ALIAS, POOL_DIAG_OUTSIDE_ALIAS, POOL_DIAG_VIRTUAL, POOL_DIAG_NO_STORAGE, POOL_DIAG_COUNT };
static struct {
    _Atomic uint64_t init_calls, init_bytes, final_calls, final_bytes;
} g_pool_diag[POOL_DIAG_COUNT];
static _Atomic uint64_t g_pool_reinit_calls, g_pool_reinit_bytes, g_pool_invalid_finalize;
static void debug_pool_event(const pool_t *p, int finalizing) {
    if (!g_flag.dbg) return;
    if (finalizing && p->magic != MAGIC('P', 'O', 'O', 'L')) {
        atomic_fetch_add(&g_pool_invalid_finalize, 1);
        return;
    }
    unsigned kind = POOL_DIAG_OUTSIDE_ALIAS;
    if (p->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) kind = POOL_DIAG_VIRTUAL;
    else if (!p->mem) kind = POOL_DIAG_NO_STORAGE;
    else {
        void svc_alias_range(uint8_t **, size_t *);
        uint8_t *base; size_t capacity;
        svc_alias_range(&base, &capacity);
        uintptr_t a = (uintptr_t)p->mem, b = (uintptr_t)base;
        if (base && a >= b && a - b <= capacity && p->size <= capacity - (a - b))
            kind = POOL_DIAG_ALIAS;
    }
    if (finalizing) {
        atomic_fetch_add(&g_pool_diag[kind].final_calls, 1);
        atomic_fetch_add(&g_pool_diag[kind].final_bytes, p->size);
    } else {
        atomic_fetch_add(&g_pool_diag[kind].init_calls, 1);
        atomic_fetch_add(&g_pool_diag[kind].init_bytes, p->size);
    }
}
static void debug_pool_report(void) {
    static const char *const names[] = {"alias", "outside_alias", "virtual", "no_storage"};
    for (unsigned i = 0; i < POOL_DIAG_COUNT; i++) {
        uint64_t initialized = atomic_load(&g_pool_diag[i].init_bytes);
        uint64_t finalized = atomic_load(&g_pool_diag[i].final_bytes);
        LOG("[DEBUG-UE-MEM] pool_kind=%s init_calls=%llu init_bytes=%llu finalize_calls=%llu finalize_bytes=%llu logical_live_bytes=%lld",
            names[i], (unsigned long long)atomic_load(&g_pool_diag[i].init_calls),
            (unsigned long long)initialized,
            (unsigned long long)atomic_load(&g_pool_diag[i].final_calls),
            (unsigned long long)finalized, (long long)((int64_t)initialized - (int64_t)finalized));
    }
    LOG("[DEBUG-UE-MEM] pool_reinit_calls=%llu pool_reinit_bytes=%llu pool_invalid_finalize=%llu",
        (unsigned long long)atomic_load(&g_pool_reinit_calls),
        (unsigned long long)atomic_load(&g_pool_reinit_bytes),
        (unsigned long long)atomic_load(&g_pool_invalid_finalize));
}

NVN(nvnMemoryPoolBuilderSetDefaults, void, NVNmemoryPoolBuilder *b) { memset(b, 0, sizeof(pool_builder_t)); }
NVN(nvnMemoryPoolBuilderSetDevice, void, NVNmemoryPoolBuilder *b, NVNdevice *d) { ((pool_builder_t *)b)->dev = d; }
NVN(nvnMemoryPoolBuilderSetStorage, void, NVNmemoryPoolBuilder *b, void *m, size_t n) { ((pool_builder_t *)b)->mem = m; ((pool_builder_t *)b)->size = n; }
NVN(nvnMemoryPoolBuilderSetFlags, void, NVNmemoryPoolBuilder *b, int f) { ((pool_builder_t *)b)->flags = f; }
NVN(nvnMemoryPoolInitialize, NVNboolean, NVNmemoryPool *p, const NVNmemoryPoolBuilder *b) {
    const pool_builder_t *s = (const pool_builder_t *)b;
    pool_t *o = (pool_t *)p;
    int replacing = o->magic == MAGIC('P', 'O', 'O', 'L');
    if (replacing) {
        x_drain_for("nvnMemoryPoolInitialize");
        if (g_flag.dbg) {
            atomic_fetch_add(&g_pool_reinit_calls, 1);
            atomic_fetch_add(&g_pool_reinit_bytes, o->size);
        }
        if (o->mem) { nvn_dirty_remove_range(o->mem); mtl_pool_del(o->mem); }
    }
    nvn_shader_pool_unregister(o);
    o->magic = MAGIC('P', 'O', 'O', 'L');
    o->flags = s->flags;
    o->mem = s->mem;
    o->size = s->size;
    if (o->mem) { mtl_pool_add(o->mem, o->size); nvn_dirty_add_range(o->mem, o->size); }
    if (!o->mem && !(o->flags & 0x200))
        LOG("【红】MemoryPoolInitialize 非虚拟池没有存储 flags=%#x size=%#llx", o->flags, o->size);
    nvn_shader_pool_register(o);
    debug_pool_event(o, 0);
    OLOG("MemoryPool %p mem=%p size=%#llx flags=%#x", (void *)p, (void *)o->mem, o->size, o->flags);
    return 1;
}
NVN(nvnMemoryPoolFinalize, void, NVNmemoryPool *p) {
    pool_t *o = (pool_t *)p;
    if (o->magic == MAGIC('P', 'O', 'O', 'L')) x_drain_for("nvnMemoryPoolFinalize");
    debug_pool_event(o, 1);
    nvn_shader_pool_unregister(o);
    if (o->mem) { nvn_dirty_remove_range(o->mem); mtl_pool_del(o->mem); }
    o->magic = 0;
}
NVN(nvnMemoryPoolFlushMappedRange, void, const NVNmemoryPool *p, ptrdiff_t off, size_t n) { (void)p; (void)off; (void)n; }
NVN(nvnMemoryPoolGetBufferAddress, NVNbufferAddress, const NVNmemoryPool *p) { return (NVNbufferAddress)((const pool_t *)p)->mem; }
NVN(nvnMemoryPoolMap, void *, const NVNmemoryPool *p) { return ((const pool_t *)p)->mem; }
NVN(nvnMemoryPoolGetSize, size_t, const NVNmemoryPool *p) { return ((const pool_t *)p)->size; }
NVN(nvnMemoryPoolGetFlags, NVNmemoryPoolFlags, const NVNmemoryPool *p) { return (NVNmemoryPoolFlags)((const pool_t *)p)->flags; }

// The builder and initialized object deliberately have different layouts.
// Guest ring allocators patch an initialized NVNbuffer directly at +0x18/+0x20.
typedef struct { NVNdevice *dev; const pool_t *pool; int64_t off; uint64_t size; } buf_builder_t;
typedef struct { uint32_t magic; const pool_t *pool; uint8_t reserved[8]; int64_t off; uint64_t size; } buf_t;
FITS(buf_t, NVNbuffer); FITS(buf_builder_t, NVNbufferBuilder);
_Static_assert(offsetof(buf_t, off) == 0x18, "NVNbuffer guest offset");
_Static_assert(offsetof(buf_t, size) == 0x20, "NVNbuffer guest size");
#define BB(b) ((buf_builder_t *)(b))
#define BF(b) ((const buf_t *)(b))
NVN(nvnBufferBuilderSetDefaults, void, NVNbufferBuilder *b) {
    NVNdevice *dev = BB(b)->dev; memset(b, 0, sizeof(buf_builder_t)); BB(b)->dev = dev;
}
NVN(nvnBufferBuilderSetDevice, void, NVNbufferBuilder *b, NVNdevice *d) { BB(b)->dev = d; }
NVN(nvnBufferBuilderSetStorage, void, NVNbufferBuilder *b, NVNmemoryPool *p, ptrdiff_t off, size_t n) {
    BB(b)->pool = (const pool_t *)p; BB(b)->off = off; BB(b)->size = n;
}
NVN(nvnBufferBuilderGetMemoryOffset, ptrdiff_t, const NVNbufferBuilder *b) { return ((const buf_builder_t *)b)->off; }
NVN(nvnBufferBuilderGetSize, size_t, const NVNbufferBuilder *b) { return (size_t)((const buf_builder_t *)b)->size; }
NVN(nvnBufferInitialize, NVNboolean, NVNbuffer *buf, const NVNbufferBuilder *b) {
    const buf_builder_t *storage = (const buf_builder_t *)b;
    memset(buf, 0, sizeof(buf_t));
    if (!storage->pool || !storage->pool->mem) { LOG("[RED] BufferInitialize: memory pool has no storage"); return 0; }
    *(buf_t *)buf = (buf_t){MAGIC('B', 'U', 'F', 0), storage->pool, {0}, storage->off, storage->size};
    return 1;
}
NVN(nvnBufferFinalize, void, NVNbuffer *buf) { ((buf_t *)buf)->magic = 0; }
NVN(nvnBufferMap, void *, const NVNbuffer *buf) {
    return BF(buf)->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS ? NULL : BF(buf)->pool->mem + BF(buf)->off;
}
NVN(nvnBufferGetAddress, NVNbufferAddress, const NVNbuffer *buf) {
    return (NVNbufferAddress)(BF(buf)->pool->mem + BF(buf)->off);
}
NVN(nvnBufferGetMemoryPool, NVNmemoryPool *, const NVNbuffer *buf) { return (NVNmemoryPool *)BF(buf)->pool; }
NVN(nvnBufferGetMemoryOffset, ptrdiff_t, const NVNbuffer *buf) { return (ptrdiff_t)BF(buf)->off; }
NVN(nvnBufferGetSize, size_t, const NVNbuffer *buf) { return (size_t)BF(buf)->size; }
// Metal uses the guest's shared pool memory; cache maintenance is not needed.
NVN(nvnBufferFlushMappedRange, void, const NVNbuffer *buf, ptrdiff_t off, size_t n) { (void)buf; (void)off; (void)n; }
NVN(nvnBufferInvalidateMappedRange, void, const NVNbuffer *buf, ptrdiff_t off, size_t n) { (void)buf; (void)off; (void)n; }
#undef BF
#undef BB

// ---------- 描述符池 ----------
// ---------- Descriptor pools ----------
NVN(nvnTexturePoolInitialize, NVNboolean, NVNtexturePool *tp, const NVNmemoryPool *p, ptrdiff_t off, int n) {
    x_drain_for("nvnTexturePoolInitialize");
    *(dpool_t *)tp = (dpool_t){(const pool_t *)p, off, n}; OLOG("TexturePool n=%d", n); mtl_set_tex_pool_n(n); return 1;
}
NVN(nvnTexturePoolFinalize, void, NVNtexturePool *tp) { (void)tp; }
NVN(nvnTexturePoolRegisterTexture, void, const NVNtexturePool *tp, int id, const NVNtexture *t, const NVNtextureView *v) {
    (void)tp; x_drain_for("nvnTexturePoolRegisterTexture"); mtl_reg_tex(id, (const tex_t *)t, (const view_t *)v);
}
NVN(nvnTexturePoolRegisterImage, void, const NVNtexturePool *tp, int id, const NVNtexture *t, const NVNtextureView *v) {
    (void)tp; x_drain_for("nvnTexturePoolRegisterImage"); mtl_reg_tex(id, (const tex_t *)t, (const view_t *)v);
}
NVN(nvnSamplerPoolInitialize, NVNboolean, NVNsamplerPool *sp, const NVNmemoryPool *p, ptrdiff_t off, int n) {
    *(dpool_t *)sp = (dpool_t){(const pool_t *)p, off, n}; OLOG("SamplerPool n=%d", n); return 1;
}
NVN(nvnSamplerPoolFinalize, void, NVNsamplerPool *sp) { (void)sp; }
NVN(nvnSamplerPoolRegisterSampler, void, const NVNsamplerPool *sp, int id, const NVNsampler *s) {
    (void)sp; x_drain_for("nvnSamplerPoolRegisterSampler"); mtl_reg_samp(id, &((const samp_t *)s)->p);
}

// ---------- 贴图 ----------
// ---------- Textures ----------
#define TB(b) ((tex_builder_t *)(b))
NVN(nvnTextureBuilderSetDefaults, void, NVNtextureBuilder *b) {
    NVNdevice *dev = TB(b)->dev; memset(b, 0, sizeof(tex_builder_t)); TB(b)->dev = dev;
    TB(b)->d.target = NVN_TEXTURE_TARGET_2D; TB(b)->d.width = TB(b)->d.height = TB(b)->d.depth = TB(b)->d.levels = 1;
    TB(b)->d.swizzle[0] = NVN_TEXTURE_SWIZZLE_R; TB(b)->d.swizzle[1] = NVN_TEXTURE_SWIZZLE_G;
    TB(b)->d.swizzle[2] = NVN_TEXTURE_SWIZZLE_B; TB(b)->d.swizzle[3] = NVN_TEXTURE_SWIZZLE_A;
    TB(b)->d.depth_stencil_mode = NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH;
}
NVN(nvnTextureBuilderSetDevice, void, NVNtextureBuilder *b, NVNdevice *d) { TB(b)->dev = d; }
NVN(nvnTextureBuilderSetFlags, void, NVNtextureBuilder *b, int f) { TB(b)->d.flags = f; }
NVN(nvnTextureBuilderSetTarget, void, NVNtextureBuilder *b, NVNtextureTarget t) { TB(b)->d.target = t; }
NVN(nvnTextureBuilderSetWidth, void, NVNtextureBuilder *b, int v) { TB(b)->d.width = v; }
NVN(nvnTextureBuilderSetHeight, void, NVNtextureBuilder *b, int v) { TB(b)->d.height = v; }
NVN(nvnTextureBuilderSetDepth, void, NVNtextureBuilder *b, int v) { TB(b)->d.depth = v; }
NVN(nvnTextureBuilderSetSize1D, void, NVNtextureBuilder *b, int w) { TB(b)->d.width = w; TB(b)->d.height = TB(b)->d.depth = 1; }
NVN(nvnTextureBuilderSetSize2D, void, NVNtextureBuilder *b, int w, int h) {
    TB(b)->d.width = w; TB(b)->d.height = h; TB(b)->d.depth = 1;
}
NVN(nvnTextureBuilderSetSize3D, void, NVNtextureBuilder *b, int w, int h, int d) {
    TB(b)->d.width = w; TB(b)->d.height = h; TB(b)->d.depth = d;
}
NVN(nvnTextureBuilderSetLevels, void, NVNtextureBuilder *b, int v) { TB(b)->d.levels = v; }
NVN(nvnTextureBuilderSetFormat, void, NVNtextureBuilder *b, NVNformat f) { TB(b)->d.format = f; }
NVN(nvnTextureBuilderSetSamples, void, NVNtextureBuilder *b, int s) { TB(b)->d.samples = s; }
NVN(nvnTextureBuilderSetStride, void, NVNtextureBuilder *b, ptrdiff_t s) { TB(b)->d.stride = (uint32_t)s; }
NVN(nvnTextureBuilderSetStorage, void, NVNtextureBuilder *b, NVNmemoryPool *p, ptrdiff_t off) { TB(b)->pool = (pool_t *)p; TB(b)->off = off; }
NVN(nvnTextureBuilderSetSwizzle, void, NVNtextureBuilder *b, NVNtextureSwizzle r, NVNtextureSwizzle g, NVNtextureSwizzle bl, NVNtextureSwizzle a) {
    TB(b)->d.swizzle[0] = r; TB(b)->d.swizzle[1] = g; TB(b)->d.swizzle[2] = bl; TB(b)->d.swizzle[3] = a;
}
NVN(nvnTextureBuilderSetDepthStencilMode, void, NVNtextureBuilder *b, NVNtextureDepthStencilMode m) { TB(b)->d.depth_stencil_mode = m; }
NVN(nvnTextureBuilderSetPackagedTextureLayout, void, NVNtextureBuilder *b, const NVNpackagedTextureLayout *l) {
    TB(b)->has_layout = l != NULL; if (l) memcpy(TB(b)->layout, l->layout, 8);
    TB(b)->d.pkg_block_h = l ? l->layout[0] + 1 : 0;
}
NVN(nvnTextureBuilderGetFlags, NVNtextureFlags, const NVNtextureBuilder *b) { return (NVNtextureFlags)((const tex_builder_t *)b)->d.flags; }
static uint64_t g_layout_logged;
static void log_layout(const tex_builder_t *b, const nvn_texlayout *L) {
    if (b->has_layout && g_layout_logged++ < 16)
        LOG("[nvn] 预排布贴图 %ux%ux%u 级%u 格式%#x 目标%d 布局字节 %02x%02x%02x%02x%02x%02x%02x%02x → 块高 log2=%u（取布局第 0 字节）尺寸 %#llx",
            b->d.width, b->d.height, b->d.depth, b->d.levels, b->d.format, b->d.target, b->layout[0], b->layout[1], b->layout[2],
            b->layout[3], b->layout[4], b->layout[5], b->layout[6], b->layout[7], L->tileH, L->size);
}
NVN(nvnTextureBuilderGetStorageSize, size_t, const NVNtextureBuilder *b) {
    nvn_texlayout L; nvn_tex_layout(&((const tex_builder_t *)b)->d, &L);
    if (!L.bpb) LOG("【红】TextureBuilderGetStorageSize 未知格式 %#x", ((const tex_builder_t *)b)->d.format);
    log_layout((const tex_builder_t *)b, &L);
    return L.size;
}
NVN(nvnTextureBuilderGetStorageAlignment, size_t, const NVNtextureBuilder *b) {
    nvn_texlayout L; nvn_tex_layout(&((const tex_builder_t *)b)->d, &L); return L.align;
}
#define TX(t) ((tex_t *)(t))
#define CTX(t) ((const tex_t *)(t))
// ---------- 对象副本：录制时按序号留一份贴图 / 程序对象，命令载荷存副本地址 ----------
// 同一序号的对象内容不变（Initialize / SetShaders 才换序号），游戏提交后可以改写或重建自己的对象（真机上 GPU 只看录进命令内存的值），
// 回放层读副本就不受影响。游戏对象里记着副本地址，按值拷来的对象序号相同、直接共用。副本在对象 Finalize / 换序号后再过 SNAP_KEEP 次提交才回收；
// 槽位内存只增不还给系统，回收时清零（序号 0 不与任何有效序号相等），过期的副本地址只会读到不相等的序号、重新取副本。
// ---------- Object snapshots: when recording, keep one copy of each texture / program object per serial; command payloads store the snapshot address ----------
// An object with the same serial has the same content (only Initialize / SetShaders change the serial); after submitting, the game may rewrite or rebuild its own objects (on the real device the GPU only sees the values recorded into command memory),
// and the replay layer reading snapshots is unaffected. The game object records the snapshot address, and objects copied by value have the same serial and share it directly. A snapshot is reclaimed only SNAP_KEEP submits after the object is Finalized / changes serial;
// slot memory only grows and is never returned to the system; reclaimed slots are zeroed (serial 0 never equals a valid serial), so a stale snapshot address only reads a non-matching serial and takes a new snapshot.
typedef union snap_slot { tex_t t; prog_t p; union snap_slot *next; } snap_slot;
#define SNAP_KEEP 8
static pthread_mutex_t g_snap_mu = PTHREAD_MUTEX_INITIALIZER;
static snap_slot *g_snap_free;
static struct { snap_slot *s; uint64_t at; } *g_snap_ret; static size_t g_snap_nret, g_snap_capret, g_snap_live, g_snap_slots;
static uint64_t g_snap_sub;   // 已执行（翻译完）的提交数：回收时刻 | Number of submits executed (translated): the reclaim clock
static _Atomic uint64_t g_x_subs;   // 已入队的提交数（翻译队列，见 nvnQueueSubmitCommands 前）：退役盖戳用它，回收按已执行数，翻译线程落后时副本不会提前回收 | Number of submits enqueued (translation queue, see before nvnQueueSubmitCommands): used for the retire stamp, while reclaim goes by the number executed, so snapshots are not reclaimed early when the translation thread falls behind
static snap_slot *snap_alloc(void) {   // 持 g_snap_mu | Holds g_snap_mu
    if (!g_snap_free) {
        snap_slot *c = calloc(256, sizeof *c); if (!c) { LOG("【红】对象副本分配失败"); abort(); }
        for (int i = 255; i >= 0; i--) { c[i].next = g_snap_free; g_snap_free = &c[i]; }
        g_snap_slots += 256;   // 读数：槽位只在在用 + 待回收占满时才扩，扩槽停住即有上界 | Reading: slots grow only when in-use + pending-reclaim fill them all; slot growth stops, so there is an upper bound
        LOG("[nvn] 对象副本槽位扩到 %zu 个（%zu KB）：在用 %zu，其中待回收 %zu，第 %llu 次提交", g_snap_slots, g_snap_slots * sizeof *c >> 10, g_snap_live, g_snap_nret, (unsigned long long)g_snap_sub);
    }
    snap_slot *n = g_snap_free; g_snap_free = n->next; memset(n, 0, sizeof *n); g_snap_live++;
    return n;
}
static void snap_retire(const void *s) {   // 持 g_snap_mu | Holds g_snap_mu
    if (g_snap_nret == g_snap_capret) { g_snap_capret = g_snap_capret ? g_snap_capret * 2 : 256; g_snap_ret = realloc(g_snap_ret, g_snap_capret * sizeof *g_snap_ret); }
    g_snap_ret[g_snap_nret].s = (snap_slot *)s; g_snap_ret[g_snap_nret++].at = atomic_load(&g_x_subs);
}
void mtl_tex_snapshot_done(const tex_t *);
static void snap_tick(uint64_t done) {   // 翻译线程每执行完一次提交：回收退役时已入队的提交都执行完、且又过了 SNAP_KEEP 次提交的副本 | Each time the translation thread finishes a submit: reclaim snapshots whose submits enqueued at retirement have all executed and that have passed SNAP_KEEP more submits
    pthread_mutex_lock(&g_snap_mu);
    g_snap_sub = done; size_t k = 0;
    for (size_t i = 0; i < g_snap_nret; i++) {
        if (g_snap_ret[i].at + SNAP_KEEP <= g_snap_sub) {
            snap_slot *n = g_snap_ret[i].s;
            if (n->t.magic == MAGIC('T', 'E', 'X', 0)) mtl_tex_snapshot_done(&n->t);
            memset(n, 0, sizeof *n); n->next = g_snap_free; g_snap_free = n; g_snap_live--;
        }
        else g_snap_ret[k++] = g_snap_ret[i];
    }
    g_snap_nret = k;
    pthread_mutex_unlock(&g_snap_mu);
}
static const tex_t *snap_tex(const NVNtexture *t) {
    tex_t *o = TX(t); if (!o || !o->serial) return o;   // 没初始化过的对象没有可留的内容，照旧存原址 | An object that was never initialized has no content to keep; store the original address as before
    const tex_t *s = __atomic_load_n((const tex_t **)&o->snap, __ATOMIC_ACQUIRE);
    if (s && s->serial == o->serial) return s;
    pthread_mutex_lock(&g_snap_mu);
    s = o->snap;
    if (!s || s->serial != o->serial) { snap_slot *n = snap_alloc(); n->t = *o; n->t.snap = NULL; s = &n->t; __atomic_store_n((const tex_t **)&o->snap, s, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&g_snap_mu);
    return s;
}
static const prog_t *snap_prog(const NVNprogram *p) {
    prog_t *o = (prog_t *)p; if (!o || !o->serial) return o;
    const prog_t *s = __atomic_load_n((const prog_t **)&o->snap, __ATOMIC_ACQUIRE);
    if (s && s->serial == o->serial) return s;
    pthread_mutex_lock(&g_snap_mu);
    s = o->snap;
    if (!s || s->serial != o->serial) { snap_slot *n = snap_alloc(); n->p = *o; n->p.snap = NULL; s = &n->p; __atomic_store_n((const prog_t **)&o->snap, s, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&g_snap_mu);
    return s;
}
static uint64_t x_fence(void);
// 对象 Finalize / 换序号前调：本序号的副本退役（按值拷来的同序号对象之后再录会重新取副本）
// Called before an object is Finalized / changes serial: retire this serial's snapshot (an object with the same serial copied by value takes a new snapshot when recorded later)
static void snap_drop(const void **pp, uint64_t ser, uint64_t snap_ser_off) {
    pthread_mutex_lock(&g_snap_mu);
    const uint8_t *s = *pp; uint64_t ss; if (s) memcpy(&ss, s + snap_ser_off, 8);
    if (s && ser && ss == ser) snap_retire(s);
    *pp = NULL;
    pthread_mutex_unlock(&g_snap_mu);
}
typedef struct nvn_storage_desc_allocation {
    struct nvn_storage_desc_allocation *next;
    uint64_t serial;
    nvn_texture_storage_desc desc;
} nvn_storage_desc_allocation;
static pthread_mutex_t g_storage_desc_mu = PTHREAD_MUTEX_INITIALIZER;
static nvn_storage_desc_allocation *g_storage_descs;
static nvn_texture_storage_desc *nvn_storage_desc_create(uint64_t serial, uint64_t address) {
    nvn_storage_desc_allocation *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->serial = serial; a->desc.buffer_address = address;
    pthread_mutex_lock(&g_storage_desc_mu); a->next = g_storage_descs; g_storage_descs = a; pthread_mutex_unlock(&g_storage_desc_mu);
    return &a->desc;
}
static void nvn_storage_desc_destroy(nvn_texture_storage_desc *desc, uint64_t serial) {
    if (!desc) return;
    pthread_mutex_lock(&g_storage_desc_mu);
    nvn_storage_desc_allocation **p = &g_storage_descs;
    while (*p && (&(*p)->desc != desc || (*p)->serial != serial)) p = &(*p)->next;
    nvn_storage_desc_allocation *dead = *p;
    if (dead) *p = dead->next;
    pthread_mutex_unlock(&g_storage_desc_mu);
    free(dead);
}
NVN(nvnTextureInitialize, NVNboolean, NVNtexture *t, const NVNtextureBuilder *b) {
    const tex_builder_t *s = (const tex_builder_t *)b; tex_t *o = TX(t);
    tex_t fresh = {0};
    fresh.magic = MAGIC('T', 'E', 'X', 0); fresh.d = s->d; fresh.pool = s->pool; fresh.off = s->off;
    nvn_tex_layout(&fresh.d, &fresh.L);
    fresh.serial = nvn_new_serial();
    nvn_texture_storage_desc *desc = nvn_storage_desc_create(fresh.serial, (uint64_t)(uintptr_t)tex_storage(&fresh));
    if (!desc) { LOG("【红】TextureInitialize 私有描述符分配失败"); return 0; }
    if (o->magic == MAGIC('T', 'E', 'X', 0)) nvn_storage_desc_destroy(tex_private_storage(t), o->serial);
    *o = fresh;
    tex_private_storage_set(t, desc);
    OLOG("Texture %p storage-desc=%p buffer-address=%#llx %ux%ux%u lv%u fmt=%#x tgt=%d flags=%#x size=%#llx",
         (void *)t, (void *)desc, (unsigned long long)desc->buffer_address, o->d.width, o->d.height, o->d.depth,
         o->d.levels, o->d.format, o->d.target, o->d.flags, (unsigned long long)o->L.size);
    return 1;
}
NVN(nvnTextureFinalize, void, NVNtexture *t) {
    tex_t *o = TX(t);
    nvn_storage_desc_destroy(tex_private_storage(t), o->serial);
    tex_private_storage_set(t, NULL);
    mtl_tex_release(o);
    snap_drop(&o->snap, o->serial, offsetof(tex_t, serial));
    o->magic = 0;
}
NVN(nvnTextureGetFlags, NVNtextureFlags, const NVNtexture *t) { return (NVNtextureFlags)CTX(t)->d.flags; }
NVN(nvnTextureGetWidth, int, const NVNtexture *t) { return (int)CTX(t)->d.width; }
NVN(nvnTextureGetHeight, int, const NVNtexture *t) { return (int)CTX(t)->d.height; }
NVN(nvnTextureGetDepth, int, const NVNtexture *t) { return (int)CTX(t)->d.depth; }
NVN(nvnTextureGetStorageSize, int, const NVNtexture *t) { return (int)CTX(t)->L.size; }
NVN(nvnTextureGetTarget, NVNtextureTarget, const NVNtexture *t) { return (NVNtextureTarget)CTX(t)->d.target; }
NVN(nvnTextureGetLevels, int, const NVNtexture *t) { return (int)CTX(t)->d.levels; }
NVN(nvnTextureGetSamples, int, const NVNtexture *t) { return CTX(t)->d.samples; }
NVN(nvnTextureGetStride, ptrdiff_t, const NVNtexture *t) { return (ptrdiff_t)CTX(t)->d.stride; }
NVN(nvnTextureGetTextureAddress, NVNtextureAddress, const NVNtexture *t) { return (NVNtextureAddress)(uintptr_t)tex_storage(CTX(t)); }
NVN(nvnTextureGetZCullStorageSize, size_t, const NVNtexture *t) {
    (void)t; LOG("[nvn] TextureGetZCullStorageSize 暂不实现"); return 0;
}
NVN(nvnTextureCompare, NVNboolean, const NVNtexture *a, const NVNtexture *b) {
    const tex_t *x = CTX(a), *y = CTX(b);
    return !memcmp(&x->d, &y->d, sizeof x->d) && tex_storage(x) == tex_storage(y);
}
// 头文件无原型；main 0x174899c 一类调用点把返回值与 1 比，不等则置某状态位 0x100。含义未核，先给 1
// No prototype in the header; call sites such as main 0x174899c compare the return value with 1 and set some status bit 0x100 if not equal. Meaning unverified; return 1 for now
NVN_NOPROTO(nvnTextureGetRawStorageClass, int, const NVNtexture *t) { (void)t; return 1; }
#define VW(v) ((view_t *)(v))
NVN(nvnTextureViewSetDefaults, void, NVNtextureView *v) { memset(v, 0, sizeof(view_t)); }
NVN(nvnTextureViewSetLevels, void, NVNtextureView *v, int base, int n) { VW(v)->set_levels = 1; VW(v)->base_level = base; VW(v)->nlevels = n; }
NVN(nvnTextureViewSetLayers, void, NVNtextureView *v, int min, int n) { VW(v)->set_layers = 1; VW(v)->min_layer = min; VW(v)->nlayers = n; }
NVN(nvnTextureViewSetFormat, void, NVNtextureView *v, NVNformat f) { VW(v)->set_format = 1; VW(v)->format = f; }
NVN(nvnTextureViewSetTarget, void, NVNtextureView *v, NVNtextureTarget t) { VW(v)->set_target = 1; VW(v)->target = t; }
NVN(nvnTextureViewSetSwizzle, void, NVNtextureView *v, NVNtextureSwizzle r, NVNtextureSwizzle g, NVNtextureSwizzle b, NVNtextureSwizzle a) {
    VW(v)->set_swizzle = 1;
    VW(v)->swizzle = ((uint32_t)r & 7) | ((uint32_t)g & 7) << 3 | ((uint32_t)b & 7) << 6 | ((uint32_t)a & 7) << 9;
}
NVN(nvnTextureViewSetDepthStencilMode, void, NVNtextureView *v, NVNtextureDepthStencilMode mode) {
    VW(v)->set_dsmode = 1;
    VW(v)->dsmode = mode == NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL;
}
NVN(nvnTextureViewGetLayers, NVNboolean, const NVNtextureView *v, int *min, int *n) {
    const view_t *o = (const view_t *)v; *min = o->min_layer; *n = o->nlayers; return o->set_layers;
}
NVN(nvnTextureViewGetLevels, NVNboolean, const NVNtextureView *v, int *base, int *n) {
    const view_t *o = (const view_t *)v; *base = o->base_level; *n = o->nlevels; return o->set_levels;
}
NVN(nvnTextureViewGetTarget, NVNboolean, const NVNtextureView *v, NVNtextureTarget *target) {
    const view_t *o = (const view_t *)v; *target = (NVNtextureTarget)o->target; return o->set_target;
}
NVN(nvnTextureGetViewOffset, ptrdiff_t, const NVNtexture *t, const NVNtextureView *v) {
    const tex_t *o = CTX(t); const view_t *w = (const view_t *)v;
    if (!w) return 0;
    uint64_t off = w->set_levels ? nvn_tex_level_offset(&o->d, (unsigned)w->base_level) : 0;
    if (w->set_layers) off += (uint64_t)w->min_layer * o->L.layer_size;
    return (ptrdiff_t)off;
}
// CPU 读贴图（NVN ReadTexels）：预排布贴图以池内存为真值（解排布直读），GPU 写出的贴图从 MTLTexture 读回（nvn_mtl.m）
// CPU texture read (NVN ReadTexels): for packaged textures the pool memory is the ground truth (de-layout and read directly); GPU-written textures are read back from the MTLTexture (nvn_mtl.m)
static void read_texels(const tex_t *o, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, ptrdiff_t row, ptrdiff_t img) {
    int bw, bh, bpb = nvn_fmt_bpb(o->d.format, &bw, &bh);
    uint32_t wb = (uint32_t)((r->width + bw - 1) / bw) * bpb, hb = (uint32_t)(r->height + bh - 1) / bh;
    if (!row) row = wb;
    if (!img) img = row * hb;
    unsigned level = v && v->set_levels ? (unsigned)v->base_level : 0, layer0 = v && v->set_layers ? (unsigned)v->min_layer : 0;
    x_drain();   // CPU 读贴图：已入队的提交先翻译完 | CPU texture read: submits already enqueued are translated first
    mtl_read_texels(o, level, layer0, r, dst, (size_t)row, (size_t)img);
}
NVN(nvnTextureReadTexels, void, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, void *dst) {
    read_texels(CTX(t), (const view_t *)v, r, dst, 0, 0);
}
NVN(nvnTextureReadTexelsStrided, void, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, void *dst, ptrdiff_t row, ptrdiff_t img) {
    read_texels(CTX(t), (const view_t *)v, r, dst, row, img);
}
NVN(nvnTextureInvalidateTexels, void, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r) { (void)t; (void)v; (void)r; }

// ---------- 采样器 ----------
// ---------- Samplers ----------
#define SB(b) (&((samp_builder_t *)(b))->p)
NVN(nvnSamplerBuilderSetDefaults, void, NVNsamplerBuilder *b) {
    NVNdevice *dev = ((samp_builder_t *)b)->dev; memset(b, 0, sizeof(samp_builder_t)); ((samp_builder_t *)b)->dev = dev;
    samp_par *o = SB(b);
    o->minf = NVN_MIN_FILTER_NEAREST_MIPMAP_LINEAR; o->magf = NVN_MAG_FILTER_LINEAR;   // GL 默认 | GL defaults
    o->ws = o->wt = o->wr = NVN_WRAP_MODE_REPEAT; o->cmp_func = NVN_COMPARE_FUNC_LESS;
    o->lod_min = -1000.f; o->lod_max = 1000.f; o->aniso = 1.f;
}
NVN(nvnSamplerBuilderSetDevice, void, NVNsamplerBuilder *b, NVNdevice *d) { ((samp_builder_t *)b)->dev = d; }
NVN(nvnSamplerBuilderSetMinMagFilter, void, NVNsamplerBuilder *b, NVNminFilter mi, NVNmagFilter ma) { SB(b)->minf = mi; SB(b)->magf = ma; }
NVN(nvnSamplerBuilderSetWrapMode, void, NVNsamplerBuilder *b, NVNwrapMode s, NVNwrapMode t, NVNwrapMode r) { SB(b)->ws = s; SB(b)->wt = t; SB(b)->wr = r; }
NVN(nvnSamplerBuilderSetLodClamp, void, NVNsamplerBuilder *b, float lo, float hi) { SB(b)->lod_min = lo; SB(b)->lod_max = hi; }
NVN(nvnSamplerBuilderSetLodBias, void, NVNsamplerBuilder *b, float v) { SB(b)->lod_bias = v; }
NVN(nvnSamplerBuilderSetCompare, void, NVNsamplerBuilder *b, NVNcompareMode m, NVNcompareFunc f) { SB(b)->cmp_mode = m; SB(b)->cmp_func = f; }
NVN(nvnSamplerBuilderSetBorderColor, void, NVNsamplerBuilder *b, const float *c) { memcpy(SB(b)->border, c, 16); }
NVN(nvnSamplerBuilderSetMaxAnisotropy, void, NVNsamplerBuilder *b, float v) { SB(b)->aniso = v; }
NVN(nvnSamplerBuilderSetReductionFilter, void, NVNsamplerBuilder *b, NVNsamplerReduction r) { SB(b)->reduction = (uint8_t)r; }
NVN(nvnSamplerBuilderGetReductionFilter, NVNsamplerReduction, const NVNsamplerBuilder *b) { return ((const samp_builder_t *)b)->p.reduction; }
NVN(nvnSamplerBuilderSetLodSnap, void, NVNsamplerBuilder *b, float v) { (void)b; (void)v; }   // Metal 无对应，忽略 | No Metal equivalent, ignored
NVN(nvnSamplerBuilderGetMinMagFilter, void, const NVNsamplerBuilder *b, NVNminFilter *mi, NVNmagFilter *ma) {
    const samp_par *o = &((const samp_builder_t *)b)->p; *mi = (NVNminFilter)o->minf; *ma = (NVNmagFilter)o->magf;
}
NVN(nvnSamplerBuilderGetWrapMode, void, const NVNsamplerBuilder *b, NVNwrapMode *s, NVNwrapMode *t, NVNwrapMode *r) {
    const samp_par *o = &((const samp_builder_t *)b)->p; *s = (NVNwrapMode)o->ws; *t = (NVNwrapMode)o->wt; *r = (NVNwrapMode)o->wr;
}
NVN(nvnSamplerInitialize, NVNboolean, NVNsampler *s, const NVNsamplerBuilder *b) {
    samp_t *o = (samp_t *)s; o->magic = MAGIC('S', 'M', 'P', 0); o->p = ((const samp_builder_t *)b)->p; return 1;
}
NVN(nvnSamplerFinalize, void, NVNsampler *s) { ((samp_t *)s)->magic = 0; }
NVN(nvnSamplerGetReductionFilter, NVNsamplerReduction, const NVNsampler *s) { return ((const samp_t *)s)->p.reduction; }

// ---------- 程序 ----------
// ---------- Programs ----------
NVN(nvnProgramInitialize, NVNboolean, NVNprogram *p, NVNdevice *d) {
    (void)d; memset(p, 0, sizeof(prog_t)); ((prog_t *)p)->magic = MAGIC('P', 'R', 'O', 'G'); return 1;
}
NVN(nvnProgramFinalize, void, NVNprogram *p) { prog_t *o = (prog_t *)p; snap_drop(&o->snap, o->serial, offsetof(prog_t, serial)); mtl_prog_release(o); o->magic = 0; }
static NVNboolean program_set_shaders(NVNprogram *p, int n, const void *stages, size_t stride) {
    prog_t *o = (prog_t *)p;
    if (n < 0 || n > 6) { LOG("[RED] ProgramSetShaders stage count %d", n); return 0; }
    snap_drop(&o->snap, o->serial, offsetof(prog_t, serial));
    mtl_prog_release(o);
    o->nstage = n;
    if (n && stride == sizeof(NVNshaderData)) memcpy(o->sd, stages, n * stride);
    else for (int i = 0; i < n; i++)
        o->sd[i] = *(const NVNshaderData *)((const uint8_t *)stages + i * stride);
    o->serial = nvn_new_serial();
    if (ot2_nvn_hle_enabled())
        for (int i = 0; i < n; i++)
            nvn_shader_capture_prefix(o->sd[i].data, o->sd[i].control, o->serial, i,
                                      (uintptr_t)p, n);
    OLOG("ProgramSetShaders %p n=%d data0=%#llx", (void *)p, n, n ? (unsigned long long)o->sd[0].data : 0ull);
    return 1;
}
NVN(nvnProgramSetShaders, NVNboolean, NVNprogram *p, int n, const NVNshaderData *sd) {
    return program_set_shaders(p, n, sd, sizeof *sd);
}
// NVN 55 adds an 8-byte extension to each stage. Replay identifies the shader
// from the ordinary data and control sections, as the current NVN backend does.
typedef struct { NVNshaderData stage; uint64_t extra; } shader_data_ext;
_Static_assert(sizeof(shader_data_ext) == 0x18, "NVN extended shader stage size");
NVN_NOPROTO(nvnProgramSetShadersExt, NVNboolean, NVNprogram *p, int n, const shader_data_ext *sd) {
    return program_set_shaders(p, n, sd, sizeof *sd);
}

// ---------- 同步 / 事件 ----------
// ---------- Sync / events ----------
static pthread_once_t g_nvn_sync_trace_once = PTHREAD_ONCE_INIT;
static int g_nvn_sync_trace;
static void nvn_sync_trace_init(void) {
    const char *e = getenv("DM_NVN_SYNC_TRACE");
    g_nvn_sync_trace = e && atoi(e) != 0;
}
static int nvn_sync_trace_on(void) {
    pthread_once(&g_nvn_sync_trace_once, nvn_sync_trace_init);
    return g_nvn_sync_trace;
}
static uint64_t nvn_sync_trace_begin(const char *api, const void *obj, uint64_t target, uint64_t timeout) {
    if (!nvn_sync_trace_on()) return 0;
    uint64_t tid = 0, t = now_ns(); pthread_threadid_np(NULL, &tid);
    LOG("[DEBUG-RA-SYNC] event=enter api=%s guest=%#x host=%llu t=%llu obj=%p target=%llu timeout=%llu",
        api, ot2_gthread_current_handle(), (unsigned long long)tid, (unsigned long long)t, obj,
        (unsigned long long)target, (unsigned long long)timeout);
    return t;
}
static void nvn_sync_trace_mark(const char *api, const char *phase, uint64_t a, uint64_t b) {
    if (!nvn_sync_trace_on()) return;
    uint64_t tid = 0; pthread_threadid_np(NULL, &tid);
    LOG("[DEBUG-RA-SYNC] event=phase api=%s phase=%s guest=%#x host=%llu a=%llu b=%llu",
        api, phase, ot2_gthread_current_handle(), (unsigned long long)tid,
        (unsigned long long)a, (unsigned long long)b);
}
static void nvn_sync_trace_end(const char *api, uint64_t start, const char *result, uint64_t value) {
    if (!start) return;
    uint64_t tid = 0, now = now_ns(); pthread_threadid_np(NULL, &tid);
    LOG("[DEBUG-RA-SYNC] event=exit api=%s guest=%#x host=%llu dt_ns=%llu result=%s value=%llu",
        api, ot2_gthread_current_handle(), (unsigned long long)tid,
        (unsigned long long)(now - start), result, (unsigned long long)value);
}
typedef struct {
    const void *object;
    uint64_t initialized, finalized;
    unsigned has_init, has_finalize;
} sync_history;
static sync_history g_sync_history[4096];
static pthread_mutex_t g_sync_history_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_sync_history_evictions;
static _Atomic uint64_t g_command_fence_records, g_command_fence_scans, g_command_fence_failures;
static sync_history *sync_history_slot(const void *object) {
    uintptr_t key = (uintptr_t)object;
    return &g_sync_history[((key >> 5) ^ (key >> 17)) & 4095];
}
static void sync_history_record(const void *object, int initialized) {
    if (!nvn_sync_trace_on()) return;
    uint64_t frame = dm_guest_frame();
    pthread_mutex_lock(&g_sync_history_mu);
    sync_history *h = sync_history_slot(object);
    if (h->object != object) {
        if (h->object) g_sync_history_evictions++;
        *h = (sync_history){.object = object};
    }
    if (initialized) { h->initialized = frame; h->has_init = 1; }
    else { h->finalized = frame; h->has_finalize = 1; }
    pthread_mutex_unlock(&g_sync_history_mu);
}
static void command_fence_observe(const sync_t *s, int valid) {
    if (!nvn_sync_trace_on()) return;
    uint64_t scans = atomic_fetch_add(&g_command_fence_scans, 1) + 1;
    uint64_t failed = atomic_load(&g_command_fence_failures);
    if (!valid) failed = atomic_fetch_add(&g_command_fence_failures, 1) + 1;
    if (scans > 12 && scans % 300 && (valid || (failed > 12 && failed % 300))) return;
    sync_t fields = {0}; vm_size_t got = 0;
    int readable = s && !vm_read_overwrite(mach_task_self(), (vm_address_t)s, sizeof fields, (vm_address_t)&fields, &got) && got == sizeof fields;
    pthread_mutex_lock(&g_sync_history_mu);
    sync_history *entry = sync_history_slot(s), h = {0};
    if (entry->object == s) h = *entry;
    uint64_t evictions = g_sync_history_evictions;
    pthread_mutex_unlock(&g_sync_history_mu);
    LOG("[DEBUG-RA-FENCE] ptr=%p readable=%d magic=%#x fenced=%u fence=%llu seen_init=%u init_frame=%llu seen_finalize=%u finalize_frame=%llu history_evictions=%llu records=%llu scans=%llu rejected=%llu",
        (const void *)s, readable, fields.magic, fields.fenced, (unsigned long long)fields.fence,
        h.has_init, (unsigned long long)h.initialized, h.has_finalize, (unsigned long long)h.finalized,
        (unsigned long long)evictions, (unsigned long long)atomic_load(&g_command_fence_records),
        (unsigned long long)scans, (unsigned long long)failed);
}

NVN(nvnSyncInitialize, NVNboolean, NVNsync *s, NVNdevice *d) {
    (void)d; *(sync_t *)s = (sync_t){MAGIC('S', 'Y', 'N', 'C'), 0, 0};
    sync_history_record(s, 1); return 1;
}
NVN(nvnSyncFinalize, void, NVNsync *s) {
    sync_history_record(s, 0); ((sync_t *)s)->magic = 0;
}
// 围栏 = 「此前提交到队列的命令全部完成」：记下最近一次提交的栅栏值
// Fence = "all commands previously submitted to the queue have completed": record the fence value of the most recent submit
static void sync_set(sync_t *s, uint64_t fence) {
    __atomic_store_n(&s->fence, fence, __ATOMIC_RELAXED);
    __atomic_store_n(&s->fenced, 1, __ATOMIC_RELEASE);
}
NVN(nvnQueueFenceSync, void, NVNqueue *q, NVNsync *s, NVNsyncCondition c, int f) {
    (void)q; (void)c; (void)f;
    uint64_t t = nvn_sync_trace_begin("nvnQueueFenceSync", s, 0, 0), fence = x_fence();
    sync_set((sync_t *)s, fence);
    nvn_sync_trace_end("nvnQueueFenceSync", t, "fenced", fence);
}
// 没围栏过的同步对象按真机行为等到超时；已围栏的只在 GPU 真正完成到该栅栏值后放行
// A sync object that was never fenced waits until timeout, as on a real device; a fenced one is released only after the GPU has actually completed up to that fence value
NVN(nvnSyncWait, NVNsyncWaitResult, const NVNsync *s, uint64_t timeout) {
    const sync_t *o = (const sync_t *)s;
    uint64_t t = nvn_sync_trace_begin("nvnSyncWait", s, 0, timeout);
    if (!__atomic_load_n(&o->fenced, __ATOMIC_ACQUIRE)) {
        nvn_sync_trace_end("nvnSyncWait", t, "unfenced-timeout", 0);
        return NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED;
    }
    uint64_t fence = __atomic_load_n(&o->fence, __ATOMIC_RELAXED);
    nvn_sync_trace_mark("nvnSyncWait", "target", fence, timeout);
    if (mtl_wait(fence, 0)) {
        nvn_sync_trace_end("nvnSyncWait", t, "already-signaled", fence);
        return NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED;
    }
    int signaled = mtl_wait(fence, timeout);
    nvn_sync_trace_end("nvnSyncWait", t, signaled ? "condition-satisfied" : "timeout", fence);
    return signaled ? NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED : NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED;
}
NVN(nvnEventBuilderSetDefaults, void, NVNeventBuilder *b) { memset(b, 0, sizeof(ev_builder_t)); }
NVN(nvnEventBuilderSetStorage, void, NVNeventBuilder *b, const NVNmemoryPool *p, int64_t off) { *(ev_builder_t *)b = (ev_builder_t){(const pool_t *)p, off}; }
NVN(nvnEventInitialize, NVNboolean, NVNevent *e, const NVNeventBuilder *b) {
    const ev_builder_t *s = (const ev_builder_t *)b;
    if (!s->pool || !s->pool->mem) { LOG("【红】EventInitialize 没有存储"); return 0; }
    *(ev_t *)e = (ev_t){MAGIC('E', 'V', 'N', 'T'), (volatile uint32_t *)(s->pool->mem + s->off)}; return 1;
}
NVN(nvnEventFinalize, void, NVNevent *e) { ((ev_t *)e)->magic = 0; }
NVN(nvnEventGetValue, uint32_t, const NVNevent *e) { return *((const ev_t *)e)->val; }
static void ev_signal(const ev_t *e, int mode, uint32_t v) { if (mode == NVN_EVENT_SIGNAL_MODE_ADD) *e->val += v; else *e->val = v; }
NVN(nvnEventSignal, void, NVNevent *e, NVNeventSignalMode m, uint32_t v) { ev_signal((const ev_t *)e, m, v); }

// ---------- 队列 ----------
// ---------- Queue ----------
#define QB(b) ((queue_builder_t *)(b))
NVN(nvnQueueBuilderSetDefaults, void, NVNqueueBuilder *b) {
    NVNdevice *dev = QB(b)->dev; memset(b, 0, sizeof(queue_builder_t)); QB(b)->dev = dev;
    QB(b)->cmd_sz = 65536; QB(b)->comp_sz = 262144; QB(b)->ctl_sz = 16384; QB(b)->flush = 4096;   // 设备默认值 | Device defaults
}
NVN(nvnQueueBuilderSetDevice, void, NVNqueueBuilder *b, NVNdevice *d) { QB(b)->dev = d; }
NVN(nvnQueueBuilderSetFlags, void, NVNqueueBuilder *b, int f) { QB(b)->flags = f; }
NVN(nvnQueueBuilderSetCommandMemorySize, void, NVNqueueBuilder *b, size_t n) { QB(b)->cmd_sz = n; }
NVN(nvnQueueBuilderSetComputeMemorySize, void, NVNqueueBuilder *b, size_t n) { QB(b)->comp_sz = n; }
NVN(nvnQueueBuilderSetControlMemorySize, void, NVNqueueBuilder *b, size_t n) { QB(b)->ctl_sz = n; }
NVN(nvnQueueBuilderSetCommandFlushThreshold, void, NVNqueueBuilder *b, size_t n) { QB(b)->flush = n; }
// 队列内存：命令 + 计算 + 控制三块之和按 4 KiB 取整（宿主不使用，只需游戏按此大小分配）
// Queue memory: the sum of the command + compute + control blocks rounded to 4 KiB (the host does not use it; the game only needs to allocate this size)
NVN(nvnQueueBuilderGetQueueMemorySize, size_t, const NVNqueueBuilder *b) {
    const queue_builder_t *o = (const queue_builder_t *)b;
    return (o->cmd_sz + o->comp_sz + o->ctl_sz + 4095) & ~(size_t)4095;
}
NVN(nvnQueueBuilderSetQueueMemory, void, NVNqueueBuilder *b, void *m, size_t n) { QB(b)->mem = m; QB(b)->mem_sz = n; }
NVN(nvnQueueInitialize, NVNboolean, NVNqueue *q, const NVNqueueBuilder *b) {
    *(queue_t *)q = (queue_t){MAGIC('Q', 'U', 'E', 'U'), ((const queue_builder_t *)b)->dev, 0};
    OLOG("QueueInitialize %p", (void *)q); return 1;
}
NVN(nvnQueueFinalize, void, NVNqueue *q) { x_drain_for("nvnQueueFinalize"); mtl_finish(); ((queue_t *)q)->magic = 0; }
NVN(nvnQueueGetError, NVNqueueGetErrorResult, NVNqueue *q, NVNqueueErrorInfo *info) {
    (void)q; if (info) memset(info, 0, sizeof *info); return NVN_QUEUE_GET_ERROR_RESULT_GPU_NO_ERROR;
}
NVN(nvnQueueFlush, void, NVNqueue *q) { (void)q; }
NVN(nvnQueueFinish, void, NVNqueue *q) {
    (void)q; uint64_t t = nvn_sync_trace_begin("nvnQueueFinish", q, 0, 0);
    nvn_sync_trace_mark("nvnQueueFinish", "x-drain-enter", 0, 0);
    x_drain_for("nvnQueueFinish");
    nvn_sync_trace_mark("nvnQueueFinish", "x-drain-exit", 0, 0);
    nvn_sync_trace_mark("nvnQueueFinish", "metal-finish-enter", 0, 0);
    mtl_finish();
    nvn_sync_trace_mark("nvnQueueFinish", "metal-finish-exit", 0, 0);
    nvn_sync_trace_end("nvnQueueFinish", t, "complete", 0);
}

// ---------- Command buffer: records in command memory, piece lists in control memory ----------
#define CB(c) ((cmd_t *)(c))

NVN(nvnCommandBufferInitialize, NVNboolean, NVNcommandBuffer *c, NVNdevice *d) {
    memset(c, 0, sizeof(cmd_t));
    CB(c)->magic = MAGIC('C', 'M', 'D', 'B');
    CB(c)->dev = d;
    CB(c)->cmd_cb_enabled = CB(c)->ctl_cb_enabled = 1;
    return 1;
}
NVN(nvnCommandBufferFinalize, void, NVNcommandBuffer *c) { CB(c)->magic = 0; }
NVN(nvnCommandBufferSetMemoryCallback, void, NVNcommandBuffer *c, PFNNVNCOMMANDBUFFERMEMORYCALLBACKPROC cb) { CB(c)->cb = cb; }
NVN(nvnCommandBufferSetMemoryCallbackData, void, NVNcommandBuffer *c, void *d) { CB(c)->cb_data = d; }
static uint8_t *align8(uint8_t *p) { return (uint8_t *)(((uintptr_t)p + 7) & ~(uintptr_t)7); }

static struct { int on; uint64_t bytes, recs, grants, grant_bytes, grant_min, grant_max, cbs, hostseg, op_n[64], op_b[64], frame0, waste; } g_cs = { .on = -1 };
static pthread_mutex_t g_cs_mu = PTHREAD_MUTEX_INITIALIZER;
uint64_t dm_nvn_frame_count(void);
static int cs_on(void) { if (g_cs.on < 0) g_cs.on = getenv("DM_NVN_CMDSTAT") != NULL; return g_cs.on; }
static void cs_op(uint32_t op, uint32_t size) { if (!cs_on() || op >= 64) return; pthread_mutex_lock(&g_cs_mu); g_cs.op_n[op]++; g_cs.op_b[op] += size; pthread_mutex_unlock(&g_cs_mu); }
static void cs_dump(void) {
    if (!cs_on()) return; uint64_t f = dm_nvn_frame_count(); if (f - g_cs.frame0 < 300) return;
    pthread_mutex_lock(&g_cs_mu); double n = (double)(f - g_cs.frame0); char top[700]; int k = 0; uint8_t used[64] = {0};
    for (int r = 0; r < 8; r++) { int bi = -1; for (int i = 0; i < 64; i++) if (!used[i] && g_cs.op_b[i] && (bi < 0 || g_cs.op_b[i] > g_cs.op_b[bi])) bi = i; if (bi < 0) break; used[bi] = 1;
        k += snprintf(top + k, sizeof top - k, " op %d: %.0f x %.0f bytes = %.1f KB;", bi, g_cs.op_n[bi] / n, (double)g_cs.op_b[bi] / (double)g_cs.op_n[bi], g_cs.op_b[bi] / n / 1024.0); }
    LOG("[nvn] command memory through frame %llu: %.1f KB / %.0f records per frame; %.2f game segments per frame, mean %.1f KB (min %.1f / max %.1f); %.2f callbacks; %.3f host segments; %.1f KB discarded tails |%s",
        (unsigned long long)f, g_cs.bytes / n / 1024.0, g_cs.recs / n, g_cs.grants / n, g_cs.grants ? g_cs.grant_bytes / (double)g_cs.grants / 1024.0 : 0, g_cs.grant_min / 1024.0, g_cs.grant_max / 1024.0, g_cs.cbs / n, g_cs.hostseg / n, g_cs.waste / n / 1024.0, top);
    int on = g_cs.on; memset(&g_cs, 0, sizeof g_cs); g_cs.on = on; g_cs.frame0 = f; pthread_mutex_unlock(&g_cs_mu);
}
static void put_hdr(uint8_t *p, uint32_t op, uint32_t size) { op_hdr h = {op, size}; memcpy(p, &h, sizeof h); if (op) cs_op(op, size); }
static void ctl_chunk_close(cmd_t *o);
static uint8_t *cmd_own(const cmd_t *o) { return o->own_back ? o->end - o->own_back : NULL; }
static void cmd_own_at(cmd_t *o, uint8_t *p) {
    if (!o->own_back && p < o->end && (uint64_t)(o->end - p) <= UINT32_MAX) o->own_back = (uint32_t)(o->end - p);
}
static void cmd_new_segment(cmd_t *o, uint8_t *mem, size_t n) {
    uint8_t *start = align8(mem), *end = mem + n;
    if (o->recording == 1 && o->cur && cs_on() && o->end > o->cur) { pthread_mutex_lock(&g_cs_mu); g_cs.waste += (uint64_t)(o->end - o->cur); pthread_mutex_unlock(&g_cs_mu); }
    if (o->recording) ctl_chunk_close(o);
    o->cur = start <= end ? start : end; o->end = end; o->own_back = 0;
}

#define HOSTSEG_SZ (256u << 10)
#define HOSTSEG_SMALL (4u << 10)
#define HOSTSEG_CAP (1u << 30)
typedef struct { uint8_t *mem; size_t n; int busy; uintptr_t org_lo, org_hi; uint32_t rec_id; } hostseg_t;
static hostseg_t *g_hostseg; static size_t g_nhostseg, g_caphostseg; static uint64_t g_hostseg_bytes;
static _Atomic int g_hostseg_held;
static _Atomic uint32_t g_rec_serial;
static pthread_mutex_t g_hostseg_mu = PTHREAD_MUTEX_INITIALIZER;
static size_t hostseg_size(const cmd_t *o, int empty_pool, size_t want) {
    if (empty_pool) return want && want <= HOSTSEG_SMALL && !o->recording ? HOSTSEG_SMALL : HOSTSEG_SZ;
    return want > HOSTSEG_SZ ? (want + 0xfff) & ~(size_t)0xfff : HOSTSEG_SZ;
}
static uint8_t *hostseg_take(cmd_t *o, size_t n) {
    static unsigned total; uint8_t *m = NULL; uintptr_t lo = 0, hi = 0, cur = o ? (uintptr_t)o->cur : 0;
    if (o && o->recording) ctl_chunk_close(o);
    pthread_mutex_lock(&g_hostseg_mu);
    int in_seg = 0;
    for (size_t i = 0; i < g_nhostseg && cur; i++) if (cur >= (uintptr_t)g_hostseg[i].mem && o->end == g_hostseg[i].mem + g_hostseg[i].n) {
        lo = g_hostseg[i].org_lo; hi = g_hostseg[i].org_hi; in_seg = 1; break;
    }
    if (!in_seg && o && o->recording && cur) {
        uintptr_t own = cmd_own(o) && (uintptr_t)cmd_own(o) <= cur ? (uintptr_t)cmd_own(o) : cur < (uintptr_t)o->end ? cur : 0;
        if (own) { lo = own; hi = cur > lo ? cur : lo + 1; }
    }
    for (size_t i = 0; i < g_nhostseg && !m; i++) if (!g_hostseg[i].busy && g_hostseg[i].n == n) {
        g_hostseg[i] = (hostseg_t){g_hostseg[i].mem, n, 1, lo, hi, o ? o->rec_id : 0}; m = g_hostseg[i].mem;
    }
    if (!m && g_hostseg_bytes + n <= HOSTSEG_CAP && (m = malloc(n))) {
        if (g_nhostseg == g_caphostseg) {
            size_t cap = g_caphostseg ? g_caphostseg * 2 : 64;
            hostseg_t *grown = realloc(g_hostseg, cap * sizeof *grown);
            if (!grown) { free(m); m = NULL; }
            else { g_hostseg = grown; g_caphostseg = cap; }
        }
        if (m) { g_hostseg[g_nhostseg++] = (hostseg_t){m, n, 1, lo, hi, o ? o->rec_id : 0}; g_hostseg_bytes += n; }
    }
    if (m && hi > lo) atomic_fetch_add_explicit(&g_hostseg_held, 1, memory_order_relaxed);
    unsigned t = m ? ++total : total; size_t ns = g_nhostseg; uint64_t bytes = g_hostseg_bytes;
    pthread_mutex_unlock(&g_hostseg_mu);
    if (!m) die("NVN command memory: host-lent segments reached %u MB", HOSTSEG_CAP >> 20);
    if (t == 1 || t % 1024 == 0) LOG("[nvn] command memory ran short; lent %zu KB (%u times, pool %zu segments / %llu KB)", n >> 10, t, ns, (unsigned long long)(bytes >> 10));
    return m;
}
static void hostseg_written(const cmd_t *o, const uint8_t *p, uint64_t n) {
    if (!n || !atomic_load_explicit(&g_hostseg_held, memory_order_relaxed)) return;
    uintptr_t lo = (uintptr_t)p, hi = n > UINTPTR_MAX - lo ? UINTPTR_MAX : lo + (uintptr_t)n;
    pthread_mutex_lock(&g_hostseg_mu);
    for (size_t i = 0; i < g_nhostseg; i++) {
        hostseg_t *s = &g_hostseg[i];
        if (s->busy && s->org_hi > s->org_lo && s->rec_id != o->rec_id && s->org_hi > lo && s->org_lo < hi) {
            s->busy = 0; atomic_fetch_sub_explicit(&g_hostseg_held, 1, memory_order_relaxed);
        }
    }
    pthread_mutex_unlock(&g_hostseg_mu);
}

static void ctl_set(cmd_t *o, uint8_t *m, size_t n) {
    uint8_t *a = m ? align8(m) : NULL;
    size_t pad = m ? (size_t)(a - m) : 0;
    n = a && n > pad ? (n - pad) & ~(size_t)7 : 0;
    if (n > 0xfffffff8u) n = 0xfffffff8u;
    if (o->ctl_list && o->ctl_mem) {
        if (n < 8) return;
        uint64_t e = ctl_e(CTL_LINK, a, 0); memcpy(o->ctl_mem + o->ctl_used, &e, 8);
    }
    o->ctl_mem = a; o->ctl_size = (uint32_t)n; o->ctl_used = 0;
}
#define CTLSEG_SZ (64u << 10)
static uint8_t *ctlseg_take(void) {
    static uint64_t bytes; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu); uint64_t b = bytes += CTLSEG_SZ; pthread_mutex_unlock(&mu);
    if (b > (256u << 20)) die("NVN control memory: host-lent control memory reached 256 MB");
    uint8_t *m = malloc(CTLSEG_SZ); if (!m) die("NVN control memory: allocation failed");
    return m;
}
static void ctl_put(cmd_t *o, uint64_t e) {
    uint32_t need = e & CTL_LAST ? 8 : 16;
    for (int tries = 0; !o->ctl_mem || o->ctl_size - o->ctl_used < need; tries++) {
        if (!o->cb || !o->ctl_cb_enabled || tries == 2) { ctl_set(o, ctlseg_take(), CTLSEG_SZ); break; }
        o->cb((NVNcommandBuffer *)o, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_CONTROL_MEMORY, need, o->cb_data);
    }
    uint8_t *p = o->ctl_mem + o->ctl_used; memcpy(p, &e, 8); o->ctl_used += 8;
    if (!o->ctl_list) o->ctl_list = p;
}
static void ctl_push(cmd_t *o, uint64_t e) {
    if (o->ctl_q[1]) { ctl_put(o, o->ctl_q[0]); o->ctl_q[0] = o->ctl_q[1]; o->ctl_q[1] = 0; }
    o->ctl_q[o->ctl_q[0] ? 1 : 0] = e;
}
static void ctl_flush(cmd_t *o) {
    if (o->ctl_q[1]) { ctl_put(o, o->ctl_q[0]); o->ctl_q[0] = o->ctl_q[1]; o->ctl_q[1] = 0; }
}
static void ctl_chunk_close(cmd_t *o) {
    if (o->chunk && o->cur > o->chunk) {
        hostseg_written(o, o->chunk, (uint64_t)(o->cur - o->chunk));
        ctl_push(o, ctl_e(CTL_CHUNK, o->chunk, (uint64_t)(o->cur - o->chunk)));
    }
    o->chunk = NULL;
}
NVN(nvnCommandBufferAddControlMemory, void, NVNcommandBuffer *c, void *m, size_t n) { ctl_set(CB(c), m, n); }
NVN(nvnCommandBufferAddCommandMemory, void, NVNcommandBuffer *c, const NVNmemoryPool *p, ptrdiff_t off, size_t n) {
    cmd_t *o = CB(c); const pool_t *pl = (const pool_t *)p;
    if (pl) { __atomic_store_n(&o->cmd_size, n, __ATOMIC_RELAXED); o->used = 0; }
    if (!pl || n < sizeof(op_hdr)) {
        if (cs_on()) { pthread_mutex_lock(&g_cs_mu); g_cs.hostseg++; pthread_mutex_unlock(&g_cs_mu); }
        size_t sz = hostseg_size(o, !pl, n); cmd_new_segment(o, hostseg_take(o, sz), sz); return;
    }
    if (!pl->mem) { LOG("[RED] AddCommandMemory: pool has no CPU storage"); return; }
    if (cs_on()) { pthread_mutex_lock(&g_cs_mu); g_cs.grants++; g_cs.grant_bytes += n; if (!g_cs.grant_min || n < g_cs.grant_min) g_cs.grant_min = n; if (n > g_cs.grant_max) g_cs.grant_max = n; pthread_mutex_unlock(&g_cs_mu); }
    cmd_new_segment(o, pl->mem + off, n);
}
static __attribute__((noinline)) uint8_t *cmd_alloc_slow(cmd_t *o, uint32_t size) {
    for (int tries = 0; !o->cur || o->cur > o->end || (size_t)(o->end - o->cur) < size; tries++) {
        if (o->recording && o->cur && o->cur < o->end) { cmd_own_at(o, o->cur); hostseg_written(o, o->cur, 1); }
        if (!o->cb || !o->cmd_cb_enabled || tries == 2) {
            size_t sz = hostseg_size(o, 0, size); cmd_new_segment(o, hostseg_take(o, sz), sz); break;
        }
        if (cs_on()) { pthread_mutex_lock(&g_cs_mu); g_cs.cbs++; pthread_mutex_unlock(&g_cs_mu); }
        o->cb((NVNcommandBuffer *)o, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY, size, o->cb_data);
    }
    return o->cur;
}
static uint8_t *cmd_alloc(cmd_t *o, uint32_t size) {
    size = (size + 7) & ~7u;
    uint8_t *p = o->cur;
    if (!p || p > o->end || (size_t)(o->end - p) < size) p = cmd_alloc_slow(o, size);
    if (o->recording && o->chunk && (uint64_t)(p - o->chunk) + size > CTL_CHUNK_MAX) ctl_chunk_close(o);
    o->cur = p + size; o->used += size;
    if (o->recording == 2) { o->begin = p; o->recording = 1; }
    if (o->recording) {
        cmd_own_at(o, p);
        if (size > CTL_CHUNK_MAX) { hostseg_written(o, p, size); ctl_push(o, ctl_e(CTL_CHUNK, p, CTL_ONE)); }
        else if (!o->chunk) o->chunk = p;
        ctl_flush(o);
    }
    if (cs_on()) { pthread_mutex_lock(&g_cs_mu); g_cs.bytes += size; g_cs.recs++; pthread_mutex_unlock(&g_cs_mu); }
    return p;
}
NVN(nvnCommandBufferBeginRecording, void, NVNcommandBuffer *c) {
    cmd_t *o = CB(c);
    if (o->recording) LOG("[RED] BeginRecording re-entered");
    o->recording = 2; o->begin = NULL;
    o->rec_id = atomic_fetch_add_explicit(&g_rec_serial, 1, memory_order_relaxed) + 1;
    o->chunk = NULL; o->ctl_list = NULL; o->ctl_q[0] = o->ctl_q[1] = 0; o->own_back = 0;
}
NVN(nvnCommandBufferEndRecording, NVNcommandHandle, NVNcommandBuffer *c) {
    cmd_t *o = CB(c);
    ctl_chunk_close(o);
    if (!o->ctl_q[0]) o->ctl_q[0] = ctl_e(CTL_CHUNK, NULL, 0);
    ctl_flush(o); ctl_put(o, o->ctl_q[0] | CTL_LAST); o->ctl_q[0] = 0;
    uint8_t *h = o->ctl_list; o->ctl_list = NULL; o->recording = 0;
    return (NVNcommandHandle)(uintptr_t)h;
}
NVN(nvnCommandBufferIsRecording, NVNboolean, const NVNcommandBuffer *c) { return ((const cmd_t *)c)->recording != 0; }
static int command_handle_valid(NVNcommandHandle handle) {
    nvn_cmd_cursor cursor = nvn_cmd_begin((const void *)(uintptr_t)handle); const uint8_t *record; op_hdr header; int next;
    while ((next = nvn_cmd_next(&cursor, &record, &header)) > 0) {}
    if (next < 0) LOG("[RED] NVN command list %#llx is malformed", (unsigned long long)handle);
    return next == 0;
}
static void ctl_append_range(cmd_t *o, const uint8_t *p, size_t n) {
    if (!n) return;
    ctl_push(o, ctl_e(CTL_CHUNK, p, n > CTL_CHUNK_MAX ? CTL_ONE : n));
}
NVN(nvnCommandBufferCallCommands, void, NVNcommandBuffer *c, int n, const NVNcommandHandle *handles) {
    cmd_t *o = CB(c);
    if (!o->recording || n < 0 || (n && !handles)) { LOG("[RED] CallCommands with invalid recording or handles"); return; }
    for (int i = 0; i < n; i++) {
        if (!command_handle_valid(handles[i])) continue;
        ctl_chunk_close(o);
        nvn_cmd_cursor cursor = nvn_cmd_begin((const void *)(uintptr_t)handles[i]); const uint8_t *record, *first = NULL, *end = NULL; op_hdr header;
        while (nvn_cmd_next(&cursor, &record, &header) > 0) {
            if (!first) { first = record; end = record + header.size; }
            else if (record == end && (uint64_t)(end - first) + header.size <= CTL_CHUNK_MAX) end += header.size;
            else { ctl_append_range(o, first, (size_t)(end - first)); first = record; end = record + header.size; }
        }
        if (first) ctl_append_range(o, first, (size_t)(end - first));
        ctl_flush(o);
    }
}
NVN(nvnCommandBufferCopyCommands, void, NVNcommandBuffer *c, int n, const NVNcommandHandle *handles) {
    cmd_t *o = CB(c);
    if (!o->recording || n < 0 || (n && !handles)) { LOG("[RED] CopyCommands with invalid recording or handles"); return; }
    for (int i = 0; i < n; i++) {
        if (!command_handle_valid(handles[i])) continue;
        nvn_cmd_cursor cursor = nvn_cmd_begin((const void *)(uintptr_t)handles[i]); const uint8_t *record; op_hdr header;
        while (nvn_cmd_next(&cursor, &record, &header) > 0) {
            uint8_t *dst = cmd_alloc(o, header.size); memcpy(dst, record, header.size); cs_op(header.op, header.size);
        }
    }
}
NVN(nvnCommandBufferFenceSync, void, NVNcommandBuffer *c, NVNsync *s, NVNsyncCondition condition, int flags) {
    p_fence_sync *r = (p_fence_sync *)(cmd_alloc(CB(c), (uint32_t)((sizeof(op_hdr) + sizeof *r + 7) & ~7u)) + sizeof(op_hdr));
    uint8_t *p = (uint8_t *)r - sizeof(op_hdr); put_hdr(p, OP_FENCE_SYNC, (uint32_t)((sizeof(op_hdr) + sizeof *r + 7) & ~7u)); memset(r, 0, ((sizeof(op_hdr) + sizeof *r + 7) & ~7u) - sizeof(op_hdr)); *r = (p_fence_sync){s, condition, flags};
    if (nvn_sync_trace_on()) atomic_fetch_add(&g_command_fence_records, 1);
    sync_t *sync = (sync_t *)s; __atomic_store_n(&sync->fence, 0, __ATOMIC_RELAXED); __atomic_store_n(&sync->fenced, 0, __ATOMIC_RELEASE);
}
NVN(nvnCommandBufferSignalEvent, void, NVNcommandBuffer *c, const NVNevent *e, NVNeventSignalMode m, NVNeventSignalLocation loc, int flags, uint32_t v) {
    (void)loc; (void)flags; uint8_t *p = cmd_alloc(CB(c), 24); put_hdr(p, OP_SIGNAL_EVENT, 24);
    const ev_t *ev = (const ev_t *)e; volatile uint32_t *val = ev->val; uint32_t mm = m;
    memcpy(p + 8, &val, 8); memcpy(p + 16, &mm, 4); memcpy(p + 20, &v, 4);
}
NVN(nvnCommandBufferResetCounter, void, NVNcommandBuffer *c, NVNcounterType t) {
    uint8_t *p = cmd_alloc(CB(c), 16); put_hdr(p, OP_RESET_COUNTER, 16); uint64_t tt = t; memcpy(p + 8, &tt, 8);
}
NVN(nvnCommandBufferReportCounter, void, NVNcommandBuffer *c, NVNcounterType t, NVNbufferAddress a) {
    uint8_t *p = cmd_alloc(CB(c), 24); put_hdr(p, OP_REPORT_COUNTER, 24); uint64_t tt = t; memcpy(p + 8, &tt, 8); memcpy(p + 16, &a, 8);
}
NVN(nvnCommandBufferCopyBufferToBuffer, void, NVNcommandBuffer *c, NVNbufferAddress src, NVNbufferAddress dst, size_t n, int flags) {
    (void)flags; uint8_t *p = cmd_alloc(CB(c), 32); put_hdr(p, OP_COPY_B2B, 32); uint64_t nn = n;
    memcpy(p + 8, &src, 8); memcpy(p + 16, &dst, 8); memcpy(p + 24, &nn, 8);
}
NVN(nvnCommandBufferUpdateUniformBuffer, void, NVNcommandBuffer *c, NVNbufferAddress buf, size_t bufsz, ptrdiff_t off, size_t n, const void *data) {
    (void)bufsz; uint32_t sz = (uint32_t)(24 + n), aligned = (sz + 7) & ~7u; uint8_t *p = cmd_alloc(CB(c), aligned); put_hdr(p, OP_UPDATE_UB, aligned);
    uint64_t dst = buf + off, nn = n; memcpy(p + 8, &dst, 8); memcpy(p + 16, &nn, 8); memcpy(p + 24, data, n); if (aligned > sz) memset(p + sz, 0, aligned - sz);
}
static void *rec(NVNcommandBuffer *c, uint32_t op, size_t payload);
#define REC(c, OP, T) ((T *)rec((c), (OP), sizeof(T)))
NVN(nvnCommandBufferClearBuffer, void, NVNcommandBuffer *c, NVNbufferAddress dst, size_t n, uint32_t value) {
    *REC(c, OP_CLEAR_BUFFER, p_clear_buffer) = (p_clear_buffer){dst, n, value};
}
NVN(nvnCommandBufferGetCommandMemorySize, size_t, const NVNcommandBuffer *c) { return __atomic_load_n(&((const cmd_t *)c)->cmd_size, __ATOMIC_RELAXED); }
NVN(nvnCommandBufferGetCommandMemoryUsed, size_t, const NVNcommandBuffer *c) { return (size_t)((const cmd_t *)c)->used; }
NVN(nvnCommandBufferGetCommandMemoryFree, size_t, const NVNcommandBuffer *c) { const cmd_t *o = (const cmd_t *)c; return o->cur && o->end > o->cur ? (size_t)(o->end - o->cur) : 0; }
static size_t ctl_used_now(const cmd_t *o) {
    size_t used = o->ctl_used + 8u * (size_t)(!!o->ctl_q[0] + !!o->ctl_q[1]); return used < o->ctl_size ? used : o->ctl_size;
}
NVN(nvnCommandBufferGetControlMemorySize, size_t, const NVNcommandBuffer *c) { return ((const cmd_t *)c)->ctl_size; }
NVN(nvnCommandBufferGetControlMemoryUsed, size_t, const NVNcommandBuffer *c) { return ctl_used_now((const cmd_t *)c); }
NVN(nvnCommandBufferGetControlMemoryFree, size_t, const NVNcommandBuffer *c) { const cmd_t *o = (const cmd_t *)c; return o->ctl_size - ctl_used_now(o); }
NVN_NOPROTO(nvnCommandBufferSetCommandMemoryCallbackEnabled, void, NVNcommandBuffer *c, uint32_t on) { CB(c)->cmd_cb_enabled = B(on) != 0; }
static void h_nvnCommandBufferSetControlMemoryCallbackEnabled(NVNcommandBuffer *c, uint32_t on) { CB(c)->ctl_cb_enabled = B(on) != 0; }

// ---------- Render commands ----------
static void *rec(NVNcommandBuffer *c, uint32_t op, size_t payload) {
    uint32_t sz = (uint32_t)((8 + payload + 7) & ~(size_t)7);
    uint8_t *p = cmd_alloc(CB(c), sz); put_hdr(p, op, sz); memset(p + 8, 0, sz - 8); return p + 8;
}
// 带数组的绑定记录按实际个数分配：前缀字段 + n 个元素（回放端只读前 n 个）。原先按最大个数定长记（绑顶点缓冲 272 字节、绑贴图 / 采样器 280 字节，
// 实际常只有 1–2 个），空尾占每帧命令字节的四到五成；88 级法师的高级属性页每帧录 12.5 MB，把游戏自己的命令内存池（约每帧 105 段 × 128 KB）用空
// Binding records with arrays are allocated by the actual count: prefix fields + n elements (the replay side reads only the first n). Previously they were recorded at fixed length for the maximum count (bind vertex buffers 272 bytes, bind textures / samplers 280 bytes,
// while there are usually only 1–2 in practice), and the empty tail took 40–50% of the command bytes per frame; the advanced stats page of the level 88 sorceress recorded 12.5 MB per frame, using up the game's own command memory pool (about 105 segments x 128 KB per frame)
#define RECN(c, OP, T, ARR, N) ((T *)rec((c), (OP), offsetof(T, ARR) + sizeof(((T *)0)->ARR[0]) * (size_t)(N)))
static void copy_view(view_t *dst, uint8_t *has, const NVNtextureView *v) { *has = v != NULL; if (v) *dst = *(const view_t *)v; }
NVN(nvnCommandBufferSetRenderTargets, void, NVNcommandBuffer *c, int n, const NVNtexture *const *ct, const NVNtextureView *const *cv,
    const NVNtexture *dt, const NVNtextureView *dv) {
    if (n < 0 || n > 8) { LOG("【红】SetRenderTargets 数量 %d", n); n = n < 0 ? 0 : 8; }
    p_set_rt *r = REC(c, OP_SET_RT, p_set_rt); r->n = n;
    for (int i = 0; i < n; i++) { r->color[i] = ct ? snap_tex(ct[i]) : NULL; copy_view(&r->cview[i], &r->has_cview[i], cv ? cv[i] : NULL); }
    r->depth = snap_tex(dt); copy_view(&r->dview, &r->has_dview, dv);
}
NVN(nvnCommandBufferClearColor, void, NVNcommandBuffer *c, int index, const float *rgba, int mask) {
    p_clear_color *r = REC(c, OP_CLEAR_COLOR, p_clear_color); r->index = index; r->mask = mask; memcpy(r->rgba, rgba, 16);
}
NVN(nvnCommandBufferClearDepthStencil, void, NVNcommandBuffer *c, float depth, uint32_t dmask, int stencil, int smask) {
    p_clear_ds *r = REC(c, OP_CLEAR_DS, p_clear_ds); *r = (p_clear_ds){depth, (int)B(dmask), stencil, smask};
}
NVN(nvnCommandBufferSetViewports, void, NVNcommandBuffer *c, int first, int n, const float *v) {
    if (n < 0 || first + n > 16) { LOG("【红】SetViewports first=%d n=%d", first, n); return; }
    p_viewports *r = REC(c, OP_VIEWPORTS, p_viewports); r->first = first; r->n = n;
    for (int i = 0; i < n; i++) memcpy(r->v[i], v + 4 * i, 16);
}
NVN(nvnCommandBufferSetViewport, void, NVNcommandBuffer *c, int x, int y, int w, int h) {
    p_viewports *r = REC(c, OP_VIEWPORTS, p_viewports); r->first = 0; r->n = 1;
    r->v[0][0] = (float)x; r->v[0][1] = (float)y; r->v[0][2] = (float)w; r->v[0][3] = (float)h;
    r->v[0][4] = 0.f; r->v[0][5] = 1.f;
}
NVN(nvnCommandBufferSetScissor, void, NVNcommandBuffer *c, int x, int y, int w, int h) { *REC(c, OP_SCISSOR, p_scissor) = (p_scissor){x, y, w, h}; }
NVN(nvnCommandBufferSetScissors, void, NVNcommandBuffer *c, int first, int n, const int *r) {
    if (first == 0 && n > 0) h_nvnCommandBufferSetScissor(c, r[0], r[1], r[2], r[3]);
    if (first + n > 1) {
        static _Atomic int warned;
        if (!atomic_exchange(&warned, 1)) LOG("[RED] SetScissors: classic Metal replay uses only viewport 0");
    }
}
NVN(nvnCommandBufferSetDepthRange, void, NVNcommandBuffer *c, float n, float f) { *REC(c, OP_DEPTH_RANGE, p_depth_range) = (p_depth_range){n, f}; }
NVN(nvnCommandBufferSetDepthClamp, void, NVNcommandBuffer *c, uint32_t enable) { *REC(c, OP_DEPTH_CLAMP, uint32_t) = B(enable); }
NVN(nvnCommandBufferSetRasterizerDiscard, void, NVNcommandBuffer *c, uint32_t enable) { *REC(c, OP_RAST_DISCARD, uint32_t) = B(enable) != 0; }
NVN(nvnCommandBufferSetDepthBounds, void, NVNcommandBuffer *c, uint32_t enable, float lo, float hi) {
    (void)c; (void)lo; (void)hi;
    if (B(enable)) { static _Atomic int warned; if (!atomic_exchange(&warned, 1)) LOG("[RED] SetDepthBounds(true) is unsupported by the Classic Metal backend"); }
}
NVN(nvnCommandBufferSetConservativeRasterEnable, void, NVNcommandBuffer *c, uint32_t enable) {
    (void)c;
    if (B(enable)) { static _Atomic int warned; if (!atomic_exchange(&warned, 1)) LOG("[RED] SetConservativeRasterEnable(true) is unsupported by the Classic Metal backend"); }
}
NVN(nvnCommandBufferBindProgram, void, NVNcommandBuffer *c, const NVNprogram *p, int stages) {
    const prog_t *snapshot = snap_prog(p);
    if (g_bindtrace) {
        uint64_t seq = atomic_fetch_add_explicit(&g_bindtrace_seq, 1, memory_order_relaxed);
        if (seq < 16 || seq % 10000 == 0) {
            const prog_t *raw = (const prog_t *)p;
            LOG("[DEBUG-RA-BIND] api seq=%llu command=%p program=%p magic=%#x serial=%llu nstage=%u stages=%#x snapshot=%p",
                 (unsigned long long)seq, (void *)c, (const void *)p,
                 raw ? raw->magic : 0, (unsigned long long)(raw ? raw->serial : 0),
                 raw ? raw->nstage : 0, (unsigned)stages, (const void *)snapshot);
        }
    }
    *REC(c, OP_BIND_PROGRAM, p_bind_program) = (p_bind_program){snapshot, stages};
}
static void bind_state(NVNcommandBuffer *c, int kind, const void *st, size_t n) { p_bind_state *r = REC(c, OP_BIND_STATE, p_bind_state); r->kind = kind; memcpy(r->bytes, st, n); }
NVN(nvnCommandBufferBindBlendState, void, NVNcommandBuffer *c, const NVNblendState *st) { bind_state(c, 0, st, sizeof(blend_st)); }
NVN(nvnCommandBufferBindColorState, void, NVNcommandBuffer *c, const NVNcolorState *st) { bind_state(c, 1, st, sizeof(color_st)); }
NVN(nvnCommandBufferBindChannelMaskState, void, NVNcommandBuffer *c, const NVNchannelMaskState *st) { bind_state(c, 2, st, sizeof(chmask_st)); }
NVN(nvnCommandBufferBindMultisampleState, void, NVNcommandBuffer *c, const NVNmultisampleState *st) { bind_state(c, 3, st, sizeof(ms_st)); }
NVN(nvnCommandBufferBindPolygonState, void, NVNcommandBuffer *c, const NVNpolygonState *st) { bind_state(c, 4, st, sizeof(poly_st)); }
NVN(nvnCommandBufferBindDepthStencilState, void, NVNcommandBuffer *c, const NVNdepthStencilState *st) { bind_state(c, 5, st, sizeof(ds_st)); }
NVN(nvnCommandBufferBindVertexAttribState, void, NVNcommandBuffer *c, int n, const NVNvertexAttribState *st) {
    if (n < 0 || n > 16) { LOG("【红】BindVertexAttribState n=%d", n); return; }
    p_bind_vattr *r = RECN(c, OP_BIND_VATTR, p_bind_vattr, st, n); r->first = 0; r->n = n; memcpy(r->st, st, 4 * n);
}
NVN(nvnCommandBufferBindVertexStreamState, void, NVNcommandBuffer *c, int n, const NVNvertexStreamState *st) {
    if (n < 0 || n > 16) { LOG("【红】BindVertexStreamState n=%d", n); return; }
    p_bind_vstream *r = RECN(c, OP_BIND_VSTREAM, p_bind_vstream, st, n); r->first = 0; r->n = n; memcpy(r->st, st, 8 * n);
}
NVN(nvnCommandBufferBindVertexBuffers, void, NVNcommandBuffer *c, int first, int n, const NVNbufferRange *rg) {
    if (n < 0 || first + n > 16) { LOG("【红】BindVertexBuffers first=%d n=%d", first, n); return; }
    p_bind_vbuf *r = RECN(c, OP_BIND_VBUF, p_bind_vbuf, r, n); r->first = first; r->n = n; memcpy(r->r, rg, sizeof *rg * n);
}
NVN(nvnCommandBufferBindVertexBuffer, void, NVNcommandBuffer *c, int index, NVNbufferAddress address, size_t size) {
    if (index < 0 || index >= 16) { LOG("【红】BindVertexBuffer index=%d", index); return; }
    p_bind_vbuf *r = REC(c, OP_BIND_VBUF, p_bind_vbuf); r->first = index; r->n = 1;
    r->r[0] = (NVNbufferRange){address, size};
}
NVN(nvnCommandBufferBindUniformBuffer, void, NVNcommandBuffer *c, NVNshaderStage st, int i, NVNbufferAddress a, size_t n) {
    *REC(c, OP_BIND_UBO, p_bind_buf) = (p_bind_buf){st, i, a, n};
}
NVN(nvnCommandBufferBindUniformBuffers, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNbufferRange *rg) {
    for (int i = 0; i < n; i++) *REC(c, OP_BIND_UBO, p_bind_buf) = (p_bind_buf){st, first + i, rg[i].address, rg[i].size};
}
NVN(nvnCommandBufferBindStorageBuffer, void, NVNcommandBuffer *c, NVNshaderStage st, int i, NVNbufferAddress a, size_t n) {
    *REC(c, OP_BIND_SSBO, p_bind_buf) = (p_bind_buf){st, i, a, n};
}
NVN(nvnCommandBufferBindStorageBuffers, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNbufferRange *rg) {
    for (int i = 0; i < n; i++) *REC(c, OP_BIND_SSBO, p_bind_buf) = (p_bind_buf){st, first + i, rg[i].address, rg[i].size};
}
static void bind_handles(NVNcommandBuffer *c, int op, int st, int first, int n, const uint64_t *h) {
    if (n < 0 || n > 32) { LOG("【红】绑定句柄数 %d", n); return; }
    p_bind_handles *r = RECN(c, op, p_bind_handles, h, n); r->stage = st; r->first = first; r->n = n; memcpy(r->h, h, 8 * n);
}
NVN(nvnCommandBufferBindTexture, void, NVNcommandBuffer *c, NVNshaderStage st, int index, NVNtextureHandle h) {
    uint64_t value = (uint64_t)h;
    bind_handles(c, OP_BIND_TEX, st, index, 1, &value);
}
NVN(nvnCommandBufferBindTextures, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNtextureHandle *h) {
    bind_handles(c, OP_BIND_TEX, st, first, n, (const uint64_t *)h);
}
// 图像（可写贴图）：句柄 = 贴图池号（GetImageHandle 原样返回；游戏不调 RegisterImage，图像与贴图共用登记）
// Image (writable texture): handle = texture pool index (GetImageHandle returns it as-is; the game does not call RegisterImage, images and textures share registration)
NVN(nvnCommandBufferBindImages, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNimageHandle *h) {
    bind_handles(c, OP_BIND_IMG, st, first, n, (const uint64_t *)h);
}
NVN(nvnCommandBufferBindImage, void, NVNcommandBuffer *c, NVNshaderStage st, int index, NVNimageHandle h) {
    uint64_t value = (uint64_t)h;
    bind_handles(c, OP_BIND_IMG, st, index, 1, &value);
}
NVN(nvnCommandBufferBindSeparateTexture, void, NVNcommandBuffer *c, NVNshaderStage st, int index, NVNseparateTextureHandle h) {
    bind_handles(c, OP_BIND_TEX, st, NVN_SEP_TEX_SLOT0 + index, 1, &h.value);
}
NVN(nvnCommandBufferBindSeparateTextures, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNseparateTextureHandle *h) {
    bind_handles(c, OP_BIND_TEX, st, NVN_SEP_TEX_SLOT0 + first, n, (const uint64_t *)h);
}
NVN(nvnCommandBufferBindSeparateSamplers, void, NVNcommandBuffer *c, NVNshaderStage st, int first, int n, const NVNseparateSamplerHandle *h) {
    bind_handles(c, OP_BIND_SAMP, st, first, n, (const uint64_t *)h);
}
NVN(nvnCommandBufferBindSeparateSampler, void, NVNcommandBuffer *c, NVNshaderStage st, int i, NVNseparateSamplerHandle h) {
    bind_handles(c, OP_BIND_SAMP, st, i, 1, &h.value);
}
NVN(nvnCommandBufferSetStencilValueMask, void, NVNcommandBuffer *c, NVNface f, int m) { *REC(c, OP_STENCIL, p_stencil) = (p_stencil){f, m, 0, 0, 0}; }
NVN(nvnCommandBufferSetStencilMask, void, NVNcommandBuffer *c, NVNface f, int m) { *REC(c, OP_STENCIL, p_stencil) = (p_stencil){f, 0, m, 0, 1}; }
NVN(nvnCommandBufferSetStencilRef, void, NVNcommandBuffer *c, NVNface f, int v) { *REC(c, OP_STENCIL, p_stencil) = (p_stencil){f, 0, 0, v, 2}; }
NVN(nvnCommandBufferSetPolygonOffsetClamp, void, NVNcommandBuffer *c, float fa, float un, float cl) {
    *REC(c, OP_POLY_OFFSET, p_poly_offset) = (p_poly_offset){fa, un, cl};
}
// Metal allocates shader scratch storage as part of the pipeline.
NVN(nvnCommandBufferSetShaderScratchMemory, void, NVNcommandBuffer *c, const NVNmemoryPool *p, ptrdiff_t off, size_t n) {
    (void)c; (void)p; (void)off; (void)n;
}
NVN(nvnCommandBufferDrawArrays, void, NVNcommandBuffer *c, NVNdrawPrimitive pr, int first, int n) {
    *REC(c, OP_DRAW, p_draw) = (p_draw){pr, first, n, 0, 1};
}
NVN(nvnCommandBufferDrawElementsInstanced, void, NVNcommandBuffer *c, NVNdrawPrimitive pr, NVNindexType it, int n, NVNbufferAddress ib,
    int bv, int bi, int inst) {
    *REC(c, OP_DRAW_IDX, p_draw_idx) = (p_draw_idx){pr, it, n, bv, bi, inst, ib};
}
NVN(nvnCommandBufferDrawArraysInstanced, void, NVNcommandBuffer *c, NVNdrawPrimitive pr, int first, int n, int base, int instances) {
    *REC(c, OP_DRAW, p_draw) = (p_draw){pr, first, n, base, instances};
}
NVN(nvnCommandBufferDrawElementsBaseVertex, void, NVNcommandBuffer *c, NVNdrawPrimitive pr, NVNindexType it, int n, NVNbufferAddress ib, int bv) {
    *REC(c, OP_DRAW_IDX, p_draw_idx) = (p_draw_idx){pr, it, n, bv, 0, 1, ib};
}
NVN(nvnCommandBufferDispatchCompute, void, NVNcommandBuffer *c, int x, int y, int z) {
    // 跳板是尾跳（br），这里的返回地址就是游戏里的调用点
    // The thunk is a tail jump (br), so the return address here is the call site in the game
    *REC(c, OP_DISPATCH, p_dispatch) = (p_dispatch){x, y, z, (uint64_t)__builtin_return_address(0)};
}
NVN(nvnCommandBufferBarrier, void, NVNcommandBuffer *c, int bits) { *(int32_t *)rec(c, OP_BARRIER, 8) = bits; }
NVN(nvnCommandBufferSetTiledCacheAction, void, NVNcommandBuffer *c, NVNtiledCacheAction action) {
    (void)c; LOG("[nvn] CommandBufferSetTiledCacheAction 暂不实现 action=%d", action);
}
NVN(nvnCommandBufferSaveZCullData, void, NVNcommandBuffer *c, NVNbufferAddress dst, size_t size) {
    (void)c; (void)dst; (void)size; LOG("[nvn] CommandBufferSaveZCullData 暂不实现");
}
NVN(nvnCommandBufferRestoreZCullData, void, NVNcommandBuffer *c, NVNbufferAddress src, size_t size) {
    (void)c; (void)src; (void)size; LOG("[nvn] CommandBufferRestoreZCullData 暂不实现");
}
NVN(nvnCommandBufferSetTexturePool, void, NVNcommandBuffer *c, const NVNtexturePool *p) { REC(c, OP_SET_TEX_POOL, p_set_pool)->pool = (const dpool_t *)p; }
NVN(nvnCommandBufferSetSamplerPool, void, NVNcommandBuffer *c, const NVNsamplerPool *p) { REC(c, OP_SET_SAMP_POOL, p_set_pool)->pool = (const dpool_t *)p; }

NVN(nvnCommandBufferCopyBufferToTexture, void, NVNcommandBuffer *c, NVNbufferAddress src, const NVNtexture *t, const NVNtextureView *v,
    const NVNcopyRegion *r, int flags) {
    p_copy_b2t *o = REC(c, OP_COPY_B2T, p_copy_b2t); o->src = src; o->tex = snap_tex(t); copy_view(&o->view, &o->has_view, v); o->r = *r; o->flags = flags;
}
NVN(nvnCommandBufferCopyTextureToBuffer, void, NVNcommandBuffer *c, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r,
    NVNbufferAddress dst, int flags) {
    p_copy_b2t *o = REC(c, OP_COPY_T2B, p_copy_b2t); o->src = dst; o->tex = snap_tex(t); copy_view(&o->view, &o->has_view, v); o->r = *r; o->flags = flags;
}
// 用给定值清贴图区域（浮点 / 无符号整数两版；mask = 通道写掩码）
// Clear a texture region with the given value (float / unsigned integer versions; mask = channel write mask)
NVN(nvnCommandBufferClearTexture, void, NVNcommandBuffer *c, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, const float *rgba, int mask) {
    p_clear_tex *o = REC(c, OP_CLEAR_TEX, p_clear_tex); o->tex = snap_tex(t); copy_view(&o->view, &o->has_view, v); o->r = *r; o->mask = mask; o->is_uint = 0; memcpy(o->c.f, rgba, 16);
}
NVN(nvnCommandBufferClearTextureui, void, NVNcommandBuffer *c, const NVNtexture *t, const NVNtextureView *v, const NVNcopyRegion *r, const uint32_t *rgba, int mask) {
    p_clear_tex *o = REC(c, OP_CLEAR_TEX, p_clear_tex); o->tex = snap_tex(t); copy_view(&o->view, &o->has_view, v); o->r = *r; o->mask = mask; o->is_uint = 1; memcpy(o->c.u, rgba, 16);
}
NVN(nvnCommandBufferCopyTextureToTexture, void, NVNcommandBuffer *c, const NVNtexture *s, const NVNtextureView *sv, const NVNcopyRegion *sr,
    const NVNtexture *d, const NVNtextureView *dv, const NVNcopyRegion *dr, int flags) {
    p_copy_t2t *o = REC(c, OP_COPY_T2T, p_copy_t2t); o->src = snap_tex(s); o->dst = snap_tex(d);
    copy_view(&o->sv, &o->has_sv, sv); copy_view(&o->dv, &o->has_dv, dv); o->sr = *sr; o->dr = *dr; o->flags = flags;
}
NVN(nvnCommandBufferSetCopyRowStride, void, NVNcommandBuffer *c, ptrdiff_t st) { REC(c, OP_COPY_STRIDE, p_copy_stride)->stride = st; }
NVN(nvnCommandBufferSetCopyImageStride, void, NVNcommandBuffer *c, ptrdiff_t st) { REC(c, OP_COPY_IMAGE_STRIDE, p_copy_stride)->stride = st; }
NVN(nvnCommandBufferSetBlendColor, void, NVNcommandBuffer *c, const float *v) { memcpy(REC(c, OP_BLEND_COLOR, p_blend_color)->rgba, v, 16); }

// ---------- 状态对象：就地打包（nvn_obj.h） ----------
// ---------- State objects: packed in place (nvn_obj.h) ----------
#define ST(T, x) ((T *)(x))
NVN(nvnBlendStateSetDefaults, void, NVNblendState *s) { *ST(blend_st, s) = (blend_st){0, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_EQUATION_ADD, NVN_BLEND_EQUATION_ADD}; }
NVN(nvnBlendStateSetBlendTarget, void, NVNblendState *s, int t) { ST(blend_st, s)->target = t; }
NVN(nvnBlendStateSetBlendFunc, void, NVNblendState *s, NVNblendFunc sr, NVNblendFunc dr, NVNblendFunc sa, NVNblendFunc da) {
    blend_st *o = ST(blend_st, s); o->src_rgb = sr; o->dst_rgb = dr; o->src_a = sa; o->dst_a = da;
}
NVN(nvnBlendStateSetBlendEquation, void, NVNblendState *s, NVNblendEquation er, NVNblendEquation ea) { ST(blend_st, s)->eq_rgb = er; ST(blend_st, s)->eq_a = ea; }
NVN(nvnColorStateSetDefaults, void, NVNcolorState *s) { *ST(color_st, s) = (color_st){0, NVN_LOGIC_OP_COPY, NVN_ALPHA_FUNC_ALWAYS}; }
NVN(nvnColorStateSetBlendEnable, void, NVNcolorState *s, int i, uint32_t en) {
    color_st *o = ST(color_st, s); if (i < 0 || i > 7) return;
    o->blend_en = B(en) ? (o->blend_en | 1u << i) : (o->blend_en & ~(1u << i));
}
NVN(nvnChannelMaskStateSetDefaults, void, NVNchannelMaskState *s) { ST(chmask_st, s)->mask = 0xffffffffu; }
NVN(nvnChannelMaskStateSetChannelMask, void, NVNchannelMaskState *s, int i, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    if (i < 0 || i > 7) return;
    uint32_t m = (B(r) ? 1 : 0) | (B(g) ? 2 : 0) | (B(b) ? 4 : 0) | (B(a) ? 8 : 0);
    chmask_st *o = ST(chmask_st, s); o->mask = (o->mask & ~(0xfu << (4 * i))) | m << (4 * i);
}
NVN(nvnMultisampleStateSetDefaults, void, NVNmultisampleState *s) { memset(s, 0, sizeof(ms_st)); ST(ms_st, s)->enable = 1; }
NVN(nvnMultisampleStateSetMultisampleEnable, void, NVNmultisampleState *s, uint32_t e) { ST(ms_st, s)->enable = B(e) != 0; }
NVN(nvnMultisampleStateSetSamples, void, NVNmultisampleState *s, int n) { ST(ms_st, s)->samples = (uint8_t)n; }
NVN(nvnMultisampleStateSetAlphaToCoverageEnable, void, NVNmultisampleState *s, uint32_t e) { ST(ms_st, s)->a2c = B(e) != 0; }
NVN(nvnMultisampleStateSetSampleLocationsEnable, void, NVNmultisampleState *s, uint32_t e) { ST(ms_st, s)->sl_en = B(e) != 0; }
NVN(nvnMultisampleStateSetSampleLocations, void, NVNmultisampleState *s, int start, int n, const float *v) { (void)s; (void)start; (void)n; (void)v; }
NVN(nvnPolygonStateSetDefaults, void, NVNpolygonState *s) { *ST(poly_st, s) = (poly_st){NVN_FACE_NONE, NVN_FRONT_FACE_CCW, NVN_POLYGON_MODE_FILL, 0}; }
NVN(nvnPolygonStateSetCullFace, void, NVNpolygonState *s, NVNface f) { ST(poly_st, s)->cull = f; }
NVN(nvnPolygonStateSetFrontFace, void, NVNpolygonState *s, NVNfrontFace f) { ST(poly_st, s)->front = f; }
NVN(nvnPolygonStateSetPolygonMode, void, NVNpolygonState *s, NVNpolygonMode m) { ST(poly_st, s)->mode = m; }
NVN(nvnPolygonStateSetPolygonOffsetEnables, void, NVNpolygonState *s, int e) { ST(poly_st, s)->offset_en = e; }
NVN(nvnDepthStencilStateSetDefaults, void, NVNdepthStencilState *s) {
    *ST(ds_st, s) = (ds_st){0, 1, NVN_DEPTH_FUNC_LESS, 0, NVN_STENCIL_FUNC_ALWAYS, NVN_STENCIL_FUNC_ALWAYS,
                            NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP};
}
NVN(nvnDepthStencilStateSetDepthTestEnable, void, NVNdepthStencilState *s, uint32_t e) { ST(ds_st, s)->dt = B(e) != 0; }
NVN(nvnDepthStencilStateSetDepthWriteEnable, void, NVNdepthStencilState *s, uint32_t e) { ST(ds_st, s)->dw = B(e) != 0; }
NVN(nvnDepthStencilStateSetDepthFunc, void, NVNdepthStencilState *s, NVNdepthFunc f) { ST(ds_st, s)->df = f; }
NVN(nvnDepthStencilStateSetStencilTestEnable, void, NVNdepthStencilState *s, uint32_t e) { ST(ds_st, s)->st = B(e) != 0; }
NVN(nvnDepthStencilStateSetStencilFunc, void, NVNdepthStencilState *s, NVNface f, NVNstencilFunc fn) {
    ds_st *o = ST(ds_st, s); if (f & NVN_FACE_FRONT) o->sf_f = fn; if (f & NVN_FACE_BACK) o->sf_b = fn;
}
NVN(nvnDepthStencilStateSetStencilOp, void, NVNdepthStencilState *s, NVNface f, NVNstencilOp fail, NVNstencilOp zfail, NVNstencilOp zpass) {
    ds_st *o = ST(ds_st, s);
    if (f & NVN_FACE_FRONT) { o->fail_f = fail; o->zfail_f = zfail; o->zpass_f = zpass; }
    if (f & NVN_FACE_BACK) { o->fail_b = fail; o->zfail_b = zfail; o->zpass_b = zpass; }
}
NVN(nvnVertexAttribStateSetDefaults, void, NVNvertexAttribState *s) { *ST(va_st, s) = (va_st){0, 0, 0}; }
NVN(nvnVertexAttribStateSetFormat, void, NVNvertexAttribState *s, NVNformat f, ptrdiff_t off) {
    if (off < 0 || off >= (1 << 19)) LOG("【红】顶点属性偏移 %td 超出打包范围", off);
    ST(va_st, s)->fmt = f; ST(va_st, s)->offset = (uint32_t)off;
}
NVN(nvnVertexAttribStateSetStreamIndex, void, NVNvertexAttribState *s, int i) { ST(va_st, s)->stream = i; }
NVN(nvnVertexStreamStateSetDefaults, void, NVNvertexStreamState *s) { *ST(vs_st, s) = (vs_st){0, 0}; }
NVN(nvnVertexStreamStateSetStride, void, NVNvertexStreamState *s, ptrdiff_t st) { ST(vs_st, s)->stride = (uint32_t)st; }
NVN(nvnVertexStreamStateSetDivisor, void, NVNvertexStreamState *s, int d) { ST(vs_st, s)->divisor = d; }

static _Atomic uint64_t g_sub_wall_ns, g_sub_cpu_ns, g_sub_instr;   // 提交（不含出图）的墙钟 / 本线程 CPU 时间 / 本线程退休指令数（逐帧取走） | Wall clock / this thread's CPU time / this thread's retired instruction count for submit (excluding present) (taken away per frame)
static _Atomic uint64_t g_cum_sub_instr, g_cum_sub_cpu_ns;   // 同上累计（每 300 帧汇总「翻译」行取差，真机经日志口读：每次绘制指令数 / 每帧提交 CPU） | Cumulative versions of the above (the 「翻译」(translation) summary row every 300 frames takes the difference; on a real device read through the log port: instructions per draw / submit CPU per frame)
extern int thread_selfcounts(int type, void *buf, size_t nbytes);   // 本线程累计 {指令, 周期}（libSystem 私有接口，Mac / iOS 都有） | This thread's cumulative {instructions, cycles} (libSystem private interface, present on both Mac and iOS)
static uint64_t thr_instr(void) { uint64_t c[2] = {0, 0}; thread_selfcounts(1, c, sizeof c); return c[0]; }
// 提交路径的补充读数（真机 Metal 4 指令数 −18% 而提交 CPU 时间 +49%，要分清是内核态、执行效率还是被降频）：
// 本线程周期数（同一接口的第二项）、内核态 CPU 时间（THREAD_BASIC_INFO）、墙钟
// Supplementary readings for the submit path (on a real device Metal 4 instruction count is -18% while submit CPU time is +49%; need to tell apart kernel mode, execution efficiency, or frequency throttling):
// this thread's cycle count (the second item of the same interface), kernel-mode CPU time (THREAD_BASIC_INFO), wall clock
static void thr_counts(uint64_t *instr, uint64_t *cyc) { uint64_t c[2] = {0, 0}; thread_selfcounts(1, c, sizeof c); *instr = c[0]; *cyc = c[1]; }
static uint64_t thr_sys_ns(void) {
    thread_basic_info_data_t bi; mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT; mach_port_t me = mach_thread_self(); uint64_t r = 0;
    if (thread_info(me, THREAD_BASIC_INFO, (thread_info_t)&bi, &n) == KERN_SUCCESS) r = (uint64_t)bi.system_time.seconds * 1000000000ull + (uint64_t)bi.system_time.microseconds * 1000ull;
    mach_port_deallocate(mach_task_self(), me); return r;
}
static _Atomic uint64_t g_cum_sub_cyc, g_cum_sub_sys_ns, g_cum_sub_wall_ns;
static int frame_rec(void);
static _Atomic uint64_t g_nvn_ns;   // 本帧在提交 / 出图里花的宿主时间（回放编码 + 出图），计时埋点用 | Host time spent in submit / present this frame (replay encoding + present), used by the timing instrumentation

// ---------- 生命周期：dm_gfx_suspend（iOS 进后台前调用；等效 Switch 挂起） ----------
// on=1：之后的提交 / 出图阻塞到 on=0；返回前等正在进行的提交 / 出图调用退出、并等所有在途 GPU 工作完成（iOS 要求后台无 GPU 工作）。
// ---------- Lifecycle: dm_gfx_suspend (called before iOS goes to the background; equivalent to Switch suspend) ----------
// on=1: subsequent submits / presents block until on=0; before returning, wait for in-progress submit / present calls to exit and for all in-flight GPU work to complete (iOS requires no GPU work in the background).
static pthread_mutex_t g_susp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_susp_cv = PTHREAD_COND_INITIALIZER;
static int g_susp, g_inflight_api;
static void gfx_enter(void) { pthread_mutex_lock(&g_susp_mu); while (g_susp) pthread_cond_wait(&g_susp_cv, &g_susp_mu); g_inflight_api++; pthread_mutex_unlock(&g_susp_mu); }
static void gfx_leave(void) { pthread_mutex_lock(&g_susp_mu); g_inflight_api--; pthread_cond_broadcast(&g_susp_cv); pthread_mutex_unlock(&g_susp_mu); }
void dm_gfx_suspend(int on) {
    pthread_mutex_lock(&g_susp_mu);
    g_susp = on != 0;
    if (on) while (g_inflight_api) pthread_cond_wait(&g_susp_cv, &g_susp_mu);
    else pthread_cond_broadcast(&g_susp_cv);
    pthread_mutex_unlock(&g_susp_mu);
    if (on) { x_drain(); mtl_drain(); LOG("[nvn] 图形挂起：在途 GPU 工作已清空"); } else LOG("[nvn] 图形恢复");
}
// 一条实时线程的声明状态：游戏主线程（取图处）与翻译线程（帧边界）各一份，按各自每帧 CPU 自动调整（见 set_time_constraint_comp）
// Declaration state of one real-time thread: one each for the game main thread (at acquire) and the translation thread (at frame boundaries), each adjusted automatically from its own per-frame CPU (see set_time_constraint_comp)
typedef struct { const char *who; double comp_ms, period_ms; uint64_t last; double win[120]; int n; } rt_decl;   // comp_ms：当前声明的计算量（0 = 未声明） | comp_ms: currently declared computation (0 = not declared)
static rt_decl g_rt_main = {"出图线程"}, g_rt_xlat = {"翻译线程"};
static void set_time_constraint(rt_decl *d, uint64_t period_ns);
static void rt_comp_tick(rt_decl *d, uint64_t period_ns);
// Replay, present and frame-number changes run in FIFO order on one translation thread.
// By default SubmitCommands retains the legacy raw-pointer path and waits until replay has
// consumed caller command memory. DM_NVN_ASYNC_SUBMIT=1 copies only value-only state batches
// with no resource references or GPU work into canonical owned streams; every other record
// stays on the legacy synchronous path. DM_NVN_SYNC=1 remains the comparison mode.
typedef struct xowned {
    int n, async_safe;
    uint64_t *handles;
    uint8_t **blocks;
    uint64_t **lists;
} xowned;
enum { XJ_SUBMIT, XJ_PRESENT, XJ_FRAME, XJ_WAIT };
typedef struct {
    int kind, n; const uint64_t *h; const tex_t *tex; double period; int crop[4];
    uint64_t frame, sub, wait_fence; xowned *owned;
} xjob;
#define XQ 32
#define XTK 1024
static xjob g_xq[XQ]; static uint64_t g_xq_in, g_xq_done;   // 入队任务数 / 已执行任务数（任务号从 1 计） | Jobs enqueued / jobs executed (job numbers start at 1)
static struct { uint64_t job, tk; } g_xtk[XTK];               // 出图任务号 → 出图线程票号 | Present job number -> present thread ticket
static pthread_mutex_t g_xmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_xcv = PTHREAD_COND_INITIALIZER;
static int g_x_sync, g_x_async; static pthread_t g_x_thr; static mach_port_t g_x_port;   // 翻译线程（策略读数用） | Translation thread (for policy readings)
static pthread_once_t g_x_cfg_once = PTHREAD_ONCE_INIT;
static void x_config(void) {
    const char *sync = getenv("DM_NVN_SYNC"), *async = getenv("DM_NVN_ASYNC_SUBMIT");
    g_x_sync = sync && atoi(sync) != 0;
    g_x_async = !g_x_sync && async && atoi(async) != 0;
}
static int x_async_submit_on(void) { pthread_once(&g_x_cfg_once, x_config); return g_x_async; }
typedef struct { uint8_t *p; size_t n, cap; uint64_t steps; int safe, copy; } xflat;
static void x_owned_free(xowned *o) {
    if (!o) return;
    if (o->blocks) for (int i = 0; i < o->n; i++) free(o->blocks[i]);
    if (o->lists) for (int i = 0; i < o->n; i++) free(o->lists[i]);
    free(o->lists); free(o->blocks); free(o->handles); free(o);
}
static int x_flat_bytes(xflat *f, const void *p, size_t n) {
    if (!f->copy) return 1;
    if (n > SIZE_MAX - f->n) return 0;
    size_t need = f->n + n;
    if (need > f->cap) {
        size_t cap = f->cap ? f->cap : 4096;
        while (cap < need && cap <= SIZE_MAX / 2) cap *= 2;
        if (cap < need) cap = need;
        uint8_t *grown = realloc(f->p, cap);
        if (!grown) return 0;
        f->p = grown; f->cap = cap;
    }
    memcpy(f->p + f->n, p, n); f->n = need; return 1;
}
static int x_op_async_safe(uint32_t op) {
    // Only copied scalar/value state is eligible. Resource references, GPU work,
    // clears, barriers, synchronization, and unknown operations stay synchronous.
    switch (op) {
        case OP_VIEWPORTS:
        case OP_SCISSOR:
        case OP_DEPTH_RANGE:
        case OP_BIND_STATE:
        case OP_BIND_VATTR:
        case OP_BIND_VSTREAM:
        case OP_STENCIL:
        case OP_POLY_OFFSET:
        case OP_COPY_STRIDE:
        case OP_BLEND_COLOR:
        case OP_COPY_IMAGE_STRIDE:
        case OP_DEPTH_CLAMP:
        case OP_RAST_DISCARD:
            return 1;
        default:
            return 0;
    }
}
static int x_flat_walk(xflat *f, const void *handle) {
    nvn_cmd_cursor cursor = nvn_cmd_begin(handle); const uint8_t *record; op_hdr header; int next;
    while ((next = nvn_cmd_next(&cursor, &record, &header)) > 0) {
        if (++f->steps > 4000000) return 0;
        if (!x_op_async_safe(header.op)) f->safe = 0;
        if (!x_flat_bytes(f, record, header.size)) return 0;
    }
    return next == 0;
}
// Returns 1 for an owned-safe batch, 0 for a valid batch that needs the
// synchronous path, and -1 for malformed control or record bytes.
static int x_owned_can_async(int n, const NVNcommandHandle *handles) {
    if (n < 0 || (n && !handles)) return -1;
    int safe = 1;
    for (int i = 0; i < n; i++) {
        xflat f = {.safe = 1};
        if (!x_flat_walk(&f, (const void *)(uintptr_t)handles[i])) return -1;
        safe &= f.safe;
    }
    return safe;
}
static uint64_t *x_owned_list(const uint8_t *records, size_t bytes, uint64_t count) {
    size_t cap = count ? (size_t)count : 1;
    if (cap > SIZE_MAX / sizeof(uint64_t)) return NULL;
    uint64_t *list = calloc(cap, sizeof *list);
    if (!list) return NULL;
    if (!bytes) { list[0] = ctl_e(CTL_CHUNK, NULL, 0) | CTL_LAST; return list; }
    const uint8_t *p = records, *first = records, *end = records + bytes; size_t n = 0, span = 0;
    while (p < end) {
        op_hdr header; memcpy(&header, p, sizeof header);
        if (span && span + header.size > CTL_CHUNK_MAX) { list[n++] = ctl_e(CTL_CHUNK, first, span); first = p; span = 0; }
        if (header.size > CTL_CHUNK_MAX) {
            if (span) { list[n++] = ctl_e(CTL_CHUNK, first, span); span = 0; }
            list[n++] = ctl_e(CTL_CHUNK, p, CTL_ONE); first = p + header.size;
        } else span += header.size;
        p += header.size;
    }
    if (span) list[n++] = ctl_e(CTL_CHUNK, first, span);
    list[n - 1] |= CTL_LAST;
    return list;
}
static xowned *x_owned_build(int n, const NVNcommandHandle *handles) {
    if (n < 0 || (n && !handles)) return NULL;
    xowned *o = calloc(1, sizeof *o);
    if (!o) return NULL;
    o->n = n; o->async_safe = 1;
    if (n) {
        o->handles = calloc((size_t)n, sizeof *o->handles);
        o->blocks = calloc((size_t)n, sizeof *o->blocks);
        o->lists = calloc((size_t)n, sizeof *o->lists);
        if (!o->handles || !o->blocks || !o->lists) { x_owned_free(o); return NULL; }
    }
    for (int i = 0; i < n; i++) {
        xflat f = {.safe = 1, .copy = 1};
        if (!x_flat_walk(&f, (const void *)(uintptr_t)handles[i])) {
            free(f.p); x_owned_free(o); return NULL;
        }
        o->blocks[i] = f.p;
        o->lists[i] = x_owned_list(f.p, f.n, f.steps);
        if (!o->lists[i]) { x_owned_free(o); return NULL; }
        o->handles[i] = (uintptr_t)o->lists[i];
        o->async_safe &= f.safe;
    }
    return o;
}

static void x_submit(const uint64_t *h, int n, uint64_t sub) {
    uint64_t t0 = now_ns(), c0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), i0, y0, s0 = thr_sys_ns(); thr_counts(&i0, &y0);
    mtl_sub_begin();
    for (int i = 0; i < n; i++) { mtl_exec_rest(h + i + 1, n - i - 1); mtl_exec((const uint8_t *)h[i]); }
    mtl_exec_rest(NULL, 0);
    uint64_t f = mtl_sub_commit();
    if (f != sub) { static int red; if (!red++) LOG("【红】翻译队列：第 %llu 次提交的 Metal 栅栏是 %llu，栅栏与提交数对不上，游戏等同步会提前 / 推迟放行", (unsigned long long)sub, (unsigned long long)f); }
    snap_tick(sub);
    uint64_t dw = now_ns() - t0;
    atomic_fetch_add(&g_nvn_ns, dw); atomic_fetch_add(&g_sub_wall_ns, dw);
    uint64_t i1, y1; thr_counts(&i1, &y1); uint64_t dc = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - c0, di = i1 - i0;
    atomic_fetch_add(&g_cum_sub_cyc, y1 - y0); atomic_fetch_add(&g_cum_sub_sys_ns, thr_sys_ns() - s0); atomic_fetch_add(&g_cum_sub_wall_ns, dw);
    atomic_fetch_add(&g_sub_cpu_ns, dc); atomic_fetch_add(&g_cum_sub_cpu_ns, dc);
    atomic_fetch_add(&g_sub_instr, di); atomic_fetch_add(&g_cum_sub_instr, di);
}
static void x_run(const xjob *j, uint64_t job) {
    if (j->kind == XJ_SUBMIT) x_submit(j->h, j->n, j->sub);
    else if (j->kind == XJ_PRESENT) { uint64_t tk = mtl_present(j->tex, j->period, j->crop); pthread_mutex_lock(&g_xmu); g_xtk[job % XTK].job = job; g_xtk[job % XTK].tk = tk; pthread_mutex_unlock(&g_xmu); }
    else if (j->kind == XJ_WAIT) {
        nvn_sync_trace_mark("XJ_WAIT", "enter", job, j->wait_fence);
        while (j->wait_fence && !mtl_wait(j->wait_fence, UINT64_MAX)) {}
        nvn_sync_trace_mark("XJ_WAIT", "exit", job, j->wait_fence);
    } else {
        mtl_set_frame(j->frame);
        // The translation thread has the same standing as the game main thread: a time-constraint thread whose declared computation follows its measured per-frame CPU.
        uint64_t pn = (uint64_t)(j->period * 1e9); static uint64_t rt_p;
        if (!g_x_sync && !dm_detclock_enabled()) { if (pn && rt_p != pn) { rt_p = pn; set_time_constraint(&g_rt_xlat, pn); } rt_comp_tick(&g_rt_xlat, pn); }
    }
    x_owned_free(j->owned);
}
static void *x_thread(void *a) {
    (void)a; pthread_setname_np("nvn-translate"); mtl_worker_trace_enter("nvn-translate"); g_x_port = pthread_mach_thread_np(pthread_self());
    pthread_mutex_lock(&g_xmu);
    for (;;) {
        while (g_xq_done == g_xq_in) pthread_cond_wait(&g_xcv, &g_xmu);
        uint64_t job = g_xq_done + 1; xjob j = g_xq[job % XQ];
        pthread_mutex_unlock(&g_xmu);
        nvn_sync_trace_mark("x_thread", "job-enter", job, j.kind);
        x_run(&j, job);
        nvn_sync_trace_mark("x_thread", "job-exit", job, j.kind);
        pthread_mutex_lock(&g_xmu);
        g_xq_done = job; pthread_cond_broadcast(&g_xcv);
    }
    return NULL;
}
static void x_start(void) {
    pthread_once(&g_x_cfg_once, x_config);
    if (g_x_sync) { LOG("[nvn] DM_NVN_SYNC=1：翻译在提交线程上同步做（对照档）"); return; }
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_set_qos_class_np(&at, QOS_CLASS_USER_INTERACTIVE, 0); pthread_attr_setstacksize(&at, 8 << 20);
    if (pthread_create(&g_x_thr, &at, x_thread, NULL)) { LOG("【红】翻译线程起不来，改为同步翻译"); g_x_sync = 1; }
    else LOG("[nvn] Translation thread started: submit and present jobs run in FIFO order (queue capacity %d, value-only async submit %s)", XQ, g_x_async ? "on" : "off");
    pthread_attr_destroy(&at);
}
static void bind_command_fences(const void *handle, uint64_t submit) {
    nvn_cmd_cursor cursor = nvn_cmd_begin(handle); const uint8_t *record; op_hdr header; int next;
    while ((next = nvn_cmd_next(&cursor, &record, &header)) > 0) {
        if (header.op != OP_FENCE_SYNC) continue;
        if (header.size < sizeof(op_hdr) + sizeof(p_fence_sync)) { next = -1; break; }
        p_fence_sync fence; memcpy(&fence, record + sizeof(op_hdr), sizeof fence);
        sync_t *sync = (sync_t *)fence.sync;
        int accepted = sync && sync->magic == MAGIC('S', 'Y', 'N', 'C');
        command_fence_observe(sync, accepted);
        if (accepted) {
            sync_set(sync, submit);
            nvn_sync_trace_mark("nvnCommandBufferFenceSync", "bound-to-submit", submit, (uintptr_t)sync);
        } else LOG("[RED] FenceSync record references an uninitialized sync");
    }
    if (next < 0) LOG("[RED] FenceSync scan rejected a malformed command list");
}
static uint64_t x_push(xjob *j) {   // 返回任务号 | Returns the job number
    static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, x_start);
    pthread_mutex_lock(&g_xmu);
    while (g_xq_in - g_xq_done >= XQ) pthread_cond_wait(&g_xcv, &g_xmu);
    uint64_t job = ++g_xq_in;
    if (j->kind == XJ_SUBMIT) {
        j->sub = atomic_fetch_add(&g_x_subs, 1) + 1;
        for (int i = 0; i < j->n; i++) bind_command_fences((const void *)(uintptr_t)j->h[i], j->sub);
    }
    if (g_x_sync) {   // 当场执行：单线程提交时与旧路径同序 | Run in place: with single-thread submission the order is the same as the old path
        pthread_mutex_unlock(&g_xmu); x_run(j, job); pthread_mutex_lock(&g_xmu);
        g_xq_done = job; pthread_cond_broadcast(&g_xcv);
    } else { g_xq[job % XQ] = *j; pthread_cond_broadcast(&g_xcv); }
    pthread_mutex_unlock(&g_xmu);
    return job;
}
static void x_wait(uint64_t job, const char *waiter) {
    uint64_t done;
    pthread_mutex_lock(&g_xmu); done = g_xq_done; pthread_mutex_unlock(&g_xmu);
    nvn_sync_trace_mark("translation-queue", "wait-enter", job, done);
    int capture_stack = waiter && !strcmp(waiter, "nvnQueueFinish");
    int stack_dumped = 0;
    uint64_t wait_start = now_ns();
    pthread_mutex_lock(&g_xmu);
    while (g_xq_done < job) {
        uint64_t elapsed = now_ns() - wait_start;
        if (capture_stack && !stack_dumped && elapsed >= 1000000000ull) {
            done = g_xq_done;
            pthread_mutex_unlock(&g_xmu);
            mtl_worker_dump_backtraces("nvnQueueFinish-translation", job, done);
            stack_dumped = 1;
            pthread_mutex_lock(&g_xmu);
            continue;
        }
        if (capture_stack && !stack_dumped) {
            uint64_t remain = 1000000000ull - elapsed;
            struct timespec wait = {(time_t)(remain / 1000000000ull), (long)(remain % 1000000000ull)};
            int rc = pthread_cond_timedwait_relative_np(&g_xcv, &g_xmu, &wait);
            if (rc && rc != ETIMEDOUT) pthread_cond_wait(&g_xcv, &g_xmu);
        } else {
            pthread_cond_wait(&g_xcv, &g_xmu);
        }
    }
    done = g_xq_done; pthread_mutex_unlock(&g_xmu);
    nvn_sync_trace_mark("translation-queue", "wait-exit", job, done);
}
static void x_drain_for(const char *waiter) { pthread_mutex_lock(&g_xmu); uint64_t job = g_xq_in; pthread_mutex_unlock(&g_xmu); x_wait(job, waiter); }
static void x_drain(void) { x_drain_for("translation-drain"); }
static uint64_t x_fence(void) { return atomic_load(&g_x_subs); }
static uint64_t x_present_ticket(uint64_t job) {   // 出图任务执行完后换来的出图线程票号（0 = 那次出图被丢弃，不用等） | Present thread ticket obtained after the present job runs (0 = that present was dropped, nothing to wait for)
    x_wait(job, "nvnWindowAcquireTexture");
    pthread_mutex_lock(&g_xmu); uint64_t tk = g_xtk[job % XTK].job == job ? g_xtk[job % XTK].tk : 0; int lost = g_xtk[job % XTK].job != job; pthread_mutex_unlock(&g_xmu);
    if (lost) { static int red; if (!red++) LOG("【红】翻译队列：出图任务 %llu 的票号已被覆盖（票号表 %d 项不够），这次取图不等出图线程", (unsigned long long)job, XTK); }
    return tk;
}
NVN(nvnQueueWaitSync, NVNboolean, NVNqueue *q, const NVNsync *sync) {
    (void)q;
    uint64_t t = nvn_sync_trace_begin("nvnQueueWaitSync", sync, 0, 0);
    const sync_t *s = (const sync_t *)sync;
    if (!s || s->magic != MAGIC('S', 'Y', 'N', 'C') || !__atomic_load_n(&s->fenced, __ATOMIC_ACQUIRE)) {
        LOG("【红】QueueWaitSync 收到未初始化或未围栏的 sync");
        nvn_sync_trace_end("nvnQueueWaitSync", t, "invalid-sync", 0);
        return 0;
    }
    uint64_t fence = __atomic_load_n(&s->fence, __ATOMIC_RELAXED);
    xjob j = {.kind = XJ_WAIT, .wait_fence = fence};
    gfx_enter(); uint64_t job = x_push(&j); gfx_leave();
    nvn_sync_trace_mark("nvnQueueWaitSync", "enqueued", job, fence);
    nvn_sync_trace_end("nvnQueueWaitSync", t, "enqueued", job);
    return 1;
}
NVN(nvnQueueSubmitCommands, void, NVNqueue *q, int n, const NVNcommandHandle *h) {
    uint64_t t = nvn_sync_trace_begin("nvnQueueSubmitCommands", q, 0, n > 0 ? (uint64_t)n : 0);
    int async = x_async_submit_on(), can_async = async ? x_owned_can_async(n, h) : 0;
    xowned *owned = can_async > 0 ? x_owned_build(n, h) : NULL;
    // Recheck the classification produced while flattening the owned copy: the
    // caller's stream may have changed after the allocation-free eligibility scan.
    if (owned && !owned->async_safe) {
        x_owned_free(owned); owned = NULL; can_async = 0;
    }
    if (async && can_async == 0) {
        static _Atomic int said;
        if (!atomic_exchange(&said, 1)) LOG("[nvn] DM_NVN_ASYNC_SUBMIT: a submission contains resource references, GPU work, or non-value state; replaying it synchronously");
    } else if (async && (can_async < 0 || !owned)) {
        static _Atomic int said;
        if (!atomic_exchange(&said, 1)) LOG("[RED] DM_NVN_ASYNC_SUBMIT: command scan or copy failed; replaying this submission synchronously");
    }
    gfx_enter();
    ((queue_t *)q)->submits++;
    xjob j = {.kind = XJ_SUBMIT, .n = n, .h = owned ? owned->handles : (const uint64_t *)h, .owned = owned};
    uint64_t job = x_push(&j);
    gfx_leave();
    nvn_sync_trace_mark("nvnQueueSubmitCommands", owned ? "enqueued-owned-submit" : "enqueued-job-submit", job, j.sub);
    if (!owned) x_wait(job, "nvnQueueSubmitCommands");
    nvn_sync_trace_end("nvnQueueSubmitCommands", t, owned ? "owned" : "translated", job);
}

// 只影响 GPU 状态 / 只在 GPU 上执行的命令：空设备只计数（跳板已计）。
// SetPatchSize、MultiDrawArrays / ElementsIndirectCount、DownsampleTextureView 不在这里：营地 / 野外 / NPC 对话 / 秘境 90 层共约 4.2 万帧调用 0 次，
// 改走未实现桩（调到即报红），免得哪天真被调到时静默漏画。
// Commands that only affect GPU state / only run on the GPU: the null device only counts them (the trampoline already counted).
// SetPatchSize, MultiDrawArrays / ElementsIndirectCount and DownsampleTextureView are not here: across camp / wilderness / NPC dialog / Rift level 90, about 42,000 frames in total, they were called 0 times,
// so they go to unimplemented stubs (red when called), to avoid silently missing draws if they are ever really called.
static void nvn_nop(void) {}
static const char *const g_nops[] = {
    "nvnCommandBufferDispatchComputeIndirect",
    "nvnCommandBufferWaitSync",    // 每帧 1 次。GPU 侧等一个同步对象，不是 CPU 读回（CPU 等 GPU 走 nvnSyncWait，已按栅栏真等）。同步对象只有两种来源： | 1 time per frame. A GPU-side wait on a sync object, not a CPU readback (CPU waits on the GPU via nvnSyncWait, which already truly waits on the fence). Sync objects have only two sources:
                                   // QueueFenceSync 与 WindowAcquireTexture，栅栏值都取「记录时已提交的最大值」，含 WaitSync 的命令缓冲必在其后提交到同一条队列。
                                   // 翻译层只有一条 Metal 队列（游戏各帧与出图都提交到它）：Metal 4 每个编码器开头都设「等队列上此前全部阶段」的屏障，
                                   // 老接口（iOS 18）资源都是跟踪模式、参数块引用的逐个 useResource，读写先后由 Metal 保证——两支都已按序，空跑即正确。
                                   // 前提是只有一条队列：哪天加第二条（如异步计算），这里必须改成真等
                                   // For QueueFenceSync and WindowAcquireTexture, the fence value is "the max already submitted at recording time", and a command buffer containing WaitSync is always submitted after it to the same queue.
                                   // The translation layer has only one Metal queue (all game frames and presents are submitted to it): Metal 4 sets a barrier at the start of each encoder that "waits for all previous stages on the queue",
                                   // and on the legacy API (iOS 18) resources are all tracked and argument block references are useResource one by one, so Metal guarantees read/write order. Both paths are already ordered, so a no-op is correct.
                                   // This assumes a single queue: if a second one is ever added (e.g. async compute), this must become a real wait
    "nvnCommandBufferPushDebugGroupDynamic",
    "nvnCommandBufferPopDebugGroup",
    "nvnCommandBufferInsertDebugMarkerDynamic",
    "nvnCommandBufferWaitEvent",   // 每帧 2 次。等的是同一命令流里更早的 SignalEvent（每帧 4 次）或 CPU 的 EventSignal（只在初始化时 6 次，早已到位）； | 2 times per frame. Waits on an earlier SignalEvent in the same command stream (4 times per frame) or a CPU EventSignal (only 6 times at init, long since reached);
                                   // 单队列按序执行，GPU 不会越过前面的命令，空跑即正确（若等的是其后才发的信号，Switch 真机单队列会卡死，不可能）
                                   // A single queue executes in order and the GPU never passes earlier commands, so a no-op is correct (if it waited on a signal issued later, a single queue on real Switch hardware would deadlock, which cannot happen)
    "nvnWindowFinalize",
};
__attribute__((constructor)) static void nvn_nops_register(void) {
    if (!ot2_nvn_hle_enabled()) return;
    // 空实现在槽表初始化后覆盖未实现桩；名字写错（不在 main 名字表里）启动即报红中止
    // Empty implementations overwrite the unimplemented stubs after the slot table is initialized; a misspelled name (not in main's name table) reports a failure and aborts at startup
    nvn_init_slots();
    for (unsigned k = 0; k < sizeof g_nops / sizeof *g_nops; k++) {
        unsigned i = 0;
        while (i < NVN_NFUNC && strcmp(nvn_names[i], g_nops[k])) i++;
        if (i == NVN_NFUNC) die("NVN 空实现名 %s 不在 main 名字表里", g_nops[k]);
        if (nvn_slot[i].fn != (void *)nvn_unimpl_entry) die("NVN %s 既有实现又列为空实现", g_nops[k]);
        nvn_slot[i].fn = (void *)nvn_nop;
    }
    unsigned nnop = sizeof g_nops / sizeof *g_nops;
    // DM_NVN_FRAMECHK=1 wraps each implemented function with a guest-frame snapshot; it takes precedence over profiling.
    // DM_NVN_FRAMECHK=1 在每个已实现函数外包一层客体栈帧采样；与计时互斥。
    const char *framechk = getenv("DM_NVN_FRAMECHK");
    if (framechk && !strcmp(framechk, "1")) {
        for (unsigned i = 0; i < NVN_NFUNC; i++)
            if (nvn_slot[i].fn != (void *)nvn_unimpl_entry) {
                nvn_real[i] = nvn_slot[i].fn;
                nvn_slot[i].fn = (void *)nvn_framechk_entry;
            }
        LOG("[nvn] DM_NVN_FRAMECHK=1：已包裹所有已实现 NVN 函数");
    } else if (getenv("DM_NVN_PROF")) {
        // DM_NVN_PROF=1: implemented functions except present get a timing wrapper; present includes display pacing.
        for (unsigned i = 0; i < NVN_NFUNC; i++)
            if (nvn_slot[i].fn != (void *)nvn_unimpl_entry && strcmp(nvn_names[i], "nvnQueuePresentTexture")) {
                nvn_real[i] = nvn_slot[i].fn;
                nvn_slot[i].fn = (void *)nvn_prof_entry;
            }
    }
    LOG("[nvn] 空设备：名字 %u，已实现 %u（语义 %u + 空实现 %u），其余 %u 个接报红桩",
        NVN_NFUNC, g_nsem + nnop, g_nsem, nnop, NVN_NFUNC - g_nsem - nnop);
}

// ---------- 窗口 / 出图 ----------
// ---------- Window / present ----------
#define WB(b) ((win_builder_t *)(b))
NVN(nvnWindowBuilderSetDefaults, void, NVNwindowBuilder *b) { NVNdevice *dev = WB(b)->dev; memset(b, 0, sizeof(win_builder_t)); WB(b)->dev = dev; WB(b)->interval = 1; }
NVN(nvnWindowBuilderSetDevice, void, NVNwindowBuilder *b, NVNdevice *d) { WB(b)->dev = d; }
NVN(nvnWindowBuilderSetNativeWindow, void, NVNwindowBuilder *b, NVNnativeWindow w) { WB(b)->native = w; }
NVN(nvnWindowBuilderSetTextures, void, NVNwindowBuilder *b, int n, NVNtexture *const *t) {
    if (n < 0 || n > 4) { LOG("【红】WindowBuilderSetTextures 数量 %d", n); n = n < 0 ? 0 : 4; }
    WB(b)->ntex = n; for (int i = 0; i < n; i++) WB(b)->tex[i] = t[i];
}
NVN(nvnWindowBuilderSetPresentInterval, void, NVNwindowBuilder *b, int v) { WB(b)->interval = v; }
NVN(nvnWindowInitialize, NVNboolean, NVNwindow *w, const NVNwindowBuilder *b) {
    const win_builder_t *s = (const win_builder_t *)b; win_t *o = (win_t *)w;
    memset(o, 0, sizeof *o); o->magic = MAGIC('W', 'I', 'N', 'D'); o->native = s->native; o->ntex = s->ntex; o->interval = s->interval;
    memcpy(o->tex, s->tex, sizeof o->tex);
    LOG("[nvn] WindowInitialize 交换链 %d 张 间隔 %d 首张 %dx%d 格式 %#x", o->ntex, o->interval,
        o->ntex ? (int)CTX(o->tex[0])->d.width : 0, o->ntex ? (int)CTX(o->tex[0])->d.height : 0, o->ntex ? CTX(o->tex[0])->d.format : 0);
    return 1;
}
NVN(nvnWindowSetPresentInterval, void, NVNwindow *w, int v) { if (((win_t *)w)->interval != v) LOG("[nvn] 游戏设出图间隔 %d → %d", ((win_t *)w)->interval, v); ((win_t *)w)->interval = v; }
NVN(nvnWindowGetPresentInterval, int, const NVNwindow *w) { return ((const win_t *)w)->interval; }
NVN(nvnWindowSetCrop, void, NVNwindow *w, int x, int y, int ww, int hh) {
    win_t *o = (win_t *)w; int v[4] = {x, y, ww, hh};
    if (memcmp(o->crop, v, sizeof v)) LOG("[nvn] WindowCrop %d,%d %dx%d", x, y, ww, hh);
    memcpy(o->crop, v, sizeof v);
}
static void trow(uint64_t f, const char *name, double v);
static void sleep_until_ns(uint64_t dl);
static int g_fps_target_opt;
static uint64_t present_period(const win_t *o);
__attribute__((weak)) void dm_main_yield_stats(uint64_t *n, uint64_t *ns) { *n = 0; *ns = 0; }   // 宿主 hle_thread.c 提供真值；图形单测里为 0 | The host's hle_thread.c provides the ground truth; 0 in graphics unit tests
__attribute__((weak)) uint32_t dm_guest_work_qos(unsigned *count) { if (count) *count = 0; return QOS_CLASS_UNSPECIFIED; }
extern uint32_t mtl_present_qos(void);
static uint64_t g_frame;
static uint64_t g_acq_wait_ns, g_pq_wait_ns;   // 取图里节拍等待 / 等出图队列归还的累计，出图时按帧记（一帧内可有多次取图） | Accumulated display-link wait / wait for the present queue to return inside acquire, recorded per frame at present (there can be several acquires within one frame)
uint64_t dm_nvn_frame_count(void) { return g_frame; }
extern uint64_t g_t0_ns;   // 宿主进程起点（main.c；UIMSG 时间戳同基） | Host process start point (main.c; same base as the UIMSG timestamps)
NVN(nvnWindowAcquireTexture, NVNwindowAcquireTextureResult, NVNwindow *w, NVNsync *s, int *idx) {
    win_t *o = (win_t *)w;
    uint64_t trace = nvn_sync_trace_begin("nvnWindowAcquireTexture", s, 0, 0);
    *idx = o->ntex ? o->next++ % o->ntex : 0;
    nvn_sync_trace_mark("nvnWindowAcquireTexture", "selected", (uint64_t)*idx, (uint64_t)o->ntex);
    // Vsync blocks at acquire, not present. DM_FPS_TARGET=30 adds a per-window
    // guest-production deadline; the display link remains at 60 Hz so a late
    // frame can use the next refresh instead of waiting for another 30-Hz slot.
    int deterministic = dm_detclock_enabled();
    uint64_t period = present_period(o);
    uint64_t image_at = *idx < 4 ? o->avail[*idx] : 0;
    uint64_t now = deterministic ? guest_ns() : now_ns();
    uint64_t at = image_at;
    if (!deterministic && g_fps_target_opt && o->acquire_pace > at) at = o->acquire_pace;
    uint64_t wait = at > now ? at - now : 0, pace_begin = now_ns();
    if (!deterministic) {
        static uint64_t rt_period;
        if (period && rt_period != period) { rt_period = period; set_time_constraint(&g_rt_main, period); }
        rt_comp_tick(&g_rt_main, period);
        if (mtl_link_active()) {
            int tick = mtl_link_wait_tick(period ? 2 * period : 33333333ull);
            while (tick && g_fps_target_opt && at > now_ns())
                tick = mtl_link_wait_tick(period ? 2 * period : 33333333ull);
            if (!tick && at > now_ns()) sleep_until_ns(at);
        } else if (wait) sleep_until_ns(at);
        uint64_t paced = now_ns();
        if (g_fps_target_opt && period) {
            uint64_t next = o->acquire_pace ? o->acquire_pace + period : paced + period;
            uint64_t rescue = 1000000000ull / 60;
            if (next < paced + rescue) next = paced + rescue;
            o->acquire_pace = next;
        }
    } else {
        static int pace = -1; static uint64_t step, last;
        if (pace < 0) { const char *e = getenv("DM_DETCLOCK_PACE"), *d = getenv("DM_DETCLOCK"); step = d ? strtoull(d, 0, 0) : 0; pace = e && atoi(e) && step; }
        if (pace) { if (last && now_ns() < last + step) sleep_until_ns(last + step); last = now_ns(); }
    }
    nvn_sync_trace_mark("nvnWindowAcquireTexture", "paced", (uint64_t)*idx, wait);
    g_acq_wait_ns += now_ns() - pace_begin; trow(g_frame, "@late_ms", wait ? (now_ns() - at) / 1e6 : 0);
    // 该张上一次出图还没被出图线程处理完（显示跟不上、落后一整轮交换链）：等它归还，再交给游戏画
    // The previous present of this texture has not yet been processed by the present thread (display cannot keep up, a whole swapchain round behind): wait for it to be returned, then hand it to the game to draw
    uint64_t tk = *idx < 4 ? o->ticket[*idx] : 0;
    if (tk) {
        uint64_t w0 = now_ns();
        nvn_sync_trace_mark("nvnWindowAcquireTexture", "translation-ticket-enter", tk, 0);
        uint64_t rt = x_present_ticket(tk);
        nvn_sync_trace_mark("nvnWindowAcquireTexture", "translation-ticket-exit", tk, rt);
        if (rt) {
            nvn_sync_trace_mark("nvnWindowAcquireTexture", "present-wait-enter", rt, 0);
            mtl_present_wait(rt);
            nvn_sync_trace_mark("nvnWindowAcquireTexture", "present-wait-exit", rt, 0);
        }
        g_pq_wait_ns += now_ns() - w0;
    }
    uint64_t fence = x_fence();
    if (s) sync_set((sync_t *)s, fence);
    nvn_sync_trace_mark("nvnWindowAcquireTexture", "swapchain-fence", fence, s != NULL);
    nvn_sync_trace_end("nvnWindowAcquireTexture", trace, "success", (uint64_t)*idx);
    return NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS;
}

// 帧边界：每次出图打印 / 落盘本帧各 NVN 函数调用次数
// Frame boundary: on each present, print / write to disk the call count of each NVN function for this frame
static uint64_t g_prev[NVN_NFUNC];
static FILE *g_tsv;
static void debug_texture_lifetimes(void) {
    uint64_t initialized = 0, finalized = 0;
    for (unsigned i = 0; i < NVN_NFUNC; i++) {
        if (!strcmp(nvn_names[i], "nvnTextureInitialize")) initialized = atomic_load(&nvn_slot[i].cnt);
        else if (!strcmp(nvn_names[i], "nvnTextureFinalize")) finalized = atomic_load(&nvn_slot[i].cnt);
    }
    LOG("[DEBUG-UE-MEM] texture_initialize_total=%llu texture_finalize_total=%llu",
        (unsigned long long)initialized, (unsigned long long)finalized);
}
static void dump_frame(void) {
    static int inited, nframes = 3, calls = 1;
    if (!inited) {
        inited = 1;
        const char *e = getenv("DM_NVN_FRAMES"); if (e) nframes = atoi(e);
        const char *c = getenv("DM_NVN_TSV_CALLS"); if (c) calls = atoi(c);   // 0 = 只写 @ 计时行（真机拉文件有大小上限，调用计数行占约 2/3） | 0 = write only the @ timing rows (pulling files from a real device has a size limit, and the call-count rows take about 2/3)
        const char *t = getenv("DM_NVN_TSV"); if (t && !(g_tsv = fopen(t, "w"))) LOG("【红】打不开 %s", t);
        if (g_tsv) fprintf(g_tsv, "# kind: nvn-per-frame  name 为 NVN 函数名时值 = 调用次数；@ 开头为计时埋点（ms / 个）\nframe\tname\tvalue\n");
    }
    uint64_t total = 0; unsigned nfn = 0;
    char line[8192]; size_t o = 0; line[0] = 0;
    for (unsigned i = 0; i < NVN_NFUNC; i++) {
        uint64_t c = atomic_load(&nvn_slot[i].cnt), d = c - g_prev[i];
        g_prev[i] = c;
        if (!d) continue;
        total += d; nfn++;
        if (g_tsv && calls) fprintf(g_tsv, "%llu\t%s\t%llu\n", g_frame, nvn_names[i], d);
        if (g_frame <= (uint64_t)nframes && o < sizeof line - 96) o += snprintf(line + o, sizeof line - o, " %s=%llu", nvn_names[i] + 3, d);
    }
    if (g_tsv) fflush(g_tsv);
    if (g_frame <= (uint64_t)nframes) LOG("[nvn] %s %llu：%u 个函数 %llu 次调用 |%s", g_frame ? "帧" : "初始化", g_frame, nfn, total, line);
    else if (g_frame % 300 == 0) LOG("[nvn] 帧 %llu：%u 个函数 %llu 次调用", g_frame, nfn, total);
    g_frame++; cs_dump();
    // 每 300 帧读一次常驻内存，交图形层打内存读数行（mtl_mem_stat，低频封顶）。内存看门狗：常驻超过上限就报红自行退出——只在 Mac 宿主上缺省开（24 GB：宿主内存失控
    // 会把整机拖进内核崩溃，同机别的程序两次如此），或测试时用 DM_MEM_CAP_GB=<整数> 指定；玩家的 iOS 包不设上限（被系统杀之前自己退没有意义，反而多一种闪退）
    // Every 300 frames read resident memory and hand it to the graphics layer to print the memory readout line (mtl_mem_stat, low frequency, capped). Memory watchdog: when resident memory exceeds the cap, log a failure and exit on its own. On by default only on the Mac host (24 GB: runaway host memory
    // drags the whole machine into a kernel panic, which happened twice with other programs on the same machine), or set for tests with DM_MEM_CAP_GB=<integer>; the player's iOS app has no cap (exiting before the system kills it is pointless and only adds another kind of crash)
    if (g_frame % 300 == 0) { task_vm_info_data_t vi; mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
        if (g_flag.dbg) {
            void svc_memory_report(void); void dm_ue_memory_report(void);
            void mtl_res_counts(uint32_t, const char *);
            svc_memory_report(); dm_ue_memory_report();
            mtl_res_counts((uint32_t)g_frame, "memory-observation");
            debug_texture_lifetimes();
            debug_pool_report();
        }
        if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt) == KERN_SUCCESS) { unsigned long long mb = (unsigned long long)(vi.phys_footprint >> 20); unsigned long long ht = 0, hf = 0, hm = 0; int dm_guest_heap_stat(unsigned long long *, unsigned long long *, unsigned long long *); int hok = dm_guest_heap_stat(&ht, &hf, &hm);
            void mtl_mem_stat(unsigned long long, unsigned long long, int, unsigned long long, unsigned long long, unsigned long long); mtl_mem_stat(g_frame, mb, hok, ht, hf, hm);
            static long cap = -1; if (cap < 0) { const char *e = getenv("DM_MEM_CAP_GB"); cap = e ? atol(e) : DM_MEM_CAP_DEFAULT_GB; }
            if (cap > 0 && mb > (unsigned long long)cap * 1024) { LOG("【红】内存看门狗：常驻 %llu MB 超过上限 %ld GB（帧 %llu），自行退出", mb, cap, (unsigned long long)g_frame); _exit(86); } } }
    dm_guest_frame_tick();   // 确定性客体时钟（DM_DETCLOCK，宿主 hle_os.c）：每次出图推进固定步长；未开为空操作 | Deterministic guest clock (DM_DETCLOCK, host hle_os.c): each present advances a fixed step; a no-op when not enabled
}
// ---------- 计时埋点（逐帧行写进 DM_NVN_TSV：frame / @指标 / 值；每 300 帧汇总 p50 / p95 / 最大） ----------
// ---------- Timing instrumentation (per-frame rows written to DM_NVN_TSV: frame / @metric / value; every 300 frames a summary of p50 / p95 / max) ----------
#define TWIN 300
static double g_tw[6][TWIN]; static unsigned g_tn[6];
static double g_pres_iv[TWIN]; static unsigned g_presn;   // 上屏间隔（ms；−1 = 被系统丢弃，0 = 无读数） | Present interval (ms; -1 = dropped by the system, 0 = no reading)
__attribute__((weak)) double dm_brightness_now(void) { return -1; }
__attribute__((weak)) void dm_perf_present(double iv_ms) { (void)iv_ms; }   // 缺省（单测）；宿主 diag.c 的强定义：常开性能记录 perf.txt | Default (unit tests); strong definition in the host's diag.c: always-on performance record perf.txt
uint64_t dm_nvn_sub_cpu_ns(void) { return atomic_load(&g_cum_sub_cpu_ns); }   // 提交（不含出图）累计 CPU 纳秒 | Cumulative CPU nanoseconds of submit (excluding present)
static uint64_t sub_cyc(void) { return atomic_load(&g_cum_sub_cyc); }
extern uint64_t (*g_ub_sub_cpu_ns)(void), (*g_ub_sub_cyc)(void);
__attribute__((constructor)) static void ub_sub_register(void) {
    if (ot2_nvn_hle_enabled()) { g_ub_sub_cpu_ns = dm_nvn_sub_cpu_ns; g_ub_sub_cyc = sub_cyc; }
}   // 同进程交替测量（nvn_mtl.m ub_frame）按相取翻译 CPU / 周期 | In-process alternating measurement (nvn_mtl.m ub_frame) takes translation CPU / cycles per phase
__attribute__((weak)) int dm_thermal_now(void) { return -1; }   // 缺省（Mac）；iOS front_ios.m 覆盖   // 缺省（Mac）；iOS 前端 front_ios.m 的强定义覆盖它 | Default (Mac); overridden by iOS front_ios.m   // default (Mac); the strong definition in the iOS front end front_ios.m overrides it
// 长帧日志的逐帧环（GPU 时间滞后 8 帧才有，所以先存后判）
// Per-frame ring for the long-frame log (GPU time only arrives 8 frames late, so store first and judge later)
#define LFN 16
typedef struct { uint64_t f; double fr, nv, t_s, make_ms, up_mb, up_ms; unsigned pso, lib, up, rup; int ls; } lf_rec;   // ls：这一帧出图时读取画面是否盖着 | ls: whether the loading screen was covering the picture when this frame was presented
static lf_rec g_lf[LFN];
__attribute__((weak)) void dm_longframe_note(const char *what) { LOG("[长帧] %s", what); }   // 缺省（图形单测）；宿主 diag.c 的强定义补上场景上下文并写 perf.txt | Default (graphics unit tests); the strong definition in the host's diag.c adds scene context and writes perf.txt
extern void mtl_create_ns(uint64_t *lib_ns, uint64_t *pso_ns); extern uint64_t mtl_upload_bytes(void); extern void mtl_pkg_stats(uint64_t *uploads, uint64_t *reuploads);
static const char *const g_tname[6] = {"帧时间", "出帧工作", "NVN 提交+出图", "GPU", "翻译层录制期", "翻译层提交期"};
static void tpush(int k, double v) { g_tw[k][g_tn[k]++ % TWIN] = v; }
// 发热归因（iOS DM_HEAT）：每帧 GPU 毫秒另存一圈，取「上次取数以来」的均值 / p95（最多最近 HRN 帧），与计时汇总的 300 帧窗口互不干扰
// Thermal attribution (iOS DM_HEAT): per-frame GPU milliseconds are kept in a separate ring, taking the mean / p95 "since the last read" (at most the last HRN frames), without interfering with the timing summary's 300-frame window
#define HRN 1024
static double g_hr[HRN]; static uint64_t g_hn, g_hn_read;
static int dcmp(const void *a, const void *b);
void nvn_gpu_recent(double *avg, double *p95, unsigned *n) {
    uint64_t hi = g_hn, lo = g_hn_read > hi ? hi : g_hn_read; if (hi - lo > HRN) lo = hi - HRN; g_hn_read = hi;
    unsigned c = (unsigned)(hi - lo); static double v[HRN]; double s = 0;
    for (unsigned i = 0; i < c; i++) { v[i] = g_hr[(lo + i) % HRN]; s += v[i]; }
    qsort(v, c, sizeof *v, dcmp); *n = c; *avg = c ? s / c : -1; *p95 = c ? v[(c * 95) / 100 < c ? (c * 95) / 100 : c - 1] : -1;
}
static int dcmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static void tsummary(uint64_t frame) {
    char line[1024]; size_t o = 0;
    for (int k = 0; k < 6; k++) {
        unsigned n = g_tn[k] < TWIN ? g_tn[k] : TWIN; if (!n) continue;
        double v[TWIN]; memcpy(v, g_tw[k], n * sizeof *v); qsort(v, n, sizeof *v, dcmp);
        o += snprintf(line + o, sizeof line - o, " %s p50 %.2f / p95 %.2f / 最大 %.2f ms（%u 帧）；", g_tname[k], v[n / 2], v[(n * 95) / 100 < n ? (n * 95) / 100 : n - 1], v[n - 1], n);
    }
    LOG("[nvn] 计时 至帧 %llu：%s", frame, line);
    { unsigned n = g_tn[0] < TWIN ? g_tn[0] : TWIN, over = 0; double v[TWIN];   // 帧间隔另起一行（M1 基线）：本窗口 > 16.7 ms 帧数与 p99 | frame interval gets its own line (M1 baseline): number of frames > 16.7 ms in this window and p99
      if (n) { memcpy(v, g_tw[0], n * sizeof *v); qsort(v, n, sizeof *v, dcmp); for (unsigned i = 0; i < n; i++) over += v[i] > 16.7;
        LOG("[nvn] 帧间隔 至帧 %llu：>16.7ms %u / %u 帧，p99 %.2f ms", frame, over, n, v[(n * 99) / 100 < n ? (n * 99) / 100 : n - 1]); } }
    { unsigned n = g_presn < TWIN ? g_presn : TWIN, k = 0, drop = 0, discard = 0; double v[TWIN];   // 上屏：掉帧 = 间隔 > 16.7 × 1.5 ms 或被丢弃 | on-screen present: dropped frame = interval > 16.7 × 1.5 ms or discarded
      for (unsigned i = 0; i < n; i++) { double x = g_pres_iv[i]; if (x < 0) { drop++; discard++; } else if (x > 0) { v[k++] = x; drop += x > 25.0; } }
      task_vm_info_data_t vi; mach_msg_type_number_t vc = TASK_VM_INFO_COUNT; double fp = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &vc) == KERN_SUCCESS ? vi.phys_footprint / 1048576.0 : -1;
      double br = dm_brightness_now();   // footprint / 亮度随上屏行带出：不依赖拍入口观测门（营地局也有） | footprint / brightness are carried on the on-screen present row: does not depend on the tick-entry observation gate (camp runs have it too)
      // 上屏间隔 p5 / p50 / p95：整除的帧率三个数相同（144 Hz 屏 72 帧都是 13.9）；不整除时两档交替（60 帧在 144 Hz 屏上 13.9 / 20.8）
      // Present interval p5 / p50 / p95: with an evenly dividing frame rate all three are equal (72 fps on a 144 Hz screen is 13.9 for all); otherwise two tiers alternate (60 fps on a 144 Hz screen gives 13.9 / 20.8)
      if (k) { qsort(v, k, sizeof *v, dcmp); LOG("[nvn] 上屏 至帧 %llu：%u 帧，掉帧 %u（丢弃 %u），间隔 p5 %.2f / p50 %.2f / p95 %.2f，p99 %.2f ms；footprint %.0f MiB；亮度 %.2f；温控 %d", frame, k + discard, drop, discard,
          v[(k * 5) / 100], v[k / 2], v[(k * 95) / 100 < k ? (k * 95) / 100 : k - 1], v[(k * 99) / 100 < k ? (k * 99) / 100 : k - 1], fp, br, dm_thermal_now()); }
      g_presn = 0; }
    { static uint64_t pi, pc, pd, pf; uint64_t ci = atomic_load(&g_cum_sub_instr), cc = atomic_load(&g_cum_sub_cpu_ns), ps_, dr_; mtl_stats(&ps_, &dr_);   // 翻译层 | translation layer
      if (pf && frame > pf && dr_ > pd) LOG("[nvn] 翻译 至帧 %llu：每次绘制 %.0f 条指令，每帧提交 %.2f M 条 / CPU %.3f ms，每帧绘制 %.0f", frame,
          (double)(ci - pi) / (double)(dr_ - pd), (ci - pi) / 1e6 / (double)(frame - pf), (cc - pc) / 1e6 / (double)(frame - pf), (double)(dr_ - pd) / (double)(frame - pf));
      { static uint64_t py, pk, pw; uint64_t cy = atomic_load(&g_cum_sub_cyc), ck = atomic_load(&g_cum_sub_sys_ns), cw = atomic_load(&g_cum_sub_wall_ns);
        if (pf && frame > pf && ci > pi && cy > py) { double nf = (double)(frame - pf), cyc = (double)(cy - py), cpu = (double)(cc - pc);
          qos_class_t qc = QOS_CLASS_UNSPECIFIED; int rp = 0; pthread_get_qos_class_np(pthread_self(), &qc, &rp);
          uint64_t aw = 0, ag = 0; int an = 0; void mtl_alloc_stats(uint64_t *, uint64_t *, int *); mtl_alloc_stats(&aw, &ag, &an);
          static uint64_t pyn, pyns; uint64_t yn = 0, yns = 0; dm_main_yield_stats(&yn, &yns);
          LOG("[nvn] 翻译细项 至帧 %llu：每帧提交 周期 %.2f M（每条指令 %.2f 周期）、CPU %.3f ms 其中内核态 %.3f ms、墙钟 %.3f ms；平均主频 %.2f GHz（周期 / CPU 时间）；本线程 QoS %#x；分配器池 %d 个、累计等 GPU %llu 次；实时声明计算 %.2f ms；主线程让出 每帧 %.0f 次 / %.3f ms", frame,
              cyc / 1e6 / nf, cyc / (double)(ci - pi), cpu / 1e6 / nf, (double)(ck - pk) / 1e6 / nf, (double)(cw - pw) / 1e6 / nf, cpu > 0 ? cyc / cpu : 0, (unsigned)qc, an, (unsigned long long)aw, g_rt_main.comp_ms, (double)(yn - pyn) / nf, (double)(yns - pyns) / 1e6 / nf); pyn = yn; pyns = yns; }
        if (frame % 300 == 0) { unsigned wn = 0; uint32_t wq = dm_guest_work_qos(&wn); thread_extended_info_data_t xi; mach_msg_type_number_t xc = THREAD_EXTENDED_INFO_COUNT; int okx = thread_info(pthread_mach_thread_np(pthread_self()), THREAD_EXTENDED_INFO, (thread_info_t)&xi, &xc) == KERN_SUCCESS;
            thread_time_constraint_policy_data_t tp; mach_msg_type_number_t tc = THREAD_TIME_CONSTRAINT_POLICY_COUNT; boolean_t def = 0; int rt_live = thread_policy_get(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tp, &tc, &def) == KERN_SUCCESS && !def;   // def = 1：实时策略没在生效（没设上 / 被撤） | def = 1: the real-time policy is not in effect (never set / revoked)
            LOG("[nvn] 线程策略：主线程 实时 计算 %.2f ms / 周期 %.2f ms，实时策略%s，当前优先级 %d（基础 %d，调度类 %d）；工作线程 %u 条 QoS %#x；出图 QoS %#x", g_rt_main.comp_ms, g_rt_main.period_ms, rt_live ? "在生效" : "未生效", okx ? xi.pth_curpri : -1, okx ? xi.pth_priority : -1, okx ? xi.pth_policy : -1, wn, wq, mtl_present_qos());
            if (g_x_port) {   // 翻译线程：声明、实时策略在不在生效、当前 / 基础优先级、QoS（降级看这几项；在不在大核看「翻译细项」行的平均主频） | Translation thread: declaration, whether the real-time policy is in effect, current / base priority, QoS (check these for demotion; for whether it is on a performance core, see the average clock on the "translation detail" line)
                thread_extended_info_data_t yi; mach_msg_type_number_t yc = THREAD_EXTENDED_INFO_COUNT; int oky = thread_info(g_x_port, THREAD_EXTENDED_INFO, (thread_info_t)&yi, &yc) == KERN_SUCCESS;
                thread_time_constraint_policy_data_t yp; mach_msg_type_number_t ytc = THREAD_TIME_CONSTRAINT_POLICY_COUNT; boolean_t ydef = 0; int y_live = thread_policy_get(g_x_port, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&yp, &ytc, &ydef) == KERN_SUCCESS && !ydef;
                qos_class_t yq = QOS_CLASS_UNSPECIFIED; int yr = 0; pthread_get_qos_class_np(g_x_thr, &yq, &yr);
                LOG("[nvn] 线程策略：翻译线程 实时 计算 %.2f ms / 周期 %.2f ms，实时策略%s，当前优先级 %d（基础 %d，调度类 %d）；QoS %#x", g_rt_xlat.comp_ms, g_rt_xlat.period_ms, y_live ? "在生效" : "未生效",
                    oky ? yi.pth_curpri : -1, oky ? yi.pth_priority : -1, oky ? yi.pth_policy : -1, (unsigned)yq); } }
        py = cy; pk = ck; pw = cw; }
      pi = ci; pc = cc; pd = dr_; pf = frame; }
    uint64_t up, re, fa, pr; mtl_pkg_stats(&up, &re); nvn_dirty_stats(&fa, &pr);
    LOG("[nvn] 预排布贴图 首传 %llu 张、池内容变化重传 %llu 次；写保护缺页 %llu 次、宿主写前解保护 %llu 页；漏检 %llu（累计）", up, re, fa, pr, mtl_pkg_miss());
    memset(g_tn, 0, sizeof g_tn);
}
// DM_SLOWFRAME=1（测试开关，真机经日志端口读）：逐帧计时先存近 16 帧环；滞后 8 帧（GPU / 上屏时刻已回）判掉帧，
// 只对掉帧写一行「[slowframe]\t帧号\t@名=值…」进日志，另每 300 帧一行分母。不写逐帧文件：日志 tee 每行 fsync，逐行写会扰动读数
// DM_SLOWFRAME=1 (test switch, read over the log port on a real device): per-frame timings are first stored in a ring of the last 16 frames; dropped frames are judged 8 frames late (GPU / on-screen present times are back by then),
// and only for dropped frames is one line "[slowframe]\t<frame number>\t@<name>=<value>..." written to the log, plus one denominator line every 300 frames. No per-frame file is written: the log tee fsyncs every line, and writing line by line would disturb the readings
#define SRN 16
static struct { uint64_t f; int n; const char *k[64]; double v[64]; } g_sr[SRN];
static int g_slow = -1;
static int slow_on(void) { if (g_slow < 0) g_slow = getenv("DM_SLOWFRAME") != NULL; return g_slow; }
static int frame_rec(void) { return g_tsv || slow_on(); }
static void trow(uint64_t f, const char *name, double v) {
    if (g_tsv) fprintf(g_tsv, "%llu\t%s\t%.3f\n", f, name, v);
    if (slow_on()) { __typeof__(g_sr[0]) *r = &g_sr[f % SRN]; if (r->f != f) { r->f = f; r->n = 0; } if (r->n < 64) { r->k[r->n] = name; r->v[r->n++] = v; } }
}
static double srow(uint64_t f, const char *name, double dflt) {
    __typeof__(g_sr[0]) *r = &g_sr[f % SRN];
    if (r->f == f) for (int i = 0; i < r->n; i++) if (!strcmp(r->k[i], name)) return r->v[i];
    return dflt;
}
// 掉帧口径：上屏间隔 > 16.7×1.5 ms 或 −1；无窗口（无上屏时刻）退回出图调用间隔
// Dropped-frame definition: on-screen present interval > 16.7×1.5 ms or −1; without a window (no on-screen present time) fall back to the present call interval
static void slow_emit(uint64_t f) {
    static uint64_t judged, slow;
    double pm = srow(f, "@presented_ms", 0), fr = srow(f, "@frame_ms", 0), lim = 1000.0 / 60 * 1.5;
    int has = mtl_has_window(), bad = has ? (pm > lim || pm < 0) : fr > lim;
    if (has ? pm != 0 : fr != 0) judged++;
    if (bad) {
        slow++;
        char b[4096]; size_t o = snprintf(b, sizeof b, "[slowframe]\t%llu", f);
        __typeof__(g_sr[0]) *r = &g_sr[f % SRN];
        for (int i = 0; i < r->n && o < sizeof b - 64; i++) o += snprintf(b + o, sizeof b - o, "\t%s=%.3f", r->k[i], r->v[i]);
        double m = 0; for (uint64_t p = f >= 3 ? f - 3 : 0; p < f; p++) { double x = srow(p, "@frame_ms", 0); if (x > m) m = x; }
        snprintf(b + o, sizeof b - o, "\t@prev3_max_frame_ms=%.3f", m);
        fprintf(stderr, "%s\n", b);
    }
    if (f % 300 == 0) fprintf(stderr, "[slowframe]\t#\t至帧 %llu\tjudged=%llu\tslow=%llu\t判据=%s\n", f, judged, slow, has ? "上屏间隔" : "出图调用间隔（无窗口）");
}
// 时间约束（实时）线程的声明：周期 = 出图周期，约束 = 周期，计算 = 这条线程每帧实际要用的 CPU 时间。
// 原先计算量写死 2 ms，而游戏主线程（游戏逻辑 + 录制 + 提交回放）热态每帧约 10 ms——声明与实际差 5 倍：
// 实时线程超出自己声明的计算量会被系统降级处理，性能控制器也按声明定频（系统就是靠这份声明得知帧期限和工作量的）。
// DM_RT_COMP=<毫秒> 固定声明；缺省 auto = 每 120 帧取本线程每帧 CPU 时间的 p90，与已声明值差 > 15% 就重新声明（上限 0.9 × 周期）。
// Declaration for the time-constraint (real-time) thread: period = present period, constraint = period, computation = the CPU time this thread actually needs per frame.
// The computation used to be hard-coded at 2 ms, while the game main thread (game logic + recording + submit replay) takes about 10 ms per frame when hot - a 5× gap between declared and actual:
// a real-time thread that exceeds its declared computation gets demoted by the system, and the performance controller also sets frequency from the declaration (this declaration is how the system learns the frame deadline and the workload).
// DM_RT_COMP=<ms> fixes the declaration; default auto = every 120 frames take the p90 of this thread's per-frame CPU time and re-declare if it differs from the declared value by > 15% (capped at 0.9 × period).
static void set_time_constraint_comp(rt_decl *d, uint64_t period_ns, uint64_t comp_ns) {
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    if (comp_ns < 1000000ull) comp_ns = 1000000ull; if (comp_ns > period_ns * 9 / 10) comp_ns = period_ns * 9 / 10;
    thread_time_constraint_policy_data_t p = {
        .period = (uint32_t)(period_ns * tb.denom / tb.numer), .computation = (uint32_t)(comp_ns * tb.denom / tb.numer),
        .constraint = (uint32_t)(period_ns * tb.denom / tb.numer), .preemptible = 1};
    kern_return_t kr = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (kr == KERN_SUCCESS) { d->comp_ms = comp_ns / 1e6; d->period_ms = period_ns / 1e6; }
    LOG("[nvn] %s时间约束策略（周期 %.3f ms、计算 %.3f ms）%s", d->who, period_ns / 1e6, comp_ns / 1e6, kr == KERN_SUCCESS ? "已设" : "设置失败");
}
static int rt_comp_fixed_ms(void) { static int v = -2; if (v == -2) { const char *e = getenv("DM_RT_COMP"); v = e && *e && strcmp(e, "auto") ? atoi(e) : -1; } return v; }   // −1 = auto
static void set_time_constraint(rt_decl *d, uint64_t period_ns) { int f = rt_comp_fixed_ms(); set_time_constraint_comp(d, period_ns, f > 0 ? (uint64_t)f * 1000000ull : 2000000ull); }   // 首次：固定值，或 auto 的起始值 2 ms | first time: the fixed value, or auto's starting value of 2 ms
// 每帧在取图处调：记本线程自上次以来的 CPU 时间；auto 模式下按 p90 重新声明
// Called every frame at acquire: records this thread's CPU time since the last call; in auto mode re-declares based on p90
static void rt_comp_tick(rt_decl *d, uint64_t period_ns) {   // 在被声明的那条线程上调（读本线程 CPU 时钟） | Call on the thread being declared (reads this thread's CPU clock)
    if (rt_comp_fixed_ms() > 0 || !period_ns || !d->comp_ms) return;
    uint64_t c = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); if (!d->last) { d->last = c; return; }
    d->win[d->n++] = (double)(c - d->last) / 1e6; d->last = c;
    if (d->n < 120) return;
    double v[120]; memcpy(v, d->win, sizeof v); qsort(v, 120, sizeof *v, dcmp); d->n = 0;
    double p90 = v[107], comp = p90 * 1.25, cap = period_ns * 0.9 / 1e6; if (comp > cap) comp = cap; if (comp < 1) comp = 1;
    if (comp > d->comp_ms * 1.15 || comp < d->comp_ms * 0.85) set_time_constraint_comp(d, period_ns, (uint64_t)(comp * 1e6));
}
static void sleep_until_ns(uint64_t dl) {   // 单调时钟上的绝对时刻 | absolute time on the monotonic clock
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    uint64_t now = now_ns(); if (dl <= now) return;
    mach_wait_until(mach_absolute_time() + (dl - now) * tb.denom / tb.numer);
}
// The default remains the established 60-Hz profile. DM_FPS_TARGET=30 is an
// opt-in frame-production target; an explicit DM_PRESENT_HZ always wins.
// The renderer's display link intentionally remains at 60 Hz for late-frame rescue.
static int g_hz = -1, g_display_mode, g_hz_auto;
static int g_fps_target = 60;
void nvn_present_config(int hz, int display_mode) {
    g_hz = hz; g_display_mode = display_mode; g_hz_auto = 0;
    g_fps_target = hz > 0 ? hz : 60; g_fps_target_opt = 0;
}
double front_display_refresh(char *name, size_t n);
static void present_cfg(const win_t *o) {
    if (g_hz >= 0) return;
    int scr = mtl_display_hz();
    const char *e = getenv("DM_PRESENT_HZ"), *target = getenv("DM_FPS_TARGET");
    g_fps_target_opt = !e && target && atoi(target) == 30;
    g_fps_target = g_fps_target_opt ? 30 : 60;
    g_hz = e ? atoi(e) : g_fps_target;
    g_hz_auto = !e && scr > 0;
    if (target && !e && !g_fps_target_opt)
        LOG("[RED] Unsupported DM_FPS_TARGET=%s; only 30 selects the optimized profile, keeping 60 Hz", target);
    if (!g_hz) LOG("[nvn] 【警告】DM_PRESENT_HZ=0：不限帧率，帧节奏非真机，界面逻辑可能偏离（仅供性能剖析，不能用于判据 / 对拍）");
    const char *m = getenv("DM_PRESENT_INTERVAL"); g_display_mode = m ? !strcmp(m, "display") : scr > 0;
    char name[128]; front_display_refresh(name, sizeof name);
    if (g_hz_auto) LOG("[nvn] Present pacing %.2f Hz in %s interval mode (game interval %d; display %s at %.2f Hz, target %d Hz%s)",
        dm_pace_hz(mtl_display_refresh(), g_fps_target), g_display_mode ? "display" : "game", o->interval,
        *name ? name : "main display", mtl_display_refresh(), g_fps_target, g_fps_target_opt ? ", 60 Hz late-frame rescue" : "");
    else LOG("[nvn] Present pacing %d Hz in %s interval mode (game interval %d; %s)", g_hz,
        g_display_mode ? "display" : "game", o->interval,
        e ? "pinned by DM_PRESENT_HZ" : g_fps_target_opt ? "DM_FPS_TARGET=30" : "headless fixed 60 Hz");
}
static uint64_t present_period(const win_t *o) {
    present_cfg(o);
    int itv = g_display_mode ? 1 : o->interval > 0 ? o->interval : 1;
    double hz = g_hz_auto ? dm_pace_hz(mtl_display_refresh(), g_fps_target) : g_hz;
    return hz > 0 ? (uint64_t)(itv * 1e9 / hz) : 0;
}
int (*g_nvn_loadscreen_up)(void);   // 宿主登记：读取画面此刻是否开着（diag.c 订阅界面消息时填；图形单测里为空 = 不设闸） | host registration: whether the loading screen is up right now (filled in when diag.c subscribes to UI messages; null in graphics unit tests = no gate)
NVN(nvnQueuePresentTexture, void, NVNqueue *q, NVNwindow *w, int idx) {
    uint64_t trace = nvn_sync_trace_begin("nvnQueuePresentTexture", w, idx >= 0 ? (uint64_t)idx : 0, 0);
    uint64_t job_id = 0, source_serial = 0;
    (void)q; win_t *o = (win_t *)w; o->presents++;
    static uint64_t prev_in, prev_out, prev_pass, prev_draw;
    // 第一次进局的读取画面：后台管线预热没跑完就在这里等它（读取画面多停一会儿），进局后不在提交线程现编管线。预热早已完成时一次判断即过
    // Loading screen on first entering a run: if the background pipeline warm-up has not finished, wait for it here (the loading screen stays a bit longer), so that after entering the run no pipelines are compiled on the fly on the submit thread. When warm-up finished long ago this passes with a single check
    { static int gate;
      if (!gate && g_nvn_loadscreen_up && g_nvn_loadscreen_up()) { gate = 1; int ms = mtl_warm_wait(15000); if (ms) LOG("[nvn] 进局读取画面等管线预热 %d ms", ms); } }
    present_cfg(o);
    gfx_enter();
    uint64_t t0 = now_ns();
    if (idx >= 0 && idx < o->ntex && idx < 4) {   // 只入队，立即返回；ticket 存翻译队列的任务号 | Enqueue only and return at once; ticket holds the translation queue's job number
        xjob j = {XJ_PRESENT, 0, NULL, snap_tex(o->tex[idx]), present_period(o) / 1e9}; memcpy(j.crop, o->crop, sizeof j.crop);
        source_serial = j.tex ? j.tex->serial : 0;
        job_id = x_push(&j);
        o->ticket[idx] = job_id;
        nvn_sync_trace_mark("nvnQueuePresentTexture", "enqueued", job_id, source_serial);
    }
    gfx_leave();
    atomic_fetch_add(&g_nvn_ns, now_ns() - t0);
    uint64_t f = g_frame, ps, dr; mtl_stats(&ps, &dr);
    if (nvn_real[0] || nvn_real[1]) {   // DM_NVN_PROF：录制期 = 除提交外全部已实现函数耗时；提交期 = QueueSubmitCommands | DM_NVN_PROF: record phase = time of all implemented functions except submit; submit phase = QueueSubmitCommands
        static unsigned isub = ~0u; static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
        if (isub == ~0u) for (isub = 0; isub < NVN_NFUNC && strcmp(nvn_names[isub], "nvnQueueSubmitCommands"); isub++) {}
        uint64_t rec = 0, sub = 0;
        static uint64_t acc[NVN_NFUNC];
        for (unsigned i = 0; i < NVN_NFUNC; i++) { uint64_t t = atomic_exchange(&nvn_prof_ticks[i], 0); acc[i] += t; if (i == isub) sub = t; else rec += t; }
        if ((g_frame + 1) % TWIN == 0) {   // 每 300 帧列出耗时最多的 5 个函数 | every 300 frames list the 5 most time-consuming functions
            char line[1024]; size_t o = 0;
            for (int k = 0; k < 5; k++) { unsigned best = 0; for (unsigned i = 1; i < NVN_NFUNC; i++) if (acc[i] > acc[best]) best = i;
                if (!acc[best]) break; o += snprintf(line + o, sizeof line - o, " %s %.2f ms；", nvn_names[best] + 3, acc[best] * tb.numer / tb.denom / 1e6); acc[best] = 0; }
            LOG("[nvn] 翻译层耗时前 5（近 300 帧合计）：%s", line); memset(acc, 0, sizeof acc);
        }
        trow(g_frame, "@rec_ms", rec * tb.numer / tb.denom / 1e6); trow(g_frame, "@submit_ms", sub * tb.numer / tb.denom / 1e6);
        tpush(4, rec * tb.numer / tb.denom / 1e6); tpush(5, sub * tb.numer / tb.denom / 1e6);
    }
    if (prev_in) {
        double fr = (t0 - prev_in) / 1e6, wk = (t0 - prev_out) / 1e6, nv = atomic_exchange(&g_nvn_ns, 0) / 1e6;
        tpush(0, fr); tpush(1, wk); tpush(2, nv);
        trow(f, "@frame_ms", fr); trow(f, "@work_ms", wk); trow(f, "@nvn_ms", nv);
        // 慢帧归因（只在开 DM_NVN_TSV 时取）：本帧出图线程 CPU 时间（换线程记 −1）、进程全部线程 CPU、取图等待按帧累计、出图调用时刻（与 GPU / 上屏时刻同基：进程起点 ms）
        // Slow-frame attribution (taken only when DM_NVN_TSV is on): this frame's present-thread CPU time (−1 if the thread changed), CPU of all threads in the process, acquire wait accumulated per frame, present call time (same base as the GPU / on-screen present times: ms since process start)
        trow(f, "@wait_ms", g_acq_wait_ns / 1e6); trow(f, "@pq_wait_ms", g_pq_wait_ns / 1e6);
        if (frame_rec()) {
            static pthread_t pth; static uint64_t pcpu, pproc;
            uint64_t c = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); pthread_t th = pthread_self();
            trow(f, "@cpu_ms", pcpu && pthread_equal(th, pth) ? (c - pcpu) / 1e6 : -1); pth = th; pcpu = c;
            struct rusage ru; getrusage(RUSAGE_SELF, &ru);
            uint64_t pc = (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000000ull + (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1000ull;
            if (pproc) trow(f, "@proc_cpu_ms", (pc - pproc) / 1e6); pproc = pc;
            trow(f, "@call_ms", (t0 - g_t0_ns) / 1e6);
        }
        trow(f, "@passes", (double)(ps - prev_pass)); trow(f, "@draws", (double)(dr - prev_draw));
        static uint64_t pl, pst, pf; uint64_t l, st, fu; mtl_bw(&l, &st, &fu);
        trow(f, "@rt_load_mb", (l - pl) / 1048576.0); trow(f, "@rt_store_mb", (st - pst) / 1048576.0); trow(f, "@pass_full_rw", (double)(fu - pf));
        pl = l; pst = st; pf = fu;
        static uint64_t pae, par; uint64_t ae_, ar_; mtl_args_stats(&ae_, &ar_);
        trow(f, "@args_enc", (double)(ae_ - pae)); trow(f, "@args_reuse", (double)(ar_ - par)); pae = ae_; par = ar_;
        static uint64_t puc, pus; uint64_t uc_, us_; mtl_use_stats(&uc_, &us_);
        static uint64_t pdo; uint64_t do_ = mtl_ds_omit(); trow(f, "@ds_omit", (double)(do_ - pdo)); pdo = do_;
        trow(f, "@use_call", (double)(uc_ - puc)); trow(f, "@use_skip", (double)(us_ - pus)); puc = uc_; pus = us_;
        static uint64_t pfa, pre_; uint64_t fa_, pr_, up_, re_; nvn_dirty_stats(&fa_, &pr_); mtl_pkg_stats(&up_, &re_);
        trow(f, "@faults", (double)(fa_ - pfa)); trow(f, "@reuploads", (double)(re_ - pre_)); pfa = fa_; pre_ = re_;
        static uint64_t pmc, pmp, pmn; uint64_t mc_, mpg_, mn_; nvn_dirty_mp_stats(&mc_, &mpg_, &mn_);
        trow(f, "@mprotect_calls", (double)(mc_ - pmc)); trow(f, "@mprotect_pages", (double)(mpg_ - pmp)); trow(f, "@mprotect_ms", (mn_ - pmn) / 1e6); pmc = mc_; pmp = mpg_; pmn = mn_;
        double up_ms = mtl_upload_ns_take() / 1e6; trow(f, "@upload_ms", up_ms);
        trow(f, "@upload_gpu_ms", mtl_upload_gpu_ns_take() / 1e6);
        // 分账：本帧提交线程同步创建数 + 与 UIMSG 同一时钟的时刻（离线按读取画面区间把帧分成 前端 / 读取 / 局内）
        // Accounting: number of synchronous creations on the submit thread this frame + a timestamp on the same clock as UIMSG (offline, frames are split into front end / loading / in-run by the loading screen intervals)
        static uint64_t plib, ppso; uint64_t lib_, pso_; mtl_create_stats(&lib_, &pso_);
        trow(f, "@lib_new", (double)(lib_ - plib)); trow(f, "@pso_new", (double)(pso_ - ppso));
        {   // 长帧日志：本帧各项先记进环，等 8 帧后 GPU 时间到了再决定打不打（见下） | long-frame log: this frame's items are first recorded into the ring; whether to print is decided 8 frames later, once the GPU time has arrived (see below)
            static uint64_t plns, ppns, pup, prup, pub; uint64_t lns, pns, up, rup, ub; mtl_create_ns(&lns, &pns); mtl_pkg_stats(&up, &rup); ub = mtl_upload_bytes();
            lf_rec *r = &g_lf[f % LFN]; r->f = f; r->fr = fr; r->nv = nv; r->ls = g_nvn_loadscreen_up ? g_nvn_loadscreen_up() : 0; r->t_s = (now_ns() - g_t0_ns) / 1e9; r->pso = (unsigned)(pso_ - ppso); r->lib = (unsigned)(lib_ - plib);
            r->make_ms = ((lns - plns) + (pns - ppns)) / 1e6; r->up = (unsigned)(up - pup); r->rup = (unsigned)(rup - prup); r->up_mb = (ub - pub) / 1048576.0; r->up_ms = up_ms;
            plns = lns; ppns = pns; pup = up; prup = rup; pub = ub;
        }
        plib = lib_; ppso = pso_;
        trow(f, "@t_s", (now_ns() - g_t0_ns) / 1e9);
        trow(f, "@drawable_ms", mtl_drawable_ns_take() / 1e6);
        trow(f, "@sub_wall_ms", atomic_exchange(&g_sub_wall_ns, 0) / 1e6); trow(f, "@sub_cpu_ms", atomic_exchange(&g_sub_cpu_ns, 0) / 1e6); trow(f, "@sub_instr", (double)atomic_exchange(&g_sub_instr, 0));
    } else atomic_store(&g_nvn_ns, 0);
    g_acq_wait_ns = g_pq_wait_ns = 0;
    if (f >= 8) { double g = mtl_gpu_ms(f - 8); if (g >= 0) { tpush(3, g); trow(f - 8, "@gpu_ms", g); g_hr[g_hn++ % HRN] = g; }   // GPU 时间滞后 8 帧取（已完成） | GPU time is taken 8 frames late (already completed)
        { lf_rec *r = &g_lf[(f - 8) % LFN];   // 长帧日志（缺省开，DM_LONGFRAME=0 关）：整帧 > 20 ms 或 GPU > 16.7 ms、且明显高于近况，才打一行 | long-frame log (on by default, DM_LONGFRAME=0 turns it off): a line is printed only when the whole frame > 20 ms or GPU > 16.7 ms, and it is clearly above recent conditions
          static int on = -1; if (on < 0) { const char *e = getenv("DM_LONGFRAME"); on = !(e && !strcmp(e, "0")); }
          // 「长」是相对近况说的：稳定跑在 30 帧（菜单 / 无窗口宿主）或持续过载时每帧都 > 20 ms，那不是长帧，不刷屏——要比近 16 帧的滑动均值高出四成才算
          // "Long" is relative to recent conditions: when running steadily at 30 fps (menus / windowless host) or under sustained overload, every frame is > 20 ms; those are not long frames and must not flood the log - a frame has to be 40% above the sliding mean of the last 16 frames to count
          static double ef = 16.7, eg = 8; int lf = r->fr > 20.0 && r->fr > 1.4 * ef, lg = g > 16.7 && g > 1.3 * eg;
          if (r->f == f - 8) { ef += ((r->fr < 3 * ef ? r->fr : 3 * ef) - ef) / 16; eg += ((g < 3 * eg ? g : 3 * eg) - eg) / 16; }
          if (on && r->f == f - 8 && f - 8 > 0 && (lf || lg)) { char b[512];
              snprintf(b, sizeof b, "帧 %llu（%.2f s）整帧 %.1f ms，提交+出图 %.1f ms，GPU %.1f ms；新建管线 %u 条 + 着色器库 %u 个共 %.1f ms；上传贴图 首传 %u 张 + 重传 %u 次 %.1f MB / %.1f ms",
                       (unsigned long long)r->f, r->t_s, r->fr, r->nv, g, r->pso, r->lib, r->make_ms, r->up, r->rup, r->up_mb, r->up_ms);
              // 可见性：长帧「晚出来」的那段时间屏幕上停着的是上一帧；上一帧若是读取画面（或本帧自己就是），玩家看到的只是读取画面多停了一下，没有运动被打断
              // Visibility: during the time a long frame "comes out late", what stays on screen is the previous frame; if the previous frame was a loading screen (or this frame itself is one), all the player sees is the loading screen staying a bit longer, with no motion interrupted
              const lf_rec *pv = &g_lf[(f - 9) % LFN]; int hidden = r->ls || (f >= 9 && pv->f == f - 9 && pv->ls);
              if (hidden) strlcat(b, "；接读取画面，不可见", sizeof b);
              dm_longframe_note(b); } }
        uint64_t g0, g1; if (frame_rec() && mtl_gpu_span(f - 8, &g0, &g1)) { trow(f - 8, "@gpu_beg_ms", (g0 - g_t0_ns) / 1e6); trow(f - 8, "@gpu_end_ms", (g1 - g_t0_ns) / 1e6); } }
    prev_in = t0; prev_pass = ps; prev_draw = dr;
    dump_frame();
    if (g_frame % TWIN == 0) tsummary(g_frame);
    { static uint64_t pc, py, pf; uint64_t i_, y_, c_ = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); thr_counts(&i_, &y_);   // 主线程（游戏线程）的每帧 CPU 与平均主频：与「翻译细项」行的翻译线程对照，分「整机降频」还是「翻译线程被放小核」 | Per-frame CPU and average clock of the main (game) thread: compared with the translation thread on the "translation detail" line, to tell "whole-chip downclocking" from "translation thread placed on an efficiency core"
      if (g_frame % TWIN == 0) { if (pf && g_frame > pf && c_ > pc) LOG("[nvn] 主线程 至帧 %llu：每帧 CPU %.2f ms，平均主频 %.2f GHz（周期 / CPU 时间）", g_frame, (c_ - pc) / 1e6 / (double)(g_frame - pf), (double)(y_ - py) / (double)(c_ - pc)); pc = c_; py = y_; pf = g_frame; } }
    { xjob j = {XJ_FRAME}; j.frame = g_frame; j.period = present_period(o) / 1e9; x_push(&j); }   // 帧号随队列生效（见翻译队列说明） | The frame number takes effect in queue order (see the translation queue notes)
    // 真机语义：出图只入队、立即返回；本帧显示时刻按节拍器排，该贴图到「显示时刻 + 一个周期」才可再获取（阻塞在 AcquireTexture）
    // Real-device semantics: present only enqueues and returns immediately; this frame's display time is scheduled by the pacer, and the texture can be acquired again only at "display time + one period" (blocking in AcquireTexture)
    uint64_t period = present_period(o), now = dm_detclock_enabled() ? guest_ns() : now_ns();
    nvn_pacer pc = {o->pace};
    uint64_t slot = now + nvn_pace(&pc, now, period);
    o->pace = pc.target;
    if (idx >= 0 && idx < 4) o->avail[idx] = period ? slot + period : 0;
    static uint64_t prev_slot; if (prev_slot && period) trow(f, "@display_ms", (slot - prev_slot) / 1e6); prev_slot = slot;   // 屏幕上相邻两帧的显示间隔（掉帧看这个） | display interval between two adjacent frames on screen (this is the one to look at for dropped frames)
    // 实际呈现间隔（窗口模式）：滞后 8 次出图取（呈现回调已到），第 n 次与第 n−1 次之差；−1 = 被丢弃
    // Actual presentation interval (windowed mode): taken 8 presents late (the presented callback has arrived by then), as the difference between the n-th and the (n−1)-th; −1 = discarded
    if (o->presents > 9) { uint64_t n = o->presents - 8; double a_ = mtl_presented_time(n), b_ = mtl_presented_time(n - 1);
        if (a_ < 0) trow(f - 8, "@presented_ms", -1); else if (a_ > 0 && b_ > 0) trow(f - 8, "@presented_ms", (a_ - b_) * 1e3);
        g_pres_iv[g_presn++ % TWIN] = a_ < 0 ? -1 : (a_ > 0 && b_ > 0 ? (a_ - b_) * 1e3 : 0);
        { double iv_ = a_ < 0 ? -1 : (a_ > 0 && b_ > 0 ? (a_ - b_) * 1e3 : 0); mtl_ub_present(iv_); }   // 同进程交替测量（DM_NVN_UB）按相统计上屏间隔；没开时只是一次原子读 | same-process alternating measurement (DM_NVN_UB) tallies on-screen present intervals per phase; when off it is just one atomic read
        dm_perf_present(a_ < 0 ? -1 : (a_ > 0 && b_ > 0 ? (a_ - b_) * 1e3 : 0));   // 上屏间隔另存一圈，tsummary 每 300 帧报掉帧（M1 判据） | on-screen present intervals are also kept in a separate ring; tsummary reports dropped frames every 300 frames (M1 criterion)
        if (a_ > 0) trow(f - 8, "@pres_at_ms", a_ * 1e3 - g_t0_ns / 1e6); }   // 上屏时刻（进程起点 ms；presentedTime 与 mach_absolute_time 同基） | on-screen present time (ms since process start; presentedTime shares a time base with mach_absolute_time)
    if (f >= 8 && slow_on()) slow_emit(f - 8);
    prev_out = now_ns();
    nvn_sync_trace_end("nvnQueuePresentTexture", trace, job_id ? "enqueued" : "invalid-index", source_serial);
}
