/* FatFs low-level disk I/O for the exFAT USB volume on PS3.
 * Uses the LV2 sys_storage syscalls (600/601/602) and a bounce buffer
 * because FatFs buffers are not guaranteed to be 128-byte aligned. */
#include <ppu-lv2.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>

#include "ff.h"
#include "diskio.h"
#include "../exfat_state.h"

static int g_fd = -1;
static unsigned char *g_bounce;
#define BOUNCE_SECTORS 128u
#define BOUNCE_SIZE (BOUNCE_SECTORS * 512u)

static inline int st_open(uint64_t id, int *fd)
{
    lv2syscall4(600, id, 0, (uint64_t)fd, 0);
    return_to_user_prog(int);
}

static inline int st_close(int fd)
{
    lv2syscall1(601, fd);
    return_to_user_prog(int);
}

static inline int st_read(int fd, uint32_t sector, uint32_t count, uint8_t *buf, uint32_t *done)
{
    lv2syscall7(602, fd, 0, sector, count, (uint64_t)buf, (uint64_t)done, 0);
    return_to_user_prog(int);
}

DSTATUS disk_status(BYTE pdrv)
{
    (void)pdrv;
    if (!g_exfat_found) return STA_NOINIT | STA_NODISK;
    if (g_fd < 0) return STA_NOINIT;
    return 0;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    (void)pdrv;
    if (!g_exfat_found) return STA_NOINIT | STA_NODISK;
    if (g_fd >= 0) return 0;
    if (!g_bounce) {
        g_bounce = (unsigned char *)memalign(128, BOUNCE_SIZE);
        if (!g_bounce) return STA_NOINIT;
    }
    {
        int fd = -1;
        int r = st_open(g_exfat_dev, &fd);
        if (r < 0 || fd < 0) return STA_NOINIT;
        g_fd = fd;
    }
    return 0;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    uint32_t done, left;
    (void)pdrv;
    if (g_fd < 0 && disk_initialize(0) != 0) return RES_NOTRDY;
    if (!count) return RES_OK;
    if (g_exfat_sector_size != 512) return RES_PARERR;

    left = count;
    while (left) {
        uint32_t chunk = left > BOUNCE_SECTORS ? BOUNCE_SECTORS : left;
        done = 0;
        if (st_read(g_fd, g_exfat_lba + (uint32_t)sector, chunk, g_bounce, &done) < 0 ||
            done != chunk) {
            g_fd = -1;
            return RES_ERROR;
        }
        memcpy(buff, g_bounce, chunk * 512u);
        buff += chunk * 512u;
        sector += chunk;
        left -= chunk;
    }
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    (void)pdrv; (void)buff; (void)sector; (void)count;
    return RES_WRPRT;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    (void)pdrv;
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        if (!buff) return RES_PARERR;
        *(LBA_t *)buff = (LBA_t)(g_exfat_sectors - g_exfat_lba);
        return RES_OK;
    case GET_SECTOR_SIZE:
        if (!buff) return RES_PARERR;
        *(WORD *)buff = 512;
        return RES_OK;
    case GET_BLOCK_SIZE:
        if (!buff) return RES_PARERR;
        *(DWORD *)buff = 1;
        return RES_OK;
    default:
        return RES_PARERR;
    }
}
