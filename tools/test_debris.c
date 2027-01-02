/* cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined tools/test_debris.c -o /tmp/test_debris && /tmp/test_debris */
#include <assert.h>
#include <string.h>
#include "../sh_src/debris.h"

enum { W = 320, H = 224, PITCH = 512 };
static uint8_t full[H][PITCH], bands[H][PITCH];

static void check(const cube_point_t model[4], int dx, int dy, int split, int turn) {
    cube_point_t p[4];
    int left = 0, right = 0;
    for (int i = 0; i < 4; i++) {
        p[i].x = model[i].x + dx;
        p[i].top = model[i].top + dy;
        p[i].bottom = model[i].bottom + dy;
        if (p[i].x < p[left].x) left = i;
        if (p[i].x > p[right].x) right = i;
    }
    memset(full, 0, sizeof full);
    memset(bands, 0, sizeof bands);
    cube_raster(&full[0][0], PITCH, H, 0, W, p, left, right, 16, turn);
    cube_raster(&bands[0][0], PITCH, H, 0, split, p, left, right, 16, turn);
    for (int y = 0; y < H; y++)
        for (int x = split; x < PITCH; x++) assert(!bands[y][x]);
    cube_raster(&bands[0][0], PITCH, H, split, W, p, left, right, 16, turn);
    assert(!memcmp(full, bands, sizeof full));
    for (int y = 0; y < H; y++)
        for (int x = W; x < PITCH; x++) assert(!full[y][x]);
}

int main(void) {
    const cube_point_t oblique[4] = { {0,6,14}, {6,0,8}, {12,6,14}, {6,12,20} };
    const cube_point_t front[4] = { {0,5,11}, {0,0,6}, {8,0,6}, {8,5,11} };
    const cube_point_t thin[4] = { {1,1,2}, {0,1,2}, {0,0,1}, {1,0,1} };
    const int splits[] = { 136, 160, 240 };
    for (int i = 0; i < 3; i++) {
        int split = splits[i];
        for (int dx = -13; dx <= 1; dx++) {
            check(oblique, split + dx, 18, split, 0);
            check(front, split + dx, -4, split, 1);
            check(thin, split + dx, H - 1, split, 0);
            check(oblique, W + dx, H - 12, split, 1);
            check(front, dx, -1, split, 0);
        }
    }
    check(oblique, 0, 0, 6, 0);
    assert(full[3][6] == 23 && full[10][2] == 19 && full[10][9] == 21);
    check(oblique, 0, 0, 6, 1);
    assert(full[3][6] == 23 && full[10][2] == 21 && full[10][9] == 19);
    check(front, 0, 0, 4, 0);
    assert(full[2][4] == 23 && full[7][4] == 19 && !full[11][4]);
}
