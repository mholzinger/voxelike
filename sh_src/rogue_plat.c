#include "mars.h"
#include "voxel.h"
#include "text.h"
#include "minimap.h"
#include "sfx.h"
#include "persp.h"
#include "../port/plat.h"

/* The machine side of the Rogue port. Rogue runs as an ordinary blocking
 * program; every time it waits for a key, plat_getkey works out what kind
 * of answer it wants, puts the matching screen up and turns the pad into
 * the key. Rogue itself never learns it is not talking to a keyboard. */

extern void game_frame(void);
extern void game_blank(void);
extern void game_death(death_blow_t blow);
extern void game_graveyard(void);
#ifdef ENCOUNTER
extern void game_encounter(int attacker, death_style_t style);
#endif
extern void game_graveyard_fade(void);
extern void game_epitaph_exit(void);
extern volatile int game_restart_intro;
extern void game_stairs_depart(void);
extern void game_stairs_arrive(void);

int plat_screen_changed = 1;

static uint16_t defeated_count[26];

void plat_record_kill(int type) {
	unsigned index = (unsigned)(type - 'A');
	if(index < 26 && defeated_count[index] < UINT16_MAX) defeated_count[index]++;
}

/* The player's own turns take STEP frames on screen. Nothing happens
 * between them: IDLE_TURN is how many vblanks the world would wait before
 * taking a turn of its own, and 0 is never. It was 24 once, and a hero
 * standing still to think was killed where he stood. */
#define STEP          8
#define IDLE_TURN     0
int plat_step_frames = STEP;

#define DIR_MASK      (SEGA_CTRL_UP | SEGA_CTRL_DOWN | SEGA_CTRL_LEFT | SEGA_CTRL_RIGHT)
#define BUTTON_MASK   (SEGA_CTRL_A | SEGA_CTRL_B | SEGA_CTRL_C | SEGA_CTRL_START)
#define ESCAPE        27

/* Timings in vblanks. A fresh direction waits SETTLE before it is read, so
 * the two halves of a diagonal that land a frame apart count as one press. */
#define SETTLE        3
#define WALK_SETTLE   1
#define REPEAT_FIRST  16
#define REPEAT_NEXT   6
#ifdef BOT
#define MORE_WAIT     10
#define PAGE_WAIT     30    /* the test bot reads fast */
#else
#define MORE_WAIT     60    /* a --More-- in the dungeon moves on by itself */
#define PAGE_WAIT     0     /* a text page waits for the player */
#endif
#define MSG_HOLD      90    /* a message stays up at least this long */

/* The dungeon HUD keeps a one column margin; pages use the full width. */
#define HUD_X         1
#define HUD_W         (TEXT_W - 2)
#define MSG_ROW       1
#define STATUS_ROW    25

unsigned long plat_ticks(void) {
#if defined(RENDER_TEST)
	return RENDER_TEST;
#elif defined(BENCH)
	return BENCH;   /* the dungeon's seed: the same one every run */
#endif
	return MARS_SYS_COMM12;
}

/* --- pad ------------------------------------------------------------ */

typedef struct {
	uint16_t pressed;   /* buttons that went down this step */
	uint16_t dir;       /* direction that fired this step, with auto-repeat */
	uint16_t held;      /* settled movement direction, mapped to the dungeon */
	uint16_t tap;       /* one new movement press, mapped when it was sampled */
} input_t;

static uint16_t prev_pad = 0xFFFF;   /* nothing counts as newly pressed at first */

#ifdef PERSP
static void pad_turn_latch(void);
static uint16_t camera_dir(uint16_t dir);
#else
#define pad_turn_latch() ((void)0)
#define camera_dir(dir) (dir)
#endif

/* Observe movement on both sides of the render. Preserve a tap sampled
 * only once, and freeze a held direction's mapping for the whole press. */
static int dir_key(uint16_t dir);

static void sample_walk(input_t *in, uint16_t dir, uint32_t now) {
	static uint16_t previous;
	static uint32_t since;
	static int fired;

	if(dir != previous) {
		if(!dir && previous && !fired && dir_key(camera_dir(previous)))
			in->tap = camera_dir(previous);
#ifdef PERSP
		if((!previous && dir) || (!dir && camera_yaw_settled)) pad_turn_latch();
#endif
		previous = dir;
		since = now;
		fired = 0;
	} else if(!dir) {
#ifdef PERSP
		if(camera_yaw_settled) pad_turn_latch();
#endif
	}
	in->held = 0;
	if(dir && now - since >= WALK_SETTLE) {
		uint16_t mapped = camera_dir(dir);
		if(!fired && dir_key(mapped)) {
			in->tap = mapped;
			fired = 1;
		}
		in->held = mapped;
	}
}

static input_t poll(void (*frame)(void)) {
	static uint32_t dir_due, last_fire;
	static uint16_t last_dir;
	input_t in = { 0 };

	sample_walk(&in, MARS_SYS_COMM8 & DIR_MASK, MARS_SYS_COMM12);
	frame();

	uint32_t now = MARS_SYS_COMM12;
	uint16_t pad = MARS_SYS_COMM8;
	uint16_t dir = pad & DIR_MASK;
	in.pressed = pad & ~prev_pad;
	prev_pad = pad;
	sample_walk(&in, dir, now);

	if(in.pressed & DIR_MASK) dir_due = now + SETTLE;
	if(dir && (int32_t)(now - dir_due) >= 0) {
		/* the first repeat of a held direction waits longer than the rest */
		int repeating = (dir == last_dir && now - last_fire < REPEAT_FIRST + REPEAT_NEXT);
		dir_due = now + (repeating ? REPEAT_NEXT : REPEAT_FIRST);
		last_dir = dir;
		last_fire = now;
		in.dir = dir;
	}
	return in;
}

/* Wait for any press, or for `frames` vblanks if that is not 0. */
static void wait_any(void (*frame)(void), int frames) {
	uint32_t start = MARS_SYS_COMM12;
	for(;;) {
		if(poll(frame).pressed & (DIR_MASK | BUTTON_MASK)) return;
		if(frames && MARS_SYS_COMM12 - start >= (uint32_t)frames) return;
	}
}

#ifdef PERSP
/* Up maps to the nearest cardinal direction. At a new press, use the
 * visible angle even if the press interrupted an automatic swing. Keep
 * the previous direction at a tie and throughout a held press. */
static unsigned pad_turn;   /* in eighths, always even */

static void pad_turn_latch(void) {
	uint16_t north = (uint16_t)(game_input_yaw() - 0xC000);
	int off = (int16_t)(north - (pad_turn << 13));
	if(off < -0x2000 || off > 0x2000)
		pad_turn = (((uint16_t)(north + 0x2000) >> 14) & 3) * 2;
}

static uint16_t camera_dir(uint16_t dir) {
	static const uint16_t ring[8] = {
		SEGA_CTRL_UP, SEGA_CTRL_UP | SEGA_CTRL_RIGHT, SEGA_CTRL_RIGHT,
		SEGA_CTRL_DOWN | SEGA_CTRL_RIGHT, SEGA_CTRL_DOWN, SEGA_CTRL_DOWN | SEGA_CTRL_LEFT,
		SEGA_CTRL_LEFT, SEGA_CTRL_UP | SEGA_CTRL_LEFT,
	};
	unsigned turn = pad_turn;

	for(int i = 0; i < 8; i++) {
		if(ring[i] == dir) return ring[(i + turn) & 7];
	}
	return dir;
}
#endif

/* Rogue's vi keys for the pad's eight directions. */
static int dir_key(uint16_t dir) {
	switch(dir) {
	case SEGA_CTRL_UP:                     return 'k';
	case SEGA_CTRL_DOWN:                   return 'j';
	case SEGA_CTRL_LEFT:                   return 'h';
	case SEGA_CTRL_RIGHT:                  return 'l';
	case SEGA_CTRL_UP | SEGA_CTRL_LEFT:    return 'y';
	case SEGA_CTRL_UP | SEGA_CTRL_RIGHT:   return 'u';
	case SEGA_CTRL_DOWN | SEGA_CTRL_LEFT:  return 'b';
	case SEGA_CTRL_DOWN | SEGA_CTRL_RIGHT: return 'n';
	default:                               return 0;
	}
}

#if defined(PERSP) && !defined(BOT) && !defined(BENCH)
static uint16_t entry_dir;

int game_entry_direction(void) {
	uint16_t dir = MARS_SYS_COMM8 & DIR_MASK;
	if(!dir_key(dir)) return 0;
	pad_turn_latch();
	entry_dir = camera_dir(dir);
	return 1;
}
#endif

/* --- text ----------------------------------------------------------- */

/* Length of an 80 column row without its trailing blanks. */
static int row_len(const unsigned char *row, int cols) {
	while(cols > 0 && (row[cols - 1] & 0x7F) == ' ') cols--;
	return cols;
}

static int marker_at(const unsigned char *row, int len, const char *word) {
	for(int i = 0; i < len; i++) {
		int j = 0;
		while(word[j] && i + j < len && (row[i + j] & 0x7F) == word[j]) j++;
		if(!word[j]) return i;
	}
	return -1;
}

static int contains(const unsigned char *row, int len, const char *word) {
	return marker_at(row, len, word) >= 0;
}

static int wrap_count(const unsigned char *s, int len, int width) {
	if(len <= width) return len;
	int n = width;
	while(n > 0 && (s[n] & 0x7F) != ' ') n--;
	return n ? n : width;
}

static void box_line(int x, int y, int width, const char *line, int len) {
	text_fill(x + 1, y, width - 2, TEXT_HUD);
	text_put(x + 2, y, line, len, TEXT_HUD, 1);
}

void plat_name_player(char name[ROGUE_NAME_MAX + 1]) {
	enum { COLS = 8, ROWS = 5, LEFT = 2, TOP = 3, WIDTH = 36, HEIGHT = 21 };
	static const char keys[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 -'.";
	int x = 0, y = 0, length = 0, lower = 0;
	prev_pad = MARS_SYS_COMM8;
	for(;;) {
		text_begin();
		for(int row = TOP + 1; row < TOP + HEIGHT - 1; row++)
			text_fill(LEFT + 1, row, WIDTH - 2, TEXT_HUD);
		text_put(LEFT + 2, 5, "Name your adventurer", -1, TEXT_HUD, 1);
		text_put(LEFT + 2, 7, length ? name : "Rodney", -1, TEXT_HUD, 1);
		text_put(LEFT + 2, 9, "D-pad moves   _ is a space", -1, TEXT_HUD, 1);

		for(int row = 0; row < ROWS; row++) {
			for(int col = 0; col < COLS; col++) {
				char glyph = keys[row * COLS + col];
				if(lower && glyph >= 'A' && glyph <= 'Z') glyph += 'a' - 'A';
				if(glyph == ' ') glyph = '_';
				int at = LEFT + 3 + col * 4, line = 11 + row * 2;
				if(row == y && col == x)
					text_tile(at - 1, line, TEXT_HUD | HUD_CURSOR);
				text_put(at, line, &glyph, 1, TEXT_HUD, 1);
			}
		}
		text_put(LEFT + 2, 21, "A Add   B Erase   C Case", -1, TEXT_HUD, 1);
		text_put(LEFT + 2, 22, "START Begin", -1, TEXT_HUD, 1);
		text_box_outline(LEFT, TOP, WIDTH, HEIGHT);
		text_commit();

		for(;;) {
			input_t input = poll(game_blank);
			if(input.pressed & SEGA_CTRL_START) {
				while(length && name[length - 1] == ' ') name[--length] = 0;
				return;
			}
			if(input.pressed & SEGA_CTRL_C) {
				lower = !lower;
				break;
			}
			if((input.pressed & SEGA_CTRL_B) && length) {
				name[--length] = 0;
				break;
			}
			if((input.pressed & SEGA_CTRL_A) && length < ROGUE_NAME_MAX) {
				char glyph = keys[y * COLS + x];
				if(glyph == ' ' && !length) continue;
				if(lower && glyph >= 'A' && glyph <= 'Z') glyph += 'a' - 'A';
				name[length++] = glyph;
				name[length] = 0;
				break;
			}
			if(input.dir) {
				x = (x + COLS + !!(input.dir & SEGA_CTRL_RIGHT) -
				     !!(input.dir & SEGA_CTRL_LEFT)) % COLS;
				y = (y + ROWS + !!(input.dir & SEGA_CTRL_DOWN) -
				     !!(input.dir & SEGA_CTRL_UP)) % ROWS;
				break;
			}
		}
	}
}

static void box_footer(int x, int y, int width, const char *label) {
	int len = 0;
	while(label[len]) len++;
	text_fill(x + 1, y, width - 2, TEXT_HUD);
	text_tile(x + width - len - 4, y, TEXT_HUD | HUD_CURSOR);
	text_put(x + width - len - 2, y, label, len, TEXT_HUD, 1);
}

#define SNAP_TEXT_(x) #x
#define SNAP_TEXT(x)  SNAP_TEXT_(x)
#define RES_SHOWN     150   /* vblanks a new resolution's name stays up */

#if defined(PERSP) && !defined(STATS)
static int shown_res = -1;
static int resolution_label(void) {
	extern int cam_res;
	extern uint32_t cam_res_at;
	return cam_res_at && MARS_SYS_COMM12 - cam_res_at < RES_SHOWN ? cam_res : -1;
}
#endif

static char *put_number(char *p, const char *label, unsigned n) {
	char digits[10];
	int len = 0;

	while(*label) *p++ = *label++;
	do { digits[len++] = (char)('0' + n % 10); n /= 10; } while(n);
	while(len) *p++ = digits[--len];
	return p;
}

static char *put_stat(char *p, int value) {
	if(value < 0) *p++ = '-';
	return put_number(p, "", value < 0 ? 0u - (unsigned)value : (unsigned)value);
}

static void hud_stat(int x, int y, int icon, int value, int width) {
	char field[12];
	*put_stat(field, value) = 0;
	text_tile(x, y, TEXT_HUD | icon);
	text_put(x + 2, y, field, width, TEXT_HUD, 1);
}

static void hud_status(void) {
	enum { METER_TILES = 13 };
	static const char *const hunger[] = { "", "Hungry", "Weak", "Faint" };
	rogue_status_t stats;
	rogue_status(&stats);

	for(int x = HUD_X; x < HUD_X + HUD_W; x++)
		text_tile(x, STATUS_ROW - 1, TEXT_HUD | HUD_LIP);
	for(int r = STATUS_ROW; r <= STATUS_ROW + 1; r++) {
		text_fill(HUD_X, r, HUD_W, TEXT_HUD);
		text_tile(16, r, TEXT_HUD | HUD_RULE);
	}

	char field[24];
	char *end = put_stat(field, stats.hp);
	*end++ = '/';
	*put_stat(end, stats.hp_max) = 0;
	text_tile(2, STATUS_ROW, TEXT_HUD | HUD_HEART);
	text_put(4, STATUS_ROW, field, 12, TEXT_HUD, 1);
	int hp = stats.hp > stats.hp_max ? stats.hp_max : stats.hp;
	int filled = hp > 0 && stats.hp_max > 0 ? hp * METER_TILES * 8 / stats.hp_max : 0;
	if(hp > 0 && !filled) filled = 1;
	int bar = hp <= stats.hp_max / 4 ? HUD_BAR_LOW : HUD_BAR;
	for(int i = 0; i < METER_TILES; i++) {
		int pixels = filled - i * 8;
		pixels = pixels < 0 ? 0 : pixels > 8 ? 8 : pixels;
		text_tile(2 + i, STATUS_ROW + 1, TEXT_HUD | (bar + pixels));
	}

	hud_stat(17, STATUS_ROW, HUD_STAIRS, stats.depth, 3);
	hud_stat(22, STATUS_ROW, HUD_COIN, stats.gold, 7);
	if((unsigned)stats.hunger > 0 && (unsigned)stats.hunger < sizeof hunger / sizeof hunger[0]) {
		text_tile(31, STATUS_ROW, TEXT_HUD | HUD_WARNING);
		text_put(32, STATUS_ROW, hunger[stats.hunger], 7, TEXT_HUD, 1);
	}
	hud_stat(17, STATUS_ROW + 1, HUD_STRENGTH, stats.strength, 3);
	hud_stat(22, STATUS_ROW + 1, HUD_SHIELD, stats.armor, 3);
	end = put_stat(field, stats.rank);
	*end++ = '/';
	*put_stat(end, stats.experience) = 0;
	text_tile(27, STATUS_ROW + 1, TEXT_HUD | HUD_STAR);
	text_put(29, STATUS_ROW + 1, field, 10, TEXT_HUD, 1);
}

/* Rogue wipes its message line at the next key, and with the world taking
 * turns by itself that can be a moment later. The last message is kept
 * here so it stays readable for MSG_HOLD. */
static unsigned char held_msg[MAP_W];
static int held_len;
static uint32_t held_at;
static int hud_holding;   /* the HUD is showing a message Rogue has wiped */
typedef struct {
	int slot, command;
} pickup_t;

static pickup_t pickup, deferred_pickup;
static int pickup_closed, quick_item;

void plat_descend(void) {
	held_len = 0;
	hud_holding = 0;
	game_stairs_depart();
}

static int pack_suffix(const unsigned char *scr, int len) {
	if(len < 3 || (scr[len - 3] & 0x7F) != '(' || (scr[len - 1] & 0x7F) != ')')
		return 0;
	int letter = scr[len - 2] & 0x7F;
	return letter >= 'a' && letter <= 'z' ? letter : 0;
}

static int pack_prefix(const unsigned char *scr, int len) {
	if(len < 3) return 0;
	int letter = (scr[0] & 0x7F) | 0x20;
	return letter >= 'a' && letter <= 'z' && (scr[1] & 0x7F) == ')' &&
	       (scr[2] & 0x7F) == ' ';
}

static int direction_prompt(const unsigned char *scr, int len) {
	return contains(scr, len, "hich direction?") || contains(scr, len, "Direction:") ||
	       contains(scr, len, "direction:");
}

/* The message strip and status panel sit over the dungeon. */
static int compose_hud(void) {
	const unsigned char *scr = rogue_screen();
	int len = row_len(scr, MAP_W);
	int more_at = marker_at(scr, len, "--More--");
	int keys_at = marker_at(scr, len, "(* for list)");
	if(keys_at < 0) keys_at = marker_at(scr, len, "(* for all)");
	const char *action = more_at >= 0 ? "A  Continue" : 0;
	if(!action && rogue_cursor_row() == 0) {
		if(contains(scr, len, "eally quit?")) action = "A  Yes    C  No";
		else if(direction_prompt(scr, len)) action = "D-pad  Aim    B  Back";
	}
	if(more_at >= 0) len = row_len(scr, more_at);
	if(keys_at >= 0 && keys_at < len) len = row_len(scr, keys_at);

	hud_holding = 0;
	if(len > 0) {
		for(int i = 0; i < len; i++) held_msg[i] = scr[i];
		held_len = len;
		held_at = MARS_SYS_COMM12;
	} else if(held_len && MARS_SYS_COMM12 - held_at < MSG_HOLD) {
		scr = held_msg;
		len = held_len;
		hud_holding = 1;
	} else {
		held_len = 0;
	}

	pickup = (pickup_t){0};
	int slot = pack_suffix(scr, len);
	if(slot) {
		len = row_len(scr, len - 3);
#ifndef BOT
		if(!hud_holding && marker_at(scr, len, "You now have ") == 0 &&
		   (more_at >= 0 || (!action && rogue_cursor_row() != 0))) {
			pickup.command = rogue_pickup_command(slot);
			if(pickup_closed) {
				len = held_len = 0;
			} else if(pickup.command) {
				pickup.slot = slot;
				switch(pickup.command) {
				case 'e': action = "A  Close    C  Eat"; break;
				case 'q': action = "A  Close    C  Drink"; break;
				case 'r': action = "A  Close    C  Read"; break;
				case 'w': action = "A  Close    C  Wield"; break;
				case 'W': action = "A  Close    C  Wear"; break;
				case 'P': action = "A  Close    C  Put on"; break;
				case 'z': action = "A  Close    C  Zap"; break;
				}
			}
		}
#endif
	}
	if(pack_prefix(scr, len)) {
		scr += 3;
		len -= 3;
	}

	text_begin();
	int bottom = 0;
	if(len || action) {
		int y = MSG_ROW;
		/* Give a newly found scroll's title a line of its own. */
		int titled = marker_at(scr, len, " titled '");
		const int title_offset = sizeof(" titled ") - 1;
		if(titled > 0 && marker_at(scr, titled, "You now have ") == 0 &&
		   contains(scr, titled, " scroll") &&
		   titled <= HUD_W - 4 && len - titled - title_offset <= HUD_W - 4) {
			box_line(HUD_X, y++, HUD_W, (const char *)scr, titled);
			scr += titled + title_offset;
			len -= titled + title_offset;
		}
		while(len > 0) {
			int n = wrap_count(scr, len, HUD_W - 4);
			box_line(HUD_X, y++, HUD_W, (const char *)scr, n);
			scr += n;
			len -= n;
			while(len && (*scr & 0x7F) == ' ') { scr++; len--; }
		}
		if(action) box_footer(HUD_X, y++, HUD_W, action);
		text_box_outline(HUD_X, 0, HUD_W, y + 1);
		bottom = y;
	}
	/* The map has the corner a message would be boxed in. */
	if(!bottom) minimap_place();
	hud_status();
#ifdef PERSP
	{
		static const char *const res_name[] = { "160x112", "320x112", "320x224" };
#ifdef STATS
		extern int cam_res;
		/* A measuring build says how it is doing: frames a second, then
		 * the mean and worst FRT ticks to draw one (3000 is one vblank). */
		extern uint16_t perf_fps, perf_mean, perf_worst;
		char line[48], *p = line;
		p = put_number(p, "FPS ", perf_fps);
		p = put_number(p, " MEAN ", perf_mean);
		p = put_number(p, " WORST ", perf_worst);
		*p++ = ' ';
		for(const char *r = res_name[cam_res]; *r; ) *p++ = *r++;
		*p = 0;
		text_put(HUD_X, STATUS_ROW - 2, line, HUD_W, TEXT_YELLOW, 1);
#ifdef SNAP
		/* Every station timed: the table, to be photographed. The top
		 * line says which build it is of. */
		extern struct { uint16_t median, worst; } snap_result[];
		extern int snap_done;
		if(snap_done) {
			static const char build[] = "SNAP"
#ifdef POLY
				" POLY=" SNAP_TEXT(POLY)
#endif
#ifdef TERRAIN_ROM
				" TERRAIN_ROM"
#endif
#ifdef SNAP_TAG
				" " SNAP_TEXT(SNAP_TAG)
#endif
				;
			unsigned sum = 0, worst = 0;
			text_put(HUD_X, 1, build, HUD_W, TEXT_YELLOW, 1);
			text_put(HUD_X, 2, "STATION              MEDIAN  WORST", HUD_W, TEXT_YELLOW, 1);
			for(int i = 0; i <= snap_done; i++) {
				const char *name = i < snap_done ? rogue_snap_name(i) : "MEAN, WORST";
				unsigned median = i < snap_done ? snap_result[i].median : sum / (unsigned)snap_done;
				if(i < snap_done) {
					sum += median;
					if(snap_result[i].worst > worst) worst = snap_result[i].worst;
				}
				for(p = line; *name && p < line + 20; ) *p++ = *name++;
				while(p < line + 34) *p++ = ' ';
				unsigned n = median;
				for(char *q = line + 26; n; n /= 10) *q-- = (char)('0' + n % 10);
				n = i < snap_done ? snap_result[i].worst : worst;
				for(char *q = line + 33; n; n /= 10) *q-- = (char)('0' + n % 10);
				*p = 0;
				text_put(HUD_X, 3 + i, line, HUD_W, i < snap_done ? TEXT_WHITE : TEXT_YELLOW, 1);
			}
		}
#endif
#ifdef RENDER_TEST
		extern uint16_t test_hall_updates, test_hall_update_ticks;
		p = put_number(line, "HALL UPDATES ", test_hall_updates);
		p = put_number(p, " MEAN ", test_hall_update_ticks);
		*p = 0;
		text_put(HUD_X, STATUS_ROW - 7, line, HUD_W, TEXT_YELLOW, 1);
		extern struct { uint16_t count, full, terrain; } test_render_result[3];
		static const char *const room[] = { "ROOM ", "HALL ", "FIGHT " };
		text_put(HUD_X, STATUS_ROW - 6, "PAIRS   FULL   TERRAIN (TICKS)", HUD_W, TEXT_YELLOW, 1);
		for(int i = 0; i < 3; i++) {
			p = put_number(line, room[i], test_render_result[i].count);
			p = put_number(p, "    ", test_render_result[i].full);
			p = put_number(p, "    ", test_render_result[i].terrain);
			*p = 0;
			text_put(HUD_X, STATUS_ROW - 5 + i, line, HUD_W, TEXT_YELLOW, 1);
		}
#endif
#else
		/* The resolution names itself for a moment when it is changed. */
		shown_res = resolution_label();
		if(shown_res >= 0) {
			text_put(HUD_X, STATUS_ROW - 2, res_name[shown_res], HUD_W, TEXT_YELLOW, 1);
		}
#endif
	}
#endif
	return bottom;
}

static int row_lead(const unsigned char *row, int len) {
	int lead = 0;
	while(lead < len && (row[lead] & 0x7F) == ' ') lead++;
	return lead;
}

static int page_len(const unsigned char *row, int cols) {
	int len = row_len(row, cols);
	int marker = marker_at(row, len, "--Press space to continue--");
	if(marker < 0) marker = marker_at(row, len, "[Press return");
	if(marker < 0) marker = marker_at(row, len, "--More--");
	return marker < 0 ? len : row_len(row, marker);
}

static void end_text_page(int footer) {
	box_footer(HUD_X, footer, HUD_W, "A  Continue");
	text_box_outline(HUD_X, 1, HUD_W, footer + 1);
	text_commit();
	wait_any(game_blank, PAGE_WAIT);
}

/* Keep all rows of inventories and discovery pages. Wrap long entries
 * inside the frame and advance the page with a controller button. */
static void show_page(const unsigned char *cells, int lines, int cols) {
	int first = 0, last = lines, indent = cols;
	while(first < last && !page_len(cells + first * cols, cols)) first++;
	while(last > first && !page_len(cells + (last - 1) * cols, cols)) last--;
	for(int r = first; r < last; r++) {
		const unsigned char *row = cells + r * cols;
		int len = page_len(row, cols);
		int lead = row_lead(row, len);
		if(len && lead < indent) indent = lead;
	}

	text_begin();
	int y = 2;
	for(int r = first; r < last; r++) {
		const unsigned char *row = cells + r * cols;
		int len = page_len(row, cols);
		if(len) {
			row += indent;
			len -= indent;
		}
		int lead = row_lead(row, len);
		if(pack_prefix(row + lead, len - lead)) {
			row += lead + 3;
			len -= lead + 3;
		}
		int continuation = 0;
		do {
			if(y == 25) {
				end_text_page(y);
				text_begin();
				y = 2;
			}
			int n = wrap_count(row, len, HUD_W - 4 - continuation);
			text_fill(HUD_X + 1, y, HUD_W - 2, TEXT_HUD);
			text_put(HUD_X + 2 + continuation, y++, (const char *)row, n, TEXT_HUD, 1);
			continuation = 2;
			row += n;
			len -= n;
			while(len && (*row & 0x7F) == ' ') { row++; len--; }
		} while(len);
	}
	end_text_page(y);
}

/* --- lists ---------------------------------------------------------- */

/* A cursor list over the dungeon. line(i) names entry i. Returns the entry
 * chosen with A or C, or -1 when B backs out. */
static int choose(int n, const char *(*line)(int), int sel) {
	int first = 0, width = 0;

	for(int i = 0; i < n; i++) {
		const char *label = line(i);
		int len = 0;
		while(label[len]) len++;
		if(len > width) width = len;
	}
	width += 4;   /* borders, cursor and right margin */
	if(width < 25) width = 25;
	if(width > HUD_W) width = HUD_W;
	int x = TEXT_W - HUD_X - width;

	for(;;) {
		int message_end = compose_hud();
		int top = message_end ? message_end + 1 : 2;
		int visible = STATUS_ROW - top - 4;
		if(sel < first) first = sel;
		if(sel >= first + visible) first = sel - visible + 1;
		int count = n - first < visible ? n - first : visible;
		for(int i = 0; i < count; i++) {
			int row = top + 1 + i;
			text_fill(x + 1, row, width - 2, TEXT_HUD);
			if(first + i == sel) text_tile(x + 1, row, TEXT_HUD | HUD_CURSOR);
			text_put(x + 2, row, line(first + i), width - 3, TEXT_HUD, 1);
		}
		box_footer(x, top + count + 1, width, "A/C Select  B Back");
		text_box_outline(x, top, width, count + 3);
		text_commit();

		for(;;) {
			input_t in = poll(game_frame);
			if(in.pressed & (SEGA_CTRL_A | SEGA_CTRL_C)) { sfx(SFX_BLIP); return sel; }
			if(in.pressed & SEGA_CTRL_B) return -1;
			int delta = (in.dir & SEGA_CTRL_UP) ? -1 : (in.dir & SEGA_CTRL_DOWN) ? 1 : 0;
			if(!delta) continue;
			sfx(SFX_BLIP);
			int previous = sel;
			sel = (sel + n + delta) % n;
			if(sel < first || sel >= first + count) break;
			if(sel == previous) continue;
			text_fill(x + 1, top + 1 + previous - first, 1, TEXT_HUD);
			text_tile(x + 1, top + 1 + sel - first, TEXT_HUD | HUD_CURSOR);
			text_commit();
		}
	}
}

static const struct { const char *name; char key; } commands[] = {
	{ "Inventory",      'i' },
	{ "Eat",            'e' },
	{ "Quaff potion",   'q' },
	{ "Read scroll",    'r' },
	{ "Wield weapon",   'w' },
	{ "Wear armor",     'W' },
	{ "Take off armor", 'T' },
	{ "Put on ring",    'P' },
	{ "Remove ring",    'R' },
	{ "Zap wand",       'z' },
	{ "Throw",          't' },
	{ "Drop",           'd' },
	{ "Climb stairs",   '<' },
	{ "Discoveries",    'D' },
#ifdef PERSP
	{ "Options",         0 },
#endif
	{ "Quit",           'Q' },
};
#define N_COMMANDS ((int)(sizeof(commands) / sizeof(commands[0])))

static const char *command_line(int i) {
	return commands[i].name;
}

#ifdef PERSP
extern void game_bestiary_frame(int kind, uint16_t yaw, unsigned pose, int zoom, death_blow_t blow, int age);
extern void game_bestiary_end(void);
extern void game_bestiary_wait(void);

static int preview_kind, preview_dirty;
static uint16_t preview_yaw, preview_death_yaw;
static uint32_t preview_at, preview_attack, preview_death;
static int preview_finish, preview_step, preview_zoom;
static int preview_weapon, preview_armor, preview_equip;
typedef struct { const char *name; death_style_t style; } finish_t;
static const finish_t finishes[] = {
	{ "Mace", DEATH_CRUSH }, { "Sword", DEATH_CUT },
	{ "Two-handed sword", DEATH_SLICES }, { "Bow and arrow", DEATH_ARROW_SHOT },
	{ "Hand-thrown arrow", DEATH_ARROW }, { "Bow strike", DEATH_BOW_STRIKE },
	{ "Dagger", DEATH_DAGGER }, { "Dart", DEATH_DART },
	{ "Shuriken", DEATH_SHURIKEN }, { "Spear", DEATH_SPEAR },
};

static const finish_t player_deaths[] = {
	{ "Pummel", DEATH_CRUSH }, { "Split", DEATH_CUT },
	{ "Horizontal slices", DEATH_SLICES }, { "Dagger or fang", DEATH_DAGGER },
	{ "Spear or horn", DEATH_SPEAR }, { "Arrow hit", DEATH_ARROW_SHOT },
	{ "Claws", DEATH_CLAW },
	{ "Piercing hit", DEATH_PIERCE }, { "Life drain", DEATH_DRAIN },
	{ "Fire", DEATH_FLAME }, { "Ice", DEATH_FROST },
	{ "Lightning", DEATH_SPARK }, { "Collapse", DEATH_COLLAPSE },
};

static const finish_t *bestiary_finishes(void) {
	return preview_kind ? finishes : player_deaths;
}

static void bestiary_frame(void) {
	uint32_t now = MARS_SYS_COMM12;
	uint32_t elapsed = now - preview_at;
	/* Polygon previews can refresh twice as often. Pose and rotation
	 * timing still follow elapsed video ticks. */
#ifdef POLY
	const unsigned interval = 2;
#else
	const unsigned interval = 4;
#endif
	if(elapsed < interval && !preview_dirty) {
		game_bestiary_wait();
		return;
	}
	static const uint8_t poses[] = { 0, 12, 8, 4, 0 };
	unsigned pose = poses[preview_step];
	if(preview_attack) {
		uint32_t ticks = now - preview_attack;
		if(preview_equip && ticks < VOX_PRESENT_TICKS)
			pose = vox_presentation(VOX_PRESENT_TICKS - ticks);
		else if(!preview_equip && ticks / 5 < sizeof poses)
			pose = poses[ticks / 5];
		else preview_attack = 0;
	}
	death_blow_t blow = { DEATH_CLAW, 0, 0 };
	int age = -100;
	if(preview_death) {
		blow.style = bestiary_finishes()[preview_finish].style;
		blow.dx = ((uint16_t)(preview_death_yaw + 0x2000) & 0x4000) != 0;
		blow.dy = !blow.dx;
		age = (int)(now - preview_death) - 10;
		if(!preview_kind && age >= 0) age = vox_hero_death_age(age);
		int release = preview_kind ? vox_enemy_pose_ticks(blow.style) : vox_hero_death_ticks(blow.style);
		/* Give each loose voxel time to read at inspection scale. */
		if(preview_zoom && age > release) age = release + (age - release) / 2;
		if(age >= release + 40) {
			preview_death = 0;
			age = -100;
		}
	}
	if(!preview_death && !preview_step) preview_yaw += (uint16_t)(elapsed * 145);
	preview_at = now;
	preview_dirty = 0;
	uint16_t view_yaw = preview_yaw;
	if(age > 0 && (blow.style == DEATH_CUT || blow.style == DEATH_SLICES))
		view_yaw += (uint16_t)((age < 20 ? age : 20) * 0x1800 / 20);
	/* Only the preview may see the borrowed equipment. */
	int weapon = vox_hero_weapon, armor = vox_hero_armor;
	vox_hero_weapon = preview_weapon;
	vox_hero_armor = preview_armor;
	game_bestiary_frame(preview_kind, view_yaw, pose, preview_zoom, blow, age);
	vox_hero_weapon = weapon;
	vox_hero_armor = armor;
}

static void show_bestiary(void) {
	enum { LIST_W = 19, LIST_ROWS = 17 };
	uint8_t kinds[27] = { 0 };
	int count = 1;
	for(int i = 0; i < 26; i++) {
#ifndef BESTIARY_PREVIEW
		if(!defeated_count[i]) continue;
#endif
		kinds[count++] = (uint8_t)(i + 1);
	}
	preview_step = preview_zoom = 0;
	rogue_gear(&preview_armor, &preview_weapon);
	int sel = 0, first = 0;
	preview_kind = kinds[0];
	preview_yaw = 0xD000;
	preview_attack = preview_death = 0;
	preview_finish = -1;
	preview_at = MARS_SYS_COMM12;
	for(;;) {
		text_begin();
		if(preview_zoom) {
			text_put(2, 1, preview_kind ? rogue_monster_name(preview_kind) : "Player", -1, TEXT_HUD, 1);
			text_put(2, 26, "MODE List   Z Step   A Attack", -1, TEXT_HUD, 1);
		} else {
			box_line(HUD_X, 2, HUD_W, "Bestiary", -1);
			text_box_outline(HUD_X, 1, HUD_W, 3);
			if(sel < first) first = sel;
			if(sel >= first + LIST_ROWS) first = sel - LIST_ROWS + 1;
			int shown = count - first < LIST_ROWS ? count - first : LIST_ROWS;
			for(int i = 0; i < shown; i++) {
				int kind = kinds[first + i];
				text_fill(HUD_X + 1, i + 5, LIST_W - 2, TEXT_HUD);
				if(first + i == sel) text_tile(HUD_X + 1, i + 5, TEXT_HUD | HUD_CURSOR);
				text_put(HUD_X + 2, i + 5, kind ? rogue_monster_name(kind) : "Player",
				         LIST_W - 3, TEXT_HUD, 1);
			}
			text_box_outline(HUD_X, 4, LIST_W, shown + 2);
			if(preview_kind) {
				char tally[20];
				*put_number(tally, "Defeated  ", defeated_count[preview_kind - 1]) = 0;
				box_line(21, 22, 18, tally, -1);
				text_box_outline(21, 21, 18, 3);
			} else {
				static const char *const weapons[] = { "Bare hands", "Mace", "Sword", "Bow", "Arrow",
					"Dagger", "Two-hand sword", "Dart", "Shuriken", "Spear" };
				static const char *const armors[] = { "No armor", "Leather", "Ring mail", "Studded", "Scale",
					"Chain", "Splint", "Banded", "Plate" };
				box_line(21, 21, 18, weapons[preview_weapon + 1], -1);
				box_line(21, 22, 18, armors[preview_armor + 1], -1);
			}
			box_line(HUD_X, 25, HUD_W, preview_kind ? "L/R Turn  Z Step  MODE Zoom" :
			         "X Gear  Y Armor  Z Step  MODE Zoom", -1);
			box_line(21, 20, 18, preview_finish < 0 ? "Death previews" : bestiary_finishes()[preview_finish].name, -1);
			box_footer(HUD_X, 26, HUD_W, "A Attack  C Next death  B Back");
			text_box_outline(HUD_X, 24, HUD_W, 4);
		}
		text_commit();
		preview_dirty = 1;
		for(;;) {
			input_t in = poll(bestiary_frame);
			if(in.pressed & SEGA_CTRL_B) {
				game_bestiary_end();
				return;
			}
			if(in.pressed & SEGA_CTRL_MODE) {
				preview_zoom ^= 1;
				preview_death = 0;
				break;
			}
			if(in.pressed & SEGA_CTRL_Z) {
				preview_attack = preview_death = 0;
				preview_step = (preview_step + 1) % 4;
				preview_dirty = 1;
			}
			if(!preview_kind && (in.pressed & (SEGA_CTRL_X | SEGA_CTRL_Y))) {
				if(in.pressed & SEGA_CTRL_X) preview_weapon = (preview_weapon + 2) % 10 - 1;
				if(in.pressed & SEGA_CTRL_Y) preview_armor = (preview_armor + 2) % 9 - 1;
				preview_step = preview_death = 0;
				preview_equip = (in.pressed & SEGA_CTRL_X) && preview_weapon >= 0;
				if(preview_equip) preview_yaw = 0xD000;
				preview_attack = MARS_SYS_COMM12;
				break;
			}
			if(in.pressed & SEGA_CTRL_A) {
				preview_equip = 0;
				preview_step = preview_death = 0;
				preview_attack = MARS_SYS_COMM12;
			}
			if(in.pressed & (SEGA_CTRL_C | SEGA_CTRL_START)) {
				if(in.pressed & SEGA_CTRL_C) {
					int total = preview_kind ? sizeof finishes / sizeof finishes[0] :
					                              sizeof player_deaths / sizeof player_deaths[0];
					preview_finish = (preview_finish + 1) % total;
				} else if(preview_finish < 0) preview_finish = 0;
				preview_step = preview_attack = 0;
				preview_death_yaw = preview_yaw;
				preview_death = MARS_SYS_COMM12;
				break;
			}
			if(in.dir & SEGA_CTRL_LEFT) { preview_yaw -= 0x1400; preview_dirty = 1; }
			if(in.dir & SEGA_CTRL_RIGHT) { preview_yaw += 0x1400; preview_dirty = 1; }
			int step = (in.dir & SEGA_CTRL_UP) ? -1 : (in.dir & SEGA_CTRL_DOWN) ? 1 : 0;
			if(step && count > 1) {
				sel = (sel + count + step) % count;
				preview_kind = kinds[sel];
				preview_step = 0;
				preview_finish = -1;
				preview_attack = preview_death = 0;
				break;
			}
		}
	}
}

static const char *option_line(int i) {
	if(i == 0) return "Bestiary";
	return game_camera_fixed() ? "Camera  Fixed angle" : "Camera  Free orbit";
}

static void show_options(void) {
	int sel = 0;
	while((sel = choose(2, option_line, sel)) >= 0) {
		if(sel == 0) show_bestiary();
		else game_toggle_camera();
	}
}
#endif

#define MAX_PACK 23   /* Rogue's MAXPACK */
static char pack_text[MAX_PACK][TEXT_W];
static char pack_key[MAX_PACK];

static const char *pack_line(int i) {
	return pack_text[i];
}

/* Answer "which object do you want to ...?" by picking from the pack. */
static int pick_item(void) {
	int n = 0;
	while(n < MAX_PACK && (pack_key[n] = (char)rogue_pack(n, pack_text[n], HUD_W - 3)) != 0) n++;
	if(quick_item) {
		int letter = quick_item;
		quick_item = 0;
		for(int i = 0; i < n; i++)
			if(pack_key[i] == letter) return letter;
	}
	if(n == 0) return ESCAPE;

	int sel = choose(n, pack_line, 0);
	return sel < 0 ? ESCAPE : pack_key[sel];
}

/* --- what Rogue is waiting for -------------------------------------- */

/* Rogue asks some things that a keyboard answers with one key. Each is a
 * short list here: the words of the question that give it away, and for
 * every line the key it stands for. A question that is not here gets A for
 * yes, C for no and B to back out, which is all most of them want. */
typedef struct {
	const char *asks;
	int n;
	const char *name[8];
	const char *keys;
} ask_t;

static const ask_t asks[] = {
	{ "(* for all)", 5,
	  { "Everything", "Potions", "Scrolls", "Rings", "Wands and staffs" }, "*!?=/" },
	{ "hand or right hand", 2, { "Left hand", "Right hand" }, "lr" },
	{ "left or right ring", 2, { "Left hand", "Right hand" }, "lr" },
};
#define N_ASKS ((int)(sizeof(asks) / sizeof(asks[0])))

/* A name for something whose use told the player a little: Rogue reads it
 * a letter at a time, so the one picked waits here to be handed over. */
static const char *const guesses[] = {
	"good", "bad", "nothing", "healing", "sight", "sleep", "move", "odd",
};
#define N_GUESSES ((int)(sizeof(guesses) / sizeof(guesses[0])))
static const char *typing;

static const ask_t *asking;
static const char *ask_line(int i) {
	return asking->name[i];
}
static const char *guess_line(int i) {
	return guesses[i];
}

/* Rogue left the cursor on the message line: it wants an answer to
 * whatever it just asked there. */
static int prompt_key(void) {
	const unsigned char *scr = rogue_screen();
	int len = row_len(scr, MAP_W);

	/* An identify scroll for one kind of thing keeps asking until it gets
	 * that kind. With none in the pack the only way out is Rogue's own
	 * list, which notices there is nothing to choose and lets go. */
	static int refused;

	if(typing) {
		int key = *typing++;
		if(key) return key;
		typing = 0;
		return '\n';
	}
	if(contains(scr, len, "--More--")) {
		if(contains(scr, len, "must identify")) refused = 1;
		if(pickup.slot) {
			/* Finish the turn before issuing Read as the next command. */
			for(;;) {
				input_t in = poll(game_frame);
				if(in.pressed & SEGA_CTRL_C) deferred_pickup = pickup;
				if(in.pressed & (DIR_MASK | BUTTON_MASK)) break;
			}
			held_len = 0;
		} else {
			wait_any(game_frame, MORE_WAIT);
		}
		return ' ';
	}
	if(refused && contains(scr, len, "for list")) {
		refused = 0;
		return '*';
	}
#ifdef BOT
	for(int i = 0; i < STEP; i++) poll(game_frame);
	return rogue_bot_answer();
#endif
	if(contains(scr, len, "for list")) return pick_item();
	for(int i = 0; i < N_ASKS; i++) {
		if(!contains(scr, len, asks[i].asks)) continue;
		asking = &asks[i];
		int sel = choose(asking->n, ask_line, 0);
		return sel < 0 ? ESCAPE : asking->keys[sel];
	}
	if(contains(scr, len, "call it")) {
		int sel = choose(N_GUESSES, guess_line, 0);
		if(sel < 0) return ESCAPE;
		typing = guesses[sel] + 1;
		return guesses[sel][0];
	}

	int aim = direction_prompt(scr, len);
	for(;;) {
		input_t in = poll(game_frame);
		if(aim && in.dir) {
			int key = dir_key(camera_dir(in.dir));
			if(key) return key;
		}
		if(!aim && (in.pressed & SEGA_CTRL_A)) return 'y';
		if(!aim && (in.pressed & SEGA_CTRL_C)) return 'n';
		if(in.pressed & (SEGA_CTRL_B | SEGA_CTRL_START)) return ESCAPE;
	}
}

static uint16_t step_dir;        /* the last key was a step this way... */
static int step_cx, step_cy;     /* ...from this cell */

/* The hero is about to step one cell. If a monster is in the way the step
 * is a blow, and the hero jabs at it. */
static int step_key(uint16_t dir) {
	int dx = ((dir & SEGA_CTRL_RIGHT) != 0) - ((dir & SEGA_CTRL_LEFT) != 0);
	int dy = ((dir & SEGA_CTRL_DOWN) != 0) - ((dir & SEGA_CTRL_UP) != 0);

	step_dir = dir;
	step_cx = vox_hero_cx;
	step_cy = vox_hero_cy;
	if(rogue_who(vox_hero_cx + dx, vox_hero_cy + dy)) {
		vox_hero_lunge(dx, dy);
		step_dir = 0;
	} else {
		vox_hero_turn(dx, dy);
	}
	return dir_key(dir);
}

static int command_key(void) {
	static uint16_t blocked;   /* held direction that goes nowhere */
	uint32_t idle_since = MARS_SYS_COMM12;
	(void)idle_since;          /* unused when IDLE_TURN is 0 */

	rogue_idle(0);
	quick_item = 0;
	plat_step_frames = STEP;
#ifdef BOT
	int key = rogue_bot_key();
	if(key) {
		static const char keys[] = "hjklyubn";
		static const int8_t kdx[] = { -1, 0, 0, 1, -1, 1, -1, 1 };
		static const int8_t kdy[] = { 0, 1, -1, 0, -1, -1, 1, 1 };

		for(int i = 0; i < STEP || vox_hero_busy; i++) poll(game_frame);
		for(int i = 0; i < 8; i++) {
			if(keys[i] == key && rogue_who(vox_hero_cx + kdx[i], vox_hero_cy + kdy[i]))
				vox_hero_lunge(kdx[i], kdy[i]);
		}
		return key;
	}
#ifdef RENDER_TEST
	poll(game_frame);
	return '.';
#endif
#endif
#if defined(PERSP) && (defined(BESTIARY_PREVIEW) || defined(ENCOUNTER_DEMO))
	static int opened;
	if(!opened) {
		opened = 1;
#ifdef ENCOUNTER_DEMO
		game_encounter(-1, DEATH_CLAW);
		prev_pad = MARS_SYS_COMM8;  /* B exits without also searching. */
#else
		show_bestiary();
#endif
		compose_hud();
		text_commit();
		idle_since = MARS_SYS_COMM12;
	}
#endif
	uint16_t pending = 0;
#if defined(PERSP) && !defined(BOT) && !defined(BENCH)
	pending = entry_dir;
	entry_dir = 0;
#endif
	for(;;) {
		input_t in = poll(game_frame);   /* which also takes in Rogue's screen */
#if defined(PERSP) && defined(GRAVEYARD_CAPTURE)
		if(in.pressed & SEGA_CTRL_Z) game_graveyard();
#endif
		if(in.tap) pending = in.tap;

		if(deferred_pickup.slot && !vox_hero_busy) {
			quick_item = deferred_pickup.slot;
			int key = deferred_pickup.command;
			deferred_pickup = (pickup_t){0};
			return key;
		}

		if(pickup.slot && (in.pressed & (SEGA_CTRL_A | SEGA_CTRL_C))) {
			if(in.pressed & SEGA_CTRL_C) {
				quick_item = pickup.slot;
				held_len = 0;
				return pickup.command;
			}
			pickup_closed = 1;
			pending = 0;
			compose_hud();
			text_commit();
			continue;
		}

		/* A step that left the hero where he was cost no turn. Trying it
		 * again every frame would stop the clock; wait for the world to
		 * move on, or for the player to try something else. */
		if(step_dir) {
			blocked = (step_cx == vox_hero_cx && step_cy == vox_hero_cy) ? step_dir : 0;
			step_dir = 0;
		}
		if(in.held != blocked) blocked = 0;

		/* Keep one tap during a hop or jab. Held directions continue
		 * walking once the current animation finishes. */
		if(!vox_hero_busy) {
			uint16_t dir = pending ? pending : in.held;
			pending = 0;
			if(dir != blocked && dir_key(dir)) return step_key(dir);
		}
		int refresh = hud_holding && MARS_SYS_COMM12 - held_at >= MSG_HOLD;
#if defined(PERSP) && !defined(STATS)
		/* A camera change can happen without taking a turn. */
		if(shown_res != resolution_label()) refresh = 1;
#endif
		if(refresh) {
			compose_hud();
			text_commit();
		}
		/* Nothing from the player: the world takes a turn anyway. By the
		 * clock, not by frames, which the two views draw at different rates. */
		if(vox_hero_busy) idle_since = MARS_SYS_COMM12;
#ifdef BENCH
		idle_since = MARS_SYS_COMM12;
#endif
#if defined(STATS) && defined(PERSP)
		/* Refresh the readout even when Rogue's screen hasn't changed. */
		static uint32_t told;
		uint32_t now = MARS_SYS_COMM12;
		if(now - told >= 60) {
			told = now;
			compose_hud();
			text_commit();
		}
#endif
#if IDLE_TURN
		if(MARS_SYS_COMM12 - idle_since >= IDLE_TURN) {
			rogue_idle(1);
			plat_step_frames = IDLE_TURN;
			return '.';
		}
#endif
		if(in.pressed & SEGA_CTRL_B) return 's';      /* search */
		if(in.pressed & SEGA_CTRL_C) return '.';      /* rest a turn */
		if(in.pressed & SEGA_CTRL_START) {
			/* on stairs: go down. anywhere else: pick up. */
			return (rogue_under(vox_hero_cx, vox_hero_cy) == '%') ? '>' : ',';
		}
		if(in.pressed & SEGA_CTRL_A) {
			pending = 0;
			int sel = choose(N_COMMANDS, command_line, 0);
#ifdef PERSP
			while(sel >= 0 && commands[sel].key == 0) {
				show_options();
				sel = choose(N_COMMANDS, command_line, sel);
			}
#endif
			if(sel >= 0) return commands[sel].key;
			compose_hud();
			text_commit();
			idle_since = MARS_SYS_COMM12;
		}
	}
}

/* Hear it when the player has more gold, more things or more rank than at
 * the last key, or stands on a new level. */
static void gains(void) {
	static int had_gold, had_things, had_rank, had_depth, started;
	int gold, things, rank, depth = rogue_depth();

	rogue_tally(&gold, &things, &rank);
	if(started) {
		if(depth != had_depth) sfx(SFX_STAIRS);
		else if(rank > had_rank) sfx(SFX_LEVELUP);
		else if(gold > had_gold) sfx(SFX_GOLD);
		else if(things > had_things) sfx(SFX_ITEM);
	}
	started = 1;
	had_gold = gold;
	had_things = things;
	had_rank = rank;
	had_depth = depth;
}

/* A page Rogue showed in a window of its own, waiting for the next key. */
static const unsigned char *page_cells;
static int page_lines, page_cols;

static int dying, death_acknowledged;

void plat_death(death_blow_t blow, int attacker) {
	dying = 1;
#ifdef ENCOUNTER
	game_encounter(attacker, blow.style);
#else
	(void)attacker;
	game_death(blow);
#endif
}

static void show_headstone(const unsigned char *cells) {
	int first = 0, last = MAP_H - 2;
	while(first < last && !row_len(cells + first * MAP_W, MAP_W)) first++;
	while(last > first && !row_len(cells + last * MAP_W, MAP_W)) last--;

	int left = MAP_W, right = 0;
	for(int r = first; r <= last; r++) {
		const unsigned char *row = cells + r * MAP_W;
		int len = row_len(row, MAP_W);
		if(len > right) right = len;
		int lead = row_lead(row, len);
		if(len && lead < left) left = lead;
	}
	int x = (TEXT_W - (right - left)) / 2;
	if(x < 0) x = 0;
	int y = 8;
	text_begin();
	text_put(15, 4, "GAME OVER", -1, TEXT_YELLOW, 0);
	for(int r = first; r <= last && y < 23; r++, y++) {
		const unsigned char *row = cells + r * MAP_W;
		int len = row_len(row, MAP_W);
		if(len > left) text_put(x, y, (const char *)row + left, len - left, TEXT_WHITE, 0);
	}
	text_put(8, 24, "PRESS START TO PLAY AGAIN", -1, TEXT_WHITE, 0);
	text_commit();
}

int plat_getkey(void) {
	const unsigned char *scr = rogue_screen();
	const unsigned char *last = scr + (MAP_H - 1) * MAP_W;

	if(page_cells) {
		show_page(page_cells, page_lines, page_cols);
		page_cells = 0;
		return ' ';
	}
	/* Rogue's score prompt follows the tombstone on the main screen. */
	if(contains(last, MAP_W, "[Press return")) {
		if(dying) {
			game_graveyard();
			show_headstone(scr);
			game_graveyard_fade();
			sfx(SFX_DEATH);
			prev_pad = MARS_SYS_COMM8;
#ifdef BOT
			wait_any(game_blank, 120);
#else
			while(!(poll(game_blank).pressed & SEGA_CTRL_START));
			game_epitaph_exit();
#endif
			death_acknowledged = 1;
		} else {
			game_blank();
			show_page(scr, MAP_H, MAP_W);
		}
		return '\n';
	}

	gains();
	game_stairs_arrive();

	/* Whatever Rogue drew since the last key is now worth showing. */
	plat_screen_changed = 1;
	pickup_closed = 0;
	compose_hud();
	text_commit();

	return rogue_cursor_row() == 0 ? prompt_key() : command_key();
}

void plat_show(const unsigned char *cells, int lines, int cols, int main_screen) {
	if(main_screen) {
		plat_screen_changed = 1;
		page_cells = 0;
	} else {
		page_cells = cells;
		page_lines = lines;
		page_cols = cols;
	}
}

/* Linker symbols _stext and _sdata (C names lose the underscore): where the
 * initialised data's image sits in the ROM, and how long it is. Their
 * addresses are the values. */
extern char stext[], sdata[];

/* Start over the way the console does at power on: reload initialised data
 * from the ROM, then run the boot code again, which clears everything else.
 * Rogue keeps its whole game in globals, so this is what gives it a fresh
 * one. This code and the boot code it jumps to are not disturbed by the
 * copy: one runs from ROM, the other is rewritten with the same bytes. */
static void restart(int from_epitaph) {
	const volatile uint8_t *src = (const volatile uint8_t *)(0x02000000 + (uint32_t)stext);
	volatile uint8_t *dst = (volatile uint8_t *)0x06000000;
	for(uint32_t n = (uint32_t)sdata; n; n--) *dst++ = *src++;
	if(from_epitaph) game_restart_intro = 2;
	((void (*)(void))0x06000240)();   /* primary SH-2 entry */
}

/* The game ended (death, victory or quitting). */
void plat_exit(int status) {
	(void)status;
	if(!death_acknowledged) {
		text_begin();
		text_put(16, 12, "THE END", -1, TEXT_YELLOW, 0);
		text_put(8, 14, "PRESS START TO PLAY AGAIN", -1, TEXT_WHITE, 0);
		text_commit();
#ifdef BOT
		wait_any(game_blank, 120);
#else
		while(!(poll(game_blank).pressed & SEGA_CTRL_START));
#endif
	}

	text_begin();
	text_commit();
	restart(death_acknowledged);
	for(;;);
}
