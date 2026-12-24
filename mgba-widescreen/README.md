# mGBA with GBA widescreen, as 游典 (youdian) ships it

The source of 游典's `mgba_libretro_android-e8dcb07`: mGBA `143adf5` (https://github.com/mgba-emu/mgba, MPL-2.0) with
`mgba-widescreen.patch` on it. The renderer changes and the Pokémon patches come from Pokémon Fulldex
(https://github.com/mamesj/fulldex, GPL-3.0); the rest (`src/youdian`) is 游典's own. The built core as a whole is under
the GPL-3.0.

```
git clone https://github.com/mgba-emu/mgba && cd mgba && git checkout 143adf5
git apply ../mgba-widescreen.patch
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_LIBRETRO=ON -DSKIP_LIBRARY=ON -DBUILD_SDL=OFF -DBUILD_QT=OFF
cmake --build build --target mgba_libretro
```
