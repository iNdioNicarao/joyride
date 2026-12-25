/*
 * mem_guard.c - Guarded Win32 heap & virtual-memory HLE shims.
 *
 * Registered ahead of win32hle's default kernel32 allocator shims so every
 * guest HeapAlloc / LocalAlloc / GlobalAlloc / VirtualAlloc(NULL, ...)
 * receives a zeroed, readable front and back guard apron. Legacy 1997 DOS/Win95
 * engines (such as GTA 1's .CMP column lookup sub_00438900 stepping -0x400
 * bytes before the table base when a car touches row y = 0) read zeroes from
 * the guard apron instead of raising SIGBUS at a PROT_NONE page boundary.
 *
 * All tracking metadata lives host-side in a dynamic hash table so every byte
 * immediately before user_ptr and after user_ptr + size stays pure zero.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "win32hle.h"
#include "joyride_hle.h"

/* Tunable front/back zeroed readable guard apron sizes (bytes). */
#define HLE_GUARD_APRON_BYTES    16384u  /* 16 KB front & back for Heap/Local/Global */
#define HLE_VM_GUARD_APRON_BYTES 65536u  /* 64 KB front & back for VirtualAlloc(0, ...) */

#define HEAP_ZERO_MEMORY           0x00000008u
#define HEAP_REALLOC_IN_PLACE_ONLY 0x00000010u
#define ERROR_NOT_ENOUGH_MEMORY    8u
#define ERROR_INVALID_PARAMETER    87u
#define MEM_COMMIT                 0x1000u
#define MEM_DECOMMIT               0x4000u
#define MEM_RELEASE                0x8000u

/* ---- host-side open-addressed hash table for guarded heap blocks --------- */

typedef struct {
    uint32_t user_va;   /* 0 = empty, 1 = tombstone */
    uint32_t raw_va;
    uint32_t user_size;
    uint32_t body_size;
} guard_slot_t;

static pthread_mutex_t g_guard_mu = PTHREAD_MUTEX_INITIALIZER;
static guard_slot_t   *g_tbl;
static uint32_t        g_cap;      /* power of 2 */
static uint32_t        g_used;     /* active entries */
static uint32_t        g_fill;     /* active + tombstones */

static inline uint32_t hash_va(uint32_t va) {
    va ^= va >> 16;
    va *= 0x7FEB352Du;
    va ^= va >> 15;
    va *= 0x846CA68Bu;
    va ^= va >> 16;
    return va;
}

static int tbl_grow(uint32_t new_cap) {
    guard_slot_t *nt = calloc(new_cap, sizeof *nt);
    if (!nt) return 0;
    uint32_t mask = new_cap - 1u;
    for (uint32_t i = 0; i < g_cap; i++) {
        uint32_t k = g_tbl[i].user_va;
        if (k <= 1u) continue;
        uint32_t idx = hash_va(k) & mask;
        while (nt[idx].user_va) idx = (idx + 1u) & mask;
        nt[idx] = g_tbl[i];
    }
    free(g_tbl);
    g_tbl = nt;
    g_cap = new_cap;
    g_fill = g_used;
    return 1;
}

static int tbl_insert(uint32_t user_va, uint32_t raw_va, uint32_t user_size, uint32_t body_size) {
    if (!g_tbl) {
        if (!tbl_grow(16384u)) return 0;
    } else if ((g_fill + 1u) * 10u >= g_cap * 7u) {
        uint32_t target = (g_used * 10u >= g_cap * 5u) ? (g_cap * 2u) : g_cap;
        if (!tbl_grow(target)) return 0;
    }
    uint32_t mask = g_cap - 1u;
    uint32_t idx = hash_va(user_va) & mask;
    uint32_t tomb = UINT32_MAX;
    for (;;) {
        uint32_t k = g_tbl[idx].user_va;
        if (k == 0u) {
            uint32_t dst = (tomb != UINT32_MAX) ? tomb : idx;
            g_tbl[dst] = (guard_slot_t){ user_va, raw_va, user_size, body_size };
            g_used++;
            if (tomb == UINT32_MAX) g_fill++;
            return 1;
        }
        if (k == 1u && tomb == UINT32_MAX) tomb = idx;
        else if (k == user_va) {
            g_tbl[idx] = (guard_slot_t){ user_va, raw_va, user_size, body_size };
            return 1;
        }
        idx = (idx + 1u) & mask;
    }
}

static guard_slot_t *tbl_find(uint32_t user_va) {
    if (!g_tbl || user_va <= 1u) return NULL;
    uint32_t mask = g_cap - 1u;
    uint32_t idx = hash_va(user_va) & mask;
    for (;;) {
        uint32_t k = g_tbl[idx].user_va;
        if (k == 0u) return NULL;
        if (k == user_va) return &g_tbl[idx];
        idx = (idx + 1u) & mask;
    }
}

static int tbl_remove(uint32_t user_va, guard_slot_t *out) {
    guard_slot_t *s = tbl_find(user_va);
    if (!s) return 0;
    if (out) *out = *s;
    s->user_va = 1u; /* tombstone */
    g_used--;
    return 1;
}

/* ---- guarded heap operations --------------------------------------------- */

static void *guarded_alloc(uint32_t size, int zero) {
    (void)zero;
    if (size > 0x60000000u) return NULL;
    uint32_t body = size ? ((size + 15u) & ~15u) : 16u;
    uint32_t total = HLE_GUARD_APRON_BYTES + body + HLE_GUARD_APRON_BYTES;
    uint8_t *raw = (uint8_t *)hle_heap_alloc(total, 1);
    if (!raw) return NULL;
    uint8_t *user = raw + HLE_GUARD_APRON_BYTES;
    uint32_t raw_va = hle_va(raw);
    uint32_t user_va = hle_va(user);

    pthread_mutex_lock(&g_guard_mu);
    int ok = tbl_insert(user_va, raw_va, size, body);
    pthread_mutex_unlock(&g_guard_mu);
    if (!ok) {
        hle_heap_free(raw);
        return NULL;
    }
    return user;
}

static void guarded_free(void *u) {
    if (!u) return;
    uint32_t user_va = hle_va(u);
    guard_slot_t slot;
    pthread_mutex_lock(&g_guard_mu);
    int found = tbl_remove(user_va, &slot);
    pthread_mutex_unlock(&g_guard_mu);
    if (found) {
        hle_heap_free(hle_ptr(slot.raw_va));
    } else if (hle_heap_ok(u)) {
        hle_heap_free(u);
    }
}

static int guarded_ok(const void *u, uint32_t *size_out) {
    if (!u) return 0;
    uint32_t user_va = hle_va(u);
    pthread_mutex_lock(&g_guard_mu);
    guard_slot_t *s = tbl_find(user_va);
    if (s) {
        if (size_out) *size_out = s->user_size;
        pthread_mutex_unlock(&g_guard_mu);
        return 1;
    }
    pthread_mutex_unlock(&g_guard_mu);
    if (hle_heap_ok(u)) {
        if (size_out) *size_out = hle_heap_size(u);
        return 1;
    }
    return 0;
}

static void *guarded_realloc(void *u, uint32_t n, int zero, int in_place_only) {
    if (!u) return in_place_only ? NULL : guarded_alloc(n, zero);
    if (n > 0x60000000u) return NULL;

    uint32_t user_va = hle_va(u);
    uint32_t old_size = 0, body_size = 0;
    int is_guarded = 0;
    pthread_mutex_lock(&g_guard_mu);
    guard_slot_t *s = tbl_find(user_va);
    if (s) {
        is_guarded = 1;
        old_size = s->user_size;
        body_size = s->body_size;
        if (n <= body_size) {
            if (n > old_size) {
                memset((uint8_t *)u + old_size, 0, n - old_size);
            } else if (n < old_size) {
                memset((uint8_t *)u + n, 0, old_size - n);
            }
            s->user_size = n;
            pthread_mutex_unlock(&g_guard_mu);
            return u;
        }
    }
    pthread_mutex_unlock(&g_guard_mu);

    if (is_guarded) {
        if (in_place_only) return NULL;
        void *nu = guarded_alloc(n, 1);
        if (!nu) return NULL;
        if (old_size) memcpy(nu, u, old_size < n ? old_size : n);
        guarded_free(u);
        return nu;
    }

    /* Fallback for an unguarded block allocated internally via hle_heap_alloc. */
    if (!hle_heap_ok(u)) return NULL;
    if (in_place_only) {
        if (n > hle_heap_size(u)) return NULL;
        hle_heap_resize(u, n);
        return u;
    }
    return hle_heap_realloc(u, n, zero);
}

/* ---- Heap / Local / Global Win32 shims ----------------------------------- */

static void g_HeapAlloc(void) {
    void *p = guarded_alloc(A32(2), (A32(1) & HEAP_ZERO_MEMORY) != 0);
    if (!p) hle_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    RETP(p, 3);
}

static void g_HeapFree(void) {
    guarded_free(APTR(2));
    RET(1, 3);
}

static void g_HeapReAlloc(void) {
    uint32_t fl = A32(1), n = A32(3);
    void *p = guarded_realloc(APTR(2), n, (fl & HEAP_ZERO_MEMORY) != 0,
                              (fl & HEAP_REALLOC_IN_PLACE_ONLY) != 0);
    if (!p) hle_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    RETP(p, 4);
}

static void g_HeapSize(void) {
    uint32_t sz = 0;
    RET(guarded_ok(APTR(2), &sz) ? sz : 0xFFFFFFFFu, 3);
}

static void g_LocalAlloc(void) {
    void *p = guarded_alloc(A32(1), (A32(0) & 0x40u) != 0);
    if (!p) hle_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    RETP(p, 2);
}
static void g_LocalFree(void)    { guarded_free(APTR(0)); RET(0, 1); }
static void g_LocalReAlloc(void) { RETP(guarded_realloc(APTR(0), A32(1), (A32(2) & 0x40u) != 0, 0), 3); }
static void g_LocalSize(void) {
    uint32_t sz = 0;
    RET(guarded_ok(APTR(0), &sz) ? sz : 0u, 1);
}

static void g_GlobalAlloc(void) {
    void *p = guarded_alloc(A32(1), (A32(0) & 0x40u) != 0);
    if (!p) hle_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    RETP(p, 2);
}
static void g_GlobalFree(void)    { guarded_free(APTR(0)); RET(0, 1); }
static void g_GlobalReAlloc(void) { RETP(guarded_realloc(APTR(0), A32(1), (A32(2) & 0x40u) != 0, 0), 3); }
static void g_GlobalSize(void) {
    uint32_t sz = 0;
    RET(guarded_ok(APTR(0), &sz) ? sz : 0u, 1);
}

/* ---- guarded VirtualAlloc / VirtualFree / VirtualQuery ------------------- */

#define MAX_VM_REGIONS 1024
typedef struct {
    uint32_t raw_base, raw_size;
    uint32_t user_base, user_size;
} vm_region_t;
static vm_region_t g_vm_region[MAX_VM_REGIONS];

static int vm_region_of(uint32_t a) {
    for (int i = 0; i < MAX_VM_REGIONS; i++) {
        if (g_vm_region[i].user_size &&
            a >= g_vm_region[i].user_base &&
            a - g_vm_region[i].user_base < g_vm_region[i].user_size)
            return i;
    }
    return -1;
}

static void g_VirtualAlloc(void) {
    uint32_t addr = A32(0), raw_req = A32(1), type = A32(2);
    (void)type;
    uint32_t size = (raw_req + 0xFFFu) & ~0xFFFu;
    if (addr && vm_region_of(addr) >= 0) {
        RET(addr & ~0xFFFu, 4);
    }
    if (!size || size > 0x60000000u) {
        hle_set_last_error(ERROR_INVALID_PARAMETER);
        RET(0, 4);
    }
    uint32_t p = 0, user_base = 0, raw_size = size;
    if (addr == 0u) {
        /* Pad with 64 KB zeroed front & back aprons while keeping 64 KB Win32 alignment. */
        raw_size = size + 2u * HLE_VM_GUARD_APRON_BYTES;
        p = hle_vm_reserve(0u, raw_size);
        if (!p) { hle_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0, 4); }
        user_base = p + HLE_VM_GUARD_APRON_BYTES;
    } else {
        /* Explicit fixed base address requested: preserve exact base without shifting. */
        p = hle_vm_reserve(addr, size);
        if (!p) { hle_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0, 4); }
        user_base = p;
    }
    for (int i = 0; i < MAX_VM_REGIONS; i++) {
        if (!g_vm_region[i].user_size) {
            g_vm_region[i] = (vm_region_t){ p, raw_size, user_base, size };
            break;
        }
    }
    RET(user_base, 4);
}

static void g_VirtualFree(void) {
    uint32_t addr = A32(0), size = A32(1), type = A32(2);
    int i = vm_region_of(addr);
    if (i < 0) { hle_set_last_error(ERROR_INVALID_PARAMETER); RET(0, 3); }
    if (type & MEM_RELEASE) {
        if (addr != g_vm_region[i].user_base || size) {
            hle_set_last_error(ERROR_INVALID_PARAMETER);
            RET(0, 3);
        }
        hle_vm_release(g_vm_region[i].raw_base, g_vm_region[i].raw_size);
        g_vm_region[i].user_size = 0;
        g_vm_region[i].raw_size = 0;
    } else if (type & MEM_DECOMMIT) {
        uint32_t a = addr & ~0xFFFu;
        uint32_t lim = g_vm_region[i].user_base + g_vm_region[i].user_size;
        uint32_t end = size ? ((addr + size + 0xFFFu) & ~0xFFFu) : lim;
        if (end > lim) end = lim;
        if (end > a) hle_vm_zero(a, end - a);
    }
    RET(1, 3);
}

static void g_VirtualQuery(void) {
    uint32_t a = A32(0), m = A32(1);
    int i = vm_region_of(a);
    if (!m || A32(2) < 28u) RET(0, 3);
    MEM32(m)      = a & ~0xFFFu;
    MEM32(m + 4)  = i >= 0 ? g_vm_region[i].user_base : (a & ~0xFFFFu);
    MEM32(m + 8)  = 0x04u;
    MEM32(m + 12) = i >= 0 ? (g_vm_region[i].user_base + g_vm_region[i].user_size - (a & ~0xFFFu)) : 0x1000u;
    MEM32(m + 16) = MEM_COMMIT;
    MEM32(m + 20) = 0x04u;
    MEM32(m + 24) = 0x20000u;
    RET(28, 3);
}

const win32hle_shim joyride_mem_guard[] = {
    { "HeapAlloc",    g_HeapAlloc },
    { "HeapReAlloc",  g_HeapReAlloc },
    { "HeapFree",     g_HeapFree },
    { "HeapSize",     g_HeapSize },
    { "LocalAlloc",   g_LocalAlloc },
    { "LocalReAlloc", g_LocalReAlloc },
    { "LocalFree",    g_LocalFree },
    { "LocalSize",    g_LocalSize },
    { "GlobalAlloc",  g_GlobalAlloc },
    { "GlobalReAlloc",g_GlobalReAlloc },
    { "GlobalFree",   g_GlobalFree },
    { "GlobalSize",   g_GlobalSize },
    { "VirtualAlloc", g_VirtualAlloc },
    { "VirtualFree",  g_VirtualFree },
    { "VirtualQuery", g_VirtualQuery },
    { NULL, NULL },
};
