#include "hook_internal.h"

typedef struct {
    _Atomic unsigned char text[PATH_MAX];
    _Atomic bool virt;
} CwdImage;
static CwdImage cwd[2];
static _Atomic uint64_t cwd_seq;
static pthread_mutex_t cwd_mu = PTHREAD_MUTEX_INITIALIZER;

static bool prefix(const char *p, const char *s, size_t n) {
    return n && !strncmp(p, s, n) && (n == 1 && *s == '/' ? true : !p[n] || p[n] == '/');
}
static int cat(char out[PATH_MAX], const char *base, const char *rest) {
    size_t a = strlen(base), b = strlen(rest);
    bool sep = a && base[a - 1] != '/' && b && *rest != '/';
    if (a + b + sep >= PATH_MAX)
        return ovnfs_fail(ENAMETOOLONG);
    if (out != base)
        memmove(out, base, a);
    if (sep)
        out[a++] = '/';
    memmove(out + a, rest, b + 1);
    return 0;
}
/* Paths handed back to the program use the mount's physical spelling, the one
 * getcwd and realpath report on the kernel mount, so hooked and unhooked
 * processes name a checkout file identically. */
int ovnfs_absolute(const char *p, char out[PATH_MAX]) {
    return cat(out, g_ovnfs_mount_real, p);
}
static int classify(const char *abs, char rel[PATH_MAX], char native[PATH_MAX]) {
    const char *r = NULL;
    if (prefix(abs, g_ovnfs_mount, g_ovnfs_mount_len))
        r = abs + g_ovnfs_mount_len;
    else if (prefix(abs, g_ovnfs_mount_real, g_ovnfs_mount_real_len))
        r = abs + g_ovnfs_mount_real_len;
    if (r && g_ovnfs_root_len) {
        const char *root = g_ovnfs_root;
        if (prefix(root, g_ovnfs_mount, g_ovnfs_mount_len))
            root += g_ovnfs_mount_len;
        else if (prefix(root, g_ovnfs_mount_real, g_ovnfs_mount_real_len))
            root += g_ovnfs_mount_real_len;
        while (*root == '/')
            root++;
        const char *test = r;
        while (*test == '/')
            test++;
        if (*root && !prefix(test, root, strlen(root)))
            r = NULL;
    }
    if (r) {
        while (*r == '/')
            r++;
        strcpy(rel, r);
        return 1;
    }
    strcpy(native, abs);
    return 0;
}
static uint64_t begin_write(void) {
    pthread_mutex_lock(&cwd_mu);
    uint64_t s = atomic_load(&cwd_seq);
    atomic_store(&cwd_seq, s + 1);
    return s;
}
/* Only virtual directories need a saved path. Native getcwd follows a host
 * directory renamed while the process is inside it. */
static void publish(uint64_t s, const char *text, bool virt, bool ok) {
    if (ok) {
        CwdImage *d = &cwd[((s / 2) + 1) & 1];
        d->virt = virt;
        size_t n = text ? strlen(text) : 0;
        for (size_t i = 0; i <= n; i++)
            atomic_store_explicit(&d->text[i], text ? (unsigned char)text[i] : 0, memory_order_relaxed);
    }
    atomic_store(&cwd_seq, ok ? s + 2 : s);
    pthread_mutex_unlock(&cwd_mu);
}
static void snapshot(char text[PATH_MAX], bool *virt) {
    for (;;) {
        uint64_t s = atomic_load(&cwd_seq);
        if (s & 1)
            continue;
        CwdImage *d = &cwd[(s / 2) & 1];
        bool v = d->virt;
        size_t i = 0;
        while (i < PATH_MAX - 1 &&
               (text[i] = (char)atomic_load_explicit(&d->text[i], memory_order_relaxed)))
            i++;
        text[i] = 0;
        atomic_thread_fence(memory_order_acquire);
        if (s == atomic_load(&cwd_seq)) {
            *virt = v;
            return;
        }
    }
}
void ovnfs_cwd_freeze(void) {
    pthread_mutex_lock(&cwd_mu);
}
void ovnfs_cwd_thaw(void) {
    pthread_mutex_unlock(&cwd_mu);
}
void ovnfs_cwd_after_fork(void) {
    cwd_mu = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    atomic_fetch_and(&cwd_seq, ~(uint64_t)1);
}
int ovnfs_cwd_get(char out[PATH_MAX], bool *virt) {
    char text[PATH_MAX];
    bool v;
    snapshot(text, &v);
    if (virt)
        *virt = v;
    if (v)
        return ovnfs_absolute(text, out);
    return OVNFS_REAL(getcwd)(out, PATH_MAX) ? 0 : -1;
}
bool ovnfs_cwd_is_virtual(void) {
    for (;;) {
        uint64_t s = atomic_load(&cwd_seq);
        bool v = cwd[(s / 2) & 1].virt;
        if (!(s & 1) && s == atomic_load(&cwd_seq))
            return v;
    }
}
int ovnfs_cwd_set_virtual(const char *rel) {
    char abs[PATH_MAX];
    if (ovnfs_absolute(rel, abs))
        return -1;
    uint64_t s = begin_write();
    int r = OVNFS_REAL(chdir)(g_ovnfs_empty_dir);
    publish(s, rel, true, !r);
    return r;
}
int ovnfs_host_chdir(const char *p, int fd) {
    uint64_t s = begin_write();
    int r = p ? OVNFS_REAL(chdir)(p) : OVNFS_REAL(fchdir)(fd);
    publish(s, NULL, false, !r);
    return r;
}
void ovnfs_cwd_set_host(void) {
    uint64_t s = begin_write();
    publish(s, NULL, false, true);
}
static int make_abs(int fd, const char *p, char out[PATH_MAX]) {
    if (!p)
        return ovnfs_fail(EFAULT);
    if (!*p)
        return ovnfs_fail(ENOENT);
    if (*p == '/')
        return cat(out, "", p);
    if (fd == AT_FDCWD) {
        if (ovnfs_cwd_get(out, NULL))
            return -1;
    } else {
        OfdHandle *o = ovnfs_fd_acquire(fd);
        if (o) {
            char current[PATH_MAX];
            int rc = o->kind == 2 ? ovnfs_ofd_path(o, current) : ovnfs_fail(ENOTDIR);
            if (!rc)
                rc = ovnfs_absolute(current, out);
            ovnfs_ofd_release(o);
            if (rc)
                return -1;
        } else {
            struct stat st;
            if (OVNFS_REAL(fstat)(fd, &st))
                return -1;
            if (!S_ISDIR(st.st_mode))
                return ovnfs_fail(ENOTDIR);
#ifdef __APPLE__
            if (OVNFS_REAL(fcntl)(fd, F_GETPATH, out))
                return -1;
#else
            char proc[48];
            snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
            ssize_t n = OVNFS_REAL(readlinkat)(AT_FDCWD, proc, out, PATH_MAX - 1);
            if (n < 0)
                return -1;
            out[n] = 0;
#endif
        }
    }
    return cat(out, out, p);
}
static void parent(char *p) {
    char *s = strrchr(p, '/');
    if (s)
        s[s == p] = 0;
}
#ifdef __linux__
/* A procfs FD link names an open file description, not its readlink text:
 * "(deleted)" is diagnostic text and must not become a new pathname. `self`
 * and `thread-self` have already been resolved by the component walk. */
static bool proc_fd_link(const char *p) {
    if (strncmp(p, "/proc/", 6))
        return false;
    p += 6;
    size_t n = strspn(p, "0123456789");
    if (!n)
        return false;
    p += n;
    if (!strncmp(p, "/task/", 6)) {
        p += 6;
        n = strspn(p, "0123456789");
        if (!n)
            return false;
        p += n;
    }
    if (strncmp(p, "/fd/", 4))
        return false;
    p += 4;
    return *p && !p[strspn(p, "0123456789")];
}
#endif
/* Follow intermediates even for lstat/open(O_NOFOLLOW); a host symlink can lead
 * back into the virtual mount, including when there is no kernel mount. */
static int walk(int fd, const char *path, int follow, char rel[PATH_MAX], char native[PATH_MAX]) {
    char todo[PATH_MAX], cur[PATH_MAX] = "/", host[PATH_MAX];
    if (make_abs(fd, path, todo))
        return -1;
    unsigned hops = 0;
    char *p = todo;
    /* Both mount spellings are authoritative. Never probe their native vnode. */
    size_t mount = prefix(p, g_ovnfs_mount, g_ovnfs_mount_len)             ? g_ovnfs_mount_len
                   : prefix(p, g_ovnfs_mount_real, g_ovnfs_mount_real_len) ? g_ovnfs_mount_real_len
                                                                           : 0;
    if (mount) {
        memcpy(cur, p, mount);
        cur[mount] = 0;
        p += mount;
    }
    for (;;) {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        char *end = p + strcspn(p, "/");
        bool slash = *end != 0;
        if (slash)
            *end = 0;
        char *rest = end + slash;
        if (!strcmp(p, ".."))
            parent(cur);
        else if (strcmp(p, ".")) {
            if (cat(cur, cur, p))
                return -1;
            if (follow >= 0 && (slash || follow)) {
                int k = classify(cur, rel, host), r;
                mode_t mode;
                if (k) {
                    OvnfsAttr a;
                    r = ovnfs_raw_stat(rel, &a);
                    mode = r ? 0 : a.mode;
                } else {
                    struct stat st;
                    r = OVNFS_REAL(fstatat)(AT_FDCWD, cur, &st, AT_SYMLINK_NOFOLLOW);
                    mode = r ? 0 : st.st_mode;
                }
                if (r) {
                    /* Only the last component may be missing (mkdir("new/")). */
                    if (errno != ENOENT || (slash && rest[strspn(rest, "/")]))
                        return -1;
                } else if (S_ISLNK(mode)) {
#ifdef __linux__
                    if (!k && proc_fd_link(cur)) {
                        if (slash) {
                            struct stat st;
                            if (OVNFS_REAL(fstatat)(AT_FDCWD, cur, &st, 0) < 0)
                                return -1;
                            if (!S_ISDIR(st.st_mode))
                                return ovnfs_fail(ENOTDIR);
                        }
                        p = rest;
                        continue;
                    }
#endif
                    if (++hops > 40)
                        return ovnfs_fail(ELOOP);
                    char target[PATH_MAX], joined[PATH_MAX];
                    ssize_t n = k ? ovnfs_raw_readlink(rel, target, sizeof(target))
                                  : OVNFS_REAL(readlinkat)(AT_FDCWD, cur, target, sizeof(target));
                    if (n < 0)
                        return -1;
                    if (n == 0 || n >= PATH_MAX)
                        return ovnfs_fail(n ? ENAMETOOLONG : ENOENT);
                    target[n] = 0;
                    if (target[0] == '/')
                        strcpy(cur, "/");
                    else
                        parent(cur);
                    if (cat(joined, target, slash && !*rest ? "/" : rest))
                        return -1;
                    strcpy(todo, joined);
                    p = todo;
                    continue;
                } else if (slash && !S_ISDIR(mode))
                    return ovnfs_fail(ENOTDIR);
            }
        }
        p = rest;
    }
    return classify(cur, rel, native);
}
int ovnfs_classify_lexical(int fd, const char *path, char rel[PATH_MAX], char native[PATH_MAX]) {
    return walk(fd, path, -1, rel, native);
}
int ovnfs_resolve_path(int fd, const char *path, bool follow, char rel[PATH_MAX],
                       char native[PATH_MAX]) {
    return walk(fd, path, follow, rel, native);
}
