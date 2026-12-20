
add_compile_options(-Wall -Wextra -Werror)

# audio_test

add_executable(audio_test audio_test.cpp)

audio_add_sounds(audio_test ${CMAKE_CURRENT_LIST_DIR}/sounds.json)

pico_enable_stdio_uart(audio_test 0)
pico_enable_stdio_usb(audio_test 1)

target_link_libraries(audio_test PRIVATE
    pico_stdlib
    pico_stdio_usb
    audio
    misc
)

pico_add_extra_outputs(audio_test)
print_size(audio_test)
