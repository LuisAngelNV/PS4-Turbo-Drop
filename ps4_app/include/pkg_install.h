#ifndef PKG_INSTALL_H
#define PKG_INSTALL_H

#include <stddef.h>
#include <stdint.h>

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

#endif /* PKG_INSTALL_H */
