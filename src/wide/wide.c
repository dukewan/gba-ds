/* 游典: GBA games in widescreen.
 *
 * The renderer (gba/renderers/video-software.c) draws gba.wideExtra more columns on each side of a frame that
 * asks for them with GBA_REG_WIDECNT; a frame that doesn't keeps its 240, black beside them. Who asks:
 *  - Pokémon (the third generation, and hacks of it): the game itself, with Pokémon Fulldex's patch in memory
 *    (patches/, GPL-3.0, github.com/mamesj/fulldex). Each patch has a list of the functions and free space it
 *    needs, by offset and CRC: a translation or a hack that left those alone takes it too.
 *  - Games that lay their maps out past the screen's edges already (512-pixel maps, filled ahead on both
 *    sides): this file, for the layers that are right there. Measured game by game: what a layer has in the
 *    margin against what is there once the camera arrives. */
#include "wide.h"
#include "patches.h"

#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/renderers/common.h>
#include <mgba/internal/gba/renderers/video-software.h>
#include <mgba-util/crc32.h>
#include <mgba-util/vfs.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXE 1 /* Layers.start: found as Mega Man Battle Network has it (exeStart) */
#define MINISH 0x02002F00 /* Layers.start: The Minish Cap's BG1 there, its BG2 at 0x02019EE0 */
#define WHOLE 0x80 /* Layers.must: the map is found while playing; wide only when nothing at the screen's edges is left out */

struct Layers {
	const char* code; /* the game code's first three letters: every region's release */
	const char* name;
	uint8_t never;    /* layers never drawn into the sides (a HUD whose map repeats) */
	int16_t hud;      /* GBAVideoWideHudTile */
	uint8_t extra;    /* columns on each side that are filled in time */
	uint8_t top, bottom; /* GBAVideoWideTop, GBAVideoWideBottom */
	/* The map itself, for a game that only ever has a 256-pixel piece of it in VRAM: the entry at a tile's
	 * place in the level (the scroll's full value), read from the game's own memory; what is nowhere (x -1) is
	 * whatever the game draws for nothing. */
	uint16_t (*tile)(const struct GBA* gba, int bg, int x, int y);
	/* Called first for each layer and frame, for a map whose place has to be found. */
	void (*look)(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int bg);
	bool rom; /* rowsLook: in the cartridge too */
	uint32_t start; /* rowsLook: where a row begins in EWRAM, when the scroll doesn't say (or EXE) */
	uint8_t must; /* the layers that have to be found, or the frame isn't wide */
	/* Where the room the camera is in ends, as columns of pixels of this layer; false when not known. */
	bool (*room)(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int bg, int* left, int* right);
};

static const struct Layers* game;
static const struct GBA* board;

/* Golden Sun 1 and 2: 128x128 blocks of 16 pixels, 4 bytes each, at 0x02010000; the four entries of a block at
 * 0x02020000. The three layers are three places in that one map. */
static uint16_t goldenSun(const struct GBA* gba, int bg, int x, int y) {
	const uint8_t* ram = (const uint8_t*) gba->memory.wram;
	uint32_t block = 0; /* (block 0 is nothing) */
	uint16_t entry;
	(void) bg;
	if (x >= 0 && y >= 0 && x < 256 && y < 256) {
		LOAD_32LE(block, 0x10000 + ((y >> 1) * 128 + (x >> 1)) * 4, ram);
	}
	LOAD_16LE(entry, 0x20000 + (block & 0xFFF) * 8 + (y & 1) * 4 + (x & 1) * 2, ram);
	return entry;
}

/* Their camera, in the game's own heap: x, y, then the room's first and last corners, all 16.16; the layers are
 * at a fixed distance from it. Found by what it says, as each release has it elsewhere. */
static bool goldenSunCamera(const uint32_t* c, const struct GBAVideoSoftwareRenderer* renderer) {
	const int x = c[0] >> 16, y = c[1] >> 16, l = c[2] >> 16, t = c[3] >> 16, r = c[4] >> 16, b = c[5] >> 16;
	int n;
	if (((c[2] | c[3] | c[4] | c[5]) & 0xFFFF) || r > 2048 || b > 2048 || r - l < 240 || b - t < 160 || x < l || y < t || x + 240 > r || y + 160 > b) {
		return false;
	}
	for (n = 1; n < 4; ++n) {
		if (renderer->bg[n].fullX == x && abs(renderer->bg[n].fullY - y) < 16) {
			return true;
		}
	}
	return false;
}

static bool goldenSunRoom(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int bg, int* left, int* right) {
	static uint32_t at;
	const uint32_t* ram = gba->memory.wram;
	if (!goldenSunCamera(&ram[at], renderer)) {
		for (at = 0x28000 / 4; at < 0x40000 / 4 - 6; ++at) {
			if (goldenSunCamera(&ram[at], renderer)) {
				break;
			}
		}
		if (at == 0x40000 / 4 - 6) {
			at = 0;
			return false;
		}
	}
	const int x = renderer->bg[bg].fullX - (int) (ram[at] >> 16);
	*left = x + (int) (ram[at + 2] >> 16);
	*right = x + (int) (ram[at + 4] >> 16);
	return true;
}

/* A level kept as it goes to VRAM, whole rows of entries, somewhere in EWRAM or in the cartridge: found by what
 * the screen shows, so neither its place nor its width has to be known. */
static struct Rows {
	const uint16_t* map; /* the memory it's in, and how many entries that has */
	uint32_t size;
	uint32_t at;   /* the entry at tile 0, 0, as an index into it (it may be outside) */
	int stride;    /* entries in a row; 0: not found */
	int from;      /* the column a row begins at */
	uint32_t start; /* the map's first entry, when the scroll doesn't say (~0: it does) */
	int wait;      /* frames before looking again */
	uint32_t near; /* where in the cartridge it last was */
	bool seen;     /* it was found once in this game */
	bool held;     /* it was there the frame before: a fast scroll may leave some of the screen behind */
	int misses;
	uint32_t sweep; /* how far the cartridge has been looked through, a slice a frame (~0: not now) */
} rows[4];

#define SLICE 0x40000

static uint16_t exeTile(const struct GBA* gba, int n, int x, int y);
static bool exeRoom(int n);

/* how many entries on the screen are the map's; 0 once it can't be [need] */
static int rowsSame(const struct GBAVideoSoftwareRenderer* renderer, int n, int need) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const int left = (int16_t) bg->fullX >> 3, top = (int16_t) bg->fullY >> 3;
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	int same = 0, x, y;
	for (y = top; y < top + 20; ++y) {
		for (x = left + 1; x < left + 30; ++x) {
			const uint32_t i = rows[n].at + y * rows[n].stride + x;
			const uint16_t entry = exeRoom(n) ? exeTile(board, n, x, y) : i < rows[n].size ? rows[n].map[i] : 0;
			same += entry == vram[(y & 31) * 32 + (x & 31)];
		}
		if (same + (top + 19 - y) * 29 < need) {
			return 0;
		}
	}
	return same;
}

static bool rowsAgree(const struct GBAVideoSoftwareRenderer* renderer, int n) {
	return rowsSame(renderer, n, 20 * 29 * 3 / 4) >= 20 * 29 * 3 / 4;
}

static bool rowsFind(const struct GBAVideoSoftwareRenderer* renderer, int n, const void* memory, uint32_t from, uint32_t size, uint16_t line[2][28], int row, int left) {
	const uint16_t* map = memory;
	uint32_t i, j;
	const int need = 20 * 29 * (game->start == EXE ? 2 : 3) / 4;
	int tries = 0, k = 0;
	/* (where the row changes: a run of the same entry is everywhere) */
	while (k < 26 && line[0][k] == line[0][k + 1]) {
		++k;
	}
	rows[n].map = map;
	rows[n].size = map == board->memory.rom ? board->memory.romSize / 2 : size;
	rows[n].start = ~0U;
	for (i = from; i + 28 < size && tries < 8; ++i) {
		if (map[i + k] != line[0][k] || map[i + k + 1] != line[0][k + 1] || memcmp(&map[i], line[0], sizeof(line[0]))) {
			continue;
		}
		++tries;
		/* (32 wide is no level: the game's own copy of VRAM) */
		for (j = i + (game->start == EXE ? 30 : 36); j < i + 1024 && j < size - 28; ++j) {
			if (map[j] == line[1][0] && !memcmp(&map[j], line[1], sizeof(line[1]))) {
				rows[n].stride = j - i;
				rows[n].at = i - row * rows[n].stride - left;
				/* (past a room's edges the screen has nothing, the rows go on) */
				if (rowsSame(renderer, n, need) >= need) {
					return true;
				}
			}
		}
	}
	rows[n].stride = 0;
	return false;
}

static uint32_t rowsStart(const struct GBA* gba, int n, uint32_t corner);

/* Mega Man Battle Network: a room is as wide as its rows, its layers one after the other, and the game has where
 * the first begins between two addresses of the cartridge. */
static uint32_t exeStart(const struct GBA* gba, uint32_t corner) {
	const uint32_t* ram = gba->memory.wram;
	uint32_t i;
	for (i = 1; i < 0x40000 / 4 - 1; ++i) {
		if (ram[i] >> 24 == 2 && !(ram[i] & 0xFF) && ram[i - 1] >> 25 == 4 && ram[i + 1] >> 25 == 4 && 0x02000000 + corner * 2 - ram[i] < 0x8000) {
			return (ram[i] & 0x3FFFF) / 2;
		}
	}
	return ~0U;
}

static void rowsFollow(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	if (rows[n].stride && rowsAgree(renderer, n)) {
		rows[n].misses = 0;
		rows[n].held = (game->must & WHOLE) != 0;
		rows[n].seen = game->rom;
		return;
	}
	/* a game that draws the whole screen anew for each tile it scrolls has its place in the scroll: next door */
	if (rows[n].stride) {
		const uint32_t at = rows[n].at;
		const int stride = rows[n].stride;
		int d;
		for (d = 0; d < 49; ++d) {
			rows[n].at = at + (d / 7 - 3) * stride + d % 7 - 3;
			if (rowsAgree(renderer, n)) {
				return;
			}
		}
		rows[n].at = at;
		if (rows[n].held && rowsSame(renderer, n, 20 * 29 / 2) >= 20 * 29 / 2) {
			return;
		}
		rows[n].stride = 0;
	}
	rows[n].held = false;
	const uint32_t near = rows[n].near;
	const uint32_t romSize = gba->memory.romSize / 2;
	const bool all = rows[n].wait <= 0;
	if (all) {
		rows[n].sweep = game->rom ? 0 : ~0U;
	}
	const uint32_t slice = rows[n].sweep;
	if (slice != ~0U) {
		rows[n].sweep = slice + SLICE < romSize ? slice + SLICE : ~0U;
	}
	if (!all) {
		--rows[n].wait;
		if (slice == ~0U && (!rows[n].seen || (rows[n].wait & 3))) {
			return;
		}
	} else {
		/* (at once in a new room; seldom once it's plain that this isn't one) */
		rows[n].wait = game->rom ? 45 : ++rows[n].misses < 60 ? 1 : 15;
	}
	const int left = ((int16_t) bg->fullX >> 3) + 1, top = (int16_t) bg->fullY >> 3;
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	uint16_t line[2][28];
	int best = 0, row = 0, x, y;
	/* the two rows one after the other with the most changes along them */
	for (y = 0; y < 19; ++y) {
		int changes = 0;
		for (x = 1; x < 28; ++x) {
			changes += vram[((top + y) & 31) * 32 + ((left + x) & 31)] != vram[((top + y) & 31) * 32 + ((left + x - 1) & 31)];
			changes += vram[((top + y + 1) & 31) * 32 + ((left + x) & 31)] != vram[((top + y + 1) & 31) * 32 + ((left + x - 1) & 31)];
		}
		if (changes > best) {
			best = changes;
			row = top + y;
		}
	}
	if (best < 6) {
		return;
	}
	for (y = 0; y < 2; ++y) {
		for (x = 0; x < 28; ++x) {
			line[y][x] = vram[((row + y) & 31) * 32 + ((left + x) & 31)];
		}
	}
	const bool often = all || !(rows[n].wait & 3);
	if (often && rowsFind(renderer, n, gba->memory.wram, 0, 0x20000, line, row, left)) {
		if (game->start == EXE) {
			rows[n].start = exeStart(gba, rows[n].at + top * rows[n].stride + left - 1);
		} else if (game->start > EXE) {
			rows[n].start = (game->start == MINISH && n == 2 ? 0x02019EE0 : game->start) / 2;
		}
	} else if (game->rom && ((often && near && rowsFind(renderer, n, gba->memory.rom, near > 0x20000 ? near - 0x20000 : 0, near + 0x20000 < romSize ? near + 0x20000 : romSize, line, row, left)) ||
	                         (slice != ~0U && rowsFind(renderer, n, gba->memory.rom, slice, slice + SLICE + 1052 < romSize ? slice + SLICE + 1052 : romSize, line, row, left)))) {
		rows[n].near = rows[n].at + row * rows[n].stride + left;
		rows[n].start = game->start > EXE ? (game->start & 0x01FFFFFF) / 2 : rowsStart(gba, n, rows[n].at + top * rows[n].stride + left - 1);
	} else {
		rows[n].start = ~0U;
	}
}

/* Where a picture in the cartridge begins: the game has a pointer to it. */
static uint32_t rowsStart(const struct GBA* gba, int n, uint32_t corner) {
	const uint32_t* memory[2] = { gba->memory.iwram, gba->memory.wram };
	const uint32_t size[2] = { 0x8000 / 4, 0x40000 / 4 };
	int m;
	uint32_t i;
	for (m = 0; m < 2; ++m) {
		for (i = 0; i < size[m]; ++i) {
			const uint32_t back = 0x08000000 + corner * 2 - memory[m][i];
			if (back < 0x4000 && !(back & 1) && (int) (back / 2 % rows[n].stride) <= rows[n].stride - 30) {
				return corner - back / 2;
			}
		}
	}
	return ~0U;
}

static void rowsLook(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const int left = (int16_t) renderer->bg[n].fullX >> 3;
	rowsFollow(gba, renderer, n);
	rows[n].from = 0;
	if (rows[n].stride && rows[n].start != ~0U) {
		const int in = (int) (rows[n].at + ((int16_t) renderer->bg[n].fullY >> 3) * rows[n].stride + left - rows[n].start) % rows[n].stride;
		rows[n].from = left - (in < 0 ? in + rows[n].stride : in);
	}
}

static uint16_t rowsTile(const struct GBA* gba, int n, int x, int y) {
	int c = x - rows[n].from;
	uint16_t flip = 0;
	if (rows[n].stride && (game->must & WHOLE)) {
		/* past the level's end: its last columns mirrored */
		if (c < 0 || c >= rows[n].stride) {
			c = c < 0 ? -1 - c : 2 * rows[n].stride - 1 - c;
			flip = 0x400;
		}
	} else if (rows[n].stride && rows[n].map == (const uint16_t*) gba->memory.rom) {
		/* a picture goes on with its last column */
		c = c < 0 ? 0 : c >= rows[n].stride ? rows[n].stride - 1 : c;
	}
	const uint32_t i = rows[n].at + y * rows[n].stride + rows[n].from + c;
	return c >= 0 && c < rows[n].stride && i < rows[n].size ? rows[n].map[i] ^ flip : 0;
}

/* Mega Man Battle Network's rooms: BG1 to BG3 are three pictures of the same size, one after the other. */
static int exeHeight;

static bool exeRoom(int n) {
	return game->start == EXE && rows[n].start != ~0U && rows[n].stride;
}

static void exeLook(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const uint32_t before = rows[1].at;
	const int stride = rows[1].stride;
	rowsLook(gba, renderer, n);
	if (n == 1) {
		if (!rows[1].stride || rows[1].stride != stride || rows[1].at != before) { /* another room */
			exeHeight = 0;
		}
		return;
	}
	if (!rows[1].stride) {
		return;
	}
	const uint32_t apart = rows[n].at - rows[1].at;
	const uint32_t rowsApart = rows[1].stride * (n - 1);
	if (rows[n].stride == rows[1].stride && apart < 0x10000 && !(apart % rowsApart)) {
		exeHeight = apart / rowsApart;
		return;
	}
	/* one with next to nothing on the screen isn't found by itself */
	if (exeHeight) {
		rows[n] = rows[1];
		rows[n].at = rows[1].at + rowsApart * exeHeight;
		if (rowsAgree(renderer, n)) {
			return;
		}
	}
	rows[n].stride = 0;
}

static uint16_t exeTile(const struct GBA* gba, int n, int x, int y) {
	if (exeHeight && rows[n].stride && rows[n].start != ~0U) {
		const int row = (int) (rows[n].at + y * rows[n].stride + rows[n].from - rows[n].start) / rows[n].stride - (n - 1) * exeHeight;
		if (row < 0 || row >= exeHeight) {
			return 0;
		}
	}
	return rowsTile(gba, n, x, y);
}

/* Sonic Advance 1 to 3: a level is two pictures of blocks 12 by 12 tiles, each with a table in the cartridge
 * (u16 12, 12 ... blocks at 0x18, the map at 0x1C, its u16 width and height); VRAM has the screen's piece from its
 * corner on, and where that is in the level is somewhere in IWRAM. */
static struct {
	uint32_t blocks, map;
	int width, height;
	bool bytes;
} acts[96];
static int actCount = -1, actAt = -1;
static int actOf[4], actX, actY;

static void sonicActs(const struct GBA* gba) {
	const uint32_t* rom = gba->memory.rom;
	const uint32_t size = gba->memory.romSize, words = size / 4;
	uint32_t i;
	actCount = 0;
	actAt = -1;
	for (i = 0; i + 18 < words && actCount < 96; ++i) {
		const uint32_t blocks = rom[i + 6] - 0x08000000, map = rom[i + 7] - 0x08000000;
		const uint32_t width = rom[i + 8] & 0xFFFF, height = rom[i + 8] >> 16;
		if (rom[i] != 0x000C000C || (blocks & 1) || blocks >= size || map >= size || !width || !height || width * height > 0x8000 || map + width * height * 2 >= size) {
			continue;
		}
		acts[actCount].blocks = blocks / 2;
		acts[actCount].map = map;
		acts[actCount].width = width;
		acts[actCount].height = height;
		/* (the first game's maps are bytes: the table after it says how long one is) */
		acts[actCount].bytes = rom[i + 9] == 0x000C000C ? rom[i + 16] - rom[i + 7] < width * height * 2 : actCount && acts[actCount - 1].bytes;
		++actCount;
	}
}

static uint16_t actTile(const struct GBA* gba, int act, int x, int y) {
	const uint16_t* rom = (const uint16_t*) gba->memory.rom;
	const int wide = acts[act].width * 12, high = acts[act].height * 12;
	uint16_t flip = 0;
	/* past the level's end: its last columns mirrored */
	if (x < 0 || x >= wide) {
		x = x < 0 ? -1 - x : 2 * wide - 1 - x;
		flip = 0x400;
	}
	if (y < 0 || y >= high || x < 0 || x >= wide) {
		return 0;
	}
	const uint32_t cell = y / 12 * acts[act].width + x / 12;
	const uint16_t block = acts[act].bytes ? ((const uint8_t*) rom)[acts[act].map + cell] : rom[acts[act].map / 2 + cell];
	const int in = (block & 0x400 ? 11 - x % 12 : x % 12) + (block & 0x800 ? 11 - y % 12 : y % 12) * 12;
	const uint32_t at = acts[act].blocks + (block & 0x3FF) * 144 + in;
	return at < gba->memory.romSize / 2 ? rom[at] ^ flip ^ (block & 0xC00) : 0;
}

/* The screen's 24 tiles that say the most (the fewest alike): how many a place in a level has too. */
struct Marks {
	int count;
	uint8_t x[24], y[24];
	uint16_t entry[24];
};

static void sonicMarks(const struct GBAVideoSoftwareRenderer* renderer, int n, struct Marks* marks) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	static uint16_t many[0x400];
	const int left = (int16_t) bg->fullX >> 3, top = (int16_t) bg->fullY >> 3;
	int most, x, y;
	memset(many, 0, sizeof(many));
	for (y = 0; y < 20; ++y) {
		for (x = 1; x < 30; ++x) {
			++many[vram[((top + y) & 31) * 32 + ((left + x) & 31)] & 0x3FF];
		}
	}
	marks->count = 0;
	for (most = 1; most <= 16 && marks->count < 24; most *= 2) {
		for (y = 0; y < 20; ++y) {
			for (x = 1; x < 30 && marks->count < 24; ++x) {
				const uint16_t entry = vram[((top + y) & 31) * 32 + ((left + x) & 31)];
				if (many[entry & 0x3FF] <= most && many[entry & 0x3FF] > most / 2 && (x * 7 + y * 3) % 5 < 2) {
					marks->x[marks->count] = x;
					marks->y[marks->count] = y;
					marks->entry[marks->count++] = entry;
				}
			}
		}
	}
}

static bool sonicFits(const struct GBA* gba, const struct Marks* marks, int act, int x, int y) {
	int i, wrong = 0;
	if (x < 0 || y < 0 || x + 30 > acts[act].width * 12 || y + 20 > acts[act].height * 12) {
		return false;
	}
	for (i = 0; i < marks->count; ++i) {
		if (actTile(gba, act, x + marks->x[i], y + marks->y[i]) != marks->entry[i] && ++wrong > marks->count / 5) {
			return false;
		}
	}
	return true;
}

static void sonicLook(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const int16_t* ram = (const int16_t*) gba->memory.iwram;
	static struct Marks marks[4];
	static int wait, scan = 0x4000; /* (a part of IWRAM a frame) */
	int a, b, i, d;
	if (n != 1 && (n != 2 || (renderer->dispcnt & 0x200))) {
		return;
	}
	if (actCount < 0) {
		sonicActs(gba);
	}
	bool used[4] = { false, false, false, false };
	for (b = 1; b < 3; ++b) {
		if (renderer->dispcnt & (0x100 << b)) {
			sonicMarks(renderer, b, &marks[b]);
			used[b] = marks[b].count >= 12;
		}
	}
	/* where it was, or a few tiles on */
	if (actOf[1] >= 0 && (used[1] || used[2])) {
		for (i = -1; i < 81; ++i) {
			int x = actX, y = actY;
			if (i < 0) {
				if (actAt < 0) {
					continue;
				}
				x = ram[actAt] >> 3;
				y = ram[actAt + 1] >> 3;
			} else {
				x += (i % 9 + 4) % 9 > 4 ? (i % 9 + 4) % 9 - 9 : (i % 9 + 4) % 9;
				y += (i / 9 + 4) % 9 > 4 ? (i / 9 + 4) % 9 - 9 : (i / 9 + 4) % 9;
			}
			if ((!used[1] || sonicFits(gba, &marks[1], actOf[1], x, y)) && (!used[2] || sonicFits(gba, &marks[2], actOf[2], x, y))) {
				actX = x;
				actY = y;
				return;
			}
		}
	}
	actOf[1] = actOf[2] = -1;
	b = used[2] ? 2 : 1;
	if (!used[b]) {
		return;
	}
	if (scan >= 0x4000 && (wait <= 0 || !--wait)) {
		scan = 0;
	}
	for (d = actAt >= 0 ? -1 : 0; d < (scan < 0x4000 ? 0x800 : 0); ++d) {
		i = d < 0 ? actAt : scan + d;
		if (i > 0x4000 - 2) {
			break;
		}
		if (ram[i] < 0 || ram[i + 1] < 0 || !(ram[i] | ram[i + 1])) {
			continue;
		}
		for (a = 0; a < actCount; ++a) {
			if (!sonicFits(gba, &marks[b], a, ram[i] >> 3, ram[i + 1] >> 3)) {
				continue;
			}
			/* the other layer is the table beside it */
			const int other = a & 1 ? a - 1 : a + 1;
			if (used[3 - b] && !sonicFits(gba, &marks[3 - b], other, ram[i] >> 3, ram[i + 1] >> 3)) {
				continue;
			}
			actOf[b] = a;
			actOf[3 - b] = other;
			actX = ram[i] >> 3;
			actY = ram[i + 1] >> 3;
			actAt = i;
			return;
		}
	}
	if (scan < 0x4000 && (scan += 0x800) >= 0x4000) {
		wait = 22;
	}
}

static uint16_t sonicTile(const struct GBA* gba, int n, int x, int y) {
	const struct GBAVideoSoftwareRenderer* renderer = (const struct GBAVideoSoftwareRenderer*) gba->video.renderer;
	if (n < 1 || n > 2 || actOf[n] < 0) {
		return 0xFFFF;
	}
	return actTile(gba, actOf[n], x - ((int16_t) renderer->bg[n].fullX >> 3) + actX, y - ((int16_t) renderer->bg[n].fullY >> 3) + actY);
}

/* Castlevania, Harmony of Dissonance and Aria of Sorrow: a layer's head in the cartridge is its size in screens
 * of 256 pixels, its tiles, its blocks, and its layout, a halfword for each block of 32 pixels (mirrored by the
 * top two bits). The blocks, 4x4 entries each, are unpacked into EWRAM as the room is entered. */
static struct Castle {
	uint32_t layout; /* the entry of the cartridge it begins at */
	uint32_t blocks; /* the entry of EWRAM */
	int width, height; /* in blocks; 0: not found */
	int wait;
} castle[4];
static uint32_t castleHeads[1024];
static int castleHeadCount;

static uint16_t castleAt(const struct GBA* gba, const struct Castle* c, int x, int y) {
	const uint16_t* rom = (const uint16_t*) gba->memory.rom;
	const uint16_t* ram = (const uint16_t*) gba->memory.wram;
	if (x < 0 || y < 0 || x >= c->width * 4 || y >= c->height * 4) {
		return 0;
	}
	const uint16_t block = rom[c->layout + (y >> 2) * c->width + (x >> 2)];
	if (!(block & 0x3FFF)) { /* nothing (what EWRAM has at its place is something else's) */
		return 0;
	}
	const uint32_t i = c->blocks + (block & 0x3FFF) * 16 + ((block & 0x8000 ? ~y : y) & 3) * 4 + ((block & 0x4000 ? ~x : x) & 3);
	return i < 0x20000 ? ram[i] ^ (block >> 14) << 10 : 0;
}

static uint16_t castleTile(const struct GBA* gba, int bg, int x, int y) {
	return castle[bg].width ? castleAt(gba, &castle[bg], x, y) : 0xFFFF;
}

static bool castleAgree(const struct GBA* gba, const struct Castle* c, const uint16_t* vram, int left, int top) {
	int same = 0, x, y;
	for (y = top; y < top + 20; ++y) {
		for (x = left + 1; x < left + 30; ++x) {
			same += castleAt(gba, c, x, y) == vram[(y & 31) * 32 + (x & 31)];
		}
		/* (a quarter wrong already) */
		if ((y - top + 1) * 29 - same > 20 * 29 / 4) {
			return false;
		}
	}
	return true;
}

static void castleLook(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint32_t* rom = gba->memory.rom;
	const uint16_t* ram = (const uint16_t*) gba->memory.wram;
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	const uint32_t words = gba->memory.romSize / 4;
	const int left = (int16_t) bg->fullX >> 3, top = (int16_t) bg->fullY >> 3;
	int bx, by, tries = 0, h;
	if (castle[n].width && castleAgree(gba, &castle[n], vram, left, top)) {
		return;
	}
	if (castle[n].wait > 0) {
		--castle[n].wait;
		return;
	}
	castle[n].width = 0;
	castle[n].wait = 10;
	if (!castleHeadCount) {
		uint32_t i;
		for (i = 0; i + 4 < words && castleHeadCount < 1024; ++i) {
			const uint32_t a = rom[i], w = a & 0xFF, t = a >> 8 & 0xFF;
			if (w && w <= 24 && t && t <= 24 && a >> 16 < 16 && rom[i + 1] - 0x08000000 < words * 4 &&
			    (rom[i + 2] - 0x08000000 < words * 4 || !rom[i + 2]) && rom[i + 3] - 0x08000000 < words * 4 && !(rom[i + 3] & 1)) {
				castleHeads[castleHeadCount++] = i;
			}
		}
	}
	for (by = (top + 3) >> 2; by < (top + 20) >> 2; ++by) {
		for (bx = (left + 4) >> 2; bx < (left + 30) >> 2; ++bx) {
			uint16_t block[16];
			uint32_t i;
			int k, changes = 0, places = 0;
			for (k = 0; k < 16; ++k) {
				block[k] = vram[((by * 4 + (k >> 2)) & 31) * 32 + ((bx * 4 + (k & 3)) & 31)];
				changes += k && block[k] != block[k - 1];
			}
			if (bx < 0 || by < 0 || changes < 6) {
				continue;
			}
			if (++tries > 6) {
				return;
			}
			for (i = 0; i + 16 <= 0x20000 && places < 4; ++i) {
				if (ram[i] != block[0] || memcmp(&ram[i], block, sizeof(block))) {
					continue;
				}
				++places;
				for (h = 0; h < castleHeadCount; ++h) {
					const uint32_t* head = &rom[castleHeads[h]];
					struct Castle c = { (head[3] - 0x08000000) / 2, 0, (head[0] & 0xFF) * 8, (head[0] >> 8 & 0xFF) * 8, 0 };
					if (bx >= c.width || by >= c.height || left + 29 > c.width * 4 || top + 19 > c.height * 4 || c.layout + c.width * c.height > words * 2) {
						continue;
					}
					const uint16_t what = ((const uint16_t*) rom)[c.layout + by * c.width + bx];
					if (what & 0xC000 || i < what * 16U) {
						continue;
					}
					c.blocks = i - what * 16U;
					if (castleAgree(gba, &c, vram, left, top)) {
						castle[n] = c;
						return;
					}
				}
			}
		}
	}
}

static bool castleRoom(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int n, int* left, int* right) {
	(void) gba;
	(void) renderer;
	*left = 0;
	*right = castle[n].width * 32;
	return true;
}

static const struct Layers GAMES[] = {
	{ "ARE", "battle-network-1", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "AE2", "battle-network-2", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "A6B", "battle-network-3-white", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "A3X", "battle-network-3-blue", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "B4B", "battle-network-4-blue", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "B4W", "battle-network-4-red", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "BRB", "battle-network-5-blues", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "BRK", "battle-network-5-colonel", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "BR5", "battle-network-6-gregar", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "BR6", "battle-network-6-falzar", 0x01, -1, 22, 0, 0, exeTile, exeLook, false, EXE, 0x02 },
	{ "B8K", "kirby-amazing-mirror", 0x02, -1, 22, 0, 0, rowsTile, rowsLook, true, 0x29010 },
	{ "ACH", "harmony-of-dissonance", 0x01, -1, 22, 0, 0, castleTile, castleLook, false, 0, 0x02, castleRoom },
	{ "A2C", "aria-of-sorrow", 0x01, -1, 22, 0, 0, castleTile, castleLook, false, 0, 0x02, castleRoom },
	{ "AGS", "golden-sun", 0x01, -1, 22, 0, 0, goldenSun, NULL, false, 0, 0, goldenSunRoom },
	{ "BTM", "mario-tennis-power-tour", 0x01, -1, 22, 0, 0, goldenSun, NULL, false, 0, 0, goldenSunRoom },
	{ "BMG", "mario-golf", 0x01, -1, 22, 0, 0, goldenSun, NULL, false, 0, 0, goldenSunRoom },
	{ "AGF", "golden-sun-2", 0x01, -1, 22, 0, 0, goldenSun, NULL, false, 0, 0, goldenSunRoom },
	{ "AZL", "link-to-the-past", 0, -1, 22 },
	{ "AMT", "metroid-fusion", 0, 0x0DC, 22 },
	{ "BMX", "zero-mission", 0, 0x0DC, 16 },
	{ "AFF", "final-fight-one", 0, -1, 22 },
	{ "A7K", "nightmare-in-dreamland", 0x01, -1, 16 },
	{ "AMA", "mario-advance", 0, -1, 22 },
	{ "AA2", "mario-advance-2", 0, -1, 22 },
	{ "AFX", "fft-advance", 0, -1, 22 },
	/* Found by playing 1735 cartridges by themselves (12-23) and looking: their maps hold more than the screen on both sides. */
	{ "A9S", "sword-of-blades", 0x01, -1, 22 },
	{ "BB7", "backyard-basketball-2", 0, -1, 22 },
	{ "AYB", "backyard-basketball", 0, -1, 22 },
	{ "AKO", "kof-ex", 0x02, -1, 22 },
	{ "APX", "phalanx", 0, -1, 22, 8, 16 },
	{ "B36", "sangokumusou", 0x03, -1, 22 },
	{ "A3A", "mario-advance-3", 0, -1, 16 },
	{ "A2D", "darius-r", 0, -1, 22 },
	{ "AB2", "breath-of-fire-2", 0, -1, 16 },
	{ "ABF", "breath-of-fire", 0, -1, 16 },
	{ "AB9", "double-blade", 0, -1, 22 },
	{ "A3W", "beyblade", 0x02, -1, 22 },
	{ "A3E", "beyblade-b", 0x02, -1, 22 },
	{ "ADR", "doraemon", 0, -1, 22 },
	{ "AFS", "flintstones", 0, -1, 22 },
	{ "AAL", "kidou-tenshi", 0, -1, 22 },
	{ "AGX", "guilty-gear-x", 0x02, -1, 22 },
	{ "AAT", "family-tennis", 0, -1, 22 },
	{ "APL", "pinball", 0, -1, 22 },
	{ "A2J", "jleague-we", 0, -1, 8 },
	{ "AVY", "buffy", 0, -1, 8 },
	{ "AZR", "mr-nutz", 0, -1, 22 },
	{ "BM3", "magical-quest-3", 0, -1, 22 },
	{ "BMQ", "magical-quest-3-us", 0, -1, 16 },
	{ "AC9", "cartoon-network-party", 0, -1, 22 },
	{ "BW2", "cartoon-network-2in1", 0, -1, 22 },
	{ "BJY", "jimmy-neutron", 0, -1, 22 },
	{ "BJC", "famista-retro", 0, -1, 16 },
	{ "BG8", "dodgeball", 0, -1, 22 },
	{ "BK4", "groove-adventure-4", 0x04, -1, 22 },
	{ "BZ3", "megaman-zero-3", 0x01, -1, 8 },
	{ "BIJ", "sonic-genesis", 0, -1, 16 },
	{ "BRH", "robinsons", 0, -1, 8 },
	{ "B9B", "nekketsu-2", 0x00, -1, 22, 8, 24 },
	{ "B9C", "nekketsu-3", 0x00, -1, 22, 13, 26 },
	{ "ALV", "lost-vikings", 0x00, -1, 22 },
	{ "AEW", "winning-eleven", 0x02, -1, 8 },
	{ "APW", "gatchaman", 0x01, -1, 22 },
	{ "A4R", "rock-n-roll-racing", 0x04, -1, 22 },
	{ "AAO", "aero-the-acro-bat", 0x00, -1, 22 },
	{ "A8P", "derby-stallion", 0x01, -1, 22 },
	{ "AY2", "iss-advance", 0x00, -1, 16 },
	{ "BC6", "capcom-mini-mix", 0x00, -1, 8 },
	{ "B2L", "totally-spies-2", 0x00, -1, 16 },
	{ "ASO", "sonic-advance", 0x01, -1, 22, 0, 0, sonicTile, sonicLook, false, 0, 6 },
	{ "A2N", "sonic-advance-2", 0x00, -1, 22, 0, 0, sonicTile, sonicLook, false, 0, 6 },
	{ "B3S", "sonic-advance-3", 0x00, -1, 22, 0, 0, sonicTile, sonicLook, false, 0, 6 },
	{ "BZM", "minish-cap", 0x01, -1, 22, 0, 0, rowsTile, rowsLook, false, MINISH, 0x06 },
	{ "ANX", "ninja-cop", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0x0200E650, WHOLE },
	{ "AVF", "legendary-starfy-2", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "BNT", "ninja-turtles", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "AOM", "disney-motocross", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "A6O", "onimusha-tactics", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "AHU", "shining-soul", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "AEK", "elemix", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0x0803DF14, WHOLE },
	{ "BNR", "naruto-rpg", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "AN4", "nhl-2003", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "AFJ", "fifa-2003", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "ATU", "gerrard-soccer", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "BTB", "thunderbirds", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "BAQ", "premier-action-soccer", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "AJW", "winning-eleven", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "BFI", "fifa-2004", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "AKT", "hello-kitty", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
	{ "AMI", "men-in-black", 0x00, -1, 22, 0, 0, rowsTile, rowsLook, true, 0, WHOLE },
};
static const struct Layers* game;

/* 0: not for this ROM; 1: as it is; 2: all but its free space, which the ROM uses (a translation's text there):
 * moved elsewhere (moved()) */
static int fits(const struct GBA* gba, const char* s) {
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	/* (the file's: one of an odd size is given 32 MB, zeros past its end) */
	const size_t romSize = gba->pristineRomSize;
	int lines = 0;
	bool taken = false;
	while (*s) {
		char kind[8] = { 0 };
		unsigned off = 0, size = 0, crc = 0;
		const int got = sscanf(s, "%7s %x %x %x", kind, &off, &size, &crc);
		const char* end = strchr(s, '\n');
		s = end ? end + 1 : s + strlen(s);
		if (got < 3) {
			continue;
		}
		++lines;
		if (!strcmp(kind, "free")) { /* (past a smaller ROM's end is free too) */
			unsigned i;
			for (i = 0; i < size && off + i < romSize; ++i) {
				if (rom[off + i] != 0xFF) {
					taken = true;
					break;
				}
			}
		} else if (got < 4 || (size_t) off + size > romSize || doCrc32(rom + off, size) != crc) {
			return 0;
		}
	}
	return !lines ? 0 : taken ? 2 : 1;
}

/* A stretch of the ROM nothing uses, [size] bytes: the end of its last long run of FF, or of a longer one of 00 */
static uint32_t space(const struct GBA* gba, uint32_t size) {
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	/* (an IPS writes no further than 16 MB) */
	const size_t romSize = gba->pristineRomSize < 0x1000000 ? gba->pristineRomSize : 0x1000000;
	uint32_t found[2] = { 0, 0 };
	size_t from = 0, i;
	for (i = 1; i <= romSize; ++i) {
		if (i < romSize && rom[i] == rom[from]) {
			continue;
		}
		const int zero = rom[from] == 0;
		if ((zero || rom[from] == 0xFF) && i - from >= (zero ? 0x10000 : 0x8000) + size) {
			found[zero] = (i - size - 0x100) & ~0xFFu;
		}
		from = i;
	}
	return found[0] ? found[0] : found[1];
}

/* [patch]'s IPS with its own code (the one "free" stretch) put at another place in the ROM: its record there, and
 * every address of it (whole words, aligned: the code reaches it only by those). NULL: no such place. */
static uint8_t* moved(const struct GBA* gba, const struct YdWidePatch* patch) {
	unsigned at = 0, size = 0;
	const char* line = strstr(patch->safety, "free ");
	if (!line || sscanf(line, "free %x %x", &at, &size) != 2 || strstr(line + 5, "free ")) {
		return NULL;
	}
	const uint32_t to = space(gba, size);
	uint8_t* ips = to && to + size <= 0x1000000 ? malloc(patch->size) : NULL;
	if (!ips) {
		return NULL;
	}
	memcpy(ips, patch->ips, patch->size);
	size_t p = 5;
	while (p + 5 <= patch->size && memcmp(ips + p, "EOF", 3)) {
		const uint32_t off = ips[p] << 16 | ips[p + 1] << 8 | ips[p + 2];
		const unsigned n = ips[p + 3] << 8 | ips[p + 4];
		if (off >= at && off < at + size) {
			const uint32_t o = off - at + to;
			ips[p] = o >> 16;
			ips[p + 1] = o >> 8;
			ips[p + 2] = o;
		}
		p += 5;
		if (!n) { /* (a run of one byte: no address) */
			p += 3;
			continue;
		}
		unsigned i;
		for (i = (4 - (off & 3)) & 3; i + 4 <= n && p + i + 4 <= patch->size; i += 4) {
			uint8_t* w = ips + p + i;
			uint32_t v = w[0] | w[1] << 8 | w[2] << 16 | (uint32_t) w[3] << 24;
			if (v >= 0x08000000 + at && v < 0x08000000 + at + size) {
				v += to - at;
				w[0] = v;
				w[1] = v >> 8;
				w[2] = v >> 16;
				w[3] = v >> 24;
			}
		}
		p += n;
	}
	return ips;
}

/* The patch or the layers for the game loaded; false: neither */
static bool find(struct mCore* core, const struct YdWidePatch** patch, const struct Layers** layers) {
	*patch = NULL;
	*layers = NULL;
	if (core->platform(core) != mPLATFORM_GBA) {
		return false;
	}
	struct GBA* gba = core->board;
	if (!gba->memory.rom || gba->memory.romSize < 0x200) {
		return false;
	}
	const char* code = (const char*) gba->memory.rom + 0xAC;
	size_t i;
	for (i = 0; i < sizeof(ydWidePatches) / sizeof(*ydWidePatches); ++i) {
		const int fit = fits(gba, ydWidePatches[i].safety);
		if (fit) {
			*patch = &ydWidePatches[i];
		}
		if (fit == 1) {
			return true;
		}
	}
	if (*patch) { /* only its place is taken: right if there is another */
		uint8_t* ips = moved(gba, *patch);
		free(ips);
		if (ips) {
			return true;
		}
		*patch = NULL;
	}
	for (i = 0; i < sizeof(GAMES) / sizeof(*GAMES); ++i) {
		if (!memcmp(code, GAMES[i].code, 3)) {
			*layers = &GAMES[i];
			return true;
		}
	}
	return false;
}

bool ydWideCan(struct mCore* core) {
	const struct YdWidePatch* patch;
	const struct Layers* layers;
	return find(core, &patch, &layers);
}

int ydWideExtra(void) {
	return game ? game->extra : 22; /* 284 x 160: 16:9 */
}

static void maps(struct GBAVideoSoftwareRenderer* renderer);

static bool apply(struct mCore* core, const struct YdWidePatch* patch, bool* shifted) {
	struct GBA* gba = core->board;
	const uint32_t crc = gba->romCrc32;
	uint8_t* copy = fits(gba, patch->safety) == 2 ? moved(gba, patch) : NULL;
	struct VFile* ips = VFileFromConstMemory(copy ? copy : patch->ips, patch->size);
	const bool ok = core->loadPatch(core, ips);
	ips->close(ips);
	*shifted = copy != NULL;
	free(copy);
	gba->romCrc32 = crc;
	return ok;
}

bool ydWideCopy(struct mCore* core) {
	const struct YdWidePatch* patch;
	const struct Layers* layers;
	bool shifted;
	return find(core, &patch, &layers) && patch && apply(core, patch, &shifted);
}

const char* ydWideLoad(struct mCore* core) {
	static char what[64];
	const struct YdWidePatch* patch;
	game = NULL;
	actCount = -1;
	actOf[1] = actOf[2] = -1;
	GBAVideoWideHudTile = -2;
	GBAVideoWideTop = GBAVideoWideBottom = 0;
	GBAVideoWideMaps = NULL;
	if (!find(core, &patch, &game)) {
		return NULL;
	}
	if (!patch) {
		GBAVideoWideHudTile = game->hud;
		GBAVideoWideTop = game->top;
		GBAVideoWideBottom = game->bottom;
		if (game->tile) {
			board = core->board;
			memset(rows, 0, sizeof(rows));
			memset(castle, 0, sizeof(castle));
			castleHeadCount = 0;
			GBAVideoWideMaps = maps;
		}
		snprintf(what, sizeof(what), "layers:%s", game->name);
		return what;
	}
	bool shifted = false;
	const bool ok = apply(core, patch, &shifted);
	snprintf(what, sizeof(what), "patch:%s%s", patch->name, shifted ? " (moved)" : "");
	return ok ? what : NULL;
}

/* Whether a menu fills the screen from edge to edge (BG0, not drawn into the sides): the level isn't seen then,
 * and a game takes its tiles for the menu's own pictures. */
static bool covered(const struct GBAVideoSoftwareRenderer* renderer) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[0];
	int full = 0, x, y, n;
	if (!(renderer->dispcnt & 0x100) || !(game->never & 1) || bg->multipalette) {
		return false;
	}
	for (y = 0; y < 20; ++y) {
		for (x = 0; x < 30; x += 29) {
			const uint16_t entry = renderer->d.vram[(bg->screenBase >> 1) + ((y + (bg->y >> 3)) & 31) * 32 + ((x + (bg->x >> 3)) & 31)];
			const uint32_t tile = bg->charBase + (entry & 0x3FF) * 32;
			for (n = 0; n < 16 && tile < 0x10000 && !renderer->d.vram[(tile >> 1) + n]; ++n);
			full += n < 16 && tile < 0x10000;
		}
	}
	return full >= 36;
}

static bool blank(const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	const int left = bg->x >> 3, top = bg->y >> 3;
	int x, y;
	for (y = top; y < top + 21; ++y) {
		for (x = left; x < left + 31; ++x) {
			if (vram[(y & 31) * 32 + (x & 31)]) {
				return false;
			}
		}
	}
	return true;
}

/* Whether a layer reaches the screen's left or right edge for more than a line of numbers. */
static bool edges(const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint16_t* vram = renderer->d.vram;
	const int words = bg->multipalette ? 32 : 16;
	int side, y, i;
	for (side = 0; side < 2; ++side) {
		int full = 0;
		for (y = 0; y < 20; ++y) {
			const int x = side ? (bg->x + 236) >> 3 : (bg->x + 4) >> 3;
			const uint16_t entry = vram[(bg->screenBase >> 1) + ((y + ((bg->y + 4) >> 3)) & 31) * 32 + (x & 31)];
			const uint32_t tile = (bg->charBase >> 1) + (entry & 0x3FF) * words;
			for (i = 0; i < words && tile + words <= 0x8000 && !vram[tile + i]; ++i);
			full += i < words && tile + words <= 0x8000;
		}
		if (full > 5) {
			return true;
		}
	}
	return false;
}

/* A background that goes round: it has scrolled on and its 32 columns are what they were. */
static bool loops(const struct GBAVideoSoftwareRenderer* renderer, int n) {
	static struct {
		uint32_t sum;
		int low, high;
	} seen[4];
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	const int x = (int16_t) bg->fullX;
	uint32_t sum = bg->screenBase;
	int i;
	for (i = 0; i < 0x400; ++i) {
		sum = sum * 31 + vram[i];
	}
	if (sum != seen[n].sum) {
		seen[n].sum = sum;
		seen[n].low = seen[n].high = x;
	}
	seen[n].low = x < seen[n].low ? x : seen[n].low;
	seen[n].high = x > seen[n].high ? x : seen[n].high;
	return seen[n].high - seen[n].low >= 24;
}

/* A layer's entry with nothing on it: 0, or where that tile is a picture, one the screen has; -1 without any. */
static int nothing(const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint16_t* vram = renderer->d.vram;
	const int words = bg->multipalette ? 32 : 16;
	int at, i;
	for (at = -1; at < 0x400; ++at) {
		const uint16_t entry = at < 0 ? 0 : vram[(bg->screenBase >> 1) + at];
		const uint32_t tile = (bg->charBase >> 1) + (entry & 0x3FF) * words;
		for (i = 0; i < words && tile + words <= 0x8000 && !vram[tile + i]; ++i);
		if (i == words) {
			return entry;
		}
	}
	return -1;
}

/* The screen's own piece of a layer, and nothing beside it */
static void bare(struct GBAVideoSoftwareRenderer* renderer, int n, uint16_t* map, uint16_t none) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	const int left = (int16_t) bg->fullX >> 3, right = ((int16_t) bg->fullX + 239) >> 3;
	int x, y;
	for (y = 0; y < 32; ++y) {
		for (x = left - 6; x < left + 37; ++x) {
			const uint16_t entry = x >= left && x <= right ? vram[y * 32 + (x & 31)] : none;
			uint16_t* at = &map[((x & 32) << 5) + y * 32 + (x & 31)];
			if (*at != entry) {
				*at = entry;
				memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
			}
		}
	}
}

/* A sky one screen wide: round again, as VRAM has it, but for the two columns past the screen's edge that a game
 * whose sky stands still never drew. */
static void skyMap(struct GBAVideoSoftwareRenderer* renderer, uint16_t* map) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[3];
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	const int left = (int16_t) bg->fullX >> 3, right = ((int16_t) bg->fullX + 239) >> 3;
	int x, y;
	for (y = 0; y < 32; ++y) {
		for (x = left - 6; x < left + 37; ++x) {
			uint16_t entry = vram[y * 32 + (x & 31)];
			uint16_t* at = &map[((x & 32) << 5) + y * 32 + (x & 31)];
			if (!entry && (x < left || x > right)) {
				entry = vram[y * 32 + ((x < left ? left : right) & 31)];
			}
			if (*at != entry) {
				*at = entry;
				memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
			}
		}
	}
}

/* A sky behind a level that doesn't scroll was drawn for the 240 pixels it shows: beside them it's mirrored, or it
 * would go round where it doesn't join. (The sea under it, scrolled line by line, goes round.) One 512 wide that
 * begins at its left end has nothing before that: mirrored too. */
static void still(struct GBAVideoSoftwareRenderer* renderer) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[3];
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	uint16_t* map = renderer->d.wideMaps[2];
	int x, y;
	for (y = 0; y < 32; ++y) {
		for (x = 0; x < 64; ++x) {
			const uint16_t entry = bg->size & 1 ? (x < 58 ? vram[(x >> 5) * 0x400 + y * 32 + (x & 31)] : vram[y * 32 + 63 - x] ^ 0x400)
			                                    : x < 32 ? vram[y * 32 + x] : vram[y * 32 + 63 - x] ^ 0x400;
			if (map[((x & 32) << 5) + y * 32 + (x & 31)] != entry) {
				map[((x & 32) << 5) + y * 32 + (x & 31)] = entry;
				memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
			}
		}
	}
}

/* Before a frame's first line: the sides of the BGs from the level's own map. The 240 in the middle stay as the
 * game put them in VRAM, and a frame whose VRAM isn't a piece of that map (a menu, a battle) isn't wide. */
/* The screen's rows of tiles where Golden Sun's room ends in the dark on every layer, at its left and right: nothing
 * goes on beside those. Repeated, a room's outer wall with the dark behind it was a row of thin stripes. */
static void ends(const struct GBAVideoSoftwareRenderer* renderer, bool dark[2][21]) {
	int n, side, y, i;
	memset(dark, game->tile == goldenSun, 2 * 21 * sizeof(bool));
	for (n = 1; n < 4 && game->tile == goldenSun; ++n) {
		const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
		const int words = bg->multipalette ? 4 : 2;
		int edge[2];
		if (!(renderer->dispcnt & (0x100 << n))) {
			continue;
		}
		if (!goldenSunRoom(board, renderer, n, &edge[0], &edge[1])) {
			memset(dark, 0, 2 * 21 * sizeof(bool));
			return;
		}
		edge[0] >>= 3;
		edge[1] = ((edge[1] + 7) >> 3) - 1;
		for (side = 0; side < 2; ++side) {
			for (y = 0; y < 21; ++y) {
				const uint16_t entry = goldenSun(board, n, edge[side], ((int16_t) bg->fullY >> 3) + y);
				const uint32_t tile = (bg->charBase >> 1) + (entry & 0x3FF) * words * 8;
				/* (its outermost pixel, the other end of the tile when that is mirrored) */
				const int x = (side == 1) != !!(entry & 0x400) ? 7 : 0;
				for (i = 0; i < 8 && dark[side][y] && tile + words * 8 <= 0x8000; ++i) {
					const uint16_t at = renderer->d.vram[tile + i * words + (bg->multipalette ? x >> 1 : x >> 2)];
					const int color = bg->multipalette ? at >> (x & 1) * 8 & 0xFF : at >> (x & 3) * 4 & 0xF;
					dark[side][y] = !color || !(renderer->d.palette[(bg->multipalette ? 0 : (entry >> 12) * 16) + color] & 0x7FFF);
				}
			}
		}
	}
}

static void maps(struct GBAVideoSoftwareRenderer* renderer) {
	unsigned from = 0;
	bool whole = true, beside = false;
	int n;
	GBAVideoWideStill = 0;
	if (!game || !game->tile || !board || (renderer->dispcnt & 0x87) > 1 || covered(renderer)) {
		return;
	}
	bool dark[2][21];
	ends(renderer, dark);
	for (n = 0; n < 4; ++n) {
		const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
		if (!(renderer->dispcnt & (0x100 << n)) || (game->never & (1 << n)) || (bg->size & 1) || ((renderer->dispcnt & 7) == 1 && n > 1)) {
			continue;
		}
		const int left = (int16_t) bg->fullX >> 3, top = (int16_t) bg->fullY >> 3;
		const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
		uint16_t* map = n ? renderer->d.wideMaps[n - 1] : renderer->d.wideMap0;
		int same = 0, x, y;
		if (game->look) {
			game->look(board, renderer, n);
		}
		for (y = top; y < top + 20; ++y) {
			for (x = left + 1; x < left + 30; ++x) {
				same += vram[(y & 31) * 32 + (x & 31)] == game->tile(board, n, x, y);
			}
		}
		const bool round = (game->must & WHOLE) && loops(renderer, n);
		const bool held = game->look == rowsLook && rows[n].held;
		if (same < (held ? 20 * 29 / 2 : 20 * 29 * 3 / 4) || (n == 3 && game->tile == castleTile && castle[n].width == 8)) {
			if ((game->must & WHOLE)) {
				const int none = edges(renderer, n) ? -1 : nothing(renderer, n);
				if (none >= 0) {
					bare(renderer, n, map, none);
					from |= 1 << n;
				} else if (!round) {
					whole = false;
				}
			} else if (n == 3 && game->tile == castleTile) {
				skyMap(renderer, map);
				from |= 8;
			} else if (blank(renderer, n) || (n > 1 && game->look == exeLook && renderer->bg[n].fullX == renderer->bg[1].fullX && renderer->bg[n].fullY == renderer->bg[1].fullY)) {
				/* nothing on it, or next to nothing: nothing beside it either (its 256 pixels would go round) */
				const int none = game->start == EXE ? nothing(renderer, n) : 0;
				bare(renderer, n, map, none < 0 ? 0 : none);
				from |= 1 << n;
			}
			continue;
		}
		from |= 1 << n;
		const int none = game->start == EXE ? nothing(renderer, n) : 0;
		int first = -0x8000, last = 0x7FFF, lone[2] = { 0, 0 };
		if (game->room && game->room(board, renderer, n, &first, &last)) {
			/* one that ends inside a block is a small one drawn on nothing: nothing it is */
			lone[0] = (first & 15) != 0;
			lone[1] = (last & 15) != 0;
			/* Castlevania's menus: a page of one screen standing at its corner; its frame isn't a room's wall */
			const bool page = game->tile == castleTile && castle[n].width == 8 && !bg->fullX && !bg->fullY;
			first >>= 3;
			last = ((last + 7) >> 3) - 1;
			/* (unless its edge is the same all the way down: then that is what it's drawn on) */
			if (lone[0] || lone[1]) {
				bool plain[2] = { true, true };
				for (y = top + 2; y < top + 20; ++y) {
					plain[0] = plain[0] && game->tile(board, n, first + 1, y) == game->tile(board, n, first + 1, y - 2);
					plain[1] = plain[1] && game->tile(board, n, last - 1, y) == game->tile(board, n, last - 1, y - 2);
				}
				lone[0] = lone[0] && !plain[0];
				lone[1] = lone[1] && !plain[1];
			}
			lone[0] = lone[0] || page;
			lone[1] = lone[1] || page;
		}
		for (y = top; y < top + 21; ++y) {
			for (x = left - 6; x < left + 37; ++x) {
				const bool shown = x >= left && x <= ((int16_t) bg->fullX + 239) >> 3;
				/* past the room is another one: its outermost block again */
				uint16_t entry;
				if (shown) {
					entry = vram[(y & 31) * 32 + (x & 31)];
				} else if ((x < first && (lone[0] || dark[0][y - top])) || (x > last && (lone[1] || dark[1][y - top]))) {
					entry = game->tile(board, n, -1, y);
				} else {
					entry = game->tile(board, n, x < first ? first + (x & 1) : x > last ? last - (~x & 1) : x, y);
				}
				if (!beside && !shown && entry && x >= left - 2 && x < left + 32) {
					const int words = bg->multipalette ? 32 : 16;
					const uint32_t tile = (bg->charBase >> 1) + (entry & 0x3FF) * words;
					int i;
					for (i = 0; i < words && tile + words <= 0x8000 && !beside; ++i) {
						beside = renderer->d.vram[tile + i] != 0;
					}
				}
				if (!entry && !shown && game->start == EXE && none >= 0) { /* (tile 0 is a picture in some) */
					entry = none;
				}
				uint16_t* at = &map[((x & 32) << 5) + (y & 31) * 32 + (x & 31)];
				if (*at != entry) {
					*at = entry;
					memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
				}
			}
		}
	}
	/* the same scene lost for a frame or five (its VRAM behind a fast scroll): the sides as they were, the middle anew */
	static unsigned lastFrom;
	static uint32_t lastScene;
	static int lost;
	uint32_t scene = renderer->dispcnt & 0xF07;
	for (n = 0; n < 4; ++n) {
		scene = scene * 31 + (renderer->dispcnt & (0x100 << n) ? renderer->bg[n].screenBase + renderer->bg[n].charBase : 0);
	}
	bool good = from && whole && (from & game->must & 0xF) == (game->must & 0xF);
	/* a room that ends with the screen: as it is, or someone waiting outside shows in the dark */
	if (game->start == MINISH && !beside) {
		good = false;
	}
	if (good) {
		lastFrom = from;
		lastScene = scene;
		lost = 0;
	} else if ((game->rom || game->tile == sonicTile) && lastFrom && scene == lastScene && ++lost <= 5) {
		for (n = 0; n < 4; ++n) {
			if (lastFrom & (1 << n)) {
				const int left = (int16_t) renderer->bg[n].fullX >> 3, right = ((int16_t) renderer->bg[n].fullX + 239) >> 3;
				const uint16_t* vram = &renderer->d.vram[renderer->bg[n].screenBase >> 1];
				uint16_t* map = n ? renderer->d.wideMaps[n - 1] : renderer->d.wideMap0;
				int x, y;
				for (y = 0; y < 32; ++y) {
					for (x = left; x <= right; ++x) {
						map[((x & 32) << 5) + y * 32 + (x & 31)] = vram[y * 32 + (x & 31)];
					}
				}
			}
		}
		memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
		from = lastFrom;
		good = true;
	} else {
		lastFrom = 0;
	}
	/* Castlevania's menus: a picture as wide as the screen, and no room behind it */
	if (game->tile == castleTile && castle[1].width == 8 && !(renderer->dispcnt & 0xC00)) {
		good = false;
	}
	if (good && game->tile == sonicTile && (renderer->dispcnt & 0x807) == 0x800) {
		/* (one 512 wide that has gone all the way round joins) */
		static int skyAct, skyX;
		static bool joins;
		joins = (joins && skyAct == actOf[1]) || (skyAct == actOf[1] && skyX > 400 && renderer->bg[3].x < 100);
		skyAct = actOf[1];
		skyX = renderer->bg[3].x;
		if (!(renderer->bg[3].size & 1) || !joins) {
			still(renderer);
			GBAVideoWideStill = renderer->bg[3].size & 1 ? 24 : 1;
		}
	}
	if (good) {
		renderer->wideMapLatch = from;
		renderer->wideMapLatchFrames = 1;
		renderer->wideLatchMask = (0x1F & ~game->never);
		renderer->wideLatchFrames = 1;
	}
}

void ydWideFrame(struct mCore* core) {
	if (!game || game->tile) {
		return;
	}
	struct GBA* gba = core->board;
	struct GBAVideoRenderer* renderer = gba->video.renderer;
	const uint16_t dispcnt = gba->memory.io[GBA_REG(DISPCNT)];
	const int mode = dispcnt & 7;
	unsigned mask = 0x10;
	bool wide = false;
	int n;
	if ((dispcnt & 0x80) || mode > 1) {
		return;
	}
	for (n = 0; n < 4; ++n) {
		if (!(dispcnt & (0x100 << n)) || (game->never & (1 << n)) || (mode == 1 && n >= 2)) {
			continue;
		}
		mask |= 1 << n;
		wide = wide || (gba->memory.io[GBA_REG(BG0CNT) + n] & 0x4000);
	}
	if (wide) {
		renderer->writeVideoRegister(renderer, GBA_REG_WIDECNT, 0xA500 | mask);
	}
}
