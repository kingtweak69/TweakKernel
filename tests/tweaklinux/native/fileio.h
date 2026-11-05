#ifndef TL_NATIVE_FILEIO_H
#define TL_NATIVE_FILEIO_H
#include <stdint.h>
void tl_fs_init(uint32_t root_volume);
int64_t tl_fs_openat(int64_t dirfd, uint64_t guest_path, uint64_t flags);
int64_t tl_fs_read(uint64_t fd, uint64_t buffer, uint64_t count);
int64_t tl_fs_pread(uint64_t fd, uint64_t buffer, uint64_t count, int64_t offset);
int64_t tl_fs_lseek(uint64_t fd, int64_t offset, uint64_t whence);
int64_t tl_fs_close(uint64_t fd);
#endif
