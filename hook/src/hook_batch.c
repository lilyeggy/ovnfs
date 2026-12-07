#include "hook_internal.h"
#include "ovnfs_io.h"

/* The wire offset lives only here. Never derive it from a caller's pointer. */
typedef struct {
    uint64_t key;
    uint32_t off, cap;
    const void *busy;
} Lease;
static Lease leases[OVNFS_IO_MAX_LEASES];
static unsigned cursor;
static pthread_mutex_t registry = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t fork_once = PTHREAD_ONCE_INIT;
static int fork_error;

static void freeze(void) {
    pthread_mutex_lock(&registry);
}
static void thaw(void) {
    pthread_mutex_unlock(&registry);
}
static void forget_inherited(void) {
    for (unsigned i = 0; i < OVNFS_IO_MAX_LEASES; ++i) {
        leases[i].off = 0;
        leases[i].busy = NULL;
        /* Preserve keys: even if the child maps a slot at the same address,
         * its first new lease must not make an inherited descriptor valid. */
    }
    thaw();
}
static void install_fork_handlers(void) {
    fork_error = pthread_atfork(freeze, thaw, forget_inherited);
}

static int leave(int cancel, int error) {
    --g_ovnfs_in_hook;
    pthread_setcancelstate(cancel, NULL);
    return error ? ovnfs_fail(error) : 0;
}
static int enter(int *cancel, bool need_transport) {
    if (!g_ovnfs_active)
        return ovnfs_fail(ENOTCONN);
    if (g_ovnfs_in_hook)
        return ovnfs_fail(EDEADLK);
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, cancel);
    ++g_ovnfs_in_hook;
    pthread_once(&fork_once, install_fork_handlers);
    if (fork_error)
        return leave(*cancel, fork_error);
    if (need_transport) {
        if (ovnfs_shm_ensure_attached())
            return leave(*cancel, errno);
        if (!ovnfs_epochs())
            return leave(*cancel, EIO);
    }
    return 0;
}

static Lease *lookup(const ovnfs_io_buffer *b) {
    Lease *l = &leases[b->lease % OVNFS_IO_MAX_LEASES];
    return l->off && l->key == b->lease && l->cap == b->capacity && ovnfs_slab_ptr(l->off) == b->data
               ? l
               : NULL;
}

int ovnfs_io_borrow(size_t minimum, ovnfs_io_buffer *out) {
    if (!out || !minimum)
        return ovnfs_fail(EINVAL);
    if (minimum > OVNFS_IO_MAX_BUFFER)
        return ovnfs_fail(EMSGSIZE);
    int cancel;
    if (enter(&cancel, true))
        return -1;
    uint32_t cap, off = ovnfs_slab_alloc((uint32_t)minimum, &cap);
    if (!off)
        return leave(cancel, errno);
    freeze();
    for (unsigned n = 0; n < OVNFS_IO_MAX_LEASES; ++n) {
        unsigned i = cursor++ % OVNFS_IO_MAX_LEASES;
        Lease *l = &leases[i];
        if (l->off || l->key > UINT64_MAX - OVNFS_IO_MAX_LEASES)
            continue;
        l->key = (l->key ? l->key : i) + OVNFS_IO_MAX_LEASES;
        l->off = off;
        l->cap = cap;
        *out = (ovnfs_io_buffer){.data = ovnfs_slab_ptr(off), .capacity = cap, .lease = l->key};
        thaw();
        return leave(cancel, 0);
    }
    thaw();
    ovnfs_slab_free(off);
    return leave(cancel, ENOBUFS);
}

int ovnfs_io_release(ovnfs_io_buffer *buffer) {
    if (!buffer)
        return ovnfs_fail(EINVAL);
    int cancel;
    if (enter(&cancel, false))
        return -1;
    freeze();
    Lease *l = lookup(buffer);
    int error = !l ? ESTALE : l->busy ? EBUSY : 0;
    uint32_t off = 0;
    if (!error) {
        off = l->off;
        l->off = 0;
        *buffer = (ovnfs_io_buffer){0};
    }
    thaw();
    ovnfs_slab_free(off);
    return leave(cancel, error);
}

typedef struct {
    OfdHandle *ofd;
    Lease *lease;
} Held;
typedef struct {
    OfdHandle *ofd;
    bool writing;
} Guard;

static int validate_fd(const ovnfs_io_request *r, OfdHandle *o) {
    if (!o)
        return EBADF;
    if (r->operation != OVNFS_IO_WRITE && r->operation != OVNFS_IO_READ)
        return EINVAL;
    if (r->file_offset < 0 || !r->buffer)
        return EINVAL;
    if (r->length > (uint64_t)(INT64_MAX - r->file_offset))
        return EOVERFLOW;
    uint32_t flags = atomic_load(&o->open_flags);
    if ((ovnfs_oflags_to_wire(flags) & OVNFS_O_PATH) ||
        (flags & O_ACCMODE) == (r->operation == OVNFS_IO_READ ? O_WRONLY : O_RDONLY))
        return EBADF;
    return o->kind == 1 ? 0 : o->kind == 2 ? EISDIR : EINVAL;
}

/* Both endpoints were bounded before addition. Empty intervals never conflict. */
static bool overlaps(uint64_t a, size_t an, uint64_t b, size_t bn) {
    return an && bn && a < b + bn && b < a + an;
}
static int pin(ovnfs_io_request *rs, Held *held, size_t i) {
    ovnfs_io_request *r = rs + i;
    Lease *l = lookup(r->buffer);
    if (!l)
        return ESTALE;
    if (r->buffer_offset > l->cap || r->length > l->cap - r->buffer_offset)
        return EINVAL;
    if (l->busy && l->busy != held)
        return EBUSY;
    OfdHandle *o = held[i].ofd;
    for (size_t j = 0; j < i; ++j) {
        if (!held[j].lease)
            continue;
        ovnfs_io_request *p = rs + j;
        OfdHandle *other = held[j].ofd;
        if (l == held[j].lease && (r->operation == OVNFS_IO_READ || p->operation == OVNFS_IO_READ) &&
            overlaps(r->buffer_offset, r->length, p->buffer_offset, p->length))
            return EINVAL;
        if (o->node_id == other->node_id && o->checkout_slot == other->checkout_slot &&
            (r->operation == OVNFS_IO_WRITE || p->operation == OVNFS_IO_WRITE) &&
            overlaps((uint64_t)r->file_offset, r->length, (uint64_t)p->file_offset, p->length))
            return EINVAL;
    }
    held[i].lease = l;
    l->busy = held;
    return 0;
}

/* Match the global pointer order used by ordinary multi-OFD copy operations. */
static void add_guard(Guard *guards, unsigned *n, OfdHandle *o, bool writing) {
    unsigned j = 0;
    while (j < *n && (uintptr_t)guards[j].ofd < (uintptr_t)o)
        ++j;
    if (j < *n && guards[j].ofd == o) {
        guards[j].writing |= writing;
    } else {
        memmove(guards + j + 1, guards + j, (*n - j) * sizeof(*guards));
        guards[j] = (Guard){.ofd = o, .writing = writing};
        ++*n;
    }
}

int ovnfs_io_submit(ovnfs_io_request *rs, size_t count) {
    if (!rs || !count)
        return ovnfs_fail(EINVAL);
    if (count > OVNFS_IO_MAX_BATCH)
        return ovnfs_fail(E2BIG);
    int cancel;
    if (enter(&cancel, true))
        return -1;

    Held held[OVNFS_IO_MAX_BATCH] = {0};
    for (size_t i = 0; i < count; ++i) {
        held[i].ofd = ovnfs_fd_acquire(rs[i].fd);
        rs[i].result = -validate_fd(rs + i, held[i].ofd);
    }
    freeze();
    for (size_t i = 0; i < count; ++i) {
        if (!rs[i].result)
            rs[i].result = -pin(rs, held, i);
    }
    thaw();

    Guard guards[OVNFS_IO_MAX_BATCH];
    unsigned ng = 0;
    for (size_t i = 0; i < count; ++i) {
        if (held[i].lease && rs[i].length)
            add_guard(guards, &ng, held[i].ofd, rs[i].operation == OVNFS_IO_WRITE);
    }
    for (unsigned j = 0; j < ng; ++j)
        pthread_mutex_lock(&guards[j].ofd->io_lock);
    /* An earlier ordinary write may have used a different fd for this inode. */
    if (ng)
        ovnfs_shm_drain_all();
    for (unsigned j = 0; j < ng; ++j) {
        OfdHandle *o = guards[j].ofd;
        if (ovnfs_ofd_barrier(o)) {
            int error = errno;
            for (size_t i = 0; i < count; ++i)
                if (held[i].ofd == o && held[i].lease && rs[i].length)
                    rs[i].result = -error;
        } else if (guards[j].writing)
            ovnfs_ra_discard(o);
    }

    OvnfsSqe sq[OVNFS_IO_MAX_BATCH];
    OvnfsCqe cq[OVNFS_IO_MAX_BATCH];
    unsigned index[OVNFS_IO_MAX_BATCH], n = 0;
    for (size_t i = 0; i < count; ++i) {
        if (rs[i].result || !rs[i].length)
            continue;
        sq[n] = (OvnfsSqe){.opcode = rs[i].operation == OVNFS_IO_WRITE ? OP_WRITE : OP_READ,
                           .ofd_id = held[i].ofd->ofd_id,
                           .offset = (uint64_t)rs[i].file_offset,
                           .data_off = held[i].lease->off + (uint32_t)rs[i].buffer_offset,
                           .data_len = (uint32_t)rs[i].length};
        /* A pre-publication failure leaves the completion array untouched. */
        cq[n].cid = UINT32_MAX;
        index[n++] = (unsigned)i;
    }
    if (n) {
        int error = ovnfs_shm_submit_batch_sync(-1, sq, n, cq) ? errno : 0;
        for (unsigned j = 0; j < n; ++j) {
            ssize_t result;
            if (cq[j].cid == UINT32_MAX)
                result = -(error ? error : EPROTO);
            else if (cq[j].res_len > sq[j].data_len)
                result = -EPROTO;
            else if (cq[j].res_len || !cq[j].status)
                result = cq[j].res_len;
            else
                result = -ovnfs_errno_from_wire(cq[j].status);
            rs[index[j]].result = result;
        }
    }
    while (ng)
        pthread_mutex_unlock(&guards[--ng].ofd->io_lock);
    freeze();
    for (size_t i = 0; i < count; ++i)
        if (held[i].lease)
            held[i].lease->busy = NULL;
    thaw();
    for (size_t i = 0; i < count; ++i)
        ovnfs_ofd_release(held[i].ofd);
    return leave(cancel, 0);
}
