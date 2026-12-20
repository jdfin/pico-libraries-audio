# audio

8-bit PWM audio through a PIO state machine, DMA'd straight from flash. Written
for the pico-calc board (RC filter into a PAM8302A that wakes while the pin
toggles), but the pin and resources are configuration.

- `include/audio/audio.h`: the `Audio` class (read the comment at the top).
- `src/audio.pio`: the PWM program. Carrier is `clk_sys / 515` (about 291 kHz
  at 150 MHz); the system clock can be anything.
- `tools/make_sounds.py` and `audio_add_sounds()` (in `CMakeLists.txt`): build
  sounds from a JSON description (tones, or WAV files) into flash. See
  `test/sounds.json` for an example.
- `test/audio_test.cpp`: interactive test over USB serial.

Sounds are 8-bit unsigned mono, 128 = silence, 16 kHz.

Depends on `libraries/misc` (for the DMA interrupt mux, `dma_extra.h`), so a
project using this needs that library's `misc` target too. The test also uses
the parent project's `print_size()` macro, as the other libraries' tests do.

Fixed volume for now: set the loudness of a sound with `gain` in its spec, and
of a tone with the amplitude argument to `play_tone()`.
