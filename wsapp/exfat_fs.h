#ifndef WS_EXFAT_FS_H
#define WS_EXFAT_FS_H

#include <stdint.h>

typedef void (*exfat_entry_cb)(const char *path, uint64_t size, void *ud);

int exfat_fs_mount(void);
int exfat_fs_mounted(void);
void exfat_fs_scan(exfat_entry_cb cb, void *ud);
int exfat_fs_exists(const char *path);
int exfat_fs_copy_to(const char *src, const char *dst);
int exfat_fs_copy_cue(const char *src, const char *dst);

#endif
