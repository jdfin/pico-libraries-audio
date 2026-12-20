
# Audio output: 8-bit PWM through PIO, DMA'd straight from flash. See
# include/audio/audio.h.

add_library(audio INTERFACE)

pico_generate_pio_header(audio ${CMAKE_CURRENT_LIST_DIR}/src/audio.pio)

target_sources(audio INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/src/audio.cpp
)

target_include_directories(audio INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/include
)

target_link_libraries(audio INTERFACE
    pico_stdlib
    hardware_clocks
    hardware_dma
    hardware_gpio
    hardware_pio
    hardware_sync
    misc
)


# audio_add_sounds(<target> <spec.json> [DEPENDS <files...>])
#
# Generate sounds from a JSON description (tones, or WAV files converted to 8
# bit 16 kHz mono) at build time, and add them to <target>. Include "sounds.h"
# and use sound_<name>, an AudioSound. See tools/make_sounds.py for the format.
# DEPENDS lists the WAV files, so a change to one rebuilds the sounds.

function(audio_add_sounds TARGET SPEC)
    cmake_parse_arguments(ARG "" "" "DEPENDS" ${ARGN})
    find_package(Python3 REQUIRED COMPONENTS Interpreter)

    set(TOOL ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tools/make_sounds.py)
    set(OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/audio_sounds)

    add_custom_command(
        OUTPUT ${OUT_DIR}/sounds.cpp ${OUT_DIR}/sounds.h
        COMMAND ${Python3_EXECUTABLE} ${TOOL}
                --spec ${SPEC}
                --out-dir ${OUT_DIR}
                --wav-dir ${OUT_DIR}/previews
        DEPENDS ${TOOL} ${SPEC} ${ARG_DEPENDS}
        COMMENT "Generating sounds from ${SPEC}"
        VERBATIM)

    target_sources(${TARGET} PRIVATE ${OUT_DIR}/sounds.cpp)
    target_include_directories(${TARGET} PRIVATE ${OUT_DIR})
endfunction()


add_subdirectory(test)
