#include "display.h"
#include "qrcode.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __ORBIS__
#include <orbis/libkernel.h>

#define DISP_W 1280
#define DISP_H 720
#define DISP_BUF_COUNT 2
#define DISP_BUF_BYTES ((size_t)DISP_W * (size_t)DISP_H * 4u)
#define DISP_ALIGNED_BYTES (((DISP_BUF_BYTES + 0x1FFFFFu) & ~0x1FFFFFu))

typedef struct {
    uint32_t pixelFormat;
    uint32_t tilingMode;
    uint32_t aspectRatio;
    uint32_t width;
    uint32_t height;
    uint32_t pitchInPixel;
    uint32_t option;
    uint32_t reserved0;
    uint64_t reserved1;
} VideoOutAttr;

typedef int (*fn_hide_splash_t)(void);
typedef int (*fn_vout_open_t)(int userId, int busType, int index, const void *param);
typedef int (*fn_vout_close_t)(int handle);
typedef void (*fn_vout_set_attr_t)(
    VideoOutAttr *attr,
    uint32_t pixelFormat,
    uint32_t tilingMode,
    uint32_t aspectRatio,
    uint32_t width,
    uint32_t height,
    uint32_t pitchInPixel
);
typedef int (*fn_vout_reg_buf_t)(int handle, int startIndex, void *const *addresses, int numBuffers, const VideoOutAttr *attr);
typedef int (*fn_vout_submit_flip_t)(int handle, int bufferIndex, int flipMode, int64_t flipArg);
typedef int (*fn_vout_set_flip_rate_t)(int handle, int rate);

static int g_vout_handle = -1;
static void *g_fb_addrs[DISP_BUF_COUNT] = {NULL, NULL};
static int g_cur_fb = 0;
static fn_vout_close_t g_fn_close = NULL;
static fn_vout_submit_flip_t g_fn_flip = NULL;

static inline uint32_t argb(uint8_t r, uint8_t g, uint8_t b) {
    return (0xFFu << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void flush_fb_cache(const void *buf, size_t len) {
    const char *p = (const char *)buf;
    __asm__ volatile("sfence" ::: "memory");
    for (size_t off = 0; off < len; off += 64) {
        __asm__ volatile("clflush (%0)" :: "r"(p + off) : "memory");
    }
    __asm__ volatile("sfence" ::: "memory");
}

typedef struct {
    char ch;
    uint8_t cols[5];
} Glyph5x7;

static const Glyph5x7 FONT_5X7[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00}},
    {'.', {0x00, 0x60, 0x60, 0x00, 0x00}},
    {',', {0x00, 0x40, 0x30, 0x00, 0x00}},
    {':', {0x00, 0x36, 0x36, 0x00, 0x00}},
    {'/', {0x20, 0x10, 0x08, 0x04, 0x02}},
    {'-', {0x08, 0x08, 0x08, 0x08, 0x08}},
    {'_', {0x40, 0x40, 0x40, 0x40, 0x40}},
    {'(', {0x00, 0x1C, 0x22, 0x41, 0x00}},
    {')', {0x00, 0x41, 0x22, 0x1C, 0x00}},
    {'[', {0x00, 0x7F, 0x41, 0x41, 0x00}},
    {']', {0x00, 0x41, 0x41, 0x7F, 0x00}},
    {'%', {0x23, 0x13, 0x08, 0x64, 0x62}},
    {'!', {0x00, 0x00, 0x5F, 0x00, 0x00}},
    {'+', {0x08, 0x08, 0x3E, 0x08, 0x08}},
    {'=', {0x14, 0x14, 0x14, 0x14, 0x14}},
    {'0', {0x3E, 0x51, 0x49, 0x45, 0x3E}},
    {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}},
    {'2', {0x42, 0x61, 0x51, 0x49, 0x46}},
    {'3', {0x21, 0x41, 0x45, 0x4B, 0x31}},
    {'4', {0x18, 0x14, 0x12, 0x7F, 0x10}},
    {'5', {0x27, 0x45, 0x45, 0x45, 0x39}},
    {'6', {0x3C, 0x4A, 0x49, 0x49, 0x30}},
    {'7', {0x01, 0x71, 0x09, 0x05, 0x03}},
    {'8', {0x36, 0x49, 0x49, 0x49, 0x36}},
    {'9', {0x06, 0x49, 0x49, 0x29, 0x1E}},
    {'A', {0x7E, 0x11, 0x11, 0x11, 0x7E}},
    {'B', {0x7F, 0x49, 0x49, 0x49, 0x36}},
    {'C', {0x3E, 0x41, 0x41, 0x41, 0x22}},
    {'D', {0x7F, 0x41, 0x41, 0x22, 0x1C}},
    {'E', {0x7F, 0x49, 0x49, 0x49, 0x41}},
    {'F', {0x7F, 0x09, 0x09, 0x09, 0x01}},
    {'G', {0x3E, 0x41, 0x49, 0x49, 0x7A}},
    {'H', {0x7F, 0x08, 0x08, 0x08, 0x7F}},
    {'I', {0x00, 0x41, 0x7F, 0x41, 0x00}},
    {'J', {0x20, 0x40, 0x41, 0x3F, 0x01}},
    {'K', {0x7F, 0x08, 0x14, 0x22, 0x41}},
    {'L', {0x7F, 0x40, 0x40, 0x40, 0x40}},
    {'M', {0x7F, 0x02, 0x0C, 0x02, 0x7F}},
    {'N', {0x7F, 0x04, 0x08, 0x10, 0x7F}},
    {'O', {0x3E, 0x41, 0x41, 0x41, 0x3E}},
    {'P', {0x7F, 0x09, 0x09, 0x09, 0x06}},
    {'Q', {0x3E, 0x41, 0x51, 0x21, 0x5E}},
    {'R', {0x7F, 0x09, 0x19, 0x29, 0x46}},
    {'S', {0x46, 0x49, 0x49, 0x49, 0x31}},
    {'T', {0x01, 0x01, 0x7F, 0x01, 0x01}},
    {'U', {0x3F, 0x40, 0x40, 0x40, 0x3F}},
    {'V', {0x1F, 0x20, 0x40, 0x20, 0x1F}},
    {'W', {0x3F, 0x40, 0x38, 0x40, 0x3F}},
    {'X', {0x63, 0x14, 0x08, 0x14, 0x63}},
    {'Y', {0x07, 0x08, 0x70, 0x08, 0x07}},
    {'Z', {0x61, 0x51, 0x49, 0x45, 0x43}},
};

static const uint8_t *find_glyph(char c) {
    char up = (char)toupper((unsigned char)c);
    for (size_t i = 0; i < sizeof(FONT_5X7) / sizeof(FONT_5X7[0]); i++) {
        if (FONT_5X7[i].ch == up) return FONT_5X7[i].cols;
    }
    return FONT_5X7[0].cols;
}

static void fill_rect(uint32_t *fb, int x, int y, int w, int h, uint32_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > DISP_W) w = DISP_W - x;
    if (y + h > DISP_H) h = DISP_H - y;
    if (w <= 0 || h <= 0) return;
    for (int row = 0; row < h; row++) {
        uint32_t *dst = fb + (size_t)(y + row) * DISP_W + x;
        for (int c = 0; c < w; c++) dst[c] = col;
    }
}

static void draw_text_clipped(uint32_t *fb, int x, int y, int scale, const char *text, uint32_t col, int max_x) {
    if (!text) return;
    int cx = x;
    int limit = max_x - (6 * scale);
    for (size_t i = 0; text[i] != '\0'; i++) {
        if (cx > limit) break;
        const uint8_t *cols = find_glyph(text[i]);
        for (int col_i = 0; col_i < 5; col_i++) {
            for (int row_i = 0; row_i < 7; row_i++) {
                if ((cols[col_i] >> row_i) & 1U) {
                    fill_rect(fb, cx + col_i * scale, y + row_i * scale, scale, scale, col);
                }
            }
        }
        cx += 6 * scale;
    }
}

static void draw_text(uint32_t *fb, int x, int y, int scale, const char *text, uint32_t col) {
    draw_text_clipped(fb, x, y, scale, text, col, DISP_W - 40);
}

static void fmt_bytes_c(uint64_t b, char *out, size_t sz) {
    double v = (double)b;
    const char *u = "B";
    if (v >= 1024.0) { v /= 1024.0; u = "KB"; }
    if (v >= 1024.0) { v /= 1024.0; u = "MB"; }
    if (v >= 1024.0) { v /= 1024.0; u = "GB"; }
    snprintf(out, sz, "%.2f %s", v, u);
}
#endif

void ps4_display_notify(const char *message) {
#ifdef __ORBIS__
    if (!message) return;
    OrbisNotificationRequest req;
    memset(&req, 0, sizeof(req));
    req.unk3 = 0;
    req.useIconImageUri = 1;
    req.targetId = -1;
    snprintf(req.iconUri, sizeof(req.iconUri), "cxml://psnotification/tex_icon_system");
    snprintf(req.message, sizeof(req.message), "%s", message);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
#else
    printf("[NOTIFY] %s\n", message ? message : "");
#endif
}

#ifdef __ORBIS__
static int load_ps4_module(const char *name) {
    char p1[128], p2[128], p3[128];
    snprintf(p1, sizeof(p1), "%s", name);
    snprintf(p2, sizeof(p2), "/common/lib/%s", name);
    snprintf(p3, sizeof(p3), "/system/common/lib/%s", name);
    const char *cands[3] = {p1, p2, p3};
    for (int i = 0; i < 3; i++) {
        int m = sceKernelLoadStartModule(cands[i], 0, NULL, 0, NULL, NULL);
        if (m >= 0) return m;
    }
    return -1;
}
#endif

int ps4_display_init(void) {
#ifdef __ORBIS__
    int sys_mod = load_ps4_module("libSceSystemService.sprx");
    if (sys_mod >= 0) {
        fn_hide_splash_t fn_hide = NULL;
        if (sceKernelDlsym(sys_mod, "sceSystemServiceHideSplashScreen", (void **)&fn_hide) == 0 && fn_hide) {
            fn_hide();
        }
    }

    int vout_mod = load_ps4_module("libSceVideoOut.sprx");
    if (vout_mod < 0) return -1;

    fn_vout_open_t fn_open = NULL;
    fn_vout_set_attr_t fn_set_attr = NULL;
    fn_vout_reg_buf_t fn_reg_buf = NULL;
    fn_vout_set_flip_rate_t fn_flip_rate = NULL;

    if (sceKernelDlsym(vout_mod, "sceVideoOutOpen", (void **)&fn_open) != 0 || !fn_open) return -1;
    if (sceKernelDlsym(vout_mod, "sceVideoOutSetBufferAttribute", (void **)&fn_set_attr) != 0 || !fn_set_attr) return -1;
    if (sceKernelDlsym(vout_mod, "sceVideoOutRegisterBuffers", (void **)&fn_reg_buf) != 0 || !fn_reg_buf) return -1;
    if (sceKernelDlsym(vout_mod, "sceVideoOutSubmitFlip", (void **)&g_fn_flip) != 0 || !g_fn_flip) return -1;
    sceKernelDlsym(vout_mod, "sceVideoOutClose", (void **)&g_fn_close);
    sceKernelDlsym(vout_mod, "sceVideoOutSetFlipRate", (void **)&fn_flip_rate);

    g_vout_handle = fn_open(0xFF, 0, 0, NULL);
    if (g_vout_handle < 0) return -1;
    if (fn_flip_rate) fn_flip_rate(g_vout_handle, 0);

#ifdef ORBIS_KERNEL_MAIN_DMEM_SIZE
    off_t search_end = ORBIS_KERNEL_MAIN_DMEM_SIZE;
#else
    off_t search_end = 0x200000000LL;
#endif

    size_t total_mem = DISP_ALIGNED_BYTES * DISP_BUF_COUNT;
    off_t phys = 0;
    if (sceKernelAllocateDirectMemory(0, search_end, total_mem, 0x200000, 0 /* WB_ONION */, &phys) < 0) {
        return -1;
    }

    void *base_vaddr = NULL;
    if (sceKernelMapDirectMemory(&base_vaddr, total_mem, 0x33 /* CPU_RW | GPU_RW */, 0, phys, 0x200000) < 0 || !base_vaddr) {
        return -1;
    }

    for (int i = 0; i < DISP_BUF_COUNT; i++) {
        g_fb_addrs[i] = (unsigned char *)base_vaddr + (size_t)i * DISP_ALIGNED_BYTES;
        memset(g_fb_addrs[i], 0, DISP_BUF_BYTES);
    }

    VideoOutAttr attr;
    memset(&attr, 0, sizeof(attr));
    /* pixelFormat=0x80000000 (B8G8R8A8_SRGB), tilingMode=1 (LINEAR), aspectRatio=0 (16:9) */
    fn_set_attr(&attr, 0x80000000u, 1u, 0u, DISP_W, DISP_H, DISP_W);
    if (fn_reg_buf(g_vout_handle, 0, g_fb_addrs, DISP_BUF_COUNT, &attr) < 0) {
        fn_set_attr(&attr, 0x80000000u, 0u, 0u, DISP_W, DISP_H, DISP_W);
        if (fn_reg_buf(g_vout_handle, 0, g_fb_addrs, DISP_BUF_COUNT, &attr) < 0) {
            return -1;
        }
    }
    return 0;
#else
    return 0;
#endif
}

void ps4_display_render(
    const char *url,
    int sandbox_escaped,
    uint64_t rx_bytes,
    uint64_t tx_bytes,
    double last_mbps,
    const char *last_event
) {
#ifdef __ORBIS__
    if (g_vout_handle < 0 || !g_fn_flip || !g_fb_addrs[g_cur_fb]) return;

    static char prev_url[128] = {0};
    static int prev_sb = -1;
    static uint64_t prev_rx = (uint64_t)-1;
    static uint64_t prev_tx = (uint64_t)-1;
    static char prev_evt[128] = {0};
    const char *u_str = url ? url : "";
    const char *e_str = last_event ? last_event : "";
    if (strcmp(prev_url, u_str) == 0 && prev_sb == sandbox_escaped &&
        prev_rx == rx_bytes && prev_tx == tx_bytes && strcmp(prev_evt, e_str) == 0) {
        return;
    }
    snprintf(prev_url, sizeof(prev_url), "%s", u_str);
    prev_sb = sandbox_escaped;
    prev_rx = rx_bytes;
    prev_tx = tx_bytes;
    snprintf(prev_evt, sizeof(prev_evt), "%s", e_str);

    uint32_t *fb = (uint32_t *)g_fb_addrs[g_cur_fb];
    uint32_t bg = argb(11, 16, 32);
    uint32_t card = argb(19, 27, 49);
    uint32_t border = argb(42, 57, 100);
    uint32_t cyan = argb(0, 194, 255);
    uint32_t white = argb(238, 243, 255);
    uint32_t muted = argb(147, 164, 204);
    uint32_t ok_col = argb(30, 201, 129);
    uint32_t warn_col = argb(245, 166, 35);

    fill_rect(fb, 0, 0, DISP_W, DISP_H, bg);
    fill_rect(fb, 56, 46, 1168, 628, border);
    fill_rect(fb, 60, 50, 1160, 620, card);
    fill_rect(fb, 60, 50, 1160, 8, cyan);

    draw_text(fb, 100, 95, 5, "PS4 TURBODROP", white);
    draw_text(fb, 100, 155, 3, "ABRE ESTA URL EN TU PC O CELULAR:", muted);
    draw_text(fb, 100, 205, 4, url ? url : "HTTP://0.0.0.0:8080", cyan);

    draw_text(
        fb, 100, 280, 3,
        sandbox_escaped ? "ACCESO: COMPLETO (/DATA Y USB)" : "SANDBOX - PULSA TRIANGULO PARA /DATA",
        sandbox_escaped ? ok_col : warn_col
    );

    char rx_s[64], tx_s[64], line1[128], line2[128];
    fmt_bytes_c(rx_bytes, rx_s, sizeof(rx_s));
    fmt_bytes_c(tx_bytes, tx_s, sizeof(tx_s));
    snprintf(line1, sizeof(line1), "RECIBIDO: %s   ENVIADO: %s", rx_s, tx_s);
    snprintf(line2, sizeof(line2), "ULTIMA VELOCIDAD: %.2f MB/S", last_mbps);

    draw_text(fb, 100, 355, 3, line1, white);
    draw_text(fb, 100, 405, 3, line2, cyan);
    if (last_event && last_event[0]) {
        draw_text_clipped(fb, 100, 530, 2, last_event, muted, 1185);
    }

    draw_text(fb, 100, 595, 3, "PULSA CIRCULO O OPTIONS PARA SALIR", muted);

    uint8_t qr[QR_V3_SIZE][QR_V3_SIZE];
    if (url && qr_encode_v3(url, qr) == 0) {
        int cell = 10;
        int quiet = 2;
        int box = (QR_V3_SIZE + quiet * 2) * cell;
        int qx = 1170 - box;
        int qy = 145;
        fill_rect(fb, qx, qy, box, box, argb(255, 255, 255));
        for (int r = 0; r < QR_V3_SIZE; r++) {
            for (int c = 0; c < QR_V3_SIZE; c++) {
                if (qr[r][c]) {
                    fill_rect(fb, qx + (c + quiet) * cell, qy + (r + quiet) * cell, cell, cell, bg);
                }
            }
        }
        draw_text(fb, qx + 25, qy + box + 18, 2, "ESCANEA CON TU CELULAR", muted);
    }

    flush_fb_cache(fb, DISP_BUF_BYTES);
    g_fn_flip(g_vout_handle, g_cur_fb, 1, 0);
    g_cur_fb = (g_cur_fb + 1) % DISP_BUF_COUNT;
#else
    (void)url;
    (void)sandbox_escaped;
    (void)rx_bytes;
    (void)tx_bytes;
    (void)last_mbps;
    (void)last_event;
#endif
}

void ps4_display_shutdown(void) {
#ifdef __ORBIS__
    if (g_vout_handle >= 0 && g_fn_close) {
        usleep(50000);
        g_fn_close(g_vout_handle);
        g_vout_handle = -1;
    }
#endif
}
