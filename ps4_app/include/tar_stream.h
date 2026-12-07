#ifndef TAR_STREAM_H
#define TAR_STREAM_H

#include <stddef.h>
#include <stdint.h>

typedef void (*tar_progress_cb)(uint64_t bytes_done, void *userdata);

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
);

int tar_calc_dir_size(const char *dir_path, uint64_t *out_total_bytes);

int tar_stream_dir_to_fd(
    int sock_fd,
    const char *dir_path,
    tar_progress_cb progress_cb,
    void *userdata
);

#endif /* TAR_STREAM_H */
