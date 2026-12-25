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
#include "scenes.h"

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

#ifdef YDWIDE_DEBUG /* (the tests': why a frame isn't wide) */
char ydWideWhy[256];
#define WHY(...) snprintf(ydWideWhy + strlen(ydWideWhy), sizeof(ydWideWhy) - strlen(ydWideWhy), __VA_ARGS__)
#else
#define WHY(...)
#endif

static uint16_t exeTile(const struct GBA* gba, int n, int x, int y);
static bool exeRoom(int n);
static bool exeInside(int n, int x, int y);

/* where tile row y of a map begins, 256 pixels wide: one of 512 lines has its other half in the next screen */
static int rowAt(const struct GBAVideoSoftwareBackground* bg, int y) {
	return (y & 31) * 32 + ((bg->size & 2) && (y & 32) ? 0x400 : 0);
}

/* how many entries on the screen are the map's; 0 once it can't be [need] */
static int rowsSame(const struct GBAVideoSoftwareRenderer* renderer, int n, int need) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const int left = (int16_t) bg->fullX >> 3, top = (int16_t) bg->fullY >> 3;
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	int same = 0, x, y;
	if (exeRoom(n)) {
		/* only what is in the room says anything: at its corner most of the screen is past its edges, where VRAM has what
		 * was there before */
		int inside = 0;
		for (y = top; y < top + 20; ++y) {
			for (x = left + 1; x < left + 30; ++x) {
				if (exeInside(n, x, y)) {
					++inside;
					same += exeTile(board, n, x, y) == vram[rowAt(bg, y) + (x & 31)];
				}
			}
		}
		return inside >= 60 ? same * 580 / inside : 0;
	}
	for (y = top; y < top + 20; ++y) {
		for (x = left + 1; x < left + 30; ++x) {
			const uint32_t i = rows[n].at + y * rows[n].stride + x;
			const uint16_t entry = i < rows[n].size ? rows[n].map[i] : 0;
			same += entry == vram[rowAt(bg, y) + (x & 31)];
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
			changes += vram[rowAt(bg, top + y) + ((left + x) & 31)] != vram[rowAt(bg, top + y) + ((left + x - 1) & 31)];
			changes += vram[rowAt(bg, top + y + 1) + ((left + x) & 31)] != vram[rowAt(bg, top + y + 1) + ((left + x - 1) & 31)];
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
			line[y][x] = vram[rowAt(bg, row + y) + ((left + x) & 31)];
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
	const int fromBefore = rows[n].from, strideBefore = rows[n].stride;
	const uint32_t startBefore = rows[n].start;
	rowsFollow(gba, renderer, n);
	rows[n].from = 0;
	if (rows[n].stride && rows[n].start != ~0U) {
		const int in = (int) (rows[n].at + ((int16_t) renderer->bg[n].fullY >> 3) * rows[n].stride + left - rows[n].start) % rows[n].stride;
		const int stride = rows[n].stride, from = left - (in < 0 ? in + stride : in);
		/* (the screen's left column is in this row of the map, or before it: past the room's left edge, it is the end of the
		 * row above. The room stays where it was; one just found is where more of it is on the screen) */
		if (startBefore == rows[n].start && strideBefore == stride && !((from - fromBefore) % stride) && fromBefore < left + 30 && fromBefore + stride > left) {
			rows[n].from = fromBefore;
		} else {
			const int here = from + stride - left < 30 ? from + stride - left : 30;
			const int next = left + 30 - from - stride < stride ? left + 30 - from - stride : stride;
			rows[n].from = next > here ? from + stride : from;
		}
	}
}

static int nothing(const struct GBAVideoSoftwareRenderer* renderer, int n);

static uint16_t rowsTile(const struct GBA* gba, int n, int x, int y) {
	int c = x - rows[n].from;
	uint16_t flip = 0;
	if (rows[n].stride && (game->must & WHOLE)) {
		/* past the level's end: its last columns mirrored */
		if (c < 0 || c >= rows[n].stride) {
			if (!memcmp(game->code, "A6O", 3)) { /* (a battlefield standing in the sky: nothing, not a piece of it again) */
				const int none = nothing((const struct GBAVideoSoftwareRenderer*) gba->video.renderer, n);
				if (none >= 0) {
					return none;
				}
			}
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

/* The later ones' tiles come after two words, the room's width and height in the first: taken for tiles, each row began
 * with the end of the one above. */
static void exeSkip(int n) {
	if (exeRoom(n) && rows[n].start + 2 < rows[n].size && (rows[n].map[rows[n].start] & 0xFF) == rows[n].stride && rows[n].map[rows[n].start + 1] < 4) {
		rows[n].start += 2;
		rows[n].from += 2;
	}
}

static void exeLook(const struct GBA* gba, const struct GBAVideoSoftwareRenderer* renderer, int n) {
	static bool headed;
	if (n == 1 && headed && exeRoom(1) && (rows[1].map[rows[1].start - 2] & 0xFF) != rows[1].stride) {
		rows[1].stride = rows[2].stride = 0; /* another room where that one was */
		rows[1].start = rows[2].start = ~0U;
	}
	const uint32_t before = rows[1].at;
	const int stride = rows[1].stride;
	rowsLook(gba, renderer, n);
	exeSkip(n);
	if (n == 1) {
		if (!rows[1].stride || rows[1].stride != stride || rows[1].at != before) { /* another room */
			exeHeight = 0;
		}
		headed = exeRoom(1) && rows[1].start >= 2 && (rows[1].map[rows[1].start - 2] & 0xFF) == rows[1].stride && rows[1].map[rows[1].start - 1] < 4;
		if (!exeHeight && headed) {
			exeHeight = rows[1].map[rows[1].start - 2] >> 8; /* (exeSkip's two words) */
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

static bool exeInside(int n, int x, int y) {
	const int c = x - rows[n].from;
	if (c < 0 || c >= rows[n].stride) {
		return false;
	}
	if (exeHeight) {
		const int row = (int) (rows[n].at + y * rows[n].stride + rows[n].from - rows[n].start) / rows[n].stride - (n - 1) * exeHeight;
		return row >= 0 && row < exeHeight;
	}
	return true;
}

static uint16_t exeTile(const struct GBA* gba, int n, int x, int y) {
	if (exeHeight && rows[n].stride && rows[n].start != ~0U) {
		const int row = (int) (rows[n].at + y * rows[n].stride + rows[n].from - rows[n].start) / rows[n].stride - (n - 1) * exeHeight;
		if (row < 0 || row >= exeHeight || x < rows[n].from || x >= rows[n].from + rows[n].stride) {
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
			++many[vram[rowAt(bg, top + y) + ((left + x) & 31)] & 0x3FF];
		}
	}
	marks->count = 0;
	for (most = 1; most <= 16 && marks->count < 24; most *= 2) {
		for (y = 0; y < 20; ++y) {
			for (x = 1; x < 30 && marks->count < 24; ++x) {
				const uint16_t entry = vram[rowAt(bg, top + y) + ((left + x) & 31)];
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
	if (actOf[1] >= 0 && actAt >= 0 && !used[1] && !used[2]) {
		/* high in the sky, next to nothing to tell the act by: the same act, where the camera is (maps() compares it) */
		actX = ram[actAt] >> 3;
		actY = ram[actAt + 1] >> 3;
		return;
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
				block[k] = vram[rowAt(bg, by * 4 + (k >> 2)) + ((bx * 4 + (k & 3)) & 31)];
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

/* The games whose sides are in VRAM: 512-pixel maps. Past a level's end such a map goes round to its other end, and beside a
 * menu it has whatever else was put there: at an end the level's own edge is carried on (mirrored), a menu isn't wide.
 * Where the camera is comes from the scroll, followed from where it was as the scene began. */
static struct Camera {
	bool on, passedRight;
	uint16_t cnt;
	int raw, at, moved, began, least, still; /* (least: the furthest left it has been; still: frames without a move) */
} camera[4];

/* the column where the levels of a game begin: most at 0 */
static int origin(void) {
	static const struct { char code[4]; uint16_t at; } FROM[] = { { "BM3", 264 }, { "BMQ", 264 }, { "AMT", 32 }, { "BMX", 32 }, { "A7K", 8 }, { "BC6", 8 }, { "B9B", 8 }, { "B9C", 8 }, { "BJC", 8 } };
	size_t i;
	for (i = 0; i < sizeof(FROM) / sizeof(*FROM); ++i) {
		if (!memcmp(game->code, FROM[i].code, 3)) {
			return FROM[i].at;
		}
	}
	return 0;
}

static uint16_t vramEntry(const struct GBAVideoSoftwareRenderer* renderer, int n, int x, int y) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const int below = (bg->size & 2) && (y & 32) ? (bg->size & 1 ? 0x800 : 0x400) : 0;
	x &= bg->size & 1 ? 63 : 31;
	return renderer->d.vram[((bg->screenBase >> 1) + below + ((x & 32) << 5) + (y & 31) * 32 + (x & 31)) & 0x7FFF];
}

/* A menu's page, 240 pixels wide: the two columns past its right edge are one thing from top to bottom on every such
 * layer, its own last ones aren't. */
static bool pageLike(const struct GBAVideoSoftwareRenderer* renderer) {
	static bool before;
	bool some = false;
	int n, x, y;
	for (n = 0; n < 4; ++n) {
		const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
		if (!(renderer->dispcnt & (0x100 << n)) || (game->never & (1 << n)) || !(bg->size & 1)) {
			continue;
		}
		if ((bg->x & 511) > 1) {
			return before = false;
		}
		const int top = bg->y >> 3;
		bool plain = true, inside = true;
		for (y = 1; y < 20; ++y) {
			for (x = 30; x < 32; ++x) {
				plain = plain && vramEntry(renderer, n, x, top + y) == vramEntry(renderer, n, 30, top);
			}
			for (x = 27; x < 30; ++x) {
				inside = inside && vramEntry(renderer, n, x, top + y) == vramEntry(renderer, n, 27, top);
			}
		}
		if (!plain) {
			return before = false;
		}
		some = some || !inside;
	}
	/* (nothing on it yet, or no more: as it was) */
	return before = some || before;
}

static bool emptyTile(const struct GBAVideoSoftwareRenderer* renderer, int n, uint16_t entry) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint32_t size = bg->multipalette ? 64 : 32;
	const uint32_t at = (bg->charBase + (entry & 0x3FF) * size) & 0xFFFF;
	uint32_t i;
	for (i = 0; i < size; i += 2) {
		if (renderer->d.vram[((at + i) >> 1) & 0x7FFF]) {
			return false;
		}
	}
	return true;
}

/* Hearts, a score, words: a layer that stands at 0 and is mostly empty, its lower corner too (a level has its ground
 * there). It ends with its screen: where an empty tile of it is (y * 32 + x), or -1 for a layer that isn't one. */
static int wordsOnly(const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const int top = bg->y >> 3;
	int x, y, empty = 0, one = -1, first = 0;
	if (bg->x & 511) {
		return -1;
	}
	for (y = 0; y < 20; ++y) {
		for (x = 0; x < 30; ++x) {
			const bool none = emptyTile(renderer, n, vramEntry(renderer, n, x, top + y));
			if (!none && y >= 17 && x < 2 && (bg->size & 1)) {
				return -1;
			}
			first += !none && !x;
			if (none) {
				++empty;
				one = ((top + y) & 63) * 32 + x;
			}
		}
	}
	/* (something that goes on down its first column is a wall) */
	return empty > (bg->size & 1 ? 360 : 200) && first < (bg->size & 1 ? 6 : 12) ? one : -1;
}

/* Some draw their level only a column or two past the screen: the next is what was there before. The last one drawn, from
 * the screen's first; 0 for all that need nothing of it. */
static int drawnTo(void) {
	static const struct { char code[4]; uint8_t to; } LATE[] = { { "AVY", 31 }, { "BC6", 31 }, { "AMA", 32 } };
	size_t i;
	for (i = 0; i < sizeof(LATE) / sizeof(*LATE); ++i) {
		if (!memcmp(game->code, LATE[i].code, 3)) {
			return LATE[i].to;
		}
	}
	return 0;
}

static void blankBeside(struct GBAVideoSoftwareRenderer* renderer, int n, int blank) {
	uint16_t* map = n ? renderer->d.wideMaps[n - 1] : renderer->d.wideMap0;
	const int top = renderer->bg[n].y >> 3;
	bool changed = false;
	int x, y;
	for (y = top; y < top + 32; ++y) {
		for (x = 0; x < 64; ++x) {
			const uint16_t entry = x < 30 ? vramEntry(renderer, n, x, y) : vramEntry(renderer, n, blank & 31, blank >> 5);
			uint16_t* to = &map[((x & 32) << 5) + (y & 31) * 32 + (x & 31)];
			changed = changed || *to != entry;
			*to = entry;
		}
	}
	if (changed) {
		memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
	}
}

/* A room 256 wide, in the map's first half only: the backmost layer's other half is one thing all over, that isn't on the
 * screen. (Beside it, on the others, is what an earlier room left.) */
static bool halfWide(const struct GBAVideoSoftwareRenderer* renderer) {
	int n, x, y, back = -1;
	for (n = 0; n < 4; ++n) {
		if (camera[n].on && (back < 0 || renderer->bg[n].priority >= renderer->bg[back].priority)) {
			back = n;
		}
	}
	if (back < 0 || camera[back].at < 0 || camera[back].at > 16) {
		return false;
	}
	const int top = renderer->bg[back].y >> 3;
	const uint16_t other = vramEntry(renderer, back, 32, top);
	for (y = top; y < top + 21; ++y) {
		for (x = 0; x < 64; ++x) {
			if ((vramEntry(renderer, back, x, y) == other) != (x >= 32)) {
				return false;
			}
		}
	}
	return true;
}

/* Whether what is past a standing screen's right edge is one tile all the way down that is nowhere on it. */
static bool fillerBeside(const struct GBAVideoSoftwareRenderer* renderer, int n) {
	const int top = renderer->bg[n].y >> 3;
	const uint16_t filler = vramEntry(renderer, n, 30, top);
	int x, y;
	if ((renderer->bg[n].x & 511) || emptyTile(renderer, n, filler)) {
		return false;
	}
	for (y = top; y < top + 20; ++y) {
		for (x = 0; x < 32; ++x) {
			if ((vramEntry(renderer, n, x, y) == filler) != (x >= 30)) {
				return false;
			}
		}
	}
	return true;
}

static void vramMaps(struct GBAVideoSoftwareRenderer* renderer) {
	const int mode = renderer->dispcnt & 7;
	uint32_t place = 0, kind = 0;
	unsigned from = 0;
	bool moved = false, wide = false;
	int n, x, y;
	size_t i;
	GBAVideoWideStill = 0;
	renderer->plainMiddle = true;
	const unsigned split = renderer->midFrame;
	renderer->midFrame = 0;
#ifdef YDWIDE_DEBUG
	ydWideWhy[0] = 0;
#endif
	if ((renderer->dispcnt & 0x80) || mode > 1) {
		memset(camera, 0, sizeof(camera));
		return;
	}
	for (n = 0; n < 4; ++n) {
		const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
		struct Camera* c = &camera[n];
		if (!(renderer->dispcnt & (0x100 << n)) || (mode == 1 && n > 1) || !(bg->size & 1)) {
			c->on = false;
			continue;
		}
		const uint16_t cnt = board->memory.io[GBA_REG(BG0CNT) + n] & 0xFF8C;
		const int raw = (int16_t) bg->fullX;
		const int by = ((raw - c->raw + 256) & 511) - 256;
		place = place * 0x1F1F1 + (cnt | 1 << n);
		if (!c->on || c->cnt != cnt || abs(by) > 24) {
			memset(c, 0, sizeof(*c));
			c->on = true;
			c->cnt = cnt;
			c->at = c->began = c->least = raw;
		} else {
			c->at += by;
			c->moved += abs(by);
			c->still = by ? 0 : c->still + 1;
		}
		c->raw = raw;
		c->least = c->at < c->least ? c->at : c->least;
		if (!(game->never & (1 << n))) {
			wide = true;
			moved = moved || c->moved >= 8;
		}
	}
	if (!wide) {
		return;
	}
	for (i = 0; i < sizeof(SCENES) / sizeof(*SCENES); ++i) {
		if (SCENES[i].scene == place && !memcmp(SCENES[i].code, game->code, 3)) {
			kind = SCENES[i].kind;
		}
	}
	/* (asked anew until something moves: a page may be put up a piece at a time) */
	for (n = 0; n < 4; ++n) {
		camera[n].passedRight = camera[n].passedRight || camera[n].at > (kind == FROM_256 ? 632 : kind > STILL_PAGE ? kind * 8 : 512) - 240;
	}
	bool stands = kind == STILL_PAGE;
	for (n = 0; n < 4 && stands; ++n) {
		stands = !camera[n].on || (game->never & (1 << n)) || ((camera[n].raw & 511) <= 8 && (camera[n].moved < 8 || camera[n].still > 30));
	}
	const bool page = stands || (!moved && pageLike(renderer));
	if (page || kind == PAGE) {
		WHY(" page%d kind%u %08x", page, kind, place);
		return;
	}
	const bool half = halfWide(renderer);
	for (n = 0; n < 4; ++n) {
		const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
		const struct Camera* c = &camera[n];
		if (split & (0x11 << n)) {
			continue;
		}
		if (!c->on && (renderer->dispcnt & (0x100 << n)) && (mode == 0 || n < 2) && !(bg->size & 1)) {
			/* 256 wide, in front of all the level's: words. They would begin again beside themselves */
			bool front = true;
			for (x = 0; x < 4; ++x) {
				front = front && (!camera[x].on || bg->priority * 4 + n < renderer->bg[x].priority * 4 + x);
			}
			const int words = front ? wordsOnly(renderer, n) : -1;
			if (words >= 0) {
				blankBeside(renderer, n, words);
				from |= 1 << n;
			}
			continue;
		}
		if (!c->on || (game->never & (1 << n))) {
			continue;
		}
		/* (a level that begins in the map's second half: only if the scene began there, or it is a place on the way) */
		const int other = kind == FROM_256 || c->began == 256 ? 256 : origin();
		const int begins = c->least >= other && (other < 256 || kind == FROM_256 || c->began < other + 22) ? other : 0;
		const bool atLeft = c->least >= begins && c->at < begins + 22;
		const int words = c->moved ? -1 : wordsOnly(renderer, n);
		const bool filler = !c->moved && fillerBeside(renderer, n);
		const int ends = filler ? 240 : half ? 256 : kind == WHOLE_MAP ? 512 : kind == FROM_256 ? 632 : kind > STILL_PAGE ? kind * 8 : 0; /* (the column of pixels the level ends at) */
		const bool atRight = ends && (filler || half ? c->at <= 16 : !c->passedRight) && c->at > ends - 240 - 22;
		if (words >= 0) {
			blankBeside(renderer, n, words);
			from |= 1 << n;
			continue;
		}
		const int past = drawnTo();
		const bool late = past != 0;
		const int known = (bg->x >> 3) + past;
		if (!atLeft && !atRight && !late) {
			continue;
		}
		uint16_t* map = n ? renderer->d.wideMaps[n - 1] : renderer->d.wideMap0;
		const int top = bg->y >> 3, first = begins >> 3;
		bool changed = false;
		for (y = top; y < top + 32; ++y) {
			for (x = 0; x < 64; ++x) {
				int in = x;
				uint16_t flip = 0;
				if (atLeft && ((first - 1 - x) & 63) < 4) { /* (what is before the level) */
					in = first + ((first - 1 - x) & 63);
					flip = 0x400;
				} else if (atRight && ((x - ends / 8) & 63) < 4) {
					in = ends / 8 - 1 - ((x - ends / 8) & 63);
					flip = 0x400;
				}
				if (late && !atRight && ((x - known - 1) & 63) < 2) {
					in = known - ((x - known - 1) & 63);
					flip = 0x400;
				}
				const uint16_t entry = vramEntry(renderer, n, in, y) ^ flip;
				uint16_t* to = &map[((x & 32) << 5) + (y & 31) * 32 + (x & 31)];
				if (*to != entry) {
					*to = entry;
					changed = true;
				}
			}
		}
		if (changed) {
			memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
		}
		from |= 1 << n;
	}
	if (from) {
		renderer->wideMapLatch = from;
		renderer->wideMapLatchFrames = 1;
	}
	WHY(" ok %08x", place);
	renderer->wideLatchMask = 0x1F & ~game->never;
	renderer->wideLatchFrames = 1;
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
		} else {
			board = core->board;
			memset(camera, 0, sizeof(camera));
			GBAVideoWideMaps = vramMaps;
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
			const uint16_t entry = renderer->d.vram[(bg->screenBase >> 1) + rowAt(bg, y + (bg->y >> 3)) + ((x + (bg->x >> 3)) & 31)];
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
			if (vram[rowAt(bg, y) + (x & 31)]) {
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
			const uint16_t entry = vram[(bg->screenBase >> 1) + rowAt(bg, y + ((bg->y + 4) >> 3)) + (x & 31)];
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
	for (i = 0; i < (bg->size & 2 ? 0x800 : 0x400); ++i) {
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
	const int top = (int16_t) bg->fullY >> 3;
	int x, y;
	for (y = 0; y < 32; ++y) {
		for (x = left - 6; x < left + 37; ++x) {
			const uint16_t entry = x >= left && x <= right ? vram[rowAt(bg, top + ((y - top) & 31)) + (x & 31)] : none;
			uint16_t* at = &map[((x & 32) << 5) + y * 32 + (x & 31)];
			if (*at != entry) {
				*at = entry;
				memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
			}
		}
	}
}

/* The screen's own piece of a layer, and beside it its outermost columns mirrored: for one whose map isn't found (a
 * sky, a haze) behind or before a level that is. Nothing the game didn't mean to be seen shows, and it moves on. */
static void mirrored(struct GBAVideoSoftwareRenderer* renderer, int n, uint16_t* map) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	const int left = (int16_t) bg->fullX >> 3, right = ((int16_t) bg->fullX + 239) >> 3;
	const int top = (int16_t) bg->fullY >> 3;
	int x, y;
	for (y = 0; y < 32; ++y) {
		for (x = left - 6; x < left + 37; ++x) {
			const int from = x < left ? 2 * left - 1 - x : x > right ? 2 * right + 1 - x : x;
			const uint16_t entry = vram[rowAt(bg, top + ((y - top) & 31)) + (from & 31)] ^ (from != x ? 0x400 : 0);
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

static uint16_t vramEntry(const struct GBAVideoSoftwareRenderer* renderer, int n, int x, int y);

/* A 512-pixel layer drawn only [past] columns from the screen's first: the two after it are what was there before; the
 * last ones drawn again, mirrored. */
static void lateSide(struct GBAVideoSoftwareRenderer* renderer, int n, int past) {
	uint16_t* map = n ? renderer->d.wideMaps[n - 1] : renderer->d.wideMap0;
	const int top = renderer->bg[n].y >> 3, known = (renderer->bg[n].x >> 3) + past;
	int x, y;
	for (y = top; y < top + 32; ++y) {
		for (x = 0; x < 64; ++x) {
			const int over = (x - known - 1) & 63;
			const uint16_t entry = over < 4 ? vramEntry(renderer, n, known - over, y) ^ 0x400 : vramEntry(renderer, n, x, y);
			uint16_t* to = &map[((x & 32) << 5) + (y & 31) * 32 + (x & 31)];
			if (*to != entry) {
				*to = entry;
				memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
			}
		}
	}
}

/* The rest of a found layer's map, off the screen by the scroll the frame begins with: where the game scrolls it elsewhere
 * part way down (a score above, the track below) it is seen. What VRAM has, its columns past the screen mirrored. */
static void restOf(struct GBAVideoSoftwareRenderer* renderer, int n) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
	const uint16_t* vram = &renderer->d.vram[bg->screenBase >> 1];
	uint16_t* map = n ? renderer->d.wideMaps[n - 1] : renderer->d.wideMap0;
	const int left = (int16_t) bg->fullX >> 3, right = ((int16_t) bg->fullX + 239) >> 3, top = (int16_t) bg->fullY >> 3;
	int x, y;
	for (y = top; y < top + 32; ++y) {
		for (x = left - 16; x < left + 48; ++x) {
			if (y < top + 21 && x >= left - 6 && x < left + 37) {
				continue;
			}
			uint16_t entry = vram[rowAt(bg, y) + (x & 31)];
			if (y >= top + 21 && ((x < left && x >= left - 6) || (x > right && x < left + 37))) {
				entry = vram[rowAt(bg, y) + ((x < left ? 2 * left - 1 - x : 2 * right + 1 - x) & 31)] ^ 0x400;
			}
			uint16_t* at = &map[((x & 32) << 5) + (y & 31) * 32 + (x & 31)];
			if (*at != entry) {
				*at = entry;
				memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
			}
		}
	}
}

static void maps(struct GBAVideoSoftwareRenderer* renderer) {
	unsigned from = 0, found = 0, missing = 0;
	bool beside = false;
	int n;
	GBAVideoWideStill = 0;
	renderer->plainMiddle = true;
#ifdef YDWIDE_DEBUG
	ydWideWhy[0] = 0;
#endif
	if (!game || !game->tile || !board || (renderer->dispcnt & 0x87) > 1 || covered(renderer)) {
		return;
	}
	if (!memcmp(game->code, "B8K", 3) && !(renderer->dispcnt & 0x800)) {
		return; /* (its games within the game, now and then taken for a level: a level has the sky, BG3) */
	}
	bool dark[2][21];
	ends(renderer, dark);
	/* the scene, and the layers found in it a frame ago: those are let off with less, or they'd come and go at the limit */
	static unsigned foundBefore;
	static uint32_t sceneBefore;
	uint32_t scene = renderer->dispcnt & 0xF07;
	for (n = 0; n < 4; ++n) {
		scene = scene * 31 + (renderer->dispcnt & (0x100 << n) ? renderer->bg[n].screenBase + renderer->bg[n].charBase : 0);
	}
	if (scene != sceneBefore) {
		sceneBefore = scene;
		foundBefore = 0;
	}
	for (n = 0; n < 4; ++n) {
		const struct GBAVideoSoftwareBackground* bg = &renderer->bg[n];
		if ((renderer->dispcnt & (0x100 << n)) && (bg->size & 1) && !memcmp(game->code, "AJW", 3)) {
			lateSide(renderer, n, 30);
			from |= 1 << n;
			continue;
		}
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
				same += vram[rowAt(bg, y) + (x & 31)] == game->tile(board, n, x, y);
			}
		}
		if (same < 20 * 29 * 3 / 4 && game->look == rowsLook && rows[n].stride && rows[n].start != ~0U && rowsAgree(renderer, n)) {
			/* the map is right, only not where its rows begin (another level's): they begin somewhere unknown */
			rows[n].start = ~0U;
			rows[n].from = 0;
			same = 0;
			for (y = top; y < top + 20; ++y) {
				for (x = left + 1; x < left + 30; ++x) {
					same += vram[rowAt(bg, y) + (x & 31)] == game->tile(board, n, x, y);
				}
			}
		}
		if (game->look == exeLook && exeRoom(n)) {
			same = rowsSame(renderer, n, 0);
		}
		const bool round = (game->must & WHOLE) && loops(renderer, n);
		const bool held = (game->look == rowsLook && rows[n].held) || (game->look != exeLook && (foundBefore & (1 << n)));
		if (same < (held ? 20 * 29 * 2 / 5 : 20 * 29 * 3 / 4) || (n == 3 && game->tile == castleTile && castle[n].width == 8)) {
			if ((game->must & WHOLE)) {
				const int none = edges(renderer, n) ? -1 : nothing(renderer, n);
				if (none >= 0) {
					bare(renderer, n, map, none);
					from |= 1 << n;
				} else if (!round) {
					missing |= 1 << n;
					WHY(" bg%d:%d/580 stride%d", n, same, rows[n].stride);
				}
			} else if (n == 3 && game->tile == castleTile) {
				skyMap(renderer, map);
				from |= 8;
			} else if (blank(renderer, n) || (n > 1 && game->look == exeLook && renderer->bg[n].fullX == renderer->bg[1].fullX && renderer->bg[n].fullY == renderer->bg[1].fullY)) {
				/* nothing on it, or next to nothing: nothing beside it either (its 256 pixels would go round) */
				const int none = game->start == EXE ? nothing(renderer, n) : 0;
				bare(renderer, n, map, none < 0 ? 0 : none);
				from |= 1 << n;
			} else if (game->must & (1 << n)) {
				missing |= 1 << n;
				WHY(" bg%d:%d/580 at %d,%d v%04x %04x %04x m%04x %04x %04x", n, same, bg->fullX, bg->fullY, vram[((top+10)&31)*32+((left+10)&31)], vram[((top+18)&31)*32+((left+16)&31)], vram[((top+19)&31)*32+((left+16)&31)], game->tile(board,n,left+10,top+10), game->tile(board,n,left+16,top+18), game->tile(board,n,left+16,top+19));
			}
			continue;
		}
		from |= 1 << n;
		found |= 1 << n;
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
		/* what is beyond a room: the map's nothing, where that is one (Mario Tennis' and Golf's is a pattern) */
		int beyond = game->tile(board, n, -1, top + 2);
		if (game->tile == goldenSun && !emptyTile(renderer, n, beyond)) {
			beyond = nothing(renderer, n);
		}
		const int right = ((int16_t) bg->fullX + 239) >> 3;
		for (y = top; y < top + 21; ++y) {
			/* a row the map hasn't got as the screen has it (the track over the stands): its own edges, mirrored */
			bool own = true;
			if (game->look == rowsLook && (bg->x > 7 || bg->y > 15)) { /* (one that stands at its corner is words: nothing beside them) */
				int agree = 0;
				for (x = left + 1; x < left + 30; ++x) {
					agree += vram[rowAt(bg, y) + (x & 31)] == game->tile(board, n, x, y);
				}
				own = agree >= 18;
			}
			for (x = left - 6; x < left + 37; ++x) {
				const bool shown = x >= left && x <= right;
				/* past the room is another one: its outermost block again */
				uint16_t entry;
				if (shown) {
					entry = vram[rowAt(bg, y) + (x & 31)];
				} else if (!own) {
					entry = vram[rowAt(bg, y) + ((x < left ? 2 * left - 1 - x : 2 * right + 1 - x) & 31)] ^ 0x400;
				} else if ((x < first && (lone[0] || dark[0][y - top])) || (x > last && (lone[1] || dark[1][y - top]))) {
					entry = beyond >= 0 ? beyond : game->tile(board, n, x < first ? first + (x & 1) : last - (~x & 1), y);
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
	for (n = 0; n < 4; ++n) {
		if (found & (1 << n)) {
			restOf(renderer, n);
		}
	}
	/* the same scene lost for a frame or five (its VRAM behind a fast scroll): the sides as they were, the middle anew */
	static unsigned lastFrom;
	static uint32_t lastScene;
	static int lost;
	foundBefore = found;
	bool good = game->must ? found != 0 : from != 0;
	/* (a layer that blinks, off every fifth frame, was the one the level was known by) */
	static int since = 99;
	since = good ? 0 : since < 99 ? since + 1 : 99;
	good = good || ((game->must & WHOLE) && from && since <= 2);
	/* a menu or a title: everything stands at 0, and not all of it is on a map (what is may be an empty layer) */
	if (missing && ((game->must & WHOLE) || game->start == EXE)) {
		bool stands = true;
		for (n = 0; n < 4; ++n) {
			stands = stands && (!(renderer->dispcnt & (0x100 << n)) || (!renderer->bg[n].x && !renderer->bg[n].y));
		}
		good = good && !stands;
	}
	WHY(" %s from%x found%x missing%x must%x", good ? "ok" : "no", from, found, missing, game->must);
	/* the layers that weren't found, beside one that was */
	for (n = 0; n < 4 && good; ++n) {
		if (missing & (1 << n)) {
			uint16_t* map = n ? renderer->d.wideMaps[n - 1] : renderer->d.wideMap0;
			bool front = false;
			int m;
			for (m = 0; m < 4; ++m) {
				front = front || ((found & (1 << m)) && renderer->bg[n].priority * 4 + n < renderer->bg[m].priority * 4 + m);
			}
			/* (one that stands still before the level is the game's words and numbers: they end with its screen) */
			const int none = front && !renderer->bg[n].x && !renderer->bg[n].y ? nothing(renderer, n) : -1;
			if (none >= 0) {
				bare(renderer, n, map, none);
			} else {
				mirrored(renderer, n, map);
			}
			from |= 1 << n;
		}
	}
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
				const int top = (int16_t) renderer->bg[n].fullY >> 3;
				int x, y;
				for (y = 0; y < 32; ++y) {
					for (x = left; x <= right; ++x) {
						map[((x & 32) << 5) + y * 32 + (x & 31)] = vram[rowAt(&renderer->bg[n], top + ((y - top) & 31)) + (x & 31)];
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
	(void) core; /* (all of it is done as the frame's first line is drawn: GBAVideoWideMaps) */
}

/* The sides of a frame that isn't wide (a menu, a title, a battle drawn for 240 pixels): the picture's own edges carried
 * on, soft and dim, rather than two black bars that come and go with the level; and a change from one to the other goes
 * over some frames. [width]: the columns of a side. */
#define SOFT_STEPS 10
#define CELL 4

#ifdef COLOR_16_BIT /* (libretro's buffer: 5 6 5) */
static uint32_t spread(mColor p) {
	const uint32_t a = p & 0x1F, b = p >> 5 & 0x3F, c = p >> 11 & 0x1F;
	return (a << 3 | a >> 2) | (b << 2 | b >> 4) << 8 | (c << 3 | c >> 2) << 16;
}
static mColor packed(uint32_t p) {
	return (p >> 3 & 0x1F) | (p >> 10 & 0x3F) << 5 | (p >> 19 & 0x1F) << 11;
}
#else
#define spread(P) ((P) & 0xFFFFFF)
#define packed(P) ((P) | alpha)
#endif

void ydWideSides(struct mCore* core, mColor* pixels, size_t stride, int width) {
	static uint32_t side[2][GBA_VIDEO_VERTICAL_PIXELS][32]; /* as last shown */
	static int step; /* 0: the level's own; SOFT_STEPS: soft */
	static const struct GBA* of;
	struct GBA* gba = core->board;
	struct GBAVideoSoftwareRenderer* renderer = (struct GBAVideoSoftwareRenderer*) gba->video.renderer;
	uint32_t cell[2][GBA_VIDEO_VERTICAL_PIXELS / CELL + 1][32 / CELL + 2][3];
	const int right = width + GBA_VIDEO_HORIZONTAL_PIXELS;
	int s, x, y, c;
	if (width <= 0 || width > 32) {
		return;
	}
	const uint32_t alpha = (uint32_t) pixels[width] & 0xFF000000; /* (32-bit pixels: as the picture's) */
	(void) alpha;
	renderer->sideFade = 0;
	if (of != gba) {
		of = gba;
		step = 0;
		memset(side, 0, sizeof(side));
	}
	bool wide = renderer->xOrigin > 0;
	/* What the wide drawing made of the middle isn't what the game shows there (the renderer has put that right): the sides
	 * are no better. A few pixels are a sprite or a far layer's line. */
	if (wide && renderer->plainMiddle) {
		int wrong = 0;
		for (y = 0; y < GBA_VIDEO_VERTICAL_PIXELS; ++y) {
			wrong += renderer->wideWrong[y];
		}
		wide = wrong < GBA_VIDEO_HORIZONTAL_PIXELS * GBA_VIDEO_VERTICAL_PIXELS / 25;
	}
	if (wide && !step) {
		for (y = 0; y < GBA_VIDEO_VERTICAL_PIXELS; ++y) {
			for (x = 0; x < width; ++x) {
				side[0][y][x] = spread(pixels[y * stride + x]);
				side[1][y][x] = spread(pixels[y * stride + right + x]);
			}
		}
		return;
	}
	if (wide) {
		/* from the soft ones to the level's: what the renderer drew is needed again next frame */
		--step;
		for (y = 0; y < GBA_VIDEO_VERTICAL_PIXELS; ++y) {
			for (s = 0; s < 2; ++s) {
				mColor* row = &pixels[y * stride + (s ? right : 0)];
				for (x = 0; x < width; ++x) {
					const uint32_t real = spread(row[x]);
					uint32_t mixed = 0;
					for (c = 0; c < 24; c += 8) {
						const int a = side[s][y][x] >> c & 0xFF, b = real >> c & 0xFF;
						mixed |= (uint32_t) (b + (a - b) * step / (step + 1)) << c;
					}
					side[s][y][x] = mixed;
					row[x] = packed(mixed);
				}
			}
		}
		memset(renderer->scanlineDirty, 0xFF, sizeof(renderer->scanlineDirty));
		return;
	}
	const int cells = (width + CELL - 1) / CELL;
	for (s = 0; s < 2; ++s) {
		for (y = 0; y <= GBA_VIDEO_VERTICAL_PIXELS / CELL; ++y) {
			for (x = 0; x < cells + 1; ++x) {
				/* (from its edge inwards, each cell the mean of two across and two down) */
				uint32_t sum[3] = { 0, 0, 0 };
				int i, j, n = 0;
				for (j = -CELL; j < CELL; j += 2) {
					const int py = y * CELL + j < 0 ? 0 : y * CELL + j > 159 ? 159 : y * CELL + j;
					for (i = -CELL; i < CELL; i += 2) {
						const int in = x * CELL + i < 0 ? 0 : x * CELL + i;
						const uint32_t p = spread(pixels[py * stride + (s ? right - 1 - in : width + in)]);
						sum[0] += p & 0xFF;
						sum[1] += p >> 8 & 0xFF;
						sum[2] += p >> 16 & 0xFF;
						++n;
					}
				}
				for (c = 0; c < 3; ++c) {
					cell[s][y][x][c] = sum[c] / n;
				}
			}
		}
	}
	if (step < SOFT_STEPS) {
		++step;
	}
	for (y = 0; y < GBA_VIDEO_VERTICAL_PIXELS; ++y) {
		const int cy = y / CELL, fy = y % CELL;
		for (s = 0; s < 2; ++s) {
			for (x = 0; x < width; ++x) {
				const int in = s ? x : width - 1 - x, cx = in / CELL, fx = in % CELL;
				/* (dimmer the further out: 50 % beside the picture, 28 % at the edge) */
				const int light = 128 - 56 * in / width;
				uint32_t out = 0;
				for (c = 0; c < 3; ++c) {
					const int a = cell[s][cy][cx][c] * (CELL - fx) + cell[s][cy][cx + 1][c] * fx;
					const int b = cell[s][cy + 1][cx][c] * (CELL - fx) + cell[s][cy + 1][cx + 1][c] * fx;
					int v = (a * (CELL - fy) + b * fy) * light / (CELL * CELL * 256);
					if (step < SOFT_STEPS) {
						const int before = side[s][y][x] >> (c * 8) & 0xFF;
						v = before + (v - before) / (SOFT_STEPS - step + 1);
					}
					out |= (uint32_t) v << (c * 8);
				}
				side[s][y][x] = out;
				pixels[y * stride + (s ? right : 0) + x] = packed(out);
			}
		}
	}
}
