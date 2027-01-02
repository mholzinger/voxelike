/* Only PERSP builds have anything in this file. */
typedef int persp_unit;

#ifdef PERSP
#include "mars.h"
#include "string.h"
#include "voxel.h"
#include "voxel_world.h"
#include "persp.h"
#include "sh2zam/sh2zam.h"
#include "baked3d.h"
#include "baked.h"
#include "terrain.h"
#include "../port/plat.h"
#include "persp_poly.h"
#include "debris.h"

/* A voxel-space renderer. The world is solid columns on a grid, so each
 * screen column is one ray across the ground: step from grid line to grid
 * line, and every column of voxels the ray enters adds its near side and its
 * top to the picture, nearest first, each drawn above what is already there.
 *
 * The camera looks level and the picture is slid down (a horizon far above
 * the screen), which is what makes it look down at the hero while vertical
 * things stay vertical. With the eye as high as it is far and the focal
 * length equal to both, a voxel at the hero is one fat pixel wide, tall and
 * deep, the same scale as the fixed view. The eye is always as high as it
 * is far back, so the horizon stays put when it pulls away to show more. */
#define FOCAL_NEAR  128
#define PULL_BACK   160                    /* /256 farther when pulled all the way back */

/* The focal length is not fixed. Lengthening it, with the eye going back
 * and up to match, takes the perspective out of the picture; by FOCAL_FLAT
 * a voxel is one fat pixel wherever it is, which is the fixed view's
 * projection. These are the focal lengths along the way, evenly spaced by
 * ratio. */
#define FOCAL_FLAT  3072
static const uint16_t focal_step[17] = { 128, 156, 190, 232, 283, 346, 421, 514, 627, 765, 933, 1138, 1388, 1693, 2065, 2519, 3072 };

/* The hero shows on this row, as in the fixed view. */
#define TARGET_ROW  (VIEW_H / 2 + 4)

/* Depths are Q16 along the view direction. The two tables below are
 * entered by depth past the nearest that is on screen, in quarter voxels. */
#define INV_STEP  14
#define INV_N     1024

#define FB_PIXELS 0x100                    /* after the line table */
/* Creatures the rays can draw at once: each has a model of its own, a
 * kilobyte. With POLY the rays draw only the hero's arrival and the
 * other scripted scenes, leaving the polygons enough room
 * for their own tables. */
#ifdef POLY
#define MAX_BUMPS 16
#else
#define MAX_BUMPS 31
#endif

#define NEVER     (INT32_MAX / 2)

static uint32_t inv_t[INV_N];              /* focal length / depth, Q16 */
static uint32_t rise_t[INV_N];             /* depth / focal length, Q16: voxels per row */
/* Depth, in Q30, at which a level surface one voxel below the eye shows on
 * each row. One h voxels below shows at h times that. It is never as much
 * as 2: the eye is at least as high as the focal length is long. */
uint32_t persp_rows[2 * VIEW_H];
#define row_t persp_rows

/* One frame's camera, shared by both CPUs: persp_job_t. */
persp_job_t persp_job;
#define job persp_job

/* The framebuffer is 320 bytes a row whatever the resolution. A coarse
 * column is two pixels wide, written as one word; a coarse row is shown on
 * two scanlines by the line table. */
#define STRIDE    320
typedef uint16_t __attribute__((may_alias)) pair_t;
typedef uint32_t __attribute__((may_alias)) quad_t;

/* The 32X does not store a zero written to its framebuffer as a byte, so
 * that sprites can be drawn with holes in them. Nothing is CRAM index 1,
 * which the palette keeps as black as index 0. */
#define BLACK     0x0101

#define RUN_MAX   15

/* The colour on top of each column of a model, 64 bytes where the model
 * itself spreads them over a kilobyte. */
static uint8_t tops[VOX_MODELS_MAX][CELL * CELL];
static uint8_t stained_tops[VOX_MODELS_MAX][CELL * CELL];

/* All a ray needs to know about a cell is a pcell_t, one cache line. */
view_storage_t view_storage;
#define cells persp_cells

/* A cell with a creature in it gets a model of its own: the terrain's, with
 * the creature's voxel columns standing on it. */
/* The Bestiary borrows the dungeon's temporary model storage. Only
 * the plinth and the forward lunge tile need to survive alongside debris. */
static union {
    vmodel_t dungeon[MAX_BUMPS];
    struct {
        vmodel_t stage[2];
        vox_part_t debris[VOX_PREVIEW_PARTS];
    } book;
} scratch;
typedef char book_fits_scratch[sizeof scratch.book <= sizeof scratch.dungeon ? 1 : -1];
static uint8_t creature_layers[MAX_BUMPS][CELL][CELL];
static struct { uint8_t cx, cy; } bumped[MAX_BUMPS];
static int n_bumped;
static int runs_ready, bestiary_active, graveyard_active;
static int arrival_altitude;
static int death_pose_age = -1, death_pose_enemy;
static death_blow_t death_pose_blow;
static uint8_t model_flat[VOX_MODELS_MAX];


static unsigned flatness(const vmodel_t *m);

void persp_init(void) {
    for (int m = 0; m < vox_model_count; m++) {
        model_flat[m] = (uint8_t)flatness(&vox_models[m]);
        for (int i = 0; i < CELL * CELL; i++) {
            const vcol_t *c = &vox_models[m].col[i >> 3][i & 7];
            tops[m][i] = c->h ? c->c[c->h - 1] : 0;
            stained_tops[m][i] = c->h == 1 && vox_stain_pixel(i >> 3, i & 7)
                               ? vox_blood_material : tops[m][i];
        }
    }
#ifdef POLY
    poly_init();
#endif

}

/* The height of a model if all its columns share one, otherwise DETAIL. */
static unsigned flatness(const vmodel_t *m) {
    unsigned h = m->col[0][0].h;
    for (int lx = 0; lx < CELL; lx++) {
        for (int ly = 0; ly < CELL; ly++) {
            if (m->col[lx][ly].h != h) return DETAIL;
        }
    }
    return h;
}

/* Make a cell what the terrain alone says it is. An empty cell's run is
 * left for persp_sync to work out. */
static void terrain(int cx, int cy) {
    pcell_t *pc = &cells[cy][cx];
    unsigned tile = vox_tile[cy][cx];
    unsigned h = model_flat[tile];

    const vmodel_t *partial = vox_assembly_model(cx, cy);
    pc->m = partial ? partial : &vox_models[tile];
    pc->creature_index = 0;
    pc->stain = (uint8_t)vox_stained(cx, cy);
    pc->top = pc->stain ? stained_tops[tile] : tops[tile];
    pc->distant_top = pc->stain ? 0 : tops[tile][3 * CELL + 3];
    pc->flat = (uint8_t)(partial || h == DETAIL ? DETAIL : h + vox_lift[cy][cx]);
    pc->ground = pc->flat;
    pc->lift = vox_lift[cy][cx];
    pc->plinth = vox_plinth[tile];
    if (pc->flat) pc->light = vox_light[cy][cx];
}

static unsigned run_at(int cx, int cy) {
    return cells[cy][cx].flat ? 0 : cells[cy][cx].light;
}

/* Refresh the empty runs only when a cell changes between empty and
 * occupied. Light, height, items and creatures leave those runs valid. */
#ifdef FOLD_CHECK
extern uint16_t fold_missed[3];
#endif

void persp_sync(int terrain_changed) {
    int rebuild_runs = !runs_ready;
    int box[4] = { 0, 0, MAP_W - 1, MAP_H - 1 };
    if (rebuild_runs) {
        /* Nothing here can be trusted: every cell is looked at. */
        n_bumped = 0;
        vox_changed_cells(box);
        box[0] = box[1] = 0;
        box[2] = MAP_W - 1;
        box[3] = MAP_H - 1;
    } else if (terrain_changed) {
        /* The cells creatures stand on go back to their terrain first, as
         * a look at every cell would have put them. */
        while (n_bumped > 0) {
            n_bumped--;
            pcell_t *pc = &cells[bumped[n_bumped].cy][bumped[n_bumped].cx];
            int was_empty = pc->flat == 0;
            terrain(bumped[n_bumped].cx, bumped[n_bumped].cy);
            if (was_empty != (pc->flat == 0)) rebuild_runs = 1;
        }
        if (!vox_changed_cells(box)) box[2] = box[3] = -1;
    }
    if (terrain_changed || rebuild_runs) {
        for (int cy = box[1]; cy <= box[3]; cy++) {
            for (int cx = box[0]; cx <= box[2]; cx++) {
                pcell_t *pc = &cells[cy][cx];
                unsigned tile = vox_tile[cy][cx];
                unsigned lift = vox_lift[cy][cx];
                unsigned light = vox_light[cy][cx];
                if (pc->m == &vox_models[tile] && pc->lift == lift &&
                    pc->stain == vox_stained(cx, cy) && (!pc->flat || pc->light == light)) continue;
                int was_empty = pc->flat == 0;
                terrain(cx, cy);
                if (was_empty != (pc->flat == 0)) rebuild_runs = 1;
            }
        }
#ifdef FOLD_CHECK
        for (int cy = 0; cy < MAP_H; cy++) {
            for (int cx = 0; cx < MAP_W; cx++) {
                pcell_t *pc = &cells[cy][cx];
                if (vox_assembly_model(cx, cy)) continue;
                if (!(pc->m == &vox_models[vox_tile[cy][cx]] && pc->lift == vox_lift[cy][cx] &&
                      pc->stain == vox_stained(cx, cy) &&
                      (!pc->flat || pc->light == vox_light[cy][cx])) &&
                    fold_missed[2] != 0xFFFF) fold_missed[2]++;
            }
        }
#endif
    }
    if (!rebuild_runs) {
        persp_creatures(0);
        return;
    }
    runs_ready = 1;

    /* Distance, in cells and counting diagonals as one, from each empty
     * cell to the nearest that is not: two sweeps. The map's edge counts
     * as not empty, so a run never leaves the map. */
    for (int cy = 0; cy < MAP_H; cy++) {
        for (int cx = 0; cx < MAP_W; cx++) {
            if (cells[cy][cx].flat) continue;
            unsigned d = 0;
            if (cx > 0 && cy > 0 && cx < MAP_W - 1) {
                d = run_at(cx - 1, cy);
                if (run_at(cx - 1, cy - 1) < d) d = run_at(cx - 1, cy - 1);
                if (run_at(cx, cy - 1) < d) d = run_at(cx, cy - 1);
                if (run_at(cx + 1, cy - 1) < d) d = run_at(cx + 1, cy - 1);
            }
            if (d < RUN_MAX) d++;
            cells[cy][cx].light = (uint8_t)d;
        }
    }
    for (int cy = MAP_H - 1; cy >= 0; cy--) {
        for (int cx = MAP_W - 1; cx >= 0; cx--) {
            if (cells[cy][cx].flat) continue;
            unsigned d = cells[cy][cx].light;
            if (cy == MAP_H - 1 || cx == MAP_W - 1 || cx == 0) d = 1;
            else {
                if (run_at(cx + 1, cy) + 1 < d) d = run_at(cx + 1, cy) + 1;
                if (run_at(cx + 1, cy + 1) + 1 < d) d = run_at(cx + 1, cy + 1) + 1;
                if (run_at(cx, cy + 1) + 1 < d) d = run_at(cx, cy + 1) + 1;
                if (run_at(cx - 1, cy + 1) + 1 < d) d = run_at(cx - 1, cy + 1) + 1;
            }
            cells[cy][cx].light = (uint8_t)d;
        }
    }
    persp_creatures(0);
}

/* The cell's own copy of its model, to stand a creature on. 0 if the cell
 * is not somewhere a creature stands (nothing, or a wall), or there are no
 * copies left. */
static vmodel_t *bump_for(int cx, int cy) {
    if ((unsigned)cx >= MAP_W || (unsigned)cy >= MAP_H) return 0;
    for (int i = 0; i < n_bumped; i++) {
        if (bumped[i].cx == cx && bumped[i].cy == cy) return &scratch.dungeon[i];
    }
    unsigned h = model_flat[vox_tile[cy][cx]];
    if (cells[cy][cx].flat == 0 || (h != DETAIL && h > 3) || n_bumped == MAX_BUMPS) return 0;

    vmodel_t *m = &scratch.dungeon[n_bumped];
    bumped[n_bumped].cx = (uint8_t)cx;
    bumped[n_bumped].cy = (uint8_t)cy;
    n_bumped++;
    *m = *cells[cy][cx].m;
    cells[cy][cx].m = m;
    cells[cy][cx].flat = DETAIL;
    return m;
}

static const vcol_t (*hero_body(void))[CELL] {
    static const uint8_t body_of[8] = {
        GEAR_BODY_LEATHER, GEAR_BODY_RING, GEAR_BODY_STUDDED, GEAR_BODY_SCALE,
        GEAR_BODY_CHAIN, GEAR_BODY_SPLINT, GEAR_BODY_BANDED, GEAR_BODY_PLATE,
    };
    return (unsigned)vox_hero_armor < 8 ? gear_solid[body_of[vox_hero_armor]] : ent_solid[0];
}

static const vcol_t (*hero_weapon(void))[CELL] {
    static const uint8_t held_of[9] = {
        GEAR_MACE, GEAR_SWORD, GEAR_BOW, GEAR_ARROW, GEAR_DAGGER,
        GEAR_TWO_HANDED_SWORD, GEAR_DART, GEAR_SHURIKEN, GEAR_SPEAR,
    };
    return (unsigned)vox_hero_weapon < 9 ? gear_solid[held_of[vox_hero_weapon]] : 0;
}

/* The same pose index selects both the colours and the occlusion runs. */
static unsigned monster_model(unsigned kind, unsigned remaining) {
    if (remaining <= 2 || !attack_base[kind]) return kind;
    return attack_base[kind] + (remaining >= 10 ? 0 : remaining >= 6 ? 1 : 2);
}

#ifdef POLY
static poly_runs_t hero_runs[CELL * CELL];
#endif

/* Add the equipped weapon wherever it stands clear of the armor. */
static const vcol_t (*hero_dressed(unsigned attack))[CELL] {
    static vcol_t made[CELL][CELL];
    static int armor = -2, weapon = -2;
    static const vox_attack_pose_t *last_pose;
    const vox_attack_pose_t *pose = vox_attack_pose(vox_hero_weapon, attack);

    if (armor == vox_hero_armor && weapon == vox_hero_weapon && pose == last_pose)
        return (const vcol_t (*)[CELL])made;
    armor = vox_hero_armor;
    weapon = vox_hero_weapon;
    last_pose = pose;
    const vcol_t (*body)[CELL] = hero_body();
    const vcol_t (*held)[CELL] = hero_weapon();
    memcpy(made, body, sizeof made);
    if (held) {
        for (int x = 0; x < CELL; x++) {
            for (int y = 0; y < CELL; y++) {
                const vcol_t *weapon_col = &held[x][y];
                for (int z = 0; z < weapon_col->h; z++) {
                    int px = x, py = y, pz = z;
                    unsigned material = weapon_col->c[z];
                    if (vox_is_air(material)) continue;
                    if (pose) {
                        /* The two swords rest point-down. Turn their tips
                         * upward at the high point of the salute. */
                        if (attack == VOX_SHOW && (weapon == 1 || weapon == 5))
                            pz = 12 - z;
                        int shaft = pz - 5;
                        int tilt = pose->tilt < 0 ? -pose->tilt : pose->tilt;
                        px += pose->across;
                        py += pose->forward + shaft * pose->tilt / 4;
                        pz += pose->lift - shaft * tilt / 6;
                        if (px < 0 || px >= CELL || pz < 0 || pz >= COL_MAXH) continue;
                        py = py < 0 ? 0 : py >= CELL ? CELL - 1 : py;
                    }
                    if (pz < body[px][py].h && !vox_is_air(body[px][py].c[pz])) continue;
                    vcol_t *dst = &made[px][py];
                    while (dst->h <= pz) dst->c[dst->h++] = VOX_AIR_GAP;
                    dst->c[pz] = (uint8_t)material;
                }
            }
        }
    }
#ifdef POLY
    /* Rebuild only when the equipment or attack pose changes. */
    for (int x = 0; x < CELL; x++)
        for (int y = 0; y < CELL; y++)
            poly_column_runs(hero_runs[x * CELL + y], &made[x][y]);
#endif
    return (const vcol_t (*)[CELL])made;
}

#ifdef POLY
const vcol_t (*persp_creature_model(const vox_creature_t *c, const poly_runs_t **runs))[CELL] {
    if (c->kind) {
        unsigned index = monster_model(c->kind, c->attack);
        *runs = ent_runs[index];
        return ent_solid[index];
    }
    *runs = (const poly_runs_t *)hero_runs;
    return hero_dressed(c->attack);
}
#endif

static int has_body_voxel(const vcol_t *column, int z) {
    return z >= 0 && z < column->h && !vox_is_air(column->c[z]);
}

static int has_skeleton(int kind) {
    switch (kind) {
        case 0:
        case 'H' - 'A' + 1: /* hobgoblin */
        case 'L' - 'A' + 1: /* leprechaun */
        case 'M' - 'A' + 1: /* medusa */
        case 'N' - 'A' + 1: /* nymph */
        case 'O' - 'A' + 1: /* orc */
        case 'T' - 'A' + 1: /* troll */
        case 'V' - 'A' + 1: /* vampire */
        case 'Y' - 'A' + 1: /* yeti */
        case 'Z' - 'A' + 1: /* zombie */
            return 1;
        default:
            return 0;
    }
}

/* The skeleton is inside the dressed mesh. Sample it only at the new
 * faces of a cut, and keep the original material around the cut's rim. */
static const vcol_t (*death_model(int kind, int face, death_blow_t blow, int age))[CELL] {
    const vcol_t (*body)[CELL] = kind ? ent_solid[kind] :
        (blow.style == DEATH_DAGGER && age >= 12) || (blow.style == DEATH_CRUSH && age >= 18)
        ? hero_body() : hero_dressed(0);
    if (age < (blow.style == DEATH_CUT ? (kind ? 14 : 23) : 7) ||
        (blow.style != DEATH_CUT && blow.style != DEATH_SLICES) ||
        !has_skeleton(kind)) return body;

    static vcol_t exposed[CELL][CELL];
    const vcol_t (*bones)[CELL] = gear_solid[GEAR_HERO_SKELETON];
    int body_height = vox_body_height(body);
    int bone_height = vox_body_height(bones);
    int cut = (body_height + 2) / 3;
    int cut_x = (blow.dx != 0) ^ (face & 1);
    memcpy(exposed, body, sizeof exposed);
    for (int x = 1; x < CELL - 1; x++) {
        for (int y = 1; y < CELL - 1; y++) {
            const vcol_t *shell = &body[x][y], *bone = &bones[x][y];
            vcol_t *column = &exposed[x][y];
            for (int z = 0; z < shell->h; z++) {
                if (!has_body_voxel(shell, z)) continue;

                int across = z;
                const vcol_t *other_bone = bone;
                if (blow.style == DEATH_CUT) {
                    int axis = cut_x ? x : y;
                    if (axis != CELL / 2 - 1 && axis != CELL / 2) continue;
                    int side = axis == CELL / 2 ? -1 : 1;
                    int dx = cut_x ? side : 0, dy = cut_x ? 0 : side;
                    if (!has_body_voxel(&body[x + dx][y + dy], z) ||
                        !has_body_voxel(&body[x - dy][y - dx], z) ||
                        !has_body_voxel(&body[x + dy][y + dx], z) ||
                        !has_body_voxel(shell, z - 1) || !has_body_voxel(shell, z + 1)) continue;
                    other_bone = &bones[x + dx][y + dy];
                } else {
                    if (z == cut - 1 || z == 2 * cut - 1) across = z + 1;
                    else if (z == cut || z == 2 * cut) across = z - 1;
                    else continue;
                    if (!has_body_voxel(shell, across) ||
                        !has_body_voxel(&body[x - 1][y], z) ||
                        !has_body_voxel(&body[x + 1][y], z) ||
                        !has_body_voxel(&body[x][y - 1], z) ||
                        !has_body_voxel(&body[x][y + 1], z)) continue;
                }
                int bone_z = kind ? z * bone_height / body_height : z;
                int other_z = kind ? across * bone_height / body_height : across;
                unsigned material = has_body_voxel(bone, bone_z) ? bone->c[bone_z] :
                                    has_body_voxel(other_bone, other_z) ? other_bone->c[other_z] :
                                    vox_blood_material;
                column->c[z] = (uint8_t)material;
            }
        }
    }
    return (const vcol_t (*)[CELL])exposed;
}

void persp_release_defeat(death_blow_t blow) {
    const vcol_t (*model)[CELL] = 0;
    if (vox_enemy_pose_ticks(blow.style) && blow.style != DEATH_CRUSH) {
        vox_creature_t c;
        for (int i = 0; vox_creature(i, &c); i++) {
            if (c.defeated) {
                model = death_model(c.kind, c.face, blow, DEATH_SPLIT_TICKS);
                break;
            }
        }
    }
    vox_release_defeat(model, blow);
}

void persp_hero_shatter(death_blow_t blow) {
    vox_hero_shatter(death_model(0, vox_hero_face, blow, vox_hero_death_ticks(blow.style)), blow);
}

int persp_hero_height(void) {
    return vox_body_height(hero_dressed(0));
}

/* Store the terrain height and the creature's foot layer in one byte.
 * Adding one to the foot layer leaves zero for a bare terrain column. */
static void mark_creature_column(pcell_t *cell, unsigned model, int x, int y,
                                 unsigned ground, unsigned foot) {
    if (!cell->creature_index) {
        memset(creature_layers[model], 0, sizeof creature_layers[model]);
        cell->creature_index = (uint8_t)(model + 1);
    }
    uint8_t *layers = &creature_layers[model][x][y];
    if (!*layers) *layers = (uint8_t)((ground << 4) | (foot + 1));
}

static int overlaps_stairs(int x, int y) {
    int left = x >> 3, right = (x + CELL - 1) >> 3;
    int top = y >> 3, bottom = (y + CELL - 1) >> 3;
    return vox_stair_at(left, top) || vox_stair_at(right, top) ||
           vox_stair_at(left, bottom) || vox_stair_at(right, bottom);
}

/* Stand every creature where it is this frame. A creature is 8x8 columns
 * of voxels, turned to face the way it last moved; walking between cells
 * it stands partly on each. */
#ifdef RENDER_TEST
static int test_hide_actors;   /* a timing build draws each frame once without them */
int persp_actors_hidden(void) { return test_hide_actors; }
#else
int persp_actors_hidden(void) { return 0; }
#endif

static void place_creatures(int hero_buried, int stair, int offset, int hop) {
    vox_creature_t c;

    while (n_bumped > 0) {
        n_bumped--;
        terrain(bumped[n_bumped].cx, bumped[n_bumped].cy);
    }
    for (int i = 0, cx, cy; vox_assembly_cell(i, &cx, &cy); i++)
        terrain(cx, cy);
#ifdef RENDER_TEST
    if (test_hide_actors) return;
#endif
    for (int i = 0; vox_creature(i, &c); i++) {
        if (death_pose_age >= 0 && death_pose_enemy && c.defeated) continue;
        if (stair && !c.kind) {
            c.x += offset;
            c.z = hop;
            c.face = 3;   /* the stair treads descend along positive X */
        }
        int rigid = !c.kind && (stair || overlaps_stairs(c.x, c.y));
        int feet = 0;
        if (rigid) {
            int x = c.x + CELL / 2, y = c.y + CELL / 2;
            if (stair) {
                /* Past the lowest tread the hero is inside the well,
                 * even if the center of the model crosses onto the next tile. */
                int west = vox_hero_cx * CELL;
                if (x < west) x = west;
                if (x >= west + CELL) x = west + CELL - 1;
            }
            int cx = x >> 3, cy = y >> 3;
            if ((unsigned)cx >= MAP_W || (unsigned)cy >= MAP_H) continue;
            const vmodel_t *ground = &vox_models[vox_tile[cy][cx]];
            feet = vox_lift[cy][cx] + ground->col[x & 7][y & 7].h + c.z;
            if (stair) feet -= hero_buried;
        }
        const vcol_t (*model)[CELL] = c.kind ? ent_solid[monster_model(c.kind, c.attack)] : hero_dressed(c.attack);
        for (int fx = 0; fx < CELL; fx++) {
            for (int fy = 0; fy < CELL; fy++) {
                const vcol_t *src = vox_model_column(model, c.face, fx, fy);
                int buried = c.kind || stair ? 0 : hero_buried;
                if (src->h <= buried) continue;

                int wx = c.x + fx, wy = c.y + fy;
                vmodel_t *m = bump_for(wx >> 3, wy >> 3);
                if (!m) continue;
                vcol_t *dst = &m->col[wx & 7][wy & 7];
                pcell_t *cell = &cells[wy >> 3][wx >> 3];
                int base = dst->h;
                int gap = rigid ? feet - cell->lift - base : c.z;
                if (gap < 0) buried -= gap;
                if (src->h <= buried || base + (gap > 0 ? gap : 0) >= COL_MAXH) continue;
                for (int z = 0; z < gap; z++) {
                    dst->c[dst->h++] = VOX_AIR_GAP;
                }
                mark_creature_column(cell, (unsigned)(m - scratch.dungeon), wx & 7, wy & 7, base, dst->h);
                for (int z = buried; z < src->h && dst->h < COL_MAXH; z++) {
                    unsigned material = src->c[z];
                    dst->c[dst->h++] = c.flash && !vox_is_air(material) ? (uint8_t)(c.flash & ~7) : material;
                }
            }
        }
    }
}

void persp_creatures(int hero_buried) {
    place_creatures(hero_buried, 0, 0, 0);
}

#ifdef RENDER_TEST
void persp_test_actors(int visible) {
    test_hide_actors = !visible;
    persp_creatures(0);
}
#endif

void persp_stair_hop(int sink, int offset, int hop) {
    place_creatures(sink, 1, offset, hop);
}

void persp_arrival_hero(int altitude) {
    arrival_altitude = altitude > 0 ? altitude : 0;
    persp_creatures(altitude ? persp_hero_height() : 0);
}

void persp_death_pose(death_blow_t blow, int age, int enemy) {
    death_pose_enemy = enemy;
    death_pose_blow = blow;
    death_pose_age = age;
}

void persp_pool_bubble(int cx, int cy, int height) {
    vmodel_t *model = bump_for(cx, cy);
    if (!model) return;
    vcol_t *column = &model->col[CELL / 2][CELL / 2];
    if (!column->h || column->h > 3) return;
    while (height-- > 0) column->c[column->h++] = vox_blood_material;
}

void persp_death_pool(int cx, int cy, unsigned age) {
    vmodel_t *model = bump_for(cx, cy);
    if (!model) return;
    const vmodel_t *floor = &vox_models[vox_tile[cy][cx]];
    unsigned height = floor->col[CELL / 2][CELL / 2].h;
    if (!height || height > 3) return;
    cells[cy][cx].ground = DETAIL;

    /* Grow in voxel-sized steps, with a slightly uneven edge. Recolour
     * the floor itself so bodies, debris and walls keep their depth. */
    unsigned spread = 1 + age / 4;
    if (spread > 9) spread = 9;
    for (int x = 1; x < CELL - 1; x++) {
        for (int y = 1; y < CELL - 1; y++) {
            int dx = x - CELL / 2, dy = y - CELL / 2;
            unsigned distance = (unsigned)(dx * dx + dy * dy + ((x + 2 * y) & 1));
            if (distance <= spread && floor->col[x][y].h == height)
                model->col[x][y].c[height - 1] = vox_blood_material;
        }
    }
}

/* One screen column. The ray crosses the map a cell at a time. A cell that
 * is the same height all over (nothing, floor, wall) is settled in one go:
 * the side the ray enters by, then the top, each row worked back to the
 * voxel it shows. Any other cell is walked voxel column by voxel column,
 * each adding its near side and its top. Everything is drawn nearest first
 * and bottom up. */
/* WIDE and YS are constants where this is used, so each resolution gets a
 * copy of its own with nothing left to decide per pixel: WIDE for columns
 * two pixels wide, YS 1 for rows one scanline tall. */
/* WIDE writes two screen pixels. YS selects one row per scanline. */

/* Draw the rows from ybuf up to `top`, which is above it, and leave ybuf
 * there. The statements work one pixel out into `p`. */
#define ROWS(top, ...) do {                                                  \
        int rows = ybuf - (top);                                             \
        ybuf = (top);                                                        \
        do {                                                                 \
            uint16_t p;                                                      \
            __VA_ARGS__;                                                     \
            if (WIDE) *(pair_t *)dst = p;                                    \
            else *dst = (uint8_t)p;                                          \
            dst -= STRIDE;                              \
        } while (--rows);                                                    \
    } while (0)

/* The tables, by depth. */
/* The shift is of an unsigned number because the SH-2 shifts one place at
 * a time, and the compiler calls a routine in ROM to shift a signed one. */
#define INV(t)  inv_t[(uint32_t)((t) - T_NEAR) >> INV_STEP]
#define RISE(t) rise_t[(uint32_t)((t) - T_NEAR) >> INV_STEP]
/* Where the ray is at a depth: the eye plus direction times depth, as
 * Q20 times Q12 so the voxel number is simply the product's high word. */
#define AT_X(t12) ((int)(((int64_t)dx20 * (int32_t)(t12) + ex48) >> 32))
#define AT_Y(t12) ((int)(((int64_t)dy20 * (int32_t)(t12) + ey48) >> 32))

/* What a ray hands over when it comes to a cell that is not one height all
 * over, and gets back when the cell has been drawn. */
typedef struct {
    uint8_t *dst;                          /* in and out: how far the column is drawn */
    uint8_t *creature_pixels;
    int creature_top, creature_bottom;
    int ybuf, prev_h, x_side;
    int cx, cy;                            /* the cell, and the ray's depths at it */
    int32_t t_in, t_out, tcx, tcy;
    int32_t dx, dy, tdx, tdy, ex, ey;      /* the ray */
} walk_t;

typedef int walk_fn(walk_t *w);

/* Paint the creature into a separate strip for this ray. The ground
 * ray can then keep drawing behind its feet. Near terrain has already
 * drawn rows at or below ybuf, so the strip respects wall occlusion. */
static void draw_creature_run(walk_t *w, const vcol_t *col, int lift, int low, int high,
                       int32_t t_in, int32_t t_out, int x_side, int ybuf, int ys,
                       unsigned light) {
    const int32_t T_NEAR = job.t_near;
    int horizon = job.horizon << ys;
    int height = high + lift, foot = low + lift;
    int32_t near = (int32_t)INV(t_in), far = (int32_t)INV(t_out);
    int top = horizon + (int)(((uint32_t)(job.eye_h - height) * far) >> (16 - ys));
    int shoulder = horizon + (int)(((uint32_t)(job.eye_h - height) * near) >> (16 - ys));
    int bottom = horizon + (int)(((uint32_t)(job.eye_h - foot) * near) >> (16 - ys));
    if (bottom > ybuf) bottom = ybuf;
    if (top < 0) top = 0;
    if (top >= bottom) return;
    if (w->creature_bottom == 0) {
        memset(w->creature_pixels + top, 0, (size_t)(bottom - top));
    } else {
        if (top < w->creature_top)
            memset(w->creature_pixels + top, 0, (size_t)(w->creature_top - top));
        if (bottom > w->creature_bottom)
            memset(w->creature_pixels + w->creature_bottom, 0, (size_t)(bottom - w->creature_bottom));
    }
    if (top < w->creature_top) w->creature_top = top;
    if (bottom > w->creature_bottom) w->creature_bottom = bottom;

    unsigned shade = vox_front_shade[light];
    if (x_side && shade) shade--;
    unsigned cap = col->c[high - 1] + light;
    int32_t zstep = (int32_t)RISE(t_in) >> ys;
    int32_t z = (job.eye_h << 16) - (top - horizon) * zstep;
    for (int row = top; row < bottom; row++, z -= zstep) {
        if (w->creature_pixels[row]) continue;
        if (row < shoulder) {
            w->creature_pixels[row] = (uint8_t)cap;
        } else {
            int layer = z >> 16;
            if (layer < foot) layer = foot;
            if (layer >= height) layer = height - 1;
            unsigned pixel = col->c[layer - lift];
            if (!vox_is_air(pixel)) w->creature_pixels[row] = (uint8_t)(pixel + shade);
        }
    }
}

static void draw_creature_column(walk_t *w, const vcol_t *col, int lift, int foot,
                                 int32_t t_in, int32_t t_out, int x_side, int ybuf, int ys,
                                 unsigned light) {
    int first = foot - lift;
    for (int z = col->h; z > first;) {
        while (z > first && vox_is_air(col->c[z - 1])) z--;
        int high = z;
        while (z > first && !vox_is_air(col->c[z - 1])) z--;
        if (z < high) draw_creature_run(w, col, lift, z, high, t_in, t_out, x_side, ybuf, ys, light);
    }
}

enum walk_mode { WALK_TERRAIN, WALK_MIXED, WALK_CREATURES };

/* Walk the voxel columns of one cell, each adding its near side and its
 * top. Returns 1 when that has filled the screen column.
 *
 * This is apart from ray() for the cache's sake. The SH-2's is 4K, and a
 * ray needs most of that for the map and the tables it reads; the walk is
 * as much code again as the rest of a ray and is wanted for a cell in
 * dozens (a creature, a door, the stairs). Apart, it is only in the cache
 * when it is in use. */
static inline __attribute__((always_inline))
int walk(walk_t *w, const int WIDE, const int YS, const enum walk_mode mode) {
    const int32_t EYE_H = job.eye_h, T_NEAR = job.t_near;
    const int32_t HORIZON = job.horizon << YS;
    const int YEND = 0;
    const pcell_t *pc = &cells[w->cy][w->cx];
    const vmodel_t *m = pc->m;
    const unsigned st = pc->light, plinth = pc->plinth;
    const int lift = pc->lift;
    const int32_t dx = w->dx, dy = w->dy, tdx = w->tdx, tdy = w->tdy;
    const int cx = w->cx, cy = w->cy;
    const int32_t t_in = w->t_in, t_out = w->t_out;
    int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
    int32_t dx20 = dx << 4, dy20 = dy << 4;
    int64_t ex48 = (int64_t)w->ex << 16, ey48 = (int64_t)w->ey << 16;
    uint8_t *dst = w->dst;
    int ybuf = w->ybuf, prev_h = w->prev_h, x_side = w->x_side;
    int done = 0;

    /* Where the ray is as it comes in, nudged inside so rounding cannot
     * put it next door. */
    int32_t tq = (t_in >> 4) + 1;
    int ix = AT_X(tq), iy = AT_Y(tq);
    if (ix >> 3 != cx) ix = cx * 8 + (ix >> 3 < cx ? 0 : 7);
    if (iy >> 3 != cy) iy = cy * 8 + (iy >> 3 < cy ? 0 : 7);

    /* Depth at this voxel's far line on each axis: the cell's own far
     * line, less the voxel lines still to cross before it. */
    int32_t tvx = tdx >= NEVER ? NEVER : w->tcx - tdx * (dx < 0 ? ix & 7 : 7 - (ix & 7));
    int32_t tvy = tdy >= NEVER ? NEVER : w->tcy - tdy * (dy < 0 ? iy & 7 : 7 - (iy & 7));
    int32_t tv_in = t_in;
    unsigned sf0 = vox_front_shade[st];
    const uint8_t (*layers_at)[CELL] = mode != WALK_TERRAIN ? creature_layers[pc->creature_index - 1] : 0;

    for (;;) {
        const vcol_t *col = &m->col[ix & 7][iy & 7];
        int vx_next = tvx < tvy;
        int32_t tv_out = vx_next ? tvx : tvy;
        if (tv_out > t_out) tv_out = t_out;
        int ground = col->h;
        if (mode != WALK_TERRAIN) {
            unsigned layers = layers_at[ix & 7][iy & 7];
            if (layers) {
                ground = layers >> 4;
                draw_creature_column(w, col, lift, lift + (layers & 15) - 1, tv_in, tv_out, x_side, ybuf, YS, st);
            }
        }
        if (mode != WALK_CREATURES) {
            int h = ground + lift;

            /* The side that faces the eye, where the ray came in. */
            if (h > prev_h) {
                uint32_t s = INV(tv_in);
                int top = HORIZON + (int)(((uint32_t)(EYE_H - h) * s) >> (16 - YS));
                if (top < YEND) top = YEND;
                if (top < ybuf) {
                    unsigned sf = (x_side && sf0) ? sf0 - 1 : sf0;
                    int32_t zstep = (int32_t)RISE(tv_in) >> YS;
                    int32_t z = (EYE_H << 16) - (ybuf - 1 - HORIZON) * zstep;
                    ROWS(top,
                        int zi = z >> 16;
                        if (zi < 0) zi = 0;
                        if (zi >= h) zi = h - 1;
                        p = vox_wtab[(zi < lift ? plinth : col->c[zi - lift]) + sf];
                        z += zstep);
                    if (ybuf == YEND) { done = 1; break; }
                }
            }

            /* Its top, from where the ray came in to where it goes out. */
            {
                uint32_t s = INV(tv_out);
                int top = HORIZON + (int)(((uint32_t)(EYE_H - h) * s) >> (16 - YS));
                if (top < YEND) top = YEND;
                if (top < ybuf) {
                    int painted = pc->stain && ground == 1 && vox_stain_pixel(ix & 7, iy & 7);
                    uint16_t pix = ground ? vox_wtab[(painted ? vox_blood_material : col->c[ground - 1]) + st]
                                          : (h ? vox_wtab[plinth + st] : BLACK);
                    ROWS(top, p = pix);
                    if (ybuf == YEND) { done = 1; break; }
                }
            }
            prev_h = h;
        }
        if (tv_out >= t_out) break;

        if (vx_next) { ix += sx; tvx += tdx; }
        else         { iy += sy; tvy += tdy; }
        if (ix >> 3 != cx || iy >> 3 != cy) break;
        x_side = vx_next;
        tv_in = tv_out;
    }
    w->dst = dst; w->ybuf = ybuf; w->prev_h = prev_h;
    return done;
}

static inline __attribute__((always_inline))
void ray(uint8_t *dst, int32_t ex, int32_t ey, int32_t dx, int32_t dy,
         int32_t tdx, int32_t tdy, const int WIDE, const int YS,
         walk_fn *const WALK, walk_fn *const MIXED_WALK, walk_fn *const ACTOR_WALK) {
    walk_t w;
    w.dx = dx; w.dy = dy; w.tdx = tdx; w.tdy = tdy; w.ex = ex; w.ey = ey;
    const int32_t EYE_H = job.eye_h, T_NEAR = job.t_near, T_FAR = job.t_far;
    const int32_t HORIZON = job.horizon << YS;
    const int YEND = 0;
    const int start_row = VIEW_H << YS;
    uint8_t creature_pixels[VIEW_H << YS];
    uint8_t *column_base = dst - (start_row - 1) * STRIDE;
    w.creature_pixels = creature_pixels;
    w.creature_top = start_row;
    w.creature_bottom = 0;
    int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
    int32_t px = ex + (int32_t)(((int64_t)dx * T_NEAR) >> 16);
    int32_t py = ey + (int32_t)(((int64_t)dy * T_NEAR) >> 16);
    int cx = px >> 19, cy = py >> 19;

    /* Depth at the next cell line on each axis, and between cell lines. */
    int32_t fx = px & 0x7FFFF, fy = py & 0x7FFFF;
    int32_t tcx = tdx >= NEVER ? NEVER
        : T_NEAR + (int32_t)(((int64_t)(dx < 0 ? fx : 0x80000 - fx) * tdx) >> 16);
    int32_t tcy = tdy >= NEVER ? NEVER
        : T_NEAR + (int32_t)(((int64_t)(dy < 0 ? fy : 0x80000 - fy) * tdy) >> 16);
    int32_t tdcx = tdx >= NEVER / 8 ? NEVER : tdx * 8;
    int32_t tdcy = tdy >= NEVER / 8 ? NEVER : tdy * 8;

    int32_t dx20 = dx << 4, dy20 = dy << 4;
    int64_t ex48 = (int64_t)ex << 16, ey48 = (int64_t)ey << 16;

    const int map_left = job.view_left, map_right = job.view_right;
    const int map_top = job.view_top, map_bottom = job.view_bottom;

    int32_t t_in = T_NEAR;
    int ybuf = start_row;   /* rows from here down are drawn */
    int prev_h = 0, x_side = 0;

    for (;;) {
        int x_next = tcx < tcy;
        int32_t t_out = x_next ? tcx : tcy;
        if (t_out > T_FAR) t_out = T_FAR;

        unsigned kind = 0, st = 0, plinth = 0;
        int lift = 0;                      /* the cell's model stands this high */
        const vmodel_t *m = 0;
        const uint8_t *tex = 0;
        int creature_on_flat = 0;
        unsigned distant_top = 0;
        if (cx >= map_left && cx < map_right && cy >= map_top && cy < map_bottom) {
            const pcell_t *pc = &cells[cy][cx];
            kind = pc->flat;
            if (kind == 0) {
                /* Nothing here, nor for some way: cross it all at once. */
                for (int n = pc->light - 1; n > 0 && t_out < T_FAR; n--) {
                    if (x_next) { cx += sx; tcx += tdcx; }
                    else        { cy += sy; tcy += tdcy; }
                    x_next = tcx < tcy;
                    t_out = x_next ? tcx : tcy;
                }
                if (t_out > T_FAR) t_out = T_FAR;
            } else {
                creature_on_flat = pc->creature_index && pc->ground != DETAIL;
                if (creature_on_flat) kind = pc->ground;
                m = pc->m;
                tex = pc->top;
                st = pc->light;
                if (st <= 3 && t_in >= job.texture_depth) distant_top = pc->distant_top;
                lift = pc->lift;
                plinth = pc->plinth;
            }
        } else if ((cx < map_left && sx < 0) || (cx >= map_right && sx > 0) ||
                   (cy < map_top && sy < 0) || (cy >= map_bottom && sy > 0)) {
            /* This axis is moving away from what is drawn. The rest is sky. */
            break;
        }

        if (creature_on_flat) {
            w.dst = dst; w.ybuf = ybuf; w.prev_h = prev_h; w.x_side = x_side;
            w.cx = cx; w.cy = cy;
            w.t_in = t_in; w.t_out = t_out; w.tcx = tcx; w.tcy = tcy;
            ACTOR_WALK(&w);
        }
        if (kind == 0) {
            uint32_t s = INV(t_out);
            int top = HORIZON + (int)(((uint32_t)EYE_H * s) >> (16 - YS));
            if (top < YEND) top = YEND;
            if (top < ybuf) {
                ROWS(top, p = BLACK);
                if (ybuf == YEND) goto done;
            }
            prev_h = 0;
        } else if (kind != DETAIL) {
            int h = (int)kind;

            /* The side the ray comes in by: one voxel column of it. */
            if (h > prev_h) {
                uint32_t s = INV(t_in);
                int top = HORIZON + (int)(((uint32_t)(EYE_H - h) * s) >> (16 - YS));
                if (top < YEND) top = YEND;
                if (top < ybuf) {
                    int32_t tq = (t_in >> 4) + 1;
                    const uint8_t *c = m->col[AT_X(tq) & 7][AT_Y(tq) & 7].c;
                    unsigned sf = vox_front_shade[st];
                    if (x_side && sf) sf--;
                    int32_t zstep = (int32_t)RISE(t_in) >> YS;
                    int32_t z = (EYE_H << 16) - (ybuf - 1 - HORIZON) * zstep;
                    ROWS(top,
                        int zi = z >> 16;
                        if (zi < 0) zi = 0;
                        if (zi >= h) zi = h - 1;
                        p = vox_wtab[(zi < lift ? plinth : c[zi - lift]) + sf];
                        z += zstep);
                    if (ybuf == YEND) goto done;
                }
            }

            /* The top, each row worked back to the voxel under it. */
            uint32_t s = INV(t_out);
            int top = HORIZON + (int)(((uint32_t)(EYE_H - h) * s) >> (16 - YS));
            if (top < YEND) top = YEND;
            if (top < ybuf && distant_top) {
                ROWS(top, p = vox_wtab[distant_top + st]);
                if (ybuf == YEND) goto done;
            } else if (top < ybuf) {
                /* The ray is over the voxel at eye + direction * depth, and
                 * the depth on a row is row_t's for it times how far below
                 * the eye this top is. Direction times that, as Q18, is the
                 * same for the whole run; times row_t's Q30 it is a Q48
                 * whose high word is how far from the eye in Q16, so a row
                 * costs two multiplies and nothing wider than a word. */
                const uint32_t *pt = &row_t[(ybuf - 1) << (1 - YS)];
                int32_t below = EYE_H - h;
                int32_t ax = (dx * below) << 2, ay = (dy * below) << 2;
                const uint16_t *lit = vox_wtab + st;
                ROWS(top,
                    int32_t r = (int32_t)*pt;
                    pt -= 2 >> YS;
                    int vx = (ex + (int32_t)(((int64_t)ax * r) >> 32)) >> 16;
                    int vy = (ey + (int32_t)(((int64_t)ay * r) >> 32)) >> 16;
                    p = lit[tex[(vx & 7) * CELL + (vy & 7)]]);
                if (ybuf == YEND) goto done;
            }
            prev_h = h;
        } else {
            /* Anything else is walked a voxel column at a time, by code
             * kept apart from this: see walk(). */
            w.dst = dst; w.ybuf = ybuf; w.prev_h = prev_h; w.x_side = x_side;
            w.cx = cx; w.cy = cy;
            w.t_in = t_in; w.t_out = t_out; w.tcx = tcx; w.tcy = tcy;
            if (cells[cy][cx].creature_index ? MIXED_WALK(&w) : WALK(&w)) goto done;
            dst = w.dst; ybuf = w.ybuf; prev_h = w.prev_h;
        }
        if (t_out >= T_FAR) break;

        if (x_next) { cx += sx; tcx += tdcx; }
        else        { cy += sy; tcy += tdcy; }
        x_side = x_next;
        t_in = t_out;
    }
    if (ybuf > YEND) ROWS(YEND, p = BLACK);
done:
    for (int row = w.creature_top; row < w.creature_bottom; row++) {
        unsigned pixel = creature_pixels[row];
        if (!pixel) continue;
        uint8_t *at = column_base + row * STRIDE;
        if (WIDE) *(pair_t *)at = vox_wtab[pixel];
        else *at = (uint8_t)pixel;
    }
}


/* The walks go after all the rays, out of their way. */
#define RAY(name, wide, ys)                                                    \
    __attribute__((section(".ramtext.walk"), noinline))                        \
    static int name##_walk(walk_t *w) {                                        \
        return walk(w, wide, ys, WALK_TERRAIN);                                           \
    }                                                                         \
    __attribute__((section(".ramtext.walk"), noinline))                        \
    static int name##_mixed(walk_t *w) {                                         \
        return walk(w, wide, ys, WALK_MIXED);                                           \
    }                                                                         \
    __attribute__((section(".ramtext.walk"), noinline))                        \
    static int name##_actor(walk_t *w) {                                       \
        return walk(w, wide, ys, WALK_CREATURES);                                           \
    }                                                                         \
    __attribute__((section(".ramtext"), noinline))                             \
    static void name(uint8_t *dst, int32_t ex, int32_t ey, int32_t dx, int32_t dy, \
                     int32_t tdx, int32_t tdy) {                               \
        ray(dst, ex, ey, dx, dy, tdx, tdy, wide, ys,                            \
            name##_walk, name##_mixed, name##_actor);                            \
    }
RAY(ray_coarse, 1, 0)
RAY(ray_wide, 0, 0)
RAY(ray_fine, 0, 1)

#define SECONDARY_GO  1

typedef void ray_fn(uint8_t *dst, int32_t ex, int32_t ey, int32_t dx, int32_t dy,
                    int32_t tdx, int32_t tdy);

/* The SH-2's own divider, which each of the two has: 39 cycles, where the
 * compiler's routine is some hundreds. 1 / a for a Q16 a of 256 or more. */
#define DIVU_DVSR    (*(volatile uint32_t *)0xFFFFFF00)
#define DIVU_DVDNTH  (*(volatile uint32_t *)0xFFFFFF10)
#define DIVU_DVDNTL  (*(volatile uint32_t *)0xFFFFFF14)

static inline __attribute__((always_inline)) int32_t recip(int32_t a) {
    DIVU_DVSR = (uint32_t)a;
    DIVU_DVDNTH = 1;                       /* 2^32 over a */
    DIVU_DVDNTL = 0;
    return (int32_t)DIVU_DVDNTL;
}

/* How far to the side of straight ahead each column looks, as a slope:
 * lens() works these out, since only the lens changes them. */
static int32_t slope_t[2 * VIEW_W];

static void slopes(int32_t *t, int cols, int32_t focal) {
    int32_t divisor = 2 * focal * (cols / VIEW_W);
    for (int col = 0; col < cols / 2; col++) {
        int32_t slope = ((cols - 1 - 2 * col) << 16) / divisor;
        t[col] = -slope;
        t[cols - 1 - col] = slope;
    }
}

/* Send the ray for column col across the screen.
 *
 * This and columns() run from RAM with the rays. From ROM, as they were
 * (with a divide and two reciprocals done by subroutine), a ray cost a
 * third as much to send as to draw: a ray leaves little of the cache as it
 * found it, and code that is read back from ROM is read back slowly. */
static inline __attribute__((always_inline))
void cast(ray_fn *fn, uint8_t *dst, int col) {
    int32_t s = job.s, c = job.c, k = slope_t[col];
    int32_t dx = c - (int32_t)(((int64_t)s * k) >> 16);
    int32_t dy = s + (int32_t)(((int64_t)c * k) >> 16);

    /* Depth between voxel lines on each axis. A ray that runs along an
     * axis, or nearly, never meets the other axis's lines on screen. */
    int32_t ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    int32_t tdx = ax < 256 ? NEVER : recip(ax);
    int32_t tdy = ay < 256 ? NEVER : recip(ay);

    fn(dst, job.ex, job.ey, dx, dy, tdx, tdy);
}

/* This CPU's share of the frame: every other column, starting at `first`. */
__attribute__((section(".ramtext"), noinline))
static void columns(int first) {
    uint8_t *pixels = (uint8_t *)(job.fb + FB_PIXELS);

    switch (job.res) {
    case PERSP_RES_COARSE:
        for (int col = first; col < VIEW_W; col += 2) {
            cast(ray_coarse, pixels + (VIEW_H - 1) * STRIDE + col * 2, col);
        }
        break;
    case PERSP_RES_WIDE:
        for (int col = first; col < 2 * VIEW_W; col += 2) {
            cast(ray_wide, pixels + (VIEW_H - 1) * STRIDE + col, col);
        }
        break;
    case PERSP_RES_FINE:
        for (int col = first; col < 2 * VIEW_W; col += 2) {
            cast(ray_fine, pixels + (2 * VIEW_H - 1) * STRIDE + col, col);
        }
        break;

    }
}

/* Each SH-2 has a cache of its own, and this one has not seen what the
 * primary wrote to the world since the last frame. Forget everything. */
void persp_secondary(void) {
    unsigned asked;
#ifdef POLY
    while ((asked = MARS_SYS_COMM6) != SECONDARY_GO && asked != POLY_GO);
#else
    while ((asked = MARS_SYS_COMM6) != SECONDARY_GO);
#endif
    CacheControl(SH2_CCTL_CP | SH2_CCTL_CE);
#ifdef POLY
    if (asked == POLY_GO) poly_secondary();
    else
#endif
    columns(1);
    MARS_SYS_COMM6 = 0;
}

/* Staged actors, arrows and debris overlay either a packed ray buffer
 * or a Bestiary frame with one VDP fill page per row. The visible
 * width stays at 320 bytes in both layouts. */
static inline int effect_stride(void) {
#ifdef POLY
    if (bestiary_active) return 2 * POLY_ROW_WORDS;
#endif
    return STRIDE;
}


/* One reciprocal per projected corner. Interpolate the ray table so the
 * four corners do not jump independently between quarter-voxel samples. */
static inline int cube_scale(int t) {
    unsigned rel = (unsigned)(t - job.t_near), i = rel >> INV_STEP;
    int a = inv_t[i];
    if (i == ((unsigned)(job.t_far - job.t_near) >> INV_STEP)) return a;
    return a - (((a - (int)inv_t[i+1]) * (int)(rel & ((1 << INV_STEP) - 1))) >> INV_STEP);
}

static void draw_cube(const shard_t *q, int lo, int hi) {
    /* Q14 sine of a quarter turn. The two diagonals, in the camera's
     * ground plane, are perpendicular and each spans sqrt(2) voxels. */
    static const int16_t sine[17] = {
        0,1606,3196,4756,6270,7723,9102,10394,11585,
        12665,13623,14449,15137,15679,16069,16305,16384
    };
    int phase = q->spin & 15;
    int cs = sine[16-phase], sn = sine[phase];
    int dx = (job.c >> 2) * cs + (job.s >> 2) * sn;
    int dy = (job.c >> 2) * sn - (job.s >> 2) * cs;
    int a = (dx - dy) >> 13, b = (dx + dy) >> 13;
    int dt[4] = { -a, b, a, -b }, du[4] = { -b, -a, b, a };
    cube_point_t p[4];
    int left = 0, right = 0, height = job.eye_h * 16 - q->z;
    /* Even the lowest corner is above the screen at eye height.
     * Unsigned products also cover the long focal length of flat views. */
    if (height < 16) return;
    int shift = job.rows == VIEW_H ? 20 : 19;
    int horizon = job.horizon * (job.rows == VIEW_H ? 1 : 2);
    for (int i = 0; i < 4; i++) {
        int depth = q->depth + dt[i];
        if (depth < job.t_near || depth > job.t_far) return;
        int scale = cube_scale(depth);
        p[i].x = STRIDE / 2 + (int)(((int64_t)(q->side + du[i]) * scale) >> 31);
        p[i].top = horizon + (int)(((uint32_t)(height - 16) * scale) >> shift);
        p[i].bottom = horizon + (int)(((uint32_t)height * scale) >> shift);
        if (p[i].x < p[left].x) left = i;
        if (p[i].x > p[right].x) right = i;
    }
    if (p[left].x >= hi || p[right].x <= lo) return;
    cube_raster((uint8_t *)(job.fb + FB_PIXELS), effect_stride(), job.rows,
                lo, hi, p, left, right, q->material, q->spin >> 4);
}

static void position_cube(shard_t *q, int x, int y, int z, unsigned colour, unsigned spin) {
    int rx = x - job.ex, ry = y - job.ey;
    q->depth = sh2z_mul(rx, job.c) + sh2z_mul(ry, job.s);
    q->side = sh2z_mul(ry, job.c) - sh2z_mul(rx, job.s);
    q->z = z;
    q->spin = spin;
    q->material = colour & ~7u;
}

static void locate_cube(shard_t *q, int i, int px, int py, int pz, unsigned colour) {
    /* The simulation stores the minimum corner in sixteenths. */
    position_cube(q, (px + 8) * 4096, (py + 8) * 4096, pz, colour, vox_piece_spin(i));
}

#ifdef POLY
static int has_cubes, has_spray;

/* Bucket by distance along the downward view direction. Both CPUs read
 * the same back-to-front order, including cubes crossing their boundary. */
static void prepare_debris(int released, int dissolve) {
    has_cubes = 0;
    has_spray = !released;
    if (!released) return;
    memset(view_storage.debris.head, 0, sizeof view_storage.debris.head);
    int x, y, z, piece;
    unsigned colour;
    for (int i = 0; (piece = vox_piece(i, &x, &y, &z, &colour)); i++) {
        if (piece != 2) { has_spray = 1; continue; }
#ifdef ENCOUNTER
        if (dissolve >= 0 && !vox_piece_visible(i, dissolve)) continue;
#else
        (void)dissolve;
#endif
        shard_t *q = &view_storage.debris.cubes[i];
        locate_cube(q, i, x, y, z, colour);
        int bin = 128 + ((q->depth - job.eye_h * 65536 - z * 4096) >> 14);
        if (bin < 0) bin = 0;
        if (bin > 255) bin = 255;
        q->next = view_storage.debris.head[bin];
        view_storage.debris.head[bin] = i + 1;
        has_cubes = 1;
    }
}

void persp_draw_debris(int lo, int hi) {
    if (!has_cubes) return;
    for (int bin = 255; bin >= 0; bin--) {
        for (int n = view_storage.debris.head[bin]; n; ) {
            const shard_t *q = &view_storage.debris.cubes[n-1];
            /* One voxel of overlap covers the rotating half-diagonal. */
            if ((lo != STRIDE / 2 || q->side > -65536) &&
                (hi != STRIDE / 2 || q->side < 65536)) draw_cube(q, lo, hi);
            n = q->next;
        }
    }
}
#endif

/* Fine spray stays small. Polygon close-ups already drew solid debris
 * in both bands. Ray frames draw the smaller dungeon set here. */
static void pieces(void) {
#ifdef POLY
    if (bestiary_active && !has_spray) return;
#endif
    int px, py, pz, piece;
    unsigned colour;
    for (int i = 0; (piece = vox_piece(i, &px, &py, &pz, &colour)); i++) {
        if (piece == 2) {
#ifdef POLY
            if (bestiary_active) continue;
#endif
            shard_t cube;
            locate_cube(&cube, i, px, py, pz, colour);
            draw_cube(&cube, 0, STRIDE);
            continue;
        }
        sh2z_fx_t rx = (px << 12) - job.ex, ry = (py << 12) - job.ey;
        sh2z_fx_t t = sh2z_mul(rx, job.c) + sh2z_mul(ry, job.s);
        sh2z_fx_t u = sh2z_mul(ry, job.c) - sh2z_mul(rx, job.s);
        if (t < job.t_near || t > job.t_far) continue;
        int32_t scale = (int32_t)(inv_t[(t - job.t_near) >> INV_STEP] >> 4);
        int fine_x = job.cols > VIEW_W, fine_y = job.rows > VIEW_H;
        int col = job.cols / 2 + (((u >> 8) * scale) >> (20 - fine_x));
        int row = (job.horizon << fine_y) + (((job.eye_h * 16 - pz) * scale) >> (16 - fine_y));
        if ((unsigned)col >= (unsigned)job.cols || (unsigned)row >= (unsigned)job.rows) continue;
        int x = fine_x ? col & ~1 : col * 2;
        uint8_t *at = (uint8_t *)(job.fb + FB_PIXELS) + row * effect_stride() + x;
        *(pair_t *)at = vox_wtab[colour];
        if (fine_y && row + 1 < job.rows) *(pair_t *)(at + effect_stride()) = vox_wtab[colour];
    }
}

static void draw_effect_voxel(int32_t x, int32_t y, int z, unsigned color, int block) {
    int32_t rx = x - job.ex, ry = y - job.ey;
    int32_t depth = sh2z_mul(rx, job.c) + sh2z_mul(ry, job.s);
    int32_t side = sh2z_mul(ry, job.c) - sh2z_mul(rx, job.s);
    if (depth < job.t_near || depth > job.t_far) return;
    int fine_x = job.cols > VIEW_W, fine_y = job.rows > VIEW_H;
    int scale = (int)(inv_t[(depth - job.t_near) >> INV_STEP] >> 4);
    int col = job.cols / 2 + (((side >> 8) * scale) >> (20 - fine_x));
    int row = (job.horizon << fine_y) + (((job.eye_h - z) * scale) >> (12 - fine_y));
    int width = block ? 2 : 1;
    int height = block ? (fine_y ? 3 : 2) : 1;
    int pair_col = fine_x ? col / 2 : col;
    int pairs = fine_x ? (job.cols + 1) / 2 : job.cols;
    if (col < 0 || col >= job.cols || pair_col + width > pairs ||
        row < 0 || row + height > job.rows) return;
    uint8_t *pixel = (uint8_t *)(job.fb + FB_PIXELS) + row * effect_stride();
    for (int dy = 0; dy < height; dy++) {
        pair_t *line = (pair_t *)(pixel + dy * effect_stride());
        line[pair_col] = vox_wtab[color];
        if (block) line[pair_col + 1] = vox_wtab[color - 2];
    }
}

static void draw_small_voxel(int32_t x, int32_t y, int z, unsigned color) {
    draw_effect_voxel(x, y, z, color, 0);
}

/* Briefly replay the fatal arrow in the defeat camera. Progress is Q8. */
void persp_defeat_arrow(int hx, int hy, int ex, int ey, int progress) {
    int dx = ex - hx, dy = ey - hy;
    int length = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
    if (!length) return;
    int from_z = bestiary_active ? 7 : vox_height_at(hx / CELL, hy / CELL) + 6;
    int to_z = bestiary_active ? 7 : vox_height_at(ex / CELL, ey / CELL) + 6;
    for (int i = 3; i >= 0; i--) {
        int along = progress - i * 256 / length;
        if (along < 0) continue;
        draw_small_voxel(hx * 65536 + dx * along * 256, hy * 65536 + dy * along * 256,
                         from_z + ((to_z - from_z) * along >> 8),
                         vox_stone_material + (i ? 5 : 7));
    }
}

static void draw_dropped_weapon(const vox_creature_t *actor, int ground,
                                death_blow_t blow, int age) {
    const vcol_t (*held)[CELL] = hero_weapon();
    if (!held) return;
    int sink = blow.style == DEATH_CRUSH;
    int collapse = age > 29 ? (age - 29) / 2 : 0;
    if (collapse > 7) collapse = 7;
    for (int x = 0; x < CELL; x++) for (int y = 0; y < CELL; y++) {
        const vcol_t *col = vox_model_column(held, actor->face, x, y);
        for (int z = 0; z < col->h; z++) {
            unsigned material = col->c[z];
            if (vox_is_air(material)) continue;
            int px = x, py = y, pz = z;
            if (sink) {
                int lower = col->h > 3 ? col->h - 3 : 0;
                int descent = age < 35 ? age - 18 : 17;
                pz -= lower * descent / 17;
                if (age > 35) pz -= (age - 35) / 3;
            } else {
                px -= blow.dx * (2 + z * collapse / 8);
                py -= blow.dy * (2 + z * collapse / 8);
                pz = z * (8 - collapse) / 8;
            }
            if (pz < 0) continue;
            draw_small_voxel((actor->x + px) * 65536, (actor->y + py) * 65536,
                             ground + pz + 1, material + 7);
        }
    }
}

/* Sample rising tongues in world space. Rear flames are drawn before the
 * body and near flames after it, so the hero stays inside the fire. */
static void draw_flames(const vox_creature_t *actor, int ground, int age, int front) {
    static const int8_t ring[8][2] = {
        { -3, -2 }, { 0, -3 }, { 3, -2 }, { 4, 0 },
        { 3, 2 }, { 0, 3 }, { -3, 2 }, { -4, 0 },
    };
    for (int i = 0; i < 8; i++) {
        int dx = ring[i][0], dy = ring[i][1];
        if (front != (dx * job.c + dy * job.s < 0)) continue;
        int phase = (age + 5 * i) % 13;
        int limit = age < 18 ? 3 + age / 2 : 12;
        if (age > 34) limit -= (age - 34) / 2;
        int tip = limit - 2 + (phase < 7 ? phase / 2 : (12 - phase) / 2);
        for (int z = 1; z <= tip; z++) {
            int drift = z >= 6 ? ((age / 4 + i) & 1 ? 1 : -1) : 0;
            int x = actor->x + CELL / 2 + dx + drift;
            int y = actor->y + CELL / 2 + dy;
            unsigned colour = vox_flame_materials[z <= 2 ? 2 : z < tip - 2 ? 1 : 0] + 7;
            draw_effect_voxel(x * 65536, y * 65536, ground + z, colour, z < tip - 1);
        }
        if (tip >= 6)
            draw_small_voxel((actor->x + CELL / 2 + dx) * 65536,
                             (actor->y + CELL / 2 + dy) * 65536, ground + tip + 2,
                             vox_flame_materials[phase < 5 ? 2 : 1] + 7);
    }
}

static void draw_lightning(const vox_creature_t *actor, int ground, int height, int age) {
    if (age >= 20 || age % 8 >= 4) return;
    static const int8_t bends[] = { 0, 1, 2, 1, 0, -1, -2, -1 };
    int pulse = age / 8;
    for (int i = 0; i < 12; i++) {
        int bend = bends[(i + pulse * 3) & 7];
        int x = actor->x + CELL / 2 + bend;
        int y = actor->y + CELL / 2 - pulse;
        unsigned glow = vox_flame_materials[2] + (i & 1 ? 7 : 5);
        draw_effect_voxel(x * 65536, y * 65536, ground + height - 3 + i, glow, 1);
    }
}

/* Project the dressed model over the room during the entrance or a
 * staged death, when its sections can move independently of the floor. */
static void draw_actor_pose(const vox_creature_t *actor, const vcol_t model[CELL][CELL],
                            int ground, int altitude, death_blow_t blow, int age) {
    int fine_x = job.cols > VIEW_W, fine_y = job.rows > VIEW_H;
    uint8_t *pixels = (uint8_t *)(job.fb + FB_PIXELS);
    int staged = age >= 0;
    int sliced = staged && blow.style == DEATH_SLICES;
    int hero = !actor->kind;
    int body_height = staged ? vox_body_height(model) : COL_MAXH;
    int cut = sliced ? (body_height + 2) / 3 : 0;
    int articulated = staged && (vox_death_articulated(blow.style) ||
        (hero && blow.style == DEATH_COLLAPSE));
    int face = staged ? vox_death_face(blow.style, age, actor->face) : actor->face;
    /* Slabs slide apart along one axis. Paint the one farthest along
     * the viewing direction first, followed by the base and near slab. */
    int reverse = blow.dx * job.c + blow.dy * job.s < 0;
    int flames = staged && blow.style == DEATH_FLAME;
    if (flames) draw_flames(actor, ground, age, 0);
    for (int pass = 0; pass < (sliced ? 3 : 1); pass++) {
        int slab = pass == 1 ? 0 : ((pass == 0) == reverse ? 1 : 2);
        int lo = slab * cut;
        int hi = sliced && slab < 2 ? lo + cut : COL_MAXH;
        for (int ix = 0; ix < CELL; ix++) {
            int x = job.c >= 0 ? CELL - 1 - ix : ix;
            for (int iy = 0; iy < CELL; iy++) {
                int y = job.s >= 0 ? CELL - 1 - iy : iy;
                const vcol_t *col = vox_model_column(model, face, x, y);
                if (col->h <= lo) continue;
                int step = articulated ? 1 : hi - lo;
                for (int layer = lo; layer < hi && layer < col->h; layer += step) {
                    if (articulated && vox_is_air(col->c[layer])) continue;
                    int px = x, py = y, pz = layer;
                    if (staged) vox_death_pose(blow, age, body_height, hero, &px, &py, &pz);
                    pz += altitude;
                    int32_t rx = ((actor->x + px) * 65536) + 0x8000 - job.ex;
                    int32_t ry = ((actor->y + py) * 65536) + 0x8000 - job.ey;
                    int32_t t = sh2z_mul(rx, job.c) + sh2z_mul(ry, job.s);
                    int32_t u = sh2z_mul(ry, job.c) - sh2z_mul(rx, job.s);
                    if (t < job.t_near || t > job.t_far) continue;
                    int scale = (int)(inv_t[(t - job.t_near) >> INV_STEP] >> 4);
                    int width = ((scale << fine_x) + 4095) >> 12;
                    int rows = ((scale << fine_y) + 4095) >> 12;
                    int left = job.cols / 2 + (((u >> 8) * scale) >> (20 - fine_x)) - width / 2;
                    int right = left + width;
                    if (left < 0) left = 0;
                    if (right > job.cols) right = job.cols;
                    for (int z = layer; z < col->h && z < hi && z < layer + step; z++) {
                        if (vox_is_air(col->c[z])) continue;
                        int altitude = ground + pz + z - layer + 1;
                        if (altitude <= ground) continue;
                        unsigned material = staged ?
                            vox_death_material(blow.style, age, body_height, x, y, z, col->c[z]) : col->c[z];
                        int top = (job.horizon << fine_y) +
                                  (((job.eye_h - altitude) * scale) >> (12 - fine_y));
                        int bottom = top + rows;
                        if (top < 0) top = 0;
                        if (bottom > job.rows) bottom = job.rows;
                        for (int row = top; row < bottom; row++) {
                            uint8_t colour = material + (row == top ? 7 : 5);
                            uint8_t *at = pixels + row * effect_stride();
                            for (int sx = left; sx < right; sx++) {
                                if (fine_x) at[sx] = colour;
                                else ((pair_t *)at)[sx] = vox_wtab[colour];
                            }
                        }
                    }
                }
            }
        }
    }
    if (flames) draw_flames(actor, ground, age, 1);
    if (staged && blow.style == DEATH_SPARK) draw_lightning(actor, ground, body_height, age);
    if (staged && (blow.style == DEATH_ARROW_SHOT || (hero && blow.style == DEATH_DART))) {
        int length = blow.style == DEATH_DART ? 2 : 4;
        for (int i = 0; i < length; i++) {
            int x = CELL / 2 - blow.dx * (2 + i);
            int y = CELL / 2 - blow.dy * (2 + i);
            int z = body_height * 2 / 3;
            vox_death_pose(blow, age, body_height, hero, &x, &y, &z);
            if (z >= 0)
                draw_effect_voxel((actor->x + x) * 65536, (actor->y + y) * 65536,
                                  ground + altitude + z + 1, vox_stone_material + (i == length - 1 ? 7 : 5), 1);
        }
    }

    if (staged && hero &&
        ((blow.style == DEATH_DAGGER && age >= 12) ||
         (blow.style == DEATH_CRUSH && age >= 18)))
        draw_dropped_weapon(actor, ground, blow, age);
}

static void draw_staged_actor(void) {
    vox_creature_t actor;
    int enemy = death_pose_age >= 0 && death_pose_enemy;
    for (int i = 0; ; i++) {
        if (!vox_creature(i, &actor)) return;
        if (enemy ? actor.defeated : !actor.kind) break;
    }
    const vcol_t (*model)[CELL] = death_model(actor.kind, actor.face, death_pose_blow, death_pose_age);
    int cx = enemy ? (actor.x + CELL / 2) / CELL : vox_hero_cx;
    int cy = enemy ? (actor.y + CELL / 2) / CELL : vox_hero_cy;
    int ground = vox_height_at(cx, cy);
    draw_actor_pose(&actor, model, ground, arrival_altitude + (enemy ? actor.z : 0),
                    death_pose_blow, death_pose_age);
}

/* Set the lens: flat is 0 for full perspective to 256 for none, pull 0
 * close in to 256 pulled back. The eye is always as high as it is far
 * back, which keeps the hero on the same row and the ground as deep on
 * screen as it is wide. The tables follow, and are only worked out again
 * when the lens changes. */
static void lens(int flat, int pull, int res) {
    static int had_flat = -1, had_pull = -1, had_res = -1;
    if (flat == had_flat && pull == had_pull && res == had_res) return;
    had_flat = flat;
    had_pull = pull;
    had_res = res;

    int i = flat >> 4, f = flat & 15;
    int32_t focal = focal_step[i] + (i < 16 ? (focal_step[i + 1] - focal_step[i]) * f / 16 : 0);
    int32_t eye = focal + ((focal * PULL_BACK * pull) >> 16);
    int32_t horizon = TARGET_ROW - focal;      /* in coarse rows; a fine ray doubles it */
    int projection_changed = focal != job.focal;
    int depth_changed = projection_changed || eye != job.eye_h;
    int resolution_changed = res != job.res;
    job.res = res;
    job.cols = res == PERSP_RES_COARSE ? VIEW_W : 2 * VIEW_W;
    job.rows = res == PERSP_RES_FINE ? 2 * VIEW_H : VIEW_H;
    job.focal = focal;
    job.horizon = horizon;
    job.eye_h = eye;

    if (depth_changed) {
        /* Only depths between the first and last possible ray sample can
         * index these tables. Pulling closer shrinks that interval. */
        uint64_t eye_focal = (uint64_t)eye * focal;
        job.t_near = (int32_t)((eye_focal << 16) / (uint32_t)(VIEW_H - horizon));
        job.t_far = (int32_t)((eye_focal << 16) / (uint32_t)(0 - horizon));
        if (job.t_far - job.t_near > (int32_t)((INV_N - 2) << INV_STEP)) {
            job.t_far = job.t_near + (int32_t)((INV_N - 2) << INV_STEP);
        }

        unsigned last = (uint32_t)(job.t_far - job.t_near) >> INV_STEP;
        const uint32_t step = 1u << INV_STEP;
        const uint32_t divisor = (uint32_t)focal;
        uint32_t rise = (uint32_t)job.t_near / divisor;
        uint32_t remainder = (uint32_t)job.t_near - rise * divisor;
        uint32_t rise_step = step / divisor;
        uint32_t remainder_step = step - rise_step * divisor;
        uint32_t depth = (uint32_t)job.t_near >> 13;
        uint32_t numerator = divisor << 19;
        for (unsigned n = 0; n <= last; n++) {
            inv_t[n] = numerator / depth;
            rise_t[n] = rise;
            depth += step >> 13;

            /* Carry the remainder so this is exactly floor(t / focal)
             * without a second division for every depth sample. */
            rise += rise_step;
            remainder += remainder_step;
            if (remainder >= divisor) {
                rise++;
                remainder -= divisor;
            }
        }
    }
    /* A dolly changes the eye distance only. Rays per column and the
     * scanline projection stay fixed unless the focal length changes. */
    if (projection_changed || resolution_changed) {
        slopes(slope_t, job.cols, focal);
    }
    if (projection_changed) {
        for (int y = 0; y < 2 * VIEW_H; y++) {
            row_t[y] = (uint32_t)((((uint64_t)focal) << 31) / (uint32_t)(y - 2 * horizon));
        }
    }
}

/* Rays during play stop this many cells outside the room the hero is in.
 * In a passage the same border goes round all of the passage that has
 * been found, and in a dark room round the hero. */
#define ROOM_BORDER 2
/* A passage is drawn this many cells ahead of the hero the way the eye
 * looks, this many behind him and this many to either side, before the
 * border. With POLY it is polygons, and these are what their grid of
 * corners has room for: the picture shows about fourteen cells ahead of
 * him and five behind. Rays are too slow to be given that much of a level
 * that is half passages. HALL_POLY=0 leaves passages to the rays in a POLY
 * build. */
#ifndef HALL_POLY
#ifdef POLY
#define HALL_POLY 1
#else
#define HALL_POLY 0
#endif
#endif
#ifndef HALL_REACH
#define HALL_REACH 4
#endif
#define HALL_AHEAD  (HALL_POLY ? 9 : HALL_REACH)
#define HALL_BEHIND (HALL_POLY ? 3 : HALL_REACH)
#define HALL_ACROSS (HALL_POLY ? 11 : HALL_REACH)

static void set_camera(uint16_t *fb, int32_t x, int32_t y, sh2z_fx_t s, sh2z_fx_t c,
                       int pull, int flat, int res) {
    job.s = s;
    job.c = c;
    lens(flat, pull, res);
    /* Forward is (c, s) on the ground, right is (-s, c). The eye is as far
     * back as it is high. */
    job.ex = x - c * job.eye_h;
    job.ey = y - s * job.eye_h;
    job.fb = fb;
}

static void render_view(uint16_t *fb, int32_t x, int32_t y, sh2z_fx_t s, sh2z_fx_t c,
                        int pull, int flat, int res, int gameplay) {
    set_camera(fb, x, y, s, c, pull, flat, res);
    job.texture_depth = gameplay ? (job.eye_h + 5 * CELL) << 16 :
                        graveyard_active ? 48 << 16 : INT32_MAX;

    int lit_room = 0, hall = 0;
    job.view_left = job.view_top = 0;
    job.view_right = MAP_W;
    job.view_bottom = MAP_H;
#ifndef FULL_VIEW
    if (gameplay) {
        int room[4];
        if (rogue_room(room)) {
            lit_room = 1;
        } else {
            /* A passage, or a dark room. What of it has been found is
             * drawn so many cells ahead of the hero, behind him and to
             * either side. Forward is (c, s): the cells are counted along
             * whichever of the map's two ways that is nearer to. */
            int along_y = (s < 0 ? -s : s) >= (c < 0 ? -c : c), back = along_y ? s < 0 : c < 0;
            int lo = back ? HALL_AHEAD : HALL_BEHIND, hi = back ? HALL_BEHIND : HALL_AHEAD;
            int x_lo = along_y ? HALL_ACROSS : lo, x_hi = along_y ? HALL_ACROSS : hi;
            int y_lo = along_y ? lo : HALL_ACROSS, y_hi = along_y ? hi : HALL_ACROSS;
            int found[4] = { vox_hero_cx - x_lo, vox_hero_cy - y_lo, vox_hero_cx + x_hi, vox_hero_cy + y_hi };
            room[0] = room[2] = vox_hero_cx;
            room[1] = room[3] = vox_hero_cy;
#ifndef HALL_NEAR
            /* A dark room is all of that with polygons, which draw what
             * the hero remembers of it for next to nothing. The rays keep
             * to where he stands. */
            if (vox_passage(room) || HALL_POLY) {
                if (!vox_passage(room)) for (int k = 0; k < 4; k++) room[k] = found[k];
                if (room[0] < found[0]) room[0] = found[0];
                if (room[1] < found[1]) room[1] = found[1];
                if (room[2] > found[2]) room[2] = found[2];
                if (room[3] > found[3]) room[3] = found[3];
                hall = 1;
            }
#else
            (void)found;
#endif
        }
        if (room[0] - ROOM_BORDER > 0) job.view_left = room[0] - ROOM_BORDER;
        if (room[1] - ROOM_BORDER > 0) job.view_top = room[1] - ROOM_BORDER;
        if (room[2] + ROOM_BORDER + 1 < MAP_W) job.view_right = room[2] + ROOM_BORDER + 1;
        if (room[3] + ROOM_BORDER + 1 < MAP_H) job.view_bottom = room[3] + ROOM_BORDER + 1;
    }
#endif

#ifdef POLY
    /* The hero's lit room is drawn as polygons. Everything else, and a
     * room too large for them, is left to the rays. */
    if ((lit_room || (hall && HALL_POLY)) && !bestiary_active && !arrival_altitude && death_pose_age < 0 && poly_frame()) return;
#else
    (void)lit_room;
    (void)hall;
#endif
    MARS_SYS_COMM6 = SECONDARY_GO;
    columns(0);
    while (MARS_SYS_COMM6 == SECONDARY_GO);
    int show_pieces = !bestiary_active && !graveyard_active;
#ifdef RENDER_TEST
    if (test_hide_actors) show_pieces = 0;
#endif
    if (show_pieces) pieces();
    if (!graveyard_active && (arrival_altitude || death_pose_age >= 0)) draw_staged_actor();

    /* Two line offsets per aligned longword. The 112-row modes map
     * consecutive scanlines to the same source row. */
    quad_t *lines = (quad_t *)fb;
    unsigned stride = STRIDE / 2;
    uint32_t offsets = FB_PIXELS * 0x00010001u;
    if (job.rows > VIEW_H) {
        offsets += stride;
        stride *= 2;
    }
    uint32_t advance = stride * 0x00010001u;
    for (int k = 0; k < VIEW_H; k++, offsets += advance) lines[k] = offsets;
}

void persp_render(uint16_t *fb, int x, int y, uint16_t yaw, int pull, int flat, int res) {
    sh2z_fx_t s, c;
    sh2z_sincos(yaw, &s, &c);
    render_view(fb, x << 16, y << 16, s, c, pull, flat, res, 0);
}

void persp_render_gameplay(uint16_t *fb, int x, int y, uint16_t yaw, int pull, int flat, int res) {
    sh2z_fx_t s, c;
    sh2z_sincos(yaw, &s, &c);
    render_view(fb, x << 16, y << 16, s, c, pull, flat, res, 1);
}

enum { GRAVE_X = MAP_W / 2, GRAVE_Y = 12 };

static int graveyard_height(int x, int y) {
    int ridge_x = x - (GRAVE_X - 9);
    int ridge_y = y - 7;
    int ridge = 16 - ridge_x * ridge_x / 70 - ridge_y * ridge_y / 3;
    int shoulder_x = x - (GRAVE_X + 15);
    int shoulder_y = y - 13;
    int shoulder = 8 - shoulder_x * shoulder_x / 75 - shoulder_y * shoulder_y / 9;
    int height = ridge > shoulder ? ridge : shoulder;
    return height > 1 ? height : 1;
}

void persp_graveyard_begin(void) {
    enum { GRASS, MEADOW, RISE_NORTH, RISE_SOUTH, RISE_EAST, RISE_WEST,
           STONE, SLAB, NARROW, FAR_STONE, FAR_SLAB, FAR_NARROW,
           HERO_LEFT, HERO_STONE, HERO_RIGHT, MODELS };
    static uint8_t grass_tops[2][CELL * CELL];
    /* Straight sides, then one voxel inset per layer up each shoulder. */
    static const uint8_t half_width[] = { 6, 6, 6, 6, 5, 4, 3 };

    /* Reuse the creature model workspace between the death and score screen. */
    graveyard_active = 1;
    n_bumped = 0;
    memset(cells, 0, sizeof cells);
    memset(scratch.dungeon, 0, MODELS * sizeof scratch.dungeon[0]);
    for (int model = 0; model < MODELS; model++) {
        for (int x = 0; x < CELL; x++) for (int y = 0; y < CELL; y++) {
            vcol_t *col = &scratch.dungeon[model].col[x][y];
            unsigned grain = (x * 5 + y * 7 + x * y + model * 3) % 23;
            int moss_patch = (x - 2) * (x - 2) + (y - 4) * (y - 4) < 7;
            int turf = (model == MEADOW || model == RISE_SOUTH) && moss_patch ?
                       MT_GREEN : grain < 3 ? MT_DIRT : MT_DIRT2;
            int rise = (model == RISE_NORTH && y < 4) || (model == RISE_SOUTH && y >= 4) ||
                       (model == RISE_EAST && x >= 4) || (model == RISE_WEST && x < 4);
            col->h = 1 + rise;
            col->c[0] = col->c[1] = MAT(turf);
            if (model <= MEADOW) grass_tops[model][x * CELL + y] = col->c[0];
            if (model >= HERO_LEFT) {
                if (y != 4) continue;
                int across = (model - HERO_STONE) * CELL + x - CELL / 2;
                for (unsigned z = 0; z < sizeof half_width; z++) {
                    int edge = half_width[z];
                    if (across < -edge || across >= edge) break;
                    col->c[col->h++] = MAT(across == -edge || across == edge - 1 ?
                                          MT_STEEL : MT_STONE2);
                }
                continue;
            }
            if (model < STONE || y < 2 || y > 5) continue;

            int distant = model >= FAR_STONE;
            int shape = distant ? STONE + model - FAR_STONE : model;
            if (x >= 1 && x <= 6) col->c[col->h++] = MAT(MT_GROUT);
            if (y == 2 || y == 5) continue;
            int inset = shape == NARROW ? 3 : 2;
            if (x < inset || x >= CELL - inset) continue;
            int height = shape == SLAB ? 4 : shape == NARROW ? 6 : 7;
            if (x == inset || x == CELL - 1 - inset) height--;
            while (col->h < height)
                col->c[col->h++] = MAT(distant ? MT_PURPLE : grain < 7 ? MT_STONE : MT_STONE2);
        }
    }

    for (int y = 0; y < MAP_H; y++) {
        for (int x = 0; x < MAP_W; x++) {
            pcell_t *cell = &cells[y][x];
            int crest_x = x - (GRAVE_X - 10);
            int crest = 4 + crest_x * crest_x / 130;
            int far_x = x - (GRAVE_X + 12);
            int far_crest = 1 + far_x * far_x / 240;
            int far_hill = y < crest && y >= far_crest;
            if (y < crest && !far_hill) {
                cell->light = 1;
                continue;
            }

            int height = graveyard_height(x, y);
            if (far_hill) {
                height = 12 - far_x * far_x / 150;
                if (height < 2) height = 2;
            }
            int distance = abs(x - GRAVE_X) + abs(y - GRAVE_Y - 2) / 2;
            int light = 6 - distance / 2;
            if (light < 1) light = 1;
            if (far_hill) light = 0;
            unsigned scatter = (unsigned)(x + y * MAP_W) * 0x9e3779b9u;
            scatter ^= scatter >> 15;
            int model = scatter & 1 ? GRASS : MEADOW;
            if (abs(x - GRAVE_X) <= 1 && y == GRAVE_Y) {
                model = HERO_STONE + x - GRAVE_X;
                height = 4;
            } else if ((scatter >> 24) % 5 < 2 &&
                       (x != GRAVE_X || y < GRAVE_Y)) {
                int faint = far_hill || y < GRAVE_Y - 4 || distance > 8;
                model = (faint ? FAR_STONE : STONE) + (scatter >> 19) % 3;
            } else if (!far_hill && graveyard_height(x, y - 1) > height) {
                model = RISE_NORTH;
            } else if (!far_hill && graveyard_height(x, y + 1) > height) {
                model = RISE_SOUTH;
            } else if (!far_hill && graveyard_height(x + 1, y) > height) {
                model = RISE_EAST;
            } else if (!far_hill && graveyard_height(x - 1, y) > height) {
                model = RISE_WEST;
            }

            cell->m = &scratch.dungeon[model];
            cell->top = model <= MEADOW ? grass_tops[model] : NULL;
            cell->distant_top = model <= MEADOW ? MAT(MT_DIRT2) : 0;
            cell->flat = cell->ground = model <= MEADOW ? height + 1 : DETAIL;
            cell->lift = height;
            cell->plinth = MAT(MT_DIRT2);
            cell->light = model >= HERO_LEFT ? 7 : light;
        }
    }
}

/* Five flowers at the foot of the stone. Fractional voxel placement lets
 * the blossoms sit under the asterisks when the camera comes to rest. */
static void graveyard_flowers(int x, int y) {
    static const int16_t offsets[] = { -1690, -565, -104, 365, 1820 };
    static const uint8_t petals[] = { 0x36, 0x7f, 0x36 };
    int32_t world_y = y * 65536 + 16384;
    uint8_t *pixels = (uint8_t *)(job.fb + FB_PIXELS);
    for (unsigned i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
        int32_t rx = x * 65536 + offsets[i] * 256 - job.ex;
        int32_t ry = world_y - job.ey;
        int32_t depth = sh2z_mul(rx, job.c) + sh2z_mul(ry, job.s);
        if (depth < job.t_near || depth > job.t_far) continue;
        int scale = (int)(inv_t[(depth - job.t_near) >> INV_STEP] >> 4);
        if (scale < 6000) continue;
        int32_t side = sh2z_mul(ry, job.c) - sh2z_mul(rx, job.s);
        int sx = job.cols / 2 + (((side >> 8) * scale) >> 19);
        int sy = job.horizon + (((job.eye_h * 256 - 1408) * scale) >> 20);
        if (sx < 3 || sx + 3 >= job.cols || sy < 1 || sy + 5 >= job.rows) continue;
        uint8_t *center = pixels + sy * STRIDE + sx;
        if (scale < 19000) {
            *center = MAT(MT_PAPER) + 5;
            continue;
        }
        for (int row = 1; row <= 5; row++)
            center[row * STRIDE + (row >= 4 ? 1 : 0)] = MAT(MT_GREEN) + 7;
        for (int row = 0; row < 3; row++) {
            for (int col = 0; col < 7; col++) {
                if (petals[row] & (1u << col))
                    center[(row - 1) * STRIDE + col - 3] =
                        row == 1 && col == 3 ? MAT(MT_CAP) + 7 : MAT(MT_PAPER) + 6;
            }
        }
    }
}

void persp_graveyard(uint16_t *fb, int travel, int zoom) {
    sh2z_fx_t s, c;
    sh2z_sincos((uint16_t)(0xC000 + (256 - travel) * 0x0600 / 256), &s, &c);
    int x = GRAVE_X * CELL + CELL / 2;
    int y = GRAVE_Y * CELL + CELL / 2;
    int32_t aim_x = (x << 16) + (256 - travel) * 1792;
    int32_t aim_y = (y << 16) + (256 - travel) * 5120 - 3 * 65536 - zoom * 1184;
    int pull = 55 - zoom * 375 / 256;
    render_view(fb, aim_x, aim_y, s, c, pull, 0, PERSP_RES_WIDE, 0);
    graveyard_flowers(x, y);
}

void persp_bestiary(uint16_t *fb, int kind, uint16_t yaw, unsigned pose, int zoom,
                    death_blow_t blow, int age) {
    enum { CX = MAP_W / 2, CY = MAP_H / 2 };
    if (!bestiary_active) {
        bestiary_active = 1;
        n_bumped = 0;
#ifndef POLY
        memset(cells, 0, sizeof cells);
        for (int y = 0; y < MAP_H; y++) {
            for (int x = 0; x < MAP_W; x++) {
                int dx = abs(x - CX), dy = abs(y - CY);
                int distance = dx > dy ? dx : dy;
                /* The lunge can reach one tile south of the plinth. */
                if (distance > 1) distance--;
                cells[y][x].light = distance > RUN_MAX ? RUN_MAX : (distance ? distance : 1);
            }
        }
        for (int i = 0; i < 2; i++) {
            pcell_t *pc = &cells[CY + i][CX];
            pc->m = &scratch.book.stage[i];
            pc->flat = DETAIL;
            pc->light = 7;
        }
#endif
    }
#ifdef POLY
    memset(&scratch.book.stage[0], 0, sizeof scratch.book.stage[0]);
#else
    memset(scratch.book.stage, 0, 2 * sizeof scratch.book.stage[0]);
    for (int i = 0; i < 2; i++) {
        cells[CY + i][CX].creature_index = 0;
        cells[CY + i][CX].ground = DETAIL;
    }
#endif
    int bloody = !vox_death_elemental(blow.style) &&
                 (kind || blow.style <= DEATH_PIERCE || blow.style == DEATH_SLICES ||
                  vox_death_articulated(blow.style));
    int lunge = pose == 12 ? 1 : pose == 8 ? 3 : pose == 4 ? 2 : 0;
    for (int x = 0; x < CELL; x++) {
        for (int y = 0; y < CELL; y++) {
            vcol_t *base = &scratch.book.stage[0].col[x][y];
            int corner = (x == 0 || x == CELL - 1) && (y == 0 || y == CELL - 1);
            if (!corner) {
                base->h = 1;
                int dx = x - CELL / 2, dy = y - CELL / 2;
                base->c[0] = bloody && age >= 0 && dx * dx + dy * dy <= 1 + age / 4
                           && dx * dx + dy * dy <= 9 ? vox_blood_material : vox_stone_material;
            }
        }
    }
    int face = !kind && age >= -10 && !blow.dx ? 1 : 0;
    int release = kind ? vox_enemy_pose_ticks(blow.style) : vox_hero_death_ticks(blow.style);
    if (age >= release - 9 && age < release && blow.style == DEATH_CRUSH) {
        vcol_t *bubble = &scratch.book.stage[0].col[CELL / 2][CELL / 2];
        int height = age < release - 5 ? 1 : 2;
        while (height-- > 0) bubble->c[bubble->h++] = vox_blood_material;
    }
#ifndef POLY
    const vcol_t (*idle_model)[CELL] = kind ? ent_solid[monster_model(kind, pose)] : hero_dressed(pose);
    if (age < 0) {
        for (int x = 0; x < CELL; x++) {
            for (int y = 0; y < CELL; y++) {
                const vcol_t *src = vox_model_column(idle_model, face, x, y);
                if (!src->h) continue;
                int forward = y + lunge;
                vcol_t *dst = &scratch.book.stage[forward / CELL].col[x][forward % CELL];
                int tile = forward / CELL, row = forward % CELL;
                int base = dst->h;
                if (!base && forward >= CELL) dst->c[dst->h++] = VOX_AIR_GAP;
                mark_creature_column(&cells[CY + tile][CX], tile, x, row, base, dst->h);
                for (int z = 0; z < src->h && dst->h < COL_MAXH; z++)
                    dst->c[dst->h++] = src->c[z];
            }
        }
    }
#endif
    sh2z_fx_t s, c;
    sh2z_sincos(yaw, &s, &c);
    /* Pan the plinth into the right pane in camera space. Keep the
     * fractional voxel so its screen position stays fixed as we orbit. */
    /* Full screen leaves room to centre the taller wind-ups above
     * the plinth. Aim three voxels beyond it to lower it in frame. */
    int pan = zoom ? 0 : 12, ahead = zoom && age < 0 ? 3 : 0;
    int x = CX * CELL, y = CY * CELL;
    int32_t tx = ((x + CELL / 2) << 16) + s * pan + c * ahead;
    int32_t ty = ((y + CELL / 2) << 16) - c * pan + s * ahead;
    int pull = age >= 0 && vox_death_articulated(blow.style) ? -228 :
               zoom ? -273 : kind && blow.style != DEATH_SLICES ? -265 : -240;
    const vcol_t (*model)[CELL] = death_model(kind, face, blow, age);
    vox_preview_begin(kind, face, x, y, blow, model, age, scratch.book.debris);
#ifdef POLY
    set_camera(fb, tx, ty, s, c, pull, 0, PERSP_RES_FINE);
    prepare_debris(age >= release, -1);
    vox_creature_t preview = { .x = x, .y = y + lunge, .kind = kind, .face = face, .attack = pose };
    poly_bestiary(&scratch.book.stage[0], CX, CY, zoom, age < 0 ? &preview : 0);
#else
    render_view(fb, tx, ty, s, c, pull, 0, PERSP_RES_FINE, 0);
#endif
    if (age >= 0 && age < release) {
        vox_creature_t actor = { .x = x, .y = y, .kind = kind, .face = face };
        draw_actor_pose(&actor, model, 1, 0, blow, age);
    }
    if (age >= -8 && age < 0 &&
        (blow.style == DEATH_ARROW_SHOT || blow.style == DEATH_ARROW))
        persp_defeat_arrow(x + CELL / 2 - blow.dx * 9, y + CELL / 2 - blow.dy * 9,
                           x + CELL / 2, y + CELL / 2, (age + 9) * 32);
    if (age >= 0) pieces();
    vox_preview_end();
}

#ifdef ENCOUNTER
static void encounter_shot(int x, int y, int hero_y, int t, int solo, death_style_t style) {
    /* Stage the incoming projectile along the same axis as the recoil.
     * Reflected bolts and traps enter from outside the shot. */
    int bolt = vox_death_elemental(style);
    int from = solo ? y - 10 : y + 6;
    int distance = hero_y + 2 - from;
    int tip = from * 65536 + distance * (t - STRIKE_AT + 24) * 65536 / 24;
    int length = !bolt ? (style == DEATH_DART ? 2 : 5) : 6;
    for (int i = length - 1; i >= 0; i--) {
        unsigned colour = i ? vox_stone_material : vox_ice_material;
        int z = 7;
        if (style == DEATH_FLAME) colour = vox_flame_materials[2 - i / 2];
        if (style == DEATH_FROST) colour = vox_ice_material;
        if (style == DEATH_SPARK) {
            colour = vox_flame_materials[2];
            z += ((i + t) & 2) - 1;
        }
        int py = tip - i * 65536;
        shard_t shot;
        position_cube(&shot, (x + 4) * 65536, py, z * 16, colour, 0);
        draw_cube(&shot, 0, STRIDE);
        if (bolt && i < 3 && style != DEATH_SPARK) {
            shot.z += 16;
            draw_cube(&shot, 0, STRIDE);
        }
    }
}

/* The attacker faces +Y, the swordsman -Y. Keep the hero's final position
 * and facing for the particle simulation, including on skipped frames. */
void persp_encounter(uint16_t *fb, int t, uint16_t yaw, int pull, int kind, death_style_t style) {
    enum { CX = MAP_W / 2, CY = MAP_H / 2 };
    int x = CX * CELL, y = CY * CELL;
    int attack = t < 46 ? 0 : t < 78 ? 12 : t < 100 ? 8 : t < 122 ? 4 : 0;
    int reach = t < 46 ? 1 : t < 74 ? 0 : t < STRIKE_AT ? (t - 74) / 2 :
                t < 98 ? 5 : t < 114 ? 5 - (t - 98) / 4 : 1;
    int recoil = t < STRIKE_AT ? 0 : t < STRIKE_AT + 12 ? (t - STRIKE_AT) / 4 : 3;
    unsigned guard = t < 23 || t >= STRIKE_AT ? 0 : t < 31 ? VOX_RAISE :
                     t < 72 ? VOX_SHOW : VOX_LOWER;
    int trap = style == DEATH_ARROW_SHOT || style == DEATH_DART;
    int solo = !kind;
    int quiet = style == DEATH_COLLAPSE;
    int bolt = vox_death_elemental(style);
    if (solo) guard = 0;
    if (bolt) reach = 0;
    int hero_y = y + 13 + recoil;
    if (style == DEATH_ARROW_SHOT) hero_y = y + 7;
    else if (quiet || style == DEATH_SPARK || style == DEATH_FLAME) hero_y = y + 12;
    else if (style == DEATH_FROST || style == DEATH_FLATTEN) hero_y = y + 16;
    vox_creature_t actors[2] = {
        { .x = x, .y = y + reach, .kind = kind, .attack = attack },
        { .x = x, .y = hero_y, .face = 2, .attack = guard,
          .z = !solo && !bolt && style != DEATH_FLATTEN && t >= STRIKE_AT + 3 && t < STRIKE_AT + 13 }
    };
    bestiary_active = 1;
    n_bumped = 0;
    sh2z_fx_t s, c;
    sh2z_sincos(yaw, &s, &c);
    /* Follow the recoil, then frame the killer and the fallen gear together. */
    int track = t < TRACK_AT ? 0 : t < PORTRAIT_AT ?
                (t - TRACK_AT) * 256 / (PORTRAIT_AT - TRACK_AT) : 256;
    int eased = ((track * track >> 8) * (768 - 2 * track)) >> 8;
    int follow = t < STRIKE_AT ? 0 : t < BREAK_AT ?
                 (t - STRIKE_AT) * 256 / (BREAK_AT - STRIKE_AT) : 256;
    int centre = ((y + 12) << 16) + follow * 3 * 256 - eased * 2 * 256;
    if (solo) centre = ((y + 16) << 16) + follow * 4 * 256;
    set_camera(fb, ((x + 4) << 16) + c * 3, centre + s * 3, s, c, pull, 0, PERSP_RES_FINE);
    death_blow_t blow = { style, 0, 1 };
    int release = vox_hero_death_ticks(blow.style);
    int age = t < STRIKE_AT ? -1 : t < BREAK_AT ?
              (t - STRIKE_AT) * release / (BREAK_AT - STRIKE_AT) :
              t < BREAK_AT + 50 ? release + (t - BREAK_AT) / 5 :
              release + 10 + (t - BREAK_AT - 50) / 3;
    /* Use the same articulated finish as the Bestiary once contact
     * has been made. The shot keeps the hero nearest at that point. */
    int staged = age >= 0 && (vox_death_articulated(style) || style == DEATH_SLICES || quiet || trap);
    const vcol_t (*body)[CELL] = age < 0 ? hero_dressed(guard) : death_model(0, 2, blow, age);
    /* Stop at the last flight tick, before even the first landed
     * chunk can expire. Keep Bestiary and dungeon lifetimes unchanged. */
    if (age >= release)
        age = release + vox_settle_age(age - release);
    vox_preview_begin(0, 2, x, actors[1].y, blow, body, age, scratch.book.debris);
    /* The first 60% vanish at contact. The next 10% dissolve
     * during the orbit, leaving the last 30% on the stone. */
    int elapsed = t - (TRACK_AT + 16);
    if (elapsed < 0) elapsed = 0;
    if (elapsed > VOX_DISSOLVE_TICKS) elapsed = VOX_DISSOLVE_TICKS;
    prepare_debris(age >= release, elapsed);
    int pool = t < BREAK_AT ? 0 : t < TRACK_AT ? 1 + (t - BREAK_AT) * 5 / (TRACK_AT - BREAK_AT) : 6;
    int show_hero = !staged && age < release;
    poly_encounter(CX, CY, tops[M_FLOOR], actors + solo, !solo + show_hero, quiet ? 0 : pool);
    if (t >= STRIKE_AT - 24 && t < STRIKE_AT && (trap || bolt))
        encounter_shot(x, y, hero_y, t, solo, style);
    if (staged && age < release)
        draw_actor_pose(&actors[1], body, 1, actors[1].z, blow, age);
    if (age >= 0) pieces();
    vox_preview_end();
}
#endif

void persp_bestiary_end(void) {
    if (!bestiary_active) return;
    bestiary_active = 0;
    runs_ready = 0;
    persp_sync(1);
}
#endif
