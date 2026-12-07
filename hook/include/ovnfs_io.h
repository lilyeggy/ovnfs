#ifndef OVNFS_IO_H
#define OVNFS_IO_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OVNFS_IO_MAX_BATCH 64u
#define OVNFS_IO_MAX_BUFFER (1u << 20)
#define OVNFS_IO_MAX_LEASES 256u

typedef struct ovnfs_io_buffer {
    void *data;
    size_t capacity;
    uint64_t lease; /* opaque; do not modify any of these fields */
} ovnfs_io_buffer;

enum ovnfs_io_operation { OVNFS_IO_READ = 1, OVNFS_IO_WRITE = 2 };

typedef struct ovnfs_io_request {
    int operation;
    int fd;
    int64_t file_offset;
    const ovnfs_io_buffer *buffer;
    size_t buffer_offset;
    size_t length;
    ssize_t result; /* output: bytes transferred, or negative native errno */
} ovnfs_io_request;

/* Borrow an uninitialized shared buffer of at least minimum bytes, aligned to
 * at least 8 bytes. Fill data directly before WRITE, or consume it directly
 * after READ. Payloads are not copied between the caller and the daemon.
 * No alignment is required for file_offset, buffer_offset, or length.
 *
 * minimum must be in [1, OVNFS_IO_MAX_BUFFER]. The pool is finite and shared
 * with ordinary hooked calls: release promptly. ENOMEM means no suitable
 * slab; ENOBUFS means this process has OVNFS_IO_MAX_LEASES outstanding.
 * Do not overwrite a live lease. Copies of the descriptor alias one lease:
 * release exactly once. Never free, remap or use data after release, and do
 * not access a participating buffer until submit returns. A different thread
 * of the same process may take ownership with normal caller synchronization.
 * In a fork child all inherited leases AND data pointers are invalid; borrow
 * new ones. The parent's leases are unaffected. Leases do not survive exec.
 * These functions are not async-signal-safe.
 *
 * Borrow and release return 0 on success or -1 with errno on failure. Failed
 * calls leave the descriptor unchanged. Release clears it on success; stale
 * or altered descriptors are rejected (ESTALE), in-flight ones with EBUSY. */
__attribute__((visibility("default"))) int ovnfs_io_borrow(size_t minimum, ovnfs_io_buffer *out);
__attribute__((visibility("default"))) int ovnfs_io_release(ovnfs_io_buffer *buffer);

/* Submit 1..OVNFS_IO_MAX_BATCH independent positioned operations. This is
 * synchronous, not atomic. Hook-managed regular fds only; no native fallback
 * (EBADF). Neither the OFD offset nor O_APPEND changes explicit positioning.
 * Prior ordinary writes are drained before submission. Each accepted operation
 * uses its borrowed buffer slice directly. All accepted nonempty operations
 * share one SQ publication and at most one wakeup, even across files/fds.
 *
 * No execution order within the batch. Split dependent work across calls,
 * including reads whose EOF depends on another item extending the file.
 * An item overlapping an earlier accepted item is rejected (EINVAL) if the
 * file ranges overlap on the same file with any WRITE, or the memory ranges
 * overlap with any READ. Disjoint slices of one buffer are fine. Across
 * concurrent calls, a participating lease is busy as a whole (EBUSY).
 * Keep the request/descriptor arrays outside participating payload slices.
 *
 * Return 0 when each result is set, even if some or all items failed. A short
 * nonnegative result is a partial transfer (zero for EOF on a nonempty READ);
 * consume only the returned bytes. A negative result is -errno for that item.
 * Invalid items are not submitted; independent valid items still run. A lost
 * session may report EIO even for a write already executed; do not blindly
 * retry. Invalid array/count or inability to enter an active hook session
 * returns -1 with errno and leaves all results untouched. ENOTCONN means the
 * hook is not active. The hook library must be loaded in the calling process. */
__attribute__((visibility("default"))) int ovnfs_io_submit(ovnfs_io_request *requests, size_t count);

#ifdef __cplusplus
}
#endif
#endif
