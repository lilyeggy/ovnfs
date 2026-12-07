#include "hook_internal.h"

/* A fixed number of private descriptions, never installed as virtual fds.
 * A slot is pinned for the whole application read. The identity belongs to
 * its exact OPEN ticket; a pathname is needed only to acquire a new slot. */
#define DONOR_SLOTS 16u
#define ROUTE_CHUNK (1u << 20)
typedef struct {
    uint64_t dev, ino, size, mtime;
    bool immutable;
} Identity;
typedef struct {
    pthread_mutex_t lock;
    const OfdHandle *owner;
    int fd;
    Identity identity;
    char *buffer; /* Lazily allocated; at most 1 MiB per cache slot. */
} DonorSlot;
static DonorSlot donors[DONOR_SLOTS];

static DonorSlot *cache_slot(const OfdHandle *o) {
    return &donors[o->ofd_id % DONOR_SLOTS];
}
static void evict(DonorSlot *s) {
    if (s->owner) {
        ovnfs_donor_close(s->fd);
        s->owner = NULL;
    }
}
void ovnfs_routes_init(void) {
    for (unsigned i = 0; i < DONOR_SLOTS; i++)
        pthread_mutex_init(&donors[i].lock, NULL);
}
void ovnfs_routes_flush(void) {
    /* All fd allocation gates are frozen: after we drop an owner, no reader
     * can refill that slot before the fork/exec/dup2 transaction finishes. */
    for (unsigned i = 0; i < DONOR_SLOTS; i++) {
        pthread_mutex_lock(&donors[i].lock);
        evict(&donors[i]);
        pthread_mutex_unlock(&donors[i].lock);
    }
}
void ovnfs_routes_child(void) {
    for (unsigned i = 0; i < DONOR_SLOTS; i++)
        donors[i].lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
}
void ovnfs_route_release(const OfdHandle *o) {
    DonorSlot *s = cache_slot(o);
    pthread_mutex_lock(&s->lock);
    if (s->owner == o)
        evict(s);
    pthread_mutex_unlock(&s->lock);
}
static bool current(const OvnfsEpochPage *ep, const OvnfsReadRoute *row, const OfdHandle *o) {
    uint32_t slot = o->checkout_slot;
    if (atomic_load(&row->seq) != o->route_seq || atomic_load(&ep->slot_life[slot]) != o->route_life ||
        atomic_load(&ep->slot_tree_epoch[slot]) != o->route_tree)
        return false;
    if (atomic_load(&ep->slot_any_epoch[slot]) == o->route_epoch)
        return true;
    const OvnfsRouteFilter *f = &o->route_filter;
    return f->mask &&
           (atomic_load(&ep->bucket_epoch[f->bucket]) == o->route_bucket ||
            ovnfs_route_clean(atomic_load(&ep->changed_words[f->word]), o->route_generation, f->mask));
}
static bool snapshot(const OvnfsEpochPage *ep, const OvnfsReadRoute *row, const OfdHandle *o,
                     Identity *d, char *path) {
    if (!o->route_seq || (o->route_seq & 1) || !current(ep, row, o) || atomic_load(&row->fid) != o->node_id ||
        atomic_load(&row->epoch) != o->route_epoch)
        return false;
    uint64_t n = atomic_load(&row->path_len);
    if (!n || n > sizeof(row->path_words))
        return false;
    d->dev = atomic_load(&row->dev);
    d->ino = atomic_load(&row->ino);
    d->size = atomic_load(&row->size);
    d->mtime = atomic_load(&row->mtime_ns);
    d->immutable = o->route_immutable;
    for (size_t i = 0; i < n; i += 8) {
        uint64_t word = atomic_load_explicit(&row->path_words[i / 8], memory_order_relaxed);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        word = __builtin_bswap64(word);
#endif
        memcpy(path + i, &word, 8);
    }
    path[n] = 0;
    atomic_thread_fence(memory_order_acquire);
    return current(ep, row, o) && path[0] == '/' && !memchr(path, 0, n);
}
static bool intact(int fd, const Identity *d) {
    struct stat s;
    if (OVNFS_REAL(fstat)(fd, &s) < 0 || !S_ISREG(s.st_mode) || (uint64_t)s.st_dev != d->dev ||
        (uint64_t)s.st_ino != d->ino || (uint64_t)s.st_size != d->size || (d->immutable && s.st_nlink != 1))
        return false;
#ifdef __APPLE__
    struct timespec mt = s.st_mtimespec;
#else
    struct timespec mt = s.st_mtim;
#endif
    return (uint64_t)mt.tv_sec * UINT64_C(1000000000) + (uint64_t)mt.tv_nsec == d->mtime;
}

/* Validate each staged chunk before publishing it. If a later chunk loses
 * its lease, return the committed prefix, never replay the original vector. */
static ssize_t guarded_read(DonorSlot *s, const OvnfsEpochPage *ep, const OvnfsReadRoute *row,
                            OfdHandle *o, const struct iovec *v, size_t len, off_t off) {
    uint64_t remaining = (uint64_t)off < s->identity.size ? s->identity.size - (uint64_t)off : 0;
    size_t wanted = remaining < len ? (size_t)remaining : len;
    char small[4096], *buf = small;
    if (wanted > sizeof(small)) {
        if (!s->buffer && !(s->buffer = malloc(ROUTE_CHUNK)))
            return OVNFS_ROUTE_MISS;
        buf = s->buffer;
    }
    OvnfsVec dst = {v, 0};
    size_t done = 0;
    do {
        size_t n = wanted - done < ROUTE_CHUNK ? wanted - done : ROUTE_CHUNK;
        if (!current(ep, row, o) ||
            OVNFS_REAL(pread)(s->fd, buf, n, off + (off_t)done) != (ssize_t)n ||
            !intact(s->fd, &s->identity) || ovnfs_route_epochs(true) != ep || !current(ep, row, o)) {
            if (!done)
                return OVNFS_ROUTE_MISS;
            evict(s);
            o->route_seq = 0;
            break;
        }
        ovnfs_vec_transfer(&dst, buf, n, false);
        done += n;
    } while (done < wanted);
    return (ssize_t)done;
}

static ssize_t transfer(DonorSlot *s, const OvnfsEpochPage *ep, const OvnfsReadRoute *row,
                        OfdHandle *o, const struct iovec *v, int cnt, size_t len, off_t off) {
    if (!o->route_immutable)
        return guarded_read(s, ep, row, o, v, len, off);
    /* Linearize at admission. Both the daemon OFD and this cache slot pin
     * the attested inode. Revocation after admission affects the next call;
     * never retry a native result (including partial success or EFAULT). */
    if (ovnfs_route_epochs(true) != ep || !current(ep, row, o))
        return OVNFS_ROUTE_MISS;
    if (!cnt) /* scalar wrapper's private iovec; never inspect a caller's iovecs here */
        return OVNFS_REAL(pread)(s->fd, v->iov_base, v->iov_len, off);
    return OVNFS_REAL(preadv)(s->fd, v, cnt, off);
}

/* Cold only. Don't deliver cancellation between the native open, its private
 * fd-table marker, and publication of the owner that will retire them both. */
static bool acquire_donor(DonorSlot *s, const OvnfsEpochPage *ep, const OvnfsReadRoute *row,
                          OfdHandle *o) {
    char path[sizeof(row->path_words) + 1];
    Identity d;
    if (!snapshot(ep, row, o, &d, path))
        return false;
    int cancel;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel);
    evict(s);
    int fd = ovnfs_donor_open(path);
    if (fd >= 0) {
        if (intact(fd, &d)) {
            s->fd = fd;
            s->identity = d;
            s->owner = o;
        } else
            ovnfs_donor_close(fd);
    }
    pthread_setcancelstate(cancel, NULL);
    return s->owner == o;
}
static ssize_t read_locked(DonorSlot *s, OfdHandle *o, const struct iovec *v, int cnt, size_t len,
                           off_t off) {
    ssize_t result = OVNFS_ROUTE_MISS;
    const OvnfsEpochPage *ep = ovnfs_route_epochs(false);
    if (!ep)
        goto out;
    const OvnfsReadRoute *row = &ep->routes[(o->node_id * UINT64_C(0x9e3779b97f4a7c15)) >> 54];
    if (s->owner != o && !acquire_donor(s, ep, row, o))
        goto out;

    result = transfer(s, ep, row, o, v, cnt, len, off);
out:
    if (result == OVNFS_ROUTE_MISS && s->owner == o)
        evict(s);
    return result;
}
static void cancel_route(void *arg) {
    OfdHandle *o = arg;
    pthread_mutex_unlock(&cache_slot(o)->lock);
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
    /* Unwinding bypasses the normal interposer return. Application cleanup
     * can immediately read or close this very virtual descriptor. */
    g_ovnfs_in_hook = 0;
}
ssize_t ovnfs_route_read(OfdHandle *o, const struct iovec *v, int cnt, size_t len, off_t off) {
    DonorSlot *s = cache_slot(o);
    ssize_t result;
    pthread_mutex_lock(&s->lock);
    /* One frame for all three owners; neither mutex acquisition is a
     * cancellation point. No per-chunk cleanup or cancellation-state flips. */
    pthread_cleanup_push(cancel_route, o);
    result = read_locked(s, o, v, cnt, len, off);
    pthread_cleanup_pop(0);
    pthread_mutex_unlock(&s->lock);
    return result;
}
