#include "pkg_install.h"
#include "fs_utils.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    int used;
    int task_id;
    int is_local;
    int delete_after;
    int last_pct;
    int completed;
    int failed;
    int deleted;
    uint32_t error_code;
    uint64_t pkg_size;
    int mock_polls;
    char path[1024];
} TrackedInstall;

#define MAX_TRACKED_INSTALLS 64
static pthread_mutex_t g_bgft_lock = PTHREAD_MUTEX_INITIALIZER;
static TrackedInstall g_tasks[MAX_TRACKED_INSTALLS];
static int g_task_cursor = 0;

static TrackedInstall *find_tracked_locked(int task_id) {
    for (int i = 0; i < MAX_TRACKED_INSTALLS; i++) {
        if (g_tasks[i].used && g_tasks[i].task_id == task_id) {
            return &g_tasks[i];
        }
    }
    return NULL;
}

static void record_tracked_locked(int task_id, const char *path, int is_local, int delete_after, uint64_t pkg_size) {
    TrackedInstall *slot = find_tracked_locked(task_id);
    if (!slot) {
        slot = &g_tasks[g_task_cursor];
        g_task_cursor = (g_task_cursor + 1) % MAX_TRACKED_INSTALLS;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    slot->task_id = task_id;
    slot->is_local = is_local;
    slot->delete_after = delete_after;
    slot->pkg_size = pkg_size;
    if (path) snprintf(slot->path, sizeof(slot->path), "%s", path);
}

#ifdef __ORBIS__
#include <orbis/libkernel.h>

typedef struct {
    void *heap;
    size_t heapSize;
} BgftInitParams;

typedef struct {
    int user_id;
    int entitlement_type;
    const char *id;
    const char *content_url;
    const char *content_ex_url;
    const char *content_name;
    const char *icon_path;
    const char *sku_id;
    int option;
    const char *playgo_scenario_id;
    const char *release_date;
    const char *package_type;
    const char *package_sub_type;
    uint64_t package_size;
} BgftDownloadParam;

typedef struct {
    BgftDownloadParam param;
    unsigned int slot;
} BgftDownloadParamEx;

typedef struct {
    uint32_t bits;
    int32_t error_result;
    uint32_t length;
    uint32_t transferred;
    uint32_t length_total;
    uint32_t transferred_total;
    uint32_t num_index;
    uint32_t num_total;
    uint32_t rest_sec;
    uint32_t rest_sec_total;
    int32_t preparing_percent;
    int32_t local_copy_percent;
} BgftTaskProgress;

typedef int (*fn_app_inst_init)(void);
typedef int (*fn_bgft_init)(BgftInitParams *params);
typedef int (*fn_bgft_reg)(BgftDownloadParam *params, int *task_id);
typedef int (*fn_bgft_reg_ex)(BgftDownloadParamEx *params, int *task_id);
typedef int (*fn_bgft_start)(int task_id);
typedef int (*fn_bgft_prog)(int task_id, BgftTaskProgress *prog);

static int g_bgft_ready = 0;
static void *g_bgft_heap = NULL;
static fn_bgft_reg g_fn_reg_http = NULL;
static fn_bgft_reg_ex g_fn_reg_ex = NULL;
static fn_bgft_start g_fn_start = NULL;
static fn_bgft_prog g_fn_prog = NULL;

static int load_sys_sprx(const char *name) {
    char p1[128], p2[128], p3[128];
    snprintf(p1, sizeof(p1), "%s", name);
    snprintf(p2, sizeof(p2), "/common/lib/%s", name);
    snprintf(p3, sizeof(p3), "/system/common/lib/%s", name);
    const char *cands[3] = {p1, p2, p3};
    for (int i = 0; i < 3; i++) {
        int m = sceKernelLoadStartModule(cands[i], 0, NULL, 0, NULL, NULL);
        if (m >= 0) return m;
    }
    return -1;
}

typedef struct {
    int task_id;
    char file_path[1024];
} DeleteWatchArgs;

static void *bgft_delete_watch_thread(void *arg) {
    DeleteWatchArgs *wa = (DeleteWatchArgs *)arg;
    if (!wa) return NULL;
    for (int i = 0; i < 7200; i++) { /* up to 2 hours */
        sleep(1);
        Ps4InstallProgress prog;
        if (ps4_get_install_progress(wa->task_id, &prog) != 0) break;
        if (prog.completed || prog.failed) break;
    }
    free(wa);
    return NULL;
}

static int ensure_bgft_initialized(char *err_out, size_t err_sz) {
    if (g_bgft_ready) return 0;

    int app_mod = load_sys_sprx("libSceAppInstUtil.sprx");
    if (app_mod < 0) {
        snprintf(err_out, err_sz, "No se pudo cargar libSceAppInstUtil.sprx (0x%08x)", (unsigned int)app_mod);
        return -1;
    }

    fn_app_inst_init fn_app_init = NULL;
    if (sceKernelDlsym(app_mod, "sceAppInstUtilInitialize", (void **)&fn_app_init) < 0 || !fn_app_init) {
        snprintf(err_out, err_sz, "No se encontro sceAppInstUtilInitialize");
        return -1;
    }
    int rc = fn_app_init();
    if (rc < 0 && (unsigned int)rc != 0x80020001U) {
        if ((unsigned int)rc == 0x80B2116FU) {
            snprintf(err_out, err_sz, "Sin permisos AppInstUtil (0x%08x)", (unsigned int)rc);
            return -1;
        }
    }

    int bgft_mod = load_sys_sprx("libSceBgft.sprx");
    if (bgft_mod < 0) {
        snprintf(err_out, err_sz, "No se pudo cargar libSceBgft.sprx (0x%08x)", (unsigned int)bgft_mod);
        return -1;
    }

    fn_bgft_init fn_init = NULL;
    if (sceKernelDlsym(bgft_mod, "sceBgftServiceInit", (void **)&fn_init) < 0 || !fn_init) {
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntInit", (void **)&fn_init);
    }
    if (!fn_init) {
        snprintf(err_out, err_sz, "No se encontro sceBgftServiceInit");
        return -1;
    }

    if (sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadRegisterTaskByStorageEx", (void **)&g_fn_reg_ex) < 0 || !g_fn_reg_ex) {
        snprintf(err_out, err_sz, "No se encontro sceBgftServiceIntDownloadRegisterTaskByStorageEx");
        return -1;
    }

    if (sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadRegisterTask", (void **)&g_fn_reg_http) < 0 || !g_fn_reg_http) {
        sceKernelDlsym(bgft_mod, "sceBgftDownloadRegisterTask", (void **)&g_fn_reg_http);
    }

    if (sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadStartTask", (void **)&g_fn_start) < 0 || !g_fn_start) {
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadStartTask", (void **)&g_fn_start);
    }
    if (!g_fn_start) {
        snprintf(err_out, err_sz, "No se encontro sceBgftServiceDownloadStartTask");
        return -1;
    }

    if (sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadGetProgress", (void **)&g_fn_prog) < 0 || !g_fn_prog) {
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadGetProgress", (void **)&g_fn_prog);
    }

    if (!g_bgft_heap) {
        g_bgft_heap = calloc(1, 0x100000);
        if (!g_bgft_heap) {
            snprintf(err_out, err_sz, "Sin memoria para heap BGFT");
            return -1;
        }
    }

    BgftInitParams ip;
    ip.heap = g_bgft_heap;
    ip.heapSize = 0x100000;
    rc = fn_init(&ip);
    if (rc < 0 && (unsigned int)rc != 0x80990001U) {
        snprintf(err_out, err_sz, "sceBgftServiceInit fallo (0x%08x)", (unsigned int)rc);
        return -1;
    }

    g_bgft_ready = 1;
    return 0;
}
#endif

int ps4_read_pkg_header(const char *file_path, char content_id_out[37], uint64_t *size_out) {
    if (!file_path || !content_id_out) return -1;
    content_id_out[0] = '\0';
    if (size_out) *size_out = 0;

    int fd = open(file_path, O_RDONLY);
    if (fd < 0) return -1;

    FsStatInfo st;
    if (fs_fstat_info(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    if (size_out) *size_out = st.size;

    unsigned char hdr[0x68];
    ssize_t rd = read(fd, hdr, sizeof(hdr));
    close(fd);
    if (rd < (ssize_t)sizeof(hdr)) return -1;

    if (hdr[0] != 0x7F || hdr[1] != 'C' || hdr[2] != 'N' || hdr[3] != 'T') {
        return -1;
    }

    memcpy(content_id_out, hdr + 0x40, 36);
    content_id_out[36] = '\0';
    for (int i = 0; i < 36; i++) {
        if ((unsigned char)content_id_out[i] < 0x20 || (unsigned char)content_id_out[i] > 0x7E) {
            content_id_out[i] = '\0';
            break;
        }
    }
    return (content_id_out[0] != '\0') ? 0 : -1;
}

int ps4_install_pkg(
    const char *target_url_or_path,
    const char *content_id_opt,
    const char *title_opt,
    uint64_t size_opt,
    int delete_after,
    int *out_task_id,
    char *err_out,
    size_t err_sz
) {
    if (out_task_id) *out_task_id = -1;
    if (!target_url_or_path || target_url_or_path[0] == '\0') {
        if (err_out) snprintf(err_out, err_sz, "Falta ruta o URL del .pkg");
        return -1;
    }

    char content_id[37] = {0};
    uint64_t pkg_size = size_opt;
    int is_local = (target_url_or_path[0] == '/');

    if (is_local) {
        uint64_t detected_size = 0;
        if (ps4_read_pkg_header(target_url_or_path, content_id, &detected_size) != 0) {
            if (err_out) snprintf(err_out, err_sz, "El archivo no es un .pkg PS4 valido (falta header CNT)");
            return -1;
        }
        if (pkg_size == 0) pkg_size = detected_size;
    } else if (strncmp(target_url_or_path, "http://", 7) == 0 || strncmp(target_url_or_path, "https://", 8) == 0) {
        if (content_id_opt && content_id_opt[0] != '\0') {
            snprintf(content_id, sizeof(content_id), "%s", content_id_opt);
        } else {
            snprintf(content_id, sizeof(content_id), "IV0000-TDRO00001_00-DIRECTPKG0000001");
        }
    } else {
        if (err_out) snprintf(err_out, err_sz, "Ruta o URL invalida para .pkg");
        return -1;
    }

    const char *title = (title_opt && title_opt[0] != '\0') ? title_opt : NULL;
    if (!title) {
        const char *slash = strrchr(target_url_or_path, '/');
        title = (slash && slash[1]) ? slash + 1 : content_id;
    }

#ifdef __ORBIS__
    pthread_mutex_lock(&g_bgft_lock);
    if (ensure_bgft_initialized(err_out, err_sz) != 0) {
        pthread_mutex_unlock(&g_bgft_lock);
        return -1;
    }

    int user_id = 0;
    if (!is_local) {
        int usvc_mod = load_sys_sprx("libSceUserService.sprx");
        if (usvc_mod >= 0) {
            typedef int (*fn_get_user_t)(int *);
            fn_get_user_t fn_get_user = NULL;
            if (sceKernelDlsym(usvc_mod, "sceUserServiceGetForegroundUser", (void **)&fn_get_user) == 0 && fn_get_user) {
                fn_get_user(&user_id);
            } else if (sceKernelDlsym(usvc_mod, "sceUserServiceGetInitialUser", (void **)&fn_get_user) == 0 && fn_get_user) {
                fn_get_user(&user_id);
            }
        }
    }

    char bgft_url[1536];
    if (is_local && strncmp(target_url_or_path, "/data/", 6) == 0) {
        snprintf(bgft_url, sizeof(bgft_url), "/user%s", target_url_or_path);
    } else {
        snprintf(bgft_url, sizeof(bgft_url), "%s", target_url_or_path);
    }

    const char *icon_p = "";
    if (access("/update/fakepic.png", F_OK) == 0) {
        icon_p = "/update/fakepic.png";
    }

    BgftDownloadParamEx pex;
    memset(&pex, 0, sizeof(pex));
    int task_id = -1;
    int rc = -1;

    if (is_local) {
        /* Exact Itemzflow parameters for installing local storage .pkg files */
        pex.param.entitlement_type = 5;
        pex.param.id = "";
        pex.param.content_url = bgft_url;
        pex.param.content_name = title;
        pex.param.icon_path = icon_p;
        pex.param.playgo_scenario_id = "0";
        pex.param.option = 0x10000; /* ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM */
        pex.slot = 0;
        rc = g_fn_reg_ex(&pex, &task_id);
    } else {
        /* Direct HTTP/HTTPS remote PKG streaming */
        pex.param.user_id = user_id;
        pex.param.entitlement_type = 5;
        pex.param.id = content_id;
        pex.param.content_url = bgft_url;
        pex.param.content_ex_url = "";
        pex.param.content_name = title;
        pex.param.icon_path = "";
        pex.param.sku_id = "";
        pex.param.option = 0x10000; /* ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM */
        pex.param.playgo_scenario_id = "0";
        pex.param.release_date = "";
        pex.param.package_type = "PS4GD";
        pex.param.package_sub_type = "";
        pex.param.package_size = pkg_size;
        pex.slot = 0;
        if (g_fn_reg_http) {
            rc = g_fn_reg_http(&pex.param, &task_id);
        } else {
            rc = g_fn_reg_ex(&pex, &task_id);
        }
    }

    if (rc < 0) {
        unsigned int urc = (unsigned int)rc;
        if (err_out) {
            if (urc == 0x80990086U) {
                snprintf(err_out, err_sz, "Ya hay una tarea activa para este PKG en Descargas/Notificaciones (0x%08x)", urc);
            } else if (urc == 0x80990088U || urc == 0x80990015U) {
                snprintf(err_out, err_sz, "Este juego/aplicacion ya esta instalado en PS4 (0x%08x)", urc);
            } else {
                snprintf(err_out, err_sz, "RegisterTask fallo (0x%08x) cid=%s", urc, content_id);
            }
        }
        pthread_mutex_unlock(&g_bgft_lock);
        return -1;
    }

    rc = g_fn_start(task_id);
    if (rc < 0) {
        pthread_mutex_unlock(&g_bgft_lock);
        if (err_out) snprintf(err_out, err_sz, "StartTask fallo (0x%08x)", (unsigned int)rc);
        return -1;
    }
    record_tracked_locked(task_id, target_url_or_path, is_local, delete_after, pkg_size);
    pthread_mutex_unlock(&g_bgft_lock);

    if (is_local && delete_after && g_fn_prog) {
        DeleteWatchArgs *wa = (DeleteWatchArgs *)malloc(sizeof(DeleteWatchArgs));
        if (wa) {
            wa->task_id = task_id;
            snprintf(wa->file_path, sizeof(wa->file_path), "%s", target_url_or_path);
            pthread_t th;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&th, &attr, bgft_delete_watch_thread, wa) != 0) {
                free(wa);
            }
            pthread_attr_destroy(&attr);
        }
    }

    if (out_task_id) *out_task_id = task_id;
    return 0;
#else
    (void)title;
    pthread_mutex_lock(&g_bgft_lock);
    static int g_mock_next_id = 1;
    int task_id = g_mock_next_id++;
    record_tracked_locked(task_id, target_url_or_path, is_local, delete_after, pkg_size);
    pthread_mutex_unlock(&g_bgft_lock);
    if (out_task_id) *out_task_id = task_id;
    return 0;
#endif
}

int ps4_get_install_progress(int task_id, Ps4InstallProgress *out) {
    if (!out || task_id < 0) return -1;
    memset(out, 0, sizeof(*out));
    out->task_id = task_id;

    pthread_mutex_lock(&g_bgft_lock);
    TrackedInstall *t = find_tracked_locked(task_id);

    if (t && t->completed) {
        out->completed = 1;
        out->percent = 100;
        out->deleted = t->deleted;
        out->total = t->pkg_size;
        out->transferred = t->pkg_size;
        pthread_mutex_unlock(&g_bgft_lock);
        return 0;
    }
    if (t && t->failed) {
        out->failed = 1;
        out->error_code = t->error_code;
        snprintf(out->error_msg, sizeof(out->error_msg), "Error BGFT (0x%08x)", t->error_code);
        pthread_mutex_unlock(&g_bgft_lock);
        return 0;
    }

#ifdef __ORBIS__
    if (!g_bgft_ready || !g_fn_prog) {
        pthread_mutex_unlock(&g_bgft_lock);
        snprintf(out->error_msg, sizeof(out->error_msg), "BGFT Progress no disponible");
        return -1;
    }

    BgftTaskProgress p;
    memset(&p, 0, sizeof(p));
    int rc = g_fn_prog(task_id, &p);
    if (rc < 0) {
        if (t && t->last_pct >= 90) {
            t->completed = 1;
            if (t->is_local && t->delete_after && !t->deleted) {
                if (unlink(t->path) == 0) t->deleted = 1;
            }
            out->completed = 1;
            out->percent = 100;
            out->deleted = t->deleted;
            out->total = t->pkg_size;
            out->transferred = t->pkg_size;
        } else {
            if (t) {
                t->failed = 1;
                t->error_code = (uint32_t)rc;
            }
            out->failed = 1;
            out->error_code = (uint32_t)rc;
            snprintf(out->error_msg, sizeof(out->error_msg), "Tarea no activa o cancelada (0x%08x)", (unsigned int)rc);
        }
        pthread_mutex_unlock(&g_bgft_lock);
        return 0;
    }

    if (p.error_result != 0) {
        if (t) {
            t->failed = 1;
            t->error_code = (uint32_t)p.error_result;
        }
        out->failed = 1;
        out->error_code = (uint32_t)p.error_result;
        snprintf(out->error_msg, sizeof(out->error_msg), "Error instalando PKG en PS4 (0x%08x)", (unsigned int)p.error_result);
        pthread_mutex_unlock(&g_bgft_lock);
        return 0;
    }

    uint64_t tot = p.length_total > 0 ? (uint64_t)p.length_total : (uint64_t)p.length;
    uint64_t tr = p.transferred_total > 0 ? (uint64_t)p.transferred_total : (uint64_t)p.transferred;
    int pct = 0;

    if (t && t->pkg_size >= 0x100000000ULL) {
        if (p.local_copy_percent > 0) pct = p.local_copy_percent;
        else if (p.preparing_percent > 0 && p.preparing_percent < 100) pct = p.preparing_percent;
        else if (tot > 0) pct = (int)((tr * 100ULL) / tot);
    } else if (tot > 0) {
        pct = (int)((tr * 100ULL) / tot);
    } else if (p.local_copy_percent > 0) {
        pct = p.local_copy_percent;
    } else if (p.preparing_percent > 0) {
        pct = p.preparing_percent < 100 ? p.preparing_percent : 99;
    }

    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    int done = ((tot > 0 && tr >= tot) || p.local_copy_percent >= 100 || (pct >= 100 && p.local_copy_percent >= 0));
    out->preparing_pct = p.preparing_percent;
    out->copy_pct = p.local_copy_percent;
    out->transferred = tr;
    out->total = tot > 0 ? tot : (t ? t->pkg_size : 0);
    out->percent = pct;

    if (done) {
        out->completed = 1;
        out->percent = 100;
        if (t) {
            t->completed = 1;
            t->last_pct = 100;
            if (t->is_local && t->delete_after && !t->deleted) {
                if (unlink(t->path) == 0) t->deleted = 1;
            }
            out->deleted = t->deleted;
        }
    } else {
        out->active = 1;
        if (t && pct > t->last_pct) t->last_pct = pct;
    }

    pthread_mutex_unlock(&g_bgft_lock);
    return 0;
#else
    if (!t) {
        out->completed = 1;
        out->percent = 100;
        pthread_mutex_unlock(&g_bgft_lock);
        return 0;
    }
    t->mock_polls++;
    if (t->mock_polls == 1) {
        out->active = 1;
        out->percent = 50;
        out->copy_pct = 50;
        out->preparing_pct = 100;
        out->total = t->pkg_size;
        out->transferred = t->pkg_size / 2;
        t->last_pct = 50;
    } else {
        out->completed = 1;
        out->percent = 100;
        out->copy_pct = 100;
        out->preparing_pct = 100;
        out->total = t->pkg_size;
        out->transferred = t->pkg_size;
        t->completed = 1;
        t->last_pct = 100;
        if (t->is_local && t->delete_after && !t->deleted) {
            if (unlink(t->path) == 0) t->deleted = 1;
        }
        out->deleted = t->deleted;
    }
    pthread_mutex_unlock(&g_bgft_lock);
    return 0;
#endif
}
