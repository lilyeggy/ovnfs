#include "hook_internal.h"
#define REAL OVNFS_REAL

/* One slab carries packed request fragments and a distinct naturally aligned reply. */
static int command(OvnfsSqe sq, const void *a, size_t na, const void *b, size_t nb, const void *c,
                   size_t nc, void *out, size_t cap, OvnfsCqe *res, bool variable) {
    if (na > 1048576 || nb > 1048576 - na || nc > 1048576 - na - nb || cap > 1048576)
        return ovnfs_fail(E2BIG);
    uint32_t n = (uint32_t)(na + nb + nc), aligned = (n + 7) & ~7u;
    uint32_t off = 0, reply = 0, extra = 0;
    OvnfsCqe local;
    if (!res)
        res = &local;
    if (n || cap) {
        bool split = cap && aligned && aligned + cap > 1048576;
        off = ovnfs_slab_alloc(split ? n : aligned + (uint32_t)cap, NULL);
        if (!off)
            return -1;
        char *p = ovnfs_slab_ptr(off);
        if (na)
            memcpy(p, a, na);
        if (nb)
            memcpy(p + na, b, nb);
        if (nc)
            memcpy(p + na + nb, c, nc);
        if (split) {
            extra = ovnfs_slab_alloc((uint32_t)cap, NULL);
            if (!extra) {
                ovnfs_slab_free(off);
                return -1;
            }
        }
        reply = cap ? (split ? extra : off + aligned) : 0;
    }
    sq.data_off = n ? off : 0;
    sq.data_len = n;
    sq.meta_off = reply;
    sq.meta_len = (uint32_t)cap;
    int r = ovnfs_shm_submit_sync(-1, &sq, res);
    if (!r && out && cap) {
        size_t size = variable ? res->res_len : cap;
        if (size > cap)
            r = ovnfs_fail(EPROTO);
        else
            memcpy(out, ovnfs_slab_ptr(reply), size);
    }
    ovnfs_slab_free(extra);
    ovnfs_slab_free(off);
    return r;
}
static int one(OvnfsSqe sq, const char *p, void *out, size_t cap, OvnfsCqe *res, bool var) {
    sq.aux2 = p ? (uint32_t)strlen(p) : 0;
    return command(sq, p, sq.aux2, NULL, 0, NULL, 0, out, cap, res, var);
}
int ovnfs_raw_stat(const char *p, OvnfsAttr *a) {
    size_t n = strlen(p);
    int e;
    if (ovnfs_cache_lookup(p, n, true, a, &e))
        return e ? ovnfs_fail(e) : 0;
    size_t par = n;
    while (par && p[par - 1] != '/')
        par--;
    if (par)
        par--;
    OvnfsAttr parent = {0};
    const OvnfsEpochPage *ep = ovnfs_epochs();
    bool neg = ep && par && ovnfs_cache_lookup(p, par, true, &parent, &e) && !e && S_ISDIR(parent.mode);
    uint64_t any = 0, tree = 0, self = 0, bucket = 0;
    uint32_t life = 0, slot = parent.checkout_slot;
    if (neg) {
        any = ep->slot_any_epoch[slot];
        tree = ep->slot_tree_epoch[slot];
        life = ep->slot_life[slot];
        self = ep->bucket_epoch[ovnfs_path_bucket(p, n)];
        bucket = ep->bucket_epoch[ovnfs_path_bucket(p, par)];
    }
    int r = one((OvnfsSqe){.opcode = OP_STAT, .flags = OVNFS_SQE_NOFOLLOW | OVNFS_SQE_WANT_ATTR}, p, a,
                sizeof(*a), NULL, false);
    if (!r)
        ovnfs_cache_put_attr(p, n, true, a);
    else if (errno == ENOENT && neg && life == parent.checkout_life)
        ovnfs_cache_put_neg(p, n, slot, life, tree, bucket, self, any);
    return r;
}
int ovnfs_ofd_path(OfdHandle *o, char out[PATH_MAX]) {
    OvnfsAttr a;
    int e;
    if (o->node_id && ovnfs_cache_lookup(o->path, o->path_len, true, &a, &e) && !e &&
        a.ino == o->node_id) {
        memcpy(out, o->path, o->path_len + 1);
        return 0;
    }
    OvnfsCqe cq;
    if (one((OvnfsSqe){.opcode = OP_REALPATH, .ofd_id = o->ofd_id}, NULL, out, PATH_MAX - 1, &cq, true))
        return -1;
    out[cq.res_len] = 0;
    return 0;
}
ssize_t ovnfs_raw_readlink(const char *p, char *out, size_t n) {
    if (!n)
        return ovnfs_fail(EINVAL);
    if (n > PATH_MAX)
        n = PATH_MAX;
    OvnfsCqe c;
    if (one((OvnfsSqe){.opcode = OP_READLINK}, p, out, n, &c, true))
        return -1;
    return c.res_len;
}
static int64_t nanos(struct timespec t) {
    int64_t value;
    if (__builtin_mul_overflow((int64_t)t.tv_sec, INT64_C(1000000000), &value) ||
        __builtin_add_overflow(value, (int64_t)t.tv_nsec, &value))
        return t.tv_sec < 0 ? INT64_MIN : INT64_MAX;
    return value;
}
static void host_attr(const struct stat *s, OvnfsAttr *a) {
    *a = (OvnfsAttr){.ino = s->st_ino,
                     .size = s->st_size,
                     .blocks = s->st_blocks,
                     .mode = s->st_mode,
                     .nlink = s->st_nlink,
                     .uid = s->st_uid,
                     .gid = s->st_gid,
                     .rdev = s->st_rdev,
                     .blksize = (uint32_t)s->st_blksize};
#ifdef __APPLE__
    a->atime_ns = nanos(s->st_atimespec);
    a->mtime_ns = nanos(s->st_mtimespec);
    a->ctime_ns = nanos(s->st_ctimespec);
    a->birthtime_ns = nanos(s->st_birthtimespec);
    a->bsd_flags = s->st_flags;
    a->generation = s->st_gen;
    a->attr_flags = 1;
#else
    a->atime_ns = nanos(s->st_atim);
    a->mtime_ns = nanos(s->st_mtim);
    a->ctime_ns = nanos(s->st_ctim);
#endif
}
int ovnfs_impl_stat_attr(int fd, const char *p, bool follow, OvnfsAttr *a) {
    char rel[PATH_MAX], host[PATH_MAX];
    ovnfs_shm_drain_all();
    int k = ovnfs_resolve_path(fd, p, follow, rel, host);
    if (k < 0)
        return -1;
    if (!k) {
        struct stat s;
        int r = REAL(fstatat)(AT_FDCWD, host, &s, follow ? 0 : AT_SYMLINK_NOFOLLOW);
        if (!r)
            host_attr(&s, a);
        return r;
    }
    return ovnfs_raw_stat(rel, a);
}
int ovnfs_impl_fstat_attr(int fd, OvnfsAttr *a) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o) {
        struct stat s;
        int r = REAL(fstat)(fd, &s);
        if (!r)
            host_attr(&s, a);
        return r;
    }
    pthread_mutex_lock(&o->io_lock);
    int r = ovnfs_ofd_barrier(o), e;
    if (!r && !(o->node_id && ovnfs_cache_lookup(o->path, o->path_len, true, a, &e) && !e &&
                a->ino == o->node_id)) {
        r = one((OvnfsSqe){.opcode = OP_STAT, .ofd_id = o->ofd_id, .flags = OVNFS_SQE_WANT_ATTR}, NULL,
                a, sizeof(*a), NULL, false);
    }
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_impl_fstat(int fd, struct stat *s) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return REAL(fstat)(fd, s);
    OvnfsAttr a;
    int r = ovnfs_impl_fstat_attr(fd, &a);
    if (!r)
        ovnfs_attr_to_stat(&a, s);
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_impl_fstatat(int fd, const char *p, struct stat *s, int flags) {
#ifdef AT_EMPTY_PATH
    if ((flags & AT_EMPTY_PATH) && (!p || !*p) && fd != AT_FDCWD)
        return ovnfs_impl_fstat(fd, s);
#endif
    char rel[PATH_MAX], host[PATH_MAX];
    ovnfs_shm_drain_all();
    int k = ovnfs_resolve_path(fd, p, !(flags & AT_SYMLINK_NOFOLLOW), rel, host);
    if (k <= 0)
        return k ? k : REAL(fstatat)(AT_FDCWD, host, s, flags);
    OvnfsAttr a;
    int r = ovnfs_raw_stat(rel, &a);
    if (!r)
        ovnfs_attr_to_stat(&a, s);
    return r;
}
int ovnfs_impl_faccessat(int fd, const char *p, int mode, int flags) {
    char rel[PATH_MAX], host[PATH_MAX];
    bool nf = flags & AT_SYMLINK_NOFOLLOW;
    int k = ovnfs_resolve_path(fd, p, !nf, rel, host);
    if (k <= 0)
        return k ? k : REAL(faccessat)(AT_FDCWD, host, mode, flags);
    return one((OvnfsSqe){.opcode = OP_ACCESS,
                          .flags = nf ? OVNFS_SQE_NOFOLLOW : 0,
                          .aux0 = (uint32_t)mode,
                          .aux1 = (uint32_t)flags},
               rel, NULL, 0, NULL, false);
}
int ovnfs_set_attrs(int fd, const char *rel, bool nf, const OvnfsSetattrReq *req) {
    OfdHandle *o = fd < 0 ? NULL : ovnfs_fd_acquire(fd);
    if (fd >= 0 && !o)
        return ovnfs_fail(EBADF);
    if (o) {
        pthread_mutex_lock(&o->io_lock);
        ovnfs_shm_drain_ofd(o);
        ovnfs_ra_discard(o);
    } else
        ovnfs_shm_drain_all();
    size_t n = rel ? strlen(rel) : 0;
    int r = command((OvnfsSqe){.opcode = OP_SETATTR,
                               .ofd_id = o ? o->ofd_id : 0,
                               .flags = nf ? OVNFS_SQE_NOFOLLOW : 0,
                               .aux2 = (uint32_t)n},
                    req, sizeof(*req), rel, n, NULL, 0, NULL, 0, NULL, false);
    if (o) {
        pthread_mutex_unlock(&o->io_lock);
        ovnfs_ofd_release(o);
    }
    return r;
}
static int set_times(const struct timespec t[2], OvnfsSetattrReq *s) {
    for (size_t i = 0; i < 2; i++) {
        long ns = t ? t[i].tv_nsec : UTIME_NOW;
        if (ns == UTIME_OMIT)
            continue;
        if (ns == UTIME_NOW) {
            s->valid |= i ? OVNFS_SET_MTIME_NOW : OVNFS_SET_ATIME_NOW;
            continue;
        }
        if (ns < 0 || ns >= 1000000000)
            return ovnfs_fail(EINVAL);
        int64_t time;
        if (__builtin_mul_overflow((int64_t)t[i].tv_sec, INT64_C(1000000000), &time) ||
            __builtin_add_overflow(time, (int64_t)ns, &time))
            return ovnfs_fail(EOVERFLOW);
        if (i) {
            s->valid |= OVNFS_SET_MTIME;
            s->mtime_ns = time;
        } else {
            s->valid |= OVNFS_SET_ATIME;
            s->atime_ns = time;
        }
    }
    return 0;
}
#define ROUTE(follow)                                                                                   \
    char rel[PATH_MAX], host[PATH_MAX];                                                                 \
    int k = ovnfs_resolve_path(fd, p, follow, rel, host);                                               \
    if (k < 0)                                                                                          \
    return -1
int ovnfs_impl_fchmodat(int fd, const char *p, mode_t m, int flags) {
    ROUTE(!(flags & AT_SYMLINK_NOFOLLOW));
    if (!k)
        return REAL(fchmodat)(AT_FDCWD, host, m, flags);
    return ovnfs_set_attrs(-1, rel, flags & AT_SYMLINK_NOFOLLOW,
                           &(OvnfsSetattrReq){.valid = OVNFS_SET_MODE, .mode = m});
}
int ovnfs_impl_fchmod(int fd, mode_t m) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return ovnfs_donor_private(fd) ? ovnfs_fail(EBADF) : REAL(fchmod)(fd, m);
    int r = ovnfs_set_attrs(fd, NULL, false, &(OvnfsSetattrReq){.valid = OVNFS_SET_MODE, .mode = m});
    ovnfs_ofd_release(o);
    return r;
}
static OvnfsSetattrReq owners(uid_t u, gid_t g) {
    return (OvnfsSetattrReq){.valid = (u != (uid_t)-1 ? OVNFS_SET_UID : 0) |
                                      (g != (gid_t)-1 ? OVNFS_SET_GID : 0),
                             .uid = u,
                             .gid = g};
}
int ovnfs_impl_fchownat(int fd, const char *p, uid_t u, gid_t g, int flags) {
    ROUTE(!(flags & AT_SYMLINK_NOFOLLOW));
    if (!k)
        return REAL(fchownat)(AT_FDCWD, host, u, g, flags);
    OvnfsSetattrReq s = owners(u, g);
    return ovnfs_set_attrs(-1, rel, flags & AT_SYMLINK_NOFOLLOW, &s);
}
int ovnfs_impl_fchown(int fd, uid_t u, gid_t g) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return ovnfs_donor_private(fd) ? ovnfs_fail(EBADF) : REAL(fchown)(fd, u, g);
    OvnfsSetattrReq s = owners(u, g);
    int r = ovnfs_set_attrs(fd, NULL, false, &s);
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_impl_utimensat(int fd, const char *p, const struct timespec t[2], int flags) {
    ROUTE(!(flags & AT_SYMLINK_NOFOLLOW));
    if (!k)
        return REAL(utimensat)(AT_FDCWD, host, t, flags);
    OvnfsSetattrReq s = {0};
    return set_times(t, &s) ? -1 : ovnfs_set_attrs(-1, rel, flags & AT_SYMLINK_NOFOLLOW, &s);
}
int ovnfs_impl_futimens(int fd, const struct timespec t[2]) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return ovnfs_donor_private(fd) ? ovnfs_fail(EBADF) : REAL(futimens)(fd, t);
    OvnfsSetattrReq s = {0};
    int r = set_times(t, &s) ? -1 : ovnfs_set_attrs(fd, NULL, false, &s);
    ovnfs_ofd_release(o);
    return r;
}
int ovnfs_impl_mkdirat(int fd, const char *p, mode_t mode) {
    ROUTE(false);
    if (!k)
        return REAL(mkdirat)(AT_FDCWD, host, mode);
    return one((OvnfsSqe){.opcode = OP_MKDIR, .aux1 = mode}, rel, NULL, 0, NULL, false);
}
int ovnfs_impl_unlinkat(int fd, const char *p, int flags) {
    ROUTE(false);
    if (!k)
        return REAL(unlinkat)(AT_FDCWD, host, flags);
    if (flags & ~AT_REMOVEDIR)
        return ovnfs_fail(EINVAL);
    ovnfs_shm_drain_all();
    return one((OvnfsSqe){.opcode = flags & AT_REMOVEDIR ? OP_RMDIR : OP_UNLINK}, rel, NULL, 0, NULL,
               false);
}
static int pair(OvnfsSqe sq, const char *a, const char *b) {
    sq.aux2 = (uint32_t)strlen(a);
    sq.aux3 = (uint32_t)strlen(b);
    return command(sq, a, sq.aux2, b, sq.aux3, NULL, 0, NULL, 0, NULL, false);
}
int ovnfs_impl_renameat(int fd, const char *p, int dfd, const char *dst, unsigned flags) {
    ROUTE(false);
    char dr[PATH_MAX], dh[PATH_MAX];
    int d = ovnfs_resolve_path(dfd, dst, false, dr, dh);
    if (d < 0)
        return -1;
    if (d != k)
        return ovnfs_fail(EXDEV);
    if (!k) {
        if (!flags)
            return REAL(renameat)(AT_FDCWD, host, AT_FDCWD, dh);
#ifdef __APPLE__
        return REAL(renameatx_np)(AT_FDCWD, host, AT_FDCWD, dh, flags);
#else
        return REAL(renameat2)(AT_FDCWD, host, AT_FDCWD, dh, flags);
#endif
    }
#ifdef __APPLE__
    if (flags & ~(RENAME_EXCL | RENAME_SWAP))
        return ovnfs_fail(ENOTSUP);
    flags = ((flags & RENAME_EXCL) ? OVNFS_RENAME_NOREPLACE : 0) |
            ((flags & RENAME_SWAP) ? OVNFS_RENAME_SWAP : 0);
#endif
    ovnfs_shm_drain_all();
    return pair((OvnfsSqe){.opcode = OP_RENAME, .aux1 = flags}, rel, dr);
}
int ovnfs_impl_linkat(int fd, const char *p, int dfd, const char *dst, int flags) {
    ROUTE(flags & AT_SYMLINK_FOLLOW);
    char dr[PATH_MAX], dh[PATH_MAX];
    int d = ovnfs_resolve_path(dfd, dst, false, dr, dh);
    if (d < 0)
        return -1;
    if (k != d)
        return ovnfs_fail(EXDEV);
    if (!k)
        return REAL(linkat)(AT_FDCWD, host, AT_FDCWD, dh, flags);
    return pair((OvnfsSqe){.opcode = OP_LINK, .aux1 = (uint32_t)flags}, rel, dr);
}
int ovnfs_impl_symlinkat(const char *target, int fd, const char *p) {
    ROUTE(false);
    if (!k)
        return REAL(symlinkat)(target, AT_FDCWD, host);
    return pair((OvnfsSqe){.opcode = OP_SYMLINK}, rel, target);
}
ssize_t ovnfs_impl_readlinkat(int fd, const char *p, char *buf, size_t n) {
    ROUTE(false);
    if (!k)
        return REAL(readlinkat)(AT_FDCWD, host, buf, n);
    return ovnfs_raw_readlink(rel, buf, n);
}
char *ovnfs_impl_realpath(const char *p, char *out) {
    char rel[PATH_MAX], host[PATH_MAX];
    int k = ovnfs_resolve_path(AT_FDCWD, p, true, rel, host);
    if (k < 0)
        return NULL;
    if (!k)
        return REAL(realpath)(host, out);
    OvnfsAttr a;
    if (ovnfs_raw_stat(rel, &a) || ovnfs_absolute(rel, host))
        return NULL;
    if (!out)
        return strdup(host);
    strcpy(out, host);
    return out;
}
int ovnfs_impl_chdir(const char *p) {
    int fd = AT_FDCWD;
    ROUTE(true);
    if (!k)
        return ovnfs_host_chdir(host, -1);
    OvnfsAttr a;
    if (ovnfs_raw_stat(rel, &a))
        return -1;
    if (!S_ISDIR(a.mode))
        return ovnfs_fail(ENOTDIR);
    if (one((OvnfsSqe){.opcode = OP_ACCESS, .aux0 = X_OK}, rel, NULL, 0, NULL, false))
        return -1;
    return ovnfs_cwd_set_virtual(rel);
}
int ovnfs_impl_fchdir(int fd) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return ovnfs_host_chdir(NULL, fd);
    char current[PATH_MAX];
    int r = o->kind == 2 ? ovnfs_ofd_path(o, current) : ovnfs_fail(ENOTDIR);
    if (!r)
        r = ovnfs_cwd_set_virtual(current);
    ovnfs_ofd_release(o);
    return r;
}
char *ovnfs_impl_getcwd(char *buf, size_t size) {
    char path[PATH_MAX];
    if (ovnfs_cwd_get(path, NULL))
        return NULL;
    size_t n = strlen(path) + 1;
    if ((buf || size) && size < n) {
        errno = size ? ERANGE : EINVAL;
        return NULL;
    }
    if (!buf) {
        if (!(buf = malloc(size ? size : n)))
            return NULL;
    }
    memcpy(buf, path, n);
    return buf;
}
static int virtual_fs(OfdHandle *o, const char *p, void *buf, bool vfs) {
    OvnfsStatfs w;
    if (one((OvnfsSqe){.opcode = OP_STATFS, .ofd_id = o ? o->ofd_id : 0}, p, &w, sizeof(w), NULL, false))
        return -1;
    if (vfs) {
        struct statvfs *s = buf;
        memset(s, 0, sizeof(*s));
        s->f_bsize = w.bsize;
        s->f_frsize = w.frsize;
        s->f_blocks = w.blocks;
        s->f_bfree = w.bfree;
        s->f_bavail = w.bavail;
        s->f_files = w.files;
        s->f_ffree = w.ffree;
        s->f_favail = w.ffree;
        s->f_fsid = (unsigned long)w.fsid;
        s->f_flag = w.flags;
        s->f_namemax = w.namelen;
    } else {
        struct statfs *s = buf;
        memset(s, 0, sizeof(*s));
        s->f_bsize = w.bsize;
        s->f_blocks = w.blocks;
        s->f_bfree = w.bfree;
        s->f_bavail = w.bavail;
        s->f_files = w.files;
        s->f_ffree = w.ffree;
        s->f_flags = w.flags;
        memcpy(&s->f_fsid, &w.fsid,
               sizeof(s->f_fsid) < sizeof(w.fsid) ? sizeof(s->f_fsid) : sizeof(w.fsid));
#ifdef __APPLE__
        s->f_iosize = w.bsize;
        strlcpy(s->f_fstypename, "ovnfs", sizeof(s->f_fstypename));
        strlcpy(s->f_mntonname, g_ovnfs_mount, sizeof(s->f_mntonname));
        strlcpy(s->f_mntfromname, "ovnfs", sizeof(s->f_mntfromname));
#else
        s->f_type = OVNFS_SHM_MAGIC;
        s->f_namelen = w.namelen;
        s->f_frsize = w.frsize;
#endif
    }
    return 0;
}
#define FS(fn, vfs)                                                                                     \
    int ovnfs_impl_##fn(const char *p, struct fn *buf) {                                                \
        int fd = AT_FDCWD;                                                                              \
        ROUTE(true);                                                                                    \
        if (!k)                                                                                         \
            return REAL(fn)(host, buf);                                                                 \
        return virtual_fs(NULL, rel, buf, vfs);                                                         \
    }                                                                                                   \
    int ovnfs_impl_f##fn(int fd, struct fn *buf) {                                                      \
        OfdHandle *o = ovnfs_fd_acquire(fd);                                                            \
        if (!o)                                                                                         \
            return REAL(f##fn)(fd, buf);                                                                \
        int r = virtual_fs(o, NULL, buf, vfs);                                                          \
        ovnfs_ofd_release(o);                                                                           \
        return r;                                                                                       \
    }
FS(statfs, false)
FS(statvfs, true)

static ssize_t xattr(unsigned op, const char *p, int fd, const char *name, void *val, size_t size,
                     uint32_t pos, int opts) {
    char rel[PATH_MAX], host[PATH_MAX];
    if (fd >= 0 && ovnfs_donor_private(fd))
        return ovnfs_fail(EBADF);
    OfdHandle *o = fd >= 0 ? ovnfs_fd_acquire(fd) : NULL;
#ifdef __APPLE__
    bool nf = opts & XATTR_NOFOLLOW;
#else
    bool nf = opts & OVNFS_XATTR_NOFOLLOW;
#endif
    int k = fd < 0 ? ovnfs_resolve_path(AT_FDCWD, p, !nf, rel, host) : o != NULL;
    if (k < 0)
        return -1;
    if (!k) {
#ifdef __APPLE__
        switch (op) {
        case OP_GETXATTR:
            return fd >= 0 ? REAL(fgetxattr)(fd, name, val, size, pos, opts)
                           : REAL(getxattr)(host, name, val, size, pos, opts);
        case OP_SETXATTR:
            return fd >= 0 ? REAL(fsetxattr)(fd, name, val, size, pos, opts)
                           : REAL(setxattr)(host, name, val, size, pos, opts);
        case OP_LISTXATTR:
            return fd >= 0 ? REAL(flistxattr)(fd, val, size, opts)
                           : REAL(listxattr)(host, val, size, opts);
        default:
            return fd >= 0 ? REAL(fremovexattr)(fd, name, opts) : REAL(removexattr)(host, name, opts);
        }
#else
        int f = opts & ~OVNFS_XATTR_NOFOLLOW;
        switch (op) {
        case OP_GETXATTR:
            return fd >= 0 ? REAL(fgetxattr)(fd, name, val, size)
                   : nf    ? REAL(lgetxattr)(host, name, val, size)
                           : REAL(getxattr)(host, name, val, size);
        case OP_SETXATTR:
            return fd >= 0 ? REAL(fsetxattr)(fd, name, val, size, f)
                   : nf    ? REAL(lsetxattr)(host, name, val, size, f)
                           : REAL(setxattr)(host, name, val, size, f);
        case OP_LISTXATTR:
            return fd >= 0 ? REAL(flistxattr)(fd, val, size)
                   : nf    ? REAL(llistxattr)(host, val, size)
                           : REAL(listxattr)(host, val, size);
        default:
            return fd >= 0 ? REAL(fremovexattr)(fd, name)
                   : nf    ? REAL(lremovexattr)(host, name)
                           : REAL(removexattr)(host, name);
        }
#endif
    }
    ssize_t r = -1;
    size_t pn = o ? 0 : strlen(rel), nn = name ? strlen(name) : 0;
    bool set = op == OP_SETXATTR, out = op == OP_LISTXATTR || op == OP_GETXATTR;
    if ((set || out) && size && !val) {
        errno = EFAULT;
        goto done;
    }
    if (pos && (!name || strcmp(name, "com.apple.ResourceFork"))) {
        errno = EINVAL;
        goto done;
    }
    if (out && size > 1048576)
        size = 1048576;
    OvnfsCqe cq;
    OvnfsSqe sq = {.opcode = op,
                   .offset = pos,
                   .flags = nf ? OVNFS_SQE_NOFOLLOW : 0,
                   .ofd_id = o ? o->ofd_id : 0,
                   .aux1 = ((opts & XATTR_CREATE) ? 1u : 0u) | ((opts & XATTR_REPLACE) ? 2u : 0u),
                   .aux2 = (uint32_t)pn,
                   .aux3 = (uint32_t)nn};
    if (!command(sq, rel, pn, name, nn, val, set ? size : 0, out ? val : NULL, out ? size : 0, &cq,
                 true))
        r = out ? (ssize_t)cq.res_len : 0;
done:
    ovnfs_ofd_release(o);
    return r;
}
ssize_t ovnfs_impl_getxattr(const char *p, int fd, const char *name, void *val, size_t n, uint32_t pos,
                            int opts) {
    return xattr(OP_GETXATTR, p, fd, name, val, n, pos, opts);
}
int ovnfs_impl_setxattr(const char *p, int fd, const char *name, const void *val, size_t n, uint32_t pos,
                        int opts) {
    return (int)xattr(OP_SETXATTR, p, fd, name, (void *)val, n, pos, opts);
}
ssize_t ovnfs_impl_listxattr(const char *p, int fd, char *buf, size_t n, int opts) {
    return xattr(OP_LISTXATTR, p, fd, NULL, buf, n, 0, opts);
}
int ovnfs_impl_removexattr(const char *p, int fd, const char *name, int opts) {
    return (int)xattr(OP_REMOVEXATTR, p, fd, name, NULL, 0, 0, opts);
}
/* Copy directly between a shared slab and the native descriptor. Neither endpoint
 * advances its implicit input offset past bytes actually accepted by the output. */
static ssize_t stream_copy(int in, OfdHandle *a, off_t *in_pos, int out, OfdHandle *b, off_t *out_pos,
                           size_t count) {
    OfdHandle *first = a ? a : b, *second = a && b ? b : NULL;
    if (second && (uintptr_t)first > (uintptr_t)second) {
        first = b;
        second = a;
    }
    pthread_mutex_lock(&first->io_lock);
    if (second)
        pthread_mutex_lock(&second->io_lock);
    uint32_t slab = 0;
    ssize_t done = 0;
    int err = 0;
    if ((a && ovnfs_ofd_barrier(a)) || (b && ovnfs_ofd_barrier(b)))
        goto fail;
    if (b)
        ovnfs_ra_discard(b);
    if (a && a->kind != 1) {
        err = EISDIR;
        goto exit;
    }
    if (b && b->kind != 1) {
        err = EISDIR;
        goto exit;
    }
    struct stat st;
    if (!a || !b) {
        if (REAL(fstat)(a ? out : in, &st) < 0)
            goto fail;
        if (!S_ISREG(st.st_mode)) {
            err = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
            goto exit;
        }
    }
    int flags = b ? (int)atomic_load(&b->open_flags) : REAL(fcntl)(out, F_GETFL);
    if (flags < 0)
        goto fail;
    if (flags & O_APPEND) {
        err = EBADF;
        goto exit;
    }
    off_t src = in_pos ? *in_pos : a ? atomic_load(&a->offset) : REAL(lseek)(in, 0, SEEK_CUR);
    off_t dst = out_pos ? *out_pos : b ? atomic_load(&b->offset) : REAL(lseek)(out, 0, SEEK_CUR);
    OvnfsCqe cq;
    if (!in_pos && a && a->offset_shared) {
        if (ovnfs_shm_submit_sync(
                -1, &(OvnfsSqe){.opcode = OP_LSEEK, .ofd_id = a->ofd_id, .aux0 = SEEK_CUR}, &cq))
            goto fail;
        src = (off_t)cq.res_val;
    }
    if (!out_pos && b && b->offset_shared) {
        if (ovnfs_shm_submit_sync(
                -1, &(OvnfsSqe){.opcode = OP_LSEEK, .ofd_id = b->ofd_id, .aux0 = SEEK_CUR}, &cq))
            goto fail;
        dst = (off_t)cq.res_val;
    }
    if (src < 0 || dst < 0)
        goto fail;
    if (count > SSIZE_MAX || count > (uint64_t)(INT64_MAX - src) ||
        count > (uint64_t)(INT64_MAX - dst)) {
        err = EOVERFLOW;
        goto exit;
    }
    uint32_t chunk = count > 262144 ? 262144 : (uint32_t)count;
    slab = ovnfs_slab_alloc(chunk, NULL);
    if (!slab)
        goto fail;
    void *bytes = ovnfs_slab_ptr(slab);
    while ((size_t)done < count) {
        size_t remain = count - (size_t)done;
        uint32_t take = remain < chunk ? (uint32_t)remain : chunk;
        ssize_t got;
        if (a) {
            OvnfsSqe sq = {.opcode = OP_READ,
                           .ofd_id = a->ofd_id,
                           .offset = (uint64_t)src,
                           .data_off = slab,
                           .data_len = take};
            if (ovnfs_shm_submit_sync(-1, &sq, &cq))
                goto fail;
            got = cq.res_len;
        } else
            got = REAL(pread)(in, bytes, take, src);
        if (got < 0)
            goto fail;
        if (!got)
            break;
        if ((size_t)got > take) {
            err = EPROTO;
            break;
        }
        ssize_t put;
        if (b) {
            OvnfsSqe sq = {.opcode = OP_WRITE,
                           .ofd_id = b->ofd_id,
                           .offset = (uint64_t)dst,
                           .data_off = slab,
                           .data_len = (uint32_t)got,
                           .flags = (!out_pos && b->offset_shared) ? OVNFS_SQE_USE_CUR_OFF : 0};
            if (ovnfs_shm_submit_sync(-1, &sq, &cq))
                goto fail;
            put = cq.res_len;
        } else
            put = out_pos ? REAL(pwrite)(out, bytes, (size_t)got, dst)
                          : REAL(write)(out, bytes, (size_t)got);
        if (put < 0)
            goto fail;
        if (!put || put > got) {
            err = EIO;
            break;
        }
        done += put;
        src += put;
        dst += put;
        if (out_pos)
            *out_pos = dst;
        else if (b)
            b->offset = b->offset_shared ? (off_t)cq.res_val : dst;
        if (in_pos)
            *in_pos = src;
        else if (!a) {
            if (REAL(lseek)(in, put, SEEK_CUR) < 0)
                goto fail;
        } else if (!a->offset_shared)
            a->offset = src;
        else {
            OvnfsSqe sq = {
                .opcode = OP_LSEEK, .ofd_id = a->ofd_id, .offset = (uint64_t)put, .aux0 = SEEK_CUR};
            if (ovnfs_shm_submit_sync(-1, &sq, &cq))
                goto fail;
            a->offset = src = (off_t)cq.res_val;
        }
        if (got != take || put != got)
            break;
    }
    goto exit;
fail:
    err = errno;
exit:
    ovnfs_slab_free(slab);
    if (second)
        pthread_mutex_unlock(&second->io_lock);
    pthread_mutex_unlock(&first->io_lock);
    return done || !err ? done : ovnfs_fail(err);
}
static int clone_metadata(int in, int out, const struct stat *st, bool owners) {
    ssize_t n = ovnfs_impl_listxattr(NULL, in, NULL, 0, 0);
    if (n < 0 && errno != ENOTSUP && errno != EOPNOTSUPP)
        return -1;
    if (n > 0) {
        char *names = malloc((size_t)n);
        if (!names)
            return -1;
        n = ovnfs_impl_listxattr(NULL, in, names, (size_t)n, 0);
        if (n < 0) {
            free(names);
            return -1;
        }
        for (size_t i = 0; i < (size_t)n;) {
            char *key = names + i;
            size_t k = strnlen(key, (size_t)n - i);
            if (k == (size_t)n - i) {
                free(names);
                return ovnfs_fail(EIO);
            }
            ssize_t len = ovnfs_impl_getxattr(NULL, in, key, NULL, 0, 0, 0);
            if (len < 0) {
                free(names);
                return -1;
            }
            void *val = len ? malloc((size_t)len) : NULL;
            if (len && !val) {
                free(names);
                return -1;
            }
            if (len)
                len = ovnfs_impl_getxattr(NULL, in, key, val, (size_t)len, 0, 0);
            int r = len < 0 ? -1 : ovnfs_impl_setxattr(NULL, out, key, val, (size_t)len, 0, 0);
            free(val);
            if (r < 0) {
                free(names);
                return -1;
            }
            i += k + 1;
        }
        free(names);
    }
    if (owners) {
        struct stat dst;
        if (ovnfs_impl_fstat(out, &dst))
            return -1;
        if ((dst.st_uid != st->st_uid || dst.st_gid != st->st_gid) &&
            ovnfs_impl_fchown(out, st->st_uid, st->st_gid))
            return -1;
    }
    if (ovnfs_impl_fchmod(out, st->st_mode & 07777))
        return -1;
#ifdef __APPLE__
    struct timespec times[] = {st->st_atimespec, st->st_mtimespec};
#else
    struct timespec times[] = {st->st_atim, st->st_mtim};
#endif
    return ovnfs_impl_futimens(out, times);
}
/* Stage in the destination directory: partial copies are never published and a
 * racing creator wins the final no-replace rename without losing its file. */
static int stream_clone(int srcfd, const char *src, const char *dst, bool nofollow, bool owners) {
    struct stat st;
    if (ovnfs_impl_fstatat(srcfd, src, &st, nofollow ? AT_SYMLINK_NOFOLLOW : 0))
        return -1;
    if (nofollow && S_ISLNK(st.st_mode)) {
        char link[PATH_MAX];
        ssize_t n = ovnfs_impl_readlinkat(srcfd, src, link, sizeof(link));
        if (n < 0)
            return -1;
        if ((size_t)n >= sizeof(link))
            return ovnfs_fail(ENAMETOOLONG);
        link[n] = 0;
        return ovnfs_impl_symlinkat(link, AT_FDCWD, dst);
    }
    if (!S_ISREG(st.st_mode))
        return ovnfs_fail(S_ISDIR(st.st_mode) ? EISDIR : ENOTSUP);
    const char *slash = strrchr(dst, '/');
    size_t dirlen = slash ? (size_t)(slash - dst) + 1 : 0;
    char tmp[PATH_MAX];
    const char suffix[] = ".ovnfs-clone-XXXXXX";
    if (dirlen + sizeof(suffix) > sizeof(tmp))
        return ovnfs_fail(ENAMETOOLONG);
    memcpy(tmp, dst, dirlen);
    memcpy(tmp + dirlen, suffix, sizeof(suffix));
    int in = ovnfs_impl_openat(srcfd, src, O_RDONLY | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0), 0);
    if (in < 0)
        return -1;
    int out = ovnfs_impl_mkostemps(tmp, 0, O_CLOEXEC), err = 0;
    if (out < 0) {
        err = errno;
        ovnfs_impl_close(in);
        return ovnfs_fail(err);
    }
    if (ovnfs_impl_fstat(in, &st))
        err = errno;
    off_t srcpos = 0, dstpos = 0;
    OfdHandle *a = ovnfs_fd_acquire(in), *b = ovnfs_fd_acquire(out);
    if (!a && !b)
        err = EXDEV;
    while (!err && srcpos < st.st_size) {
        ssize_t n = stream_copy(in, a, &srcpos, out, b, &dstpos, (size_t)(st.st_size - srcpos));
        if (n <= 0)
            err = n < 0 ? errno : EIO;
    }
    ovnfs_ofd_release(a);
    ovnfs_ofd_release(b);
    if (!err && clone_metadata(in, out, &st, owners) < 0)
        err = errno;
    if (ovnfs_impl_close(out) < 0 && !err)
        err = errno;
    if (ovnfs_impl_close(in) < 0 && !err)
        err = errno;
#ifdef __APPLE__
    unsigned excl = RENAME_EXCL;
#else
    unsigned excl = RENAME_NOREPLACE;
#endif
    if (!err && ovnfs_impl_renameat(AT_FDCWD, tmp, AT_FDCWD, dst, excl) < 0)
        err = errno;
    if (err) {
        ovnfs_impl_unlinkat(AT_FDCWD, tmp, 0);
        return ovnfs_fail(err);
    }
    return 0;
}
int ovnfs_impl_clonefileat(int fd, const char *p, int dfd, const char *dst, uint32_t flags) {
#ifdef __APPLE__
    bool nofollow = flags & CLONE_NOFOLLOW;
#else
    bool nofollow = flags & OVNFS_COPY_NOFOLLOW;
#endif
    ROUTE(!nofollow);
    char dr[PATH_MAX], dh[PATH_MAX];
    int d = ovnfs_resolve_path(dfd, dst, false, dr, dh);
    if (d < 0)
        return -1;
    size_t co = k ? strcspn(rel, "/") : 0;
    bool cross = k != d || (k && d && (strcspn(dr, "/") != co || strncmp(rel, dr, co)));
    if (cross) {
        bool owners = true;
#ifdef __APPLE__
        if (flags & ~(CLONE_NOFOLLOW | CLONE_NOOWNERCOPY))
            return ovnfs_fail(ENOTSUP);
        owners = !(flags & CLONE_NOOWNERCOPY);
#endif
        if (d && ovnfs_absolute(dr, dh))
            return -1;
        return stream_clone(fd, p, dh, nofollow, owners);
    }
    if (!k) {
#ifdef __APPLE__
        return REAL(clonefileat)(AT_FDCWD, host, AT_FDCWD, dh, flags);
#else
        return ovnfs_fail(ENOTSUP);
#endif
    }
    ovnfs_shm_drain_all();
    OvnfsCopyRangeReq req = {.src_path_len = (uint32_t)strlen(rel),
                             .dst_path_len = (uint32_t)strlen(dr)};
    return command((OvnfsSqe){.opcode = OP_COPY_RANGE,
                              .aux0 = OVNFS_COPY_CLONE | (nofollow ? OVNFS_COPY_NOFOLLOW : 0)},
                   &req, sizeof(req), rel, req.src_path_len, dr, req.dst_path_len, NULL, 0, NULL, false);
}
ssize_t ovnfs_impl_copy_file_range(int in, off_t *in_pos, int out, off_t *out_pos, size_t n,
                                   unsigned flags) {
    OfdHandle *a = ovnfs_fd_acquire(in), *b = ovnfs_fd_acquire(out);
    ssize_t r = -1;
    if (!a && !b) {
#ifdef __linux__
        return REAL(copy_file_range)(in, in_pos, out, out_pos, n, flags);
#else
        return ovnfs_fail(ENOTSUP);
#endif
    }
    if (flags || (in_pos && *in_pos < 0) || (out_pos && *out_pos < 0)) {
        errno = EINVAL;
        goto end;
    }
    if (!n) {
        r = 0;
        goto end;
    }
    if (!a || !b) {
        r = stream_copy(in, a, in_pos, out, b, out_pos, n);
        goto end;
    }
    OfdHandle *first = (uintptr_t)a < (uintptr_t)b ? a : b, *second = first == a ? b : a;
    pthread_mutex_lock(&first->io_lock);
    if (first != second)
        pthread_mutex_lock(&second->io_lock);
    if (ovnfs_ofd_barrier(a) || ovnfs_ofd_barrier(b))
        goto unlock;
    ovnfs_ra_discard(b);
    off_t src = in_pos ? *in_pos : a->offset, dst = out_pos ? *out_pos : b->offset;
    OvnfsCqe cq;
    if (!in_pos && a->offset_shared) {
        if (ovnfs_shm_submit_sync(
                -1, &(OvnfsSqe){.opcode = OP_LSEEK, .ofd_id = a->ofd_id, .aux0 = SEEK_CUR}, &cq))
            goto unlock;
        src = (off_t)cq.res_val;
    }
    if (!out_pos && b->offset_shared) {
        if (ovnfs_shm_submit_sync(
                -1, &(OvnfsSqe){.opcode = OP_LSEEK, .ofd_id = b->ofd_id, .aux0 = SEEK_CUR}, &cq))
            goto unlock;
        dst = (off_t)cq.res_val;
    }
    if (n > (uint64_t)(INT64_MAX - src) || n > (uint64_t)(INT64_MAX - dst)) {
        errno = EOVERFLOW;
        goto unlock;
    }
    OvnfsCopyRangeReq req = {.dst_off = (uint64_t)dst, .len = n};
    int ok = command(
        (OvnfsSqe){
            .opcode = OP_COPY_RANGE, .ofd_id = a->ofd_id, .node_id = b->ofd_id, .offset = (uint64_t)src},
        &req, sizeof(req), NULL, 0, NULL, 0, NULL, 0, &cq, false);
    if (!ok) {
        if (cq.res_val > n) {
            errno = EPROTO;
            goto unlock;
        }
        r = (ssize_t)cq.res_val;
        src += r;
        dst += r;
        if (in_pos)
            *in_pos = src;
        else {
            a->offset = src;
            if (a->offset_shared)
                (void)ovnfs_shm_submit_sync(
                    -1, &(OvnfsSqe){.opcode = OP_LSEEK, .ofd_id = a->ofd_id, .offset = (uint64_t)src},
                    NULL);
        }
        if (out_pos)
            *out_pos = dst;
        else {
            b->offset = dst;
            if (b->offset_shared)
                (void)ovnfs_shm_submit_sync(
                    -1, &(OvnfsSqe){.opcode = OP_LSEEK, .ofd_id = b->ofd_id, .offset = (uint64_t)dst},
                    NULL);
        }
    }
unlock:
    if (first != second)
        pthread_mutex_unlock(&second->io_lock);
    pthread_mutex_unlock(&first->io_lock);
end:
    ovnfs_ofd_release(a);
    ovnfs_ofd_release(b);
    return r;
}
int ovnfs_impl_readdir_bulk(OfdHandle *o, DirListing **out) {
    if (o->kind != 2)
        return ovnfs_fail(ENOTDIR);
    if (ovnfs_shm_ensure_attached())
        return -1;
    const OvnfsEpochPage *ep = ovnfs_epochs();
    if (!ep || o->checkout_slot >= OVNFS_SLOT_COUNT)
        return ovnfs_fail(EIO);
    uint64_t epoch = ep->slot_any_epoch[o->checkout_slot];
    DirListing *l = o->listing;
    if (l && l->slot_any_epoch == epoch) {
        *out = l;
        return 0;
    }
    l = calloc(1, sizeof(*l));
    if (!l)
        return -1;
    uint32_t cap = 0, slab = ovnfs_slab_alloc(262144, &cap);
    if (!slab) {
        free(l);
        return -1;
    }
    char *data = ovnfs_slab_ptr(slab);
    uint64_t cookie = 0;
    l->slot_any_epoch = epoch;
    for (;;) {
        OvnfsCqe cq;
        if (ovnfs_shm_submit_sync(-1,
                                  &(OvnfsSqe){.opcode = OP_READDIR_BULK,
                                              .ofd_id = o->ofd_id,
                                              .offset = cookie,
                                              .data_off = slab,
                                              .data_len = cap,
                                              .aux0 = 2},
                                  &cq))
            goto fail;
        if (cq.res_len > cap || cq.aux > cq.res_len / 144)
            goto malformed;
        uint32_t at = 0, records = 0;
        while (at < cq.res_len) {
            if (cq.res_len - at < sizeof(OvnfsDirentBulk))
                goto malformed;
            OvnfsDirentBulk *d = (void *)(data + at);
            uint32_t n = d->name_len, bytes = d->rec_len;
            if (!n || n > 255 || bytes < sizeof(*d) + n + 1 || bytes % 8 || bytes > cq.res_len - at ||
                d->name[n] != 0 || memchr(d->name, 0, n) || memchr(d->name, '/', n))
                goto malformed;
            if (l->count == l->cap) {
                size_t size = l->cap ? l->cap * 2 : 32;
                if (size < l->cap || size > SIZE_MAX / sizeof(*l->entries)) {
                    errno = ENOMEM;
                    goto fail;
                }
                void *v = realloc(l->entries, size * sizeof(*l->entries));
                if (!v)
                    goto fail;
                l->entries = v;
                l->cap = size;
            }
            DirListingEntry *e = l->entries + l->count++;
            e->attr = d->attr;
            e->cookie = d->cookie;
            e->name_len = d->name_len;
            e->d_type = d->d_type;
            memcpy(e->name, d->name, n + 1);
            if (strcmp(e->name, ".") && strcmp(e->name, "..")) {
                char key[PATH_MAX];
                size_t pn = o->path_len, kn = pn + (pn != 0) + n;
                if (kn < sizeof(key)) {
                    memcpy(key, o->path, pn);
                    if (pn)
                        key[pn++] = '/';
                    memcpy(key + pn, d->name, n + 1);
                    ovnfs_cache_put_attr(key, kn, true, &d->attr);
                }
            }
            at += bytes;
            records++;
        }
        if (records != cq.aux)
            goto malformed;
        if (cq.flags_phase & OVNFS_CQE_EOF)
            break;
        if (cq.res_val <= cookie || !records)
            goto malformed;
        cookie = cq.res_val;
    }
    if (o->listing) {
        l->pos = o->listing->pos < l->count ? o->listing->pos : l->count;
        ovnfs_dir_listing_free(o->listing);
    }
    ovnfs_slab_free(slab);
    *out = o->listing = l;
    return 0;
malformed:
    errno = EPROTO;
fail:
    ovnfs_slab_free(slab);
    ovnfs_dir_listing_free(l);
    return -1;
}
static int temp(char *p, int suffix, int flags, bool dir) {
    size_t n = strlen(p);
    if (suffix < 0 || (size_t)suffix + 6 > n)
        return ovnfs_fail(EINVAL);
    char *xs = p + n - suffix - 6;
    if (memcmp(xs, "XXXXXX", 6))
        return ovnfs_fail(EINVAL);
    const char chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    for (unsigned attempt = 0; attempt < 1024; attempt++) {
        for (int i = 0; i < 6; i++)
            xs[i] = chars[arc4random_uniform(sizeof(chars) - 1)];
        int r = dir ? ovnfs_impl_mkdirat(AT_FDCWD, p, 0700)
                    : ovnfs_impl_openat(AT_FDCWD, p, flags | O_CREAT | O_EXCL | O_RDWR, 0600);
        if (r >= 0 || errno != EEXIST)
            return r;
    }
    return ovnfs_fail(EEXIST);
}
int ovnfs_impl_mkostemps(char *p, int suffix, int flags) {
    return temp(p, suffix, flags, false);
}
char *ovnfs_impl_mkdtemp(char *p) {
    return temp(p, 0, 0, true) < 0 ? NULL : p;
}
