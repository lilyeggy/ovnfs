#include "hook_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <arpa/inet.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#else
#include <elf.h>
#include <sys/xattr.h>
#endif

static int deny(void) {
    errno = EPERM;
    return -1;
}
static int read_at(int fd, void *buf, size_t len, uint64_t off, uint64_t limit) {
    if (off > limit || len > limit - off)
        return deny();
    char *p = buf;
    while (len) {
        ssize_t n = OVNFS_REAL(pread)(fd, p, len, (off_t)off);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return deny();
        p += n;
        off += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}
#ifdef __APPLE__
bool ovnfs_sip_protected_path(const char *p) {
    static const char *const prefixes[] = {"/System/",   "/bin/",         "/sbin/",         "/usr/bin/",
                                           "/usr/sbin/", "/usr/libexec/", "/Library/Apple/"};
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(*prefixes); i++)
        if (!strncmp(p, prefixes[i], strlen(prefixes[i])))
            return true;
    return false;
}
/* Inspect the existing image only. Never change its signature or launch policy. */
static int signature(int fd, uint64_t begin, uint64_t end) {
    uint32_t hdr[3];
    if (read_at(fd, hdr, sizeof(hdr), begin, end) < 0)
        return -1;
    uint32_t total = ntohl(hdr[1]), count = ntohl(hdr[2]);
    if (ntohl(hdr[0]) != 0xfade0cc0 || total > end - begin || total < 12 || count > (total - 12) / 8)
        return deny();
    bool cd = false;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t index[2], blob[4];
        if (read_at(fd, index, 8, begin + 12 + 8ull * i, begin + total) < 0)
            return -1;
        uint32_t slot = ntohl(index[0]);
        if (slot == 5 || slot == 7)
            return deny(); /* XML/DER entitlements */
        if (slot != 0 && !(slot >= 0x1000 && slot <= 0x1005))
            continue;
        if (read_at(fd, blob, sizeof(blob), begin + ntohl(index[1]), begin + total) < 0)
            return -1;
        /* Restricted and platform programs strip loader variables; library
         * validation and the hardened runtime may refuse the hook entirely. */
        if (ntohl(blob[0]) != 0xfade0c02 ||
            (ntohl(blob[3]) & (0x10u | 0x800u | 0x2000u | 0x10000u | 0x4000000u)))
            return deny();
        cd = true;
    }
    return cd ? 0 : deny();
}
static int slice(int fd, uint64_t start, uint64_t end) {
    struct mach_header_64 h;
    if (read_at(fd, &h, sizeof(h), start, end) < 0)
        return -1;
    if (h.magic != MH_MAGIC_64 || h.filetype != MH_EXECUTE || !(h.flags & MH_DYLDLINK) ||
        h.sizeofcmds > end - start - sizeof(h))
        return deny();
    uint64_t off = start + sizeof(h), limit = off + h.sizeofcmds;
    bool dyld = false;
    for (uint32_t i = 0; i < h.ncmds; i++) {
        struct load_command c;
        if (read_at(fd, &c, sizeof(c), off, limit) < 0)
            return -1;
        if (c.cmdsize < sizeof(c) || c.cmdsize > limit - off)
            return deny();
        if (c.cmd == LC_LOAD_DYLINKER)
            dyld = true;
        if (c.cmd == LC_SEGMENT_64) {
            struct segment_command_64 s;
            if (read_at(fd, &s, sizeof(s), off, off + c.cmdsize) < 0)
                return -1;
            if (!strncmp(s.segname, "__RESTRICT", sizeof(s.segname)))
                return deny();
        }
        if (c.cmd == LC_CODE_SIGNATURE) {
            struct linkedit_data_command d;
            if (read_at(fd, &d, sizeof(d), off, off + c.cmdsize) < 0)
                return -1;
            if (d.dataoff > end - start || d.datasize > end - start - d.dataoff)
                return deny();
            if (signature(fd, start + d.dataoff, start + d.dataoff + d.datasize) < 0)
                return -1;
        }
        off += c.cmdsize;
    }
    return dyld ? 0 : deny();
}
static int eligible(int fd, uint64_t size) {
    struct fat_header h;
    if (read_at(fd, &h, sizeof(h), 0, size) < 0)
        return -1;
    if (h.magic == MH_MAGIC_64)
        return slice(fd, 0, size);
    bool wide = ntohl(h.magic) == FAT_MAGIC_64;
    if (!wide && ntohl(h.magic) != FAT_MAGIC)
        return deny();
    uint32_t n = ntohl(h.nfat_arch);
    if (!n || n > 64)
        return deny();
    for (uint32_t i = 0; i < n; i++) {
        uint64_t off, len;
        if (wide) {
            struct fat_arch_64 a;
            if (read_at(fd, &a, sizeof(a), sizeof(h) + (uint64_t)i * sizeof(a), size) < 0)
                return -1;
            off = __builtin_bswap64(a.offset);
            len = __builtin_bswap64(a.size);
        } else {
            struct fat_arch a;
            if (read_at(fd, &a, sizeof(a), sizeof(h) + (uint64_t)i * sizeof(a), size) < 0)
                return -1;
            off = ntohl(a.offset);
            len = ntohl(a.size);
        }
        if (off > size || len > size - off || slice(fd, off, off + len) < 0)
            return deny();
    }
    return 0;
}
#else
/* Match the CLI's Linux Go check on the actual inode, including fexecve.
 * Most ELF section names fit in one read; never allocate based on file input. */
static int reject_go(int fd, const Elf64_Ehdr *h, uint64_t size) {
    if (h->e_shstrndx == SHN_UNDEF)
        return 0; /* Section names are optional. */
    uint64_t table = h->e_shoff, count = h->e_shnum, names = h->e_shstrndx;
    if (h->e_shentsize != sizeof(Elf64_Shdr) || table > size)
        return deny();
    if (!count || names == SHN_XINDEX) {
        Elf64_Shdr zero;
        if (read_at(fd, &zero, sizeof(zero), table, size) < 0)
            return -1;
        if (!count)
            count = zero.sh_size;
        if (names == SHN_XINDEX)
            names = zero.sh_link;
    }
    if (count > (size - table) / sizeof(Elf64_Shdr) || names >= count)
        return deny();
    Elf64_Shdr strings;
    if (read_at(fd, &strings, sizeof(strings), table + names * sizeof(strings), size) < 0)
        return -1;
    if (strings.sh_type != SHT_STRTAB || strings.sh_offset > size ||
        strings.sh_size > size - strings.sh_offset)
        return deny();
    char cache[1024], tail[sizeof(".note.go.buildid")];
    size_t cached = strings.sh_size < sizeof(cache) ? (size_t)strings.sh_size : sizeof(cache);
    if (read_at(fd, cache, cached, strings.sh_offset, size) < 0)
        return -1;
    for (uint64_t i = 0; i < count;) {
        Elf64_Shdr sections[16];
        size_t n = count - i < 16 ? (size_t)(count - i) : 16;
        if (read_at(fd, sections, n * sizeof(*sections), table + i * sizeof(*sections), size) < 0)
            return -1;
        for (size_t j = 0; j < n; j++) {
            uint32_t off = sections[j].sh_name;
            if (off >= strings.sh_size)
                return deny();
            size_t len =
                strings.sh_size - off < sizeof(tail) ? (size_t)(strings.sh_size - off) : sizeof(tail);
            const char *name;
            if (off < cached && len <= cached - off)
                name = cache + off;
            else {
                if (read_at(fd, tail, len, strings.sh_offset + off, size) < 0)
                    return -1;
                name = tail;
            }
#define NAMED(s) (len >= sizeof(s) && !memcmp(name, s, sizeof(s)))
            if (NAMED(".note.go.buildid") || NAMED(".gopclntab") || NAMED(".go.buildinfo"))
                return deny();
#undef NAMED
        }
        i += n;
    }
    return 0;
}
static int eligible(int fd, uint64_t size) {
    ssize_t caps = OVNFS_NEXT(fgetxattr)(fd, "security.capability", NULL, 0);
    if (caps >= 0 || (errno != ENODATA && errno != ENOTSUP))
        return deny();
    Elf64_Ehdr h;
    if (read_at(fd, &h, sizeof(h), 0, size) < 0)
        return -1;
    if (memcmp(h.e_ident, ELFMAG, SELFMAG) || h.e_ident[EI_CLASS] != ELFCLASS64 ||
        h.e_ident[EI_DATA] != ELFDATA2LSB || h.e_phentsize != sizeof(Elf64_Phdr))
        return deny();
    for (unsigned i = 0; i < h.e_phnum; i++) {
        Elf64_Phdr p;
        if (h.e_phoff > size || (uint64_t)i * sizeof(p) > size - h.e_phoff ||
            read_at(fd, &p, sizeof(p), h.e_phoff + i * sizeof(p), size) < 0)
            return deny();
        if (p.p_type == PT_INTERP)
            return reject_go(fd, &h, size);
    }
    return deny();
}
#endif
#ifndef __APPLE__
/* Validate the still-open image, including a deleted inode, without resolving its path. */
int ovnfs_exec_fd_eligible(int fd) {
    struct stat st;
    if (OVNFS_REAL(fstat)(fd, &st) < 0)
        return -1;
    if (!S_ISREG(st.st_mode) || (st.st_mode & (S_ISUID | S_ISGID)))
        return deny();
    return eligible(fd, (uint64_t)st.st_size);
}
#endif
/* Return the eligible original image; never silently launch outside the hook. */
int ovnfs_sip_make_injectable(const char *program, char out[PATH_MAX]) {
    if (!OVNFS_REAL(realpath)(program, out))
        return -1;
#ifdef __APPLE__
    if (ovnfs_sip_protected_path(out))
        return deny();
#endif
    int fd = OVNFS_REAL(open)(out, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat st;
    int rc = OVNFS_REAL(fstat)(fd, &st);
    if (!rc) {
        if (!S_ISREG(st.st_mode) || (st.st_mode & (S_ISUID | S_ISGID)))
            rc = deny();
        else
            rc = eligible(fd, (uint64_t)st.st_size);
    }
    int e = errno;
    OVNFS_REAL(close)(fd);
    errno = e;
    return rc;
}
