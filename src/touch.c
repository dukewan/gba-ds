/* See touch.h. */
#include "touch.h"

#include "profiles.h"
#include "touch_more.h"

#include <stdio.h>
#include <string.h>

/* (The Minish Cap's Items-page tap, 游典's until 1.9, went with its own profile: GBA DS has the game now, map and Quest Status only) */

/* ---------------------------------------------------------- */

/* Golden Sun 1 and 2: touch_gs.c */
bool touch_gs_game(const Emu* e);
bool touch_gs_tap(Emu* e, int page, int x, int y, int* show);

static int pageAsked = -1;

bool touch_wanted(Emu* e) {
	return touch_gs_game(e) || touch_more_wanted(e) || touch_fe_game(e);
}

bool touch_tap(Emu* e, int page, int x, int y) {
	pageAsked = -1;
	if (touch_gs_game(e)) return touch_gs_tap(e, page, x, y, &pageAsked);
	if (touch_more_wanted(e)) return touch_more_tap(e, page, x, y);
	if (touch_fe_game(e)) return touch_fe_tap(e, page, x, y);
	return false;
}

int touch_page(void) {
	return pageAsked;
}

uint32_t touch_keys(void) {
	return touch_more_keys() | touch_fe_keys();
}
