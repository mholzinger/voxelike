/* make POLY=1: the hero's lit room as flat polygons.
 *
 * The rays work every pixel out; this paints surfaces. A cell that is one
 * height all over is a box: a top and the sides that stand above their
 * neighbours, each one colour, floors in two shades cell and cell about.
 * Anything else (a door, stairs, a thing on
 * the floor) and every creature is drawn as its voxel columns, each column
 * a small box. The Bestiary projects individual voxel faces instead.
 *
 * Nothing is sorted either. Ground goes down first, since ground hides
 * nothing that stands. Then what stands is drawn cell by cell, the cells
 * farthest from the eye first along each axis, which is back to front for
 * boxes on a grid whatever the perspective.
 *
 * The primary SH-2 projects the corners of the cells and lists the
 * creatures while the secondary writes the line table and clears the picture.
 * Then each draws its half of the screen in that same order. The
 * framebuffer takes no write while a fill runs, so spans are written by
 * the CPUs themselves. Rows are 512 bytes apart: a row is one 256-word
 * page, which a fill cannot cross.
 *
 * POLY=2 gives floors the bitmap the rays give them, eight by eight to a
 * cell, and no two shades. The camera does not roll, so level ground is
 * one depth along a row of the screen and a step across the row is one
 * step over the ground: a span is two adds and a look a sample, one sample
 * per pair of pixels at 112 rows or per pixel at 224. It is a quad to a cell
 * still: the floor is two tiles turn and turn about, so no two cells side
 * by side share a bitmap. The tops of walls are done the same.
 *
 * Coarse and wide repeat 112 rows. Wide resolves individual pixels
 * on voxel edges. Fine also doubles the row count and texture samples. */
#ifdef POLY
#include "mars.h"
#include "string.h"
#include "persp.h"
#include "persp_poly.h"

#include "poly_span.h"
#include "poly_visibility.h"

#define FB_H      (persp_job.rows)
#define PAGE      POLY_ROW_WORDS
#define FIRST     0x100                    /* words: after the line table */
#define BLACK     0x0101

/* The cells of a frame, and one more each way for their far corners. A
 * room of Rogue's is at most 26 by 8 with its walls, and the view has two
 * cells round that. */
#define VIEW_W_MAX 33
#define VIEW_H_MAX 14
#define FLOOR_MAX  1                       /* a slab no higher is ground: a wall is two */
#define MAX_SEEN   16                      /* creatures drawn in a frame */

#define DIVU_DVSR  (*(volatile uint32_t *)0xFFFFFF00)
#define DIVU_DVDNT (*(volatile uint32_t *)0xFFFFFF04)
#define SHARED(x)  (*(volatile __typeof__(x) *)((uintptr_t)&(x) | 0x20000000u))
#define FILL_WAIT() do { } while (MARS_VDP_FBCTL & MARS_VDP_FEN)

typedef struct { int16_t x, y; } point_t;

/* A corner of a cell on screen: its column, and focal / depth in Q17, by
 * which a height becomes a row. Zero for one too near to be shown. */
typedef struct { int32_t x; uint32_t scale; } corner_t;
static corner_t corner_grid[(VIEW_H_MAX + 1) * (VIEW_W_MAX + 1)];
/* The grid is as many corners as a room's cells have, but it is not kept
 * to a room's shape: a passage is drawn as far ahead of the eye as there
 * are corners for, whichever way the eye looks. */
#define corners_row(gy) (corner_grid + (gy) * frame.stride)

/* The frame, as the primary leaves it for both to draw from. */
static struct {
    int x0, y0, w, h;                      /* the cells in view */
    int stride;                            /* corners to a row of them */
    int eye_x, eye_y;                      /* the eye, in voxels */
    int32_t eye_h, horizon;
    int up, down;                          /* shifts that make scale Q17 */
    int32_t near;                          /* depth under which nothing is shown */
    int split;                             /* the column the two CPUs meet at */
    int pits;                              /* some cell in view is one: see is_pit() */
    int repeat;                            /* one if each row spans two scanlines */
    const vmodel_t *plinth;                 /* set only for a Bestiary frame */
    int detail;                            /* shade individual voxel edges in zoom */
#ifdef ENCOUNTER
    const uint8_t *stage_floor;
    int pool;
#endif
    int n_seen;
} frame;
static struct {
    vox_creature_t c;
    const vcol_t (*model)[CELL];
    const poly_runs_t *runs;
    uint8_t next;                          /* the next in the same cell, and one */
} seen[MAX_SEEN];
static uint8_t standing[VIEW_H_MAX * VIEW_W_MAX];   /* the first creature in a cell, and one */
static volatile uint16_t cleared, listed;
static volatile uint16_t secondary_ticks;  /* how long its half took it, by its own timer */
static int16_t split = FB_W / 2;

/* make POLY_OFF=n leaves a kind of thing undrawn, to find what it costs:
 * 1 the ground, 2 walls, 4 things drawn a column at a time, 8 all of it,
 * 16 the ledges outside walls.
 *
 * make POLY_PROF=1 keeps the time the primary CPU spends on each kind of
 * thing, in poly_prof, which a SNAP build keeps by station and
 * tools/snapbench.py prints. The clock is read twice for each thing drawn,
 * so the frame is a little slower than it is without. */
#ifndef POLY_OFF
#define POLY_OFF 0
#endif
#define OFF(n) (POLY_OFF & (n))
#ifdef POLY_PROF
#include "poly_prof.h"
__attribute__((used)) uint32_t poly_prof[PROF_KINDS];
#define PROF(kind, work) do { if (lo == 0) { uint16_t t_ = ticks(); work; poly_prof[kind] += (uint16_t)(ticks() - t_); } \
                              else { work; } } while (0)
#else
#define PROF(kind, work) do { work; } while (0)
#endif

static inline uint16_t ticks(void);
static inline uint16_t ticks(void) {
    uint8_t hi = SH2_FRT_FRCH, lo = SH2_FRT_FRCL;
    return (uint16_t)(hi << 8 | lo);
}

static uint16_t recip[256];                /* 65536 / n, from 2 */
/* By model: its height if it has one, the least height of its columns, and
 * the colours of its top and its side. */
static uint8_t model_solid[VOX_MODELS_MAX];
static uint8_t model_flat[VOX_MODELS_MAX], model_base[VOX_MODELS_MAX];
static uint8_t model_top[VOX_MODELS_MAX], model_side[VOX_MODELS_MAX];
/* A model that is a box on part of its cell and nothing on the rest, as a
 * wall is: which quarters of the cell the box is on, a bit each (west then
 * east of the north, then of the south), and in the high four bits how
 * high it is. Zero for a model that is not one. */
static uint8_t model_part[VOX_MODELS_MAX];
/* How many of a model's voxels from the bottom are what its plinth is
 * made of: a wall is a course of the plinth's brick under its cap. The
 * side of a box is in the plinth's colour that much farther up, which is
 * all the pattern a side two voxels high has. */
static uint8_t model_foot[VOX_MODELS_MAX];

#if POLY >= 2
#define TEXTURED 1
#else
#define TEXTURED 0
#endif
#define WALL_TOPS TEXTURED

/* Each SH-2 keeps its own shaded bitmaps. Single tiles repeat every
 * eight texels. An alternating floor uses a pair in map column order,
 * with the even tile first, so a whole run can share one span. */
#define TEX_PAIRS 4
#define TEX_SINGLE 4
typedef struct {
    int z;                                 /* -1 when the frame is new */
    uint32_t q;                            /* (eye - z) / focal, Q16 */
    const uint16_t *words;                 /* the bitmap in use */
    unsigned across;                       /* byte offset mask for the x coordinate */
    uint8_t next_pair, next_single;
    struct { const uint8_t *even, *odd; uint32_t light; uint16_t words[2 * CELL * CELL]; } pair[TEX_PAIRS];
    struct { const uint8_t *top; uint32_t light; uint16_t words[CELL * CELL]; } single[TEX_SINGLE];
} tex_t;
/* Q16 product rounded down, without saturation. A camera sine or
 * cosine has magnitude at most one, so it cannot overflow the map
 * offsets or voxel steps here. Keep sh2z_mul for the perspective ratio. */
static inline int32_t mul16(int32_t a, int32_t b) {
    int32_t hi, lo;
    __asm__("dmuls.l %2,%3\n\tsts mach,%0\n\tsts macl,%1\n\txtrct %0,%1"
            : "=&r"(hi), "=&r"(lo) : "r"(a), "r"(b) : "mach", "macl");
    return lo;
}

#if TEXTURED
static tex_t tex_of[2];

/* a * b >> 31, unsigned. */
static inline uint32_t mul31(uint32_t a, uint32_t b) {
    uint32_t hi, lo;
    __asm__("dmulu.l %2,%3\n\tsts mach,%0\n\tsts macl,%1\n\tshll %1\n\trotcl %0"
            : "=&r"(hi), "=&r"(lo) : "r"(a), "r"(b) : "mach", "macl", "t");
    return hi;
}

static inline int32_t divide(int32_t n, int32_t d);

/* A wall's bitmap is empty where the wall is not, and a top's edge
 * can fall a pixel into that. Take the material across the cell. */
static void shade_tile(uint16_t *words, const uint8_t *top, unsigned light) {
    for (int i = 0; i < CELL * CELL; i++) {
        unsigned v = top[i];
        if (!v && !(v = top[i ^ 4]) && !(v = top[i ^ 32])) v = top[i ^ 36];
        words[i] = (uint16_t)((v + light) * 0x0101u);
    }
}

/* Make ready to draw a bitmap at a height in a light. */
static void tex_for(tex_t *tex, const uint8_t *even, const uint8_t *odd, unsigned light, int z) {
    if (z != tex->z) {
        tex->z = z;
        tex->q = (uint32_t)divide((frame.eye_h - z) << 16, persp_job.focal);
    }
    int n = 0;
    if (even == odd) {
        /* Mask off the second tile instead of expanding a duplicate.
         * Keep single tiles from evicting the alternating floor pairs. */
        while (n < TEX_SINGLE && (tex->single[n].top != even || tex->single[n].light != light)) n++;
        if (n == TEX_SINGLE) {
            n = tex->next_single;
            tex->next_single = (uint8_t)((n + 1) % TEX_SINGLE);
            tex->single[n].top = even;
            tex->single[n].light = light;
            shade_tile(tex->single[n].words, even, light);
        }
        tex->across = 0x70;
        tex->words = tex->single[n].words;
    } else {
        while (n < TEX_PAIRS && (tex->pair[n].even != even || tex->pair[n].odd != odd ||
                                 tex->pair[n].light != light)) n++;
        if (n == TEX_PAIRS) {
            n = tex->next_pair;
            tex->next_pair = (uint8_t)((n + 1) % TEX_PAIRS);
            tex->pair[n].even = even;
            tex->pair[n].odd = odd;
            tex->pair[n].light = light;
            shade_tile(tex->pair[n].words, even, light);
            shade_tile(tex->pair[n].words + CELL * CELL, odd, light);
        }
        tex->across = 0xF0;
        tex->words = tex->pair[n].words;
    }
}
#endif

void poly_init(void) {
    for (int n = 2; n < 256; n++) recip[n] = (uint16_t)(65536u / (unsigned)n);
    for (int m = 0; m < vox_model_count; m++) {
        const vmodel_t *model = &vox_models[m];
        /* A model whose columns have no gaps needs only the neighbour
         * heights. Assembly removes whole columns, preserving that property. */
        model_solid[m] = 1;
        unsigned base = COL_MAXH, flat = model->col[0][0].h;
        const vcol_t *lowest = &model->col[0][0];
        for (int x = 0; x < CELL; x++) {
            for (int y = 0; y < CELL; y++) {
                const vcol_t *col = &model->col[x][y];
                for (int z = 0; z < col->h; z++)
                    if (vox_is_air(col->c[z])) model_solid[m] = 0;
                if (col->h != flat) flat = DETAIL;
                if (col->h < base) { base = col->h; lowest = col; }
            }
        }
        /* A box on a half or a quarter of the cell: every quarter all one
         * height or all empty, and those that stand side by side. */
        unsigned quarters = 0, high = 0, boxed = flat == DETAIL;
        const vcol_t *standing_at = 0;
        for (int x = 0; x < CELL && boxed; x++) {
            for (int y = 0; y < CELL; y++) {
                const vcol_t *col = &model->col[x][y];
                if (col->h > high) { high = col->h; standing_at = col; }
            }
        }
        for (int x = 0; x < CELL && boxed; x++) {
            for (int y = 0; y < CELL; y++) {
                unsigned h = model->col[x][y].h, bit = 1u << ((y >= CELL / 2) * 2 + (x >= CELL / 2));
                unsigned first = model->col[x & 4][y & 4].h;
                if ((h && h != high) || h != first) boxed = 0;
                if (h) quarters |= bit;
            }
        }
        if (quarters != 1 && quarters != 2 && quarters != 4 && quarters != 8 &&
            quarters != 3 && quarters != 12 && quarters != 5 && quarters != 10) boxed = 0;
        model_part[m] = boxed ? (uint8_t)(high << 4 | quarters) : 0;

        const vcol_t *middle = boxed ? standing_at : flat == DETAIL ? lowest : &model->col[3][3];
        model_flat[m] = (uint8_t)flat;
        model_base[m] = (uint8_t)base;
        model_side[m] = middle->h ? middle->c[middle->h - 1] : 0;
        model_foot[m] = 0;
        while (model_foot[m] < middle->h && middle->c[model_foot[m]] == vox_plinth[m]) model_foot[m]++;
        /* A top is patterned, and takes the colour most of it is: the two
         * floors are one pattern turned round, and must come out alike. */
        uint8_t count[256];
        unsigned most = 0;
        memset(count, 0, sizeof count);
        model_top[m] = 0;
        unsigned top_at = boxed ? high : base;
        for (int x = 0; x < CELL && top_at; x++) {
            for (int y = 0; y < CELL; y++) {
                const vcol_t *col = &model->col[x][y];
                if (col->h != top_at) continue;
                unsigned colour = col->c[top_at - 1];
                if (++count[colour] > most) { most = count[colour]; model_top[m] = (uint8_t)colour; }
            }
        }
    }
}

static inline int32_t divide(int32_t n, int32_t d) {
    DIVU_DVSR = (uint32_t)d;
    DIVU_DVDNT = (uint32_t)n;
    return (int32_t)DIVU_DVDNT;
}

/* focal / depth in Q17, for a depth in Q16 that is not under frame.near. */
static inline uint32_t scale_at(int32_t t) {
    return (uint32_t)divide((int32_t)persp_job.focal << frame.up, (int32_t)((uint32_t)t >> frame.down));
}

/* The row a height shows on at a corner. */
static inline int row_at(const corner_t *at, int z) {
    unsigned y = ((uint32_t)(frame.eye_h - z) * at->scale) >> 16;
    return frame.horizon + (int)(frame.repeat ? y >> 1 : y);
}

/* Empty sentinels above and below the view simplify the corner walk. */
static poly_extent_t occupied[MAP_H + 2];

/* One divide a corner. Depth and offset are level along a row of corners,
 * so they are stepped, not multiplied. */
static void project(void) {
    const sh2z_fx_t s = persp_job.s, c = persp_job.c;
    for (int gy = 0; gy <= frame.h; gy++) {
        /* A corner row belongs to the cells above and below it.
         * Include the far edge of the last cell in either row. */
        poly_extent_t cells = poly_corners(occupied[gy], occupied[gy + 1]);
        int begin = cells.begin, end = cells.end;
        if (begin >= end) continue;
        int32_t rx = (((frame.x0 + begin) * CELL) << 16) - persp_job.ex;
        int32_t ry = (((frame.y0 + gy) * CELL) << 16) - persp_job.ey;
        int32_t t = mul16(rx, c) + mul16(ry, s);
        int32_t u = mul16(ry, c) - mul16(rx, s);
        corner_t *at = corners_row(gy) + begin;
        for (int gx = begin; gx <= end; gx++, at++, t += CELL * c, u -= CELL * s) {
            if (t < frame.near) {
                at->scale = 0;
                continue;
            }
            at->scale = scale_at(t);
            /* A column is two pixels: twice u * focal / depth. */
            at->x = FB_W / 2 + (int32_t)(((int64_t)u * (int32_t)at->scale) >> 32);
        }
    }
}

/* Trim only empty margins so a run keeps its original endpoints.
 * Include creatures even when their centres cross an empty cell. */
static void list_cells(void) {
    vox_creature_t c;
    memset(standing, 0, sizeof standing);
    frame.n_seen = 0;
    frame.pits = 0;
    occupied[0] = occupied[frame.h + 1] = (poly_extent_t){frame.w, 0};
    for (int gy = 0; gy < frame.h; gy++) {
        int cy = frame.y0 + gy;
        const uint8_t *tiles = &vox_tile[cy][frame.x0];
        poly_extent_t row = poly_extent(tiles, frame.w);
        occupied[gy + 1] = row;
        /* Stairs need special handling along the rim of their pit. */
        if (frame.pits) continue;
        for (int cx = frame.x0 + row.begin; cx < frame.x0 + row.end; cx++) {
            if (persp_cells[cy][cx].ground != DETAIL || model_part[vox_tile[cy][cx]]) continue;
            unsigned lift = vox_lift[cy][cx];
            if ((cx > 0 && vox_lift[cy][cx - 1] > lift) || (cx + 1 < MAP_W && vox_lift[cy][cx + 1] > lift) ||
                (cy > 0 && vox_lift[cy - 1][cx] > lift) || (cy + 1 < MAP_H && vox_lift[cy + 1][cx] > lift)) {
                frame.pits = 1;
                break;
            }
        }
    }
    if (persp_actors_hidden()) return;
    for (int i = 0; vox_creature(i, &c) && frame.n_seen < MAX_SEEN; i++) {
        int cx = ((c.x + CELL / 2) >> 3) - frame.x0, cy = ((c.y + CELL / 2) >> 3) - frame.y0;
        if ((unsigned)cx >= (unsigned)frame.w || (unsigned)cy >= (unsigned)frame.h) continue;
        poly_include(&occupied[cy + 1], cx);
        int n = frame.n_seen++;
        seen[n].c = c;
        seen[n].model = persp_creature_model(&c, &seen[n].runs);
        seen[n].next = standing[cy * frame.w + cx];
        standing[cy * frame.w + cx] = (uint8_t)(n + 1);
    }
}

static inline int32_t slope(int dx, int dy) {
    return dy == 1 ? dx << 16 : dy < 256 ? dx * (int32_t)recip[dy] : (dx << 16) / dy;
}

/* Texture coordinates wrap unsigned. Scaling Q16 by 16 and 2 puts
 * the column and row bits directly in their byte-offset positions in
 * the high words. Each shaded texel holds the same byte twice. */
#define TEX_LOOKUP \
    "\tswap.w\t%[u],%[row]\n" \
    "\tand\t%[across],%[row]\n" \
    "\tswap.w\t%[v],r0\n" \
    "\tand\t#14,r0\n" \
    "\tor\t%[row],r0\n" \
    "\tmov.w\t@(r0,%[tex]),r0\n"

/* Advance u during the load delay and v in the loop branch slot. */
#define TEX_STEP(store) TEX_LOOKUP \
    "\tadd\t%[du],%[u]\n" \
    "\t" store "\tr0,@-%[at]\n"
#define TEX_NEXT(store) TEX_STEP(store) "\tadd\t%[dv],%[v]\n"
#define TEX_LAST(store) TEX_STEP(store) \
    "\tdt\t%[n]\n" \
    "\tbf.s\t1b\n" \
    "\tadd\t%[dv],%[v]\n"

/* A convex quad, clockwise: from the top point the right side goes on
 * through the points and the left side goes back through them. A span is
 * the pixels from left up to, not including, right, kept to the columns
 * from lo up to hi. clip is known where this is expanded, so a quad that
 * is all inside pays for no clipping. */
static inline __attribute__((always_inline)) void fill_as(const point_t *p, int top, int y_end,
        unsigned colour, int clip, int lo, int hi, const tex_t *tex, int repeat, int edge) {
    (void)repeat;
    (void)tex;
    int y = p[top].y;
    int last_left = p[top].x, last_right = last_left;
    if (clip && y_end > FB_H) y_end = FB_H;

    int li = top, ri = top, lh = 0, rh = 0;
    int32_t xl = 0, xr = 0, dl = 0, dr = 0;
#if TEXTURED
    /* Held here: a byte written to the picture could be any of them. */
    const uint32_t across = tex ? tex->across : 0;
    const uint16_t *const texels = tex ? tex->words : 0;
    /* The 112-row modes sample the odd entries, midway down
     * each pair of scanlines. Fine uses all 224 entries. */
    const uint32_t *const rows = persp_rows + repeat;
    const uint32_t q = tex ? tex->q : 0;
    const int32_t cos = persp_job.c, sin = persp_job.s;
    const uint32_t far_u = 32 * (uint32_t)persp_job.focal, far_v = 4 * (uint32_t)persp_job.focal;
    const uint32_t eye_u = (uint32_t)persp_job.ex * 16, eye_v = (uint32_t)persp_job.ey * 2;
#endif
    while (y < y_end) {
        while (lh == 0) {
            int from = li;
            li = (li - 1) & 3;
            lh = p[li].y - p[from].y;
            xl = p[from].x << 16;
            if (lh > 0) dl = slope(p[li].x - p[from].x, lh);
            else if (lh < 0) return;
        }
        while (rh == 0) {
            int from = ri;
            ri = (ri + 1) & 3;
            rh = p[ri].y - p[from].y;
            xr = p[from].x << 16;
            if (rh > 0) dr = slope(p[ri].x - p[from].x, rh);
            else if (rh < 0) return;
        }
        int n = lh < rh ? lh : rh;
        lh -= n; rh -= n;
        if (clip) {
            if (y + n > y_end) n = y_end - y;
            if (y < 0) {
                int skip = -y < n ? -y : n;
                xl += dl * skip; xr += dr * skip;
                y += skip; n -= skip;
            }
        }
        uint8_t *line = (uint8_t *)persp_job.fb + (FIRST + y * PAGE) * 2;
#if TEXTURED
        int row = y;
#endif
        y += n;
        for (; n > 0; n--, line += PAGE * 2) {
            int left = xl >> 16, right = xr >> 16;
            xl += dl; xr += dr;
            /* Own the shared contour once. Where the left edge recedes,
             * the adjacent face already inks that step on its right.
             * Compare unclipped spans so the CPU split stays invisible. */
            if (edge) {
                int start = left < lo ? lo : left;
                int end = right > hi ? hi : right;
                int inner = last_left == left ? left + 1 : last_left;
                unsigned shade = colour & 7;
                uint8_t ink = (uint8_t)(colour - 1);
                for (int x = start; x < end; x++)
                    line[x] = x < inner || x >= last_right ? ink : (uint8_t)colour;
                /* Light catches the inside lip of a vertical face. */
                if (shade < 7 && inner >= start && inner + 2 < right && inner < end && inner < last_right)
                    line[inner] = (uint8_t)(colour + 1);
                last_left = left;
                last_right = right;
                continue;
            }
            if (clip) {
                if (left < lo) left = lo;
                if (right > hi) right = hi;
            }
#if TEXTURED
            int at_row = row++;
#endif
            if (left >= right) continue;
#if TEXTURED
            if (tex) {
                /* Forward is (c, s) and right is (-s, c). A pixel to the
                 * right is k of right, k being the depth over twice the
                 * focal length. So with f that step of forward, pixel p,
                 * whose middle is 319 - 2p half pixels left of the
                 * picture's, is at
                 *   u = 16 (eye_x + 2 focal fx) + 8 fy (319 - 2p)
                 *   v =  2 (eye_y + 2 focal fy) -   fx (319 - 2p)
                 * The depth is the middle of the row's. One place on the
                 * row is multiplied for, the last pixel or even right
                 * end, and the rest are steps from it: a pixel to the left
                 * is two more half pixels, so two of du and of dv. */
                uint32_t scratch;
                uint32_t k = mul31(rows[repeat ? at_row * 2 : at_row], q);
                int32_t fx = mul16((int32_t)k, cos), fy = mul16((int32_t)k, sin);
                uint32_t du = (uint32_t)fy * 8, dv = 0u - (uint32_t)fx;
                int even = right & ~1;
                int first = repeat ? even : right - 1;
                uint32_t m = (uint32_t)(FB_W - 1 - 2 * first);
                uint32_t u = eye_u + (uint32_t)fx * far_u + du * m, v = eye_v + (uint32_t)fy * far_v + dv * m;
                uint8_t *at = line + right;
                if (!repeat) {
                    int count = right - left;
                    du *= 2; dv *= 2;
                    /* Native spans are nonempty. Round up to groups of
                     * four and enter at slot 4,3,2,1 for lengths mod 4
                     * of 1,2,3,0. Each shlr leaves its low bit in T,
                     * including the shift in the bt.s delay slot. */
                    __asm__ volatile(
                        "\tadd\t#3,%[n]\n"
                        "\tshlr\t%[n]\n"
                        "\tbt.s\t5f\n"
                        "\tshlr\t%[n]\n"
                        "\tbf\t4f\n"
                        "\tbra\t2f\n"
                        "\tnop\n"
                        "5:\tbf\t3f\n"
                        "1:" TEX_NEXT("mov.b")
                        "2:" TEX_NEXT("mov.b")
                        "3:" TEX_NEXT("mov.b")
                        "4:" TEX_LAST("mov.b")
                        : [at] "+&r"(at), [n] "+&r"(count), [u] "+&r"(u),
                          [v] "+&r"(v), [row] "=&r"(scratch)
                        : [du] "r"(du), [dv] "r"(dv), [tex] "r"(texels),
                          [across] "r"(across)
                        : "r0", "t", "memory");
                    continue;
                }
                /* Paired modes start at even, writing a single byte if
                 * right is odd. Split the remaining width into words and
                 * a left edge bit. A one-pixel span has no whole words.
                 * Keep both edges here so u and v stay in registers. */
                int count = even - left, tail;
                du *= 4; dv *= 4;
                __asm__ volatile(
                    "\tmov\t%[at],r0\n"
                    "\ttst\t#1,r0\n"
                    "\tbt\t6f\n"
                    TEX_LOOKUP
                    "\tnop\n"
                    "\tmov.b\tr0,@-%[at]\n"
                    "6:\tadd\t%[du],%[u]\n"
                    "\tadd\t%[dv],%[v]\n"
                    "\tshlr\t%[n]\n"
                    "\tmovt\t%[tail]\n"
                    "\ttst\t%[n],%[n]\n"
                    "\tbt\t7f\n"
                    "\tadd\t#1,%[n]\n"
                    "\tshlr\t%[n]\n"
                    "\tbf\t2f\n"
                    "1:" TEX_NEXT("mov.w")
                    "2:" TEX_LAST("mov.w")
                    /* The odd pixel is half a step back to the right. */
                    "7:\ttst\t%[tail],%[tail]\n"
                    "\tbt\t8f\n"
                    "\tshlr\t%[du]\n"
                    "\tshlr\t%[dv]\n"
                    "\tsub\t%[du],%[u]\n"
                    "\tsub\t%[dv],%[v]\n"
                    TEX_LOOKUP
                    "\tnop\n"
                    "\tmov.b\tr0,@-%[at]\n"
                    "8:\n"
                    : [at] "+&r"(at), [n] "+&r"(count), [u] "+&r"(u),
                      [v] "+&r"(v), [row] "=&r"(scratch), [tail] "=&r"(tail),
                      [du] "+&r"(du), [dv] "+&r"(dv)
                    : [tex] "r"(texels), [across] "r"(across)
                    : "r0", "t", "memory");
                continue;
            }
#endif
            poly_solid_span(line, left, right, colour);
        }
    }
}

#undef TEX_LAST
#undef TEX_NEXT
#undef TEX_STEP
#undef TEX_LOOKUP

/* A quad between four corners at four heights, named clockwise as the eye
 * sees it, in the columns from lo up to hi: in a colour, or level and in
 * the bitmap tex has ready. */
static inline __attribute__((always_inline)) void raster_quad(
                    const corner_t *a, int za, const corner_t *b, int zb,
                    const corner_t *c, int zc, const corner_t *d, int zd,
                    unsigned colour, int lo, int hi, const tex_t *tex, int detail) {
    if (!a->scale || !b->scale || !c->scale || !d->scale) return;
    int left = a->x, right = a->x;
    if (b->x < left) left = b->x; else if (b->x > right) right = b->x;
    if (c->x < left) left = c->x; else if (c->x > right) right = c->x;
    if (d->x < left) left = d->x; else if (d->x > right) right = d->x;
    if (right <= lo || left >= hi) return;

    point_t p[4];
    p[0].x = (int16_t)a->x; p[0].y = (int16_t)row_at(a, za);
    p[1].x = (int16_t)b->x; p[1].y = (int16_t)row_at(b, zb);
    p[2].x = (int16_t)c->x; p[2].y = (int16_t)row_at(c, zc);
    p[3].x = (int16_t)d->x; p[3].y = (int16_t)row_at(d, zd);
    int top = 0, down = p[0].y;
    for (int k = 1; k < 4; k++) {
        if (p[k].y < p[top].y) top = k;
        if (p[k].y > down) down = p[k].y;
    }
    /* The edge walk needs these same extrema. Find them once per quad. */
    int up = p[top].y;
    if (down <= 0 || up >= FB_H || up == down) return;
    int inside = left >= lo && right <= hi && up >= 0 && down <= FB_H;
#if TEXTURED
    if (tex) {
        /* Specialize once per quad. A variable shift per texture row
         * needs a helper call on SH-2. */
        if (frame.repeat) {
            if (inside) fill_as(p, top, down, 0, 0, 0, 0, tex, 1, 0);
            else fill_as(p, top, down, 0, 1, lo, hi, tex, 1, 0);
        } else {
            if (inside) fill_as(p, top, down, 0, 0, 0, 0, tex, 0, 0);
            else fill_as(p, top, down, 0, 1, lo, hi, tex, 0, 0);
        }
        return;
    }
#else
    (void)tex;
#endif
    colour *= 0x0101u;
    if (detail) fill_as(p, top, down, colour, 1, lo, hi, 0, 0, 1);
    else if (inside) fill_as(p, top, down, colour, 0, 0, 0, 0, 0, 0);
    else fill_as(p, top, down, colour, 1, lo, hi, 0, 0, 0);
}

/* Keep the inspection edge treatment out of dungeon rasterization. */
static void quad_as(const corner_t *a, int za, const corner_t *b, int zb,
                    const corner_t *c, int zc, const corner_t *d, int zd,
                    unsigned colour, int lo, int hi, const tex_t *tex) {
    raster_quad(a, za, b, zb, c, zc, d, zd, colour, lo, hi, tex, 0);
}

static void quad(const corner_t *a, int za, const corner_t *b, int zb,
                 const corner_t *c, int zc, const corner_t *d, int zd,
                 unsigned colour, int lo, int hi) {
    quad_as(a, za, b, zb, c, zc, d, zd, colour, lo, hi, 0);
}

/* A cell's terrain: the height it has all over, or DETAIL. A creature
 * standing on it has not changed this. */
static inline unsigned ground_at(int cx, int cy) {
    return persp_cells[cy][cx].ground;
}

/* A face can touch one or both halves of each neighbouring cell.
 * A wall hides the full face only when it occupies every touched quarter. */
static inline unsigned edge_height(int cx, int cy, unsigned mask) {
    unsigned g = ground_at(cx, cy);
    if (g != DETAIL) return g;
    unsigned tile = vox_tile[cy][cx], part = model_part[tile];
    unsigned h = part ? ((part & mask) == mask ? part >> 4 : 0) : model_base[tile];
    return vox_lift[cy][cx] + h;
}

/* Horizontal sides can span many cells. Vertical sides stay in one. */
static unsigned beside(int qx0, int qy0, int qx1, int qy1) {
    int x = qx0 >> 1, y = qy0 >> 1, end = qx1 >> 1;
    if (x < frame.x0 || end >= frame.x0 + frame.w ||
        y < frame.y0 || y >= frame.y0 + frame.h) return 0;
    if (qy0 != qy1) return edge_height(x, y, (qx0 & 1) ? 10 : 5);
    unsigned low = 255;
    for (; x <= end; x++) {
        unsigned touch = poly_edge_mask(x, qx0, qx1, qy0);
        unsigned h = edge_height(x, y, touch);
        if (h < low) low = h;
        if (!low) break;
    }
    return low;
}

/* The top of a cell at one height. Floors are in two shades, cell and
 * cell about. */
static void top(int gx, int gy, unsigned height, unsigned colour, int lo, int hi) {
    const corner_t *at = &corners_row(gy)[gx], *under = at + frame.stride;
    quad(at, (int)height, at + 1, (int)height, under + 1, (int)height, under, (int)height, colour, lo, hi);
}

/* A side of a box from one corner to the next, clockwise as the eye sees
 * it, from h down to low. What of it is under lift is the plinth, in the
 * plinth's colour, as the rays have it. */
static void side(const corner_t *a, const corner_t *b, int h, int low, int lift,
                 unsigned colour, unsigned plinth, int lo, int hi) {
    if (lift > h) lift = h;
    if (lift <= low) {
        quad(a, h, b, h, b, low, a, low, colour, lo, hi);
        return;
    }
    if (lift < h) quad(a, h, b, h, b, lift, a, lift, colour, lo, hi);
    quad(a, lift, b, lift, b, low, a, low, plinth, lo, hi);
}

/* Of a box's sides that face the eye, what stands above the cell beside. */
static void sides(int gx, int gy, unsigned height, int lo, int hi) {
    int cx = frame.x0 + gx, cy = frame.y0 + gy;
    unsigned tile = vox_tile[cy][cx], light = vox_light[cy][cx];
    unsigned shade = vox_front_shade[light], dim = shade ? shade - 1 : 0;
    unsigned front = model_side[tile] + shade, flank = model_side[tile] + dim;
    unsigned plinth = vox_plinth[tile];
    const corner_t *at = &corners_row(gy)[gx], *under = at + frame.stride;
    int h = (int)height, lift = vox_lift[cy][cx] + model_foot[tile], low;

    int qx = 2 * cx, qy = 2 * cy;
    if (frame.eye_y > (cy + 1) * CELL && (low = (int)beside(qx, qy + 2, qx + 1, qy + 2)) < h)
        side(under, under + 1, h, low, lift, front, plinth + shade, lo, hi);
    if (frame.eye_y < cy * CELL && (low = (int)beside(qx, qy - 1, qx + 1, qy - 1)) < h)
        side(at + 1, at, h, low, lift, front, plinth + shade, lo, hi);
    if (frame.eye_x > (cx + 1) * CELL && (low = (int)beside(qx + 2, qy, qx + 2, qy + 1)) < h)
        side(under + 1, at + 1, h, low, lift, flank, plinth + dim, lo, hi);
    if (frame.eye_x < cx * CELL && (low = (int)beside(qx - 1, qy, qx - 1, qy + 1)) < h)
        side(at, under, h, low, lift, flank, plinth + dim, lo, hi);
}

#define BETWEEN(to, a, b) do { (to).x = ((a).x + (b).x) >> 1; (to).scale = ((a).scale + (b).scale) >> 1; } while (0)

/* The long side of a row of cells, the south or the north: one piece for
 * each stretch of it that has the same height beside it. across is the
 * edge of the cells it is on, 0 their north, 1 their middle and 2 their
 * south, and qy the quarters that are beside it. */
static void long_side(int gx, int last, int gy, int across, int qy, int south, int h, int lift,
                      unsigned colour, unsigned plinth, int lo, int hi) {
    int from = gx, low = -1;
    for (int k = gx; k <= last + 1; k++) {
        int qx = 2 * (frame.x0 + k);
        int here = k <= last ? (int)beside(qx, qy, qx + 1, qy) : -2;
        if (here == low) continue;
        if (low >= 0 && low < h) {
            corner_t west, east;
            const corner_t *w = &corners_row(gy)[from], *e = &corners_row(gy)[k];
            if (across == 1) {
                BETWEEN(west, w[0], w[frame.stride]);
                BETWEEN(east, e[0], e[frame.stride]);
            } else {
                west = w[across ? frame.stride : 0];
                east = e[across ? frame.stride : 0];
            }
            if (south) side(&west, &east, h, low, lift, colour, plinth, lo, hi);
            else side(&east, &west, h, low, lift, colour, plinth, lo, hi);
        }
        from = k;
        low = here;
    }
}

/* The top and sides use these four projected x coordinates or midpoints
 * between them. Reject the whole footprint before preparing a texture.
 * A pit can split a long side at additional corners, so keep those runs. */
static inline int outside_band(const corner_t *a, const corner_t *b,
                               const corner_t *c, const corner_t *d, int lo, int hi) {
    return (a->x <= lo && b->x <= lo && c->x <= lo && d->x <= lo) ||
           (a->x >= hi && b->x >= hi && c->x >= hi && d->x >= hi);
}

/* A box on some quarters of a cell, or of a row of cells that are alike
 * from one to another: a wall, or the plinth it stands on. The cells of a
 * row are one box since a box costs by its sides and not its size.
 *
 * Its corners that are not a cell's are halfway between two that are on
 * the screen, which is not quite halfway over the ground, but a cell is
 * small beside its distance and the walls either side of an edge agree on
 * where its middle is. A box of more than one cell is as wide as they
 * are: only its depth is by halves.
 *
 * Its top is in a colour, or with tex in the first cell's bitmap. */
static void long_box(int gx, int last, int gy, unsigned on, int h, unsigned colour, tex_t *tex, int lo, int hi) {
    int cx = frame.x0 + gx, cy = frame.y0 + gy;
    unsigned tile = vox_tile[cy][cx], light = vox_light[cy][cx];
    const corner_t *at = &corners_row(gy)[gx], *end = &corners_row(gy)[last + 1];
    const corner_t *under = at + frame.stride, *under_end = end + frame.stride;
    if (!at->scale || !end->scale || !under->scale || !under_end->scale) return;

    if ((last == gx || !frame.pits) && outside_band(at, end, under, under_end, lo, hi)) return;

    int x0 = on & 5 ? 0 : 1, x1 = on & 10 ? 2 : 1, y0 = on & 3 ? 0 : 1, y1 = on & 12 ? 2 : 1;
    const corner_t *a = at, *b = end, *c = under_end, *d = under;
    /* Only form midpoints on cut edges. For a quarter box the
     * original centre averages west and east, in that order. */
    corner_t west, east, north, south;
    if (y0 || y1 == 1) {
        BETWEEN(west, *a, *d);
        BETWEEN(east, *b, *c);
        if (y0) { a = &west; b = &east; }
        else { d = &west; c = &east; }
    }
    if (x0 || x1 == 1) {
        BETWEEN(north, *a, *b);
        BETWEEN(south, *d, *c);
        if (x0) { a = &north; d = &south; }
        else { b = &north; c = &south; }
    }
    int lift = vox_lift[cy][cx] + model_foot[tile], low;

#if TEXTURED
    if (tex) {
        /* The first cell's bitmap and the next's, by their columns. A
         * wall's is the one every wall has a part of, so that all the
         * walls of a room are one bitmap to hold. */
        const uint8_t *mine = vox_is_wall(tile) ? vox_wall_cap : persp_cells[cy][cx].top;
        const uint8_t *next = last > gx && !vox_is_wall(tile) ? persp_cells[cy][cx + 1].top : mine;
        tex_for(tex, cx & 1 ? next : mine, cx & 1 ? mine : next, light, h);
        quad_as(a, h, b, h, c, h, d, h, 0, lo, hi, tex);
    } else
#else
    (void)tex;
#endif
    quad(a, h, b, h, c, h, d, h, colour, lo, hi);

    unsigned shade = vox_front_shade[light], dim = shade ? shade - 1 : 0;
    unsigned front = model_side[tile] + shade, flank = model_side[tile] + dim;
    unsigned plinth = vox_plinth[tile];
    /* In quarters of a cell, from the first the box is on to the last. */
    int qx0 = 2 * cx + x0, qx1 = 2 * (frame.x0 + last) + x1 - 1, qy0 = 2 * cy + y0, qy1 = 2 * cy + y1 - 1;
    if (last > gx && frame.pits) {
        /* What stands beside a row of cells is not one height all along
         * it where there is a pit for the stairs: there the side goes
         * farther down, and only there. */
        if (frame.eye_y > (qy1 + 1) * (CELL / 2))
            long_side(gx, last, gy, y1, qy1 + 1, 1, h, lift, front, plinth + shade, lo, hi);
        if (frame.eye_y < qy0 * (CELL / 2))
            long_side(gx, last, gy, y0, qy0 - 1, 0, h, lift, front, plinth + shade, lo, hi);
    } else {
        if (frame.eye_y > (qy1 + 1) * (CELL / 2) && (low = (int)beside(qx0, qy1 + 1, qx1, qy1 + 1)) < h)
            side(d, c, h, low, lift, front, plinth + shade, lo, hi);
        if (frame.eye_y < qy0 * (CELL / 2) && (low = (int)beside(qx0, qy0 - 1, qx1, qy0 - 1)) < h)
            side(b, a, h, low, lift, front, plinth + shade, lo, hi);
    }
    if (frame.eye_x > (qx1 + 1) * (CELL / 2) && (low = (int)beside(qx1 + 1, qy0, qx1 + 1, qy1)) < h)
        side(c, b, h, low, lift, flank, plinth + dim, lo, hi);
    if (frame.eye_x < qx0 * (CELL / 2) && (low = (int)beside(qx0 - 1, qy0, qx0 - 1, qy1)) < h)
        side(a, d, h, low, lift, flank, plinth + dim, lo, hi);
}

/* A box: its top and its sides. */
static void box(int gx, int gy, unsigned height, unsigned lit, int lo, int hi) {
    top(gx, gy, height, model_top[vox_tile[frame.y0 + gy][frame.x0 + gx]] + lit, lo, hi);
    sides(gx, gy, height, lo, hi);
}

/* The walls from one cell to another, and the plinth under them. */
static void wall_run(int gx, int last, int gy, tex_t *tex, int lo, int hi) {
    if (OFF(2)) return;
    int cx = frame.x0 + gx, cy = frame.y0 + gy;
    unsigned part = model_part[vox_tile[cy][cx]];
    long_box(gx, last, gy, part & 15, vox_lift[cy][cx] + (int)(part >> 4),
             model_top[vox_tile[cy][cx]] + vox_light[cy][cx], WALL_TOPS ? tex : 0, lo, hi);
}

/* The plinth shows on the half of the cell the wall is not on, and is
 * only drawn there: under a wall it is paint the wall goes over. Round
 * the wall of a corner it is three quarters, which is no box, so there
 * it is the whole cell. */
/* Ground from one cell to another, all of a height and in one bitmap. */
static void ground_run(int gx, int last, int gy, tex_t *tex, int lo, int hi) {
    if (OFF(1)) return;
    int cx = frame.x0 + gx, cy = frame.y0 + gy;
    long_box(gx, last, gy, 15, (int)ground_at(cx, cy), 0, tex, lo, hi);
}

static void ledge_run(int gx, int last, int gy, int lo, int hi) {
    if (OFF(16)) return;
    int cx = frame.x0 + gx, cy = frame.y0 + gy;
    unsigned tile = vox_tile[cy][cx], off = 15 ^ (model_part[tile] & 15);
    if (off != 3 && off != 12 && off != 5 && off != 10) off = 15;
    long_box(gx, last, gy, off, vox_lift[cy][cx], vox_plinth[tile] + vox_light[cy][cx], 0, lo, hi);
}

#if TEXTURED
/* A single textured cell. A near corner suppresses the top, but a
 * side made of the remaining corners can still be visible. */
static void textured_box(int gx, int gy, unsigned height, tex_t *tex, int lo, int hi) {
    int cx = frame.x0 + gx, cy = frame.y0 + gy, h = (int)height;
    const corner_t *at = &corners_row(gy)[gx], *under = at + frame.stride;
    if (at->scale && at[1].scale && under->scale && under[1].scale) {
        if (outside_band(at, at + 1, under, under + 1, lo, hi)) return;
        const uint8_t *top = persp_cells[cy][cx].top;
        tex_for(tex, top, top, vox_light[cy][cx], h);
        quad_as(at, h, at + 1, h, under + 1, h, under, h, 0, lo, hi, tex);
    }
    sides(gx, gy, height, lo, hi);
}
#endif

/* Eight by eight voxel columns, a column at a time from the far corner to
 * the near one. They are small beside their distance, so one point is
 * projected and the columns are placed by steps from it. A column is the
 * box round where its footprint falls, rounded out to pixels or pairs. Its top is in
 * the colour of its highest voxel, and under that its side, a row at a
 * time in the colour of the voxel at that height, as far down as the
 * columns in front leave it showing.
 *
 * (x, y) is the voxel of the model's corner and feet the height it stands
 * at. Columns no higher than base are left out, and hide what is under
 * them of the others' sides: base is the ground already painted. */
static void columns(const vcol_t model[CELL][CELL], const poly_runs_t *runs, int solid,
                    int face, int x, int y, int feet, int base, unsigned lit, unsigned flash, int lo, int hi) {
    if (OFF(4)) return;
    const sh2z_fx_t s = persp_job.s, c = persp_job.c;
    int32_t rx = (x + CELL / 2) * 65536 - persp_job.ex, ry = (y + CELL / 2) * 65536 - persp_job.ey;
    int32_t t = mul16(rx, c) + mul16(ry, s);
    int32_t u = mul16(ry, c) - mul16(rx, s);
    if (t < frame.near) return;
    int32_t scale = (int32_t)scale_at(t);
    /* No such thing is 48 pixels from its middle to its edge. */
    int middle = FB_W / 2 + (int)(((int64_t)u * scale) >> 32);
    if (middle + 48 < lo || middle - 48 >= hi) return;

    /* All Q16, pixels across and rows down. A voxel nearer moves a point
     * out from the middle column by across * u / t and down by
     * eye * focal / t / t. */
    int32_t across = scale;
    int32_t aside = -sh2z_mul(across, divide(u, t >> 16));
    int32_t eye = frame.eye_h * scale;
    int32_t down = -divide(frame.repeat ? eye >> 1 : eye, t >> 16);
    int32_t xx = mul16(aside, c) - mul16(across, s), xy = mul16(aside, s) + mul16(across, c);
    int32_t yx = mul16(down, c), yy = mul16(down, s);
    int32_t rise = frame.repeat ? scale >> 1 : scale; /* rows a voxel is tall */
    int32_t voxels = divide(0x7FFFFFFF, rise >> 1);   /* voxels a row is tall */
    int32_t x0 = (middle * 65536) - (CELL / 2) * (xx + xy);
    int32_t above = (frame.eye_h - feet) * scale;
    int32_t y0 = frame.horizon * 65536 + (frame.repeat ? above >> 1 : above) - (CELL / 2) * (yx + yy);
    int32_t left_by = (xx < 0 ? xx : 0) + (xy < 0 ? xy : 0), right_by = (xx > 0 ? xx : 0) + (xy > 0 ? xy : 0);
    int32_t far_by = (yx < 0 ? yx : 0) + (yy < 0 ? yy : 0), near_by = (yx > 0 ? yx : 0) + (yy > 0 ? yy : 0);
    /* The corners of the entire model follow the same steps as a voxel.
     * Reject it before walking 64 columns on a CPU that sees none of it. */
    if (x0 + CELL * right_by <= lo * 65536 || x0 + CELL * left_by >= hi * 65536) return;
    /* Off-axis creatures can show a side even when looking straight
     * down a corridor. Walk toward the eye on both axes so a distant
     * shaded side cannot overwrite a nearer top at a rounded edge. */
    int step_x = (runs ? rx : c) > 0 ? -1 : 1;
    int step_y = (runs ? ry : s) > 0 ? -1 : 1;
    int first_x = step_x < 0 ? CELL - 1 : 0;
    int first_y = step_y < 0 ? CELL - 1 : 0;
    unsigned side = vox_front_shade[lit];
    /* The split is even. Rounding outward to a pixel or a pair
     * before clipping keeps both CPUs inside their own band. */
    int pair = persp_job.res == PERSP_RES_COARSE;
    int mask = ~pair;
    /* The eight columns in a strip advance by xy. Reject a strip
     * only if its extreme edges miss this CPU, before rounding.
     * The pair grid and pixel grid both end exactly at the split. */
    int32_t strip_left = lo * 65536 - right_by;
    int32_t strip_right = hi * 65536 - left_by;
    right_by += pair ? 0x1FFFF : 0xFFFF;
    const int height = FB_H;

    poly_walk_t walk = poly_walk(face, step_x, step_y);
    int sx = walk.sx, sy = walk.sy, start = walk.start;
    int32_t xrow = x0 + first_x * xx + first_y * xy;
    int32_t yrow = y0 + first_x * yx + first_y * yy;
    xx *= step_x; yx *= step_x; xy *= step_y; yy *= step_y;
    if (xy > 0) strip_left -= (CELL - 1) * xy;
    else strip_right -= (CELL - 1) * xy;
    for (int i = 0; i < CELL; i++, start += sx, xrow += xx, yrow += yx) {
        if (xrow <= strip_left || xrow >= strip_right) continue;
        int32_t px = xrow, py = yrow;
        for (int j = 0, k = start; j < CELL; j++, k += sy, px += xy, py += yy) {
            const vcol_t *col = &model[(unsigned)k / CELL][(unsigned)k % CELL];
            if (col->h <= base) continue;
            int left = ((px + left_by) >> 16) & mask;
            int right = ((px + right_by) >> 16) & mask;
            int foot = (py + near_by) >> 16, back = (py + far_by) >> 16;
            if (left < lo) left = lo;
            if (right > hi) right = hi;
            if (left >= right || foot <= 0) continue;
            int width = right - left;

            int hidden = base;
            if (i + 1 < CELL && j + 1 < CELL) {
                if (runs) {
                    hidden = poly_hidden(runs[k + sx][0], runs[k + sy][0]);
                } else {
                    const vcol_t *front_x = &model[(unsigned)(k + sx) / CELL][(unsigned)(k + sx) % CELL];
                    const vcol_t *front_y = &model[(unsigned)(k + sy) / CELL][(unsigned)(k + sy) % CELL];
                    int limit = front_x->h < front_y->h ? front_x->h : front_y->h;
                    if (solid) hidden = limit;
                    else while (hidden < limit && !vox_is_air(front_x->c[hidden]) &&
                                !vox_is_air(front_y->c[hidden])) hidden++;
                }
            }
            /* Each continuous stack has its own top. Leave framebuffer pixels
             * between stacks untouched so anything behind can show through. */
            for (int z = base, part = 0; z < col->h;) {
                int low = z;
                if (runs) {
                    unsigned run = runs[k][part++];
                    if (!run) break;
                    low = run >> 4;
                    z = run & 15;
                } else if (solid) z = col->h;
                else {
                    while (z < col->h && vox_is_air(col->c[z])) z++;
                    low = z;
                    while (z < col->h && !vox_is_air(col->c[z])) z++;
                    if (low == z) break;
                }
                int tall = (z * rise) >> 16;
                int upper = back - tall, lip = foot - tall;
                if (upper >= height) continue;
                if (lip <= upper) lip = upper + 1;
                int row = upper < 0 ? 0 : upper;
                uint8_t *at = (uint8_t *)persp_job.fb + (FIRST + row * PAGE) * 2 + left;
                unsigned colour = (flash ? flash & ~7u : col->c[z - 1]) + lit;
                for (; row < lip && row < height; row++, at += 2 * PAGE) {
                    for (int w = 0; w < width; w++) at[w] = (uint8_t)colour;
                }
                int bottom_voxel = hidden > low ? hidden : low;
                int bottom = foot - ((bottom_voxel * rise) >> 16);
                int32_t layer = z << 16;
                if (lip < 0) layer += lip * voxels;
                for (; row < bottom && row < height; row++, at += 2 * PAGE) {
                    layer -= voxels;
                    int sample = layer >> 16;
                    if (sample < low) sample = low;
                    colour = (flash ? flash & ~7u : col->c[sample]) + side;
                    for (int w = 0; w < width; w++) at[w] = (uint8_t)colour;
                }
            }
        }
    }
}

/* Floor is ground however far its plinth has lifted it: what makes it
 * ground is that it is a low slab, on which things stand. */
static inline int is_ground(unsigned tile) {
    return model_flat[tile] != DETAIL && model_flat[tile] <= FLOOR_MAX;
}

/* A cell's ground: a floor, in two shades cell and cell about, or the
 * slab that a thing which is not one height stands on. */
static void ground(int gx, int gy, tex_t *tex, int lo, int hi) {
    (void)tex;
    if (OFF(1)) return;
    int cx = frame.x0 + gx, cy = frame.y0 + gy;
    unsigned g = ground_at(cx, cy), tile = vox_tile[cy][cx], light = vox_light[cy][cx];
    if (g == DETAIL) {
        /* With its sides: a door in an outer wall stands over nothing. */
        if (model_base[tile]) box(gx, gy, vox_lift[cy][cx] + model_base[tile], light, lo, hi);
        /* Or on its plinth alone, whose top shows where the thing leaves
         * the cell empty: the ledge outside a wall. */
        else if (vox_lift[cy][cx]) ledge_run(gx, gx, gy, lo, hi);
    } else if (g && is_ground(tile)) {
#if TEXTURED
        textured_box(gx, gy, g, tex, lo, hi);
#else
        if ((cx + cy) & 1) light = light > 2 ? light - 2 : 0;
        box(gx, gy, g, light, lo, hi);
#endif
    }
}

/* What stands in a cell: a box, or the columns of a thing that is not one
 * height, and then whoever is on it. */
/* A cell sunk under those round it, with a thing in it: the stairs. */
static int is_pit(int cx, int cy, unsigned lift) {
    if (cx < frame.x0 || cy < frame.y0 || cx >= frame.x0 + frame.w || cy >= frame.y0 + frame.h) return 0;
    return vox_lift[cy][cx] < lift && ground_at(cx, cy) == DETAIL && !model_part[vox_tile[cy][cx]];
}

static void ground(int gx, int gy, tex_t *tex, int lo, int hi);

static void standing_in(int gx, int gy, tex_t *tex, int lo, int hi) {
    (void)tex;
    int cx = frame.x0 + gx, cy = frame.y0 + gy;
    unsigned g = ground_at(cx, cy), tile = vox_tile[cy][cx];
    /* What is in a pit is drawn down to the pit's bottom, and what of
     * that the rim nearest the eye should hide goes over the floor this
     * side of it. So floor with a pit behind it is painted again: it is
     * come to after the pit, and before anything stands on it. */
    if (frame.pits && g && g != DETAIL && is_ground(tile)) {
        unsigned lift = vox_lift[cy][cx];
        int bx = frame.eye_x >= (cx + 1) * CELL ? -1 : frame.eye_x < cx * CELL ? 1 : 0;
        int by = frame.eye_y >= (cy + 1) * CELL ? -1 : frame.eye_y < cy * CELL ? 1 : 0;
        if ((bx && is_pit(cx + bx, cy, lift)) || (by && is_pit(cx, cy + by, lift)) ||
            (bx && by && is_pit(cx + bx, cy + by, lift)))
            PROF(PROF_GROUND, ground(gx, gy, tex, lo, hi));
    }
    if (g == DETAIL) {
        const vmodel_t *partial = vox_assembly_model(cx, cy);
        const vmodel_t *model = partial ? partial : &vox_models[tile];
        if (!partial && model_part[tile]) PROF(PROF_WALL, wall_run(gx, gx, gy, tex, lo, hi));
        else PROF(PROF_TERRAIN, columns(model->col, 0, model_solid[tile], 0, cx * CELL, cy * CELL, vox_lift[cy][cx],
                                        partial ? 0 : model_base[tile], vox_light[cy][cx], 0, lo, hi));
    } else if (g && !is_ground(tile)) {
#if WALL_TOPS
        PROF(PROF_WALL, textured_box(gx, gy, g, tex, lo, hi));
#else
        box(gx, gy, g, vox_light[cy][cx], lo, hi);
#endif
    }
    for (int n = standing[gy * frame.w + gx]; n; n = seen[n - 1].next) {
        const vox_creature_t *c = &seen[n - 1].c;
        int x = c->x + CELL / 2, y = c->y + CELL / 2;
        int feet = g == DETAIL ? vox_lift[cy][cx] + vox_models[tile].col[x & 7][y & 7].h : (int)g;
        PROF(PROF_CREATURE, columns(seen[n - 1].model, seen[n - 1].runs, 0, c->face, c->x, c->y,
                                    feet + c->z, 0, vox_light[cy][cx], c->flash, lo, hi));
    }
}

/* Bestiary only. The room grid is free here. Project one lattice at
 * voxel spacing for both the plinth and the actor, including its lunge.
 * Reusing the exact same endpoints keeps adjacent faces watertight. */
static void preview_grid(int rows) {
    const int32_t s = persp_job.s, c = persp_job.c;
    int32_t rx = frame.x0 * CELL * 65536 - persp_job.ex;
    int32_t ry = frame.y0 * CELL * 65536 - persp_job.ey;
    int32_t depth = mul16(rx, c) + mul16(ry, s);
    int32_t side = mul16(ry, c) - mul16(rx, s);
    frame.stride = CELL + 1;
    for (int y = 0; y <= rows; y++, depth += s, side += c) {
        corner_t *at = corners_row(y);
        int32_t t = depth, u = side;
        for (int x = 0; x <= CELL; x++, t += c, u -= s) {
            uint32_t scale = t < frame.near ? 0 : scale_at(t);
            at[x].scale = scale;
            at[x].x = FB_W / 2 + (int32_t)(((int64_t)u * scale) >> 32);
        }
    }
}

/* Remove the farther end first, even when the eye lies between the
 * outer planes of the model. This also handles a head-on camera. */
static void preview_order(int order[CELL], int eye) {
    int first = 0, last = CELL - 1;
    for (int i = 0; i < CELL; i++)
        order[i] = eye >= (first + last + 1) * 32768 ? first++ : last--;
}

static void preview_quad(const corner_t *a, const corner_t *b, const corner_t *c,
                         const corner_t *d, int high, int low, unsigned colour, int lo, int hi) {
    raster_quad(a, high, b, high, c, low, d, low, colour, lo, hi, 0, frame.detail);
}

static int preview_filled(const vcol_t *col, int z) {
    return col && z < col->h && !vox_is_air(col->c[z]);
}

static void preview_faces(const vcol_t model[CELL][CELL], int face, int offset,
                          int feet, int lo, int hi) {
    int xs[CELL], ys[CELL];
    int ex = persp_job.ex - frame.x0 * CELL * 65536;
    int ey = persp_job.ey - (frame.y0 * CELL + offset) * 65536;
    preview_order(xs, ex);
    preview_order(ys, ey);
    for (int j = 0; j < CELL; j++) {
        int y = ys[j];
        int dy = ey < y * 65536 ? -1 : ey > (y + 1) * 65536 ? 1 : 0;
        for (int i = 0; i < CELL; i++) {
            int x = xs[i];
            const vcol_t *col = vox_model_column(model, face, x, y);
            if (!col->h) continue;
            const corner_t *a = corners_row(y + offset) + x, *b = a + 1;
            const corner_t *d = a + frame.stride, *c = d + 1;
            if ((a->x >= hi && b->x >= hi && c->x >= hi && d->x >= hi) ||
                (a->x <= lo && b->x <= lo && c->x <= lo && d->x <= lo)) continue;

            /* Face normals parallel to X and Y have different lighting.
             * The edge order goes left to right on the visible side. */
            int dx = ex < x * 65536 ? -1 : ex > (x + 1) * 65536 ? 1 : 0;
            const vcol_t *nx = (unsigned)(x + dx) < CELL ? vox_model_column(model, face, x + dx, y) : 0;
            const vcol_t *ny = (unsigned)(y + dy) < CELL ? vox_model_column(model, face, x, y + dy) : 0;
            const corner_t *xl = dx < 0 ? a : c, *xr = dx < 0 ? d : b;
            const corner_t *yl = dy < 0 ? b : d, *yr = dy < 0 ? a : c;
            for (int z = 0; z < col->h; z++) {
                unsigned material = col->c[z];
                if (vox_is_air(material)) continue;
                int h = feet + z + 1;
                if (dx && !preview_filled(nx, z))
                    preview_quad(xl, xr, xr, xl, h, h - 1, material + 3, lo, hi);
                if (dy && !preview_filled(ny, z))
                    preview_quad(yl, yr, yr, yl, h, h - 1, material + 5, lo, hi);
                if (!preview_filled(col, z + 1))
                    preview_quad(a, b, c, d, h, h, material + 7, lo, hi);
            }
        }
    }
}

#ifdef ENCOUNTER
/* The first 25 rows hold the two actors' shared voxel lattice. The
 * remainder holds the tiled floor and the pool beneath the debris. */
enum { STAGE_ROWS = 3 * CELL + 1, TILES = 7, PITCH = TILES + 1, POOL_PITCH = 13 };
#define STAGE_GRID (corner_grid + STAGE_ROWS * (CELL + 1))
#define POOL_GRID (STAGE_GRID + PITCH * PITCH)
typedef char stage_fits[STAGE_ROWS * (CELL + 1) + PITCH * PITCH + POOL_PITCH * POOL_PITCH <=
                        sizeof corner_grid / sizeof *corner_grid ? 1 : -1];

static void stage_grid(corner_t *grid, int pitch, int x0, int y0, int half_steps) {
    const int32_t s = persp_job.s, c = persp_job.c;
    int32_t dt = half_steps * c / 2, du = half_steps * s / 2;
    for (int y = 0; y < pitch; y++) {
        int32_t ry = y0 * 65536 + y * half_steps * 32768 - persp_job.ey;
        int32_t rx = x0 * 65536 - persp_job.ex;
        int32_t t = mul16(rx, c) + mul16(ry, s);
        int32_t u = mul16(ry, c) - mul16(rx, s);
        corner_t *at = grid + y * pitch;
        for (int x = 0; x < pitch; x++, t += dt, u -= du) {
            uint32_t scale = t < frame.near / 2 ? 0 : scale_at(t);
            at[x].scale = scale;
            at[x].x = FB_W / 2 + (int32_t)(((int64_t)u * scale) >> 32);
        }
    }
}

/* One floor quad per uninterrupted strip of colour. */
static void stage_pool(int lo, int hi) {
    static const char stain[12][13] = {
        "000022200020",
        "020233322000",
        "002343333200",
        "022433333320",
        "023333333322",
        "233333333332",
        "233333333320",
        "022333333320",
        "002333334220",
        "023334432002",
        "002222220000",
        "000000000200"
    };
    int left = 6 - frame.pool, right = 6 + frame.pool;
    for (int y = left; y < right; y++) {
        const corner_t *a = POOL_GRID + y * POOL_PITCH, *d = a + POOL_PITCH;
        for (int x = left; x < right;) {
            int start = x;
            int colour = stain[y][x++] - '0';
            while (x < right && stain[y][x] == stain[y][start]) x++;
            if (colour) quad(a + start, 1, a + x, 1, d + x, 1, d + start, 1, colour, lo, hi);
        }
    }
}

static void stage_floor(int lo, int hi) {
    tex_t *tex = &tex_of[lo != 0];
    tex->z = -1;
    for (int y = 0; y < TILES; y++) {
        for (int x = 0; x < TILES; x++) {
            const corner_t *a = STAGE_GRID + y * PITCH + x, *d = a + PITCH;
            int dx = x - TILES / 2, dy = y - TILES / 2;
            int radius = dx * dx + dy * dy;
            if (radius <= 2) {
                tex_for(tex, frame.stage_floor, frame.stage_floor, 4 - radius, 1);
                quad_as(a, 1, a + 1, 1, d + 1, 1, d, 1, 0, lo, hi, tex);
            } else {
                /* Use solid spans in the penumbra, leaving the detailed
                 * texture samples for the lit centre of the floor. */
                unsigned shade = (radius <= 5 ? 2 : radius <= 10 ? 1 : 0) + ((x + y) & 1);
                quad(a, 1, a + 1, 1, d + 1, 1, d, 1, vox_stone_material + shade, lo, hi);
            }
        }
    }
}
#endif

/* One CPU's half of the picture: the ground, then what stands on it.
 * Along each axis the cells on the far side of the eye's own come first,
 * working toward it, and then those on the near side, working back to
 * it. */
static void draw(int lo, int hi) {
    tex_t *tex = 0;
    if (OFF(8)) return;
#ifdef ENCOUNTER
    if (frame.stage_floor) {
        stage_floor(lo, hi);
        if (frame.pool) stage_pool(lo, hi);
        /* Ground contact stays on the floor when the hero recoils. */
        for (int i = 0; i < frame.n_seen; i++) {
            int y = seen[i].c.y - frame.y0 * CELL;
            const corner_t *a = corners_row(y + 2), *d = corners_row(y + 6);
            quad(a + 1, 1, a + 7, 1, d + 7, 1, d + 1, 1, vox_shadow_material + 4, lo, hi);
        }
        for (int i = 0; i < frame.n_seen; i++) {
            const vox_creature_t *c = &seen[i].c;
            preview_faces(seen[i].model, c->face, c->y - frame.y0 * CELL, 1 + c->z, lo, hi);
        }
        persp_draw_debris(lo, hi);
        return;
    }
#endif
    if (frame.plinth) {
        /* Both bands paint the stand first. The attacker can extend
         * beyond its footprint without being cut into terrain cells. */
        preview_faces(frame.plinth->col, 0, 0, 0, lo, hi);
        if (frame.n_seen) {
            const vox_creature_t *c = &seen[0].c;
            preview_faces(seen[0].model, c->face, c->y - frame.y0 * CELL, 1, lo, hi);
        }
        persp_draw_debris(lo, hi);
        return;
    }
#if TEXTURED
    tex = &tex_of[lo != 0];
    tex->z = -1;
#endif
    int eye_gx = (frame.eye_x >> 3) - frame.x0, eye_gy = (frame.eye_y >> 3) - frame.y0;
    if (frame.eye_x < 0) eye_gx = -1;
    if (frame.eye_y < 0) eye_gy = -1;
    for (int pass = 0; pass < 2; pass++) {
        for (int side_y = 0; side_y < 2; side_y++) {
            int gy = side_y ? frame.h - 1 : 0, end_y = side_y ? (eye_gy > 0 ? eye_gy : 0) - 1 : (eye_gy < frame.h ? eye_gy : frame.h);
            for (; side_y ? gy > end_y : gy < end_y; gy += side_y ? -1 : 1) {
                int begin = occupied[gy + 1].begin, end = occupied[gy + 1].end;
                if (begin >= end) continue;
                for (int side_x = 0; side_x < 2; side_x++) {
                    int gx = side_x ? end - 1 : begin;
                    int end_x = side_x ? (eye_gx > begin ? eye_gx : begin) - 1 : (eye_gx < end ? eye_gx : end);
                    /* Walls side by side along the row that are alike are
                     * one box, and so are the plinths under them: first
                     * is where such a run began, or -1. Nothing stands on
                     * a wall, and a row is all as far from the eye this
                     * way, so the order is kept. */
                    int first = -1, before = 0;
                    unsigned run_tile = 0, run_light = 0, run_lift = 0, run_ground = 0;
                    const uint8_t *run_top[2] = { 0, 0 };
#define END_RUN() do { if (first >= 0) { \
                        int from = first < before ? first : before, to = first < before ? before : first; \
                        if (pass) PROF(PROF_WALL, wall_run(from, to, gy, tex, lo, hi)); \
                        else if (!run_ground) PROF(PROF_LEDGE, ledge_run(from, to, gy, lo, hi)); \
                        else if (from == to) PROF(PROF_FLOOR, ground(from, gy, tex, lo, hi)); \
                        else PROF(PROF_FLOOR, ground_run(from, to, gy, tex, lo, hi)); \
                        first = -1; } } while (0)
                    for (; side_x ? gx > end_x : gx < end_x; gx += side_x ? -1 : 1) {
                        int cx = frame.x0 + gx, cy = frame.y0 + gy;
                        unsigned tile = vox_tile[cy][cx], part = model_part[tile] & 15;
                        /* Most of what is round a passage is nothing. */
                        if (!tile && !(pass && standing[gy * frame.w + gx])) { END_RUN(); continue; }
                        const corner_t *at = &corners_row(gy)[gx], *under = at + frame.stride;
                        unsigned g = ground_at(cx, cy);
                        /* Ground side by side is one box too, if it is
                         * all one tile or two turn and turn about, as a
                         * room's floor is: what is over the even columns
                         * of the map is alike, and what is over the odd. */
                        int joins = part ? g == DETAIL && vox_lift[cy][cx] &&
                                           (!pass || ((part == 3 || part == 12) && !vox_assembly_model(cx, cy)))
                                         : TEXTURED && !pass && g && g != DETAIL && is_ground(tile);
                        if (joins && at[0].scale && at[1].scale && under[0].scale && under[1].scale) {
                            unsigned light = vox_light[cy][cx], lift = vox_lift[cy][cx];
                            const uint8_t *cell_top = persp_cells[cy][cx].top;
                            if (first >= 0 && (light != run_light || lift != run_lift || (!part) != run_ground ||
                                               (part ? tile != run_tile
                                                     : run_top[cx & 1] && run_top[cx & 1] != cell_top))) END_RUN();
                            if (first < 0) {
                                first = gx; run_tile = tile; run_light = light; run_lift = lift; run_ground = !part;
                                run_top[0] = run_top[1] = 0;
                            }
                            run_top[cx & 1] = cell_top;
                            before = gx;
                            continue;
                        }
                        END_RUN();
                        if (pass) standing_in(gx, gy, tex, lo, hi);
                        else PROF(PROF_GROUND, ground(gx, gy, tex, lo, hi));
                    }
                    END_RUN();
                }
            }
        }
    }
}

void poly_secondary(void) {
    /* Read the buffer and row count uncached while the primary
     * builds the scene. Write two line offsets per store.
     * Starting a fill sooner would discard writes to the line table. */
    typedef uint32_t __attribute__((may_alias)) line_pair_t;
    volatile line_pair_t *lines = (line_pair_t *)SHARED(persp_job.fb);
    int rows = SHARED(persp_job.rows);
    /* Big endian. The low half selects the second scanline. */
    uint32_t offset = FIRST * 0x10001u;
    uint32_t step = PAGE * 0x10001u;
    if (rows > VIEW_H) {
        offset += PAGE;
        step *= 2;
    }
    for (int k = 0; k < VIEW_H; k++, offset += step) lines[k] = offset;

    for (int row = 0; row < rows; row++) {
        FILL_WAIT();
        MARS_VDP_FILLEN = FB_W / 2 - 1;
        MARS_VDP_FILADR = (uint16_t)(FIRST + row * PAGE);
        MARS_VDP_FILDAT = BLACK;
    }
    FILL_WAIT();
    SHARED(cleared) = 1;
    /* The primary's work is read only once it is whole: this CPU's cache
     * was emptied before the frame and has taken none of it in. */
    while (!SHARED(listed));
    __asm__ volatile ("" ::: "memory");
    /* This CPU's timer is its own, and nothing else sets it to count as
     * the primary's does. */
    SH2_FRT_TCR = 0x02;
    uint16_t began = ticks();
    draw(frame.split, FB_W);
    SHARED(secondary_ticks) = (uint16_t)(ticks() - began);
}

/* Loose voxels go over the finished picture, each projected by itself.
 * One behind a wall shows through it for the moment it lasts. */
static void pieces(void) {
    const sh2z_fx_t s = persp_job.s, c = persp_job.c;
    int px, py, pz, piece;
    unsigned colour;
    for (int i = 0; (piece = vox_piece(i, &px, &py, &pz, &colour)); i++) {
        int32_t rx = (px << 12) - persp_job.ex, ry = (py << 12) - persp_job.ey;
        int32_t t = sh2z_mul(rx, c) + sh2z_mul(ry, s);
        int32_t u = sh2z_mul(ry, c) - sh2z_mul(rx, s);
        if (t < frame.near) continue;
        uint32_t scale = scale_at(t);
        int word = (FB_W / 2 + (int)(((int64_t)u * (int32_t)scale) >> 32)) >> 1;
        int row = (int)frame.horizon + (int)(((uint32_t)(frame.eye_h * 16 - pz) * scale) >> (20 + frame.repeat));
        if ((unsigned)word >= FB_W / 2 - 1 || (unsigned)row >= (unsigned)(FB_H - 1)) continue;
        uint16_t *at = (uint16_t *)(void *)((uint8_t *)persp_job.fb + (FIRST + row * PAGE) * 2) + word;
        if (piece == 2) {
            /* Larger pieces keep a lit top and a darker side as they fall. */
            unsigned material = colour & ~7u;
            at[0] = (uint16_t)((material + 7) * 0x0101u);
            at[1] = (uint16_t)((material + 6) * 0x0101u);
            at[PAGE] = (uint16_t)((material + 6) * 0x0101u);
            at[PAGE + 1] = (uint16_t)((material + 4) * 0x0101u);
        } else {
            at[0] = (uint16_t)(colour * 0x0101u);
        }
    }
}

/* Start the line table and clear while the primary prepares the scene. */
static void begin_frame(int boundary) {
    SHARED(cleared) = 0;
    SHARED(listed) = 0;
    __asm__ volatile ("" ::: "memory");
    MARS_SYS_COMM6 = POLY_GO;

    frame.eye_x = persp_job.ex >> 16;
    frame.eye_y = persp_job.ey >> 16;
    frame.eye_h = persp_job.eye_h;
    frame.repeat = FB_H == VIEW_H;
    frame.horizon = persp_job.horizon * (2 - frame.repeat);
    frame.split = boundary;
#ifdef ENCOUNTER
    frame.stage_floor = 0;
#endif
    /* The divider takes a signed dividend: the focal length goes as far
     * up as leaves it one, and the depth comes down to match. */
    frame.up = 23;
    while (persp_job.focal >> (31 - frame.up)) frame.up--;
    frame.down = 33 - frame.up;
    frame.near = persp_job.t_near - (persp_job.t_near >> 2);
}

/* Publish both the model and its matching runs before either CPU draws. */
static int draw_bands(void) {
    __asm__ volatile ("" ::: "memory");
    SHARED(listed) = 1;
    while (!SHARED(cleared));
    __asm__ volatile ("" ::: "memory");
    uint16_t began = ticks();
    draw(0, frame.split);
    int mine = (uint16_t)(ticks() - began);
    while (MARS_SYS_COMM6 == POLY_GO);
    return mine;
}

void poly_bestiary(const vmodel_t *plinth, int cx, int cy, int zoom, const vox_creature_t *actor) {
    /* Keep the display split near the model, independent of the dungeon
     * load balancer. Staged deaths add their own geometry after the join. */
    begin_frame(zoom ? FB_W / 2 : 3 * FB_W / 4);
    frame.plinth = plinth;
    frame.detail = zoom;
    frame.x0 = cx;
    frame.y0 = cy;
    frame.n_seen = actor != 0;
    if (actor) {
        seen[0].c = *actor;
        seen[0].model = persp_creature_model(actor, &seen[0].runs);
    }
    /* The preview always lunges along +Y by at most three voxels. */
    preview_grid(CELL + (actor ? actor->y - cy * CELL : 0));
    draw_bands();
}

#ifdef ENCOUNTER
void poly_encounter(int cx, int cy, const uint8_t *floor, const vox_creature_t *actors, int count, int pool) {
    begin_frame(FB_W / 2);
    frame.stage_floor = floor;
    frame.pool = pool;
    frame.detail = 1;
    frame.x0 = cx;
    frame.y0 = cy;
    frame.n_seen = count;
    /* The two footprints meet on a Y plane. Draw the far side first. */
    for (int i = 0; i < count; i++) {
        const vox_creature_t *actor = &actors[count > 1 && frame.eye_y < actors[1].y ? count - 1 - i : i];
        seen[i].c = *actor;
        seen[i].model = persp_creature_model(actor, &seen[i].runs);
    }
    preview_grid(STAGE_ROWS - 1);
    stage_grid(STAGE_GRID, PITCH, (cx - TILES / 2) * CELL, (cy + 1 - TILES / 2) * CELL, 2 * CELL);
    if (pool) stage_grid(POOL_GRID, POOL_PITCH, cx * CELL - 5, cy * CELL + 12, 3);
    draw_bands();
}
#endif

int poly_frame(void) {
#ifdef POLY_PROF
    uint16_t frame_began = ticks();
#endif
    frame.x0 = persp_job.view_left;
    frame.y0 = persp_job.view_top;
    frame.w = persp_job.view_right - persp_job.view_left;
    frame.h = persp_job.view_bottom - persp_job.view_top;
    frame.stride = frame.w + 1;
    if (frame.w < 1 || frame.h < 1 ||
        (frame.w + 1) * (frame.h + 1) > (VIEW_H_MAX + 1) * (VIEW_W_MAX + 1) ||
        frame.w * frame.h > VIEW_H_MAX * VIEW_W_MAX) return 0;
    begin_frame(split);
    frame.plinth = 0;
    list_cells();
    project();
#ifdef POLY_PROF
    uint16_t prepared = ticks();
#endif
    int mine = draw_bands();
#ifdef POLY_PROF
    uint16_t joined = ticks();
#endif
    int its = SHARED(secondary_ticks);
#ifdef POLY_PROF
    poly_prof[PROF_DRAW] += (uint32_t)mine;
    poly_prof[PROF_OTHER_CPU] += (uint32_t)its;
    poly_prof[PROF_FRAME] += (uint16_t)(joined - frame_began);
    poly_prof[PROF_CLEAR_WAIT] += (uint16_t)(began - prepared);
    poly_prof[PROF_JOIN_WAIT] += (uint16_t)(joined - began - mine);
    /* Take the absolute difference before summing. The slower CPU can
     * change from frame to frame even within the same room. */
    poly_prof[PROF_GAP] += (uint32_t)(mine > its ? mine - its : its - mine);
#endif
    split = (int16_t)poly_next_split(split, mine, its);
    if (!persp_actors_hidden()) pieces();
    return 1;
}
#else
typedef int poly_unused;
#endif
