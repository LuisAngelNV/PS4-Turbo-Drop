#include "display.h"
#include "qrcode.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#ifdef __ORBIS__
#include <orbis/libkernel.h>
#endif

#ifdef HAVE_SDL2
#include <SDL2/SDL.h>
static SDL_Window *g_win = NULL;
static SDL_Renderer *g_ren = NULL;
#endif

void ps4_display_notify(const char *message) {
#ifdef __ORBIS__
    if (!message) return;
    OrbisNotificationRequest req;
    memset(&req, 0, sizeof(req));
    req.type = NotificationRequest;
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

#ifdef HAVE_SDL2
typedef struct {
    char ch;
    uint8_t cols[5]; /* 5 columns, 7 rows (bit 0 = top, bit 6 = bottom) */
} Glyph5x7;

static const Glyph5x7 FONT_5X7[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00}},
    {'.', {0x00, 0x60, 0x60, 0x00, 0x00}},
    {',', {0x00, 0x80, 0x60, 0x00, 0x00}},
    {':', {0x00, 0x36, 0x36, 0x00, 0x00}},
    {'/', {0x20, 0x10, 0x08, 0x04, 0x02}},
    {'-', {0x08, 0x08, 0x08, 0x08, 0x08}},
    {'_', {0x40, 0x40, 0x40, 0x40, 0x40}},
    {'(', {0x00, 0x1C, 0x22, 0x41, 0x00}},
    {')', {0x00, 0x41, 0x22, 0x1C, 0x00}},
    {'%', {0x23, 0x13, 0x08, 0x64, 0x62}},
    {'!', {0x00, 0x00, 0x5F, 0x00, 0x00}},
    {'+', {0x08, 0x08, 0x3E, 0x08, 0x08}},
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

static void draw_text(int x, int y, int scale, const char *text, Uint8 r, Uint8 g, Uint8 b) {
    if (!g_ren || !text) return;
    SDL_SetRenderDrawColor(g_ren, r, g, b, 255);
    int cx = x;
    for (size_t i = 0; text[i] != '\0'; i++) {
        const uint8_t *cols = find_glyph(text[i]);
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if ((cols[col] >> row) & 1U) {
                    SDL_Rect px = {cx + col * scale, y + row * scale, scale, scale};
                    SDL_RenderFillRect(g_ren, &px);
                }
            }
        }
        cx += 6 * scale;
    }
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

int ps4_display_init(void) {
#ifdef HAVE_SDL2
    if (SDL_Init(SDL_INIT_VIDEO) != 0) return -1;
    g_win = SDL_CreateWindow("PS4 TurboDrop", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720, 0);
    if (!g_win) return -1;
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
    return g_ren ? 0 : -1;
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
#ifdef HAVE_SDL2
    if (!g_ren) return;

    SDL_SetRenderDrawColor(g_ren, 11, 16, 32, 255);
    SDL_RenderClear(g_ren);

    SDL_Rect card = {60, 50, 1160, 620};
    SDL_SetRenderDrawColor(g_ren, 19, 27, 49, 255);
    SDL_RenderFillRect(g_ren, &card);

    SDL_Rect bar = {60, 50, 1160, 8};
    SDL_SetRenderDrawColor(g_ren, 0, 194, 255, 255);
    SDL_RenderFillRect(g_ren, &bar);

    draw_text(100, 95, 5, "PS4 TURBODROP", 238, 243, 255);
    draw_text(100, 155, 3, "ABRE ESTA URL EN TU PC O CELULAR:", 147, 164, 204);
    draw_text(100, 205, 4, url ? url : "HTTP://0.0.0.0:8080", 0, 194, 255);

    draw_text(
        100, 280, 3,
        sandbox_escaped ? "ACCESO: COMPLETO /DATA Y USB" : "ACCESO: SANDBOX LIMITADO",
        sandbox_escaped ? 30 : 245,
        sandbox_escaped ? 201 : 166,
        sandbox_escaped ? 129 : 35
    );

    char rx_s[64], tx_s[64], line1[128], line2[128];
    fmt_bytes_c(rx_bytes, rx_s, sizeof(rx_s));
    fmt_bytes_c(tx_bytes, tx_s, sizeof(tx_s));
    snprintf(line1, sizeof(line1), "RECIBIDO: %s   ENVIADO: %s", rx_s, tx_s);
    snprintf(line2, sizeof(line2), "ULTIMA VELOCIDAD: %.2f MB/S", last_mbps);

    draw_text(100, 355, 3, line1, 238, 243, 255);
    draw_text(100, 405, 3, line2, 0, 194, 255);
    if (last_event && last_event[0]) {
        draw_text(100, 460, 2, last_event, 147, 164, 204);
    }

    draw_text(100, 595, 3, "PULSA CIRCULO O OPTIONS PARA SALIR", 147, 164, 204);

    /* Render QR Code on right side */
    uint8_t qr[QR_V3_SIZE][QR_V3_SIZE];
    if (url && qr_encode_v3(url, qr) == 0) {
        int cell = 10;
        int quiet = 2;
        int box = (QR_V3_SIZE + quiet * 2) * cell;
        int qx = 1170 - box;
        int qy = 150;
        SDL_Rect bg = {qx, qy, box, box};
        SDL_SetRenderDrawColor(g_ren, 255, 255, 255, 255);
        SDL_RenderFillRect(g_ren, &bg);
        SDL_SetRenderDrawColor(g_ren, 11, 16, 32, 255);
        for (int r = 0; r < QR_V3_SIZE; r++) {
            for (int c = 0; c < QR_V3_SIZE; c++) {
                if (qr[r][c]) {
                    SDL_Rect m = {qx + (c + quiet) * cell, qy + (r + quiet) * cell, cell, cell};
                    SDL_RenderFillRect(g_ren, &m);
                }
            }
        }
        draw_text(qx + 25, qy + box + 18, 2, "ESCANEA CON TU CELULAR", 147, 164, 204);
    }

    SDL_RenderPresent(g_ren);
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
#ifdef HAVE_SDL2
    if (g_ren) { SDL_DestroyRenderer(g_ren); g_ren = NULL; }
    if (g_win) { SDL_DestroyWindow(g_win); g_win = NULL; }
    SDL_Quit();
#endif
}
