/* DarkStation PS3 - standalone PS3 homebrew host for the WiiStation core.
 * Video: RSX display buffers (CPU blit), audio: 48 kHz float port, input: ioPad. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <malloc.h>
#include <time.h>
#include <ppu-lv2.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>
#include <sysmodule/sysmodule.h>
#include <rsx/gcm_sys.h>
#include <rsx/rsx.h>
#include <io/pad.h>
#include <audio/audio.h>
#include <sys/thread.h>
#include <sys/systime.h>
#include <sys/event_queue.h>
#include "libretro.h"
#include "font.h"
#include "font_cyr.h"
#include "exfat_probe.h"
#include "exfat_fs.h"

/* ---- core API (ps3_glue.c) ---- */
void retro_set_environment(retro_environment_t);
void retro_set_video_refresh(retro_video_refresh_t);
void retro_set_audio_sample(retro_audio_sample_t);
void retro_set_audio_sample_batch(retro_audio_sample_batch_t);
void retro_set_input_poll(retro_input_poll_t);
void retro_set_input_state(retro_input_state_t);
void retro_init(void);
bool retro_load_game(const struct retro_game_info *);
void retro_unload_game(void);
void retro_run(void);
void ps3_jit_selftest(void);
int ps3_jit_stage_test(int);
void ws_log(const char *fmt, ...);
void ws_probe(char *buf, int n);
void ws_set_skip(int on);
extern int ws_fskip_auto;
extern int ws_hires;
extern int ws_cycle_mult;
static const int clk_tbl[] = { 33, 50, 75, 100, 125, 150, 200 };
static int clk_idx = 3;
#define ws_clock_pct (clk_tbl[clk_idx])
void ws_hist_add(void);
void ws_hist_report(char *b, int n);
void ws_prof_str(char *b, int n, int runs);
extern unsigned long long ws_prof[6];
void ws_probe2(char *buf, int n);
int SaveState(void);
int LoadState(void);
void savestates_select_slot(unsigned int s);
extern char CdromId[10];
static volatile unsigned run_count; static volatile int in_game;


#define BASE "/dev_hdd0/game/WSTN00001/USRDIR"
#define MARK "/dev_hdd0/tmp/wiistation_jit_pending"

static volatile int want_exit;
static int use_dynarec;   /* CPU core: 0 interpreter, 1 PPC dynarec, 2 Lightrec */
static int ws_res_pct = 100;  /* internal resolution: 100..400% in 25% steps */
static int ws_lang;             /* 0 English, 1 Russian */
#define LRMARK "/dev_hdd0/tmp/wiistation_lightrec.mark"
static int lr_crashed;    /* previous Lightrec session did not exit cleanly */

static void sysutil_cb(u64 st, u64 p, void *d)
{
    if (st == SYSUTIL_EXIT_GAME) want_exit = 1;
}

/* ---------------- video ---------------- */
#define CB_SIZE (0x100000)
#define HOST_SIZE (32 * 1024 * 1024)
typedef struct { u32 *ptr; u32 offset; } fbuf;
static gcmContextData *ctx;
static fbuf fbs[2];
static int cur;
static u16 sw, sh;
static u32 firstflip = 1;

static void wait_flip(void)
{
    while (gcmGetFlipStatus() != 0) usleep(200);
    gcmResetFlipStatus();
}

static int video_init(void)
{
    void *host = memalign(1024 * 1024, HOST_SIZE);
    videoState st; videoResolution res; videoConfiguration vc;
    rsxInit(&ctx, CB_SIZE, HOST_SIZE, host);
    if (!ctx) return 0;
    if (videoGetState(0, 0, &st) != 0 || st.state != 0) return 0;
    if (videoGetResolution(st.displayMode.resolution, &res) != 0) return 0;
    memset(&vc, 0, sizeof vc);
    vc.resolution = st.displayMode.resolution;
    vc.format = VIDEO_BUFFER_FORMAT_XRGB;
    vc.pitch = res.width * 4;
    vc.aspect = st.displayMode.aspect;
    if (videoConfigure(0, &vc, NULL, 0) != 0) return 0;
    gcmSetFlipMode(GCM_FLIP_VSYNC);
    sw = res.width; sh = res.height;
    for (int i = 0; i < 2; i++) {
        fbs[i].ptr = (u32 *)rsxMemalign(64, sw * sh * 4);
        if (!fbs[i].ptr) return 0;
        rsxAddressToOffset(fbs[i].ptr, &fbs[i].offset);
        gcmSetDisplayBuffer(i, fbs[i].offset, sw * 4, sw, sh);
        memset(fbs[i].ptr, 0, sw * sh * 4);
    }
    gcmResetFlipStatus();
    return 1;
}

extern volatile int ws_where;
static int flip_pending;
static void wait_prev_flip(void)
{
    if (flip_pending) { int w0 = ws_where; ws_where = 20; while (gcmGetFlipStatus() != 0) usleep(200); flip_pending = 0; ws_where = w0; }
}
static void present(void)
{
    wait_prev_flip();
    gcmResetFlipStatus();
    if (gcmSetFlip(ctx, cur) == 0) {
        rsxFlushBuffer(ctx);
        flip_pending = 1;
    }
    cur ^= 1;
}

static u32 *scanbuf; /* main-memory line buffer */

/* RSX hardware scaler: source frames live in RSX-mapped main memory */
#define SRC_BUF_SIZE (5 * 1024 * 1024)
static u8 *src_base; static u32 src_off; static int hw_ok;
void ws_set_fb(u32 *a, u32 *b);
static void hw_init(void)
{
    src_base = (u8 *)memalign(1024 * 1024, 2 * SRC_BUF_SIZE);
    if (!src_base) return;
    memset(src_base, 0, 2 * SRC_BUF_SIZE);
    if (gcmMapMainMemory(src_base, 2 * SRC_BUF_SIZE, &src_off) != 0) return;
    ws_set_fb((u32 *)src_base, (u32 *)(src_base + SRC_BUF_SIZE));
    hw_ok = 1;
}

/* ---------------- FXAA (RSX shader pass) ---------------- */
#include <rsx/rsx.h>
#include <rsx/rsx_program.h>
#include "fx/fx_vpo.h"
#include "fx/fx_fpo.h"
static int ws_sharp = 0;
static int ws_fxaa = 3, fx_ok = 0;   /* 0 off, 1..4 = 2x 4x 8x 16x edge search reach */
static const int fx_span[5] = { 0, 2, 4, 8, 16 };
extern int ws_cd_turbo; static int cd_turbo_idx = 0; static const int cd_turbo_v[4] = { 1, 2, 4, 8 };
static int ws_spu_pref = 1;
extern int ws_spu_render_on; extern int ws_spu_render_ready(void);
static rsxVertexProgram *fx_vp; static rsxFragmentProgram *fx_fp;
static void *fx_vpu, *fx_fpu; static u32 fx_fpoff;
static float *fx_vb; static u32 fx_vboff;
static u16 *fx_ib; static u32 fx_iboff;
static u32 fx_depth_off; static rsxProgramAttrib *fx_tex;
static void fx_init(void)
{
    u32 vps, fps;
    fx_vp = (rsxVertexProgram *)fx_vpo; fx_fp = (rsxFragmentProgram *)fx_fpo;
    rsxVertexProgramGetUCode(fx_vp, &fx_vpu, &vps);
    rsxFragmentProgramGetUCode(fx_fp, &fx_fpu, &fps);
    void *fb = rsxMemalign(64, fps);
    if (!fb) return;
    memcpy(fb, fx_fpu, fps);
    rsxAddressToOffset(fb, &fx_fpoff);
    fx_tex = rsxFragmentProgramGetAttrib(fx_fp, "tex");
    fx_vb = (float *)rsxMemalign(128, 4 * 8 * 4);
    fx_ib = (u16 *)rsxMemalign(128, 16);
    void *dp = rsxMemalign(64, sw * sh * 4);
    if (!fx_vb || !fx_ib || !dp || !fx_tex) return;
    rsxAddressToOffset(fx_vb, &fx_vboff);
    rsxAddressToOffset(fx_ib, &fx_iboff);
    rsxAddressToOffset(dp, &fx_depth_off);
    fx_ib[0] = 0; fx_ib[1] = 1; fx_ib[2] = 2; fx_ib[3] = 0; fx_ib[4] = 2; fx_ib[5] = 3;
    fx_ok = 1;
}
/* draws the source texture (main memory) into fbs[cur] with FXAA */
static void fx_run_ex(int loc, u32 src_offset, unsigned w, unsigned h, size_t pitch,
                      unsigned ox, unsigned oy, unsigned dw, unsigned dh,
                      float u0, float v0, float u1, float v1)
{
    gcmSurface sf; memset(&sf, 0, sizeof sf);
    sf.colorFormat = GCM_SURFACE_X8R8G8B8;
    sf.colorTarget = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_RSX; sf.colorOffset[0] = fbs[cur].offset; sf.colorPitch[0] = sw * 4;
    for (int i = 1; i < 4; i++) { sf.colorLocation[i] = GCM_LOCATION_RSX; sf.colorOffset[i] = 0; sf.colorPitch[i] = 64; }
    sf.depthFormat = GCM_SURFACE_ZETA_Z24S8; sf.depthLocation = GCM_LOCATION_RSX;
    sf.depthOffset = fx_depth_off; sf.depthPitch = sw * 4;
    sf.type = GCM_SURFACE_TYPE_LINEAR; sf.antiAlias = GCM_SURFACE_CENTER_1;
    sf.width = sw; sf.height = sh; sf.x = 0; sf.y = 0;
    rsxSetSurface(ctx, &sf);

    float scale[4] = { sw * 0.5f, sh * -0.5f, 0.5f, 0.0f }, offs[4] = { sw * 0.5f, sh * 0.5f, 0.5f, 0.0f };
    rsxSetViewport(ctx, 0, 0, sw, sh, 0.0f, 1.0f, scale, offs);
    rsxSetScissor(ctx, 0, 0, sw, sh);
    rsxSetColorMask(ctx, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
    rsxSetColorMaskMrt(ctx, 0);
    rsxSetDepthTestEnable(ctx, GCM_FALSE);
    rsxSetDepthWriteEnable(ctx, GCM_FALSE);
    rsxSetBlendEnable(ctx, GCM_FALSE);
    rsxSetFrontFace(ctx, GCM_FRONTFACE_CCW);
    rsxSetCullFaceEnable(ctx, GCM_FALSE);

    /* quad in NDC covering the 4:3 area */
    float x0 = (float)ox / sw * 2.f - 1.f, x1 = (float)(ox + dw) / sw * 2.f - 1.f;
    float y0 = 1.f - (float)oy / sh * 2.f, y1 = 1.f - (float)(oy + dh) / sh * 2.f;
    float tx = 1.0f / w, ty = 1.0f / h;
    float spn = (float)fx_span[ws_fxaa];
    float v[4][8] = {
        { x0, y0, 0, u0, v0, tx, ty, spn }, { x1, y0, 0, u1, v0, tx, ty, spn },
        { x1, y1, 0, u1, v1, tx, ty, spn }, { x0, y1, 0, u0, v1, tx, ty, spn } };
    memcpy(fx_vb, v, sizeof v);
    __asm__ volatile("sync" : : : "memory");

    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE);
    gcmTexture t; memset(&t, 0, sizeof t);
    t.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN | GCM_TEXTURE_FORMAT_NRM;
    t.mipmap = 1; t.dimension = GCM_TEXTURE_DIMS_2D; t.cubemap = GCM_FALSE;
    t.remap = ((GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
               (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
               (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
               (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
               (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
               (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
               (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
               (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
    t.width = w; t.height = h; t.depth = 1; t.location = loc;
    t.pitch = pitch; t.offset = src_offset;
    u32 unit = fx_tex->index;
    rsxLoadTexture(ctx, unit, &t);
    rsxTextureControl(ctx, unit, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
    rsxTextureFilter(ctx, unit, 0, GCM_TEXTURE_LINEAR, GCM_TEXTURE_LINEAR, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
    rsxTextureWrapMode(ctx, unit, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);

    rsxBindVertexArrayAttrib(ctx, GCM_VERTEX_ATTRIB_POS, 0, fx_vboff, 32, 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(ctx, GCM_VERTEX_ATTRIB_TEX0, 0, fx_vboff + 12, 32, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(ctx, GCM_VERTEX_ATTRIB_TEX1, 0, fx_vboff + 20, 32, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(ctx, GCM_VERTEX_ATTRIB_TEX2, 0, fx_vboff + 28, 32, 1, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxLoadVertexProgram(ctx, fx_vp, fx_vpu);
    rsxLoadFragmentProgramLocation(ctx, fx_fp, fx_fpoff, GCM_LOCATION_RSX);
    rsxSetUserClipPlaneControl(ctx, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
                               GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
    rsxDrawIndexArray(ctx, GCM_TYPE_TRIANGLES, fx_iboff, 6, GCM_INDEX_TYPE_16B, GCM_LOCATION_RSX);
    rsxSetWaitForIdle(ctx);
}
static void fx_run(u32 src_offset, unsigned w, unsigned h, size_t pitch,
                   unsigned ox, unsigned oy, unsigned dw, unsigned dh)
{
    fx_run_ex(GCM_LOCATION_CELL, src_offset, w, h, pitch, ox, oy, dw, dh, 0.f, 0.f, 1.f, 1.f);
}
static int clear_pending;
static int frame_have; static unsigned lw, lh, lpx;
#include "rsxgpu.c"
static int ws_analog = 1;
static void hw_blit(const u32 *src, unsigned w, unsigned h, size_t pitch)
{
    unsigned dh = sh, dw = dh * 4 / 3;
    if (dw > sw) { dw = sw; dh = dw * 3 / 4; }
    unsigned ox = (sw - dw) / 2, oy = (sh - dh) / 2;
    gcmTransferScale sc; gcmTransferSurface su;
    wait_prev_flip();
    if (clear_pending) {
        for (int i = 0; i < 2; i++) memset(fbs[i].ptr, 0, sw * sh * 4);
        clear_pending = 0;
    }
    /* make the freshly written source rows visible to the RSX */
    {
        for (unsigned y = 0; y < h; y++) {
            const char *a = (const char *)src + (size_t)y * pitch, *e = a + (size_t)w * 4;
            for (; a < e; a += 128) __asm__ volatile("dcbst 0,%0" : : "r"(a) : "memory");
        }
        __asm__ volatile("sync" : : : "memory");
    }
    if (ws_fxaa && fx_ok) {
        fx_run(src_off + (u32)((const u8 *)src - src_base), w, h, pitch, ox, oy, dw, dh);
        return;
    }
    memset(&sc, 0, sizeof sc); memset(&su, 0, sizeof su);
    sc.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE;
    sc.format = GCM_TRANSFER_SCALE_FORMAT_X8R8G8B8;
    sc.operation = GCM_TRANSFER_OPERATION_SRCCOPY;
    sc.clipX = 0; sc.clipY = 0; sc.clipW = sw; sc.clipH = sh;
    sc.outX = ox; sc.outY = oy; sc.outW = dw; sc.outH = dh;
    sc.ratioX = rsxGetFixedSint32((float)w / (float)dw);
    sc.ratioY = rsxGetFixedSint32((float)h / (float)dh);
    sc.inW = w; sc.inH = h; sc.pitch = (u16)pitch;
    sc.origin = GCM_TRANSFER_ORIGIN_CORNER;
    sc.interp = ws_sharp ? GCM_TRANSFER_INTERPOLATOR_NEAREST : GCM_TRANSFER_INTERPOLATOR_LINEAR;
    sc.offset = src_off + (u32)((const u8 *)src - src_base);
    sc.inX = 0; sc.inY = 0;
    su.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8;
    su.pitch = sw * 4;
    su.offset = fbs[cur].offset;
    rsxSetTransferScaleMode(ctx, GCM_TRANSFER_MAIN_TO_LOCAL, GCM_TRANSFER_SURFACE);
    rsxSetTransferScaleSurface(ctx, &sc, &su);
    rsxSetWaitForIdle(ctx);
}

static void blit_frame(const u32 *src, unsigned w, unsigned h, size_t pitch)
{
    if (!src || !w || !h) return;
    /* 4:3 picture fit into the screen, integer-free nearest scaling */
    unsigned dh = sh, dw = dh * 4 / 3;
    if (dw > sw) { dw = sw; dh = dw * 3 / 4; }
    unsigned ox = (sw - dw) / 2, oy = (sh - dh) / 2;
    wait_prev_flip();
    u32 *dst = fbs[cur].ptr;
    static unsigned short xmap[2048];
    static unsigned lastdw, lastw;
    if (lastdw != dw || lastw != w) {
        for (unsigned x = 0; x < dw && x < 2048; x++) xmap[x] = x * w / dw;
        lastdw = dw; lastw = w;
    }
    if (!scanbuf) scanbuf = (u32 *)memalign(128, 2048 * 4);
    unsigned prev = ~0u;
    for (unsigned y = 0; y < dh; y++) {
        unsigned sy = y * h / dh;
        u32 *d = dst + (oy + y) * sw + ox;
        if (sy != prev) {
            const u32 *s = (const u32 *)((const char *)src + sy * pitch);
            for (unsigned x = 0; x < dw; x++) scanbuf[x] = s[xmap[x]];
            prev = sy;
        }
        memcpy(d, scanbuf, dw * 4);
    }
}

static void clear_screen(u32 c)
{
    wait_prev_flip();
    u32 *d = fbs[cur].ptr;
    for (u32 i = 0; i < (u32)sw * sh; i++) d[i] = c;
}

static int utf8_next(const char **pp)
{
    const unsigned char *p = (const unsigned char *)*pp;
    int c = *p++;
    if (c < 0x80) { *pp = (const char *)p; return c; }
    if ((c & 0xe0) == 0xc0 && p[0]) { c = ((c & 0x1f) << 6) | (p[0] & 0x3f); *pp = (const char *)(p + 1); return c; }
    if ((c & 0xf0) == 0xe0 && p[0] && p[1]) { c = ((c & 0x0f) << 12) | ((p[0] & 0x3f) << 6) | (p[1] & 0x3f); *pp = (const char *)(p + 2); return c; }
    *pp = (const char *)p; return '?';
}
static const unsigned char *glyph_for(int cp)
{
    if (cp >= 32 && cp <= 126) return font_data[cp - 32];
    if (cp == 0x401) return font_cyr[6];
    if (cp == 0x451) return font_cyr[39];
    if (cp >= 0x410 && cp <= 0x44f) {
        int k = cp - 0x410;
        if (k >= 6) k++;
        return font_cyr[k];
    }
    return font_data['?' - 32];
}
static void draw_text(int x, int y, const char *s, u32 col, int scale)
{
    u32 *d = fbs[cur].ptr;
    while (*s) {
        int cp = utf8_next(&s);
        const unsigned char *g = glyph_for(cp);
        for (int r = 0; r < FH; r++)
            for (int b = 0; b < FW; b++)
                if (g[r] & (0x80 >> b))
                    for (int sy = 0; sy < scale; sy++)
                        for (int sx = 0; sx < scale; sx++) {
                            int px = x + b * scale + sx, py = y + r * scale + sy;
                            if (px < sw && py < sh) d[py * sw + px] = col;
                        }
        x += FW * scale;
    }
}

/* ---------------- menu drawing ---------------- */
#define COL_BG      0x000C1118u
#define COL_HEADER  0x00162230u
#define COL_PANEL   0x00111A24u
#define COL_ACCENT  0x0040C0FFu
#define COL_LABEL   0x00A8B4C0u
#define COL_VALUE   0x0060D0FFu
#define COL_KEY     0x00708090u
#define COL_TEXT    0x00E0E8F0u
#define COL_SEL_BG  0x00304860u
#define COL_SEL_TXT 0x00FFE060u
#define COL_HINT    0x0090A0A8u
#define COL_WARN    0x00FF7070u

static void fill_rect(int x, int y, int w, int h, u32 col)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > sw) w = sw - x;
    if (y + h > sh) h = sh - y;
    if (w <= 0 || h <= 0) return;
    for (int yy = 0; yy < h; yy++) {
        u32 *d = fbs[cur].ptr + (y + yy) * sw + x;
        for (int xx = 0; xx < w; xx++) d[xx] = col;
    }
}

static int text_w(const char *s, int scale) { int n = 0; while (*s) { utf8_next(&s); n++; } return n * FW * scale; }

static void draw_text_right(int xr, int y, const char *s, u32 col, int scale)
{
    draw_text(xr - text_w(s, scale), y, s, col, scale);
}

static void draw_text_ellipsis(int x, int y, const char *s, u32 col, int scale, int maxpx)
{
    char buf[256];
    int maxc = maxpx / (FW * scale);
    size_t n = strlen(s);
    if (maxc < 4 || n == 0) return;
    if (n > sizeof(buf) - 1) n = sizeof(buf) - 1;
    if ((int)n > maxc) n = (size_t)maxc;
    memcpy(buf, s, n);
    buf[n] = 0;
    if (s[n]) { buf[n - 1] = '.'; buf[n - 2] = '.'; buf[n - 3] = '.'; }
    draw_text(x, y, buf, col, scale);
}

static void draw_kv(int x, int y, const char *label, const char *value, const char *key)
{
    int cx = x;
    draw_text(cx, y, label, COL_LABEL, 2); cx += text_w(label, 2);
    draw_text(cx, y, value, COL_VALUE, 2); cx += text_w(value, 2);
    if (key) draw_text(cx + 16, y, key, COL_KEY, 2);
}

static void draw_setting_row(int x, int y, int w, const char *label, const char *value, const char *key)
{
    draw_text(x, y, label, COL_LABEL, 2);
    if (value) draw_text_right(x + w - 112, y, value, COL_VALUE, 2);
    if (key) draw_text_right(x + w, y + 8, key, COL_KEY, 1);
}

/* ---------------- audio ---------------- */
#define ABLOCK 256
#define ARING 16384
static audioPortConfig acfg;
static u32 aport;
static sys_event_queue_t aq;
static sys_ipc_key_t aqkey;
static sys_ppu_thread_t atid;
static volatile int aquit, aok;
static float ring[ARING * 2] __attribute__((aligned(16)));
static volatile u32 rwr, rrd;

static void feeder(void *arg)
{
    volatile u64 *ri = (volatile u64 *)(uintptr_t)acfg.readIndex;
    float *data = (float *)(uintptr_t)acfg.audioDataStart;
    u32 nb = (u32)acfg.numBlocks;
    static float stg[ABLOCK * 2] __attribute__((aligned(16)));
    u32 wr = (u32)((*ri + 1) % nb);
    int playing = 0;
    while (!aquit) {
        sys_event_t ev;
        if (sysEventQueueReceive(aq, &ev, 20 * 1000) != 0) continue;
        u32 r = (u32)(*ri % nb);
        u32 ahead = (wr + nb - r - 1) % nb;
        if (ahead > 3) { wr = (r + 1) % nb; ahead = 0; }
        while (ahead < 3) {
            u32 rd = rrd;
            /* keep a standing buffer: after an underrun wait until it has refilled */
            if (!playing && rwr - rd >= 3072) playing = 1;
            if (playing && rwr - rd < ABLOCK) playing = 0;
            if (playing) {
                __sync_synchronize();
                for (u32 i = 0; i < ABLOCK; i++) {
                    u32 s = ((rd + i) & (ARING - 1)) * 2;
                    stg[i * 2] = ring[s]; stg[i * 2 + 1] = ring[s + 1];
                }
                rrd = rd + ABLOCK;
            } else if (ahead == 0) memset(stg, 0, sizeof stg);
            else break;
            memcpy(data + wr * 2 * ABLOCK, stg, sizeof stg);
            wr = (wr + 1) % nb; ahead++;
        }
    }
    sysThreadExit(0);
}

static void audio_start(void)
{
    int r;
    sysModuleLoad(SYSMODULE_AUDIO);
    if (audioInit() != 0) return;
    audioPortParam p; memset(&p, 0, sizeof p);
    p.numChannels = AUDIO_PORT_2CH; p.numBlocks = AUDIO_BLOCK_8;
    p.attrib = AUDIO_PORT_INITLEVEL; p.level = 1.0f;
    if (audioPortOpen(&p, &aport) != 0) return;
    if (audioGetPortConfig(aport, &acfg) != 0) return;
    if (audioCreateNotifyEventQueue(&aq, &aqkey) != 0) return;
    if (audioSetNotifyEventQueue(aqkey) != 0) return;
    sysEventQueueDrain(aq);
    if (audioPortStart(aport) != 0) return;
    r = sysThreadCreate(&atid, feeder, NULL, 100, 0x4000, THREAD_JOINABLE, (char *)"ws_audio");
    aok = (r == 0);
}

/* SPU produces 44.1 kHz; the PS3 audio port runs at 48 kHz -> linear resample,
   with a small rate trim driven by ring fill to absorb clock drift. */
static void log_line(const char *s);
static size_t audio_batch(const int16_t *d, size_t frames)
{
    static double pos;            /* fractional read position in input frames (relative to d[-1]) */
    static float pl, pr;          /* previous input frame */
    if (!aok) return frames;
    u32 fill = rwr - rrd;
    {   static unsigned calls, tot, minf = 0xffffffff, maxf; static double sumtrim;
        calls++; tot += (unsigned)frames; if (fill < minf) minf = fill; if (fill > maxf) maxf = fill;
        sumtrim += (fill < 3072) ? -0.08 * (3072.0 - (double)fill) / 3072.0 : 0.0;
        if (calls >= 600) {
            char b[160]; snprintf(b, sizeof b, "audio: %u calls, %.1f frames/call, fill min %u max %u, avg trim %.1f%%", calls, (double)tot / calls, minf, maxf, 100.0 * sumtrim / calls);
            log_line(b); calls = 0; tot = 0; minf = 0xffffffff; maxf = 0; sumtrim = 0;
        }
    }
    double step = 44100.0 / 48000.0;
    {   /* when the emulator runs slower than real time, stretch the audio (slow-down) instead of crackling */
        /* only stretch when the buffer is really draining; short hiccups (disc reads) are absorbed */
        double trim = 0.0;
        if (fill < 3072) trim = -0.08 * (3072.0 - (double)fill) / 3072.0;
        else if (fill > 9000) trim = 0.03 * ((double)fill - 9000.0) / 4000.0;
        if (trim < -0.08) trim = -0.08;
        if (trim > 0.03) trim = 0.03;
        step *= 1.0 + trim;
    }
    /* input index i corresponds to d[i]; pos in [0,frames) with pl/pr as the sample at -1 */
    while (pos < (double)frames) {
        if (rwr - rrd >= ARING - 1) { pos += step; continue; }
        int i1 = (int)pos;              /* floor */
        double f = pos - i1;
        float l0, r0, l1, r1;
        l1 = d[i1 * 2] * (1.0f / 32768.0f); r1 = d[i1 * 2 + 1] * (1.0f / 32768.0f);
        if (i1 > 0) { l0 = d[(i1 - 1) * 2] * (1.0f / 32768.0f); r0 = d[(i1 - 1) * 2 + 1] * (1.0f / 32768.0f); }
        else { l0 = pl; r0 = pr; }
        /* interpolate between sample (i1-1) and i1 using f in [0,1) over that interval */
        u32 s = (rwr & (ARING - 1)) * 2;
        ring[s] = l0 + (l1 - l0) * (float)f;
        ring[s + 1] = r0 + (r1 - r0) * (float)f;
        __sync_synchronize();
        rwr++;
        pos += step;
    }
    pos -= (double)frames;
    if (frames) { pl = d[(frames - 1) * 2] * (1.0f / 32768.0f); pr = d[(frames - 1) * 2 + 1] * (1.0f / 32768.0f); }
    return frames;
}
static void audio_one(int16_t l, int16_t r) { int16_t b[2] = { l, r }; audio_batch(b, 1); }

static void audio_reset_ring(void)
{
    rwr = 0;
    rrd = 0;
}

/* ---------------- input ---------------- */
static padData pd[MAX_PORT_NUM];
static padInfo pinfo;

static void poll_pads(void)
{
    ioPadGetInfo(&pinfo);
    for (int i = 0; i < MAX_PORT_NUM; i++)
        if (pinfo.status[i]) ioPadGetData(i, &pd[i]);
        else memset(&pd[i], 0, sizeof pd[i]);
}
static void in_poll(void) { poll_pads(); }

static int16_t in_state(unsigned port, unsigned dev, unsigned idx, unsigned id)
{
    if (port >= MAX_PORT_NUM) return 0;
    padData *d = &pd[port];
    if (dev == RETRO_DEVICE_JOYPAD) {
        switch (id) {
        case RETRO_DEVICE_ID_JOYPAD_B: return d->BTN_CROSS;
        case RETRO_DEVICE_ID_JOYPAD_A: return d->BTN_CIRCLE;
        case RETRO_DEVICE_ID_JOYPAD_Y: return d->BTN_SQUARE;
        case RETRO_DEVICE_ID_JOYPAD_X: return d->BTN_TRIANGLE;
        case RETRO_DEVICE_ID_JOYPAD_L: return d->BTN_L1;
        case RETRO_DEVICE_ID_JOYPAD_R: return d->BTN_R1;
        case RETRO_DEVICE_ID_JOYPAD_L2: return d->BTN_L2;
        case RETRO_DEVICE_ID_JOYPAD_R2: return d->BTN_R2;
        case RETRO_DEVICE_ID_JOYPAD_L3: return d->BTN_L3;
        case RETRO_DEVICE_ID_JOYPAD_R3: return d->BTN_R3;
        case RETRO_DEVICE_ID_JOYPAD_START: return d->BTN_START;
        case RETRO_DEVICE_ID_JOYPAD_SELECT: return d->BTN_SELECT;
        case RETRO_DEVICE_ID_JOYPAD_UP: return d->BTN_UP;
        case RETRO_DEVICE_ID_JOYPAD_DOWN: return d->BTN_DOWN;
        case RETRO_DEVICE_ID_JOYPAD_LEFT: return d->BTN_LEFT;
        case RETRO_DEVICE_ID_JOYPAD_RIGHT: return d->BTN_RIGHT;
        }
        return 0;
    }
    if (dev == RETRO_DEVICE_ANALOG) {
        int v;
        if (idx == RETRO_DEVICE_INDEX_ANALOG_LEFT)
            v = (id == RETRO_DEVICE_ID_ANALOG_X) ? d->ANA_L_H : d->ANA_L_V;
        else
            v = (id == RETRO_DEVICE_ID_ANALOG_X) ? d->ANA_R_H : d->ANA_R_V;
        v = (v - 128) * 258;
        if (v > 32767) v = 32767;
        if (v < -32767) v = -32767;
        return (int16_t)v;
    }
    return 0;
}

/* ---------------- libretro-style environment ---------------- */
static bool env_cb(unsigned cmd, void *data)
{
    switch (cmd) {
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY: *(const char **)data = BASE "/system"; return true;
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY: *(const char **)data = BASE "/saves"; return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE: {
        struct retro_variable *v = (struct retro_variable *)data;
        if (!strcmp(v->key, "wiistation_cpu")) { v->value = use_dynarec == 2 ? "Lightrec" : use_dynarec ? "Dynarec" : "Interpreter"; return true; }
        if (!strcmp(v->key, "wiistation_pad")) { v->value = ws_analog ? "Analog" : "Digital"; return true; }
        return false;
    }
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: *(bool *)data = false; return true;
    default: return false;
    }
}

static int toast_frames;
static char toast_msg[48];
static u32 toast_col;
static void toast_show(const char *msg, u32 col)
{
    snprintf(toast_msg, sizeof toast_msg, "%s", msg);
    toast_col = col;
    toast_frames = 120;
}
static void draw_text_frame(u32 *dst, unsigned w, unsigned h, size_t pitch,
                            int x, int y, const char *s, u32 col, int scale)
{
    int cx = x;
    for (; *s; ++s, cx += FW * scale) {
        int c = (unsigned char)*s;
        if (c < 32 || c > 126) continue;
        const unsigned char *g = font_data[c - 32];
        for (int r = 0; r < FH; ++r)
            for (int b = 0; b < FW; ++b)
                if (g[r] & (0x80 >> b))
                    for (int sy = 0; sy < scale; ++sy)
                        for (int sx = 0; sx < scale; ++sx) {
                            int px = cx + b * scale + sx;
                            int py = y + r * scale + sy;
                            if (px >= 0 && py >= 0 && (unsigned)px < w && (unsigned)py < h)
                                dst[(size_t)py * (pitch / 4) + px] = col;
                        }
    }
}

static u64 fps_t0_us;
static unsigned fps_frames, fps_value;
static int ws_show_fps = 1;
static int ws_state_slot;      /* 0..9, see savestates_select_slot() */
static int ws_card_slot;       /* 0 = per-game card, 1 = slot2.mcd */
static u64 ws_now_us(void)
{
    u64 sec = 0, nsec = 0;
    if (sysGetCurrentTime(&sec, &nsec) != 0) return sysGetSystemTime();
    return sec * 1000000ULL + nsec / 1000ULL;
}

static void video_cb(const void *data, unsigned w, unsigned h, size_t pitch)
{
    if (!data) return; /* dupe frame: keep previous contents */
    lw = w; lh = h; lpx = ((const u32 *)data)[(h / 2) * (pitch / 4) + w / 2];
    if (ws_show_fps) {
        char fb[32];
        int tw;
        snprintf(fb, sizeof fb, "FPS %u", fps_value);
        tw = text_w(fb, 1);
        for (int yy = 8; yy < 8 + FH + 6 && (unsigned)yy < h; ++yy)
            for (int xx = 8; xx < 8 + tw + 6 && (unsigned)xx < w; ++xx)
                ((u32 *)data)[(size_t)yy * (pitch / 4) + xx] = 0x00101820;
        draw_text_frame((u32 *)data, w, h, pitch, 11, 11, fb, 0x00FFE060, 1);
    }
    if (toast_frames > 0) {
        draw_text_frame((u32 *)data, w, h, pitch, 8, 8 + FH + 8, toast_msg, toast_col, 1);
        toast_frames--;
    }
    if (hw_ok && (const u8 *)data >= src_base && (const u8 *)data < src_base + 2 * SRC_BUF_SIZE)
        hw_blit((const u32 *)data, w, h, pitch);
    else
        blit_frame((const u32 *)data, w, h, pitch);
    frame_have = 1;
}

static void watchdog(void *arg)
{
    unsigned last = ~0u; int still = 0;
    for (;;) {
        sleep(2);
        if (!in_game) { last = ~0u; still = 0; continue; }
        unsigned rc = run_count;
        char b[300], l[400];
        ws_probe(b, sizeof b);
        snprintf(l, sizeof l, "watch: runs=%u %s%s", rc, b, rc == last ? "  <-- NO PROGRESS" : "");
        if (rc == last) { if (++still > 8) continue; } else { still = 0; last = rc; continue; }
        ws_log("%s\n", l);
        if (rc == last && still == 1) { ws_probe2(b, sizeof b); ws_log("%s\n", b); }
        last = rc;
    }
}

/* ---------------- game list ---------------- */
#define MAXG 512
static char *games[MAXG];
static int ngames;

static int has_ext(const char *n, const char *e)
{
    size_t a = strlen(n), b = strlen(e);
    return a > b && !strcasecmp(n + a - b, e);
}
static int have_cue(const char *dir, const char *n)
{
    char p[1024]; snprintf(p, sizeof p, "%s/%s", dir, n);
    size_t l = strlen(p);
    if (l < 4) return 0;
    strcpy(p + l - 3, "cue");
    struct stat st; if (!stat(p, &st)) return 1;
    strcpy(p + l - 3, "CUE");
    return !stat(p, &st);
}
static void usb_entry(const char *path, uint64_t size, void *ud)
{
    const char *n = strrchr(path, '/');
    char cue[600];
    int ok;
    (void)size; (void)ud;
    n = n ? n + 1 : path;
    ok = has_ext(n, ".cue") || has_ext(n, ".chd") || has_ext(n, ".iso") || has_ext(n, ".pbp") ||
         has_ext(n, ".img") || has_ext(n, ".mdf") || has_ext(n, ".exe") || has_ext(n, ".bin");
    if (ok && has_ext(n, ".bin")) {
        snprintf(cue, sizeof cue, "%s", path);
        char *dot = strrchr(cue, '.');
        if (dot) {
            strcpy(dot, ".cue");
            if (exfat_fs_exists(cue)) ok = 0;
        }
    }
    if (ok && ngames < MAXG) {
        char *s = (char *)malloc(strlen(path) + 5);
        if (s) {
            sprintf(s, "USB:%s", path);
            games[ngames++] = s;
        }
    }
}
static void scan(const char *dir, int depth)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && ngames < MAXG) {
        if (e->d_name[0] == '.') continue;
        char p[1024]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st)) continue;
        if (S_ISDIR(st.st_mode)) { if (depth < 2) scan(p, depth + 1); continue; }
        const char *n = e->d_name;
        int ok = has_ext(n, ".cue") || has_ext(n, ".chd") || has_ext(n, ".iso") || has_ext(n, ".pbp") ||
                 has_ext(n, ".img") || has_ext(n, ".mdf") || has_ext(n, ".exe") ||
                 (has_ext(n, ".bin") && !have_cue(dir, n));
        if (ok) games[ngames++] = strdup(p);
    }
    closedir(d);
}
static int cmp(const void *a, const void *b) { return strcasecmp(*(char **)a, *(char **)b); }
static void scan_all(void)
{
    static const char *dirs[] = {
        BASE "/roms",
        "/dev_hdd0/PSXISO",
        "/dev_hdd0/ROMS/psx", "/dev_hdd0/ROMS/PSX",
        "/dev_hdd0/roms/psx",
        "/dev_usb000/PSXISO", "/dev_usb000/roms",
        "/dev_usb001/PSXISO", "/dev_usb001/roms",
        "/dev_ntfs0", "/dev_ntfs1", "/dev_ntfs2", "/dev_ntfs3", "/dev_ntfs",
        NULL
    };
    for (int i = 0; dirs[i]; i++) {
        int before = ngames;
        scan(dirs[i], 0);
        ws_log("scan: %s -> +%d (total %d)\n", dirs[i], ngames - before, ngames);
    }
    {
        int before = ngames;
        if (exfat_fs_mount()) exfat_fs_scan(usb_entry, NULL);
        ws_log("scan: exfat -> +%d (total %d)\n", ngames - before, ngames);
    }
    qsort(games, ngames, sizeof *games, cmp);
}

/* ---------------- main ---------------- */
static u32 prev_btn[2];
static u32 btns(int p)
{
    u32 b = 0;
    padData *d = &pd[p];
    if (d->BTN_UP) b |= 1; if (d->BTN_DOWN) b |= 2; if (d->BTN_CROSS) b |= 4; if (d->BTN_TRIANGLE) b |= 8;
    if (d->BTN_START) b |= 16; if (d->BTN_SELECT) b |= 32; if (d->BTN_L1) b |= 64; if (d->BTN_R1) b |= 128; if (d->BTN_SQUARE) b |= 256; if (d->BTN_CIRCLE) b |= 512; if (d->BTN_L2) b |= 1024; if (d->BTN_R2) b |= 2048; if (d->BTN_LEFT) b |= 4096; if (d->BTN_RIGHT) b |= 8192; if (d->BTN_L3) b |= 16384; if (d->BTN_R3) b |= 32768;
    return b;
}
static u32 pressed(void)
{
    u32 n = 0, i;
    for (i = 0; i < 2; i++) { u32 b = btns(i); n |= b & ~prev_btn[i]; prev_btn[i] = b; }
    return n;
}

static void log_line(const char *s)
{
    FILE *f = fopen("/dev_hdd0/tmp/wiistation_app.log", "a");
    if (f) { fputs(s, f); fputc('\n', f); fclose(f); }
}

#define SETTINGS_FILE BASE "/settings.cfg"
static int settings_dirty;

static void settings_normalize(void)
{
    if (use_dynarec < 0 || use_dynarec > 2) use_dynarec = 0;
    if (ws_fskip_auto < 0 || ws_fskip_auto > 1) ws_fskip_auto = 0;
    if (ws_sharp < 0 || ws_sharp > 1) ws_sharp = 0;
    if (ws_analog < 0 || ws_analog > 1) ws_analog = 1;
    if (clk_idx < 0 || clk_idx > 6) clk_idx = 3;
    if (ws_res_pct < 100 || ws_res_pct > 400) ws_res_pct = 100;
    ws_res_pct = (ws_res_pct / 25) * 25;
    if (ws_hires < 0 || ws_hires > 2) ws_hires = 0;
    if (ws_fxaa < 0 || ws_fxaa > 4) ws_fxaa = 3;
    if (ws_spu_pref < 0 || ws_spu_pref > 1) ws_spu_pref = 1;
    if (cd_turbo_idx < 0 || cd_turbo_idx > 3) cd_turbo_idx = 0;
    if (ws_rsx_pref < 0 || ws_rsx_pref > 4) ws_rsx_pref = 0;
    if (ws_rsx_pref > 1) {
        if (ws_res_pct <= 100) ws_res_pct = ws_rsx_pref * 100;
        ws_rsx_pref = 1;
    }
    if (ws_rsx_pref && ws_res_pct > 200) ws_res_pct = 200;   /* 300/400% hang the RSX */
    if (ws_rsx_pref) ws_hires = 0;
    else ws_hires = ws_res_pct >= 200 ? 1 : 0;
    ws_lang = 0;   /* Russian UI is hidden until the translation is finished */
    if (ws_show_fps < 0 || ws_show_fps > 1) ws_show_fps = 1;
    if (ws_state_slot < 0 || ws_state_slot > 9) ws_state_slot = 0;
    if (ws_card_slot < 0 || ws_card_slot > 1) ws_card_slot = 0;
    ws_cd_turbo = cd_turbo_v[cd_turbo_idx];
    ws_cycle_mult = 17500 / ws_clock_pct;
}

static void settings_load(void)
{
    FILE *f = fopen(SETTINGS_FILE, "r");
    char line[160];
    int have_res = 0;
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *eq = strchr(line, '=');
            char *k = line, *v;
            if (!eq) continue;
            *eq = 0;
            v = eq + 1;
            while (*k == ' ' || *k == '\t') k++;
            while (*v == ' ' || *v == '\t') v++;
            if (!strcmp(k, "cpu")) use_dynarec = atoi(v);
            else if (!strcmp(k, "fskip")) ws_fskip_auto = atoi(v);
            else if (!strcmp(k, "sharp")) ws_sharp = atoi(v);
            else if (!strcmp(k, "analog")) ws_analog = atoi(v);
            else if (!strcmp(k, "clock")) clk_idx = atoi(v);
            else if (!strcmp(k, "res")) { ws_res_pct = atoi(v); have_res = 1; }
            else if (!strcmp(k, "hires")) ws_hires = atoi(v);
            else if (!strcmp(k, "fxaa")) ws_fxaa = atoi(v);
            else if (!strcmp(k, "spu")) ws_spu_pref = atoi(v);
            else if (!strcmp(k, "turbo")) cd_turbo_idx = atoi(v);
            else if (!strcmp(k, "rsx")) ws_rsx_pref = atoi(v);
            else if (!strcmp(k, "fps")) ws_show_fps = atoi(v);
            else if (!strcmp(k, "stslot")) ws_state_slot = atoi(v);
            else if (!strcmp(k, "mcslot")) ws_card_slot = atoi(v);
            else if (!strcmp(k, "lang")) ws_lang = atoi(v);
        }
        fclose(f);
    }
    settings_normalize();
    log_line("settings loaded");
}

static void settings_save(void)
{
    FILE *f = fopen(SETTINGS_FILE, "w");
    if (!f) { log_line("settings save failed"); return; }
    fprintf(f, "cpu=%d\n", use_dynarec);
    fprintf(f, "fskip=%d\n", ws_fskip_auto);
    fprintf(f, "sharp=%d\n", ws_sharp);
    fprintf(f, "analog=%d\n", ws_analog);
    fprintf(f, "clock=%d\n", clk_idx);
    fprintf(f, "res=%d\n", ws_res_pct);
    fprintf(f, "hires=%d\n", ws_hires);
    fprintf(f, "fxaa=%d\n", ws_fxaa);
    fprintf(f, "spu=%d\n", ws_spu_pref);
    fprintf(f, "turbo=%d\n", cd_turbo_idx);
    fprintf(f, "rsx=%d\n", ws_rsx_pref);
    fprintf(f, "fps=%d\n", ws_show_fps);
    fprintf(f, "stslot=%d\n", ws_state_slot);
    fprintf(f, "mcslot=%d\n", ws_card_slot);
    fprintf(f, "lang=%d\n", ws_lang);
    fclose(f);
    settings_dirty = 0;
}


static const char *tr(const char *en, const char *ru) { return ws_lang ? ru : en; }

#define SETTINGS_ROWS 13
#define ROW_SAVE_MANAGER 11
#define ROW_CARD_MANAGER 12
static const char *settings_label(int row)
{
    switch (row) {
    case 0: return tr("CPU core", "Ядро CPU");
    case 1: return tr("Frameskip", "Пропуск кадров");
    case 2: return tr("Picture", "Картинка");
    case 3: return tr("Controller", "Контроллер");
    case 4: return tr("CPU clock", "Частота CPU");
    case 5: return tr("Resolution", "Разрешение");
    case 6: return "FXAA";
    case 7: return tr("SPU renderer", "SPU-рендер");
    case 8: return tr("Turbo CD", "Турбо CD");
    case 9: return "GPU";
    case 10: return tr("FPS overlay", "FPS-оверлей");
    case 11: return tr("Save manager", "Сейвстейты");
    default: return tr("Memory cards", "Карты памяти");
    }
}
static void settings_value(int row, char *v, size_t n)
{
    static const char *fx[] = { "Off", "2x", "4x", "8x", "16x" };
    static const char *turbo[] = { "Off", "2x", "4x", "8x" };
    switch (row) {
    case 0: snprintf(v, n, "%s", use_dynarec == 2 ? "Lightrec" : use_dynarec ? tr("Dynarec", "Динарек") : tr("Interpreter", "Интерпретатор")); break;
    case 1: snprintf(v, n, "%s", ws_fskip_auto ? tr("Auto", "Авто") : tr("Off", "Выкл")); break;
    case 2: snprintf(v, n, "%s", ws_sharp ? tr("Sharp", "Резкая") : tr("Smooth", "Гладкая")); break;
    case 3: snprintf(v, n, "%s", ws_analog ? "DualShock" : tr("Digital", "Цифровой")); break;
    case 4: snprintf(v, n, "%d%%", ws_clock_pct); break;
    case 5: snprintf(v, n, "%d%%", ws_res_pct); break;
    case 6: snprintf(v, n, "%s", fx[ws_fxaa]); break;
    case 7: snprintf(v, n, "%s", ws_spu_pref ? tr("On", "Вкл") : tr("Off", "Выкл")); break;
    case 8: snprintf(v, n, "%s", turbo[cd_turbo_idx]); break;
    case 9: snprintf(v, n, "%s", ws_rsx_pref ? "RSX" : tr("Software", "Программный")); break;
    case 10: snprintf(v, n, "%s", ws_show_fps ? tr("On", "Вкл") : tr("Off", "Выкл")); break;
    case 11: snprintf(v, n, "%s", tr("OPEN", "ОТКРЫТЬ")); break;
    default: snprintf(v, n, "%s", tr("OPEN", "ОТКРЫТЬ")); break;
    }
}

static void settings_adjust(int row, int d)
{
    switch (row) {
    case 0:
        use_dynarec = (use_dynarec + d + 3) % 3;
        if (use_dynarec == 2) lr_crashed = 0;
        break;
    case 1: ws_fskip_auto ^= 1; break;
    case 2: ws_sharp ^= 1; break;
    case 3: ws_analog ^= 1; break;
    case 4:
        clk_idx += d;
        if (clk_idx < 0) clk_idx = 0;
        if (clk_idx > 6) clk_idx = 6;
        break;
    case 5:
        ws_res_pct += d * 25;
        if (ws_res_pct < 100) ws_res_pct = 400;
        if (ws_res_pct > 400) ws_res_pct = 100;
        break;
    case 6:
        ws_fxaa = (ws_fxaa + d + 5) % 5;
        break;
    case 7: ws_spu_pref ^= 1; break;
    case 8:
        cd_turbo_idx = (cd_turbo_idx + d + 4) % 4;
        ws_cd_turbo = cd_turbo_v[cd_turbo_idx];
        break;
    case 9: ws_rsx_pref = !ws_rsx_pref; break;
    case 10: ws_show_fps ^= 1; break;
    default: break;
    }
    settings_normalize();
    settings_save();
}

static int list_ext(const char *dir, const char *ext, char names[][128], int max, int any_slot)
{
    DIR *d = opendir(dir);
    int n = 0;
    struct dirent *e;
    size_t el = strlen(ext);
    if (!d) return 0;
    while ((e = readdir(d)) && n < max) {
        size_t nl = strlen(e->d_name);
        if (e->d_name[0] == '.') continue;
        if (any_slot) {
            /* ".st" matches ".st0"..".st9" */
            if (nl != el + 1 || strncasecmp(e->d_name, ext, el) ||
                e->d_name[nl - 1] < '0' || e->d_name[nl - 1] > '9') continue;
        } else if (!has_ext(e->d_name, ext)) continue;
        snprintf(names[n], 128, "%s", e->d_name);
        n++;
    }
    closedir(d);
    return n;
}

static int copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb"), *out;
    char *buf;
    size_t r;
    if (!in) return 0;
    out = fopen(dst, "wb");
    if (!out) { fclose(in); return 0; }
    buf = (char *)malloc(64 * 1024);
    if (!buf) { fclose(in); fclose(out); return 0; }
    while ((r = fread(buf, 1, 64 * 1024, in)) > 0)
        if (fwrite(buf, 1, r, out) != r) { free(buf); fclose(in); fclose(out); return 0; }
    free(buf); fclose(in); fclose(out);
    return 1;
}

static void manager_screen(const char *title_en, const char *title_ru,
                           const char *dir, const char *ext, int any_slot)
{
    char names[64][128];
    int n = list_ext(dir, ext, names, 64, any_slot), sel = 0, confirm = 0;
    char status[160] = "";
    prev_btn[0] = prev_btn[1] = ~0u;
    mkdir(dir, 0777);
    mkdir(BASE "/backups", 0777);
    for (;;) {
        sysUtilCheckCallback();
        if (want_exit) return;
        poll_pads();
        u32 p = pressed();
        if ((p & 1) && sel > 0) sel--;
        if ((p & 2) && sel + 1 < n) sel++;
        if (p & (512 | 8 | 32 | 16)) return;
        if (p & 4 && n) {
            char src[700], dst[700];
            snprintf(src, sizeof src, "%s/%s", dir, names[sel]);
            snprintf(dst, sizeof dst, BASE "/backups/%s", names[sel]);
            snprintf(status, sizeof status, "backup: %s",
                     copy_file(src, dst) ? "OK" : "FAILED");
        }
        if (p & 256 && n) {
            if (!confirm) { confirm = 1; snprintf(status, sizeof status, "%s", tr("press SQUARE again to delete", "нажмите SQUARE ещё раз для удаления")); }
            else {
                char src[700];
                snprintf(src, sizeof src, "%s/%s", dir, names[sel]);
                unlink(src);
                n = list_ext(dir, ext, names, 64, any_slot);
                if (sel >= n) sel = n ? n - 1 : 0;
                confirm = 0;
                snprintf(status, sizeof status, "%s", tr("deleted", "удалено"));
            }
        }
        clear_screen(COL_BG);
        fill_rect(0, 0, sw, 70, COL_HEADER);
        fill_rect(0, 70, sw, 3, COL_ACCENT);
        draw_text(32, 12, ws_lang ? title_ru : title_en, 0x00FFFFFF, 3);
        draw_text(32, 56, dir, 0x0060A0C0, 1);
        int x = 64, y = 100, w = sw - 128, rh = 34;
        fill_rect(x - 12, y - 12, w + 24, rh * 15 + 24, COL_PANEL);
        for (int i = 0; i < n && i < 15; i++) {
            int ry = y + i * rh;
            if (i == sel) fill_rect(x - 6, ry - 4, w + 12, rh - 2, COL_SEL_BG);
            char sz[64];
            struct stat st;
            char full[700];
            snprintf(full, sizeof full, "%s/%s", dir, names[i]);
            if (!stat(full, &st)) snprintf(sz, sizeof sz, "%lld KB", (long long)(st.st_size / 1024));
            else snprintf(sz, sizeof sz, "?");
            draw_text(x, ry, names[i], i == sel ? COL_SEL_TXT : COL_TEXT, 2);
            draw_text_right(x + w, ry, sz, COL_VALUE, 2);
        }
        if (!n) draw_text(x, y, tr("No files.", "Файлов нет."), COL_HINT, 2);
        draw_text(32, sh - 66, status, COL_VALUE, 1);
        draw_text(32, sh - 40, tr("X backup   SQUARE delete   CIRCLE back", "X бэкап   SQUARE удалить   CIRCLE назад"), COL_HINT, 1);
        present();
    }
}
static void savestate_manager(void)
{
    manager_screen("SAVE STATES", "СОХРАНЕНИЯ", BASE "/savestates", ".st", 1);
}

static void card_manager(void)
{
    char status[160] = "";
    int confirm = 0;
    prev_btn[0] = prev_btn[1] = ~0u;
    mkdir(BASE "/saves", 0777);
    mkdir(BASE "/backups", 0777);
    for (;;) {
        sysUtilCheckCallback();
        if (want_exit) return;
        poll_pads();
        u32 p = pressed();
        if ((p & 4096) && ws_card_slot != 0) { ws_card_slot = 0; settings_save(); confirm = 0; status[0] = 0; }
        if ((p & 8192) && ws_card_slot != 1) { ws_card_slot = 1; settings_save(); confirm = 0; status[0] = 0; }
        if (p & (512 | 8 | 32 | 16)) return;

        char name[64], full[700], dst[700], sz[64];
        if (ws_card_slot) snprintf(name, sizeof name, "slot2.mcd");
        else snprintf(name, sizeof name, "%s.mcd", CdromId[0] ? CdromId : "card1");
        snprintf(full, sizeof full, BASE "/saves/%s", name);
        snprintf(dst, sizeof dst, BASE "/backups/%s", name);
        struct stat st;
        if (!stat(full, &st)) snprintf(sz, sizeof sz, "%lld KB", (long long)(st.st_size / 1024));
        else snprintf(sz, sizeof sz, "%s", "empty");

        if (p & 4) {
            snprintf(status, sizeof status, "backup: %s", copy_file(full, dst) ? "OK" : "FAILED");
            confirm = 0;
        }
        if (p & 256) {
            if (!confirm) {
                confirm = 1;
                snprintf(status, sizeof status, "%s", tr("press SQUARE again to delete",
                                                         "нажмите SQUARE ещё раз для удаления"));
            } else {
                unlink(full);
                confirm = 0;
                snprintf(status, sizeof status, "%s", tr("deleted", "удалено"));
            }
        }

        clear_screen(COL_BG);
        fill_rect(0, 0, sw, 70, COL_HEADER);
        fill_rect(0, 70, sw, 3, COL_ACCENT);
        draw_text(32, 12, tr("MEMORY CARDS", "КАРТЫ ПАМЯТИ"), 0x00FFFFFF, 3);
        draw_text(32, 56, BASE "/saves", 0x0060A0C0, 1);

        int x = 64, y = 120, w = sw - 128;
        fill_rect(x - 12, y - 14, w + 24, 160, COL_PANEL);
        fill_rect(x - 12, y - 14, 3, 160, COL_ACCENT);
        {
            char line[256];
            snprintf(line, sizeof line, "< %s %d >", tr("SLOT", "СЛОТ"), ws_card_slot + 1);
            draw_text(x, y, line, COL_SEL_TXT, 2);
            draw_text_right(x + w, y, sz, COL_VALUE, 2);
            snprintf(line, sizeof line, "%s", name);
            draw_text(x, y + 46, line, COL_TEXT, 2);
            draw_text(x, y + 92, tr("SLOT 1 uses the per-game card, SLOT 2 is slot2.mcd",
                                    "СЛОТ 1 — карта игры, СЛОТ 2 — slot2.mcd"), COL_HINT, 1);
        }
        draw_text(32, sh - 66, status, COL_VALUE, 1);
        draw_text(32, sh - 40, tr("LEFT/RIGHT slot   X backup   SQUARE delete   CIRCLE back",
                                  "ВЛЕВО/ВПРАВО слот   X бэкап   SQUARE удалить   CIRCLE назад"), COL_HINT, 1);
        present();
    }
}
static void settings_menu(void)
{
    int sel = 0;
    char value[96], shown[128];
    prev_btn[0] = prev_btn[1] = ~0u;
    for (;;) {
        sysUtilCheckCallback();
        if (want_exit) return;
        poll_pads();
        u32 p = pressed();
        if ((p & 1) && sel > 0) sel--;
        if ((p & 2) && sel < SETTINGS_ROWS - 1) sel++;
        if (p & (512 | 32 | 16 | 8)) return;
        if (p & 4) {
            if (sel == ROW_SAVE_MANAGER) { savestate_manager(); prev_btn[0] = prev_btn[1] = ~0u; continue; }
            if (sel == ROW_CARD_MANAGER) { card_manager(); prev_btn[0] = prev_btn[1] = ~0u; continue; }
        }
        int d = (p & 4) ? 1 : ((p & 4096) ? -1 : ((p & 8192) ? 1 : 0));
        if (d) settings_adjust(sel, d);

        clear_screen(COL_BG);
        fill_rect(0, 0, sw, 70, COL_HEADER);
        fill_rect(0, 70, sw, 3, COL_ACCENT);
        draw_text(32, 12, tr("SETTINGS", "НАСТРОЙКИ"), 0x00FFFFFF, 3);
        draw_text(32, 56, tr("DuckStation-style configuration", "Настройки эмулятора"), 0x0060A0C0, 1);

        int x = 80, y = 112, w = sw - 160, rh = 34;
        fill_rect(x - 18, y - 14, w + 36, rh * SETTINGS_ROWS + 28, COL_PANEL);
        fill_rect(x - 18, y - 14, 3, rh * SETTINGS_ROWS + 28, COL_ACCENT);
        for (int i = 0; i < SETTINGS_ROWS; i++) {
            int ry = y + i * rh;
            if (i == sel) fill_rect(x - 10, ry - 6, w + 20, rh - 2, COL_SEL_BG);
            settings_value(i, value, sizeof value);
            snprintf(shown, sizeof shown, "< %s >", value);
            draw_setting_row(x, ry, w, settings_label(i), shown, NULL);
        }
        draw_text(32, sh - 40, tr("UP/DOWN select   LEFT/RIGHT change   X open   CIRCLE back",
                                  "ВВЕРХ/ВНИЗ выбор   ВЛЕВО/ВПРАВО изменить   X открыть   CIRCLE назад"), COL_HINT, 1);
        present();
    }
}
static char stagemsg[200];
static int jit_state; /* 0 untested, 1 ok, -1 crashed previously */

static int in_game_menu(void)
{
    int sel = 0;
    char status[64] = "";
    static const char *items[][2] = {
        { "RESUME", "ПРОДОЛЖИТЬ" },
        { "SAVE STATE", "СОХРАНИТЬ" },
        { "LOAD STATE", "ЗАГРУЗИТЬ" },
        { "EXIT TO GAME MENU", "ВЫЙТИ В МЕНЮ" }
    };
    const int n = 4;

    prev_btn[0] = prev_btn[1] = ~0u;
    for (;;) {
        sysUtilCheckCallback();
        if (want_exit) return 1;
        poll_pads();
        u32 p = pressed();

        if (p & 1) sel = (sel + n - 1) % n;
        if (p & 2) sel = (sel + 1) % n;
        if (p & 4096 && ws_state_slot > 0) { ws_state_slot--; settings_save(); }
        if (p & 8192 && ws_state_slot < 9) { ws_state_slot++; settings_save(); }
        if (p & 512) return 0;
        if ((p & 32) && (pd[0].BTN_START || pd[1].BTN_START)) return 0;
        if (p & 4) {
            switch (sel) {
                case 0: return 0;
                case 1: {
                    savestates_select_slot(ws_state_slot);
                    int ok = SaveState();
                    if (ok) snprintf(status, sizeof status, tr("STATE SAVED (SLOT %d)", "СОСТОЯНИЕ СОХРАНЕНО (СЛОТ %d)"), ws_state_slot);
                    else snprintf(status, sizeof status, "%s", tr("SAVE FAILED", "ОШИБКА СОХРАНЕНИЯ"));
                    log_line(ok ? "quicksave ok" : "quicksave failed");
                    break;
                }
                case 2: {
                    savestates_select_slot(ws_state_slot);
                    int ok = LoadState();
                    if (ok && ws_rsx_on) ws_rsx_reset();
                    log_line(ok ? "quickload ok" : "quickload failed");
                    if (ok) {
                        audio_reset_ring();
                        toast_show(tr("STATE LOADED", "СОСТОЯНИЕ ЗАГРУЖЕНО"), 0x00FFE060);
                        return 0;
                    }
                    snprintf(status, sizeof status, "%s", tr("LOAD FAILED", "ОШИБКА ЗАГРУЗКИ"));
                    break;
                }
                case 3: return 1;
            }
        }

        fill_rect(0, 0, sw, sh, 0x00081018);
        {
            int pw = 560, ph = 360;
            int px = (sw - pw) / 2, py = (sh - ph) / 2;
            fill_rect(px, py, pw, ph, 0x00162030);
            fill_rect(px, py, 4, ph, 0x0040C0FF);
            draw_text(px + 28, py + 22, tr("PAUSED", "ПАУЗА"), 0x0040C0FF, 3);
            {
                char slotline[32];
                snprintf(slotline, sizeof slotline, "SLOT %d", ws_state_slot);
                draw_text_right(px + pw - 28, py + 22, slotline, 0x00FFE060, 3);
            }
            for (int i = 0; i < n; ++i) {
                int y = py + 96 + i * 46;
                if (i == sel) fill_rect(px + 20, y - 6, pw - 40, 40, 0x00304860);
                draw_text(px + 32, y, i == sel ? ">" : " ", 0x00FFE060, 3);
                draw_text(px + 64, y, items[i][ws_lang ? 1 : 0], i == sel ? 0x00FFE060 : 0x00E0E8F0, 3);
            }
            if (status[0]) draw_text(px + 28, py + ph - 62, status, 0x00FFE060, 2);
            draw_text(px + 28, py + ph - 30, tr("X select   LEFT/RIGHT slot   O back   SELECT+START back", "X выбор   ВЛЕВО/ВПРАВО слот   O назад   SELECT+START назад"), 0x0090A0A8, 1);
        }
        present();
        wait_prev_flip();
    }
}

static void menu(void)
{
    int sel = 0, top = 0;
    char line[2800];
    struct stat st;
    if (!stat(MARK, &st)) { jit_state = -1; unlink(MARK); }
    if (!stat(LRMARK, &st)) { lr_crashed = 1; unlink(LRMARK); log_line("previous Lightrec session did not exit cleanly"); }
    for (;;) {
        sysUtilCheckCallback();
        if (want_exit) return;
        poll_pads();
        u32 p = pressed();
        if ((p & 1) && sel > 0) sel--;
        if ((p & 2) && sel < ngames - 1) sel++;
        if (p & 64) sel = sel > 10 ? sel - 10 : 0;
        if (p & 128) sel = sel + 10 < ngames ? sel + 10 : (ngames ? ngames - 1 : 0);
        if (p & (8 | 4096)) {
            settings_menu();
            prev_btn[0] = prev_btn[1] = ~0u;
            continue;
        }
        if (p & 4 && ngames) {
            if (use_dynarec == 2) { FILE *lf = fopen(LRMARK, "w"); if (lf) fclose(lf); }
            if (use_dynarec && jit_state == 0) {
                log_line("dynarec selected without test: running stage 3");
                FILE *f = fopen(MARK, "w"); if (f) fclose(f);
                int r = ps3_jit_stage_test(3);
                unlink(MARK);
                if (r != 42) use_dynarec = 0;
                jit_state = 1;
                settings_save();
            }
            char local_path[1200];
            const char *gpath = games[sel];
            if (!strncmp(gpath, "USB:", 4)) {
                const char *base = strrchr(gpath, '/');
                base = base ? base + 1 : gpath + 4;
                snprintf(local_path, sizeof local_path, "/dev_hdd0/PSXISO/%s", base);
                clear_screen(0);
                draw_text(24, 24, tr("COPYING FROM USB...", "КОПИРОВАНИЕ С USB..."), COL_VALUE, 2);
                present();
                snprintf(line, sizeof line, "usb copy: %s -> %s", gpath + 4, local_path);
                log_line(line);
                int copy_ok = has_ext(base, ".cue") ? exfat_fs_copy_cue(gpath + 4, local_path)
                                                    : exfat_fs_copy_to(gpath + 4, local_path);
                if (!copy_ok) {
                    snprintf(line, sizeof line, "usb copy failed: %s", gpath + 4);
                    log_line(line);
                    in_game = 0;
                    continue;
                }
                free(games[sel]);
                games[sel] = strdup(local_path);
                gpath = games[sel];
            }
            struct retro_game_info gi = { gpath, NULL, 0, NULL };
            clear_screen(0); present();
            in_game = 1;
            int saved_hires = ws_hires; ws_rsx_on = 0;
            int rsx_scale = ws_res_pct;
            if (rsx_scale < 1) rsx_scale = 1;
            if (rsx_scale > 200) rsx_scale = 200;
            if (ws_rsx_pref && fx_ok && rx_init(rsx_scale)) { ws_rsx_on = 1; ws_hires = 0; ws_rsx_reset(); if (!rx_ok) ws_rsx_on = 0; }
            if (!ws_rsx_on) ws_hires = saved_hires;
            if (!retro_load_game(&gi)) {
                in_game = 0; unlink(LRMARK); ws_rsx_on = 0; ws_hires = saved_hires;
                snprintf(line, sizeof line, "load failed: %s", games[sel]); log_line(line);
                continue;
            }
            audio_reset_ring();
            /* run */
            u64 next_us = ws_now_us(); int late_run = 0; u64 tr_run = 0, tr_pres = 0;
            clear_pending = 1; in_game = 1; int frames = 0; unsigned vf = 0, rf = 0; time_t t0 = time(NULL);
            for (;;) {
                sysUtilCheckCallback();
                if (want_exit) break;
                if (rf < 3) { snprintf(line, sizeof line, "calling retro_run #%u", rf + 1); log_line(line); }
                u64 tr0 = sysGetSystemTime();
                unsigned long long pg0 = ws_prof[0] + ws_prof[1], ps0 = ws_prof[2], pc0 = ws_prof[5], pe0 = ws_prof[3];
                extern unsigned long long ws_chd_io, ws_hcx[4]; unsigned long long q_io = ws_chd_io, q_h0 = ws_hcx[0], q_h1 = ws_hcx[1], q_h2 = ws_hcx[2], q_h3 = ws_hcx[3];
                ws_spu_render_on = ws_rsx_on ? 1 : (ws_spu_pref && ws_spu_render_ready());
                ws_where = 1; retro_run(); ws_where = 2;
                {
                    u64 fu = ws_now_us();
                    if (!fps_t0_us) fps_t0_us = fu;
                    fps_frames++;
                    if (fu - fps_t0_us >= 1000000ULL) {
                        fps_value = (unsigned)((u64)fps_frames * 1000000ULL / (fu - fps_t0_us));
                        fps_t0_us = fu;
                        fps_frames = 0;
                    }
                }
                u64 trd = sysGetSystemTime() - tr0;
                tr_run += trd;
                { static unsigned o17, o20; if (trd > 17500) o17++; if (trd > 20000) o20++;
                  if (((rf + 1) % 600) == 0) { char ob[80]; snprintf(ob, sizeof ob, "slow runs this window: >17.5ms %u, >20ms %u", o17, o20); log_line(ob); o17 = o20 = 0; } }
                if (trd > 22000 && rf > 3 && ((rf % 600) != 0)) {
                    static unsigned nst; if (nst++ < 60) {
                        char sb[400]; double k = 1000.0 / 79800000.0;
                        snprintf(sb, sizeof sb, "stall: run %u took %.1f ms (exec %.1f gpu %.1f spu %.1f chd %.1f)", rf, trd / 1000.0, (ws_prof[3] - pe0) * k,
                                 (ws_prof[0] + ws_prof[1] - pg0) * k, (ws_prof[2] - ps0) * k, (ws_prof[5] - pc0) * k); { extern unsigned long long ws_chd_io, ws_hcx[4]; char ib[120]; snprintf(ib, sizeof ib, "  io %.1f lock %.1f dec %.1f n %u pf %.1f", (ws_chd_io - q_io) * k, (ws_hcx[0] - q_h0) * k, (ws_hcx[1] - q_h1) * k, (unsigned)(ws_hcx[3] - q_h3), (ws_hcx[2] - q_h2) * k); strcat(sb, ib); }
                        log_line(sb);
                    }
                }
                rf++; run_count = rf;
                if (rf <= 3 || (rf % 600) == 0) {
                    snprintf(line, sizeof line, "run: %u runs, %u video frames, %ld s, last %ux%u px0=%08x", rf, vf,
                             (long)(time(NULL) - t0), lw, lh, lpx);
                    log_line(line);
                    if (rf > 3) { char pb[2600]; ws_prof_str(pb, sizeof pb, 600);
                        snprintf(line, sizeof line, "%s | run=%.2fms present(total)=%.2fms/run", pb, tr_run / 600000.0, tr_pres / 600000.0);
                        log_line(line); tr_run = tr_pres = 0; }
                }
                ws_where = 3; if (frame_have) { u64 tp0 = sysGetSystemTime(); present(); tr_pres += sysGetSystemTime() - tp0; frame_have = 0; vf++; }
                ws_where = 4; poll_pads(); ws_where = 5;
                {
                    static u32 menu_prev;
                    u32 menu_now = (pd[0].BTN_SELECT && pd[0].BTN_START)
                                || (pd[1].BTN_SELECT && pd[1].BTN_START);
                    if (menu_now && !menu_prev) {
                        int action = in_game_menu();
                        prev_btn[0] = prev_btn[1] = ~0u;
                        if (action) break;
                    }
                    menu_prev = menu_now;
                }
                {
                    u64 now = ws_now_us();
                    u64 frame_us = (retro_get_region() == RETRO_REGION_PAL) ? 20000ULL : 16683ULL;
                    next_us += frame_us;
                    if (now < next_us) {
                        u64 sleep_us = next_us - now;
                        if (sleep_us > 1000000ULL) sleep_us = 1000000ULL;
                        ws_where = 6; ws_set_skip(0); usleep((unsigned)sleep_us); ws_where = 7; late_run = 0;
                    } else {
                        u64 late = now - next_us;
                        ws_set_skip(ws_fskip_auto && late > 2000);
                        if (late > 200000ULL) next_us = now;
                    }
                }
            }
            in_game = 0;
            retro_unload_game();
            ws_rsx_on = 0; ws_hires = saved_hires; ws_spu_render_on = 0;
            unlink(LRMARK);
            prev_btn[0] = prev_btn[1] = ~0u;
            if (want_exit) return;
            continue;
        }
        if (sel < 0) sel = 0;
        if (ngames && sel >= ngames) sel = ngames - 1;
        int list_rows = (sh - 46 - 124) / 34;
        if (list_rows < 3) list_rows = 3;
        if (list_rows > 18) list_rows = 18;
        if (sel < top) top = sel;
        if (sel >= top + list_rows) top = sel - list_rows + 1;
        if (top > ngames - list_rows) top = ngames > list_rows ? ngames - list_rows : 0;
        if (top < 0) top = 0;

        char v[96];
        clear_screen(COL_BG);
        fill_rect(0, 0, sw, 70, COL_HEADER);
        fill_rect(0, 70, sw, 3, COL_ACCENT);
        draw_text(32, 12, "DarkStation PS3", 0x00FFFFFF, 3);
        draw_text(32, 56, tr("PS1 CLASSICS  /  PLAYSTATION EMULATOR", "PS1 КЛАССИКА  /  ЭМУЛЯТОР PLAYSTATION"), 0x0060A0C0, 1);
        {
            char fb[32];
            int bw = 140, bh = 30, bx = sw - 32 - bw, by = 20;
            fill_rect(bx, by, bw, bh, 0x001A1710);
            fill_rect(bx, by, bw, 1, 0x005A4A20);
            fill_rect(bx, by + bh - 1, bw, 1, 0x005A4A20);
            fill_rect(bx, by, 1, bh, 0x005A4A20);
            fill_rect(bx + bw - 1, by, 1, bh, 0x005A4A20);
            if (fps_value) snprintf(fb, sizeof fb, "FPS %u", fps_value);
            else snprintf(fb, sizeof fb, "FPS --");
            draw_text(bx + 14, by + 8, fb, 0x00FFBE50, 1);
        }

        int left_x = 32, left_w = sw * 46 / 100;
        int right_x = left_x + left_w + 28, right_w = sw - right_x - 44;
        int top_y = 84, bottom_y = sh - 46;
        fill_rect(left_x - 12, top_y, left_w + 12, bottom_y - top_y - 12, COL_PANEL);
        fill_rect(right_x - 12, top_y, right_w + 12, bottom_y - top_y - 12, COL_PANEL);
        fill_rect(left_x - 12, top_y, 3, bottom_y - top_y - 12, COL_ACCENT);

        draw_text(left_x, 96, tr("SETTINGS", "НАСТРОЙКИ"), COL_ACCENT, 2);
        int sy = 124;
        for (int i = 0; i < 10; ++i) {
            fill_rect(left_x - 6, sy + i * 32 - 3, left_w + 6, 30, (i & 1) ? 0x00101A24 : 0x0014202C);
        }
        draw_setting_row(left_x, sy, left_w, tr("CPU", "CPU"), use_dynarec == 2 ? "Lightrec" : use_dynarec ? tr("Dynarec", "Динарек") : tr("Interpreter", "Интерпретатор"), NULL);
        draw_setting_row(left_x, sy + 32, left_w, tr("Frameskip", "Пропуск кадров"), ws_fskip_auto ? tr("Auto", "Авто") : tr("Off", "Выкл"), NULL);
        draw_setting_row(left_x, sy + 64, left_w, tr("Picture", "Картинка"), ws_sharp ? tr("Sharp", "Резкая") : tr("Smooth", "Гладкая"), NULL);
        draw_setting_row(left_x, sy + 96, left_w, tr("Controller", "Контроллер"), ws_analog ? "DualShock" : tr("Digital", "Цифровой"), NULL);
        snprintf(v, sizeof v, "%d%%", ws_clock_pct);
        draw_setting_row(left_x, sy + 128, left_w, tr("CPU clock", "Частота CPU"), v, NULL);
        snprintf(v, sizeof v, "%d%%", ws_res_pct);
        draw_setting_row(left_x, sy + 160, left_w, tr("Resolution", "Разрешение"), v, NULL);
        draw_setting_row(left_x, sy + 192, left_w, "FXAA", !ws_fxaa ? tr("Off", "Выкл") : ws_fxaa == 1 ? "2x" : ws_fxaa == 2 ? "4x" : ws_fxaa == 3 ? "8x" : "16x", NULL);
        draw_setting_row(left_x, sy + 224, left_w, tr("SPU renderer", "SPU-рендер"), ws_spu_pref ? tr("On", "Вкл") : tr("Off", "Выкл"), NULL);
        draw_setting_row(left_x, sy + 256, left_w, tr("Turbo CD", "Турбо CD"), cd_turbo_v[cd_turbo_idx] == 1 ? tr("Off", "Выкл") : cd_turbo_idx == 1 ? "2x" : cd_turbo_idx == 2 ? "4x" : "8x", NULL);
        draw_setting_row(left_x, sy + 288, left_w, "GPU", ws_rsx_pref ? "RSX" : tr("Software", "Программный"), NULL);

        int wy = sy + 328;
        draw_text(left_x, wy, tr("LEFT/TRIANGLE: SETTINGS", "ВЛЕВО/TRIANGLE: НАСТРОЙКИ"), COL_ACCENT, 1); wy += 22;
        draw_text(left_x, wy, tr("PAUSE MENU: SELECT+START", "ПАУЗА: SELECT+START"), COL_HINT, 1); wy += 22;
        if (CdromId[0]) {
            snprintf(v, sizeof v, "%s: %s.st0", tr("SAVESTATE", "СЕЙВСТЕЙТ"), CdromId);
            draw_text(left_x, wy, v, COL_VALUE, 1); wy += 22;
        }
        if (jit_state == -1) { draw_text(left_x, wy, tr("JIT crashed last time - disabled", "JIT падал в прошлый раз - отключён"), COL_WARN, 2); wy += 30; }
        if (lr_crashed && use_dynarec != 2) draw_text(left_x, wy, tr("Lightrec did not exit cleanly", "Lightrec завершился с ошибкой"), COL_WARN, 2);

        snprintf(v, sizeof v, "%s  (%d)", tr("GAMES", "ИГРЫ"), ngames);
        draw_text(right_x, 96, v, COL_ACCENT, 2);
        if (ngames > list_rows && top + list_rows < ngames) {
            snprintf(v, sizeof v, "%d-%d / %d", top + 1, top + list_rows, ngames);
            draw_text_right(right_x + right_w, 100, v, COL_KEY, 1);
        } else if (ngames) {
            snprintf(v, sizeof v, "%d / %d", ngames, ngames);
            draw_text_right(right_x + right_w, 100, v, COL_KEY, 1);
        }

        int ly = 126;
        if (!ngames) {
            draw_text(right_x, ly + 8, tr("No games found.", "Игры не найдены."), COL_TEXT, 2);
            draw_text(right_x, ly + 44, tr("Put .cue/.bin, .chd, .iso or .pbp in:", "Положите .cue/.bin, .chd, .iso или .pbp в:"), COL_HINT, 1);
            draw_text(right_x, ly + 62, BASE "/roms", COL_VALUE, 1);
            draw_text(right_x, ly + 80, tr("or /dev_hdd0/PSXISO", "или /dev_hdd0/PSXISO"), COL_VALUE, 1);
            draw_text(right_x, ly + 112, tr("BIOS (optional):", "BIOS (необязательно):"), COL_HINT, 1);
            draw_text(right_x, ly + 130, BASE "/system/scph5501.bin", COL_VALUE, 1);
        }
        for (int i = top; i < ngames && i < top + list_rows; i++) {
            const char *n = strrchr(games[i], '/'); n = n ? n + 1 : games[i];
            int ry = ly + (i - top) * 34;
            if (i == sel) {
                fill_rect(right_x - 8, ry - 4, right_w + 16, 30, COL_SEL_BG);
                fill_rect(right_x - 8, ry - 4, 3, 30, COL_ACCENT);
            }
            snprintf(v, sizeof v, "%02d", i + 1);
            draw_text(right_x, ry, v, i == sel ? COL_SEL_TXT : COL_KEY, 2);
            draw_text_ellipsis(right_x + 48, ry, n, i == sel ? COL_SEL_TXT : COL_TEXT, 2, right_w - 56);
        }
        if (ngames > list_rows) {
            int track_h = list_rows * 34 - 8;
            fill_rect(sw - 20, ly, 4, track_h, 0x00202A36);
            int thumb_h = track_h * list_rows / ngames;
            if (thumb_h < 24) thumb_h = 24;
            int span = ngames - list_rows;
            int thumb_y = ly + (span > 0 ? (track_h - thumb_h) * top / span : 0);
            fill_rect(sw - 20, thumb_y, 4, thumb_h, COL_ACCENT);
        }

        if (stagemsg[0]) draw_text(32, sh - 90, stagemsg, COL_WARN, 2);
        fill_rect(0, sh - 46, sw, 46, COL_HEADER);
        fill_rect(0, sh - 46, sw, 2, COL_ACCENT);
        draw_text(24, sh - 31, tr("Up/Down Select   X Start   Left/Triangle Settings   Circle Back   PS Quit",
                                  "Вверх/Вниз выбор   X запуск   Влево/Triangle настройки   Circle назад   PS выход"), COL_HINT, 1);
        draw_text(24, sh - 16, tr("IN-GAME: SELECT+START - pause menu (save/load/exit)   PS Quit",
                                  "В ИГРЕ: SELECT+START - пауза (сохранить/загрузить/выход)   PS выход"), COL_KEY, 1);
        present();
    }
}

int main(int argc, char **argv)
{
    mkdir(BASE "/saves", 0777); mkdir(BASE "/system", 0777); mkdir(BASE "/roms", 0777);
    mkdir(BASE "/savestates", 0777);
    mkdir("/dev_hdd0/PSXISO", 0777);
    mkdir("/dev_hdd0/tmp", 0777);
    exfat_probe();
    log_line("DarkStation PS3 standalone app start, build " __DATE__ " " __TIME__);
    settings_load();
    sysUtilRegisterCallback(SYSUTIL_EVENT_SLOT0, sysutil_cb, NULL);
    if (!video_init()) { log_line("video init failed"); return 1; }
    hw_init();
    fx_init();
    { char hl[80]; snprintf(hl, sizeof hl, "video: hardware scaler %s", hw_ok ? "on" : "OFF (cpu fallback)"); log_line(hl); }
    { extern int ws_spu_init(int); extern void ws_spu_selftest(void);
      if (ws_spu_init(5)) { ws_spu_selftest(); { extern int ws_spu_render_init(void); ws_spu_render_init(); } } }
    ioPadInit(MAX_PORT_NUM);
    audio_start();
    { sys_ppu_thread_t wt; sysThreadCreate(&wt, watchdog, NULL, 1500, 0x4000, THREAD_JOINABLE, (char *)"ws_watch"); }
    retro_set_environment(env_cb);
    retro_set_video_refresh(video_cb);
    retro_set_audio_sample(audio_one);
    retro_set_audio_sample_batch(audio_batch);
    retro_set_input_poll(in_poll);
    retro_set_input_state(in_state);
    retro_init();
    scan_all();
    log_line("entering menu");
    menu();
    settings_save();
    aquit = 1;
    ioPadEnd();
    return 0;
}















