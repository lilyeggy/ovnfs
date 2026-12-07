#include "hook_internal.h"
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>

#define MAX_Q 17u
#define MAX_FDS (MAX_Q + 2u)
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#define REAL OVNFS_REAL

typedef struct {
    uint32_t next, slab, length;
    OfdHandle *ofd;
    OvnfsPrefetch *prefetch;
    OvnfsCqe *result;
    unsigned *remaining;
} Pending;
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    OvnfsQpCtrl *ctrl;
    OvnfsSqe *sq;
    OvnfsCqe *cq;
    Pending *pending;
    uint32_t first, depth, used, writes;
    _Atomic int fd;
    _Atomic uint64_t generation;
    bool leader, dead;
} Queue;
typedef struct {
    uint32_t base, size, count;
    _Atomic uint32_t available;
    _Atomic uint64_t head;
    _Atomic uint32_t *next;
} Pool;
static pthread_mutex_t session_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(OvnfsShmSuperblock *) super;
static _Atomic int sock = -1;
static uint32_t sequence, num_q;
static _Atomic unsigned next_q;
static _Atomic uint32_t active_writes;
static _Atomic bool disconnected;
static _Atomic uint64_t next_liveness_check;
static uint64_t ticks(void);
static _Thread_local int tls_qid = -1;
static Pool pools[5];
static _Alignas(128) Queue queues[MAX_Q];

static uint32_t u32(const void *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint64_t u64(const void *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
static void put32(void *p, uint32_t v) {
    memcpy(p, &v, 4);
}
static void put64(void *p, uint64_t v) {
    memcpy(p, &v, 8);
}
static int fdflags(int fd, bool nonblock) {
    if (REAL(fcntl)(fd, F_SETFD, FD_CLOEXEC) < 0)
        return -1;
    if (nonblock && REAL(fcntl)(fd, F_SETFL, O_NONBLOCK) < 0)
        return -1;
#ifdef SO_NOSIGPIPE
    if (nonblock) {
        int one = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)))
            return -1;
    }
#endif
    return 0;
}
static int private_fd(int fd) {
    if (fd < 0 || fd >= 3)
        return fd;
    int high = REAL(fcntl)(fd, F_DUPFD_CLOEXEC, 3);
    int e = errno;
    REAL(close)(fd);
    errno = e;
    return high;
}
bool ovnfs_shm_private_fd(int fd) {
    if (fd < 0)
        return false;
    if (fd == atomic_load(&sock))
        return true;
    if (atomic_load(&super))
        for (unsigned i = 0; i < num_q; i++)
            if (queues[i].fd == fd)
                return true;
    return false;
}
int ovnfs_shm_relocate_private_fd(int fd) {
    if (fd < 0)
        return 0;
    if (ovnfs_fd_relocate_sentinel(fd) < 0)
        return -1;
    int r = 0;
    pthread_mutex_lock(&session_mu);
    if (fd == sock) {
        int n = REAL(fcntl)(fd, F_DUPFD_CLOEXEC, 3);
        if (n < 0)
            r = -1;
        else {
            sock = n;
            REAL(close)(fd);
        }
    } else
        for (unsigned i = 0; i < num_q; i++) {
            Queue *q = queues + i;
            if (fd != q->fd)
                continue;
            pthread_mutex_lock(&q->lock);
            int n = REAL(fcntl)(fd, F_DUPFD_CLOEXEC, 3);
            if (n < 0)
                r = -1;
            else {
                q->fd = n;
                q->generation++;
                REAL(close)(fd);
            }
            pthread_mutex_unlock(&q->lock);
            break;
        }
    pthread_mutex_unlock(&session_mu);
    return r;
}
/* Under OVNFS_HOOK_DEBUG, names a transport failure and its errno on stderr
 * before the caller reports it as EIO. errno is left as it was. */
static void trace(const char *what, int e) {
    if (!g_ovnfs_debug)
        return;
    int saved = errno;
    char line[256];
    int n = snprintf(line, sizeof(line), "ovnfs hook[%d]: %s: %s\n", (int)getpid(), what, strerror(e));
    if (n > 0)
        (void)!REAL(write)(STDERR_FILENO, line, n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
    errno = saved;
}
static int connect_control(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    size_t n = strnlen(g_ovnfs_sock, sizeof(a.sun_path));
    if (!n || n >= sizeof(a.sun_path))
        return ovnfs_fail(n ? ENAMETOOLONG : ENOENT);
    memcpy(a.sun_path, g_ovnfs_sock, n + 1);
    int fd = private_fd(socket(AF_UNIX, SOCK_STREAM, 0));
    if (fd < 0)
        return -1;
    if (fdflags(fd, false) < 0)
        goto fail;
#ifdef SO_NOSIGPIPE
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)))
        goto fail;
#endif
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)))
        goto fail;
#ifdef __APPLE__
    uid_t uid;
    gid_t gid;
    if (getpeereid(fd, &uid, &gid) < 0)
        goto fail;
    if (uid != geteuid()) {
        errno = EPERM;
        goto fail;
    }
#else
    struct ucred peer;
    socklen_t plen = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &plen) < 0)
        goto fail;
    if (peer.uid != geteuid()) {
        errno = EPERM;
        goto fail;
    }
#endif
    return fd;
fail:
    {
        int e = errno;
        trace("connecting to the daemon", e);
        REAL(close)(fd);
        return ovnfs_fail(e);
    }
}
/* The stream can fragment anywhere; receive rights with the first header byte. */
static int rpc(uint16_t op, const void *req, uint32_t len, void *reply, size_t cap, int fds[MAX_FDS],
               unsigned *nfds) {
    OvnfsCtrlHdr h = {OVNFS_CTRL_MAGIC, op, 0, ++sequence, len}, r;
    struct iovec iov[2] = {{&h, sizeof(h)}, {(void *)req, len}};
    struct msghdr m = {.msg_iov = iov, .msg_iovlen = 2};
    ssize_t n;
    if (sock < 0)
        return ovnfs_fail(ENOTCONN);
    *nfds = 0;
    while (m.msg_iovlen) {
        do {
            n = sendmsg(sock, &m, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n <= 0)
            goto broken;
        while (m.msg_iovlen && (size_t)n >= m.msg_iov->iov_len) {
            n -= (ssize_t)m.msg_iov->iov_len;
            m.msg_iov++;
            m.msg_iovlen--;
        }
        if (n) {
            m.msg_iov->iov_base = (char *)m.msg_iov->iov_base + n;
            m.msg_iov->iov_len -= (size_t)n;
        }
    }
    union {
        struct cmsghdr align;
        char data[CMSG_SPACE(MAX_FDS * sizeof(int))];
    } anc;
    iov[0] = (struct iovec){&r, sizeof(r)};
    m = (struct msghdr){
        .msg_iov = iov, .msg_iovlen = 1, .msg_control = anc.data, .msg_controllen = sizeof(anc.data)};
    int rxflags = 0;
#ifdef MSG_CMSG_CLOEXEC
    rxflags = MSG_CMSG_CLOEXEC;
#endif
    do {
        n = recvmsg(sock, &m, rxflags);
    } while (n < 0 && errno == EINTR);
    if (n <= 0)
        goto broken;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
            continue;
        unsigned k = (unsigned)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        if (k > MAX_FDS - *nfds)
            goto broken;
        memcpy(fds + *nfds, CMSG_DATA(c), k * sizeof(int));
        *nfds += k;
    }
    if (m.msg_flags & MSG_CTRUNC)
        goto broken;
    size_t off = (size_t)n;
    while (off < sizeof(r)) {
        n = recv(sock, (char *)&r + off, sizeof(r) - off, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            goto broken;
        off += (size_t)n;
    }
    if (r.magic != h.magic || r.op != op || r.seq != h.seq || r.payload_len < 4 || r.payload_len > cap)
        goto broken;
    for (off = 0; off < r.payload_len; off += (size_t)n) {
        do {
            n = recv(sock, (char *)reply + off, r.payload_len - off, 0);
        } while (n < 0 && errno == EINTR);
        if (n <= 0)
            goto broken;
    }
    int err = ovnfs_errno_from_wire(u32(reply));
    if (!err)
        return (int)r.payload_len;
    while (*nfds)
        REAL(close)(fds[--*nfds]);
    return ovnfs_fail(err);
broken:
    trace("control request broke", errno);
    while (*nfds)
        REAL(close)(fds[--*nfds]);
    REAL(close)(sock);
    sock = -1;
    return ovnfs_fail(EIO);
}
static bool inside(uint64_t off, uint64_t bytes, uint64_t start, uint64_t end) {
    return off >= start && off <= end && bytes <= end - off;
}
static void cleanup(OvnfsShmSuperblock *s, size_t size, bool child) {
    for (unsigned i = 0; i < num_q; i++) {
        Queue *q = &queues[i];
        if (q->fd >= 0)
            REAL(close)(q->fd);
        if (!child) {
            pthread_mutex_destroy(&q->lock);
            pthread_cond_destroy(&q->ready);
        }
        free(q->pending);
        memset(q, 0, sizeof(*q));
    }
    num_q = 0;
    for (unsigned i = 0; i < 5; i++) {
        free(pools[i].next);
        pools[i].next = NULL;
    }
    if (s)
        REAL(munmap)(s, size);
    if (sock >= 0) {
        REAL(close)(sock);
        sock = -1;
    }
}
static int attach_locked(const uint8_t *token) {
    uint8_t req[48] = {0}, rep[32 + PATH_MAX];
    int fds[MAX_FDS];
    unsigned nfds = 0;
    OvnfsShmSuperblock *s = NULL;
    size_t size = 0;
    int e = EPROTO;
    if (super)
        return 0;
    if ((sock = connect_control()) < 0)
        return -1;
    put32(req, OVNFS_ABI_MAJOR | (OVNFS_ABI_MINOR << 16));
    put32(req + 4, (uint32_t)getpid());
    put32(req + 8, geteuid());
    put32(req + 12, getegid());
    if (token)
        memcpy(req + 32, token, 16);
    int n = rpc(token ? CTRL_OP_FORK_INHERIT : CTRL_OP_ATTACH, req, token ? 48 : 32, rep, sizeof(rep),
                fds, &nfds);
    if (n < 0) {
        e = errno;
        goto bad;
    }
    if (n < 32 || u32(rep + 24) != (unsigned)n - 32 || !u32(rep + 4) || u32(rep + 4) >= MAX_Q ||
        nfds != 3 + u32(rep + 4))
        goto bad;
    if ((size = u64(rep + 16)) < sizeof(*s) + sizeof(OvnfsEpochPage) || size > UINT32_MAX)
        goto bad;
    struct stat st;
    if (REAL(fstat)(fds[0], &st) || (uint64_t)st.st_size < size || REAL(fstat)(fds[1], &st) ||
        (uint64_t)st.st_size < sizeof(OvnfsEpochPage))
        goto bad;
    s = REAL(mmap)(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
    if (s == MAP_FAILED) {
        e = errno;
        s = NULL;
        goto bad;
    }
    if (s->magic != OVNFS_SHM_MAGIC || s->abi_major != OVNFS_ABI_MAJOR || s->region_size != size ||
        s->session_id != u64(rep + 8) || s->num_io_qps != u32(rep + 4) || s->epoch_off != sizeof(*s) ||
        s->epoch_size != sizeof(OvnfsEpochPage))
        goto bad;
    char *base = (char *)s;
    OvnfsEpochPage *ep =
        REAL(mmap)(base + s->epoch_off, s->epoch_size, PROT_READ, MAP_SHARED | MAP_FIXED, fds[1], 0);
    if (ep == MAP_FAILED) {
        e = errno;
        goto bad;
    }
    REAL(close)(fds[0]);
    fds[0] = -1;
    REAL(close)(fds[1]);
    fds[1] = -1;
    if (ep->magic != OVNFS_EPOCH_MAGIC || ep->version != OVNFS_ABI_MAJOR ||
        ep->epoch_origin != s->epoch_origin || ep->slot_count != OVNFS_SLOT_COUNT ||
        ep->bucket_count != OVNFS_BUCKET_COUNT)
        goto bad;
    unsigned nq = s->num_io_qps + 1;
    if (s->qp_ctrl_stride != sizeof(OvnfsQpCtrl) || s->qp_ctrl_off % 128 ||
        !inside(s->qp_ctrl_off, nq * sizeof(OvnfsQpCtrl), s->epoch_off + s->epoch_size, size) ||
        !inside(s->rings_off, s->rings_size, s->qp_ctrl_off + nq * sizeof(OvnfsQpCtrl), size) ||
        !inside(s->slab_off, s->slab_size, (uint64_t)s->rings_off + s->rings_size, size) ||
        s->slab_off % 8 || s->slab_size < sizeof(OvnfsSlabHeader))
        goto bad;
    OvnfsSlabHeader *sh = (void *)(base + s->slab_off);
    if (sh->magic != OVNFS_SLAB_MAGIC || sh->num_classes != 4)
        goto bad;
    const uint32_t sizes[] = {4096, 65536, 262144, 1048576, 256};
    for (unsigned i = 0; i < 5; i++) {
        Pool *p = &pools[i];
        p->base = i == 4 ? sh->sgl_arena_off : sh->classes[i].base_off;
        p->count = i == 4 ? sh->sgl_arena_size / 256 : sh->classes[i].slot_count;
        p->size = sizes[i];
        if ((i < 4 && sh->classes[i].slot_size != p->size) ||
            (p->count && (!inside(p->base, (uint64_t)p->size * p->count, s->slab_off + sizeof(*sh),
                                  (uint64_t)s->slab_off + s->slab_size) ||
                          p->base % 8)))
            goto bad;
        p->next = calloc(p->count, sizeof(*p->next));
        if (!p->next && p->count) {
            e = ENOMEM;
            goto bad;
        }
        for (unsigned j = 0; j < p->count; j++)
            atomic_init(p->next + j, j + 1 < p->count ? j + 1 : UINT32_MAX);
        atomic_init(&p->head, p->count ? 0 : UINT32_MAX);
        atomic_init(&p->available, p->count);
    }
    for (unsigned i = 0; i < nq; i++) {
        Queue *q = &queues[i];
        OvnfsQpCtrl *c = (void *)(base + s->qp_ctrl_off + i * s->qp_ctrl_stride);
        uint32_t sd = c->sq_mask + 1, cd = c->cq_mask + 1;
        if (!sd || !cd || (sd & (sd - 1)) || (cd & (cd - 1)) || c->qp_id != i ||
            (c->sq_ring_off | c->cq_ring_off) % 8 ||
            !inside(c->sq_ring_off, (uint64_t)sd * 64, s->rings_off,
                    (uint64_t)s->rings_off + s->rings_size) ||
            !inside(c->cq_ring_off, (uint64_t)cd * 32, s->rings_off,
                    (uint64_t)s->rings_off + s->rings_size))
            goto bad;
        fds[2 + i] = private_fd(fds[2 + i]);
        if (fds[2 + i] < 0 || fdflags(fds[2 + i], true)) {
            e = errno;
            goto bad;
        }
        q->depth = sd < cd ? sd : cd;
        q->pending = calloc(q->depth, sizeof(Pending));
        if (!q->pending) {
            e = ENOMEM;
            goto bad;
        }
        pthread_mutex_init(&q->lock, NULL);
        pthread_cond_init(&q->ready, NULL);
        q->fd = fds[2 + i];
        fds[2 + i] = -1;
        q->ctrl = c;
        q->sq = (void *)(base + c->sq_ring_off);
        q->cq = (void *)(base + c->cq_ring_off);
        for (unsigned j = 0; j < q->depth; j++)
            q->pending[j].next = j + 1;
        num_q++;
    }
    /* The daemon may have marked this unacknowledged transfer expired. */
    uint32_t attaching = 0;
    if (!atomic_compare_exchange_strong(&s->client_state, &attaching, 1) || s->daemon_state != 1) {
        e = ESTALE;
        goto bad;
    }
    atomic_store(&super, s);
    return 0;
bad:
    trace("attaching to the daemon", e);
    for (unsigned i = 0; i < nfds; i++)
        if (fds[i] >= 0)
            REAL(close)(fds[i]);
    cleanup(s, size, false);
    return ovnfs_fail(e);
}
int ovnfs_shm_ensure_attached(void) {
    if (atomic_load_explicit(&super, memory_order_acquire))
        return 0;
    pthread_mutex_lock(&session_mu);
    int r = attach_locked(NULL);
    pthread_mutex_unlock(&session_mu);
    return r;
}
int ovnfs_shm_attach_inherit(const uint8_t token[16]) {
    pthread_mutex_lock(&session_mu);
    int r = attach_locked(token);
    pthread_mutex_unlock(&session_mu);
    return r;
}
static bool peer_alive(bool strict) {
    Queue *q = &queues[0];
    uint64_t generation = atomic_load(&q->generation);
    int fd = atomic_load(&q->fd);
    if (strict) {
        /* The admin doorbell is normally idle. Peek, never consume a wake.
         * EAGAIN means the peer is still connected; EOF is terminal. */
        char byte;
        int saved = errno;
        ssize_t n = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        int e = errno;
        errno = saved;
        if (generation != atomic_load(&q->generation))
            return false;
        if (n < 0 && (e == EAGAIN || e == EWOULDBLOCK))
            return true;
        if (!n) {
            trace("the daemon closed the admin queue", EIO);
            disconnected = true;
            return false;
        }
        if (n < 0)
            return false;
        /* Pending bytes on a half-closed socket do not establish liveness. */
    }
    struct pollfd p = {.fd = fd, .events = 0};
    int n = poll(&p, 1, 0);
    if (generation != atomic_load(&q->generation))
        return !strict;
    if (n > 0 && (p.revents & (POLLHUP | POLLERR | POLLNVAL))) {
        trace("the daemon closed the admin queue", EIO);
        disconnected = true;
        return false;
    }
    return n >= 0 || !strict;
}
const OvnfsEpochPage *ovnfs_epochs(void) {
    OvnfsShmSuperblock *s = super;
    if (!s || atomic_load(&disconnected) || s->daemon_state == 3)
        return NULL;
    uint64_t now = ticks(), next = atomic_load_explicit(&next_liveness_check, memory_order_relaxed);
    if (now >= next && atomic_compare_exchange_strong(&next_liveness_check, &next, now + 250000000) &&
        !peer_alive(false))
        return NULL;
    return (void *)((char *)s + s->epoch_off);
}
const OvnfsEpochPage *ovnfs_route_epochs(bool check_peer) {
    OvnfsShmSuperblock *s = super;
    if (!s || !(s->features & OVNFS_FEAT_READ_ROUTE) || s->daemon_state != 1 || disconnected ||
        (check_peer && !peer_alive(true)))
        return NULL;
    return (void *)((char *)s + s->epoch_off);
}
uint32_t ovnfs_shm_mount_dev_id(void) {
    OvnfsShmSuperblock *s = super;
    return s ? s->mount_dev_id : 0;
}
void *ovnfs_slab_ptr(uint32_t off) {
    return off ? (char *)atomic_load(&super) + off : NULL;
}
static uint32_t pop(Pool *p) {
    uint64_t h = atomic_load(&p->head);
    while ((uint32_t)h != UINT32_MAX) {
        uint32_t i = (uint32_t)h;
        uint64_t next = ((h + ((uint64_t)1 << 32)) & ~(uint64_t)UINT32_MAX) | atomic_load(&p->next[i]);
        if (atomic_compare_exchange_weak(&p->head, &h, next)) {
            atomic_fetch_sub(&p->available, 1);
            return p->base + i * p->size;
        }
    }
    return 0;
}
void ovnfs_slab_free(uint32_t off) {
    if (!off)
        return;
    for (unsigned j = 0; j < 5; j++) {
        Pool *p = &pools[j];
        uint32_t i = (off - p->base) / p->size;
        if (off < p->base || i >= p->count || (off - p->base) % p->size)
            continue;
        uint64_t h = atomic_load(&p->head);
        atomic_fetch_add(&p->available, 1);
        do {
            atomic_store(&p->next[i], (uint32_t)h);
        } while (!atomic_compare_exchange_weak(&p->head, &h,
                                               ((h + ((uint64_t)1 << 32)) & ~(uint64_t)UINT32_MAX) | i));
        return;
    }
}
static void finish(Queue *q, uint32_t id, const OvnfsCqe *res) {
    Pending *p = q->pending + id;
    if (p->result) {
        *p->result = *res;
        --*p->remaining;
    } else if (p->ofd) {
        int e = ovnfs_errno_from_wire(res->status);
        if (!e && res->res_len != p->length)
            e = EIO;
        int32_t zero = 0;
        if (e)
            atomic_compare_exchange_strong(&p->ofd->deferred_err, &zero, e);
        ovnfs_slab_free(p->slab);
        atomic_fetch_sub(&p->ofd->inflight_writes, 1);
        q->writes--;
        atomic_fetch_sub(&active_writes, 1);
    } else {
        OvnfsPrefetch *r = p->prefetch;
        r->error = ovnfs_errno_from_wire(res->status);
        if (res->res_len > r->cap)
            r->error = EPROTO;
        r->len = r->error ? 0 : res->res_len;
        if (r->len)
            memcpy(r->bytes, ovnfs_slab_ptr(p->slab), r->len);
        ovnfs_slab_free(p->slab);
        atomic_store(&r->busy, false);
    }
    *p = (Pending){.next = q->first};
    q->first = id;
    q->used--;
}
static void kill_queue(Queue *q) {
    atomic_store(&disconnected, true);
    q->dead = true;
    for (unsigned i = 0; i < q->depth; i++) {
        Pending *p = q->pending + i;
        if (p->result || p->ofd || p->prefetch)
            finish(q, i, &(OvnfsCqe){.cid = i, .status = OVNFS_EIO});
    }
    pthread_cond_broadcast(&q->ready);
}
static unsigned reap(Queue *q) {
    uint32_t h = atomic_load(&q->ctrl->cq_head), start = h, mask = q->ctrl->cq_mask;
    while (q->used) {
        OvnfsCqe *c = &q->cq[h & mask];
        uint32_t fp = atomic_load_explicit(&c->flags_phase, memory_order_acquire);
        if ((fp & 1) != (((h / (mask + 1)) & 1) ^ 1))
            break;
        if (c->cid >= q->depth ||
            (!q->pending[c->cid].ofd && !q->pending[c->cid].result && !q->pending[c->cid].prefetch)) {
            trace("a completion names no pending command", EPROTO);
            kill_queue(q);
            break;
        }
        finish(q, c->cid, c);
        h++;
    }
    if (h != start) {
        atomic_store_explicit(&q->ctrl->cq_head, h, memory_order_release);
        pthread_cond_broadcast(&q->ready);
    }
    return h - start;
}
static void relax_cpu(void) {
#if defined(__aarch64__)
    __asm__ volatile("isb" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
}
static uint64_t ticks(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
/* Only the leader arms/drains the wake socket. Followers sleep on local progress. */
static void progress(Queue *q) {
    if (reap(q) || !q->used || q->dead)
        return;
    if (q->leader) {
        pthread_cond_wait(&q->ready, &q->lock);
        return;
    }
    q->leader = true;
    uint64_t end = ticks() + 30000;
    while (ticks() < end) {
        if (reap(q))
            goto done;
        relax_cpu();
    }
    atomic_store(&q->ctrl->cq_wake_state, OVNFS_WAKE_SLEEPING);
    if (!reap(q) && q->used) {
        uint64_t generation = q->generation;
        struct pollfd p = {.fd = q->fd, .events = POLLIN};
        pthread_mutex_unlock(&q->lock);
        int n = poll(&p, 1, 250);
        int e = errno;
        pthread_mutex_lock(&q->lock);
        bool dead = generation == q->generation &&
                    ((n < 0 && e != EINTR) || (p.revents & (POLLHUP | POLLERR | POLLNVAL)));
        if (generation == q->generation && n > 0 && (p.revents & POLLIN)) {
            char buf[128];
            if (recv(q->fd, buf, sizeof(buf), 0) == 0)
                dead = true;
        }
        reap(q);
        if (dead || atomic_load(&super)->daemon_state == 3 || q->ctrl->qp_flags) {
            trace(dead ? "the wake socket closed" : "the daemon ended the queue", EIO);
            kill_queue(q);
        }
    }
    atomic_store(&q->ctrl->cq_wake_state, OVNFS_WAKE_ACTIVE);
done:
    q->leader = false;
    pthread_cond_broadcast(&q->ready);
}
static uint32_t slab_take(unsigned min, uint32_t *actual) {
    for (unsigned i = 0; i < 4; i++)
        if (pools[i].size >= min) {
            uint32_t off = pop(&pools[i]);
            if (off) {
                if (actual)
                    *actual = pools[i].size;
                return off;
            }
        }
    return 0;
}
uint32_t ovnfs_sgl_alloc(void) {
    if (ovnfs_shm_ensure_attached())
        return 0;
    uint32_t x = pop(&pools[4]);
    if (!x)
        errno = ENOMEM;
    return x;
}
uint32_t ovnfs_slab_alloc(uint32_t min, uint32_t *actual) {
    if (ovnfs_shm_ensure_attached())
        return 0;
    uint32_t off = slab_take(min, actual);
    if (off)
        return off;
    for (unsigned i = 0; i < num_q; i++) {
        Queue *q = &queues[i];
        pthread_mutex_lock(&q->lock);
        reap(q);
        pthread_mutex_unlock(&q->lock);
    }
    if ((off = slab_take(min, actual)))
        return off;
    for (unsigned i = 0; i < num_q; i++) {
        Queue *q = &queues[i];
        pthread_mutex_lock(&q->lock);
        bool recyclable = false;
        for (unsigned j = 0; q->used && j < q->depth; j++)
            if (q->pending[j].slab) {
                recyclable = true;
                break;
            }
        if (recyclable)
            progress(q);
        pthread_mutex_unlock(&q->lock);
        if ((off = slab_take(min, actual)))
            return off;
    }
    errno = min > 1048576 ? EMSGSIZE : ENOMEM;
    return 0;
}
/* A bulk transfer need not wait for a particular size class. Prefer a single
 * command, but make progress with a smaller buffer on a busy or small arena. */
uint32_t ovnfs_io_slab(uint32_t *length) {
    if (ovnfs_shm_ensure_attached())
        return 0;
    uint32_t off = slab_take(*length, NULL);
    if (off)
        return off;
    for (unsigned i = 4; i-- > 0;) {
        if (pools[i].size < *length && (off = pop(&pools[i]))) {
            *length = pools[i].size;
            return off;
        }
    }
    uint32_t actual;
    off = ovnfs_slab_alloc(1, &actual);
    if (off && *length > actual)
        *length = actual;
    return off;
}
static int qid(int hint) {
    if (hint >= 0)
        return hint;
    if (tls_qid < 0)
        tls_qid = (int)(1 + atomic_fetch_add(&next_q, 1) % (num_q - 1));
    return tls_qid;
}
static int submit(unsigned idx, OvnfsSqe *sq, unsigned count, OvnfsCqe *cq, OfdHandle *ofd,
                  OvnfsPrefetch *pr) {
    if (idx >= num_q || !count)
        return ovnfs_fail(EINVAL);
    Queue *q = queues + idx;
    if (count > q->depth)
        return ovnfs_fail(E2BIG);
    int cancel;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel);
    pthread_mutex_lock(&q->lock);
    unsigned remain = count;
    uint32_t tail;
    reap(q);
    if (ofd && q->writes) {
        for (unsigned j = 0; j < 4; j++) {
            Pool *p = &pools[j];
            if (p->count && sq->data_off >= p->base && (sq->data_off - p->base) / p->size < p->count &&
                atomic_load(&p->available) < p->count / 4) {
                progress(q);
                break;
            }
        }
    }
    for (;;) {
        if (q->dead || disconnected || atomic_load(&super)->daemon_state == 3) {
            trace("the daemon ended this session", EIO);
            kill_queue(q);
            errno = EIO;
            goto fail;
        }
        tail = atomic_load(&q->ctrl->sq_tail);
        if (count <= q->depth - q->used && (!ofd || q->used < (q->depth * 3 + 3) / 4) &&
            (tail - atomic_load(&q->ctrl->sq_head)) + count <= q->ctrl->sq_mask + 1)
            break;
        progress(q);
    }
    for (unsigned i = 0; i < count; i++) {
        uint32_t id = q->first;
        Pending *p = q->pending + id;
        q->first = p->next;
        q->used++;
        *p = (Pending){.ofd = ofd,
                       .prefetch = pr,
                       .remaining = &remain,
                       .result = cq ? cq + i : NULL,
                       .length = sq[i].data_len,
                       .slab = cq ? 0 : sq[i].data_off};
        if (ofd) {
            q->writes++;
            atomic_fetch_add(&active_writes, 1);
            atomic_fetch_add(&ofd->inflight_writes, 1);
        }
        if (pr) {
            pr->queue = (int)idx;
            atomic_store(&pr->busy, true);
        }
        sq[i].cid = id;
        q->sq[(tail + i) & q->ctrl->sq_mask] = sq[i];
    }
    atomic_store(&q->ctrl->sq_tail, tail + count);
    uint32_t sleeping = OVNFS_WAKE_SLEEPING;
    if (atomic_load(&q->ctrl->sq_wake_state) == sleeping &&
        atomic_compare_exchange_strong(&q->ctrl->sq_wake_state, &sleeping, OVNFS_WAKE_ACTIVE)) {
        char tok = 1;
        ssize_t n;
        do {
            n = send(q->fd, &tok, 1, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            trace("waking the daemon", errno);
            kill_queue(q);
        }
    }
    /* Admission, not completion, is the visibility boundary for other frontends. */
    if (ofd) {
        uint64_t deadline = ticks() + 30000;
        while ((int32_t)(atomic_load(&q->ctrl->sq_head) - (tail + count)) < 0 && !q->dead) {
            if (ticks() < deadline) {
                relax_cpu();
                continue;
            }
            uint64_t generation = q->generation;
            struct pollfd p = {.fd = q->fd, .events = POLLIN};
            pthread_mutex_unlock(&q->lock);
            int k = poll(&p, 1, 1);
            pthread_mutex_lock(&q->lock);
            if ((generation == q->generation &&
                 ((k < 0 && errno != EINTR) || (p.revents & (POLLHUP | POLLERR | POLLNVAL)))) ||
                atomic_load(&super)->daemon_state == 3 || q->ctrl->qp_flags)
                kill_queue(q);
        }
    }
    if (cq)
        while (remain)
            progress(q);
    pthread_mutex_unlock(&q->lock);
    pthread_setcancelstate(cancel, NULL);
    if (cq)
        for (unsigned i = 0; i < count; i++)
            if (cq[i].status)
                return ovnfs_fail(ovnfs_errno_from_wire(cq[i].status));
    return 0;
fail:
    pthread_mutex_unlock(&q->lock);
    pthread_setcancelstate(cancel, NULL);
    return -1;
}
int ovnfs_shm_submit_batch_sync(int hint, OvnfsSqe *sq, uint32_t count, OvnfsCqe *cq) {
    if (ovnfs_shm_ensure_attached())
        return -1;
    return submit(qid(hint), sq, count, cq, NULL, NULL);
}
int ovnfs_shm_submit_sync(int hint, OvnfsSqe *sq, OvnfsCqe *cq) {
    OvnfsCqe local;
    return ovnfs_shm_submit_batch_sync(hint, sq, 1, cq ? cq : &local);
}
int ovnfs_shm_submit_async_write(OfdHandle *ofd, OvnfsSqe *sq, uint32_t slab) {
    sq->flags |= OVNFS_SQE_ASYNC;
    sq->data_off = slab;
    return submit(1 + ofd->ofd_id % (num_q - 1), sq, 1, NULL, ofd, NULL);
}
void ovnfs_shm_drain_ofd(OfdHandle *ofd) {
    if (!atomic_load(&ofd->inflight_writes))
        return;
    Queue *q = &queues[1 + ofd->ofd_id % (num_q - 1)];
    pthread_mutex_lock(&q->lock);
    while (atomic_load(&ofd->inflight_writes))
        progress(q);
    pthread_mutex_unlock(&q->lock);
}
void ovnfs_shm_drain_all(void) {
    if (!atomic_load(&active_writes))
        return;
    for (unsigned i = 1; i < num_q; i++) {
        Queue *q = queues + i;
        pthread_mutex_lock(&q->lock);
        while (q->writes)
            progress(q);
        pthread_mutex_unlock(&q->lock);
    }
}
int ovnfs_prefetch_start(OvnfsPrefetch *p, uint64_t id, uint64_t offset) {
    uint32_t slab = slab_take(p->cap, NULL);
    if (!slab)
        return ovnfs_fail(ENOMEM);
    OvnfsSqe sq = {
        .opcode = OP_READ, .ofd_id = id, .offset = offset, .data_off = slab, .data_len = p->cap};
    if (submit(qid(-1), &sq, 1, NULL, NULL, p)) {
        ovnfs_slab_free(slab);
        return -1;
    }
    return 0;
}
void ovnfs_prefetch_wait(OvnfsPrefetch *p) {
    if (!atomic_load(&p->busy))
        return;
    Queue *q = queues + p->queue;
    pthread_mutex_lock(&q->lock);
    while (atomic_load(&p->busy))
        progress(q);
    pthread_mutex_unlock(&q->lock);
}
static int control(unsigned op, const void *req, uint32_t len, void *rep, size_t cap, int *fd) {
    int fds[MAX_FDS];
    unsigned nfds;
    pthread_mutex_lock(&session_mu);
    int n = rpc(op, req, len, rep, cap, fds, &nfds);
    pthread_mutex_unlock(&session_mu);
    if (n < 0)
        return -1;
    if (nfds != (fd ? 1u : 0u)) {
        while (nfds)
            REAL(close)(fds[--nfds]);
        return ovnfs_fail(EPROTO);
    }
    if (fd) {
        if (fdflags(fds[0], false)) {
            REAL(close)(fds[0]);
            return -1;
        }
        *fd = fds[0];
    }
    return n;
}
static int simple(unsigned op, const void *p, size_t n) {
    uint8_t rep[8];
    int r = control(op, p, (uint32_t)n, rep, sizeof(rep), NULL);
    return r < 0 ? -1 : r == 8 ? 0 : ovnfs_fail(EPROTO);
}
int ovnfs_shm_ctrl_fork_retain(const uint64_t *ids, uint32_t count, uint8_t out[16]) {
    if (count > (65536 - 24) / 8)
        return ovnfs_fail(E2BIG);
    if (ovnfs_shm_ensure_attached())
        return -1;
    size_t n = 24 + (size_t)count * 8;
    uint8_t *p = calloc(1, n), r[24];
    if (!p)
        return -1;
    put64(p, atomic_load(&super)->session_id);
    put32(p + 12, count);
    if (count)
        memcpy(p + 24, ids, count * 8);
    int k = control(CTRL_OP_FORK_RETAIN, p, (uint32_t)n, r, sizeof(r), NULL);
    free(p);
    if (k < 0)
        return -1;
    if (k != 24)
        return ovnfs_fail(EPROTO);
    memcpy(out, r + 8, 16);
    return 0;
}
int ovnfs_shm_ctrl_exec_cancel(const uint8_t token[16]) {
    return simple(CTRL_OP_EXEC_CANCEL, token, 16);
}
int ovnfs_shm_ctrl_get_mmap_fd(uint64_t ofd, uint64_t node, uint32_t prot, uint32_t flags,
                               const char *path, int *fd, uint64_t *id, uint32_t *back, uint64_t *size) {
    if (ovnfs_shm_ensure_attached())
        return -1;
    uint8_t req[40 + PATH_MAX] = {0}, r[152];
    size_t n = path ? strlen(path) : 0;
    if (n >= PATH_MAX)
        return ovnfs_fail(ENAMETOOLONG);
    put64(req, atomic_load(&super)->session_id);
    put64(req + 8, ofd);
    put64(req + 16, node);
    put32(req + 24, prot);
    put32(req + 28, flags);
    put32(req + 32, (uint32_t)n);
    if (n)
        memcpy(req + 40, path, n);
    int k = control(CTRL_OP_GET_MMAP_FD, req, (uint32_t)n + 40, r, sizeof(r), fd);
    if (k < 0)
        return -1;
    if (k != 152) {
        REAL(close)(*fd);
        return ovnfs_fail(EPROTO);
    }
    *back = u32(r + 4);
    *id = u64(r + 8);
    *size = u64(r + 16);
    return 0;
}
int ovnfs_shm_ctrl_mmap_sync(uint64_t id, uint64_t off, uint64_t n) {
    if (ovnfs_shm_ensure_attached())
        return -1;
    uint64_t req[] = {atomic_load(&super)->session_id, id, off, n};
    return simple(CTRL_OP_MMAP_SYNC, req, sizeof(req));
}
int ovnfs_shm_ctrl_mmap_release(uint64_t id) {
    if (ovnfs_shm_ensure_attached())
        return -1;
    uint64_t req[] = {atomic_load(&super)->session_id, id};
    return simple(CTRL_OP_MMAP_RELEASE, req, sizeof(req));
}
static int materialize(const OfdHandle *o, const char *path, char out[PATH_MAX]) {
    if (ovnfs_shm_ensure_attached())
        return -1;
    uint8_t req[32 + PATH_MAX] = {0}, r[8 + PATH_MAX];
    size_t n = strlen(path);
    if (n >= PATH_MAX)
        return ovnfs_fail(ENAMETOOLONG);
    put64(req, atomic_load(&super)->session_id);
    put64(req + 8, o ? o->ofd_id : 0);
    put64(req + 16, o ? o->node_id : 0);
    put32(req + 28, (uint32_t)n);
    memcpy(req + 32, path, n);
    int k = control(CTRL_OP_MATERIALIZE_EXEC, req, (uint32_t)n + 32, r, sizeof(r), NULL);
    if (k < 0)
        return -1;
    if (k <= 8 || u32(r + 4) != (unsigned)k - 8 || k - 8 >= PATH_MAX || r[8] != '/' ||
        memchr(r + 8, 0, (size_t)k - 8))
        return ovnfs_fail(EPROTO);
    memcpy(out, r + 8, k - 8);
    out[k - 8] = 0;
    return 0;
}
int ovnfs_shm_ctrl_materialize_exec(const char *path, char out[PATH_MAX]) {
    return materialize(NULL, path, out);
}
int ovnfs_shm_ctrl_materialize_ofd(const OfdHandle *o, char out[PATH_MAX]) {
    return materialize(o, o->path, out);
}
void ovnfs_shm_detach_on_exit(void) {
    OvnfsShmSuperblock *s = super;
    if (!s)
        return;
    ovnfs_shm_drain_all();
    uint64_t req[] = {s->session_id, 0};
    (void)simple(CTRL_OP_DETACH, req, sizeof(req));
}
void ovnfs_shm_fork_prepare(void) {
    pthread_mutex_lock(&session_mu);
}
void ovnfs_shm_fork_parent(void) {
    pthread_mutex_unlock(&session_mu);
}
void ovnfs_shm_reset_after_fork(void) {
    OvnfsShmSuperblock *s = atomic_exchange(&super, NULL);
    cleanup(s, s ? s->region_size : 0, true);
    session_mu = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    tls_qid = -1;
    active_writes = 0;
    disconnected = false;
    next_liveness_check = 0;
    ovnfs_cache_reset();
    ovnfs_cwd_after_fork();
}

uint32_t ovnfs_errno_to_wire(int host) {
    switch (host) {
    case 0:
        return OVNFS_OK;
    case EPERM:
        return OVNFS_EPERM;
    case ENOENT:
        return OVNFS_ENOENT;
    case EINTR:
        return OVNFS_EINTR;
    case EIO:
        return OVNFS_EIO;
    case EBADF:
        return OVNFS_EBADF;
    case EAGAIN:
        return OVNFS_EAGAIN;
    case ENOMEM:
        return OVNFS_ENOMEM;
    case EACCES:
        return OVNFS_EACCES;
    case EFAULT:
        return OVNFS_EFAULT;
    case EBUSY:
        return OVNFS_EBUSY;
    case EEXIST:
        return OVNFS_EEXIST;
    case EXDEV:
        return OVNFS_EXDEV;
    case ENOTDIR:
        return OVNFS_ENOTDIR;
    case EISDIR:
        return OVNFS_EISDIR;
    case EINVAL:
        return OVNFS_EINVAL;
    case EMFILE:
        return OVNFS_EMFILE;
    case ETXTBSY:
        return OVNFS_ETXTBSY;
    case EFBIG:
        return OVNFS_EFBIG;
    case ENOSPC:
        return OVNFS_ENOSPC;
    case ESPIPE:
        return OVNFS_ESPIPE;
    case EROFS:
        return OVNFS_EROFS;
    case EMLINK:
        return OVNFS_EMLINK;
    case ERANGE:
        return OVNFS_ERANGE;
    case EDEADLK:
        return OVNFS_EDEADLK;
    case ENAMETOOLONG:
        return OVNFS_ENAMETOOLONG;
    case ENOLCK:
        return OVNFS_ENOLCK;
    case ENOSYS:
        return OVNFS_ENOSYS;
    case ENOTEMPTY:
        return OVNFS_ENOTEMPTY;
    case ELOOP:
        return OVNFS_ELOOP;
    case EOVERFLOW:
        return OVNFS_EOVERFLOW;
    case EILSEQ:
        return OVNFS_EILSEQ;
    case EMSGSIZE:
        return OVNFS_EMSGSIZE;
    case EOPNOTSUPP:
        return OVNFS_EOPNOTSUPP;
    case ESTALE:
        return OVNFS_ESTALE;
    case EDQUOT:
        return OVNFS_EDQUOT;
    case ECANCELED:
        return OVNFS_ECANCELED;
#ifdef __APPLE__
    case ENOATTR:
        return OVNFS_ENODATA;
#else
    case ENODATA:
        return OVNFS_ENODATA;
#endif
#if ENOTSUP != EOPNOTSUPP
    case ENOTSUP:
        return OVNFS_EOPNOTSUPP;
#endif
    default:
        return OVNFS_EIO;
    }
}
int ovnfs_errno_from_wire(uint32_t wire) {
    switch (wire) {
    case OVNFS_OK:
        return 0;
    case OVNFS_EPERM:
        return EPERM;
    case OVNFS_ENOENT:
        return ENOENT;
    case OVNFS_EINTR:
        return EINTR;
    case OVNFS_EIO:
        return EIO;
    case OVNFS_EBADF:
        return EBADF;
    case OVNFS_EAGAIN:
        return EAGAIN;
    case OVNFS_ENOMEM:
        return ENOMEM;
    case OVNFS_EACCES:
        return EACCES;
    case OVNFS_EFAULT:
        return EFAULT;
    case OVNFS_EBUSY:
        return EBUSY;
    case OVNFS_EEXIST:
        return EEXIST;
    case OVNFS_EXDEV:
        return EXDEV;
    case OVNFS_ENOTDIR:
        return ENOTDIR;
    case OVNFS_EISDIR:
        return EISDIR;
    case OVNFS_EINVAL:
        return EINVAL;
    case OVNFS_EMFILE:
        return EMFILE;
    case OVNFS_ETXTBSY:
        return ETXTBSY;
    case OVNFS_EFBIG:
        return EFBIG;
    case OVNFS_ENOSPC:
        return ENOSPC;
    case OVNFS_ESPIPE:
        return ESPIPE;
    case OVNFS_EROFS:
        return EROFS;
    case OVNFS_EMLINK:
        return EMLINK;
    case OVNFS_ERANGE:
        return ERANGE;
    case OVNFS_EDEADLK:
        return EDEADLK;
    case OVNFS_ENAMETOOLONG:
        return ENAMETOOLONG;
    case OVNFS_ENOLCK:
        return ENOLCK;
    case OVNFS_ENOSYS:
        return ENOSYS;
    case OVNFS_ENOTEMPTY:
        return ENOTEMPTY;
    case OVNFS_ELOOP:
        return ELOOP;
    case OVNFS_EOVERFLOW:
        return EOVERFLOW;
    case OVNFS_EILSEQ:
        return EILSEQ;
    case OVNFS_EMSGSIZE:
        return EMSGSIZE;
    case OVNFS_EOPNOTSUPP:
        // Darwin distinguishes an unsupported file operation from a socket operation.
        return ENOTSUP;
    case OVNFS_ESTALE:
        return ESTALE;
    case OVNFS_EDQUOT:
        return EDQUOT;
    case OVNFS_ECANCELED:
        return ECANCELED;
    case OVNFS_ENODATA:
#ifdef __APPLE__
        return ENOATTR;
#else
        return ENODATA;
#endif
    default:
        return EIO;
    }
}
uint32_t ovnfs_oflags_to_wire(int f) {
    uint32_t w = f & O_ACCMODE;
#ifdef O_CREAT
    if ((f & O_CREAT) == O_CREAT)
        w |= OVNFS_O_CREAT;
#endif
#ifdef O_EXCL
    if ((f & O_EXCL) == O_EXCL)
        w |= OVNFS_O_EXCL;
#endif
#ifdef O_TRUNC
    if ((f & O_TRUNC) == O_TRUNC)
        w |= OVNFS_O_TRUNC;
#endif
#ifdef O_APPEND
    if ((f & O_APPEND) == O_APPEND)
        w |= OVNFS_O_APPEND;
#endif
#ifdef O_DIRECTORY
    if ((f & O_DIRECTORY) == O_DIRECTORY)
        w |= OVNFS_O_DIRECTORY;
#endif
#ifdef O_NOFOLLOW
    if ((f & O_NOFOLLOW) == O_NOFOLLOW)
        w |= OVNFS_O_NOFOLLOW;
#endif
#ifdef O_SYNC
    if ((f & O_SYNC) == O_SYNC)
        w |= OVNFS_O_SYNC;
#endif
#ifdef O_DSYNC
    if ((f & O_DSYNC) == O_DSYNC)
        w |= OVNFS_O_DSYNC;
#endif
#ifdef O_NONBLOCK
    if ((f & O_NONBLOCK) == O_NONBLOCK)
        w |= OVNFS_O_NONBLOCK;
#endif
#ifdef O_SYMLINK
    if ((f & O_SYMLINK) == O_SYMLINK)
        w |= OVNFS_O_SYMLINK;
#endif
#ifdef O_PATH
    if ((f & O_PATH) == O_PATH)
        w |= OVNFS_O_PATH;
#endif
#ifdef O_EVTONLY
    if (f & O_EVTONLY)
        w |= OVNFS_O_PATH;
#endif
    return w;
}
static struct timespec time_ns(int64_t ns) {
    struct timespec t = {.tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000};
    if (t.tv_nsec < 0) {
        t.tv_nsec += 1000000000;
        t.tv_sec--;
    }
    return t;
}
void ovnfs_attr_to_stat(const OvnfsAttr *a, struct stat *s) {
    memset(s, 0, sizeof(*s));
    s->st_dev = ovnfs_shm_mount_dev_id();
    s->st_ino = a->ino;
    s->st_mode = a->mode;
    s->st_uid = a->uid;
    s->st_gid = a->gid;
    s->st_size = a->size;
    s->st_nlink = a->nlink;
    s->st_rdev = a->rdev;
    s->st_blocks = a->blocks;
    s->st_blksize = a->blksize;
#ifdef __APPLE__
    s->st_flags = a->bsd_flags;
    s->st_gen = (uint32_t)a->generation;
    s->st_birthtimespec = time_ns(a->birthtime_ns);
    s->st_atimespec = time_ns(a->atime_ns);
    s->st_mtimespec = time_ns(a->mtime_ns);
    s->st_ctimespec = time_ns(a->ctime_ns);
#else
    s->st_atim = time_ns(a->atime_ns);
    s->st_mtim = time_ns(a->mtime_ns);
    s->st_ctim = time_ns(a->ctime_ns);
#endif
}
