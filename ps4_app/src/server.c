#include "server.h"
#include "fs_utils.h"
#include "tar_stream.h"
#include "web_ui.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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

static void record_transfer(TurboServer *srv, uint64_t rx_add, uint64_t tx_add, double mbps, const char *msg) {
    pthread_mutex_lock(&srv->stats_lock);
    srv->total_rx_bytes += rx_add;
    srv->total_tx_bytes += tx_add;
    if (mbps > 0.0) srv->last_mbps = mbps;
    if (msg) snprintf(srv->last_event, sizeof(srv->last_event), "%s", msg);
    pthread_mutex_unlock(&srv->stats_lock);
}

static void tune_socket_buffers(int fd) {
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

static uint64_t parse_content_length(const char *headers) {
    const char *line = headers;
    while (line && *line) {
        const char *eol = strstr(line, "\r\n");
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        if (len >= 15 && strncasecmp(line, "Content-Length:", 15) == 0) {
            const char *val = line + 15;
            while (*val == ' ' || *val == '\t') val++;
            return strtoull(val, NULL, 10);
        }
        if (!eol) break;
        line = eol + 2;
    }
    return 0;
}

static void handle_status(TurboServer *srv, int fd) {
    const char *paths[] = {"/data", "/mnt/usb0", "/mnt/usb1"};
    const char *labels[] = {"HDD Interno (/data)", "USB 0 (/mnt/usb0)", "USB 1 (/mnt/usb1)"};

    char buf[2048];
    int pos = snprintf(
        buf, sizeof(buf),
        "{\"app\":\"PS4 TurboDrop\",\"version\":\"1.0.0\",\"ip\":\"%s\",\"port\":%d,"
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

        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", real_path, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;

        int is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
        uint64_t fsz = is_dir ? 0ULL : (uint64_t)st.st_size;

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
            (unsigned long long)st.st_mtime
        );
        first = 0;
    }
    closedir(d);

    snprintf(json + len, cap - len, "]}");
    send_json_response(fd, 200, "OK", json);
    free(json);
}

static void handle_upload(
    TurboServer *srv,
    int fd,
    const char *query,
    uint64_t content_len,
    const unsigned char *init_buf,
    size_t init_len
) {
    char vpath[1024];
    char raw_name[512];
    if (get_query_param(query, "path", vpath, sizeof(vpath)) != 0 || vpath[0] == '\0') {
        snprintf(vpath, sizeof(vpath), "/data");
    }
    if (get_query_param(query, "name", raw_name, sizeof(raw_name)) != 0 || raw_name[0] == '\0') {
        snprintf(raw_name, sizeof(raw_name), "upload.bin");
    }

    const char *base = strrchr(raw_name, '/');
    const char *fname = base ? base + 1 : raw_name;
    if (fname[0] == '\0' || strcmp(fname, ".") == 0 || strcmp(fname, "..") == 0) {
        send_json_error(fd, 400, "Bad Request", "Nombre de archivo invalido");
        return;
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

    char target[1280];
    snprintf(target, sizeof(target), "%s/%s", real_dir, fname);

    int out_fd = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        send_json_error(fd, 500, "Internal Server Error", "No se pudo abrir archivo en disco");
        return;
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

    if (init_len > 0) {
        size_t take = init_len > content_len ? (size_t)content_len : init_len;
        size_t off = 0;
        while (off < take) {
            ssize_t wr = write(out_fd, init_buf + off, take - off);
            if (wr <= 0) {
                if (errno == EINTR) continue;
                io_err = 1;
                break;
            }
            off += (size_t)wr;
        }
        written += take;
    }

    while (!io_err && written < content_len) {
        size_t want = (content_len - written) > UPLOAD_IO_BUF_SIZE
            ? UPLOAD_IO_BUF_SIZE
            : (size_t)(content_len - written);
        ssize_t n = recv(fd, io_buf, want, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            io_err = 1;
            break;
        }
        if (n == 0) {
            io_err = 1;
            break;
        }
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t wr = write(out_fd, io_buf + off, (size_t)n - off);
            if (wr <= 0) {
                if (errno == EINTR) continue;
                io_err = 1;
                break;
            }
            off += (size_t)wr;
        }
        written += (uint64_t)n;
    }

    free(io_buf);
    close(out_fd);

    if (io_err) {
        send_json_error(fd, 500, "Internal Server Error", "Error escribiendo archivo");
        return;
    }

    double elapsed = now_sec() - t0;
    if (elapsed < 0.001) elapsed = 0.001;
    double mbps = ((double)written / (1024.0 * 1024.0)) / elapsed;

    char evt[128];
    snprintf(evt, sizeof(evt), "RX %s (%.1f MB/s)", fname, mbps);
    record_transfer(srv, written, 0, mbps, evt);

    char resp[256];
    snprintf(
        resp, sizeof(resp),
        "{\"ok\":true,\"bytes\":%llu,\"elapsed_ms\":%llu,\"mbps\":%.2f}",
        (unsigned long long)written, (unsigned long long)(elapsed * 1000.0), mbps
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

static void handle_download(TurboServer *srv, int fd, const char *query) {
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

    struct stat st;
    if (stat(real_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        send_json_error(fd, 404, "Not Found", "Archivo no encontrado");
        return;
    }

    int in_fd = open(real_path, O_RDONLY);
    if (in_fd < 0) {
        send_json_error(fd, 500, "Internal Server Error", "No se pudo abrir archivo");
        return;
    }

    const char *slash = strrchr(real_path, '/');
    const char *fname = slash ? slash + 1 : "download.bin";

    char hdr[512];
    int hlen = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Disposition: attachment; filename=\"%s\"\r\n"
        "Content-Length: %llu\r\n"
        "Connection: close\r\n\r\n",
        fname, (unsigned long long)st.st_size
    );
    send_bytes(fd, hdr, (size_t)hlen);

    unsigned char *io_buf = (unsigned char *)malloc(UPLOAD_IO_BUF_SIZE);
    if (io_buf) {
        double t0 = now_sec();
        uint64_t sent = 0;
        while (1) {
            ssize_t rd = read(in_fd, io_buf, UPLOAD_IO_BUF_SIZE);
            if (rd < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (rd == 0) break;
            if (send_bytes(fd, io_buf, (size_t)rd) != 0) break;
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
        send_json_error(fd, 500, "Internal Server Error", "No se pudo borrar");
        return;
    }
    send_json_response(fd, 200, "OK", "{\"ok\":true}");
}

static void *client_worker(void *arg) {
    ClientTask *task = (ClientTask *)arg;
    TurboServer *srv = task->srv;
    int fd = task->client_fd;
    free(task);

    tune_socket_buffers(fd);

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
    uint64_t content_len = hdr_lines ? parse_content_length(hdr_lines + 2) : 0;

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
        } else if (strcmp(route, "/api/download") == 0) {
            handle_download(srv, fd, query);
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
        } else if (strcmp(route, "/api/mkdir") == 0) {
            handle_mkdir(srv, fd, query);
        } else {
            send_json_error(fd, 404, "Not Found", "Ruta no encontrada");
        }
    } else if (strcmp(method, "DELETE") == 0) {
        if (strcmp(route, "/api/file") == 0) {
            handle_delete(srv, fd, query);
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
    srv->running = 1;

    while (srv->running) {
        struct sockaddr_in cli_addr;
        socklen_t cli_len = sizeof(cli_addr);
        int cfd = accept(lfd, (struct sockaddr *)&cli_addr, &cli_len);
        if (cfd < 0) {
            if (errno == EINTR && srv->running) continue;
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
    srv->running = 0;
    if (srv->listen_fd >= 0) {
        shutdown(srv->listen_fd, SHUT_RDWR);
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
}

void turbo_server_get_stats(TurboServer *srv, uint64_t *rx, uint64_t *tx, double *mbps, char *event_out, size_t event_sz) {
    pthread_mutex_lock(&srv->stats_lock);
    if (rx) *rx = srv->total_rx_bytes;
    if (tx) *tx = srv->total_tx_bytes;
    if (mbps) *mbps = srv->last_mbps;
    if (event_out && event_sz > 0) snprintf(event_out, event_sz, "%s", srv->last_event);
    pthread_mutex_unlock(&srv->stats_lock);
}
