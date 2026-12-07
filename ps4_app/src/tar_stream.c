#include "tar_stream.h"
#include "fs_utils.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define TAR_IO_BUF_SIZE (1024 * 1024)

typedef struct {
    int fd;
    const unsigned char *init_buf;
    size_t init_len;
    size_t init_pos;
    uint64_t remaining;
    uint64_t total_read;
} TarReader;

static ssize_t tar_read_exact(TarReader *r, unsigned char *dst, size_t n) {
    size_t got = 0;
    while (got < n && r->remaining > 0) {
        size_t want = n - got;
        if (want > r->remaining) want = (size_t)r->remaining;

        if (r->init_pos < r->init_len) {
            size_t avail = r->init_len - r->init_pos;
            size_t take = avail < want ? avail : want;
            memcpy(dst + got, r->init_buf + r->init_pos, take);
            r->init_pos += take;
            got += take;
            r->remaining -= take;
            r->total_read += take;
            continue;
        }

        ssize_t rc = recv(r->fd, dst + got, want, 0);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc == 0) break;
        got += (size_t)rc;
        r->remaining -= (uint64_t)rc;
        r->total_read += (uint64_t)rc;
    }
    return (ssize_t)got;
}

static int tar_skip_bytes(TarReader *r, unsigned char *scratch, size_t scratch_sz, uint64_t n) {
    while (n > 0) {
        size_t chunk = n > scratch_sz ? scratch_sz : (size_t)n;
        ssize_t rc = tar_read_exact(r, scratch, chunk);
        if (rc <= 0) return -1;
        n -= (uint64_t)rc;
    }
    return 0;
}

static uint64_t parse_tar_size(const unsigned char *field, size_t len) {
    if (len > 0 && (field[0] & 0x80) != 0) {
        uint64_t val = (uint64_t)(field[0] & 0x7F);
        for (size_t i = 1; i < len; i++) {
            val = (val << 8) | (uint64_t)field[i];
        }
        return val;
    }
    uint64_t val = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = field[i];
        if (c == '\0' || c == ' ') {
            if (val != 0) break;
            continue;
        }
        if (c >= '0' && c <= '7') {
            val = (val << 3) | (uint64_t)(c - '0');
        }
    }
    return val;
}

static int is_zero_block(const unsigned char *blk) {
    for (size_t i = 0; i < 512; i++) {
        if (blk[i] != 0) return 0;
    }
    return 1;
}

static int sanitize_archive_entry(const char *raw, char *out, size_t out_sz) {
    char clean[1024];
    if (fs_sanitize_virtual_path(raw, clean, sizeof(clean)) != 0) return -1;
    if (strcmp(clean, "/") == 0) return -1;
    const char *rel = clean + 1;  /* strip leading '/' */
    if (strlen(rel) >= out_sz) return -1;
    strcpy(out, rel);
    return 0;
}

int tar_extract_from_fd(
    int sock_fd,
    const char *dest_dir,
    uint64_t content_length,
    const unsigned char *initial_buf,
    size_t initial_len,
    int *out_files,
    uint64_t *out_bytes,
    tar_progress_cb progress_cb,
    void *userdata
) {
    if (out_files) *out_files = 0;
    if (out_bytes) *out_bytes = 0;

    if (fs_mkdir_p(dest_dir, 0755) != 0) return -1;

    unsigned char *io_buf = (unsigned char *)malloc(TAR_IO_BUF_SIZE);
    if (!io_buf) return -1;

    TarReader reader;
    reader.fd = sock_fd;
    reader.init_buf = initial_buf;
    reader.init_len = initial_len;
    reader.init_pos = 0;
    reader.remaining = content_length;
    reader.total_read = 0;

    int files = 0;
    int status = 0;
    unsigned char hdr[512];

    while (reader.remaining > 0) {
        ssize_t n = tar_read_exact(&reader, hdr, 512);
        if (n == 0) break;
        if (n != 512) {
            status = -1;
            break;
        }
        if (is_zero_block(hdr)) {
            /* Drain trailing EOF block/padding */
            while (reader.remaining > 0) {
                size_t to_drain = reader.remaining > TAR_IO_BUF_SIZE ? TAR_IO_BUF_SIZE : (size_t)reader.remaining;
                if (tar_read_exact(&reader, io_buf, to_drain) <= 0) break;
            }
            break;
        }

        char name[101];
        char prefix[156];
        memcpy(name, hdr, 100);
        name[100] = '\0';
        memcpy(prefix, hdr + 345, 155);
        prefix[155] = '\0';

        char full_raw[300];
        if (prefix[0] != '\0') {
            snprintf(full_raw, sizeof(full_raw), "%s/%s", prefix, name);
        } else {
            snprintf(full_raw, sizeof(full_raw), "%s", name);
        }

        uint64_t fsize = parse_tar_size(hdr + 124, 12);
        char typeflag = (char)hdr[156];
        size_t full_len = strlen(full_raw);
        int is_dir = (typeflag == '5') || (full_len > 0 && full_raw[full_len - 1] == '/');
        int is_reg = (typeflag == '0' || typeflag == '\0') && !is_dir;

        char rel[512];
        if ((!is_dir && !is_reg) || sanitize_archive_entry(full_raw, rel, sizeof(rel)) != 0) {
            uint64_t skip = ((fsize + 511ULL) / 512ULL) * 512ULL;
            if (tar_skip_bytes(&reader, io_buf, TAR_IO_BUF_SIZE, skip) != 0) {
                status = -1;
                break;
            }
            continue;
        }

        char target[1024];
        if (snprintf(target, sizeof(target), "%s/%s", dest_dir, rel) >= (int)sizeof(target)) {
            status = -1;
            break;
        }

        if (is_dir) {
            if (fs_mkdir_p(target, 0755) != 0) {
                status = -1;
                break;
            }
            uint64_t skip = ((fsize + 511ULL) / 512ULL) * 512ULL;
            if (skip > 0 && tar_skip_bytes(&reader, io_buf, TAR_IO_BUF_SIZE, skip) != 0) {
                status = -1;
                break;
            }
            continue;
        }

        /* Ensure parent directory exists */
        char *slash = strrchr(target, '/');
        if (slash) {
            *slash = '\0';
            if (fs_mkdir_p(target, 0755) != 0) {
                status = -1;
                break;
            }
            *slash = '/';
        }

        int out_fd = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out_fd < 0) {
            status = -1;
            break;
        }

        uint64_t left = fsize;
        while (left > 0) {
            size_t chunk = left > TAR_IO_BUF_SIZE ? TAR_IO_BUF_SIZE : (size_t)left;
            ssize_t got = tar_read_exact(&reader, io_buf, chunk);
            if (got <= 0) {
                status = -1;
                break;
            }
            size_t off = 0;
            while (off < (size_t)got) {
                ssize_t wr = write(out_fd, io_buf + off, (size_t)got - off);
                if (wr <= 0) {
                    if (errno == EINTR) continue;
                    status = -1;
                    break;
                }
                off += (size_t)wr;
            }
            if (status != 0) break;
            left -= (uint64_t)got;
            if (progress_cb) progress_cb(reader.total_read, userdata);
        }
        close(out_fd);
        if (status != 0) break;

        uint64_t pad = (512ULL - (fsize % 512ULL)) % 512ULL;
        if (pad > 0 && tar_skip_bytes(&reader, io_buf, TAR_IO_BUF_SIZE, pad) != 0) {
            status = -1;
            break;
        }
        files++;
    }

    free(io_buf);
    if (out_files) *out_files = files;
    if (out_bytes) *out_bytes = reader.total_read;
    return status;
}

static int send_all(int fd, const unsigned char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static void write_octal(unsigned char *dst, size_t len, uint64_t val) {
    memset(dst, '0', len - 1);
    dst[len - 1] = '\0';
    for (size_t i = len - 1; i > 0; i--) {
        dst[i - 1] = (unsigned char)('0' + (val & 7U));
        val >>= 3;
    }
}

static void build_ustar_header(unsigned char *hdr, const char *rel_path, uint64_t size, int is_dir, uint64_t mtime) {
    memset(hdr, 0, 512);
    size_t plen = strlen(rel_path);
    if (plen <= 100) {
        memcpy(hdr, rel_path, plen);
    } else {
        /* Split at '/' into prefix (max 155) + name (max 100) */
        const char *split = NULL;
        for (const char *p = rel_path; *p != '\0'; p++) {
            if (*p == '/' && (size_t)(p - rel_path) <= 155 && strlen(p + 1) <= 100) {
                split = p;
            }
        }
        if (split) {
            memcpy(hdr + 345, rel_path, (size_t)(split - rel_path));
            size_t nlen = strlen(split + 1);
            memcpy(hdr, split + 1, nlen > 100 ? 100 : nlen);
        } else {
            memcpy(hdr, rel_path, 100);
        }
    }

    write_octal(hdr + 100, 8, is_dir ? 0755U : 0644U);
    write_octal(hdr + 108, 8, 0);
    write_octal(hdr + 116, 8, 0);
    write_octal(hdr + 124, 12, is_dir ? 0ULL : size);
    write_octal(hdr + 136, 12, mtime);
    memset(hdr + 148, ' ', 8);
    hdr[156] = is_dir ? '5' : '0';
    memcpy(hdr + 257, "ustar", 6);
    memcpy(hdr + 263, "00", 2);

    unsigned int sum = 0;
    for (size_t i = 0; i < 512; i++) sum += hdr[i];
    write_octal(hdr + 148, 7, sum);
    hdr[155] = ' ';
}

static int walk_calc_size(const char *disk_path, const char *arc_path, uint64_t *total) {
    struct stat st;
    if (lstat(disk_path, &st) != 0) return -1;
    if (S_ISDIR(st.st_mode)) {
        (void)arc_path;
        *total += 512ULL;
        DIR *d = opendir(disk_path);
        if (!d) return -1;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char child_disk[1024];
            char child_arc[1024];
            snprintf(child_disk, sizeof(child_disk), "%s/%s", disk_path, ent->d_name);
            snprintf(child_arc, sizeof(child_arc), "%s/%s", arc_path, ent->d_name);
            if (walk_calc_size(child_disk, child_arc, total) != 0) {
                closedir(d);
                return -1;
            }
        }
        closedir(d);
    } else if (S_ISREG(st.st_mode)) {
        uint64_t fsz = (uint64_t)st.st_size;
        *total += 512ULL + ((fsz + 511ULL) / 512ULL) * 512ULL;
    }
    return 0;
}

static const char *base_name_of(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash || slash[1] == '\0') return "ps4_folder";
    return slash + 1;
}

int tar_calc_dir_size(const char *dir_path, uint64_t *out_total_bytes) {
    uint64_t total = 1024ULL;
    if (walk_calc_size(dir_path, base_name_of(dir_path), &total) != 0) return -1;
    if (out_total_bytes) *out_total_bytes = total;
    return 0;
}

static int walk_stream_dir(
    int sock_fd,
    const char *disk_path,
    const char *arc_path,
    unsigned char *io_buf,
    uint64_t *bytes_sent,
    tar_progress_cb progress_cb,
    void *userdata
) {
    struct stat st;
    if (lstat(disk_path, &st) != 0) return -1;

    unsigned char hdr[512];
    if (S_ISDIR(st.st_mode)) {
        build_ustar_header(hdr, arc_path, 0, 1, (uint64_t)st.st_mtime);
        if (send_all(sock_fd, hdr, 512) != 0) return -1;
        *bytes_sent += 512;

        DIR *d = opendir(disk_path);
        if (!d) return -1;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char child_disk[1024];
            char child_arc[1024];
            snprintf(child_disk, sizeof(child_disk), "%s/%s", disk_path, ent->d_name);
            snprintf(child_arc, sizeof(child_arc), "%s/%s", arc_path, ent->d_name);
            if (walk_stream_dir(sock_fd, child_disk, child_arc, io_buf, bytes_sent, progress_cb, userdata) != 0) {
                closedir(d);
                return -1;
            }
        }
        closedir(d);
    } else if (S_ISREG(st.st_mode)) {
        uint64_t fsz = (uint64_t)st.st_size;
        build_ustar_header(hdr, arc_path, fsz, 0, (uint64_t)st.st_mtime);
        if (send_all(sock_fd, hdr, 512) != 0) return -1;
        *bytes_sent += 512;

        int in_fd = open(disk_path, O_RDONLY);
        if (in_fd < 0) return -1;

        uint64_t left = fsz;
        while (left > 0) {
            size_t want = left > TAR_IO_BUF_SIZE ? TAR_IO_BUF_SIZE : (size_t)left;
            ssize_t rd = read(in_fd, io_buf, want);
            if (rd < 0) {
                if (errno == EINTR) continue;
                close(in_fd);
                return -1;
            }
            if (rd == 0) break;
            if (send_all(sock_fd, io_buf, (size_t)rd) != 0) {
                close(in_fd);
                return -1;
            }
            left -= (uint64_t)rd;
            *bytes_sent += (uint64_t)rd;
            if (progress_cb) progress_cb(*bytes_sent, userdata);
        }
        close(in_fd);

        size_t pad = (size_t)((512ULL - (fsz % 512ULL)) % 512ULL);
        if (pad > 0) {
            memset(io_buf, 0, pad);
            if (send_all(sock_fd, io_buf, pad) != 0) return -1;
            *bytes_sent += pad;
        }
    }
    return 0;
}

int tar_stream_dir_to_fd(
    int sock_fd,
    const char *dir_path,
    tar_progress_cb progress_cb,
    void *userdata
) {
    unsigned char *io_buf = (unsigned char *)malloc(TAR_IO_BUF_SIZE);
    if (!io_buf) return -1;

    uint64_t sent = 0;
    int rc = walk_stream_dir(sock_fd, dir_path, base_name_of(dir_path), io_buf, &sent, progress_cb, userdata);
    if (rc == 0) {
        memset(io_buf, 0, 1024);
        rc = send_all(sock_fd, io_buf, 1024);
    }
    free(io_buf);
    return rc;
}
