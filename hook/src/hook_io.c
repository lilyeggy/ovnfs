#include "hook_internal.h"
#define REAL OVNFS_REAL
#define BULK (1u << 20)
#define WINDOW 65536u

typedef struct {
    OvnfsPrefetch p;
    int64_t start;
    uint64_t epoch;
    bool valid;
} Window;
typedef struct {
    Window w[2];
    int64_t end;
    unsigned size, turn;
} ReadAhead;
static void free_ra(OfdHandle *o, bool wait) {
    ReadAhead *r = o->ra_state;
    if (!r)
        return;
    for (int i = 0; i < 2; i++) {
        if (wait)
            ovnfs_prefetch_wait(&r->w[i].p);
        free(r->w[i].p.bytes);
    }
    free(r);
    o->ra_state = NULL;
}
void ovnfs_ra_child(OfdHandle *o) {
    free_ra(o, false);
}
void ovnfs_ra_discard(OfdHandle *o) {
    free_ra(o, true);
}
int ovnfs_ofd_barrier(OfdHandle *o) {
    ovnfs_shm_drain_ofd(o);
    int e = atomic_exchange(&o->deferred_err, 0);
    return e ? ovnfs_fail(e) : 0;
}
static void prefetch(OfdHandle *o, ReadAhead *r, int64_t at) {
    if (at < 0 || at > INT64_MAX - (int64_t)r->size)
        return;
    Window *w = &r->w[r->turn++ & 1];
    ovnfs_prefetch_wait(&w->p);
    w->valid = false;
    if (w->p.cap != r->size) {
        void *b = realloc(w->p.bytes, r->size);
        if (!b)
            return;
        w->p.bytes = b;
        w->p.cap = r->size;
    }
    const OvnfsEpochPage *ep = ovnfs_epochs();
    if (!ep || o->checkout_slot >= OVNFS_SLOT_COUNT)
        return;
    w->epoch = ep->slot_any_epoch[o->checkout_slot];
    w->start = at;
    w->p.len = 0;
    w->valid = ovnfs_prefetch_start(&w->p, o->ofd_id, (uint64_t)at) == 0;
}
int ovnfs_impl_openat(int fd, const char *p, int flags, mode_t mode) {
    char rel[PATH_MAX], host[PATH_MAX];
    bool follow = !(flags & O_NOFOLLOW) && (flags & (O_CREAT | O_EXCL)) != (O_CREAT | O_EXCL);
#ifdef O_SYMLINK
    if (flags & O_SYMLINK)
        follow = false;
#endif
    int k = ovnfs_resolve_path(fd, p, follow, rel, host);
    if (k < 0)
        return -1;
    if (!k)
        return REAL(openat)(AT_FDCWD, host, flags, mode);
    uint32_t cap, n = (uint32_t)strlen(rel);
    uint32_t off = ovnfs_slab_alloc(n > 4096 ? n : 4096, &cap);
    if (!off)
        return -1;
    void *ptr = ovnfs_slab_ptr(off);
    memcpy(ptr, rel, n);
    OvnfsSqe sq = {.opcode = OP_OPEN,
                   .flags = OVNFS_SQE_INPLACE_REPLY | OVNFS_SQE_WANT_ATTR,
                   .aux0 = ovnfs_oflags_to_wire(flags),
                   .aux1 = mode,
                   .aux2 = n,
                   .data_off = off,
                   .data_len = cap};
    if ((flags & O_ACCMODE) == O_RDONLY && !(flags & (O_CREAT | O_TRUNC | O_DIRECTORY))) {
        sq.flags |= OVNFS_SQE_INLINE_READ;
        sq.aux3 = cap - sizeof(OvnfsAttr);
    }
    const uint32_t no_route = OVNFS_O_ACCMODE | OVNFS_O_CREAT | OVNFS_O_EXCL | OVNFS_O_TRUNC |
                              OVNFS_O_APPEND | OVNFS_O_DIRECTORY | OVNFS_O_SYMLINK | OVNFS_O_PATH;
    OvnfsRouteFilter filter = {0};
    uint32_t generation = 0;
    const OvnfsEpochPage *ep = (sq.aux0 & no_route) ? NULL : ovnfs_epochs();
    if (ep) {
        filter = ovnfs_route_filter(rel, n);
        generation = (uint32_t)(atomic_load(&ep->changed_words[filter.word]) >> 32);
    }
    OvnfsCqe cq;
    int r = ovnfs_shm_submit_sync(-1, &sq, &cq);
    if (r) {
        ovnfs_slab_free(off);
        return -1;
    }
    OvnfsAttr a;
    memcpy(&a, ptr, sizeof(a));
    if (!(cq.flags_phase & OVNFS_CQE_ATTR_VALID) || cq.res_len > cap - sizeof(a) ||
        a.checkout_slot >= OVNFS_SLOT_COUNT) {
        errno = EPROTO;
        goto close_remote;
    }
    OfdHandle *o =
        ovnfs_ofd_new(cq.res_val, a.ino,
                      S_ISDIR(a.mode)   ? 2
                      : S_ISLNK(a.mode) ? 3
                                        : 1,
                      a.checkout_slot, flags & ~(O_CLOEXEC | O_CREAT | O_EXCL | O_TRUNC), rel);
    if (!o)
        goto close_remote;
    ovnfs_cache_put_attr(rel, n, true, &a);
    if ((cq.flags_phase & OVNFS_CQE_READ_ROUTE) && !(cq.flags_phase & OVNFS_CQE_INLINE_DATA) &&
        S_ISREG(a.mode) && ep && ovnfs_route_epochs(true) == ep) {
        /* Do not adopt a newer Bloom generation if a racing mutation has
         * already marked its word but not yet advanced the checkout clock. */
        uint32_t slot = a.checkout_slot;
        if ((atomic_load(&ep->changed_words[filter.word]) >> 32) == generation &&
            atomic_load(&ep->bucket_epoch[filter.bucket]) == a.bucket_epoch &&
            atomic_load(&ep->slot_tree_epoch[slot]) == a.slot_tree_epoch &&
            atomic_load(&ep->slot_life[slot]) == a.checkout_life &&
            atomic_load(&ep->slot_any_epoch[slot]) == a.slot_any_epoch) {
            o->route_life = a.checkout_life;
            o->route_epoch = a.slot_any_epoch;
            o->route_tree = a.slot_tree_epoch;
            o->route_bucket = a.bucket_epoch;
            if (a.nlink == 1)
                o->route_filter = filter;
            o->route_generation = generation;
            uint64_t seq = ((uint64_t)cq.aux << 32) | cq.epoch_lo;
            if (seq && !(seq & 1)) {
                o->route_seq = seq;
                o->route_immutable =
                    (cq.flags_phase & OVNFS_CQE_IMMUTABLE) && (seq & OVNFS_ROUTE_IMMUTABLE_BIT);
            }
        }
    } else if (cq.flags_phase & OVNFS_CQE_INLINE_DATA) {
        ReadAhead *ra = calloc(1, sizeof(*ra));
        if (ra) {
            Window *w = &ra->w[0];
            w->p.bytes = malloc(cq.res_len ? cq.res_len : 1);
            if (w->p.bytes) {
                memcpy(w->p.bytes, (char *)ptr + sizeof(a), cq.res_len);
                w->p.len = cq.res_len;
                w->p.cap = cq.res_len;
                w->epoch = a.slot_any_epoch;
                w->valid = true;
                ra->turn = 1;
                o->ra_state = ra;
            } else
                free(ra);
        }
    }
    ovnfs_slab_free(off);
    int v = ovnfs_fd_publish_new(o, flags & O_CLOEXEC);
    ovnfs_ofd_release(o);
    return v;
close_remote:
    {
        int e = errno;
        ovnfs_slab_free(off);
        ovnfs_shm_submit_sync(-1, &(OvnfsSqe){.opcode = OP_CLOSE_OFD, .ofd_id = cq.res_val}, NULL);
        return ovnfs_fail(e);
    }
}
int ovnfs_impl_close(int fd) {
    OfdHandle *o = NULL;
    int cancel;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel);
    int r = ovnfs_fd_close_native(fd, &o);
    int e = r < 0 ? errno : 0;
    if (o) {
        pthread_mutex_lock(&o->io_lock);
        if (ovnfs_ofd_barrier(o) < 0 && !e)
            e = errno;
        ovnfs_ra_discard(o);
        pthread_mutex_unlock(&o->io_lock);
        ovnfs_ofd_release(o);
    }
    pthread_setcancelstate(cancel, NULL);
    return e ? ovnfs_fail(e) : r;
}
static ssize_t rw_length(const struct iovec *v, int cnt, off_t off, bool cur) {
    size_t len = 0;
    for (int i = 0; i < cnt; i++) {
        if (v[i].iov_len > SSIZE_MAX - len)
            return ovnfs_fail(EINVAL);
        if (v[i].iov_len && !v[i].iov_base)
            return ovnfs_fail(EFAULT);
        len += v[i].iov_len;
    }
    if (!cur && len > (uint64_t)(INT64_MAX - off))
        return ovnfs_fail(EOVERFLOW);
    return (ssize_t)len;
}
static ssize_t rw(OfdHandle *o, const struct iovec *v, int cnt, off_t off, bool pos, bool wr,
                  bool scalar, int *cancel) {
    if (cnt < 0 || cnt > IOV_MAX || (pos && off < 0))
        return ovnfs_fail(EINVAL);
    if (!v && cnt)
        return ovnfs_fail(EFAULT);
    int flags = atomic_load(&o->open_flags);
    if (o->kind == 2)
        return ovnfs_fail(EISDIR);
    if ((wr && (flags & O_ACCMODE) == O_RDONLY) || (!wr && (flags & O_ACCMODE) == O_WRONLY))
        return ovnfs_fail(EBADF);
#ifdef O_PATH
    if (flags & O_PATH)
        return ovnfs_fail(EBADF);
#endif
    if (!cnt)
        return 0;
    pthread_mutex_lock(&o->io_lock);
    bool cur = !pos && o->offset_shared;
    if (!pos)
        off = o->offset;
    ssize_t bytes = -1;
    if (!wr && o->route_seq && !o->offset_shared && (flags & O_ACCMODE) == O_RDONLY) {
        /* This read-only OFD cannot have pending writes. An immutable grant
         * lets the kernel check the actual application iovec on the hot path. */
        if (!o->route_immutable) {
            bytes = rw_length(v, cnt, off, false);
            if (bytes <= 0)
                goto unlock;
        }
        ssize_t got = ovnfs_route_read(o, v, scalar ? 0 : cnt, bytes < 0 ? 0 : (size_t)bytes, off);
        if (got != OVNFS_ROUTE_MISS) {
            if (!pos && got > 0)
                o->offset = off + got;
            bytes = got;
            goto unlock;
        }
        /* Retry the original vector and offset on this same server OFD. */
        o->route_seq = 0;
    }
    if (bytes < 0)
        bytes = rw_length(v, cnt, off, cur);
    if (bytes <= 0)
        goto unlock;
    size_t len = (size_t)bytes;
    /* A queued read owns a slab and may have published work. Finish it
     * (including its reference release) before delivering cancellation. */
    if (!wr)
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, cancel);
    size_t done = 0;
    int err = 0;
    OvnfsVec vec = {v, 0};
    if (o->offset_shared && wr && !pos) {
        OvnfsCqe f;
        if (ovnfs_shm_submit_sync(
                -1, &(OvnfsSqe){.opcode = OP_ADOPT_OFD, .ofd_id = o->ofd_id, .aux0 = 1}, &f)) {
            err = errno;
            goto end;
        }
        if (f.aux & OVNFS_O_APPEND)
            flags |= O_APPEND;
        else
            flags &= ~O_APPEND;
    }
    if (wr) {
        ovnfs_ra_discard(o);
        err = atomic_exchange(&o->deferred_err, 0);
        if (err)
            goto end;
    } else if (ovnfs_ofd_barrier(o)) {
        err = errno;
        goto end;
    }
    bool append = wr && !pos && (flags & O_APPEND),
         async = wr && !cur && !append && !(flags & (O_SYNC | O_DSYNC));
    if (!async && wr && ovnfs_ofd_barrier(o)) {
        err = errno;
        goto end;
    }
    ReadAhead *ra = o->ra_state;
    bool seq = !wr && !pos && !cur && len <= 4 * WINDOW;
    while (done < len) {
        uint32_t n = (uint32_t)((len - done) > BULK ? BULK : (len - done));
        if (!wr && !cur && ra) {
            bool hit = false;
            const OvnfsEpochPage *ep = ovnfs_epochs();
            for (int i = 0; i < 2; i++) {
                Window *w = &ra->w[i];
                if (!w->valid || off < w->start || off - w->start > (int64_t)w->p.cap)
                    continue;
                ovnfs_prefetch_wait(&w->p);
                if (w->p.error || !ep || ep->slot_any_epoch[o->checkout_slot] != w->epoch) {
                    w->valid = false;
                    continue;
                }
                size_t skip = (size_t)(off - w->start);
                if (skip >= w->p.len)
                    continue;
                uint32_t take = w->p.len - (uint32_t)skip;
                if (take > n)
                    take = n;
                ovnfs_vec_transfer(&vec, w->p.bytes + skip, take, false);
                off += take;
                done += take;
                hit = true;
                if (seq && skip + take == w->p.len && w->p.len == w->p.cap && w->p.cap >= WINDOW) {
                    ra->size = ra->size >= 4 * WINDOW ? 8 * WINDOW : 2 * ra->size;
                    prefetch(o, ra, off);
                }
                break;
            }
            if (hit)
                continue;
        }
        uint32_t slab = ovnfs_io_slab(&n);
        if (!slab) {
            err = errno;
            break;
        }
        OvnfsSqe sq = {.opcode = wr ? OP_WRITE : OP_READ,
                       .ofd_id = o->ofd_id,
                       .offset = (uint64_t)off,
                       .data_off = slab,
                       .data_len = n,
                       .flags = ((cur || append) ? OVNFS_SQE_USE_CUR_OFF : 0) |
                                (append ? OVNFS_SQE_APPEND : 0)};
        if (wr)
            ovnfs_vec_transfer(&vec, ovnfs_slab_ptr(slab), n, true);
        if (async) {
            if (ovnfs_shm_submit_async_write(o, &sq, slab)) {
                err = errno;
                ovnfs_slab_free(slab);
                break;
            }
            done += n;
            off += n;
            continue;
        }
        OvnfsCqe cq;
        if (ovnfs_shm_submit_sync(-1, &sq, &cq)) {
            err = errno;
            ovnfs_slab_free(slab);
            break;
        }
        uint32_t got = cq.res_len;
        if (got > n) {
            err = EPROTO;
            ovnfs_slab_free(slab);
            break;
        }
        if (!wr)
            ovnfs_vec_transfer(&vec, ovnfs_slab_ptr(slab), got, false);
        ovnfs_slab_free(slab);
        done += got;
        off = cur || append ? (off_t)cq.res_val : off + got;
        if (got < n)
            break;
    }
    if (seq && done == len) {
        if (!ra) {
            ra = calloc(1, sizeof(*ra));
            o->ra_state = ra;
        }
        if (ra && !ra->size && ra->end == off - (off_t)done) {
            ra->size = WINDOW;
            prefetch(o, ra, off);
        }
        if (ra)
            ra->end = off;
    }
    if (!pos)
        o->offset = off;
end:
    bytes = done ? (ssize_t)done : err ? ovnfs_fail(err) : 0;
unlock:
    pthread_mutex_unlock(&o->io_lock);
    return bytes;
}
static ssize_t rw_release(OfdHandle *o, const struct iovec *v, int cnt, off_t off, bool pos, bool wr,
                          bool scalar) {
    int cancel = -1;
    ssize_t n = rw(o, v, cnt, off, pos, wr, scalar, &cancel);
    ovnfs_ofd_release(o);
    if (cancel >= 0)
        ovnfs_restore_hook_cancel(cancel, true);
    return n;
}
#define SCALAR(fn, T, wr)                                                                               \
    ssize_t ovnfs_impl_##fn(int fd, T *buf, size_t n) {                                                 \
        OfdHandle *o = ovnfs_fd_acquire(fd);                                                            \
        if (!o)                                                                                         \
            return REAL(fn)(fd, buf, n);                                                                \
        struct iovec i = {(void *)buf, n};                                                              \
        return rw_release(o, &i, 1, 0, false, wr, true);                                                \
    }                                                                                                   \
    ssize_t ovnfs_impl_p##fn(int fd, T *buf, size_t n, off_t off) {                                     \
        OfdHandle *o = ovnfs_fd_acquire(fd);                                                            \
        if (!o)                                                                                         \
            return REAL(p##fn)(fd, buf, n, off);                                                        \
        struct iovec i = {(void *)buf, n};                                                              \
        return rw_release(o, &i, 1, off, true, wr, true);                                               \
    }
#define VECTOR(fn, wr)                                                                                  \
    ssize_t ovnfs_impl_##fn(int fd, const struct iovec *v, int n) {                                     \
        OfdHandle *o = ovnfs_fd_acquire(fd);                                                            \
        if (!o)                                                                                         \
            return REAL(fn)(fd, v, n);                                                                  \
        return rw_release(o, v, n, 0, false, wr, false);                                                \
    }                                                                                                   \
    ssize_t ovnfs_impl_p##fn(int fd, const struct iovec *v, int n, off_t off) {                         \
        OfdHandle *o = ovnfs_fd_acquire(fd);                                                            \
        if (!o)                                                                                         \
            return REAL(p##fn)(fd, v, n, off);                                                          \
        return rw_release(o, v, n, off, true, wr, false);                                               \
    }
SCALAR(read, void, false)
SCALAR(write, const void, true)
VECTOR(readv, false)
VECTOR(writev, true)

off_t ovnfs_impl_lseek(int fd, off_t off, int whence) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return REAL(lseek)(fd, off, whence);
    pthread_mutex_lock(&o->io_lock);
    ovnfs_ra_discard(o);
    off_t r = -1;
    if (!o->offset_shared && (whence == SEEK_SET || whence == SEEK_CUR)) {
        if (whence == SEEK_CUR && __builtin_add_overflow(off, atomic_load(&o->offset), &off))
            errno = EOVERFLOW;
        else if (off < 0)
            errno = EINVAL;
        else
            r = o->offset = off;
    } else if (!ovnfs_ofd_barrier(o)) {
        int w = whence;
#ifdef SEEK_DATA
        if (whence == SEEK_DATA)
            w = 3;
        else if (whence == SEEK_HOLE)
            w = 4;
#endif
        OvnfsCqe c;
        if (!ovnfs_shm_submit_sync(-1,
                                   &(OvnfsSqe){.opcode = OP_LSEEK,
                                               .ofd_id = o->ofd_id,
                                               .offset = (uint64_t)off,
                                               .aux0 = (uint32_t)w},
                                   &c))
            r = o->offset = (off_t)c.res_val;
    }
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_impl_ftruncate(int fd, off_t n) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return REAL(ftruncate)(fd, n);
    int r = -1;
    pthread_mutex_lock(&o->io_lock);
    ovnfs_ra_discard(o);
    if (n < 0)
        errno = EINVAL;
    else if ((o->open_flags & O_ACCMODE) == O_RDONLY)
        errno = EBADF;
    else if (!ovnfs_ofd_barrier(o))
        r = ovnfs_shm_submit_sync(
            -1, &(OvnfsSqe){.opcode = OP_TRUNCATE, .ofd_id = o->ofd_id, .offset = (uint64_t)n}, NULL);
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_impl_truncate(const char *p, off_t n) {
    char rel[PATH_MAX], host[PATH_MAX];
    int k = ovnfs_resolve_path(AT_FDCWD, p, true, rel, host);
    if (k <= 0)
        return k ? k : REAL(truncate)(host, n);
    if (n < 0)
        return ovnfs_fail(EINVAL);
    ovnfs_shm_drain_all();
    return ovnfs_set_attrs(-1, rel, false,
                           &(OvnfsSetattrReq){.valid = OVNFS_SET_SIZE, .size = (uint64_t)n});
}
int ovnfs_impl_fsync(int fd, int full) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o) {
#ifdef __APPLE__
        if (full == 2)
            return REAL(fcntl)(fd, F_FULLFSYNC);
#else
        if (full == 1)
            return REAL(fdatasync)(fd);
#endif
        return REAL(fsync)(fd);
    }
    pthread_mutex_lock(&o->io_lock);
    int r = ovnfs_ofd_barrier(o);
    if (!r)
        r = ovnfs_shm_submit_sync(
            -1, &(OvnfsSqe){.opcode = OP_FSYNC, .ofd_id = o->ofd_id, .aux0 = (uint32_t)full}, NULL);
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
    return r;
}
static int rec_lock(OfdHandle *o, struct flock *f, int cmd) {
    if (!f)
        return ovnfs_fail(EFAULT);
    if (!o->offset_shared && f->l_whence == SEEK_CUR &&
        ovnfs_shm_submit_sync(
            -1,
            &(OvnfsSqe){
                .opcode = OP_LSEEK, .ofd_id = o->ofd_id, .offset = (uint64_t)o->offset, .aux0 = 0},
            NULL))
        return -1;
    uint32_t off = ovnfs_slab_alloc(sizeof(OvnfsLockReq), NULL);
    if (!off)
        return -1;
    OvnfsLockReq *p = ovnfs_slab_ptr(off);
    int type = f->l_type == F_RDLCK ? 0 : f->l_type == F_WRLCK ? 1 : f->l_type == F_UNLCK ? 2 : -1;
    if (type < 0) {
        ovnfs_slab_free(off);
        return ovnfs_fail(EINVAL);
    }
    *p = (OvnfsLockReq){
        .type = (uint16_t)type, .whence = (uint16_t)f->l_whence, .start = f->l_start, .len = f->l_len};
    int r = ovnfs_shm_submit_sync(-1,
                                  &(OvnfsSqe){.opcode = OP_LOCK,
                                              .ofd_id = o->ofd_id,
                                              .data_off = off,
                                              .data_len = sizeof(*p),
                                              .aux0 = (uint32_t)cmd},
                                  NULL);
    if (!r && cmd == 3) {
        f->l_type = p->type == 0 ? F_RDLCK : p->type == 1 ? F_WRLCK : F_UNLCK;
        f->l_start = (off_t)p->start;
        f->l_len = (off_t)p->len;
        f->l_pid = p->pid;
        f->l_whence = p->whence;
    }
    ovnfs_slab_free(off);
    return r;
}
int ovnfs_impl_fcntl(int fd, int cmd, intptr_t arg, bool has) {
    if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC)
        return ovnfs_impl_dup_min(fd, (int)arg, cmd == F_DUPFD_CLOEXEC);
    if (cmd == F_SETFD)
        return ovnfs_fd_set_native_flags(fd, (int)arg);
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return has ? REAL(fcntl)(fd, cmd, arg) : REAL(fcntl)(fd, cmd);
    int r = -1;
    switch (cmd) {
    case F_GETFD:
        r = REAL(fcntl)(fd, F_GETFD);
        break;
    case F_GETFL:
    case F_SETFL: {
        pthread_mutex_lock(&o->io_lock);
        uint32_t f = o->open_flags;
        if (cmd == F_SETFL)
            f = (f & ~(O_APPEND | O_NONBLOCK)) | ((int)arg & (O_APPEND | O_NONBLOCK));
        if (o->offset_shared || cmd == F_SETFL) {
            OvnfsCqe c;
            r = ovnfs_shm_submit_sync(-1,
                                      &(OvnfsSqe){.opcode = OP_ADOPT_OFD,
                                                  .ofd_id = o->ofd_id,
                                                  .aux0 = cmd == F_GETFL ? 1 : 2,
                                                  .aux1 = ovnfs_oflags_to_wire(f)},
                                      &c);
            if (!r)
                f = (f & ~(O_APPEND | O_NONBLOCK)) | ((c.aux & OVNFS_O_APPEND) ? O_APPEND : 0) |
                    ((c.aux & OVNFS_O_NONBLOCK) ? O_NONBLOCK : 0);
        } else
            r = 0;
        if (!r) {
            o->open_flags = f;
            r = cmd == F_GETFL ? (int)f : 0;
        }
        pthread_mutex_unlock(&o->io_lock);
        break;
    }
#ifdef F_GETPATH
    case F_GETPATH: {
        char rel[PATH_MAX];
        r = arg ? ovnfs_ofd_path(o, rel) : ovnfs_fail(EFAULT);
        if (!r)
            r = ovnfs_absolute(rel, (char *)arg);
        break;
    }
    case F_FULLFSYNC:
    case F_BARRIERFSYNC:
        r = ovnfs_impl_fsync(fd, 2);
        break;
#endif
    case F_GETLK:
#ifdef F_OFD_GETLK
    case F_OFD_GETLK:
#endif
        r = rec_lock(o, (void *)arg, 3);
        break;
    case F_SETLK:
#ifdef F_OFD_SETLK
    case F_OFD_SETLK:
#endif
        r = rec_lock(o, (void *)arg, 4);
        break;
    case F_SETLKW:
#ifdef F_OFD_SETLKW
    case F_OFD_SETLKW:
#endif
        r = rec_lock(o, (void *)arg, 5);
        break;
    default:
        errno = EINVAL;
        break;
    }
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_impl_flock(int fd, int op) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return REAL(flock)(fd, op);
    int kind = op & ~LOCK_NB;
    int cmd = kind == LOCK_SH ? 0 : kind == LOCK_EX ? 1 : kind == LOCK_UN ? 2 : -1;
    int r = cmd < 0 ? ovnfs_fail(EINVAL)
                    : ovnfs_shm_submit_sync(-1,
                                            &(OvnfsSqe){.opcode = OP_LOCK,
                                                        .ofd_id = o->ofd_id,
                                                        .aux0 = (uint32_t)cmd,
                                                        .aux1 = !!(op & LOCK_NB)},
                                            NULL);
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_impl_ioctl(int fd, unsigned long req, void *arg) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return REAL(ioctl)(fd, req, arg);
    int r = -1;
    if (req == FIONREAD) {
        struct stat s;
        if (!arg)
            errno = EFAULT;
        else if (!ovnfs_impl_fstat(fd, &s)) {
            off_t n = s.st_size - o->offset;
            *(int *)arg = n < 0 ? 0 : n > INT_MAX ? INT_MAX : (int)n;
            r = 0;
        }
    } else if (req == FIOCLEX || req == FIONCLEX)
        r = ovnfs_impl_fcntl(fd, F_SETFD, req == FIOCLEX ? FD_CLOEXEC : 0, true);
    else
        errno = ENOTTY;
    ovnfs_ofd_release(o);
    return r;
}
