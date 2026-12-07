#include "hook_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    uint64_t id;
    size_t refs;
} Lease;
typedef struct Range {
    struct Range *next;
    uintptr_t begin, end;
    uint64_t offset;
    Lease *lease;
} Range;
static pthread_mutex_t range_lock = PTHREAD_MUTEX_INITIALIZER;
static Range *ranges;
static uintptr_t vend(uintptr_t start, size_t n) {
    size_t mask = (size_t)sysconf(_SC_PAGESIZE) - 1;
    if (n > UINTPTR_MAX - mask || ((n + mask) & ~mask) > UINTPTR_MAX - start)
        return UINTPTR_MAX;
    return start + ((n + mask) & ~mask);
}
/* Keep range membership unchanged from daemon retention through fork. */
bool ovnfs_mmap_fork_prepare(void) {
    pthread_mutex_lock(&range_lock);
    return ranges != NULL;
}
void ovnfs_mmap_fork_parent(void) {
    pthread_mutex_unlock(&range_lock);
}
bool ovnfs_mmap_has_active(void) {
    pthread_mutex_lock(&range_lock);
    bool active = ranges != NULL;
    pthread_mutex_unlock(&range_lock);
    return active;
}
void ovnfs_mmap_reinit_after_fork(void) {
    range_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
}
/* At most one existing interval can surround both ends of a removal. */
static int reserve_split(uintptr_t lo, uintptr_t hi, Range **extra) {
    for (Range *r = ranges; r; r = r->next)
        if (r->begin < lo && hi < r->end) {
            *extra = malloc(sizeof(**extra));
            return *extra ? 0 : -1;
        }
    return 0;
}
static int forget(uintptr_t lo, uintptr_t hi, Range *extra) {
    int err = 0;
    for (Range **at = &ranges; *at;) {
        Range *r = *at;
        if (hi <= r->begin || r->end <= lo) {
            at = &r->next;
            continue;
        }
        if (r->lease->refs != 1 || lo > r->begin || hi < r->end) {
            uintptr_t a = lo > r->begin ? lo : r->begin, b = hi < r->end ? hi : r->end;
            if (ovnfs_shm_ctrl_mmap_sync(r->lease->id, r->offset + (a - r->begin), b - a) < 0 && !err)
                err = errno;
        }
        if (lo > r->begin && hi < r->end) {
            *extra = *r;
            ++extra->lease->refs;
            extra->offset += hi - r->begin;
            extra->begin = hi;
            r->end = lo;
            r->next = extra;
            break;
        }
        if (lo > r->begin) {
            r->end = lo;
            at = &r->next;
            continue;
        }
        if (hi < r->end) {
            r->offset += hi - r->begin;
            r->begin = hi;
            at = &r->next;
            continue;
        }
        *at = r->next;
        if (--r->lease->refs == 0) {
            if (ovnfs_shm_ctrl_mmap_release(r->lease->id) < 0 && !err)
                err = errno;
            free(r->lease);
        }
        free(r);
    }
    if (err) {
        errno = err;
        return -1;
    }
    return 0;
}
/* Obtain a native vnode from the daemon; never mmap the virtual sentinel. */
void *ovnfs_hook_mmap(void *address, size_t len, int prot, int flags, int fd, off_t off) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_REAL(mmap)(address, len, prot, flags, fd, off);
    OfdHandle *o = fd >= 0 && !(flags & MAP_ANON) ? ovnfs_fd_acquire(fd) : NULL;
    if (!o && !(flags & MAP_FIXED))
        return OVNFS_REAL(mmap)(address, len, prot, flags, fd, off);
    int backing = -1;
    uint64_t id = 0, size;
    uint32_t attrs;
    Range *record = NULL, *extra = NULL;
    Lease *lease = NULL;
    if (o) {
        /* mmap(2): a mapping reads its file, and a shared writable one writes it. */
        int access = (int)(o->open_flags & O_ACCMODE);
        if (access == O_WRONLY || ((flags & MAP_SHARED) && (prot & PROT_WRITE) && access != O_RDWR)) {
            ovnfs_ofd_release(o);
            errno = EACCES;
            return MAP_FAILED;
        }
    }
    if (o && ovnfs_ofd_barrier(o) < 0) {
        ovnfs_ofd_release(o);
        return MAP_FAILED;
    }
    ++g_ovnfs_in_hook;
    pthread_mutex_lock(&range_lock);
    if (o) {
        int rc = ovnfs_shm_ctrl_get_mmap_fd(o->ofd_id, o->node_id, (uint32_t)prot, (uint32_t)flags,
                                            o->path, &backing, &id, &attrs, &size);
        ovnfs_ofd_release(o);
        if (rc < 0)
            goto fail;
        if (id) {
            record = malloc(sizeof(*record));
            lease = malloc(sizeof(*lease));
            if (!record || !lease)
                goto fail;
        }
    }
    if ((flags & MAP_FIXED) &&
        reserve_split((uintptr_t)address, vend((uintptr_t)address, len), &extra) < 0) {
        goto fail;
    }
    void *p = OVNFS_REAL(mmap)(address, len, prot, flags, backing >= 0 ? backing : fd, off);
    if (p == MAP_FAILED)
        goto fail;
    uintptr_t lo = (uintptr_t)p, hi = vend(lo, len);
    if (flags & MAP_FIXED)
        (void)forget(lo, hi, extra);
    if (record) {
        *lease = (Lease){id, 1};
        *record = (Range){ranges, lo, hi, (uint64_t)off, lease};
        ranges = record;
    }
    pthread_mutex_unlock(&range_lock);
    --g_ovnfs_in_hook;
    if (backing >= 0)
        OVNFS_REAL(close)(backing);
    return p;
fail:
    {
        int e = errno;
        free(extra);
        free(record);
        free(lease);
        if (backing >= 0)
            OVNFS_REAL(close)(backing);
        if (id)
            (void)ovnfs_shm_ctrl_mmap_release(id);
        pthread_mutex_unlock(&range_lock);
        --g_ovnfs_in_hook;
        errno = e;
        return MAP_FAILED;
    }
}
/* On a successful host unmap retire precisely the unmapped portions of leases. */
int ovnfs_hook_munmap(void *addr, size_t len) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_REAL(munmap)(addr, len);
    uintptr_t lo = (uintptr_t)addr, hi = vend(lo, len);
    Range *extra = NULL;
    pthread_mutex_lock(&range_lock);
    ++g_ovnfs_in_hook;
    int rc = reserve_split(lo, hi, &extra);
    if (!rc)
        rc = OVNFS_REAL(munmap)(addr, len);
    if (!rc)
        rc = forget(lo, hi, extra);
    else
        free(extra);
    pthread_mutex_unlock(&range_lock);
    --g_ovnfs_in_hook;
    return rc;
}
/* Publish only file-offset ranges overlapping the successful native sync. */
int ovnfs_hook_msync(void *addr, size_t len, int flags) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_REAL(msync)(addr, len, flags);
    uintptr_t lo = (uintptr_t)addr, hi = vend(lo, len);
    ++g_ovnfs_in_hook;
    pthread_mutex_lock(&range_lock);
    int rc = OVNFS_REAL(msync)(addr, len, flags);
    for (Range *r = ranges; !rc && r; r = r->next) {
        uintptr_t a = r->begin > lo ? r->begin : lo, b = r->end < hi ? r->end : hi;
        if (a < b)
            rc = ovnfs_shm_ctrl_mmap_sync(r->lease->id, r->offset + (a - r->begin), b - a);
    }
    pthread_mutex_unlock(&range_lock);
    --g_ovnfs_in_hook;
    return rc;
}
int ovnfs_hook_madvise(void *addr, size_t len, int advice) {
    return OVNFS_REAL(madvise)(addr, len, advice);
}
