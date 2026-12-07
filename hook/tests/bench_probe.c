#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1
#elif !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#include "ovnfs_io.h"
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024U * 1024U)
#define FILE_BYTES (32U * MIB)
#define MAX_QD 16
#define HIST_BINS (64U * 16U)
#define STAT_FILES 2000

typedef struct {
    uint64_t bins[HIST_BINS], count;
} Histogram;
typedef struct {
    const char *name, *unit;
    uint64_t bytes, ops, elapsed, p50, p99;
} Row;
static Row rows[17];
static size_t nrows;
static char target[PATH_MAX], scratch[PATH_MAX];
static unsigned made_dirs, made_files;
static int made_data;

static void die(const char *what) {
    perror(what);
    exit(EXIT_FAILURE);
}
static void pthread_ok(int rc, const char *what) {
    if (rc) {
        errno = rc;
        die(what);
    }
}
static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        die("clock_gettime");
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}
static uint32_t pcg32(uint64_t *state) {
    uint64_t old = *state;
    *state = old * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
    uint32_t x = (uint32_t)(((old >> 18) ^ old) >> 27), r = (uint32_t)(old >> 59);
    return (x >> r) | (x << ((0U - r) & 31U));
}
static void fill(void *buffer, size_t bytes, uint64_t seed) {
    unsigned char *p = buffer;
    for (size_t i = 0; i < bytes; i += sizeof(uint32_t)) {
        uint32_t v = pcg32(&seed);
        memcpy(p + i, &v, sizeof(v));
    }
}
/* Logarithmic latency histogram: 16 subdivisions per octave, no allocation
 * or sampling bias at high IOPS. Report each percentile's lower bound. */
static void observe(Histogram *h, uint64_t ns) {
    uint64_t top = ns;
    unsigned power = 0;
    for (unsigned shift = 32; shift; shift /= 2) {
        if (top >> shift) {
            top >>= shift;
            power += shift;
        }
    }
    unsigned frac =
        power >= 4 ? (unsigned)((ns >> (power - 4)) & 15U) : (unsigned)((ns << (4 - power)) & 15U);
    h->bins[16U * power + frac]++;
    h->count++;
}
static uint64_t percentile(const Histogram *h, unsigned pct) {
    uint64_t target = (h->count * pct + 99) / 100;
    for (unsigned i = 0; target && i < HIST_BINS; i++) {
        if (target <= h->bins[i]) {
            unsigned power = i / 16, frac = i % 16;
            return (UINT64_C(1) << power) +
                   (power >= 4 ? ((uint64_t)frac << (power - 4)) : (frac >> (4 - power)));
        }
        target -= h->bins[i];
    }
    return 0;
}
static void record(const char *name, const char *unit, uint64_t bytes, uint64_t elapsed,
                   const Histogram *h) {
    rows[nrows++] = (Row){name, unit, bytes, h->count, elapsed, percentile(h, 50), percentile(h, 99)};
}
static void close_ok(int fd) {
    if (close(fd))
        die("close");
}

/* The caller owns path[PATH_MAX]. Restore its suffix after each descendant;
 * lstat ensures a symlink can never send the walk outside the requested tree. */
static int tree(char *path, size_t len, Histogram *h) {
    DIR *d = opendir(path);
    if (!d)
        return -1;
    int err = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            err = errno;
            break;
        }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        size_t n = strlen(e->d_name);
        if (len + n + 2 > PATH_MAX) {
            err = ENAMETOOLONG;
            break;
        }
        path[len] = '/';
        memcpy(path + len + 1, e->d_name, n + 1);
        struct stat st;
        uint64_t start = now_ns();
        int rc = lstat(path, &st);
        if (rc == 0) {
            observe(h, now_ns() - start);
            if (S_ISDIR(st.st_mode))
                rc = tree(path, len + 1 + n, h);
        }
        if (rc)
            err = errno;
        path[len] = '\0';
        if (err)
            break;
    }
    if (closedir(d) && !err)
        err = errno;
    if (err) {
        errno = err;
        return -1;
    }
    return 0;
}
static void file_path(char path[32], unsigned i) {
    snprintf(path, 32, "d%u/f%03u", i % 10, i / 10);
}
static void cleanup(void) {
    if (!scratch[0])
        return;
    if (chdir(scratch)) {
        perror(scratch);
        _Exit(EXIT_FAILURE);
    }
    int err = 0;
    char path[32];
    /* Each name was created exclusively by this process. No directory walk
     * (and no additional lstat round trip per file on NFS) is needed here. */
    for (unsigned i = 0; i < made_files; i++) {
        file_path(path, i);
        if (unlink(path)) {
            perror(path);
            err = 1;
        }
    }
    for (unsigned i = 0; i < made_dirs; i++) {
        snprintf(path, sizeof(path), "d%u", i);
        if (rmdir(path)) {
            perror(path);
            err = 1;
        }
    }
    if (made_data && unlink("data")) {
        perror("data");
        err = 1;
    }
    if (chdir(target) || rmdir(scratch)) {
        perror(scratch);
        err = 1;
    }
    if (err)
        _Exit(EXIT_FAILURE);
    scratch[0] = '\0';
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int ready;
    uint64_t deadline;
} Gate;
typedef struct {
    Gate *gate;
    int fd, writing, random_io, err;
    size_t block;
    uint64_t seed;
    void *buf;
    Histogram h;
} Worker;
static uint64_t gate_wait(Gate *g) {
    pthread_ok(pthread_mutex_lock(&g->mu), "gate lock");
    g->ready++;
    pthread_ok(pthread_cond_broadcast(&g->cv), "gate ready");
    while (!g->deadline)
        pthread_ok(pthread_cond_wait(&g->cv, &g->mu), "gate wait");
    uint64_t deadline = g->deadline;
    pthread_ok(pthread_mutex_unlock(&g->mu), "gate unlock");
    return deadline;
}
static uint64_t gate_start(Gate *g, int qd, uint64_t window) {
    pthread_ok(pthread_mutex_lock(&g->mu), "start lock");
    while (g->ready != qd)
        pthread_ok(pthread_cond_wait(&g->cv, &g->mu), "ready wait");
    uint64_t start = now_ns();
    g->deadline = start + window;
    pthread_ok(pthread_cond_broadcast(&g->cv), "start workers");
    pthread_ok(pthread_mutex_unlock(&g->mu), "start unlock");
    return start;
}
static void *io_worker(void *arg) {
    Worker *w = arg;
    uint64_t deadline = gate_wait(w->gate);
    uint32_t block = 0, mask = (uint32_t)(FILE_BYTES / w->block - 1);
    do {
        if (w->random_io)
            block = pcg32(&w->seed) & mask;
        off_t off = (off_t)(block * w->block);
        uint64_t begin = now_ns();
        ssize_t n =
            w->writing ? pwrite(w->fd, w->buf, w->block, off) : pread(w->fd, w->buf, w->block, off);
        uint64_t end = now_ns();
        if (n != (ssize_t)w->block) {
            w->err = n < 0 ? errno : EIO;
            break;
        }
        observe(&w->h, end - begin);
        block = (block + 1) & mask;
        if (end >= deadline)
            break;
    } while (1);
    return NULL;
}
static void io_row(int fd, uint64_t window, const char *name, size_t block, int writing, int random_io,
                   int qd) {
    Gate g = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0};
    pthread_t threads[MAX_QD];
    Worker *workers = calloc((size_t)qd, sizeof(*workers));
    if (!workers)
        die("calloc workers");
    for (int i = 0; i < qd; i++) {
        Worker *w = &workers[i];
        w->gate = &g;
        w->fd = fd;
        w->block = block;
        w->writing = writing;
        w->random_io = random_io;
        w->seed = UINT64_C(123456789) * (unsigned)(i + 1);
        w->buf = malloc(block);
        if (!w->buf)
            die("malloc block");
        fill(w->buf, block, w->seed);
        pthread_ok(pthread_create(&threads[i], NULL, io_worker, w), "pthread_create");
    }
    uint64_t start = gate_start(&g, qd, window);
    for (int i = 0; i < qd; i++)
        pthread_ok(pthread_join(threads[i], NULL), "pthread_join");
    if (writing && fsync(fd))
        die("fsync workload");
    uint64_t elapsed = now_ns() - start;
    Histogram h = {{0}, 0};
    for (int i = 0; i < qd; i++) {
        Worker *w = &workers[i];
        if (w->err) {
            errno = w->err;
            die(name);
        }
        h.count += w->h.count;
        for (size_t j = 0; j < HIST_BINS; j++)
            h.bins[j] += w->h.bins[j];
        free(w->buf);
    }
    free(workers);
    pthread_ok(pthread_cond_destroy(&g.cv), "destroy cond");
    pthread_ok(pthread_mutex_destroy(&g.mu), "destroy mutex");
    record(name, random_io ? "IOPS" : "MiB/s", block * h.count, elapsed, &h);
}
/* Filter an index of 32-byte records by first-byte tag in randomly positioned
 * pages. Both paths warm and byte-check each page once before the timed scan. */
enum {
    PAGE_BYTES = 4096,
    SCAN_PAGES = 4096,
    SCAN_BYTES = SCAN_PAGES * PAGE_BYTES,
    SCAN_QD = 8,
    SCAN_PASSES = 4,
    SCAN_OPS = SCAN_PAGES * SCAN_PASSES
};
static unsigned scan_offset(unsigned i) {
    return ((i * 7919u + 1597u + (i / SCAN_PAGES) * 73u) % SCAN_PAGES) * PAGE_BYTES;
}
static unsigned count_tags(const unsigned char *page) {
    unsigned matches = 0;
    for (unsigned j = 0; j < PAGE_BYTES; j += 32)
        matches += page[j] >= 128;
    return matches;
}
static void check_page(const unsigned char *page, const unsigned char *expected) {
    if (memcmp(page, expected, PAGE_BYTES)) {
        errno = EIO;
        die("scatter scan: incorrect page");
    }
}
static void check_read(ssize_t n) {
    if (n != PAGE_BYTES) {
        if (n >= 0)
            errno = EIO;
        die("scatter scan: read");
    }
}
typedef struct {
    Gate *gate;
    int fd;
    unsigned lane, matches;
    uint64_t end;
    const unsigned char *expected;
} ScanWorker;
static void *scan_worker(void *arg) {
    ScanWorker *w = arg;
    unsigned char page[PAGE_BYTES];
    for (unsigned i = w->lane; i < SCAN_PAGES; i += SCAN_QD) {
        unsigned off = scan_offset(i);
        check_read(pread(w->fd, page, sizeof(page), off));
        check_page(page, w->expected + off);
    }
    gate_wait(w->gate);
    unsigned matches = 0;
    for (unsigned i = w->lane; i < SCAN_OPS; i += SCAN_QD) {
        check_read(pread(w->fd, page, sizeof(page), scan_offset(i)));
        matches += count_tags(page);
    }
    w->end = now_ns();
    w->matches = matches;
    return NULL;
}
static void *require_symbol(const char *name) {
    void *sym = dlsym(RTLD_DEFAULT, name);
    if (!sym) {
        fprintf(stderr, "scatter scan: hook must export %s\n", name);
        exit(EXIT_FAILURE);
    }
    return sym;
}
static void scatter_scan(int fd, const unsigned char *expected, int direct) {
    uint64_t start, end = 0;
    unsigned matches = 0;
    if (direct) {
        __typeof__(&ovnfs_io_borrow) borrow = require_symbol("ovnfs_io_borrow");
        __typeof__(&ovnfs_io_submit) submit = require_symbol("ovnfs_io_submit");
        __typeof__(&ovnfs_io_release) release = require_symbol("ovnfs_io_release");
        ovnfs_io_buffer slab;
        if (borrow(SCAN_QD * PAGE_BYTES, &slab))
            die("scatter scan: borrow");
        ovnfs_io_request requests[SCAN_QD];
        for (unsigned j = 0; j < SCAN_QD; j++)
            requests[j] = (ovnfs_io_request){.operation = OVNFS_IO_READ,
                                             .fd = fd,
                                             .buffer = &slab,
                                             .buffer_offset = j * PAGE_BYTES,
                                             .length = PAGE_BYTES};
        start = 0;
        for (unsigned timed = 0; timed <= 1; timed++) {
            if (timed)
                start = now_ns();
            unsigned count = timed ? SCAN_OPS : SCAN_PAGES;
            for (unsigned i = 0; i < count; i += SCAN_QD) {
                for (unsigned j = 0; j < SCAN_QD; j++)
                    requests[j].file_offset = scan_offset(i + j);
                if (submit(requests, SCAN_QD))
                    die("scatter scan: submit");
                for (unsigned j = 0; j < SCAN_QD; j++) {
                    if (requests[j].result < 0)
                        errno = (int)-requests[j].result;
                    check_read(requests[j].result);
                    const unsigned char *page = (unsigned char *)slab.data + j * PAGE_BYTES;
                    if (timed)
                        matches += count_tags(page);
                    else
                        check_page(page, expected + requests[j].file_offset);
                }
            }
        }
        end = now_ns();
        if (release(&slab))
            die("scatter scan: release");
    } else {
        Gate g = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0};
        ScanWorker workers[SCAN_QD];
        pthread_t threads[SCAN_QD];
        for (unsigned i = 0; i < SCAN_QD; i++) {
            workers[i] = (ScanWorker){.gate = &g, .fd = fd, .lane = i, .expected = expected};
            pthread_ok(pthread_create(&threads[i], NULL, scan_worker, &workers[i]),
                       "create scan worker");
        }
        start = gate_start(&g, SCAN_QD, 0);
        for (unsigned i = 0; i < SCAN_QD; i++) {
            pthread_ok(pthread_join(threads[i], NULL), "join scan worker");
            if (end < workers[i].end)
                end = workers[i].end;
            matches += workers[i].matches;
        }
        pthread_ok(pthread_cond_destroy(&g.cv), "destroy cond");
        pthread_ok(pthread_mutex_destroy(&g.mu), "destroy mutex");
    }
    unsigned wanted = 0;
    for (unsigned off = 0; off < SCAN_BYTES; off += PAGE_BYTES)
        wanted += count_tags(expected + off);
    if (matches != wanted * SCAN_PASSES) {
        errno = EIO;
        die("scatter scan: wrong match count");
    }
    rows[nrows++] = (Row){"Scatter scan (4 KiB, QD8)",
                          "pages/s",
                          (uint64_t)SCAN_OPS * PAGE_BYTES,
                          SCAN_OPS,
                          end - start,
                          0,
                          0};
}
static void metadata_rows(char *repo) {
    char paths[STAT_FILES][32];
    for (unsigned i = 0; i < 10; i++) {
        char dir[8];
        snprintf(dir, sizeof(dir), "d%u", i);
        if (mkdir(dir, 0700))
            die(dir);
        made_dirs++;
    }
    for (unsigned i = 0; i < STAT_FILES; i++)
        file_path(paths[i], i);
    char data[4096];
    fill(data, sizeof(data), 817);
    Histogram h = {{0}, 0};
    uint64_t start = now_ns();
    for (unsigned i = 0; i < 1000; i++) {
        uint64_t before = now_ns();
        int fd = open(paths[i], O_WRONLY | O_EXCL | O_CREAT, 0600);
        if (fd < 0)
            die(paths[i]);
        made_files++;
        ssize_t n = write(fd, data, sizeof(data));
        if (n != (ssize_t)sizeof(data)) {
            if (n >= 0)
                errno = EIO;
            die(paths[i]);
        }
        close_ok(fd);
        observe(&h, now_ns() - before);
    }
    record("Create+write+close (1,000 × 4 KiB)", "files/s", 1000 * sizeof(data), now_ns() - start, &h);
    for (unsigned i = 1000; i < STAT_FILES; i++) {
        int fd = open(paths[i], O_WRONLY | O_EXCL | O_CREAT, 0600);
        if (fd < 0)
            die(paths[i]);
        made_files++;
        close_ok(fd);
    }
    for (int warm = 0; warm <= 1; warm++) {
        memset(&h, 0, sizeof(h));
        start = now_ns();
        for (int pass = 0; pass < (warm ? 5 : 1); pass++) {
            for (unsigned i = 0; i < STAT_FILES; i++) {
                struct stat st;
                uint64_t before = now_ns();
                if (lstat(paths[i], &st))
                    die(paths[i]);
                observe(&h, now_ns() - before);
            }
        }
        record(warm ? "lstat storm warm (10,000 ops)" : "lstat storm cold (2,000 paths)", "ops/s", 0,
               now_ns() - start, &h);
    }
    memset(&h, 0, sizeof(h));
    start = now_ns();
    if (tree(repo, strlen(repo), &h))
        die(repo);
    record("Tree walk (readdir + lstat)", "entries/s", 0, now_ns() - start, &h);
}
static int emit(void) {
    puts("[");
    for (size_t i = 0; i < nrows; i++) {
        const Row *r = &rows[i];
        double seconds = r->elapsed / 1e9, rate = r->ops / seconds;
        printf("%s{\"name\":\"%s\",\"unit\":\"%s\",\"bytes\":%" PRIu64 ",\"operations\":%" PRIu64
               ",\"seconds\":%.9f,\"mib_per_second\":%.6f,\"iops\":%.6f,\"ops_per_second\":%.6f,"
               "\"total_ms\":%.6f,\"p50_us\":%.3f,\"p99_us\":%.3f}",
               i ? ",\n" : "", r->name, r->unit, r->bytes, r->ops, seconds, r->bytes / seconds / MIB,
               rate, rate, r->elapsed / 1e6, r->p50 / 1e3, r->p99 / 1e3);
    }
    puts("\n]");
    return fflush(stdout) == EOF || ferror(stdout) ? EXIT_FAILURE : EXIT_SUCCESS;
}
int main(int argc, char **argv) {
    int direct = argc > 1 && !strcmp(argv[argc - 1], "--direct");
    if (direct)
        argc--;
    if ((argc != 3 && argc != 4) || (strcmp(argv[1], "quick") && strcmp(argv[1], "full"))) {
        fprintf(stderr, "usage: bench_probe <quick|full> <target_dir> [repo_dir] [--direct]\n");
        return 2;
    }
    int full = !strcmp(argv[1], "full");
    char repo[PATH_MAX];
    if (argc == 4 && !realpath(argv[3], repo))
        die(argv[3]);
    if (!realpath(argv[2], target))
        die(argv[2]);
    if (snprintf(scratch, sizeof(scratch), "%s/.ovnfs-bench-XXXXXX", target) >= (int)sizeof(scratch)) {
        errno = ENAMETOOLONG;
        die(target);
    }
    if (!mkdtemp(scratch))
        die(scratch);
    if (atexit(cleanup)) {
        cleanup();
        return EXIT_FAILURE;
    }
    if (argc == 3)
        strcpy(repo, scratch);
    if (chdir(scratch))
        die(scratch);
    int fd = open("data", O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0)
        die("data");
    made_data = 1;
    void *buffer = malloc(MIB);
    unsigned char *expected = full ? malloc(SCAN_BYTES) : NULL;
    if (!buffer || (full && !expected))
        die("malloc seed data");
    for (size_t off = 0; off < FILE_BYTES; off += MIB) {
        void *seed = expected && off < SCAN_BYTES ? expected + off : buffer;
        fill(seed, MIB, UINT64_C(987654321) + off);
        ssize_t n = pwrite(fd, seed, MIB, (off_t)off);
        if (n != MIB) {
            if (n >= 0)
                errno = EIO;
            die("seed data");
        }
    }
    free(buffer);
    if (fsync(fd))
        die("fsync seed data");
    if (full) {
        scatter_scan(fd, expected, direct);
        free(expected);
    }
    uint64_t window = full ? UINT64_C(1500000000) : UINT64_C(750000000);
    io_row(fd, window, "Sequential read (1 MiB)", MIB, 0, 0, 1);
    io_row(fd, window, "Sequential write (1 MiB)", MIB, 1, 0, 1);
    io_row(fd, window, "Random read (4 KiB, QD1)", 4096, 0, 1, 1);
    io_row(fd, window, "Random write (4 KiB, QD1)", 4096, 1, 1, 1);
    if (full) {
        io_row(fd, window, "Sequential read (64 KiB)", 65536, 0, 0, 1);
        io_row(fd, window, "Sequential read (4 KiB)", 4096, 0, 0, 1);
        io_row(fd, window, "Sequential write (64 KiB)", 65536, 1, 0, 1);
        io_row(fd, window, "Sequential write (4 KiB)", 4096, 1, 0, 1);
        io_row(fd, window, "Random read (4 KiB, QD8)", 4096, 0, 1, 8);
        io_row(fd, window, "Random read (4 KiB, QD16)", 4096, 0, 1, 16);
        io_row(fd, window, "Random write (4 KiB, QD8)", 4096, 1, 1, 8);
        io_row(fd, window, "Random write (4 KiB, QD16)", 4096, 1, 1, 16);
    }
    close_ok(fd);
    if (full)
        metadata_rows(repo);
    cleanup();
    return emit();
}
