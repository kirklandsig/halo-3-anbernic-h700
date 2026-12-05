// port/sdk/d3d/gles_etc.h (H700 port): a fast ETC2 / EAC block encoder for the GLES backend, which transcodes the
// game's BC textures (decoded by gles_bcn.h) so they stay compressed on the Mali (no BC there): BC1 -> ETC2 RGB8,
// BC2 / BC3 -> ETC2 RGBA8 EAC, BC4 -> EAC R11, BC5 -> EAC RG11. Speed over quality: color blocks use ETC1's
// individual and differential modes only (valid ETC2), chosen per flip by the luminance projection (an ETC modifier
// adds one value to R, G and B, so the best modifier depends on a pixel's channel sum alone); EAC blocks try each table
// with the multiplier that spans the block's range. Blocks: 4x4 RGBA8 texels, px[x + 4 * y][c]; output big-endian.
#pragma once
#include <stdint.h>
#include <string.h>

namespace etc {

static const int k_etc1_modifiers[8][2] = { { 2, 8 }, { 5, 17 }, { 9, 29 }, { 13, 42 },
                                            { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };

static const int k_eac_modifiers[16][8] = {
    { -3, -6, -9, -15, 2, 5, 8, 14 }, { -3, -7, -10, -13, 2, 6, 9, 12 }, { -2, -5, -8, -13, 1, 4, 7, 12 },
    { -2, -4, -6, -13, 1, 3, 5, 12 }, { -3, -6, -8, -12, 2, 5, 7, 11 },  { -3, -7, -9, -11, 2, 6, 8, 10 },
    { -4, -7, -8, -11, 3, 6, 7, 10 }, { -3, -5, -8, -11, 2, 4, 7, 10 },  { -2, -6, -8, -10, 1, 5, 7, 9 },
    { -2, -5, -8, -10, 1, 4, 7, 9 },  { -2, -4, -8, -10, 1, 3, 7, 9 },   { -2, -5, -7, -10, 1, 4, 6, 9 },
    { -3, -4, -7, -10, 2, 3, 6, 9 },  { -1, -2, -3, -10, 0, 1, 2, 9 },   { -4, -6, -8, -9, 3, 5, 7, 8 },
    { -3, -5, -7, -9, 2, 4, 6, 8 },
};

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static inline void store_be64(uint8_t *out, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        out[i] = (uint8_t)(v >> (56 - 8 * i));
}

// One subblock of 8 pixels (channel sums `sums`, colors `colors`) against base color `base`: the best table and its
// error; `indices` gets each pixel's 2-bit ETC index (msb << 1 | lsb).
static inline uint32_t etc1_subblock(const int (*colors)[3], const int *sums, int count, const int base[3],
                                     int *out_table, uint8_t *indices)
{
    const int base_sum = base[0] + base[1] + base[2];
    uint32_t best = 0xffffffffu;
    for (int t = 0; t < 8; t++) {
        const int a = k_etc1_modifiers[t][0], b = k_etc1_modifiers[t][1];
        const int mods[4] = { a, b, -a, -b };
        uint32_t error = 0;
        uint8_t chosen[8];
        for (int p = 0; p < count; p++) {
            // the modifier nearest a third of the channel sum's offset; the error is then measured with clamping
            const int d = sums[p] - base_sum; // 3 * the mean offset
            int index = 0, nearest = 0x7fffffff;
            for (int m = 0; m < 4; m++) {
                const int e = d - 3 * mods[m];
                const int e2 = e < 0 ? -e : e;
                if (e2 < nearest) {
                    nearest = e2;
                    index = m;
                }
            }
            chosen[p] = (uint8_t)index;
            for (int c = 0; c < 3; c++) {
                const int v = clamp255(base[c] + mods[index]) - colors[p][c];
                error += (uint32_t)(v * v);
            }
            if (error >= best)
                break;
        }
        if (error < best) {
            best = error;
            *out_table = t;
            memcpy(indices, chosen, (size_t)count);
        }
    }
    return best;
}

// A 4x4 RGB(A) block as an ETC1-mode ETC2 RGB8 block (8 bytes).
static inline void encode_etc1(const uint8_t px[16][4], uint8_t out[8])
{
    uint64_t best_block = 0;
    uint32_t best_error = 0xffffffffu;
    for (int flip = 0; flip < 2; flip++) {
        // subblock s: flip 0 columns 0-1 / 2-3, flip 1 rows 0-1 / 2-3
        int colors[2][8][3], sums[2][8], position[2][8], average[2][3] = {};
        for (int s = 0; s < 2; s++) {
            int n = 0;
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 4; x++) {
                    if ((flip ? y >> 1 : x >> 1) != s)
                        continue;
                    const uint8_t *c = px[x + 4 * y];
                    colors[s][n][0] = c[0];
                    colors[s][n][1] = c[1];
                    colors[s][n][2] = c[2];
                    sums[s][n] = c[0] + c[1] + c[2];
                    position[s][n] = x * 4 + y; // ETC's column-major pixel number
                    average[s][0] += c[0];
                    average[s][1] += c[1];
                    average[s][2] += c[2];
                    n++;
                }
        }
        // differential (5-bit bases, the second within -4..3 of the first) when the averages allow it, else 4-bit
        int q5[2][3], q4[2][3];
        bool differential = true;
        for (int c = 0; c < 3; c++) {
            for (int s = 0; s < 2; s++) {
                const int mean = (average[s][c] + 4) / 8;
                q5[s][c] = (mean * 31 + 127) / 255;
                q4[s][c] = (mean * 15 + 127) / 255;
            }
            const int delta = q5[1][c] - q5[0][c];
            if (delta < -4 || delta > 3)
                differential = false;
        }
        int base[2][3];
        for (int s = 0; s < 2; s++)
            for (int c = 0; c < 3; c++)
                base[s][c] = differential ? (q5[s][c] << 3 | q5[s][c] >> 2) : q4[s][c] * 17;
        int table[2] = {};
        uint8_t indices[2][8];
        uint32_t error = etc1_subblock(colors[0], sums[0], 8, base[0], &table[0], indices[0]);
        if (error >= best_error)
            continue;
        error += etc1_subblock(colors[1], sums[1], 8, base[1], &table[1], indices[1]);
        if (error >= best_error)
            continue;
        uint64_t block = 0;
        if (differential) {
            for (int c = 0; c < 3; c++) {
                const int delta = (q5[1][c] - q5[0][c]) & 7;
                block |= (uint64_t)(q5[0][c] << 3 | delta) << (56 - 8 * c);
            }
            block |= 1ull << 33;
        } else {
            for (int c = 0; c < 3; c++)
                block |= (uint64_t)(q4[0][c] << 4 | q4[1][c]) << (56 - 8 * c);
        }
        block |= (uint64_t)table[0] << 37 | (uint64_t)table[1] << 34 | (uint64_t)flip << 32;
        for (int s = 0; s < 2; s++)
            for (int p = 0; p < 8; p++) {
                const int k = position[s][p], index = indices[s][p];
                block |= (uint64_t)(index >> 1) << (16 + k) | (uint64_t)(index & 1) << k;
            }
        best_error = error;
        best_block = block;
    }
    store_be64(out, best_block);
}

// 16 values as an EAC block (8 bytes). eleven: R11 / RG11 (values 0..2047), else the 8-bit alpha of ETC2 RGBA8
// (values 0..255). Values are in pixel order x + 4 * y.
static inline void encode_eac(const int values[16], bool eleven, uint8_t out[8])
{
    int low = values[0], high = values[0];
    for (int i = 1; i < 16; i++) {
        low = values[i] < low ? values[i] : low;
        high = values[i] > high ? values[i] : high;
    }
    const int top = eleven ? 2047 : 255;
    const int scale = eleven ? 8 : 1;
    if (high - low <= (eleven ? 4 : 0)) {
        // flat: table 13's zero modifier (index 4) on the value itself
        const int base = eleven ? (low - 4 + 4) / 8 : low;
        store_be64(out, (uint64_t)(base < 0 ? 0 : base > 255 ? 255 : base) << 56 | 1ull << 52 | 13ull << 48 |
                            0x924924924924ull); // index 4 (100b) for all 16 pixels
        return;
    }
    uint64_t best_block = 0;
    uint32_t best_error = 0xffffffffu;
    for (int t = 0; t < 16 && best_error != 0; t++) {
        const int *mods = k_eac_modifiers[t];
        const int span = mods[7] - mods[3]; // the largest positive less the most negative
        int mult = (high - low + span * scale / 2) / (span * scale);
        mult = mult < 1 ? 1 : mult > 15 ? 15 : mult;
        // the base centring the table's range on the block's
        const int center2 = low + high - (mods[3] + mods[7]) * mult * scale;
        int base = eleven ? (center2 / 2 - 4 + 4) / 8 : (center2 + 1) / 2;
        base = base < 0 ? 0 : base > 255 ? 255 : base;
        const int origin = eleven ? base * 8 + 4 : base;
        int recon[8];
        for (int i = 0; i < 8; i++) {
            const int v = origin + mods[i] * mult * scale;
            recon[i] = v < 0 ? 0 : v > top ? top : v;
        }
        uint32_t error = 0;
        uint64_t bits = 0;
        for (int p = 0; p < 16 && error < best_error; p++) {
            int index = 0;
            int nearest = 0x7fffffff;
            for (int i = 0; i < 8; i++) {
                const int d = recon[i] - values[p];
                const int a = d < 0 ? -d : d;
                if (a < nearest) {
                    nearest = a;
                    index = i;
                }
            }
            error += (uint32_t)(nearest * nearest);
            const int x = p & 3, y = p >> 2, k = x * 4 + y; // column-major, first pixel most significant
            bits |= (uint64_t)index << (45 - 3 * k);
        }
        if (error < best_error) {
            best_error = error;
            best_block = (uint64_t)base << 56 | (uint64_t)mult << 52 | (uint64_t)t << 48 | bits;
        }
    }
    store_be64(out, best_block);
}

} // namespace etc
