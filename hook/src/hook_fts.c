#include "hook_internal.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <ftw.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __BLOCKS__
#include <Block.h>
#endif
extern DIR *ovnfs_hook_opendir(const char *);
extern struct dirent *ovnfs_hook_readdir(DIR *);
extern int ovnfs_hook_closedir(DIR *);
#ifdef OVNFS_NFTS
#define API(n) ovnfs_nfts_##n
#else
#define API(n) ovnfs_hook_##n
#endif

typedef int (*Order)(const FTSENT **, const FTSENT **);
typedef struct Node Node;
struct Node {
    Node *children;
    bool loaded;
    char *absolute;
    struct stat attr;
    FTSENT e; /* Inline fts_name on BSD/glibc; pointer on NFTS. */
};
typedef struct {
    FTS pub;
    Node *anchor;
    int saved_cwd;
    bool done;
    Order cmp;
#ifdef __BLOCKS__
    int (^block)(const FTSENT **, const FTSENT **);
#endif
} Walk;
#define NODE(ent) ((Node *)((char *)(ent) - offsetof(Node, e)))
static Node *next_node(Node *n) {
    return n->e.fts_link ? NODE(n->e.fts_link) : NULL;
}
static Node *parent(Node *n) {
    return n->e.fts_parent ? NODE(n->e.fts_parent) : NULL;
}
static void free_node(Node *n) {
    while (n) {
        Node *next = next_node(n);
        if (n->children)
            free_node(n->children);
        free(n);
        n = next;
    }
}
static int join(const char *a, const char *b, char out[PATH_MAX]) {
    size_t x = strlen(a), y = strlen(b);
    bool slash = x && a[x - 1] != '/';
    if (x + y + slash >= PATH_MAX)
        return ovnfs_fail(ENAMETOOLONG);
    memcpy(out, a, x);
    if (slash)
        out[x++] = '/';
    memcpy(out + x, b, y + 1);
    return 0;
}
static void classify(Walk *w, Node *n, bool follow, unsigned char type) {
    FTSENT *e = &n->e;
    e->fts_errno = 0;
    e->fts_cycle = NULL;
    int opts = w->pub.fts_options;
    bool dot = e->fts_level > 0 && (!strcmp(e->fts_name, ".") || !strcmp(e->fts_name, ".."));
    bool nostat = opts & FTS_NOSTAT;
#ifdef FTS_NOSTAT_TYPE
    nostat |= (opts & FTS_NOSTAT_TYPE) != 0;
#endif
    if (!dot && nostat && type != DT_UNKNOWN && type != DT_DIR && !(type == DT_LNK && follow)) {
        e->fts_info = FTS_NSOK;
        e->fts_statp = NULL;
        return;
    }
    int rc = ovnfs_impl_fstatat(AT_FDCWD, n->absolute, &n->attr, follow ? 0 : AT_SYMLINK_NOFOLLOW);
    e->fts_statp = &n->attr;
    if (rc < 0) {
        int err = errno;
        if (follow && ovnfs_impl_fstatat(AT_FDCWD, n->absolute, &n->attr, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISLNK(n->attr.st_mode))
            e->fts_info = FTS_SLNONE;
        else {
            e->fts_info = FTS_NS;
            e->fts_errno = err;
        }
        return;
    }
    e->fts_ino = n->attr.st_ino;
    e->fts_dev = n->attr.st_dev;
    e->fts_nlink = n->attr.st_nlink;
    if (dot)
        e->fts_info = FTS_DOT;
    else if (S_ISDIR(n->attr.st_mode)) {
        e->fts_info = FTS_D;
        for (FTSENT *q = e->fts_parent; q && q->fts_level >= 0; q = q->fts_parent) {
            if (q->fts_dev == e->fts_dev && q->fts_ino == e->fts_ino) {
                e->fts_info = FTS_DC;
                e->fts_cycle = q;
                break;
            }
        }
    } else if (S_ISLNK(n->attr.st_mode))
        e->fts_info = FTS_SL;
    else if (S_ISREG(n->attr.st_mode))
        e->fts_info = FTS_F;
    else
        e->fts_info = FTS_DEFAULT;
}
static Node *create(Walk *w, Node *p, const char *name, const char *path, const char *absolute,
                    unsigned char type) {
    size_t len = strlen(name), plen = strlen(path),
           alen = strcmp(path, absolute) ? strlen(absolute) + 1 : 0;
    Node *n = calloc(1, sizeof(*n) + len + plen + 2 + alen);
    if (!n)
        return NULL;
    FTSENT *e = &n->e;
#ifdef OVNFS_NFTS
    e->fts_name = (char *)(n + 1);
    e->fts_fts = &w->pub;
#endif
    memcpy(e->fts_name, name, len + 1);
    e->fts_namelen = len;
    e->fts_pathlen = plen;
    e->fts_path = (char *)(n + 1) + len + 1;
    memcpy(e->fts_path, path, plen + 1);
    n->absolute = alen ? e->fts_path + plen + 1 : e->fts_path;
    if (alen)
        memcpy(n->absolute, absolute, alen);
    e->fts_level = p ? p->e.fts_level + 1 : -1;
    e->fts_parent = p ? &p->e : NULL;
    e->fts_instr = FTS_NOINSTR;
    e->fts_accpath = e->fts_path;
    if (!p) {
        e->fts_info = FTS_INIT;
        return n;
    }
    bool follow = (w->pub.fts_options & FTS_LOGICAL) != 0;
    if (!e->fts_level && (w->pub.fts_options & FTS_COMFOLLOW))
        follow = true;
    classify(w, n, follow, type);
#ifdef FTS_COMFOLLOWDIR
    if (!follow && !e->fts_level && (w->pub.fts_options & FTS_COMFOLLOWDIR) && e->fts_info == FTS_SL) {
        classify(w, n, true, type);
        if (e->fts_info != FTS_D)
            classify(w, n, false, type);
    }
#endif
    return n;
}
static int compare(Walk *w, FTSENT *a, FTSENT *b) {
    const FTSENT *x = a, *y = b;
#ifdef __BLOCKS__
    if (w->block)
        return w->block(&x, &y);
#endif
    return w->cmp(&x, &y);
}
/* Stable merge sort of sibling links; no pointer array per directory. */
static FTSENT *sort(Walk *w, FTSENT *a) {
    if (!a || !a->fts_link)
        return a;
    FTSENT *slow = a, *fast = a->fts_link;
    while (fast && fast->fts_link) {
        slow = slow->fts_link;
        fast = fast->fts_link->fts_link;
    }
    FTSENT *b = slow->fts_link;
    slow->fts_link = NULL;
    a = sort(w, a);
    b = sort(w, b);
    FTSENT *head = NULL, **tail = &head;
    while (a && b) {
        FTSENT **pick = compare(w, a, b) <= 0 ? &a : &b;
        *tail = *pick;
        *pick = (*pick)->fts_link;
        tail = &(*tail)->fts_link;
    }
    *tail = a ? a : b;
    return head;
}
static void order(Walk *w, Node *n, FTSENT *list) {
    if (w->cmp
#ifdef __BLOCKS__
        || w->block
#endif
    )
        list = sort(w, list);
    n->children = list ? NODE(list) : NULL;
    n->loaded = true;
}
static int load(Walk *w, Node *p) {
    if (p->loaded)
        return 0;
    DIR *d = ovnfs_hook_opendir(p->absolute);
    if (!d)
        return -1;
    FTSENT *head = NULL, **tail = &head;
    for (;;) {
        errno = 0;
        struct dirent *entry = ovnfs_hook_readdir(d);
        if (!entry) {
            if (errno)
                goto fail;
            break;
        }
        char *name = entry->d_name;
        if (!(w->pub.fts_options & FTS_SEEDOT) && (!strcmp(name, ".") || !strcmp(name, "..")))
            continue;
        char path[PATH_MAX], abs[PATH_MAX];
        if (join(p->e.fts_path, name, path) < 0)
            goto fail;
        bool same = p->absolute == p->e.fts_path;
        if (!same && join(p->absolute, name, abs) < 0)
            goto fail;
        Node *n = create(w, p, name, path, same ? path : abs, entry->d_type);
        if (!n)
            goto fail;
        *tail = &n->e;
        tail = &n->e.fts_link;
    }
    ovnfs_hook_closedir(d);
    order(w, p, head);
    return 0;
fail:
    {
        int e = errno;
        if (head)
            free_node(NODE(head));
        ovnfs_hook_closedir(d);
        errno = e;
        return -1;
    }
}
static FTS *start(char *const *paths, int flags, Order cmp
#ifdef __BLOCKS__
                  ,
                  int (^block)(const FTSENT **, const FTSENT **)
#endif
) {
    if (!paths || !paths[0] || (flags & ~FTS_OPTIONMASK)) {
        errno = EINVAL;
        return NULL;
    }
    Walk *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->saved_cwd = -1;
    w->pub.fts_rfd = INT_MIN;
    w->cmp = cmp;
    w->pub.fts_compar = (__typeof__(w->pub.fts_compar))cmp;
    w->pub.fts_options = flags | ((flags & FTS_LOGICAL) ? FTS_NOCHDIR : 0);
#ifdef __BLOCKS__
    w->block = block ? Block_copy(block) : NULL;
#endif
    char cwd[PATH_MAX];
    if (!ovnfs_impl_getcwd(cwd, sizeof(cwd)))
        goto fail;
    if (!(w->pub.fts_options & FTS_NOCHDIR)) {
        w->saved_cwd = ovnfs_impl_openat(AT_FDCWD, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC, 0);
        if (w->saved_cwd < 0)
            goto fail;
    }
    w->anchor = create(w, NULL, "", "", cwd, DT_UNKNOWN);
    if (!w->anchor)
        goto fail;
    FTSENT *head = NULL, **tail = &head;
    for (; *paths; paths++) {
        const char *path = *paths;
        if (!*path) {
            errno = ENOENT;
            goto fail;
        }
        char abs[PATH_MAX];
        if (*path != '/' && join(cwd, path, abs) < 0)
            goto fail;
        size_t end = strlen(path);
        while (end > 1 && path[end - 1] == '/')
            end--;
        size_t i = end;
        while (i && path[i - 1] != '/')
            i--;
        char name[PATH_MAX];
        if (end - i >= sizeof(name)) {
            errno = ENAMETOOLONG;
            goto fail;
        }
        memcpy(name, path + i, end - i);
        name[end - i] = 0;
        Node *n = create(w, w->anchor, *name ? name : "/", path, *path == '/' ? path : abs, DT_UNKNOWN);
        if (!n)
            goto fail;
        *tail = &n->e;
        tail = &n->e.fts_link;
        w->anchor->children = NODE(head);
    }
    order(w, w->anchor, head);
    w->pub.fts_cur = &w->anchor->e;
    return &w->pub;
fail:
    {
        int err = errno;
        free_node(w->anchor);
        if (w->saved_cwd >= 0)
            ovnfs_impl_close(w->saved_cwd);
#ifdef __BLOCKS__
        if (w->block)
            Block_release(w->block);
#endif
        free(w);
        errno = err;
        return NULL;
    }
}
FTS *API(fts_open)(char *const *paths, int flags, Order cmp) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return OVNFS_NEXT(fts_open)(paths, flags, cmp);
    return start(paths, flags, cmp
#ifdef __BLOCKS__
                 ,
                 NULL
#endif
    );
}
#ifdef __BLOCKS__
FTS *API(fts_open_b)(char *const *paths, int flags, int (^cmp)(const FTSENT **, const FTSENT **)) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return fts_open_b(paths, flags, cmp);
    return start(paths, flags, NULL, cmp);
}
#endif
FTSENT *API(fts_children)(FTS *f, int instr) {
    if (f->fts_rfd != INT_MIN)
        return OVNFS_NEXT(fts_children)(f, instr);
    if (instr != 0 && instr != FTS_NAMEONLY) {
        errno = EINVAL;
        return NULL;
    }
    Walk *w = (Walk *)f;
    Node *n = NODE(f->fts_cur);
    errno = 0;
    if (w->done || (n->e.fts_info != FTS_D && n != w->anchor))
        return NULL;
    if (load(w, n) < 0)
        return NULL;
    f->fts_child = n->children ? &n->children->e : NULL;
    return f->fts_child;
}
int API(fts_set)(FTS *f, FTSENT *e, int instr) {
    if (f->fts_rfd != INT_MIN)
        return OVNFS_NEXT(fts_set)(f, e, instr);
    if (instr != 0 && instr != FTS_AGAIN && instr != FTS_SKIP && instr != FTS_FOLLOW &&
        instr != FTS_NOINSTR) {
        errno = EINVAL;
        return -1;
    }
    e->fts_instr = instr;
    return 0;
}
static FTSENT *publish(Walk *w, Node *n) {
    FTSENT *e = &n->e;
    if (!e->fts_level)
        w->pub.fts_dev = e->fts_dev;
    if (w->saved_cwd >= 0) {
        int r =
            e->fts_level > 0 ? ovnfs_impl_chdir(parent(n)->absolute) : ovnfs_impl_fchdir(w->saved_cwd);
        if (r < 0) {
            e->fts_errno = errno;
            e->fts_info = FTS_ERR;
            e->fts_accpath = n->absolute;
        } else
            e->fts_accpath = e->fts_level ? e->fts_name : e->fts_path;
    }
    w->pub.fts_path = e->fts_path;
    w->pub.fts_cur = e;
    w->pub.fts_child = NULL;
    return e;
}
FTSENT *API(fts_read)(FTS *f) {
    if (f->fts_rfd != INT_MIN)
        return OVNFS_NEXT(fts_read)(f);
    Walk *w = (Walk *)f;
    if (w->done) {
        errno = 0;
        return NULL;
    }
    Node *n = NODE(f->fts_cur);
    int instr = n->e.fts_instr;
    n->e.fts_instr = FTS_NOINSTR;
    if (instr == FTS_AGAIN ||
        (instr == FTS_FOLLOW && (n->e.fts_info == FTS_SL || n->e.fts_info == FTS_SLNONE))) {
        if (n->loaded) {
            free_node(n->children);
            n->children = NULL;
            n->loaded = false;
        }
        classify(w, n, instr == FTS_FOLLOW || (f->fts_options & FTS_LOGICAL), DT_UNKNOWN);
        return publish(w, n);
    }
    if (n == w->anchor || n->e.fts_info == FTS_D) {
        if (instr != FTS_SKIP &&
            (!(f->fts_options & FTS_XDEV) || n->e.fts_level <= 0 || n->e.fts_dev == f->fts_dev)) {
            if (load(w, n) < 0) {
                n->e.fts_info = FTS_DNR;
                n->e.fts_errno = errno;
                return publish(w, n);
            }
            if (n->children) {
                n = n->children;
                goto sibling;
            }
        }
        n->e.fts_info = FTS_DP;
        return publish(w, n);
    }
    for (;;) {
        Node *p = parent(n), *next = next_node(n);
        n->e.fts_link = NULL;
        free_node(n);
        p->children = next;
        if (!next) {
            if (p == w->anchor) {
                w->done = true;
                f->fts_cur = &p->e;
                if (w->saved_cwd >= 0 && ovnfs_impl_fchdir(w->saved_cwd) < 0)
                    return NULL;
                errno = 0;
                return NULL;
            }
            p->e.fts_info = FTS_DP;
            return publish(w, p);
        }
        n = next;
    sibling:
        if (n->e.fts_instr != FTS_SKIP) {
            if (n->e.fts_instr == FTS_FOLLOW) {
                classify(w, n, true, DT_UNKNOWN);
                n->e.fts_instr = FTS_NOINSTR;
            }
            return publish(w, n);
        }
    }
}
int API(fts_close)(FTS *f) {
    if (f->fts_rfd != INT_MIN)
        return OVNFS_NEXT(fts_close)(f);
    Walk *w = (Walk *)f;
    int rc = 0, err = 0;
    if (w->saved_cwd >= 0) {
        rc = ovnfs_impl_fchdir(w->saved_cwd);
        err = errno;
        ovnfs_impl_close(w->saved_cwd);
    }
    free_node(w->anchor);
#ifdef __BLOCKS__
    if (w->block)
        Block_release(w->block);
#endif
    free(w);
    if (rc < 0)
        errno = err;
    return rc;
}
#ifndef OVNFS_NFTS
typedef int (*PlainFTW)(const char *, const struct stat *, int);
typedef int (*ExtendedFTW)(const char *, const struct stat *, int, struct FTW *);
static int walk_ftw(const char *path, PlainFTW plain, ExtendedFTW fn, int limit, int flags) {
    if (limit <= 0) {
        errno = EINVAL;
        return -1;
    }
    char *argv[] = {(char *)path, NULL};
    int opts = (flags & FTW_PHYS) ? FTS_PHYSICAL : FTS_LOGICAL;
    opts |= (flags & FTW_MOUNT) ? FTS_XDEV : 0;
    opts |= (flags & FTW_CHDIR) ? 0 : FTS_NOCHDIR;
    FTS *f = API(fts_open)(argv, opts, NULL);
    if (!f)
        return -1;
    /* FTS_LOGICAL forces NOCHDIR; nftw(FTW_CHDIR) still promises callbacks
     * the containing directory. Save and restore that cwd independently. */
    int restore = -1;
    if ((flags & FTW_CHDIR) && (f->fts_options & FTS_NOCHDIR)) {
        restore = ovnfs_impl_openat(AT_FDCWD, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
        if (restore < 0) {
            int err = errno;
            API(fts_close)(f);
            errno = err;
            return -1;
        }
    }
    int result = 0, err = 0;
    FTSENT *e;
    while ((e = API(fts_read)(f))) {
        int kind;
        switch (e->fts_info) {
        case FTS_D:
            if (flags & FTW_DEPTH)
                continue;
            kind = FTW_D;
            break;
        case FTS_DP:
            if (!(flags & FTW_DEPTH))
                continue;
            kind = FTW_DP;
            break;
        case FTS_DNR:
            kind = FTW_DNR;
            break;
        case FTS_NS:
            kind = FTW_NS;
            break;
        case FTS_SL:
            kind = FTW_SL;
            break;
        case FTS_SLNONE:
            kind = FTW_SLN;
            break;
        case FTS_ERR:
            result = -1;
            err = e->fts_errno;
            goto done;
        case FTS_DC:
            continue;
        default:
            kind = FTW_F;
        }
        const char *slash = strrchr(e->fts_path, '/');
        struct FTW info = {.base = slash ? (int)(slash + 1 - e->fts_path) : 0, .level = e->fts_level};
        if (restore >= 0 && f->fts_rfd == INT_MIN) {
            Node *n = NODE(e);
            int rc = e->fts_level ? ovnfs_impl_chdir(parent(n)->absolute) : ovnfs_impl_fchdir(restore);
            if (rc < 0) {
                result = -1;
                err = errno;
                goto done;
            }
        }
        result =
            fn ? fn(e->fts_path, e->fts_statp, kind, &info) : plain(e->fts_path, e->fts_statp, kind);
#ifdef FTW_ACTIONRETVAL
        if (flags & FTW_ACTIONRETVAL) {
            if (result == FTW_SKIP_SUBTREE) {
                API(fts_set)(f, e, FTS_SKIP);
                result = 0;
            } else if (result == FTW_SKIP_SIBLINGS) {
                for (FTSENT *s = e->fts_link; s; s = s->fts_link)
                    API(fts_set)(f, s, FTS_SKIP);
                result = 0;
            }
        }
#endif
        if (result) {
            err = errno;
            goto done;
        }
    }
    if (errno) {
        result = -1;
        err = errno;
    }
done:
    if (restore >= 0) {
        if (ovnfs_impl_fchdir(restore) < 0 && !result) {
            result = -1;
            err = errno;
        }
        ovnfs_impl_close(restore);
    }
    if (API(fts_close)(f) < 0 && !result)
        return -1;
    if (result)
        errno = err;
    return result;
}
int ovnfs_hook_ftw(const char *path, PlainFTW fn, int limit) {
    return g_ovnfs_active && !g_ovnfs_in_hook ? walk_ftw(path, fn, NULL, limit, 0)
                                              : OVNFS_NEXT(ftw)(path, fn, limit);
}
int ovnfs_hook_nftw(const char *path, ExtendedFTW fn, int limit, int flags) {
    return g_ovnfs_active && !g_ovnfs_in_hook ? walk_ftw(path, NULL, fn, limit, flags)
                                              : OVNFS_NEXT(nftw)(path, fn, limit, flags);
}
#endif
