#include "pkg_install.h"
#include "fs_utils.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

typedef int (*fn_app_inst_init)(void);
typedef int (*fn_bgft_init)(BgftInitParams *params);
typedef int (*fn_bgft_reg_ex)(BgftDownloadParamEx *params, int *task_id);
typedef int (*fn_bgft_start)(int task_id);

static pthread_mutex_t g_bgft_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_bgft_ready = 0;
static void *g_bgft_heap = NULL;
static fn_bgft_reg_ex g_fn_reg_ex = NULL;
static fn_bgft_start g_fn_start = NULL;

static int ensure_bgft_initialized(char *err_out, size_t err_sz) {
    if (g_bgft_ready) return 0;

    int app_mod = sceKernelLoadStartModule("/system/common/lib/libSceAppInstUtil.sprx", 0, NULL, 0, NULL, NULL);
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
        /* Proceed even if already initialized; only report unexpected errors */
        if ((unsigned int)rc == 0x80B2116FU) {
            snprintf(err_out, err_sz, "Sin permisos AppInstUtil (0x%08x)", (unsigned int)rc);
            return -1;
        }
    }

    int bgft_mod = sceKernelLoadStartModule("/system/common/lib/libSceBgft.sprx", 0, NULL, 0, NULL, NULL);
    if (bgft_mod < 0) {
        snprintf(err_out, err_sz, "No se pudo cargar libSceBgft.sprx (0x%08x)", (unsigned int)bgft_mod);
        return -1;
    }

    fn_bgft_init fn_init = NULL;
    if (sceKernelDlsym(bgft_mod, "sceBgftServiceIntInit", (void **)&fn_init) < 0 || !fn_init) {
        sceKernelDlsym(bgft_mod, "sceBgftServiceInit", (void **)&fn_init);
    }
    if (!fn_init) {
        snprintf(err_out, err_sz, "No se encontro sceBgftServiceIntInit");
        return -1;
    }

    if (sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadRegisterTaskByStorageEx", (void **)&g_fn_reg_ex) < 0 || !g_fn_reg_ex) {
        snprintf(err_out, err_sz, "No se encontro sceBgftServiceIntDownloadRegisterTaskByStorageEx");
        return -1;
    }

    if (sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadStartTask", (void **)&g_fn_start) < 0 || !g_fn_start) {
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadStartTask", (void **)&g_fn_start);
    }
    if (!g_fn_start) {
        snprintf(err_out, err_sz, "No se encontro sceBgftServiceDownloadStartTask");
        return -1;
    }

    if (!g_bgft_heap) {
        g_bgft_heap = malloc(0x100000);
        if (!g_bgft_heap) {
            snprintf(err_out, err_sz, "Sin memoria para heap BGFT");
            return -1;
        }
    }

    BgftInitParams ip;
    ip.heap = g_bgft_heap;
    ip.heapSize = 0x100000;
    rc = fn_init(&ip);
    /* 0x80990001 typically means already initialized */
    if (rc < 0 && (unsigned int)rc != 0x80990001U) {
        snprintf(err_out, err_sz, "sceBgftServiceIntInit fallo (0x%08x)", (unsigned int)rc);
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
    {
        int usvc_mod = sceKernelLoadStartModule("/system/common/lib/libSceUserService.sprx", 0, NULL, 0, NULL, NULL);
        if (usvc_mod >= 0) {
            typedef int (*fn_get_user_t)(int *);
            fn_get_user_t fn_get_user = NULL;
            if (sceKernelDlsym(usvc_mod, "sceUserServiceGetInitialUser", (void **)&fn_get_user) == 0 && fn_get_user) {
                fn_get_user(&user_id);
            }
        }
    }

    BgftDownloadParamEx pex;
    memset(&pex, 0, sizeof(pex));
    pex.param.user_id = user_id;
    pex.param.entitlement_type = 5;
    pex.param.id = content_id;
    pex.param.content_url = target_url_or_path;
    pex.param.content_ex_url = "";
    pex.param.content_name = title;
    pex.param.icon_path = "";
    pex.param.sku_id = "";
    pex.param.option = (is_local && delete_after) ? 1 : 0;
    pex.param.playgo_scenario_id = "";
    pex.param.release_date = "";
    pex.param.package_type = "PS4GD";
    pex.param.package_sub_type = "";
    pex.param.package_size = pkg_size;
    pex.slot = 0;

    int task_id = -1;
    int rc = g_fn_reg_ex(&pex, &task_id);
    if (rc < 0) {
        if (err_out) {
            snprintf(err_out, err_sz, "RegisterTask fallo (0x%08x) cid=%s", (unsigned int)rc, content_id);
        }
        pthread_mutex_unlock(&g_bgft_lock);
        return -1;
    }

    rc = g_fn_start(task_id);
    pthread_mutex_unlock(&g_bgft_lock);
    if (rc < 0) {
        if (err_out) snprintf(err_out, err_sz, "StartTask fallo (0x%08x)", (unsigned int)rc);
        return -1;
    }

    if (out_task_id) *out_task_id = task_id;
    return 0;
#else
    (void)title;
    (void)delete_after;
    if (out_task_id) *out_task_id = 1;
    return 0;
#endif
}
