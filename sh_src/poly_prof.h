#ifndef POLY_PROF_H
#define POLY_PROF_H

#include <stdint.h>

/* Accumulated ticks for SNAP. Keep the order in tools/snapbench.py. */
enum {
    PROF_FLOOR, PROF_GROUND, PROF_LEDGE, PROF_WALL, PROF_TERRAIN, PROF_CREATURE,
    PROF_DRAW, PROF_FRAME, PROF_OTHER_CPU, PROF_CLEAR_WAIT, PROF_JOIN_WAIT, PROF_GAP,
    PROF_KINDS
};
extern uint32_t poly_prof[PROF_KINDS];

#endif
