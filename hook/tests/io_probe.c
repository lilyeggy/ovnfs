#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1
#elif !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <ftw.h>
#include <glob.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#ifdef __APPLE__
#include <copyfile.h>
#include <mach-o/dyld.h>
#include <sys/attr.h>
#include <sys/mount.h>
#else
#include <dlfcn.h>
#include <sys/vfs.h>
typedef int (*ExecAt)(int, const char *, char *const[], char *const[], int);
#endif
extern char **environ;
static const char *suite = "setup";
static char checkout[PATH_MAX], scratch[PATH_MAX], executable[PATH_MAX];
static pid_t owner;

static void fail(const char *expr, int line, int err) {
    fprintf(stderr, "io_probe %s:%d: %s failed", suite, line, expr);
    if (err)
        fprintf(stderr, " (last errno %d: %s)", err, strerror(err));
    fputc('\n', stderr);
    exit(EXIT_FAILURE);
}
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        if (!(x))                                                                                       \
            fail(#x, __LINE__, errno);                                                                  \
    } while (0)
#define EXPECT_ERR(x, e) CHECK((x) == -1 && errno == (e))
#define SPAWN_OK(x)                                                                                     \
    do {                                                                                                \
        int rc_ = (x);                                                                                  \
        if (rc_)                                                                                        \
            fail(#x, __LINE__, rc_);                                                                    \
    } while (0)
static void join_path(char *out, const char *dir, const char *name) {
    size_t a = strlen(dir), b = strlen(name);
    CHECK(a + b + 2 <= PATH_MAX);
    memcpy(out, dir, a);
    if (!a || dir[a - 1] != '/')
        out[a++] = '/';
    memcpy(out + a, name, b + 1);
}
static int dot(const char *p) {
    return !strcmp(p, ".") || !strcmp(p, "..");
}
static int remove_tree(char *path, size_t len) {
    struct entry {
        struct entry *next;
        char name[];
    } *entries = NULL;
    DIR *d = opendir(path);
    if (!d)
        return -1;
    int err = 0;
    /* Snapshot names before unlink: index-based readdir cookies can shift
     * when entries are removed between two pages of a directory listing. */
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            err = errno;
            break;
        }
        if (dot(e->d_name))
            continue;
        size_t n = strlen(e->d_name);
        if (len + n + 2 > PATH_MAX) {
            err = ENAMETOOLONG;
            break;
        }
        struct entry *item = malloc(sizeof(*item) + n + 1);
        if (!item) {
            err = errno;
            break;
        }
        memcpy(item->name, e->d_name, n + 1);
        item->next = entries;
        entries = item;
    }
    if (closedir(d) && !err)
        err = errno;
    while (entries) {
        struct entry *item = entries;
        entries = item->next;
        if (!err) {
            path[len] = '/';
            strcpy(path + len + 1, item->name);
            struct stat st;
            if (lstat(path, &st) ||
                (S_ISDIR(st.st_mode) ? remove_tree(path, strlen(path)) : unlink(path)))
                err = errno;
            path[len] = '\0';
        }
        free(item);
    }
    if (!err && rmdir(path))
        err = errno;
    if (err) {
        errno = err;
        return -1;
    }
    return 0;
}
static void cleanup(void) {
    if (getpid() != owner || !scratch[0])
        return;
    if (chdir(checkout) || remove_tree(scratch, strlen(scratch))) {
        perror(scratch);
        _Exit(EXIT_FAILURE);
    }
    scratch[0] = '\0';
}
static void putfile(const char *p, const char *text) {
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    size_t n = strlen(text);
    CHECK(fd >= 0);
    CHECK(write(fd, text, n) == (ssize_t)n);
    CHECK(close(fd) == 0);
}
static void expect_fd(int fd, const char *text) {
    char buf[PATH_MAX + 1];
    size_t n = strlen(text);
    CHECK(n < sizeof(buf));
    CHECK(pread(fd, buf, n + 1, 0) == (ssize_t)n);
    CHECK(!memcmp(buf, text, n));
}
static void expect_file(const char *p, const char *text) {
    int fd = open(p, O_RDONLY);
    CHECK(fd >= 0);
    expect_fd(fd, text);
    CHECK(close(fd) == 0);
}
static int directory(const char *p) {
    int fd = open(p, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0);
    return fd;
}
static void wait_ok(pid_t pid) {
    int status;
    pid_t got;
    do {
        got = waitpid(pid, &status, 0);
    } while (got < 0 && errno == EINTR);
    CHECK(got == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "child exited with wait status 0x%x\n", status);
        fail("child process", __LINE__, 0);
    }
}

static void boundary_io(int fd) {
    static const size_t sizes[] = {0, 1, 4096, 16384, 65535, 65536, 65537, 1048583, 5 * 1048576};
    size_t cap = sizes[sizeof(sizes) / sizeof(sizes[0]) - 1];
    unsigned char *src = malloc(cap), *dst = malloc(cap);
    CHECK(src && dst);
    for (size_t i = 0; i < cap; i++)
        src[i] = (unsigned char)((i * 13) ^ (i >> 8) ^ (i >> 16));
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        size_t n = sizes[s], first = n / 3;
        struct iovec in[] = {{src, first}, {src + first, n - first}};
        struct iovec out[] = {{dst, first}, {dst + first, n - first}};
        CHECK(ftruncate(fd, 0) == 0);
        CHECK(lseek(fd, 0, SEEK_SET) == 0);
        CHECK(write(fd, src, n) == (ssize_t)n);
        CHECK(lseek(fd, 0, SEEK_CUR) == (off_t)n);
        memset(dst, 0xff, n);
        CHECK(preadv(fd, out, 2, 0) == (ssize_t)n);
        CHECK(!memcmp(src, dst, n));
        CHECK(lseek(fd, 0, SEEK_CUR) == (off_t)n);
        CHECK(ftruncate(fd, 0) == 0);
        CHECK(pwritev(fd, in, 2, 0) == (ssize_t)n);
        CHECK(lseek(fd, 0, SEEK_SET) == 0);
        memset(dst, 0xff, n);
        CHECK(read(fd, dst, n) == (ssize_t)n);
        CHECK(!memcmp(src, dst, n));
        CHECK(read(fd, dst, 1) == 0);
        CHECK(ftruncate(fd, 0) == 0);
        CHECK(lseek(fd, 0, SEEK_SET) == 0);
        CHECK(writev(fd, in, 2) == (ssize_t)n);
        memset(dst, 0xff, n);
        CHECK(pread(fd, dst, n, 0) == (ssize_t)n);
        CHECK(!memcmp(src, dst, n));
        CHECK(ftruncate(fd, 0) == 0);
        CHECK(pwrite(fd, src, n, 0) == (ssize_t)n);
        CHECK(lseek(fd, 0, SEEK_SET) == 0);
        memset(dst, 0xff, n);
        CHECK(readv(fd, out, 2) == (ssize_t)n);
        CHECK(!memcmp(src, dst, n));
    }
    free(src);
    free(dst);
}
/* A one-page write barrier pauses the staged read exactly as it publishes
 * its first chunk. Poison the donor's stamp and seal the already-complete
 * first iovec. Retrying that iovec in SHM would write a read-only page. */
static struct {
    unsigned char *buf;
    size_t page;
    int donor, fault[2], resume[2];
    struct timespec times[2];
} prefix;
static void prefix_fault(int sig, siginfo_t *info, void *u) {
    (void)sig;
    (void)u;
    uintptr_t at = (uintptr_t)info->si_addr, guard = (uintptr_t)prefix.buf + prefix.page;
    char byte = 0;
    int saved = errno;
    if (at < guard || at - guard >= prefix.page || write(prefix.fault[1], &byte, 1) != 1 ||
        read(prefix.resume[0], &byte, 1) != 1)
        _exit(80);
    errno = saved;
}
static void *revoke_prefix(void *unused) {
    (void)unused;
    char byte;
    CHECK(read(prefix.fault[0], &byte, 1) == 1);
    struct timespec times[] = {prefix.times[0], prefix.times[1]};
    times[1].tv_sec++;
    CHECK(futimens(prefix.donor, times) == 0);
    CHECK(mprotect(prefix.buf, prefix.page, PROT_READ) == 0);
    CHECK(mprotect(prefix.buf + prefix.page, prefix.page, PROT_READ | PROT_WRITE) == 0);
    CHECK(write(prefix.resume[1], &byte, 1) == 1);
    return NULL;
}
static void guarded_prefix(const char *logical, const char *host) {
    suite = "guarded-prefix";
    int fd = open(logical, O_RDONLY);
    prefix.donor = open(host, O_RDWR);
    struct stat st;
    CHECK(fd >= 0 && prefix.donor >= 0 && !fstat(prefix.donor, &st));
    CHECK(st.st_size > (2 << 20) && st.st_size < (3 << 20));
    size_t len = (size_t)st.st_size;
#ifdef __APPLE__
    prefix.times[0] = st.st_atimespec;
    prefix.times[1] = st.st_mtimespec;
#else
    prefix.times[0] = st.st_atim;
    prefix.times[1] = st.st_mtim;
#endif
    prefix.page = (size_t)sysconf(_SC_PAGESIZE);
    prefix.buf = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(prefix.buf != MAP_FAILED && !pipe(prefix.fault) && !pipe(prefix.resume));
    memset(prefix.buf, 0xcc, len);
    CHECK(mprotect(prefix.buf + prefix.page, prefix.page, PROT_NONE) == 0);
    struct sigaction action = {.sa_sigaction = prefix_fault, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    CHECK(!sigaction(SIGSEGV, &action, NULL) && !sigaction(SIGBUS, &action, NULL));
    pthread_t writer;
    CHECK(!pthread_create(&writer, NULL, revoke_prefix, NULL));
    struct iovec vec[] = {{prefix.buf, prefix.page}, {prefix.buf + prefix.page, len - prefix.page}};
    ssize_t n = readv(fd, vec, 2);
    CHECK(n >= (ssize_t)prefix.page && (size_t)n < len);
    CHECK(!pthread_join(writer, NULL));
    for (size_t i = (size_t)n; i < len; i++)
        CHECK(prefix.buf[i] == 0xcc);
    CHECK(lseek(fd, 0, SEEK_CUR) == n);
    CHECK(read(fd, prefix.buf + n, len - (size_t)n) == (ssize_t)len - n);
    for (size_t i = 0; i < len; i++)
        CHECK(prefix.buf[i] == 'P');
    CHECK(!futimens(prefix.donor, prefix.times) && !close(prefix.donor) && !close(fd));
    CHECK(!munmap(prefix.buf, len));
}
/* This mode takes a disposable, tracked capture and its logical name. Moving
 * each name aside separately exercises two different misses: an unchanged
 * slot pointing at the wrong host inode, then an expired checkout epoch. */
static const char *route_host, *route_logical;
static char saved_host[PATH_MAX], saved_logical[PATH_MAX];
static int host_moved, logical_moved;
static void route_restore(void) {
    if (host_moved && rename(saved_host, route_host) < 0)
        perror("restore route donor");
    if (logical_moved && rename(saved_logical, route_logical) < 0)
        perror("restore logical file");
}
static void move_aside(const char *p, char saved[PATH_MAX], int *moved) {
    CHECK(strlen(p) + sizeof(".probe-XXXXXX") <= PATH_MAX);
    strcpy(saved, p);
    strcat(saved, ".probe-XXXXXX");
    int tmp = mkstemp(saved);
    CHECK(tmp >= 0 && close(tmp) == 0);
    CHECK(rename(p, saved) == 0);
    *moved = 1;
}
static void route_probe(const char *logical, const char *host) {
    suite = "read-route";
    route_host = host;
    route_logical = logical;
    CHECK(atexit(route_restore) == 0);
    int src = open(host, O_RDONLY), fd = open(logical, O_RDONLY);
    CHECK(src >= 0 && fd >= 0);
    struct stat st;
    CHECK(fstat(src, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 8192);
    unsigned char head[8192], tail[13], out[sizeof(head)];
    CHECK(pread(src, head, sizeof(head), 0) == sizeof(head));
    CHECK(pread(src, tail, sizeof(tail), st.st_size - sizeof(tail)) == sizeof(tail));

    int alias = dup(fd), cold = open(logical, O_RDONLY);
    CHECK(alias >= 0 && cold >= 0);
    /* In this single-threaded client the next native open reuses this hole.
     * Even when it contains a retained donor, it isn't an application fd. */
    int hole = dup(src);
    CHECK(hole >= 0 && close(hole) == 0);
    struct iovec vec[] = {{NULL, 0}, {out, 5}, {out + 5, sizeof(out) - 5}};
    memset(out, 0xcc, sizeof(out));
    CHECK(preadv(fd, vec, 3, st.st_size - sizeof(tail)) == sizeof(tail));
    CHECK(!memcmp(out, tail, sizeof(tail)) && out[sizeof(tail)] == 0xcc);
    CHECK(lseek(alias, 0, SEEK_CUR) == 0);
    CHECK(pread(fd, out, 1, st.st_size) == 0 && preadv(alias, vec, 3, st.st_size + 17) == 0);
    EXPECT_ERR(pwrite(alias, "bad", 3, 0), EBADF);
    EXPECT_ERR(ftruncate(fd, 0), EBADF);
    EXPECT_ERR(close(hole), EBADF);
    EXPECT_ERR(dup(hole), EBADF);
    EXPECT_ERR(fcntl(hole, F_GETFD), EBADF);
    EXPECT_ERR(fchmod(hole, st.st_mode & 0777), EBADF);
#ifdef __linux__
    CHECK(close_range((unsigned)hole, (unsigned)hole, 0) == 0);
#endif

    move_aside(host, saved_host, &host_moved);
    int replacement = open(host, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(replacement >= 0);
    unsigned char other = (unsigned char)~head[0];
    CHECK(ftruncate(replacement, st.st_size) == 0 && pwrite(replacement, &other, 1, 0) == 1);
#ifdef __APPLE__
    const struct timespec times[] = {st.st_atimespec, st.st_mtimespec};
#else
    const struct timespec times[] = {st.st_atim, st.st_mtim};
#endif
    CHECK(futimens(replacement, times) == 0 && close(replacement) == 0);
    /* No cached descriptor on cold: the replacement even has matching size
     * and nanosecond mtime, but cannot satisfy the old OPEN's inode. */
    CHECK(preadv(cold, vec, 3, 0) == sizeof(head) && !memcmp(out, head, sizeof(head)));
    CHECK(readv(alias, vec, 3) == sizeof(head) && !memcmp(out, head, sizeof(head)));
    CHECK(lseek(fd, 0, SEEK_CUR) == sizeof(head));
    CHECK(dup2(src, hole) == hole);
    CHECK(close(alias) == 0 && close(fd) == 0 && close(cold) == 0);
    CHECK(pread(hole, out, sizeof(head), 0) == sizeof(head) && !memcmp(out, head, sizeof(head)));
    CHECK(close(hole) == 0 && rename(saved_host, host) == 0);
    host_moved = 0;

    /* A long-lived child must not keep the donor, even without exec. Inspect
     * the underlying fd through /dev/fd, not the interposed F_GETFD. The
     * child's new transport is allowed to reuse the number for a socket. */
    fd = open(logical, O_RDONLY);
    hole = dup(src);
    CHECK(fd >= 0 && hole >= 0 && close(hole) == 0);
    CHECK(pread(fd, out, 1, 0) == 1 && out[0] == head[0]);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/fd/%d", hole);
        int inherited = open(path, O_RDONLY | O_NONBLOCK);
        struct stat child_stat;
        _exit(inherited >= 0 && !fstat(inherited, &child_stat) && child_stat.st_dev == st.st_dev &&
              child_stat.st_ino == st.st_ino);
    }
    wait_ok(pid);
    CHECK(close(fd) == 0);

    /* Fresh ticket on the restored source, so virtual rename/replacement is
     * independent of the host-path retirement on the preceding OFD. */
    fd = open(logical, O_RDONLY);
    CHECK(fd >= 0);
    move_aside(logical, saved_logical, &logical_moved);
    putfile(logical, "replacement");
    CHECK(preadv(fd, vec, 3, 0) == sizeof(head) && !memcmp(out, head, sizeof(head)));
    expect_file(logical, "replacement");
    CHECK(close(fd) == 0 && rename(saved_logical, logical) == 0);
    logical_moved = 0;
    int wr = open(logical, O_RDWR);
    CHECK(wr >= 0);
    CHECK(pwrite(wr, &other, 1, 0) == 1 && fsync(wr) == 0);
    CHECK(pread(wr, out, 1, 0) == 1 && out[0] == other);
    CHECK(pread(src, out, 1, 0) == 1 && out[0] == head[0]);
    CHECK(pwrite(wr, head, 1, 0) == 1 && close(wr) == 0 && close(src) == 0);
}

/* Queue a real cancellation before entering each of the four read APIs. No
 * sleeps or timing guesses: the reader crosses no cancellation point between
 * the handshake and the operation under test. */
typedef struct {
    int fd, op, disabled, cleaned;
    _Atomic int phase;
    unsigned char expected[2];
} CancelRead;
static void check_cancelled_read(void *arg) {
    CancelRead *r = arg;
    off_t offset = 37 + (r->disabled && !(r->op & 1) ? 2 : 0);
    unsigned char data[2];
    /* Both operations need the hook trampoline and the just-unwound OFD;
     * a leaked guard would operate on the native sentinel instead. */
    CHECK(lseek(r->fd, 0, SEEK_CUR) == offset);
    CHECK(pread(r->fd, data, sizeof(data), 37) == sizeof(data));
    CHECK(!memcmp(data, r->expected, sizeof(data)));
    r->cleaned++;
}
static void *cancel_reader(void *arg) {
    CancelRead *r = arg;
    if (r->disabled) {
        SPAWN_OK(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL));
        SPAWN_OK(pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL));
    }
    pthread_cleanup_push(check_cancelled_read, r);
    atomic_store(&r->phase, 1);
    while (atomic_load(&r->phase) == 1)
        sched_yield();
    unsigned char data[2];
    struct iovec vec[] = {{data, 1}, {data + 1, 1}};
    ssize_t n;
    if (r->op == 0)
        n = read(r->fd, data, sizeof(data));
    else if (r->op == 1)
        n = pread(r->fd, data, sizeof(data), 37);
    else if (r->op == 2)
        n = readv(r->fd, vec, 2);
    else
        n = preadv(r->fd, vec, 2, 37);
    /* Only the disabled case may complete with cancellation already queued. */
    CHECK(r->disabled && n == sizeof(data) && !memcmp(data, r->expected, sizeof(data)));
    int old;
    SPAWN_OK(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old));
    CHECK(old == PTHREAD_CANCEL_DISABLE);
    SPAWN_OK(pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, &old));
    CHECK(old == PTHREAD_CANCEL_ASYNCHRONOUS);
    SPAWN_OK(pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL));
    pthread_testcancel();
    pthread_cleanup_pop(0);
    return NULL;
}
static void exercise_cancel(CancelRead *r) {
    pthread_t thread;
    SPAWN_OK(pthread_create(&thread, NULL, cancel_reader, r));
    while (!atomic_load(&r->phase))
        sched_yield();
    SPAWN_OK(pthread_cancel(thread));
    atomic_store(&r->phase, 2);
    void *result;
    SPAWN_OK(pthread_join(thread, &result));
    CHECK(result == PTHREAD_CANCELED && r->cleaned == 1);
}
static void cancel_route_probe(const char *logical, const char *host) {
    suite = "cancel-route";
    alarm(20); /* A leaked lock in the user cleanup must fail, not hang. */
    int src = open(host, O_RDONLY);
    CHECK(src >= 0);
    for (int i = 0; i < 16; ++i) {
        CancelRead r = {.fd = open(logical, O_RDONLY), .op = i & 3, .disabled = !!(i & 4)};
        CHECK(r.fd >= 0 && lseek(r.fd, 37, SEEK_SET) == 37);
        CHECK(pread(src, r.expected, sizeof(r.expected), 37) == sizeof(r.expected));
        int hole = dup(src);
        CHECK(hole >= 0 && close(hole) == 0);
        if (i < 8) {
            unsigned char b;
            CHECK(pread(r.fd, &b, 1, 37) == 1 && b == r.expected[0]);
        }
        exercise_cancel(&r);
        /* A routed read retained a private donor in the hole. Dropping the
         * application fd must retire it, even after an unwound transient ref. */
        int witness = fcntl(src, F_DUPFD, hole);
        CHECK(witness > hole && close(witness) == 0);
        CHECK(close(r.fd) == 0);
        witness = fcntl(src, F_DUPFD, hole);
        CHECK(witness == hole && close(witness) == 0);
    }
    /* Fork forces the same OFD onto the daemon's shared-offset path. A
     * pending cancellation must not strand the request/slab or io_lock. */
    CancelRead queued = {.fd = open(logical, O_RDONLY), .op = 3};
    CHECK(queued.fd >= 0 && lseek(queued.fd, 37, SEEK_SET) == 37);
    CHECK(pread(src, queued.expected, sizeof(queued.expected), 37) == sizeof(queued.expected));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid)
        _exit(0);
    wait_ok(pid);
    exercise_cancel(&queued);
    CHECK(close(queued.fd) == 0 && close(src) == 0);
    alarm(0);
}

static void posix_io(void) {
    int d = directory(".");
    int fd = openat(d, "data", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    EXPECT_ERR(openat(d, "data", O_WRONLY | O_CREAT | O_EXCL, 0600), EEXIST);
    EXPECT_ERR(open("data", O_RDONLY | O_DIRECTORY), ENOTDIR);
    CHECK(symlink("data", "sym") == 0);
    EXPECT_ERR(open("sym", O_RDONLY | O_NOFOLLOW), ELOOP);
    int flags = fcntl(fd, F_GETFD);
    CHECK(flags >= 0 && (flags & FD_CLOEXEC));
    CHECK(fcntl(fd, F_SETFD, 0) == 0 && fcntl(fd, F_GETFD) == 0);
    int a = dup(fd), b = fcntl(fd, F_DUPFD, 16), c = fcntl(fd, F_DUPFD_CLOEXEC, 20);
    CHECK(a >= 0 && b >= 16 && c >= 20);
    CHECK(fcntl(c, F_GETFD) == FD_CLOEXEC);
    CHECK(dup2(fd, c) == c && fcntl(c, F_GETFD) == 0);
#ifdef __linux__
    CHECK(dup3(fd, c, O_CLOEXEC) == c && fcntl(c, F_GETFD) == FD_CLOEXEC);
#endif
    CHECK(write(a, "x", 1) == 1 && lseek(b, 0, SEEK_CUR) == 1);
    flags = fcntl(fd, F_GETFL);
    CHECK(flags >= 0 && (flags & O_ACCMODE) == O_RDWR);
    CHECK(fcntl(a, F_SETFL, flags | O_APPEND) == 0);
    int changed = fcntl(c, F_GETFL);
    CHECK(changed >= 0 && (changed & O_APPEND));
    CHECK(lseek(c, 0, SEEK_SET) == 0 && write(c, "y", 1) == 1);
    expect_fd(fd, "xy");
    CHECK(fcntl(fd, F_SETFL, flags) == 0);
#ifdef __APPLE__
    char actual[PATH_MAX], expected[PATH_MAX];
    join_path(expected, scratch, "data");
    CHECK(fcntl(fd, F_GETPATH, actual) == 0 && !strcmp(actual, expected));
#endif
    CHECK(close(a) == 0 && close(b) == 0 && close(c) == 0);
    a = open("data", O_WRONLY | O_APPEND);
    CHECK(a >= 0 && write(a, "z", 1) == 1 && close(a) == 0);
    expect_fd(fd, "xyz");
    a = open("data", O_WRONLY | O_TRUNC);
    CHECK(a >= 0 && close(a) == 0);
    expect_fd(fd, "");
    boundary_io(fd);
    CHECK(fsync(fd) == 0);
#ifdef __linux__
    CHECK(fdatasync(fd) == 0);
#endif
    CHECK(truncate("data", 0) == 0);
    CHECK(lseek(fd, 16384, SEEK_END) == 16384 && write(fd, "!", 1) == 1);
    unsigned char hole[16385];
    CHECK(pread(fd, hole, sizeof(hole), 0) == (ssize_t)sizeof(hole));
    CHECK(hole[16384] == '!');
    for (size_t i = 0; i < 16384; i++)
        CHECK(hole[i] == 0);
    CHECK(unlinkat(d, "data", 0) == 0);
    a = creat("data", 0600);
    CHECK(a >= 0 && close(a) == 0);
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == 16385);
    CHECK(ftruncate(fd, 3) == 0 && pwrite(fd, "old", 3, 0) == 3);
    expect_fd(fd, "old");
    expect_file("data", "");
    CHECK(close(fd) == 0 && close(d) == 0);
}

static void stdio_suite(void) {
    FILE *f = fopen("text", "w");
    CHECK(f);
    CHECK(setvbuf(f, NULL, _IOLBF, BUFSIZ) == 0);
    CHECK(fprintf(f, "%s %d\n", "value", 27) == 9);
    CHECK(fputs("tail\n", f) >= 0 && fflush(f) == 0 && fclose(f) == 0);
    f = fopen("text", "a");
    CHECK(f && fputs("extra\n", f) >= 0 && fclose(f) == 0);
    f = fopen("text", "r");
    char line[64];
    int value;
    CHECK(f && fscanf(f, "value %d", &value) == 1 && value == 27);
    CHECK(fgets(line, sizeof(line), f) && !strcmp(line, "\n"));
    CHECK(fgets(line, sizeof(line), f) && !strcmp(line, "tail\n"));
    CHECK(ftello(f) == 14 && fclose(f) == 0);
    f = fopen("text", "r+");
    CHECK(f && fseeko(f, -6, SEEK_END) == 0 && fwrite("EXTRA", 1, 5, f) == 5 && fclose(f) == 0);
    f = fopen("text", "a+");
    CHECK(f && fseeko(f, 0, SEEK_SET) == 0 && fwrite("end", 1, 3, f) == 3);
    rewind(f);
    size_t n = fread(line, 1, sizeof(line), f);
    CHECK(n == 23 && !memcmp(line, "value 27\ntail\nEXTRA\nend", 23) && feof(f));
    CHECK(fclose(f) == 0);
    f = fopen("text", "w+");
    char stream_buf[512];
    CHECK(f && setvbuf(f, stream_buf, _IOFBF, sizeof(stream_buf)) == 0);
    CHECK(fwrite("bin\0ary", 1, 7, f) == 7 && fflush(f) == 0);
    CHECK(fseeko(f, 0, SEEK_SET) == 0 && fread(line, 1, 8, f) == 7 && !memcmp(line, "bin\0ary", 7));
    CHECK(freopen("again", "w", f) == f && fputs("ok", f) >= 0 && fclose(f) == 0);
    expect_file("again", "ok");
    int fd = open("again", O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    f = fdopen(fd, "a");
    CHECK(f && fileno(f) == fd && setvbuf(f, NULL, _IONBF, 0) == 0);
    CHECK(fputs("!", f) >= 0);
    expect_file("again", "ok!");
    CHECK(fclose(f) == 0);
    EXPECT_ERR(fcntl(fd, F_GETFD), EBADF);
    CHECK(fflush(stdout) == 0);
    int saved = dup(STDOUT_FILENO);
    CHECK(saved >= 0 && freopen("redirected", "w", stdout) == stdout);
    CHECK(fputs("redirected stdout\n", stdout) >= 0 && fflush(stdout) == 0);
    CHECK(freopen("/dev/null", "w", stdout) == stdout && fileno(stdout) == STDOUT_FILENO);
    CHECK(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO && close(saved) == 0);
    expect_file("redirected", "redirected stdout\n");
}

#define BIG_DIR 600
static void entry_name(char out[16], unsigned i) {
    snprintf(out, 16, "e%03u.txt", i);
}
static unsigned entry_index(const char *p, unsigned limit) {
    char expected[16];
    unsigned idx;
    CHECK(sscanf(p, "e%u", &idx) == 1 && idx < limit);
    entry_name(expected, idx);
    CHECK(!strcmp(p, expected));
    return idx;
}
static void check_stream(DIR *d, unsigned count) {
    unsigned seen[BIG_DIR] = {0}, n = 0;
    int replayed = 0;
    for (;;) {
        long cookie = telldir(d);
        CHECK(cookie != -1);
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            int err = errno;
            CHECK(err == 0);
            break;
        }
        if (dot(e->d_name))
            continue;
        unsigned idx = entry_index(e->d_name, count);
        if (n == count / 2 && !replayed) {
            seekdir(d, cookie);
            e = readdir(d);
            CHECK(e && entry_index(e->d_name, count) == idx);
            replayed = 1;
        }
        CHECK(!seen[idx]++);
        n++;
    }
    CHECK(n == count);
}
static int select_txt(const struct dirent *e) {
    return !strncmp(e->d_name, "e", 1);
}
#ifdef __APPLE__
static void darwin_dir(const char *path, unsigned count) {
    int d = directory(path);
    struct attrlist attrs = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FILEID};
    unsigned char by_path[12], by_fd[12], by_at[12];
    CHECK(getattrlist(path, &attrs, by_path, sizeof(by_path), 0) == 0);
    CHECK(fgetattrlist(d, &attrs, by_fd, sizeof(by_fd), 0) == 0);
    CHECK(getattrlistat(d, ".", &attrs, by_at, sizeof(by_at), 0) == 0);
    uint32_t size;
    memcpy(&size, by_path, sizeof(size));
    CHECK(size == sizeof(by_path) && !memcmp(by_path, by_fd, size) && !memcmp(by_path, by_at, size));
    attrs.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME;
    unsigned char buf[8192], seen[BIG_DIR] = {0};
    unsigned total = 0;
    for (;;) {
        int n = getattrlistbulk(d, &attrs, buf, sizeof(buf), 0);
        CHECK(n >= 0);
        if (!n)
            break;
        size_t pos = 0;
        for (int i = 0; i < n; i++) {
            size_t refpos = sizeof(uint32_t) + sizeof(attribute_set_t);
            CHECK(pos + refpos + sizeof(attrreference_t) <= sizeof(buf));
            uint32_t reclen;
            attrreference_t ref;
            memcpy(&reclen, buf + pos, sizeof(reclen));
            memcpy(&ref, buf + pos + refpos, sizeof(ref));
            CHECK(reclen >= refpos + sizeof(ref) && reclen <= sizeof(buf) - pos);
            CHECK(ref.attr_dataoffset >= (int)sizeof(ref) && ref.attr_length > 0);
            size_t begin = refpos + (size_t)ref.attr_dataoffset;
            CHECK(begin < reclen && ref.attr_length <= reclen - begin);
            const char *name = (const char *)(buf + pos + begin);
            CHECK(name[ref.attr_length - 1] == '\0');
            if (!dot(name)) {
                CHECK(!seen[entry_index(name, count)]++);
                total++;
            }
            pos += reclen;
        }
    }
    CHECK(total == count && close(d) == 0);
}
#endif
static void listing(const char *path, unsigned count) {
    CHECK(mkdir(path, 0700) == 0);
    int fd = directory(path);
    for (unsigned i = 0; i < count; i++) {
        char name[16];
        entry_name(name, i);
        int f = openat(fd, name, O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(f >= 0 && close(f) == 0);
    }
    DIR *d = fdopendir(fd);
    CHECK(d);
    check_stream(d, count);
    rewinddir(d);
    check_stream(d, count);
    CHECK(closedir(d) == 0);
    d = opendir(path);
    CHECK(d);
    check_stream(d, count);
    CHECK(closedir(d) == 0);
    struct dirent **list = NULL;
    int n = scandir(path, &list, select_txt, alphasort);
    CHECK(n == (int)count);
    for (int i = 0; i < n; i++) {
        char expected[16];
        entry_name(expected, (unsigned)i);
        CHECK(!strcmp(list[i]->d_name, expected));
        free(list[i]);
    }
    free(list);
#ifdef __APPLE__
    darwin_dir(path, count);
#endif
}
static unsigned walk_files, walk_dirs, walk_links;
static int walk_visit(const char *p, const struct stat *st, int type, struct FTW *where) {
    (void)st;
    if (type == FTW_F && !strcmp(p + where->base, "leaf.c"))
        walk_files++;
    else if (type == FTW_SL)
        walk_links++;
    else if (type == FTW_DP) {
        if (where->level == 0 && !(walk_files == 1 && walk_dirs == 1 && walk_links == 1))
            return -1;
        walk_dirs++;
    } else
        return -1;
    return 0;
}
static void dirs_suite(void) {
    listing("empty", 0);
    listing("small", 5);
    listing("big", BIG_DIR);
    CHECK(mkdir("tree", 0700) == 0 && mkdir("tree/sub", 0700) == 0);
    putfile("tree/sub/leaf.c", "int a;\n");
    CHECK(symlink("sub", "tree/alias") == 0);
    for (int logical = 0; logical <= 1; logical++) {
        char root[] = "tree";
        char *paths[] = {root, NULL};
        FTS *f = fts_open(paths, (logical ? FTS_LOGICAL : FTS_PHYSICAL) | FTS_NOCHDIR, NULL);
        CHECK(f);
        unsigned files = 0, links = 0;
        for (;;) {
            errno = 0;
            FTSENT *e = fts_read(f);
            if (!e) {
                int err = errno;
                CHECK(err == 0);
                break;
            }
            CHECK(e->fts_info != FTS_ERR && e->fts_info != FTS_NS && e->fts_info != FTS_DNR &&
                  e->fts_info != FTS_DC);
            if (e->fts_level == 0 && e->fts_info == FTS_D) {
                FTSENT *child = fts_children(f, 0);
                CHECK(child && child->fts_link && !child->fts_link->fts_link);
            }
            if (e->fts_info == FTS_F) {
                CHECK(!strcmp(e->fts_name, "leaf.c"));
                files++;
            }
            if (e->fts_info == FTS_SL)
                links++;
        }
        CHECK(files == (logical ? 2u : 1u) && links == (logical ? 0u : 1u));
        CHECK(fts_close(f) == 0);
    }
    CHECK(nftw("tree", walk_visit, 8, FTW_DEPTH | FTW_PHYS) == 0);
    CHECK(walk_files == 1 && walk_dirs == 2 && walk_links == 1);
    glob_t g = {0};
    CHECK(glob("small/*.txt", 0, NULL, &g) == 0 && g.gl_pathc == 5);
    CHECK(!strcmp(g.gl_pathv[0], "small/e000.txt") && !strcmp(g.gl_pathv[4], "small/e004.txt"));
    globfree(&g);
    CHECK(glob("tree/*/*.c", 0, NULL, &g) == 0 && g.gl_pathc == 2);
    CHECK(!strcmp(g.gl_pathv[0], "tree/alias/leaf.c") && !strcmp(g.gl_pathv[1], "tree/sub/leaf.c"));
    globfree(&g);
    CHECK(glob("tree/s*", GLOB_MARK, NULL, &g) == 0 && g.gl_pathc == 1 &&
          !strcmp(g.gl_pathv[0], "tree/sub/"));
    globfree(&g);
}

/* Darwin carries position/options arguments on the xattr syscalls. */
#ifdef __APPLE__
#define XGET(fn, obj, key, data, n) fn(obj, key, data, n, 0, 0)
#define XSET(fn, obj, key, data, n) fn(obj, key, data, n, 0, 0)
#define XLIST(fn, obj, data, n) fn(obj, data, n, 0)
#define XREMOVE(fn, obj, key) fn(obj, key, 0)
#define XABSENT ENOATTR
#else
#define XGET(fn, obj, key, data, n) fn(obj, key, data, n)
#define XSET(fn, obj, key, data, n) fn(obj, key, data, n, 0)
#define XLIST(fn, obj, data, n) fn(obj, data, n)
#define XREMOVE(fn, obj, key) fn(obj, key)
#define XABSENT ENODATA
#endif
static int has_key(const char *buf, size_t n, const char *key) {
    while (n) {
        size_t len = strnlen(buf, n);
        CHECK(len < n);
        if (!strcmp(buf, key))
            return 1;
        n -= len + 1;
        buf += len + 1;
    }
    return 0;
}
static void xattrs(int fd, const char *p) {
    const char key[] = "user.ovnfs-probe";
    int rc = XSET(setxattr, p, key, "one", 3);
    if (rc < 0 && (errno == ENOTSUP || errno == EOPNOTSUPP))
        return;
    CHECK(rc == 0);
    char val[8];
    CHECK(XGET(fgetxattr, fd, key, NULL, 0) == 3);
    CHECK(XGET(fgetxattr, fd, key, val, sizeof(val)) == 3 && !memcmp(val, "one", 3));
    CHECK(XSET(fsetxattr, fd, key, "two", 3) == 0);
    CHECK(XGET(getxattr, p, key, val, sizeof(val)) == 3 && !memcmp(val, "two", 3));
    for (int byfd = 0; byfd <= 1; byfd++) {
        ssize_t size = byfd ? XLIST(flistxattr, fd, NULL, 0) : XLIST(listxattr, p, NULL, 0);
        CHECK(size >= (ssize_t)sizeof(key));
        char *keys = malloc((size_t)size);
        CHECK(keys);
        ssize_t n =
            byfd ? XLIST(flistxattr, fd, keys, (size_t)size) : XLIST(listxattr, p, keys, (size_t)size);
        CHECK(n == size && has_key(keys, (size_t)n, key));
        free(keys);
    }
    CHECK(XREMOVE(fremovexattr, fd, key) == 0);
    EXPECT_ERR(XGET(getxattr, p, key, val, sizeof(val)), XABSENT);
    CHECK(XSET(fsetxattr, fd, key, "", 0) == 0 && XREMOVE(removexattr, p, key) == 0);
    EXPECT_ERR(XGET(fgetxattr, fd, key, val, sizeof(val)), XABSENT);
}
#ifdef __APPLE__
/* A copy must transfer exported attrs, not the private xattr that can identify
 * an upper inode; the destination may already have open aliases. */
static void check_fcopyfile(void) {
    putfile("copy-source", "abc");
    putfile("copy-dest", "longer than source");
    CHECK(link("copy-dest", "copy-alias") == 0);
    int src = open("copy-source", O_RDONLY), dst = open("copy-dest", O_WRONLY);
    CHECK(src >= 0 && dst >= 0);
    const char key[] = "user.copy-probe";
    int tagged = setxattr("copy-source", key, "check", 5, 0, 0) == 0;
    CHECK(tagged || errno == ENOTSUP);
    struct stat from, before, after;
    CHECK(fstat(src, &from) == 0 && fstat(dst, &before) == 0 && from.st_ino != before.st_ino);
    CHECK(fcopyfile(src, dst, NULL, COPYFILE_DATA | COPYFILE_XATTR) == 0);
    CHECK(close(dst) == 0 && close(src) == 0);
    CHECK(stat("copy-alias", &after) == 0 && after.st_ino == before.st_ino && after.st_nlink == 2);
    expect_file("copy-alias", "abc");
    if (tagged) {
        char value[5];
        CHECK(getxattr("copy-dest", key, value, sizeof(value), 0, 0) == 5 && !memcmp(value, "check", 5));
    }
}
#endif

static void metadata_suite(void) {
#ifdef __APPLE__
    check_fcopyfile();
#endif
    CHECK(mkdir("from", 0700) == 0);
    int base = directory(".");
    CHECK(mkdirat(base, "to", 0700) == 0);
    int src = directory("from"), dst = directory("to");
    char tmpl[] = "from/file-XXXXXX", tempdir[] = "from/sub-XXXXXX";
    int f = mkstemp(tmpl);
    CHECK(f >= 0 && mkdtemp(tempdir) == tempdir);
    CHECK(rename(tempdir, "from/sub") == 0 && rename(tmpl, "from/file") == 0);
    CHECK(write(f, "abc", 3) == 3);
    struct stat s, t;
    CHECK(fstat(f, &s) == 0 && stat("from/file", &t) == 0 && s.st_size == 3 && t.st_ino == s.st_ino);
#ifdef __linux__
    CHECK(fstatat(f, "", &t, AT_EMPTY_PATH) == 0 && t.st_ino == s.st_ino);
#endif
    CHECK(chmod("from/file", 0640) == 0 && fstat(f, &t) == 0 && (t.st_mode & 0777) == 0640);
    CHECK(fchmod(f, 0600) == 0 && stat("from/file", &t) == 0 && (t.st_mode & 0777) == 0600);
    CHECK(fchmodat(src, "file", 0700, 0) == 0 && fstat(f, &t) == 0 && (t.st_mode & 0777) == 0700);
    CHECK(access("from/file", F_OK) == 0 && faccessat(src, "file", R_OK | W_OK | X_OK, 0) == 0);
    struct timespec times[2] = {{100000, 0}, {100100, 0}};
    CHECK(utimensat(src, "file", times, 0) == 0 && fstat(f, &t) == 0 && t.st_mtime == 100100);
    times[0].tv_nsec = UTIME_NOW;
    times[1].tv_nsec = UTIME_OMIT;
    CHECK(futimens(f, times) == 0 && fstat(f, &t) == 0 && t.st_mtime == 100100 && t.st_atime > 100100);
    struct timeval tv[2] = {{110000, 0}, {110100, 0}};
    CHECK(utimes("from/file", tv) == 0 && fstat(f, &t) == 0 && t.st_mtime == 110100);
    CHECK(symlink("file", "from/s1") == 0 && symlinkat("s1", src, "s2") == 0);
    CHECK(lstat("from/s1", &t) == 0 && S_ISLNK(t.st_mode));
    CHECK(fstatat(src, "s2", &t, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(t.st_mode));
    CHECK(fstatat(src, "s2", &t, 0) == 0 && t.st_ino == s.st_ino);
    tv[1].tv_sec++;
    CHECK(lutimes("from/s1", tv) == 0 && lstat("from/s1", &t) == 0 && t.st_mtime == 110101);
    CHECK(fstat(f, &t) == 0 && t.st_mtime == 110100);
    char buf[PATH_MAX], path[PATH_MAX];
    CHECK(readlink("from/s1", buf, sizeof(buf)) == 4 && !memcmp(buf, "file", 4));
    CHECK(readlinkat(src, "s2", buf, sizeof(buf)) == 2 && !memcmp(buf, "s1", 2));
    join_path(path, scratch, "from/file");
    CHECK(realpath("from/sub/../s2", buf) && !strcmp(buf, path));
    CHECK(symlinkat("not-there", src, "dangling") == 0);
    CHECK(!realpath("from/dangling", buf) && errno == ENOENT);
    CHECK(link("from/file", "from/hard") == 0 && stat("from/hard", &t) == 0 && t.st_ino == s.st_ino &&
          t.st_nlink == 2);
    CHECK(linkat(src, "file", dst, "also", 0) == 0 && stat("to/also", &t) == 0 && t.st_ino == s.st_ino &&
          t.st_nlink == 3);
    CHECK(unlinkat(dst, "also", 0) == 0 && unlink("from/hard") == 0);
    xattrs(f, "from/file");
    struct statfs fs;
    struct statvfs vfs;
    CHECK(statfs("from", &fs) == 0 && fs.f_bsize > 0);
    CHECK(statvfs("from", &vfs) == 0 && vfs.f_bsize > 0);
    EXPECT_ERR(rmdir("from"), ENOTEMPTY);
    putfile("to/replaced", "old");
    int reader = open("to/replaced", O_RDONLY);
    CHECK(reader >= 0 && renameat(src, "file", dst, "replaced") == 0);
    expect_fd(reader, "old");
    expect_file("to/replaced", "abc");
    CHECK(rename("from/sub", "to/moved-dir") == 0 && rmdir("to/moved-dir") == 0);
    CHECK(mkdirat(dst, "empty", 0700) == 0 && unlinkat(dst, "empty", AT_REMOVEDIR) == 0);
    CHECK(close(reader) == 0 && close(f) == 0 && close(src) == 0 && close(dst) == 0 && close(base) == 0);
}

static void cwd_is(const char *wanted) {
    char path[PATH_MAX];
    CHECK(getcwd(path, sizeof(path)) && !strcmp(path, wanted));
}
static void cwd_suite(void) {
    int d = directory("."), host = directory("/dev");
    char sub[PATH_MAX];
    join_path(sub, scratch, "sub");
    CHECK(mkdir("sub", 0700) == 0 && symlink("sub", "alias") == 0);
    putfile("b", "base");
    putfile("sub/a", "nested");
    CHECK(chdir(checkout) == 0);
    cwd_is(checkout);
    CHECK(chdir(sub) == 0);
    cwd_is(sub);
    expect_file("./a", "nested");
    CHECK(fchdir(d) == 0);
    cwd_is(scratch);
    expect_file("sub/../b", "base");
    CHECK(chdir("alias") == 0);
    cwd_is(sub);
    int f = openat(host, "zero", O_RDONLY);
    unsigned char zero = 1;
    CHECK(f >= 0 && read(f, &zero, 1) == 1 && zero == 0 && close(f) == 0);
    f = openat(AT_FDCWD, "./a", O_RDONLY);
    CHECK(f >= 0);
    expect_fd(f, "nested");
    CHECK(close(f) == 0);
    CHECK(chdir(checkout) == 0);
    char parent[PATH_MAX];
    strcpy(parent, checkout);
    while (strcmp(parent, "/")) {
        char *slash = strrchr(parent, '/');
        CHECK(slash);
        if (slash == parent)
            parent[1] = '\0';
        else
            *slash = '\0';
        CHECK(chdir("..") == 0);
        cwd_is(parent);
    }
    f = openat(AT_FDCWD, "dev/zero", O_RDONLY);
    zero = 1;
    CHECK(f >= 0 && read(f, &zero, 1) == 1 && zero == 0 && close(f) == 0);
    f = openat(d, "b", O_RDONLY);
    CHECK(f >= 0);
    expect_fd(f, "base");
    CHECK(close(f) == 0);
    CHECK(fchdir(d) == 0 && close(d) == 0 && close(host) == 0);
    cwd_is(scratch);
}

static unsigned char pattern(size_t i) {
    return (unsigned char)((i * 7) ^ (i >> 8) ^ (i >> 16));
}
static void check_persist(const char *path, off_t off, unsigned char first, unsigned char last,
                          size_t span) {
    unsigned char x;
    int f = open(path, O_RDONLY);
    CHECK(f >= 0 && pread(f, &x, 1, off) == 1 && x == first);
    CHECK(pread(f, &x, 1, off + (off_t)span - 1) == 1 && x == last && close(f) == 0);
}
static void map_file(const char *path, size_t size, size_t offset, size_t page) {
    int f = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(f >= 0);
    unsigned char buf[16384];
    for (size_t pos = 0; pos < size;) {
        size_t n = size - pos < sizeof(buf) ? size - pos : sizeof(buf);
        for (size_t i = 0; i < n; i++)
            buf[i] = pattern(pos + i);
        CHECK(write(f, buf, n) == (ssize_t)n);
        pos += n;
    }
    CHECK(close(f) == 0);
    f = open(path, O_RDONLY);
    CHECK(f >= 0);
    size_t span = size - offset, rounded = ((span + page - 1) / page) * page;
    unsigned char *p = mmap(NULL, rounded, PROT_READ, MAP_PRIVATE, f, (off_t)offset);
    CHECK(p != MAP_FAILED);
    for (size_t i = 0; i < span; i++)
        CHECK(p[i] == pattern(offset + i));
    for (size_t i = span; i < rounded; i++)
        CHECK(p[i] == 0);
    CHECK(munmap(p, rounded) == 0);
    p = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE, f, (off_t)offset);
    CHECK(p != MAP_FAILED);
    unsigned char first = pattern(offset), last = pattern(size - 1);
    p[0] ^= 0xff;
    p[span - 1] ^= 0xff;
    CHECK(munmap(p, span) == 0 && close(f) == 0);
    check_persist(path, (off_t)offset, first, last, span);
    f = open(path, O_RDWR);
    CHECK(f >= 0);
    p = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_SHARED, f, (off_t)offset);
    CHECK(p != MAP_FAILED && p[0] == first && p[span - 1] == last);
    first ^= 0xa5;
    last ^= 0x5a;
    p[0] = first;
    p[span - 1] = last;
    CHECK(close(f) == 0 && msync(p, span, MS_SYNC) == 0 && munmap(p, span) == 0);
    check_persist(path, (off_t)offset, first, last, span);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        check_persist(path, (off_t)offset, first, last, span);
        _exit(0);
    }
    wait_ok(pid);
}
static void mmap_suite(void) {
    long page = sysconf(_SC_PAGESIZE);
    CHECK(page > 0);
    map_file("small", 777, 0, (size_t)page);
    map_file("large", 1048576 + (size_t)page + 37, (size_t)page, (size_t)page);
}

/* Use this very binary as the exec target: protected system shells may drop
 * injection variables on Darwin, invalidating a redirected-child test. */
static void find_self(void) {
    char path[PATH_MAX];
#ifdef __APPLE__
    uint32_t size = sizeof(path);
    CHECK(_NSGetExecutablePath(path, &size) == 0);
#else
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path));
    CHECK(n > 0 && n < (ssize_t)sizeof(path));
    path[n] = '\0';
#endif
    CHECK(realpath(path, executable));
}
static void copy_program(const char *to) {
    int in = open(executable, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_EXCL, 0700);
    CHECK(in >= 0 && out >= 0);
    char buf[65536];
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        CHECK(n >= 0);
        if (!n)
            break;
        CHECK(write(out, buf, (size_t)n) == n);
    }
    CHECK(fchmod(out, 0700) == 0 && close(out) == 0 && close(in) == 0);
}
static void spawn_self(posix_spawn_file_actions_t *acts, char **args) {
    pid_t pid;
    SPAWN_OK(posix_spawn(&pid, executable, acts, NULL, args, environ));
    SPAWN_OK(posix_spawn_file_actions_destroy(acts));
    wait_ok(pid);
}
static int child_mode(int argc, char **argv) {
    suite = argv[1];
    if (!strcmp(argv[1], "--child-echo") && argc == 3) {
        size_t n = strlen(argv[2]);
        CHECK(write(STDOUT_FILENO, argv[2], n) == (ssize_t)n && write(STDOUT_FILENO, "\n", 1) == 1);
    } else if (!strcmp(argv[1], "--child-read-stdin") && (argc == 2 || argc == 3)) {
        if (argc == 3) {
            char *end;
            long fd = strtol(argv[2], &end, 10);
            CHECK(*argv[2] && !*end && fd > 2 && fd <= INT_MAX);
            EXPECT_ERR(fcntl((int)fd, F_GETFD), EBADF);
        }
        char buf[2048];
        for (;;) {
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            CHECK(n >= 0);
            if (!n)
                break;
            CHECK(write(STDOUT_FILENO, buf, (size_t)n) == n);
        }
#ifdef __linux__
    } else if (!strcmp(argv[1], "--child-reject-exec") && argc == 3) {
        char *args[] = {argv[2], NULL};
        pid_t pid;
        CHECK(posix_spawn(&pid, argv[2], NULL, NULL, args, environ) == EPERM);
        int fd = open(argv[2], O_RDONLY);
        CHECK(fd >= 0);
        EXPECT_ERR(fexecve(fd, args, environ), EPERM);
        ExecAt at = (ExecAt)dlsym(RTLD_DEFAULT, "execveat");
        if (at) {
            EXPECT_ERR(at(AT_FDCWD, argv[2], args, environ, 0), EPERM);
            EXPECT_ERR(at(fd, "", args, environ, AT_EMPTY_PATH), EPERM);
        }
        CHECK(close(fd) == 0);
        EXPECT_ERR(execve(argv[2], args, environ), EPERM);
        CHECK(puts("rejected") >= 0);
#endif
    } else if (!strcmp(argv[1], "--child-pwd") && argc == 2) {
        char cwd[PATH_MAX];
        CHECK(getcwd(cwd, sizeof(cwd)) && puts(cwd) >= 0 && fflush(stdout) == 0);
    } else
        return 2;
    return 0;
}
static void fork_exec(void) {
    int f = open("in", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(f >= 0 && write(f, "abcd", 4) == 4 && lseek(f, 0, SEEK_SET) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        char ch;
        CHECK(read(f, &ch, 1) == 1 && ch == 'a' && pread(f, &ch, 1, 3) == 1 && ch == 'd');
        CHECK(write(f, "B", 1) == 1 && close(f) == 0);
        _exit(0);
    }
    wait_ok(pid);
    CHECK(lseek(f, 0, SEEK_CUR) == 2);
    char tail[2];
    CHECK(read(f, tail, 2) == 2 && !memcmp(tail, "cd", 2));
    expect_fd(f, "aBcd");
    posix_spawn_file_actions_t acts;
    SPAWN_OK(posix_spawn_file_actions_init(&acts));
    char path[PATH_MAX];
    join_path(path, scratch, "out");
    SPAWN_OK(posix_spawn_file_actions_addopen(&acts, STDOUT_FILENO, path, O_WRONLY | O_CREAT | O_TRUNC,
                                              0600));
    char *echo[] = {executable, "--child-echo", "spawn echo", NULL};
    spawn_self(&acts, echo);
    expect_file("out", "spawn echo\n");
    int output = open("out", O_WRONLY | O_APPEND);
    CHECK(output >= 0);
    int high = fcntl(output, F_DUPFD, 64);
    CHECK(high >= 64 && close(output) == 0);
    char fdarg[32];
    snprintf(fdarg, sizeof(fdarg), "%d", high);
    join_path(path, scratch, "in");
    SPAWN_OK(posix_spawn_file_actions_init(&acts));
    SPAWN_OK(posix_spawn_file_actions_addopen(&acts, STDIN_FILENO, path, O_RDONLY, 0));
    SPAWN_OK(posix_spawn_file_actions_adddup2(&acts, high, STDOUT_FILENO));
    SPAWN_OK(posix_spawn_file_actions_addclose(&acts, high));
    char *copy[] = {executable, "--child-read-stdin", fdarg, NULL};
    spawn_self(&acts, copy);
    CHECK(close(high) == 0);
    expect_file("out", "spawn echo\naBcd");
    CHECK(mkdir("sub", 0700) == 0);
    char sub[PATH_MAX];
    join_path(sub, scratch, "sub");
    join_path(path, scratch, "pwd");
    SPAWN_OK(posix_spawn_file_actions_init(&acts));
#if defined(__APPLE__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 260000
    SPAWN_OK(posix_spawn_file_actions_addchdir(&acts, sub));
#elif defined(__APPLE__)
    SPAWN_OK(posix_spawn_file_actions_addchdir_np(&acts, sub));
#else
    CHECK(chdir(sub) == 0);
#endif
    SPAWN_OK(posix_spawn_file_actions_addopen(&acts, STDOUT_FILENO, path, O_WRONLY | O_CREAT | O_TRUNC,
                                              0600));
    char *pwd[] = {executable, "--child-pwd", NULL};
    spawn_self(&acts, pwd);
    CHECK(chdir(scratch) == 0);
    size_t n = strlen(sub);
    CHECK(n + 2 <= sizeof(sub));
    sub[n] = '\n';
    sub[n + 1] = '\0';
    expect_file("pwd", sub);
    join_path(path, scratch, "copied-probe");
    copy_program(path);
    CHECK(lseek(f, 0, SEEK_SET) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        int out = open("exec-out", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        CHECK(out >= 0 && dup2(out, STDOUT_FILENO) == STDOUT_FILENO && close(out) == 0);
        CHECK(dup2(f, STDIN_FILENO) == STDIN_FILENO && close(f) == 0);
        char *args[] = {path, "--child-read-stdin", NULL};
        execve(path, args, environ);
        fail("execve copied probe", __LINE__, errno);
    }
    wait_ok(pid);
    expect_file("exec-out", "aBcd");
    CHECK(lseek(f, 0, SEEK_CUR) == 4 && close(f) == 0);
#ifdef __linux__
    ExecAt at = (ExecAt)dlsym(RTLD_DEFAULT, "execveat");
    if (at) {
        char *bad[] = {path, "--unexpected-exec", NULL};
        int dir = directory(".");
        CHECK(symlink("copied-probe", "image-link") == 0);
        EXPECT_ERR(at(dir, "image-link", bad, environ, AT_SYMLINK_NOFOLLOW), ELOOP);
        EXPECT_ERR(at(dir, "copied-probe", bad, environ, -1), EINVAL);
        EXPECT_ERR(at(dir, "", bad, environ, 0), ENOENT);
        EXPECT_ERR(at(dir, "", bad, environ, AT_EMPTY_PATH), EACCES);
        char *ok[] = {path, "--child-pwd", NULL};
        pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            CHECK(chdir("/") == 0);
            at(dir, "image-link", ok, environ, 0);
            fail("dirfd-relative execveat", __LINE__, errno);
        }
        wait_ok(pid);
        int image = openat(dir, "copied-probe", O_PATH | O_CLOEXEC);
        CHECK(image >= 0 && renameat(dir, "copied-probe", dir, "renamed-probe") == 0);
        putfile("copied-probe", "not the opened image");
        pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            at(image, "", ok, environ, AT_EMPTY_PATH);
            fail("execveat after replacement", __LINE__, errno);
        }
        wait_ok(pid);
        CHECK(unlinkat(dir, "renamed-probe", 0) == 0);
        if (getenv("OVNFS_HOOK_MOUNT")) {
            /* No remaining name to verify the virtual inode's capabilities. */
            EXPECT_ERR(at(image, "", bad, environ, AT_EMPTY_PATH), EPERM);
        }
        CHECK(close(image) == 0 && close(dir) == 0);
        /* A host descriptor still exposes its inode's policy after unlink. */
        char native[] = "/tmp/ovnfs-execat-XXXXXX", host[PATH_MAX];
        CHECK(mkdtemp(native));
        join_path(host, native, "image");
        copy_program(host);
        image = open(host, O_PATH | O_CLOEXEC);
        CHECK(image >= 0 && unlink(host) == 0 && rmdir(native) == 0);
        pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            at(image, "", ok, environ, AT_EMPTY_PATH);
            fail("unlinked host execveat", __LINE__, errno);
        }
        wait_ok(pid);
        CHECK(close(image) == 0);
    }
#endif
}

int main(int argc, char **argv) {
    static const struct {
        const char *name;
        void (*run)(void);
    } suites[] = {{"posix-io", posix_io},        {"stdio", stdio_suite}, {"dirs", dirs_suite},
                  {"metadata", metadata_suite},  {"cwd", cwd_suite},     {"mmap", mmap_suite},
                  {"fork-exec-shell", fork_exec}};
    if (argc >= 2 && !strncmp(argv[1], "--child-", 8))
        return child_mode(argc, argv);
    if (argc == 4 && !strcmp(argv[1], "guarded-prefix")) {
        guarded_prefix(argv[2], argv[3]);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "cancel-route")) {
        cancel_route_probe(argv[2], argv[3]);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "read-route")) {
        route_probe(argv[2], argv[3]);
        return 0;
    }
    if (argc != 3) {
        fprintf(stderr, "usage: io_probe <posix-io|stdio|dirs|metadata|cwd|mmap|fork-exec-shell|all> "
                        "<checkout_dir>\n"
                        "       io_probe <read-route|cancel-route|guarded-prefix> <logical_file> <external_donor>\n");
        return 2;
    }
    int all = !strcmp(argv[1], "all"), ran = 0;
    if (all || !strcmp(argv[1], "fork-exec-shell"))
        find_self();
    CHECK(realpath(argv[2], checkout));
    owner = getpid();
    CHECK(atexit(cleanup) == 0);
    for (size_t i = 0; i < sizeof(suites) / sizeof(suites[0]); i++) {
        if (!all && strcmp(suites[i].name, argv[1]))
            continue;
        suite = suites[i].name;
        char tmpl[PATH_MAX];
        join_path(tmpl, checkout, ".ovnfs-io-XXXXXX");
        CHECK(mkdtemp(tmpl));
        strcpy(scratch, tmpl);
        CHECK(chdir(scratch) == 0);
        suites[i].run();
        cleanup();
        ran++;
    }
    if (!ran) {
        fprintf(stderr, "io_probe: unknown suite %s\n", argv[1]);
        return 2;
    }
    return 0;
}
