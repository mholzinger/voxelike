#include "mars.h"
#include "text.h"
#include "string.h"
#include "text_font.h"

#define SOLID_TILES 96   /* second copy of the font, opaque background */

static uint16_t want[TEXT_H][TEXT_W];
static uint16_t shown[TEXT_H][TEXT_W];
static uint32_t used_rows, dirty_rows;

void text_begin(void) {
	dirty_rows |= used_rows;
	for(int y = 0; y < TEXT_H; y++)
		if(used_rows & (1u << y)) memset(want[y], 0, sizeof want[y]);
	used_rows = 0;
}

void text_put(int x, int y, const char *s, int len, uint16_t color, int solid) {
	if(y < 0 || y >= TEXT_H) return;
	used_rows |= 1u << y;
	dirty_rows |= 1u << y;
	for(int i = 0; s[i] && (len < 0 || i < len) && x + i < TEXT_W; i++) {
		int c = s[i] & 0x7F;
		if(c < 0x20 || c > 0x7E) c = '?';
		if(x + i >= 0)
			want[y][x + i] = (uint16_t)((c - 0x20 + (solid ? SOLID_TILES : 0)) | color);
	}
}

void text_tile(int x, int y, uint16_t tile) {
	if((unsigned)x >= TEXT_W || (unsigned)y >= TEXT_H) return;
	used_rows |= 1u << y;
	dirty_rows |= 1u << y;
	want[y][x] = tile;
}

void text_fill(int x, int y, int width, uint16_t color) {
	if((unsigned)y >= TEXT_H) return;
	int end = x + width;
	if(end > TEXT_W) end = TEXT_W;
	if(x < 0) x = 0;
	if(x >= end) return;
	used_rows |= 1u << y;
	dirty_rows |= 1u << y;
	for(; x < end; x++) want[y][x] = SOLID_TILES | color;
}

void text_box_outline(int x, int y, int width, int height) {
	enum { HFLIP = 0x0800, VFLIP = 0x1000 };
	int right = x + width - 1, bottom = y + height - 1;
	for(int col = x + 1; col < right; col++) {
		text_tile(col, y, TEXT_HUD | HUD_BOX_EDGE);
		text_tile(col, bottom, TEXT_HUD | HUD_BOX_EDGE | VFLIP);
	}
	for(int row = y + 1; row < bottom; row++) {
		text_tile(x, row, TEXT_HUD | HUD_BOX_SIDE);
		text_tile(right, row, TEXT_HUD | HUD_BOX_SIDE | HFLIP);
	}
	text_tile(x, y, TEXT_HUD | HUD_BOX_CORNER);
	text_tile(right, y, TEXT_HUD | HUD_BOX_CORNER | HFLIP);
	text_tile(x, bottom, TEXT_HUD | HUD_BOX_CORNER | VFLIP);
	text_tile(right, bottom, TEXT_HUD | HUD_BOX_CORNER | HFLIP | VFLIP);
}

void text_commit(void) {
	for(int y = 0; y < TEXT_H; y++) {
		if(!(dirty_rows & (1u << y))) continue;
		int at = -1;   /* column the 68K's write pointer sits on, this row */
		for(int x = 0; x < TEXT_W; x++) {
			if(want[y][x] == shown[y][x]) continue;
			if(at != x) HwMdSetOffset(((y << 6) | x) << 1);
			HwMdSetNTable(want[y][x]);
			shown[y][x] = want[y][x];
			at = x + 1;
		}
	}
	dirty_rows = 0;
}


/* Copy the visible glyphs before handing them from the MD text plane to
 * the 32X. A one-bit glyph has no background, even while its quad tilts. */
static uint8_t epitaph_tiles[TEXT_H][TEXT_W];
static uint8_t epitaph_first[TEXT_H], epitaph_limit[TEXT_H];

void text_capture_epitaph(void) {
	for(int y = 0; y < TEXT_H; y++) {
		int first = TEXT_W, limit = 0;
		for(int x = 0; x < TEXT_W; x++) {
			unsigned tile = shown[y][x] & 0x07ff;
			if(tile >= 96) tile = 0;
			if(tile) {
				if(first == TEXT_W) first = x;
				limit = x + 1;
			}
			epitaph_tiles[y][x] = tile | ((shown[y][x] & TEXT_YELLOW) ? 0x80 : 0);
		}
		epitaph_first[y] = first;
		epitaph_limit[y] = limit;
	}
}

void text_draw_epitaph(uint16_t *fb, int sine, int cosine, int zoom, int pan_x, int pan_y) {
	enum { W = TEXT_W * 8, H = TEXT_H * 8, HINGE = 166, PIXELS = 0x100 };
	volatile uint16_t *lines = fb;
	volatile uint32_t *blank = (volatile uint32_t *)(fb + PIXELS);
	for(int x = 0; x < W / 4; x++) blank[x] = 0x01010101;
	for(int y = 0; y < H; y++) lines[y] = PIXELS;

	int previous = -1;
	for(int y = 0; y < H; y++) {
		int tile_row = y / 8;
		int limit = epitaph_limit[tile_row];
		if(!limit) continue;
		const uint8_t *tiles = epitaph_tiles[tile_row];
		int dy = y - HINGE;
		int depth = 256 - ((dy * sine) >> 8);
		int scale = zoom * 256 / depth;
		int dest = HINGE + pan_y + ((dy * cosine * scale) >> 16);
		if((unsigned)dest >= H) continue;
		int start = ((W / 2 + pan_x) * 256) - W / 2 * scale;
		unsigned offset = PIXELS + (dest + 1) * (W / 2);
		volatile uint8_t *row = (volatile uint8_t *)(fb + offset);
		if(dest != previous) {
			volatile uint32_t *clear = (volatile uint32_t *)row;
			for(int x = 0; x < W / 4; x++) clear[x] = 0x01010101;
			lines[dest] = offset;
			previous = dest;
		}
		for(int x = epitaph_first[tile_row]; x < limit; x++) {
			unsigned tile = tiles[x];
			unsigned ink = text_glyphs[tile & 0x7f][y & 7];
			if(!ink) continue;
			int px = start + x * 8 * scale;
			for(int bit = 0; bit < 8; bit++, px += scale) {
				int at = px >> 8;
				if((ink & (0x80u >> bit)) && (unsigned)at < W)
					row[at] = tile & 0x80 ? 3 : 2;
			}
		}
	}
}
