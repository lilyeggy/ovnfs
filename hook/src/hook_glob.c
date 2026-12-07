#include "hook_internal.h"
#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <sys/stat.h>

extern DIR *ovnfs_hook_opendir(const char *);
extern struct dirent *ovnfs_hook_readdir(DIR *);
extern int ovnfs_hook_closedir(DIR *);
static void *open_dir(const char *p) {
    return ovnfs_hook_opendir(p);
}
static struct dirent *read_dir(void *d) {
    return ovnfs_hook_readdir(d);
}
static void close_dir(void *d) {
    (void)ovnfs_hook_closedir(d);
}
static int glob_stat(const char *p, struct stat *st) {
    return ovnfs_impl_fstatat(AT_FDCWD, p, st, 0);
}
static int glob_lstat(const char *p, struct stat *st) {
    return ovnfs_impl_fstatat(AT_FDCWD, p, st, AT_SYMLINK_NOFOLLOW);
}

/* The platform matcher owns brace/tilde/escape expansion, locale ordering, limits,
 * and output memory. All path lookups, including wildcards crossing the mount
 * boundary, pass through this five-operation filesystem interface. */
static bool install(int flags, glob_t *g) {
    if (!g_ovnfs_active || g_ovnfs_in_hook || (flags & GLOB_ALTDIRFUNC))
        return false;
    g->gl_opendir = open_dir;
    g->gl_readdir = read_dir;
    g->gl_closedir = close_dir;
    g->gl_stat = glob_stat;
    g->gl_lstat = glob_lstat;
    return true;
}
int ovnfs_hook_glob(const char *pattern, int flags, int (*onerror)(const char *, int), glob_t *g) {
    bool own = install(flags, g);
    int r = OVNFS_NEXT(glob)(pattern, own ? flags | GLOB_ALTDIRFUNC : flags, onerror, g);
    if (own)
        g->gl_flags &= ~GLOB_ALTDIRFUNC;
    return r;
}
#ifdef __BLOCKS__
int ovnfs_hook_glob_b(const char *pattern, int flags, int (^onerror)(const char *, int), glob_t *g) {
    bool own = install(flags, g);
    int r = glob_b(pattern, own ? flags | GLOB_ALTDIRFUNC : flags, onerror, g);
    if (own)
        g->gl_flags &= ~GLOB_ALTDIRFUNC;
    return r;
}
#endif
void ovnfs_hook_globfree(glob_t *g) {
    OVNFS_NEXT(globfree)(g);
}
