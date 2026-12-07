#include "hook_internal.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

/* A real Darwin DIR prefix is retained for clients inspecting __dd_fd. Linux DIR is opaque. */
typedef struct {
#ifdef __APPLE__
    DIR pub;
#else
    int fd;
#endif
    struct dirent entry;
} Directory;
static DIR *make_dir(int fd) {
    Directory *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
#ifdef __APPLE__
    d->pub.__dd_fd = fd;
    return &d->pub;
#else
    d->fd = fd;
    return (DIR *)((uintptr_t)d | 1);
#endif
}
static Directory *synthetic(DIR *d, int *fd) {
#ifdef __APPLE__
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return NULL;
    int n = d->__dd_fd;
    OfdHandle *o = ovnfs_fd_acquire(n);
    if (!o)
        return NULL;
    ovnfs_ofd_release(o);
    *fd = n;
    return (Directory *)d;
#else
    if (!((uintptr_t)d & 1))
        return NULL;
    Directory *v = (Directory *)((uintptr_t)d - 1);
    *fd = v->fd;
    return v;
#endif
}
/* Destroy an OFD-owned bulk listing. */
void ovnfs_dir_listing_free(DirListing *l) {
    if (l) {
        free(l->entries);
        free(l);
    }
}

/* Adopt a virtual directory descriptor, preserving caller ownership on failure. */
DIR *ovnfs_hook_fdopendir(int fd) {
    OfdHandle *o = g_ovnfs_active && !g_ovnfs_in_hook ? ovnfs_fd_acquire(fd) : NULL;
    if (!o)
        return OVNFS_NEXT(fdopendir)(fd);
    bool dir = o->kind == 2;
    ovnfs_ofd_release(o);
    if (!dir) {
        errno = ENOTDIR;
        return NULL;
    }
    return make_dir(fd);
}
static DIR *open_at(int at, const char *path) {
    int fd = ovnfs_impl_openat(at, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0)
        return NULL;
    DIR *d = ovnfs_hook_fdopendir(fd);
    if (!d) {
        int e = errno;
        ovnfs_impl_close(fd);
        errno = e;
    }
    return d;
}
DIR *ovnfs_hook_opendir(const char *path) {
    return g_ovnfs_active && !g_ovnfs_in_hook ? open_at(AT_FDCWD, path) : OVNFS_REAL(opendir)(path);
}
#ifdef __APPLE__
DIR *ovnfs_hook___opendir2(const char *path, int flags) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return __opendir2(path, flags);
    char rel[PATH_MAX], host[PATH_MAX];
    int v = ovnfs_resolve_path(AT_FDCWD, path, true, rel, host);
    return v < 0 ? NULL : v ? open_at(AT_FDCWD, path) : __opendir2(host, flags);
}
#endif
int ovnfs_hook_dirfd(DIR *d) {
    int fd;
    return synthetic(d, &fd) ? fd : OVNFS_REAL(dirfd)(d);
}
int ovnfs_hook_closedir(DIR *d) {
    int fd;
    Directory *v = synthetic(d, &fd);
    if (!v)
        return OVNFS_REAL(closedir)(d);
    free(v);
    return ovnfs_impl_close(fd);
}
/* Called under the OFD's io_lock. Compare-and-set is needed after fork: two
 * processes can compute different byte counts from the same directory cookie. */
int ovnfs_dir_cursor(OfdHandle *o, uint64_t *pos) {
    if (o->offset_shared) {
        OvnfsCqe c;
        OvnfsSqe q = {.opcode = OP_LSEEK, .ofd_id = o->ofd_id, .aux0 = SEEK_CUR};
        if (ovnfs_shm_submit_sync(-1, &q, &c) < 0)
            return -1;
        o->offset = (off_t)c.res_val;
    }
    *pos = (uint64_t)o->offset;
    return 0;
}
int ovnfs_dir_advance(OfdHandle *o, uint64_t old, uint64_t pos, bool compare) {
    if (o->offset_shared) {
        OvnfsSqe q = {.opcode = OP_LSEEK,
                      .ofd_id = o->ofd_id,
                      .offset = pos,
                      .aux0 = SEEK_SET,
                      .aux1 = compare,
                      .aux2 = (uint32_t)old,
                      .aux3 = (uint32_t)(old >> 32)};
        if (ovnfs_shm_submit_sync(-1, &q, NULL) < 0)
            return -1;
    } else if (compare && (uint64_t)o->offset != old)
        return ovnfs_fail(EAGAIN);
    o->offset = (off_t)pos;
    return 0;
}
/* The cookie is a listing index. The first two records represent . and .. . */
static size_t emit_dirent(struct dirent *d, OfdHandle *o, DirListing *l, uint64_t pos) {
    if (pos >= 2 && pos - 2 >= l->count)
        return 0;
    const DirListingEntry *e = pos < 2 ? NULL : &l->entries[pos - 2];
    size_t n = e ? e->name_len : (size_t)pos + 1;
    size_t bytes = (offsetof(struct dirent, d_name) + n + 1 + 7) & ~(size_t)7;
    d->d_ino = e ? e->attr.ino : o->node_id;
    d->d_type = e ? e->d_type : DT_DIR;
    d->d_reclen = (unsigned short)bytes;
    if (pos == 1 && o->path_len) {
        char parent[PATH_MAX];
        const char *slash = strrchr(o->path, '/');
        size_t length = slash ? (size_t)(slash - o->path) : 0;
        memcpy(parent, o->path, length);
        parent[length] = 0;
        OvnfsAttr attr;
        if (ovnfs_raw_stat(parent, &attr) == 0)
            d->d_ino = attr.ino;
    }
#ifdef __APPLE__
    d->d_seekoff = pos + 1;
    d->d_namlen = (uint16_t)n;
#else
    d->d_off = (off_t)(pos + 1);
#endif
    memcpy(d->d_name, e ? e->name : "..", n);
    memset(d->d_name + n, 0, bytes - (offsetof(struct dirent, d_name) + n));
    return bytes;
}
static int read_one(int fd, struct dirent *d, struct dirent **out) {
    *out = NULL;
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return EBADF;
    pthread_mutex_lock(&o->io_lock);
    DirListing *l;
    int err = 0;
    if (ovnfs_impl_readdir_bulk(o, &l) < 0)
        err = errno;
    else
        for (;;) {
            uint64_t pos;
            if (ovnfs_dir_cursor(o, &pos) < 0) {
                err = errno;
                break;
            }
            if (!emit_dirent(d, o, l, pos))
                break;
            if (!ovnfs_dir_advance(o, pos, pos + 1, true)) {
                *out = d;
                break;
            }
            if (errno != EAGAIN) {
                err = errno;
                break;
            }
        }
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
    return err;
}
struct dirent *ovnfs_hook_readdir(DIR *d) {
    int fd;
    Directory *v = synthetic(d, &fd);
    if (!v)
        return OVNFS_REAL(readdir)(d);
    int saved = errno;
    struct dirent *out;
    int e = read_one(fd, &v->entry, &out);
    errno = e ? e : saved;
    return out;
}
#ifdef __APPLE__
extern struct dirent *_readdir_unlocked(DIR *, int);
struct dirent *ovnfs_hook__readdir_unlocked(DIR *d, int skipdeleted) {
    int fd;
    if (!synthetic(d, &fd))
        return _readdir_unlocked(d, skipdeleted);
    return ovnfs_hook_readdir(d);
}
#endif
int ovnfs_hook_readdir_r(DIR *d, struct dirent *e, struct dirent **out) {
    int fd;
    if (synthetic(d, &fd)) {
        struct dirent tmp, *entry;
        int rc = read_one(fd, &tmp, &entry);
        *out = NULL;
        if (entry) {
            memcpy(e, entry, offsetof(struct dirent, d_name) + strlen(entry->d_name) + 1);
            *out = e;
        }
        return rc;
    }
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    return OVNFS_NEXT(readdir_r)(d, e, out);
#pragma GCC diagnostic pop
}
long ovnfs_hook_telldir(DIR *d) {
    int fd;
    if (!synthetic(d, &fd))
        return OVNFS_REAL(telldir)(d);
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o) {
        errno = EBADF;
        return -1;
    }
    uint64_t pos = 0;
    pthread_mutex_lock(&o->io_lock);
    int rc = ovnfs_dir_cursor(o, &pos);
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
    return rc < 0 ? -1 : (long)pos;
}
void ovnfs_hook_seekdir(DIR *d, long pos) {
    int fd;
    if (!synthetic(d, &fd)) {
        OVNFS_REAL(seekdir)(d, pos);
        return;
    }
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o) {
        errno = EBADF;
        return;
    }
    pthread_mutex_lock(&o->io_lock);
    if (pos >= 0)
        (void)ovnfs_dir_advance(o, 0, (uint64_t)pos, false);
    if (!pos) {
        ovnfs_dir_listing_free(o->listing);
        o->listing = NULL;
    }
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
}
void ovnfs_hook_rewinddir(DIR *d) {
    int fd;
    if (!synthetic(d, &fd))
        OVNFS_REAL(rewinddir)(d);
    else
        ovnfs_hook_seekdir(d, 0);
}
static ssize_t get_entries(OfdHandle *o, void *buf, size_t cap, off_t *base, bool legacy) {
    ssize_t used = 0;
    DirListing *l;
    pthread_mutex_lock(&o->io_lock);
    if (ovnfs_impl_readdir_bulk(o, &l) < 0)
        used = -1;
    else {
    retry:;
        uint64_t start, pos;
        if (ovnfs_dir_cursor(o, &start) < 0) {
            used = -1;
            goto done;
        }
        pos = start;
        used = 0;
        struct dirent d;
        for (;;) {
            size_t n = emit_dirent(&d, o, l, pos);
            if (!n)
                break;
            const void *record = &d;
#ifdef __APPLE__
            struct old_entry {
                uint32_t ino;
                uint16_t reclen;
                uint8_t type, namelen;
                char name[256];
            } old;
            if (legacy) {
                n = (offsetof(struct old_entry, name) + d.d_namlen + 1 + 3) & ~(size_t)3;
                old.ino = (uint32_t)d.d_ino;
                old.reclen = (uint16_t)n;
                old.type = d.d_type;
                old.namelen = (uint8_t)d.d_namlen;
                memset(old.name, 0, n - sizeof(old) + sizeof(old.name));
                memcpy(old.name, d.d_name, old.namelen);
                record = &old;
            }
#else
            (void)legacy;
#endif
            if (n > cap - (size_t)used) {
                if (!used) {
                    errno = EINVAL;
                    used = -1;
                }
                break;
            }
            memcpy((char *)buf + used, record, n);
            used += (ssize_t)n;
            ++pos;
        }
        if (used > 0 && ovnfs_dir_advance(o, start, pos, true) < 0) {
            if (errno == EAGAIN)
                goto retry;
            used = -1;
        }
        if (base && used >= 0)
            *base = (off_t)start;
    }
done:
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
    return used;
}
#ifdef __APPLE__
extern ssize_t __getdirentries64(int, void *, size_t, off_t *);
extern int old_getdirentries(int, char *, int, long *) __asm__("_getdirentries");
ssize_t ovnfs_hook___getdirentries64(int fd, void *buf, size_t n, off_t *base) {
    OfdHandle *o = g_ovnfs_active && !g_ovnfs_in_hook ? ovnfs_fd_acquire(fd) : NULL;
    return o ? get_entries(o, buf, n, base, false) : __getdirentries64(fd, buf, n, base);
}
int ovnfs_hook_getdirentries(int fd, char *buf, int n, long *base) {
    OfdHandle *o = g_ovnfs_active && !g_ovnfs_in_hook ? ovnfs_fd_acquire(fd) : NULL;
    if (!o)
        return old_getdirentries(fd, buf, n, base);
    if (n < 0) {
        ovnfs_ofd_release(o);
        errno = EINVAL;
        return -1;
    }
    off_t pos = 0;
    int r = (int)get_entries(o, buf, (size_t)n, &pos, true);
    if (r >= 0 && base)
        *base = (long)pos;
    return r;
}
#else
ssize_t ovnfs_hook_getdents64(int fd, void *buf, size_t n) {
    OfdHandle *o = g_ovnfs_active && !g_ovnfs_in_hook ? ovnfs_fd_acquire(fd) : NULL;
    return o ? get_entries(o, buf, n, NULL, false) : syscall(SYS_getdents64, fd, buf, n);
}
#endif

typedef int (*Filter)(const struct dirent *);
typedef int (*Compare)(const struct dirent **, const struct dirent **);
static int collect(DIR *dir, struct dirent ***list, Filter filter, Compare cmp
#ifdef __BLOCKS__
                   ,
                   int (^select_b)(const struct dirent *),
                   int (^cmp_b)(const struct dirent **, const struct dirent **)
#endif
) {
    if (!dir)
        return -1;
    struct dirent **rows = NULL;
    size_t count = 0, cap = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = ovnfs_hook_readdir(dir);
        if (!e) {
            if (errno)
                goto fail;
            break;
        }
        if ((filter && !filter(e))
#ifdef __BLOCKS__
            || (select_b && !select_b(e))
#endif
        )
            continue;
        if (count == INT_MAX) {
            errno = EOVERFLOW;
            goto fail;
        }
        if (count == cap) {
            cap = cap ? cap * 2 : 32;
            void *p = realloc(rows, cap * sizeof(*rows));
            if (!p)
                goto fail;
            rows = p;
        }
        struct dirent *p = malloc(e->d_reclen);
        if (!p)
            goto fail;
        memcpy(p, e, e->d_reclen);
        rows[count++] = p;
    }
    ovnfs_hook_closedir(dir);
    if (count > 1 && cmp)
        qsort(rows, count, sizeof(*rows), (int (*)(const void *, const void *))cmp);
#ifdef __BLOCKS__
    if (count > 1 && cmp_b)
        qsort_b(rows, count, sizeof(*rows), ^int(const void *a, const void *b) {
          return cmp_b((const struct dirent **)a, (const struct dirent **)b);
        });
#endif
    *list = rows;
    return (int)count;
fail:
    {
        int e = errno;
        while (count)
            free(rows[--count]);
        free(rows);
        ovnfs_hook_closedir(dir);
        errno = e;
        return -1;
    }
}
int ovnfs_hook_scandirat(int at, const char *path, struct dirent ***list, Filter filter, Compare cmp) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(scandirat)(at, path, list, filter, cmp);
    return collect(open_at(at, path), list, filter, cmp
#ifdef __BLOCKS__
                   ,
                   NULL, NULL
#endif
    );
}
int ovnfs_hook_scandir(const char *path, struct dirent ***list, Filter filter, Compare cmp) {
    return ovnfs_hook_scandirat(AT_FDCWD, path, list, filter, cmp);
}
#ifdef __BLOCKS__
int ovnfs_hook_scandirat_b(int at, const char *path, struct dirent ***list,
                           int (^filter)(const struct dirent *),
                           int (^cmp)(const struct dirent **, const struct dirent **)) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return scandirat_b(at, path, list, filter, cmp);
    return collect(open_at(at, path), list, NULL, NULL, filter, cmp);
}
int ovnfs_hook_scandir_b(const char *path, struct dirent ***list, int (^filter)(const struct dirent *),
                         int (^cmp)(const struct dirent **, const struct dirent **)) {
    return ovnfs_hook_scandirat_b(AT_FDCWD, path, list, filter, cmp);
}
#endif
