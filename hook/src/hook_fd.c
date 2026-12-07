#include "hook_internal.h"
#include <inttypes.h>
#ifdef __linux__
#include <sys/syscall.h>
#else
extern int native_nc_close(int fd) __asm__("_close$NOCANCEL");
#endif

#define WIDTH 1024u
#define ROWS 64u
typedef struct {
    _Atomic(OfdHandle *) ofd;
    _Atomic uint32_t flags;
    _Atomic bool donor;
} Slot;
typedef struct {
    Slot slots[WIDTH];
} Leaf;
typedef struct {
    _Alignas(128) pthread_rwlock_t rw;
    pthread_mutex_t mutate, allocate;
} Stripe;
static _Atomic(Leaf *) rows[ROWS];
static Stripe stripes[64];
static _Thread_local int share_error;
static _Thread_local unsigned freeze_depth;
static _Atomic unsigned next_allocator;
/* Protect kernel fd allocation/retirement and its private slot marker as one
 * transition against close/dup even when the caller guesses the hidden fd. */
static pthread_rwlock_t donor_open_mu = PTHREAD_RWLOCK_INITIALIZER;
static _Thread_local int allocator = -1;
/* Unnumbered allocations hold their own gate from the native syscall through
 * publication. Snapshot/dup2 takes all allocation gates before mutation gates. */
static pthread_mutex_t *allocation_gate(void) {
    if (allocator < 0)
        allocator = (int)(atomic_fetch_add(&next_allocator, 1) & 63);
    return &stripes[allocator].allocate;
}
static void enter_allocation(void) {
    if (!freeze_depth)
        pthread_mutex_lock(allocation_gate());
}
static void leave_allocation(void) {
    if (!freeze_depth)
        pthread_mutex_unlock(&stripes[allocator].allocate);
}
static void mutate(int fd) {
    if (!freeze_depth)
        pthread_mutex_lock(&stripes[(unsigned)fd & 63].mutate);
}
static void unmutate(int fd) {
    if (!freeze_depth)
        pthread_mutex_unlock(&stripes[(unsigned)fd & 63].mutate);
}
static pthread_mutex_t sentinel_mu = PTHREAD_MUTEX_INITIALIZER;
void ovnfs_fd_init(void) {
    ovnfs_routes_init();
    for (size_t i = 0; i < 64; i++) {
        pthread_rwlock_init(&stripes[i].rw, NULL);
        pthread_mutex_init(&stripes[i].mutate, NULL);
        pthread_mutex_init(&stripes[i].allocate, NULL);
    }
}
void ovnfs_fd_freeze_table(void) {
    if (freeze_depth++)
        return;
    for (unsigned i = 0; i < 64; i++)
        pthread_mutex_lock(&stripes[i].allocate);
    for (unsigned i = 0; i < 64; i++)
        pthread_mutex_lock(&stripes[i].mutate);
    ovnfs_routes_flush();
}
void ovnfs_fd_thaw_table(void) {
    if (--freeze_depth)
        return;
    for (unsigned i = 64; i;)
        pthread_mutex_unlock(&stripes[--i].mutate);
    for (unsigned i = 64; i;)
        pthread_mutex_unlock(&stripes[--i].allocate);
}
static Slot *slot(int fd, bool alloc) {
    unsigned n = (unsigned)fd / WIDTH;
    if (n >= ROWS) {
        if (alloc)
            errno = EMFILE;
        return NULL;
    }
    Leaf *l = atomic_load(&rows[n]);
    if (!l && alloc) {
        Leaf *v = calloc(1, sizeof(*v));
        if (!v)
            return NULL;
        if (atomic_compare_exchange_strong(&rows[n], &l, v))
            l = v;
        else
            free(v);
    }
    return l ? &l->slots[fd % WIDTH] : NULL;
}
bool ovnfs_donor_private(int fd) {
    Slot *s = slot(fd, false);
    return s && atomic_load(&s->donor);
}
int ovnfs_donor_open(const char *path) {
    /* The reader holds io_lock. If a fork/dup2 is already freezing the table,
     * do not wait for its allocation gate: it may be waiting for this OFD. */
    if (freeze_depth || pthread_mutex_trylock(allocation_gate()))
        return -1;
    pthread_rwlock_wrlock(&donor_open_mu);
    int fd = OVNFS_REAL(open)(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0 && fd <= STDERR_FILENO) {
        int n = OVNFS_REAL(fcntl)(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        OVNFS_REAL(close)(fd);
        fd = n;
    }
    if (fd >= 0) {
        Slot *s = slot(fd, true);
        if (s)
            atomic_store(&s->donor, true);
        else {
            OVNFS_REAL(close)(fd);
            fd = -1;
        }
    }
    pthread_rwlock_unlock(&donor_open_mu);
    leave_allocation();
    return fd;
}
void ovnfs_donor_close(int fd) {
    pthread_rwlock_wrlock(&donor_open_mu);
    atomic_store(&slot(fd, false)->donor, false);
    /* Eviction also runs during fork/dup2 and final release. Never deliver
     * thread cancellation while holding the cache or fd publication locks. */
#ifdef __linux__
    (void)syscall(SYS_close, fd);
#else
    (void)native_nc_close(fd);
#endif
    pthread_rwlock_unlock(&donor_open_mu);
}
int ovnfs_fd_alloc_sentinel(int cloexec) {
    pthread_mutex_lock(&sentinel_mu);
    int fd = OVNFS_REAL(fcntl)(g_ovnfs_sentinel_fd, cloexec ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
    pthread_mutex_unlock(&sentinel_mu);
    return fd;
}
int ovnfs_fd_relocate_sentinel(int fd) {
    pthread_mutex_lock(&sentinel_mu);
    int r = 0;
    if (fd >= 0 && fd == g_ovnfs_sentinel_fd) {
        int n = OVNFS_REAL(fcntl)(fd, F_DUPFD_CLOEXEC, 3);
        if (n < 0)
            r = -1;
        else {
            __atomic_store_n(&g_ovnfs_sentinel_fd, n, __ATOMIC_RELEASE);
            OVNFS_REAL(close)(fd);
        }
    }
    pthread_mutex_unlock(&sentinel_mu);
    return r;
}
OfdHandle *ovnfs_ofd_new(uint64_t id, uint64_t node, uint32_t kind, uint32_t co, uint32_t flags,
                         const char *p) {
    size_t n = strlen(p);
    if (n >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    OfdHandle *o = calloc(1, sizeof(*o) + n + 1);
    if (!o)
        return NULL;
    int e = pthread_mutex_init(&o->io_lock, NULL);
    if (e) {
        free(o);
        errno = e;
        return NULL;
    }
    o->refcnt = 1;
    o->kind = kind;
    o->ofd_id = id;
    o->node_id = node;
    o->checkout_slot = co;
    o->open_flags = flags;
    o->path_len = (uint16_t)n;
    memcpy(o->path, p, n + 1);
    return o;
}
OfdHandle *ovnfs_fd_acquire(int fd) {
    Slot *s = slot(fd, false);
    if (!s || !atomic_load_explicit(&s->ofd, memory_order_acquire))
        return NULL;
    pthread_rwlock_t *l = &stripes[fd & 63].rw;
    pthread_rwlock_rdlock(l);
    OfdHandle *o = atomic_load(&s->ofd);
    if (o)
        atomic_fetch_add_explicit(&o->refcnt, 1, memory_order_relaxed);
    pthread_rwlock_unlock(l);
    return o;
}
void ovnfs_ofd_release(OfdHandle *o) {
    if (!o || atomic_fetch_sub(&o->refcnt, 1) != 1)
        return;
    /* A reader, not close(), may drop the last reference. Only that reader
     * has to mask cancellation for the final queue transaction. */
    int cancel, saved = errno;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel);
    if (o->route_seq)
        ovnfs_route_release(o);
    ovnfs_shm_drain_ofd(o);
    ovnfs_ra_discard(o);
    (void)ovnfs_shm_submit_sync(-1, &(OvnfsSqe){.opcode = OP_CLOSE_OFD, .ofd_id = o->ofd_id}, NULL);
    ovnfs_dir_listing_free(o->listing);
    pthread_mutex_destroy(&o->io_lock);
    free(o);
    ovnfs_restore_hook_cancel(cancel, false);
    errno = saved;
}
int ovnfs_fd_install(int fd, OfdHandle *o, uint32_t flags) {
    Slot *s = slot(fd, true);
    if (!s)
        return -1;
    if (!freeze_depth)
        pthread_mutex_lock(&stripes[fd & 63].mutate);
    pthread_rwlock_t *l = &stripes[fd & 63].rw;
    pthread_rwlock_wrlock(l);
    atomic_fetch_add(&o->refcnt, 1);
    OfdHandle *old = atomic_exchange(&s->ofd, o);
    atomic_store(&s->flags, flags);
    pthread_rwlock_unlock(l);
    if (!freeze_depth)
        pthread_mutex_unlock(&stripes[fd & 63].mutate);
    ovnfs_ofd_release(old);
    return 0;
}
void ovnfs_fd_remove(int fd) {
    Slot *s = slot(fd, false);
    if (!s)
        return;
    if (!freeze_depth)
        pthread_mutex_lock(&stripes[fd & 63].mutate);
    pthread_rwlock_t *l = &stripes[fd & 63].rw;
    pthread_rwlock_wrlock(l);
    OfdHandle *o = atomic_exchange(&s->ofd, NULL);
    atomic_store(&s->flags, 0);
    pthread_rwlock_unlock(l);
    if (!freeze_depth)
        pthread_mutex_unlock(&stripes[fd & 63].mutate);
    ovnfs_ofd_release(o);
}
int ovnfs_fd_dup_slot(int src, int dst, uint32_t flags) {
    OfdHandle *o = ovnfs_fd_acquire(src);
    if (!o) {
        ovnfs_fd_remove(dst);
        return 0;
    }
    int r = ovnfs_fd_install(dst, o, flags);
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_fd_publish_new(OfdHandle *o, bool cloexec) {
    enter_allocation();
    int fd = ovnfs_fd_alloc_sentinel(cloexec);
    if (fd >= 0 && ovnfs_fd_install(fd, o, cloexec ? FD_CLOEXEC : 0)) {
        int e = errno;
        OVNFS_REAL(close)(fd);
        fd = ovnfs_fail(e);
    }
    leave_allocation();
    return fd;
}
static bool private_fd(int fd) {
    return fd >= 0 && (fd == __atomic_load_n(&g_ovnfs_sentinel_fd, __ATOMIC_ACQUIRE) ||
                       ovnfs_shm_private_fd(fd) || ovnfs_donor_private(fd));
}
int ovnfs_impl_dup_min(int src, int minfd, bool cloexec) {
    if (private_fd(src))
        return ovnfs_fail(EBADF);
    enter_allocation();
    mutate(src);
    OfdHandle *o = ovnfs_fd_acquire(src);
    pthread_rwlock_rdlock(&donor_open_mu);
    int dst = ovnfs_donor_private(src)
                  ? ovnfs_fail(EBADF)
                  : OVNFS_REAL(fcntl)(src, cloexec ? F_DUPFD_CLOEXEC : F_DUPFD, minfd);
    pthread_rwlock_unlock(&donor_open_mu);
    unmutate(src);
    if (dst >= 0 && o && ovnfs_fd_install(dst, o, cloexec ? FD_CLOEXEC : 0)) {
        int e = errno;
        OVNFS_REAL(close)(dst);
        dst = ovnfs_fail(e);
    }
    leave_allocation();
    ovnfs_ofd_release(o);
    return dst;
}
int ovnfs_impl_dup_to(int src, int dst, int flags, bool three) {
    if (src < 0 || dst < 0 || private_fd(src))
        return ovnfs_fail(EBADF);
    if ((flags & ~O_CLOEXEC) || (three && src == dst))
        return ovnfs_fail(EINVAL);
    if (src == dst)
        return OVNFS_REAL(dup2)(src, dst);
    ovnfs_fd_freeze_table();
    OfdHandle *o = ovnfs_fd_acquire(src), *old = NULL;
    int r = -1;
    /* Reserve the table leaf before the destructive kernel operation. */
    Slot *s = slot(dst, o != NULL);
    if ((o && !s) || OVNFS_REAL(fcntl)(src, F_GETFD) < 0 ||
        (private_fd(dst) && ovnfs_shm_relocate_private_fd(dst) < 0))
        goto done;
    pthread_rwlock_t *l = &stripes[dst & 63].rw;
    pthread_rwlock_wrlock(l);
#ifdef __linux__
    if (three)
        r = OVNFS_NEXT(dup3)(src, dst, flags);
    else
#endif
        r = OVNFS_REAL(dup2)(src, dst);
    if (r >= 0 && s) {
        old = atomic_exchange(&s->ofd, o);
        atomic_store(&s->flags, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
        o = NULL; /* Consume the transient source reference as the new slot reference. */
    }
    pthread_rwlock_unlock(l);
done:
    ovnfs_fd_thaw_table();
    ovnfs_ofd_release(old);
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_fd_set_native_flags(int fd, int flags) {
    mutate(fd);
    pthread_rwlock_rdlock(&donor_open_mu);
    int r = ovnfs_donor_private(fd) ? ovnfs_fail(EBADF) : OVNFS_REAL(fcntl)(fd, F_SETFD, flags);
    pthread_rwlock_unlock(&donor_open_mu);
    if (!r)
        ovnfs_fd_set_flags(fd, (uint32_t)flags & FD_CLOEXEC);
    unmutate(fd);
    return r;
}
int ovnfs_fd_close_native(int fd, OfdHandle **old) {
    *old = NULL;
    mutate(fd);
    Slot *s = slot(fd, false);
    pthread_rwlock_t *l = &stripes[(unsigned)fd & 63].rw;
    if (s)
        pthread_rwlock_wrlock(l);
    pthread_rwlock_rdlock(&donor_open_mu);
    bool donor = ovnfs_donor_private(fd);
    int r = donor ? ovnfs_fail(EBADF) : OVNFS_REAL(close)(fd);
    pthread_rwlock_unlock(&donor_open_mu);
    if (s && !donor) {
        *old = atomic_exchange(&s->ofd, NULL);
        atomic_store(&s->flags, 0);
    }
    if (s)
        pthread_rwlock_unlock(l);
    unmutate(fd);
    return r;
}
uint32_t ovnfs_fd_get_flags(int fd) {
    Slot *s = slot(fd, false);
    return s ? atomic_load(&s->flags) : 0;
}
void ovnfs_fd_set_flags(int fd, uint32_t f) {
    Slot *s = slot(fd, false);
    if (s)
        atomic_store(&s->flags, f);
}
static int next_fd(int fd) {
    for (; fd < (int)(WIDTH * ROWS); fd++) {
        Leaf *l = atomic_load(&rows[(unsigned)fd / WIDTH]);
        if (!l) {
            fd |= WIDTH - 1;
            continue;
        }
        if (l->slots[fd % WIDTH].ofd)
            return fd;
    }
    return -1;
}
int ovnfs_fd_shared_state(void) {
    return share_error ? ovnfs_fail(share_error) : next_fd(0) >= 0;
}
void ovnfs_fd_reinit_locks_after_fork(void) {
    freeze_depth = 0;
    donor_open_mu = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
    ovnfs_routes_child();
    sentinel_mu = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    for (unsigned i = 0; i < 64; i++) {
        stripes[i].rw = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
        stripes[i].mutate = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
        stripes[i].allocate = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    }
    for (int fd = next_fd(0); fd >= 0; fd = next_fd(fd + 1))
        atomic_load(&slot(fd, false)->ofd)->refcnt = 0;
    for (int fd = next_fd(0); fd >= 0; fd = next_fd(fd + 1)) {
        OfdHandle *o = atomic_load(&slot(fd, false)->ofd);
        if (atomic_fetch_add(&o->refcnt, 1) == 0) {
            o->io_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
            o->inflight_writes = 0;
            ovnfs_ra_child(o);
        }
    }
}
void ovnfs_fd_mark_all_shared(void) {
    share_error = 0;
    for (int fd = next_fd(0); fd >= 0; fd = next_fd(fd + 1)) {
        OfdHandle *o = ovnfs_fd_acquire(fd);
        if (!o)
            continue;
        pthread_mutex_lock(&o->io_lock);
        if (!o->offset_shared) {
            ovnfs_shm_drain_ofd(o);
            ovnfs_ra_discard(o);
            if ((o->kind == 1 || o->kind == 2) &&
                !(ovnfs_oflags_to_wire(o->open_flags) & OVNFS_O_PATH) &&
                ovnfs_shm_submit_sync(-1,
                                      &(OvnfsSqe){.opcode = OP_LSEEK,
                                                  .ofd_id = o->ofd_id,
                                                  .offset = (uint64_t)o->offset,
                                                  .aux0 = SEEK_SET},
                                      NULL))
                share_error = errno;
            else
                o->offset_shared = 1;
        }
        pthread_mutex_unlock(&o->io_lock);
        ovnfs_ofd_release(o);
    }
}
void ovnfs_fd_drain_all_ofds(void) {
    ovnfs_shm_drain_all();
}
static int cmp_id(const void *p, const void *q) {
    uint64_t a = *(const uint64_t *)p, b = *(const uint64_t *)q;
    return (a > b) - (a < b);
}
int ovnfs_fd_snapshot_surviving(bool skip, char **env, uint64_t **ids, uint32_t *count) {
    if (share_error)
        return ovnfs_fail(share_error);
    char *buf = NULL;
    size_t len = 0, cap = 0, nids = 0, idcap = 0;
    uint64_t *v = NULL;
    const char hex[] = "0123456789abcdef";
    for (int fd = next_fd(0); fd >= 0; fd = next_fd(fd + 1)) {
        OfdHandle *o = ovnfs_fd_acquire(fd);
        if (!o)
            continue;
        if (skip && (ovnfs_fd_get_flags(fd) & FD_CLOEXEC)) {
            ovnfs_ofd_release(o);
            continue;
        }
        size_t need = len + 96 + 2 * o->path_len;
        if (need > cap) {
            cap = need * 2;
            char *b = realloc(buf, cap);
            if (!b) {
                ovnfs_ofd_release(o);
                goto fail;
            }
            buf = b;
        }
        if (nids == idcap) {
            idcap = idcap ? idcap * 2 : 16;
            uint64_t *b = realloc(v, sizeof(*v) * idcap);
            if (!b) {
                ovnfs_ofd_release(o);
                goto fail;
            }
            v = b;
        }
        v[nids++] = o->ofd_id;
        len += (size_t)snprintf(buf + len, cap - len, "%s%d:%" PRIu64 ":%u:%u:%u:", len ? ";" : "", fd,
                                o->ofd_id, atomic_load(&o->open_flags), o->kind, o->checkout_slot);
        for (size_t i = 0; i < o->path_len; i++) {
            unsigned c = (uint8_t)o->path[i];
            buf[len++] = hex[c >> 4];
            buf[len++] = hex[c & 15];
        }
        buf[len] = 0;
        ovnfs_ofd_release(o);
    }
    if (!buf && !(buf = calloc(1, 1)))
        goto fail;
    if (nids > 1)
        qsort(v, nids, sizeof(*v), cmp_id);
    unsigned unique = 0;
    for (size_t j = 0; j < nids; j++)
        if (!unique || v[unique - 1] != v[j])
            v[unique++] = v[j];
    *env = buf;
    *ids = v;
    *count = unique;
    return 0;
fail:
    free(buf);
    free(v);
    return -1;
}
