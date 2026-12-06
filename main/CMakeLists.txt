file(GLOB RACE_SRCS
    "race/tlcs900h.c"
    "race/race-memory.c"
    "race/ngpBios.c"
    "race/graphics.c"
    "race/sound.c"
    "race/cz80/cz80.c"
    "race/flash.c"
    "race/input.c"
)

idf_component_register(
    SRCS "main.c" ${RACE_SRCS}
    INCLUDE_DIRS "." "race" "race/cz80"
)

# Strip full IDF runtime and compile with performance flags
target_compile_options(${COMPONENT_LIB} PRIVATE
    -nostartfiles -nostdlib -fno-builtin
    -DNDEBUG -O3 -Wno-unused-function -Wno-unused-variable -Wno-format
)
