file(GLOB LIBGCC_OBJS "libgcc_objs/*.o")
set_source_files_properties(${LIBGCC_OBJS} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)

idf_component_register(
    SRCS
        "main.c"
        "race/tlcs900h.c"
        "race/graphics.c"
        "race/main.c"
        "race/flash.c"
        "race/libretro/libretro.c"
        "race/libretro/log.c"
        "race/race-memory.c"
        "race/ngpBios.c"
        "race/state.c"
        "race/sound.c"
        "race/neopopsound.c"
        "race/neopop_blip.c"
        "race/deps/blip/Blip_Buffer.c"
        "race/cz80.c"
        "race/cz80_support.c"
        ${LIBGCC_OBJS}
    INCLUDE_DIRS
        "."
        "race"
        "race/libretro"
        "race/deps/blip"
        "race/libretro-common/include"
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -nostartfiles -nostdlib -fno-builtin
    -DNDEBUG -O3
    -DCZ80 -D__LIBRETRO__ -D_MAX_PATH=2048 -DHOST_FPS=60
    -Wno-error -w
)
