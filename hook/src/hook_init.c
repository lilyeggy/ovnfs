#include "hook_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

volatile int g_ovnfs_active;
_Thread_local int g_ovnfs_in_hook;
char g_ovnfs_mount[PATH_MAX], g_ovnfs_mount_real[PATH_MAX], g_ovnfs_root[PATH_MAX];
char g_ovnfs_sock[PATH_MAX], g_ovnfs_empty_dir[PATH_MAX], g_ovnfs_lib[PATH_MAX];
size_t g_ovnfs_mount_len, g_ovnfs_mount_real_len, g_ovnfs_root_len;
int g_ovnfs_sentinel_fd = -1, g_ovnfs_debug;
static _Thread_local uint8_t fork_token[16];
static _Thread_local int fork_state;
extern void hook_init_real_libc(void);
extern bool ovnfs_mmap_fork_prepare(void);
extern void ovnfs_mmap_fork_parent(void);
extern void ovnfs_exec_fork_prepare(void);
extern void ovnfs_exec_fork_parent(void);

static _Noreturn void invalid_configuration(void) {
    static const char message[] = "ovnfs hook: invalid configuration or descriptor inheritance\n";
    (void)OVNFS_REAL(write)(2, message, sizeof(message) - 1);
    OVNFS_REAL(_exit)(126);
    __builtin_unreachable();
}

static size_t env_path(const char *key, char dst[PATH_MAX]) {
    const char *s = getenv(key);
    size_t n = s ? strlen(s) : 0;
    if (n >= PATH_MAX)
        invalid_configuration();
    if (n)
        memcpy(dst, s, n + 1);
    while (n > 1 && dst[n - 1] == '/')
        dst[--n] = 0;
    return n;
}

static int digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void unhex(const char *s, size_t n, unsigned char *out) {
    if (n % 2)
        invalid_configuration();
    for (size_t i = 0; i < n; i += 2) {
        int a = digit(s[i]), b = digit(s[i + 1]);
        if (a < 0 || b < 0)
            invalid_configuration();
        *out++ = (unsigned char)((a << 4) | b);
    }
}

static uint64_t field(const char **s, uint64_t max) {
    char *end;
    errno = 0;
    if (**s < '0' || **s > '9')
        invalid_configuration();
    uint64_t v = strtoull(*s, &end, 10);
    if (errno || *end != ':' || v > max)
        invalid_configuration();
    *s = end + 1;
    return v;
}

static void restore(const char *s) {
    struct adopted {
        uint64_t id;
        int fd;
    } *seen = NULL;
    size_t used = 0, cap = 0;
    while (*s) {
        int fd = (int)field(&s, INT_MAX);
        uint64_t id = field(&s, UINT64_MAX);
        uint32_t flags = (uint32_t)field(&s, UINT32_MAX), kind = (uint32_t)field(&s, 3),
                 slot = (uint32_t)field(&s, 4095);
        size_t n = strcspn(s, ";");
        char path[PATH_MAX];
        if (!id || !kind || n / 2 >= sizeof(path))
            invalid_configuration();
        unhex(s, n, (unsigned char *)path);
        if (memchr(path, 0, n / 2))
            invalid_configuration();
        path[n / 2] = 0;
        int fdflags = OVNFS_REAL(fcntl)(fd, F_GETFD);
        if (fdflags < 0)
            invalid_configuration();
        size_t i = 0;
        while (i < used && seen[i].id != id)
            i++;
        if (i < used) {
            if (ovnfs_fd_dup_slot(seen[i].fd, fd, (uint32_t)fdflags) < 0)
                invalid_configuration();
        } else {
            if (used == cap) {
                cap = cap ? cap * 2 : 16;
                void *p = realloc(seen, cap * sizeof(*seen));
                if (!p)
                    invalid_configuration();
                seen = p;
            }
            OfdHandle *o = ovnfs_ofd_new(id, 0, kind, slot, flags, path);
            if (!o)
                invalid_configuration();
            o->offset_shared = 1;
            if (ovnfs_fd_install(fd, o, (uint32_t)fdflags) < 0)
                invalid_configuration();
            OvnfsAttr attr;
            if (ovnfs_impl_fstat_attr(fd, &attr) < 0)
                invalid_configuration();
            o->node_id = attr.ino;
            ovnfs_ofd_release(o);
            seen[used++] = (struct adopted){id, fd};
        }
        s += n;
        if (*s)
            s++;
    }
    free(seen);
}

static void prepare(void) {
    if (!g_ovnfs_active)
        return;
    int saved = errno;
    ++g_ovnfs_in_hook;
    ovnfs_exec_fork_prepare();
    ovnfs_fd_freeze_table();
    ovnfs_cwd_freeze();
    ovnfs_shm_drain_all();
    ovnfs_fd_mark_all_shared();
    int fds = ovnfs_fd_shared_state();
    bool mapped = ovnfs_mmap_fork_prepare();
    fork_state = fds < 0 ? -1 : 0;
    if (!fork_state && (fds || mapped))
        fork_state = ovnfs_shm_ctrl_fork_retain(NULL, 0, fork_token) < 0 ? -1 : 1;
    ovnfs_shm_fork_prepare();
    --g_ovnfs_in_hook;
    errno = saved;
}

static void parent_after_fork(void) {
    if (g_ovnfs_active) {
        ovnfs_shm_fork_parent();
        ovnfs_mmap_fork_parent();
        ovnfs_cwd_thaw();
        ovnfs_fd_thaw_table();
        ovnfs_exec_fork_parent();
    }
}
static void child(void) {
    if (!g_ovnfs_active)
        return;
    if (fork_state < 0)
        invalid_configuration();
    g_ovnfs_in_hook = 1;
    ovnfs_fd_reinit_locks_after_fork();
    ovnfs_stdio_reinit_after_fork();
    ovnfs_mmap_reinit_after_fork();
    ovnfs_exec_reinit_after_fork();
    ovnfs_shm_reset_after_fork();
    /* A child may use an inherited mapping without ever calling the hook.
     * Claim its leases before returning to application code, not on first I/O. */
    if (fork_state && ovnfs_shm_attach_inherit(fork_token) < 0)
        invalid_configuration();
    fork_state = 0;
    g_ovnfs_in_hook = 0;
}

/* Fork transfers shared open descriptions, cancelling the reservation on failure. */
pid_t ovnfs_hook_fork(void) {
    pid_t p = OVNFS_NEXT(fork)();
    if (p < 0 && fork_state == 1) {
        int e = errno;
        (void)ovnfs_shm_ctrl_exec_cancel(fork_token);
        errno = e;
    }
    fork_state = 0;
    return p;
}

__attribute__((constructor(101))) static void initialize(void) {
    ++g_ovnfs_in_hook;
    hook_init_real_libc();
    g_ovnfs_mount_len = env_path("OVNFS_HOOK_MOUNT", g_ovnfs_mount);
    if (!g_ovnfs_mount_len) {
        --g_ovnfs_in_hook;
        return;
    }
    if (g_ovnfs_mount[0] != '/' || !env_path("OVNFS_HOOK_SOCK", g_ovnfs_sock) ||
        !env_path("OVNFS_HOOK_EMPTY_DIR", g_ovnfs_empty_dir) || !env_path("OVNFS_HOOK_LIB", g_ovnfs_lib))
        invalid_configuration();
    g_ovnfs_root_len = env_path("OVNFS_HOOK_ROOT", g_ovnfs_root);
    const char *debug = getenv("OVNFS_HOOK_DEBUG");
    if (debug && *debug) {
        if (debug[0] < '0' || debug[0] > '2' || debug[1])
            invalid_configuration();
        g_ovnfs_debug = debug[0] - '0';
    }
    char parent[PATH_MAX];
    memcpy(parent, g_ovnfs_mount, g_ovnfs_mount_len + 1);
    char *slash = strrchr(parent, '/');
    const char *base = g_ovnfs_mount + (slash - parent) + 1;
    if (slash == parent)
        parent[1] = 0;
    else
        *slash = 0;
    if (!OVNFS_REAL(realpath)(parent, g_ovnfs_mount_real))
        invalid_configuration();
    size_t p = strlen(g_ovnfs_mount_real), n = strlen(base);
    if (p + n + 2 > PATH_MAX)
        invalid_configuration();
    if (p > 1)
        g_ovnfs_mount_real[p++] = '/';
    memcpy(g_ovnfs_mount_real + p, base, n + 1);
    g_ovnfs_mount_real_len = p + n;
    int fd = OVNFS_REAL(open)("/dev/null", O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && fd < 3) {
        int high = OVNFS_REAL(fcntl)(fd, F_DUPFD_CLOEXEC, 3);
        OVNFS_REAL(close)(fd);
        fd = high;
    }
    if (fd < 0)
        invalid_configuration();
    g_ovnfs_sentinel_fd = fd;
    ovnfs_fd_init();
    ovnfs_cache_init();
    g_ovnfs_active = 1;
    const char *cwd = getenv("OVNFS_HOOK_CWD");
    char physical[PATH_MAX];
    if (!cwd)
        cwd = OVNFS_REAL(getcwd)(physical, sizeof(physical));
    if (cwd && *cwd) {
        char rel[PATH_MAX], host[PATH_MAX];
        int v = ovnfs_classify_lexical(AT_FDCWD, cwd, rel, host);
        if (v < 0 || (v == 1 && ovnfs_cwd_set_virtual(rel) < 0))
            invalid_configuration();
    }
    const char *token = getenv("OVNFS_HOOK_INHERIT"), *fds = getenv("OVNFS_HOOK_FDS");
    if (token || fds) {
        uint8_t bytes[16];
        if (!token || strlen(token) != 32 || !fds)
            invalid_configuration();
        unhex(token, 32, bytes);
        if (ovnfs_shm_attach_inherit(bytes) < 0)
            invalid_configuration();
        restore(fds);
        ovnfs_stdio_rebind_std_streams();
        unsetenv("OVNFS_HOOK_INHERIT");
        unsetenv("OVNFS_HOOK_FDS");
    }
    if (pthread_atfork(prepare, parent_after_fork, child) != 0)
        invalid_configuration();
    --g_ovnfs_in_hook;
}

__attribute__((destructor)) static void shutdown_hook(void) {
    if (!g_ovnfs_active)
        return;
    /* Cookie writers still need a working session when libc flushes stdio at exit. */
    fflush(NULL);
    ovnfs_shm_drain_all();
    ovnfs_shm_detach_on_exit();
    g_ovnfs_active = 0;
    OVNFS_REAL(close)(g_ovnfs_sentinel_fd);
}

/* Immediate exits skip stdio flushing but must commit already accepted writes. */
_Noreturn void ovnfs_hook__exit(int status) {
    if (g_ovnfs_active)
        ovnfs_shm_drain_all();
    OVNFS_REAL(_exit)(status);
    __builtin_unreachable();
}

/* C11 immediate exit has the same transport barrier as POSIX _exit. */
_Noreturn void ovnfs_hook__Exit(int status) {
    if (g_ovnfs_active)
        ovnfs_shm_drain_all();
    OVNFS_NEXT(_Exit)(status);
    __builtin_unreachable();
}
