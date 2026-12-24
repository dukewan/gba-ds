# GBA 双屏 for 游典 (gbads_libretro_android.so; gbads_libretro.dylib on a Mac): GBA DS's own libretro core,
# src/libretro.c, with its second-screen module (no SDL: docs/LIBRETRO.md, "Building"), and 游典's additions
# in it (the Pokémon pages, taps on the second screen, the lower screen's shape: src/poke.c, src/touch*.c).
#   MGBA_SRC   mGBA source tree (MGBA_COMMIT, scripts/mgba-options.sh, its speed patches applied: mgba_patch)
#   MGBA_BUILD its build dir for this ABI (libmgba.a), configured with scripts/mgba-options.sh
cmake_minimum_required(VERSION 3.18)
project(gbads_libretro C)
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
add_library(mgba STATIC IMPORTED)
set_target_properties(mgba PROPERTIES IMPORTED_LOCATION "${MGBA_BUILD}/libmgba.a")
# the defines libmgba was built with (its headers depend on them): Ninja's DEFINES, or Make's flags.make
if(EXISTS "${MGBA_BUILD}/build.ninja")
	file(STRINGS "${MGBA_BUILD}/build.ninja" MGBA_DEFINES_LINE REGEX "^  DEFINES = .*-DM_CORE_GBA")
	list(GET MGBA_DEFINES_LINE 0 MGBA_DEFINES_LINE)
	string(REGEX REPLACE "^  DEFINES = " "" MGBA_DEFINES "${MGBA_DEFINES_LINE}")
else()
	file(STRINGS "${MGBA_BUILD}/CMakeFiles/mgba.dir/flags.make" MGBA_DEFINES_LINE REGEX "^C_DEFINES = ")
	string(REGEX REPLACE "^C_DEFINES = " "" MGBA_DEFINES "${MGBA_DEFINES_LINE}")
endif()
separate_arguments(MGBA_DEFINES)
set(S "${ROOT}/src")
file(READ "${ROOT}/VERSION" GBADS_VERSION)
string(STRIP "${GBADS_VERSION}" GBADS_VERSION)
file(GLOB RZSTD_SRC "${ROOT}/third_party/rzstd/src/*.c")
# (游典) libwebp's decoder: 游典图鉴's logos handed over by the app are WebP at times (core_logo_read)
set(WEBP "${ROOT}/third_party/libwebp")
file(GLOB WEBP_SRC "${WEBP}/src/dec/*.c" "${WEBP}/src/dsp/*.c" "${WEBP}/src/utils/*.c")
add_library(gbads_libretro SHARED
	${S}/libretro.c
	# the module (MODULE_SRC) and the core it runs on (CORE_SRC, with 游典's files), src/logo.c
	${S}/workers.c ${S}/twins.c ${S}/toggle.c ${S}/second.c ${S}/hud.c ${S}/rgba.c
	${S}/emu.c ${S}/patch.c ${S}/mapcap.c ${S}/profiles.c ${S}/logo_masks.c ${S}/climb.c ${S}/trace.c
	${S}/poke.c ${S}/poke_data.c ${S}/touch.c ${S}/touch_gs.c ${S}/touch_more.c ${S}/touch_fe.c
	${S}/logo.c
	${S}/wide/wide.c
	${RZSTD_SRC} ${WEBP_SRC})
set_target_properties(gbads_libretro PROPERTIES C_STANDARD 11 C_EXTENSIONS ON PREFIX "")
target_compile_options(gbads_libretro PRIVATE ${MGBA_DEFINES} -Wall -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable
	-Wno-missing-field-initializers -Werror=implicit-function-declaration -fvisibility=hidden)
target_compile_definitions(gbads_libretro PRIVATE GBADS_VERSION="${GBADS_VERSION}-youdian" GBADS_LIBRETRO)
target_include_directories(gbads_libretro PRIVATE "${MGBA_SRC}/include" "${MGBA_BUILD}/include" "${ROOT}/third_party/rzstd/include"
	"${ROOT}/third_party/libretro" "${S}" "${WEBP}")
if(APPLE)
	# 游典's desktop App (a Mac): gbads_libretro.dylib — Apple's linker, only retro_* exported
	set_target_properties(gbads_libretro PROPERTIES SUFFIX ".dylib")
	target_link_libraries(gbads_libretro PRIVATE mgba z m "-framework CoreFoundation")
else()
	target_link_libraries(gbads_libretro PRIVATE mgba z log m)
	target_link_options(gbads_libretro PRIVATE -Wl,--no-undefined -Wl,--version-script=${S}/libretro.T)
endif()
