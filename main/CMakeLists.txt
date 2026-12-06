set(RACE_SRCS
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
)

idf_component_register(
    SRCS "main.c" ${RACE_SRCS}
    INCLUDE_DIRS
        "."
        "race"
        "race/libretro"
        "race/deps/blip"
        "race/libretro-common/include"
)

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    set_source_files_properties(${RACE_SRCS} PROPERTIES
        COMPILE_DEFINITIONS "malloc=race_malloc;calloc=race_calloc;realloc=race_realloc;free=race_free"
    )
    file(GLOB LIBGCC_OBJS "${CMAKE_CURRENT_LIST_DIR}/libgcc_objs/*.o")
    if(LIBGCC_OBJS)
        set_source_files_properties(${LIBGCC_OBJS} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
        target_sources(${COMPONENT_LIB} PRIVATE ${LIBGCC_OBJS})
    endif()
endif()

target_compile_options(${COMPONENT_LIB} PRIVATE
    -nostartfiles -nostdlib -fno-builtin
    -DNDEBUG -O3
    -DCZ80 -D__LIBRETRO__ -D_MAX_PATH=2048 -DHOST_FPS=60
    -Wno-error -w
)
