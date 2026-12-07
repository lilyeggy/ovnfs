#ifdef __APPLE__
#include "hook_internal.h"
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/xattr.h>
#include <grp.h>
extern int ovnfs_dir_cursor(OfdHandle *, uint64_t *);
extern int ovnfs_dir_advance(OfdHandle *, uint64_t, uint64_t, bool);

/* Darwin attr buffers are packed to 4 bytes, not native C alignment. Offsets in
 * each attrreference_t are relative to that reference, not to the record. */
typedef struct {
    unsigned char fixed[768];
    size_t n;
    struct {
        size_t pos;
        const char *s;
        size_t len;
    } var[6];
    size_t vars;
    attribute_set_t got;
} Record;
static void put(Record *r, const void *p, size_t n) {
    memcpy(r->fixed + r->n, p, n);
    r->n += n;
}
static void num(Record *r, uint32_t x) {
    put(r, &x, 4);
}
static void wide(Record *r, uint64_t x) {
    put(r, &x, 8);
}
static void time_field(Record *r, int64_t ns) {
    struct timespec t = {ns / 1000000000, ns % 1000000000};
    if (t.tv_nsec < 0) {
        t.tv_sec--;
        t.tv_nsec += 1000000000;
    }
    put(r, &t, sizeof(t));
}
static void string_field(Record *r, const char *s) {
    size_t i = r->vars++;
    r->var[i].pos = r->n;
    r->var[i].s = s;
    r->var[i].len = strlen(s) + 1;
    wide(r, 0);
}
static size_t finish(Record *r, void *buf, size_t cap, bool full, bool bulk) {
    size_t total = r->n;
    for (size_t i = 0; i < r->vars; i++) {
        attrreference_t ref = {(int32_t)(total - r->var[i].pos), (uint32_t)r->var[i].len};
        memcpy(r->fixed + r->var[i].pos, &ref, sizeof(ref));
        total += (r->var[i].len + 3) & ~(size_t)3;
    }
    if (bulk)
        total = (total + 7) & ~(size_t)7;
    if (bulk && total > cap) {
        errno = ERANGE;
        return 0;
    }
    size_t used = cap < total ? cap : total;
    uint32_t length = (uint32_t)(full ? total : used);
    memcpy(r->fixed, &length, 4);
    memcpy(buf, r->fixed, used < r->n ? used : r->n);
    size_t pos = r->n;
    for (size_t i = 0; i < r->vars && pos < used; i++) {
        size_t n = r->var[i].len;
        if (n > used - pos)
            n = used - pos;
        memcpy((char *)buf + pos, r->var[i].s, n);
        pos += n;
        size_t pad = (0 - pos) & 3;
        if (pad > used - pos)
            pad = used - pos;
        memset((char *)buf + pos, 0, pad);
        pos += pad;
    }
    if (pos < used)
        memset((char *)buf + pos, 0, used - pos);
    return used;
}
static uint32_t vtype(uint32_t mode) {
    switch (mode & S_IFMT) {
    case S_IFREG:
        return VREG;
    case S_IFDIR:
        return VDIR;
    case S_IFLNK:
        return VLNK;
    case S_IFBLK:
        return VBLK;
    case S_IFCHR:
        return VCHR;
    case S_IFIFO:
        return VFIFO;
    case S_IFSOCK:
        return VSOCK;
    default:
        return VNON;
    }
}
static int entries(const char *rel, uint32_t *count) {
    char path[PATH_MAX];
    if (ovnfs_absolute(rel, path) < 0)
        return -1;
    int fd = ovnfs_impl_openat(AT_FDCWD, path, O_DIRECTORY | O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    OfdHandle *o = ovnfs_fd_acquire(fd);
    if (!o) {
        ovnfs_impl_close(fd);
        return ovnfs_fail(ESTALE);
    }
    pthread_mutex_lock(&o->io_lock);
    DirListing *l;
    int rc = ovnfs_impl_readdir_bulk(o, &l);
    if (!rc)
        *count = (uint32_t)l->count;
    pthread_mutex_unlock(&o->io_lock);
    ovnfs_ofd_release(o);
    int e = errno;
    ovnfs_impl_close(fd);
    errno = e;
    return rc;
}
static int validate(const struct attrlist *l, uint64_t opts) {
    if (!l || l->bitmapcount != ATTR_BIT_MAP_COUNT || l->reserved ||
        ((opts & FSOPT_PACK_INVAL_ATTRS) && !(l->commonattr & ATTR_CMN_RETURNED_ATTRS)))
        return ovnfs_fail(EINVAL);
    if (l->forkattr &&
        (!(opts & FSOPT_ATTR_CMN_EXTENDED) || (l->forkattr & ~ATTR_CMNEXT_VALIDMASK) || l->volattr))
        return ovnfs_fail(EINVAL);
    if (l->volattr && (!(l->volattr & ATTR_VOL_INFO) || l->dirattr || l->fileattr ||
                       (l->volattr & ~ATTR_VOL_VALIDMASK)))
        return ovnfs_fail(EINVAL);
    if (l->dirattr & ~ATTR_DIR_VALIDMASK || l->fileattr & ~ATTR_FILE_VALIDMASK)
        return ovnfs_fail(EINVAL);
    return 0;
}
static int pack_volume(Record *r, const struct attrlist *l, const struct statfs *s, bool returned,
                       bool pad) {
    /* The space-used and trailing filesystem identity fields are not in
     * numerical bit order in Darwin's ABI. */
    static const attrgroup_t order[] = {
        ATTR_VOL_FSTYPE,        ATTR_VOL_SIGNATURE,     ATTR_VOL_SIZE,          ATTR_VOL_SPACEFREE,
        ATTR_VOL_SPACEAVAIL,    ATTR_VOL_SPACEUSED,     ATTR_VOL_MINALLOCATION, ATTR_VOL_ALLOCATIONCLUMP,
        ATTR_VOL_IOBLOCKSIZE,   ATTR_VOL_OBJCOUNT,      ATTR_VOL_FILECOUNT,     ATTR_VOL_DIRCOUNT,
        ATTR_VOL_MAXOBJCOUNT,   ATTR_VOL_MOUNTPOINT,    ATTR_VOL_NAME,          ATTR_VOL_MOUNTFLAGS,
        ATTR_VOL_MOUNTEDDEVICE, ATTR_VOL_ENCODINGSUSED, ATTR_VOL_CAPABILITIES,  ATTR_VOL_UUID,
        ATTR_VOL_MOUNTEXTFLAGS, ATTR_VOL_QUOTA_SIZE,    ATTR_VOL_RESERVED_SIZE, ATTR_VOL_ATTRIBUTES,
        ATTR_VOL_FSTYPENAME,    ATTR_VOL_FSSUBTYPE,     ATTR_VOL_OWNER};
    r->got.volattr |= ATTR_VOL_INFO;
    for (size_t i = 0; i < sizeof(order) / sizeof(*order); i++) {
        attrgroup_t bit = order[i];
        if (!(l->volattr & bit))
            continue;
        size_t invalid = 0;
        switch (bit) {
        case ATTR_VOL_FSTYPE:
            num(r, s->f_type);
            break;
        case ATTR_VOL_SIZE:
            wide(r, s->f_blocks * s->f_bsize);
            break;
        case ATTR_VOL_SPACEFREE:
            wide(r, s->f_bfree * s->f_bsize);
            break;
        case ATTR_VOL_SPACEAVAIL:
            wide(r, s->f_bavail * s->f_bsize);
            break;
        case ATTR_VOL_SPACEUSED:
            wide(r, (s->f_blocks - s->f_bfree) * s->f_bsize);
            break;
        case ATTR_VOL_MINALLOCATION:
        case ATTR_VOL_ALLOCATIONCLUMP:
            wide(r, s->f_bsize);
            break;
        case ATTR_VOL_IOBLOCKSIZE:
            num(r, s->f_iosize);
            break;
        case ATTR_VOL_OBJCOUNT:
            num(r, (uint32_t)(s->f_files - s->f_ffree));
            break;
        case ATTR_VOL_MAXOBJCOUNT:
            num(r, s->f_files > UINT32_MAX ? UINT32_MAX : (uint32_t)s->f_files);
            break;
        case ATTR_VOL_MOUNTPOINT:
            string_field(r, s->f_mntonname);
            break;
        case ATTR_VOL_NAME: {
            const char *base = strrchr(g_ovnfs_mount, '/');
            string_field(r, base && base[1] ? base + 1 : "ovnfs");
            break;
        }
        case ATTR_VOL_MOUNTEDDEVICE:
            string_field(r, s->f_mntfromname);
            break;
        case ATTR_VOL_MOUNTFLAGS:
            num(r, s->f_flags);
            break;
        case ATTR_VOL_FSTYPENAME:
            string_field(r, s->f_fstypename);
            break;
        case ATTR_VOL_FSSUBTYPE:
            num(r, s->f_fssubtype);
            break;
        case ATTR_VOL_OWNER:
            num(r, s->f_owner);
            break;
        case ATTR_VOL_CAPABILITIES: {
            vol_capabilities_attr_t c = {0};
            c.capabilities[VOL_CAPABILITIES_FORMAT] =
                VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_HARDLINKS;
            c.capabilities[VOL_CAPABILITIES_INTERFACES] = VOL_CAP_INT_ATTRLIST |
                                                          VOL_CAP_INT_READDIRATTR | VOL_CAP_INT_ADVLOCK |
                                                          VOL_CAP_INT_FLOCK | VOL_CAP_INT_EXTENDED_ATTR;
            memcpy(c.valid, c.capabilities, sizeof(c.valid));
            put(r, &c, sizeof(c));
            break;
        }
        case ATTR_VOL_ATTRIBUTES: {
            vol_attributes_attr_t v = {0};
            v.validattr.commonattr = ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_FSID | ATTR_CMN_OBJTYPE |
                                     ATTR_CMN_OBJTAG | ATTR_CMN_OBJID | ATTR_CMN_OBJPERMANENTID |
                                     ATTR_CMN_PAROBJID | ATTR_CMN_CRTIME | ATTR_CMN_MODTIME |
                                     ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_FNDRINFO |
                                     ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK |
                                     ATTR_CMN_FLAGS | ATTR_CMN_USERACCESS | ATTR_CMN_FILEID |
                                     ATTR_CMN_PARENTID | ATTR_CMN_FULLPATH | ATTR_CMN_RETURNED_ATTRS;
            v.validattr.volattr =
                ATTR_VOL_VALIDMASK &
                ~(ATTR_VOL_SIGNATURE | ATTR_VOL_FILECOUNT | ATTR_VOL_DIRCOUNT | ATTR_VOL_ENCODINGSUSED |
                  ATTR_VOL_UUID | ATTR_VOL_MOUNTEXTFLAGS | ATTR_VOL_QUOTA_SIZE | ATTR_VOL_RESERVED_SIZE);
            v.validattr.dirattr = ATTR_DIR_VALIDMASK;
            v.validattr.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE |
                                   ATTR_FILE_IOBLOCKSIZE | ATTR_FILE_DEVTYPE | ATTR_FILE_DATALENGTH |
                                   ATTR_FILE_DATAALLOCSIZE | ATTR_FILE_RSRCLENGTH |
                                   ATTR_FILE_RSRCALLOCSIZE;
            v.nativeattr = v.validattr;
            put(r, &v, sizeof(v));
            break;
        }
        case ATTR_VOL_UUID:
            invalid = 16;
            break;
        case ATTR_VOL_ENCODINGSUSED:
        case ATTR_VOL_QUOTA_SIZE:
        case ATTR_VOL_RESERVED_SIZE:
            invalid = 8;
            break;
        default:
            invalid = 4;
        }
        if (invalid) {
            if (!returned)
                return ovnfs_fail(ENOTSUP);
            if (pad)
                r->n += invalid;
        } else
            r->got.volattr |= bit;
    }
    return 0;
}
static int pack(const struct attrlist *l, uint64_t opts, const OvnfsAttr *a, const char *rel,
                const char *name, int fd, uint64_t parent, void *buf, size_t cap, bool bulk,
                size_t *written) {
    Record r = {0};
    r.n = 4;
    bool returned = l->commonattr & ATTR_CMN_RETURNED_ATTRS, pad = opts & FSOPT_PACK_INVAL_ATTRS;
    bool dir = S_ISDIR(a->mode);
    dev_t dev = (dev_t)ovnfs_shm_mount_dev_id();
    char full[PATH_MAX];
    if (returned) {
        r.got.commonattr = ATTR_CMN_RETURNED_ATTRS;
        put(&r, &r.got, sizeof(r.got));
    }
    if (l->commonattr & ATTR_CMN_ERROR) {
        num(&r, 0);
        r.got.commonattr |= ATTR_CMN_ERROR;
    }
    for (uint32_t bit = 1; bit && bit < ATTR_CMN_RETURNED_ATTRS; bit <<= 1) {
        if (!(l->commonattr & bit) || bit == ATTR_CMN_ERROR)
            continue;
        size_t invalid = 0;
        switch (bit) {
        case ATTR_CMN_NAME:
            string_field(&r, name);
            break;
        case ATTR_CMN_DEVID:
            num(&r, (uint32_t)dev);
            break;
        case ATTR_CMN_FSID: {
            fsid_t id = {{dev, 0}};
            put(&r, &id, sizeof(id));
            break;
        }
        case ATTR_CMN_OBJTYPE:
            num(&r, vtype(a->mode));
            break;
        case ATTR_CMN_OBJTAG:
            num(&r, VT_NON);
            break;
        case ATTR_CMN_OBJID:
        case ATTR_CMN_OBJPERMANENTID:
        case ATTR_CMN_PAROBJID: {
            fsobj_id_t id = {(uint32_t)(bit == ATTR_CMN_PAROBJID ? parent : a->ino), 0};
            put(&r, &id, sizeof(id));
            break;
        }
        case ATTR_CMN_CRTIME:
            time_field(&r, a->birthtime_ns);
            break;
        case ATTR_CMN_MODTIME:
            time_field(&r, a->mtime_ns);
            break;
        case ATTR_CMN_CHGTIME:
            time_field(&r, a->ctime_ns);
            break;
        case ATTR_CMN_ACCTIME:
            time_field(&r, a->atime_ns);
            break;
        case ATTR_CMN_OWNERID:
            num(&r, a->uid);
            break;
        case ATTR_CMN_GRPID:
            num(&r, a->gid);
            break;
        case ATTR_CMN_ACCESSMASK:
            num(&r, a->mode & 07777);
            break;
        case ATTR_CMN_FLAGS:
            num(&r, a->bsd_flags);
            break;
        case ATTR_CMN_FILEID:
            wide(&r, a->ino);
            break;
        case ATTR_CMN_PARENTID:
            wide(&r, parent);
            break;
        case ATTR_CMN_FULLPATH:
            if (ovnfs_absolute(rel, full) < 0)
                return -1;
            string_field(&r, full);
            break;
        case ATTR_CMN_USERACCESS: {
            if (ovnfs_absolute(rel, full) < 0)
                return -1;
            uint32_t access = 0;
            for (int bit = 1; bit <= 4; bit <<= 1)
                if (!ovnfs_impl_faccessat(AT_FDCWD, full, bit, 0))
                    access |= bit;
            num(&r, access);
            break;
        }
        case ATTR_CMN_FNDRINFO: {
            unsigned char finder[32] = {0};
            if (ovnfs_absolute(rel, full) < 0)
                return -1;
            ssize_t n = ovnfs_impl_getxattr(full, fd, "com.apple.FinderInfo", finder, sizeof(finder), 0,
                                            opts & FSOPT_NOFOLLOW ? XATTR_NOFOLLOW : 0);
            if (n < 0 && errno != ENOATTR && errno != ENOTSUP)
                return -1;
            put(&r, finder, 32);
            break;
        }
        case ATTR_CMN_GEN_COUNT:
            num(&r, (uint32_t)a->generation);
            break;
        case ATTR_CMN_BKUPTIME:
        case ATTR_CMN_ADDEDTIME:
        case ATTR_CMN_UUID:
        case ATTR_CMN_GRPUUID:
            invalid = 16;
            break;
        case ATTR_CMN_EXTENDED_SECURITY:
            invalid = sizeof(attrreference_t);
            break;
        default:
            invalid = 4;
            break;
        }
        if (invalid) {
            if (!returned)
                return ovnfs_fail(ENOTSUP);
            if (pad)
                r.n += invalid;
        } else
            r.got.commonattr |= bit;
    }
    struct statfs volume;
    if (l->volattr) {
        if (fd < 0 && ovnfs_absolute(rel, full) < 0)
            return -1;
        if ((fd >= 0 ? ovnfs_impl_fstatfs(fd, &volume) : ovnfs_impl_statfs(full, &volume)) < 0)
            return -1;
        if (pack_volume(&r, l, &volume, returned, pad) < 0)
            return -1;
    }
    for (uint32_t bit = 1; bit <= ATTR_DIR_DATALENGTH; bit <<= 1) {
        if (!dir || !(l->dirattr & bit))
            continue;
        uint32_t count = 0;
        if (bit == ATTR_DIR_ENTRYCOUNT && entries(rel, &count) < 0)
            return -1;
        if (bit == ATTR_DIR_ALLOCSIZE || bit == ATTR_DIR_DATALENGTH)
            wide(&r, bit == ATTR_DIR_ALLOCSIZE ? a->blocks * 512 : a->size);
        else
            num(&r, bit == ATTR_DIR_LINKCOUNT     ? a->nlink
                    : bit == ATTR_DIR_IOBLOCKSIZE ? a->blksize
                                                  : count);
        r.got.dirattr |= bit;
    }
    uint64_t rsrc = 0, rsrc_alloc = 0;
    if (!dir && (l->fileattr & (ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE | ATTR_FILE_RSRCLENGTH |
                                ATTR_FILE_RSRCALLOCSIZE))) {
        if (ovnfs_absolute(rel, full) < 0)
            return -1;
        ssize_t size = ovnfs_impl_getxattr(full, fd, "com.apple.ResourceFork", NULL, 0, 0,
                                           opts & FSOPT_NOFOLLOW ? XATTR_NOFOLLOW : 0);
        if (size < 0 && errno != ENOATTR && errno != ENOTSUP)
            return -1;
        if (size > 0) {
            rsrc = (uint64_t)size;
            rsrc_alloc = (rsrc + 511) & ~511ull;
        }
    }
    for (uint32_t bit = 1; bit <= ATTR_FILE_RSRCALLOCSIZE; bit <<= 1) {
        if (dir || !(l->fileattr & bit))
            continue;
        bool valid = true;
        switch (bit) {
        case ATTR_FILE_LINKCOUNT:
            num(&r, a->nlink);
            break;
        case ATTR_FILE_IOBLOCKSIZE:
            num(&r, a->blksize);
            break;
        case ATTR_FILE_DEVTYPE:
            num(&r, a->rdev);
            break;
        case ATTR_FILE_TOTALSIZE:
            wide(&r, a->size + rsrc);
            break;
        case ATTR_FILE_DATALENGTH:
            wide(&r, a->size);
            break;
        case ATTR_FILE_ALLOCSIZE:
            wide(&r, a->blocks * 512 + rsrc_alloc);
            break;
        case ATTR_FILE_DATAALLOCSIZE:
            wide(&r, a->blocks * 512);
            break;
        case ATTR_FILE_RSRCLENGTH:
            wide(&r, rsrc);
            break;
        case ATTR_FILE_RSRCALLOCSIZE:
            wide(&r, rsrc_alloc);
            break;
        default:
            if (!returned)
                return ovnfs_fail(ENOTSUP);
            valid = false;
            if (pad)
                r.n += bit == ATTR_FILE_FORKLIST ? 8 : 4;
            break;
        }
        if (valid)
            r.got.fileattr |= bit;
    }
    for (uint32_t bit = 1; bit <= ATTR_CMNEXT_CLONE_REFCNT; bit <<= 1) {
        if (!(l->forkattr & bit))
            continue;
        switch (bit) {
        case ATTR_CMNEXT_RELPATH:
            string_field(&r, rel);
            break;
        case ATTR_CMNEXT_LINKID:
            wide(&r, a->ino);
            break;
        case ATTR_CMNEXT_NOFIRMLINKPATH:
            if (ovnfs_absolute(rel, full) < 0)
                return -1;
            string_field(&r, full);
            break;
        case ATTR_CMNEXT_REALDEVID:
            num(&r, (uint32_t)dev);
            break;
        case ATTR_CMNEXT_REALFSID: {
            fsid_t id = {{dev, 0}};
            put(&r, &id, sizeof(id));
            break;
        }
        default:
            if (!returned)
                return ovnfs_fail(ENOTSUP);
            if (pad)
                r.n += bit == ATTR_CMNEXT_CLONE_REFCNT ? 4 : 8;
            continue;
        }
        r.got.forkattr |= bit;
    }
    if (returned)
        memcpy(r.fixed + 4, &r.got, sizeof(r.got));
    *written = finish(&r, buf, cap, opts & FSOPT_REPORT_FULLSIZE, bulk);
    return *written ? 0 : -1;
}
static int one(int fd, const char *path, const char *rel, const struct attrlist *l, void *buf,
               size_t cap, unsigned long opts) {
    if (validate(l, opts) < 0)
        return -1;
    if (cap < 4)
        return ovnfs_fail(ERANGE);
    OvnfsAttr a;
    int rc = path ? ovnfs_impl_stat_attr(fd, path, !(opts & FSOPT_NOFOLLOW), &a)
                  : ovnfs_impl_fstat_attr(fd, &a);
    if (rc < 0)
        return -1;
    uint64_t parent = 1;
    const char *name = strrchr(rel, '/');
    if (name && (l->commonattr & (ATTR_CMN_PARENTID | ATTR_CMN_PAROBJID))) {
        char p[PATH_MAX];
        size_t n = (size_t)(name - rel);
        memcpy(p, rel, n);
        p[n] = 0;
        OvnfsAttr pa;
        if (ovnfs_raw_stat(p, &pa) < 0)
            return -1;
        parent = pa.ino;
    }
    name = name ? name + 1 : rel;
    if (!*name) {
        name = strrchr(g_ovnfs_mount, '/');
        name = name ? name + 1 : g_ovnfs_mount;
    }
    size_t written;
    return pack(l, opts, &a, rel, name, path ? -1 : fd, parent, buf, cap, false, &written);
}
int ovnfs_hook_getattrlistat(int fd, const char *path, void *list, void *buf, size_t cap,
                             unsigned long opts) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return getattrlistat(fd, path, list, buf, cap, opts);
    if (opts & (FSOPT_NOFOLLOW_ANY | FSOPT_RESOLVE_BENEATH))
        return ovnfs_fail(ENOTSUP);
    char rel[PATH_MAX], host[PATH_MAX];
    int v = ovnfs_resolve_path(fd, path, !(opts & FSOPT_NOFOLLOW), rel, host);
    return v < 0 ? -1
           : v   ? one(fd, path, rel, list, buf, cap, opts)
                 : getattrlistat(fd, host, list, buf, cap, opts);
}
int ovnfs_hook_getattrlist(const char *p, void *l, void *b, size_t n, unsigned long opts) {
    return ovnfs_hook_getattrlistat(AT_FDCWD, p, l, b, n, opts);
}
int ovnfs_hook_fgetattrlist(int fd, void *l, void *buf, size_t cap, unsigned long opts) {
    OfdHandle *o = g_ovnfs_active && !g_ovnfs_in_hook ? ovnfs_fd_acquire(fd) : NULL;
    if (!o)
        return fgetattrlist(fd, l, buf, cap, opts);
    int rc = one(fd, NULL, o->path, l, buf, cap, opts);
    ovnfs_ofd_release(o);
    return rc;
}
int ovnfs_hook_getattrlistbulk(int fd, void *list, void *buf, size_t cap, uint64_t opts) {
    OfdHandle *o = g_ovnfs_active && !g_ovnfs_in_hook ? ovnfs_fd_acquire(fd) : NULL;
    if (!o)
        return getattrlistbulk(fd, list, buf, cap, opts);
    const struct attrlist *l = list;
    int count = -1;
    if (validate(l, opts) < 0)
        goto out;
    if (l->volattr || (l->commonattr & ATTR_BULK_REQUIRED) != ATTR_BULK_REQUIRED) {
        errno = EINVAL;
        goto out;
    }
    pthread_mutex_lock(&o->io_lock);
    DirListing *dir;
    if (ovnfs_impl_readdir_bulk(o, &dir) < 0)
        goto unlock;
retry:;
    uint64_t start, pos;
    count = -1;
    if (ovnfs_dir_cursor(o, &start) < 0)
        goto unlock;
    pos = start < 2 ? 2 : start;
    count = 0;
    void *p = buf;
    size_t room = cap;
    while (pos - 2 < dir->count) {
        DirListingEntry *e = &dir->entries[pos - 2];
        char child[PATH_MAX];
        size_t n = o->path_len, sep = n ? 1 : 0;
        if (n + sep + e->name_len >= sizeof(child)) {
            errno = ENAMETOOLONG;
            if (!count)
                count = -1;
            break;
        }
        memcpy(child, o->path, n);
        if (sep)
            child[n++] = '/';
        memcpy(child + n, e->name, e->name_len + 1);
        size_t used;
        int rc;
        if ((l->dirattr & ATTR_DIR_ENTRYCOUNT) && S_ISDIR(e->attr.mode)) {
            /* Counting children opens a child OFD. Do not publish an fd while
             * holding the parent io_lock (fork freezes publication then IO). */
            OvnfsAttr attr = e->attr;
            pthread_mutex_unlock(&o->io_lock);
            rc = pack(l, opts, &attr, child, child + n, -1, o->node_id, p, room, true, &used);
            int err = errno;
            pthread_mutex_lock(&o->io_lock);
            if (ovnfs_impl_readdir_bulk(o, &dir) < 0) {
                count = -1;
                goto unlock;
            }
            if (rc < 0)
                errno = err;
        } else
            rc = pack(l, opts, &e->attr, child, e->name, -1, o->node_id, p, room, true, &used);
        if (rc < 0) {
            if (!count)
                count = -1;
            break;
        }
        p = (char *)p + used;
        room -= used;
        ++pos;
        count++;
    }
    if (count >= 0 && pos != start && ovnfs_dir_advance(o, start, pos, true) < 0) {
        if (errno == EAGAIN)
            goto retry;
        count = -1;
    }
unlock:
    pthread_mutex_unlock(&o->io_lock);
out:
    ovnfs_ofd_release(o);
    return count;
}
static int change(int fd, const char *rel, const struct attrlist *l, const void *buf, size_t len,
                  unsigned long opts) {
    if (validate(l, opts) < 0)
        return -1;
    if (l->commonattr == ATTR_CMN_FNDRINFO && !l->volattr && !l->dirattr && !l->fileattr &&
        !l->forkattr) {
        char path[PATH_MAX];
        if (len < 32)
            return ovnfs_fail(EINVAL);
        if (fd < 0 && ovnfs_absolute(rel, path) < 0)
            return -1;
        return ovnfs_impl_setxattr(fd < 0 ? path : NULL, fd, "com.apple.FinderInfo", buf, 32, 0,
                                   opts & FSOPT_NOFOLLOW ? XATTR_NOFOLLOW : 0);
    }
    uint32_t known = ATTR_CMN_CRTIME | ATTR_CMN_MODTIME | ATTR_CMN_ACCTIME | ATTR_CMN_OWNERID |
                     ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS;
    if ((l->commonattr & ~known) || l->volattr || l->dirattr || l->fileattr || l->forkattr)
        return ovnfs_fail(ENOTSUP);
    OvnfsSetattrReq r = {0};
    const uint8_t *p = buf;
    for (uint32_t bit = 1; bit <= ATTR_CMN_FLAGS; bit <<= 1) {
        if (!(l->commonattr & bit))
            continue;
        if (bit == ATTR_CMN_CRTIME || bit == ATTR_CMN_MODTIME || bit == ATTR_CMN_ACCTIME) {
            struct timespec t;
            if (len < sizeof(t))
                return ovnfs_fail(EINVAL);
            memcpy(&t, p, sizeof(t));
            p += sizeof(t);
            len -= sizeof(t);
            int64_t ns;
            if (t.tv_nsec < 0 || t.tv_nsec >= 1000000000 ||
                __builtin_mul_overflow(t.tv_sec, 1000000000ll, &ns) ||
                __builtin_add_overflow(ns, t.tv_nsec, &ns))
                return ovnfs_fail(EINVAL);
            if (bit == ATTR_CMN_CRTIME) {
                r.birthtime_ns = ns;
                r.valid |= OVNFS_SET_BIRTHTIME;
            } else if (bit == ATTR_CMN_ACCTIME) {
                r.atime_ns = ns;
                r.valid |= OVNFS_SET_ATIME;
            } else {
                r.mtime_ns = ns;
                r.valid |= OVNFS_SET_MTIME;
            }
        } else {
            uint32_t v;
            if (len < 4)
                return ovnfs_fail(EINVAL);
            memcpy(&v, p, 4);
            p += 4;
            len -= 4;
            if (bit == ATTR_CMN_OWNERID) {
                r.uid = v;
                r.valid |= OVNFS_SET_UID;
            } else if (bit == ATTR_CMN_GRPID) {
                r.gid = v;
                r.valid |= OVNFS_SET_GID;
            } else if (bit == ATTR_CMN_FLAGS) {
                r.bsd_flags = v;
                r.valid |= OVNFS_SET_BSD_FLAGS;
            } else {
                r.mode = v;
                r.valid |= OVNFS_SET_MODE;
            }
        }
    }
    return ovnfs_set_attrs(fd, rel, opts & FSOPT_NOFOLLOW, &r);
}
int ovnfs_hook_setattrlistat(int fd, const char *p, void *l, void *b, size_t n, uint32_t opts) {
    if (!g_ovnfs_active || g_ovnfs_in_hook)
        return setattrlistat(fd, p, l, b, n, opts);
    if (opts & (FSOPT_NOFOLLOW_ANY | FSOPT_RESOLVE_BENEATH))
        return ovnfs_fail(ENOTSUP);
    char rel[PATH_MAX], host[PATH_MAX];
    int v = ovnfs_resolve_path(fd, p, !(opts & FSOPT_NOFOLLOW), rel, host);
    return v < 0 ? -1 : v ? change(-1, rel, l, b, n, opts) : setattrlistat(fd, host, l, b, n, opts);
}
int ovnfs_hook_setattrlist(const char *p, void *l, void *b, size_t n, unsigned long opts) {
    return ovnfs_hook_setattrlistat(AT_FDCWD, p, l, b, n, (uint32_t)opts);
}
int ovnfs_hook_fsetattrlist(int fd, void *l, void *b, size_t n, unsigned long opts) {
    if (g_ovnfs_active && !g_ovnfs_in_hook && ovnfs_donor_private(fd))
        return ovnfs_fail(EBADF);
    OfdHandle *o = g_ovnfs_active && !g_ovnfs_in_hook ? ovnfs_fd_acquire(fd) : NULL;
    if (!o)
        return fsetattrlist(fd, l, b, n, opts);
    int rc = change(fd, o->path, l, b, n, opts);
    ovnfs_ofd_release(o);
    return rc;
}
#endif
