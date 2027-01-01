/* cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined tools/test_poly_visibility.c -o /tmp/test_poly_visibility && /tmp/test_poly_visibility */
#include <assert.h>
#include "../sh_src/poly_visibility.h"

enum { WIDTH = 8 };

static poly_extent_t from_bits(unsigned bits) {
    uint8_t tiles[WIDTH];
    for (int x = 0; x < WIDTH; x++) tiles[x] = (bits >> x) & 1;
    return poly_extent(tiles, WIDTH);
}

static void check_rows(void) {
    for (unsigned a = 0; a < (1u << WIDTH); a++) {
        poly_extent_t row = from_bits(a);
        for (int x = 0; x < WIDTH; x++) {
            poly_extent_t with_actor = row, expected = from_bits(a | (1u << x));
            poly_include(&with_actor, x);
            assert(with_actor.begin == expected.begin && with_actor.end == expected.end);
        }
        for (unsigned b = 0; b < (1u << WIDTH); b++) {
            poly_extent_t corners = poly_corners(row, from_bits(b));
            int first = WIDTH, last = 0;
            for (int x = 0; x < WIDTH; x++) {
                if (!((a | b) & (1u << x))) continue;
                if (x < first) first = x;
                last = x + 1;
            }
            assert(corners.begin == first && corners.end == last);
        }
    }
}

/* Compare a whole-cell test with visiting each quarter along the side. */
static void check_edges(void) {
    for (int y = 0; y < 2; y++)
        for (int start = 0; start < WIDTH * 2; start++)
            for (int end = start; end < WIDTH * 2; end++)
                for (int x = start / 2; x <= end / 2; x++) {
                    unsigned expected = 0;
                    for (int q = start; q <= end; q++)
                        if (q / 2 == x) expected |= 1u << (y * 2 + q % 2);
                    assert(poly_edge_mask(x, start, end, y) == expected);
                }
}

int main(void) {
    check_rows();
    check_edges();
    return 0;
}
