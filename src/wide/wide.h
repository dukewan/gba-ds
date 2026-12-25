/* 游典: GBA games in widescreen. See wide.c. */
#pragma once
#include <mgba/core/core.h>
#include <stdbool.h>

/* After the ROM is loaded, before the core is reset: whether this game can be played wide, and what it needs
 * done to it. NULL: it can't. Else what makes it wide ("patch:<name>" or "layers:<name>"). The ROM file isn't
 * written, and the core's CRC stays the file's own, so battery saves and states are shared with the plain game. */
const char* ydWideLoad(struct mCore* core);
/* Whether it can, nothing done to it */
bool ydWideCan(struct mCore* core);
/* A hidden copy of a game that is played wide: its ROM as the played one's (a state made in the patch's own code runs
 * there too); nothing else, and its picture stays 240 wide. False: nothing to do to it. */
bool ydWideCopy(struct mCore* core);
/* How many more columns on each side, once loaded */
int ydWideExtra(void);
/* Before each frame */
void ydWideFrame(struct mCore* core);
/* After each frame: the sides of one that isn't wide, in [pixels] (as the core's video buffer), [width] columns each */
void ydWideSides(struct mCore* core, mColor* pixels, size_t stride, int width);

