idf_component_register(
    SRCS
        "main.c"
        "race/race-globals.cpp"
        "race/tlcs900h.c"
        "race/graphics.c"
        "race/main.c"
        "race/flash.c"
        "race/input.c"
        "race/libretro/libretro.c"
        "race/libretro/log.c"
        "race/race-memory.c"
        "race/ngpBios.c"
        "race/state.c"
        "race/sound.c"
        "race/neopopsound.c"
        "race/cz80.c"
        "race/cz80_support.c"
    INCLUDE_DIRS
        "."
        "race"
        "race/libretro"
        "race/libretro-common/include"
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -nostartfiles -nostdlib -fno-builtin
    -DNDEBUG -O3
    -DCZ80 -D__LIBRETRO__ -D_MAX_PATH=2048 -DHOST_FPS=60
    -Wno-unused-function -Wno-unused-variable -Wno-format -Wno-sign-compare
    $<$<COMPILE_LANGUAGE:CXX>:-fpermissive>
)
