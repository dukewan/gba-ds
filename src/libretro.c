/* GBA DS as a libretro core (discussion #75): the game and its second screen
 * in one frame, the two screens stacked, each 480 x 320. The second screen is
 * the module's (second.c, hud.c): this file makes its calls in the app's
 * order, as docs/LIBRETRO.md gives them and tools/second_driver.c makes them,
 * and keeps the pictures its hooks hand over. tools/libretro_host.c runs it
 * against the app's traces through three test hooks (below). */
#include "libretro_core_options.h"
#include "hud.h"
#include "logo.h"
#include "second.h"
#include "toggle.h"
#include "poke.h"  /* (游典) */
#include "touch.h" /* (游典) */
#include "twins.h" /* (游典: tallLive, tallTop, tallBot) */
#include <libretro.h>
#include <pthread.h>
#ifdef __ANDROID__
#include <dlfcn.h> /* (游典: core_state_dir) */
#endif
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG /* (游典) 游典图鉴's logos: PNG, JPEG or WebP (core_logo_read) */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_image.h"
#pragma GCC diagnostic pop
#include "src/webp/decode.h"

#define CORE_W (GBA_W * 2) /* two pixels to a GBA pixel */
#define CORE_H (GBA_H * 4) /* the two screens stacked */
#define CORE_HALF (CORE_H / 2)
/* (游典) The Pokémon games' lower half (src/poke.c's pages, drawn at 480 wide): as tall as the lower screen's
 * shape asks, 320 to 640 — the frontend says that screen's size (the variable gbads_lower_size, "WxH": not one
 * of the core's options, 游典 answers it). Other games' is CORE_HALF. The frame is CORE_HALF + lowH tall. */
#define LOW_MAX 640
static bool pokeHi; /* the game has 游典's Pokémon pages (poke_supported) */
static int lowH = CORE_HALF;
#define FRAME_H (CORE_HALF + lowH)
/* (游典) GBA widescreen (src/wide): the frame is wider by the game's sides at 2x; the lower half keeps its 480 in the
 * middle of it, black beside, and the player shows only those. */
#define WIDE_MOST 22
#define CORE_W_MAX (CORE_W + 4 * WIDE_MOST)
static int coreW = CORE_W;
static int putH = CORE_HALF; /* (core_put's half: its height) */
#define CORE_SAVE_SIZE 0x20000 /* GBA_SIZE_FLASH1M: the largest battery save */
#define CORE_BLOCK_IN_STATES 0 /* (游典: see core_block) */
#define CORE_COPY_HEAD 20      /* room for the header of a state for run-ahead's second instance */

static retro_environment_t envCb;
static retro_video_refresh_t videoCb;
static retro_audio_sample_t audioCb;
static retro_audio_sample_batch_t audioBatchCb;
static retro_input_poll_t inputPollCb;
static retro_input_state_t inputStateCb;
static retro_log_printf_t logCb;

static Emu emu;
static Config cfg;
static bool loaded, looping; /* a game is open; its first frame has run (second_loop_start) */
static char* romPath;        /* the game's path, which the module opens its copies from */
static char stateDir[512];   /* the save folder's gba-ds folder ("": none) */

/* the test hooks' Config and trace folder, for the next game */
static Config testCfg;
static bool testCfgSet;
static char* testTrace;

/* the last picture each hook handed over (cap: pixels allocated) */
typedef struct {
	uint32_t* px;
	int w, h;
	size_t cap;
} CorePic;
static CorePic mapPic, hudPic, combatPic; /* map: present's and presentGba's */
static uint32_t* idlePx;                  /* second_idle_picture's */
static int idleKind, idleW, idleH, idleSub;
static uint32_t framePx[CORE_W_MAX * (CORE_HALF + LOW_MAX)]; /* the frame, when the frontend lends none */
static int shownKind;                     /* the last frame's second screen (SHOWN_*), dimmed or not */
static bool shownDim;
static bool viewsCleared; /* the frontend presents no views, and the map is cleared */
static unsigned audioRate; /* the sample rate the frontend was last told (the game's at load: a copy isn't asked) */

/* the battery save (RETRO_MEMORY_SAVE_RAM), and whether the game has it yet */
static uint8_t saveRam[CORE_SAVE_SIZE];
static bool saveGiven;
static void core_attach_save(void);

/* the state size, fixed from the first ask until the game is unloaded (0:
 * not asked yet); a player's load the module isn't told of until the next
 * frame, and its block (malloc'd; NULL: none) */
static size_t stateSize;
static bool loadPending;
static uint8_t* loadBlock;
static size_t loadN;

/* Run-ahead's second instance (RUNAHEAD_SAME_BINARY: RetroArch runs a copy of
 * the core and loads the first one's state into it when the input changes).
 * The copy runs a second screen of its own, told only of the player's loads
 * and resets: such a state is this header, the block when one of those came
 * since the last such state (or a copy may be new: see core_copy_save), then
 * the game's alone. loadCounter: the player's loads and resets so far,
 * loadKind the last one's (COPY_LOAD, COPY_RESET). The first instance made
 * one (copySaved; copySent: loadCounter then; copyHasBlock: one since the
 * game began, and since its last RUNAHEAD_SAME_INSTANCE state); the copy
 * loaded one before it made any (copyLatched), and from then on follows
 * copyCounter, the first instance's count; copyReset: a reset to make in its
 * next frame. */
typedef struct {
	char magic[4]; /* "GDSR" */
	uint32_t version, counter, kind, blockN;
} CoreCopyHead;
_Static_assert(sizeof(CoreCopyHead) == CORE_COPY_HEAD, "the second instance's header");
enum { COPY_NONE, COPY_LOAD, COPY_RESET };
static uint32_t loadCounter, loadKind, copySent, copyCounter;
static bool copySaved, copyHasBlock, copyLatched, copyReset;
static bool loadStart; /* (the load held is the copy's block alone: put back as at the start) */

static const MapProfile* pickProf; /* a compilation's profile (pick), else NULL */

/* the extracted logo: its file in the module's folder ("": no folder),
 * decoded once and kept until the game is unloaded; logo_generation() as
 * last read; whether the game has its logo (at load, or since logo_changed) */
static char logoPng[1024];
static uint8_t* logoPx;
static int logoW, logoH;
static int logoSub = 1; /* (游典) the frontend's logo: its pixels per GBA pixel, core_logo_decode */
static uint32_t logoGen;
static bool logoShown;

/* the frontend's cheats, by index */
typedef struct {
	char* code;
	bool on;
} CoreCheat;
static CoreCheat* cheats;
static size_t cheatN;

/* the options read again during the game, as last read */
static struct {
	bool map, swap, views;
	int mapInterval, solar;
} coreOpts;

/* the RetroPad's buttons as the GBA's keys */
static const struct {
	unsigned id;
	uint32_t key;
	const char* name;
} coreButtons[] = {
	{ RETRO_DEVICE_ID_JOYPAD_B, K_B, "B" },
	{ RETRO_DEVICE_ID_JOYPAD_A, K_A, "A" },
	{ RETRO_DEVICE_ID_JOYPAD_SELECT, K_SELECT, "Select" },
	{ RETRO_DEVICE_ID_JOYPAD_START, K_START, "Start" },
	{ RETRO_DEVICE_ID_JOYPAD_RIGHT, K_RIGHT, "D-Pad Right" },
	{ RETRO_DEVICE_ID_JOYPAD_LEFT, K_LEFT, "D-Pad Left" },
	{ RETRO_DEVICE_ID_JOYPAD_UP, K_UP, "D-Pad Up" },
	{ RETRO_DEVICE_ID_JOYPAD_DOWN, K_DOWN, "D-Pad Down" },
	{ RETRO_DEVICE_ID_JOYPAD_R, K_R, "R" },
	{ RETRO_DEVICE_ID_JOYPAD_L, K_L, "L" },
};
#define CORE_BUTTONS (sizeof(coreButtons) / sizeof(coreButtons[0]))

static void core_log(enum retro_log_level level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void core_log(enum retro_log_level level, const char* fmt, ...) {
	char msg[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (logCb) logCb(level, "%s", msg);
	else fputs(msg, stderr);
}

/* an option's value (its default when the frontend gives none) */
static const char* core_option(const char* key) {
	struct retro_variable v = { key, NULL };
	if (envCb(RETRO_ENVIRONMENT_GET_VARIABLE, &v) && v.value) return v.value;
	for (size_t i = 0; core_option_defs[i].key; ++i)
		if (!strcmp(core_option_defs[i].key, key)) return core_option_defs[i].default_value;
	return "";
}
static bool core_option_is(const char* key, const char* value) {
	return !strcmp(core_option(key), value);
}

/* ---- The module's hooks */
static void core_keep(CorePic* p, const uint32_t* px, int w, int h) {
	size_t n = (size_t) w * h;
	if (!px || w <= 0 || h <= 0) return;
	if (n > p->cap) {
		uint32_t* b = realloc(p->px, n * sizeof(*b));
		if (!b) return;
		p->px = b, p->cap = n;
	}
	memcpy(p->px, px, n * sizeof(*px));
	p->w = w, p->h = h;
}
static void core_pic_free(CorePic* p) {
	free(p->px);
	*p = (CorePic) { 0 };
}
static void core_present(const uint32_t* px) { core_keep(&mapPic, px, sec.mapW, sec.mapH); }
static void core_present_gba(const uint32_t* px) { core_keep(&mapPic, px, GBA_W, GBA_H); }
static void core_present_hud(const uint32_t* canvas) { core_keep(&hudPic, canvas, HUD_CW, HUD_CH); }
static void core_present_combat(const uint32_t* px) { core_keep(&combatPic, px, sec.mapW, sec.mapH); }
static bool core_has_combat(void) { return hud.combatProf != NULL; }
static void core_save_bmp(const uint32_t* px, int w, int h, const char* path) { (void) px, (void) w, (void) h, (void) path; }

/* (游典) a logo's RGBA pixels (stbi_image_free's): PNG or JPEG by stb_image, WebP (told by its contents, as
 * image.c does; 游典图鉴 serves some logos as WebP under any name) by libwebp's decoder, as the old core did */
static uint8_t* core_logo_read(const char* path, int* w, int* h) {
	int n;
	uint8_t* px = stbi_load(path, w, h, &n, 4);
	if (px) return px;
	FILE* f = fopen(path, "rb");
	if (!f) return NULL;
	uint8_t* b = NULL;
	long sz = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
	if (sz >= 12 && sz < (16L << 20) && !fseek(f, 0, SEEK_SET) && (b = malloc((size_t) sz)) && fread(b, 1, (size_t) sz, f) != (size_t) sz) free(b), b = NULL;
	fclose(f);
	if (!b) return NULL;
	if (!memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4)) {
		uint8_t* wp = WebPDecodeRGBA(b, (size_t) sz, w, h);
		if (wp && (px = malloc((size_t) *w * *h * 4))) memcpy(px, wp, (size_t) *w * *h * 4);
		WebPFree(wp);
	}
	free(b);
	return px;
}

static bool core_logo_decode(void) {
	if (!logoPx && logoPng[0]) {
		logoPx = core_logo_read(logoPng, &logoW, &logoH);
		/* (游典) the frontend's logo (core_take_logo) comes at full resolution (游典图鉴's, ~800 wide): at
		 * most 200 x 100 GBA pixels, as the old core showed it; the extracted one is a GBA pixel each */
		logoSub = 1;
		if (logoPx && strstr(logoPng, "-own.png")) {
			int a = (logoW + 199) / 200, b = (logoH + 99) / 100;
			logoSub = a > b ? a : b;
			if (logoSub < 1) logoSub = 1;
		}
	}
	return logoPx != NULL;
}
static bool core_logo_load(LogoPic* p, int* sub) {
	if (!core_logo_decode()) return false;
	*p = (LogoPic) { logoPx, logoW, logoH, logoW * 4, NULL };
	*sub = logoSub;
	return true;
}
static void core_logo_free(LogoPic* p) { (void) p; } /* (kept until the game is unloaded) */

static void core_idle_picture(void) {
	free(idlePx);
	idleKind = second_idle_picture(&idlePx, &idleW, &idleH, &idleSub);
	/* (游典) a picture at more than 2 pixels a GBA pixel (the app's logo, ~800 wide: 4 or 5) to the half's 2, each
	 * pixel the average of its area: core_draw puts the idle picture at 2 / sub, whole steps only (0 drew nothing) */
	if (idlePx && idleSub > 2 && idleW > 0 && idleH > 0) {
		int w = GBA_W * 2, h = GBA_H * 2;
		uint32_t* out = malloc((size_t) w * h * 4);
		if (out) {
			for (int y = 0; y < h; ++y) {
				int y0 = y * idleH / h, y1 = (y + 1) * idleH / h;
				if (y1 <= y0) y1 = y0 + 1;
				for (int x = 0; x < w; ++x) {
					int x0 = x * idleW / w, x1 = (x + 1) * idleW / w;
					if (x1 <= x0) x1 = x0 + 1;
					uint32_t sum[4] = { 0 }, n = 0;
					for (int sy = y0; sy < y1; ++sy)
						for (int sx = x0; sx < x1; ++sx, ++n) {
							uint32_t p = idlePx[(size_t) sy * idleW + sx];
							for (int c = 0; c < 4; ++c) sum[c] += p >> (c * 8) & 0xFF;
						}
					uint32_t q = 0;
					for (int c = 0; c < 4; ++c) q |= (sum[c] / n) << (c * 8);
					out[(size_t) y * w + x] = q;
				}
			}
			free(idlePx);
			idlePx = out, idleW = w, idleH = h, idleSub = 2;
		}
	}
}

static int make_dir(const char* path) {
#ifdef _WIN32
	return _mkdir(path); /* (MinGW's mkdir takes no mode) */
#else
	return mkdir(path, 0755);
#endif
}

/* The game's logo at load: its file in the module's folder's logos/ (made),
 * decoded if it's there, else asked for (logo.c extracts it from the ROM: at
 * once with emu_set_sync_work, else on its thread) unless this version
 * failed to before. No folder, no logo. */
static void core_logo_start(void) {
	char dir[sizeof(cfg.stateDir) + 8];
	struct stat st;
	logoPng[0] = 0;
	logoGen = logo_generation();
	if (!cfg.stateDir[0] || (size_t) snprintf(dir, sizeof(dir), "%s/logos", cfg.stateDir) >= sizeof(dir)) return;
	if (make_dir(dir) && errno != EEXIST) {
		core_log(RETRO_LOG_WARN, "GBA DS: can't make %s\n", dir);
		return;
	}
	/* (游典) the frontend's logo for this game (游典图鉴's: the app's _handGbadsLogo leaves it at
	 * <stateDir>/next_logo before each start), kept as logos/<CODE>-own.png and shown before the extracted
	 * one: a translation's own title (the extracted one is the release's, or none for a ROM GBA DS doesn't
	 * know). None handed over: an own logo kept from an earlier game with this code isn't this one's. */
	char from[sizeof(cfg.stateDir) + 16], own[sizeof(dir) + 24];
	snprintf(from, sizeof(from), "%s/next_logo", cfg.stateDir);
	snprintf(own, sizeof(own), "%s/%.4s-own.png", dir, emu.gameCode);
	if (!stat(from, &st)) rename(from, own);
	else remove(own);
	if (!stat(own, &st)) {
		snprintf(logoPng, sizeof(logoPng), "%s", own);
		logoShown = core_logo_decode();
		core_log(RETRO_LOG_INFO, "GBA DS: the app's logo (%lld bytes): %s %dx%d, %d a GBA pixel\n", (long long) st.st_size,
			logoShown ? "shown" : "not decoded", logoW, logoH, logoSub);
		if (logoShown) return;
		remove(own);
	}
	logo_cache_path(cfg.stateDir, emu.gameCode, emu.romCrc, emu.fileCrc, logoPng, sizeof(logoPng));
	if (!stat(logoPng, &st)) logoShown = core_logo_decode();
	else if (!logo_failed(logoPng)) logo_request(romPath, emu.gameCode, logo_mod_crc(emu.gameCode, emu.romCrc), logoPng);
}

/* right after second_frame_start, while the game has no logo: one made since
 * (logo_generation moved) that decodes is the logo changed, as the app checks */
static void core_logo_check(void) {
	uint32_t gen = logo_generation();
	if (logoShown || gen == logoGen) return;
	logoGen = gen;
	if (!core_logo_decode()) return;
	logoShown = true;
	second_logo_changed();
	core_idle_picture();
}

/* ---- The frame (docs/LIBRETRO.md, Frame layout) */
static uint32_t core_xrgb(uint32_t p) { return (p & 0xFF) << 16 | (p & 0xFF00) | (p >> 16 & 0xFF); }
/* as the app dims the second screen: black at alpha 120 over it (SDL: c * 135 / 255) */
static uint32_t core_dimmed(uint32_t p) {
	return ((p >> 16 & 0xFF) * 135 / 255) << 16 | ((p >> 8 & 0xFF) * 135 / 255) << 8 | (p & 0xFF) * 135 / 255;
}

/* A 480 x 320 half (pitchPx pixels a row): a w x h picture (mGBA's XBGR;
 * NULL: none) at k pixels to one, centred on back (XRGB); dim: all of it
 * dimmed. Rows are made in row and copied, so a frontend's memory is only
 * written. A picture bigger than the half isn't drawn (said once). */
static void core_put(uint32_t* half, size_t pitchPx, const uint32_t* px, int w, int h, int k, uint32_t back, bool dim) {
	static bool toldBig;
	uint32_t row[CORE_W_MAX];
	if (px && w > 0 && h > 0 && (k < 1 || k * w > coreW || k * h > putH)) {
		if (!toldBig) toldBig = true, core_log(RETRO_LOG_WARN, "GBA DS: a %dx%d picture at %d to 1 is bigger than its half: not drawn\n", w, h, k);
		px = NULL;
	}
	if (!px || w <= 0 || h <= 0) px = NULL, w = h = 0;
	int x0 = (coreW - k * w) / 2, y0 = (putH - k * h) / 2, y = 0;
	if (dim) back = core_dimmed(back);
	for (int x = 0; x < coreW; ++x) row[x] = back;
	for (; y < y0; ++y) memcpy(half + y * pitchPx, row, (size_t) coreW * sizeof(*row));
	for (int sy = 0; sy < h; ++sy) {
		const uint32_t* s = px + (size_t) sy * w;
		for (int sx = 0; sx < w; ++sx) {
			uint32_t p = core_xrgb(s[sx]);
			if (dim) p = core_dimmed(p);
			for (int j = 0; j < k; ++j) row[x0 + sx * k + j] = p;
		}
		for (int j = 0; j < k; ++j, ++y) memcpy(half + y * pitchPx, row, (size_t) coreW * sizeof(*row));
	}
	for (int x = 0; x < coreW; ++x) row[x] = back;
	for (; y < putH; ++y) memcpy(half + y * pitchPx, row, (size_t) coreW * sizeof(*row));
}

/* the two screens: the game at 2x in its half (the top one, or the bottom
 * with swap); in the other what second_shown said at the last full frame
 * (shownKind): the HUD as it is, the idle logo at 2 / sub (with no picture
 * grey), the others at 2x on black, nothing black (a Game Boy game's: the
 * idle grey, GB-3) */
static void core_draw(uint32_t* dst, size_t pitchPx) {
	bool swap = cfg.swap && !pokeHi; /* (游典: the Pokémon frame's lower half is its own height) */
	uint32_t* game = dst + (swap ? CORE_HALF * pitchPx : 0);
	uint32_t* other = dst + (swap ? 0 : CORE_HALF * pitchPx);
	const CorePic* p = NULL;
	putH = CORE_HALF;
	/* (游典) a live two-screen view (Pokémon Pinball's table, Sonic Pinball Party's, DK: King of Swing's level):
	 * the game's half is the view's (twins.c), the other half comes as presentGba, as the old core drew it */
	if (emu.wideExtra && !tallLive) {
		/* the sides as the core drew them, the middle as the module left it (its own pieces on it) */
		static uint32_t all[(GBA_W + 2 * WIDE_MOST) * GBA_H];
		const int w = GBA_W + 2 * emu.wideExtra;
		memcpy(all, emu.wideFb, (size_t) w * GBA_H * sizeof(*all));
		for (int y = 0; y < GBA_H; ++y) memcpy(all + y * w + emu.wideExtra, emu_fb(&emu) + y * GBA_W, GBA_W * sizeof(*all));
		core_put(game, pitchPx, all, w, GBA_H, 2, 0, false);
	} else core_put(game, pitchPx, tallLive ? (cfg.swap ? tallBot : tallTop) : emu_fb(&emu), GBA_W, GBA_H, 2, 0, false);
	putH = lowH;
	/* (游典) a Pokémon page, at its own 480 x lowH */
	const uint32_t* page = pokeHi ? poke_page_hi() : NULL;
	if (page) {
		for (int y = 0; y < lowH; ++y) {
			uint32_t* o = other + y * pitchPx;
			const int side = (coreW - CORE_W) / 2;
			if (side) memset(o, 0, (size_t) coreW * sizeof(*o)), o += side;
			const uint32_t* in = page + (size_t) y * CORE_W;
			for (int x = 0; x < CORE_W; ++x) o[x] = shownDim ? core_dimmed(core_xrgb(in[x])) : core_xrgb(in[x]);
		}
		return;
	}
	if (shownKind == SHOWN_COMBAT) p = &combatPic;
	else if (shownKind == SHOWN_HUD) p = &hudPic;
	else if (shownKind == SHOWN_MAP) p = &mapPic;
	if (p) core_put(other, pitchPx, p->px, p->w, p->h, shownKind == SHOWN_HUD ? 1 : 2, 0, shownDim);
	else if (shownKind == SHOWN_LOGO || (shownKind == SHOWN_OFF && emu_is_gb(&emu)))
		core_put(other, pitchPx, idlePx, idleW, idleH, 2 / (idleSub > 0 ? idleSub : 1), idlePx ? 0 : core_xrgb(SCREEN_GREY), shownDim);
	else core_put(other, pitchPx, NULL, 0, 0, 2, 0, shownDim);
}

/* where the frame goes: the frontend's memory when it lends a 480 x 640
 * XRGB8888 frame, else the core's own */
static uint32_t* core_frame(size_t* pitchPx) {
	struct retro_framebuffer fb = { .width = (unsigned) coreW, .height = (unsigned) FRAME_H, .access_flags = RETRO_MEMORY_ACCESS_WRITE };
	if (envCb(RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER, &fb) && fb.data && fb.width == (unsigned) coreW && fb.height == (unsigned) FRAME_H &&
	    fb.format == RETRO_PIXEL_FORMAT_XRGB8888 && fb.pitch >= coreW * sizeof(uint32_t) && !(fb.pitch % sizeof(uint32_t))) {
		*pitchPx = fb.pitch / sizeof(uint32_t);
		return fb.data;
	}
	*pitchPx = coreW;
	return framePx;
}

/* the views (docs/LIBRETRO.md): the two screens every frame while the
 * frontend presents them (a state load or run-ahead covered); else the map
 * cleared once */
static void core_views(void) {
	const struct retro_video_view screens[2] = {
		{ 0, 0, (unsigned) coreW, CORE_HALF, 0, RETRO_VIDEO_VIEW_EYE_NONE, 0.0f },
		{ (unsigned) (coreW - CORE_W) / 2, CORE_HALF, CORE_W, (unsigned) lowH, 1, RETRO_VIDEO_VIEW_EYE_NONE, 0.0f },
	};
	unsigned status = 0;
	if (!coreOpts.views || !envCb(RETRO_ENVIRONMENT_GET_VIDEO_VIEWS_STATUS, &status)) status = 0;
	if (status & RETRO_VIDEO_VIEWS_STATUS_PRESENTS) {
		struct retro_video_views map = { .views = screens, .num_views = 2 };
		envCb(RETRO_ENVIRONMENT_SET_VIDEO_VIEWS, &map);
		viewsCleared = false;
	} else if (!viewsCleared) {
		struct retro_video_views none = { .num_views = 0 };
		envCb(RETRO_ENVIRONMENT_SET_VIDEO_VIEWS, &none);
		viewsCleared = true;
	}
}

/* the game's frame done: its sound, at a rate the frontend knows (a GBA game
 * sets its own once it runs, SOUNDBIAS: the frontend is told again, as mGBA's
 * libretro core tells it). Told from full frames only: run-ahead's
 * speculative frames reach a change first, and with the kept frames would
 * tell it back and forth until those reach it too. Never from run-ahead's
 * copy once it follows the first instance: its sound isn't heard, and
 * RetroArch would take its rate for the game's. */
static void core_audio(bool full) {
	int16_t buf[2 * 1024];
	size_t n;
	if (full && !copyLatched && emu_audio_rate(&emu) != audioRate) {
		struct retro_system_av_info av;
		retro_get_system_av_info(&av);
		envCb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &av);
	}
	while ((n = emu_audio_read(&emu, buf, 1024))) audioBatchCb(buf, n);
}

/* the frame to the frontend: the two screens, the views, the sound (full: a
 * frame the module steps) */
static void core_output(bool full) {
	size_t pitchPx;
	core_views();
	uint32_t* dst = core_frame(&pitchPx);
	core_draw(dst, pitchPx);
	videoCb(dst, (unsigned) coreW, FRAME_H, pitchPx * sizeof(*dst));
	core_audio(full);
}

static uint32_t core_keys(void) {
	uint32_t keys = 0;
	inputPollCb();
	for (size_t i = 0; i < CORE_BUTTONS; ++i)
		if (inputStateCb(0, RETRO_DEVICE_JOYPAD, 0, coreButtons[i].id)) keys |= coreButtons[i].key;
	return keys;
}

/* ---- Test hooks (tools/libretro_host.c; exported, so named retro_*), called
 * before retro_load_game. The next game's Config is these bytes (an app
 * trace's config-N.bin), every field but stateDir, which stays the core's
 * own; the core options then leave its fields alone at load. */
RETRO_API bool retro_gbads_test_config(const void* c, size_t n) {
	if (!c || n != sizeof(Config)) return false;
	memcpy(&testCfg, c, sizeof(testCfg));
	testCfgSet = true;
	return true;
}
/* the next game's module calls traced into dir (second_trace_begin) */
RETRO_API void retro_gbads_test_trace(const char* dir) {
	free(testTrace);
	testTrace = dir ? strdup(dir) : NULL;
}
/* what the screens show now, into the trace as name.second / name.game */
RETRO_API void retro_gbads_test_shot(const char* name) {
	second_trace_shot(name);
}
/* the last frame's second screen (SHOWN_*), and whether it was dimmed */
RETRO_API int retro_gbads_test_shown(bool* dim) {
	*dim = shownDim;
	return shownKind;
}

/* ---- The libretro API */
/* (游典) GBA DS logs to stderr (what the second screen did and why): on Android, where stderr goes nowhere, its
 * lines go to the frontend's log as "[gbads] ..." (游典 reads them back). A desktop frontend's stderr is its
 * own (its log callback may write there: read back here, it filled the pipe and every thread stood still). */
static void* core_stderr_reader(void* arg) {
	FILE* in = fdopen((int) (intptr_t) arg, "r");
	char line[512];
	while (in && fgets(line, sizeof(line), in)) {
		line[strcspn(line, "\n")] = 0;
		if (line[0] && logCb) logCb(RETRO_LOG_INFO, "[gbads] %s\n", line);
	}
	return NULL;
}
static void core_stderr_to_log(void) {
#ifdef __ANDROID__
	static bool done;
	int fds[2];
	if (done || pipe(fds) != 0) return;
	done = true;
	setvbuf(stderr, NULL, _IOLBF, 0);
	dup2(fds[1], 2);
	pthread_t t;
	pthread_create(&t, NULL, core_stderr_reader, (void*) (intptr_t) fds[0]);
	pthread_detach(t);
#endif
}

void retro_set_environment(retro_environment_t cb) {
	struct retro_log_callback logging;
	envCb = cb;
	logCb = cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging) ? logging.log : NULL;
	libretro_set_core_options(cb);
}
void retro_set_video_refresh(retro_video_refresh_t cb) { videoCb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { audioCb = cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audioBatchCb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { inputPollCb = cb; }
void retro_set_input_state(retro_input_state_t cb) { inputStateCb = cb; }

void retro_init(void) { core_stderr_to_log(); }

void retro_deinit(void) {
	logo_shutdown();
	profiles_shutdown();
}

unsigned retro_api_version(void) { return RETRO_API_VERSION; }

void retro_get_system_info(struct retro_system_info* info) {
	memset(info, 0, sizeof(*info));
	info->library_name = "GBA DS";
	info->library_version = GBADS_VERSION;
	info->valid_extensions = "gba|gb|gbc|sgb|dmg|cgb|zip|7z";
	info->need_fullpath = true; /* (the module opens the game's copies from its path) */
	/* (no block_extract: RetroArch's extraction reads Zstandard zips, mGBA's minizip doesn't) */
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	memset(info, 0, sizeof(*info));
	audioRate = emu_audio_rate(&emu);
	info->geometry = (struct retro_game_geometry) { (unsigned) coreW, FRAME_H, CORE_W_MAX, CORE_HALF + LOW_MAX, (float) coreW / FRAME_H };
	info->timing = (struct retro_system_timing) { 16777216.0 / 280896.0, audioRate };
}

void retro_set_controller_port_device(unsigned port, unsigned device) {}

/* ---- States (docs/LIBRETRO.md, States and Loading a state) */

/* The state's context (GET_SAVESTATE_CONTEXT; a frontend without it:
 * GET_AUDIO_VIDEO_ENABLE's FAST_SAVESTATES, which RetroArch sets for the same
 * states, as RUNAHEAD_SAME_INSTANCE; NORMAL when it can't say) */
static enum retro_savestate_context core_context(void) {
	enum retro_savestate_context c = RETRO_SAVESTATE_CONTEXT_NORMAL;
	int av = 0;
	if (envCb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &c)) return c;
	return envCb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &av) && (av & RETRO_AV_ENABLE_FAST_SAVESTATES) ? RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE
	                                                                                                     : RETRO_SAVESTATE_CONTEXT_NORMAL;
}

/* the frontend's own states in one instance: run-ahead's, preemptive frames'
 * and netplay's hold the game alone, and loading one tells the module nothing */
static bool core_game_only(enum retro_savestate_context c) {
	return c == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE || c == RETRO_SAVESTATE_CONTEXT_ROLLBACK_NETPLAY ||
	       c == RETRO_SAVESTATE_CONTEXT_SAME_INSTANCE_MANAGED;
}

static void core_load_drop(void) {
	free(loadBlock);
	loadBlock = NULL, loadN = 0, loadPending = loadStart = false;
}

void retro_reset(void) {
	if (!loaded) return;
	core_load_drop(); /* (a player's load the module isn't told of yet: the reset comes after it) */
	emu_reset(&emu);
	second_jump();
	second_restarted();
	++loadCounter, loadKind = COPY_RESET;
}

/* One size from the first ask until the game is unloaded (run-ahead and
 * netplay measure it once): the most a state takes with the largest block,
 * and the second instance's header. A state holds the battery save, so the
 * game is given it first, as mGBA's core gives it. */
size_t retro_serialize_size(void) {
	if (!loaded) return 0;
	if (!stateSize) {
		core_attach_save();
		stateSize = emu_state_max_size(&emu, CORE_BLOCK_IN_STATES ? second_state_max_size() : 0) + CORE_COPY_HEAD;
	}
	return stateSize;
}

/* the second screen's block for a state: a player's load's while the core
 * holds it, else second_state_save's (after a load the loaded one, until it
 * is put back; *own, to free); NULL (*n 0) if none or too big for a state */
/* (游典) States without the second screen's block: its pictures (2.4 MB in The Minish Cap's) made each 上次退出
 * and slot six times the game's, and 游典 syncs them to the cloud. After a load the second screen takes its
 * picture again (GEN-7), as 游典's core always did; a state with a block (GBA DS's own) still loads with it. */
static const void* core_block(void** own, size_t* n) {
	if (!CORE_BLOCK_IN_STATES) {
		*own = NULL, *n = 0;
		return NULL;
	}
	*n = loadN;
	*own = loadPending ? NULL : second_state_save(n);
	const void* block = loadPending ? loadBlock : *own;
	if (block && *n > second_state_max_size()) {
		if (sec.debug) core_log(RETRO_LOG_WARN, "GBA DS: a %zu-byte second-screen block, more than a state has room for: left out\n", *n);
		block = NULL;
	}
	if (!block) *n = 0;
	return block;
}

/* st (size bytes: a state made, NULL: none) into the frontend's len bytes
 * after the first at, zeros after it; false (said) if it wasn't made or
 * doesn't fit */
static bool core_state_out(uint8_t* data, size_t len, size_t at, const uint8_t* st, size_t size) {
	bool fits = st && at + size <= len;
	if (fits) memcpy(data + at, st, size), memset(data + at + size, 0, len - at - size);
	else if (st) core_log(RETRO_LOG_ERROR, "GBA DS: a %zu-byte state doesn't fit in %zu bytes\n", at + size, len);
	else core_log(RETRO_LOG_ERROR, "GBA DS: the state wasn't saved\n");
	return fits;
}

/* The first instance's state for run-ahead's copy: the header, the block if
 * a load or a reset came since the last one, or if this is the first since
 * the game began or since a RUNAHEAD_SAME_INSTANCE state (RetroArch runs
 * run-ahead in one instance while it makes a copy: the copy may be new);
 * then the game's alone */
static bool core_copy_save(uint8_t* data, size_t len) {
	CoreCopyHead h = { { 'G', 'D', 'S', 'R' }, 1, loadCounter, loadKind, 0 };
	void* own = NULL;
	size_t n = 0, size = 0;
	const void* block = !copyHasBlock || loadCounter != copySent ? core_block(&own, &n) : NULL;
	uint8_t* st = emu_state_save_mem_no_metadata(&emu, NULL, 0, &size);
	bool fits = core_state_out(data, len, sizeof(h) + n, st, size);
	copySaved = true;
	if (fits) {
		h.blockN = (uint32_t) n;
		memcpy(data, &h, sizeof(h));
		if (n) memcpy(data + sizeof(h), block, n);
		copySent = loadCounter, copyHasBlock = true;
	}
	free(own), free(st);
	return fits;
}

/* The game's state with the second screen's block (core_block); zeros after
 * it to len. The frontend's own states (core_game_only) are the game's
 * alone, and without the time they were made: the same moment gives the same
 * bytes; run-ahead's copy's are core_copy_save's. */
bool retro_serialize(void* data, size_t len) {
	void* own = NULL;
	size_t n = 0, size = 0;
	if (!loaded || !data) return false;
	core_attach_save();
	enum retro_savestate_context c = core_context();
	if (c == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_BINARY) return core_copy_save(data, len);
	if (c == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE) copyHasBlock = false;
	bool gameOnly = core_game_only(c);
	const void* block = gameOnly ? NULL : core_block(&own, &n);
	uint8_t* st = gameOnly ? emu_state_save_mem_no_metadata(&emu, NULL, 0, &size) : emu_state_save_mem(&emu, block, n, &size);
	bool fits = core_state_out(data, len, 0, st, size);
	free(own), free(st);
	return fits;
}

/* A state for run-ahead's copy (core_copy_save's): the game's loaded at
 * once, its battery save written through as with the frontend's own states.
 * In the instance that made such states, nothing more. The copy (one loaded
 * before it made any) follows the first instance's loads and resets: before
 * its first frame as a startup load, with the header's block; after it, in
 * its next frame: when the count moved, a load as the player's, a reset as
 * a restart; a block with the count unmoved, as a startup load. (A copy that
 * ran before its first such state is told the game jumped there as a load.) */
static bool core_copy_load(const uint8_t* data, size_t len) {
	CoreCopyHead h = { { 0 } };
	if (len >= sizeof(h)) memcpy(&h, data, sizeof(h));
	if (len < sizeof(h) || memcmp(h.magic, "GDSR", 4) || h.version != 1 || h.blockN > len - sizeof(h) || h.blockN > second_state_max_size()) {
		core_log(RETRO_LOG_ERROR, "GBA DS: not a state for run-ahead's second instance\n");
		return false;
	}
	const uint8_t* game = data + sizeof(h) + h.blockN;
	size_t gameN = len - sizeof(h) - h.blockN;
	if (!emu_state_load_mem_through(&emu, game, gameN)) {
		core_log(RETRO_LOG_ERROR, "GBA DS: the state didn't load\n");
		return false;
	}
	if (copySaved && !copyLatched) return true;
	bool first = !copyLatched, moved = first || h.counter != copyCounter;
	copyLatched = true, copyCounter = h.counter;
	if (looping && !moved && !h.blockN) return true;
	uint8_t* block = h.blockN ? malloc(h.blockN) : NULL;
	if (block) memcpy(block, data + sizeof(h), h.blockN);
	if (!looping) {
		second_jump();
		second_trace_state_mem(game, gameN);
		second_state_loaded(block, block ? h.blockN : 0); /* (taken over) */
		return true;
	}
	core_load_drop();
	copyReset = moved && !first && h.kind == COPY_RESET;
	if (copyReset) {
		free(block);
		return true;
	}
	second_trace_state_mem(game, gameN);
	loadBlock = block, loadN = block ? h.blockN : 0, loadPending = true, loadStart = !moved;
	return true;
}

/* The game's state at once. The module is told at once before the first
 * frame (a state the frontend loads at the start: as the app's startup
 * state, not a new subject), else in the next frame, where the app's quick
 * load tells it (core_player_load); a later load before then replaces it.
 * The trace keeps the bytes now: nothing writes a trace file before then.
 * The frontend's own states (core_game_only) are the game's alone, their
 * battery save written through (they load every frame): the module isn't
 * told, and a player's load it is still to be told of stays. */
bool retro_unserialize(const void* data, size_t len) {
	size_t n = 0;
	if (!loaded || !data || !len) return false;
	core_attach_save();
	enum retro_savestate_context c = core_context();
	if (c == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_BINARY) return core_copy_load(data, len);
	bool gameOnly = core_game_only(c);
	uint8_t* block = gameOnly ? NULL : emu_state_mem_get_extra(&emu, data, len, &n);
	if (!(gameOnly ? emu_state_load_mem_through(&emu, data, len) : emu_state_load_mem(&emu, data, len))) {
		free(block);
		core_log(RETRO_LOG_ERROR, "GBA DS: the state didn't load\n");
		return false;
	}
	if (gameOnly) return true;
	++loadCounter, loadKind = COPY_LOAD;
	if (looping) {
		second_trace_state_mem(data, len);
		core_load_drop();
		loadBlock = block, loadN = n, loadPending = true;
		return true;
	}
	second_jump();
	second_trace_state_mem(data, len);
	second_state_loaded(block, n); /* (taken over) */
	return true;
}

/* a player's load since the last frame, told to the module: the map
 * captured again as soon as it can be (loadStart: the copy's block alone,
 * as a startup load, no new subject) */
static void core_player_load(void) {
	if (!loadPending) return;
	bool subject = !loadStart;
	second_jump();
	second_state_loaded(loadBlock, loadN); /* (taken over) */
	loadBlock = NULL, loadN = 0, loadPending = loadStart = false;
	if (subject) second_new_subject();
}

/* a compilation, every 15 frames: the game running in it (pick; NULL the
 * compilation's own) changed, so the second screen is set up for that one
 * (the app's ss_switch) */
static void core_pick_check(void) {
	if (!pickProf || sec.frame % 15) return;
	const char* code = pickProf->pick(&emu);
	if (!code) code = emu.gameCode;
	if (!strncmp(code, sec.subCode, 4)) return;
	second_switch(romPath, code, 2);
	core_idle_picture();
}

static void core_cheats_free(void) {
	for (size_t i = 0; i < cheatN; ++i) free(cheats[i].code);
	free(cheats);
	cheats = NULL, cheatN = 0;
}

/* the cheats on, in index order, as one set (emu_cheats_add tells each
 * code's kind from its digits) */
static void core_cheats_apply(void) {
	if (!loaded) return;
	const char** codes = cheatN ? malloc(cheatN * sizeof(*codes)) : NULL;
	int n = 0;
	emu_cheats_clear(&emu);
	if (cheatN && !codes) {
		core_log(RETRO_LOG_ERROR, "GBA DS: no memory for the cheats\n");
		return;
	}
	for (size_t i = 0; i < cheatN; ++i)
		if (cheats[i].on && cheats[i].code) codes[n++] = cheats[i].code;
	int lines = n ? emu_cheats_add(&emu, "RetroArch", codes, n, EMU_CHEAT_DETECT) : 0;
	core_log(RETRO_LOG_INFO, "GBA DS: cheats: %d code lines (%d on)\n", lines, n);
	free(codes);
}

void retro_cheat_reset(void) {
	core_cheats_free();
	if (loaded) emu_cheats_clear(&emu);
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	size_t n = (size_t) index + 1;
	if (n > cheatN) {
		CoreCheat* c = realloc(cheats, n * sizeof(*c));
		if (!c) {
			core_log(RETRO_LOG_ERROR, "GBA DS: no memory for cheat %u\n", index);
			return;
		}
		memset(c + cheatN, 0, (n - cheatN) * sizeof(*c));
		cheats = c, cheatN = n;
	}
	free(cheats[index].code);
	cheats[index] = (CoreCheat) { code ? strdup(code) : NULL, enabled };
	core_cheats_apply();
}

/* the module's own folder, made: the save folder's gba-ds folder, else the
 * system folder's ("": neither, and no logo is kept) */
static void core_state_dir(void) {
	const char* base = NULL;
	stateDir[0] = 0;
#ifdef __ANDROID__
	/* (游典) beside the core, in 游典's own storage, as the old core kept it: not the member's saves,
	 * which 云同步 goes through (a logo a game), and where the app hands over its logo (next_logo) */
	Dl_info info;
	if (dladdr((void*) retro_load_game, &info) && info.dli_fname) {
		const char* slash = strrchr(info.dli_fname, '/');
		if (slash && (size_t) snprintf(stateDir, sizeof(stateDir), "%.*s/gbads", (int) (slash - info.dli_fname), info.dli_fname) < sizeof(stateDir)) {
			if (!make_dir(stateDir) || errno == EEXIST) return;
		}
		stateDir[0] = 0;
	}
#endif
	if ((!envCb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &base) || !base || !base[0]) &&
	    (!envCb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &base) || !base || !base[0]))
		return;
	if ((size_t) snprintf(stateDir, sizeof(stateDir), "%s/gba-ds", base) >= sizeof(stateDir)) stateDir[0] = 0;
	else if (make_dir(stateDir) && errno != EEXIST) core_log(RETRO_LOG_WARN, "GBA DS: can't make %s\n", stateDir);
}

/* the module's settings (docs/LIBRETRO.md, Settings): the test hook's, else
 * the ones a core sets (core_options: the options') */
static void core_config(void) {
	if (testCfgSet) cfg = testCfg;
	else cfg = (Config) { .autoRotate = true, .toggle = true, .tallLive = true }; /* (游典: tallLive on, core_draw draws the views' game half; the toggle on: 游典's taps on the second screen turn it, core_touch) */
	snprintf(cfg.stateDir, sizeof(cfg.stateDir), "%s", stateDir);
}

/* The core options. At load: what emu.c reads for every copy of the game it
 * opens (whether background work runs on threads, the BIOS, the sun sensor)
 * and Config's map, mapInterval and swap, unless the test hook's Config is
 * the module's. During the game, when GET_VARIABLE_UPDATE says so: those
 * four that changed, at once. */
static void core_options(bool atLoad) {
	bool updated = false;
	if (!atLoad && (!envCb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) || !updated)) return;
	bool map = core_option_is("gbads_second_screen", "enabled"), swap = core_option_is("gbads_screens", "game_bottom");
	bool views = !core_option_is("gbads_views", "disabled");
	int mapInterval = atoi(core_option("gbads_map_refresh")), solar = atoi(core_option("gbads_solar_level"));
	if (atLoad) {
		const char* system = NULL;
		emu_set_sync_work(core_option_is("gbads_background_captures", "disabled"));
		emu_bios_path[0] = 0;
		if (core_option_is("gbads_bios", "enabled") && envCb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system) && system && system[0])
			snprintf(emu_bios_path, sizeof(emu_bios_path), "%s/gba_bios.bin", system);
		emu_solar_level = solar;
		if (!testCfgSet) cfg.map = map, cfg.mapInterval = mapInterval, cfg.swap = swap;
	} else {
		if (map != coreOpts.map) cfg.map = map;
		if (mapInterval != coreOpts.mapInterval) cfg.mapInterval = mapInterval;
		if (swap != coreOpts.swap) cfg.swap = swap;
		if (solar != coreOpts.solar) emu_solar_level = solar;
	}
	coreOpts.map = map, coreOpts.swap = swap, coreOpts.views = views, coreOpts.mapInterval = mapInterval, coreOpts.solar = solar;
}

/* the battery save (and a Game Boy cartridge's clock after it) to the game,
 * once, before its first frame or state: the frontend fills it after
 * retro_load_game */
static void core_attach_save(void) {
	if (saveGiven) return;
	saveGiven = true;
	if (!emu_save_memory(&emu, saveRam, sizeof(saveRam))) core_log(RETRO_LOG_ERROR, "GBA DS: the game didn't take its battery save\n");
}

static void core_input_descriptors(void) {
	struct retro_input_descriptor d[CORE_BUTTONS + 1];
	memset(d, 0, sizeof(d));
	for (size_t i = 0; i < CORE_BUTTONS; ++i)
		d[i] = (struct retro_input_descriptor) { 0, RETRO_DEVICE_JOYPAD, 0, coreButtons[i].id, coreButtons[i].name };
	envCb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, d);
}

bool retro_load_game(const struct retro_game_info* game) {
	enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
	if (!game || !game->path) return false;
	if (!envCb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt)) {
		core_log(RETRO_LOG_ERROR, "GBA DS: the frontend can't take XRGB8888 frames\n");
		return false;
	}
	core_state_dir();
	core_config();
	core_options(true);
	profile_set_rom(NULL, 0);
	const char* wideTo = core_option("youdian_gba_wide");
	/* (not with the game on the lower half: the player shows only the middle of that one) */
	emu_wide_most = cfg.swap || !wideTo || !strcmp(wideTo, "OFF") ? 0 : !strcmp(wideTo, "16:10") ? 8 : !strcmp(wideTo, "15:9") ? 13 : !strcmp(wideTo, "17:10") ? 16 : WIDE_MOST;
	if (!(romPath = strdup(game->path)) || !emu_open(&emu, romPath, NULL, true)) {
		core_log(RETRO_LOG_ERROR, "GBA DS: can't open %s\n", game->path);
		free(romPath), romPath = NULL;
		return false;
	}
	profile_set_rom(emu.gameCode, emu.romCrc);
	coreW = CORE_W + 4 * emu.wideExtra;
	{
		/* (hidden for a game that can't: the player shows its switch by that, as with 游典's mGBA) */
		struct retro_core_option_display shown = { "youdian_gba_wide", emu_wide_can };
		envCb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &shown);
	}
	memset(saveRam, 0xFF, sizeof(saveRam));
	saveGiven = false;
	sec.emu = &emu, sec.cfg = &cfg, sec.debug = getenv("GBADS_DEBUG") != NULL, sec.romPath = romPath;
	sec.hooks = (SecondHooks) { core_present, core_present_gba, core_logo_load, core_logo_free };
	hud.hooks = (HudHooks) { core_present_hud, core_present_combat, core_has_combat, core_save_bmp };
	if (testTrace && !second_trace_begin(testTrace)) {
		core_log(RETRO_LOG_ERROR, "GBA DS: can't trace into %s\n", testTrace);
		emu_close(&emu);
		free(romPath), romPath = NULL;
		return false;
	}
	free(testTrace), testTrace = NULL;
	second_game_start();
	const MapProfile* gp = profile_find(emu.gameCode);
	pickProf = gp && gp->pick ? gp : NULL;
	second_open(romPath, emu.gameCode, 2);
	core_logo_start();
	core_idle_picture();
	core_input_descriptors();
	/* (游典) the Pokémon pages, laid out to the lower screen's shape without being stretched */
	pokeHi = poke_supported(emu.gameCode), lowH = CORE_HALF;
	if (pokeHi) {
		struct retro_variable v = { "gbads_lower_size", NULL };
		int lw = 0, lh = 0;
		if (envCb(RETRO_ENVIRONMENT_GET_VARIABLE, &v) && v.value && sscanf(v.value, "%dx%d", &lw, &lh) == 2 && lw > 0 && lh > 0) {
			int want = (CORE_W * lh + lw / 2) / lw;
			lowH = want < CORE_HALF ? CORE_HALF : want > LOW_MAX ? LOW_MAX : want;
		}
		poke_set_page_height(lowH);
		core_log(RETRO_LOG_INFO, "[gbads] Pokémon pages %dx%d (lower screen %s)\n", CORE_W, lowH, v.value ? v.value : "not told");
	}
	{
		const MapProfile* lp = profile_find(emu.gameCode);
		core_log(RETRO_LOG_INFO, "[gbads] %s (%s): %s\n", romPath, emu.gameCode, lp ? lp->title : "no second screen of its own: its logo");
	}
	audioRate = emu_audio_rate(&emu);
	loaded = true, looping = false;
	shownKind = SHOWN_OFF, shownDim = viewsCleared = false;
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t num) { return false; }

/* whether this frame is the module's: run for the first time and kept
 * (GET_EXECUTION_PHASE RETAINED, or the frontend can't say), not a
 * speculative frame or a replay; every frame of run-ahead's copy, which runs
 * a second screen of its own */
static bool core_full_frame(void) {
	enum retro_execution_phase p = RETRO_EXECUTION_PHASE_RETAINED;
	return copyLatched || !envCb(RETRO_ENVIRONMENT_GET_EXECUTION_PHASE, &p) ||
	       (p != RETRO_EXECUTION_PHASE_SPECULATIVE && p != RETRO_EXECUTION_PHASE_REPLAY);
}

/* A speculative frame or a replay: the game's frame alone (emu_frame_aside:
 * what the next full frame finds of the HUD split and Emu.frames as it was),
 * with what the module draws onto its picture (second_game_pieces), and the
 * second screen as the last full frame left it */
static void core_light_frame(void) {
	emu_frame_aside(&emu, core_keys() & 0x3FF);
	second_game_pieces();
	core_output(false);
}

/* (游典) A tap on the second screen (the frame's lower half, a pointer): the Pokémon pages take it as theirs
 * (src/poke.c); a game with taps of its own (src/touch*.c: a Fire Emblem unit, a Golden Sun member...) takes
 * it, maybe asking for a page; else the pages turn as the toggle turns them (GEN-14), or the one picture is
 * taken again now (a map that's fallen behind). Polled only for games with a second screen of their own, so
 * other games' taps stay the frontend's. */
static void core_show_page(int page) {
	if (sec.mapRes.nFrames < 1) return;
	sec.mapAnimStart = sec.frame, sec.pageOffset = page % sec.mapRes.nFrames;
	sec.overDirty = sec.fadeUpload = true;
}
static void core_touch(void) {
	static bool wasDown;
	if (!pokeHi && !sec.mc && !touch_wanted(&emu)) {
		wasDown = false;
		return;
	}
	bool down = inputStateCb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED);
	int px = inputStateCb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
	int py = inputStateCb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
	int fx = (px + 0x7FFF) * coreW / 0xFFFF - (coreW - CORE_W) / 2, fy = (py + 0x7FFF) * FRAME_H / 0xFFFF - CORE_HALF;
	down = down && fy >= 0;
	if (pokeHi) poke_touch(fx, fy, down);
	else if (down && !wasDown) {
		if (touch_tap(&emu, second_page(), fx / 2, fy / 2)) {
			if (touch_page() >= 0) core_show_page(touch_page());
			/* (taken again: on the toggle's other view, that view — a forced map would bring the game's own
			 * view back, as for a new room; The Minish Cap's Items page with the item just put on B) */
			else if (sec.viewAlt) sec.refresh.sinceMapRequest = 1 << 20;
			else sec.refresh.forceMap = true;
		} else if (toggle_ready()) {
			toggle_press();
		} else {
			sec.refresh.forceMap = true;
		}
		fprintf(stderr, "frame %llu: second screen tapped at %d,%d, page %d of %d\n", (unsigned long long) sec.frame, fx / 2, fy / 2,
		        second_page() + 1, sec.mapRes.nFrames);
	}
	wasDown = down;
}

void retro_run(void) {
	if (!core_full_frame() && looping) { /* (the first frame is a full one: the module's loop starts there) */
		core_light_frame();
		return;
	}
	if (!looping) looping = true, core_attach_save(), second_loop_start();
	core_options(false);
	second_frame_start();
	core_logo_check();
	core_player_load();
	if (copyReset) copyReset = false, second_jump(), second_restarted(); /* (the first instance's reset, in the copy) */
	uint32_t keys = core_keys();
	core_touch();
	keys = pokeHi ? poke_player_keys(keys) | poke_keys() : keys | touch_keys(); /* (游典: what a tap pressed) */
	second_run_frame(keys);
	++sec.frame;
	core_pick_check();
	second_step(2);
	shownKind = second_shown(&shownDim);
	core_output(true);
}

void retro_unload_game(void) {
	if (!loaded) return;
	second_close();
	emu_close(&emu);
	core_pic_free(&mapPic), core_pic_free(&hudPic), core_pic_free(&combatPic);
	free(idlePx), idlePx = NULL;
	stbi_image_free(logoPx), logoPx = NULL;
	logoPng[0] = 0, logoShown = false;
	core_cheats_free();
	core_load_drop();
	free(romPath), romPath = NULL;
	pickProf = NULL, stateSize = 0;
	pokeHi = false, lowH = CORE_HALF;
	loadCounter = loadKind = copySent = copyCounter = 0;
	loaded = looping = testCfgSet = saveGiven = copySaved = copyHasBlock = copyLatched = copyReset = false;
}

unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

/* the battery save, as mGBA's libretro core gives it: the whole buffer until
 * the game's save type is known, then its size; a Game Boy cartridge's clock
 * right after it (RETRO_MEMORY_RTC, the frontend's .rtc), where mGBA reads it
 * with the save */
void* retro_get_memory_data(unsigned id) {
	if (!loaded) return NULL;
	if (id == RETRO_MEMORY_SAVE_RAM) return saveRam;
	return id == RETRO_MEMORY_RTC && emu_save_clock_size(&emu) ? saveRam + emu_save_memory_size(&emu) : NULL;
}
size_t retro_get_memory_size(unsigned id) {
	if (!loaded) return 0;
	return id == RETRO_MEMORY_SAVE_RAM ? emu_save_memory_size(&emu) : id == RETRO_MEMORY_RTC ? emu_save_clock_size(&emu) : 0;
}
