#include "ovnfs_io.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x)                                                                                        \
    do {                                                                                                \
        if (!(x)) {                                                                                     \
            fprintf(stderr, "line %d: %s (errno %d: %s)\n", __LINE__, #x, errno, strerror(errno));      \
            exit(1);                                                                                    \
        }                                                                                               \
    } while (0)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static ovnfs_io_request item(int op, int fd, int64_t file, const ovnfs_io_buffer *b, size_t offset,
                             size_t length) {
    return (ovnfs_io_request){op, fd, file, b, offset, length, -999};
}
static void check_results(ovnfs_io_request *r, const int *expected, size_t count) {
    CHECK(ovnfs_io_submit(r, count) == 0);
    for (size_t i = 0; i < count; ++i) {
        if (r[i].result != expected[i])
            fprintf(stderr, "item %zu: got %zd, expected %d\n", i, r[i].result, expected[i]);
        CHECK(r[i].result == expected[i]);
    }
}

static void basics(int fd, int other, int ro, int wo, ovnfs_io_buffer *a, ovnfs_io_buffer *b) {
    CHECK(write(fd, "abcdef", 6) == 6);
    memcpy(b->data, "hello", 5);
    memset(a->data, 0x7f, 64);
    int native = open("/dev/null", O_RDWR);
    CHECK(native >= 0);
    ovnfs_io_buffer forged = *b;
    ++forged.capacity;
    ovnfs_io_request mixed[] = {
        item(OVNFS_IO_READ, ro, 1, a, 3, 10),          item(OVNFS_IO_WRITE, other, 2, b, 0, 5),
        item(OVNFS_IO_READ, fd, 900, a, 21, 2),        item(OVNFS_IO_WRITE, native, 0, b, 0, 1),
        item(OVNFS_IO_READ, wo, 0, a, 24, 1),          item(OVNFS_IO_WRITE, ro, 30, b, 0, 1),
        item(OVNFS_IO_WRITE, fd, 40, &forged, 0, 1),   item(OVNFS_IO_READ, fd, 0, a, SIZE_MAX, 1),
        item(OVNFS_IO_READ, fd, INT64_MAX, a, 0, 1),   item(OVNFS_IO_READ, fd, -1, a, 0, 0),
        item(OVNFS_IO_READ, fd, 0, a, a->capacity, 0), item(OVNFS_IO_WRITE, other, 8, b, b->capacity, 1),
        item(OVNFS_IO_READ, fd, 1, a, 0, SIZE_MAX),    item(0, fd, 0, a, 1, 1),
    };
    const int want[] = {5,       5,          0,       -EBADF, -EBADF,  -EBADF,     -ESTALE,
                        -EINVAL, -EOVERFLOW, -EINVAL, 0,      -EINVAL, -EOVERFLOW, -EINVAL};
    check_results(mixed, want, COUNT(mixed));
    CHECK(!memcmp((char *)a->data + 3, "bcdef", 5));
    CHECK(((char *)a->data)[2] == 0x7f && ((char *)a->data)[8] == 0x7f && ((char *)a->data)[21] == 0x7f);
    char actual[12];
    CHECK(pread(other, actual, sizeof(actual), 0) == 7 && !memcmp(actual, "\0\0hello", 7));
    CHECK(lseek(fd, 0, SEEK_CUR) == 6 && lseek(other, 0, SEEK_CUR) == 0);
    CHECK(close(native) == 0);

    /* Aliased file, different descriptors; aliased memory, different files. */
    ovnfs_io_request conflict[] = {
        item(OVNFS_IO_WRITE, fd, 1, b, 1, 3),   item(OVNFS_IO_READ, ro, 3, a, 0, 2),
        item(OVNFS_IO_READ, other, 2, b, 3, 1), item(OVNFS_IO_READ, ro, 4, a, 0, 2),
        item(OVNFS_IO_READ, other, 0, a, 1, 1), item(OVNFS_IO_WRITE, wo, 3, a, 10, 2),
    };
    const int conflicts[] = {3, -EINVAL, -EINVAL, 2, -EINVAL, -EINVAL};
    check_results(conflict, conflicts, COUNT(conflict));
    CHECK(!memcmp(a->data, "ef", 2));
    CHECK(pread(fd, actual, sizeof(actual), 0) == 6 && !memcmp(actual, "aellef", 6));
    ovnfs_io_request single = item(OVNFS_IO_READ, fd, 0, a, 0, 1);
    CHECK(ovnfs_io_submit(&single, OVNFS_IO_MAX_BATCH + 1) == -1 && errno == E2BIG &&
          single.result == -999);
}

static void ring_wrap(int fd, int ro, ovnfs_io_buffer *b) {
    enum { width = 17, bytes = 7, rounds = 17 };
    ovnfs_io_request ops[width];
    char expected[width * bytes], actual[sizeof(expected)];
    CHECK(ftruncate(fd, sizeof(expected)) == 0);
    for (unsigned round = 0; round < rounds; ++round) {
        for (unsigned j = 0; j < sizeof(expected); ++j)
            expected[j] = (char)(round * 67 + j);
        memcpy(b->data, expected, sizeof(expected));
        for (unsigned j = 0; j < width; ++j)
            ops[j] = item(OVNFS_IO_WRITE, fd, bytes * j, b, bytes * j, bytes);
        CHECK(ovnfs_io_submit(ops, width) == 0);
        for (unsigned j = 0; j < width; ++j)
            CHECK(ops[j].result == bytes);
        CHECK(pread(ro, actual, sizeof(actual), 0) == sizeof(actual) &&
              !memcmp(actual, expected, sizeof(actual)));
        memset(b->data, 0, sizeof(expected));
        for (unsigned j = 0; j < width; ++j)
            ops[j].operation = OVNFS_IO_READ;
        CHECK(ovnfs_io_submit(ops, width) == 0);
        for (unsigned j = 0; j < width; ++j)
            CHECK(ops[j].result == bytes);
        CHECK(!memcmp(b->data, expected, sizeof(expected)));
    }
}

static void lease_lifetime(int fd, ovnfs_io_buffer *parent) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        ovnfs_io_buffer child;
        CHECK(ovnfs_io_borrow(64, &child) == 0);
        CHECK(ovnfs_io_release(parent) == -1 && errno == ESTALE);
        ovnfs_io_request rd[] = {item(OVNFS_IO_READ, fd, 1, parent, 0, 1),
                                 item(OVNFS_IO_READ, fd, 1, &child, 0, 1)};
        const int expected[] = {-ESTALE, 1};
        check_results(rd, expected, COUNT(rd));
        unsigned char actual;
        CHECK(pread(fd, &actual, 1, 1) == 1 && actual == *(unsigned char *)child.data);
        CHECK(ovnfs_io_release(&child) == 0);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    ovnfs_io_buffer stale = *parent;
    CHECK(ovnfs_io_release(parent) == 0);
    /* Force slot and address reuse; neither a stale submit nor a stale free
     * may consume a new caller's lease. */
    for (unsigned i = 0; i < OVNFS_IO_MAX_LEASES; ++i) {
        CHECK(ovnfs_io_borrow(8, parent) == 0);
        CHECK(ovnfs_io_release(&stale) == -1 && errno == ESTALE);
        if (i + 1 != OVNFS_IO_MAX_LEASES)
            CHECK(ovnfs_io_release(parent) == 0);
    }
    ovnfs_io_request rd[] = {item(OVNFS_IO_READ, fd, 0, &stale, 0, 1),
                             item(OVNFS_IO_READ, fd, 0, parent, 0, 1)};
    const int expected[] = {-ESTALE, 1};
    check_results(rd, expected, COUNT(rd));
    CHECK(ovnfs_io_release(parent) == 0);

    ovnfs_io_buffer large[OVNFS_IO_MAX_LEASES];
    size_t n = 0;
    while (n < COUNT(large) && !ovnfs_io_borrow(OVNFS_IO_MAX_BUFFER, &large[n]))
        ++n;
    CHECK(n > 0);
    ovnfs_io_buffer extra;
    CHECK(ovnfs_io_borrow(OVNFS_IO_MAX_BUFFER, &extra) == -1 && (errno == ENOMEM || errno == ENOBUFS));
    CHECK(ovnfs_io_release(&large[--n]) == 0);
    CHECK(ovnfs_io_borrow(OVNFS_IO_MAX_BUFFER, &extra) == 0 && ovnfs_io_release(&extra) == 0);
    while (n)
        CHECK(ovnfs_io_release(&large[--n]) == 0);
}

int main(int argc, char **argv) {
    ovnfs_io_buffer a, b;
    if (argc == 2 && !strcmp(argv[1], "inactive")) {
        CHECK(ovnfs_io_borrow(1, &a) == -1 && errno == ENOTCONN);
        return 0;
    }
    CHECK(ovnfs_io_borrow(SIZE_MAX, &a) == -1 && errno == EMSGSIZE);
    CHECK(ovnfs_io_borrow(64, &a) == 0 && ovnfs_io_borrow(4096, &b) == 0);
    CHECK(!((uintptr_t)a.data % 8) && b.capacity >= 4096);
    char data[] = "batch-data-XXXXXX", dest[] = "batch-dest-XXXXXX";
    int fd = mkstemp(data), other = mkstemp(dest);
    CHECK(fd >= 0 && other >= 0);
    int ro = open(data, O_RDONLY), wo = open(data, O_WRONLY);
    CHECK(ro >= 0 && wo >= 0);
    basics(fd, other, ro, wo, &a, &b);
    ring_wrap(fd, ro, &b);
    CHECK(ovnfs_io_release(&a) == 0);
    lease_lifetime(fd, &b);
    CHECK(close(wo) == 0 && close(ro) == 0 && close(fd) == 0 && close(other) == 0);
    CHECK(unlink(data) == 0 && unlink(dest) == 0);
    puts("batch_probe: ok");
    return 0;
}
