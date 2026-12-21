// The parts of a mesh draw that can reach the picture (the H700 port; null_device.cpp, HALO3_MESH_CULL).
//
// The game culls whole objects and structure parts by their bounding volumes. At 360x360 that leaves many of the
// triangles it draws outside the picture (The Covenant: 110K of 165K a pass, Sierra 117: 126K of 232K), and each still
// costs its vertices' position shading, a third of the draws nothing but that and their draw call. render_mesh_part
// says which vertex format a draw has; its indices are cut into runs of 64 triangles, each run's box is worked out once,
// and a draw takes the runs whose box reaches inside the side planes of the view projection the vertex shader itself
// reads (c0..c3), with the node matrices (c16..) and the position scale and offset (c12, c13) of that moment. Every pass
// of a frame has the same constants, so it draws the same runs (the lighting pass tests depth EQUAL).
//
// Positions (rasterizer_resource_definitions.cpp): world and flat world FLOAT3, not compressed; rigid and flat rigid
// USHORT4N, scaled and moved by c12 / c13, then the node at c16; skinned and flat skinned the same with up to four nodes
// a vertex (a run is hidden when every node it uses puts its box outside one and the same plane).
//
// The models' own coarsest level is still two thousand triangles for a Covenant ten pixels high (a quarter of what is
// left after the above in a fight, most under half a pixel). A part that small takes a list of its own triangles with
// the vertices of each cell of a grid made one, the cell HALO3_MESH_LOD pixels or less (mesh_small). The vertices stay
// the mesh's, so shaders, constants and skinning are untouched, and every pass takes the same list. Not for the world's
// own formats: their parts are large.

typedef float mesh_lanes __attribute__((vector_size(16)));
typedef int mesh_mask __attribute__((vector_size(16)));

const uint32_t k_mesh_run_triangles = 64u;  // (even: a strip cut there keeps its winding)
const uint32_t k_mesh_run_nodes = 8u;
const uint32_t k_mesh_gap_triangles = 256u; // hidden triangles between two visible runs drawn along: cheaper than a draw
const uint32_t k_mesh_ranges = 12u;
const uint32_t k_mesh_nodes = 70u;          // (c16..c225)
const float k_mesh_margin = 0.02f;          // world units (6 cm) around each box
const float k_mesh_rounding = 4e-6f;        // of the coordinates (the sky's reach a million units: 4e-6 of that is 4)
const float k_mesh_guard = 1.0f / 100.0f;   // of the picture around it (the shaders move it by half a pixel: 1/360)
const uint32_t k_mesh_grids = 6u;           // 256, 128, 64, 32, 16, 8 cells along a part's longest side
const uint32_t k_mesh_small_triangles = 48u; // fewer than these are drawn as they are
const uint32_t k_mesh_slots = 8192u;        // (a level draws 2-4 thousand different parts)

struct s_mesh_box {
    float center[3], extent[3];
    uint8_t node_count; // skinned: 1..8 nodes, or 0: more than that (always drawn)
    uint8_t nodes[k_mesh_run_nodes];
};

struct s_mesh_key {
    const uint8_t *indices; // of the draw's first index
    const uint8_t *vertices; // of vertex 0 with the base vertex
    uint32_t count, stride, format; // format: kind | list << 8
};

// A part's triangles on one grid, as a list. count 0: too few saved, the part is drawn as it is.
struct s_mesh_small {
    uint16_t *indices;
    uint32_t count, serial; // serial 0: not made yet
};

struct s_mesh_entry {
    s_mesh_key key;
    uint32_t epoch, sample, index_bytes, vertex_bytes;
    uint32_t runs; // 0: drawn whole
    s_mesh_box *boxes; // the whole draw's, then each run's
    s_mesh_small *small; // k_mesh_grids, or none yet
};

struct s_mesh_range {
    uint32_t first, count; // triangles
};

// Memory the pager rewrote lately (any thread): an entry made before such a write and overlapping it is made again.
struct s_mesh_streamed {
    const uint8_t *base;
    uint32_t size;
};
const uint32_t k_mesh_streamed = 256u;
s_mesh_streamed g_mesh_streamed[k_mesh_streamed];
uint32_t g_mesh_epoch;
int g_mesh_lock;

s_mesh_entry *g_mesh_entries;
uint32_t g_mesh_entry_count;
uint32_t g_mesh_small_serial;
struct { uint32_t draws, hidden, triangles, kept, calls, built, simplified; } g_mesh_stats;

inline void mesh_lock()
{
    while (__atomic_exchange_n(&g_mesh_lock, 1, __ATOMIC_ACQUIRE) != 0) {
    }
}
inline void mesh_unlock() { __atomic_store_n(&g_mesh_lock, 0, __ATOMIC_RELEASE); }

// Whether memory of the entry was rewritten since it was made; else its epoch is the present one.
bool mesh_rewritten(s_mesh_entry &e)
{
    if (e.epoch == __atomic_load_n(&g_mesh_epoch, __ATOMIC_ACQUIRE))
        return false;
    mesh_lock();
    const uint32_t now = g_mesh_epoch;
    bool overlap = now - e.epoch > k_mesh_streamed;
    for (uint32_t i = e.epoch; !overlap && i != now; i++) {
        const s_mesh_streamed &w = g_mesh_streamed[i % k_mesh_streamed];
        overlap = (w.base < e.key.indices + e.index_bytes && e.key.indices < w.base + w.size) ||
                  (w.base < e.key.vertices + e.vertex_bytes && e.key.vertices < w.base + w.size);
    }
    mesh_unlock();
    e.epoch = now;
    return overlap;
}

// A few words of the draw's data, for a rewrite nobody announced.
uint32_t mesh_sample(const s_mesh_key &key, uint32_t vertex_limit)
{
    uint32_t h = 2166136261u;
    const uint32_t bytes = (key.format & 3u) == 0 ? 12u : 8u;
    const uint16_t *indices = (const uint16_t *)key.indices;
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t index = indices[(uint64_t)(key.count - 1u) * i / 3u];
        uint32_t words[3] = {};
        if (index < vertex_limit)
            memcpy(words, key.vertices + (size_t)index * key.stride, bytes);
        h = ((((h ^ index) * 16777619u ^ words[0]) * 16777619u ^ words[1]) * 16777619u ^ words[2]) * 16777619u;
    }
    return h;
}

// The recording worker may still read a list: it is let finish first (a level change, a part streamed in again).
void mesh_small_free(s_mesh_entry &e)
{
    if (e.small == 0)
        return;
    port_vk_record_drain();
    for (uint32_t i = 0; i < k_mesh_grids; i++)
        free(e.small[i].indices);
    free(e.small);
    e.small = 0;
}

struct s_mesh_bounds {
    float low[3], high[3];
    uint32_t nodes[8]; // a bit a node
};

inline void mesh_bounds_clear(s_mesh_bounds &b)
{
    for (int k = 0; k < 3; k++) {
        b.low[k] = 3.4e38f;
        b.high[k] = -3.4e38f;
    }
    memset(b.nodes, 0, sizeof(b.nodes));
}

void mesh_bounds_box(const s_mesh_bounds &b, s_mesh_box &box)
{
    for (int k = 0; k < 3; k++) {
        box.center[k] = (b.low[k] + b.high[k]) * 0.5f;
        box.extent[k] = (b.high[k] - b.low[k]) * 0.5f;
        box.extent[k] += (__builtin_fabsf(box.center[k]) + box.extent[k]) * k_mesh_rounding;
    }
    uint32_t n = 0;
    for (uint32_t w = 0; w < 8; w++)
        for (uint32_t bits = b.nodes[w]; bits != 0; bits &= bits - 1u) {
            if (n < k_mesh_run_nodes)
                box.nodes[n] = (uint8_t)(w * 32u + (uint32_t)__builtin_ctz(bits));
            n++;
        }
    box.node_count = n <= k_mesh_run_nodes ? (uint8_t)n : 0u;
}

// Vertex v's position as stored (kinds 1 and 2: 0..1 of the compression box).
inline void mesh_position(const s_mesh_key &key, uint32_t kind, uint32_t index, float p[3])
{
    const uint8_t *v = key.vertices + (size_t)index * key.stride;
    if (kind == 0) {
        memcpy(p, v, 3 * sizeof(float));
        return;
    }
    uint16_t q[3];
    memcpy(q, v, sizeof(q));
    for (int k = 0; k < 3; k++)
        p[k] = (float)q[k] * (1.0f / 65535.0f);
}

// The boxes of a draw's runs. false: drawn whole, always (a restart index; an index past the vertex data).
bool mesh_build(s_mesh_entry &e, uint32_t vertex_limit)
{
    const uint32_t kind = e.key.format & 3u;
    const bool list = (e.key.format & 256u) != 0;
    const uint32_t triangles = list ? e.key.count / 3u : e.key.count - 2u;
    const uint32_t runs = (triangles + k_mesh_run_triangles - 1u) / k_mesh_run_triangles;
    const uint16_t *indices = (const uint16_t *)e.key.indices;
    uint32_t highest = 0;
    for (uint32_t i = 0; i < e.key.count; i++)
        highest = indices[i] > highest ? indices[i] : highest;
    e.vertex_bytes = (highest + 1u) * e.key.stride;
    e.runs = 0;
    free(e.boxes);
    e.boxes = 0;
    mesh_small_free(e);
    if (highest >= vertex_limit || highest == 0xffffu) // (a strip's restart)
        return false;
    s_mesh_box *boxes = (s_mesh_box *)malloc((runs + 1u) * sizeof(s_mesh_box));
    if (boxes == 0)
        return false;
    s_mesh_bounds whole;
    mesh_bounds_clear(whole);
    for (uint32_t r = 0; r < runs; r++) {
        const uint32_t step = list ? 3u : 1u, first = r * k_mesh_run_triangles * step;
        uint32_t last = first + k_mesh_run_triangles * step + (list ? 0u : 2u);
        last = last < e.key.count ? last : e.key.count;
        s_mesh_bounds b;
        mesh_bounds_clear(b);
        for (uint32_t i = first; i < last; i++) {
            const uint8_t *v = e.key.vertices + (size_t)indices[i] * e.key.stride;
            float p[3];
            mesh_position(e.key, kind, indices[i], p);
            for (int k = 0; k < 3; k++) {
                b.low[k] = p[k] < b.low[k] ? p[k] : b.low[k];
                b.high[k] = p[k] > b.high[k] ? p[k] : b.high[k];
            }
            if (kind == 2)
                for (int k = 0; k < 4; k++)
                    if (v[28 + k] != 0) // (indices and weights: the same byte order)
                        b.nodes[v[24 + k] >> 5] |= 1u << (v[24 + k] & 31u);
        }
        mesh_bounds_box(b, boxes[r + 1]);
        for (int k = 0; k < 3; k++) {
            whole.low[k] = b.low[k] < whole.low[k] ? b.low[k] : whole.low[k];
            whole.high[k] = b.high[k] > whole.high[k] ? b.high[k] : whole.high[k];
        }
        for (int k = 0; k < 8; k++)
            whole.nodes[k] |= b.nodes[k];
    }
    mesh_bounds_box(whole, boxes[0]);
    e.boxes = boxes;
    e.runs = runs;
    g_mesh_stats.built++;
    return true;
}

s_mesh_entry *mesh_entry(const s_mesh_key &key, uint32_t vertex_limit)
{
    if (g_mesh_entries == 0 &&
        (g_mesh_entries = (s_mesh_entry *)calloc(k_mesh_slots, sizeof(s_mesh_entry))) == 0)
        return 0;
    if (g_mesh_entry_count > k_mesh_slots * 3u / 4u) { // (another level's: start again)
        for (uint32_t i = 0; i < k_mesh_slots; i++) {
            free(g_mesh_entries[i].boxes);
            mesh_small_free(g_mesh_entries[i]);
        }
        memset(g_mesh_entries, 0, k_mesh_slots * sizeof(s_mesh_entry));
        g_mesh_entry_count = 0;
    }
    uint64_t h = ((uint64_t)(size_t)key.indices ^ ((uint64_t)(size_t)key.vertices << 17)) * 0x9e3779b97f4a7c15ull;
    h = (h ^ (h >> 29) ^ key.count ^ ((uint64_t)key.format << 40)) * 0xbf58476d1ce4e5b9ull;
    for (uint32_t i = (uint32_t)(h >> 40);; i++) {
        s_mesh_entry &e = g_mesh_entries[i & (k_mesh_slots - 1u)];
        if (e.key.indices != 0 && (e.key.indices != key.indices || e.key.vertices != key.vertices ||
                                   e.key.count != key.count || e.key.stride != key.stride || e.key.format != key.format))
            continue;
        const bool fresh = e.key.indices == 0;
        if (fresh) {
            e.key = key;
            e.index_bytes = key.count * 2u;
            g_mesh_entry_count++;
        }
        const uint32_t epoch = __atomic_load_n(&g_mesh_epoch, __ATOMIC_ACQUIRE);
        if (fresh || mesh_rewritten(e) || (e.runs != 0 && e.sample != mesh_sample(key, vertex_limit))) {
            e.epoch = epoch;
            e.sample = mesh_build(e, vertex_limit) ? mesh_sample(key, vertex_limit) : 0u;
        }
        return &e;
    }
}

// How unlike two vertices' texture coordinates and normals are: 1 is a tenth of the texture's range, or 45 degrees.
inline float mesh_unlike(const s_mesh_key &key, uint32_t a, uint32_t b)
{
    const uint8_t *const va = key.vertices + (size_t)a * key.stride, *const vb = key.vertices + (size_t)b * key.stride;
    uint16_t ta[2], tb[2];
    uint32_t na, nb;
    memcpy(ta, va + 8, sizeof(ta)); // USHORT2N
    memcpy(tb, vb + 8, sizeof(tb));
    memcpy(&na, va + 12, sizeof(na)); // DHEN3N: 11, 11 and 10 bits
    memcpy(&nb, vb + 12, sizeof(nb));
    float texture = 0.0f, normal = 0.0f;
    for (int k = 0; k < 2; k++) {
        const float d = ((float)ta[k] - (float)tb[k]) * (10.0f / 65535.0f);
        texture += d * d;
    }
    for (int k = 0; k < 3; k++) {
        const int left = k == 0 ? 21 : k == 1 ? 10 : 0, right = k == 2 ? 22 : 21;
        const float d = (float)(((int)(na << left) >> right) - ((int)(nb << left) >> right)) * (k == 2 ? 1.0f / 511.0f : 1.0f / 1023.0f);
        normal += d * d;
    }
    return texture > normal * 1.7f ? texture : normal * 1.7f;
}

// The part's triangles on a grid of `cells` along its longest side (scale: the stored positions' to the world's). Each
// cell keeps one position, that of most vertices (a seam of the texture has several with one position), and a vertex
// becomes the one there most like it. Where none is like it, a triangle wider than a cell or two keeps its own.
void mesh_make_small(const s_mesh_entry &e, uint32_t cells, const float scale[3], s_mesh_small &out)
{
    const uint32_t kind = e.key.format & 3u, k_none = 0xffffu;
    const bool list = (e.key.format & 256u) != 0;
    const uint32_t triangles = list ? e.key.count / 3u : e.key.count - 2u, vertices = e.vertex_bytes / e.key.stride;
    const uint16_t *indices = (const uint16_t *)e.key.indices;
    const s_mesh_box &box = e.boxes[0];
    out.serial = ++g_mesh_small_serial;
    if (triangles > 65536u) // (no part that small has them)
        return;
    uint32_t slots = 64u;
    while (slots < vertices * 2u) // (at most 65535)
        slots *= 2u;
    uint32_t *const cell_key = (uint32_t *)calloc(1, slots * (4u + 2u + 2u) + vertices * (4u + 5u * 2u) + triangles * 6u);
    if (cell_key == 0)
        return;
    uint32_t *const cell_of = cell_key + slots; // a vertex's cell; 0: not used
    uint16_t *const cell_vertex = (uint16_t *)(cell_of + vertices), *const place_vertex = cell_vertex + slots,
                    *const place_of = place_vertex + slots, *const next = place_of + vertices, *const shared = next + vertices,
                    *const merged = shared + vertices, *const unlike = merged + vertices, *const made = unlike + vertices;
    memset(place_vertex, 0xff, slots * 2u);
    float longest = 0.0f, low[3], per_cell[3];
    for (int k = 0; k < 3; k++) {
        const float side = 2.0f * box.extent[k] * __builtin_fabsf(scale[k]);
        longest = side > longest ? side : longest;
    }
    for (int k = 0; k < 3; k++) {
        low[k] = box.center[k] - box.extent[k];
        per_cell[k] = longest > 0.0f ? __builtin_fabsf(scale[k]) * (float)cells / longest : 0.0f;
    }
    const auto cell_slot = [&](uint32_t cell) {
        uint32_t i = cell * 0x9e3779b1u;
        for (i ^= i >> 15;; i++) {
            i &= slots - 1u;
            if (cell_key[i] == 0 || cell_key[i] == cell)
                return i;
        }
    };
    // the vertices of one position (and limb) in a ring (next) around the first of them (place_of), and each cell's fullest
    for (uint32_t n = 0; n < e.key.count; n++) {
        const uint32_t index = indices[n];
        if (index >= vertices) { // (the pager is writing them at this moment: the next frame makes the entry anew)
            free(cell_key);
            return;
        }
        if (cell_of[index] != 0)
            continue;
        const uint8_t *v = e.key.vertices + (size_t)index * e.key.stride;
        float p[3];
        mesh_position(e.key, kind, index, p);
        uint32_t cell = 0;
        for (int k = 0; k < 3; k++) {
            const int c = (int)((p[k] - low[k]) * per_cell[k]);
            cell = cell << 8 | (uint32_t)(c < 0 ? 0 : c > 255 ? 255 : c);
        }
        uint32_t limb = 0;
        if (kind == 2) { // (two limbs that touch in the rest pose stay two)
            uint32_t best = 0;
            for (uint32_t k = 1; k < 4; k++)
                best = v[28 + k] > v[28 + best] ? k : best;
            limb = v[24 + best] & 127u;
        }
        cell = cell | limb << 24 | 1u << 31;
        cell_of[index] = cell;
        uint32_t words[2];
        memcpy(words, v, sizeof(words));
        uint32_t i = (words[0] * 0x9e3779b1u ^ (words[1] & 0xffffu) * 0x85ebca6bu ^ limb) * 0xc2b2ae35u;
        for (i ^= i >> 15;; i++) {
            i &= slots - 1u;
            const uint32_t first = place_vertex[i];
            if (first == k_none) {
                place_vertex[i] = place_of[index] = next[index] = (uint16_t)index;
                break;
            }
            if (cell_of[first] == cell && memcmp(e.key.vertices + (size_t)first * e.key.stride, v, 6) == 0) {
                place_of[index] = (uint16_t)first;
                next[index] = next[first];
                next[first] = (uint16_t)index;
                break;
            }
        }
        const uint32_t place = place_of[index], slot = cell_slot(cell);
        shared[place]++;
        if (cell_key[slot] == 0 || shared[place] > shared[cell_vertex[slot]]) {
            cell_key[slot] = cell;
            cell_vertex[slot] = (uint16_t)place;
        }
    }
    for (uint32_t index = 0; index < vertices; index++) {
        if (cell_of[index] == 0)
            continue;
        const uint32_t place = cell_vertex[cell_slot(cell_of[index])];
        uint32_t best = index;
        float least = 0.0f;
        if (place_of[index] != place) {
            best = place;
            least = mesh_unlike(e.key, index, place);
            for (uint32_t i = next[place]; i != place; i = next[i]) {
                const float d = mesh_unlike(e.key, index, i);
                if (d < least) {
                    least = d;
                    best = i;
                }
            }
        }
        merged[index] = (uint16_t)best;
        unlike[index] = least > 1.0f;
    }
    // A triangle wider than a cell or two keeps its unlike vertices where they are, and so do all others they are in.
    uint32_t n = 0;
    for (uint32_t t = 0; t < triangles; t++) {
        const uint32_t first = list ? t * 3u : t, odd = list ? 0u : t & 1u;
        const uint32_t v[3] = { indices[first], indices[first + 1u + odd], indices[first + 2u - odd] };
        if (v[0] >= vertices || v[1] >= vertices || v[2] >= vertices)
            continue;
        const uint32_t a = cell_of[v[0]], b = cell_of[v[1]], c = cell_of[v[2]];
        if (a == b || b == c || a == c) // (a repeated index, too)
            continue;
        uint32_t wide = 0;
        for (uint32_t k = 0; k < 24u; k += 8u) {
            const int x = (int)(a >> k & 255u), y = (int)(b >> k & 255u), z = (int)(c >> k & 255u);
            const int high = x > y ? (x > z ? x : z) : (y > z ? y : z), lowest = x < y ? (x < z ? x : z) : (y < z ? y : z);
            wide |= (uint32_t)(high - lowest > 2);
        }
        for (uint32_t k = 0; k < 3u; k++) {
            if (wide != 0 && unlike[v[k]] != 0)
                merged[v[k]] = (uint16_t)v[k];
            made[n++] = (uint16_t)v[k];
        }
    }
    for (uint32_t i = 0; i < n; i++)
        made[i] = merged[made[i]];
    if (n != 0 && n / 3u <= triangles / 2u && (out.indices = (uint16_t *)malloc(n * 2u)) != 0) {
        memcpy(out.indices, made, n * 2u);
        out.count = n;
        g_mesh_stats.simplified++;
    }
    free(cell_key);
}

// Four planes a row: a point is outside plane i when x[i] * px + y[i] * py + z[i] * pz + w[i] < 0.
struct s_mesh_planes {
    mesh_lanes x, y, z, w;
};

inline mesh_lanes mesh_splat(float f) { const mesh_lanes v = { f, f, f, f }; return v; }
inline mesh_lanes mesh_abs(mesh_lanes v) { return (mesh_lanes)((mesh_mask)v & 0x7fffffff); }

inline mesh_mask mesh_outside(const s_mesh_planes &p, const s_mesh_box &b)
{
    const mesh_lanes d = p.w + p.x * b.center[0] + p.y * b.center[1] + p.z * b.center[2] + mesh_abs(p.x) * b.extent[0] +
                         mesh_abs(p.y) * b.extent[1] + mesh_abs(p.z) * b.extent[2];
    return (mesh_mask)(d < mesh_splat(0.0f));
}
// Whether the whole box is inside all four.
inline bool mesh_inside(const s_mesh_planes &p, const s_mesh_box &b)
{
    const mesh_lanes d = p.w + p.x * b.center[0] + p.y * b.center[1] + p.z * b.center[2] - mesh_abs(p.x) * b.extent[0] -
                         mesh_abs(p.y) * b.extent[1] - mesh_abs(p.z) * b.extent[2];
    const mesh_mask in = (mesh_mask)(d >= mesh_splat(0.0f));
    return (in[0] & in[1] & in[2] & in[3]) != 0;
}
inline bool mesh_any(mesh_mask m) { return (m[0] | m[1] | m[2] | m[3]) != 0; }

// The planes in the space of the positions as stored: the node at c[16 + 3 * node], then the scale and the offset.
inline s_mesh_planes mesh_node_planes(const s_mesh_planes &world, const float (*c)[4], uint32_t node)
{
    const float *const r0 = c[16u + node * 3u], *const r1 = c[17u + node * 3u], *const r2 = c[18u + node * 3u];
    const float *const scale = c[12], *const offset = c[13];
    s_mesh_planes p;
    p.x = world.x * r0[0] + world.y * r1[0] + world.z * r2[0];
    p.y = world.x * r0[1] + world.y * r1[1] + world.z * r2[1];
    p.z = world.x * r0[2] + world.y * r1[2] + world.z * r2[2];
    const mesh_lanes tx = world.x * r0[3], ty = world.y * r1[3], tz = world.z * r2[3], ox = p.x * offset[0], oy = p.y * offset[1],
                     oz = p.z * offset[2];
    p.w = world.w + tx + ty + tz + ox + oy + oz +
          (mesh_abs(tx) + mesh_abs(ty) + mesh_abs(tz) + mesh_abs(ox) + mesh_abs(oy) + mesh_abs(oz)) * k_mesh_rounding;
    p.x = p.x * scale[0];
    p.y = p.y * scale[1];
    p.z = p.z * scale[2];
    return p;
}

// How many pixels the part's longest side covers at most, taken at the near end of its bounding sphere (skinned: of twice
// that, around one of its nodes). Unknown, or the camera is inside: 1e9. scale: the model's, for mesh_small. across_all:
// that size of its box's diagonal (a part on the slant is no longer).
float mesh_pixels(const s_mesh_entry &e, const s_port_vk_draw &draw, const float (*c)[4], float scale[3], float &across_all)
{
    const float k_unknown = 1e9f;
    const uint32_t kind = e.key.format & 3u;
    across_all = k_unknown;
    if (kind == 0) // (a level's own walls and ground)
        return k_unknown;
    const s_mesh_box &box = e.boxes[0];
    float p[3];
    if (kind == 2u && e.boxes[1].node_count == 0)
        return k_unknown;
    const uint32_t node = kind == 2u ? e.boxes[1].nodes[0] : 0u;
    if (node >= k_mesh_nodes)
        return k_unknown;
    const float *const r0 = c[16u + node * 3u], *const r1 = c[17u + node * 3u], *const r2 = c[18u + node * 3u];
    float q[3];
    for (int k = 0; k < 3; k++) {
        scale[k] = c[12][k];
        q[k] = box.center[k] * scale[k] + c[13][k];
    }
    p[0] = r0[0] * q[0] + r0[1] * q[1] + r0[2] * q[2] + r0[3];
    p[1] = r1[0] * q[0] + r1[1] * q[1] + r1[2] * q[2] + r1[3];
    p[2] = r2[0] * q[0] + r2[1] * q[1] + r2[2] * q[2] + r2[3];
    const float grow = __builtin_sqrtf(r0[0] * r0[0] + r1[0] * r1[0] + r2[0] * r2[0]), reach = kind == 2u ? 2.0f : 1.0f;
    float longest = 0.0f, radius = 0.0f;
    for (int k = 0; k < 3; k++) {
        const float side = box.extent[k] * __builtin_fabsf(scale[k]) * grow;
        longest = side > longest ? side : longest;
        radius += side * side;
    }
    const auto length = [&](int row) {
        return __builtin_sqrtf(c[row][0] * c[row][0] + c[row][1] * c[row][1] + c[row][2] * c[row][2]);
    };
    radius = __builtin_sqrtf(radius);
    const float w = c[3][0] * p[0] + c[3][1] * p[1] + c[3][2] * p[2] + c[3][3] - length(3) * radius * reach;
    const float across = length(0) * draw.viewport[2], down = length(1) * draw.viewport[3];
    const float unit = across > down ? across : down; // of 2 * longest, half the viewport a unit: at w = 1
    if (!(w > 0.0f) || !(longest * unit > 0.0f) || !__builtin_isfinite(w) || !__builtin_isfinite(radius * unit))
        return k_unknown;
    across_all = radius * unit / w;
    return longest * unit / w;
}

// The part, `size` pixels wide, on the coarsest grid whose cells are at most `pixels` wide on the screen; none: 0.
const s_mesh_small *mesh_small(s_mesh_entry &e, const float scale[3], float size, float pixels)
{
    if (size > 256.0f * pixels)
        return 0;
    uint32_t grid = 0;
    while (grid + 1u < k_mesh_grids && size <= (float)(128u >> grid) * pixels)
        grid++;
    if (e.small == 0 && (e.small = (s_mesh_small *)calloc(k_mesh_grids, sizeof(s_mesh_small))) == 0)
        return 0;
    s_mesh_small &small = e.small[grid];
    if (small.serial == 0)
        mesh_make_small(e, 256u >> grid, scale, small);
    return small.count != 0 ? &small : 0;
}

// The triangle ranges of an indexed mesh draw to submit (none: 0). vertex_type is the mesh's (0 world .. 6 flat
// skinned), constants the vertex shader's (256 float4). A part smaller than least_pixels on the screen is left out: a
// Pelican 30 pixels wide has twenty (its lights, guns, seats), each a draw in two passes. small_pixels: *small is the
// list to draw in their place, if any.
uint32_t mesh_visible_ranges(const s_port_vk_draw &draw, const float *constants, uint32_t vertex_type, DWORD primitive,
                             DWORD start, DWORD count, INT base_vertex, float least_pixels, float small_pixels,
                             const s_mesh_small **small, s_mesh_range ranges[k_mesh_ranges])
{
    const bool list = primitive == D3DPT_TRIANGLELIST;
    const uint32_t triangles = list ? count / 3u : count - 2u;
    ranges[0].first = 0;
    ranges[0].count = triangles;
    const s_port_vk_stream &stream = draw.streams[0];
    const uint32_t kind = vertex_type & 3u, needed = kind == 0 ? 12u : kind == 1 ? 16u : 32u;
    const uint64_t origin = stream.offset + (uint64_t)((long long)base_vertex * (long long)stream.stride);
    if ((!list && primitive != D3DPT_TRIANGLESTRIP) || count < 3u || vertex_type > 6u || kind == 3u ||
        draw.indices.data == 0 || draw.indices.index_size != 2u || draw.indices.big_endian || stream.data == 0 ||
        stream.big_endian || stream.stride < needed || origin >= stream.size ||
        ((uint64_t)start + count) * 2u > draw.indices.size)
        return 1;
    const s_mesh_key key = { (const uint8_t *)draw.indices.data + start * 2u, (const uint8_t *)stream.data + origin, count,
                             stream.stride, kind | (list ? 256u : 0u) };
    s_mesh_entry *const e = mesh_entry(key, (uint32_t)((stream.size - origin) / stream.stride));
    if (e == 0 || e->runs == 0)
        return 1;

    const float(*const c)[4] = (const float(*)[4])constants;
    const auto planes_of = [&](int k) {
        const float w = c[3][k] * (1.0f + k_mesh_guard);
        const mesh_lanes v = { w + c[0][k], w - c[0][k], w + c[1][k], w - c[1][k] };
        return v;
    };
    s_mesh_planes world = { planes_of(0), planes_of(1), planes_of(2), planes_of(3) };
    world.w += (mesh_abs(world.x) + mesh_abs(world.y) + mesh_abs(world.z)) * k_mesh_margin + mesh_abs(world.w) * k_mesh_rounding;
    s_mesh_planes node_planes[k_mesh_nodes];
    uint32_t nodes_done[8] = {};
    const auto hidden = [&](const s_mesh_box &box) {
        if (kind != 2u)
            return mesh_any(mesh_outside(node_planes[0], box));
        if (box.node_count == 0)
            return false;
        mesh_mask all = { -1, -1, -1, -1 };
        for (uint32_t i = 0; i < box.node_count; i++) {
            const uint32_t node = box.nodes[i];
            if (node >= k_mesh_nodes)
                return false;
            if (!(nodes_done[node >> 5] >> (node & 31u) & 1u)) {
                nodes_done[node >> 5] |= 1u << (node & 31u);
                node_planes[node] = mesh_node_planes(world, c, node);
            }
            all &= mesh_outside(node_planes[node], box);
        }
        return mesh_any(all);
    };
    if (kind != 2u)
        node_planes[0] = kind == 0 ? world : mesh_node_planes(world, c, 0);
    if (hidden(e->boxes[0]))
        return 0;
    const bool simplify = small_pixels > 0.0f && triangles >= k_mesh_small_triangles;
    if (simplify || least_pixels > 0.0f) {
        float scale[3], diagonal;
        const float size = mesh_pixels(*e, draw, c, scale, diagonal);
        if (diagonal < least_pixels)
            return 0;
        if (simplify && (*small = mesh_small(*e, scale, size, small_pixels)) != 0)
            return 1;
    }
    if (e->runs == 1u || (kind != 2u && mesh_inside(node_planes[0], e->boxes[0])))
        return 1;
    uint32_t n = 0;
    for (uint32_t r = 0; r < e->runs; r++) {
        if (hidden(e->boxes[r + 1u]))
            continue;
        const uint32_t first = r * k_mesh_run_triangles, end = first + k_mesh_run_triangles;
        if (n != 0 && (n == k_mesh_ranges || first - (ranges[n - 1u].first + ranges[n - 1u].count) <= k_mesh_gap_triangles)) {
            ranges[n - 1u].count = end - ranges[n - 1u].first;
        } else {
            ranges[n].first = first;
            ranges[n].count = k_mesh_run_triangles;
            n++;
        }
    }
    if (n != 0 && ranges[n - 1u].first + ranges[n - 1u].count > triangles)
        ranges[n - 1u].count = triangles - ranges[n - 1u].first;
    return n;
}
