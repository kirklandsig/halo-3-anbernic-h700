// port/sdk/d3d/gles_bcn.h (H700 port): the BC decoder of an earlier H700 GLES port of ours, as is (the GLES backend
// decodes the BC formats the Mali lacks).
// BC1-BC5 and BC7 (DXT1/3/5, RGTC1/2, BPTC) blocks decoded to RGBA8: the Mali takes none of them, and game textures
// use them (DXT5 sRGB, DXT1 sRGB, RGTC1 and BPTC sRGB in the port it was written for). Checked against Pillow's decoders (the BC7 partition and anchor tables come from it).
#pragma once
#include <stdint.h>
#include <string.h>

// The block kind of an NVN format (1-5: BC1-BC5, 7: BC7), 0 for the rest (the SNORM RGTCs, BC6H, everything else).
// *opaque (when not NULL): RGB DXT1, whose punch-through texels are black but not transparent.
static int bc_kind(int f, int *opaque) {
    if (opaque) *opaque = f == 0x41 || f == 0x45;
    switch (f) {
    case 0x41: case 0x42: case 0x45: case 0x46: return 1;   // RGB/RGBA DXT1, and sRGB
    case 0x43: case 0x47: return 2;                         // DXT3
    case 0x44: case 0x48: return 3;                         // DXT5
    case 0x49: return 4;                                    // RGTC1 UNORM
    case 0x4B: return 5;                                    // RGTC2 UNORM
    case 0x4D: case 0x4E: return 7;                         // BPTC UNORM, sRGB
    default: return 0;
    }
}

static void bc_rgb565(unsigned c, uint8_t *o) {
    unsigned r = c >> 11 & 31, g = c >> 5 & 63, b = c & 31;
    o[0] = (uint8_t)(r << 3 | r >> 2), o[1] = (uint8_t)(g << 2 | g >> 4), o[2] = (uint8_t)(b << 3 | b >> 2), o[3] = 255;
}

// A DXT colour block; four: always the four-colour mode (DXT3, DXT5), else c0 <= c1 has a transparent black.
static void bc1_block(const uint8_t *b, uint8_t px[16][4], int four) {
    uint8_t c[4][4];
    unsigned c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    bc_rgb565(c0, c[0]), bc_rgb565(c1, c[1]);
    for (int k = 0; k < 3; k++) {
        if (c0 > c1 || four)
            c[2][k] = (uint8_t)((2 * c[0][k] + c[1][k]) / 3), c[3][k] = (uint8_t)((c[0][k] + 2 * c[1][k]) / 3);
        else
            c[2][k] = (uint8_t)((c[0][k] + c[1][k]) / 2), c[3][k] = 0;
    }
    c[2][3] = 255, c[3][3] = c0 > c1 || four ? 255 : 0;
    uint32_t idx = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; i++) memcpy(px[i], c[idx >> 2 * i & 3], 4);
}

// A DXT5 alpha / RGTC channel block into channel ch of px.
static void bc_channel(const uint8_t *b, uint8_t px[16][4], int ch) {
    unsigned a0 = b[0], a1 = b[1];
    uint8_t v[8] = {(uint8_t)a0, (uint8_t)a1};
    if (a0 > a1) {
        for (unsigned i = 1; i < 7; i++) v[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
    } else {
        for (unsigned i = 1; i < 5; i++) v[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5);
        v[6] = 0, v[7] = 255;
    }
    uint64_t idx = 0;
    for (int i = 0; i < 6; i++) idx |= (uint64_t)b[2 + i] << 8 * i;
    for (int i = 0; i < 16; i++) px[i][ch] = v[idx >> 3 * i & 7];
}

static const uint16_t bc7_part2[64] = {
    0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8, 0xec80, 0xc800, 0xffec, 0xfe80, 0xe800, 0xffe8, 0xff00, 0xfff0,
    0xf000, 0xf710, 0x008e, 0x7100, 0x08ce, 0x008c, 0x7310, 0x3100, 0x8cce, 0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0,
    0x718e, 0x399c, 0xaaaa, 0xf0f0, 0x5a5a, 0x33cc, 0x3c3c, 0x55aa, 0x9696, 0xa55a, 0x73ce, 0x13c8, 0x324c, 0x3bdc, 0x6996,
    0xc33c, 0x9966, 0x0660, 0x0272, 0x04e4, 0x4e40, 0x2720, 0xc936, 0x936c, 0x39c6, 0x639c, 0x9336, 0x9cc6, 0x817e, 0xe718,
    0xccf0, 0x0fcc, 0x7744, 0xee22};
static const uint32_t bc7_part3[64] = {
    0xaa685050, 0x6a5a5040, 0x5a5a4200, 0x5450a0a8, 0xa5a50000, 0xa0a05050, 0x5555a0a0, 0x5a5a5050, 0xaa550000, 0xaa555500,
    0xaaaa5500, 0x90909090, 0x94949494, 0xa4a4a4a4, 0xa9a59450, 0x2a0a4250, 0xa5945040, 0x0a425054, 0xa5a5a500, 0x55a0a0a0,
    0xa8a85454, 0x6a6a4040, 0xa4a45000, 0x1a1a0500, 0x0050a4a4, 0xaaa59090, 0x14696914, 0x69691400, 0xa08585a0, 0xaa821414,
    0x50a4a450, 0x6a5a0200, 0xa9a58000, 0x5090a0a8, 0xa8a09050, 0x24242424, 0x00aa5500, 0x24924924, 0x24499224, 0x50a50a50,
    0x500aa550, 0xaaaa4444, 0x66660000, 0xa5a0a5a0, 0x50a050a0, 0x69286928, 0x44aaaa44, 0x66666600, 0xaa444444, 0x54a854a8,
    0x95809580, 0x96969600, 0xa85454a8, 0x80959580, 0xaa141414, 0x96960000, 0xaaaa1414, 0xa05050a0, 0xa0a5a5a0, 0x96000000,
    0x40804080, 0xa9a8a9a8, 0xaaaaaa44, 0x2a4a5254};
static const uint8_t bc7_anchor2[64] = {
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2,
    15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15};
static const uint8_t bc7_anchor3[64][2] = {
    {3, 15}, {3, 8}, {15, 8}, {15, 3}, {8, 15}, {3, 15}, {15, 3}, {15, 8}, {8, 15}, {8, 15}, {6, 15}, {6, 15},
    {6, 15}, {5, 15}, {3, 15}, {3, 8}, {3, 15}, {3, 8}, {8, 15}, {15, 3}, {3, 15}, {3, 8}, {6, 15}, {10, 8},
    {5, 3}, {8, 15}, {8, 6}, {6, 10}, {8, 15}, {5, 15}, {15, 10}, {15, 8}, {8, 15}, {15, 3}, {3, 15}, {5, 10},
    {6, 10}, {10, 8}, {8, 9}, {15, 10}, {15, 6}, {3, 15}, {15, 8}, {5, 15}, {15, 3}, {15, 6}, {15, 6}, {15, 8},
    {3, 15}, {15, 3}, {5, 15}, {5, 15}, {5, 15}, {8, 15}, {5, 15}, {10, 15}, {5, 15}, {10, 15}, {8, 15}, {13, 15},
    {15, 3}, {12, 15}, {3, 15}, {3, 8}};
// Per mode: subsets, partition bits, rotation bits, index-selection bits, colour bits, alpha bits, a p-bit per
// endpoint, a p-bit per subset, index bits, second index bits.
static const struct { uint8_t ns, pb, rb, isb, cb, ab, epb, spb, ib, ib2; } bc7_modes[8] = {
    {3, 4, 0, 0, 4, 0, 1, 0, 3, 0}, {2, 6, 0, 0, 6, 0, 0, 1, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 0, 2, 0},
    {2, 6, 0, 0, 7, 0, 1, 0, 2, 0}, {1, 0, 2, 1, 5, 6, 0, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 0, 2, 2},
    {1, 0, 0, 0, 7, 7, 1, 0, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 0, 2, 0}};

static unsigned bc7_bits(const uint8_t *b, unsigned *pos, unsigned n) {
    unsigned v = 0;
    for (unsigned i = 0; i < n; i++, (*pos)++) v |= (unsigned)(b[*pos >> 3] >> (*pos & 7) & 1) << i;
    return v;
}
static uint8_t bc7_expand(unsigned v, unsigned n) { v <<= 8 - n; return (uint8_t)(v | v >> n); }
static uint8_t bc7_lerp(unsigned e0, unsigned e1, unsigned bits, unsigned i) {
    static const uint8_t w2[4] = {0, 21, 43, 64}, w3[8] = {0, 9, 18, 27, 37, 46, 55, 64},
                         w4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    unsigned w = bits == 2 ? w2[i] : bits == 3 ? w3[i] : w4[i];
    return (uint8_t)(((64 - w) * e0 + w * e1 + 32) >> 6);
}

static void bc7_block(const uint8_t *b, uint8_t px[16][4]) {
    unsigned m = 0;
    while (m < 8 && !(b[0] >> m & 1)) m++;
    if (m == 8) { memset(px, 0, 64); return; }   // a reserved mode: transparent black
    const unsigned ns = bc7_modes[m].ns, cb = bc7_modes[m].cb, ab = bc7_modes[m].ab, ib = bc7_modes[m].ib,
                   ib2 = bc7_modes[m].ib2;
    unsigned pos = m + 1;
    unsigned part = bc7_bits(b, &pos, bc7_modes[m].pb), rot = bc7_bits(b, &pos, bc7_modes[m].rb),
             isb = bc7_bits(b, &pos, bc7_modes[m].isb);
    unsigned ep[6][4], ne = 2 * ns, nb[4] = {cb, cb, cb, ab};
    for (unsigned c = 0; c < 4; c++)
        for (unsigned e = 0; e < ne; e++) ep[e][c] = c < 3 || ab ? bc7_bits(b, &pos, nb[c]) : 255;
    if (bc7_modes[m].epb || bc7_modes[m].spb) {
        unsigned p[6];
        for (unsigned e = 0; e < ne; e++) p[e] = bc7_modes[m].epb || e % 2 == 0 ? bc7_bits(b, &pos, 1) : p[e - 1];
        for (unsigned e = 0; e < ne; e++)
            for (unsigned c = 0; c < 4; c++) if (c < 3 || ab) ep[e][c] = ep[e][c] << 1 | p[e];
        for (unsigned c = 0; c < 4; c++) nb[c]++;
    }
    for (unsigned e = 0; e < ne; e++)
        for (unsigned c = 0; c < 4; c++) if (c < 3 || ab) ep[e][c] = bc7_expand(ep[e][c], nb[c]);
    unsigned a1 = ns == 2 ? bc7_anchor2[part] : ns == 3 ? bc7_anchor3[part][0] : 0, a2 = ns == 3 ? bc7_anchor3[part][1] : 0;
    unsigned sub[16], i1[16], i2[16] = {0};
    for (unsigned i = 0; i < 16; i++) {
        sub[i] = ns == 2 ? bc7_part2[part] >> i & 1 : ns == 3 ? bc7_part3[part] >> 2 * i & 3 : 0;
        i1[i] = bc7_bits(b, &pos, ib - (i == 0 || (ns > 1 && i == a1) || (ns == 3 && i == a2)));
    }
    for (unsigned i = 0; ib2 && i < 16; i++) i2[i] = bc7_bits(b, &pos, ib2 - (i == 0));
    for (unsigned i = 0; i < 16; i++) {
        const unsigned *e0 = ep[2 * sub[i]], *e1 = ep[2 * sub[i] + 1];
        unsigned ci = i1[i], cbits = ib, ai = i1[i], abits = ib;
        if (ib2) {
            if (isb) ci = i2[i], cbits = ib2;
            else ai = i2[i], abits = ib2;
        }
        for (unsigned c = 0; c < 3; c++) px[i][c] = bc7_lerp(e0[c], e1[c], cbits, ci);
        px[i][3] = ab ? bc7_lerp(e0[3], e1[3], abits, ai) : 255;
        if (rot) { uint8_t t = px[i][3]; px[i][3] = px[i][rot - 1], px[i][rot - 1] = t; }
    }
}

// The blocks of a w x h level (linear, rows of blocks) as RGBA8 texels into out (w x h x 4). kind: bc_kind's.
static void bc_decode(int kind, int opaque, const uint8_t *src, uint32_t w, uint32_t h, uint8_t *out) {
    const unsigned bsize = kind == 1 || kind == 4 ? 8 : 16;
    uint32_t bx = (w + 3) / 4, by = (h + 3) / 4;
    for (uint32_t y = 0; y < by; y++)
        for (uint32_t x = 0; x < bx; x++, src += bsize) {
            uint8_t px[16][4];
            switch (kind) {
            case 1: bc1_block(src, px, 0); break;
            case 2:
                bc1_block(src + 8, px, 1);
                for (int i = 0; i < 16; i++) px[i][3] = (uint8_t)((src[i / 2] >> 4 * (i & 1) & 15) * 17);
                break;
            case 3: bc1_block(src + 8, px, 1), bc_channel(src, px, 3); break;
            case 4:   // R as grey, like R8 (texels_rgba8)
                bc_channel(src, px, 0);
                for (int i = 0; i < 16; i++) px[i][1] = px[i][2] = px[i][0], px[i][3] = 255;
                break;
            case 5:
                bc_channel(src, px, 0), bc_channel(src + 8, px, 1);
                for (int i = 0; i < 16; i++) px[i][2] = 0, px[i][3] = 255;
                break;
            default: bc7_block(src, px); break;
            }
            for (int i = 0; i < 16; i++) {
                uint32_t tx = x * 4 + (uint32_t)(i & 3), ty = y * 4 + (uint32_t)(i >> 2);
                if (tx >= w || ty >= h) continue;
                uint8_t *o = out + 4 * ((size_t)ty * w + tx);
                memcpy(o, px[i], 4);
                if (opaque) o[3] = 255;
            }
        }
}
