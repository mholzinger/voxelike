#ifndef POLY_COLUMNS_H
#define POLY_COLUMNS_H

#include "voxel_world.h"

/* A stack runs from the high nibble (inclusive) to the low nibble
 * (exclusive). Eight slots cover even alternating voxels and gaps.
 * Zero terminates a short list. The baker uses the same representation. */
#if COL_MAXH > 15
#error "Column stack endpoints must fit in four bits"
#endif
typedef uint8_t poly_runs_t[(COL_MAXH + 1) / 2];

static inline void poly_column_runs(poly_runs_t runs, const vcol_t *col) {
    int n = 0;
    for (int z = 0; z < col->h;) {
        if (vox_is_air(col->c[z])) { z++; continue; }
        int low = z++;
        while (z < col->h && !vox_is_air(col->c[z])) z++;
        runs[n++] = (uint8_t)((low << 4) | z);
    }
    while (n < (COL_MAXH + 1) / 2) runs[n++] = 0;
}

/* Only stacks starting at the feet can hide the bottom of a neighbour.
 * Their high nibbles are both zero, so the bytes are already heights. */
static inline int poly_hidden(unsigned a, unsigned b) {
    return (a | b) < 16 ? (int)(a < b ? a : b) : 0;
}

/* Follow the same corners as vox_model_column(), rotating the walk
 * once per model. The two neighbours toward the eye are k+sx and k+sy. */
typedef struct { int start, sx, sy; } poly_walk_t;

static inline poly_walk_t poly_walk(int face, int step_x, int step_y) {
    int sx = CELL, sy = 1;
    switch (face) {
    case 1: sx = -1; sy = CELL; break;
    case 2: sx = -CELL; sy = -1; break;
    case 3: sx = 1; sy = -CELL; break;
    }
    sx *= step_x;
    sy *= step_y;
    int start = (sx < 0 ? -sx * (CELL - 1) : 0) + (sy < 0 ? -sy * (CELL - 1) : 0);
    return (poly_walk_t){start, sx, sy};
}

#endif
