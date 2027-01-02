#ifndef DEBRIS_H
#define DEBRIS_H

#include <stdint.h>

typedef struct { int x, top, bottom; } cube_point_t;

/* A spinning upright cube has vertical edges in this camera. Walk both
 * chains of the projected lid from left to right. The nearer chain also
 * gives the two visible walls and their bottom edges. */
static inline void cube_raster(uint8_t *fb, int stride, int rows, int lo, int hi,
                               const cube_point_t p[4], int left, int right,
                               unsigned material, unsigned turn) {
    static const uint16_t recip[] = {
        0,4096,2048,1365,1024,819,683,585,512,455,410,372,341,315,293,273,256,
        241,228,216,205,195,186,178,171,164,158,152,146,141,137,132,128
    };
    int far = left, near = left, x = p[left].x;
    int end = p[right].x < hi ? p[right].x : hi;
    int top = 0, seam = 0, foot = 0, dt = 0, ds = 0, df = 0;
    unsigned shade = 0;
    while (x < end) {
        while (p[far].x <= x) {
            int from = far;
            far = (far + 1) & 3;
            int w = p[far].x - p[from].x;
            if (w <= 0) continue;
            int inv = w <= 32 ? recip[w] : 4096 / w;
            dt = (p[far].top - p[from].top) * inv;
            top = p[from].top * 4096 + 2048 + dt / 2;
        }
        while (p[near].x <= x) {
            int from = near;
            near = (near + 3) & 3;
            int w = p[near].x - p[from].x;
            if (w <= 0) continue;
            int inv = w <= 32 ? recip[w] : 4096 / w;
            ds = (p[near].top - p[from].top) * inv;
            df = (p[near].bottom - p[from].bottom) * inv;
            seam = p[from].top * 4096 + 2048 + ds / 2;
            foot = p[from].bottom * 4096 + 2048 + df / 2;
            shade = material + (((near ^ turn) & 1) ? 3 : 5);
        }
        int stop = p[far].x < p[near].x ? p[far].x : p[near].x;
        if (stop > end) stop = end;
        for (; x < stop; x++, top += dt, seam += ds, foot += df) {
            if (x < lo) continue;
            int y = top >> 12, mid = seam >> 12, bottom = foot >> 12;
            if (y < 0) y = 0;
            if (bottom > rows) bottom = rows;
            if (y >= bottom) continue;
            if (mid > bottom) mid = bottom;
            uint8_t *at = fb + y * stride + x;
            for (; y < mid; y++, at += stride) *at = (uint8_t)(material + 7);
            for (; y < bottom; y++, at += stride) *at = (uint8_t)shade;
        }
    }
}
#endif
