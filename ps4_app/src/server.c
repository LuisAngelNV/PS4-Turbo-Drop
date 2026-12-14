#include "server.h"
#include "fs_utils.h"
#include "pkg_install.h"
#include "sha256.h"
#include "tar_stream.h"
#include "web_ui.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define HTTP_HDR_BUF_SIZE 16384
#define UPLOAD_IO_BUF_SIZE (1024 * 1024)

typedef struct {
    TurboServer *srv;
    int client_fd;
} ClientTask;

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1000000.0;
}

static void set_active_install(TurboServer *srv, int task_id, const char *name) {
    pthread_mutex_lock(&srv->stats_lock);
    srv->active_install_task_id = task_id;
    if (name && name[0]) {
        snprintf(srv->active_install_name, sizeof(srv->active_install_name), "%s", name);
    } else {
        snprintf(srv->active_install_name, sizeof(srv->active_install_name), "PKG");
    }
    snprintf(srv->last_event, sizeof(srv->last_event), "INSTALANDO (0%%): %s", srv->active_install_name);
    pthread_mutex_unlock(&srv->stats_lock);
}

static void record_transfer(TurboServer *srv, uint64_t rx_add, uint64_t tx_add, double mbps, const char *msg) {
    pthread_mutex_lock(&srv->stats_lock);
    srv->total_rx_bytes += rx_add;
    srv->total_tx_bytes += tx_add;
    if (mbps > 0.0) srv->last_mbps = mbps;
    if (msg) snprintf(srv->last_event, sizeof(srv->last_event), "%s", msg);
    pthread_mutex_unlock(&srv->stats_lock);
}

static void tune_socket_buffers(int fd, int apply_timeouts) {
    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#ifdef SO_NOSIGPIPE
    int nosig = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
    static const int sizes[] = {4 * 1024 * 1024, 1024 * 1024, 256 * 1024};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        int sz = sizes[i];
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) == 0) break;
    }
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        int sz = sizes[i];
        if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0) break;
    }
    if (apply_timeouts) {
        struct timeval tv;
        tv.tv_sec = 45;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
}

static void drain_socket_quiet(int fd, unsigned char *scratch, size_t scratch_sz, uint64_t remaining) {
    uint64_t cap = 16ULL * 1024ULL * 1024ULL;
    uint64_t to_drain = remaining < cap ? remaining : cap;
    while (to_drain > 0) {
        size_t want = to_drain > scratch_sz ? scratch_sz : (size_t)to_drain;
        ssize_t n = recv(fd, scratch, want, 0);
        if (n <= 0) break;
        to_drain -= (uint64_t)n;
    }
}

static int send_bytes(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static void send_json_response(int fd, int code, const char *status_text, const char *json_body) {
    size_t blen = strlen(json_body);
    char hdr[512];
    int hlen = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        code, status_text, blen
    );
    if (hlen > 0) {
        send_bytes(fd, hdr, (size_t)hlen);
        send_bytes(fd, json_body, blen);
    }
}

static void send_json_error(int fd, int code, const char *status_text, const char *err_msg) {
    char esc[512];
    fs_json_escape(err_msg, esc, sizeof(esc));
    char body[640];
    snprintf(body, sizeof(body), "{\"error\":\"%s\"}", esc);
    send_json_response(fd, code, status_text, body);
}

static int get_query_param(const char *query, const char *key, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return -1;
    out[0] = '\0';
    if (!query || !key) return -1;

    size_t klen = strlen(key);
    const char *p = query;
    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', seg_len);
        if (eq) {
            size_t nlen = (size_t)(eq - p);
            if (nlen == klen && strncmp(p, key, klen) == 0) {
                char enc[1024];
                size_t vlen = seg_len - nlen - 1;
                if (vlen >= sizeof(enc)) vlen = sizeof(enc) - 1;
                memcpy(enc, eq + 1, vlen);
                enc[vlen] = '\0';
                fs_url_decode(enc, out, out_sz);
                return 0;
            }
        }
        if (!amp) break;
        p = amp + 1;
    }
    return -1;
}

static int get_header_value(const char *headers, const char *key, char *out, size_t out_sz) {
    if (!headers || !key || !out || out_sz == 0) return -1;
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *line = headers;
    while (line && *line) {
        const char *eol = strstr(line, "\r\n");
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        if (len > klen + 1 && strncasecmp(line, key, klen) == 0 && line[klen] == ':') {
            const char *val = line + klen + 1;
            size_t rem = len - klen - 1;
            while (rem > 0 && (*val == ' ' || *val == '\t')) {
                val++;
                rem--;
            }
            size_t take = rem < out_sz - 1 ? rem : out_sz - 1;
            memcpy(out, val, take);
            out[take] = '\0';
            return 0;
        }
        if (!eol) break;
        line = eol + 2;
    }
    return -1;
}

static uint64_t parse_content_length(const char *headers) {
    char val[64];
    if (get_header_value(headers, "Content-Length", val, sizeof(val)) == 0) {
        return strtoull(val, NULL, 10);
    }
    return 0;
}

static int ends_with_ci(const char *str, const char *suffix) {
    size_t slen = strlen(str);
    size_t xlen = strlen(suffix);
    if (slen < xlen) return 0;
    return strcasecmp(str + slen - xlen, suffix) == 0;
}

static int extract_safe_filename(const char *raw_name, char *out, size_t out_sz) {
    if (!raw_name || raw_name[0] == '\0') return -1;
    const char *base = strrchr(raw_name, '/');
    const char *fname = base ? base + 1 : raw_name;
    const char *bslash = strrchr(fname, '\\');
    if (bslash) fname = bslash + 1;
    if (fname[0] == '\0' || strcmp(fname, ".") == 0 || strcmp(fname, "..") == 0) return -1;
    if (strlen(fname) >= out_sz) return -1;
    strcpy(out, fname);
    return 0;
}

static void write_part_meta(const char *meta_path, uint64_t total_size) {
    FILE *fp = fopen(meta_path, "wb");
    if (!fp) return;
    fprintf(fp, "%llu\n", (unsigned long long)total_size);
    fclose(fp);
}

static uint64_t read_part_meta(const char *meta_path) {
    FILE *fp = fopen(meta_path, "rb");
    if (!fp) return 0;
    unsigned long long val = 0;
    if (fscanf(fp, "%llu", &val) != 1) val = 0;
    fclose(fp);
    return (uint64_t)val;
}

static int parse_range_header(const char *headers, uint64_t file_size, uint64_t *out_start, uint64_t *out_end) {
    char val[128];
    if (get_header_value(headers, "Range", val, sizeof(val)) != 0) return 0;
    if (strncmp(val, "bytes=", 6) != 0) return 0;
    const char *spec = val + 6;
    const char *dash = strchr(spec, '-');
    if (!dash || file_size == 0) return -1;

    if (dash == spec) {
        /* suffix-byte-range: bytes=-N */
        uint64_t suffix = strtoull(dash + 1, NULL, 10);
        if (suffix == 0) return -1;
        *out_start = (suffix >= file_size) ? 0 : (file_size - suffix);
        *out_end = file_size - 1;
        return 1;
    }

    uint64_t start = strtoull(spec, NULL, 10);
    uint64_t end = (dash[1] != '\0') ? strtoull(dash + 1, NULL, 10) : (file_size - 1);
    if (start >= file_size || end < start) return -1;
    if (end >= file_size) end = file_size - 1;
    *out_start = start;
    *out_end = end;
    return 1;
}

static void handle_status(TurboServer *srv, int fd) {
    const char *paths[] = {"/data", "/mnt/usb0", "/mnt/usb1"};
    const char *labels[] = {"HDD Interno (/data)", "USB 0 (/mnt/usb0)", "USB 1 (/mnt/usb1)"};

    char buf[2048];
    int pos = snprintf(
        buf, sizeof(buf),
        "{\"app\":\"PS4 TurboDrop\",\"version\":\"1.3.0\",\"ip\":\"%s\",\"port\":%d,"
        "\"sandbox_escaped\":%s,\"default_root\":\"/data\",\"storages\":[",
        srv->ip_str, srv->port, srv->sandbox_escaped ? "true" : "false"
    );

    int added = 0;
    for (int i = 0; i < 3; i++) {
        char real_path[1024];
        if (fs_join_root(srv->root_prefix, paths[i], real_path, sizeof(real_path)) != 0) continue;
        if (i > 0 && !fs_dir_exists(real_path)) continue;
        uint64_t free_b = 0, total_b = 0;
        fs_storage_stats(real_path, &free_b, &total_b);
#ifdef __ORBIS__
        if (i > 0 && total_b < (16ULL * 1024ULL * 1024ULL)) continue;
#else
        if (i > 0 && total_b == 0) continue;
#endif
        pos += snprintf(
            buf + pos, sizeof(buf) - (size_t)pos,
            "%s{\"path\":\"%s\",\"label\":\"%s\",\"free_bytes\":%llu,\"total_bytes\":%llu}",
            added ? "," : "",
            paths[i], labels[i],
            (unsigned long long)free_b, (unsigned long long)total_b
        );
        added++;
    }
    snprintf(buf + pos, sizeof(buf) - (size_t)pos, "]}");
    send_json_response(fd, 200, "OK", buf);
}

static void handle_list(TurboServer *srv, int fd, const char *query) {
    char vpath[1024];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        snprintf(vpath, sizeof(vpath), "/data");
    }

    char real_path[1024];
    if (fs_join_root(srv->root_prefix, vpath, real_path, sizeof(real_path)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }

    DIR *d = opendir(real_path);
    if (!d) {
        send_json_error(fd, 404, "Not Found", "Carpeta no encontrada");
        return;
    }

    size_t cap = 16384;
    size_t len = 0;
    char *json = (char *)malloc(cap);
    if (!json) {
        closedir(d);
        send_json_error(fd, 500, "Internal Server Error", "Sin memoria");
        return;
    }

    char esc_path[1024];
    fs_json_escape(vpath, esc_path, sizeof(esc_path));
    len = (size_t)snprintf(json, cap, "{\"path\":\"%s\",\"entries\":[", esc_path);

    struct dirent *ent;
    int first = 1;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (ends_with_ci(ent->d_name, ".part.meta")) continue;

        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", real_path, ent->d_name);
        FsStatInfo st;
        if (fs_stat_info(full, &st) != 0) continue;

        int is_dir = st.is_dir;
        uint64_t fsz = is_dir ? 0ULL : st.size;

        char esc_name[512];
        fs_json_escape(ent->d_name, esc_name, sizeof(esc_name));

        if (len + 768 >= cap) {
            cap *= 2;
            char *bigger = (char *)realloc(json, cap);
            if (!bigger) break;
            json = bigger;
        }
        len += (size_t)snprintf(
            json + len, cap - len,
            "%s{\"name\":\"%s\",\"is_dir\":%s,\"size\":%llu,\"mtime\":%llu}",
            first ? "" : ",",
            esc_name,
            is_dir ? "true" : "false",
            (unsigned long long)fsz,
            (unsigned long long)st.mtime_sec
        );
        first = 0;
    }
    closedir(d);

    snprintf(json + len, cap - len, "]}");
    send_json_response(fd, 200, "OK", json);
    free(json);
}

static void handle_upload_status(TurboServer *srv, int fd, const char *query) {
    char vpath[1024], raw_name[512], fname[512];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        snprintf(vpath, sizeof(vpath), "/data");
    }
    if (get_query_param(query, "name", raw_name, sizeof(raw_name)) != 0 ||
        extract_safe_filename(raw_name, fname, sizeof(fname)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Nombre de archivo invalido");
        return;
    }

    char real_dir[1024];
    if (fs_join_root(srv->root_prefix, vpath, real_dir, sizeof(real_dir)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }

    char final_path[1280], part_path[1280], meta_path[1280];
    snprintf(final_path, sizeof(final_path), "%s/%s", real_dir, fname);
    snprintf(part_path, sizeof(part_path), "%s/%s.part", real_dir, fname);
    snprintf(meta_path, sizeof(meta_path), "%s/%s.part.meta", real_dir, fname);

    FsStatInfo st_final, st_part;
    int exists_final = (fs_stat_info(final_path, &st_final) == 0 && st_final.is_reg);
    uint64_t final_size = exists_final ? st_final.size : 0ULL;
    uint64_t part_size = (fs_stat_info(part_path, &st_part) == 0 && st_part.is_reg)
        ? st_part.size
        : 0ULL;
    uint64_t total_size = read_part_meta(meta_path);

    char resp[256];
    snprintf(
        resp, sizeof(resp),
        "{\"exists_final\":%s,\"final_size\":%llu,\"part_size\":%llu,\"total_size\":%llu}",
        exists_final ? "true" : "false",
        (unsigned long long)final_size,
        (unsigned long long)part_size,
        (unsigned long long)total_size
    );
    send_json_response(fd, 200, "OK", resp);
}

static void handle_delete_upload_part(TurboServer *srv, int fd, const char *query) {
    char vpath[1024], raw_name[512], fname[512];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        snprintf(vpath, sizeof(vpath), "/data");
    }
    if (get_query_param(query, "name", raw_name, sizeof(raw_name)) != 0 ||
        extract_safe_filename(raw_name, fname, sizeof(fname)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Nombre invalido");
        return;
    }

    char real_dir[1024];
    if (fs_join_root(srv->root_prefix, vpath, real_dir, sizeof(real_dir)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }

    char part_path[1280], meta_path[1280];
    snprintf(part_path, sizeof(part_path), "%s/%s.part", real_dir, fname);
    snprintf(meta_path, sizeof(meta_path), "%s/%s.part.meta", real_dir, fname);
    unlink(part_path);
    unlink(meta_path);
    send_json_response(fd, 200, "OK", "{\"ok\":true}");
}

static void handle_upload(
    TurboServer *srv,
    int fd,
    const char *query,
    uint64_t content_len,
    const unsigned char *init_buf,
    size_t init_len
) {
    char vpath[1024], raw_name[512], fname[512];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        snprintf(vpath, sizeof(vpath), "/data");
    }
    if (get_query_param(query, "name", raw_name, sizeof(raw_name)) != 0) {
        snprintf(raw_name, sizeof(raw_name), "upload.bin");
    }
    if (extract_safe_filename(raw_name, fname, sizeof(fname)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Nombre de archivo invalido");
        return;
    }

    char offset_str[64] = {0}, total_str[64] = {0}, expected_sha[80] = {0}, auto_str[16] = {0}, del_str[16] = {0};
    uint64_t offset = 0;
    uint64_t total = 0;
    int autoinstall = 0;
    int delete_after = 0;
    if (get_query_param(query, "offset", offset_str, sizeof(offset_str)) == 0) {
        offset = strtoull(offset_str, NULL, 10);
    }
    if (get_query_param(query, "total", total_str, sizeof(total_str)) == 0) {
        total = strtoull(total_str, NULL, 10);
    }
    get_query_param(query, "sha256", expected_sha, sizeof(expected_sha));
    if (get_query_param(query, "autoinstall", auto_str, sizeof(auto_str)) == 0) {
        autoinstall = (strcmp(auto_str, "1") == 0 || strcasecmp(auto_str, "true") == 0);
    }
    if (get_query_param(query, "delete_after", del_str, sizeof(del_str)) == 0) {
        delete_after = (strcmp(del_str, "1") == 0 || strcasecmp(del_str, "true") == 0);
    }

    char real_dir[1024];
    if (fs_join_root(srv->root_prefix, vpath, real_dir, sizeof(real_dir)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }
    if (fs_mkdir_p(real_dir, 0755) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "No se pudo crear la carpeta");
        return;
    }

    char final_path[1280], part_path[1280], meta_path[1280];
    snprintf(final_path, sizeof(final_path), "%s/%s", real_dir, fname);
    snprintf(part_path, sizeof(part_path), "%s/%s.part", real_dir, fname);
    snprintf(meta_path, sizeof(meta_path), "%s/%s.part.meta", real_dir, fname);

    int chunked_mode = (total > 0);
    const char *write_path = chunked_mode ? part_path : final_path;

    if (chunked_mode && offset > 0) {
        FsStatInfo st;
        if (fs_stat_info(part_path, &st) != 0 || st.size < offset) {
            unsigned char *tmp_buf = (unsigned char *)malloc(65536);
            if (tmp_buf) {
                uint64_t rem = content_len > init_len ? (content_len - init_len) : 0;
                drain_socket_quiet(fd, tmp_buf, 65536, rem);
                free(tmp_buf);
            }
            send_json_error(fd, 409, "Conflict", "Offset excede tamano parcial en PS4");
            shutdown(fd, SHUT_WR);
            usleep(30000);
            return;
        }
    }

    int flags = O_WRONLY | O_CREAT | ((!chunked_mode || offset == 0) ? O_TRUNC : 0);
    int out_fd = open(write_path, flags, 0644);
    if (out_fd < 0) {
        send_json_error(fd, 500, "Internal Server Error", "No se pudo abrir archivo en disco");
        return;
    }

    if (chunked_mode) {
        write_part_meta(meta_path, total);
        if (offset > 0 && lseek(out_fd, (off_t)offset, SEEK_SET) < 0) {
            close(out_fd);
            send_json_error(fd, 500, "Internal Server Error", "Error posicionando offset");
            return;
        }
    }

    unsigned char *io_buf = (unsigned char *)malloc(UPLOAD_IO_BUF_SIZE);
    if (!io_buf) {
        close(out_fd);
        send_json_error(fd, 500, "Internal Server Error", "Sin memoria");
        return;
    }

    double t0 = now_sec();
    uint64_t written = 0;
    int io_err = 0;
    int disk_err = 0;
    int saved_errno = 0;

    if (init_len > 0) {
        size_t take = init_len > content_len ? (size_t)content_len : init_len;
        size_t off = 0;
        while (off < take) {
            ssize_t wr = write(out_fd, init_buf + off, take - off);
            if (wr <= 0) {
                if (wr < 0 && errno == EINTR) continue;
                saved_errno = (wr < 0) ? errno : EIO;
                io_err = 1;
                disk_err = 1;
                break;
            }
            off += (size_t)wr;
        }
        written += off;
    }

    while (!io_err && written < content_len) {
        size_t want = (content_len - written) > UPLOAD_IO_BUF_SIZE
            ? UPLOAD_IO_BUF_SIZE
            : (size_t)(content_len - written);
        ssize_t n = recv(fd, io_buf, want, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            saved_errno = errno;
            io_err = 1;
            break;
        }
        if (n == 0) {
            saved_errno = ECONNRESET;
            io_err = 1;
            break;
        }
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t wr = write(out_fd, io_buf + off, (size_t)n - off);
            if (wr <= 0) {
                if (wr < 0 && errno == EINTR) continue;
                saved_errno = (wr < 0) ? errno : EIO;
                io_err = 1;
                disk_err = 1;
                break;
            }
            off += (size_t)wr;
        }
        written += (uint64_t)off;
    }

    if (close(out_fd) != 0 && !io_err) {
        saved_errno = errno;
        io_err = 1;
        disk_err = 1;
    }

    if (io_err) {
        if (disk_err && written < content_len) {
            drain_socket_quiet(fd, io_buf, UPLOAD_IO_BUF_SIZE, content_len - written);
        }
        free(io_buf);
        if (disk_err && saved_errno == ENOSPC) {
            send_json_error(fd, 507, "Insufficient Storage", "Sin espacio libre en PS4 (ENOSPC)");
        } else if (disk_err) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Error escribiendo en PS4: %s", strerror(saved_errno));
            send_json_error(fd, 500, "Internal Server Error", msg);
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg), "Conexion interrumpida durante la subida (%s)", strerror(saved_errno));
            send_json_error(fd, 400, "Bad Request", msg);
        }
        shutdown(fd, SHUT_WR);
        usleep(30000);
        return;
    }

    free(io_buf);

    int completed = !chunked_mode || (offset + written >= total);
    char computed_sha[65] = {0};

    if (completed && expected_sha[0] != '\0') {
        if (sha256_file_hex(write_path, computed_sha) != 0) {
            send_json_error(fd, 500, "Internal Server Error", "No se pudo calcular SHA-256");
            return;
        }
        if (strcasecmp(computed_sha, expected_sha) != 0) {
            send_json_error(fd, 422, "Unprocessable Entity", "SHA-256 no coincide");
            return;
        }
    }

    if (chunked_mode && completed) {
        if (rename(part_path, final_path) != 0) {
            send_json_error(fd, 500, "Internal Server Error", "Error finalizando archivo .part");
            return;
        }
        unlink(meta_path);
    }

    int install_attempted = 0;
    int install_ok = 0;
    int task_id = -1;
    char install_err[256] = {0};
    if (completed && autoinstall && ends_with_ci(fname, ".pkg")) {
        install_attempted = 1;
        if (ps4_install_pkg(final_path, NULL, fname, 0, delete_after, &task_id, install_err, sizeof(install_err)) == 0) {
            install_ok = 1;
        }
    }

    double elapsed = now_sec() - t0;
    if (elapsed < 0.001) elapsed = 0.001;
    double mbps = ((double)written / (1024.0 * 1024.0)) / elapsed;

    char evt[128];
    snprintf(evt, sizeof(evt), "RX %s (%.1f MB/s)", fname, mbps);
    record_transfer(srv, written, 0, mbps, evt);
    if (install_ok && task_id >= 0) {
        set_active_install(srv, task_id, fname);
    }

    char esc_ierr[320];
    fs_json_escape(install_err, esc_ierr, sizeof(esc_ierr));

    char resp[768];
    snprintf(
        resp, sizeof(resp),
        "{\"ok\":true,\"completed\":%s,\"offset\":%llu,\"bytes\":%llu,\"total\":%llu,"
        "\"elapsed_ms\":%llu,\"mbps\":%.2f,\"sha256\":\"%s\","
        "\"install_attempted\":%s,\"install_ok\":%s,\"task_id\":%d,\"install_error\":\"%s\"}",
        completed ? "true" : "false",
        (unsigned long long)(offset + written),
        (unsigned long long)written,
        (unsigned long long)(chunked_mode ? total : written),
        (unsigned long long)(elapsed * 1000.0),
        mbps,
        computed_sha,
        install_attempted ? "true" : "false",
        install_ok ? "true" : "false",
        task_id,
        esc_ierr
    );
    send_json_response(fd, 200, "OK", resp);
}

static void handle_upload_tar(
    TurboServer *srv,
    int fd,
    const char *query,
    uint64_t content_len,
    const unsigned char *init_buf,
    size_t init_len
) {
    char vpath[1024];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        snprintf(vpath, sizeof(vpath), "/data");
    }

    char real_dir[1024];
    if (fs_join_root(srv->root_prefix, vpath, real_dir, sizeof(real_dir)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }

    double t0 = now_sec();
    int files = 0;
    uint64_t bytes = 0;
    if (tar_extract_from_fd(fd, real_dir, content_len, init_buf, init_len, &files, &bytes, NULL, NULL) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "Error extrayendo stream .tar");
        shutdown(fd, SHUT_WR);
        usleep(30000);
        return;
    }

    double elapsed = now_sec() - t0;
    if (elapsed < 0.001) elapsed = 0.001;
    double mbps = ((double)bytes / (1024.0 * 1024.0)) / elapsed;

    char evt[128];
    snprintf(evt, sizeof(evt), "RX .tar %d archivos (%.1f MB/s)", files, mbps);
    record_transfer(srv, bytes, 0, mbps, evt);

    char resp[256];
    snprintf(
        resp, sizeof(resp),
        "{\"ok\":true,\"files\":%d,\"bytes\":%llu,\"elapsed_ms\":%llu,\"mbps\":%.2f}",
        files, (unsigned long long)bytes, (unsigned long long)(elapsed * 1000.0), mbps
    );
    send_json_response(fd, 200, "OK", resp);
}

static void handle_download(TurboServer *srv, int fd, const char *query, const char *req_headers) {
    char vpath[1024];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        send_json_error(fd, 400, "Bad Request", "Falta path");
        return;
    }

    char real_path[1024];
    if (fs_join_root(srv->root_prefix, vpath, real_path, sizeof(real_path)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }

    FsStatInfo st;
    if (fs_stat_info(real_path, &st) != 0 || !st.is_reg) {
        send_json_error(fd, 404, "Not Found", "Archivo no encontrado");
        return;
    }

    uint64_t fsize = st.size;
    uint64_t range_start = 0;
    uint64_t range_end = (fsize > 0) ? (fsize - 1) : 0;
    int has_range = parse_range_header(req_headers, fsize, &range_start, &range_end);
    if (has_range < 0) {
        send_json_error(fd, 416, "Range Not Satisfiable", "Rango invalido");
        return;
    }

    int in_fd = open(real_path, O_RDONLY);
    if (in_fd < 0) {
        send_json_error(fd, 500, "Internal Server Error", "No se pudo abrir archivo");
        return;
    }

    if (has_range == 1 && range_start > 0 && lseek(in_fd, (off_t)range_start, SEEK_SET) < 0) {
        close(in_fd);
        send_json_error(fd, 500, "Internal Server Error", "Error posicionando lectura");
        return;
    }

    uint64_t send_len = (fsize == 0) ? 0ULL : (range_end - range_start + 1ULL);
    const char *slash = strrchr(real_path, '/');
    const char *fname = slash ? slash + 1 : "download.bin";

    char hdr[768];
    int hlen = 0;
    if (has_range == 1) {
        hlen = snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 206 Partial Content\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Range: bytes %llu-%llu/%llu\r\n"
            "Content-Disposition: attachment; filename=\"%s\"\r\n"
            "Content-Length: %llu\r\n"
            "Connection: close\r\n\r\n",
            (unsigned long long)range_start,
            (unsigned long long)range_end,
            (unsigned long long)fsize,
            fname,
            (unsigned long long)send_len
        );
    } else {
        hlen = snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Disposition: attachment; filename=\"%s\"\r\n"
            "Content-Length: %llu\r\n"
            "Connection: close\r\n\r\n",
            fname,
            (unsigned long long)send_len
        );
    }
    send_bytes(fd, hdr, (size_t)hlen);

    unsigned char *io_buf = (unsigned char *)malloc(UPLOAD_IO_BUF_SIZE);
    if (io_buf) {
        double t0 = now_sec();
        uint64_t left = send_len;
        uint64_t sent = 0;
        while (left > 0) {
            size_t want = left > UPLOAD_IO_BUF_SIZE ? UPLOAD_IO_BUF_SIZE : (size_t)left;
            ssize_t rd = read(in_fd, io_buf, want);
            if (rd < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (rd == 0) break;
            if (send_bytes(fd, io_buf, (size_t)rd) != 0) break;
            left -= (uint64_t)rd;
            sent += (uint64_t)rd;
        }
        double elapsed = now_sec() - t0;
        if (elapsed < 0.001) elapsed = 0.001;
        double mbps = ((double)sent / (1024.0 * 1024.0)) / elapsed;
        char evt[128];
        snprintf(evt, sizeof(evt), "TX %s (%.1f MB/s)", fname, mbps);
        record_transfer(srv, 0, sent, mbps, evt);
        free(io_buf);
    }
    close(in_fd);
}

static void handle_download_tar(TurboServer *srv, int fd, const char *query) {
    char vpath[1024];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        send_json_error(fd, 400, "Bad Request", "Falta path");
        return;
    }

    char real_path[1024];
    if (fs_join_root(srv->root_prefix, vpath, real_path, sizeof(real_path)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }

    if (!fs_dir_exists(real_path)) {
        send_json_error(fd, 404, "Not Found", "Carpeta no encontrada");
        return;
    }

    uint64_t total_size = 0;
    if (tar_calc_dir_size(real_path, &total_size) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "Error calculando carpeta");
        return;
    }

    const char *slash = strrchr(real_path, '/');
    const char *dname = (slash && slash[1]) ? slash + 1 : "ps4_folder";

    char hdr[512];
    int hlen = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/x-tar\r\n"
        "Content-Disposition: attachment; filename=\"%s.tar\"\r\n"
        "Content-Length: %llu\r\n"
        "Connection: close\r\n\r\n",
        dname, (unsigned long long)total_size
    );
    if (send_bytes(fd, hdr, (size_t)hlen) != 0) return;

    double t0 = now_sec();
    if (tar_stream_dir_to_fd(fd, real_path, NULL, NULL) == 0) {
        double elapsed = now_sec() - t0;
        if (elapsed < 0.001) elapsed = 0.001;
        double mbps = ((double)total_size / (1024.0 * 1024.0)) / elapsed;
        char evt[128];
        snprintf(evt, sizeof(evt), "TX .tar %s (%.1f MB/s)", dname, mbps);
        record_transfer(srv, 0, total_size, mbps, evt);
    }
}

static void handle_checksum(TurboServer *srv, int fd, const char *query) {
    char vpath[1024];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        send_json_error(fd, 400, "Bad Request", "Falta path");
        return;
    }
    char real_path[1024];
    if (fs_join_root(srv->root_prefix, vpath, real_path, sizeof(real_path)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }
    FsStatInfo st;
    if (fs_stat_info(real_path, &st) != 0 || !st.is_reg) {
        send_json_error(fd, 404, "Not Found", "Archivo no encontrado");
        return;
    }

    char hex[65];
    if (sha256_file_hex(real_path, hex) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "No se pudo calcular SHA-256");
        return;
    }

    char esc[1024];
    fs_json_escape(vpath, esc, sizeof(esc));
    char resp[1280];
    snprintf(
        resp, sizeof(resp),
        "{\"ok\":true,\"path\":\"%s\",\"size\":%llu,\"sha256\":\"%s\"}",
        esc, (unsigned long long)st.size, hex
    );
    send_json_response(fd, 200, "OK", resp);
}

static void handle_install_pkg(TurboServer *srv, int fd, const char *query) {
    char target[1536] = {0}, cid[64] = {0}, title[256] = {0}, size_str[64] = {0}, del_str[16] = {0};
    if (get_query_param(query, "target", target, sizeof(target)) != 0 || target[0] == '\0') {
        send_json_error(fd, 400, "Bad Request", "Falta parametro target");
        return;
    }
    get_query_param(query, "content_id", cid, sizeof(cid));
    get_query_param(query, "title", title, sizeof(title));
    get_query_param(query, "size", size_str, sizeof(size_str));
    get_query_param(query, "delete_after", del_str, sizeof(del_str));

    uint64_t size_opt = size_str[0] ? strtoull(size_str, NULL, 10) : 0ULL;
    int delete_after = (strcmp(del_str, "1") == 0 || strcasecmp(del_str, "true") == 0);

    char resolved[1536];
    if (target[0] == '/') {
        if (fs_join_root(srv->root_prefix, target, resolved, sizeof(resolved)) != 0) {
            send_json_error(fd, 400, "Bad Request", "Ruta .pkg invalida");
            return;
        }
    } else {
        snprintf(resolved, sizeof(resolved), "%s", target);
    }

    int task_id = -1;
    char err_msg[256] = {0};
    if (ps4_install_pkg(resolved, cid, title, size_opt, delete_after, &task_id, err_msg, sizeof(err_msg)) != 0) {
        send_json_error(fd, 500, "Internal Server Error", err_msg[0] ? err_msg : "Error iniciando instalacion PKG");
        return;
    }

    const char *disp_name = title[0] ? title : strrchr(resolved, '/');
    if (disp_name && disp_name[0] == '/') disp_name++;
    set_active_install(srv, task_id, (disp_name && disp_name[0]) ? disp_name : "PKG");

    char resp[256];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"task_id\":%d}", task_id);
    send_json_response(fd, 200, "OK", resp);
}

static void handle_install_status(TurboServer *srv, int fd, const char *query) {
    char id_str[32] = {0};
    if (get_query_param(query, "task_id", id_str, sizeof(id_str)) != 0 || id_str[0] == '\0') {
        send_json_error(fd, 400, "Bad Request", "Falta task_id");
        return;
    }
    int task_id = atoi(id_str);
    if (task_id < 0) {
        send_json_error(fd, 400, "Bad Request", "task_id invalido");
        return;
    }

    Ps4InstallProgress p;
    if (ps4_get_install_progress(task_id, &p) != 0) {
        send_json_error(fd, 500, "Internal Server Error", p.error_msg[0] ? p.error_msg : "Error consultando BGFT");
        return;
    }

    pthread_mutex_lock(&srv->stats_lock);
    if (srv->active_install_task_id == task_id) {
        if (p.completed) {
            snprintf(srv->last_event, sizeof(srv->last_event), "INSTALADO: %s", srv->active_install_name);
            srv->active_install_task_id = -1;
        } else if (p.failed) {
            snprintf(srv->last_event, sizeof(srv->last_event), "ERROR INSTALL (0X%08X)", p.error_code);
            srv->active_install_task_id = -1;
        } else {
            snprintf(srv->last_event, sizeof(srv->last_event), "INSTALANDO (%d%%): %s", p.percent, srv->active_install_name);
        }
    }
    pthread_mutex_unlock(&srv->stats_lock);

    char esc_err[256];
    fs_json_escape(p.error_msg, esc_err, sizeof(esc_err));

    char resp[768];
    snprintf(
        resp, sizeof(resp),
        "{\"ok\":true,\"task_id\":%d,\"active\":%s,\"completed\":%s,\"failed\":%s,\"deleted\":%s,"
        "\"percent\":%d,\"preparing_pct\":%d,\"copy_pct\":%d,\"error_code\":%u,"
        "\"transferred\":%llu,\"total\":%llu,\"error\":\"%s\"}",
        p.task_id,
        p.active ? "true" : "false",
        p.completed ? "true" : "false",
        p.failed ? "true" : "false",
        p.deleted ? "true" : "false",
        p.percent,
        p.preparing_pct,
        p.copy_pct,
        (unsigned int)p.error_code,
        (unsigned long long)p.transferred,
        (unsigned long long)p.total,
        esc_err
    );
    send_json_response(fd, 200, "OK", resp);
}

static void handle_mkdir(TurboServer *srv, int fd, const char *query) {
    char vpath[1024];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        send_json_error(fd, 400, "Bad Request", "Falta path");
        return;
    }
    char real_path[1024];
    if (fs_join_root(srv->root_prefix, vpath, real_path, sizeof(real_path)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }
    if (fs_mkdir_p(real_path, 0755) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "No se pudo crear carpeta");
        return;
    }
    send_json_response(fd, 200, "OK", "{\"ok\":true}");
}

static void handle_delete(TurboServer *srv, int fd, const char *query) {
    char vpath[1024];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        send_json_error(fd, 400, "Bad Request", "Falta path");
        return;
    }
    char clean[1024];
    if (fs_sanitize_virtual_path(vpath, clean, sizeof(clean)) != 0 ||
        strcmp(clean, "/") == 0 ||
        strcmp(clean, "/data") == 0 ||
        strcmp(clean, "/mnt") == 0 ||
        strcmp(clean, "/mnt/usb0") == 0 ||
        strcmp(clean, "/mnt/usb1") == 0) {
        send_json_error(fd, 400, "Bad Request", "No se puede borrar carpeta protegida");
        return;
    }

    char real_path[1024];
    if (fs_join_root(srv->root_prefix, clean, real_path, sizeof(real_path)) != 0) {
        send_json_error(fd, 400, "Bad Request", "Ruta invalida");
        return;
    }
    if (fs_rm_rf(real_path) != 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "No se pudo borrar: %s", strerror(errno));
        send_json_error(fd, 500, "Internal Server Error", msg);
        return;
    }
    send_json_response(fd, 200, "OK", "{\"ok\":true}");
}

static void *client_worker(void *arg) {
    ClientTask *task = (ClientTask *)arg;
    TurboServer *srv = task->srv;
    int fd = task->client_fd;
    free(task);

    tune_socket_buffers(fd, 1);

    unsigned char *buf = (unsigned char *)malloc(HTTP_HDR_BUF_SIZE + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }

    size_t used = 0;
    char *hdr_end = NULL;
    while (used < HTTP_HDR_BUF_SIZE) {
        ssize_t n = recv(fd, buf + used, HTTP_HDR_BUF_SIZE - used, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        used += (size_t)n;
        buf[used] = '\0';
        hdr_end = strstr((char *)buf, "\r\n\r\n");
        if (hdr_end) break;
    }

    if (!hdr_end) {
        free(buf);
        close(fd);
        return NULL;
    }

    *hdr_end = '\0';
    size_t hdr_bytes = (size_t)((unsigned char *)hdr_end - buf) + 4;
    const unsigned char *body_init = buf + hdr_bytes;
    size_t body_init_len = used > hdr_bytes ? used - hdr_bytes : 0;

    char method[16] = {0};
    char raw_target[2048] = {0};
    if (sscanf((char *)buf, "%15s %2047s", method, raw_target) != 2) {
        send_json_error(fd, 400, "Bad Request", "Solicitud HTTP invalida");
        free(buf);
        close(fd);
        return NULL;
    }

    char *qmark = strchr(raw_target, '?');
    const char *route = raw_target;
    const char *query = "";
    if (qmark) {
        *qmark = '\0';
        query = qmark + 1;
    }

    const char *hdr_lines = strstr((char *)buf, "\r\n");
    hdr_lines = hdr_lines ? (hdr_lines + 2) : "";
    uint64_t content_len = parse_content_length(hdr_lines);

    if (strcmp(method, "GET") == 0) {
        if (strcmp(route, "/") == 0) {
            char hdr[256];
            int hlen = snprintf(
                hdr, sizeof(hdr),
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/html; charset=utf-8\r\n"
                "Content-Length: %zu\r\n"
                "Connection: close\r\n\r\n",
                WEB_UI_HTML_LEN
            );
            send_bytes(fd, hdr, (size_t)hlen);
            send_bytes(fd, WEB_UI_HTML, WEB_UI_HTML_LEN);
        } else if (strcmp(route, "/api/status") == 0) {
            handle_status(srv, fd);
        } else if (strcmp(route, "/api/list") == 0) {
            handle_list(srv, fd, query);
        } else if (strcmp(route, "/api/upload-status") == 0) {
            handle_upload_status(srv, fd, query);
        } else if (strcmp(route, "/api/install-status") == 0) {
            handle_install_status(srv, fd, query);
        } else if (strcmp(route, "/api/checksum") == 0) {
            handle_checksum(srv, fd, query);
        } else if (strcmp(route, "/api/download") == 0) {
            handle_download(srv, fd, query, hdr_lines);
        } else if (strcmp(route, "/api/download-tar") == 0) {
            handle_download_tar(srv, fd, query);
        } else {
            send_json_error(fd, 404, "Not Found", "Ruta no encontrada");
        }
    } else if (strcmp(method, "POST") == 0) {
        if (strcmp(route, "/api/upload") == 0) {
            handle_upload(srv, fd, query, content_len, body_init, body_init_len);
        } else if (strcmp(route, "/api/upload-tar") == 0) {
            handle_upload_tar(srv, fd, query, content_len, body_init, body_init_len);
        } else if (strcmp(route, "/api/install-pkg") == 0) {
            handle_install_pkg(srv, fd, query);
        } else if (strcmp(route, "/api/mkdir") == 0) {
            handle_mkdir(srv, fd, query);
        } else {
            send_json_error(fd, 404, "Not Found", "Ruta no encontrada");
        }
    } else if (strcmp(method, "DELETE") == 0) {
        if (strcmp(route, "/api/file") == 0) {
            handle_delete(srv, fd, query);
        } else if (strcmp(route, "/api/upload-part") == 0) {
            handle_delete_upload_part(srv, fd, query);
        } else {
            send_json_error(fd, 404, "Not Found", "Ruta no encontrada");
        }
    } else {
        send_json_error(fd, 405, "Method Not Allowed", "Metodo no permitido");
    }

    free(buf);
    close(fd);
    return NULL;
}

void turbo_server_init(TurboServer *srv, int port, const char *root_prefix, const char *ip_str, int sandbox_escaped) {
    memset(srv, 0, sizeof(*srv));
    srv->port = port;
    srv->listen_fd = -1;
    srv->active_install_task_id = -1;
    srv->sandbox_escaped = sandbox_escaped;
    if (root_prefix) snprintf(srv->root_prefix, sizeof(srv->root_prefix), "%s", root_prefix);
    if (ip_str) snprintf(srv->ip_str, sizeof(srv->ip_str), "%s", ip_str);
    snprintf(srv->last_event, sizeof(srv->last_event), "Esperando conexion...");
    pthread_mutex_init(&srv->stats_lock, NULL);
}

int turbo_server_start_blocking(TurboServer *srv) {
    signal(SIGPIPE, SIG_IGN);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return -1;

    int opt = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    tune_socket_buffers(lfd, 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)srv->port);

    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(lfd);
        return -1;
    }
    if (listen(lfd, 16) < 0) {
        close(lfd);
        return -1;
    }

    srv->listen_fd = lfd;
    __atomic_store_n(&srv->running, 1, __ATOMIC_RELEASE);

    while (__atomic_load_n(&srv->running, __ATOMIC_ACQUIRE)) {
        struct pollfd pfd;
        pfd.fd = lfd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int prc = poll(&pfd, 1, 150);
        if (prc < 0) {
            if (errno == EINTR && __atomic_load_n(&srv->running, __ATOMIC_ACQUIRE)) continue;
            break;
        }
        if (prc == 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        struct sockaddr_in cli_addr;
        socklen_t cli_len = sizeof(cli_addr);
        int cfd = accept(lfd, (struct sockaddr *)&cli_addr, &cli_len);
        if (cfd < 0) {
            if (errno == EINTR && __atomic_load_n(&srv->running, __ATOMIC_ACQUIRE)) continue;
            break;
        }

        ClientTask *task = (ClientTask *)malloc(sizeof(ClientTask));
        if (!task) {
            close(cfd);
            continue;
        }
        task->srv = srv;
        task->client_fd = cfd;

        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 512 * 1024);
        if (pthread_create(&th, &attr, client_worker, task) != 0) {
            free(task);
            close(cfd);
        }
        pthread_attr_destroy(&attr);
    }

    if (srv->listen_fd >= 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    return 0;
}

void turbo_server_stop(TurboServer *srv) {
    __atomic_store_n(&srv->running, 0, __ATOMIC_RELEASE);
}

void turbo_server_get_stats(TurboServer *srv, uint64_t *rx, uint64_t *tx, double *mbps, char *event_out, size_t event_sz) {
    pthread_mutex_lock(&srv->stats_lock);
    if (rx) *rx = srv->total_rx_bytes;
    if (tx) *tx = srv->total_tx_bytes;
    if (mbps) *mbps = srv->last_mbps;
    if (event_out && event_sz > 0) snprintf(event_out, event_sz, "%s", srv->last_event);
    pthread_mutex_unlock(&srv->stats_lock);
}

void turbo_server_poll_install(TurboServer *srv) {
    int tid = -1;
    char name[64] = {0};

    pthread_mutex_lock(&srv->stats_lock);
    tid = srv->active_install_task_id;
    snprintf(name, sizeof(name), "%s", srv->active_install_name);
    pthread_mutex_unlock(&srv->stats_lock);

    if (tid < 0) return;

    Ps4InstallProgress p;
    if (ps4_get_install_progress(tid, &p) != 0) return;

    pthread_mutex_lock(&srv->stats_lock);
    if (srv->active_install_task_id == tid) {
        if (p.completed) {
            snprintf(srv->last_event, sizeof(srv->last_event), "INSTALADO: %s", name);
            srv->active_install_task_id = -1;
        } else if (p.failed) {
            snprintf(srv->last_event, sizeof(srv->last_event), "ERROR INSTALL (0X%08X)", p.error_code);
            srv->active_install_task_id = -1;
        } else {
            snprintf(srv->last_event, sizeof(srv->last_event), "INSTALANDO (%d%%): %s", p.percent, name);
        }
    }
    pthread_mutex_unlock(&srv->stats_lock);
}
