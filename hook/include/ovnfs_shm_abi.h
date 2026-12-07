#ifndef OVNFS_SHM_ABI_H
#define OVNFS_SHM_ABI_H

#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>

#define OVNFS_SLAB_MAGIC 0x4253564FU

#define OVNFS_SHM_MAGIC 0x4853564FU   /* "OVSH" */
#define OVNFS_EPOCH_MAGIC 0x5045564FU /* "OVEP" */
#define OVNFS_CTRL_MAGIC 0x4348564FU  /* "OVHC" */
#define OVNFS_ABI_MAJOR 3U
#define OVNFS_ABI_MINOR 0U
#define OVNFS_PAGE_ALIGN 16384U
#define OVNFS_CACHELINE 128U
#define OVNFS_SLOT_COUNT 4096U
#define OVNFS_BUCKET_COUNT 16384U
#define OVNFS_BUCKET_MASK (OVNFS_BUCKET_COUNT - 1U)

#define OVNFS_WAKE_ACTIVE 0U
#define OVNFS_WAKE_SLEEPING 1U

typedef struct OvnfsShmSuperblock {
    /* CL0: Immutable geometry (0x0000..0x007F) */
    uint32_t magic;
    uint16_t abi_major;
    uint16_t abi_minor;
    uint64_t features;
    uint64_t region_size;
    uint64_t session_id;
    uint64_t epoch_origin;
    uint32_t page_size;
    uint32_t cacheline_size;
    uint32_t daemon_pid;
    uint32_t client_pid;
    uint32_t mount_dev_id;
    uint32_t num_io_qps;
    uint32_t admin_sq_depth;
    uint32_t admin_cq_depth;
    uint32_t io_sq_depth;
    uint32_t io_cq_depth;
    uint32_t epoch_off;
    uint32_t epoch_size;
    uint32_t qp_ctrl_off;
    uint32_t qp_ctrl_stride;
    uint32_t rings_off;
    uint32_t rings_size;
    uint32_t slab_off;
    uint32_t slab_size;
    uint32_t max_io_bytes;
    uint32_t max_sgl_segs;
    uint32_t max_inline_open_read;
    uint32_t spin_window_us;

    /* CL1: Daemon liveness BAR (0x0080..0x00FF) */
    _Atomic uint32_t daemon_state;
    _Atomic uint32_t daemon_gen;
    _Atomic uint64_t daemon_heartbeat_ns;
    _Atomic uint64_t daemon_ops_done;
    uint8_t _pad_daemon[104];

    /* CL2: Client liveness BAR (0x0100..0x017F) */
    _Atomic uint32_t client_state;
    _Atomic uint32_t client_flags;
    _Atomic uint64_t client_heartbeat_ns;
    _Atomic uint64_t client_ops_sub;
    uint8_t _pad_client[104];

    /* CL3+: Mount prefix (0x0180..0x0587) */
    uint32_t mount_prefix_len;
    uint32_t reserved_prefix;
    char mount_prefix[1024];
    uint8_t _pad_super[16384 - 0x0588];
} OvnfsShmSuperblock;
_Static_assert(sizeof(OvnfsShmSuperblock) == 16384, "Superblock must be 16 KiB");

/* Positive routes only. All fields are atomic: a colliding writer may publish
 * another OFD's donor while the client is inspecting this row. */
typedef struct OvnfsReadRoute {
    _Atomic uint64_t seq, fid, epoch, dev, ino, size, mtime_ns, path_len;
    _Atomic uint64_t path_words[120]; /* little-endian bytes, no terminator */
} OvnfsReadRoute;
_Static_assert(sizeof(OvnfsReadRoute) == 1024, "read route row");
_Static_assert(offsetof(OvnfsReadRoute, path_words) == 64, "read route path");

typedef struct OvnfsEpochPage {
    uint32_t magic;
    uint32_t version;
    uint64_t epoch_origin;
    uint32_t slot_count;
    uint32_t bucket_count;
    uint32_t bucket_mask;
    uint8_t _pad0[100];

    _Atomic uint64_t global_epoch;
    uint8_t _pad1[120];

    _Atomic uint64_t namespace_epoch;
    uint8_t _pad2[120];

    _Atomic uint64_t daemon_alive_seq;
    uint8_t _pad_hdr[0x4000 - 0x188];

    _Atomic uint32_t slot_life[OVNFS_SLOT_COUNT];       /* 0x04000..0x07FFF */
    _Atomic uint64_t slot_tree_epoch[OVNFS_SLOT_COUNT]; /* 0x08000..0x0FFFF */
    _Atomic uint64_t slot_any_epoch[OVNFS_SLOT_COUNT];  /* 0x10000..0x17FFF */
    _Atomic uint64_t changed_words[4096];               /* 0x18000..0x1FFFF */
    _Atomic uint64_t bucket_epoch[OVNFS_BUCKET_COUNT];  /* 0x20000..0x3FFFF */
    OvnfsReadRoute routes[1024];                        /* 0x40000..0x13FFFF */
} OvnfsEpochPage;
_Static_assert(offsetof(OvnfsEpochPage, routes) == 0x40000, "read route offset");
_Static_assert(sizeof(OvnfsEpochPage) == 0x140000, "EpochPage must be 1280 KiB");

typedef struct OvnfsQpCtrl {
    /* CL0: SQ Producer (Client W) */
    _Atomic uint32_t sq_tail;
    uint32_t sq_mask;
    uint32_t cq_mask;
    uint32_t qp_id;
    uint32_t sq_ring_off;
    uint32_t cq_ring_off;
    _Atomic uint64_t sq_batches;
    uint8_t _pad0[96];

    /* CL1: SQ Consumer & Daemon Wake (Daemon W / CAS) */
    _Atomic uint32_t sq_head;
    _Atomic uint32_t sq_wake_state;
    _Atomic uint32_t qp_flags;
    _Atomic uint32_t sq_inflight;
    uint8_t _pad1[112];

    /* CL2: CQ Producer (Daemon W) */
    _Atomic uint32_t cq_tail;
    _Atomic uint32_t cq_completions;
    uint8_t _pad2[120];

    /* CL3: CQ Consumer & Client Wake (Client W / CAS) */
    _Atomic uint32_t cq_head;
    _Atomic uint32_t cq_wake_state;
    uint8_t _pad3[120];
} OvnfsQpCtrl;
_Static_assert(sizeof(OvnfsQpCtrl) == 512, "QpCtrl must be 512 bytes");

typedef struct OvnfsSqe {
    uint16_t opcode;
    uint16_t flags;
    uint32_t cid;
    uint64_t ofd_id;
    uint64_t node_id;
    uint64_t offset;
    uint32_t data_off;
    uint32_t data_len;
    uint32_t meta_off;
    uint32_t meta_len;
    uint32_t aux0;
    uint32_t aux1;
    uint32_t aux2;
    uint32_t aux3;
} OvnfsSqe;
_Static_assert(sizeof(OvnfsSqe) == 64, "OvnfsSqe must be 64 bytes");

typedef struct OvnfsCqe {
    uint32_t cid;
    uint32_t status;
    uint64_t res_val;
    uint32_t res_len;
    uint32_t aux;
    uint32_t epoch_lo;
    _Atomic uint32_t flags_phase;
} OvnfsCqe;
_Static_assert(sizeof(OvnfsCqe) == 32, "OvnfsCqe must be 32 bytes");

typedef struct OvnfsSglDesc {
    uint32_t data_off;
    uint32_t len;
    uint32_t flags;
    uint32_t reserved;
} OvnfsSglDesc;
_Static_assert(sizeof(OvnfsSglDesc) == 16, "OvnfsSglDesc must be 16 bytes");

typedef struct OvnfsAttr {
    uint64_t ino;
    uint64_t size;
    uint64_t blocks;
    int64_t atime_ns;
    int64_t mtime_ns;
    int64_t ctime_ns;
    int64_t birthtime_ns;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
    uint32_t blksize;
    uint32_t bsd_flags;
    uint32_t attr_flags;
    uint32_t checkout_slot;
    uint32_t checkout_life;
    uint64_t slot_tree_epoch;
    uint64_t bucket_epoch;
    uint64_t slot_any_epoch;
    uint64_t generation;
} OvnfsAttr;
_Static_assert(sizeof(OvnfsAttr) == 128, "OvnfsAttr must be 128 bytes");

typedef struct OvnfsSlabClass {
    uint32_t base_off;
    uint32_t slot_size;
    uint32_t slot_count;
    uint32_t reserved;
} OvnfsSlabClass;

typedef struct OvnfsSlabHeader {
    uint32_t magic;       /* 0x4253564F "OVSB" */
    uint32_t num_classes; /* 4 */
    uint32_t sgl_arena_off;
    uint32_t sgl_arena_size;
    uint32_t data_start_off; /* First valid data byte offset for bounds checks */
    uint32_t reserved[3];
    OvnfsSlabClass classes[8];
} OvnfsSlabHeader;

static inline uint64_t ovnfs_path_hash(const char *rel, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)rel[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static inline uint32_t ovnfs_bucket_of(uint64_t h) {
    return (uint32_t)((h ^ (h >> 32)) & OVNFS_BUCKET_MASK);
}

static inline uint32_t ovnfs_path_bucket(const char *rel, size_t len) {
    return ovnfs_bucket_of(ovnfs_path_hash(rel, len));
}
#define OVNFS_SQE_LINK (1U << 0) // Next SQE in ring is linked to this command
#define OVNFS_SQE_DRAIN                                                                                 \
    (1U << 1) // Barrier: wait for all prior SQEs on this QP to finish before starting
#define OVNFS_SQE_ASYNC (1U << 2) // Write-behind/pipelined hint; client reaps CQE asynchronously
#define OVNFS_SQE_SGL (1U << 3)   // data_off points to OvnfsSglDesc[aux0] (aux0 = sgl_count, 1..16)
#define OVNFS_SQE_USE_PREV_OFD                                                                          \
    (1U << 4) // Linked child: inherit ofd_id from preceding LINKed SQE's CQE.res_val
#define OVNFS_SQE_RUN_ON_ERR                                                                            \
    (1U << 5) // Linked child (e.g. CLOSE_OFD): run even if a prior link failed (if an OFD was created)
#define OVNFS_SQE_USE_CUR_OFF (1U << 6) // READ/WRITE: use and advance OFD's current file offset
#define OVNFS_SQE_APPEND (1U << 7)      // WRITE: atomic append at EOF
#define OVNFS_SQE_NOFOLLOW                                                                              \
    (1U << 8) // Path ops: do not follow final symlink (LSTAT, AT_SYMLINK_NOFOLLOW)
#define OVNFS_SQE_WANT_ATTR                                                                             \
    (1U << 9) // Write OvnfsAttr (128B) into meta_off (or overwrite data_off if meta_off==0)
#define OVNFS_SQE_INLINE_READ                                                                           \
    (1U << 10) // OPEN: if regular file <= aux1 bytes, read content into data_off+128
#define OVNFS_SQE_INPLACE_REPLY                                                                         \
    (1U << 11) // Daemon may overwrite request buffer at data_off with reply payload
#define OVNFS_CQE_PHASE_BIT (1U << 0) // NVMe Phase Tag: flips every cq_depth wraparound (starts at 1)
#define OVNFS_CQE_EOF (1U << 1)       // READ reached EOF, or READDIR_BULK returned final entry
#define OVNFS_CQE_INLINE_DATA                                                                           \
    (1U << 2) // OPEN returned inline file bytes at data_off+128 (len in res_len)
#define OVNFS_CQE_ATTR_VALID                                                                            \
    (1U << 3)                        // OvnfsAttr was written to meta_off (or data_off if INPLACE_REPLY)
#define OVNFS_CQE_CANCELED (1U << 4) // Skipped because an earlier linked SQE failed or CANCEL_CID hit
#define OVNFS_CQE_MORE (1U << 5)     // Partial result; more data/entries follow
#define OVNFS_CQE_READ_ROUTE (1U << 6) // OPEN: aux:epoch_lo is the route sequence
#define OVNFS_CQE_IMMUTABLE (1U << 7)  // OPEN only, together with READ_ROUTE and an immutable ticket
#define OVNFS_ROUTE_IMMUTABLE_BIT UINT64_C(2)
typedef struct OvnfsStatfs {
    uint64_t blocks;
    uint64_t bfree;
    uint64_t bavail;
    uint64_t files;
    uint64_t ffree;
    uint32_t bsize;
    uint32_t frsize;
    uint32_t namelen;
    uint32_t flags;
    uint64_t fsid;
} OvnfsStatfs;
_Static_assert(sizeof(OvnfsStatfs) == 64, "OvnfsStatfs must be 64 bytes");
typedef struct OvnfsDirentBulk {
    OvnfsAttr attr;    // 128B (populated if WANT_ATTRS; else ino/mode filled, rest 0)
    uint64_t cookie;   // Monotonic 1-based resume cookie for next READDIR_BULK
    uint16_t name_len; // Length of name in bytes (1..255, no NUL)
    uint16_t rec_len;  // Total 8-byte aligned record length = (144 + name_len + 1 + 7) & ~7
    uint8_t d_type;    // POSIX DT_* (DT_REG=8, DT_DIR=4, DT_LNK=10, DT_FIFO=1, DT_SOCK=12, ...)
    uint8_t flags;     // 0
    uint16_t reserved; // 0
    char name[];       // NUL-terminated name_len+1 bytes + zero pad to rec_len
} OvnfsDirentBulk;
// Fixed header before name[] is exactly 144 bytes (128 + 16).
typedef struct OvnfsLockReq {
    uint64_t start;    // Byte offset
    uint64_t len;      // Byte length (0 = to EOF)
    int32_t pid;       // Owner PID (returned by F_GETLK)
    uint16_t type;     // 0=RDLCK, 1=WRLCK, 2=UNLCK
    uint16_t whence;   // 0=SEEK_SET, 1=SEEK_CUR, 2=SEEK_END
    uint64_t reserved; // 0
} OvnfsLockReq;
_Static_assert(sizeof(OvnfsLockReq) == 32, "OvnfsLockReq must be 32 bytes");

typedef struct OvnfsCopyRangeReq {
    uint64_t dst_off;      // Destination byte offset
    uint64_t len;          // Bytes to copy (0 = entire file for clonefile)
    uint32_t src_path_len; // Non-zero for path-based clonefile (paths follow struct)
    uint32_t dst_path_len;
    uint64_t reserved;
} OvnfsCopyRangeReq;
_Static_assert(sizeof(OvnfsCopyRangeReq) == 32, "OvnfsCopyRangeReq must be 32 bytes");
#define OVNFS_O_ACCMODE 0x0003U // 0=RDONLY, 1=WRONLY, 2=RDWR
#define OVNFS_O_CREAT (1U << 2)
#define OVNFS_O_EXCL (1U << 3)
#define OVNFS_O_TRUNC (1U << 4)
#define OVNFS_O_APPEND (1U << 5)
#define OVNFS_O_DIRECTORY (1U << 6)
#define OVNFS_O_NOFOLLOW (1U << 7)
#define OVNFS_O_SYNC (1U << 8)
#define OVNFS_O_DSYNC (1U << 9)
#define OVNFS_O_NONBLOCK (1U << 10)
#define OVNFS_O_SYMLINK (1U << 11) // macOS O_SYMLINK (open symlink itself)
#define OVNFS_O_PATH (1U << 12)    // Linux O_PATH / macOS O_EVTONLY
#define OVNFS_SET_MODE (1U << 0)
#define OVNFS_SET_UID (1U << 1)
#define OVNFS_SET_GID (1U << 2)
#define OVNFS_SET_SIZE (1U << 3)
#define OVNFS_SET_ATIME (1U << 4)
#define OVNFS_SET_ATIME_NOW (1U << 5)
#define OVNFS_SET_MTIME (1U << 6)
#define OVNFS_SET_MTIME_NOW (1U << 7)
#define OVNFS_SET_BIRTHTIME (1U << 8)
#define OVNFS_SET_BSD_FLAGS (1U << 9)

typedef struct OvnfsSetattrReq {
    uint32_t valid;       // Bitmask of OVNFS_SET_*
    uint32_t mode;        // New mode bits
    uint32_t uid;         // New UID
    uint32_t gid;         // New GID
    uint32_t bsd_flags;   // New BSD st_flags
    uint32_t reserved;    // 0
    uint64_t size;        // New size
    int64_t atime_ns;     // New atime
    int64_t mtime_ns;     // New mtime
    int64_t birthtime_ns; // New birthtime (macOS)
    uint64_t reserved2;   // 0
} OvnfsSetattrReq;
_Static_assert(sizeof(OvnfsSetattrReq) == 64, "OvnfsSetattrReq must be 64 bytes");
typedef struct OvnfsCtrlHdr {
    uint32_t magic; /* OVNFS_CTRL_MAGIC = 0x4348564FU */
    uint16_t op;    /* OvnfsCtrlOp */
    uint16_t flags;
    uint32_t seq;
    uint32_t payload_len; /* <= 65536 */
} OvnfsCtrlHdr;

typedef enum OvnfsOp {
    OP_NOP = 0x01,
    OP_PING = 0x02,
    OP_FLUSH_BARRIER = 0x03,
    OP_SESSION_STATS = 0x04,
    OP_CANCEL_CID = 0x05,
    OP_OPEN = 0x10,
    OP_DUP_OFD = 0x11,
    OP_CLOSE_OFD = 0x12,
    OP_ADOPT_OFD = 0x13,
    OP_LOCK = 0x14,
    OP_READ = 0x20,
    OP_WRITE = 0x21,
    OP_FSYNC = 0x22,
    OP_TRUNCATE = 0x23,
    OP_LSEEK = 0x24,
    OP_STAT = 0x30,
    OP_BATCH_STAT = 0x31,
    OP_SETATTR = 0x32,
    OP_ACCESS = 0x33,
    OP_READLINK = 0x34,
    OP_STATFS = 0x35,
    OP_REALPATH = 0x36,
    OP_MKDIR = 0x40,
    OP_UNLINK = 0x41,
    OP_RMDIR = 0x42,
    OP_RENAME = 0x43,
    OP_LINK = 0x44,
    OP_SYMLINK = 0x45,
    OP_MKNOD = 0x46,
    OP_COPY_RANGE = 0x47,
    OP_READDIR_BULK = 0x50,
    OP_GETXATTR = 0x60,
    OP_SETXATTR = 0x61,
    OP_LISTXATTR = 0x62,
    OP_REMOVEXATTR = 0x63,
} OvnfsOp;

typedef enum OvnfsCtrlOp {
    CTRL_OP_ATTACH = 1,
    CTRL_OP_FORK_INHERIT = 2,
    CTRL_OP_GET_MMAP_FD = 3,
    CTRL_OP_MATERIALIZE_EXEC = 4,
    CTRL_OP_DETACH = 5,
    CTRL_OP_FORK_RETAIN = 6,
    CTRL_OP_EXEC_CANCEL = 7,
    CTRL_OP_MMAP_SYNC = 8,
    CTRL_OP_MMAP_RELEASE = 9,
} OvnfsCtrlOp;

enum OvnfsWireErrno {
    OVNFS_OK = 0,
    OVNFS_EPERM = 1,
    OVNFS_ENOENT = 2,
    OVNFS_EINTR = 4,
    OVNFS_EIO = 5,
    OVNFS_EBADF = 9,
    OVNFS_EAGAIN = 11,
    OVNFS_ENOMEM = 12,
    OVNFS_EACCES = 13,
    OVNFS_EFAULT = 14,
    OVNFS_EBUSY = 16,
    OVNFS_EEXIST = 17,
    OVNFS_EXDEV = 18,
    OVNFS_ENOTDIR = 20,
    OVNFS_EISDIR = 21,
    OVNFS_EINVAL = 22,
    OVNFS_EMFILE = 24,
    OVNFS_ETXTBSY = 26,
    OVNFS_EFBIG = 27,
    OVNFS_ENOSPC = 28,
    OVNFS_ESPIPE = 29,
    OVNFS_EROFS = 30,
    OVNFS_EMLINK = 31,
    OVNFS_ERANGE = 34,
    OVNFS_EDEADLK = 35,
    OVNFS_ENAMETOOLONG = 36,
    OVNFS_ENOLCK = 37,
    OVNFS_ENOSYS = 38,
    OVNFS_ENOTEMPTY = 39,
    OVNFS_ELOOP = 40,
    OVNFS_ENODATA = 61,
    OVNFS_EOVERFLOW = 75,
    OVNFS_EILSEQ = 84,
    OVNFS_EMSGSIZE = 90,
    OVNFS_EOPNOTSUPP = 95,
    OVNFS_ESTALE = 116,
    OVNFS_EDQUOT = 122,
    OVNFS_ECANCELED = 125,
};

#define OVNFS_FEAT_LINK (UINT64_C(1) << 0)
#define OVNFS_FEAT_DRAIN (UINT64_C(1) << 1)
#define OVNFS_FEAT_ASYNC_WB (UINT64_C(1) << 2)
#define OVNFS_FEAT_SGL (UINT64_C(1) << 3)
#define OVNFS_FEAT_INLINE_OPEN (UINT64_C(1) << 4)
#define OVNFS_FEAT_BATCH_STAT (UINT64_C(1) << 5)
#define OVNFS_FEAT_COPY_RANGE (UINT64_C(1) << 6)
#define OVNFS_FEAT_REAL_FD (UINT64_C(1) << 7)
#define OVNFS_FEAT_XATTR (UINT64_C(1) << 8)
#define OVNFS_FEAT_LOCKS (UINT64_C(1) << 9)
#define OVNFS_FEAT_READ_ROUTE (UINT64_C(1) << 10)
#define CTRL_INHERIT_KEEP_TOKEN 1U
#define MMAP_BACKING_RO 1U
#define MMAP_BACKING_UPPER_RW 2U
#define OVNFS_RENAME_NOREPLACE 1U
#define OVNFS_RENAME_SWAP 2U
#define OVNFS_RENAME_WHITEOUT 4U
#define OVNFS_COPY_CLONE 1U
#define OVNFS_COPY_NOFOLLOW 2U
_Static_assert(sizeof(OvnfsCtrlHdr) == 16, "control header");
_Static_assert(sizeof(OvnfsSlabHeader) == 160, "slab header");
_Static_assert(offsetof(OvnfsDirentBulk, name) == 144, "bulk prefix");
_Static_assert(offsetof(OvnfsShmSuperblock, daemon_state) == 128, "daemon cache line");
_Static_assert(offsetof(OvnfsEpochPage, bucket_epoch) == 0x20000, "bucket offset");
_Static_assert(offsetof(OvnfsCqe, flags_phase) == 28, "phase publication word");
#endif
