#ifndef FS_UTILS_H
#define FS_UTILS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    uint64_t size;
    uint64_t mtime_sec;
    uint32_t mode;
    int is_dir;
    int is_reg;
} FsStatInfo;

int fs_stat_info(const char *path, FsStatInfo *out);
int fs_fstat_info(int fd, FsStatInfo *out);
int fs_sanitize_virtual_path(const char *vpath, char *out, size_t out_sz);
int fs_join_root(const char *root_prefix, const char *vpath, char *out, size_t out_sz);
int fs_mkdir_p(const char *path, mode_t mode);
int fs_rm_rf(const char *path);
int fs_dir_exists(const char *path);
void fs_storage_stats(const char *path, uint64_t *free_bytes, uint64_t *total_bytes);
void fs_json_escape(const char *src, char *dst, size_t dst_sz);
void fs_url_decode(const char *src, char *dst, size_t dst_sz);

#endif /* FS_UTILS_H */
