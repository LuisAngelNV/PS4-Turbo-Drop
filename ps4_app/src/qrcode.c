#include "qrcode.h"

#include <string.h>

#define QR_DATA_CW 55
#define QR_ECC_CW  15
#define QR_TOTAL_CW (QR_DATA_CW + QR_ECC_CW)

static uint8_t gf_mul(uint8_t x, uint8_t y) {
    uint8_t r = 0;
    for (int i = 0; i < 8; i++) {
        if (y & 1) r ^= x;
        uint8_t hi = x & 0x80;
        x <<= 1;
        if (hi) x ^= 0x1D; /* primitive poly 0x11D */
        y >>= 1;
    }
    return r;
}

static void rs_compute_ecc(const uint8_t *data, size_t data_len, uint8_t *ecc, size_t ecc_len) {
    uint8_t gen[QR_ECC_CW];
    memset(gen, 0, ecc_len);
    gen[ecc_len - 1] = 1;

    uint8_t root = 1;
    for (size_t i = 0; i < ecc_len; i++) {
        for (size_t j = 0; j < ecc_len; j++) {
            gen[j] = gf_mul(gen[j], root);
            if (j + 1 < ecc_len) gen[j] ^= gen[j + 1];
        }
        root = gf_mul(root, 2);
    }

    memset(ecc, 0, ecc_len);
    for (size_t i = 0; i < data_len; i++) {
        uint8_t factor = data[i] ^ ecc[0];
        memmove(ecc, ecc + 1, ecc_len - 1);
        ecc[ecc_len - 1] = 0;
        for (size_t j = 0; j < ecc_len; j++) {
            ecc[j] ^= gf_mul(gen[j], factor);
        }
    }
}

static void set_finder(uint8_t mod[QR_V3_SIZE][QR_V3_SIZE], uint8_t is_func[QR_V3_SIZE][QR_V3_SIZE], int r0, int c0) {
    for (int dr = -1; dr <= 7; dr++) {
        for (int dc = -1; dc <= 7; dc++) {
            int r = r0 + dr;
            int c = c0 + dc;
            if (r < 0 || r >= QR_V3_SIZE || c < 0 || c >= QR_V3_SIZE) continue;
            int dark = 0;
            if (dr >= 0 && dr <= 6 && dc >= 0 && dc <= 6) {
                int dist = dr < 3 ? 3 - dr : dr - 3;
                int dcol = dc < 3 ? 3 - dc : dc - 3;
                int m = dist > dcol ? dist : dcol;
                dark = (m == 0 || m == 1 || m == 3);
            }
            mod[r][c] = (uint8_t)dark;
            is_func[r][c] = 1;
        }
    }
}

static void set_alignment(uint8_t mod[QR_V3_SIZE][QR_V3_SIZE], uint8_t is_func[QR_V3_SIZE][QR_V3_SIZE], int r0, int c0) {
    for (int dr = -2; dr <= 2; dr++) {
        for (int dc = -2; dc <= 2; dc++) {
            int m = (dr < 0 ? -dr : dr);
            int n = (dc < 0 ? -dc : dc);
            int d = m > n ? m : n;
            mod[r0 + dr][c0 + dc] = (uint8_t)(d != 1);
            is_func[r0 + dr][c0 + dc] = 1;
        }
    }
}

static void put_bits(uint8_t *buf, size_t *bit_pos, uint32_t val, int nbits) {
    for (int i = nbits - 1; i >= 0; i--) {
        if ((val >> i) & 1U) {
            buf[*bit_pos >> 3] |= (uint8_t)(1U << (7U - (*bit_pos & 7U)));
        }
        (*bit_pos)++;
    }
}

static uint32_t compute_format_bits(int ec_bits, int mask) {
    uint32_t data = (uint32_t)((ec_bits << 3) | mask);
    uint32_t rem = data << 10;
    for (int i = 4; i >= 0; i--) {
        if ((rem >> (i + 10)) & 1U) {
            rem ^= (0x537U << i);
        }
    }
    return ((data << 10) | rem) ^ 0x5412U;
}

static void draw_format_bits(uint8_t mod[QR_V3_SIZE][QR_V3_SIZE], uint8_t is_func[QR_V3_SIZE][QR_V3_SIZE], int mask) {
    /* EC Level L = 0b01 */
    uint32_t bits = compute_format_bits(1, mask);
    for (int i = 0; i <= 5; i++) {
        uint8_t b = (uint8_t)((bits >> i) & 1U);
        mod[8][i] = b;
        is_func[8][i] = 1;
    }
    mod[8][7] = (uint8_t)((bits >> 6) & 1U);
    is_func[8][7] = 1;
    mod[8][8] = (uint8_t)((bits >> 7) & 1U);
    is_func[8][8] = 1;
    mod[7][8] = (uint8_t)((bits >> 8) & 1U);
    is_func[7][8] = 1;
    for (int i = 9; i < 15; i++) {
        mod[14 - i][8] = (uint8_t)((bits >> i) & 1U);
        is_func[14 - i][8] = 1;
    }

    for (int i = 0; i < 8; i++) {
        mod[QR_V3_SIZE - 1 - i][8] = (uint8_t)((bits >> i) & 1U);
        is_func[QR_V3_SIZE - 1 - i][8] = 1;
    }
    for (int i = 8; i < 15; i++) {
        mod[8][QR_V3_SIZE - 15 + i] = (uint8_t)((bits >> i) & 1U);
        is_func[8][QR_V3_SIZE - 15 + i] = 1;
    }
    mod[QR_V3_SIZE - 8][8] = 1; /* dark module */
    is_func[QR_V3_SIZE - 8][8] = 1;
}

static int apply_mask_cond(int mask, int r, int c) {
    switch (mask) {
        case 0: return ((r + c) % 2) == 0;
        case 1: return (r % 2) == 0;
        case 2: return (c % 3) == 0;
        case 3: return ((r + c) % 3) == 0;
        default: return 0;
    }
}

static int score_penalty(const uint8_t mod[QR_V3_SIZE][QR_V3_SIZE]) {
    int score = 0;
    for (int r = 0; r < QR_V3_SIZE; r++) {
        int run = 1;
        for (int c = 1; c < QR_V3_SIZE; c++) {
            if (mod[r][c] == mod[r][c - 1]) {
                run++;
            } else {
                if (run >= 5) score += 3 + (run - 5);
                run = 1;
            }
        }
        if (run >= 5) score += 3 + (run - 5);
    }
    for (int c = 0; c < QR_V3_SIZE; c++) {
        int run = 1;
        for (int r = 1; r < QR_V3_SIZE; r++) {
            if (mod[r][c] == mod[r - 1][c]) {
                run++;
            } else {
                if (run >= 5) score += 3 + (run - 5);
                run = 1;
            }
        }
        if (run >= 5) score += 3 + (run - 5);
    }
    for (int r = 0; r < QR_V3_SIZE - 1; r++) {
        for (int c = 0; c < QR_V3_SIZE - 1; c++) {
            uint8_t v = mod[r][c];
            if (v == mod[r][c + 1] && v == mod[r + 1][c] && v == mod[r + 1][c + 1]) {
                score += 3;
            }
        }
    }
    return score;
}

int qr_encode_v3(const char *text, uint8_t modules[QR_V3_SIZE][QR_V3_SIZE]) {
    if (!text || !modules) return -1;
    size_t len = strlen(text);
    if (len > 53) return -1;

    uint8_t all_cw[QR_TOTAL_CW];
    memset(all_cw, 0, sizeof(all_cw));

    size_t bit_pos = 0;
    put_bits(all_cw, &bit_pos, 0x4U, 4);           /* Byte mode */
    put_bits(all_cw, &bit_pos, (uint32_t)len, 8);  /* Char count */
    for (size_t i = 0; i < len; i++) {
        put_bits(all_cw, &bit_pos, (uint8_t)text[i], 8);
    }
    size_t cap_bits = QR_DATA_CW * 8;
    size_t term = cap_bits - bit_pos;
    if (term > 4) term = 4;
    put_bits(all_cw, &bit_pos, 0, (int)term);
    while ((bit_pos & 7U) != 0) put_bits(all_cw, &bit_pos, 0, 1);

    size_t byte_pos = bit_pos >> 3;
    const uint8_t pads[2] = {0xECU, 0x11U};
    for (size_t i = 0; byte_pos < QR_DATA_CW; byte_pos++, i++) {
        all_cw[byte_pos] = pads[i & 1U];
    }

    rs_compute_ecc(all_cw, QR_DATA_CW, all_cw + QR_DATA_CW, QR_ECC_CW);

    uint8_t base_mod[QR_V3_SIZE][QR_V3_SIZE];
    uint8_t is_func[QR_V3_SIZE][QR_V3_SIZE];
    memset(base_mod, 0, sizeof(base_mod));
    memset(is_func, 0, sizeof(is_func));

    set_finder(base_mod, is_func, 0, 0);
    set_finder(base_mod, is_func, 0, QR_V3_SIZE - 7);
    set_finder(base_mod, is_func, QR_V3_SIZE - 7, 0);
    set_alignment(base_mod, is_func, 22, 22);

    for (int i = 8; i < QR_V3_SIZE - 8; i++) {
        uint8_t dark = (uint8_t)((i & 1) == 0);
        base_mod[6][i] = dark;
        is_func[6][i] = 1;
        base_mod[i][6] = dark;
        is_func[i][6] = 1;
    }
    draw_format_bits(base_mod, is_func, 0);

    size_t idx = 0;
    size_t total_bits = QR_TOTAL_CW * 8;
    for (int right = QR_V3_SIZE - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < QR_V3_SIZE; vert++) {
            for (int j = 0; j < 2; j++) {
                int col = right - j;
                int upward = (((right + 1) & 2) == 0);
                int row = upward ? (QR_V3_SIZE - 1 - vert) : vert;
                if (!is_func[row][col] && idx < total_bits) {
                    uint8_t bit = (uint8_t)((all_cw[idx >> 3] >> (7 - (idx & 7))) & 1U);
                    base_mod[row][col] = bit;
                    idx++;
                }
            }
        }
    }

    int best_mask = 0;
    int best_score = 1 << 30;
    uint8_t cand[QR_V3_SIZE][QR_V3_SIZE];

    for (int m = 0; m < 4; m++) {
        memcpy(cand, base_mod, sizeof(cand));
        for (int r = 0; r < QR_V3_SIZE; r++) {
            for (int c = 0; c < QR_V3_SIZE; c++) {
                if (!is_func[r][c] && apply_mask_cond(m, r, c)) {
                    cand[r][c] ^= 1U;
                }
            }
        }
        draw_format_bits(cand, is_func, m);
        int sc = score_penalty(cand);
        if (sc < best_score) {
            best_score = sc;
            best_mask = m;
        }
    }

    memcpy(modules, base_mod, sizeof(base_mod));
    for (int r = 0; r < QR_V3_SIZE; r++) {
        for (int c = 0; c < QR_V3_SIZE; c++) {
            if (!is_func[r][c] && apply_mask_cond(best_mask, r, c)) {
                modules[r][c] ^= 1U;
            }
        }
    }
    draw_format_bits(modules, is_func, best_mask);
    return 0;
}
