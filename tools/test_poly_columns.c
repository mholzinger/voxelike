/* make sh_src/baked3d.h
 * cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined tools/test_poly_columns.c -o /tmp/test_poly_columns && /tmp/test_poly_columns
 */
#include <assert.h>
#include <string.h>
#define POLY 2
#include "../sh_src/baked3d.h"

static void check_stacks(void) {
    for (unsigned bits = 0; bits < (1u << COL_MAXH); bits++) {
        vcol_t col = { .h = COL_MAXH };
        for (int z = 0; z < COL_MAXH; z++)
            col.c[z] = bits & (1u << z) ? 8 : (z & 1 ? VOX_AIR_GAP : 0);
        poly_runs_t runs;
        memset(runs, 0xff, sizeof runs);
        poly_column_runs(runs, &col);
        unsigned restored = 0, last = 0;
        for (unsigned i = 0; i < sizeof runs; i++) {
            if (!runs[i]) {
                for (; i < sizeof runs; i++) assert(runs[i] == 0);
                break;
            }
            unsigned low = runs[i] >> 4, end = runs[i] & 15;
            assert(low < end && end <= COL_MAXH && (!i || low > last));
            restored |= (1u << end) - (1u << low);
            last = end;
        }
        assert(bits == restored);
    }
}

static void check_model(const vcol_t model[CELL][CELL], const poly_runs_t *baked) {
    poly_runs_t runs[CELL * CELL];
    for (int x = 0; x < CELL; x++)
        for (int y = 0; y < CELL; y++)
            poly_column_runs(runs[x * CELL + y], &model[x][y]);
    if (baked) assert(memcmp(runs, baked, sizeof runs) == 0);
    for (int face = 0; face < 4; face++)
        for (int dx = -1; dx <= 1; dx += 2)
            for (int dy = -1; dy <= 1; dy += 2) {
                poly_walk_t walk = poly_walk(face, dx, dy);
                for (int i = 0; i < CELL; i++)
                    for (int j = 0; j < CELL; j++) {
                        int x = dx > 0 ? i : CELL - 1 - i;
                        int y = dy > 0 ? j : CELL - 1 - j;
                        int k = walk.start + i * walk.sx + j * walk.sy;
                        assert((unsigned)k < CELL * CELL);
                        assert(&model[k / CELL][k % CELL] == vox_model_column(model, face, x, y));
                        if (i == CELL - 1 || j == CELL - 1) continue;
                        const vcol_t *a = vox_model_column(model, face, x + dx, y);
                        const vcol_t *b = vox_model_column(model, face, x, y + dy);
                        int h = 0;
                        while (h < a->h && h < b->h && !vox_is_air(a->c[h]) && !vox_is_air(b->c[h])) h++;
                        assert(poly_hidden(runs[k + walk.sx][0], runs[k + walk.sy][0]) == h);
                    }
            }
}

/* A moving limb must still touch the body through voxel faces. */
static void check_attack(unsigned index) {
    unsigned char cells[CELL+2][CELL+2][COL_MAXH+2] = {0};
    int count = 0, reached = 0;
    for (int x = 0; x < CELL; x++)
        for (int y = 0; y < CELL; y++) {
            const vcol_t *col = &ent_solid[index][x][y];
            assert(col->h <= COL_MAXH - 1); /* leave room for the plinth */
            for (int z = 0; z < col->h; z++) {
                if (vox_is_air(col->c[z])) continue;
                cells[x+1][y+1][z+1] = count++ ? 1 : 2;
            }
        }
    assert(count > 0);
    int last;
    do {
        last = reached;
        reached = 0;
        for (int x = 1; x <= CELL; x++)
            for (int y = 1; y <= CELL; y++)
                for (int z = 1; z <= COL_MAXH; z++) {
                    if (cells[x][y][z] == 1 &&
                        (cells[x-1][y][z] == 2 || cells[x+1][y][z] == 2 ||
                         cells[x][y-1][z] == 2 || cells[x][y+1][z] == 2 ||
                         cells[x][y][z-1] == 2 || cells[x][y][z+1] == 2))
                        cells[x][y][z] = 2;
                    reached += cells[x][y][z] == 2;
                }
    } while (reached != last);
    assert(reached == count);
}

int main(void) {
    check_stacks();
    assert(sizeof attack_base == 27);
    for (unsigned kind = 1; kind <= 26; kind++) {
        unsigned base = attack_base[kind];
        assert(base >= 27 && base + 2 < sizeof ent_solid / sizeof ent_solid[0]);
        for (unsigned i = base; i < base + 3; i++) {
            check_attack(i);
            assert(memcmp(ent_solid[kind], ent_solid[i], sizeof ent_solid[i]));
            for (unsigned j = base; j < i; j++)
                assert(memcmp(ent_solid[j], ent_solid[i], sizeof ent_solid[i]));
        }
    }
    for (unsigned i = 0; i < sizeof ent_solid / sizeof ent_solid[0]; i++)
        check_model(ent_solid[i], ent_runs[i]);
    for (int i = 0; i < GEAR_COUNT; i++) check_model(gear_solid[i], NULL);
    return 0;
}
