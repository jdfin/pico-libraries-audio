#include <cstdint>
#include <cstdio>
//
#include "pico/stdio.h"
#include "pico/stdlib.h"
#include "pico/time.h"
//
#include "misc/stdio_extra.h"
//
#include "audio/audio.h"
//
#include "sounds.h"

// Interactive test of the audio library. Keys, over USB serial:

static void help()
{
    printf("w      wake (fade in)\n");
    printf("z      sleep (fade out, amp off)\n");
    printf("1      play beep once\n");
    printf("2      play click once\n");
    printf("3      play sweep (one octave up) once\n");
    printf("4      play siren, looping\n");
    printf("t      play square tone at the current frequency\n");
    printf("[ ]    tone frequency down/up one semitone (restarts the tone)\n");
    printf("x      stop (stay awake)\n");
    printf("i      show state\n");
    printf("?      this help\n");
}


int main()
{
    stdiox_wait_usb(-1);

    printf("\n");
    printf("audio_test\n");
    printf("\n");

    Audio audio;
    Audio::Config config;
    config.pin = PIN_AUDIO_PWM;

    if (!audio.setup(config)) {
        printf("audio.setup() failed\n");
        while (true)
            tight_loop_contents();
    }

    help();

    uint32_t tone_hz = 440;
    bool tone_on = false;

    while (true) {

        const int c = getchar_timeout_us(10000);
        if (c < 0)
            continue;

        switch (c) {
            case 'w':
                audio.wake();
                break;
            case 'z':
                tone_on = false;
                audio.sleep();
                break;
            case '1':
                tone_on = false;
                audio.play(sound_beep);
                break;
            case '2':
                tone_on = false;
                audio.play(sound_click);
                break;
            case '3':
                tone_on = false;
                audio.play(sound_sweep);
                break;
            case '4':
                tone_on = false;
                audio.play(sound_siren, true);
                break;
            case 't':
                tone_on = true;
                audio.play_tone(tone_hz);
                printf("tone %lu Hz\n", (unsigned long)tone_hz);
                break;
            case '[':
            case ']': {
                // a semitone is about 6%; at least 1 Hz so it always moves
                const uint32_t step = (tone_hz * 6 + 50) / 100 + 1;
                if (c == '[')
                    tone_hz = (tone_hz > step) ? tone_hz - step : tone_hz;
                else
                    tone_hz += step;
                if (tone_hz < 150)
                    tone_hz = 150;
                if (tone_hz > 6000)
                    tone_hz = 6000;
                if (tone_on)
                    audio.play_tone(tone_hz);
                printf("tone %lu Hz\n", (unsigned long)tone_hz);
                break;
            }
            case 'x':
                tone_on = false;
                audio.stop();
                break;
            case 'i':
                printf("awake=%d busy=%d\n", audio.awake(), audio.busy());
                break;
            case '?':
                help();
                break;
            default:
                break;
        }
    }

    return 0;
}
