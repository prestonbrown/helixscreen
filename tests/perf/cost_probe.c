// SPDX-License-Identifier: GPL-3.0-or-later
//
// Heap counter for scripts/runtime_cost.py, loaded into the app with LD_PRELOAD.
//
// Wraps the malloc family of the whole process (LVGL allocates through libc too)
// and keeps the totals in the file HELIX_COST_FILE names, mapped shared, so the
// script reads them at any moment without asking the app. Sizes are what malloc
// handed out (malloc_usable_size), not what was asked for.
#define _GNU_SOURCE
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <linux/perf_event.h>
#include <malloc.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

// scripts/runtime_cost.py reads these fields in this order.
struct totals {
    _Atomic int64_t live;        // bytes in use
    _Atomic int64_t peak;        // most bytes in use since the script last set it to 0
    _Atomic int64_t allocs;      // malloc, calloc, realloc and aligned calls that returned memory
    _Atomic int64_t alloc_bytes; // bytes those calls handed out
    int64_t main_instr_fd;       // instruction counter of the main thread, -1 without one
    int64_t all_instr_fd;        // the same for every thread
};

static struct totals g_fallback;
static struct totals* g_totals = &g_fallback;

extern void* __libc_malloc(size_t);
extern void __libc_free(void*);
extern void* __libc_calloc(size_t, size_t);
extern void* __libc_realloc(void*, size_t);
extern void* __libc_memalign(size_t, size_t);

// Call sites, for `runtime_cost.py why` only: walking the stack of every allocation is
// too slow for a measurement. A file named by HELIX_COST_SITES gets the bytes each site
// holds, one named by HELIX_COST_SAMPLES the times the CPU was found there.
#define DEPTH 32
#define SITES (1 << 17)
#define BLOCKS (1 << 22)
struct site {
    uint64_t key;
    int64_t held; // bytes in use, or samples
    uint64_t pc[DEPTH];
};
static struct site* g_sites;
static struct site* g_samples;
static struct {
    void* p;
    uint32_t site;
}* g_blocks;
static atomic_flag g_lock = ATOMIC_FLAG_INIT;
static __thread int t_inside __attribute__((tls_model("initial-exec")));

// This thread's call stack, and its row in the table.
static uint32_t site_here(struct site* table) {
    void* pc[DEPTH] = {0};
    backtrace(pc, DEPTH);
    uint64_t key = 14695981039346656037ull;
    for (int i = 0; i < DEPTH; i++) {
        key = (key ^ (uint64_t)pc[i]) * 1099511628211ull;
    }
    static uint32_t used;
    uint32_t s = key >> 47;
    while (table[s].key && table[s].key != key) {
        s = (s + 1) & (SITES - 1);
    }
    if (!table[s].key) {
        if (used == SITES / 8 * 7) {
            return 0; // a full table counts every further site here
        }
        used++;
        table[s].key = key;
        memcpy(table[s].pc, pc, sizeof pc);
    }
    return s;
}

static size_t block_slot(void* p) {
    size_t i = (((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull) >> 42;
    while (g_blocks[i].p && g_blocks[i].p != p) {
        i = (i + 1) & (BLOCKS - 1);
    }
    return i;
}

static void site_took(void* p, int64_t n) {
    if (!g_sites || t_inside) {
        return;
    }
    t_inside = 1;
    while (atomic_flag_test_and_set(&g_lock)) {
    }
    const uint32_t s = site_here(g_sites);
    g_sites[s].held += n;
    const size_t b = block_slot(p);
    g_blocks[b].p = p;
    g_blocks[b].site = s + 1;
    atomic_flag_clear(&g_lock);
    t_inside = 0;
}

// The slot keeps its pointer, so a search past it still finds later ones.
static void site_gave(void* p, int64_t n) {
    if (!g_sites || t_inside) {
        return;
    }
    while (atomic_flag_test_and_set(&g_lock)) {
    }
    const size_t b = block_slot(p);
    if (g_blocks[b].p && g_blocks[b].site) {
        g_sites[g_blocks[b].site - 1].held -= n;
        g_blocks[b].site = 0;
    }
    atomic_flag_clear(&g_lock);
}

// One per millisecond of CPU time. A sample that finds the table busy is dropped.
static void sample(int sig) {
    (void)sig;
    const int was = errno;
    if (!atomic_flag_test_and_set(&g_lock)) {
        g_samples[site_here(g_samples)].held++;
        atomic_flag_clear(&g_lock);
    }
    errno = was;
}

static void took(void* p) {
    if (!p) {
        return;
    }
    const int64_t n = (int64_t)malloc_usable_size(p);
    struct totals* t = g_totals;
    atomic_fetch_add_explicit(&t->allocs, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&t->alloc_bytes, n, memory_order_relaxed);
    site_took(p, n);
    const int64_t now = atomic_fetch_add_explicit(&t->live, n, memory_order_relaxed) + n;
    int64_t peak = atomic_load_explicit(&t->peak, memory_order_relaxed);
    while (now > peak && !atomic_compare_exchange_weak_explicit(
                             &t->peak, &peak, now, memory_order_relaxed, memory_order_relaxed)) {
    }
}

static void gave(void* p) {
    if (p) {
        const int64_t n = (int64_t)malloc_usable_size(p);
        site_gave(p, n);
        atomic_fetch_sub_explicit(&g_totals->live, n, memory_order_relaxed);
    }
}

// User-space instructions of this thread, or of it and every thread it starts.
static int open_instr(int inherit) {
    struct perf_event_attr a;
    memset(&a, 0, sizeof a);
    a.type = PERF_TYPE_HARDWARE;
    a.size = sizeof a;
    a.config = PERF_COUNT_HW_INSTRUCTIONS;
    a.exclude_kernel = 1;
    a.exclude_hv = 1;
    a.inherit = inherit;
    return (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
}

static void* map_file(const char* env, size_t size) {
    const char* path = getenv(env);
    const int fd = path ? open(path, O_RDWR | O_CLOEXEC) : -1;
    if (fd < 0) {
        return NULL;
    }
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}

__attribute__((constructor)) static void map_totals(void) {
    struct totals* t = map_file("HELIX_COST_FILE", sizeof *t);
    // A child process the app starts must not count into the app's totals.
    unsetenv("LD_PRELOAD");
    if (t) {
        *t = g_fallback;
        t->main_instr_fd = open_instr(0);
        t->all_instr_fd = open_instr(1);
        g_totals = t;
    }
    void* pc[1];
    backtrace(pc, 1); // the first call allocates
    g_samples = map_file("HELIX_COST_SAMPLES", SITES * sizeof *g_samples);
    if (g_samples) {
        struct sigaction a = {.sa_handler = sample, .sa_flags = SA_RESTART};
        sigaction(SIGPROF, &a, NULL);
        const struct itimerval ms = {{0, 1000}, {0, 1000}};
        setitimer(ITIMER_PROF, &ms, NULL);
    }
    struct site* sites = map_file("HELIX_COST_SITES", SITES * sizeof *sites);
    if (sites) {
        g_blocks = mmap(NULL, BLOCKS * sizeof *g_blocks, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        g_sites = g_blocks == MAP_FAILED ? NULL : sites;
    }
}

void* malloc(size_t n) {
    void* p = __libc_malloc(n);
    took(p);
    return p;
}

void free(void* p) {
    gave(p);
    __libc_free(p);
}

void* calloc(size_t n, size_t size) {
    void* p = __libc_calloc(n, size);
    took(p);
    return p;
}

void* realloc(void* old, size_t n) {
    // Given back first: once libc has freed the old block another thread may get its address.
    gave(old);
    void* p = __libc_realloc(old, n);
    took(!p && n ? old : p);
    return p;
}

void* memalign(size_t align, size_t n) {
    void* p = __libc_memalign(align, n);
    took(p);
    return p;
}

void* aligned_alloc(size_t align, size_t n) {
    return memalign(align, n);
}

int posix_memalign(void** out, size_t align, size_t n) {
    void* p = memalign(align, n);
    if (!p) {
        return ENOMEM;
    }
    *out = p;
    return 0;
}
