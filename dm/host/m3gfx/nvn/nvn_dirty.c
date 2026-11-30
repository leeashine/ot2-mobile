// Source: d2r-mobile/dm/gfx/nvn/nvn_dirty.c; commit 9393b00ea9aca52d9254214da93738f26582562f; MIT.
// Whole-span lookup and shared host-page invalidation follow nxnative upstream/main at 42323ea (MIT).
// 客体内存写保护脏页跟踪：预排布贴图（CPU 写、GPU 读）的池页上传后设只读，游戏一写即缺页 → 标脏、解保护；
// 使用前查覆盖页的写代号，比上传时新就重传。NVN 语义：贴图描述符指向池内存，GPU 每次读的是当前内容
// （实测游戏会把流式素材写进仍被采样的贴图存储，不重新登记）。
// 信号处理约束：缺页路径只用原子操作与 mprotect，不分配、不加锁。
// Write-protect dirty-page tracking for guest memory: pool pages of packaged textures (CPU writes, GPU reads) are set read-only after upload, and as soon as the game writes it faults -> mark dirty, unprotect;
// before use, check the write generation of the covered pages and re-upload if newer than at upload time. NVN semantics: a texture descriptor points to pool memory, and the GPU reads the current content every time
// (measured: the game writes streamed assets into texture storage that is still being sampled, without re-registering).
// Signal handler constraint: the page-fault path uses only atomic operations and mprotect, no allocation, no locks.
#include "nvn_dirty.h"
#include "../dm.h"
#include <stdatomic.h>
#include <pthread.h>
#include <sys/mman.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <sched.h>

// Protection changes are serialized globally, rather than per pool: adjacent
// 4 KiB-aligned pools can share one 16 KiB host page. No logical page may stay
// PG_PROT after that physical page has been made writable.
enum { PG_NONE = 0, PG_PROT = 1, PG_BUSY = 2, PG_WRITE = 3 };
enum { BUSY_WAIT_MS = 2000 };
#define MAX_RANGE 4096
enum { RANGE_LIVE = 1, RANGE_PIN = 2 };
typedef struct {
    _Atomic uintptr_t base, end;
    uintptr_t start;
    _Atomic uint8_t *state;
    _Atomic uint64_t *gen;
    size_t cap;
    _Atomic unsigned access;
    _Atomic uint64_t born;
} range_t;
static range_t g_r[MAX_RANGE];
static _Atomic int g_nr;
static uintptr_t g_pg, g_shift;
static _Atomic uint64_t g_now = 1;
static _Atomic uint64_t g_faults, g_preps;
static _Atomic uint64_t g_adds_total;
static _Atomic int g_live, g_live_peak;
void nvn_dirty_stat(int *live, int *peak, int *cap) { *live = atomic_load(&g_live); *peak = atomic_load(&g_live_peak); *cap = MAX_RANGE; }
static _Atomic int g_overflow_logged;
static pthread_mutex_t g_slot_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_range_epoch;
static _Atomic int g_page_gate, g_gate_red;
static _Atomic uint64_t g_mp_calls, g_mp_pages, g_mp_ticks;
static mach_timebase_info_data_t g_tb;

// The signal may have been delivered just before a pool was retired. Keep
// a bounded history under the page gate; faults outside this history and
// the live ranges belong to other handlers.
enum { RECENT_RETIREMENTS = 32 };
static struct { uintptr_t base, end; } g_recent_retire[RECENT_RETIREMENTS];
static unsigned g_retire_next;

static int mp(uintptr_t a, size_t len, int prot) {
    uint64_t t = mach_absolute_time();
    int rc = mprotect((void *)a, len, prot);
    atomic_fetch_add(&g_mp_ticks, mach_absolute_time() - t);
    atomic_fetch_add(&g_mp_calls, 1);
    atomic_fetch_add(&g_mp_pages, len >> g_shift);
    return rc;
}

// This gate is signal-path safe: it is only an atomic, never the pool mutex.
// Its bound turns a broken protection operation into a real crash, not a hang.
static int page_gate_enter(void) {
    uint64_t t0 = 0;
    for (unsigned n = 1;; n++) {
        int free = 0;
        if (atomic_compare_exchange_weak_explicit(&g_page_gate, &free, 1, memory_order_acquire, memory_order_relaxed)) return 1;
        if (n & 0x3ff) continue;
        uint64_t now = mach_absolute_time();
        if (!t0) t0 = now;
        if ((now - t0) * g_tb.numer / g_tb.denom > (uint64_t)BUSY_WAIT_MS * 1000000ull) {
            if (!atomic_exchange(&g_gate_red, 1))
                LOG("[RED] dirty-page tracking: physical-page protection operation exceeded %d ms", BUSY_WAIT_MS);
            return 0;
        }
        sched_yield();
    }
}
static void page_gate_leave(void) { atomic_store_explicit(&g_page_gate, 0, memory_order_release); }
static void unpin(range_t *r) { atomic_fetch_sub_explicit(&r->access, RANGE_PIN, memory_order_release); }

static range_t *pin_overlap(int i, uintptr_t lo, uintptr_t hi) {
    range_t *r = &g_r[i];
    unsigned access = atomic_load_explicit(&r->access, memory_order_acquire);
    uintptr_t base = atomic_load_explicit(&r->base, memory_order_relaxed);
    uintptr_t end = atomic_load_explicit(&r->end, memory_order_relaxed);
    if (!(access & RANGE_LIVE) || lo >= end || hi <= base) return NULL;
    do {
        if (!(access & RANGE_LIVE)) return NULL;
    } while (!atomic_compare_exchange_weak_explicit(&r->access, &access, access + RANGE_PIN, memory_order_acquire, memory_order_relaxed));
    base = atomic_load_explicit(&r->base, memory_order_relaxed);
    end = atomic_load_explicit(&r->end, memory_order_relaxed);
    if (lo < end && hi > base) return r;
    unpin(r);
    return NULL;
}

typedef struct {
    uintptr_t lo, hi;
    uint64_t epoch;
    int slot;
} span_cache_t;
enum { SPAN_CACHE_SIZE = 4, SPAN_CACHE_MASK = SPAN_CACHE_SIZE - 1 };

// Cache only exact queries and slot numbers. Every hit is pinned and rechecked,
// so the cache owns neither a descriptor lifetime nor a page-array pointer.
static range_t *find_span(uintptr_t lo, size_t len) {
    static _Thread_local span_cache_t cache[SPAN_CACHE_SIZE];
    static _Thread_local unsigned next;
    if (!len || len > UINTPTR_MAX - lo) return NULL;
    uintptr_t hi = lo + len;
    uint64_t epoch = atomic_load_explicit(&g_range_epoch, memory_order_acquire);
    if (!(epoch & 1)) for (unsigned off = 0; off < SPAN_CACHE_SIZE; off++) {
        span_cache_t *c = &cache[(next - 1 - off) & SPAN_CACHE_MASK];
        if (c->epoch != epoch || c->lo != lo || c->hi != hi) continue;
        range_t *r = pin_overlap(c->slot, lo, hi);
        if (r && lo >= atomic_load(&r->base) && hi <= atomic_load(&r->end) &&
            atomic_load_explicit(&g_range_epoch, memory_order_acquire) == epoch) return r;
        if (r) unpin(r);
    }
    int n = atomic_load(&g_nr);
    for (int i = 0; i < n; i++) {
        range_t *r = pin_overlap(i, lo, hi);
        if (!r) continue;
        if (lo >= atomic_load(&r->base) && hi <= atomic_load(&r->end)) {
            if (!(epoch & 1) && atomic_load_explicit(&g_range_epoch, memory_order_acquire) == epoch) {
                cache[next & SPAN_CACHE_MASK] = (span_cache_t){lo, hi, epoch, i};
                next++;
            }
            return r;
        }
        unpin(r);
    }
    return NULL;
}

static int page_has_write(uintptr_t a, int reject_execute) {
    vm_address_t page = a & ~(g_pg - 1), va = page;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t rc = vm_region_64(mach_task_self(), &va, &size, VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&info, &count, &object);
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    if (rc != KERN_SUCCESS || va > page || size <= page - va) return 0;
    if (!(info.protection & VM_PROT_WRITE)) return 0;
    return !reject_execute || !(info.protection & VM_PROT_EXECUTE);
}

// The second clock move closes the publication window in which nvn_dirty_now
// could otherwise expose the new stamp before the page generation was visible.
static void stamp_page(range_t *r, uintptr_t p) {
    atomic_store(&r->gen[p], atomic_fetch_add(&g_now, 1) + 1);
    atomic_fetch_add(&g_now, 1);
}

static _Atomic(pthread_t) g_own;
static _Atomic uint64_t g_own_writes;
static void own_note(void) {
    pthread_t own = atomic_load_explicit(&g_own, memory_order_relaxed);
    if (own && pthread_equal(own, pthread_self())) atomic_fetch_add(&g_own_writes, 1);
}
void nvn_dirty_own_thread(void) { atomic_store(&g_own, pthread_self()); }
uint64_t nvn_dirty_own_writes(void) { return atomic_load(&g_own_writes); }

// g_page_gate held. First take every logical protection, then change physical
// permissions, then publish every generation. Dirty readers treat the two
// transient states conservatively, so no writable publication window is clean.
typedef struct { range_t *range; uintptr_t first, last; } release_range_t;
enum { RELEASE_RANGE_CACHE = 16 };

static inline void make_span_writable(range_t *r, uintptr_t p, uintptr_t q) {
    uintptr_t base = atomic_load(&r->base), run = 0;
    int open = 0;
    for (uintptr_t k = p; k <= q + 1; k++) {
        int busy = k <= q && atomic_load(&r->state[k]) == PG_BUSY;
        if (busy && !open) { run = k; open = 1; }
        if (!busy && open) {
            if (!mp(base + (run << g_shift), (k - run) << g_shift, PROT_READ | PROT_WRITE))
                for (uintptr_t j = run; j < k; j++) {
                    uint8_t state = PG_BUSY;
                    atomic_compare_exchange_strong(&r->state[j], &state, PG_WRITE);
                }
            open = 0;
        }
    }
}

static inline size_t finish_released_span(range_t *r, uintptr_t p, uintptr_t q) {
    uintptr_t base = atomic_load(&r->base);
    size_t released = 0;
    for (; p <= q; p++) {
        uint8_t state = atomic_load(&r->state[p]);
        if (state != PG_BUSY && state != PG_WRITE) continue;
        if (state == PG_WRITE || page_has_write(base + (p << g_shift), 0)) {
            stamp_page(r, p);
            atomic_store(&r->state[p], PG_NONE);
            released++;
        } else {
            atomic_store(&r->state[p], PG_PROT);
        }
    }
    return released;
}

static size_t release_span_locked(uintptr_t a, uintptr_t e, _Atomic uint64_t *counter, int *tracked) {
    release_range_t hot[RELEASE_RANGE_CACHE];
    size_t taken = 0, released = 0;
    unsigned nhot = 0;
    int overflow = 0, n = atomic_load(&g_nr);
    for (int i = 0; i < n; i++) {
        range_t *r = pin_overlap(i, a, e);
        if (!r) continue;
        uintptr_t base = atomic_load(&r->base), end = atomic_load(&r->end);
        uintptr_t lo = a > base ? a : base, hi = e < end ? e : end;
        uintptr_t p = (lo - base) >> g_shift, q = (hi - 1 - base) >> g_shift;
        size_t before = taken;
        if (tracked) *tracked = 1;
        for (uintptr_t k = p; k <= q; k++) {
            uint8_t state = PG_PROT;
            if (atomic_compare_exchange_strong(&r->state[k], &state, PG_BUSY)) taken++;
        }
        if (taken != before) {
            if (nhot < RELEASE_RANGE_CACHE) hot[nhot++] = (release_range_t){r, p, q};
            else overflow = 1;
        }
        unpin(r);
    }
    if (!taken) return 0;

    // Retirement cannot clear or reuse one of these descriptors while the
    // page gate is held. The common fault touches one or two cached ranges and
    // avoids two more full registry scans; unusual high-overlap spans fall back.
    if (!overflow) {
        for (unsigned i = 0; i < nhot; i++)
            make_span_writable(hot[i].range, hot[i].first, hot[i].last);
        for (unsigned i = 0; i < nhot; i++)
            released += finish_released_span(hot[i].range, hot[i].first, hot[i].last);
    } else {
        for (int i = 0; i < n; i++) {
            range_t *r = pin_overlap(i, a, e);
            if (!r) continue;
            uintptr_t base = atomic_load(&r->base), end = atomic_load(&r->end);
            uintptr_t lo = a > base ? a : base, hi = e < end ? e : end;
            make_span_writable(r, (lo - base) >> g_shift, (hi - 1 - base) >> g_shift);
            unpin(r);
        }
        for (int i = 0; i < n; i++) {
            range_t *r = pin_overlap(i, a, e);
            if (!r) continue;
            uintptr_t base = atomic_load(&r->base), end = atomic_load(&r->end);
            uintptr_t lo = a > base ? a : base, hi = e < end ? e : end;
            released += finish_released_span(r, (lo - base) >> g_shift, (hi - 1 - base) >> g_shift);
            unpin(r);
        }
    }
    if (counter && released) atomic_fetch_add(counter, released);
    return released;
}

static int on_fault(void *addr, int is_write, void *uc) {
    (void)uc;
    uintptr_t a = (uintptr_t)addr;
    if (!is_write || a == UINTPTR_MAX || !page_gate_enter()) return 0;
    uintptr_t page = a & ~(g_pg - 1);
    int tracked = 0;
    size_t released = release_span_locked(page, page + g_pg, NULL, &tracked);
    if (!released && !tracked) for (unsigned i = 0; i < RECENT_RETIREMENTS; i++) {
        if (g_recent_retire[i].base <= page && page < g_recent_retire[i].end) { tracked = 1; break; }
    }
    // A peer fault or pool retirement may already have made the page writable.
    int writable = released || (tracked && page_has_write(page, 1));
    page_gate_leave();
    if (released) {
        atomic_fetch_add(&g_faults, 1);
        own_note();
    }
    return writable;
}

static void prep_write(void *addr, size_t len) {
    uintptr_t a = (uintptr_t)addr;
    if (!len || len > UINTPTR_MAX - a || !page_gate_enter()) return;
    int tracked = 0;
    release_span_locked(a, a + len, &g_preps, &tracked);
    page_gate_leave();
    if (tracked) own_note();
}

static pthread_once_t g_init = PTHREAD_ONCE_INIT;
static void init_tracking(void) {
    g_pg = (uintptr_t)getpagesize();
    g_shift = __builtin_ctzl(g_pg);
    mach_timebase_info(&g_tb);
    dm_fault_hook_register(on_fault);
    dm_guest_write_prep_register(prep_write);
}

void nvn_dirty_add_range(const void *mem, size_t size) {
    uintptr_t start = (uintptr_t)mem;
    if (!mem || !size || size > UINTPTR_MAX - start) return;
    pthread_once(&g_init, init_tracking);
    uintptr_t raw_end = start + size;
    if (raw_end > UINTPTR_MAX - (g_pg - 1)) return;
    atomic_fetch_add(&g_adds_total, 1);
    pthread_mutex_lock(&g_slot_mu);
    int n = atomic_load(&g_nr);
    int slot = -1;
    for (int i = 0; i < n; i++)
        if (!atomic_load_explicit(&g_r[i].access, memory_order_acquire)) { slot = i; break; }
    if (slot < 0) {
        if (n >= MAX_RANGE) {
            int expected = 0;
            if (atomic_compare_exchange_strong(&g_overflow_logged, &expected, 1))
                LOG("【红】脏页跟踪区间已满（%d），池 %p 不跟踪", MAX_RANGE, mem);
            pthread_mutex_unlock(&g_slot_mu);
            return;
        }
        slot = n;
    }
    atomic_fetch_add_explicit(&g_range_epoch, 1, memory_order_acq_rel);
    { int lv = atomic_fetch_add(&g_live, 1) + 1, pk = atomic_load(&g_live_peak); while (lv > pk && !atomic_compare_exchange_weak(&g_live_peak, &pk, lv)) {} }
    range_t *r = &g_r[slot];
    uintptr_t base = start & ~(g_pg - 1), end = (raw_end + g_pg - 1) & ~(g_pg - 1);
    size_t np = (end - base) >> g_shift;
    _Atomic uint8_t *state = r->state;
    _Atomic uint64_t *gen = r->gen;
    if (r->cap < np) {
        state = calloc(np, 1);
        gen = calloc(np, sizeof *gen);
        if (!state || !gen) die("脏页表分配失败（%zu 页）", np);
        free(r->state);
        free(r->gen);
        r->cap = np;
    } else {
        memset((void *)state, 0, np);
        memset((void *)gen, 0, np * sizeof *gen);
    }
    r->start = start;
    atomic_store_explicit(&r->base, base, memory_order_relaxed);
    atomic_store_explicit(&r->end, end, memory_order_relaxed);
    r->state = state;
    r->gen = gen;
    atomic_store_explicit(&r->born, atomic_fetch_add(&g_now, 1) + 1, memory_order_relaxed);
    atomic_fetch_add(&g_now, 1);
    if (slot == n) atomic_store(&g_nr, n + 1);
    atomic_store_explicit(&r->access, RANGE_LIVE, memory_order_release);
    atomic_fetch_add_explicit(&g_range_epoch, 1, memory_order_release);
    pthread_mutex_unlock(&g_slot_mu);
}

void nvn_dirty_remove_range(const void *mem) {
    pthread_mutex_lock(&g_slot_mu);
    int n = atomic_load(&g_nr);
    for (int i = 0; i < n; i++) {
        range_t *r = &g_r[i];
        if (!(atomic_load_explicit(&r->access, memory_order_acquire) & RANGE_LIVE) ||
            r->start != (uintptr_t)mem) continue;
        atomic_fetch_add_explicit(&g_range_epoch, 1, memory_order_acq_rel);
        uintptr_t base = atomic_load(&r->base), end = atomic_load(&r->end);
        if (!page_gate_enter()) die("Cannot retire a dirty-page range while protection is stalled");
        release_span_locked(base, end, &g_preps, NULL);
        // A peer fault may already have restored this span and still have
        // waiters that have not run their own fault callbacks.
        unsigned slot = g_retire_next++ % RECENT_RETIREMENTS;
        g_recent_retire[slot].base = base;
        g_recent_retire[slot].end = end;
        atomic_fetch_and(&r->access, ~(unsigned)RANGE_LIVE);
        page_gate_leave();
        atomic_fetch_sub(&g_live, 1);
        atomic_fetch_add_explicit(&g_range_epoch, 1, memory_order_release);
        break;
    }
    pthread_mutex_unlock(&g_slot_mu);
}

int nvn_dirty_tracked(const void *addr, size_t len) {
    range_t *r = find_span((uintptr_t)addr, len);
    if (!r) return 0;
    unpin(r);
    return 1;
}

void nvn_dirty_protect(const void *addr, size_t len) {
    pthread_mutex_lock(&g_slot_mu);
    range_t *r = find_span((uintptr_t)addr, len);
    if (!r || !page_gate_enter()) {
        if (r) unpin(r);
        pthread_mutex_unlock(&g_slot_mu);
        return;
    }
    uintptr_t base = atomic_load(&r->base), a = (uintptr_t)addr;
    uintptr_t p = (a - base) >> g_shift, q = (a + len - 1 - base) >> g_shift;
    for (uintptr_t i = p; i <= q; i++) {
        uint8_t state = PG_NONE;
        atomic_compare_exchange_strong(&r->state[i], &state, PG_BUSY);
    }
    int rc = mp(base + (p << g_shift), (q - p + 1) << g_shift, PROT_READ);
    for (uintptr_t i = p; i <= q; i++) {
        uint8_t state = atomic_load(&r->state[i]);
        if (!rc) {
            if (state == PG_BUSY) atomic_store(&r->state[i], PG_PROT);
        } else if ((state == PG_BUSY || state == PG_PROT) &&
                   page_has_write(base + (i << g_shift), 0)) {
            stamp_page(r, i);
            atomic_store(&r->state[i], PG_NONE);
        } else if (state == PG_BUSY) {
            atomic_store(&r->state[i], PG_PROT);
        }
    }
    page_gate_leave();
    unpin(r);
    pthread_mutex_unlock(&g_slot_mu);
}

uint64_t nvn_dirty_now(void) { return atomic_load(&g_now); }
void nvn_dirty_touch(void) { atomic_fetch_add(&g_now, 1); }
int nvn_dirty_since(const void *addr, size_t len, uint64_t stamp) {
    if (!len) return 0;
    range_t *r = find_span((uintptr_t)addr, len);
    if (!r) return 1;
    uintptr_t base = atomic_load(&r->base), a = (uintptr_t)addr;
    uintptr_t p = (a - base) >> g_shift, q = (a + len - 1 - base) >> g_shift;
    int dirty = stamp < atomic_load_explicit(&r->born, memory_order_relaxed);
    for (uintptr_t i = p; i <= q && !dirty; i++) {
        uint8_t state = atomic_load(&r->state[i]);
        dirty = state == PG_BUSY || state == PG_WRITE || atomic_load(&r->gen[i]) > stamp;
    }
    unpin(r);
    return dirty;
}
void nvn_dirty_slot_stats(int *live, int *used_slots, uint64_t *adds_total) {
    *live = atomic_load(&g_live); *used_slots = atomic_load(&g_nr); *adds_total = atomic_load(&g_adds_total);
}
void nvn_dirty_stats(uint64_t *faults, uint64_t *preps) { *faults = atomic_load(&g_faults); *preps = atomic_load(&g_preps); }
void nvn_dirty_mp_stats(uint64_t *calls, uint64_t *pages, uint64_t *ns) {
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    *calls = atomic_load(&g_mp_calls); *pages = atomic_load(&g_mp_pages); *ns = atomic_load(&g_mp_ticks) * tb.numer / tb.denom;
}
