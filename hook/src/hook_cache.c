#include "hook_internal.h"

#define ENTRIES 8192u
#define PROBES 4u
/* Atomic payload words make speculative seqlock reads well-defined in C11. */
typedef struct {
    uint64_t hash, parent_epoch;
    OvnfsAttr attr;
    uint32_t len;
    uint8_t neg, nofollow;
    char path[PATH_MAX];
} Value;
typedef struct {
    _Alignas(128) _Atomic uint64_t seq;
    _Atomic uint64_t word[(sizeof(Value) + 7) / 8];
} Entry;
static _Atomic(Entry *) table;
static uint64_t key(const char *p, size_t n, bool nofollow) {
    uint64_t h = 14695981039346656037ULL;
    while (n--)
        h = (h ^ (uint8_t)*p++) * 1099511628211ULL;
    return (h ^ (uint64_t)nofollow) * 1099511628211ULL;
}
void ovnfs_cache_init(void) {
    if (table)
        return;
    Entry *t = OVNFS_REAL(mmap)(NULL, sizeof(Entry) * ENTRIES, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANON, -1, 0);
    if (t == MAP_FAILED)
        return;
    Entry *empty = NULL;
    if (!atomic_compare_exchange_strong(&table, &empty, t))
        OVNFS_REAL(munmap)(t, sizeof(Entry) * ENTRIES);
}
/* Child has a private copy and no readers; discard any half-published entry. */
void ovnfs_cache_reset(void) {
    Entry *old = atomic_exchange(&table, NULL);
    if (old)
        OVNFS_REAL(munmap)(old, sizeof(Entry) * ENTRIES);
}
static size_t words(size_t n) {
    return (offsetof(Value, path) + n + 7) / 8;
}
static bool snapshot(Entry *e, uint64_t h, const char *p, size_t n, bool nf, Value *v,
                     uint64_t *version) {
    uint64_t seq = atomic_load_explicit(&e->seq, memory_order_acquire);
    if (!seq || (seq & 1) || atomic_load_explicit(e->word, memory_order_relaxed) != h)
        return false;
    for (size_t i = 0; i < words(n); i++) {
        uint64_t w = atomic_load_explicit(e->word + i, memory_order_relaxed);
        memcpy((char *)v + i * 8, &w, 8);
    }
    atomic_thread_fence(memory_order_acquire);
    *version = seq;
    return seq == atomic_load_explicit(&e->seq, memory_order_relaxed) && v->len == n &&
           v->nofollow == nf && !memcmp(v->path, p, n);
}
static uint32_t parent_bucket(const char *p, size_t n) {
    while (n && p[n - 1] != '/')
        n--;
    return ovnfs_path_bucket(p, n ? n - 1 : 0);
}
int ovnfs_cache_lookup(const char *p, size_t n, bool nf, OvnfsAttr *a, int *err) {
    Entry *t = table;
    const OvnfsEpochPage *ep = ovnfs_epochs();
    if (!t || !ep || n >= PATH_MAX)
        return 0;
    uint64_t h = key(p, n, nf);
    Value v;
    uint64_t seq;
    for (unsigned j = 0; j < PROBES; j++) {
        Entry *e = t + ((h + j) & (ENTRIES - 1));
        if (!snapshot(e, h, p, n, nf, &v, &seq))
            continue;
        uint32_t s = v.attr.checkout_slot;
        if (s >= OVNFS_SLOT_COUNT)
            return 0;
        if (atomic_load(&ep->slot_any_epoch[s]) != v.attr.slot_any_epoch &&
            ((!v.neg && S_ISREG(v.attr.mode) && v.attr.nlink > 1) ||
             ep->slot_life[s] != v.attr.checkout_life ||
             ep->slot_tree_epoch[s] != v.attr.slot_tree_epoch ||
             ep->bucket_epoch[ovnfs_path_bucket(p, n)] != v.attr.bucket_epoch ||
             (v.neg && ep->bucket_epoch[parent_bucket(p, n)] != v.parent_epoch)))
            return 0;
        if (a)
            *a = v.attr;
        if (err)
            *err = v.neg ? ENOENT : 0;
        return 1;
    }
    return 0;
}
static void save(const char *p, size_t n, bool nf, const OvnfsAttr *a, bool neg, uint64_t parent) {
    if (n >= PATH_MAX || a->checkout_slot >= OVNFS_SLOT_COUNT)
        return;
    if (!table)
        ovnfs_cache_init();
    Entry *t = table;
    if (!t)
        return;
    uint64_t h = key(p, n, nf);
    Value v = {
        .hash = h, .len = (uint32_t)n, .attr = *a, .neg = neg, .nofollow = nf, .parent_epoch = parent};
    memcpy(v.path, p, n);
    for (unsigned j = 0; j < PROBES; j++) {
        Entry *e = t + ((h + j) & (ENTRIES - 1));
        uint64_t s = atomic_load(&e->seq);
        if (s & 1 || (j + 1 < PROBES && s && atomic_load(e->word) != h))
            continue;
        if (!atomic_compare_exchange_strong(&e->seq, &s, s + 1))
            continue;
        atomic_thread_fence(memory_order_release);
        for (size_t i = 0; i < words(n); i++) {
            uint64_t w;
            memcpy(&w, (char *)&v + i * 8, 8);
            atomic_store_explicit(e->word + i, w, memory_order_relaxed);
        }
        atomic_store_explicit(&e->seq, s + 2, memory_order_release);
        return;
    }
}
void ovnfs_cache_put_attr(const char *p, size_t n, bool nf, const OvnfsAttr *a) {
    save(p, n, nf, a, false, 0);
}
void ovnfs_cache_put_neg(const char *p, size_t n, uint32_t slot, uint32_t life, uint64_t tree,
                         uint64_t parent, uint64_t self, uint64_t any) {
    OvnfsAttr a = {.checkout_slot = slot,
                   .checkout_life = life,
                   .slot_tree_epoch = tree,
                   .bucket_epoch = self,
                   .slot_any_epoch = any};
    save(p, n, true, &a, true, parent);
    save(p, n, false, &a, true, parent);
}
void ovnfs_cache_invalidate_local(const char *p, size_t n) {
    Entry *t = table;
    if (!t || n >= PATH_MAX)
        return;
    for (int f = 0; f <= 1; f++) {
        uint64_t h = key(p, n, f);
        for (unsigned j = 0; j < PROBES; j++) {
            Entry *e = t + ((h + j) & (ENTRIES - 1));
            uint64_t seq;
            Value v;
            if (snapshot(e, h, p, n, f, &v, &seq) &&
                atomic_compare_exchange_strong(&e->seq, &seq, seq + 1)) {
                atomic_store(e->word, ~h);
                atomic_store(&e->seq, seq + 2);
            }
        }
    }
}
