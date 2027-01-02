#include "mars.h"
#include "string.h"
#include "voxel.h"
#include "voxel_world.h"
#include "baked.h"
#include "terrain.h"
/* The terrain models and what is known of each, made when the ROM is
 * built and kept in it: tools/bake_terrain.c. */
#include "baked_terrain.h"

/* --- Materials ------------------------------------------------------
 * CRAM is laid out as material * 8 + shade, shade 7 brightest. Material 0
 * is reserved so index 0 stays the transparent void. The materials
 * themselves come from vox_models/materials.txt by way of baked.h. */
typedef char models_fit[M_COUNT <= VOX_MODELS_MAX ? 1 : -1];
const int vox_model_count = M_COUNT;
uint16_t vox_wtab[256];              /* CRAM index -> doubled pixel word */

/* The world as last loaded, one entry per Rogue screen cell. */
uint8_t vox_tile[MAP_H][MAP_W];    /* terrain model */
uint8_t vox_lift[MAP_H][MAP_W];    /* voxels of plinth under the cell's model */
static uint8_t stains[(MAP_H * MAP_W + 7) / 8];
uint8_t vox_light[MAP_H][MAP_W];   /* top-face shade 0..7 */

int vox_hero_cx, vox_hero_cy;
int vox_hero_armor = -1, vox_hero_weapon = -1;
int vox_hero_x, vox_hero_y;
int vox_hero_busy, vox_hero_jumped;
int vox_moving;
int vox_events;
int vox_hero_face;

/* --- Creatures --------------------------------------------------------
 * Rogue moves a creature a whole cell at a time. Here each one has a
 * position in voxels that walks to its cell over a few frames, with a
 * small hop, so the grid underneath does not show. */
#define MAX_ENTS   32
#define HERO_ID    1u
#define HOP_MAX    2
#define LUNGE      12     /* frames an attack keeps the hero busy */
#define JAB_WAIT   6      /* frames a creature's answer waits for the hero's blow */
#define FLASH      5      /* frames a hurt creature shows in one colour */
#define IMPACT_HOLD 6     /* vblanks of hitstop for a blow worth 25% max HP */
#define LOW_HP_HALF 12    /* vblanks in each half of the warning pulse */
#define MAX_PARTS  96
#define PART_LIFE  28
#define PART_ENEMY_SPATTER 2u  /* unused bit below a particle’s material index */
#define PART_REST  10     /* frames a piece lies where it fell */
#define GRAVITY    5      /* 1/16 voxel per frame per frame */
#define SLIDE_MAX  2      /* cells; a longer move is a teleport, not a walk */

typedef struct {
    uint32_t id;
    int16_t x, y;         /* top left voxel of its footprint, now */
    int16_t tx, ty;       /* and where that is heading */
    uint8_t kind;         /* 0 the hero, 1..26 A..Z */
    uint8_t left, total;  /* frames of the walk left, and its length */
    uint8_t lunge;        /* frames of a lunge left */
    int8_t ldx, ldy;      /* which way it lunges */
    int8_t ox, oy, z;     /* lunge offset and hop height, now */
    uint8_t seen;
    uint8_t face;         /* way it looks: 0 south, 1 west, 2 north, 3 east */
    uint8_t wait;         /* frames until the lunge starts */
    uint8_t flash_wait;   /* frames until the flash starts */
    uint8_t flash;        /* frames of flash left */
    uint8_t heavy_hit;    /* begin hitstop when the hit flash starts */
    int16_t hp;           /* hit points when last looked at */
} ent_t;

static ent_t ents[MAX_ENTS];
static int n_ents;
static ent_t defeated;
static int defeat_staged;
static uint32_t killing_id;
static death_style_t killing_style, defeat_style;

void vox_note_kill(unsigned long id, death_style_t style) {
    killing_id = (uint32_t)id;
    killing_style = style;
}

death_style_t vox_defeat_style(void) { return defeat_style; }
static uint32_t duel_foe;
static int hero_hit_pending;
static uint32_t impact_id;
static unsigned impact_left;
static unsigned low_hp_phase;
static int low_hp, hero_appearance_changed;
static unsigned present_left;

unsigned vox_presentation(unsigned left) {
    return left > 18 ? VOX_RAISE : left > 6 ? VOX_SHOW : left ? VOX_LOWER : 0;
}

/* Advance once per displayed frame so catch-up ticks never hide a change. */
int vox_present_weapon(int changed, unsigned steps) {
    unsigned before = vox_presentation(present_left);
    if (changed) present_left = (unsigned)vox_hero_weapon < 9 ? VOX_PRESENT_TICKS : 0;
    else present_left = present_left > steps ? present_left - steps : 0;
    return before != vox_presentation(present_left);
}

enum { PART_SMALL, PART_CHUNK, PART_BUOYANT, PART_FLOATING = PART_BUOYANT + 3 };

typedef vox_part_t part_t;
static part_t dungeon_parts[MAX_PARTS];
static part_t *preview_parts;
static part_t *parts = dungeon_parts;
static int dungeon_part_count, preview_part_count;
static int preview_tick = -1;
#ifdef ENCOUNTER
static int preview_chunks, preview_landed, preview_flame;
#endif
static uint32_t dungeon_seed = 12345, preview_seed;
static int n_parts;
static int last_depth;

#define HIT_FLASH    (MAT(MT_PAPER) + 7)

static int recoil_x(const ent_t *e) {
    if (!impact_left || e->id != impact_id) return 0;
    return (impact_left & 2) ? 1 : -1;
}

static unsigned creature_flash(const ent_t *e) {
    if (e->flash && !e->flash_wait) return HIT_FLASH;
    if (e->id == HERO_ID && low_hp && low_hp_phase < LOW_HP_HALF)
        return MAT(MT_RED) + 7;
    return 0;
}

/* Which way a step of (dx, dy) looks. */
static uint8_t facing(int dx, int dy) {
    if (abs(dx) > abs(dy)) return dx > 0 ? 3 : 1;
    return dy > 0 ? 0 : 2;
}

static const int8_t hop_z[8] = { 0, 1, 2, 2, 2, 2, 1, 1 };
static const int8_t lunge_reach[LUNGE + 1] = { 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 4, 2 };

#define LIGHT_BRIGHT  7    /* the hero's room, and right around the hero */
#define LIGHT_NEAR    5
#define LIGHT_DIM     3    /* seen before, not in view now */
#define LIGHT_MEMORY  2    /* seen before, and Rogue has stopped showing it */

/* A front face is darker than the top face lit by the same light. */
const uint8_t vox_shadow_material = MAT(MT_SHADOW);
const uint8_t vox_ice_material = MAT(MT_ICE);
const uint8_t vox_stone_material = MAT(MT_STONE);
const uint8_t vox_flame_materials[3] = { MAT(MT_RED), MAT(MT_ORANGE), MAT(MT_YELLOW) };
const uint8_t vox_blood_material = MAT(MT_FOOD); /* deep red */
const uint8_t vox_front_shade[N_SHADES] = { 0, 0, 1, 2, 2, 3, 4, 5 };

/* --- The canvas ------------------------------------------------------
 * Each framebuffer keeps a rendered strip of the world, so moving the
 * camera costs a line table rewrite and whatever columns newly came into
 * view, not a redraw.
 *
 * Every row the world can reach is kept (NR of them), so vertical movement
 * is free. Horizontally the framebuffer is treated as one long tape: the
 * word for canvas row r, world column X lives at (r * STRIDE + X) mod TAPE.
 * Pushing X past the end of a row runs into the start of the next row's
 * span, which is exactly where that row's column X - STRIDE used to be, so
 * the strip slides along the tape forever with no copying. A display line
 * that starts within VIEW_W of the tape's end reads past it; those words
 * are mirrored from the tape's start. */
#define ROW_MIN  CAM_Y_MIN
#define NR       (MAP_H * CELL - ROW_MIN)     /* 208 canvas rows */
#define STRIDE   312
#define TAPE     (NR * STRIDE)                /* 64896 words */
#define GUARD    VIEW_W
#define FB_TAPE  0x100                        /* tape starts after the line table */

typedef char tape_fits[(FB_TAPE + TAPE + GUARD <= 0x10000) ? 1 : -1];

/* slot_owner[buf][X % STRIDE] is the world column a framebuffer holds, up
 * to date, in that tape slot; -1 when it holds nothing good. */
static int16_t slot_owner[2][STRIDE];

/* When a cell changes, the columns through it that a framebuffer already
 * holds only need the rows that cell can reach repainted. One span of
 * canvas rows per cell column and framebuffer; lo > hi means clean. */
static uint8_t dirty_lo[2][MAP_W], dirty_hi[2][MAP_W];

/* Columns drawn ahead of need per frame, and how far past the view. */
#define AHEAD_PER_FRAME  8
#define AHEAD_REACH      24

/* Clockwise from north, shared by the rock mesh and adjacency pass. */
static const int8_t edge_x[] = { 0, 1, 0, -1 };
static const int8_t edge_y[] = { -1, 0, 1, 0 };

static int is_wall(int ch) {
    return ch == '-' || ch == '|';
}

int vox_is_wall(unsigned tile) {
    return tile >= M_WALL_S && tile <= M_WALL_NW;
}

/* The inside of a room: its floor and whatever lies on it. */
static int is_inside(int ch) {
    return ch != ' ' && ch != '#' && ch != '+' && !is_wall(ch);
}

/* Which wall stands at a cell: the one against the room beside it, or at
 * a corner the one against the room it is the corner of. */
static uint8_t wall_for(int cx, int cy, vox_under_fn under) {
    if (is_inside(under(cx, cy + 1))) return M_WALL_S;
    if (is_inside(under(cx, cy - 1))) return M_WALL_N;
    if (is_inside(under(cx + 1, cy))) return M_WALL_E;
    if (is_inside(under(cx - 1, cy))) return M_WALL_W;
    if (is_inside(under(cx + 1, cy + 1))) return M_WALL_SE;
    if (is_inside(under(cx - 1, cy + 1))) return M_WALL_SW;
    if (is_inside(under(cx + 1, cy - 1))) return M_WALL_NE;
    if (is_inside(under(cx - 1, cy - 1))) return M_WALL_NW;
    return M_WALL_S;
}

/* Model for a terrain or item character. under() answers what the level
 * itself holds at a cell, seen or not, which is what decides how a wall or
 * door sits. */
static uint8_t tile_for(int ch, int cx, int cy, vox_under_fn under) {
    switch (ch) {
    case '.': return ((cx + cy) & 1) ? M_FLOOR2 : M_FLOOR;
    case '|':
    case '-': return wall_for(cx, cy, under);
    case '+':
        if (!is_wall(under(cx - 1, cy)) && !is_wall(under(cx + 1, cy))) return M_DOOR_V;
        return M_DOOR_H;
    case '#': return M_PASSAGE;
    case '%': return M_STAIRS;
    case '^': return M_TRAP;
    case '*': return M_GOLD;
    case '!': return M_POTION;
    case '?': return M_SCROLL;
    case ':': return M_FOOD;
    case ')': return M_WEAPON;
    case ']': return M_ARMOR;
    case '=': return M_RING;
    case '/': return M_STICK;
    case ',': return M_AMULET;
    case '$': return M_MAGIC;
    default:  return M_VOID;
    }
}

/* Creature index for a screen character, or -1: 0 the hero, 1..26 A..Z. */
static int ent_for(int ch) {
    if (ch == '@') return 0;
    if (ch >= 'A' && ch <= 'Z') return ch - 'A' + 1;
    return -1;
}

/* Canvas rows lo..hi of world columns x0..x1 no longer show the world, in
 * either framebuffer. */
static void stale(int x0, int x1, int lo, int hi) {
    if (lo < 0) lo = 0;
    if (hi > NR - 1) hi = NR - 1;
    for (int cx = x0 >> 3; cx <= x1 >> 3; cx++) {
        if (cx < 0 || cx >= MAP_W) continue;
        for (int buf = 0; buf < 2; buf++) {
            if (lo < dirty_lo[buf][cx]) dirty_lo[buf][cx] = (uint8_t)lo;
            if (hi > dirty_hi[buf][cx]) dirty_hi[buf][cx] = (uint8_t)hi;
        }
    }
}

/* The terrain of a cell lands on its own eight screen columns, no higher
 * than the tallest column and no lower than its near edge. */
static int changed_x0 = MAP_W, changed_y0 = MAP_H, changed_x1 = -1, changed_y1 = -1;

static void changed_cell(int cx, int cy) {
    if (cx < changed_x0) changed_x0 = cx;
    if (cx > changed_x1) changed_x1 = cx;
    if (cy < changed_y0) changed_y0 = cy;
    if (cy > changed_y1) changed_y1 = cy;
}

int vox_changed_cells(int box[4]) {
    if (changed_x1 < 0) return 0;
    box[0] = changed_x0; box[1] = changed_y0; box[2] = changed_x1; box[3] = changed_y1;
    changed_x0 = MAP_W; changed_y0 = MAP_H; changed_x1 = changed_y1 = -1;
    return 1;
}

static void stale_cell(int cx, int cy) {
    changed_cell(cx, cy);
    int near = cy * CELL - ROW_MIN + CELL - 1;
    stale(cx * CELL, cx * CELL + CELL - 1, near - (CELL - 1) - COL_MAXH, near);
}

#define MAX_ASSEMBLY 8
static struct {
    vmodel_t model;
    uint8_t x, y, tile;
} assembly[MAX_ASSEMBLY];
static int assembly_count, assembly_age, assembly_dx, assembly_dy;

int vox_assembly_cell(int i, int *cx, int *cy) {
    if (i >= assembly_count) return 0;
    *cx = assembly[i].x;
    *cy = assembly[i].y;
    return 1;
}

const vmodel_t *vox_assembly_model(int cx, int cy) {
    if (assembly_age >= 8) return 0;
    for (int i = 0; i < assembly_count; i++) {
        unsigned tile = assembly[i].tile;
        int end = tile == M_PASSAGE ? 6 : 8;
        if (assembly_age < end && assembly[i].x == cx && assembly[i].y == cy &&
            tile == vox_tile[cy][cx]) return &assembly[i].model;
    }
    return 0;
}

static void build_assembly(int i) {
    unsigned tile = assembly[i].tile;
    int bank = tile != M_PASSAGE;
    int limit = assembly_age / 2 * 3 + (bank ? 0 : 2);
    vmodel_t *m = &assembly[i].model;
    const vmodel_t *base = &vox_models[tile];
    for (int x = 0; x < CELL; x++) {
        for (int y = 0; y < CELL; y++) {
            int dx = assembly_dx > 0 ? x : CELL - 1 - x;
            int dy = assembly_dy > 0 ? y : CELL - 1 - y;
            int order = (assembly_dx ? dx : 0) + (assembly_dy ? dy : 0);
            if (assembly_dx && assembly_dy) order >>= 1;
            int scatter = ((x * 3 + y * 5) ^ (x * y)) & 3;
            if (order + scatter < limit) m->col[x][y] = base->col[x][y];
            else m->col[x][y].h = 0;
        }
    }
}

static void queue_assembly(int x, int y, unsigned tile) {
    if (assembly_count == MAX_ASSEMBLY) return;
    int i = assembly_count++;
    assembly[i].x = (uint8_t)x;
    assembly[i].y = (uint8_t)y;
    assembly[i].tile = (uint8_t)tile;
    build_assembly(i);
}

static void animate_assembly(void) {
    if (!assembly_count || assembly_age >= 8 || (++assembly_age & 1)) return;
    for (int i = 0; i < assembly_count; i++) {
        int end = assembly[i].tile == M_PASSAGE ? 6 : 8;
        if (assembly_age > end) continue;
        if (assembly_age < end) build_assembly(i);
        stale_cell(assembly[i].x, assembly[i].y);
        vox_moving = 1;
    }
}

/* How high the ground is under the middle of a footprint at (x, y). */
static int lift_under(int x, int y) {
    if (parts == preview_parts) return 0;
    return vox_lift[(y + CELL / 2) >> 3][(x + CELL / 2) >> 3];
}

/* The patch of canvas a creature covers where it stands right now. A cell
 * that changes height stales itself, and the creature is redrawn with it,
 * so the tallest ground is allowed for here. */
/* A hero who turns right round is seen side on for two frames on the way.
 * A model has four ways to face and no more, so a quarter turn has
 * nothing between its start and its end to show. */
#define TURN_FRAMES 3
static uint8_t hero_turning, hero_side;

static void hero_turns(const ent_t *hero, unsigned face) {
    if (((hero->face ^ face) & 3) != 2) return;
    hero_turning = TURN_FRAMES;
    hero_side = (uint8_t)((hero->face + 1) & 3);
}

static void stale_ent(const ent_t *e) {
    int x = e->x + e->ox + recoil_x(e);
    int r = e->y + e->oy - ROW_MIN;
    stale(x, x + CELL - 1, r - ENT_ORIGIN - e->z - LIFT_MAX, r + CELL - 1);
}

/* Rogue shows a creature at a cell. If it is one already known and the cell
 * is close, it walks there over `frames` frames; otherwise it is simply
 * there. */
static void ent_place(uint32_t id, int kind, int cx, int cy, int frames) {
    int tx = cx * CELL, ty = cy * CELL;
    ent_t *e = 0;

    for (int i = 0; i < n_ents; i++) {
        if (ents[i].id == id) { e = &ents[i]; break; }
    }
    if (e) {
        int dx = abs(tx - e->tx), dy = abs(ty - e->ty);
        e->seen = 1;
        if (e->kind != kind) {
            e->kind = (uint8_t)kind;
            stale_ent(e);
        }
        if (dx == 0 && dy == 0) return;
        if (id == HERO_ID) hero_turns(e, facing(tx - e->tx, ty - e->ty));
        e->face = facing(tx - e->tx, ty - e->ty);
        e->tx = (int16_t)tx;
        e->ty = (int16_t)ty;
        if (frames > 0 && dx <= SLIDE_MAX * CELL && dy <= SLIDE_MAX * CELL) {
            if (id == HERO_ID) vox_events |= VOX_STEPPED;
            e->left = e->total = (uint8_t)frames;
            return;
        }
        stale_ent(e);
    } else {
        if (n_ents == MAX_ENTS) return;
        e = &ents[n_ents++];
        memset(e, 0, sizeof(*e));
        e->id = id;
        e->kind = (uint8_t)kind;
        e->seen = 1;
        e->tx = (int16_t)tx;
        e->ty = (int16_t)ty;
    }
    e->x = e->tx;
    e->y = e->ty;
    e->left = 0;
    e->z = 0;
    stale_ent(e);
    if (id == HERO_ID) vox_hero_jumped = 1;
}

static void stale_part(const part_t *p) {
    if (parts == preview_parts) return;
    int x = p->x >> 4;
    int r = (p->y >> 4) - (p->z >> 4) - ROW_MIN;
    stale(x, x, r, r);
}

static unsigned chance(void) {
    uint32_t *seed = parts == preview_parts ? &preview_seed : &dungeon_seed;
    *seed = *seed * 1103515245u + 12345u;
    return *seed >> 16;
}

int vox_stained(int cx, int cy) {
    unsigned cell = cy * MAP_W + cx;
    return (stains[cell >> 3] >> (cell & 7)) & 1;
}

static void stain_enemy_floor(const ent_t *e) {
    unsigned cx = e->tx / CELL, cy = e->ty / CELL;
    if (cx >= MAP_W || cy >= MAP_H || vox_stained(cx, cy)) return;
    unsigned cell = cy * MAP_W + cx;
    stains[cell >> 3] |= 1u << (cell & 7);
    stale_cell(cx, cy);
}

static void spatter(const ent_t *e, int count);

/* Turn a creature into loose voxels where it stands: a sample of its
 * sprite, thrown up and outward. */
static void shatter(const ent_t *e, int chunk) {
    int ex = e->x + e->ox, ey = e->y + e->oy;
    int total = 0, skip, n = 0;
    unsigned floating_bands = 0;

    for (int lx = 0; lx < CELL; lx++) {
        for (int k = 0; k < ENT_ROWS; k++) total += ent_sprite[e->kind][lx][k] != 0;
    }
    skip = total / 40 + 1;

    for (int lx = 0; lx < CELL; lx++) {
        for (int k = 0; k < ENT_ROWS; k++) {
            unsigned v = ent_sprite[e->kind][lx][k];
            if (!v || n++ % skip || n_parts == MAX_PARTS) continue;

            /* The sprite is flat; give the pixel a depth somewhere in the
             * footprint, and the height that puts it on the same row. */
            int d = 1 + (int)(chance() % (CELL - 2));
            int y = ey + d, z = d + ENT_ORIGIN - k;
            if (z < 0) { y -= z; z = 0; }
            z += lift_under(ex, ey);

            part_t *p = &parts[n_parts++];
            p->x = (int16_t)((ex + lx) << 4);
            p->y = (int16_t)(y << 4);
            p->z = (int16_t)(z << 4);
            p->vx = (int8_t)((lx * 2 - 7) * 2 + (int)(chance() & 7) - 4);
            p->vy = (int8_t)((int)(chance() & 15) - 8);
            p->vz = (int8_t)(16 + (chance() & 15));
            p->life = PART_LIFE + (chunk ? PART_REST : 0);
            p->pixel = (uint8_t)v;
            p->chunk = (uint8_t)chunk;
            unsigned band = k < ENT_ORIGIN - 4 ? 2 : 0;
            if (chunk && e->kind && lx >= 2 && lx <= 5 &&
                !(floating_bands & (1u << band)) && (v & ~7u) != MAT(MT_SHADOW)) {
                floating_bands |= 1u << band;
                p->chunk = (uint8_t)(PART_BUOYANT + band);
                p->life = 66;
                p->vx = (int8_t)(e->tx / CELL);
                p->vy = (int8_t)(e->ty / CELL);
            }
            stale_part(p);
        }
    }
}

int vox_defeat_target(int *x, int *y) {
    if (!defeat_staged) return 0;
    *x = defeated.x + defeated.ox + CELL / 2;
    *y = defeated.y + defeated.oy + CELL / 2;
    return 1;
}

void vox_defeat_flash(void) {
    if (!defeat_staged) return;
    defeated.flash = FLASH;
    defeated.flash_wait = 0;
    spatter(&defeated, 12);
}

static int adjacent_to_hero(const ent_t *e) {
    int dx = e->tx - vox_hero_cx * CELL;
    int dy = e->ty - vox_hero_cy * CELL;
    return dx >= -CELL && dx <= CELL && dy >= -CELL && dy <= CELL;
}

int vox_duel_target(vox_duel_t *shot) {
    const ent_t *target = 0;
    int nearest = 2 * CELL * CELL + 1;
    for (int i = 0; i < n_ents; i++) {
        const ent_t *e = &ents[i];
        if (!e->kind || !adjacent_to_hero(e)) continue;
        /* Keep the current opponent while it is in reach. Otherwise
         * prefer an edge neighbor over one across a corner. */
        if (e->id == duel_foe) {
            target = e;
            break;
        }
        int dx = e->tx - vox_hero_cx * CELL;
        int dy = e->ty - vox_hero_cy * CELL;
        int distance = dx * dx + dy * dy;
        if (distance < nearest) {
            target = e;
            nearest = distance;
        }
    }
    duel_foe = target ? target->id : 0;
    if (!target) return 0;
    shot->id = target->id;
    shot->x = target->x + CELL / 2;
    shot->y = target->y + CELL / 2;
    shot->dx = target->tx / CELL - vox_hero_cx;
    shot->dy = target->ty / CELL - vox_hero_cy;
    return 1;
}

void vox_hero_hit_flash(int on) {
    for (int i = 0; i < n_ents; i++) {
        ent_t *e = &ents[i];
        if (e->id != HERO_ID) continue;
        stale_ent(e);
        e->flash = on ? FLASH : 0;
        e->flash_wait = 0;
        e->heavy_hit = 0;
        return;
    }
}

static void hero_fragment(int x, int y, int z, int vx, int vy, int vz,
                          unsigned pixel, int chunk) {
    part_t *p = &parts[n_parts++];
    *p = (part_t){
        .x = (int16_t)(x * 16), .y = (int16_t)(y * 16), .z = (int16_t)(z * 16),
        .vx = (int8_t)vx, .vy = (int8_t)vy, .vz = (int8_t)vz,
        .life = chunk >= PART_BUOYANT ? 66 : PART_LIFE + (chunk ? PART_REST : 0),
        .pixel = (uint8_t)pixel, .chunk = (uint8_t)chunk,
    };
    stale_part(p);
}

static void spatter(const ent_t *e, int count) {
    int ex = e->x + e->ox, ey = e->y + e->oy;
    int floor = lift_under(ex, ey) + e->z;
    for (int n = 0; n < count && n_parts < MAX_PARTS; n++) {
        int vx = (int)(chance() % 55) - 27;
        int vy = (int)(chance() % 47) - 23;
        int vz = 17 + (int)(chance() & 15);
        int z = floor + 5 + (int)(chance() & 3);
        unsigned pixel = MAT(MT_RED) | (n & 1);
        if (e->kind) pixel |= PART_ENEMY_SPATTER;
        hero_fragment(ex + CELL / 2, ey + CELL / 2, z, vx, vy, vz, pixel, 0);
    }
}

/* The impact has its own palette. Body fragments keep their material. */
static void hero_impact(const ent_t *e, death_blow_t blow) {
    static const struct {
        uint8_t material, count, spread, push, rise;
    } impact[DEATH_STYLE_COUNT] = {
        [DEATH_CLAW]  = { MT_RED,    28, 25,  0, 17 },
        [DEATH_CUT]   = { MT_RED,    25, 12,  0, 12 },
        [DEATH_SLICES]= { MT_RED,    24, 15,  0, 10 },
        [DEATH_FLATTEN] = { MT_RED, 22, 19, 6, 4 },
        [DEATH_DART] = { MT_RED, 6, 5, 6, 5 },
        [DEATH_CRUSH] = { MT_RED,    22, 19,  6,  4 },
        [DEATH_PIERCE] = { MT_RED,    20,  6, 32,  8 },
        [DEATH_DAGGER] = { MT_RED,     9,  6,  2,  6 },
        [DEATH_SPEAR]  = { MT_RED,    17,  8, 18,  9 },
        [DEATH_ARROW_SHOT] = { MT_RED, 10,  8, 12, 8 },
        [DEATH_DRAIN] = { MT_PURPLE, 14,  9,  0, 16 },
        [DEATH_FLAME] = { MT_ORANGE, 30, 18,  9, 26 },
        [DEATH_FROST] = { MT_ICE,    20, 10,  6,  8 },
        [DEATH_SPARK] = { MT_YELLOW, 24, 29,  5, 20 },
    };
    unsigned style = blow.style;
    if (!impact[style].count) return;
    while (n_parts > MAX_PARTS / 8) stale_part(&parts[--n_parts]);
    int x = e->x + e->ox + CELL / 2, y = e->y + e->oy + CELL / 2;
    int floor = lift_under(x - CELL / 2, y - CELL / 2) + e->z;
    int spread = impact[style].spread;
    for (unsigned n = 0; n < impact[style].count && n_parts < MAX_PARTS; n++) {
        int vx = (int)(chance() % (2 * spread + 1)) - spread + blow.dx * impact[style].push;
        int vy = (int)(chance() % (2 * spread + 1)) - spread + blow.dy * impact[style].push;
        int vz = impact[style].rise + (int)(chance() & 15);
        unsigned material = impact[style].material;
        if (style == DEATH_FLAME && (n & 2)) material = MT_YELLOW;
        if (style == DEATH_SPARK && (n & 2)) material = MT_PAPER;
        int z = floor + (style == DEATH_CRUSH ? 3 : 6) + (int)(chance() & 3);
        hero_fragment(x, y, z, vx, vy, vz, MAT(material) | (n & 1), PART_SMALL);
    }
}

void vox_hero_spatter(death_blow_t blow) {
    for (int i = 0; i < n_ents; i++) {
        if (ents[i].id == HERO_ID) {
            hero_impact(&ents[i], blow);
            return;
        }
    }
}

/* Move intact sections first. The breakup starts from this same pose. */
int vox_body_height(const vcol_t model[CELL][CELL]) {
    int height = 0;
    for (int x = 0; x < CELL; x++)
        for (int y = 0; y < CELL; y++)
            if (model[x][y].h > height) height = model[x][y].h;
    return height;
}

int vox_enemy_pose_ticks(death_style_t style) {
    static const uint8_t ticks[DEATH_STYLE_COUNT] = {
        [DEATH_CUT] = 30, [DEATH_SLICES] = DEATH_SPLIT_TICKS,
        [DEATH_CRUSH] = 31,
        [DEATH_BOW_STRIKE] = 14, [DEATH_ARROW_SHOT] = 29, [DEATH_ARROW] = 12,
        [DEATH_DAGGER] = 25, [DEATH_DART] = 22, [DEATH_SHURIKEN] = 20,
        [DEATH_SPEAR] = 30,
    };
    return ticks[style];
}

int vox_hero_death_ticks(death_style_t style) {
    static const uint8_t ticks[DEATH_STYLE_COUNT] = {
        [DEATH_FLATTEN] = 32, [DEATH_DART] = 22,
        [DEATH_CLAW] = 13, [DEATH_PIERCE] = 15, [DEATH_DRAIN] = 26,
        [DEATH_FLAME] = 48, [DEATH_FROST] = 56, [DEATH_SPARK] = 32,
        [DEATH_COLLAPSE] = 24, [DEATH_SLICES] = DEATH_SPLIT_TICKS,
#ifdef PERSP
        [DEATH_CUT] = 46, [DEATH_CRUSH] = DEATH_SINK_TICKS + 10,
        [DEATH_DAGGER] = 42, [DEATH_SPEAR] = 46, [DEATH_ARROW_SHOT] = 44,
#else
        [DEATH_CUT] = 9, [DEATH_CRUSH] = 5,
#endif
    };
    return ticks[style];
}

int vox_death_articulated(death_style_t style) {
    return style == DEATH_FLATTEN || style == DEATH_CRUSH || style == DEATH_CUT || style == DEATH_DAGGER ||
           style == DEATH_SPEAR || style == DEATH_ARROW_SHOT ||
           vox_death_elemental(style);
}

int vox_death_elemental(death_style_t style) {
    return style == DEATH_FLAME || style == DEATH_FROST || style == DEATH_SPARK;
}

unsigned vox_death_material(death_style_t style, int age, int height,
                            int x, int y, int z, unsigned material) {
    if (style == DEATH_FROST) {
        int frost_line = (age - 3) * height / 22;
        int uneven = (x + 3 * y + z) & 3;
        if (z + uneven <= frost_line) {
            int crack = (x + y + z / 2 + (z >= height / 2 ? 2 : 0)) & 7;
            if (age >= 44 && (crack == 0 || (age >= 50 && crack == 4 && z >= height / 2)))
                return MAT(MT_PAPER);
            return uneven ? MAT(MT_ICE) : MAT(MT_STONE);
        }
    }
    if (style == DEATH_FLAME && age >= 18 + z + ((x + y) & 3))
        return MAT(MT_SHADOW);
    if (style == DEATH_SPARK && (age < 4 || (age >= 8 && age < 12) ||
                               (age >= 16 && age < 20)) && ((x + y + z) & 1))
        return MAT(MT_YELLOW);
    return material;
}

int vox_death_face(death_style_t style, int age, int face) {
    return style == DEATH_ARROW_SHOT && age >= 4 ? (face + 1) & 3 : face;
}

static int ramp(int age, int start, int end, int amount) {
    if (age <= start) return 0;
    if (age >= end) return amount;
    return (age - start) * amount / (end - start);
}

/* Tip the model as one piece around its feet. The quarter-turn easing is
 * integer-only and the same transform is used for the final fragments. */
static void death_tip(int age, int first, int last, int dx, int dy, int *x, int *y, int *z) {
    static const uint8_t sine[] = { 0, 25, 49, 71, 91, 106, 118, 126, 128 };
    int step = ramp(age, first, last, 8);
    if (!step) return;
    int depth = ((*x - CELL / 2) * dx + (*y - CELL / 2) * dy) / (dx && dy ? 2 : 1);
    int offset = (*z * sine[step] + depth * (sine[8 - step] - 128)) / 128;
    *x += dx * offset;
    *y += dy * offset;
    *z = (*z * sine[8 - step] + (CELL / 2 - depth) * sine[step]) / 128;
}

void vox_death_pose(death_blow_t blow, int age, int height, int hero, int *x, int *y, int *z) {
    int cut = (height + 2) / 3;
    if (blow.style == DEATH_FLATTEN) {
        int compression = ramp(age, 0, 9, 7) - ramp(age, 9, 15, 2) + ramp(age, 15, 30, 2);
        *z = (*z * (8 - compression)) / 8;
        return;
    }
    if (hero && blow.style == DEATH_COLLAPSE) {
        *z -= ramp(age, 0, 10, 4);
        if (*z < 0) *z = 0;
        death_tip(age, 9, 24, blow.dx, blow.dy, x, y, z);
        return;
    }
    if (blow.style == DEATH_FLAME) {
        int lean = age < 27 ? ((age / 4) & 1 ? 1 : -1) : 0;
        if (*z >= height / 2) {
            *x += lean * -blow.dy;
            *y += lean * blow.dx;
        }
        *z -= ramp(age, 26, 43, 4);
        if (*z < 0) *z = 0;
        death_tip(age, 32, 48, blow.dx, blow.dy, x, y, z);
        return;
    }
    if (blow.style == DEATH_FROST) {
        if (age >= 12 && age < 36 && *z >= height / 2) {
            int shake = (age / 4) & 1 ? 1 : -1;
            *x -= blow.dy * shake;
            *y += blow.dx * shake;
            if (*z >= height - 3 && shake > 0) (*z)++;
        }
        return;
    }
    if (blow.style == DEATH_SPARK) {
        if (age < 20) {
            int jerk = age % 8 < 4 ? 1 : -1;
            if (*z >= height / 2) {
                *x -= blow.dy * jerk;
                *y += blow.dx * jerk;
            }
            if (jerk > 0) *z += 2;
        }
        death_tip(age, 21, 32, blow.dx, blow.dy, x, y, z);
        return;
    }
    if (blow.style == DEATH_CRUSH) {
        static const uint8_t stomp[] = { 0, 1, 2, 1, 0, 0 };
        if (hero) {
            int sink = age < 18 ? stomp[age % 6] + age / 6 : 2 + ramp(age, 18, 40, height);
            *z -= sink;
        } else {
            /* A flat pancake rebounds once before slipping into the pool. */
            int squash = ramp(age, 0, 4, 4) - ramp(age, 7, 10, 1);
            *z -= (*z * squash) / 8 + ramp(age, 12, 24, height);
        }
        return;
    }
    if (blow.style == DEATH_CUT) {
        int side = (blow.dx ? *x : *y) < CELL / 2 ? -1 : 1;
        int open = hero ? 19 : 11;
        int slide = ramp(age, open, hero ? 38 : 23, 5);
        *x += blow.dx * side * slide;
        *y += blow.dy * side * slide;
        if (age < open && *z > height / 3) *z += ramp(age, 3, 9, 1);
        death_tip(age, hero ? 34 : 21, hero ? 46 : 30,
                  blow.dx * side, blow.dy * side, x, y, z);
        return;
    }
    if (blow.style == DEATH_DAGGER) {
        int knee = hero ? 12 : 10, tip = hero ? 26 : 15;
        int side = (*x - CELL / 2) * -blow.dy + (*y - CELL / 2) * blow.dx;
        if (age < tip && *z >= height / 3 && *z < height * 2 / 3 && side <= -2) {
            *x += blow.dx * ramp(age, 1, 5, 1) + blow.dy;
            *y += blow.dy * ramp(age, 1, 5, 1) - blow.dx;
            *z += ramp(age, 2, 6, 1);
        }
        if (*z >= height - 3) *z -= ramp(age, 4, 9, 1);
        *z -= ramp(age, knee - 3, knee + 6, 3);
        if (*z < 0) *z = 0;
        death_tip(age, tip, hero ? 42 : 25, -blow.dx, -blow.dy, x, y, z);
        return;
    }
    if (blow.style == DEATH_SPEAR || blow.style == DEATH_ARROW_SHOT) {
        int arrow = blow.style == DEATH_ARROW_SHOT;
        int topple = arrow ? (hero ? 30 : 17) : (hero ? 33 : 20);
        int shove = ramp(age, 0, arrow ? 5 : 8, arrow ? 4 : 5);
        if (!arrow && age < topple && *z < 3 &&
            ((*x - CELL / 2) * -blow.dy + (*y - CELL / 2) * blow.dx) < 0)
            *z += ramp(age, 2, 7, 2) - ramp(age, topple - 4, topple, 2);
        if (arrow && age < topple) {
            if (*z >= height - 3) *z -= ramp(age, 5, 10, 2);
            int outer = (*x - CELL / 2) * -blow.dy + (*y - CELL / 2) * blow.dx;
            int reach = ramp(age, hero ? 12 : 7, hero ? 18 : 12, 1);
            if (*z >= height / 3 && *z < height * 2 / 3 && outer <= -2) {
                *x -= blow.dy * reach;
                *y += blow.dx * reach;
                *z += reach;
            }
        }
        if (!arrow) shove -= ramp(age, topple - 6, topple, 2);
        *x += blow.dx * shove;
        *y += blow.dy * shove;
        int direction = arrow ? 1 : -1;
        death_tip(age, topple, arrow ? (hero ? 44 : 29) : (hero ? 46 : 30),
                  direction * blow.dx, direction * blow.dy, x, y, z);
        return;
    }
    int push = 0, drop = 0;
    switch (blow.style) {
        case DEATH_BOW_STRIKE:
            push = age < 6 ? age / 2 : (14 - age) / 4;
            drop = age > 8 ? 2 : 0;
            break;
        case DEATH_ARROW:
            push = age < 6 ? age / 3 : 1;
            drop = age > 6 ? 1 : 0;
            break;
        case DEATH_DART:
            push = (age / 2) % 3 - 1;
            drop = age > 12 ? (age - 12) / 3 : 0;
            break;
        case DEATH_SHURIKEN: {
            int turn = age / 4;
            for (int i = 0; i < (turn & 3); i++) {
                int old_x = *x;
                *x = CELL - 1 - *y;
                *y = old_x;
            }
            drop = age / 7;
            break;
        }
        default: break;
    }
    *x += blow.dx * push;
    *y += blow.dy * push;
    *z -= drop;
    int slide = age < 6 ? 0 : (age - 6) * 4 / (DEATH_SPLIT_TICKS - 6);
    if (blow.style == DEATH_SLICES) {
        int band = *z >= 2 * cut ? 2 : *z >= cut ? 1 : 0;
        int shift = band == 1 ? -slide : band == 2 ? slide : 0;
        *x += blow.dx * shift;
        *y += blow.dy * shift;
        /* A brief vertical gap makes the three cuts readable as slabs. */
        *z += band * (age < 6 ? age / 3 : age < 24 ? 2 : (DEATH_SPLIT_TICKS - age) / 3);
    }
}

static void pool_pop(const ent_t *e) {
    int x = e->tx + CELL / 2, y = e->ty + CELL / 2;
    int z = parts == preview_parts ? 2 : vox_height_at(e->tx / CELL, e->ty / CELL) + 1;
    for (int n = 0; n < 5 && n_parts < MAX_PARTS; n++)
        hero_fragment(x, y, z, (n - 2) * 6, ((n * 3) % 5 - 2) * 5,
                      8 - (n & 1) * 3, MAT(MT_RED) | 1, PART_SMALL);
}

void vox_hero_pool_pop(void) {
    for (int i = 0; i < n_ents; i++) {
        ent_t *e = &ents[i];
        if (e->id != HERO_ID) continue;
        pool_pop(e);
        stale_ent(e);
        *e = ents[--n_ents];
        return;
    }
}

static void break_body(const ent_t *e, const vcol_t model[CELL][CELL], death_blow_t blow) {
    static const struct {
        uint8_t spread, push;
        int8_t rise;
    } breakup[DEATH_STYLE_COUNT] = {
        [DEATH_CLAW]   = { 2,  0,   4 },
        [DEATH_CUT]    = { 1,  0,   0 },
        [DEATH_SLICES] = { 1,  0,   1 },
        [DEATH_CRUSH]  = { 3,  2, -15 },
        [DEATH_FLATTEN] = { 4, 0, 6 },
        [DEATH_PIERCE] = { 1, 25,   4 },
        [DEATH_DRAIN]  = { 0,  0,  -9 },
        [DEATH_FLAME]  = { 2,  1,  15 },
        [DEATH_FROST]  = { 2,  0,  -7 },
        [DEATH_SPARK]  = { 3,  7,  16 },
        [DEATH_COLLAPSE] = { 0, 0, -15 },
        [DEATH_BOW_STRIKE] = { 2,  6, 10 },
        [DEATH_ARROW_SHOT] = { 1, 21,  3 },
        [DEATH_ARROW]     = { 2,  9,  1 },
        [DEATH_DAGGER]    = { 0,  1, -8 },
        [DEATH_DART]      = { 1,  3,  3 },
        [DEATH_SHURIKEN]  = { 4,  2, 11 },
        [DEATH_SPEAR]     = { 1, 23, -3 },
    };
    unsigned style = blow.style;
    int ex = e->x + e->ox, ey = e->y + e->oy;
    int floor = lift_under(ex, ey) + e->z;

    if (model) {
        int preview = parts == preview_parts;
        int limit = preview ? VOX_PREVIEW_PARTS : MAX_PARTS;
        int height = vox_body_height(model);
        int pose_ticks = e->kind ? vox_enemy_pose_ticks(blow.style) : vox_hero_death_ticks(blow.style);
        unsigned floating_bands = 0;
        int face = vox_death_face(blow.style, pose_ticks, e->face);
        for (int x = 0; x < CELL; x++) {
            for (int y = 0; y < CELL; y++) {
                const vcol_t *col = vox_model_column(model, face, x, y);
                for (int z = 0; z < col->h && n_parts < limit; z++) {
                    unsigned material = col->c[z];
                    if (!material || material == VOX_AIR_GAP || material == MAT(MT_SHADOW) ||
                        (!preview && (x + y + z) % 6)) continue;
                    material = vox_death_material(style, pose_ticks, height, x, y, z, material);
                    int push = breakup[style].push;
                    int vx = (2 * x - 7) * breakup[style].spread + blow.dx * push
                             + (int)(chance() & 7) - 3;
                    int vy = (2 * y - 7) * breakup[style].spread + blow.dy * push
                             + (int)(chance() & 7) - 3;
                    int vz = breakup[style].rise + (int)(chance() & 7);
                    int kind = style == DEATH_FLAME && !preview && e->kind ? PART_SMALL : PART_CHUNK;
                    if (style == DEATH_FLAME && ((x + y) & 3) == 0)
                        material = MAT(MT_ORANGE);
                    unsigned band = z >= 9 ? 2 : z >= 3 ? 1 : 0;
                    if (!e->kind && parts != preview_parts && (style == DEATH_CLAW || style == DEATH_PIERCE) && x >= 2 && x <= 5 && y >= 2 && y <= 5 &&
                        !(floating_bands & (1u << band))) {
                        floating_bands |= 1u << band;
                        kind = PART_BUOYANT + band;
                        vx = vox_hero_cx;
                        vy = vox_hero_cy;
                    }
                    int px = x, py = y, pz = z;
                    if (pose_ticks && style != DEATH_CRUSH) {
                        vox_death_pose(blow, pose_ticks, height, !e->kind, &px, &py, &pz);
                        if (style == DEATH_CUT || style == DEATH_SLICES) {
                            vx += (px - x) * 3;
                            vy += (py - y) * 3;
                        }
                    }
                    /* A tipped half can rotate below the stand. Retain
                     * its voxels at the surface for the preview burst. */
                    if (pz < 0) {
                        if (!preview) continue;
                        pz = 0;
                    }
                    hero_fragment(ex + px, ey + py, floor + 1 + pz, vx, vy, vz, material + 1, kind);
                }
            }
        }
    } else {
        shatter(e, 0);
    }
}

void vox_hero_shatter(const vcol_t model[CELL][CELL], death_blow_t blow) {
    for (int i = 0; i < n_ents; i++) {
        ent_t *e = &ents[i];
        if (e->id != HERO_ID) continue;
        break_body(e, model, blow);
        stale_ent(e);
        *e = ents[--n_ents];
        return;
    }
}

void vox_release_defeat(const vcol_t model[CELL][CELL], death_blow_t blow) {
    if (!defeat_staged) return;
    stale_ent(&defeated);
    if (blow.style == DEATH_CRUSH) pool_pop(&defeated);
    else if (model) break_body(&defeated, model, blow);
    else shatter(&defeated, 1);
    stain_enemy_floor(&defeated);
    vox_events |= VOX_BURST;
    defeat_staged = 0;
}

int vox_particles_active(void) { return n_parts != 0; }

static int drift_toward(int difference, int speed) {
    return difference < -speed ? -speed : difference > speed ? speed : difference;
}

/* An eighth of a turn in eight steps. Use the launch velocity for a
 * reproducible spin without consuming any of Rogue's random sequence. */
static unsigned flying_spin(const part_t *p) {
    int step = 1 + ((p->vx ^ p->vy) & 1);
    if (p->vx < p->vy) step = -step;
    return ((PART_LIFE + PART_REST - p->life) * step) & 31;
}

unsigned vox_piece_spin(int i) {
    const part_t *p = &parts[i];
    if (p->chunk != PART_CHUNK) return 0;
    return p->life <= 2 * PART_REST ? (unsigned)p->vx & 31 : flying_spin(p);
}

static void parts_animate(void) {
    for (int i = 0; i < n_parts; ) {
        part_t *p = &parts[i];
        stale_part(p);
        int rest = p->chunk ? 2 * PART_REST : PART_REST;
        if (p->chunk >= PART_BUOYANT) {
            static const int8_t pool_x[] = { -23, 22, 0 };
            static const int8_t pool_y[] = {  10,  9, -23 };
            int floating = p->chunk >= PART_FLOATING;
            unsigned band = p->chunk - (floating ? PART_FLOATING : PART_BUOYANT);
            int phase = (p->life + band * 5) & 15;
            int bob = phase < 8 ? phase : 15 - phase;
            int target_x = (p->vx * CELL + CELL / 2) * 16 + pool_x[band];
            int target_y = (p->vy * CELL + CELL / 2) * 16 + pool_y[band];
            if (floating) {
                target_x += bob - 3;
                target_y -= bob - 3;
            }
            p->x += drift_toward(target_x - p->x, floating ? 1 : 5);
            p->y += drift_toward(target_y - p->y, floating ? 1 : 5);
            if (!floating) {
                p->z += p->vz;
                p->vz -= GRAVITY;
            }
        } else if (p->life > rest) {
            p->x += p->vx;
            p->y += p->vy;
            p->z += p->vz;
            p->vz -= GRAVITY;
        }
        if (--p->life == 0 || p->x < 0 || p->x >= (MAP_W * CELL) << 4 ||
            p->y < CELL << 4 || p->y >= ((MAP_H - 1) * CELL) << 4) {
            *p = parts[--n_parts];
            continue;
        }
        int cx = p->x >> 7, cy = p->y >> 7;
        int floor = parts == preview_parts ? 16 : vox_lift[cy][cx] << 4;
        if (p->chunk >= PART_BUOYANT) {
            const vcol_t *terrain = &vox_models[vox_tile[cy][cx]].col[(p->x >> 4) & 7][(p->y >> 4) & 7];
            int surface = floor + terrain->h * 16;
            if (p->chunk < PART_FLOATING && p->z <= surface && p->vz <= 0)
                p->chunk += PART_FLOATING - PART_BUOYANT;
            if (p->chunk >= PART_FLOATING) {
                int phase = (p->life + p->pixel) & 15;
                p->z = (int16_t)(surface + 5 + (phase < 8 ? phase : 15 - phase));
            }
        } else if (p->z <= floor && p->vz <= 0) {
            p->z = (int16_t)floor;
            if (p->life > rest) {
                /* No horizontal integration after landing. Save the last
                 * angle in the retired velocity byte. */
                if (p->chunk == PART_CHUNK) {
                    p->vx = (int8_t)flying_spin(p);
#ifdef ENCOUNTER
                    /* Record first contact in simulation order, even when
                     * several ticks run between pictures. The retired Y
                     * velocity travels with the cube during compaction. */
                    if (parts == preview_parts && preview_chunks) {
                        int rank = 10 * ++preview_landed - 6 * preview_chunks;
                        if ((p->pixel & ~7u) == MAT(MT_ORANGE) && preview_flame)
                            p->pixel = MAT(MT_SHADOW) + 1;
                        p->vy = rank <= 0 ? 0 : rank > preview_chunks ? VOX_DISSOLVE_TICKS + 1 :
                            (rank * VOX_DISSOLVE_TICKS + preview_chunks - 1) / preview_chunks;
                    }
#endif
                }
                p->life = (uint8_t)rest;
            }
        }
        stale_part(p);
        i++;
    }
}

/* The bestiary shares the effects, but its simulation never advances the
 * dungeon's particles, random sequence, entities or terrain. */
void vox_preview_begin(int kind, int face, int x, int y, death_blow_t blow,
                       const vcol_t model[CELL][CELL], int age, vox_part_t *storage) {
    preview_parts = storage;
    dungeon_part_count = n_parts;
    parts = preview_parts;
    n_parts = preview_part_count;
    if (age < 0 || age < preview_tick) {
        preview_tick = -1;
#ifdef ENCOUNTER
        preview_chunks = preview_landed = 0;
#endif
        n_parts = 0;
        preview_seed = 12345;
    }
    ent_t target = { .kind = kind, .face = face, .x = x, .y = y, .tx = x, .ty = y };
    int release = kind ? vox_enemy_pose_ticks(blow.style) : vox_hero_death_ticks(blow.style);
    while (preview_tick < age) {
        int t = ++preview_tick;
        if (t == 0) {
            if (kind) spatter(&target, 12);
            else hero_impact(&target, blow);
        }
        if (t == release) {
            if (blow.style == DEATH_CRUSH) pool_pop(&target);
            else {
#ifdef ENCOUNTER
                int before = n_parts;
#endif
                break_body(&target, model, blow);
#ifdef ENCOUNTER
                preview_chunks = kind ? 0 : n_parts - before;
                preview_flame = blow.style == DEATH_FLAME;
                preview_landed = 0;
#endif
            }
        }
        parts_animate();
    }
}

#ifdef ENCOUNTER
int vox_piece_visible(int i, int dissolve) {
    const part_t *p = &parts[i];
    return p->life > 2 * PART_REST || p->vy > dissolve;
}

int vox_settle_age(int age) {
    /* Release itself advances the simulation once. */
    enum { LAST = PART_LIFE - PART_REST - 1 };
    return age < LAST ? age : LAST;
}
#endif

void vox_preview_end(void) {
    preview_part_count = n_parts;
    n_parts = dungeon_part_count;
    parts = dungeon_parts;
}

/* Wind-up, contact, follow-through. Weapon offsets are relative to the
 * front-facing hero. Tilt brings the upper end forward around the grip. */
const vox_attack_pose_t *vox_attack_pose(int weapon, unsigned remaining) {
    static const vox_attack_pose_t poses[10][3] = {
        { {-1,0, 0,-1,2,-1}, { 3,1, 0,1,0,3}, { 1,0, 0,2,-1,3} }, /* mace */
        { {-1,0, 0,-2,1,-2}, { 3,0, 0,1,1,-4}, { 1,0, 1,1,0,-3} }, /* sword */
        { { 0,0, 0,-1,1, 0}, { 2,0, 0,2,1,1}, { 0,0, 0,1, 0,1} }, /* bow */
        { { 0,0, 0,-1,1, 0}, { 2,0, 0,1,2,3}, { 1,0, 0,1, 1,1} }, /* arrow */
        { { 0,0, 0,-1,1, 0}, { 4,0, 0,2,1,4}, { 2,0, 0,1, 0,2} }, /* dagger */
        { {-2,0, 0,-2,2,-3}, { 2,1, 0,1,1,-5}, { 1,0, 1,2, 0,-4} }, /* two-handed sword */
        { { 0,0, 0,-1,2,-1}, { 2,0, 0,2,2,3}, { 0,0, 0,1, 1,0} }, /* dart */
        { {-1,0, 0,-1,1,-1}, { 2,0, 0,2,1,3}, { 1,0, 1,1, 0,2} }, /* shuriken */
        { {-1,0, 0,-2,1, 2}, { 4,0, 0,1,0,5}, { 2,0, 0,1, 0,4} }, /* spear */
        { {-1,0, 0, 0,0, 0}, { 3,0, 0,0,0,0}, { 1,0, 0,0, 0,0} }, /* unarmed */
    };
    /* Raise, display, settle. No extra movement or turns while equipping. */
    static const vox_attack_pose_t show[9][3] = {
        { {0,0,0,0,2,-1}, {0,0,0,0,4,-2}, {0,0,0,1,2,1} }, /* mace */
        { {0,0,0,1,2,-2}, {0,0,0,1,1,0},  {0,0,0,1,2,2} }, /* sword */
        { {0,0,0,1,1,1},  {0,0,0,1,2,-1}, {0,0,0,0,1,0} }, /* bow */
        { {0,0,0,0,2,-2}, {0,0,0,1,5,0},  {0,0,0,1,2,2} }, /* arrow */
        { {0,0,0,0,2,-3}, {0,0,0,1,4,0},  {0,0,0,1,1,3} }, /* dagger */
        { {0,0,0,1,2,-2}, {0,0,0,1,1,0},  {0,0,0,1,2,1} }, /* two-handed */
        { {0,0,0,1,1,1},  {0,0,0,1,4,-2}, {0,0,0,0,2,2} }, /* dart */
        { {0,0,0,0,1,-2}, {0,0,0,1,3,1},  {0,0,0,1,1,3} }, /* star */
        { {0,0,0,1,0,2},  {0,0,0,1,1,0},  {0,0,0,0,0,-1} }, /* spear */
    };
    if (remaining >= VOX_RAISE && remaining <= VOX_LOWER && (unsigned)weapon < 9)
        return &show[weapon][remaining - VOX_RAISE];
    if (remaining <= 2) return 0;
    unsigned phase = remaining >= 10 ? 0 : remaining >= 6 ? 1 : 2;
    return &poses[(unsigned)weapon < 9 ? weapon : 9][phase];
}

static void hero_follow(void) {
    for (int i = 0; i < n_ents; i++) {
        if (ents[i].id != HERO_ID) continue;
        vox_hero_x = ents[i].x;
        vox_hero_y = ents[i].y;
        vox_hero_busy = ents[i].left || ents[i].lunge || ents[i].heavy_hit || impact_left;
        vox_hero_face = ents[i].face;
        return;
    }
    vox_hero_busy = 0;
}

void vox_animate(void) {
    vox_moving = hero_appearance_changed;
    hero_appearance_changed = 0;
    /* The frame the turn ends on is drawn too: it is the first to show
     * the way he now faces. */
    if (hero_turning) {
        hero_turning--;
        vox_moving = 1;
    }
    if (low_hp && ++low_hp_phase == 2 * LOW_HP_HALF) low_hp_phase = 0;
    ent_t *recoiling = 0;
    for (int i = 0; i < n_ents; i++) {
        ent_t *e = &ents[i];
        if (low_hp && e->id == HERO_ID &&
            (low_hp_phase == 0 || low_hp_phase == LOW_HP_HALF)) {
            stale_ent(e);
            vox_moving = 1;
        }
        if (!impact_left && e->heavy_hit && !e->flash_wait) {
            stale_ent(e);
            e->heavy_hit = 0;
            impact_id = e->id;
            impact_left = IMPACT_HOLD + 1;
        }
        if (impact_left && e->id == impact_id) recoiling = e;
    }
    if (impact_left) {
        if (recoiling) stale_ent(recoiling);
        impact_left--;
        if (recoiling) stale_ent(recoiling);
        vox_moving = 1;
        hero_follow();
        return;
    }
    animate_assembly();
    for (int i = 0; i < n_ents; i++) {
        ent_t *e = &ents[i];
        if (!e->left && !e->lunge && !e->flash) continue;
        vox_moving = 1;

        stale_ent(e);
        if (e->left) {
            e->x += (e->tx - e->x) / e->left;
            e->y += (e->ty - e->y) / e->left;
            e->left--;
            e->z = e->left ? hop_z[(e->total - e->left) & 7] : 0;
        }
        if (e->wait) {
            e->wait--;
        } else if (e->lunge) {
            e->lunge--;
            int reach = lunge_reach[e->lunge];
#ifdef PERSP
            if (e->id == HERO_ID) {
                const vox_attack_pose_t *pose = vox_attack_pose(vox_hero_weapon, e->lunge);
                reach = pose ? pose->reach : 0;
                e->z = pose ? pose->hop : 0;
            }
#endif
            e->ox = (int8_t)(e->ldx * reach);
            e->oy = (int8_t)(e->ldy * reach);
        }
        if (e->flash_wait) e->flash_wait--;
        else if (e->flash) e->flash--;
        stale_ent(e);
    }
    parts_animate();
    hero_follow();
}

void vox_jab(uint32_t id) {
    ent_t *hero = 0, *e = 0;

    for (int i = 0; i < n_ents; i++) {
        if (ents[i].id == HERO_ID) hero = &ents[i];
        if (ents[i].id == id) e = &ents[i];
    }
    if (!hero || !e) return;
    e->ldx = (int8_t)((hero->tx > e->tx) - (hero->tx < e->tx));
    e->ldy = (int8_t)((hero->ty > e->ty) - (hero->ty < e->ty));
    e->lunge = LUNGE;
    e->wait = JAB_WAIT;
    if (e->ldx || e->ldy) e->face = facing(e->ldx, e->ldy);
    /* If the hero was just hurt, this is the blow that did it. */
    if (hero_hit_pending) {
        hero->flash_wait = JAB_WAIT + 2;
        if (!duel_foe && adjacent_to_hero(e)) duel_foe = id;
        hero_hit_pending = 0;
    }
}

static inline int spatter_dimmed(const part_t *p) {
    return (p->pixel & PART_ENEMY_SPATTER) && p->life <= PART_LIFE - 2;
}

int vox_piece(int i, int *x, int *y, int *z, unsigned *colour) {
    if (i >= n_parts) return 0;
    const part_t *p = &parts[i];
    *x = p->x;
    *y = p->y;
    *z = p->z;
    *colour = (p->pixel & ~7u) + ((p->pixel & 1) ? 7 : 5) - spatter_dimmed(p);
    return p->chunk ? 2 : 1;
}

int vox_creature(int i, vox_creature_t *c) {
    if (i >= n_ents + defeat_staged) return 0;
    const ent_t *e = i < n_ents ? &ents[i] : &defeated;
    c->x = e->x + e->ox + recoil_x(e);
    c->y = e->y + e->oy;
    c->z = e->z;
    c->kind = e->kind;
    c->face = e->id == HERO_ID && hero_turning ? hero_side : e->face;
    c->attack = e->wait ? 0 : e->lunge;
    if (e->id == HERO_ID && !c->attack) c->attack = vox_presentation(present_left);
    if (defeat_staged && e->id == HERO_ID)
        c->face = facing(defeated.x - e->x, defeated.y - e->y);
    c->flash = creature_flash(e);
    c->defeated = e == &defeated;
    return 1;
}

void vox_hero_turn(int dx, int dy) {
    for (int i = 0; i < n_ents; i++) {
        ent_t *hero = &ents[i];
        if (hero->id != HERO_ID) continue;
        uint8_t face = facing(dx, dy);
        if (hero->face != face) {
            stale_ent(hero);
            hero_turns(hero, face);
            hero->face = face;
            vox_hero_face = face;
            hero_appearance_changed = 1;
        }
        return;
    }
}

void vox_hero_lunge(int dx, int dy) {
    present_left = 0;
    for (int i = 0; i < n_ents; i++) {
        if (ents[i].id != HERO_ID) continue;
        ents[i].lunge = LUNGE;
        ents[i].ldx = (int8_t)dx;
        ents[i].ldy = (int8_t)dy;
        ents[i].face = facing(dx, dy);
        vox_hero_busy = 1;
        vox_events |= VOX_SWUNG;
    }
}

static unsigned passage_at(int x, int y) {
    return (unsigned)x < MAP_W && y > 0 && y < MAP_H - 1 &&
           vox_tile[y][x] == M_PASSAGE;
}

/* What lines a discovered passage at an empty cell, and how it is lit:
 * M_VOID for nothing. Blank screen cells can conceal a real floor or door,
 * so the underlying cell is checked before scenery is placed there. The
 * answer depends on the passages and their light no more than two cells
 * away. */
static unsigned fringe_for(int x, int y, vox_under_fn under, unsigned *lit) {
    unsigned rock = M_VOID, light = vox_light[y][x];
    unsigned edges = 0;
    for (int d = 0; d < 4; d++) {
        int nx = x + edge_x[d], ny = y + edge_y[d];
        if (!passage_at(nx, ny)) continue;
        if (!edges || vox_light[ny][nx] > light) light = vox_light[ny][nx];
        if (!edges) rock = M_ROCK_EDGE + d;
        edges |= 1u << d;
    }
    for (int d = 0; edges && d < 4; d++) {
        unsigned pair = (1u << d) | (1u << ((d + 1) & 3));
        if ((edges & pair) != pair) continue;
        rock = M_ROCK_JOIN + d;
        break;
    }
    if (rock == M_VOID) {
        for (int d = 0; d < 4; d++) {
            int next = (d + 1) & 3;
            int nx = x + edge_x[d] + edge_x[next];
            int ny = y + edge_y[d] + edge_y[next];
            if (!passage_at(nx, ny) ||
                !passage_at(nx + edge_x[d], ny + edge_y[d]) ||
                !passage_at(nx + edge_x[next], ny + edge_y[next])) continue;
            rock = M_ROCK_CORNER + d;
            light = vox_light[ny][nx];
            break;
        }
    }
    if (rock != M_VOID && under(x, y) != ' ') rock = M_VOID;
#ifndef FRINGE_ALL
    /* Rock is slow for a ray to cross, a voxel at a time, and a level can
     * be half passages. So it lines a passage only where the hero's light
     * falls, within two cells of him: the rest of a passage he has been
     * down is the bare path. */
    if (light < LIGHT_NEAR) rock = M_VOID;
#endif
    *lit = light;
    return rock;
}

/* Line discovered passages on the rendering map after the real tiles have
 * settled, in the cells x0..x1, y0..y1. */
static void fringe_passages(vox_under_fn under, int assembling, int tread_count,
                            int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 1) y0 = 1;
    if (x1 > MAP_W - 1) x1 = MAP_W - 1;
    if (y1 > MAP_H - 2) y1 = MAP_H - 2;
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            unsigned old = vox_tile[y][x];
            if (old != M_VOID && old < M_ROCK_EDGE) continue;
            unsigned light;
            unsigned rock = fringe_for(x, y, under, &light);
            if (rock == old && (rock == M_VOID || light == vox_light[y][x])) continue;
            vox_tile[y][x] = (uint8_t)rock;
            vox_light[y][x] = (uint8_t)light;
            vox_lift[y][x] = 0;
            stale_cell(x, y);
            if (!assembling || old != M_VOID || rock == M_VOID) continue;
            for (int i = 0; i < tread_count; i++) {
                if (abs(x - assembly[i].x) > 1 || abs(y - assembly[i].y) > 1) continue;
                queue_assembly(x, y, rock);
                break;
            }
        }
    }
}

/* What a cell of Rogue's screen makes of a cell of the world: its model,
 * light and plinth, and the creature standing there or -1. Zero for a cell
 * that is left as it is. */
static int cell_for(const uint8_t *cells, const vox_source_t *src, const int *room,
                    int same_level, int cx, int cy,
                    uint8_t *tile_out, uint8_t *light_out, int *lift_out, int *ent_out) {
    int ch = cells[cy * MAP_W + cx] & 0x7F;
    int ent = ent_for(ch);
    uint8_t tile = tile_for(ent < 0 ? ch : src->under(cx, cy), cx, cy, src->under);
    if (tile == M_VOID && same_level && vox_tile[cy][cx] >= M_ROCK_EDGE)
        return 0;   /* refreshed after all discovered tiles are loaded */

    uint8_t light = LIGHT_DIM;
    if (room && cx >= room[0] && cx <= room[2] && cy >= room[1] && cy <= room[3]) {
        light = LIGHT_BRIGHT;
    } else {
        int dx = abs(cx - vox_hero_cx), dy = abs(cy - vox_hero_cy);
        int d = dx > dy ? dx : dy;
        if (d <= 1) light = LIGHT_BRIGHT;
        else if (d == 2) light = LIGHT_NEAR;
    }

    /* Rogue forgets the floor of a dark room as soon as the hero
     * steps away. The hero does not: what was there stays, dimmer. */
    if (tile == M_VOID && same_level && vox_tile[cy][cx] != M_VOID) {
        tile = vox_tile[cy][cx];
        if (light < LIGHT_NEAR) light = LIGHT_MEMORY;
    }

    int lift = 0;
    if (tile != M_VOID) {
        unsigned old = vox_tile[cy][cx];
        /* Room height is fixed for the level. Query it when this
         * tile first appears or changes to or from a stair. */
        if (same_level && old != M_VOID && old < M_ROCK_EDGE &&
            (old == M_STAIRS) == (tile == M_STAIRS)) {
            lift = vox_lift[cy][cx];
        } else {
            lift = src->ground(cx, cy);
            if (lift > LIFT_MAX) lift = LIFT_MAX;
            if (tile == M_STAIRS) lift = lift > STAIR_DROP ? lift - STAIR_DROP : 0;
        }
    }
    *tile_out = tile;
    *light_out = light;
    *lift_out = lift;
    *ent_out = ent;
    return 1;
}

/* What vox_load_screen last made the world from. A cell is only worked out
 * again when something its answer depends on has changed: its character on
 * Rogue's screen, the hero within two cells of it before or now, or the lit
 * room it is in. A creature's cell is always worked out, to keep track of
 * the creature. */
static uint8_t last_screen[MAP_H * MAP_W];
static int last_room[4], had_room, screen_known, level_passages;

#ifdef FOLD_CHECK
/* Cells a whole pass would have changed after the short one: there should
 * be none. Terrain, passage fringe, and the perspective renderer's copy. */
uint16_t fold_missed[3];
#endif

static int near_cell(int cx, int cy, int x, int y) {
    return abs(cx - x) <= 2 && abs(cy - y) <= 2;
}

static int in_room(const int *room, int cx, int cy) {
    return cx >= room[0] && cx <= room[2] && cy >= room[1] && cy <= room[3];
}

/* The passage the hero is in, as far as it has been found: every passage
 * cell that can be walked to from his along passage, and the doors it
 * comes to. It is worked out when asked for after a screen has been
 * loaded, not every frame. */
static uint8_t hall[4], hall_found, hall_stale = 1;

static void find_hall(void) {
    enum { MOST = 256 };
    uint16_t todo[MOST];
    uint8_t seen[MAP_H][(MAP_W + 7) / 8];
    int n = 0, x0 = vox_hero_cx, y0 = vox_hero_cy, x1 = x0, y1 = y0;
    static const int8_t step[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
    hall_stale = 0;
    hall_found = 0;
    if ((unsigned)x0 >= MAP_W || (unsigned)y0 >= MAP_H) return;
    unsigned under = vox_tile[y0][x0];
    if (under != M_PASSAGE && under != M_DOOR_H && under != M_DOOR_V) return;
    memset(seen, 0, sizeof seen);
    seen[y0][x0 >> 3] |= (uint8_t)(1 << (x0 & 7));
    todo[n++] = (uint16_t)(y0 * MAP_W + x0);
    while (n) {
        int at = todo[--n], cx = at % MAP_W, cy = at / MAP_W;
        /* A door is the end of a passage, unless the hero is in it. */
        int door = vox_tile[cy][cx] != M_PASSAGE;
        if (cx < x0) x0 = cx;
        if (cx > x1) x1 = cx;
        if (cy < y0) y0 = cy;
        if (cy > y1) y1 = cy;
        if (door && (cx != vox_hero_cx || cy != vox_hero_cy)) continue;
        for (int k = 0; k < 4; k++) {
            int x = cx + step[k][0], y = cy + step[k][1];
            if ((unsigned)x >= MAP_W || y < 1 || y >= MAP_H - 1) continue;
            unsigned tile = vox_tile[y][x];
            if (tile != M_PASSAGE && (door || (tile != M_DOOR_H && tile != M_DOOR_V))) continue;
            if (seen[y][x >> 3] & (1 << (x & 7))) continue;
            seen[y][x >> 3] |= (uint8_t)(1 << (x & 7));
            if (n < MOST) todo[n++] = (uint16_t)(y * MAP_W + x);
        }
    }
    /* A hero in a doorway with no passage found beyond it is in a room. */
    if (under != M_PASSAGE && x0 == x1 && y0 == y1) return;
    hall[0] = (uint8_t)x0; hall[1] = (uint8_t)y0; hall[2] = (uint8_t)x1; hall[3] = (uint8_t)y1;
    hall_found = 1;
}

int vox_passage(int *bounds) {
    if (hall_stale) find_hall();
    if (!hall_found) return 0;
    for (int i = 0; i < 4; i++) bounds[i] = hall[i];
    return 1;
}

/* Row 0 of Rogue's screen is its message line and the last row its status
 * line; neither is dungeon. */
int vox_load_screen(const uint8_t *cells, const vox_source_t *src,
                     const int *room, int depth, int frames, int stage_defeat) {
    vox_under_fn under = src->under;
    int same_level = (depth == last_depth);
    int terrain_changed = !same_level;
    int old_x = vox_hero_cx, old_y = vox_hero_cy;

    last_depth = depth;
    hero_hit_pending = 0;
    if (!same_level) {
        frames = 0;
        duel_foe = 0;
        impact_left = 0;
        memset(stains, 0, sizeof stains);
        while (n_parts) stale_part(&parts[--n_parts]);
    }
    for (int i = 0; i < n_ents; i++) ents[i].seen = 0;

    for (int i = MAP_W; i < (MAP_H - 1) * MAP_W; i++) {
        if ((cells[i] & 0x7F) == '@') {
            vox_hero_cx = i % MAP_W;
            vox_hero_cy = i / MAP_W;
            break;
        }
    }
    int dx = vox_hero_cx - old_x, dy = vox_hero_cy - old_y;
    int assembling = same_level && frames > 0 && (dx || dy) && abs(dx) <= 1 && abs(dy) <= 1;
    if (!same_level || dx || dy) {
        for (int i = 0; i < assembly_count; i++) stale_cell(assembly[i].x, assembly[i].y);
        assembly_count = assembly_age = 0;
        assembly_dx = dx;
        assembly_dy = dy;
    }

    int all = !same_level || !screen_known;
    int room_changed = had_room != (room != 0) ||
                       (room && (room[0] != last_room[0] || room[1] != last_room[1] ||
                                 room[2] != last_room[2] || room[3] != last_room[3]));
    /* The cells whose model, light or plinth this call changes. */
    int x0 = MAP_W, y0 = MAP_H, x1 = -1, y1 = -1;
    if (!same_level) {
        level_passages = 0;
        x0 = y0 = 0;
        x1 = MAP_W - 1;
        y1 = MAP_H - 1;
        changed_cell(0, 0);
        changed_cell(MAP_W - 1, MAP_H - 1);
    }

    for (int cy = 1; cy < MAP_H - 1; cy++) {
        /* Rows where light can have changed are looked at cell by cell. */
        int lit_row = all || abs(cy - old_y) <= 2 || abs(cy - vox_hero_cy) <= 2 ||
                      (room_changed && ((had_room && cy >= last_room[1] && cy <= last_room[3]) ||
                                        (room && cy >= room[1] && cy <= room[3])));
        for (int cx = 0; cx < MAP_W; cx++) {
            int at = cy * MAP_W + cx;
            if (!all && cells[at] == last_screen[at] && ent_for(cells[at] & 0x7F) < 0) {
                if (!lit_row) continue;
                if (!near_cell(cx, cy, old_x, old_y) && !near_cell(cx, cy, vox_hero_cx, vox_hero_cy) &&
                    !(room_changed && ((had_room && in_room(last_room, cx, cy)) ||
                                       (room && in_room(room, cx, cy))))) continue;
            }
            uint8_t tile, light;
            int lift, ent;
            if (!cell_for(cells, src, room, same_level, cx, cy, &tile, &light, &lift, &ent)) continue;
            level_passages |= tile == M_PASSAGE;

            if (tile != vox_tile[cy][cx] || light != vox_light[cy][cx] ||
                lift != vox_lift[cy][cx]) {
                if (assembling && tile == M_PASSAGE && vox_tile[cy][cx] != M_PASSAGE) {
                    int x = cx - vox_hero_cx, y = cy - vox_hero_cy;
                    if (abs(x) <= 1 && abs(y) <= 1 && x * dx + y * dy >= 0)
                        queue_assembly(cx, cy, tile);
                }
                vox_tile[cy][cx] = tile;
                vox_light[cy][cx] = light;
                vox_lift[cy][cx] = (uint8_t)lift;
                stale_cell(cx, cy);
                terrain_changed = 1;
                if (cx < x0) x0 = cx;
                if (cx > x1) x1 = cx;
                if (cy < y0) y0 = cy;
                if (cy > y1) y1 = cy;
            }

            if (ent >= 0) {
                /* A letter nobody answers for is known by where it is. */
                uint32_t id = ent == 0 ? HERO_ID : src->who(cx, cy);
                if (id == 0) id = 0x80000000u | (uint32_t)(cy * MAP_W + cx);
                ent_place(id, ent, cx, cy, frames);
            }
        }
    }
    memcpy(last_screen, cells, sizeof last_screen);
    had_room = room != 0;
    if (room) for (int i = 0; i < 4; i++) last_room[i] = room[i];
    screen_known = 1;
#ifdef FOLD_CHECK
    for (int cy = 1; cy < MAP_H - 1; cy++) {
        for (int cx = 0; cx < MAP_W; cx++) {
            uint8_t tile, light;
            int lift, ent;
            if (cell_for(cells, src, room, same_level, cx, cy, &tile, &light, &lift, &ent) &&
                (tile != vox_tile[cy][cx] || light != vox_light[cy][cx] || lift != vox_lift[cy][cx]) &&
                fold_missed[0] != 0xFFFF) fold_missed[0]++;
        }
    }
#endif

    hall_stale = 1;
    /* A fringe cell answers to what is within two cells of it. */
    if (terrain_changed && level_passages) {
        fringe_passages(under, assembling, assembly_count, x0 - 2, y0 - 2, x1 + 2, y1 + 2);
#ifdef FOLD_CHECK
        for (int y = 1; y < MAP_H - 1; y++) {
            for (int x = 0; x < MAP_W; x++) {
                unsigned old = vox_tile[y][x], light;
                if (old != M_VOID && old < M_ROCK_EDGE) continue;
                unsigned rock = fringe_for(x, y, under, &light);
                if (!(rock == old && (rock == M_VOID || light == vox_light[y][x])) &&
                    fold_missed[1] != 0xFFFF) fold_missed[1]++;
            }
        }
#endif
    }

    /* Whatever Rogue no longer shows is gone, in pieces if it died. What
     * is still here and has fewer hit points than before was hurt, and
     * flashes: at once, or for a monster as the hero's blow lands. */
    for (int i = 0; i < n_ents; ) {
        ent_t *e = &ents[i];
        if (!e->seen) {
            stale_ent(e);
            if (same_level && !(e->id & 0x80000000u) && !src->alive(e->id)) {
                int dx = e->tx - vox_hero_cx * CELL;
                int dy = e->ty - vox_hero_cy * CELL;
                if (stage_defeat && !defeat_staged && e->kind &&
                    dx * dx + dy * dy <= 36 * CELL * CELL) {
                    defeated = *e;
                    defeated.flash = 0;
                    defeated.face = facing(-dx, -dy);
                    defeat_style = e->id == killing_id ? killing_style : DEATH_CLAW;
                    defeat_staged = 1;
                } else {
                    shatter(e, 0);
                    if (e->kind) {
                        stain_enemy_floor(e);
                        terrain_changed = 1;
                    }
                    vox_events |= VOX_BURST;
                }
            }
            *e = ents[--n_ents];
            continue;
        }
        if (!(e->id & 0x80000000u)) {
            int max_hp;
            int hp = src->hp(e->id, &max_hp);
            if (e->id == HERO_ID) {
                int warning = hp > 0 && hp * 20 < max_hp;
                if (warning != low_hp) {
                    low_hp = warning;
                    low_hp_phase = 0;
                    hero_appearance_changed = 1;
                    stale_ent(e);
                }
            }
            if (hp > 0 && hp < e->hp && same_level) {
                e->flash = FLASH;
                e->heavy_hit = max_hp > 0 && (e->hp - hp) * 4 >= max_hp;
                vox_events |= e->id == HERO_ID ? VOX_HURT : VOX_HIT;
                e->flash_wait = (uint8_t)(e->id == HERO_ID ? 0 : 2);
                if (e->id == HERO_ID) hero_hit_pending = 1;
                else if (adjacent_to_hero(e)) duel_foe = e->id;
            }
            e->hp = (int16_t)hp;
        }
        i++;
    }
    hero_follow();
    if (killing_id && !src->alive(killing_id)) killing_id = 0;
    return terrain_changed;
}

void vox_palette(int light) {
    volatile uint16_t *cram = &MARS_CRAM;

    for (int i = 0; i < N_SHADES; i++) cram[i] = 0;
    for (int m = 1; m < MT_COUNT; m++) {
        for (int s = 0; s < N_SHADES; s++) {
            int k = light * (s + 2);   /* shade 0 is 2/9 brightness, shade 7 is full */
            cram[MAT(m) + s] = COLOR(mat_rgb[m][0] * k / (9 * VOX_FULL_LIGHT),
                                     mat_rgb[m][1] * k / (9 * VOX_FULL_LIGHT),
                                     mat_rgb[m][2] * k / (9 * VOX_FULL_LIGHT));
        }
    }
}


#ifdef ENCOUNTER
/* Only the pool uses slots 2..4. Desaturate even red equipment and
 * monsters, then dim the pool along with the rest of the final image. */
void vox_encounter_palette(int light, int cold) {
    volatile uint16_t *cram = &MARS_CRAM;
    cram[2] = COLOR(12 * light / VOX_FULL_LIGHT, 0, light / VOX_FULL_LIGHT);
    cram[3] = COLOR(22 * light / VOX_FULL_LIGHT, light / VOX_FULL_LIGHT, 3 * light / VOX_FULL_LIGHT);
    cram[4] = COLOR(30 * light / VOX_FULL_LIGHT, 4 * light / VOX_FULL_LIGHT, 5 * light / VOX_FULL_LIGHT);
    for (int m = 1; m < MT_COUNT; m++) {
        int r = mat_rgb[m][0], g = mat_rgb[m][1], b = mat_rgb[m][2];
        int grey = (3 * r + 6 * g + b) / 10;
        r += (grey - r) * cold / 16;
        g += (grey - g) * cold / 16;
        b += (grey - b) * cold / 16;
        for (int s = 0; s < N_SHADES; s++) {
            int k = light * (s + 2);
            cram[MAT(m) + s] = COLOR(r * k / (9 * VOX_FULL_LIGHT),
                                     g * k / (9 * VOX_FULL_LIGHT),
                                     b * k / (9 * VOX_FULL_LIGHT));
        }
    }
}
#endif

/* The graveyard borrows palette slots while the dungeon is off screen. */
void vox_graveyard_palette(int light) {
    static const uint8_t colours[][4] = {
        { MT_DIRT2, 10, 9, 8 },    /* earth */
        { MT_DIRT,  13, 12, 9 },   /* dry patches */
        { MT_GREEN, 11, 14, 8 },   /* moss */
        { MT_PURPLE, 7, 8, 9 },    /* distant stone */
    };
    volatile uint16_t *cram = &MARS_CRAM;
    vox_palette(light);
    for (unsigned i = 0; i < sizeof colours / sizeof colours[0]; i++) {
        for (int shade = 0; shade < N_SHADES; shade++) {
            int k = light * (shade + 2);
            int scale = 9 * VOX_FULL_LIGHT;
            cram[MAT(colours[i][0]) + shade] = COLOR(colours[i][1] * k / scale,
                colours[i][2] * k / scale, colours[i][3] * k / scale);
        }
    }
}


int vox_stair_at(int cx, int cy) {
    return (unsigned)cx < MAP_W && (unsigned)cy < MAP_H && vox_tile[cy][cx] == M_STAIRS;
}

int vox_height_at(int cx, int cy) {
    if ((unsigned)cx >= MAP_W || (unsigned)cy >= MAP_H || vox_tile[cy][cx] == M_VOID) return 0;
    return vox_lift[cy][cx] + model_height[vox_tile[cy][cx]];
}

void vox_forget(void) {
    memset(slot_owner, 0xFF, sizeof(slot_owner));
}

void vox_init(void) {
    vox_palette(VOX_FULL_LIGHT);
    for (int i = 0; i < 256; i++) vox_wtab[i] = (uint16_t)(i * 0x0101);
    memset(slot_owner, 0xFF, sizeof(slot_owner));
    memset(dirty_lo, 0xFF, sizeof(dirty_lo));
}

/* Write one fat pixel at tape position a and step a up one canvas row. */
#define PUT(w) do {                                   \
        uint16_t w_ = (w);                            \
        tape[a] = w_;                                 \
        if (a < GUARD) tape[a + TAPE] = w_;           \
        a -= STRIDE;                                  \
        if (a < 0) a += TAPE;                         \
    } while (0)

#define MAX_COL_ENTS 16  /* creatures and pieces one screen column can hold */
#define ENT_REACH    (ENT_ORIGIN + HOP_MAX + LIFT_MAX)

/* Draw canvas rows ra..rb of world column X into a framebuffer's tape.
 *
 * Walking the column from the near edge of the map to the far edge paints
 * it bottom to top, and `limit` (the lowest row already painted) is the
 * whole occlusion test: every terrain pixel is written exactly once. The
 * walk starts no nearer than the tallest column that could still reach
 * row rb, and stops once row ra is covered.
 *
 * Creatures have gaps, so they cannot join that walk. The ones standing in
 * this column are sorted nearest first, each is given the limit at the
 * moment the walk passes its near edge, which is precisely what the terrain
 * in front of it hides, and they are stamped afterwards, farthest first.
 * The last terrain column of the walk may paint above row ra, so whatever
 * stands in this column is stamped whole, not just rows ra..rb. */
__attribute__((section(".ramtext"), noinline))
static void render_column(uint16_t *tape, int X, int ra, int rb) {
    struct {
        const uint8_t *rows;
        int16_t near, row0, clip;
        uint8_t st, sf, n, flash;
    } in[MAX_COL_ENTS];
    int n_in = 0, noted = 0;

    for (int i = 0; i < n_ents && n_in < MAX_COL_ENTS; i++) {
        const ent_t *e = &ents[i];
        int ex = e->x + e->ox + recoil_x(e), ey = e->y + e->oy;
        if ((unsigned)(X - ex) >= CELL) continue;
        if (ey - ROW_MIN - ENT_REACH > rb) continue;

        int k = n_in++;
        for (; k > 0 && in[k - 1].near < ey + CELL - 1; k--) in[k] = in[k - 1];
        unsigned st = vox_light[(ey + CELL / 2) >> 3][(ex + CELL / 2) >> 3];
        in[k].rows = ent_sprite[e->kind][X - ex];
        in[k].near = (int16_t)(ey + CELL - 1);
        in[k].row0 = (int16_t)(ey - ROW_MIN - ENT_ORIGIN - e->z - lift_under(ex, ey));
        in[k].st = (uint8_t)st;
        in[k].sf = vox_front_shade[st];
        in[k].n = ENT_ROWS;
        in[k].flash = (uint8_t)creature_flash(e);
    }
    for (int i = 0; i < n_parts && n_in < MAX_COL_ENTS; i++) {
        const part_t *p = &parts[i];
        int py = p->y >> 4, row = py - (p->z >> 4) - ROW_MIN;
        if (p->x >> 4 != X || row > rb) continue;

        int k = n_in++;
        for (; k > 0 && in[k - 1].near < py; k--) in[k] = in[k - 1];
        unsigned st = vox_light[py >> 3][X >> 3];
        in[k].rows = &p->pixel;
        in[k].near = (int16_t)py;
        in[k].row0 = (int16_t)row;
        unsigned sf = vox_front_shade[st];
        int dimmed = spatter_dimmed(p);
        in[k].st = (uint8_t)(st - (st && dimmed));
        in[k].sf = (uint8_t)(sf - (sf && dimmed));
        in[k].n = 1;
        in[k].flash = 0;
    }

    int cx = X >> 3, lx = X & 7;
    int r = rb + COL_MAXH;                /* canvas row of ground level at vy */
    if (r > NR - 1) r = NR - 1;
    int vy = r + ROW_MIN;
    int limit = rb + 1;
    int32_t a = rb * STRIDE + X;
    if (a >= TAPE) a -= TAPE;

    /* Nothing the walk will meet stands in front of these. */
    while (noted < n_in && in[noted].near > vy) in[noted++].clip = (int16_t)limit;
    int next = noted < n_in ? in[noted].near : -1;

    while (limit > ra && vy >= 0) {
        int cy = vy >> 3;
        const vmodel_t *model = vox_assembly_model(cx, cy);
        if (!model) model = &vox_models[vox_tile[cy][cx]];
        const vcol_t *col = &model->col[lx][vy & 7];
        unsigned st = vox_light[cy][cx];
        unsigned sf = vox_front_shade[st];
        int stained = vox_stained(cx, cy);

        /* The cell's model stands on a plinth `lift` voxels high. */
        int lift = vox_lift[cy][cx];
        unsigned plinth = vox_plinth[vox_tile[cy][cx]];
        uint16_t plinth_side = vox_wtab[plinth + sf];

        do {
            while (vy == next) {
                in[noted++].clip = (int16_t)limit;
                next = noted < n_in ? in[noted].near : -1;
            }
            int h = col->h + lift;
            int top = r - h;
            if (top < limit) {
                int stop = top < 0 ? -1 : top;
                int n = limit - 1 - stop;
                int z = r - (limit - 1);
                for (; n > 0; n--, z++) {
                    PUT(z < lift ? plinth_side : vox_wtab[col->c[z - lift] + sf]);
                }
                if (top < 0) { limit = 0; break; }
                int painted = stained && col->h == 1 && vox_stain_pixel(lx, vy & 7);
                PUT(col->h ? vox_wtab[(painted ? vox_blood_material : col->c[col->h - 1]) + st]
                           : (h ? vox_wtab[plinth + st] : 0));
                limit = top;
            }
            col--; r--; vy--;
        } while ((vy & 7) != 7);
    }
    while (limit-- > ra) PUT(0);

    while (noted-- > 0) {
        const uint8_t *rows = in[noted].rows;
        int row = in[noted].row0;
        for (int k = 0; k < in[noted].n; k++, row++) {
            unsigned v = rows[k];
            if (!v || row < 0 || row >= in[noted].clip) continue;
            uint16_t w = vox_wtab[(v & ~7u) + ((v & 1) ? in[noted].st : in[noted].sf)];
            if (in[noted].flash) w = vox_wtab[in[noted].flash];
            a = row * STRIDE + X;
            if (a >= TAPE) a -= TAPE;
            tape[a] = w;
            if (a < GUARD) tape[a + TAPE] = w;
        }
    }
}

int vox_prepare(uint16_t *fb, int buf, int cam_x, int cam_y) {
    uint16_t *tape = fb + FB_TAPE;
    int16_t *owner = slot_owner[buf];
    int drawn = 0;

    /* Columns this framebuffer holds that pass through a changed cell:
     * repaint the changed rows if they are on screen, otherwise let go of
     * the column and redraw it whole if the camera ever gets there. */
    for (int cx = 0; cx < MAP_W; cx++) {
        int lo = dirty_lo[buf][cx], hi = dirty_hi[buf][cx];
        if (lo > hi) continue;
        for (int x = cx * CELL; x < (cx + 1) * CELL; x++) {
            int slot = x % STRIDE;
            if (owner[slot] != x) continue;
            if (x < cam_x || x >= cam_x + VIEW_W) {
                owner[slot] = -1;
                continue;
            }
            render_column(tape, x, lo, hi);
            drawn++;
        }
        dirty_lo[buf][cx] = 0xFF;
        dirty_hi[buf][cx] = 0;
    }

    /* What the camera shows has to be there. */
    for (int x = cam_x; x < cam_x + VIEW_W; x++) {
        int slot = x % STRIDE;
        if (owner[slot] != x) {
            render_column(tape, x, 0, NR - 1);
            owner[slot] = (int16_t)x;
            drawn++;
        }
    }

    /* With time to spare, get ahead of the camera on both sides. */
    int spare = AHEAD_PER_FRAME - drawn;
    for (int d = 1; d <= AHEAD_REACH && spare > 0; d++) {
        for (int side = 0; side < 2 && spare > 0; side++) {
            int x = side ? cam_x - d : cam_x + VIEW_W - 1 + d;
            if (x < 0 || x >= MAP_W * CELL) continue;
            int slot = x % STRIDE;
            if (owner[slot] == x) continue;
            render_column(tape, x, 0, NR - 1);
            owner[slot] = (int16_t)x;
            spare--;
        }
    }

    /* Scanlines 2k and 2k+1 both show canvas row cam_y - ROW_MIN + k. */
    int32_t a = (cam_y - ROW_MIN) * STRIDE + cam_x;
    if (a >= TAPE) a -= TAPE;
    for (int k = 0; k < VIEW_H; k++) {
        fb[2 * k] = fb[2 * k + 1] = (uint16_t)(FB_TAPE + a);
        a += STRIDE;
        if (a >= TAPE) a -= TAPE;
    }
    return drawn;
}
