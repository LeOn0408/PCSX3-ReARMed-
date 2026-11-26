/* FatFs-backed exFAT volume access for WiiStation PS3. */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>

#include "fatfs/ff.h"
#include "exfat_state.h"
#include "exfat_fs.h"

static FATFS g_fs;
static int g_mounted;

static void flog(const char *fmt, ...)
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

int exfat_fs_mounted(void) { return g_mounted; }

int exfat_fs_mount(void)
{
    FRESULT r;
    if (g_mounted) return 1;
    if (!g_exfat_found) return 0;
    r = f_mount(&g_fs, "", 1);
    if (r != FR_OK) {
        flog("exfat: f_mount failed (%d)", (int)r);
        return 0;
    }
    g_mounted = 1;
    flog("exfat: mounted lba=%u sectors=%llu", (unsigned)g_exfat_lba,
         (unsigned long long)g_exfat_sectors);
    return 1;
}

static void walk(const char *dir, int depth, exfat_entry_cb cb, void *ud)
{
    DIR d;
    FILINFO fi;
    FRESULT r = f_opendir(&d, dir);
    if (r != FR_OK) return;
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        char path[512];
        if (fi.fname[0] == '.' &&
            (fi.fname[1] == 0 || (fi.fname[1] == '.' && fi.fname[2] == 0)))
            continue;
        if (!strcmp(dir, "/"))
            snprintf(path, sizeof path, "/%s", fi.fname);
        else
            snprintf(path, sizeof path, "%s/%s", dir, fi.fname);
        if (fi.fattrib & AM_DIR) {
            if (depth < 2) walk(path, depth + 1, cb, ud);
        } else {
            cb(path, (uint64_t)fi.fsize, ud);
        }
    }
    f_closedir(&d);
}

void exfat_fs_scan(exfat_entry_cb cb, void *ud)
{
    if (!exfat_fs_mount()) return;
    walk("/", 0, cb, ud);
}

int exfat_fs_exists(const char *path)
{
    FILINFO fi;
    if (!g_mounted) return 0;
    return f_stat(path, &fi) == FR_OK;
}

int exfat_fs_copy_to(const char *src, const char *dst)
{
    FIL f;
    FILE *out;
    BYTE *buf;
    UINT br;
    FRESULT r;
    int ok = 0;

    if (!exfat_fs_mount()) return 0;
    r = f_open(&f, src, FA_READ);
    if (r != FR_OK) {
        flog("exfat: open %s failed (%d)", src, (int)r);
        return 0;
    }
    out = fopen(dst, "wb");
    if (!out) {
        flog("exfat: create %s failed", dst);
        f_close(&f);
        return 0;
    }
    buf = (BYTE *)memalign(128, 64 * 1024);
    if (!buf) {
        fclose(out);
        f_close(&f);
        return 0;
    }
    for (;;) {
        r = f_read(&f, buf, 64 * 1024, &br);
        if (r != FR_OK) {
            flog("exfat: read %s failed (%d)", src, (int)r);
            break;
        }
        if (!br) { ok = 1; break; }
        if (fwrite(buf, 1, br, out) != br) {
            flog("exfat: short write to %s", dst);
            break;
        }
    }
    free(buf);
    fclose(out);
    f_close(&f);
    flog("exfat: copy %s -> %s %s", src, dst, ok ? "ok" : "FAILED");
    if (!ok) remove(dst);
    return ok;
}

static void parent_dir(const char *path, char *out, size_t n)
{
    const char *s = strrchr(path, '/');
    if (!s) {
        snprintf(out, n, ".");
    } else {
        size_t l = (size_t)(s - path);
        if (l >= n) l = n - 1;
        memcpy(out, path, l);
        out[l] = 0;
    }
}

int exfat_fs_copy_cue(const char *src, const char *dst)
{
    FIL f;
    FRESULT r;
    FSIZE_t sz;
    BYTE *text;
    UINT br = 0;
    char sdir[512], ddir[512];
    const char *p;
    int ok = 1;

    if (!exfat_fs_mount()) return 0;
    if (!exfat_fs_copy_to(src, dst)) return 0;

    r = f_open(&f, src, FA_READ);
    if (r != FR_OK) return 0;
    sz = f_size(&f);
    if (sz > 256 * 1024) sz = 256 * 1024;
    text = (BYTE *)malloc((size_t)sz + 1);
    if (!text) { f_close(&f); return 0; }
    r = f_read(&f, text, (UINT)sz, &br);
    f_close(&f);
    if (r != FR_OK) { free(text); return 0; }
    text[br] = 0;

    parent_dir(src, sdir, sizeof sdir);
    parent_dir(dst, ddir, sizeof ddir);
    p = (const char *)text;
    while ((p = strstr(p, "FILE")) != NULL) {
        char name[256], sname[1024], dname[1024];
        const char *q, *e;
        size_t l;
        p += 4;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '"') continue;
        q = ++p;
        e = strchr(q, '"');
        if (!e) break;
        l = (size_t)(e - q);
        if (!l || l >= sizeof name) { p = e + 1; continue; }
        memcpy(name, q, l);
        name[l] = 0;
        snprintf(sname, sizeof sname, "%s/%s", sdir, name);
        snprintf(dname, sizeof dname, "%s/%s", ddir, name);
        if (!exfat_fs_copy_to(sname, dname)) ok = 0;
        p = e + 1;
    }
    free(text);
    flog("exfat: cue %s %s", src, ok ? "ok" : "FAILED");
    return ok;
}
