#include "hook_internal.h"
#include <stdarg.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#ifdef __APPLE__
#include <copyfile.h>
#include <sys/acl.h>
#include <sys/attr.h>
#include <fts.h>
#include <sys/filio.h>
/* libSystem exports this POSIX interface even when the SDK hides its declaration. */
extern int fdatasync(int);
#else
#include <sys/sendfile.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#endif

/* Use libc's declarations to check the replacement ABI even though neither
 * Mach-O interpose tuples nor ELF aliases carry C type information. */
#define H(name) ovnfs_hook_##name
#define DECL(name) extern __typeof__(name) H(name)
#define ACTIVE() (__builtin_expect(g_ovnfs_active && !g_ovnfs_in_hook, 1))
#define GUARDED(expr)                                                                                   \
    do {                                                                                                \
        ++g_ovnfs_in_hook;                                                                              \
        __typeof__(expr) result = (expr);                                                               \
        --g_ovnfs_in_hook;                                                                              \
        return result;                                                                                  \
    } while (0)
#define ENTRY(type, name, params, args, expr)                                                           \
    DECL(name);                                                                                         \
    type H(name) params {                                                                               \
        if (!ACTIVE()) {                                                                                \
            return OVNFS_NEXT(name) args;                                                               \
        }                                                                                               \
        GUARDED(expr);                                                                                  \
    }
#define IO(type, name, params, args) ENTRY(type, name, params, args, ovnfs_impl_##name args)
#define FD_IO(type, name, params, args)                                                                 \
    ENTRY(type, name, params, args, ovnfs_donor_private(fd) ? ovnfs_fail(EBADF) : ovnfs_impl_##name args)

#ifdef __APPLE__
/* dyld never replaces references made from the interposing image itself. */
void hook_init_real_libc(void) {}
#else
RealLibc g_ovnfs_real;
static pthread_once_t real_once = PTHREAD_ONCE_INIT;
static _Thread_local bool resolving;
static _Atomic bool libc_ready;
static void resolve_libc(void) {
    resolving = true;
    ++g_ovnfs_in_hook;
#define LOAD(name) g_ovnfs_real.name = (__typeof__(&name))dlsym(RTLD_NEXT, #name);
    OVNFS_REAL_MEMBERS(LOAD)
#undef LOAD
    --g_ovnfs_in_hook;
    resolving = false;
    atomic_store_explicit(&libc_ready, true, memory_order_release);
}
void hook_init_real_libc(void) {
    pthread_once(&real_once, resolve_libc);
}
#endif

static bool needs_mode(int f) {
#ifdef O_TMPFILE
    if ((f & O_TMPFILE) == O_TMPFILE)
        return true;
#endif
    return (f & O_CREAT) != 0;
}
static int open_at(int dirfd, const char *path, int flags, mode_t mode) {
    if (!ACTIVE()) {
#ifdef __linux__
        /* dlsym itself can open a file before publishing the dispatch table. */
        if (resolving)
            return (int)syscall(SYS_openat, dirfd, path, flags, mode);
        hook_init_real_libc();
#endif
        return OVNFS_REAL(openat)(dirfd, path, flags, mode);
    }
    GUARDED(ovnfs_impl_openat(dirfd, path, flags, mode));
}
#define OPEN_MODE(f)                                                                                    \
    mode_t mode = 0;                                                                                    \
    if (needs_mode(f)) {                                                                                \
        va_list ap;                                                                                     \
        va_start(ap, f);                                                                                \
        mode = (mode_t)va_arg(ap, int);                                                                 \
        va_end(ap);                                                                                     \
    }
DECL(open);
int H(open)(const char *p, int f, ...) {
    OPEN_MODE(f);
    return open_at(AT_FDCWD, p, f, mode);
}
DECL(openat);
int H(openat)(int d, const char *p, int f, ...) {
    OPEN_MODE(f);
    return open_at(d, p, f, mode);
}
DECL(creat);
int H(creat)(const char *p, mode_t m) {
    return open_at(AT_FDCWD, p, O_CREAT | O_TRUNC | O_WRONLY, m);
}

static bool hooked_fd(int fd) {
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return false;
    ovnfs_ofd_release(o);
    return true;
}
static bool private_fd(int fd) {
    return fd >= 0 && (fd == g_ovnfs_sentinel_fd || ovnfs_shm_private_fd(fd) || ovnfs_donor_private(fd));
}
ENTRY(int, close, (int fd), (fd), private_fd(fd) ? ovnfs_fail(EBADF) : ovnfs_impl_close(fd))
extern void ovnfs_stdio_fd_duplicated(int dst);
static int duplicated(int src, int fd) {
    if (fd != src && fd >= 0 && fd <= STDERR_FILENO)
        ovnfs_stdio_fd_duplicated(fd);
    return fd;
}
ENTRY(int, dup, (int fd), (fd), duplicated(fd, ovnfs_impl_dup_min(fd, 0, false)))
ENTRY(int, dup2, (int src, int dst), (src, dst), duplicated(src, ovnfs_impl_dup_to(src, dst, 0, false)))
#ifdef __linux__
ENTRY(int, dup3, (int src, int dst, int flags), (src, dst, flags),
      duplicated(src, ovnfs_impl_dup_to(src, dst, flags, true)))
#endif
FD_IO(ssize_t, read, (int fd, void *b, size_t n), (fd, b, n))
FD_IO(ssize_t, write, (int fd, const void *b, size_t n), (fd, b, n))
FD_IO(ssize_t, pread, (int fd, void *b, size_t n, off_t off), (fd, b, n, off))
FD_IO(ssize_t, pwrite, (int fd, const void *b, size_t n, off_t off), (fd, b, n, off))
FD_IO(ssize_t, readv, (int fd, const struct iovec *v, int n), (fd, v, n))
FD_IO(ssize_t, writev, (int fd, const struct iovec *v, int n), (fd, v, n))
FD_IO(ssize_t, preadv, (int fd, const struct iovec *v, int n, off_t off), (fd, v, n, off))
FD_IO(ssize_t, pwritev, (int fd, const struct iovec *v, int n, off_t off), (fd, v, n, off))
FD_IO(off_t, lseek, (int fd, off_t off, int whence), (fd, off, whence))
FD_IO(int, ftruncate, (int fd, off_t n), (fd, n))
IO(int, truncate, (const char *p, off_t n), (p, n))
ENTRY(int, fsync, (int fd), (fd), ovnfs_impl_fsync(fd, 0))
ENTRY(int, fdatasync, (int fd), (fd), ovnfs_impl_fsync(fd, 1))
FD_IO(int, flock, (int fd, int op), (fd, op))

/* Distinguish no argument from an integer or pointer argument. In particular
 * arm64 Darwin passes variadic arguments on the stack, not in x2/x3. */
enum arg_kind { NO_ARG, INT_ARG, PTR_ARG };
static enum arg_kind fcntl_arg(int cmd) {
    switch (cmd) {
    case F_GETFD:
    case F_GETFL:
    case F_GETOWN:
#ifdef __APPLE__
    case F_FULLFSYNC:
    case F_BARRIERFSYNC:
    case F_GETNOSIGPIPE:
    case F_FLUSH_DATA:
    case F_CHKCLEAN:
    case F_FREEZE_FS:
    case F_THAW_FS:
    case F_GETPROTECTIONCLASS:
    case F_GETPROTECTIONLEVEL:
    case F_GETLEASE:
#else
    case F_GETSIG:
    case F_GETLEASE:
    case F_GETPIPE_SZ:
    case F_GET_SEALS:
#endif
        return NO_ARG;
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
    case F_SETFL:
    case F_SETFD:
    case F_SETOWN:
#ifdef __APPLE__
    case F_RDAHEAD:
    case F_NOCACHE:
    case F_GLOBAL_NOCACHE:
    case F_NODIRECT:
    case F_SETPROTECTIONCLASS:
    case F_SETNOSIGPIPE:
    case F_SETLEASE:
    case F_TRANSFEREXTENTS:
    case F_SETBACKINGSTORE:
    case F_SINGLE_WRITER:
    case F_NOCACHE_EXT:
#ifdef F_DUPFD_CLOFORK
    case F_DUPFD_CLOFORK:
#endif
#else
    case F_SETSIG:
    case F_SETLEASE:
    case F_SETPIPE_SZ:
    case F_ADD_SEALS:
    case F_NOTIFY:
#endif
        return INT_ARG;
    default:
        return PTR_ARG;
    }
}
static intptr_t fcntl_value(enum arg_kind k, va_list ap) {
    if (k == NO_ARG)
        return 0;
    return k == INT_ARG ? (intptr_t)va_arg(ap, int) : (intptr_t)va_arg(ap, void *);
}
static int fcntl_cmd(int fd, int cmd, intptr_t arg, bool has) {
    if (!ACTIVE())
        return has ? OVNFS_NEXT(fcntl)(fd, cmd, arg) : OVNFS_NEXT(fcntl)(fd, cmd);
    if (ovnfs_donor_private(fd))
        return ovnfs_fail(EBADF);
    if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC)
        GUARDED(duplicated(fd, ovnfs_impl_dup_min(fd, (int)arg, cmd == F_DUPFD_CLOEXEC)));
    GUARDED(ovnfs_impl_fcntl(fd, cmd, arg, has));
}
DECL(fcntl);
int H(fcntl)(int fd, int cmd, ...) {
    enum arg_kind k = fcntl_arg(cmd);
    va_list ap;
    va_start(ap, cmd);
    intptr_t arg = fcntl_value(k, ap);
    va_end(ap);
    return fcntl_cmd(fd, cmd, arg, k != NO_ARG);
}
DECL(ioctl);
int H(ioctl)(int fd, unsigned long req, ...) {
    void *p = NULL;
    if (req != FIOCLEX && req != FIONCLEX
#ifdef TIOCNOTTY
        && req != TIOCNOTTY
#endif
    ) {
        va_list ap;
        va_start(ap, req);
        p = va_arg(ap, void *);
        va_end(ap);
    }
    if (!ACTIVE())
        return OVNFS_NEXT(ioctl)(fd, req, p);
    if (ovnfs_donor_private(fd))
        return ovnfs_fail(EBADF);
    GUARDED(ovnfs_impl_ioctl(fd, req, p));
}

FD_IO(int, fstat, (int fd, struct stat *st), (fd, st))
IO(int, fstatat, (int d, const char *p, struct stat *st, int f), (d, p, st, f))
ENTRY(int, stat, (const char *p, struct stat *st), (p, st), ovnfs_impl_fstatat(AT_FDCWD, p, st, 0))
ENTRY(int, lstat, (const char *p, struct stat *st), (p, st),
      ovnfs_impl_fstatat(AT_FDCWD, p, st, AT_SYMLINK_NOFOLLOW))
IO(int, faccessat, (int d, const char *p, int m, int f), (d, p, m, f))
ENTRY(int, access, (const char *p, int m), (p, m), ovnfs_impl_faccessat(AT_FDCWD, p, m, 0))
IO(int, fchmod, (int fd, mode_t m), (fd, m))
IO(int, fchmodat, (int d, const char *p, mode_t m, int f), (d, p, m, f))
ENTRY(int, chmod, (const char *p, mode_t m), (p, m), ovnfs_impl_fchmodat(AT_FDCWD, p, m, 0))
IO(int, fchown, (int fd, uid_t u, gid_t g), (fd, u, g))
IO(int, fchownat, (int d, const char *p, uid_t u, gid_t g, int f), (d, p, u, g, f))
ENTRY(int, chown, (const char *p, uid_t u, gid_t g), (p, u, g),
      ovnfs_impl_fchownat(AT_FDCWD, p, u, g, 0))
ENTRY(int, lchown, (const char *p, uid_t u, gid_t g), (p, u, g),
      ovnfs_impl_fchownat(AT_FDCWD, p, u, g, AT_SYMLINK_NOFOLLOW))
IO(int, utimensat, (int d, const char *p, const struct timespec t[2], int f), (d, p, t, f))
IO(int, futimens, (int fd, const struct timespec t[2]), (fd, t))
static int set_times(int fd, const char *p, int f, const struct timeval tv[2]) {
    struct timespec t[2];
    if (tv)
        for (int i = 0; i < 2; ++i) {
            if ((unsigned long)tv[i].tv_usec >= 1000000)
                return ovnfs_fail(EINVAL);
            t[i] = (struct timespec){tv[i].tv_sec, tv[i].tv_usec * 1000L};
        }
    return p ? ovnfs_impl_utimensat(AT_FDCWD, p, tv ? t : NULL, f)
             : ovnfs_impl_futimens(fd, tv ? t : NULL);
}
ENTRY(int, utimes, (const char *p, const struct timeval t[2]), (p, t), set_times(-1, p, 0, t))
ENTRY(int, lutimes, (const char *p, const struct timeval t[2]), (p, t),
      set_times(-1, p, AT_SYMLINK_NOFOLLOW, t))
ENTRY(int, futimes, (int fd, const struct timeval t[2]), (fd, t), set_times(fd, NULL, 0, t))
IO(int, mkdirat, (int d, const char *p, mode_t m), (d, p, m))
ENTRY(int, mkdir, (const char *p, mode_t m), (p, m), ovnfs_impl_mkdirat(AT_FDCWD, p, m))
IO(int, unlinkat, (int d, const char *p, int f), (d, p, f))
ENTRY(int, unlink, (const char *p), (p), ovnfs_impl_unlinkat(AT_FDCWD, p, 0))
ENTRY(int, rmdir, (const char *p), (p), ovnfs_impl_unlinkat(AT_FDCWD, p, AT_REMOVEDIR))
static int remove_file(const char *p) {
    int r = ovnfs_impl_unlinkat(AT_FDCWD, p, 0);
    if (r < 0 && (errno == EISDIR || errno == EPERM)) {
        int e = errno;
        r = ovnfs_impl_unlinkat(AT_FDCWD, p, AT_REMOVEDIR);
        if (r < 0 && errno == ENOTDIR)
            errno = e;
    }
    return r;
}
ENTRY(int, remove, (const char *p), (p), remove_file(p))
ENTRY(int, rename, (const char *a, const char *b), (a, b),
      ovnfs_impl_renameat(AT_FDCWD, a, AT_FDCWD, b, 0))
ENTRY(int, renameat, (int d, const char *a, int e, const char *b), (d, a, e, b),
      ovnfs_impl_renameat(d, a, e, b, 0))
IO(int, linkat, (int d, const char *a, int e, const char *b, int f), (d, a, e, b, f))
ENTRY(int, link, (const char *a, const char *b), (a, b), ovnfs_impl_linkat(AT_FDCWD, a, AT_FDCWD, b, 0))
IO(int, symlinkat, (const char *a, int d, const char *b), (a, d, b))
ENTRY(int, symlink, (const char *a, const char *b), (a, b), ovnfs_impl_symlinkat(a, AT_FDCWD, b))
IO(ssize_t, readlinkat, (int d, const char *p, char *b, size_t n), (d, p, b, n))
ENTRY(ssize_t, readlink, (const char *p, char *b, size_t n), (p, b, n),
      ovnfs_impl_readlinkat(AT_FDCWD, p, b, n))
IO(char *, realpath, (const char *p, char *b), (p, b))
IO(int, chdir, (const char *p), (p))
IO(int, fchdir, (int fd), (fd))
IO(char *, getcwd, (char *b, size_t n), (b, n))
char *H(getwd)(char *b) {
    if (!b) {
        errno = EINVAL;
        return NULL;
    }
    return H(getcwd)(b, PATH_MAX);
}
IO(int, mkostemps, (char *p, int n, int f), (p, n, f))
ENTRY(int, mkstemp, (char *p), (p), ovnfs_impl_mkostemps(p, 0, 0))
ENTRY(int, mkostemp, (char *p, int f), (p, f), ovnfs_impl_mkostemps(p, 0, f))
ENTRY(int, mkstemps, (char *p, int n), (p, n), ovnfs_impl_mkostemps(p, n, 0))
IO(char *, mkdtemp, (char *p), (p))
IO(int, statfs, (const char *p, struct statfs *b), (p, b))
IO(int, fstatfs, (int fd, struct statfs *b), (fd, b))
IO(int, statvfs, (const char *p, struct statvfs *b), (p, b))
IO(int, fstatvfs, (int fd, struct statvfs *b), (fd, b))

/* Path limits describe the mounted service, not its /dev/null placeholders.
 * For host-dependent limits the empty directory is on a native filesystem. */
static long path_limit(int fd, const char *path, int key) {
    char rel[PATH_MAX], native[PATH_MAX];
    if (path) {
        int v = ovnfs_resolve_path(AT_FDCWD, path, true, rel, native);
        if (v < 0)
            return -1;
        if (!v)
            return OVNFS_NEXT(pathconf)(native, key);
        struct stat st;
        if (ovnfs_impl_fstatat(AT_FDCWD, path, &st, 0) < 0)
            return -1;
    } else if (!hooked_fd(fd))
        return OVNFS_NEXT(fpathconf)(fd, key);
    if (key == _PC_NAME_MAX)
        return sizeof(((DirListingEntry *)0)->name) - 1;
    if (key == _PC_PATH_MAX)
        return PATH_MAX;
    return OVNFS_NEXT(pathconf)(g_ovnfs_empty_dir, key);
}
ENTRY(long, pathconf, (const char *p, int k), (p, k), path_limit(-1, p, k))
ENTRY(long, fpathconf, (int fd, int k), (fd, k), path_limit(fd, NULL, k))

#ifdef __APPLE__
#define XPARAM , uint32_t pos, int opts
#define XARGS , pos, opts
#define OPARAM , int opts
#define OARGS , opts
#else
#define XPARAM
#define XARGS
#define OPARAM
#define OARGS
#endif
#ifdef __APPLE__
#define SETPARAM XPARAM
#define SETARGS XARGS
#define SETPOS pos
#define GETPOS pos
#define GETOPTS opts
#else
#define SETPARAM , int opts
#define SETARGS , opts
#define SETPOS 0
#define GETPOS 0
#define GETOPTS 0
#endif
#define XATTR_SET(prefix, object, path, fd, no_follow)                                                  \
    ENTRY(ssize_t, prefix##getxattr, (object, const char *k, void *b, size_t n XPARAM),                 \
          (arg, k, b, n XARGS),                                                                         \
          ovnfs_impl_getxattr(path, fd, k, b, n, GETPOS, (GETOPTS) | (no_follow)))                      \
    ENTRY(int, prefix##setxattr, (object, const char *k, const void *b, size_t n SETPARAM),             \
          (arg, k, b, n SETARGS), ovnfs_impl_setxattr(path, fd, k, b, n, SETPOS, opts | (no_follow)))   \
    ENTRY(ssize_t, prefix##listxattr, (object, char *b, size_t n OPARAM), (arg, b, n OARGS),            \
          ovnfs_impl_listxattr(path, fd, b, n, (GETOPTS) | (no_follow)))                                \
    ENTRY(int, prefix##removexattr, (object, const char *k OPARAM), (arg, k OARGS),                     \
          ovnfs_impl_removexattr(path, fd, k, (GETOPTS) | (no_follow)))
XATTR_SET(, const char *arg, arg, -1, 0)
XATTR_SET(f, int arg, NULL, arg, 0)
#ifdef __linux__
XATTR_SET(l, const char *arg, arg, -1, OVNFS_XATTR_NOFOLLOW)
#endif

#ifdef __APPLE__
static int change_flags(int fd, const char *p, uint32_t flags, bool nofollow) {
    char rel[PATH_MAX], native[PATH_MAX];
    if (p) {
        int v = ovnfs_resolve_path(AT_FDCWD, p, !nofollow, rel, native);
        if (v <= 0)
            return v < 0 ? -1 : nofollow ? lchflags(native, flags) : chflags(native, flags);
    } else if (!hooked_fd(fd))
        return ovnfs_donor_private(fd) ? ovnfs_fail(EBADF) : fchflags(fd, flags);
    OvnfsSetattrReq req = {.valid = OVNFS_SET_BSD_FLAGS, .bsd_flags = flags};
    return ovnfs_set_attrs(fd, p ? rel : NULL, nofollow, &req);
}
ENTRY(int, chflags, (const char *p, uint32_t f), (p, f), change_flags(-1, p, f, false))
ENTRY(int, lchflags, (const char *p, uint32_t f), (p, f), change_flags(-1, p, f, true))
ENTRY(int, fchflags, (int fd, uint32_t f), (fd, f), change_flags(fd, NULL, f, false))
ENTRY(int, renamex_np, (const char *a, const char *b, unsigned f), (a, b, f),
      ovnfs_impl_renameat(AT_FDCWD, a, AT_FDCWD, b, f))
ENTRY(int, renameatx_np, (int d, const char *a, int e, const char *b, unsigned f), (d, a, e, b, f),
      ovnfs_impl_renameat(d, a, e, b, f))
IO(int, clonefileat, (int d, const char *a, int e, const char *b, uint32_t f), (d, a, e, b, f))
ENTRY(int, clonefile, (const char *a, const char *b, uint32_t f), (a, b, f),
      ovnfs_impl_clonefileat(AT_FDCWD, a, AT_FDCWD, b, f))
#endif

/* Native APIs such as sendfile require a genuine vnode. Borrow the daemon's
 * backing descriptor, never the application's sentinel, and release the lease
 * even if libSystem fails. No path is reopened across a rename. */
typedef struct {
    int fd;
    bool owned;
    uint64_t lease;
} Backing;
static int backing_open(int fd, bool write, Backing *b) {
    *b = (Backing){.fd = fd};
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return 0;
    int want = o->open_flags & O_ACCMODE;
    int r = (write && want == O_RDONLY) || (!write && want == O_WRONLY) ? ovnfs_fail(EBADF)
                                                                        : ovnfs_ofd_barrier(o);
    if (!r) {
        uint32_t bf;
        uint64_t size;
        r = ovnfs_shm_ctrl_get_mmap_fd(o->ofd_id, o->node_id, write ? PROT_WRITE : PROT_READ,
                                       write ? MAP_SHARED : MAP_PRIVATE, o->path, &b->fd, &b->lease, &bf,
                                       &size);
        b->owned = r == 0;
    }
    int e = errno;
    ovnfs_ofd_release(o);
    errno = e;
    return r;
}
static int backing_close(Backing *b, int status) {
    if (!b->owned)
        return status;
    int e = errno, r = OVNFS_REAL(close)(b->fd);
    if (r < 0 && status >= 0) {
        status = -1;
        e = errno;
    }
    if (b->lease && ovnfs_shm_ctrl_mmap_release(b->lease) < 0 && status >= 0)
        return -1;
    errno = e;
    return status;
}
#ifdef __APPLE__
static int send_file(int src, int socketfd, off_t off, off_t *len, struct sf_hdtr *hd, int f) {
    Backing b;
    if (backing_open(src, false, &b) < 0)
        return -1;
    return backing_close(&b, sendfile(b.fd, socketfd, off, len, hd, f));
}
ENTRY(int, sendfile, (int src, int dst, off_t off, off_t *n, struct sf_hdtr *hd, int f),
      (src, dst, off, n, hd, f), send_file(src, dst, off, n, hd, f))

static int clone_view_fd(int src, int dir, const char *path, uint32_t flags);
static int fclone_at(int src, int dst, const char *p, uint32_t f) {
    char rel[PATH_MAX], native[PATH_MAX];
    int v = ovnfs_resolve_path(dst, p, false, rel, native);
    if (v < 0)
        return -1;
    if (!v && !hooked_fd(src))
        return fclonefileat(src, dst, native, f);
    return clone_view_fd(src, dst, p, f);
}
ENTRY(int, fclonefileat, (int src, int dst, const char *p, uint32_t f), (src, dst, p, f),
      fclone_at(src, dst, p, f))

/* Copy only the checkout-visible view. In particular a backing fd carries
 * private inode bookkeeping, and is never a source or destination for metadata. */
typedef struct {
    const char *path;
    int fd, xopts;
} CopyEnd;
typedef struct CopyProgress {
    struct CopyProgress *next;
    copyfile_state_t state;
    _Atomic off_t copied;
    _Atomic(const char *) xattr;
    _Atomic bool cloned, logical;
    _Atomic(FTSENT *) entry;
    _Atomic int src_fd, dst_fd; /* path copy owns these until state reuse/free */
} CopyProgress;
static CopyProgress *copy_states;
static pthread_mutex_t copy_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t copy_once = PTHREAD_ONCE_INIT;
static int copy_fork_error;
static void copy_lock(void) {
    pthread_mutex_lock(&copy_mu);
}
static void copy_unlock(void) {
    pthread_mutex_unlock(&copy_mu);
}
static void register_copy_lock(void) {
    copy_fork_error = pthread_atfork(copy_lock, copy_unlock, copy_unlock);
}
/* libcopyfile's progress fields are public read-only properties. Keep only the
 * fields for work we performed, until host reuse or copyfile_state_free(). */
static CopyProgress *copy_progress(copyfile_state_t state, bool create) {
    if (!state)
        return NULL;
    pthread_once(&copy_once, register_copy_lock);
    if (copy_fork_error) {
        errno = copy_fork_error;
        return NULL;
    }
    copy_lock();
    CopyProgress *p = copy_states;
    while (p && p->state != state)
        p = p->next;
    if (!p && create) {
        p = calloc(1, sizeof(*p));
        if (p) {
            p->state = state;
            p->src_fd = -1;
            p->dst_fd = -1;
            p->next = copy_states;
            copy_states = p;
        }
    }
    copy_unlock();
    return p;
}
static void replace_copy_fds(CopyProgress *p, int a, int b) {
    int olda = atomic_exchange(&p->src_fd, a), oldb = atomic_exchange(&p->dst_fd, b);
    int err = errno;
    if (olda >= 0 && olda != a && olda != b)
        (void)ovnfs_impl_close(olda);
    if (oldb >= 0 && oldb != olda && oldb != a && oldb != b)
        (void)ovnfs_impl_close(oldb);
    errno = err;
}
static void forget_copy(copyfile_state_t state) {
    if (!state)
        return;
    copy_lock();
    CopyProgress **it = &copy_states;
    while (*it && (*it)->state != state)
        it = &(*it)->next;
    CopyProgress *p = *it;
    if (p)
        *it = p->next;
    copy_unlock();
    if (p) {
        replace_copy_fds(p, -1, -1);
        free(p);
    }
}
static int begin_copy(copyfile_state_t state) {
    if (!state)
        return 0;
    CopyProgress *p = copy_progress(state, true);
    if (!p)
        return -1;
    p->copied = 0;
    p->xattr = NULL;
    p->entry = NULL;
    p->cloned = false;
    p->logical = true;
    return 0;
}
int H(copyfile_state_free)(copyfile_state_t state) {
    forget_copy(state);
    return copyfile_state_free(state);
}
int H(copyfile_state_get)(copyfile_state_t state, uint32_t key, void *out) {
    if (out && (key == COPYFILE_STATE_COPIED || key == COPYFILE_STATE_XATTRNAME ||
                key == COPYFILE_STATE_WAS_CLONED || key == COPYFILE_STATE_RECURSIVE_SRC_FTSENT ||
                key == COPYFILE_STATE_SRC_FD || key == COPYFILE_STATE_DST_FD)) {
        CopyProgress *p = copy_progress(state, false);
        if (p && p->logical) {
            switch (key) {
            case COPYFILE_STATE_SRC_FD:
            case COPYFILE_STATE_DST_FD: {
                int fd = key == COPYFILE_STATE_SRC_FD ? p->src_fd : p->dst_fd;
                if (fd < 0)
                    return copyfile_state_get(state, key, out);
                *(int *)out = fd;
                break;
            }
            case COPYFILE_STATE_COPIED:
                *(off_t *)out = p->copied;
                break;
            case COPYFILE_STATE_XATTRNAME:
                *(const char **)out = p->xattr;
                break;
            case COPYFILE_STATE_RECURSIVE_SRC_FTSENT:
                *(FTSENT **)out = p->entry;
                break;
            default:
                *(bool *)out = p->cloned;
                break;
            }
            return 0;
        }
    }
    return copyfile_state_get(state, key, out);
}
int H(copyfile_state_set)(copyfile_state_t state, uint32_t key, const void *value) {
    int r = copyfile_state_set(state, key, value);
    if (!r && value && (key == COPYFILE_STATE_SRC_FD || key == COPYFILE_STATE_DST_FD)) {
        CopyProgress *p = copy_progress(state, false);
        if (p) {
            _Atomic int *slot = key == COPYFILE_STATE_SRC_FD ? &p->src_fd : &p->dst_fd;
            int fd = *slot;
            if (fd >= 0 && fd != *(const int *)value) {
                int err = errno;
                *slot = -1;
                (void)ovnfs_impl_close(fd);
                errno = err;
            }
        }
    }
    return r;
}
typedef struct {
    copyfile_state_t state;
    CopyProgress *progress;
    copyfile_callback_t cb;
    void *ctx;
    const char *src, *dst;
} CopyNotify;
static CopyNotify copy_notify(copyfile_state_t state, const char *src, const char *dst) {
    CopyNotify n = {.state = state, .src = src, .dst = dst};
    if (state) {
        n.progress = copy_progress(state, false);
        (void)copyfile_state_get(state, COPYFILE_STATE_STATUS_CB, &n.cb);
        (void)copyfile_state_get(state, COPYFILE_STATE_STATUS_CTX, &n.ctx);
    }
    return n;
}
static int copy_event(CopyNotify *n, int what, int when, const char *key) {
    if (!n->cb)
        return COPYFILE_CONTINUE;
    n->progress->xattr = key;
    --g_ovnfs_in_hook;
    int a = n->cb(what, when, n->state, n->src, n->dst, n->ctx);
    ++g_ovnfs_in_hook;
    n->progress->xattr = NULL;
    return a;
}
static int check_copy_flags(copyfile_flags_t f) {
    /* AppleDouble serialization includes native ACL/security records; the
     * export has no representation for them or quarantine translocation. */
    if ((f & (COPYFILE_PACK | COPYFILE_UNPACK | COPYFILE_RUN_IN_PLACE)) ||
        ((f & COPYFILE_DATA_SPARSE) && !(f & COPYFILE_DATA)))
        return ovnfs_fail(ENOTSUP);
    return 0;
}
static int end_virtual(CopyEnd e, char native[PATH_MAX]) {
    if (e.fd >= 0)
        return hooked_fd(e.fd);
    char rel[PATH_MAX];
    return ovnfs_resolve_path(AT_FDCWD, e.path, !(e.xopts & XATTR_NOFOLLOW), rel, native);
}
/* An ordinary virtual inode exposes an empty extended ACL, not its backing
 * inode's inherited ACL. An actual nonempty host ACL cannot enter this view. */
static int native_acl(CopyEnd e, const char *native, acl_t *acl) {
    *acl = e.fd >= 0 ? acl_get_fd_np(e.fd, ACL_TYPE_EXTENDED)
           : e.xopts ? acl_get_link_np(native, ACL_TYPE_EXTENDED)
                     : acl_get_file(native, ACL_TYPE_EXTENDED);
    if (!*acl)
        return errno == ENOENT || errno == ENOTSUP ? 0 : -1;
    acl_entry_t entry;
    if (!acl_get_entry(*acl, ACL_FIRST_ENTRY, &entry))
        return 1;
    int err = errno;
    acl_free(*acl);
    *acl = NULL;
    return err == ENOENT || err == EINVAL ? 0 : ovnfs_fail(err);
}
static int copy_acl(CopyEnd src, CopyEnd dst, bool check) {
    char native[PATH_MAX];
    acl_t acl = NULL;
    int sv = end_virtual(src, native);
    if (sv < 0)
        return -1;
    int present = sv ? 0 : native_acl(src, native, &acl);
    if (present < 0)
        return -1;
    int r = 0;
    if (check)
        r = present ? COPYFILE_ACL : 0;
    else {
        int dv = end_virtual(dst, native);
        if (dv < 0)
            r = -1;
        else if (dv)
            r = present ? ovnfs_fail(ENOTSUP) : 0;
        else {
            if (!acl) {
                acl_t old = NULL;
                int has = native_acl(dst, native, &old);
                if (old)
                    acl_free(old);
                if (has <= 0)
                    return has;
                acl = acl_init(0);
                if (!acl)
                    return -1;
            }
            r = dst.fd >= 0 ? acl_set_fd_np(dst.fd, acl, ACL_TYPE_EXTENDED)
                : dst.xopts ? acl_set_link_np(native, ACL_TYPE_EXTENDED, acl)
                            : acl_set_file(native, ACL_TYPE_EXTENDED, acl);
        }
    }
    int err = errno;
    if (acl)
        acl_free(acl);
    errno = err;
    return r;
}
static bool private_copy_xattr(const char *k) {
    /* These describe the inode/encoding, not application metadata. */
    return !strcmp(k, "com.ovnfs.id") || !strcmp(k, "user.ovnfs.id") ||
           !strcmp(k, "com.apple.system.Security") || !strcmp(k, "com.apple.decmpfs");
}
typedef struct {
    char *bytes;
    size_t len;
} CopyNames;
static int copy_names(CopyEnd e, CopyNames *names) {
    *names = (CopyNames){0};
    ssize_t n = ovnfs_impl_listxattr(e.path, e.fd, NULL, 0, e.xopts);
    if (n <= 0)
        return n < 0 && errno != ENOTSUP ? -1 : 0;
    char *bytes = malloc((size_t)n);
    if (!bytes)
        return -1;
    n = ovnfs_impl_listxattr(e.path, e.fd, bytes, (size_t)n, e.xopts);
    if (n < 0 || (n && bytes[n - 1] != 0)) {
        int err = n < 0 ? errno : EIO;
        free(bytes);
        return ovnfs_fail(err);
    }
    *names = (CopyNames){bytes, (size_t)n};
    return 0;
}
static int copy_xattrs(CopyEnd src, CopyEnd dst, bool check, CopyNotify *notify) {
    char native[PATH_MAX];
    int sv = end_virtual(src, native);
    if (sv < 0)
        return -1;
    int dv = check ? 0 : end_virtual(dst, native);
    if (dv < 0)
        return -1;
    CopyNames from, to = {0};
    if (copy_names(src, &from) < 0)
        return -1;
    int r = 0;
    if (!check && copy_names(dst, &to) < 0) {
        r = -1;
        goto done;
    }
    if (sv && !check && !dv) {
        for (size_t i = 0; i < from.len; i += strlen(from.bytes + i) + 1)
            if (private_copy_xattr(from.bytes + i)) {
                r = ovnfs_fail(ENOTSUP);
                goto done;
            }
    }
    for (size_t i = 0; i < to.len;) {
        const char *k = to.bytes + i;
        i += strlen(k) + 1;
        if (!dv && private_copy_xattr(k))
            continue;
        bool keep = false;
        for (size_t j = 0; j < from.len; j += strlen(from.bytes + j) + 1)
            if (!strcmp(k, from.bytes + j) && (sv || !private_copy_xattr(k))) {
                keep = true;
                break;
            }
        if (!keep && ovnfs_impl_removexattr(dst.path, dst.fd, k, dst.xopts) < 0 && errno != ENOATTR) {
            r = -1;
            goto done;
        }
    }
    for (size_t i = 0; i < from.len;) {
        const char *k = from.bytes + i;
        i += strlen(k) + 1;
        if (!sv && private_copy_xattr(k))
            continue;
        if (check) {
            r = COPYFILE_XATTR;
            break;
        }
        int a = copy_event(notify, COPYFILE_COPY_XATTR, COPYFILE_START, k);
        if (a == COPYFILE_QUIT) {
            r = ovnfs_fail(ECANCELED);
            break;
        }
        if (a == COPYFILE_SKIP)
            continue;
        ssize_t n = ovnfs_impl_getxattr(src.path, src.fd, k, NULL, 0, 0, src.xopts);
        if (n >= 0) {
            void *buf = n ? malloc((size_t)n) : NULL;
            if (n && !buf)
                r = -1;
            else {
                if (n)
                    n = ovnfs_impl_getxattr(src.path, src.fd, k, buf, (size_t)n, 0, src.xopts);
                r = n < 0 ? -1 : ovnfs_impl_setxattr(dst.path, dst.fd, k, buf, (size_t)n, 0, dst.xopts);
            }
            int err = errno;
            free(buf);
            errno = err;
        } else
            r = -1;
        int err = errno;
        a = copy_event(notify, COPYFILE_COPY_XATTR, r < 0 ? COPYFILE_ERR : COPYFILE_FINISH, k);
        if (a == COPYFILE_QUIT) {
            r = ovnfs_fail(r < 0 ? err : ECANCELED);
            break;
        }
        if (r < 0 && a != COPYFILE_SKIP) {
            errno = err;
            break;
        }
        r = 0;
    }
done:
    {
        int err = errno;
        free(to.bytes);
        free(from.bytes);
        errno = err;
        return r;
    }
}
static int copy_visible_stat(CopyEnd from, CopyEnd dst, const struct stat *src, const struct stat *old,
                             copyfile_flags_t f, copyfile_state_t state) {
    int nf = dst.xopts ? AT_SYMLINK_NOFOLLOW : 0;
    if (src->st_uid != old->st_uid || src->st_gid != old->st_gid) {
        int r = dst.fd >= 0 ? ovnfs_impl_fchown(dst.fd, src->st_uid, src->st_gid)
                            : ovnfs_impl_fchownat(AT_FDCWD, dst.path, src->st_uid, src->st_gid, nf);
        if (r < 0)
            return -1;
    }
    mode_t mode = src->st_mode & 07777;
    if (mode & (S_ISUID | S_ISGID)) {
        uint32_t preserve = 0;
        if (state)
            (void)copyfile_state_get(state, COPYFILE_STATE_PRESERVE_SUID, &preserve);
        if (!preserve) {
            struct statfs a, b;
            if ((from.fd >= 0 ? ovnfs_impl_fstatfs(from.fd, &a) : ovnfs_impl_statfs(from.path, &a)) <
                    0 ||
                (dst.fd >= 0 ? ovnfs_impl_fstatfs(dst.fd, &b) : ovnfs_impl_statfs(dst.path, &b)) < 0)
                return -1;
            if ((a.f_flags | b.f_flags) & MNT_NOSUID)
                mode &= ~(S_ISUID | S_ISGID);
        }
    }
    if (mode != (old->st_mode & 07777) || (mode & (S_ISUID | S_ISGID))) {
        int r = dst.fd >= 0 ? ovnfs_impl_fchmod(dst.fd, mode)
                            : ovnfs_impl_fchmodat(AT_FDCWD, dst.path, mode, nf);
        if (r < 0)
            return -1;
    }
    struct timespec ts[2] = {src->st_atimespec, src->st_mtimespec};
    int r =
        dst.fd >= 0 ? ovnfs_impl_futimens(dst.fd, ts) : ovnfs_impl_utimensat(AT_FDCWD, dst.path, ts, nf);
    if (r < 0)
        return -1;
    uint32_t flags = src->st_flags;
    if (f & COPYFILE_PRESERVE_DST_TRACKED)
        flags = (flags & ~UF_TRACKED) | (old->st_flags & UF_TRACKED);
    bool birth = src->st_birthtimespec.tv_sec != old->st_birthtimespec.tv_sec ||
                 src->st_birthtimespec.tv_nsec != old->st_birthtimespec.tv_nsec;
    if (birth) {
        char rel[PATH_MAX], native[PATH_MAX];
        int v =
            dst.fd >= 0 ? hooked_fd(dst.fd) : ovnfs_resolve_path(AT_FDCWD, dst.path, !nf, rel, native);
        if (v < 0)
            return -1;
        if (v) {
            OvnfsSetattrReq req = {.valid = OVNFS_SET_BIRTHTIME};
            if (__builtin_mul_overflow((int64_t)src->st_birthtimespec.tv_sec, INT64_C(1000000000),
                                       &req.birthtime_ns) ||
                __builtin_add_overflow(req.birthtime_ns, src->st_birthtimespec.tv_nsec,
                                       &req.birthtime_ns))
                return ovnfs_fail(EOVERFLOW);
            if (flags != old->st_flags) {
                req.valid |= OVNFS_SET_BSD_FLAGS;
                req.bsd_flags = flags;
            }
            return ovnfs_set_attrs(dst.fd, dst.fd < 0 ? rel : NULL, nf != 0, &req);
        }
        struct attrlist attrs = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME};
        struct timespec created = src->st_birthtimespec;
        int br = dst.fd >= 0
                     ? fsetattrlist(dst.fd, &attrs, &created, sizeof(created), 0)
                     : setattrlist(native, &attrs, &created, sizeof(created), nf ? FSOPT_NOFOLLOW : 0);
        if (br < 0)
            return -1;
    }
    return flags == old->st_flags ? 0
                                  : change_flags(dst.fd, dst.fd >= 0 ? NULL : dst.path, flags, nf != 0);
}
static int copy_check(CopyEnd src, copyfile_flags_t f) {
    CopyEnd unused = {0};
    int result = 0;
    if (f & COPYFILE_ACL) {
        result = copy_acl(src, unused, true);
        if (result < 0)
            return -1;
    }
    if (f & COPYFILE_XATTR) {
        int x = copy_xattrs(src, unused, true, NULL);
        if (x < 0)
            return -1;
        result |= x;
    }
    return result;
}
static int copy_data(int src, int dst, const struct stat *st, CopyNotify *n) {
    off_t pos = ovnfs_impl_lseek(src, 0, SEEK_CUR), done = 0;
    if (pos < 0)
        return -1;
    off_t left = st->st_size > pos ? st->st_size - pos : 0;
    while (left > 0) {
        size_t chunk = left > (1 << 20) ? 1 << 20 : (size_t)left;
        ssize_t r = ovnfs_impl_copy_file_range(src, NULL, dst, NULL, chunk, 0);
        if (r == 0)
            break;
        if (r < 0 && !n->cb)
            return -1;
        if (r > 0) {
            done += r;
            left -= r;
            if (n->progress)
                n->progress->copied += r;
        }
        int err = errno,
            a = copy_event(n, COPYFILE_COPY_DATA, r < 0 ? COPYFILE_ERR : COPYFILE_PROGRESS, NULL);
        if (a == COPYFILE_QUIT)
            return ovnfs_fail(r < 0 ? err : ECANCELED);
        if (a == COPYFILE_SKIP)
            break;
    }
    /* Darwin truncates to bytes copied, not to the destination fd offset.
     * The two open-file-description offsets themselves stay advanced. */
    return ovnfs_impl_ftruncate(dst, done);
}
static int copy_fd_view(int src, int dst, const char *sp, const char *dp, copyfile_state_t state,
                        copyfile_flags_t f) {
    if (check_copy_flags(f) < 0)
        return -1;
    CopyEnd a = {sp, src, 0}, b = {dp, dst, 0};
    CopyNotify notify = copy_notify(state, sp, dp);
    if (f & COPYFILE_CHECK)
        return copy_check(a, f);
    if (f & COPYFILE_CLONE_FORCE)
        return ovnfs_fail(ENOTSUP);
    if (f & COPYFILE_CLONE)
        f |= COPYFILE_DATA | COPYFILE_STAT | COPYFILE_XATTR;
    struct stat st, old;
    if (ovnfs_impl_fstat(src, &st) < 0 || ovnfs_impl_fstat(dst, &old) < 0)
        return -1;
    if (st.st_dev == old.st_dev && st.st_ino == old.st_ino)
        return ovnfs_fail(EINVAL);
    if ((f & COPYFILE_ACL) && copy_acl(a, b, false) < 0)
        return -1;
    if ((f & COPYFILE_XATTR) && copy_xattrs(a, b, false, &notify) < 0)
        return -1;
    if ((f & COPYFILE_DATA) && copy_data(src, dst, &st, &notify) < 0)
        return -1;
    return (f & COPYFILE_STAT) ? copy_visible_stat(a, b, &st, &old, f, state) : 0;
}
static int copy_fds(int src, int dst, copyfile_state_t state, copyfile_flags_t f) {
    if (src < 0 && state)
        (void)H(copyfile_state_get)(state, COPYFILE_STATE_SRC_FD, &src);
    if (dst < 0 && state)
        (void)H(copyfile_state_get)(state, COPYFILE_STATE_DST_FD, &dst);
    if (ovnfs_donor_private(src) || ovnfs_donor_private(dst))
        return ovnfs_fail(EBADF);
    CopyProgress *p = copy_progress(state, false);
    if (p) {
        /* Either argument may be a descriptor opened by an earlier pathname
         * copy on this state, including in the opposite role. Keep it alive. */
        int a = p->src_fd, b = p->dst_fd;
        replace_copy_fds(p, (src == a || src == b) ? src : -1, (dst == a || dst == b) ? dst : -1);
    }
    if (!hooked_fd(src) && !hooked_fd(dst)) {
        if (p)
            p->logical = false;
        --g_ovnfs_in_hook;
        int r = fcopyfile(src, dst, state, f);
        ++g_ovnfs_in_hook;
        return r;
    }
    if (begin_copy(state) < 0)
        return -1;
    if (state && (copyfile_state_set(state, COPYFILE_STATE_SRC_FD, &src) < 0 ||
                  (dst >= 0 && copyfile_state_set(state, COPYFILE_STATE_DST_FD, &dst) < 0)))
        return -1;
    return copy_fd_view(src, dst, NULL, NULL, state, f);
}
ENTRY(int, fcopyfile, (int a, int b, copyfile_state_t s, copyfile_flags_t f), (a, b, s, f),
      copy_fds(a, b, s, f))

static int close_with_status(int fd, int status) {
    int e = errno, r = ovnfs_impl_close(fd);
    if (r < 0 && status >= 0)
        return -1;
    errno = e;
    return status;
}
static int copy_special_attrs(const char *, const char *, const struct stat *, copyfile_flags_t,
                              copyfile_state_t);
/* fclonefileat is anchored to the open source inode even if its pathname was
 * unlinked/reused. Explicit offsets leave the caller's OFD position intact. */
static int clone_view_fd(int src, int dir, const char *path, uint32_t flags) {
    if (flags & ~(CLONE_NOFOLLOW | CLONE_NOOWNERCOPY | CLONE_ACL))
        return ovnfs_fail(ENOTSUP);
    struct stat st, old;
    if (ovnfs_impl_fstat(src, &st) < 0)
        return -1;
    if (!S_ISREG(st.st_mode))
        return ovnfs_fail(ENOTSUP);
    int dst = ovnfs_impl_openat(dir, path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (dst < 0)
        return -1;
    CopyEnd a = {NULL, src, 0}, b = {NULL, dst, 0};
    CopyNotify notify = {0};
    int r = ovnfs_impl_fstat(dst, &old);
    if (!r && (flags & CLONE_ACL))
        r = copy_acl(a, b, false);
    if (!r)
        r = copy_xattrs(a, b, false, &notify);
    for (off_t x = 0, y = 0; !r && x < st.st_size;) {
        size_t n = st.st_size - x > (1 << 20) ? 1 << 20 : (size_t)(st.st_size - x);
        ssize_t got = ovnfs_impl_copy_file_range(src, &x, dst, &y, n, 0);
        if (got < 0)
            r = -1;
        if (!got)
            break;
    }
    if (!r) {
        if (flags & CLONE_NOOWNERCOPY) {
            st.st_uid = old.st_uid;
            st.st_gid = old.st_gid;
        }
        st.st_mode &= ~(S_ISUID | S_ISGID);
        r = copy_visible_stat(a, b, &st, &old, COPYFILE_STAT, NULL);
    }
    r = close_with_status(dst, r);
    if (r < 0) {
        int err = errno;
        (void)ovnfs_impl_unlinkat(dir, path, 0);
        return ovnfs_fail(err);
    }
    return 0;
}
static int copy_regular(const char *src, const char *dst, copyfile_state_t state,
                        copyfile_flags_t flags) {
    if (flags & COPYFILE_CHECK) {
        struct stat st;
        int nf = flags & COPYFILE_NOFOLLOW_SRC;
        if (ovnfs_impl_fstatat(AT_FDCWD, src, &st, nf ? AT_SYMLINK_NOFOLLOW : 0) < 0)
            return -1;
        return copy_check((CopyEnd){src, -1, nf ? XATTR_NOFOLLOW : 0}, flags);
    }
    if (!dst)
        return ovnfs_fail(EINVAL);
    if (flags & (COPYFILE_CLONE | COPYFILE_CLONE_FORCE)) {
        int r = ovnfs_impl_clonefileat(AT_FDCWD, src, AT_FDCWD, dst,
                                       (flags & COPYFILE_NOFOLLOW_SRC) ? CLONE_NOFOLLOW : 0);
        if (!r) {
            struct stat st;
            if (ovnfs_impl_fstatat(AT_FDCWD, src, &st, AT_SYMLINK_NOFOLLOW) < 0)
                return -1;
            st.st_mode &= ~(S_ISUID | S_ISGID);
            if (copy_special_attrs(src, dst, &st, flags | COPYFILE_STAT | COPYFILE_XATTR, NULL) < 0) {
                int err = errno;
                (void)ovnfs_impl_unlinkat(AT_FDCWD, dst, 0);
                return ovnfs_fail(err);
            }
            if (state)
                copy_progress(state, false)->cloned = true;
            return (flags & COPYFILE_MOVE) ? ovnfs_impl_unlinkat(AT_FDCWD, src, 0) : 0;
        }
        if ((flags & COPYFILE_CLONE_FORCE) || errno == EEXIST)
            return -1;
        flags = (flags & ~COPYFILE_CLONE) | COPYFILE_STAT | COPYFILE_XATTR | COPYFILE_DATA |
                COPYFILE_EXCL | COPYFILE_NOFOLLOW_SRC;
    }
    int in = ovnfs_impl_openat(
        AT_FDCWD, src, O_RDONLY | O_CLOEXEC | ((flags & COPYFILE_NOFOLLOW_SRC) ? O_NOFOLLOW : 0), 0);
    if (in < 0)
        return -1;
    if ((flags & COPYFILE_UNLINK) && ovnfs_impl_unlinkat(AT_FDCWD, dst, 0) < 0 && errno != ENOENT)
        return close_with_status(in, -1);
    int out = ovnfs_impl_openat(AT_FDCWD, dst,
                                ((flags & COPYFILE_DATA) ? O_WRONLY : O_RDONLY) | O_CREAT | O_CLOEXEC |
                                    ((flags & COPYFILE_EXCL) ? O_EXCL : 0) |
                                    ((flags & COPYFILE_NOFOLLOW_DST) ? O_NOFOLLOW : 0),
                                0666);
    if (out < 0)
        return close_with_status(in, -1);
    CopyProgress *progress = copy_progress(state, false);
    if (progress)
        replace_copy_fds(progress, in, out);
    int r = copy_fd_view(in, out, src, dst, state,
                         flags & ~(COPYFILE_EXCL | COPYFILE_MOVE | COPYFILE_UNLINK | COPYFILE_NOFOLLOW));
    if (!progress)
        r = close_with_status(in, close_with_status(out, r));
    else if (progress->entry)
        replace_copy_fds(progress, -1, -1);
    return r >= 0 && (flags & COPYFILE_MOVE) ? ovnfs_impl_unlinkat(AT_FDCWD, src, 0) : r;
}
DECL(fts_open);
DECL(fts_read);
DECL(fts_set);
DECL(fts_close);
static int copy_special_attrs(const char *src, const char *dst, const struct stat *st,
                              copyfile_flags_t f, copyfile_state_t state) {
    int nf = S_ISLNK(st->st_mode) ? XATTR_NOFOLLOW : 0;
    CopyEnd a = {src, -1, nf}, b = {dst, -1, nf};
    CopyNotify notify = copy_notify(state, src, dst);
    if ((f & COPYFILE_ACL) && copy_acl(a, b, false) < 0)
        return -1;
    if ((f & COPYFILE_XATTR) && copy_xattrs(a, b, false, &notify) < 0)
        return -1;
    if (!(f & COPYFILE_STAT))
        return 0;
    struct stat old;
    if (ovnfs_impl_fstatat(AT_FDCWD, dst, &old, nf ? AT_SYMLINK_NOFOLLOW : 0) < 0)
        return -1;
    return copy_visible_stat(a, b, st, &old, f, state);
}
static int copy_link(const char *p, const char *dst, const struct stat *st, copyfile_flags_t f,
                     copyfile_state_t state) {
    char target[PATH_MAX];
    ssize_t n = ovnfs_impl_readlinkat(AT_FDCWD, p, target, sizeof(target));
    if (n < 0)
        return -1;
    if ((size_t)n >= sizeof(target))
        return ovnfs_fail(ENAMETOOLONG);
    target[n] = 0;
    if (!(f & COPYFILE_EXCL) && ovnfs_impl_unlinkat(AT_FDCWD, dst, 0) < 0 && errno != ENOENT)
        return -1;
    if (ovnfs_impl_symlinkat(target, AT_FDCWD, dst) < 0 || copy_special_attrs(p, dst, st, f, state) < 0)
        return -1;
    return (f & COPYFILE_MOVE) ? ovnfs_impl_unlinkat(AT_FDCWD, p, 0) : 0;
}
static int copy_join(char dst[PATH_MAX], const char *base, const char *child) {
    size_t a = strlen(base), b = strlen(child);
    bool slash = a && base[a - 1] != '/' && b;
    if (a + b + slash >= PATH_MAX)
        return ovnfs_fail(ENAMETOOLONG);
    memcpy(dst, base, a);
    if (slash)
        dst[a++] = '/';
    memcpy(dst + a, child, b + 1);
    return 0;
}
static int copy_tree(const char *src, const char *dst, copyfile_state_t state, copyfile_flags_t f) {
    if (f & (COPYFILE_MOVE | COPYFILE_UNLINK | COPYFILE_PACK | COPYFILE_UNPACK | COPYFILE_CLONE_FORCE))
        return ovnfs_fail(EINVAL);
    size_t prefix = strlen(src);
    if (!strncmp(src, dst, prefix) && (!dst[prefix] || dst[prefix] == '/' || !strcmp(src, "/")))
        return ovnfs_fail(EINVAL);
    copyfile_callback_t cb = NULL;
    void *ctx = NULL;
    uint32_t xdev = 0;
    if (state) {
        (void)copyfile_state_get(state, COPYFILE_STATE_STATUS_CB, &cb);
        (void)copyfile_state_get(state, COPYFILE_STATE_STATUS_CTX, &ctx);
        (void)copyfile_state_get(state, COPYFILE_STATE_FORBID_CROSS_MOUNT, &xdev);
    }
    char *roots[] = {(char *)src, NULL};
    --g_ovnfs_in_hook;
    FTS *tree = H(fts_open)(roots, FTS_PHYSICAL | FTS_NOCHDIR | (xdev ? FTS_XDEV : 0), NULL);
    ++g_ovnfs_in_hook;
    if (!tree)
        return -1;
    int rc = 0;
    CopyProgress *progress = copy_progress(state, false);
    for (;;) {
        --g_ovnfs_in_hook;
        errno = 0;
        FTSENT *e = H(fts_read)(tree);
        ++g_ovnfs_in_hook;
        if (progress)
            progress->entry = e;
        if (!e) {
            rc = errno ? -1 : 0;
            break;
        }
        const char *suffix = e->fts_path + prefix;
        while (*suffix == '/')
            ++suffix;
        char out[PATH_MAX];
        if (copy_join(out, dst, suffix) < 0) {
            rc = -1;
            break;
        }
        int what = e->fts_info == FTS_D    ? COPYFILE_RECURSE_DIR
                   : e->fts_info == FTS_DP ? COPYFILE_RECURSE_DIR_CLEANUP
                   : (e->fts_info == FTS_ERR || e->fts_info == FTS_DNR || e->fts_info == FTS_NS ||
                      e->fts_info == FTS_DC)
                       ? COPYFILE_RECURSE_ERROR
                       : COPYFILE_RECURSE_FILE;
        if (e->fts_info == FTS_DP && e->fts_number)
            continue;
        if (cb && what != COPYFILE_RECURSE_ERROR) {
            --g_ovnfs_in_hook;
            int action = cb(what, COPYFILE_START, state, e->fts_path, out, ctx);
            ++g_ovnfs_in_hook;
            if (action == COPYFILE_QUIT) {
                rc = -1;
                break;
            }
            if (action == COPYFILE_SKIP) {
                if (e->fts_info == FTS_D) {
                    e->fts_number = 1;
                    (void)H(fts_set)(tree, e, FTS_SKIP);
                }
                continue;
            }
        }
        if (what == COPYFILE_RECURSE_ERROR)
            rc = ovnfs_fail(e->fts_errno ? e->fts_errno : ELOOP);
        else if (e->fts_info == FTS_D) {
            rc = ovnfs_impl_mkdirat(AT_FDCWD, out, 0700);
            if (rc < 0 && errno == EEXIST && !(f & (COPYFILE_EXCL | COPYFILE_CLONE))) {
                struct stat st;
                rc = ovnfs_impl_fstatat(AT_FDCWD, out, &st, AT_SYMLINK_NOFOLLOW);
                if (!rc && !S_ISDIR(st.st_mode))
                    rc = ovnfs_fail(ENOTDIR);
            }
        } else if (e->fts_info == FTS_DP)
            rc = copy_special_attrs(e->fts_path, out, e->fts_statp, f | COPYFILE_STAT, state);
        else if (e->fts_info == FTS_SL || e->fts_info == FTS_SLNONE)
            rc = copy_link(e->fts_path, out, e->fts_statp, f, state);
        else
            rc = copy_regular(e->fts_path, out, state, f & ~COPYFILE_RECURSIVE);
        if (cb) {
            --g_ovnfs_in_hook;
            int action = cb(what, rc < 0 ? COPYFILE_ERR : COPYFILE_FINISH, state, e->fts_path, out, ctx);
            ++g_ovnfs_in_hook;
            if (action == COPYFILE_QUIT) {
                rc = -1;
                break;
            }
            if (rc < 0 && e->fts_info == FTS_D) {
                e->fts_number = 1;
                (void)H(fts_set)(tree, e, FTS_SKIP);
            }
            rc = 0;
        }
        if (rc < 0)
            break;
    }
    int saved = errno;
    if (progress)
        progress->entry = NULL;
    --g_ovnfs_in_hook;
    int closed = H(fts_close)(tree);
    ++g_ovnfs_in_hook;
    if (rc < 0) {
        errno = saved;
        return -1;
    }
    return closed;
}
static int copy_paths(const char *src, const char *dst, copyfile_state_t state, copyfile_flags_t f) {
    if (!src && state)
        (void)copyfile_state_get(state, COPYFILE_STATE_SRC_FILENAME, &src);
    if (!dst && state)
        (void)copyfile_state_get(state, COPYFILE_STATE_DST_FILENAME, &dst);
    if (!src || !*src)
        return ovnfs_fail(src ? ENOENT : EINVAL);
    bool contents = src[strlen(src) - 1] == '/';
    bool follow = !(f & (COPYFILE_NOFOLLOW_SRC | COPYFILE_CLONE | COPYFILE_CLONE_FORCE));
    char rel[PATH_MAX], a[PATH_MAX], b[PATH_MAX], joined[PATH_MAX];
    int sv = ovnfs_resolve_path(AT_FDCWD, src, follow, rel, a);
    if (sv < 0 || (sv && ovnfs_absolute(rel, a) < 0))
        return -1;
    int dv = dst ? ovnfs_resolve_path(AT_FDCWD, dst, !(f & COPYFILE_NOFOLLOW_DST), rel, b) : 0;
    if (dv < 0 || (dv && ovnfs_absolute(rel, b) < 0))
        return -1;
    if (!sv && !dv) {
        forget_copy(state);
        --g_ovnfs_in_hook;
        int r = copyfile(a, dst ? b : NULL, state, f);
        ++g_ovnfs_in_hook;
        return r;
    }
    if (check_copy_flags(f) < 0 || begin_copy(state) < 0)
        return -1;
    if (f & (COPYFILE_CLONE | COPYFILE_CLONE_FORCE))
        f |= COPYFILE_EXCL | COPYFILE_STAT | COPYFILE_XATTR | COPYFILE_NOFOLLOW_SRC;
    if (dv && !sv && (f & COPYFILE_ACL) && !(f & COPYFILE_CHECK)) {
        int mask = copy_check((CopyEnd){a, -1, follow ? 0 : XATTR_NOFOLLOW}, COPYFILE_ACL);
        if (mask)
            return mask < 0 ? -1 : ovnfs_fail(ENOTSUP);
    }
    if (state && (copyfile_state_set(state, COPYFILE_STATE_SRC_FILENAME, a) < 0 ||
                  (dst && copyfile_state_set(state, COPYFILE_STATE_DST_FILENAME, b) < 0)))
        return -1;
    if (!dst || (f & COPYFILE_CHECK))
        return copy_regular(a, dst ? b : NULL, state, f);
    struct stat source, target;
    if (ovnfs_impl_fstatat(AT_FDCWD, a, &source, follow ? 0 : AT_SYMLINK_NOFOLLOW) < 0)
        return -1;
    const char *out = b;
    if (!ovnfs_impl_fstatat(AT_FDCWD, b, &target, AT_SYMLINK_NOFOLLOW)) {
        if (source.st_dev == target.st_dev && source.st_ino == target.st_ino)
            return ovnfs_fail(EINVAL);
        if (S_ISDIR(target.st_mode) && !contents) {
            const char *leaf = strrchr(a, '/');
            if (copy_join(joined, b, leaf ? leaf + 1 : a) < 0)
                return -1;
            out = joined;
            if (!ovnfs_impl_fstatat(AT_FDCWD, out, &target, AT_SYMLINK_NOFOLLOW)) {
                if (source.st_dev == target.st_dev && source.st_ino == target.st_ino)
                    return ovnfs_fail(EINVAL);
            } else if (errno != ENOENT)
                return -1;
        }
    } else if (errno != ENOENT)
        return -1;
    if (f & COPYFILE_RECURSIVE)
        return copy_tree(a, out, state, f);
    if (S_ISDIR(source.st_mode)) {
        if (f & COPYFILE_CLONE_FORCE)
            return ovnfs_fail(EISDIR);
        if (ovnfs_impl_mkdirat(AT_FDCWD, out, 0700) < 0 && (errno != EEXIST || (f & COPYFILE_EXCL)))
            return -1;
        return copy_special_attrs(a, out, &source, f, state);
    }
    if (S_ISLNK(source.st_mode))
        return copy_link(a, out, &source, f, state);
    return copy_regular(a, out, state, f);
}
ENTRY(int, copyfile, (const char *a, const char *b, copyfile_state_t s, copyfile_flags_t f),
      (a, b, s, f), copy_paths(a, b, s, f))
#endif

#ifdef __linux__
IO(ssize_t, copy_file_range, (int a, off_t *x, int b, off_t *y, size_t n, unsigned f),
   (a, x, b, y, n, f))
ENTRY(int, renameat2, (int d, const char *a, int e, const char *b, unsigned f), (d, a, e, b, f),
      ovnfs_impl_renameat(d, a, e, b, f))
int H(faccessat2)(int d, const char *p, int m, int f) {
    if (!ACTIVE())
        return (int)syscall(SYS_faccessat2, d, p, m, f);
    GUARDED(ovnfs_impl_faccessat(d, p, m, f));
}
static ssize_t linux_sendfile(int dst, int src, off_t *pos, size_t n) {
    if (hooked_fd(dst))
        return ovnfs_impl_copy_file_range(src, pos, dst, NULL, n, 0);
    Backing b;
    if (backing_open(src, false, &b) < 0)
        return -1;
    if (!b.owned)
        return OVNFS_NEXT(sendfile)(dst, src, pos, n);
    off_t local = 0;
    if (!pos && (local = ovnfs_impl_lseek(src, 0, SEEK_CUR)) < 0)
        return backing_close(&b, -1);
    ssize_t r = OVNFS_NEXT(sendfile)(dst, b.fd, pos ? pos : &local, n);
    if (!pos && r > 0)
        (void)ovnfs_impl_lseek(src, r, SEEK_CUR);
    int status = backing_close(&b, r < 0 ? -1 : 0);
    return status < 0 ? -1 : r;
}
ENTRY(ssize_t, sendfile, (int dst, int src, off_t *pos, size_t n), (dst, src, pos, n),
      linux_sendfile(dst, src, pos, n))

/* ELF stat version numbers are architecture-specific, not glibc releases. */
#if defined(__x86_64__)
#define STAT_VERSION 1
#elif defined(__aarch64__)
#define STAT_VERSION 0
#else
#error "unsupported Linux stat ABI"
#endif
int H(__xstat)(int ver, const char *p, struct stat *st) {
    return ver == STAT_VERSION ? H(stat)(p, st) : ovnfs_fail(EINVAL);
}
int H(__lxstat)(int ver, const char *p, struct stat *st) {
    return ver == STAT_VERSION ? H(lstat)(p, st) : ovnfs_fail(EINVAL);
}
int H(__fxstat)(int ver, int fd, struct stat *st) {
    return ver == STAT_VERSION ? H(fstat)(fd, st) : ovnfs_fail(EINVAL);
}
int H(__fxstatat)(int ver, int d, const char *p, struct stat *st, int f) {
    return ver == STAT_VERSION ? H(fstatat)(d, p, st, f) : ovnfs_fail(EINVAL);
}
static struct statx_timestamp xtime(int64_t ns) {
    int64_t s = ns / 1000000000, rem = ns % 1000000000;
    if (rem < 0) {
        --s;
        rem += 1000000000;
    }
    return (struct statx_timestamp){.tv_sec = s, .tv_nsec = (uint32_t)rem};
}
static int extended_stat(int d, const char *p, int f, unsigned mask, struct statx *out) {
    char rel[PATH_MAX], native[PATH_MAX];
    bool empty = (f & AT_EMPTY_PATH) && (!p || !*p);
    OvnfsAttr a;
    if (empty && d != AT_FDCWD) {
        if (!hooked_fd(d))
            return (int)syscall(SYS_statx, d, p, f, mask, out);
        if (ovnfs_impl_fstat_attr(d, &a) < 0)
            return -1;
    } else {
        if (!p && !empty)
            return ovnfs_fail(EFAULT);
        if (!empty && !*p)
            return ovnfs_fail(ENOENT);
        int v = ovnfs_resolve_path(d, empty ? "." : p, !(f & AT_SYMLINK_NOFOLLOW), rel, native);
        if (v <= 0)
            return v < 0 ? -1 : (int)syscall(SYS_statx, AT_FDCWD, native, f, mask, out);
        ovnfs_shm_drain_all();
        if (ovnfs_raw_stat(rel, &a) < 0)
            return -1;
    }
    if (!out)
        return ovnfs_fail(EFAULT);
    if ((mask & STATX__RESERVED) || (f & AT_STATX_SYNC_TYPE) == AT_STATX_SYNC_TYPE ||
        (f & ~(AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW | AT_STATX_SYNC_TYPE)))
        return ovnfs_fail(EINVAL);
    dev_t dev = ovnfs_shm_mount_dev_id();
    *out = (struct statx){.stx_mask = STATX_BASIC_STATS | ((a.attr_flags & 1) ? STATX_BTIME : 0),
                          .stx_blksize = a.blksize,
                          .stx_nlink = a.nlink,
                          .stx_uid = a.uid,
                          .stx_gid = a.gid,
                          .stx_mode = (uint16_t)a.mode,
                          .stx_ino = a.ino,
                          .stx_size = a.size,
                          .stx_blocks = a.blocks,
                          .stx_atime = xtime(a.atime_ns),
                          .stx_mtime = xtime(a.mtime_ns),
                          .stx_ctime = xtime(a.ctime_ns),
                          .stx_btime = xtime(a.birthtime_ns),
                          .stx_dev_major = major(dev),
                          .stx_dev_minor = minor(dev),
                          .stx_rdev_major = major(a.rdev),
                          .stx_rdev_minor = minor(a.rdev)};
    return 0;
}
int H(statx)(int d, const char *p, int f, unsigned mask, struct statx *out) {
    if (!ACTIVE())
        return (int)syscall(SYS_statx, d, p, f, mask, out);
    GUARDED(extended_stat(d, p, f, mask, out));
}

static void range_fd(int fd, bool cloexec) {
    if (private_fd(fd))
        return;
    if (cloexec) {
        (void)ovnfs_fd_set_native_flags(fd, FD_CLOEXEC);
    } else
        (void)ovnfs_impl_close(fd);
}
/* After fork the process has just one kernel task. Unshare its kernel FD
 * table before closing to honor CLONE_FILES across process boundaries. */
static int unshare_single_thread(void) {
    DIR *d = OVNFS_REAL(opendir)("/proc/self/task");
    if (!d)
        return -1;
    unsigned tasks = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = OVNFS_REAL(readdir)(d);
        if (!e || (*e->d_name != '.' && ++tasks == 2))
            break;
    }
    int err = errno;
    OVNFS_REAL(closedir)(d);
    if (err || tasks != 1)
        return ovnfs_fail(err ? err : EOPNOTSUPP);
    return (int)syscall(SYS_close_range, UINT_MAX, UINT_MAX, CLOSE_RANGE_UNSHARE);
}
static int close_many(unsigned low, unsigned high, int flags) {
    if (low > high || (flags & ~(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC)))
        return ovnfs_fail(EINVAL);
    /* A userspace descriptor table cannot be unshared while other pthreads
     * continue using it. Never claim success on the shared table. */
    if ((flags & CLOSE_RANGE_UNSHARE) && unshare_single_thread() < 0)
        return -1;
    DIR *d = OVNFS_REAL(opendir)("/proc/self/fd");
    if (d) {
        int mine = OVNFS_REAL(dirfd)(d);
        for (;;) {
            errno = 0;
            struct dirent *entry = OVNFS_REAL(readdir)(d);
            if (!entry)
                break;
            char *end;
            unsigned long n = strtoul(entry->d_name, &end, 10);
            if (!*end && n <= INT_MAX && n >= low && n <= high && (int)n != mine)
                range_fd((int)n, flags & CLOSE_RANGE_CLOEXEC);
        }
        int e = errno;
        OVNFS_REAL(closedir)(d);
        return e ? ovnfs_fail(e) : 0;
    }
    struct rlimit lim;
    if (getrlimit(RLIMIT_NOFILE, &lim) < 0)
        return -1;
    if (high > INT_MAX)
        high = INT_MAX;
    for (unsigned fd = low; fd <= high && fd < lim.rlim_max; ++fd)
        range_fd((int)fd, flags & CLOSE_RANGE_CLOEXEC);
    return 0;
}
int H(close_range)(unsigned low, unsigned high, int flags) {
    if (!ACTIVE())
        return (int)syscall(SYS_close_range, low, high, flags);
    GUARDED(close_many(low, high, flags));
}
void H(closefrom)(int low) {
    if (!ACTIVE()) {
        OVNFS_NEXT(closefrom)(low);
        return;
    }
    ++g_ovnfs_in_hook;
    (void)close_many(low < 0 ? 0 : (unsigned)low, UINT_MAX, 0);
    --g_ovnfs_in_hook;
}
int H(pipe2)(int fd[2], int flags) {
    return OVNFS_NEXT(pipe2)(fd, flags);
}
#endif

/* These lists describe public ABI names, not libc header spellings: Darwin
 * annotates many declarations with asm labels, and glibc redirects open() to
 * open64() at compile time. Spell the loader symbols explicitly. */
#define COMMON(X, G)                                                                                    \
    X(open)                                                                                             \
    X(openat)                                                                                           \
    X(creat) X(close) X(dup) X(dup2) X(fcntl) X(ioctl) X(flock) X(read) X(write) X(readv) X(writev) X(  \
        pread) X(pwrite) X(preadv) X(pwritev) X(lseek) X(truncate) X(ftruncate) X(fsync) X(fdatasync)   \
        X(access) X(faccessat) X(chmod) X(fchmod) X(fchmodat) X(chown) X(lchown) X(fchown) X(           \
            fchownat) X(utimes) X(lutimes) X(futimes) X(utimensat) X(futimens) X(pathconf) X(fpathconf) \
            X(mkdir) X(mkdirat) X(unlink) X(unlinkat) X(rmdir) X(remove) X(rename) X(renameat) X(       \
                link) X(linkat) X(symlink) X(symlinkat) X(readlink) X(readlinkat) X(realpath) X(getcwd) \
                X(getwd) X(chdir) X(fchdir) X(mkstemp) X(mkostemp) X(mkstemps) X(mkostemps) X(          \
                    mkdtemp) X(statvfs) X(fstatvfs) X(getxattr) X(fgetxattr) X(setxattr) X(fsetxattr)   \
                    X(listxattr) X(flistxattr) X(removexattr) X(fremovexattr) X(sendfile) X(fopen) X(   \
                        fdopen) X(freopen) X(fileno) X(fclose) G(closedir) G(dirfd) X(globfree) G(mmap) \
                        G(munmap) G(msync) G(madvise) X(fork) X(vfork) X(execve) X(execv)               \
                            X(execvp) X(execl) X(execlp) X(execle) X(posix_spawn) X(posix_spawnp)       \
                                G(_exit) G(_Exit) X(posix_spawn_file_actions_init)                      \
                                    X(posix_spawn_file_actions_destroy)                                 \
                                        X(posix_spawn_file_actions_addopen)                             \
                                            X(posix_spawn_file_actions_addclose)                        \
                                                X(posix_spawn_file_actions_adddup2)                     \
                                                    X(posix_spawn_file_actions_addchdir_np)             \
                                                        X(posix_spawn_file_actions_addfchdir_np)
#define INODE_ABI(X, G)                                                                                 \
    X(stat)                                                                                             \
    X(lstat)                                                                                            \
    X(fstat) X(fstatat) X(statfs) X(fstatfs) G(opendir) X(fdopendir) G(readdir) X(readdir_r) G(seekdir) \
        G(telldir) G(rewinddir) X(scandir) X(scandirat) X(fts_open) X(fts_read) X(fts_children)         \
            X(fts_set) X(fts_close) X(ftw) X(nftw) X(glob)

#ifdef __APPLE__
/* Raw address pairs are deliberate on arm64e: dyld expects two UNSIGNED
 * addresses here, not PAC-signed C function pointers in authenticated sections. */
/* libSystem invokes interposed filesystem calls before dyld has initialized
 * Mach-O TLVs (including during malloc startup). Optimizers may hoist a TLV
 * resolver before a source-level short circuit. Keep this first branch free of
 * C, TLS, stack traffic and argument marshalling. The tail branch also preserves
 * variadic calls, callbacks and arm64e return-address authentication. */
#if defined(__x86_64__)
#define READY_BRANCH "cmpl $0,_g_ovnfs_active(%rip)\nje 1f\njmp "
#define NATIVE_BRANCH "\n1: jmp _"
#else
#define READY_BRANCH                                                                                    \
    ".long 0xd503245f\nadrp x16,_g_ovnfs_active@PAGE\n"                                                 \
    "ldr w16,[x16,_g_ovnfs_active@PAGEOFF]\ncbz w16,1f\nb "
#define NATIVE_BRANCH "\n1: b _"
#endif
#define IP(target, impl)                                                                                \
    __asm__(".pushsection __TEXT,__text,regular,pure_instructions\n"                                    \
            ".p2align 2\nL_ovnfs_gate_" target ":\n" READY_BRANCH "_" #impl NATIVE_BRANCH target        \
            "\n.popsection\n"                                                                           \
            ".pushsection __DATA,__interpose,interposing,no_dead_strip\n"                               \
            ".p2align 3\n.quad L_ovnfs_gate_" target "\n.quad _" target "\n.popsection");
#define HOOK(n) IP(#n, ovnfs_hook_##n)
COMMON(HOOK, HOOK)
HOOK(chflags)
HOOK(fchflags)
HOOK(lchflags) HOOK(renamex_np) HOOK(renameatx_np) HOOK(clonefile) HOOK(clonefileat) HOOK(fclonefileat)
    HOOK(copyfile) HOOK(fcopyfile) HOOK(copyfile_state_get) HOOK(copyfile_state_set)
        HOOK(copyfile_state_free) HOOK(getdirentries) HOOK(__getdirentries64) HOOK(getattrlist)
            HOOK(getattrlistat) HOOK(fgetattrlist) HOOK(getattrlistbulk) HOOK(setattrlist)
                HOOK(setattrlistat) HOOK(fsetattrlist) HOOK(execvP)
                    HOOK(posix_spawn_file_actions_addchdir) HOOK(posix_spawn_file_actions_addfchdir)
                        HOOK(posix_spawn_file_actions_addinherit_np)
#define DARWIN_INODE_ABI(X)                                                                             \
    INODE_ABI(X, X)                                                                                     \
    X(__opendir2) X(_readdir_unlocked) X(scandir_b) X(scandirat_b) X(fts_open_b) X(glob_b)
#if defined(__x86_64__)
/* The unsuffixed Intel symbols use legacy 32-bit struct stat/dirent/FTS.
 * Never bind them to replacements compiled with the native 64-bit layout. */
#define INODE(n) IP(#n "$INODE64", ovnfs_hook_##n)
                            DARWIN_INODE_ABI(INODE)
#else
                            DARWIN_INODE_ABI(HOOK)
#endif
#define EXTSN(n) IP(#n "$DARWIN_EXTSN", ovnfs_hook_##n)
                                EXTSN(fopen) EXTSN(fdopen) EXTSN(realpath)
#ifdef OVNFS_HAVE_NFTS
#define NFTS(n) IP(#n "$NFTS", ovnfs_nfts_##n)
                                    NFTS(fts_open) NFTS(fts_open_b) NFTS(fts_read) NFTS(fts_children)
                                        NFTS(fts_set) NFTS(fts_close)
#endif

/* The private syscall veneers take fixed arguments, unlike their variadic
 * public frontends. Using the latter for __open_nocancel would read a bogus
 * mode from the caller's stack on arm64. */
#define WITHOUT_CANCEL(expr)                                                                            \
    do {                                                                                                \
        int old;                                                                                        \
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old);                                           \
        __typeof__(expr) value = (expr);                                                                \
        int saved = errno;                                                                              \
        pthread_setcancelstate(old, NULL);                                                              \
        errno = saved;                                                                                  \
        return value;                                                                                   \
    } while (0)
#define NC_IMPL(type, id, target, params, args, expr)                                                   \
    extern type native_##id params __asm__("_" target);                                                 \
    type H(id) params {                                                                                 \
        if (!ACTIVE()) {                                                                                \
            return native_##id args;                                                                    \
        }                                                                                               \
        WITHOUT_CANCEL(expr);                                                                           \
    }                                                                                                   \
    IP(target, ovnfs_hook_##id)
#define NC_BOTH(type, n, params, args)                                                                  \
    NC_IMPL(type, nc_##n, #n "$NOCANCEL", params, args, H(n) args)                                      \
    NC_IMPL(type, raw_##n, "__" #n "_nocancel", params, args, H(n) args)
                                            DECL(msync);
NC_BOTH(int, close, (int fd), (fd))
NC_BOTH(ssize_t, read, (int fd, void *b, size_t n), (fd, b, n))
NC_BOTH(ssize_t, pread, (int fd, void *b, size_t n, off_t pos), (fd, b, n, pos))
NC_BOTH(ssize_t, readv, (int fd, const struct iovec *v, int n), (fd, v, n))
NC_BOTH(ssize_t, preadv, (int fd, const struct iovec *v, int n, off_t pos), (fd, v, n, pos))
NC_BOTH(ssize_t, write, (int fd, const void *b, size_t n), (fd, b, n))
NC_BOTH(ssize_t, pwrite, (int fd, const void *b, size_t n, off_t pos), (fd, b, n, pos))
NC_BOTH(ssize_t, writev, (int fd, const struct iovec *v, int n), (fd, v, n))
NC_BOTH(ssize_t, pwritev, (int fd, const struct iovec *v, int n, off_t pos), (fd, v, n, pos))
NC_BOTH(int, fsync, (int fd), (fd))
NC_BOTH(int, msync, (void *p, size_t n, int flags), (p, n, flags))
NC_IMPL(int, nc_creat, "creat$NOCANCEL", (const char *p, mode_t m), (p, m), H(creat)(p, m))
NC_IMPL(int, raw_open, "__open_nocancel", (const char *p, int f, mode_t m), (p, f, m),
        open_at(AT_FDCWD, p, f, m))
NC_IMPL(int, raw_openat, "__openat_nocancel", (int d, const char *p, int f, mode_t m), (d, p, f, m),
        open_at(d, p, f, m))
NC_IMPL(int, raw_fcntl, "__fcntl_nocancel", (int fd, int cmd, intptr_t a), (fd, cmd, a),
        fcntl_cmd(fd, cmd, a, fcntl_arg(cmd) != NO_ARG))
extern int native_nc_open(const char *, int, ...) __asm__("_open$NOCANCEL");
extern int native_nc_openat(int, const char *, int, ...) __asm__("_openat$NOCANCEL");
extern int native_nc_fcntl(int, int, ...) __asm__("_fcntl$NOCANCEL");
int H(nc_open)(const char *p, int f, ...) {
    OPEN_MODE(f);
    if (!ACTIVE())
        return native_nc_open(p, f, mode);
    WITHOUT_CANCEL(open_at(AT_FDCWD, p, f, mode));
}
int H(nc_openat)(int d, const char *p, int f, ...) {
    OPEN_MODE(f);
    if (!ACTIVE())
        return native_nc_openat(d, p, f, mode);
    WITHOUT_CANCEL(open_at(d, p, f, mode));
}
int H(nc_fcntl)(int fd, int cmd, ...) {
    enum arg_kind k = fcntl_arg(cmd);
    va_list ap;
    va_start(ap, cmd);
    intptr_t a = fcntl_value(k, ap);
    va_end(ap);
    if (!ACTIVE())
        return k == NO_ARG ? native_nc_fcntl(fd, cmd) : native_nc_fcntl(fd, cmd, a);
    WITHOUT_CANCEL(fcntl_cmd(fd, cmd, a, k != NO_ARG));
}
IP("open$NOCANCEL", ovnfs_hook_nc_open)
IP("openat$NOCANCEL", ovnfs_hook_nc_openat)
IP("fcntl$NOCANCEL", ovnfs_hook_nc_fcntl)

#else
/* Tail branches keep libc's call ABI intact, including arbitrary execl(3)
 * argument lists. Unlike compiler alias attributes they work across different
 * translation units. The destination is local to this DSO (no PLT bounce). */
#if defined(__x86_64__)
#define TAIL "jmp "
#if defined(__CET__) && (__CET__ & 1)
#define LANDING "endbr64\n"
#else
#define LANDING ""
#endif
#else
#define TAIL "b "
#ifdef __ARM_FEATURE_BTI_DEFAULT
#define LANDING "bti c\n"
#else
#define LANDING ""
#endif
#endif
#define ALIAS(name, impl)                                                                               \
    __asm__(".pushsection .text.ovnfs_exports,\"ax\",%progbits\n"                                       \
            ".p2align 2\n.globl " #name "\n.type " #name ",%function\n" #name ":\n" LANDING TAIL        \
            "ovnfs_hook_" #impl "\n.size " #name ",.-" #name "\n.popsection");
#define HOOK(n) ALIAS(n, n)
/* These compat implementations use RealLibc even on inactive paths. A DSO
 * initializer can call them before our constructor, including from dlsym's
 * allocator. Bootstrapping memory syscalls cannot re-enter pthread_once. */
static inline void ensure_libc(void) {
    if (__builtin_expect(!atomic_load_explicit(&libc_ready, memory_order_acquire), 0))
        hook_init_real_libc();
}
#define EARLY(n) ALIAS(n, early_##n)
#define DIR_GATE(ret, n, params, args)                                                                  \
    DECL(n);                                                                                            \
    ret H(early_##n) params {                                                                           \
        ensure_libc();                                                                                  \
        return H(n) args;                                                                               \
    }
DIR_GATE(DIR *, opendir, (const char *p), (p))
DIR_GATE(int, closedir, (DIR * d), (d))
DIR_GATE(int, dirfd, (DIR * d), (d))
DIR_GATE(struct dirent *, readdir, (DIR * d), (d))
DIR_GATE(long, telldir, (DIR * d), (d))
DIR_GATE(void, rewinddir, (DIR * d), (d))
DIR_GATE(void, seekdir, (DIR * d, long pos), (d, pos))
#define VM_GATE(ret, n, params, args, raw)                                                              \
    DECL(n);                                                                                            \
    ret H(early_##n) params {                                                                           \
        if (__builtin_expect(!atomic_load_explicit(&libc_ready, memory_order_acquire), 0)) {            \
            if (resolving) {                                                                            \
                return (ret)(raw);                                                                      \
            }                                                                                           \
            hook_init_real_libc();                                                                      \
        }                                                                                               \
        return H(n) args;                                                                               \
    }
VM_GATE(void *, mmap, (void *p, size_t n, int prot, int flags, int fd, off_t off),
        (p, n, prot, flags, fd, off), syscall(SYS_mmap, p, n, prot, flags, fd, off))
VM_GATE(int, munmap, (void *p, size_t n), (p, n), syscall(SYS_munmap, p, n))
VM_GATE(int, msync, (void *p, size_t n, int flags), (p, n, flags), syscall(SYS_msync, p, n, flags))
VM_GATE(int, madvise, (void *p, size_t n, int adv), (p, n, adv), syscall(SYS_madvise, p, n, adv))
extern _Noreturn void H(_exit)(int);
_Noreturn void H(early__exit)(int status) {
    if (__builtin_expect(!atomic_load_explicit(&libc_ready, memory_order_acquire), 0)) {
        syscall(SYS_exit_group, status);
        __builtin_unreachable();
    }
    H(_exit)(status);
}
_Noreturn void H(early__Exit)(int status) {
    H(early__exit)(status);
}
COMMON(HOOK, EARLY)
INODE_ABI(HOOK, EARLY)
HOOK(dup3) HOOK(pipe2) HOOK(renameat2) HOOK(faccessat2) HOOK(close_range) HOOK(closefrom) HOOK(statx)
    HOOK(getdents64) HOOK(copy_file_range) HOOK(fexecve) HOOK(execveat) HOOK(execvpe)
        HOOK(fileno_unlocked) HOOK(lgetxattr) HOOK(lsetxattr) HOOK(llistxattr) HOOK(lremovexattr)
            HOOK(__xstat) HOOK(__lxstat) HOOK(__fxstat) HOOK(__fxstatat)
#if __GLIBC_PREREQ(2, 34)
                HOOK(posix_spawn_file_actions_addclosefrom_np)
#endif
#if __GLIBC_PREREQ(2, 35)
                    HOOK(posix_spawn_file_actions_addtcsetpgrp_np)
#endif
    /* All supported glibc ABIs have native 64-bit offsets and inodes. Never
 * alias these data-layout-sensitive APIs on a 32-bit platform. */
    _Static_assert(sizeof(void *) == 8 && sizeof(off_t) == sizeof(off64_t), "LP64 glibc required");
_Static_assert(sizeof(struct stat) == sizeof(struct stat64) &&
                   offsetof(struct stat, st_mtim) == offsetof(struct stat64, st_mtim),
               "glibc stat64 layout");
_Static_assert(sizeof(struct dirent) == sizeof(struct dirent64) &&
                   offsetof(struct dirent, d_name) == offsetof(struct dirent64, d_name),
               "glibc dirent64 layout");
#define LFS(n) ALIAS(n##64, n)
LFS(open)
LFS(openat)
LFS(creat) LFS(fcntl) LFS(lseek) LFS(pread) LFS(pwrite) LFS(preadv) LFS(pwritev) LFS(ftruncate)
    LFS(truncate) ALIAS(mmap64, early_mmap) LFS(stat) LFS(lstat) LFS(fstat) LFS(fstatat) LFS(statfs)
        LFS(fstatfs) LFS(statvfs) LFS(fstatvfs) ALIAS(readdir64, early_readdir)
            ALIAS(readdir64_r, readdir_r) LFS(scandir) LFS(scandirat) ALIAS(fts64_open, fts_open)
                ALIAS(fts64_read, fts_read) ALIAS(fts64_children, fts_children) ALIAS(fts64_set, fts_set)
                    ALIAS(fts64_close, fts_close) LFS(ftw) LFS(nftw) LFS(glob) LFS(globfree) LFS(fopen)
                        LFS(freopen) LFS(mkstemp) LFS(mkostemp) LFS(mkstemps) LFS(mkostemps)
                            LFS(sendfile) LFS(__xstat) LFS(__lxstat) LFS(__fxstat) LFS(__fxstatat)

    /* Fortified glibc open calls with no mode must not bypass the virtual root. */
    extern int __open_2(const char *, int),
    __openat_2(int, const char *, int);
int H(open_checked)(const char *p, int f) {
    return needs_mode(f) ? OVNFS_NEXT(__open_2)(p, f) : open_at(AT_FDCWD, p, f, 0);
}
int H(openat_checked)(int d, const char *p, int f) {
    return needs_mode(f) ? OVNFS_NEXT(__openat_2)(d, p, f) : open_at(d, p, f, 0);
}
ALIAS(__open_2, open_checked)
ALIAS(__open64_2, open_checked)
ALIAS(__openat_2, openat_checked) ALIAS(__openat64_2, openat_checked)
    /* _FORTIFY_SOURCE may replace these functions even in ordinary application
 * code. Preserve glibc's buffer checks before dispatching to the virtual fd. */
    extern _Noreturn void __chk_fail(void);
ssize_t H(read_checked)(int fd, void *b, size_t n, size_t cap) {
    if (n > cap)
        __chk_fail();
    return H(read)(fd, b, n);
}
ssize_t H(pread_checked)(int fd, void *b, size_t n, off_t pos, size_t cap) {
    if (n > cap)
        __chk_fail();
    return H(pread)(fd, b, n, pos);
}
ssize_t H(readlink_checked)(const char *p, char *b, size_t n, size_t cap) {
    if (n > cap)
        __chk_fail();
    return H(readlink)(p, b, n);
}
ssize_t H(readlinkat_checked)(int d, const char *p, char *b, size_t n, size_t cap) {
    if (n > cap)
        __chk_fail();
    return H(readlinkat)(d, p, b, n);
}
char *H(getcwd_checked)(char *b, size_t n, size_t cap) {
    if (n > cap)
        __chk_fail();
    return H(getcwd)(b, n);
}
char *H(realpath_checked)(const char *p, char *b, size_t cap) {
    if (b && cap < PATH_MAX)
        __chk_fail();
    return H(realpath)(p, b);
}
char *H(getwd_checked)(char *b, size_t cap) {
    if (cap >= PATH_MAX)
        return H(getwd)(b);
    char path[PATH_MAX];
    if (!H(getwd)(path))
        return NULL;
    size_t n = strlen(path) + 1;
    if (n > cap)
        __chk_fail();
    return memcpy(b, path, n);
}
ALIAS(__read_chk, read_checked)
ALIAS(__pread_chk, pread_checked)
ALIAS(__pread64_chk, pread_checked) ALIAS(__readlink_chk, readlink_checked)
    ALIAS(__readlinkat_chk, readlinkat_checked) ALIAS(__getcwd_chk, getcwd_checked)
        ALIAS(__getwd_chk, getwd_checked) ALIAS(__realpath_chk, realpath_checked)
#endif
