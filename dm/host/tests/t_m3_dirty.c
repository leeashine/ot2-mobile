#include "../dm.h"
#include "nvn_dirty.h"
#include <assert.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

void crash_install(void);
void crash_thread_init(void);

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    unsigned arrived, generation;
} barrier_t;

static void barrier_wait(barrier_t *b) {
    assert(pthread_mutex_lock(&b->mutex) == 0);
    unsigned generation = b->generation;
    if (++b->arrived == 2) {
        b->arrived = 0;
        b->generation++;
        assert(pthread_cond_broadcast(&b->cond) == 0);
    } else {
        while (generation == b->generation)
            assert(pthread_cond_wait(&b->cond, &b->mutex) == 0);
    }
    assert(pthread_mutex_unlock(&b->mutex) == 0);
}

typedef struct {
    barrier_t barrier;
    const void *addr;
    size_t len;
    unsigned iterations;
} race_t;

static void *protect_racer(void *opaque) {
    race_t *race = opaque;
    for (unsigned i = 0; i < race->iterations; i++) {
        barrier_wait(&race->barrier);
        nvn_dirty_protect(race->addr, race->len);
        barrier_wait(&race->barrier);
    }
    return NULL;
}

static void *retire_racer(void *opaque) {
    race_t *race = opaque;
    crash_thread_init();
    volatile uint8_t *mem = (volatile uint8_t *)race->addr;
    for (unsigned i = 0; i < race->iterations; i++) {
        barrier_wait(&race->barrier);
        *mem = (uint8_t)i;
        barrier_wait(&race->barrier);
    }
    return NULL;
}

int main(void) {
    size_t page = (size_t)getpagesize();
    volatile uint8_t *mem = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(mem != MAP_FAILED);
    crash_install();
    nvn_dirty_own_thread();
    nvn_dirty_add_range((const void *)mem, 2 * page);
    assert(nvn_dirty_tracked((const void *)(mem + 1), 2 * page - 2));
    nvn_dirty_protect((const void *)mem, 2 * page);
    uint64_t stamp = nvn_dirty_now(), own = nvn_dirty_own_writes();

    mem[0] = 0x55;
    assert(mem[0] == 0x55);
    assert(nvn_dirty_now() >= stamp + 2);
    assert(nvn_dirty_since((const void *)(mem + 1), 1, stamp));
    assert(!nvn_dirty_since((const void *)(mem + page + 1), 1, stamp));
    assert(nvn_dirty_own_writes() > own);

    int fds[2];
    assert(pipe(fds) == 0 && write(fds[1], "a", 1) == 1);
    nvn_dirty_protect((const void *)(mem + page), 1);
    stamp = nvn_dirty_now();
    own = nvn_dirty_own_writes();
    dm_guest_write_prepare((void *)(mem + page), 1);
    assert(read(fds[0], (void *)(mem + page), 1) == 1 && mem[page] == 'a');
    assert(nvn_dirty_now() >= stamp + 2);
    assert(nvn_dirty_since((const void *)(mem + page), 1, stamp));
    assert(nvn_dirty_own_writes() > own);
    close(fds[0]);
    close(fds[1]);

    uint64_t touched = nvn_dirty_now();
    nvn_dirty_touch();
    assert(nvn_dirty_now() > touched);

    nvn_dirty_protect((const void *)mem, 2 * page);
    nvn_dirty_remove_range((const void *)mem);
    mem[0] = 1;
    mem[page] = 2;
    assert(munmap((void *)mem, 2 * page) == 0);

    // Whole-span lookup must skip a shorter rounded-page overlap in either
    // registration order, and all pools sharing a host page must be stamped.
    for (int reverse = 0; reverse < 2; reverse++) {
        mem = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        assert(mem != MAP_FAILED);
        size_t a_len = page * 3 / 4, tex_len = page + page / 8;
        volatile uint8_t *b = mem + a_len;
        if (!reverse) nvn_dirty_add_range((const void *)mem, a_len);
        nvn_dirty_add_range((const void *)b, 2 * page);
        if (reverse) nvn_dirty_add_range((const void *)mem, a_len);
        assert(nvn_dirty_tracked((const void *)b, tex_len));
        nvn_dirty_protect((const void *)b, tex_len);
        stamp = nvn_dirty_now();
        assert(!nvn_dirty_since((const void *)b, tex_len, stamp));
        b[0] = 4;
        assert(nvn_dirty_since((const void *)b, tex_len, stamp));
        nvn_dirty_protect((const void *)mem, a_len);
        nvn_dirty_protect((const void *)b, tex_len);
        stamp = nvn_dirty_now();
        mem[1] = 5;
        assert(nvn_dirty_since((const void *)mem, a_len, stamp));
        assert(nvn_dirty_since((const void *)b, tex_len, stamp));

        assert(pipe(fds) == 0 && write(fds[1], "bcd", 3) == 3);
        nvn_dirty_protect((const void *)b, tex_len);
        stamp = nvn_dirty_now();
        dm_guest_write_prepare((void *)mem, 1);
        assert(read(fds[0], (void *)mem, 1) == 1 && mem[0] == 'b');
        assert(nvn_dirty_since((const void *)b, tex_len, stamp));
        nvn_dirty_protect((const void *)b, tex_len);
        stamp = nvn_dirty_now();
        dm_guest_write_prepare((void *)(mem + page - 1), 2);
        assert(read(fds[0], (void *)(mem + page - 1), 2) == 2);
        assert(mem[page - 1] == 'c' && mem[page] == 'd');
        assert(nvn_dirty_since((const void *)(mem + page), 1, stamp));
        close(fds[0]);
        close(fds[1]);

        nvn_dirty_remove_range((const void *)b);
        assert(nvn_dirty_tracked((const void *)mem, a_len));
        assert(!nvn_dirty_tracked((const void *)b, tex_len));
        nvn_dirty_remove_range((const void *)mem);
        assert(munmap((void *)mem, 3 * page) == 0);
    }

    // Re-protect repairs an externally writable physical page even when its
    // logical state was already protected.
    mem = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(mem != MAP_FAILED);
    volatile uint8_t *inside = mem + page / 2;
    nvn_dirty_add_range((const void *)mem, page);
    nvn_dirty_add_range((const void *)inside, page);
    nvn_dirty_protect((const void *)mem, page);
    nvn_dirty_protect((const void *)inside, page);
    assert(mprotect((void *)mem, page, PROT_READ | PROT_WRITE) == 0);
    nvn_dirty_protect((const void *)mem, page);
    stamp = nvn_dirty_now();
    inside[0] ^= 1;
    assert(nvn_dirty_since((const void *)mem, page, stamp));
    assert(nvn_dirty_since((const void *)inside, page, stamp));

    // Synchronised protect/host-prepare interleavings stress the shared-page
    // transition. Either ordering must leave a writable stamped page or a
    // protected page whose following write faults and stamps both pools.
    race_t race = {
        .barrier = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0},
        .addr = (const void *)inside,
        .len = page,
        .iterations = 256,
    };
    pthread_t thread;
    assert(pthread_create(&thread, NULL, protect_racer, &race) == 0);
    for (unsigned i = 0; i < race.iterations; i++) {
        nvn_dirty_protect((const void *)mem, page);
        nvn_dirty_protect((const void *)inside, page);
        stamp = nvn_dirty_now();
        barrier_wait(&race.barrier);
        dm_guest_write_prepare((void *)inside, 1);
        barrier_wait(&race.barrier);
        inside[i & (page / 2 - 1)] ^= 1;
        assert(nvn_dirty_since((const void *)mem, page, stamp));
        assert(nvn_dirty_since((const void *)inside, page, stamp));
    }
    assert(pthread_join(thread, NULL) == 0);
    assert(pthread_cond_destroy(&race.barrier.cond) == 0);
    assert(pthread_mutex_destroy(&race.barrier.mutex) == 0);
    nvn_dirty_remove_range((const void *)inside);
    nvn_dirty_remove_range((const void *)mem);

    // A stamp from before slot reuse cannot certify the newly registered pool.
    stamp = nvn_dirty_now();
    nvn_dirty_add_range((const void *)mem, page);
    assert(nvn_dirty_since((const void *)mem, 1, stamp));
    nvn_dirty_remove_range((const void *)mem);
    mem[0] = 3;

    // A store racing retirement either faults before removal or retries on
    // the restored page. It must not be mistaken for a use-after-unmap.
    race = (race_t){
        .barrier = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0},
        .addr = (const void *)mem,
        .iterations = 128,
    };
    assert(pthread_create(&thread, NULL, retire_racer, &race) == 0);
    for (unsigned i = 0; i < race.iterations; i++) {
        nvn_dirty_add_range((const void *)mem, page);
        nvn_dirty_protect((const void *)mem, page);
        barrier_wait(&race.barrier);
        nvn_dirty_remove_range((const void *)mem);
        barrier_wait(&race.barrier);
        assert(mem[0] == (uint8_t)i);
    }
    assert(pthread_join(thread, NULL) == 0);
    assert(pthread_cond_destroy(&race.barrier.cond) == 0);
    assert(pthread_mutex_destroy(&race.barrier.mutex) == 0);
    assert(munmap((void *)mem, 2 * page) == 0);

    puts("PASS: dirty tracking handles shared pages, retirement, reuse and interleavings");
}
