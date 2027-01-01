#ifndef POLY_SPAN_H
#define POLY_SPAN_H

#include <stdint.h>

#define FB_W      320
/* The primary draws left of a column and the secondary right of it. The
 * frame is done when the slower is, so the column goes toward whichever
 * took longer over the last frame: a room is seldom the same on both
 * sides of the middle. */
#define SPLIT_MIN   64
#define SPLIT_MAX   (FB_W - 64)
#define SPLIT_STEP  16                     /* the most it moves in a frame */

/* A nonempty [left, right) on a longword-aligned row. Colour already
 * holds two identical palette indices. Never touch the next CPU's pixels. */
static inline void poly_solid_span(uint8_t *line, int left, int right, unsigned colour) {
    if (left & 1) line[left++] = (uint8_t)colour;
    if (right & 1) line[--right] = (uint8_t)colour;
    uint16_t *at = (uint16_t *)(void *)(line + left);
    int words = (right - left) >> 1;
    if (words >= 8) {
        typedef uint32_t __attribute__((may_alias)) pixels_t;
        if (left & 2) { *at++ = (uint16_t)colour; words--; }
        pixels_t *out = (pixels_t *)(void *)at;
        unsigned four = colour | (colour << 16);
        while (words >= 8) {
            out[0] = four; out[1] = four; out[2] = four; out[3] = four;
            out += 4;
            words -= 8;
        }
        at = (uint16_t *)(void *)out;
    }
    for (; words > 0; words--) *at++ = (uint16_t)colour;
}

/* Transfer a two-pixel word for each full interval of draw time
 * separating the CPUs. A fixed interval keeps the split responsive
 * in costly views and ignores small differences in light ones.
 * Signed division truncates toward zero on either side of the split. */
#define SPLIT_PAIR_TICKS 104
static inline int poly_next_split(int split, int mine, int its) {
    int move = 2 * ((its - mine) / SPLIT_PAIR_TICKS);
    if (move > SPLIT_STEP) move = SPLIT_STEP;
    if (move < -SPLIT_STEP) move = -SPLIT_STEP;
    split += move;
    if (split < SPLIT_MIN) return SPLIT_MIN;
    if (split > SPLIT_MAX) return SPLIT_MAX;
    return split;
}

#endif
