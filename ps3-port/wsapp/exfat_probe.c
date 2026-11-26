/*
 * exFAT USB probe for PS3.
 *
 * Uses the LV2 sys_storage syscalls (600/601/602/609). The wrappers and
 * device_info_t layout are adapted from libntfs_ext by Estwald (GPLv2).
 *
 * This is a diagnostic first stage: it enumerates USB storage devices,
 * reads their first sector/MBR and checks for the exFAT boot signature.
 * Nothing is mounted or modified.
 */
#include <ppu-lv2.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>

#include "exfat_probe.h"
#include "exfat_state.h"

int g_exfat_found;
uint64_t g_exfat_dev;
uint64_t g_exfat_sectors;
uint32_t g_exfat_lba;
uint32_t g_exfat_sector_size;

typedef struct {
    uint8_t  name[7];
    uint8_t  unknown01;
    uint32_t unknown02;
    uint32_t zero01;
    uint32_t unknown03;
    uint32_t unknown04;
    uint8_t  zero02[16];
    uint64_t total_sectors;
    uint32_t sector_size;
    uint32_t unknown05;
    uint8_t  writable;
    uint8_t  unknown06[3];
    uint32_t unknown07;
} __attribute__((packed)) device_info_t;

static inline int st_get_device_info(uint64_t device, device_info_t *info)
{
    lv2syscall2(609, device, (uint64_t)info);
    return_to_user_prog(int);
}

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

static void plog(const char *fmt, ...)
{
    FILE *f = fopen("/dev_hdd0/tmp/wiistation_app.log", "a");
    va_list ap;
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static int is_exfat(const uint8_t *sector)
{
    return memcmp(sector + 3, "EXFAT   ", 8) == 0;
}

static void exfat_mark(uint64_t id, uint64_t total, uint32_t lba, uint32_t ss)
{
    if (g_exfat_found) return;
    g_exfat_found = 1;
    g_exfat_dev = id;
    g_exfat_sectors = total;
    g_exfat_lba = lba;
    g_exfat_sector_size = ss;
}

static void probe_one(uint64_t id, int index)
{
    device_info_t di;
    int fd = -1, r;
    uint32_t got = 0;
    uint32_t ss;
    uint8_t *s0 = 0;
    uint8_t *ps = 0;
    int found = 0;

    memset(&di, 0, sizeof(di));
    di.unknown03 = 0x12345678;

    r = st_get_device_info(id, &di);
    if (r < 0) {
        plog("exfat: dev%d id=%llx get_info=%08x", index, (unsigned long long)id, (unsigned)r);
        return;
    }

    ss = di.sector_size ? di.sector_size : 512;
    r = st_open(id, &fd);
    if (r < 0) {
        plog("exfat: dev%d id=%llx open=%08x ss=%u sectors=%llu",
             index, (unsigned long long)id, (unsigned)r, ss,
             (unsigned long long)di.total_sectors);
        return;
    }

    s0 = (uint8_t *)memalign(128, ss * 2);
    ps = (uint8_t *)memalign(128, ss * 2);
    if (!s0 || !ps) {
        plog("exfat: dev%d alloc failed", index);
        if (s0) free(s0);
        if (ps) free(ps);
        st_close(fd);
        return;
    }

    r = st_read(fd, 0, 1, s0, &got);
    if (r < 0 || got != 1) {
        plog("exfat: dev%d id=%llx read0=%08x got=%u ss=%u sectors=%llu",
             index, (unsigned long long)id, (unsigned)r, (unsigned)got, ss,
             (unsigned long long)di.total_sectors);
        free(s0);
        free(ps);
        st_close(fd);
        return;
    }

    plog("exfat: dev%d id=%llx ss=%u sectors=%llu sig=%02x%02x",
         index, (unsigned long long)id, ss,
         (unsigned long long)di.total_sectors, s0[510], s0[511]);

    if (is_exfat(s0)) {
        plog("exfat: dev%d SUPERFLOPPY EXFAT", index);
        exfat_mark(id, di.total_sectors, 0, ss);
        found = 1;
    }

    if (s0[510] == 0x55 && s0[511] == 0xAA) {
        int i;
        for (i = 0; i < 4; ++i) {
            const uint8_t *e = s0 + 446 + i * 16;
            uint8_t type = e[4];
            uint32_t lba = rd32(e + 8);
            uint32_t cnt = rd32(e + 12);
            if (type == 0 || cnt == 0) continue;
            plog("exfat: dev%d part%d type=%02x lba=%u sectors=%u",
                 index, i, type, (unsigned)lba, (unsigned)cnt);
            if (lba) {
                r = st_read(fd, lba, 1, ps, &got);
                if (r == 0 && got == 1 && is_exfat(ps)) {
                    plog("exfat: dev%d EXFAT FOUND at part%d lba=%u",
                         index, i, (unsigned)lba);
                    exfat_mark(id, di.total_sectors, lba, ss);
                    found = 1;
                }
            }
        }

        if (s0[446 + 4] == 0xEE) {
            r = st_read(fd, 1, 1, ps, &got);
            if (r == 0 && got == 1 && memcmp(ps, "EFI PART", 8) == 0) {
                uint64_t entries = rd64(ps + 72);
                uint32_t count = rd32(ps + 80);
                uint32_t esize = rd32(ps + 84);
                plog("exfat: dev%d GPT entries=%llu count=%u esize=%u",
                     index, (unsigned long long)entries, (unsigned)count, (unsigned)esize);
                if (esize >= 128 && esize <= 512 && entries) {
                    r = st_read(fd, (uint32_t)entries, 1, ps, &got);
                    if (r == 0 && got == 1) {
                        uint32_t n = ss / esize;
                        uint32_t k;
                        if (n > 4) n = 4;
                        for (k = 0; k < n && k < count; ++k) {
                            const uint8_t *e = ps + k * esize;
                            uint64_t first = rd64(e + 32);
                            if (!first) continue;
                            plog("exfat: dev%d gpt%d first=%llu",
                                 index, k, (unsigned long long)first);
                            if (first < 0x100000000ULL) {
                                r = st_read(fd, (uint32_t)first, 1, s0, &got);
                                if (r == 0 && got == 1 && is_exfat(s0)) {
                                    plog("exfat: dev%d EXFAT FOUND at gpt%d lba=%llu",
                                         index, k, (unsigned long long)first);
                                    exfat_mark(id, di.total_sectors, (uint32_t)first, ss);
                                    found = 1;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    plog("exfat: dev%d %s", index, found ? "EXFAT FOUND" : "no exfat");

    free(s0);
    free(ps);
    st_close(fd);
}

void exfat_probe(void)
{
    static const uint64_t ids[] = {
        0x010300000000000AULL, 0x010300000000000BULL,
        0x010300000000000CULL, 0x010300000000000DULL,
        0x010300000000000EULL, 0x010300000000000FULL,
    };
    int i;

    plog("exfat: probe start");
    for (i = 0; i < (int)(sizeof(ids) / sizeof(ids[0])); ++i) {
        probe_one(ids[i], i);
    }
    plog("exfat: probe end");
}
