#ifndef POLY_VISIBILITY_H
#define POLY_VISIBILITY_H

#include <stdint.h>

/* A row of cells occupies [begin, end). Empty rows have bounds
 * {width, 0} so either neighbour can supply the shared corners. */
typedef struct { int begin, end; } poly_extent_t;

static inline poly_extent_t poly_extent(const uint8_t *tiles, int width) {
    int begin = 0, end = width;
    while (begin < end && !tiles[begin]) begin++;
    while (end > begin && !tiles[end - 1]) end--;
    return (poly_extent_t){begin, begin == end ? 0 : end};
}

static inline void poly_include(poly_extent_t *row, int x) {
    if (x < row->begin) row->begin = x;
    if (x >= row->end) row->end = x + 1;
}

/* The right endpoint is inclusive when projecting corners. */
static inline poly_extent_t poly_corners(poly_extent_t above, poly_extent_t below) {
    if (below.begin < above.begin) above.begin = below.begin;
    if (below.end > above.end) above.end = below.end;
    return above;
}

/* Quarters in NW, NE, SW, SE bit order. A horizontal edge can start
 * or stop halfway across a cell. qx0 and qx1 are inclusive. */
static inline unsigned poly_edge_mask(int x, int qx0, int qx1, int qy) {
    unsigned mask = (qy & 1) ? 12 : 3;
    if (2 * x < qx0) mask &= 10;
    if (2 * x == qx1) mask &= 5;
    return mask;
}

#endif
