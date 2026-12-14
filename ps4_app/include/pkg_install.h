#ifndef PKG_INSTALL_H
#define PKG_INSTALL_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int task_id;
    int active;
    int completed;
    int failed;
    int deleted;
    int percent;
    int preparing_pct;
    int copy_pct;
    uint32_t error_code;
    uint64_t transferred;
    uint64_t total;
    char error_msg[160];
} Ps4InstallProgress;

int ps4_read_pkg_header(const char *file_path, char content_id_out[37], uint64_t *size_out);

int ps4_install_pkg(
    const char *target_url_or_path,
    const char *content_id_opt,
    const char *title_opt,
    uint64_t size_opt,
    int delete_after,
    int *out_task_id,
    char *err_out,
    size_t err_sz
);

int ps4_get_install_progress(int task_id, Ps4InstallProgress *out);

#endif /* PKG_INSTALL_H */
