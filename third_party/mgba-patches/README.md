# Patches on mGBA

Thirteen patches to mGBA's own sources (commit `MGBA_COMMIT` in `scripts/mgba-options.sh`),
applied in `series` order by `mgba_patch` in that file after each build script clones mGBA:
the desktop build (`scripts/setup-host.sh`), the Linux zip (`build-rocknix.sh`), Android
(`build-android.sh`), the libretro core (`build-libretro.sh`) and the web build (`build-web.sh`).
`MGBA_PATCHES=0` builds stock mGBA instead. Each one makes mGBA do the same work with fewer
instructions: the game's results, pictures and sound are meant to be exactly mGBA's. The ninth,
`cpu-speed.patch`, is GBA DS's own and changes nothing unless a game's profile asks for a
faster CPU (below). `gba-dma-fifo-state.patch` and `rewind-pending-diff.patch` are
GBA DS's own fixes of mGBA bugs (below). The last, `gba-audio-interp.patch`, is 游典's and does change
the sound: less noise over it than the hardware's own (below).

Written by cmyksoda for the 3DS port (cmyksoda/gba-ds, branch `3ds`, `3ds/mgba/`, commit
3bd31a3, Nov 26, 2026), where they go with four more that only make sense on the 3DS
(rom-copy-size, memory-map-hook, video-thread-core, video-wake). They change mGBA's files,
so they are under mGBA's licence, MPL-2.0.

| Patch | What it does (the fork's own words, shortened) |
|---|---|
| `gba-fast-memory.patch` | short paths for the usual loads, stores and jumps (RAM and ROM, no idle loop to check) in front of mGBA's own code, which stays as the slow path |
| `gba-ldm-stm.patch` | LDM and STM (so PUSH and POP) go through the set bits of the register list, not all sixteen |
| `gba-dma-batch.patch` | a DMA transfer's next unit runs straight from the one before when nothing else is due first; mTimingTick reads the master clock again after each callback |
| `color-mix.patch` | mColorMix5Bit (the renderer's alpha blend) with two multiplies fewer, the same value for every input |
| `gba-stall-closed-form.patch` | the ROM prefetch model's loop (GBAMemoryStall) as arithmetic and a small table, the result unchanged |
| `gba-jump-inline.patch` | the usual jump (same region, no idle loop) checked inside the jumping instruction, with no call |
| `gba-audio-fast.patch` | the sound path without the noise channel's tables copied onto the stack each call, or a memset and a division per event; the same samples |
| `gba-audio-silent.patch` | the PSG's output made once per run of equal channel samples, and its run skipped when no channel plays |
| `gba-dma-fifo-state.patch` | GBA DS's own (Dec 7, 2026), a fix: a state saved while a sound FIFO DMA (DMA 1 or 2, special timing) is part way through its four words loads with that DMA's destination step taken from the register the game wrote (mGBA's FIFO setup, `GBAAudioScheduleFifoDma`, forces it fixed and 32-bit, but only in the DMA's own copy, which the state doesn't keep). A game that writes "increment" there (Mario Golf: Advance Tour) then has the rest of those words written past the FIFO, over DMA 0's registers, and its next HBlank DMA writes over DISPCNT: the game hangs. GBADMADeserialize now sets the FIFO DMAs up as that function does. Upstream mGBA has the bug too (checked on master, Dec 7, 2026). |
| `cpu-speed.patch` | GBA DS's own (Dec 3, 2026): `ARMCore.cycleScale`, each instruction counted at that many 256ths of its cycles (0, the default: as mGBA), so the CPU runs faster against the screen, sound and timers. emu.c `emu_set_cpu_speed`, from a profile's `cpuSpeed` (Grand Theft Auto Advance: 150%). The cores' states don't keep it. |
| `rewind-pending-diff.patch` | GBA DS's own (Dec 10, 2026, issue #156, the cause and the fix found by cmyksoda), a fix: mGBA works out each rewind state's difference from the one before on a thread of its own, and when that thread hadn't run by the next state (a busy machine), that difference was never made; or, when it hadn't run by the first step back, it was made later from the wrong pair of states. Each state is rebuilt from the next one by these differences, so all those before the gap came back wrong, or the game ran garbage, and the buffer held fewer states than were saved. mCoreRewindAppend and mCoreRewindRestore now make a difference still owed before anything else. `make module-check` checks it. Upstream mGBA has the bug too (master, Dec 10, 2026, as the issue says). |
| `gba-audio-interp.patch` | 游典's own (Dec 22, 2026): the two DirectSound channels' samples interpolated (a windowed sinc over eight, some 0.4 ms late) where the hardware holds each until the next, and room above the mix's ten bits (682 for 512, a full 16-bit sample below) before it is cut. Sonic Advance plays 10512 samples a second: their steps were a noise only some 14 dB under the music, and the drums with the PSG and an effect went over the ten bits (「爆音」). The game, its pictures and the number of samples stay the same; savestates too |
| `gba-wide.patch` | 游典's own (Dec 23, 2026): the software renderer drawing more columns on each side (`gba.wideExtra`, 0: as it was), from pokemon-gba-widescreen (Pokémon Fulldex) and 游典's mGBA (branch `youdian-wide`). What makes a game's sides right is `src/wide` (its patches and maps). Only the game being played is drawn wide: `Emu.wideFb` has all of it, `fbRaw` its middle 240, so the second screen's module sees a GBA's picture as ever |
| `gba-wide-twice.patch` | 游典's own (Dec 24, 2026): on top of `gba-wide`: a wide frame's lines drawn the plain way first, and that is the middle 240 pixels; only the sides are the wide drawing's. Where the two disagree much (a layer the maps have wrong), `src/wide` doesn't show those sides |

The order matters: `gba-jump-inline` and `gba-stall-closed-form` apply only on top of
`gba-fast-memory`.

**Checked** (Dec 3, 2026, branch `mgba-portable-patches`): see the project doc
`claude/features/mgba-patches-progress.md`. A new `MGBA_COMMIT` means trying the patches
on it again (`mgba_patch` stops the build when one doesn't apply).
