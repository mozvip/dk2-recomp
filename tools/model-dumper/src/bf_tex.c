#include "bf_tex.h"

#include <math.h>
#include <string.h>

/* =========================================================================
 * Standalone Bullfrog 8x8 DCT Texture Decoder (DK2 EngineTextures.dat)
 *
 * Uses standard ISO/IEC 11172-2 (MPEG-1) Table B.14 AC VLC codes,
 * MPEG-1 differential DC coding, AAN 8x8 IDCT, and BT.601 YCbCr -> RGB.
 * ========================================================================= */

typedef struct {
    uint8_t  bits;
    uint16_t code;
    uint8_t  run;   /* 65 = EOB, 66 = Escape, otherwise (zero_run + 1) */
    uint8_t  level;
} Mpeg1VlcEntry;

/* Standard ISO/IEC 11172-2 (MPEG-1) Table B.14 AC coefficient VLC table */
static const Mpeg1VlcEntry kMpeg1AcVlc[113] = {
    { 2, 0x0002u, 65,  0}, { 2, 0x0003u,  1,  1}, { 3, 0x0003u,  2,  1}, { 4, 0x0004u,  1,  2},
    { 4, 0x0005u,  3,  1}, { 5, 0x0005u,  1,  3}, { 5, 0x0006u,  5,  1}, { 5, 0x0007u,  4,  1},
    { 6, 0x0001u, 66,  0}, { 6, 0x0004u,  8,  1}, { 6, 0x0005u,  7,  1}, { 6, 0x0006u,  2,  2},
    { 6, 0x0007u,  6,  1}, { 7, 0x0004u,  3,  2}, { 7, 0x0005u, 10,  1}, { 7, 0x0006u,  1,  4},
    { 7, 0x0007u,  9,  1}, { 8, 0x0020u, 14,  1}, { 8, 0x0021u,  1,  6}, { 8, 0x0022u, 13,  1},
    { 8, 0x0023u, 12,  1}, { 8, 0x0024u,  4,  2}, { 8, 0x0025u,  2,  3}, { 8, 0x0026u,  1,  5},
    { 8, 0x0027u, 11,  1}, {10, 0x0008u, 17,  1}, {10, 0x0009u,  6,  2}, {10, 0x000au,  1,  7},
    {10, 0x000bu,  3,  3}, {10, 0x000cu,  2,  4}, {10, 0x000du, 16,  1}, {10, 0x000eu, 15,  1},
    {10, 0x000fu,  5,  2}, {12, 0x0010u,  1, 11}, {12, 0x0011u,  9,  2}, {12, 0x0012u,  5,  3},
    {12, 0x0013u,  1, 10}, {12, 0x0014u,  3,  4}, {12, 0x0015u,  8,  2}, {12, 0x0016u, 22,  1},
    {12, 0x0017u, 21,  1}, {12, 0x0018u,  1,  9}, {12, 0x0019u, 20,  1}, {12, 0x001au, 19,  1},
    {12, 0x001bu,  2,  5}, {12, 0x001cu,  4,  3}, {12, 0x001du,  1,  8}, {12, 0x001eu,  7,  2},
    {12, 0x001fu, 18,  1}, {13, 0x0010u, 11,  2}, {13, 0x0011u, 10,  2}, {13, 0x0012u,  6,  3},
    {13, 0x0013u,  4,  4}, {13, 0x0014u,  3,  5}, {13, 0x0015u,  2,  7}, {13, 0x0016u,  2,  6},
    {13, 0x0017u,  1, 15}, {13, 0x0018u,  1, 14}, {13, 0x0019u,  1, 13}, {13, 0x001au,  1, 12},
    {13, 0x001bu, 27,  1}, {13, 0x001cu, 26,  1}, {13, 0x001du, 25,  1}, {13, 0x001eu, 24,  1},
    {13, 0x001fu, 23,  1}, {14, 0x0010u,  1, 31}, {14, 0x0011u,  1, 30}, {14, 0x0012u,  1, 29},
    {14, 0x0013u,  1, 28}, {14, 0x0014u,  1, 27}, {14, 0x0015u,  1, 26}, {14, 0x0016u,  1, 25},
    {14, 0x0017u,  1, 24}, {14, 0x0018u,  1, 23}, {14, 0x0019u,  1, 22}, {14, 0x001au,  1, 21},
    {14, 0x001bu,  1, 20}, {14, 0x001cu,  1, 19}, {14, 0x001du,  1, 18}, {14, 0x001eu,  1, 17},
    {14, 0x001fu,  1, 16}, {15, 0x0010u,  1, 40}, {15, 0x0011u,  1, 39}, {15, 0x0012u,  1, 38},
    {15, 0x0013u,  1, 37}, {15, 0x0014u,  1, 36}, {15, 0x0015u,  1, 35}, {15, 0x0016u,  1, 34},
    {15, 0x0017u,  1, 33}, {15, 0x0018u,  1, 32}, {15, 0x0019u,  2, 14}, {15, 0x001au,  2, 13},
    {15, 0x001bu,  2, 12}, {15, 0x001cu,  2, 11}, {15, 0x001du,  2, 10}, {15, 0x001eu,  2,  9},
    {15, 0x001fu,  2,  8}, {16, 0x0010u,  2, 18}, {16, 0x0011u,  2, 17}, {16, 0x0012u,  2, 16},
    {16, 0x0013u,  2, 15}, {16, 0x0014u,  7,  3}, {16, 0x0015u, 17,  2}, {16, 0x0016u, 16,  2},
    {16, 0x0017u, 15,  2}, {16, 0x0018u, 14,  2}, {16, 0x0019u, 13,  2}, {16, 0x001au, 12,  2},
    {16, 0x001bu, 32,  1}, {16, 0x001cu, 31,  1}, {16, 0x001du, 30,  1}, {16, 0x001eu, 29,  1},
    {16, 0x001fu, 28,  1}
};

/* Reverse standard 8x8 zigzag scan order (indexed by remaining AC count 63..0) */
static const uint8_t kRevZigzag[64] = {
    63, 55, 62, 61, 54, 47, 39, 46,
    53, 60, 59, 52, 45, 38, 31, 23,
    30, 37, 44, 51, 58, 57, 50, 43,
    36, 29, 22, 15,  7, 14, 21, 28,
    35, 42, 49, 56, 48, 41, 34, 27,
    20, 13,  6,  5, 12, 19, 26, 33,
    40, 32, 25, 18, 11,  4,  3, 10,
    17, 24, 16,  9,  2,  1,  8,  0
};

/* Fast 16-bit prefix lookup table for AC VLC + AAN pre-scaled quant table */
static bool     g_tables_ready = false;
static uint32_t g_ac_lut[65536];
static int32_t  g_quant[64];

static void init_tables(void) {
    if (g_tables_ready) return;

    /* Build AAN pre-scaled flat quantization matrix: round(8192 / (a[u] * a[v])) * 8 */
    static const double kPi = 3.14159265358979323846;
    double a[8];
    a[0] = 1.0;
    for (int k = 1; k < 8; k++) {
        a[k] = sqrt(2.0) * cos((double)k * kPi / 16.0);
    }
    for (int v = 0; v < 8; v++) {
        for (int u = 0; u < 8; u++) {
            int32_t base = (int32_t)floor(8192.0 / (a[u] * a[v]) + 0.5);
            g_quant[v * 8 + u] = base * 8;
        }
    }

    /* Populate 65536-entry prefix LUT for 16-bit MSB-aligned MPEG-1 Table B.14 */
    memset(g_ac_lut, 0, sizeof(g_ac_lut));
    for (size_t i = 0; i < sizeof(kMpeg1AcVlc) / sizeof(kMpeg1AcVlc[0]); i++) {
        uint32_t bits = kMpeg1AcVlc[i].bits;
        uint32_t code = kMpeg1AcVlc[i].code;
        uint32_t val  = (bits << 16) | ((uint32_t)kMpeg1AcVlc[i].run << 8) | kMpeg1AcVlc[i].level;
        uint32_t sh   = 16u - bits;
        uint32_t lo   = code << sh;
        uint32_t hi   = lo + (1u << sh);
        for (uint32_t k = lo; k < hi; k++) {
            g_ac_lut[k] = val;
        }
    }

    g_tables_ready = true;
}

typedef struct {
    const uint8_t *data;
    size_t         byte_len;
    uint32_t       bit_pos;
} BitStream;

static inline uint32_t bs_word(const BitStream *bs, size_t word_idx) {
    size_t off = word_idx * 4u;
    if (off + 4u <= bs->byte_len) {
        return (uint32_t)bs->data[off] |
               ((uint32_t)bs->data[off + 1u] << 8) |
               ((uint32_t)bs->data[off + 2u] << 16) |
               ((uint32_t)bs->data[off + 3u] << 24);
    }
    uint32_t w = 0;
    for (size_t i = 0; i < 4u && off + i < bs->byte_len; i++) {
        w |= (uint32_t)bs->data[off + i] << (i * 8u);
    }
    return w;
}

static inline uint32_t bs_peek32(const BitStream *bs) {
    size_t   widx = bs->bit_pos >> 5;
    uint32_t sh   = bs->bit_pos & 31u;
    uint32_t w0   = bs_word(bs, widx);
    if (sh == 0) return w0;
    uint32_t w1   = bs_word(bs, widx + 1u);
    return (w0 << sh) | (w1 >> (32u - sh));
}

static inline uint32_t bs_read(BitStream *bs, uint32_t nbits) {
    uint32_t v = bs_peek32(bs) >> (32u - nbits);
    bs->bit_pos += nbits;
    return v;
}

/* Decode MPEG-1 chrominance-style DC difference (Table B.13: 00->0, 01->1, 10->2, 110->3, ...) */
static int32_t decode_dc_diff(BitStream *bs) {
    uint32_t top8 = bs_peek32(bs) >> 24;
    uint32_t size = 0;
    uint32_t nbits = 0;
    if (top8 < 0x40u)      { size = 0; nbits = 2; }
    else if (top8 < 0x80u) { size = 1; nbits = 2; }
    else if (top8 < 0xC0u) { size = 2; nbits = 2; }
    else if (top8 < 0xE0u) { size = 3; nbits = 3; }
    else if (top8 < 0xF0u) { size = 4; nbits = 4; }
    else if (top8 < 0xF8u) { size = 5; nbits = 5; }
    else if (top8 < 0xFCu) { size = 6; nbits = 6; }
    else if (top8 < 0xFEu) { size = 7; nbits = 7; }
    else                   { size = 8; nbits = 8; }
    bs->bit_pos += nbits;
    if (size == 0) return 0;

    int32_t diff = (int32_t)bs_read(bs, size);
    if ((diff & (1 << (size - 1u))) == 0) {
        diff -= (1 << size) - 1;
    }
    return diff;
}

/* Decode AC coefficients into coeff[64] given pre-decoded DC value */
static void decode_ac_block(BitStream *bs, int32_t dc_val, int32_t coeff[64]) {
    memset(coeff, 0, 64 * sizeof(int32_t));
    coeff[0] = dc_val * g_quant[0];

    int32_t rem = 63;
    for (;;) {
        uint32_t peek = bs_peek32(bs);
        uint32_t entry = g_ac_lut[peek >> 16];
        uint32_t bits = entry >> 16;
        uint32_t run  = (entry >> 8) & 0xFFu;
        int32_t  lvl  = (int32_t)(entry & 0xFFu);

        if (bits == 0 || run == 65u) {
            /* EOB (10) or unrecognized terminator */
            bs->bit_pos += bits ? bits : 2u;
            break;
        }
        if (run == 66u) {
            /* MPEG-1 Escape: 6-bit prefix + 6-bit run + 8-bit/16-bit signed level */
            bs->bit_pos += bits;
            uint32_t esc = bs_read(bs, 14);
            uint32_t r = (esc >> 8) & 0x3Fu;
            int32_t  l = (int32_t)(esc & 0xFFu);
            if (l == 0) {
                l = (int32_t)bs_read(bs, 8);
            } else if (l == 128) {
                l = (int32_t)bs_read(bs, 8) - 256;
            } else if (l > 128) {
                l -= 256;
            }
            rem -= (int32_t)r + 1;
            lvl = l;
        } else {
            /* Normal VLC + 1 sign bit */
            uint32_t sign = (peek >> (31u - bits)) & 1u;
            bs->bit_pos += bits + 1u;
            if (sign) lvl = -lvl;
            rem -= (int32_t)run;
        }

        if (rem < 0 || rem >= 64) break;
        uint32_t zidx = kRevZigzag[rem];
        coeff[zidx] = lvl * g_quant[zidx];
    }
}

/* Exact AAN 1D 8-point IDCT matching DK2's fixed/float constants */
static void idct_1d_row(const int32_t in[8], int32_t out[64], int col_idx) {
    if ((in[1] | in[2] | in[3] | in[4] | in[5] | in[6] | in[7]) == 0) {
        int32_t v = in[0];
        for (int i = 0; i < 8; i++) out[i * 8 + col_idx] = v;
        return;
    }

    static const int32_t kInvSqrt2 = 1518500250; /* round(2^31 / sqrt(2)) */
    static const double  kC6       = 0.5411961078643799;
    static const double  kC2       = 1.3065630197525024;
    static const double  kC6OverS2 = 0.3826834261417389;

    int32_t x1 = in[1], x3 = in[3], x5 = in[5], x7 = in[7];
    int32_t s35 = x3 + x5;
    int32_t d53 = x5 - x3;
    int32_t s17 = x1 + x7;
    int32_t d17 = x1 - x7;
    int32_t b3  = s35 + s17;
    int32_t b2a = s17 - s35;

    double z5 = ((double)d53 + (double)d17) * kC6OverS2;
    int32_t o0 = (int32_t)lrint((double)d53 * kC6 + z5);
    int32_t o2 = (int32_t)lrint((double)d17 * kC2 - z5);
    int32_t m1 = (int32_t)(((int64_t)b2a * (int64_t)kInvSqrt2) >> 32) * 2;

    int32_t t1 = o0 + m1;
    int32_t t2 = m1 + o2;
    int32_t t3 = o2 + b3;

    int32_t x0 = in[0], x2 = in[2], x4 = in[4], x6 = in[6];
    int32_t e04 = x0 + x4;
    int32_t d04 = x0 - x4;
    int32_t e26 = x2 + x6;
    int32_t d26 = x2 - x6;
    int32_t m2  = (int32_t)(((int64_t)d26 * (int64_t)kInvSqrt2) >> 32) * 2;
    int32_t g0  = e26 + m2;
    int32_t g1  = d04 + m2;
    int32_t g2  = d04 - m2;
    int32_t g3  = e04 + g0;
    int32_t g4  = e04 - g0;

    out[0 * 8 + col_idx] = g3 + t3;
    out[1 * 8 + col_idx] = g1 + t2;
    out[2 * 8 + col_idx] = g2 + t1;
    out[3 * 8 + col_idx] = g4 + o0;
    out[4 * 8 + col_idx] = g4 - o0;
    out[5 * 8 + col_idx] = g2 - t1;
    out[6 * 8 + col_idx] = g1 - t2;
    out[7 * 8 + col_idx] = g3 - t3;
}

static void idct_1d_col(const int32_t in[8], int32_t out[8]) {
    static const int32_t kInvSqrt2 = 1518500250;
    static const double  kC6       = 0.5411961078643799;
    static const double  kC2       = 1.3065630197525024;
    static const double  kC6OverS2 = 0.3826834261417389;

    int32_t x1 = in[1], x3 = in[3], x5 = in[5], x7 = in[7];
    int32_t s35 = x3 + x5;
    int32_t d53 = x5 - x3;
    int32_t s17 = x1 + x7;
    int32_t d17 = x1 - x7;
    int32_t b3  = s35 + s17;
    int32_t b2a = s17 - s35;

    double z5 = ((double)d53 + (double)d17) * kC6OverS2;
    int32_t o0 = (int32_t)lrint((double)d53 * kC6 + z5);
    int32_t o2 = (int32_t)lrint((double)d17 * kC2 - z5);
    int32_t m1 = (int32_t)(((int64_t)b2a * (int64_t)kInvSqrt2) >> 32) * 2;

    int32_t t1 = o0 + m1;
    int32_t t2 = m1 + o2;
    int32_t t3 = o2 + b3;

    int32_t x0 = in[0], x2 = in[2], x4 = in[4], x6 = in[6];
    int32_t e04 = x0 + x4;
    int32_t d04 = x0 - x4;
    int32_t e26 = x2 + x6;
    int32_t d26 = x2 - x6;
    int32_t m2  = (int32_t)(((int64_t)d26 * (int64_t)kInvSqrt2) >> 32) * 2;
    int32_t g0  = e26 + m2;
    int32_t g1  = d04 + m2;
    int32_t g2  = d04 - m2;
    int32_t g3  = e04 + g0;
    int32_t g4  = e04 - g0;

    out[0] = g3 + t3;
    out[1] = g1 + t2;
    out[2] = g2 + t1;
    out[3] = g4 + o0;
    out[4] = g4 - o0;
    out[5] = g2 - t1;
    out[6] = g1 - t2;
    out[7] = g3 - t3;
}

static void idct_2d(const int32_t coeff[64], int32_t out[64]) {
    int32_t tmp[64];
    for (int r = 0; r < 8; r++) {
        idct_1d_row(coeff + r * 8, tmp, r);
    }
    for (int r = 0; r < 8; r++) {
        idct_1d_col(tmp + r * 8, out + r * 8);
    }
}

static inline uint8_t clamp_u8(int32_t v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

bool bf_tex_decode_rgba(const uint8_t *src, size_t src_len,
                        uint32_t width, uint32_t height,
                        uint32_t *out_rgba, bool *out_has_alpha) {
    if (!src || src_len < 8u || !out_rgba || width == 0 || height == 0) {
        return false;
    }
    init_tables();

    uint8_t flags    = src[4];
    bool has_alpha   = (flags & 0x80u) != 0;
    bool is_ycbcr    = (flags & 0x10u) != 0;
    bool has_ckey    = (flags & 0x01u) == 0;
    uint32_t ckey_px = (uint32_t)src[5] | ((uint32_t)src[6] << 8) | ((uint32_t)src[7] << 16);
    if (out_has_alpha) *out_has_alpha = has_alpha;

    BitStream bs;
    bs.data     = src + 8u;
    bs.byte_len = src_len - 8u;
    bs.bit_pos  = 0;

    int32_t dc_pred[4] = { 0, 0, 0, 0 };
    int32_t planes[4][64];
    int32_t coeff[64];
    int     nplanes = has_alpha ? 4 : 3;

    for (uint32_t by = 0; by < height; by += 8u) {
        uint32_t bh = (by + 8u <= height) ? 8u : (height - by);
        for (uint32_t bx = 0; bx < width; bx += 8u) {
            uint32_t bw = (bx + 8u <= width) ? 8u : (width - bx);

            if (is_ycbcr) {
                for (int p = 0; p < nplanes; p++) {
                    dc_pred[p] += decode_dc_diff(&bs);
                    uint32_t top2 = bs_peek32(&bs) >> 30;
                    if (top2 == 2u) {
                        bs.bit_pos += 2u;
                        int32_t v = dc_pred[p] << 16;
                        for (int i = 0; i < 64; i++) planes[p][i] = v;
                    } else {
                        decode_ac_block(&bs, dc_pred[p], coeff);
                        idct_2d(coeff, planes[p]);
                    }
                }

                for (uint32_t y = 0; y < bh; y++) {
                    uint32_t *row_dst = out_rgba + (size_t)(by + y) * width + bx;
                    for (uint32_t x = 0; x < bw; x++) {
                        int idx = (int)(y * 8u + x);
                        double yy = ((double)planes[0][idx] - 1048576.0) * 1.1690000295639038;
                        double cb = (double)planes[1][idx] - 8388608.0;
                        double cr = (double)planes[2][idx] - 8388608.0;

                        int32_t ri = (int32_t)lrint(yy + cr * 1.6019999980926514 + 32768.0) >> 16;
                        int32_t gi = (int32_t)lrint(yy + cb * -0.39100000262260437 + cr * -0.8130000233650208 + 32768.0) >> 16;
                        int32_t bi = (int32_t)lrint(yy + cb * 2.0250000953674316 + 32768.0) >> 16;
                        int32_t ai = has_alpha ? (planes[3][idx] >> 16) : 255;

                        row_dst[x] = (uint32_t)clamp_u8(ri) |
                                     ((uint32_t)clamp_u8(gi) << 8) |
                                     ((uint32_t)clamp_u8(bi) << 16) |
                                     ((uint32_t)clamp_u8(ai) << 24);
                    }
                }
            } else {
                for (int p = 0; p < nplanes; p++) {
                    int32_t dc = (int32_t)bs_read(&bs, 8);
                    decode_ac_block(&bs, dc, coeff);
                    idct_2d(coeff, planes[p]);
                }

                uint8_t mask[8] = {0};
                if (has_ckey) {
                    uint32_t has_m = bs_read(&bs, 1);
                    if (has_m) {
                        uint32_t m0 = bs_read(&bs, 32);
                        uint32_t m1 = bs_read(&bs, 32);
                        mask[0] = (uint8_t)(m0 >> 24);
                        mask[1] = (uint8_t)(m0 >> 16);
                        mask[2] = (uint8_t)(m0 >> 8);
                        mask[3] = (uint8_t)(m0);
                        mask[4] = (uint8_t)(m1 >> 24);
                        mask[5] = (uint8_t)(m1 >> 16);
                        mask[6] = (uint8_t)(m1 >> 8);
                        mask[7] = (uint8_t)(m1);
                    }
                }

                for (uint32_t y = 0; y < bh; y++) {
                    uint32_t *row_dst = out_rgba + (size_t)(by + y) * width + bx;
                    uint8_t row_mask = mask[y];
                    for (uint32_t x = 0; x < bw; x++) {
                        if ((row_mask & (0x80u >> x)) != 0) {
                            row_dst[x] = ckey_px;
                            if (out_has_alpha) *out_has_alpha = true;
                        } else {
                            int idx = (int)(y * 8u + x);
                            int32_t ri = (planes[0][idx] + 0x8000) >> 16;
                            int32_t gi = (planes[1][idx] + 0x8000) >> 16;
                            int32_t bi = (planes[2][idx] + 0x8000) >> 16;
                            int32_t ai = has_alpha ? (planes[3][idx] >> 16) : 255;
                            row_dst[x] = (uint32_t)clamp_u8(ri) |
                                         ((uint32_t)clamp_u8(gi) << 8) |
                                         ((uint32_t)clamp_u8(bi) << 16) |
                                         ((uint32_t)clamp_u8(ai) << 24);
                        }
                    }
                }
            }
        }
    }

    return true;
}
