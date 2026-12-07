#include "hook_internal.h"
#include <ctype.h>
#include <inttypes.h>
#include <spawn.h>
#include <stdarg.h>
#ifdef __APPLE__
#include <crt_externs.h>
#define PROCESS_ENV (*_NSGetEnviron())
#else
#include <sys/syscall.h>
extern char **environ;
#define PROCESS_ENV environ
#endif
extern pid_t ovnfs_hook_fork(void);
/* vfork children must never mutate the parent's queues, FD table, or virtual CWD. */
pid_t ovnfs_hook_vfork(void) {
    return ovnfs_hook_fork();
}

static int copy_path(char out[PATH_MAX], const char *s) {
    size_t n = strnlen(s, PATH_MAX);
    if (n == PATH_MAX)
        return ovnfs_fail(ENAMETOOLONG);
    memcpy(out, s, n + 1);
    return 0;
}
static int under(const char *cwd, const char *p, char out[PATH_MAX]) {
    if (!p || !*p)
        return ovnfs_fail(ENOENT);
    if (*p == '/')
        return copy_path(out, p);
    size_t a = strlen(cwd), b = strlen(p);
    bool sep = a && cwd[a - 1] != '/';
    if (a + b + sep >= PATH_MAX)
        return ovnfs_fail(ENAMETOOLONG);
    memcpy(out, cwd, a);
    if (sep)
        out[a++] = '/';
    memcpy(out + a, p, b + 1);
    return 0;
}

/* A script frame owns its parsed arguments until the final exec/spawn returns. */
typedef struct Image {
    char executable[PATH_MAX];
    char *const *argv;
    struct {
        char *interpreter, *arg, *script, **argv;
    } frames[8];
    unsigned depth;
} Image;
static void free_image(Image *im) {
    while (im->depth) {
        unsigned i = --im->depth;
        free(im->frames[i].argv);
        free(im->frames[i].interpreter);
        free(im->frames[i].arg);
        free(im->frames[i].script);
    }
}
static int image_at(Image *, const char *, const char *, char *const[], bool, bool);
#ifdef __APPLE__
extern bool ovnfs_sip_protected_path(const char *);
#else
extern int ovnfs_exec_fd_eligible(int);
/* Materialization creates a private, ordinary inode. Reject file capabilities
 * on the original as well, before that metadata would no longer be visible. */
static int check_exec_caps(const char *path, int fd) {
    ssize_t n = ovnfs_impl_getxattr(path, fd, "security.capability", NULL, 0, 0, 0);
    return n < 0 && (errno == ENODATA || errno == ENOTSUP) ? 0 : ovnfs_fail(EPERM);
}
#endif
static int image_path(Image *im, const char *pwd, const char *search, const char *name,
                      char *const argv[], bool interpreter, bool shell_fallback) {
    if (strchr(name, '/'))
        return image_at(im, pwd, name, argv, interpreter, shell_fallback);
    if (!*name)
        return ovnfs_fail(ENOENT);
    if (!search)
        search = "/usr/bin:/bin";
    int denied = 0;
    unsigned depth = im->depth;
    for (const char *p = search;;) {
        size_t n = strcspn(p, ":");
        char candidate[PATH_MAX];
        size_t b = strlen(name);
        if (n + b + 2 <= sizeof(candidate)) {
            memcpy(candidate, p, n);
            size_t start = n;
            if (n)
                candidate[start++] = '/';
            memcpy(candidate + start, name, b + 1);
            if (!image_at(im, pwd, candidate, argv, false, shell_fallback))
                return 0;
            if (im->depth != depth)
                return -1;
            if (errno == EPERM || errno == EACCES)
                denied = errno;
            else if (errno != ENOENT && errno != ENOTDIR)
                return -1;
        }
        if (!p[n])
            break;
        p += n + 1;
    }
    return ovnfs_fail(denied ? denied : ENOENT);
}
static int read_head(const char *p, char buf[513]) {
    int fd = ovnfs_impl_openat(AT_FDCWD, p, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    ssize_t n = ovnfs_impl_pread(fd, buf, 512, 0);
    int e = errno;
    ovnfs_impl_close(fd);
    errno = e;
    if (n >= 0)
        buf[n] = 0;
    return (int)n;
}
static int script(Image *im, const char *pwd, const char *interp, const char *arg,
                  const char *scriptpath, char *const argv[]) {
    if (im->depth == 8)
        return ovnfs_fail(ELOOP);
    unsigned i = im->depth++;
    size_t n = 0;
    if (argv)
        while (argv[n])
            n++;
    char **args = calloc(n + 4, sizeof(char *));
    im->frames[i].argv = args;
    im->frames[i].interpreter = strdup(interp);
    im->frames[i].arg = arg ? strdup(arg) : NULL;
    im->frames[i].script = strdup(scriptpath);
    if (!args || !im->frames[i].interpreter || (arg && !im->frames[i].arg) || !im->frames[i].script)
        return -1;
    size_t j = 0;
    args[j++] = im->frames[i].interpreter;
    if (arg)
        args[j++] = im->frames[i].arg;
    args[j++] = im->frames[i].script;
    for (size_t k = 1; k < n; k++)
        args[j++] = argv[k];
    return image_path(im, pwd, getenv("PATH"), interp, args, true, false);
}
static int shebang(Image *im, const char *pwd, char head[513], int n, const char *scriptpath,
                   char *const argv[]) {
    if (!scriptpath)
        return ovnfs_fail(ENOENT);
    char *end = strchr(head, '\n');
    if (!end && n == 512)
        return ovnfs_fail(ENOEXEC);
    if (!end)
        end = head + n;
    while (end > head + 2 && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
        end--;
    *end = 0;
    char *p = head + 2;
    p += strspn(p, " \t");
    if (!*p)
        return ovnfs_fail(ENOEXEC);
    char *arg = p + strcspn(p, " \t");
    if (*arg) {
        *arg++ = 0;
        arg += strspn(arg, " \t");
    }
    return script(im, pwd, p, *arg ? arg : NULL, scriptpath, argv);
}
static int image_at(Image *im, const char *pwd, const char *name, char *const argv[], bool interpreter,
                    bool fallback) {
    char abs[PATH_MAX], rel[PATH_MAX], host[PATH_MAX];
    if (under(pwd, name, abs) < 0)
        return -1;
    int v = ovnfs_resolve_path(AT_FDCWD, abs, true, rel, host);
    if (v < 0)
        return -1;
    /* The rules below judge the image's own location, not a link's to it. */
    char real[PATH_MAX];
    if (!v && OVNFS_REAL(realpath)(host, real))
        strcpy(host, real);
    struct stat st;
    if (ovnfs_impl_fstatat(AT_FDCWD, abs, &st, 0) < 0)
        return -1;
    if (!S_ISREG(st.st_mode))
        return ovnfs_fail(EACCES);
    if ((st.st_mode & (S_ISUID | S_ISGID)))
        return ovnfs_fail(EPERM);
    if (ovnfs_impl_faccessat(AT_FDCWD, abs, X_OK, 0) < 0)
        return -1;
#ifdef __APPLE__
    if (!v && (ovnfs_sip_protected_path(host) || (st.st_flags & SF_RESTRICTED)))
        return ovnfs_fail(EPERM);
#else
    if (check_exec_caps(abs, -1) < 0)
        return -1;
#endif
    char head[513];
    int n = read_head(abs, head);
    if (n < 0)
        return -1;
    if (n >= 2 && head[0] == '#' && head[1] == '!') {
        if (v && ovnfs_absolute(rel, abs) < 0)
            return -1;
        return shebang(im, pwd, head, n, abs, argv);
    }
    if (fallback && n > 0 && !memchr(head, 0, (size_t)n))
        return script(im, pwd, "sh", NULL, abs, argv);
    if (v && ovnfs_shm_ctrl_materialize_exec(rel, host) < 0)
        return -1;
    im->argv = argv;
    (void)interpreter;
    return ovnfs_sip_make_injectable(host, im->executable);
}

/* Preserve only hook-owned environment keys. Keep caller-supplied environment
 * entries (including other preload libraries) by reference for the syscall. */
typedef struct {
    char **all;
    char *owned[12];
    size_t n;
} Env;
#ifdef __APPLE__
#define PRELOAD "DYLD_INSERT_LIBRARIES"
#else
#define PRELOAD "LD_PRELOAD"
#endif
static const char *const keys[] = {"OVNFS_HOOK_LIB",       "OVNFS_HOOK_SOCK",
                                   "OVNFS_HOOK_MOUNT",     "OVNFS_HOOK_ROOT",
                                   "OVNFS_HOOK_EMPTY_DIR", "OVNFS_HOOK_DEBUG",
                                   "OVNFS_HOOK_CWD",       "OVNFS_HOOK_INHERIT",
                                   "OVNFS_HOOK_FDS",       PRELOAD};
static void free_env(Env *env) {
    for (size_t i = 0; i < env->n; i++)
        free(env->owned[i]);
    free(env->all);
}
static int environment(Env *env, char *const src[], const char *cwd, const uint8_t *token,
                       const char *fds) {
    size_t total = 0;
    if (src)
        while (src[total])
            total++;
    env->all = calloc(total + 13, sizeof(char *));
    if (!env->all)
        return -1;
    size_t n = 0;
    const char *preload = NULL;
    for (size_t i = 0; i < total; i++) {
        size_t k = strcspn(src[i], "=");
        bool owned = false;
        for (size_t j = 0; j < sizeof(keys) / sizeof(*keys); j++)
            if (k == strlen(keys[j]) && !memcmp(src[i], keys[j], k) && src[i][k] == '=') {
                if (!strcmp(keys[j], PRELOAD))
                    preload = src[i] + k + 1;
                owned = true;
                break;
            }
        if (!owned)
            env->all[n++] = src[i];
    }
    static const char digits[] = "0123456789abcdef";
    char hex[33] = {0};
    if (token)
        for (int i = 0; i < 16; i++) {
            hex[2 * i] = digits[token[i] >> 4];
            hex[2 * i + 1] = digits[token[i] & 15];
        }
    if (!preload)
        preload = getenv(PRELOAD);
    bool present = false;
    size_t len = strlen(g_ovnfs_lib);
    for (const char *p = preload; p && *p;) {
        size_t k = strcspn(p, ": ");
        if (len == k && !memcmp(p, g_ovnfs_lib, k)) {
            present = true;
            break;
        }
        p += k;
        if (*p)
            p++;
    }
    const char *values[] = {g_ovnfs_lib,
                            g_ovnfs_sock,
                            g_ovnfs_mount,
                            g_ovnfs_root,
                            g_ovnfs_empty_dir,
                            getenv("OVNFS_HOOK_DEBUG"),
                            cwd,
                            token ? hex : NULL,
                            token ? fds : NULL,
                            present ? preload : g_ovnfs_lib};
    for (size_t j = 0; j < sizeof(keys) / sizeof(*keys); j++) {
        const char *v = values[j];
        if (!v || !*v)
            continue;
        char *s = NULL;
        if (!strcmp(keys[j], PRELOAD) && !present && preload && *preload) {
            if (asprintf(&s, "%s=%s:%s", PRELOAD, g_ovnfs_lib, preload) < 0)
                return -1;
        } else if (asprintf(&s, "%s=%s", keys[j], v) < 0)
            return -1;
        env->all[n++] = s;
        env->owned[env->n++] = s;
    }
    return 0;
}

/* File actions are opaque. Preserve the native object for unhooked calls and a
 * parallel ordered description for calls that need virtual opens/chdirs. */
typedef posix_spawn_file_actions_t Actions;
enum Op { OPEN, DUP, CLOSE, CD, FCD, INHERIT, CLOSEFROM, TCGROUP };
typedef struct Action {
    struct Action *next;
    enum Op op;
    int fd, to, flags;
    mode_t mode;
    char path[];
} Action;
typedef struct Shadow {
    struct Shadow *next;
    Actions *key;
    Action *first, **tail;
} Shadow;
static Shadow *shadows;
static pthread_mutex_t actions_lock = PTHREAD_MUTEX_INITIALIZER;
/* Freeze the ordered file-action lists before copying the address space. */
void ovnfs_exec_fork_prepare(void) {
    pthread_mutex_lock(&actions_lock);
}
void ovnfs_exec_fork_parent(void) {
    pthread_mutex_unlock(&actions_lock);
}
void ovnfs_exec_reinit_after_fork(void) {
    actions_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
}
static Shadow **shadow(Actions *key) {
    Shadow **s = &shadows;
    while (*s && (*s)->key != key)
        s = &(*s)->next;
    return s;
}
int ovnfs_hook_posix_spawn_file_actions_init(Actions *a) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(posix_spawn_file_actions_init)(a);
    Shadow *s = calloc(1, sizeof(*s));
    if (!s)
        return ENOMEM;
    int err = OVNFS_NEXT(posix_spawn_file_actions_init)(a);
    if (err) {
        free(s);
        return err;
    }
    s->key = a;
    s->tail = &s->first;
    pthread_mutex_lock(&actions_lock);
    s->next = shadows;
    shadows = s;
    pthread_mutex_unlock(&actions_lock);
    return 0;
}
int ovnfs_hook_posix_spawn_file_actions_destroy(Actions *a) {
    pthread_mutex_lock(&actions_lock);
    Shadow **p = shadow(a), *s = *p;
    if (s)
        *p = s->next;
    pthread_mutex_unlock(&actions_lock);
    if (s) {
        while (s->first) {
            Action *op = s->first;
            s->first = op->next;
            free(op);
        }
        free(s);
    }
    return OVNFS_NEXT(posix_spawn_file_actions_destroy)(a);
}
static int native_action(Actions *a, const Action *op, const char *path) {
    switch (op->op) {
    case OPEN:
        return OVNFS_NEXT(posix_spawn_file_actions_addopen)(a, op->fd, path, op->flags, op->mode);
    case DUP:
        return OVNFS_NEXT(posix_spawn_file_actions_adddup2)(a, op->fd, op->to);
    case CLOSE:
        return OVNFS_NEXT(posix_spawn_file_actions_addclose)(a, op->fd);
#ifdef __APPLE__
    case CD:
        return posix_spawn_file_actions_addchdir(a, path);
    case FCD:
        return posix_spawn_file_actions_addfchdir(a, op->fd);
    case INHERIT:
        return posix_spawn_file_actions_addinherit_np(a, op->fd);
#else
    case CD: {
        int (*fn)(Actions *, const char *) =
            (int (*)(Actions *, const char *))dlsym(RTLD_NEXT, "posix_spawn_file_actions_addchdir_np");
        return fn ? fn(a, path) : ENOTSUP;
    }
    case FCD: {
        int (*fn)(Actions *, int) =
            (int (*)(Actions *, int))dlsym(RTLD_NEXT, "posix_spawn_file_actions_addfchdir_np");
        return fn ? fn(a, op->fd) : ENOTSUP;
    }
#if __GLIBC_PREREQ(2, 34)
    case CLOSEFROM:
        return OVNFS_NEXT(posix_spawn_file_actions_addclosefrom_np)(a, op->fd);
#endif
#if __GLIBC_PREREQ(2, 35)
    case TCGROUP:
        return OVNFS_NEXT(posix_spawn_file_actions_addtcsetpgrp_np)(a, op->fd);
#endif
#endif
    default:
        return ENOTSUP;
    }
}
static int add(Actions *a, enum Op op, int fd, int to, const char *path, int flags, mode_t mode) {
    Action data = {.op = op, .fd = fd, .to = to, .flags = flags, .mode = mode};
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return native_action(a, &data, path);
    size_t len = path ? strlen(path) : 0;
    Action *node = malloc(sizeof(*node) + len + 1);
    if (!node)
        return ENOMEM;
    *node = data;
    if (path)
        memcpy(node->path, path, len + 1);
    else
        node->path[0] = 0;
    pthread_mutex_lock(&actions_lock);
    Shadow *s = *shadow(a);
    int err = s ? native_action(a, node, path) : EINVAL;
    if (!err) {
        *s->tail = node;
        s->tail = &node->next;
    }
    pthread_mutex_unlock(&actions_lock);
    if (err)
        free(node);
    return err;
}
int ovnfs_hook_posix_spawn_file_actions_addopen(Actions *a, int fd, const char *path, int flags,
                                                mode_t mode) {
    return add(a, OPEN, fd, -1, path, flags, mode);
}
int ovnfs_hook_posix_spawn_file_actions_adddup2(Actions *a, int fd, int to) {
    return add(a, DUP, fd, to, NULL, 0, 0);
}
int ovnfs_hook_posix_spawn_file_actions_addclose(Actions *a, int fd) {
    return add(a, CLOSE, fd, -1, NULL, 0, 0);
}
int ovnfs_hook_posix_spawn_file_actions_addchdir(Actions *a, const char *path) {
    return add(a, CD, -1, -1, path, 0, 0);
}
int ovnfs_hook_posix_spawn_file_actions_addchdir_np(Actions *a, const char *path) {
    return add(a, CD, -1, -1, path, 0, 0);
}
int ovnfs_hook_posix_spawn_file_actions_addfchdir(Actions *a, int fd) {
    return add(a, FCD, fd, -1, NULL, 0, 0);
}
int ovnfs_hook_posix_spawn_file_actions_addfchdir_np(Actions *a, int fd) {
    return add(a, FCD, fd, -1, NULL, 0, 0);
}
#ifdef __APPLE__
int ovnfs_hook_posix_spawn_file_actions_addinherit_np(Actions *a, int fd) {
    return add(a, INHERIT, fd, -1, NULL, 0, 0);
}
#else
#if __GLIBC_PREREQ(2, 34)
int ovnfs_hook_posix_spawn_file_actions_addclosefrom_np(Actions *a, int fd) {
    return add(a, CLOSEFROM, fd, -1, NULL, 0, 0);
}
#endif
#if __GLIBC_PREREQ(2, 35)
int ovnfs_hook_posix_spawn_file_actions_addtcsetpgrp_np(Actions *a, int fd) {
    return add(a, TCGROUP, fd, -1, NULL, 0, 0);
}
#endif
#endif

/* Child descriptors record their parent origin. Temporary high descriptors can
 * never shadow a source or destination mentioned in the original actions. */
typedef struct {
    int fd, source;
    bool keep;
    const char *host;
} Slot;
typedef struct Temp {
    struct Temp *next;
    int fd;
    char path[];
} Temp;
typedef struct {
    Slot *slots;
    size_t n, cap;
    Temp *temps;
    Actions real;
    bool initialized;
    char cwd[PATH_MAX];
    bool virt;
} Simulation;
static Slot *slot(Simulation *s, int fd) {
    for (size_t i = 0; i < s->n; i++)
        if (s->slots[i].fd == fd)
            return &s->slots[i];
    if (s->n == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 32;
        void *p = realloc(s->slots, cap * sizeof(*s->slots));
        if (!p)
            return NULL;
        s->slots = p;
        s->cap = cap;
    }
    Slot *r = &s->slots[s->n++];
    *r = (Slot){fd, fd, false, NULL};
    return r;
}
static int temp(Simulation *s, int fd, const char *p) {
    size_t n = p ? strlen(p) : 0;
    Temp *t = malloc(sizeof(*t) + n + 1);
    if (!t)
        return -1;
    t->next = s->temps;
    t->fd = fd;
    if (p)
        memcpy(t->path, p, n + 1);
    else
        t->path[0] = 0;
    s->temps = t;
    return 0;
}
static void free_sim(Simulation *s) {
    if (s->initialized)
        OVNFS_NEXT(posix_spawn_file_actions_destroy)(&s->real);
    while (s->temps) {
        Temp *t = s->temps;
        s->temps = t->next;
        if (t->fd >= 0)
            ovnfs_impl_close(t->fd);
        free(t);
    }
    free(s->slots);
}
static int real_fd_path(int fd, char out[PATH_MAX]) {
#ifdef __APPLE__
    return OVNFS_REAL(fcntl)(fd, F_GETPATH, out);
#else
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
    ssize_t n = OVNFS_REAL(readlinkat)(AT_FDCWD, proc, out, PATH_MAX);
    if (n < 0)
        return -1;
    if (n == PATH_MAX)
        return ovnfs_fail(ENAMETOOLONG);
    out[n] = 0;
    return 0;
#endif
}
static int replay(Simulation *s, Action *list, const char *snapshot, bool cloexec_default) {
    int err = OVNFS_NEXT(posix_spawn_file_actions_init)(&s->real);
    if (err)
        return err;
    s->initialized = true;
    for (const char *p = snapshot; p && *p;) {
        int fd = (int)strtol(p, NULL, 10);
        Slot *r = slot(s, fd);
        if (!r)
            return ENOMEM;
        r->keep = !cloexec_default && !(ovnfs_fd_get_flags(fd) & FD_CLOEXEC);
        p = strchr(p, ';');
        if (p)
            p++;
    }
    int high = 3;
    for (Action *a = list; a; a = a->next) {
        int f = a->fd > a->to ? a->fd : a->to;
        if (f == INT_MAX)
            return EMFILE;
        if (high <= f)
            high = f + 1;
    }
    for (Action *a = list; a; a = a->next) {
        char absolute[PATH_MAX], rel[PATH_MAX], host[PATH_MAX];
        const char *path = a->path;
        Action updated = *a;
        Slot *r = a->fd >= 0 ? slot(s, a->fd) : NULL;
        if (a->fd >= 0 && !r)
            return ENOMEM;
        switch (a->op) {
        case OPEN:
        case CD: {
            if (under(s->cwd, a->path, absolute) < 0)
                return errno;
            int v = ovnfs_resolve_path(AT_FDCWD, absolute, a->op == CD || !(a->flags & O_NOFOLLOW), rel,
                                       host);
            if (v < 0)
                return errno;
            if (a->op == CD) {
                struct stat st;
                if (ovnfs_impl_fstatat(AT_FDCWD, absolute, &st, 0) < 0)
                    return errno;
                if (!S_ISDIR(st.st_mode))
                    return ENOTDIR;
                s->virt = v != 0;
                if (v) {
                    if (ovnfs_absolute(rel, s->cwd) < 0)
                        return errno;
                    path = g_ovnfs_empty_dir;
                } else {
                    if (!OVNFS_REAL(realpath)(host, s->cwd))
                        return errno;
                    path = s->cwd;
                }
            } else if (v) {
                int fd = ovnfs_impl_openat(AT_FDCWD, absolute, a->flags | O_CLOEXEC, a->mode);
                if (fd < 0)
                    return errno;
                int safe = ovnfs_impl_fcntl(fd, F_DUPFD_CLOEXEC, high, true);
                err = errno;
                ovnfs_impl_close(fd);
                if (safe < 0)
                    return err;
                if (temp(s, safe, NULL) < 0) {
                    ovnfs_impl_close(safe);
                    return ENOMEM;
                }
                r->host = NULL;
                r->source = safe;
                r->keep = !(a->flags & O_CLOEXEC);
                /* A virtual fd needs a kernel reservation, not the parent's
                 * /dev/null OFD. Opening it here also preserves O_CLOEXEC and
                 * works after addclosefrom_np has removed the high temp fd. */
                updated.op = OPEN;
                updated.flags = O_RDONLY | (a->flags & O_CLOEXEC);
                updated.mode = 0;
                path = "/dev/null";
            } else {
                if (temp(s, -1, host) < 0)
                    return ENOMEM;
                path = s->temps->path;
                r->host = path;
                r->source = -1;
                r->keep = false;
            }
            break;
        }
        case DUP: {
            Slot src = *r;
            Slot *dest = slot(s, a->to);
            if (!dest)
                return ENOMEM;
            *dest = src;
            dest->fd = a->to;
            dest->keep = true;
            break;
        }
        case CLOSE:
            r->source = -1;
            r->host = NULL;
            r->keep = false;
            break;
        case CLOSEFROM:
            for (size_t i = 0; i < s->n; i++)
                if (s->slots[i].fd >= a->fd) {
                    s->slots[i].source = -1;
                    s->slots[i].host = NULL;
                    s->slots[i].keep = false;
                }
            break;
        case INHERIT:
            r->keep = true;
            break;
        case FCD: {
            OfdHandle *o = r->source >= 0 ? ovnfs_fd_acquire(r->source) : NULL;
            if (o) {
                err = o->kind == 2 ? (ovnfs_absolute(o->path, s->cwd) < 0 ? errno : 0) : ENOTDIR;
                ovnfs_ofd_release(o);
                if (err)
                    return err;
                updated.op = CD;
                path = g_ovnfs_empty_dir;
                s->virt = true;
            } else {
                if (r->host) {
                    if (!OVNFS_REAL(realpath)(r->host, s->cwd))
                        return errno;
                } else if (real_fd_path(r->source, s->cwd) < 0)
                    return errno;
                s->virt = false;
            }
            break;
        }
        case TCGROUP:
            break;
        }
        err = native_action(&s->real, &updated, path);
        if (err)
            return err;
    }
    return 0;
}
static int serialize(Simulation *s, char **text, uint64_t **ids, uint32_t *count) {
    static const char hex[] = "0123456789abcdef";
    size_t n = 0, cap = 0;
    free(*text);
    free(*ids);
    *text = NULL;
    *ids = NULL;
    *count = 0;
    if (!s->n)
        return 0;
    *ids = malloc(s->n * sizeof(**ids));
    if (!*ids)
        return -1;
    for (size_t i = 0; i < s->n; i++) {
        Slot *r = &s->slots[i];
        if (!r->keep || r->source < 0)
            continue;
        OfdHandle *o = ovnfs_fd_acquire(r->source);
        if (!o)
            continue;
        size_t need = n + 2 * o->path_len + 96;
        if (need > cap) {
            cap = cap * 2 > need ? cap * 2 : need;
            void *p = realloc(*text, cap);
            if (!p) {
                ovnfs_ofd_release(o);
                return -1;
            }
            *text = p;
        }
        n += (size_t)snprintf(*text + n, cap - n, "%s%d:%" PRIu64 ":%u:%u:%u:", n ? ";" : "", r->fd,
                              o->ofd_id, (uint32_t)o->open_flags, o->kind, o->checkout_slot);
        for (unsigned j = 0; j < o->path_len; j++) {
            unsigned char c = (unsigned char)o->path[j];
            (*text)[n++] = hex[c >> 4];
            (*text)[n++] = hex[c & 15];
        }
        (*text)[n] = 0;
        uint32_t j = 0;
        while (j < *count && (*ids)[j] != o->ofd_id)
            j++;
        if (j == *count)
            (*ids)[(*count)++] = o->ofd_id;
        ovnfs_ofd_release(o);
    }
    return 0;
}
static int launch(pid_t *pid, bool spawn, const Actions *actions, const posix_spawnattr_t *attrs,
                  const char *path, const char *search, bool bypath, int execfd, char *const argv[],
                  char *const envp[]) {
    Simulation s = {0};
    Image im = {0};
    Env env = {0};
    char *fds = NULL;
    uint64_t *ids = NULL;
    uint32_t n = 0;
    uint8_t token[16];
    bool retained = false, cloexec_default = false;
    int err = 0;
    bool locked = actions != NULL;
    if (locked)
        pthread_mutex_lock(&actions_lock);
    ovnfs_fd_freeze_table();
    ovnfs_cwd_freeze();
    ovnfs_shm_drain_all();
    ovnfs_fd_mark_all_shared();
    if (ovnfs_cwd_get(s.cwd, &s.virt) < 0 || ovnfs_fd_snapshot_surviving(!actions, &fds, &ids, &n) < 0) {
        err = errno;
        goto done;
    }
#ifdef __APPLE__
    if (spawn && attrs) {
        short flags = 0;
        err = posix_spawnattr_getflags(attrs, &flags);
        if (err)
            goto done;
        cloexec_default = (flags & POSIX_SPAWN_CLOEXEC_DEFAULT) != 0;
    }
#endif
    if (actions || cloexec_default) {
        Shadow *sh = actions ? *shadow((Actions *)actions) : NULL;
        if (actions && !sh)
            err = ENOTSUP;
        else
            err = replay(&s, sh ? sh->first : NULL, fds, cloexec_default);
        if (locked) {
            pthread_mutex_unlock(&actions_lock);
            locked = false;
        }
        if (err)
            goto done;
        ovnfs_fd_mark_all_shared();
        if (serialize(&s, &fds, &ids, &n) < 0) {
            err = errno;
            goto done;
        }
    }
    if (execfd < 0) {
        if ((bypath ? image_path(&im, s.cwd, search, path, argv, false, !spawn)
                    : image_at(&im, s.cwd, path, argv, false, false)) < 0) {
            err = errno;
            goto done;
        }
    }
#ifndef __APPLE__
    else {
        struct stat st;
        char head[513];
        if (OVNFS_REAL(fstat)(execfd, &st) < 0) {
            err = errno;
            goto done;
        }
        if (!S_ISREG(st.st_mode) || (st.st_mode & (S_ISUID | S_ISGID))) {
            err = EPERM;
            goto done;
        }
        char procfd[64];
        snprintf(procfd, sizeof(procfd), "/proc/self/fd/%d", execfd);
        if (OVNFS_REAL(faccessat)(AT_FDCWD, procfd, X_OK, AT_EACCESS) < 0) {
            err = errno;
            goto done;
        }
        ssize_t got = OVNFS_REAL(pread)(execfd, head, 512, 0);
        if (got < 0) {
            err = errno;
            goto done;
        }
        head[got] = 0;
        if (got >= 2 && head[0] == '#' && head[1] == '!') {
            if (check_exec_caps(NULL, execfd) < 0) {
                err = errno;
                goto done;
            }
            if (shebang(&im, s.cwd, head, (int)got, path, argv) < 0) {
                err = errno;
                goto done;
            }
            execfd = -1;
        } else {
            if (ovnfs_exec_fd_eligible(execfd) < 0) {
                err = errno;
                goto done;
            }
            im.argv = argv;
        }
    }
#endif
    if (n) {
        if (ovnfs_shm_ctrl_fork_retain(ids, n, token) < 0) {
            err = errno;
            goto done;
        }
        retained = true;
    }
    if (environment(&env, envp, s.virt ? s.cwd : NULL, retained ? token : NULL, fds) < 0) {
        err = errno;
        goto done;
    }
    if (spawn)
        err = OVNFS_NEXT(posix_spawn)(pid, im.executable, s.initialized ? &s.real : actions, attrs,
                                      im.argv, env.all);
#ifndef __APPLE__
    else if (execfd >= 0) {
        OVNFS_NEXT(fexecve)(execfd, im.argv, env.all);
        err = errno;
    }
#endif
    else {
        OVNFS_NEXT(execve)(im.executable, im.argv, env.all);
        err = errno;
    }
done:
    if (err && retained)
        (void)ovnfs_shm_ctrl_exec_cancel(token);
    free_env(&env);
    free_image(&im);
    free_sim(&s);
    free(fds);
    free(ids);
    ovnfs_cwd_thaw();
    ovnfs_fd_thaw_table();
    if (locked)
        pthread_mutex_unlock(&actions_lock);
    if (spawn)
        return err;
    errno = err;
    return -1;
}
int ovnfs_hook_execve(const char *p, char *const a[], char *const env[]) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(execve)(p, a, env);
    return launch(NULL, false, NULL, NULL, p, NULL, false, -1, a, env);
}
int ovnfs_hook_execv(const char *p, char *const a[]) {
    return ovnfs_hook_execve(p, a, PROCESS_ENV);
}
static int exec_search(const char *p, const char *path, char *const a[], char *const env[]) {
    return launch(NULL, false, NULL, NULL, p, path, true, -1, a, env);
}
int ovnfs_hook_execvp(const char *p, char *const a[]) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(execvp)(p, a);
    return exec_search(p, getenv("PATH"), a, PROCESS_ENV);
}
#ifdef __APPLE__
int ovnfs_hook_execvP(const char *p, const char *search, char *const a[]) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return execvP(p, search, a);
    return exec_search(p, search, a, PROCESS_ENV);
}
#else
int ovnfs_hook_execvpe(const char *p, char *const a[], char *const env[]) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(execvpe)(p, a, env);
    return exec_search(p, getenv("PATH"), a, env);
}
/* Use the opened inode for eligibility and execution; a replacement at its old
 * name must never become the image. Only scripts need a name for the interpreter. */
static int exec_by_fd(int fd, const char *scriptname, bool fd_script, char *const a[],
                      char *const env[]) {
    char path[PATH_MAX];
    struct stat st;
    if (ovnfs_impl_fstat(fd, &st) < 0)
        return -1;
    if (S_ISLNK(st.st_mode))
        return ovnfs_fail(ELOOP);
    if (!S_ISREG(st.st_mode))
        return ovnfs_fail(EACCES);
    if (st.st_mode & (S_ISUID | S_ISGID))
        return ovnfs_fail(EPERM);
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (o) {
        int rc = check_exec_caps(NULL, fd);
        if (!rc)
            rc = ovnfs_shm_ctrl_materialize_ofd(o, path);
        ovnfs_ofd_release(o);
        if (rc < 0)
            return -1;
    } else {
        snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    }
    if (fd_script) {
        int flags = OVNFS_REAL(fcntl)(fd, F_GETFD);
        if (flags < 0)
            return -1;
        if (!(flags & FD_CLOEXEC))
            scriptname = path;
    }
    int image = OVNFS_REAL(open)(path, O_RDONLY | O_CLOEXEC);
    if (image < 0)
        return -1;
    int rc = launch(NULL, false, NULL, NULL, scriptname, NULL, false, image, a, env);
    int e = errno;
    OVNFS_REAL(close)(image);
    errno = e;
    return rc;
}
int ovnfs_hook_fexecve(int fd, char *const a[], char *const env[]) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(fexecve)(fd, a, env);
    return exec_by_fd(fd, NULL, true, a, env);
}
int ovnfs_hook_execveat(int dirfd, const char *p, char *const a[], char *const env[], int flags) {
    /* The kernel entry point predates glibc's optional wrapper. Do not add a
     * GLIBC_2.34 import just to forward calls when interposition is inactive. */
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return (int)syscall(SYS_execveat, dirfd, p, a, env, flags);
    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW))
        return ovnfs_fail(EINVAL);
    if (!p)
        return ovnfs_fail(EFAULT);
    if (!*p) {
        if (!(flags & AT_EMPTY_PATH))
            return ovnfs_fail(ENOENT);
        if (dirfd == AT_FDCWD)
            return ovnfs_fail(EACCES);
        return exec_by_fd(dirfd, NULL, true, a, env);
    }
    int fd = ovnfs_impl_openat(dirfd, p,
                               O_PATH | O_CLOEXEC | ((flags & AT_SYMLINK_NOFOLLOW) ? O_NOFOLLOW : 0), 0);
    if (fd < 0)
        return -1;
    const char *scriptname = p;
    char name[PATH_MAX];
    if (*p != '/' && dirfd != AT_FDCWD) {
        /* Linux names a dirfd-relative script /dev/fd/<dirfd>/<path>. A
         * close-on-exec dirfd won't be available to its interpreter. */
        int fdflags = OVNFS_REAL(fcntl)(dirfd, F_GETFD);
        if (fdflags < 0)
            goto fail;
        if (fdflags & FD_CLOEXEC)
            scriptname = NULL;
        else {
            OfdHandle *dir = ovnfs_fd_acquire(dirfd);
            if (dir) {
                char rel[PATH_MAX], base[PATH_MAX];
                int r = ovnfs_ofd_path(dir, rel);
                ovnfs_ofd_release(dir);
                if (r < 0 || ovnfs_absolute(rel, base) < 0 || under(base, p, name) < 0)
                    goto fail;
            } else if (snprintf(name, sizeof(name), "/dev/fd/%d/%s", dirfd, p) >= (int)sizeof(name)) {
                errno = ENAMETOOLONG;
                goto fail;
            }
            scriptname = name;
        }
    }
    exec_by_fd(fd, scriptname, false, a, env);
fail:
    {
        int e = errno;
        ovnfs_impl_close(fd);
        errno = e;
        return -1;
    }
}
#endif
static int list_exec(const char *path, const char *arg, va_list args, bool search, bool env) {
    va_list scan;
    va_copy(scan, args);
    size_t n = arg ? 1 : 0;
    if (arg)
        while (va_arg(scan, const char *))
            n++;
    va_end(scan);
    char **argv = calloc(n + 1, sizeof(char *));
    if (!argv)
        return -1;
    if (n) {
        argv[0] = (char *)arg;
        for (size_t i = 1; i < n; i++)
            argv[i] = va_arg(args, char *);
        (void)va_arg(args, char *);
    }
    char *const *envp = env ? va_arg(args, char *const *) : PROCESS_ENV;
    int rc = search ? ovnfs_hook_execvp(path, argv) : ovnfs_hook_execve(path, argv, envp);
    int e = errno;
    free(argv);
    errno = e;
    return rc;
}
int ovnfs_hook_execl(const char *p, const char *arg, ...) {
    va_list ap;
    va_start(ap, arg);
    int rc = list_exec(p, arg, ap, false, false);
    va_end(ap);
    return rc;
}
int ovnfs_hook_execle(const char *p, const char *arg, ...) {
    va_list ap;
    va_start(ap, arg);
    int rc = list_exec(p, arg, ap, false, true);
    va_end(ap);
    return rc;
}
int ovnfs_hook_execlp(const char *p, const char *arg, ...) {
    va_list ap;
    va_start(ap, arg);
    int rc = list_exec(p, arg, ap, true, false);
    va_end(ap);
    return rc;
}
int ovnfs_hook_posix_spawn(pid_t *pid, const char *p, const Actions *a, const posix_spawnattr_t *attr,
                           char *const argv[], char *const env[]) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(posix_spawn)(pid, p, a, attr, argv, env);
    return launch(pid, true, a, attr, p, NULL, false, -1, argv, env);
}
int ovnfs_hook_posix_spawnp(pid_t *pid, const char *p, const Actions *a, const posix_spawnattr_t *attr,
                            char *const argv[], char *const env[]) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(posix_spawnp)(pid, p, a, attr, argv, env);
    return launch(pid, true, a, attr, p, getenv("PATH"), true, -1, argv, env);
}
