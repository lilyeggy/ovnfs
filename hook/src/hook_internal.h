#ifndef OVNFS_HOOK_INTERNAL_H
#define OVNFS_HOOK_INTERNAL_H
#include "ovnfs_shm_abi.h"
#include "ovnfs_route_filter.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/clonefile.h>
#else
#include <sys/statfs.h>
#endif
#if defined(__APPLE__)
#define OVNFS_NEXT(fn) fn
#else
#include <dlfcn.h>
#define OVNFS_NEXT(fn)                                                                                  \
    (__extension__({                                                                                    \
        static _Atomic(void *) cache;                                                                   \
        void *p = atomic_load_explicit(&cache, memory_order_relaxed);                                   \
        if (!p) {                                                                                       \
            p = dlsym(RTLD_NEXT, #fn);                                                                  \
            atomic_store_explicit(&cache, p, memory_order_relaxed);                                     \
        }                                                                                               \
        (__typeof__(&fn))p;                                                                             \
    }))
#endif
struct OfdHandle;
#if defined(__linux__)
#define OVNFS_REAL_MEMBERS(X)                                                                           \
    X(mmap)                                                                                             \
    X(munmap)                                                                                           \
    X(msync)                                                                                            \
    X(madvise)                                                                                          \
    X(opendir)                                                                                          \
    X(fdopendir)                                                                                        \
    X(closedir)                                                                                         \
    X(readdir)                                                                                          \
    X(dirfd)                                                                                            \
    X(seekdir)                                                                                          \
    X(telldir)                                                                                          \
    X(rewinddir)                                                                                        \
    X(dup)                                                                                              \
    X(dup2)                                                                                             \
    X(open)                                                                                             \
    X(openat)                                                                                           \
    X(close)                                                                                            \
    X(fcntl)                                                                                            \
    X(read)                                                                                             \
    X(write)                                                                                            \
    X(pread)                                                                                            \
    X(pwrite)                                                                                           \
    X(readv)                                                                                            \
    X(writev)                                                                                           \
    X(preadv)                                                                                           \
    X(pwritev)                                                                                          \
    X(lseek)                                                                                            \
    X(ftruncate)                                                                                        \
    X(truncate)                                                                                         \
    X(fsync)                                                                                            \
    X(fdatasync)                                                                                        \
    X(flock)                                                                                            \
    X(ioctl)                                                                                            \
    X(fstat)                                                                                            \
    X(stat)                                                                                             \
    X(lstat)                                                                                            \
    X(fstatat)                                                                                          \
    X(faccessat)                                                                                        \
    X(fchmodat)                                                                                         \
    X(fchmod)                                                                                           \
    X(fchownat)                                                                                         \
    X(fchown)                                                                                           \
    X(utimensat)                                                                                        \
    X(futimens)                                                                                         \
    X(mkdirat)                                                                                          \
    X(unlinkat)                                                                                         \
    X(renameat)                                                                                         \
    X(renameat2)                                                                                        \
    X(linkat)                                                                                           \
    X(symlinkat)                                                                                        \
    X(readlinkat)                                                                                       \
    X(realpath)                                                                                         \
    X(chdir)                                                                                            \
    X(fchdir)                                                                                           \
    X(getcwd)                                                                                           \
    X(statfs)                                                                                           \
    X(fstatfs)                                                                                          \
    X(statvfs)                                                                                          \
    X(fstatvfs)                                                                                         \
    X(getxattr)                                                                                         \
    X(lgetxattr)                                                                                        \
    X(fgetxattr)                                                                                        \
    X(setxattr)                                                                                         \
    X(lsetxattr)                                                                                        \
    X(fsetxattr)                                                                                        \
    X(listxattr)                                                                                        \
    X(llistxattr)                                                                                       \
    X(flistxattr)                                                                                       \
    X(removexattr)                                                                                      \
    X(lremovexattr)                                                                                     \
    X(fremovexattr)                                                                                     \
    X(copy_file_range)                                                                                  \
    X(mkostemps)                                                                                        \
    X(mkdtemp)                                                                                          \
    X(_exit)
typedef struct RealLibc {
#define OVNFS_FIELD(n) __typeof__(&n) n;
    OVNFS_REAL_MEMBERS(OVNFS_FIELD)
#undef OVNFS_FIELD
} RealLibc;
extern RealLibc g_ovnfs_real;
#endif
/* Re-entrancy & lifecycle */
extern volatile int g_ovnfs_active;
extern _Thread_local int g_ovnfs_in_hook;
/* At an outer transaction's commit, enabling cancellation may unwind instead
 * of returning through the hook trampoline. User cleanup must see virtual fds. */
static inline void ovnfs_restore_hook_cancel(int state, bool cancellation_point) {
    if (state == PTHREAD_CANCEL_DISABLE)
        return;
    int depth = g_ovnfs_in_hook;
    g_ovnfs_in_hook = 0;
    pthread_setcancelstate(state, NULL);
    if (cancellation_point)
        pthread_testcancel(); /* Re-enabling deferred cancellation alone need not deliver it. */
    g_ovnfs_in_hook = depth;
}
extern char g_ovnfs_mount[PATH_MAX];
extern size_t g_ovnfs_mount_len;
extern char g_ovnfs_mount_real[PATH_MAX];
extern size_t g_ovnfs_mount_real_len;
extern char g_ovnfs_root[PATH_MAX];
extern size_t g_ovnfs_root_len;
extern char g_ovnfs_sock[PATH_MAX];
extern char g_ovnfs_empty_dir[PATH_MAX];
extern char g_ovnfs_lib[PATH_MAX];
extern int g_ovnfs_sentinel_fd;
extern int g_ovnfs_debug;

/* Raw/real libc accessors: on Darwin calling libc directly bypasses __DATA,__interpose;
   on Linux RealLibc struct holds dlsym(RTLD_NEXT, ...) pointers. */
#if defined(__APPLE__)
#define OVNFS_REAL(fn) fn
#else
/* RealLibc struct defined in hook_interpose.c and extern-declared in hook_internal.h */
#define OVNFS_REAL(fn) g_ovnfs_real.fn
#endif

/* SHM session & transport (hook_shm.c) */
/* Attach the calling process lazily; returns -1 with errno on failure. */
int ovnfs_shm_ensure_attached(void);
/* Attach a new session and claim an inherited daemon reservation. */
int ovnfs_shm_attach_inherit(const uint8_t token[16]);
/* Drain pending writes and release the process session. */
void ovnfs_shm_detach_on_exit(void);
/* Freeze transport descriptor publication around fork; the child drops its copy. */
void ovnfs_shm_fork_prepare(void);
void ovnfs_shm_fork_parent(void);
void ovnfs_shm_reset_after_fork(void);
/* Reserve daemon descriptions for a future child and return a one-use token. */
int ovnfs_shm_ctrl_fork_retain(const uint64_t *ofd_ids, uint32_t count, uint8_t token_out[16]);
/* Release an unused fork or exec reservation. */
int ovnfs_shm_ctrl_exec_cancel(const uint8_t token[16]);
/* Obtain a close-on-exec backing descriptor and its mapping lease. */
int ovnfs_shm_ctrl_get_mmap_fd(uint64_t ofd_id, uint64_t node_id, uint32_t prot, uint32_t flags,
                               const char *rel_path, int *fd_out, uint64_t *mmap_id_out,
                               uint32_t *backing_flags_out, uint64_t *file_size_out);
/* Publish modifications in a leased mapping range. */
int ovnfs_shm_ctrl_mmap_sync(uint64_t mmap_id, uint64_t offset, uint64_t length);
/* Release the daemon reference for a mapping lease. */
int ovnfs_shm_ctrl_mmap_release(uint64_t mmap_id);
/* Resolve an export-relative executable to its host backing path. */
int ovnfs_shm_ctrl_materialize_exec(const char *rel_path, char real_out[PATH_MAX]);

/* Slab & SQE submission (hook_shm.c) */
/* Reserve one shared payload slot; optionally report the actual capacity. */
uint32_t ovnfs_slab_alloc(uint32_t min_size, uint32_t *actual_size_out); /* returns 0 on failure */
/* Acquires one transfer buffer, shortening the request to available capacity. */
uint32_t ovnfs_io_slab(uint32_t *length);
/* Return a slot to its original slab class; offset zero is harmless. */
void ovnfs_slab_free(uint32_t shm_off);
/* Translate a session-relative nonzero offset to its mapped address. */
void *ovnfs_slab_ptr(uint32_t shm_off);
/* Return the virtual filesystem device number for stat replies. */
uint32_t ovnfs_shm_mount_dev_id(void);
/* Submit one command and return its translated completion status. */
int ovnfs_shm_submit_sync(int qp_hint, OvnfsSqe *sqe, OvnfsCqe *cqe_out);
/* Publish a contiguous batch with one doorbell and collect completions in input order. */
int ovnfs_shm_submit_batch_sync(int qp_hint, OvnfsSqe *sqes, uint32_t count, OvnfsCqe *cqes_out);
/* Transfer slab ownership to the completion reaper upon successful submission. */
int ovnfs_shm_submit_async_write(struct OfdHandle *ofd, OvnfsSqe *sqe, uint32_t slab_off);
/* Wait for this description's writes without consuming its latched error. */
void ovnfs_shm_drain_ofd(struct OfdHandle *ofd);
/* Wait for outstanding writes across all process queues. */
void ovnfs_shm_drain_all(void);
/* Translate a canonical Linux protocol error into the local errno. */
int ovnfs_errno_from_wire(uint32_t wire_err);
/* Translate native open flags to the platform-independent command bits. */
uint32_t ovnfs_oflags_to_wire(int host_flags);
/* Convert wire attributes and nanosecond timestamps into a native stat record. */
void ovnfs_attr_to_stat(const OvnfsAttr *attr, struct stat *st);

/* Epoch-validated cache (hook_cache.c) */
/* Lazily map a private stat cache without using the heap allocator. */
void ovnfs_cache_init(void);
/* Discard inherited cache contents in a single-threaded fork child. */
void ovnfs_cache_reset(void);
/* Return one for a validated positive or negative entry, zero on a miss. */
int ovnfs_cache_lookup(const char *rel, size_t rel_len, bool nofollow, OvnfsAttr *attr_out,
                       int *err_out);
/* Record attributes with the daemon's pre-read epoch stamps. */
void ovnfs_cache_put_attr(const char *rel, size_t rel_len, bool nofollow, const OvnfsAttr *attr);
/* Record ENOENT with the pre-read parent and leaf epoch stamps. */
void ovnfs_cache_put_neg(const char *rel, size_t rel_len, uint32_t slot, uint32_t life,
                         uint64_t tree_epoch, uint64_t parent_bucket_epoch, uint64_t self_bucket_epoch,
                         uint64_t any_epoch);
/* Evict both follow policies for one canonical path. */
void ovnfs_cache_invalidate_local(const char *rel, size_t rel_len);

/* Path & virtual CWD (hook_path.c) */
/* Returns: 1 = virtual (rel populated, export-relative no leading '/'),
            0 = host (native populated), -1 = error (errno set). */
/* Resolve symlinks across both namespaces, leaving the final link intact if requested. */
int ovnfs_resolve_path(int dirfd, const char *path, bool follow_links, char rel[PATH_MAX],
                       char native[PATH_MAX]);
/* Classify an absolute or descriptor-relative path without inspecting symlinks. */
int ovnfs_classify_lexical(int dirfd, const char *path, char rel[PATH_MAX], char native[PATH_MAX]);
/* Check whether relative AT_FDCWD calls use the virtual working directory. */
bool ovnfs_cwd_is_virtual(void);
/* Copy a consistent absolute working directory into a PATH_MAX buffer. */
int ovnfs_cwd_get(char buf[PATH_MAX], bool *is_virt_out);
/* Move the native cwd to the empty directory and publish a virtual cwd. */
int ovnfs_cwd_set_virtual(const char *rel);
/* Clear the virtual cwd after the native cwd has been changed. */
void ovnfs_cwd_set_host(void);

/* Lock-free FD table (hook_fd.c) */
typedef struct DirListingEntry {
    OvnfsAttr attr;
    uint64_t cookie;
    uint8_t d_type;
    uint16_t name_len;
    char name[256];
} DirListingEntry;

typedef struct DirListing {
    DirListingEntry *entries;
    size_t count;
    size_t cap;
    size_t pos;
    uint64_t slot_any_epoch;
} DirListing;

typedef struct OfdHandle {
    _Atomic uint32_t refcnt;
    uint32_t kind; /* 1=REG, 2=DIR, 3=LNK */
    uint64_t ofd_id;
    uint64_t node_id;
    uint32_t checkout_slot;
    uint32_t route_life;
    uint64_t route_epoch;
    uint64_t route_tree;
    uint64_t route_bucket;
    OvnfsRouteFilter route_filter; /* Zero mask disables path-specific refinement. */
    uint32_t route_generation;
    bool route_immutable; /* Exact OPEN granted direct reads from its pinned frozen inode. */
    uint64_t route_seq; /* Set by OPEN, cleared on miss under io_lock. */
    _Atomic uint32_t open_flags;
    _Atomic int64_t offset;
    _Atomic uint8_t offset_shared;
    _Atomic uint32_t inflight_writes;
    _Atomic int32_t deferred_err;
    pthread_mutex_t io_lock;
    void *ra_state;      /* opaque ReadaheadState* owned by hook_io.c */
    DirListing *listing; /* owned by hook_dir.c */
    uint16_t path_len;
    char path[];
} OfdHandle;

/* Initialize descriptor-table lock stripes before enabling interposition. */
void ovnfs_fd_init(void);
/* Rebuild child-local references and synchronization from surviving slots. */
void ovnfs_fd_reinit_locks_after_fork(void);
/* Reserve a kernel fd number for a virtual file, preserving close-on-exec. */
int ovnfs_fd_alloc_sentinel(int cloexec);
/* Create a process-local description with one owned reference. */
OfdHandle *ovnfs_ofd_new(uint64_t ofd_id, uint64_t node_id, uint32_t kind, uint32_t slot,
                         uint32_t open_flags, const char *rel);
/* Acquire one description reference, or return NULL for a native descriptor. */
OfdHandle *ovnfs_fd_acquire(int fd);
/* Release one reference and close the daemon description on final release. */
void ovnfs_ofd_release(OfdHandle *ofd);
/* Install an additional reference at a previously reserved kernel fd. */
int ovnfs_fd_install(int fd, OfdHandle *ofd, uint32_t fd_flags);
/* Unpublish a virtual fd and release its table reference. */
void ovnfs_fd_remove(int fd);
/* Share the source description after successful native descriptor duplication. */
int ovnfs_fd_dup_slot(int src_fd, int dst_fd, uint32_t dst_fd_flags);
/* Read per-descriptor flags independently of shared OFD status flags. */
uint32_t ovnfs_fd_get_flags(int fd);
/* Mirror FD_CLOEXEC after updating the native sentinel descriptor. */
void ovnfs_fd_set_flags(int fd, uint32_t fd_flags);
/* Allocate serialized descriptors and a unique OFD list; caller frees both. */
int ovnfs_fd_snapshot_surviving(bool skip_cloexec, char **env_val_out, uint64_t **ofd_ids_out,
                                uint32_t *count_out);
/* Publish private offsets before sharing OFDs with another process. */
void ovnfs_fd_mark_all_shared(void);
/* Drain all pending virtual file writes before a process-wide barrier. */
void ovnfs_fd_drain_all_ofds(void);
/* Release a complete bulk directory snapshot. */
void ovnfs_dir_listing_free(DirListing *l);

/* Core I/O & metadata implementations (hook_io.c, hook_meta.c) */
int ovnfs_impl_openat(int dirfd, const char *path, int flags, mode_t mode);
int ovnfs_impl_close(int fd);
ssize_t ovnfs_impl_read(int fd, void *buf, size_t count);
ssize_t ovnfs_impl_pread(int fd, void *buf, size_t count, off_t offset);
ssize_t ovnfs_impl_readv(int fd, const struct iovec *iov, int iovcnt);
ssize_t ovnfs_impl_preadv(int fd, const struct iovec *iov, int iovcnt, off_t offset);
ssize_t ovnfs_impl_write(int fd, const void *buf, size_t count);
ssize_t ovnfs_impl_pwrite(int fd, const void *buf, size_t count, off_t offset);
ssize_t ovnfs_impl_writev(int fd, const struct iovec *iov, int iovcnt);
ssize_t ovnfs_impl_pwritev(int fd, const struct iovec *iov, int iovcnt, off_t offset);
off_t ovnfs_impl_lseek(int fd, off_t offset, int whence);
int ovnfs_impl_ftruncate(int fd, off_t length);
int ovnfs_impl_truncate(const char *path, off_t length);
int ovnfs_impl_fsync(int fd, int full);
int ovnfs_impl_fcntl(int fd, int cmd, intptr_t arg, bool has_arg);
int ovnfs_impl_flock(int fd, int op);
int ovnfs_impl_ioctl(int fd, unsigned long req, void *argp);
int ovnfs_impl_fstat(int fd, struct stat *st);
int ovnfs_impl_fstatat(int dirfd, const char *path, struct stat *st, int flags);
int ovnfs_impl_stat_attr(int dirfd, const char *path, bool follow, OvnfsAttr *attr_out);
int ovnfs_impl_fstat_attr(int fd, OvnfsAttr *attr_out);
int ovnfs_impl_faccessat(int dirfd, const char *path, int amode, int flags);
int ovnfs_impl_fchmodat(int dirfd, const char *path, mode_t mode, int flags);
int ovnfs_impl_fchmod(int fd, mode_t mode);
int ovnfs_impl_fchownat(int dirfd, const char *path, uid_t uid, gid_t gid, int flags);
int ovnfs_impl_fchown(int fd, uid_t uid, gid_t gid);
int ovnfs_impl_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags);
int ovnfs_impl_futimens(int fd, const struct timespec times[2]);
int ovnfs_impl_mkdirat(int dirfd, const char *path, mode_t mode);
int ovnfs_impl_unlinkat(int dirfd, const char *path, int flags);
int ovnfs_impl_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath,
                        unsigned int flags);
int ovnfs_impl_linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags);
int ovnfs_impl_symlinkat(const char *target, int newdirfd, const char *linkpath);
ssize_t ovnfs_impl_readlinkat(int dirfd, const char *path, char *buf, size_t bufsiz);
char *ovnfs_impl_realpath(const char *path, char *resolved);
int ovnfs_impl_chdir(const char *path);
int ovnfs_impl_fchdir(int fd);
char *ovnfs_impl_getcwd(char *buf, size_t size);
int ovnfs_impl_statfs(const char *path, struct statfs *buf);
int ovnfs_impl_fstatfs(int fd, struct statfs *buf);
int ovnfs_impl_statvfs(const char *path, struct statvfs *buf);
int ovnfs_impl_fstatvfs(int fd, struct statvfs *buf);
ssize_t ovnfs_impl_getxattr(const char *path, int fd, const char *name, void *value, size_t size,
                            uint32_t position, int options);
int ovnfs_impl_setxattr(const char *path, int fd, const char *name, const void *value, size_t size,
                        uint32_t position, int options);
ssize_t ovnfs_impl_listxattr(const char *path, int fd, char *namebuf, size_t size, int options);
int ovnfs_impl_removexattr(const char *path, int fd, const char *name, int options);
int ovnfs_impl_clonefileat(int src_dirfd, const char *src, int dst_dirfd, const char *dst,
                           uint32_t flags);
ssize_t ovnfs_impl_copy_file_range(int fd_in, off_t *off_in, int fd_out, off_t *off_out, size_t len,
                                   unsigned int flags);
int ovnfs_impl_readdir_bulk(OfdHandle *ofd, DirListing **listing_out);
int ovnfs_impl_mkostemps(char *tmpl, int suffixlen, int oflags);
char *ovnfs_impl_mkdtemp(char *tmpl);

/* Compat hooks called by hook_init.c / hook_interpose.c (implemented by ImplHookCompat) */
void ovnfs_stdio_rebind_std_streams(void);
void ovnfs_stdio_reinit_after_fork(void);
void ovnfs_mmap_reinit_after_fork(void);
void ovnfs_exec_reinit_after_fork(void);
int ovnfs_sip_make_injectable(const char *program, char out_path[PATH_MAX]);
/* Core-private helpers shared by the path, transport, metadata and I/O units. */
const OvnfsEpochPage *ovnfs_epochs(void);
/* Check transport liveness immediately, not at the stat-cache polling interval. */
const OvnfsEpochPage *ovnfs_route_epochs(bool check_peer);
/* These fds never back a published application descriptor. Freeze evicts all
 * donors before fork, exec or numbered descriptor replacement. */
int ovnfs_donor_open(const char *path);
void ovnfs_donor_close(int fd);
bool ovnfs_donor_private(int fd);
void ovnfs_routes_init(void);
void ovnfs_routes_flush(void);
void ovnfs_routes_child(void);
void ovnfs_route_release(const OfdHandle *o);
typedef struct {
    const struct iovec *v;
    size_t off;
} OvnfsVec;
static inline void ovnfs_vec_transfer(OvnfsVec *c, void *buf, size_t n, bool gather) {
    char *p = buf;
    while (n) {
        size_t avail = c->v->iov_len - c->off, part = n < avail ? n : avail;
        if (part) {
            char *u = (char *)c->v->iov_base + c->off;
            if (gather)
                memcpy(p, u, part);
            else
                memcpy(u, p, part);
            p += part;
            n -= part;
            c->off += part;
        }
        if (c->off == c->v->iov_len) {
            c->v++;
            c->off = 0;
        }
    }
}
/* A miss permits a daemon read; a native -1 (e.g. EFAULT) does not. */
#define OVNFS_ROUTE_MISS ((ssize_t)-2)
ssize_t ovnfs_route_read(OfdHandle *o, const struct iovec *v, int cnt, size_t len, off_t off);
void ovnfs_cwd_after_fork(void);
/* Hold the native and virtual current directories stable across child creation. */
void ovnfs_cwd_freeze(void);
/* Resume parent-side working-directory transitions after child creation. */
void ovnfs_cwd_thaw(void);
void ovnfs_ra_discard(OfdHandle *ofd);
int ovnfs_raw_stat(const char *rel, OvnfsAttr *out);
ssize_t ovnfs_raw_readlink(const char *rel, char *out, size_t cap);
int ovnfs_absolute(const char *rel, char out[PATH_MAX]);
int ovnfs_ofd_barrier(OfdHandle *ofd);
int ovnfs_host_chdir(const char *path, int fd);
uint32_t ovnfs_sgl_alloc(void);
bool ovnfs_shm_private_fd(int fd);
/* Move a hidden client fd away from an explicit dup2/dup3 destination. */
int ovnfs_shm_relocate_private_fd(int fd);
int ovnfs_fd_relocate_sentinel(int fd);
/* Freeze descriptor publication while capturing the fork snapshot. */
void ovnfs_fd_freeze_table(void);
/* Resume parent-side descriptor publication after fork. */
void ovnfs_fd_thaw_table(void);
/* Report a shared-offset preparation error, or whether the frozen table is nonempty. */
int ovnfs_fd_shared_state(void);
/* Replace a numbered native or hooked descriptor and publish it atomically to fork. */
int ovnfs_impl_dup_to(int src, int dst, int flags, bool three);
/* Duplicate with a minimum fd, preserving both the virtual description and FD_CLOEXEC. */
int ovnfs_impl_dup_min(int src, int minfd, bool cloexec);
/* Reserve a kernel sentinel and publish the new virtual slot as one transaction. */
int ovnfs_fd_publish_new(OfdHandle *o, bool cloexec);
/* Set kernel and mirrored per-descriptor flags as one transaction. */
int ovnfs_fd_set_native_flags(int fd, int flags);
/* Close a kernel descriptor and transfer ownership of its old slot reference. */
int ovnfs_fd_close_native(int fd, OfdHandle **old);
/* Resolve a descriptor's current export-relative name, including renames. */
int ovnfs_ofd_path(OfdHandle *o, char out[PATH_MAX]);
/* Translate a native error to the portable Linux errno vocabulary. */
uint32_t ovnfs_errno_to_wire(int host_errno);
int ovnfs_shm_ctrl_materialize_ofd(const OfdHandle *o, char out[PATH_MAX]);
#if defined(__linux__)
#define OVNFS_XATTR_NOFOLLOW 0x10000
#endif
/* Apply wire attributes to a hooked fd or an already resolved virtual path. */
int ovnfs_set_attrs(int fd, const char *resolved_rel, bool nofollow, const OvnfsSetattrReq *req);
/* Optional speculative read: caller owns storage until wait returns. */
typedef struct OvnfsPrefetch {
    char *bytes;
    uint32_t cap, len;
    int queue, error;
    _Atomic bool busy;
} OvnfsPrefetch;
int ovnfs_prefetch_start(OvnfsPrefetch *p, uint64_t ofd_id, uint64_t offset);
void ovnfs_prefetch_wait(OvnfsPrefetch *p);
void ovnfs_ra_child(OfdHandle *ofd);
static inline int ovnfs_fail(int err) {
    errno = err;
    return -1;
}
#endif
