/* cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined tools/test_poly_span.c -o /tmp/test_poly_span && /tmp/test_poly_span */
#include <assert.h>
#include <string.h>
#include "../sh_src/poly_span.h"

int main(void) {
    _Alignas(4) uint8_t actual[FB_W + 8], expected[FB_W + 8];
    for (int left = 0; left < FB_W; left++) {
        for (int right = left + 1; right <= FB_W; right++) {
            unsigned pixel = 1 + (left * 7 + right) % 255;
            memset(actual, 0, sizeof actual);
            memset(expected, 0, sizeof expected);
            memset(expected + 4 + left, pixel, right - left);
            poly_solid_span(actual + 4, left, right, pixel * 0x0101u);
            assert(memcmp(expected, actual, sizeof actual) == 0);
        }
    }

    for (int x = SPLIT_MIN; x <= SPLIT_MAX; x += 2) {
        for (int a = 0; a <= 65535; a += 257) {
            for (int b = 0; b <= 65535; b += 257) {
                int next = poly_next_split(x, a, b);
                assert(next >= SPLIT_MIN && next <= SPLIT_MAX && !(next & 1));
                assert(next >= x - SPLIT_STEP && next <= x + SPLIT_STEP);
                assert(next == FB_W - poly_next_split(FB_W - x, b, a));
                assert(a > b ? next <= x : next >= x);
                if (a == b) assert(next == x);
            }
        }
    }
    for (int base = 0; base <= 6000; base += 1000) {
        int edge = base + SPLIT_PAIR_TICKS;
        assert(poly_next_split(160, base, edge - 1) == 160);
        assert(poly_next_split(160, edge - 1, base) == 160);
        assert(poly_next_split(160, base, edge) == 162);
        assert(poly_next_split(160, edge, base) == 158);
    }
    assert(poly_next_split(160, 0, 65535) == 176);
    assert(poly_next_split(160, 65535, 0) == 144);
    return 0;
}
