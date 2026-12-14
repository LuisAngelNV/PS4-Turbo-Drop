#include "fs_utils.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __ORBIS__
#include <sys/statfs.h>

/* Orbis OS (FreeBSD 9 ABI) struct stat uses uint16_t st_mode + uint16_t st_nlink,
 * whereas OpenOrbis musl defines mode_t as uint32_t (shifting st_size from 72 to 80,
 * causing st.st_size to read st_blocks). Also musl's lstat()/fstatat() returns ENOSYS. */
typedef struct {
    uint32_t st_dev;
    uint32_t st_ino;
    uint16_t st_mode;
    uint16_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t st_rdev;
    int64_t  st_atime_sec;
    int64_t  st_atime_nsec;
    int64_t  st_mtime_sec;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime_sec;
    int64_t  st_ctime_nsec;
    int64_t  st_size;
    int64_t  st_blocks;
    uint32_t st_blksize;
    uint32_t st_flags;
    uint32_t st_gen;
    int32_t  st_lspare;
    int64_t  st_birthtime_sec;
    int64_t  st_birthtime_nsec;
} OrbisRawStat;

_Static_assert(offsetof(OrbisRawStat, st_mode) == 8, "Orbis st_mode offset");
_Static_assert(offsetof(OrbisRawStat, st_mtime_sec) == 40, "Orbis st_mtime offset");
_Static_assert(offsetof(OrbisRawStat, st_size) == 72, "Orbis st_size offset");
_Static_assert(offsetof(OrbisRawStat, st_blocks) == 80, "Orbis st_blocks offset");

typedef union {
    OrbisRawStat raw;
    struct stat compat;
    unsigned char pad[256];
} OrbisStatBuf;
#elif defined(__has_include)
#if __has_include(<sys/statvfs.h>)
#include <sys/statvfs.h>
#define HAVE_STATVFS 1
#endif
#endif

int fs_stat_info(const char *path, FsStatInfo *out) {
    if (!path || !out) return -1;
    memset(out, 0, sizeof(*out));
#ifdef __ORBIS__
    OrbisStatBuf sb;
    memset(&sb, 0, sizeof(sb));
    if (stat(path, &sb.compat) != 0) return -1;
    out->mode = (uint32_t)sb.raw.st_mode;
    out->is_dir = S_ISDIR(sb.raw.st_mode) ? 1 : 0;
    out->is_reg = S_ISREG(sb.raw.st_mode) ? 1 : 0;
    out->size = (sb.raw.st_size > 0) ? (uint64_t)sb.raw.st_size : 0ULL;
    out->mtime_sec = (sb.raw.st_mtime_sec > 0) ? (uint64_t)sb.raw.st_mtime_sec : 0ULL;
    return 0;
#else
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    out->mode = (uint32_t)st.st_mode;
    out->is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    out->is_reg = S_ISREG(st.st_mode) ? 1 : 0;
    out->size = (st.st_size > 0) ? (uint64_t)st.st_size : 0ULL;
    out->mtime_sec = (st.st_mtime > 0) ? (uint64_t)st.st_mtime : 0ULL;
    return 0;
#endif
}

int fs_fstat_info(int fd, FsStatInfo *out) {
    if (fd < 0 || !out) return -1;
    memset(out, 0, sizeof(*out));
#ifdef __ORBIS__
    OrbisStatBuf sb;
    memset(&sb, 0, sizeof(sb));
    if (fstat(fd, &sb.compat) != 0) return -1;
    out->mode = (uint32_t)sb.raw.st_mode;
    out->is_dir = S_ISDIR(sb.raw.st_mode) ? 1 : 0;
    out->is_reg = S_ISREG(sb.raw.st_mode) ? 1 : 0;
    out->size = (sb.raw.st_size > 0) ? (uint64_t)sb.raw.st_size : 0ULL;
    out->mtime_sec = (sb.raw.st_mtime_sec > 0) ? (uint64_t)sb.raw.st_mtime_sec : 0ULL;
    return 0;
#else
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    out->mode = (uint32_t)st.st_mode;
    out->is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    out->is_reg = S_ISREG(st.st_mode) ? 1 : 0;
    out->size = (st.st_size > 0) ? (uint64_t)st.st_size : 0ULL;
    out->mtime_sec = (st.st_mtime > 0) ? (uint64_t)st.st_mtime : 0ULL;
    return 0;
#endif
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void fs_url_decode(const char *src, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 1 < dst_sz; si++) {
        if (src[si] == '%' && isxdigit((unsigned char)src[si + 1]) && isxdigit((unsigned char)src[si + 2])) {
            int hi = hex_val(src[si + 1]);
            int lo = hex_val(src[si + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[di++] = (char)((hi << 4) | lo);
                si += 2;
                continue;
            }
        } else if (src[si] == '+') {
            dst[di++] = ' ';
            continue;
        }
        dst[di++] = src[si];
    }
    dst[di] = '\0';
}

int fs_sanitize_virtual_path(const char *vpath, char *out, size_t out_sz) {
    if (!vpath || !out || out_sz < 2) return -1;

    char tmp[1024];
    size_t len = strlen(vpath);
    if (len >= sizeof(tmp)) return -1;
    for (size_t i = 0; i <= len; i++) {
        tmp[i] = (vpath[i] == '\\') ? '/' : vpath[i];
    }

    char *parts[128];
    int nparts = 0;
    char *save = NULL;
    char *tok = strtok_r(tmp, "/", &save);
    while (tok) {
        if (strcmp(tok, ".") == 0 || tok[0] == '\0') {
            tok = strtok_r(NULL, "/", &save);
            continue;
        }
        if (strcmp(tok, "..") == 0) {
            return -1;
        }
        if (nparts >= 128) return -1;
        parts[nparts++] = tok;
        tok = strtok_r(NULL, "/", &save);
    }

    if (nparts == 0) {
        snprintf(out, out_sz, "/");
        return 0;
    }

    size_t pos = 0;
    for (int i = 0; i < nparts; i++) {
        int written = snprintf(out + pos, out_sz - pos, "/%s", parts[i]);
        if (written < 0 || (size_t)written >= out_sz - pos) return -1;
        pos += (size_t)written;
    }
    return 0;
}

int fs_join_root(const char *root_prefix, const char *vpath, char *out, size_t out_sz) {
    char clean[1024];
    if (fs_sanitize_virtual_path(vpath, clean, sizeof(clean)) != 0) return -1;

    if (!root_prefix || root_prefix[0] == '\0') {
        if (strlen(clean) >= out_sz) return -1;
        strcpy(out, clean);
        return 0;
    }

    size_t rlen = strlen(root_prefix);
    while (rlen > 1 && root_prefix[rlen - 1] == '/') rlen--;

    int w = snprintf(out, out_sz, "%.*s%s", (int)rlen, root_prefix, clean);
    if (w < 0 || (size_t)w >= out_sz) return -1;
    return 0;
}

int fs_mkdir_p(const char *path, mode_t mode) {
    if (!path || path[0] == '\0') return -1;
    char buf[1024];
    size_t len = strlen(path);
    if (len >= sizeof(buf)) return -1;
    memcpy(buf, path, len + 1);

    for (char *p = buf + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(buf, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

int fs_rm_rf(const char *path) {
    FsStatInfo st;
    if (fs_stat_info(path, &st) != 0) return -1;

    if (!st.is_dir) {
        return unlink(path);
    }

    DIR *d = opendir(path);
    if (!d) return -1;

    struct dirent *ent;
    int rc = 0;
    char child[1024];
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) {
            rc = -1;
            break;
        }
        if (fs_rm_rf(child) != 0) {
            rc = -1;
            break;
        }
    }
    closedir(d);
    if (rc != 0) return -1;
    return rmdir(path);
}

int fs_dir_exists(const char *path) {
    FsStatInfo st;
    if (fs_stat_info(path, &st) != 0) return 0;
    return st.is_dir;
}

void fs_storage_stats(const char *path, uint64_t *free_bytes, uint64_t *total_bytes) {
    if (free_bytes) *free_bytes = 0;
    if (total_bytes) *total_bytes = 0;
#ifdef __ORBIS__
    /* OpenOrbis musl statvfs() leaves struct statvfs uninitialized on PS4 (#ifndef PS4).
     * Use open() + fstatfs() directly so we read the real Orbis kernel statfs values. */
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        struct statfs st;
        memset(&st, 0, sizeof(st));
        if (fstatfs(fd, &st) == 0 && st.f_bsize > 0) {
            uint64_t avail = st.f_bavail > 0 ? (uint64_t)st.f_bavail : 0ULL;
            if (free_bytes) *free_bytes = avail * (uint64_t)st.f_bsize;
            if (total_bytes) *total_bytes = (uint64_t)st.f_blocks * (uint64_t)st.f_bsize;
        }
        close(fd);
    }
#elif defined(HAVE_STATVFS)
    struct statvfs st;
    memset(&st, 0, sizeof(st));
    if (statvfs(path, &st) == 0) {
        if (free_bytes) *free_bytes = (uint64_t)st.f_bavail * (uint64_t)st.f_frsize;
        if (total_bytes) *total_bytes = (uint64_t)st.f_blocks * (uint64_t)st.f_frsize;
    }
#else
    (void)path;
#endif
}

void fs_json_escape(const char *src, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 2 < dst_sz; si++) {
        unsigned char c = (unsigned char)src[si];
        if (c == '"' || c == '\\') {
            dst[di++] = '\\';
            dst[di++] = (char)c;
        } else if (c == '\n') {
            dst[di++] = '\\';
            dst[di++] = 'n';
        } else if (c == '\r') {
            dst[di++] = '\\';
            dst[di++] = 'r';
        } else if (c == '\t') {
            dst[di++] = '\\';
            dst[di++] = 't';
        } else if (c < 0x20) {
            continue;
        } else {
            dst[di++] = (char)c;
        }
    }
    dst[di] = '\0';
}
