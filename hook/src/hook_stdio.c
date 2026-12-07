#include "hook_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <stdio_ext.h>
#include <wchar.h>
#endif

/* The cookie is also the side-table entry. libc may close it without entering our fclose. */
typedef struct Stream {
    struct Stream *next;
    FILE *fp;
    int fd;
} Stream;
#define STREAM_STRIPE {PTHREAD_MUTEX_INITIALIZER, NULL}
#define STREAM_FOUR STREAM_STRIPE, STREAM_STRIPE, STREAM_STRIPE, STREAM_STRIPE
static struct {
    pthread_mutex_t lock;
    Stream *head;
} streams[32] = {STREAM_FOUR, STREAM_FOUR, STREAM_FOUR, STREAM_FOUR,
                 STREAM_FOUR, STREAM_FOUR, STREAM_FOUR, STREAM_FOUR};
#undef STREAM_FOUR
#undef STREAM_STRIPE
void ovnfs_stdio_reinit_after_fork(void) {
    for (size_t i = 0; i < 32; i++)
        streams[i].lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
}
static size_t bucket(FILE *p) {
    return ((uintptr_t)p >> 4) & 31;
}
static int mapped(FILE *fp) {
    size_t i = bucket(fp);
    int fd = -1;
    pthread_mutex_lock(&streams[i].lock);
    for (Stream *s = streams[i].head; s; s = s->next)
        if (s->fp == fp) {
            fd = s->fd;
            break;
        }
    pthread_mutex_unlock(&streams[i].lock);
    return fd;
}
#ifdef __APPLE__
typedef int io_count;
typedef int io_result;
#else
typedef size_t io_count;
typedef ssize_t io_result;
#endif
static io_result cookie_read(void *p, char *b, io_count n) {
    ++g_ovnfs_in_hook;
    ssize_t r = ovnfs_impl_read(((Stream *)p)->fd, b, (size_t)n);
    --g_ovnfs_in_hook;
    return (io_result)r;
}
static io_result cookie_write(void *p, const char *b, io_count n) {
    ++g_ovnfs_in_hook;
    ssize_t r = ovnfs_impl_write(((Stream *)p)->fd, b, (size_t)n);
    --g_ovnfs_in_hook;
#ifdef __linux__
    if (r < 0)
        return 0; /* fopencookie write callbacks report errors with zero. */
#endif
    return (io_result)r;
}
#ifdef __APPLE__
static fpos_t cookie_seek(void *p, fpos_t off, int whence) {
    ++g_ovnfs_in_hook;
    off_t r = ovnfs_impl_lseek(((Stream *)p)->fd, off, whence);
    --g_ovnfs_in_hook;
    return r;
}
#else
static int cookie_seek(void *p, off64_t *off, int whence) {
    ++g_ovnfs_in_hook;
    off_t r = ovnfs_impl_lseek(((Stream *)p)->fd, *off, whence);
    --g_ovnfs_in_hook;
    if (r < 0)
        return -1;
    *off = r;
    return 0;
}
#endif
static int cookie_close(void *p) {
    Stream *s = p;
    size_t i = bucket(s->fp);
    pthread_mutex_lock(&streams[i].lock);
    Stream **link = &streams[i].head;
    while (*link && *link != s)
        link = &(*link)->next;
    if (*link)
        *link = s->next;
    pthread_mutex_unlock(&streams[i].lock);
    int fd = s->fd;
    free(s);
    ++g_ovnfs_in_hook;
    int r = ovnfs_impl_close(fd);
    --g_ovnfs_in_hook;
    return r;
}
static int mode_flags(const char *m) {
    int f;
    switch (*m) {
    case 'r':
        f = O_RDONLY;
        break;
    case 'w':
        f = O_WRONLY | O_CREAT | O_TRUNC;
        break;
    case 'a':
        f = O_WRONLY | O_APPEND | O_CREAT;
        break;
    default:
        errno = EINVAL;
        return -1;
    }
    if (strchr(m, '+'))
        f = (f & ~O_ACCMODE) | O_RDWR;
    if (strchr(m, 'e'))
        f |= O_CLOEXEC;
    if (strchr(m, 'x'))
        f |= O_EXCL;
    return f;
}
static FILE *bind_stream(FILE *fp, int fd, const char *mode, int flags, bool preserve) {
    Stream *s = malloc(sizeof(*s));
    if (!s)
        return NULL;
    s->fd = fd;
    bool rd = (flags & O_ACCMODE) != O_WRONLY, wr = (flags & O_ACCMODE) != O_RDONLY;
#ifdef __APPLE__
    (void)mode;
    if (!fp)
        fp = funopen(s, rd ? cookie_read : NULL, wr ? cookie_write : NULL, cookie_seek, cookie_close);
    else {
        fp->_cookie = s;
        fp->_read = rd ? cookie_read : NULL;
        fp->_write = wr ? cookie_write : NULL;
        fp->_seek = cookie_seek;
        fp->_close = cookie_close;
        if (!preserve) {
            fp->_r = fp->_w = 0;
            fp->_p = fp->_bf._base;
            fp->_flags = (fp->_flags & ~(__SRD | __SWR | __SRW | __SEOF | __SERR | __SOFF)) |
                         (rd ? (wr ? __SRW : __SRD) : __SWR);
        } else
            fp->_flags &= ~__SOFF;
    }
    if (fp)
        fp->_file = fd <= SHRT_MAX ? (short)fd : -1;
#else
    (void)preserve;
    cookie_io_functions_t callbacks = {.read = rd ? cookie_read : NULL,
                                       .write = wr ? cookie_write : NULL,
                                       .seek = cookie_seek,
                                       .close = cookie_close};
    fp = fopencookie(s, mode, callbacks);
#endif
    if (!fp) {
        free(s);
        return NULL;
    }
    size_t i = bucket(fp);
    s->fp = fp;
    pthread_mutex_lock(&streams[i].lock);
    s->next = streams[i].head;
    streams[i].head = s;
    pthread_mutex_unlock(&streams[i].lock);
    return fp;
}

/* Wrap the given descriptor without changing ownership on failure. */
FILE *ovnfs_hook_fdopen(int fd, const char *mode) {
    OfdHandle *o = g_ovnfs_active && !g_ovnfs_in_hook ? ovnfs_fd_acquire(fd) : NULL;
    if (!o)
        return OVNFS_NEXT(fdopen)(fd, mode);
    int old = o->open_flags;
    ovnfs_ofd_release(o);
    int f = mode_flags(mode);
    if (f < 0)
        return NULL;
    if ((old & O_ACCMODE) != O_RDWR && (old & O_ACCMODE) != (f & O_ACCMODE)) {
        errno = EINVAL;
        return NULL;
    }
    if ((f & O_APPEND) && !(old & O_APPEND) && ovnfs_impl_fcntl(fd, F_SETFL, old | O_APPEND, true) < 0)
        return NULL;
    return bind_stream(NULL, fd, mode, f, false);
}

/* Open through the virtual namespace, handing host descriptors back to libc. */
FILE *ovnfs_hook_fopen(const char *path, const char *mode) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(fopen)(path, mode);
    int f = mode_flags(mode);
    if (f < 0)
        return NULL;
    ++g_ovnfs_in_hook;
    int fd = ovnfs_impl_openat(AT_FDCWD, path, f, 0666);
    --g_ovnfs_in_hook;
    if (fd < 0)
        return NULL;
    FILE *p = ovnfs_hook_fdopen(fd, mode);
    if (!p) {
        int e = errno;
        ovnfs_impl_close(fd);
        errno = e;
    }
    return p;
}

/* Return the real virtual descriptor even if libc's cookie FILE has no fileno. */
int ovnfs_hook_fileno(FILE *fp) {
    int fd = mapped(fp);
    return fd < 0 ? OVNFS_NEXT(fileno)(fp) : fd;
}
int ovnfs_hook_fileno_unlocked(FILE *fp) {
    return ovnfs_hook_fileno(fp);
}
int ovnfs_hook_fclose(FILE *fp) {
    return OVNFS_NEXT(fclose)(fp);
}

/* Reopen preserves standard descriptor numbers and Darwin FILE object identity. */
FILE *ovnfs_hook_freopen(const char *path, const char *mode, FILE *old) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(freopen)(path, mode, old);
    int oldfd = ovnfs_hook_fileno(old), std = old == stdin    ? 0
                                              : old == stdout ? 1
                                              : old == stderr ? 2
                                                              : -1;
    char rel[PATH_MAX], host[PATH_MAX], fromfd[PATH_MAX];
    if (!path) {
        OfdHandle *o = ovnfs_fd_acquire(oldfd);
        if (!o)
            return OVNFS_NEXT(freopen)(NULL, mode, old);
        int n = snprintf(fromfd, sizeof(fromfd), "%s/%s", g_ovnfs_mount, o->path);
        ovnfs_ofd_release(o);
        if (n < 0 || (size_t)n >= sizeof(fromfd)) {
            errno = ENAMETOOLONG;
            return NULL;
        }
        path = fromfd;
    }
    int v = ovnfs_resolve_path(AT_FDCWD, path, true, rel, host);
    if (v < 0) {
        int e = errno;
        ovnfs_hook_fclose(old);
        errno = e;
        return NULL;
    }
#ifdef __APPLE__
    if (!v)
        return OVNFS_NEXT(freopen)(host, mode, old);
#else
    if (!v && mapped(old) < 0)
        return OVNFS_NEXT(freopen)(host, mode, old);
#endif
    int f = mode_flags(mode);
    if (f < 0)
        return NULL;
    fflush(old);
    int fd = ovnfs_impl_openat(AT_FDCWD, path, f, 0666);
    int e = errno;
#ifdef __APPLE__
    if (fd < 0) {
        ovnfs_hook_fclose(old);
        errno = e;
        return NULL;
    }
    FILE *fp = OVNFS_NEXT(freopen)("/dev/null", mode[0] == 'r' ? "r" : "w", old);
    if (!fp) {
        e = errno;
        ovnfs_impl_close(fd);
        errno = e;
        return NULL;
    }
    int target = OVNFS_NEXT(fileno)(fp);
    (void)std;
#else
    ovnfs_hook_fclose(old);
    if (fd < 0) {
        errno = e;
        return NULL;
    }
    int target = std >= 0 ? std : oldfd;
#endif
    if (target >= 0 && target != fd) {
        if (ovnfs_impl_dup_to(fd, target, 0, false) < 0) {
            e = errno;
            ovnfs_impl_close(fd);
            errno = e;
            return NULL;
        }
        ovnfs_impl_close(fd);
        fd = target;
    }
#ifdef __APPLE__
    FILE *p = bind_stream(fp, fd, mode, f, false);
    if (!p) {
        e = errno;
        ovnfs_fd_remove(fd);
        OVNFS_NEXT(fclose)(fp);
        errno = e;
    }
    return p;
#else
    FILE *p = v ? bind_stream(NULL, fd, mode, f, false) : OVNFS_NEXT(fdopen)(fd, mode);
    if (std == 0)
        stdin = p;
    else if (std == 1)
        stdout = p;
    else if (std == 2)
        stderr = p;
    if (!p) {
        e = errno;
        ovnfs_impl_close(fd);
        errno = e;
    }
    return p;
#endif
}

/* Attach the standard FILE to its current descriptor after inheritance or dup2. */
void ovnfs_stdio_fd_duplicated(int fd) {
    if (fd < 0 || fd > 2)
        return;
    FILE **p = fd == 0 ? &stdin : fd == 1 ? &stdout : &stderr;
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o)
        return;
    ovnfs_ofd_release(o);
    FILE *old = *p;
    if (old && mapped(old) == fd)
        return;
    int f = fd == 0 ? O_RDONLY : O_WRONLY;
    if (old)
        flockfile(old);
    FILE *s = bind_stream(old, fd, fd == 0 ? "r" : "w", f, true);
    if (!s)
        OVNFS_REAL(_exit)(126);
#ifdef __linux__
    int buffering = fd == 2 ? _IONBF : old && __flbf(old) ? _IOLBF : _IOFBF;
    setvbuf(s, NULL, buffering, BUFSIZ);
    /* libc's original stream still exists. Transfer pending byte output
     * before replacing the exported pointer; otherwise dup2 can silently
     * discard a prefix printed before the first virtual redirection. */
    if (old && fd != 0 && fwide(old, 0) <= 0) {
        size_t pending = __fpending(old);
        if (pending && fwrite(old->_IO_write_base, 1, pending, s) != pending)
            OVNFS_REAL(_exit)(126);
        __fpurge(old);
    }
#endif
    *p = s;
    if (old)
        funlockfile(old);
}

/* Adopt inherited standard streams before application startup. */
void ovnfs_stdio_rebind_std_streams(void) {
    for (int i = 0; i < 3; i++)
        ovnfs_stdio_fd_duplicated(i);
}
