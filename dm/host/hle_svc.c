// Horizon kernel system calls (triggered by the SDK runtime once the SDK is loaded). Only what the P1 boot chain needs is implemented: memory layout + heap + query + debug output + timing.
// Register convention: inputs w1.. / outputs w0=Result, x1=value (GetInfo / SetHeapSize), consistent with the public Horizon ABI.
#include "dm.h"
#include <sys/mman.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mount.h>
#include <TargetConditionals.h>
#include <sched.h>
#include <time.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <mach/mach.h>

// Reserve one whole block of guest address space, partitioned the Horizon way (address values are the real addresses returned by the host's mmap).
// It only takes address space, not memory.
// Size 5 GB: the game needs the first 1 GB (alias region, stacks) + one whole heap block (application memory pool of 3285 MiB, see APP_POOL below),
// about 4.2 GB in total; on iOS without the "extended virtual addressing" entitlement a single reservation can be at most 6 GB
// (read on a real device: 6 GB succeeds, 7 GB fails), so it cannot be made any wider --
// with an 8 GB reservation, builds from developer accounts that cannot sign that entitlement (free accounts) would exit at this step.
#define RESERVE DM_GAME_MEM_RESERVE   // SMBW: the heap needs only 1.47 GB, so the block stays at 5 GB (the total proven on a real device; a single 6 GB block can be reserved, but Metal etc. still need address space)
static uint8_t *g_as;              // ASLR region base = the whole block
static uint8_t *g_heap; static size_t g_heap_cur, g_heap_cap;
static _Atomic size_t g_heap_file_peak;   // greatest host-page extent ever exposed
static _Atomic int g_heap_file;
// The address range lies entirely within the currently opened (readable and writable) part of the guest heap: such reads need no kernel trap to check, memcpy directly (used where guest memory is read every tick, such as diag.c tk_rd)
int dm_guest_heap_readable(uint64_t a, size_t n) { uint64_t b = (uint64_t)(uintptr_t)g_heap; size_t cur = g_heap_cur; return g_heap && a >= b && n <= cur && a - b <= cur - n; }
static uint8_t *g_alias; static size_t g_alias_cap;
static _Atomic uint64_t *g_alias_bits;   // alias region page bitmap (alias_pages)
static uint8_t *g_stack; static size_t g_stack_cap;
// The address lies in the guest address block (every guest thread stack is here: the game's own heap or the stack region); the big-stack entry (hle_bigstack.c) uses it to decide whether to switch stacks
int dm_guest_as_contains(uintptr_t a) { uintptr_t b = (uintptr_t)g_as; return g_as && a >= b && a - b < RESERVE; }

// Based on nxnative's guest-file mapping (upstream/main 42323ea, MIT).
// Only the heap is file-backed here. Separately mapped sparse files remain one
// contiguous guest range; stacks and aliases keep their anonymous backing.
// No range is punched or locked: shrinking only closes access, and regrowth
// explicitly clears bytes that were exposed before.
#define HEAP_FILE_MAX 1024
#define HEAP_FILE_CHUNK_MIN ((size_t)64 << 20)
#define HEAP_FILE_CHUNK_MAX ((size_t)1 << 30)
static int g_heap_files[HEAP_FILE_MAX];
static int g_heap_file_n;
static size_t g_heap_file_chunk;
static uint64_t g_heap_file_min_free;
static _Atomic uint64_t g_heap_file_allocated, g_heap_file_dirty, g_heap_file_free;
static _Atomic uint64_t g_heap_file_read, g_heap_file_written, g_heap_file_pageins, g_heap_file_external;
int proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer);   // libproc.h is absent from the iOS SDK

static uint64_t heap_file_env_size(const char *name, uint64_t fallback, uint64_t min, uint64_t max) {
    const char *s = getenv(name);
    if (!s || !*s) return fallback;
    errno = 0; char *end = NULL; unsigned long long raw = strtoull(s, &end, 0); unsigned shift = 0;
    if (end && (*end == 'K' || *end == 'k')) { shift = 10; end++; }
    else if (end && (*end == 'M' || *end == 'm')) { shift = 20; end++; }
    else if (end && (*end == 'G' || *end == 'g')) { shift = 30; end++; }
    if (errno || !end || *end || raw > (UINT64_MAX >> shift))
        die("%s=%s is not a byte size (use bytes or a whole K, M, or G value)", name, s);
    uint64_t value = (uint64_t)raw << shift;
    if (value < min || value > max || (value && (value & ((1u << 20) - 1))))
        die("%s=%s must be between %llu and %llu MiB in whole MiB units", name, s,
            (unsigned long long)(min >> 20), (unsigned long long)(max >> 20));
    return value;
}

#if TARGET_OS_IPHONE
static int heap_file_protection_ok(int fd, char *why, size_t nwhy) {
    int before = fcntl(fd, F_GETPROTECTIONCLASS), after = before, err = 0;
    if (before != 3 && before != 4) {
#ifdef F_SETPROTECTIONCLASS
        if (fcntl(fd, F_SETPROTECTIONCLASS, 3)) err = errno;
        after = fcntl(fd, F_GETPROTECTIONCLASS);
#else
        err = ENOTSUP;
#endif
    }
    if (after == 3 || after == 4) return 1;
    snprintf(why, nwhy, "protection class %d cannot be made lock-safe (now %d, errno %d)", before, after, err);
    return 0;
}
#endif

static void heap_files_restore_anonymous(int made) {
    for (int i = 0; i < made; i++) {
        if (g_heap_files[i] >= 0) close(g_heap_files[i]);
        g_heap_files[i] = -1;
    }
    g_heap_file_n = 0; g_heap_file_chunk = 0; g_heap_file_min_free = 0;
    atomic_store(&g_heap_file, 0); atomic_store(&g_heap_file_peak, 0);
    atomic_store(&g_heap_file_allocated, 0); atomic_store(&g_heap_file_dirty, 0);
    atomic_store(&g_heap_file_free, 0); atomic_store(&g_heap_file_read, 0);
    atomic_store(&g_heap_file_written, 0); atomic_store(&g_heap_file_pageins, 0);
    atomic_store(&g_heap_file_external, 0);
    if (mmap(g_heap, g_heap_cap, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != g_heap)
        die("cannot restore anonymous guest heap after file-backing failure (errno %d)", errno);
}

static uint64_t heap_file_dirty_bytes(unsigned char *vec, size_t page, size_t peak) {
    if (!peak) return 0;
    size_t span = (peak + page - 1) & ~(page - 1);
    if (mincore(g_heap, span, (char *)vec)) return UINT64_MAX;
    uint64_t pages = 0;
    for (size_t i = 0; i < span / page; i++) pages += !!(vec[i] & MINCORE_MODIFIED);
    return pages * page;
}

enum heap_file_guard_action {
    HEAP_FILE_GUARD_CONTINUE,
    HEAP_FILE_GUARD_REFRESH_DIRTY,
    HEAP_FILE_GUARD_STOP_LOW_SPACE,
    HEAP_FILE_GUARD_STOP_ERROR,
};

// A stale dirty count is safe only while even the whole exposed file range fits
// above the margin. A fresh count also covers bytes exposed during its mincore
// pass conservatively, because those bytes may already have been written.
static enum heap_file_guard_action heap_file_guard_decide(
        uint64_t free_bytes, uint64_t dirty, size_t sampled_peak, size_t exposed_peak,
        uint64_t margin, int dirty_fresh, int failed) {
    if (failed) return HEAP_FILE_GUARD_STOP_ERROR;
    if (!margin) return HEAP_FILE_GUARD_CONTINUE;
    if (free_bytes < margin) return HEAP_FILE_GUARD_STOP_LOW_SPACE;
    uint64_t possible_dirty = dirty;
    if (!dirty_fresh) {
        possible_dirty = exposed_peak;
    } else if (exposed_peak > sampled_peak) {
        uint64_t growth = exposed_peak - sampled_peak;
        possible_dirty = dirty > UINT64_MAX - growth ? UINT64_MAX : dirty + growth;
    }
    if (possible_dirty <= free_bytes - margin) return HEAP_FILE_GUARD_CONTINUE;
    return dirty_fresh ? HEAP_FILE_GUARD_STOP_LOW_SPACE : HEAP_FILE_GUARD_REFRESH_DIRTY;
}

static void heap_file_stop(const char *why) {
    dm_host_shutdown(why);
    pthread_exit(NULL);  // Another thread may already be shutting the host down.
}

static void *heap_file_watch(void *unused) {
    (void)unused;
    const double G = 1073741824.0; const size_t page = (size_t)getpagesize();
    unsigned char *vec = malloc((g_heap_cap + page - 1) / page);
    if (!vec && g_heap_file_min_free) {
        LOG("[RED] [mem] guest heap file: cannot allocate the disk-margin page map; stopping safely");
        heap_file_stop("guest heap disk guard failure");
    }
    uint64_t dirty = 0; size_t sampled_peak = 0;
    for (unsigned sec = 1;; sec++) {
        sleep(1);
        struct statfs fs; memset(&fs, 0, sizeof fs);
        int fs_error = fstatfs(g_heap_files[0], &fs), saved_errno = errno;
        uint64_t free_bytes = !fs_error && fs.f_bavail > 0 ? (uint64_t)fs.f_bavail * (uint64_t)fs.f_bsize : 0;
        atomic_store(&g_heap_file_free, free_bytes);
        size_t exposed_peak = atomic_load(&g_heap_file_peak);
        int sample_due = sec == 1 || sec % 10 == 1;
        enum heap_file_guard_action guard = heap_file_guard_decide(
            free_bytes, dirty, sampled_peak, exposed_peak, g_heap_file_min_free, 0, fs_error);
        if (guard == HEAP_FILE_GUARD_STOP_ERROR) {
            LOG("[RED] [mem] guest heap file: cannot read free disk space (errno %d); stopping safely", saved_errno);
            heap_file_stop("guest heap disk guard failure");
        }
        if (guard != HEAP_FILE_GUARD_STOP_LOW_SPACE &&
            (sample_due || guard == HEAP_FILE_GUARD_REFRESH_DIRTY)) {
            if (!vec) {
                LOG("[RED] [mem] guest heap file: cannot refresh dirty pages near the disk margin; stopping safely");
                heap_file_stop("guest heap disk guard failure");
            }
            sampled_peak = exposed_peak;
            dirty = heap_file_dirty_bytes(vec, page, sampled_peak);
            guard = heap_file_guard_decide(
                free_bytes, dirty, sampled_peak, exposed_peak, g_heap_file_min_free, 1, dirty == UINT64_MAX);
            if (guard == HEAP_FILE_GUARD_STOP_ERROR) {
                LOG("[RED] [mem] guest heap file: cannot count dirty pages (errno %d); stopping safely", errno);
                heap_file_stop("guest heap disk guard failure");
            }
            atomic_store(&g_heap_file_dirty, dirty);
            exposed_peak = atomic_load(&g_heap_file_peak);
            guard = heap_file_guard_decide(
                free_bytes, dirty, sampled_peak, exposed_peak, g_heap_file_min_free, 1, 0);
        }
        if (guard == HEAP_FILE_GUARD_STOP_LOW_SPACE) {
            if (free_bytes < g_heap_file_min_free) {
                LOG("[RED] [mem] guest heap file: %.2f GiB free is below the %.2f GiB safety margin; stopping safely",
                    free_bytes / G, g_heap_file_min_free / G);
            } else {
                uint64_t guarded_dirty = dirty;
                if (exposed_peak > sampled_peak) {
                    uint64_t growth = exposed_peak - sampled_peak;
                    guarded_dirty = dirty > UINT64_MAX - growth ? UINT64_MAX : dirty + growth;
                }
                LOG("[RED] [mem] guest heap file: %.2f GiB free, with up to %.2f GiB dirty or newly exposed, leaves less than the %.2f GiB safety margin; stopping safely",
                    free_bytes / G, guarded_dirty / G, g_heap_file_min_free / G);
            }
            heap_file_stop("guest heap disk safety margin");
        }
        if (sec % 10) continue;
        uint64_t allocated = 0;
        for (int i = 0; i < g_heap_file_n; i++) {
            struct stat st;
            if (fstat(g_heap_files[i], &st)) {
                LOG("[RED] [mem] guest heap file: cannot read file %d allocation (errno %d); stopping safely", i, errno);
                heap_file_stop("guest heap disk guard failure");
            }
            allocated += (uint64_t)st.st_blocks * 512;
        }
        struct rusage_info_v4 ru; memset(&ru, 0, sizeof ru);
        int have_ru = !proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&ru);
        task_vm_info_data_t vi; memset(&vi, 0, sizeof vi); mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        (void)task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &count);
        atomic_store(&g_heap_file_allocated, allocated);
        atomic_store(&g_heap_file_read, have_ru ? ru.ri_diskio_bytesread : 0);
        atomic_store(&g_heap_file_written, have_ru ? ru.ri_logical_writes : 0);
        atomic_store(&g_heap_file_pageins, have_ru ? ru.ri_pageins : 0);
        atomic_store(&g_heap_file_external, vi.external);
        if (sec % 30 == 0)
            LOG("[mem] guest heap file: %.2f GiB disk, %.2f GiB dirty, %.2f GiB file pages; process read %.2f GiB, wrote %.2f GiB, %llu page-ins; %.2f GiB free",
                allocated / G, dirty / G, vi.external / G,
                atomic_load(&g_heap_file_read) / G, atomic_load(&g_heap_file_written) / G,
                (unsigned long long)atomic_load(&g_heap_file_pageins), free_bytes / G);
    }
    return NULL;
}

int svc_guest_file_stats(dm_guest_file_stats *stats) {
    if (stats) {
        stats->allocated = atomic_load(&g_heap_file_allocated);
        stats->dirty = atomic_load(&g_heap_file_dirty);
        stats->free_bytes = atomic_load(&g_heap_file_free);
        stats->read_bytes = atomic_load(&g_heap_file_read);
        stats->written_bytes = atomic_load(&g_heap_file_written);
        stats->pageins = atomic_load(&g_heap_file_pageins);
        stats->external = atomic_load(&g_heap_file_external);
    }
    return atomic_load(&g_heap_file);
}

static void map_guest_heap_file(void) {
    const char *mode = getenv("DM_GUEST_FILE");
    if (!mode || strcmp(mode, "1")) return;
    const char *dir = getenv("DM_GUEST_FILE_DIR");
    if (!dir || !*dir) dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    size_t chunk = (size_t)heap_file_env_size("DM_GUEST_FILE_CHUNK", HEAP_FILE_CHUNK_MAX,
                                              HEAP_FILE_CHUNK_MIN, HEAP_FILE_CHUNK_MAX);
    g_heap_file_min_free = heap_file_env_size("DM_GUEST_FILE_MIN_FREE", (uint64_t)2 << 30, 0, UINT64_MAX);
    int count = (int)((g_heap_cap + chunk - 1) / chunk);
    if (count < 1 || count > HEAP_FILE_MAX)
        die("DM_GUEST_FILE_CHUNK needs %d files for a %#zx-byte heap; limit is %d", count, g_heap_cap, HEAP_FILE_MAX);
    for (int i = 0; i < HEAP_FILE_MAX; i++) g_heap_files[i] = -1;

    char why[512] = "", path[PATH_MAX]; int made = 0;
    struct statfs fs; memset(&fs, 0, sizeof fs);
    for (int i = 0; i < count; i++) {
        int n = snprintf(path, sizeof path, "%s%sdm-heap-%d-%d.XXXXXX", dir,
                         dir[strlen(dir) - 1] == '/' ? "" : "/", (int)getpid(), i);
        if (n < 0 || (size_t)n >= sizeof path) { snprintf(why, sizeof why, "backing directory path is too long"); break; }
        int fd = mkstemp(path);
        if (fd < 0) { snprintf(why, sizeof why, "cannot create chunk %d in %s (errno %d)", i, dir, errno); break; }
        g_heap_files[i] = fd; made++;
        if (fcntl(fd, F_SETFD, FD_CLOEXEC)) { snprintf(why, sizeof why, "cannot make chunk %d close-on-exec (errno %d)", i, errno); unlink(path); break; }
        if (unlink(path)) { snprintf(why, sizeof why, "cannot unlink empty chunk %d (errno %d)", i, errno); break; }
#if TARGET_OS_IPHONE
        if (!heap_file_protection_ok(fd, why, sizeof why)) break;
#endif
        if (!i && fstatfs(fd, &fs)) { snprintf(why, sizeof why, "cannot read free disk space (errno %d)", errno); break; }
        size_t length = g_heap_cap - (size_t)i * chunk;
        if (length > chunk) length = chunk;
        if (ftruncate(fd, (off_t)length)) { snprintf(why, sizeof why, "cannot size chunk %d (errno %d)", i, errno); break; }
        uint8_t *at = g_heap + (size_t)i * chunk;
        if (mmap(at, length, PROT_NONE, MAP_FIXED | MAP_SHARED, fd, 0) != at) {
            snprintf(why, sizeof why, "cannot map chunk %d at its guest address (errno %d)", i, errno); break;
        }
    }
    uint64_t free_bytes = fs.f_bavail > 0 ? (uint64_t)fs.f_bavail * (uint64_t)fs.f_bsize : 0;
    if (!*why && g_heap_file_min_free && free_bytes < g_heap_file_min_free)
        snprintf(why, sizeof why, "only %llu MiB free, below DM_GUEST_FILE_MIN_FREE=%llu MiB",
                 (unsigned long long)(free_bytes >> 20), (unsigned long long)(g_heap_file_min_free >> 20));
    if (*why) {
        heap_files_restore_anonymous(made);
        LOG("[RED] [mem] guest heap remains anonymous: DM_GUEST_FILE: %s", why);
        return;
    }
    g_heap_file_n = count; g_heap_file_chunk = chunk; g_heap_file = 1;
    atomic_store(&g_heap_file_free, free_bytes);
    pthread_t thread; int rc = pthread_create(&thread, NULL, heap_file_watch, NULL);
    if (rc) {
        heap_files_restore_anonymous(made);
        LOG("[RED] [mem] guest heap remains anonymous: disk-margin watcher could not start (error %d)", rc);
        return;
    }
    pthread_detach(thread);
    LOG("[mem] guest heap: %d sparse shared file chunk%s, up to %zu MiB each, at the reserved address; %llu MiB free, %llu MiB runtime margin",
        count, count == 1 ? "" : "s", g_heap_file_chunk >> 20,
        (unsigned long long)(free_bytes >> 20), (unsigned long long)(g_heap_file_min_free >> 20));
}

static void *alias_windows_thread(void *arg);
static void mem_init_once(void) {
    g_as = mmap(NULL, RESERVE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (g_as == MAP_FAILED) die("reserve guest AS");
    // Fixed partition (all inside the reserved block): alias 2.875 GB, stack 256 MB, heap the remaining 1.625 GB.
    // In newer SDKs the AddressRegionManager always takes 0x3fe00000 (~1 GB) at the start of the alias region as its node area (sdk 0x134728) before handing out regions; with a 512 MB alias region the very first AllocateAddressRegion fails (0x1803).
    // SMBW also defines a 1792000 KB (1.75 GB) VirtualAddressMemory in HeapDef (System/HeapSize): it is subtracted from the memory pool before the heap is opened (SetHeapSize asks for only 0x5be00000),
    //   and resource loading then MapPhysicalMemory's into the alias region after the node area on demand. With a 1.25 GB alias region only about 256 MB was left there, and 3 MB-class layout archives (WipeCourseIn / WipeWarp)
    //   got no address, were skipped, and crashed on a null pointer when used (main +0x373e04). So alias = node area + 1.75 GB + slack; the heap needs only 1.47 GB, and 2.625 GB is plenty.
    // The alias and stack sizes come from the game profile (mem_alias / mem_stack), the heap takes the rest; Mario: alias 0xB8000000, stack 0x10000000 → stack at +0xC8000000, heap at +0xD8000000
    g_alias = g_as + 0x10000000; g_alias_cap = DM_GAME_MEM_ALIAS;
    g_stack = g_alias + g_alias_cap; g_stack_cap = DM_GAME_MEM_STACK;
    g_heap  = g_stack + g_stack_cap; g_heap_cap  = RESERVE - (size_t)(g_heap - g_as);
    if (!(g_alias_bits = calloc((g_alias_cap >> 18) + 1, sizeof *g_alias_bits))) die("alias region page bitmap calloc");
    map_guest_heap_file();
    LOG("guest AS %p +%#llx  heap %p alias %p stack %p", g_as, (unsigned long long)RESERVE, g_heap, g_alias, g_stack);
    const char *aw = getenv("DM_ALIAS_WINDOWS");
    if (aw && atoi(aw) > 0) { pthread_t th; if (!pthread_create(&th, NULL, alias_windows_thread, (void *)(uintptr_t)atoi(aw))) pthread_detach(th); }
}

static void mem_init(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, mem_init_once);
}

// Application memory pool = the 3285 MB the Switch (4 GB model) gives applications. At startup (main+0x1b66160) the game sets the whole total reported by QueryMemoryInfo as the heap, retrying with 2 MB less on failure,
// and hands the whole block to its own StandardAllocator (main+0x32137a0) -- so heap size = pool − image footprint, it has only as much as the host reports.
// Previously 3 GB was reported here and SetHeapSize never failed: the heap was about 150 MB smaller than on the real device, at the run entry peak the main heap had only about 18 MB left, and under high local load a timing shift made a 128 KB request return null,
// which the guest writes to without a null check (CRASH main+0x1b36138, re-verified after merge with inv_tap).
#define APP_POOL DM_GAME_APP_POOL   // game profile app_pool (Mario 0xCD500000)
static size_t image_bytes(void) { size_t n = 0; for (int i = 0; i < g_nmod; i++) if (!g_mod[i].nro) n += g_mod[i].size;   // an NRO lives in memory the game allocated (its image and bss buffers)
    return (n + 0x1fffff) & ~(size_t)0x1fffff; }
// Giant bss (modules with the patch area before the base, patch_nso.py FAR): the image bytes beyond the file part. Used memory was reported as "heap + 64 MB", where the 64 MB covers ordinary modules' code and data (Mario's two modules are about 74 MB together,
// and the heap it opens = pool − 64 MB − 1.75 GB virtual address memory − 1 MB = 0x5be00000, as on hardware); Metroid Dread's main has about 1.8 GB of bss, the engine's static heap, which the Switch counts as used;
// without it the game asks for pool − 64 MB = 3.15 GB of heap
static size_t big_bss_bytes(void) { size_t n = 0; for (int i = 0; i < g_nmod; i++) if (g_mod[i].patch_off < 0) n += g_mod[i].size - g_mod[i].file_image_len; return n; }

// For memory accounting (memstat.m): the range of the whole guest address space block (base = NULL when not initialized)
void svc_guest_range(uint8_t **base, size_t *size) { *base = g_as; *size = RESERVE; }
void svc_alias_range(uint8_t **base, size_t *size) { *base = g_alias; *size = g_alias_cap; }

enum { I_CoreMask=0, I_PriorityMask=1, I_AliasAddr=2, I_AliasSize=3, I_HeapAddr=4, I_HeapSize=5,
       I_TotalMem=6, I_UsedMem=7, I_DebuggerAttached=8, I_ResourceLimit=9, I_IdleTick=10, I_RandomEntropy=11,
       I_AslrAddr=12, I_AslrSize=13, I_StackAddr=14, I_StackSize=15, I_SysResTotal=16, I_SysResUsed=17,
       I_ProgramId=18, I_InitProcIdRange=19, I_UserExcAddr=20, I_TotalNonSys=21, I_UsedNonSys=22, I_IsApplication=23, I_FreeThreadCount=24 };

static uint8_t g_seen[256];

// Registry of mapped ranges (MapMemory stacks, MapPhysicalMemory alias pages), QueryMemory reports from it; the SDK relies on it to find free space.
// g_map_lock is held over a whole lookup + check + change (and over QueryMemory's reads): map_find's index is only valid under it, since map_del moves the last entry into the freed slot.
// The lock used to cover only the add and the delete, so two threads unmapping at once (stacks of exiting threads) could delete through a stale index and drop another live mapping
#define MAX_MAP 4096
static struct { uint64_t base, size, src; uint32_t state; } g_map[MAX_MAP];
static int g_nmap;
static pthread_mutex_t g_map_lock = PTHREAD_MUTEX_INITIALIZER;
static int map_find(uint64_t a, uint64_t n) {       // returns a 1-based index, 0 = no overlap; caller holds g_map_lock
    for (int i = 0; i < g_nmap; i++) if (a < g_map[i].base + g_map[i].size && g_map[i].base < a + n) return i + 1;
    return 0;
}
static void map_add(uint64_t b, uint64_t n, uint64_t src, uint32_t st) {   // caller holds g_map_lock
    if (g_nmap >= MAX_MAP) die("mapping table full");
    g_map[g_nmap++] = (typeof(g_map[0])){b, n, src, st};
}
static void map_del(int i) { g_map[i] = g_map[--g_nmap]; }   // caller holds g_map_lock

// One bit per 4 KB page of the alias region (mapped = 1): Map sets bits, Unmap clears them; returns the number of pages whose state really changed (signed: positive for Map, negative for Unmap)
static int64_t alias_pages(uint64_t off, uint64_t n, int map) {
    int64_t ch = 0;
    for (uint64_t p = off >> 12, e = (off + n + 0xFFF) >> 12; p < e; ) {
        uint64_t sh = p & 63, k = 64 - sh < e - p ? 64 - sh : e - p, m = (k == 64 ? ~0ull : (1ull << k) - 1) << sh;
        uint64_t old = map ? atomic_fetch_or(&g_alias_bits[p >> 6], m) : atomic_fetch_and(&g_alias_bits[p >> 6], ~m);
        ch += __builtin_popcountll((map ? ~old : old) & m);
        p += k;
    }
    return map ? ch : -ch;
}
// Pages of the range not mapped yet (the bitmap is left alone)
static int64_t alias_unmapped(uint64_t off, uint64_t n) {
    int64_t c = 0;
    for (uint64_t p = off >> 12, e = (off + n + 0xFFF) >> 12; p < e; ) {
        uint64_t sh = p & 63, k = 64 - sh < e - p ? 64 - sh : e - p, m = (k == 64 ? ~0ull : (1ull << k) - 1) << sh;
        c += __builtin_popcountll(~atomic_load(&g_alias_bits[p >> 6]) & m);
        p += k;
    }
    return c;
}
static _Atomic int64_t g_alias_mapped;   // bytes mapped in the alias region (page bitmap)
static pthread_mutex_t g_phys_mu = PTHREAD_MUTEX_INITIALIZER;   // mem_map_limit: the pool check and the map it allows are one step
static struct {
    _Atomic uint64_t map_calls, map_requested, map_new, map_refused;
    _Atomic uint64_t unmap_calls, unmap_requested, unmap_released;
} g_vm_diag;

void svc_memory_report(void) {
    if (!g_flag.dbg) return;
    LOG("[DEBUG-UE-MEM] alias_mapped=%lld application_pool=%llu map_limit=%d",
        (long long)atomic_load(&g_alias_mapped), (unsigned long long)APP_POOL,
        DM_GAME_MEM_MAP_LIMIT);
    LOG("[DEBUG-UE-MEM] vm_map_calls=%llu vm_map_requested=%llu vm_map_new=%llu vm_map_refused=%llu vm_unmap_calls=%llu vm_unmap_requested=%llu vm_unmap_released=%llu",
        (unsigned long long)atomic_load(&g_vm_diag.map_calls),
        (unsigned long long)atomic_load(&g_vm_diag.map_requested),
        (unsigned long long)atomic_load(&g_vm_diag.map_new),
        (unsigned long long)atomic_load(&g_vm_diag.map_refused),
        (unsigned long long)atomic_load(&g_vm_diag.unmap_calls),
        (unsigned long long)atomic_load(&g_vm_diag.unmap_requested),
        (unsigned long long)atomic_load(&g_vm_diag.unmap_released));
}

// Diagnostic DM_ALIAS_WINDOWS=<window MB>: every 30 s, the mapped memory of each window of that size in the alias region (windows aligned to the size in absolute addresses, counted from the page
// bitmap; windows with nothing mapped are left out). For sizing an allocator that reserves fixed, aligned windows and commits pages from each window's start: Unreal's FMallocBinned3 takes
// 74 pools of 512 MB (Octopath Traveler 0, main+0x9f748)
static void *alias_windows_thread(void *arg) {
    uint64_t win = (uint64_t)(uintptr_t)arg << 20, a0 = (uint64_t)(uintptr_t)g_alias, a1 = a0 + g_alias_cap;
    for (;;) {
        sleep(30);
        char line[8192]; size_t o = 0; uint64_t tot = 0;
        for (uint64_t w = a0 & ~(win - 1); w < a1 && o < sizeof line - 64; w += win) {
            uint64_t n = 0, p0 = (w > a0 ? w - a0 : 0) >> 12, p1 = ((w + win < a1 ? w + win : a1) - a0) >> 12;
            for (uint64_t p = p0; p < p1; p++) n += atomic_load(&g_alias_bits[p >> 6]) >> (p & 63) & 1;
            if (n) { o += snprintf(line + o, sizeof line - o, " +%#llx:%.1f", (unsigned long long)(w - (a0 & ~(win - 1))), n * 4096 / 1048576.0); tot += n; }
        }
        LOG("[mem] alias windows of %llu MB (window offset:MB mapped), %.1f MB in all:%s", (unsigned long long)(win >> 20), tot * 4096 / 1048576.0, line);
    }
    return NULL;
}

int svc_thread(int num, uint64_t *regs);   // hle_thread.c: thread and synchronization kind

uint64_t svc_dispatch(int num, uint64_t *regs, uint64_t orig_addr) {
    { void hlecount_svc(int); hlecount_svc(num); }   // DM_HLECOUNT: svc counts by number
    mem_init();
    if (svc_thread(num, regs)) return regs[0];
    switch (num) {
    case 0x01: {  // SetHeapSize(out_addr*, size)  → x1 = heap base
        size_t size = regs[1];
        if (size > g_heap_cap) { LOG("SetHeapSize OOM: req %#zx > cap %#zx", size, g_heap_cap); regs[0] = 0xD401; return 0; }
        if (size + image_bytes() > APP_POOL) {   // exceeds the application memory pool: ResultLimitReached. At startup the game retries in 2 MB decrements until it fits (main+0x1b66184)
            // Logged once (Mario's retries would repeat it): a game that sizes its heap as pool − used memory and does not retry stops here when its modules are larger than the used memory reported
            // (profile mem_used; the NSP script's probe boot reads this line, and sets mem_used when no SetHeapSize succeeds afterwards)
            static int once; if (!once++) LOG("[mem] SetHeapSize %#zx + modules %#zx > app pool %#llx (used memory reported %#llx + bss %#zx)", size, image_bytes() - big_bss_bytes(),
                                              (unsigned long long)APP_POOL, (unsigned long long)DM_GAME_MEM_USED, big_bss_bytes());
            regs[0] = 0x10801; return 0;
        }
        int rc = 0;
        if (size > g_heap_cur) rc = mprotect(g_heap + g_heap_cur, size - g_heap_cur, PROT_READ | PROT_WRITE);
        else if (size < g_heap_cur) rc = mprotect(g_heap + size, g_heap_cur - size, PROT_NONE);
        if (g_flag.svc) LOG("SetHeapSize %#zx -> base %p mprotect=%d errno=%d", size, g_heap, rc, errno);
        if (rc) { regs[0] = 0xD401; return 0; }
        if (g_heap_file && size > g_heap_cur) {
            // File chunks retain bytes behind PROT_NONE. Fresh sparse pages
            // already read zero, so clear only the portion opened before.
            size_t peak = atomic_load(&g_heap_file_peak);
            size_t old_end = size < peak ? size : peak;
            if (old_end > g_heap_cur) memset(g_heap + g_heap_cur, 0, old_end - g_heap_cur);
            size_t page = (size_t)getpagesize(), exposed = (size + page - 1) & ~(page - 1);
            if (exposed > peak) atomic_store(&g_heap_file_peak, exposed);
        }
        if (!g_flag.svc && size > g_heap_cur) LOG("[mem] heap %.2f GB (heap region %.2f GB)", size / 1073741824.0, g_heap_cap / 1073741824.0);
        g_heap_cur = size;
        regs[0] = 0; regs[1] = (uint64_t)g_heap; return 0;
    }
    case 0x02: regs[0] = 0; return 0;   // SetMemoryPermission
    case 0x03: regs[0] = 0; return 0;   // SetMemoryAttribute
    case 0x04: {  // MapMemory(dst, src, size): when creating a thread the SDK moves the stack on the heap into the stack region
        uint64_t dst = regs[0], src = regs[1], size = regs[2];
        pthread_mutex_lock(&g_map_lock);
        if ((uint8_t *)dst < g_stack || (uint8_t *)dst + size > g_stack + g_stack_cap || map_find(dst, size)) {
            pthread_mutex_unlock(&g_map_lock); LOG("MapMemory target invalid or in use %#llx+%#llx", dst, size); regs[0] = 0xDC01; return 0; }
        // Apple pages are 16K, Horizon pages 4K: the accessible region is extended to a 16K boundary (the extra pages opened are unused pages of the same region, semantics unaffected)
        uint64_t lo = dst & ~0x3FFFull, hi = (dst + size + 0x3FFF) & ~0x3FFFull;
        if (mprotect((void *)lo, hi - lo, PROT_READ | PROT_WRITE)) die("MapMemory mprotect errno=%d", errno);
        memcpy((void *)dst, (void *)src, size);   // move semantics: the source region is not accessed while mapped (Horizon makes it inaccessible)
        map_add(dst, size, src, 0x0B /*MappedMemory*/);
        pthread_mutex_unlock(&g_map_lock);
        if (g_flag.svc) LOG("MapMemory %#llx <- %#llx +%#llx", dst, src, size);
        regs[0] = 0; return 0;
    }
    case 0x05: {  // UnmapMemory(dst, src, size): contents are moved back to the source region; a 16K page may be shared with an adjacent mapping, permissions are not revoked
        uint64_t dst = regs[0], src = regs[1], size = regs[2];
        pthread_mutex_lock(&g_map_lock);
        int k = map_find(dst, size);
        if (!k || g_map[k - 1].base != dst || g_map[k - 1].size != size || g_map[k - 1].src != src) {
            pthread_mutex_unlock(&g_map_lock); LOG("UnmapMemory does not match a mapping %#llx+%#llx", dst, size); regs[0] = 0xD401; return 0; }
        memcpy((void *)src, (void *)dst, size);
        map_del(k - 1);
        pthread_mutex_unlock(&g_map_lock);
        regs[0] = 0; return 0;
    }
    case 0x06: {  // QueryMemory(MemoryInfo* out, PageInfo* pout, addr) → x1 = pageinfo
        uint64_t mi = regs[0], addr = regs[2];
        // MemoryInfo: base(0) size(8) state(0x10) attr(0x14) perm(0x18) ...
        uint8_t *a = (uint8_t *)addr;
        uint64_t base, size, state, perm;
        int k;
        pthread_mutex_lock(&g_map_lock);   // the registry branches read g_map; the other branches are cheap, so the lock simply spans the whole chain
        if (a >= g_heap && a < g_heap + g_heap_cur) { base=(uint64_t)g_heap; size=g_heap_cur; state=5/*Heap*/; perm=3; }
        else if ((k = map_find(addr, 1))) { base=g_map[k-1].base; size=g_map[k-1].size; state=g_map[k-1].state; perm=3; }
        else if (a >= g_as && a < g_as + RESERVE) {   // free: up to the adjacent mapping/heap boundary
            uint64_t lo = (uint64_t)g_as, hi = (uint64_t)g_as + RESERVE;
            if (a >= g_heap) lo = (uint64_t)g_heap + g_heap_cur;
            else if (hi > (uint64_t)g_heap) hi = (uint64_t)g_heap;
            for (int i = 0; i < g_nmap; i++) {
                uint64_t e = g_map[i].base + g_map[i].size;
                if (e <= addr && e > lo) lo = e;
                if (g_map[i].base > addr && g_map[i].base < hi) hi = g_map[i].base;
            }
            base=lo; size=hi-lo; state=0; perm=0; }
        else if (module_of(a)) {
            // Loaded module: report the regions in Horizon's layout -- code [0, ro) Code+RX, read-only [ro, data) Code+R, data and bss [data, patch area) CodeData+RW.
            // The SDK's C++ exception unwinding (nn::ro::detail::GetExceptionInfo) walks back from the PC over "Code+RX" regions to find the module start, forward over Code then CodeData to find its end, then reads MOD0 at the module start for .eh_frame_hdr.
            // Previously "the 4 KiB page around it, Code+RX" was reported: the backward walk ran on into other memory, found no MOD0 and aborted (Engage's IL2CPP throws a C++ exception for every managed exception).
            // The rewriter's patch area is reported as CodeData+RX: modules sit back to back in the host, and an executable patch area reported as Code+RX would merge the previous module into the backward walk
            // Modules with the patch area before the base (patch_off < 0): the patch area is reported alone as CodeData+RX, and data and bss run to the end of the image
            module_t *mm = module_of(a); uint64_t off = (uint64_t)(a - mm->base), mb = (uint64_t)mm->base;
            uint64_t ro = mm->ro_off ? mm->ro_off : mm->text_end, da = mm->data_off ? mm->data_off : ro, pa = mm->patch_off > 0 ? (uint64_t)mm->patch_off : mm->size;
            if (a < mm->base)  { base = mb + mm->patch_off; size = mm->patch_len; state = 4/*CodeData*/; perm = 5; }
            else if (off < ro) { base = mb;      size = ro;            state = 3/*Code*/;     perm = 5; }
            else if (off < da) { base = mb + ro; size = da - ro;       state = 3/*Code*/;     perm = 1; }
            else if (off < pa) { base = mb + da; size = pa - da;       state = 4/*CodeData*/; perm = 3; }
            else               { base = mb + pa; size = mm->size - pa; state = 4/*CodeData*/; perm = 5; }
        }
        else {
            // The address lies in "the current host thread's stack": report the whole stack (state 0xB = stack). When the SDK initializes the main thread record it queries here with the sp at that moment and takes the reported range as the main thread stack;
            // later nn::os::GetCurrentStackInfo asserts that sp is still inside that range and aborts if not. Previously every address outside the guest address space was reported as "the 4 KiB page containing it",
            // so the main thread stack was recorded as one page. Whether the sp at init and a later sp share a page depends on the absolute position of the host stack top, which moves with the total length of environment variables / launch arguments (a different environment occasionally aborts at startup).
            uint64_t top = (uint64_t)pthread_get_stackaddr_np(pthread_self()), ssz = pthread_get_stacksize_np(pthread_self());
            if (addr < top && addr >= top - ssz) { base = top - ssz; size = ssz; state = 0xB/*Stack*/; perm = 3; }
            // Other host memory: report "free, no permissions" (the 4 KiB page around it) as Horizon does for unmapped addresses. It used to report Code+RX, and GetExceptionInfo walking back from main merged on through host memory down to 0
            else { base=addr & ~0xFFFull; size=0x1000; state=0/*Free*/; perm=0; } }
        pthread_mutex_unlock(&g_map_lock);
        if (mi) { uint64_t *m=(uint64_t*)mi; m[0]=base; m[1]=size; ((uint32_t*)mi)[4]=state; ((uint32_t*)mi)[5]=0; ((uint32_t*)mi)[6]=perm; ((uint32_t*)mi)[7]=0; ((uint32_t*)mi)[8]=0; }
        regs[0] = 0; regs[1] = 0; return 0;
    }
    case 0x2C: case 0x2D: {  // MapPhysicalMemory / UnmapPhysicalMemory(addr, size): only allowed inside the alias region (used by the SDK's VammManager)
        uint8_t *a = (uint8_t *)regs[0]; size_t size = regs[1];
        if (a < g_alias || a + size > g_alias + g_alias_cap) { LOG("SVC %#x outside the alias region %p+%#zx", num, a, size); regs[0] = 0xD401; return 0; }
        if (g_flag.dbg) {
            atomic_fetch_add(num == 0x2C ? &g_vm_diag.map_calls : &g_vm_diag.unmap_calls, 1);
            atomic_fetch_add(num == 0x2C ? &g_vm_diag.map_requested : &g_vm_diag.unmap_requested, size);
        }
        // Profile mem_map_limit: a map that would take the process past the application pool fails with ResultLimitReached, as on Horizon (the pool less the used memory GetInfo reports).
        // Pokémon Legends: Z-A's nninitStartup allocates and frees everything allocatable (pool − 64 MB, mapped at the top of its StandardAllocator region: 12 GB, 4 GB after the cut in its patches.py); the SDK keeps the freed pages mapped
        // and maps new ones for later allocations, until a map fails: then it unmaps the cached block and retries (measured on the Mac: the refused 4 MB map at +0x43e2c000 was followed by
        // UnmapPhysicalMemory of the 3.15 GB block and the same map again). Without the limit the mapped total went past the pool in the first minute and the freed block stayed mapped.
        // Off by default: Ace Attorney Investigations Collection maps a little more than the 1 GB pool its profile reports
        if (DM_GAME_MEM_MAP_LIMIT && num == 0x2C) {
            pthread_mutex_lock(&g_phys_mu);
            int64_t need = alias_unmapped((uint64_t)(a - g_alias), size) << 12;
            int64_t room = (int64_t)APP_POOL - (int64_t)(g_heap_cur + DM_GAME_MEM_USED + big_bss_bytes()) - atomic_load(&g_alias_mapped);
            if (need > room) {
                if (g_flag.dbg) atomic_fetch_add(&g_vm_diag.map_refused, 1);
                pthread_mutex_unlock(&g_phys_mu);
                static _Atomic int nref; if (atomic_fetch_add(&nref, 1) < 8) LOG("[mem] MapPhysicalMemory +%#zx refused: %.2f GB mapped, the application pool is full (ResultLimitReached, the SDK frees cached pages and retries)",
                                                                       size, atomic_load(&g_alias_mapped) / 1073741824.0);
                regs[0] = 0x10801; return 0;
            }
        }
        // Host pages are 16 KB, Horizon pages 4 KB: a map is rounded out to host pages (the extra neighboring 4K pages are inside the alias region and merely become writable early, harmless);
        // an unmap only reclaims host pages lying entirely inside the range (a partly covered page may still be used by an adjacent mapping, so it stays writable)
        uintptr_t pg = (uintptr_t)getpagesize(), lo = (uintptr_t)a, hi = (uintptr_t)a + size;
        uintptr_t mlo = num == 0x2C ? lo & ~(pg - 1) : (lo + pg - 1) & ~(pg - 1), mhi = num == 0x2C ? (hi + pg - 1) & ~(pg - 1) : hi & ~(pg - 1);
        int rc = 0;
        if (mhi > mlo) rc = num == 0x2C ? mprotect((void *)mlo, mhi - mlo, PROT_READ | PROT_WRITE)
                                        : (madvise((void *)mlo, mhi - mlo, MADV_FREE), mprotect((void *)mlo, mhi - mlo, PROT_NONE));
        if (rc) { if (DM_GAME_MEM_MAP_LIMIT && num == 0x2C) pthread_mutex_unlock(&g_phys_mu); die("SVC %#x mprotect %p+%#zx errno=%d", num, a, size, errno); }
        if (g_flag.svc) LOG("%sPhysicalMemory %p+%#zx", num == 0x2C ? "Map" : "Unmap", a, size);
        // how deep the alias region is used (one line per 256 MB crossed): for sizing the reservation and alias region (iOS caps a single reservation at 6 GB)
        if (num == 0x2C) { static _Atomic uint64_t hw; uint64_t end = (uint64_t)(a + size - g_alias), old = atomic_load(&hw);
            while (end > old && !atomic_compare_exchange_weak(&hw, &old, end)) {}
            if (end > old && end >> 28 != old >> 28) LOG("[mem] alias region mapped up to +%.2f GB (alias region %.2f GB)", end / 1073741824.0, g_alias_cap / 1073741824.0); }
        // Total actually mapped in the alias region (one line per 256 MB crossed, up or down): how much physical memory the game uses and whether it keeps growing. Counted with a page bitmap, only pages whose state really changed --
        // the SDK maps pages that are already mapped and unmaps ranges larger than what it mapped (Engage unmaps 0x1000000 and then 0x103f000 at the same address), so counting requested sizes went negative
        { int64_t d = alias_pages((uint64_t)(a - g_alias), size, num == 0x2C) << 12, before = atomic_fetch_add(&g_alias_mapped, d), after = before + d;
          if (g_flag.dbg) {
              if (num == 0x2C) atomic_fetch_add(&g_vm_diag.map_new, (uint64_t)d);
              else atomic_fetch_add(&g_vm_diag.unmap_released, (uint64_t)-d);
          }
          if (DM_GAME_MEM_MAP_LIMIT && num == 0x2C) pthread_mutex_unlock(&g_phys_mu);
          if (before >> 28 != after >> 28) LOG("[mem] alias region mapped %.2f GB (application pool %.2f GB)", after / 1073741824.0, APP_POOL / 1073741824.0); }
        regs[0] = 0; return 0;
    }
    case 0x26: {  // Break(reason, ptr, size): SDK fatal abort
        uint32_t res = (regs[1] && regs[2] >= 4) ? *(uint32_t *)regs[1] : 0;
        module_t *mm = module_of((void *)regs[30]);
        uint64_t tid = 0;
        char thread_name[64] = "";
        static int nb;
        extern uint32_t thr_cur_handle(void);
        (void)pthread_threadid_np(NULL, &tid);
        (void)pthread_getname_np(pthread_self(), thread_name, sizeof thread_name);
        LOG("Break#%d reason=%#llx Result=%#x svc at %s+%#llx caller=%s+%#llx "
            "thread=%#x os_tid=%llu name='%s' x1=%#llx x2=%#llx fp=%#llx "
            "x19=%#llx x20=%#llx x21=%#llx x22=%#llx x23=%#llx x24=%#llx x25=%#llx x26=%#llx x27=%#llx x28=%#llx",
            ++nb, regs[0], res, mm ? mm->name : "?", orig_addr,
            mm ? mm->name : "?", mm ? (unsigned long long)((uint8_t *)regs[30] - mm->base) : regs[30],
            thr_cur_handle(), (unsigned long long)tid, thread_name,
            regs[1], regs[2], regs[29], regs[19], regs[20], regs[21], regs[22], regs[23], regs[24],
            regs[25], regs[26], regs[27], regs[28]);
        if (g_flag.dbg) { void dm_ue_memory_report(void); svc_memory_report(); dm_ue_memory_report(); }
        dm_backtrace(regs[29]);
        if (regs[0] & 0x80000000ull) return 0;   // notification only, can continue
        _exit(42);
    }
    case 0x1E: guest_clock_read_wait(); regs[0] = 0; regs[1] = guest_ns() * 12 / 625; return 0;   // GetSystemTick
    case 0x27: {  // OutputDebugString(str, len)
        if (g_flag.dbg) fprintf(stderr, "[guest] %.*s\n", (int)regs[1], (char *)regs[0]);
        regs[0] = 0; return 0;
    }
    case 0x29: {  // GetInfo(out*, id, handle, subid) → x1 = value
        uint64_t id = regs[1], v = 0;
        switch (id) {
        case I_CoreMask: v = 7; break;
        case I_PriorityMask: v = 0; break;
        case I_AliasAddr: v = (uint64_t)g_alias; break;   case I_AliasSize: v = g_alias_cap; break;
        case I_HeapAddr:  v = (uint64_t)g_heap;  break;   case I_HeapSize:  v = g_heap_cap;  break;
        case I_AslrAddr:  v = (uint64_t)g_as;    break;   case I_AslrSize:  v = RESERVE;     break;
        case I_StackAddr: v = (uint64_t)g_stack; break;   case I_StackSize: v = g_stack_cap; break;
        case I_TotalMem: case I_TotalNonSys: v = APP_POOL; break;
        case I_UsedMem:  case I_UsedNonSys:  v = g_heap_cur + DM_GAME_MEM_USED + big_bss_bytes();   // profile mem_used, 64 MB unless the game needs more (see mem_used in dm/games/README.md)
                                             // with mem_map_limit, the pages mapped in the alias region count too, as on Horizon (the limit in MapPhysicalMemory).
                                             if (DM_GAME_MEM_MAP_LIMIT) v += (uint64_t)atomic_load(&g_alias_mapped); break;
        // the system resource the NPDM declares (profile sys_resource; 32 MB without the key). The SDK's IsVirtualAddressMemoryEnabled is "total != 0": Big Brain Academy's nninitStartup
        // asks StandardAllocator for 60 GB of virtual address memory when it is, and sets a heap only when it is not (its NPDM declares none)
        case I_SysResTotal: v = DM_GAME_SYS_RESOURCE; break; case I_SysResUsed: v = DM_GAME_SYS_RESOURCE ? 0x400000 : 0; break;
        case I_DebuggerAttached: v = 0; break;
        case I_RandomEntropy: { uint64_t dm_entropy64(void); v = dm_entropy64(); break; }   // a deterministic stream when DM_DETCLOCK is on (hle_os.c)
        case I_ProgramId: { static uint64_t pid; if (!pid) { const char *e = getenv("DM_PROGRAM_ID"); pid = e ? strtoull(e, NULL, 16) : DM_GAME_PROGRAM_ID; } v = pid; break; }   // default from the game profile's program_id; DM_PROGRAM_ID=hex overrides
        case I_IsApplication: v = 1; break;
        // nn::os::GetFreeThreadCount (SDK 11+): the thread resource limit less the threads alive, as the kernel answers it (Atmosphère kern_svc_info.cpp). pm gives an application a limit of
        // 96 threads (pm_spec.cpp BaseApplicationThreads; a boost raises it to 256). Monster Train 2's Unity 2022.3 player creates a thread only when this is at least 1: the 0 it got here
        // left its main thread waiting at boot for a thread it never created (main+0x3e1ac4)
        case I_FreeThreadCount: { int thr_limit_used(void); int u = thr_limit_used(); v = u < 96 ? 96 - u : 0; break; }
        case I_UserExcAddr: { static _Alignas(0x1000) uint8_t ctx[0x1000]; v = (uint64_t)ctx; break; }   // user exception context area: newer SDKs' SetDyingMessageRegion writes to +0x1c0 (0 would write through a null pointer)
        default: v = 0; break;
        }
        regs[0] = 0; regs[1] = v; return 0;
    }
    default:
        if (!g_seen[num & 0xff]) { g_seen[num & 0xff] = 1; LOG("SVC %#x x0=%#llx x1=%#llx x2=%#llx (placeholder returns success)", num, regs[0], regs[1], regs[2]); }
        regs[0] = 0; return 0;
    }
}
