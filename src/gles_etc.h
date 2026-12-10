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

// 8 lanes of 16 bits (NEON / SSE2 through the compilers' vector extensions)
typedef int16_t v8s16 __attribute__((vector_size(16)));

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static inline void store_be64(uint8_t *out, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        out[i] = (uint8_t)(v >> (56 - 8 * i));
}

// A block's distinct colors (decoded BC blocks have at most four): colors[u], their channel sums, and each pixel's.
struct s_etc1_colors {
    int colors[16][3], sums[16], id[16], count;
};

// Pixel numbers (x + 4 y) of each subblock: flip 0 columns 0-1 / 2-3, flip 1 rows 0-1 / 2-3.
static const uint8_t k_subblock_pixels[2][2][8] = { { { 0, 1, 4, 5, 8, 9, 12, 13 }, { 2, 3, 6, 7, 10, 11, 14, 15 } },
                                                    { { 0, 1, 2, 3, 4, 5, 6, 7 }, { 8, 9, 10, 11, 12, 13, 14, 15 } } };

// One subblock (its 8 pixel numbers) against base color `base`: the best table and its error; `indices` gets each
// pixel's 2-bit ETC index (msb << 1 | lsb). A pixel takes the modifier (a, b, -a, -b) nearest a third of its channel
// sum's offset from the base's (the first on a tie), with the error measured with clamping. Each color counts once.
static inline uint32_t etc1_subblock(const s_etc1_colors &block, const uint8_t *pixels, const int base[3],
                                     int *out_table, uint8_t *indices)
{
    const int base_sum = base[0] + base[1] + base[2];
    int weights[16] = {};
    for (int p = 0; p < 8; p++)
        weights[block.id[pixels[p]]]++;
    int unique[8][3], offset2[8], weight[8], local[16], n = 0;
    for (int u = 0; u < block.count; u++) {
        if (weights[u] == 0)
            continue;
        unique[n][0] = block.colors[u][0];
        unique[n][1] = block.colors[u][1];
        unique[n][2] = block.colors[u][2];
        offset2[n] = 2 * (block.sums[u] - base_sum); // twice 3 * the mean offset
        weight[n] = weights[u];
        local[u] = n++;
    }
    // Unclamped, a color's error is sum_c (base_c - u_c)^2 + m (3 m - 2 d) for modifier m and d its channel sum's
    // offset: the first term is the same for every table
    int lowest = base[0], highest = base[0];
    uint32_t common = 0;
    for (int c = 1; c < 3; c++) {
        lowest = base[c] < lowest ? base[c] : lowest;
        highest = base[c] > highest ? base[c] : highest;
    }
    for (int u = 0; u < n; u++)
        for (int c = 0; c < 3; c++)
            common += (uint32_t)((base[c] - unique[u][c]) * (base[c] - unique[u][c]) * weight[u]);
    uint32_t best = 0xffffffffu;
    uint8_t best_chosen[8];
    for (int t = 0; t < 8; t++) {
        const int a = k_etc1_modifiers[t][0], b = k_etc1_modifiers[t][1];
        const int mods[4] = { a, b, -a, -b };
        // |d - 3 b| < |d - 3 a| exactly when 2 d > 3 (a + b) (and mirrored below zero; ties keep a, then -a)
        const int split = 3 * (a + b);
        uint32_t error = 0;
        uint8_t chosen[8];
        if (lowest >= b && highest + b <= 255) {
            // no channel clamps under this table: the same error, from the channel sums alone
            int extra = 0;
            for (int u = 0; u < n; u++) {
                const int d = offset2[u];
                const int index = d >= 0 ? (d > split ? 1 : 0) : (-d > split ? 3 : 2);
                chosen[u] = (uint8_t)index;
                extra += mods[index] * (3 * mods[index] - d) * weight[u];
            }
            error = common + (uint32_t)extra;
        } else {
            int recon[4][3];
            for (int m = 0; m < 4; m++)
                for (int c = 0; c < 3; c++)
                    recon[m][c] = clamp255(base[c] + mods[m]);
            for (int u = 0; u < n && error < best; u++) {
                const int d = offset2[u];
                const int index = d >= 0 ? (d > split ? 1 : 0) : (-d > split ? 3 : 2);
                chosen[u] = (uint8_t)index;
                const int e0 = recon[index][0] - unique[u][0], e1 = recon[index][1] - unique[u][1],
                          e2 = recon[index][2] - unique[u][2];
                error += (uint32_t)((e0 * e0 + e1 * e1 + e2 * e2) * weight[u]);
            }
        }
        if (error < best) {
            best = error;
            *out_table = t;
            memcpy(best_chosen, chosen, (size_t)n);
        }
    }
    for (int p = 0; p < 8; p++)
        indices[p] = best_chosen[local[block.id[pixels[p]]]];
    return best;
}

// A 4x4 RGB(A) block as an ETC1-mode ETC2 RGB8 block (8 bytes).
static inline void encode_etc1(const uint8_t px[16][4], uint8_t out[8])
{
    s_etc1_colors block;
    uint32_t keys[16];
    block.count = 0;
    for (int p = 0; p < 16; p++) {
        const uint32_t key = (uint32_t)px[p][0] | (uint32_t)px[p][1] << 8 | (uint32_t)px[p][2] << 16;
        int u = 0;
        while (u < block.count && keys[u] != key)
            u++;
        if (u == block.count) {
            keys[u] = key;
            block.colors[u][0] = px[p][0];
            block.colors[u][1] = px[p][1];
            block.colors[u][2] = px[p][2];
            block.sums[u] = px[p][0] + px[p][1] + px[p][2];
            block.count++;
        }
        block.id[p] = u;
    }
    uint64_t best_block = 0;
    uint32_t best_error = 0xffffffffu;
    for (int flip = 0; flip < 2; flip++) {
        int average[2][3] = {};
        for (int s = 0; s < 2; s++)
            for (int k = 0; k < 8; k++) {
                const uint8_t *c = px[k_subblock_pixels[flip][s][k]];
                average[s][0] += c[0];
                average[s][1] += c[1];
                average[s][2] += c[2];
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
        uint32_t error = etc1_subblock(block, k_subblock_pixels[flip][0], base[0], &table[0], indices[0]);
        if (error >= best_error)
            continue;
        error += etc1_subblock(block, k_subblock_pixels[flip][1], base[1], &table[1], indices[1]);
        if (error >= best_error)
            continue;
        uint64_t bits = 0;
        if (differential) {
            for (int c = 0; c < 3; c++) {
                const int delta = (q5[1][c] - q5[0][c]) & 7;
                bits |= (uint64_t)(q5[0][c] << 3 | delta) << (56 - 8 * c);
            }
            bits |= 1ull << 33;
        } else {
            for (int c = 0; c < 3; c++)
                bits |= (uint64_t)(q4[0][c] << 4 | q4[1][c]) << (56 - 8 * c);
        }
        bits |= (uint64_t)table[0] << 37 | (uint64_t)table[1] << 34 | (uint64_t)flip << 32;
        for (int s = 0; s < 2; s++)
            for (int k = 0; k < 8; k++) {
                const int p = k_subblock_pixels[flip][s][k], position = (p & 3) * 4 + (p >> 2), index = indices[s][k];
                bits |= (uint64_t)(index >> 1) << (16 + position) | (uint64_t)(index & 1) << position;
            }
        best_error = error;
        best_block = bits;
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
    // the block's distinct values, each measured once (decoded BC4 / BC3 alpha blocks have at most eight)
    int unique[16], weight[16], slot[16], n = 0;
    for (int p = 0; p < 16; p++) {
        int j = 0;
        while (j < n && unique[j] != values[p])
            j++;
        if (j == n) {
            unique[n] = values[p];
            weight[n++] = 0;
        }
        weight[j]++;
        slot[p] = j;
    }
    // eight values a vector (the last one repeated in the spare lanes, which count for nothing)
    const int chunks = (n + 7) / 8;
    v8s16 lanes[2];
    for (int c = 0; c < chunks; c++)
        for (int l = 0; l < 8; l++)
            lanes[c][l] = (int16_t)unique[8 * c + l < n ? 8 * c + l : n - 1];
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
        // each value's nearest reconstruction (the first on a tie), all lanes at once
        uint32_t error = 0;
        int chosen[16];
        for (int c = 0; c < chunks; c++) {
            v8s16 nearest = {}, index = {};
            for (int i = 0; i < 8; i++) {
                const v8s16 d = (int16_t)recon[i] - lanes[c];
                const v8s16 sign = d >> 15;
                const v8s16 distance = (d ^ sign) - sign;
                const v8s16 closer = i == 0 ? ~v8s16{} : distance < nearest;
                nearest = (nearest & ~closer) | (distance & closer);
                index = (index & ~closer) | ((v8s16){} + (int16_t)i & closer);
            }
            for (int l = 0; l < 8 && 8 * c + l < n; l++) {
                const int u = 8 * c + l, e = nearest[l];
                chosen[u] = index[l];
                error += (uint32_t)(e * e * weight[u]);
            }
        }
        if (error < best_error) {
            uint64_t bits = 0;
            for (int p = 0; p < 16; p++) {
                const int x = p & 3, y = p >> 2, k = x * 4 + y; // column-major, first pixel most significant
                bits |= (uint64_t)chosen[slot[p]] << (45 - 3 * k);
            }
            best_error = error;
            best_block = (uint64_t)base << 56 | (uint64_t)mult << 52 | (uint64_t)t << 48 | bits;
        }
    }
    store_be64(out, best_block);
}

} // namespace etc
