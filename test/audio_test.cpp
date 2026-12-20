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
    printf("d      droid chatter: random phrases with random gaps, until stopped\n");
    printf("t      play square tone at the current frequency\n");
    printf("n      play sine tone at the current frequency\n");
    printf("[ ]    tone frequency down/up one semitone (restarts the tone)\n");
    printf("x      stop (stay awake)\n");
    printf("i      show state\n");
    printf("?      this help\n");
}


// A tiny xorshift random number generator; quality doesn't matter here.
static uint32_t rng_state = 2463534242u;

static uint32_t rand_below(uint32_t n)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state % n;
}


// Droid chatter: play a random phrase (never the same one twice in a row),
// wait a random gap after it finishes, repeat. Call often.
struct Chatter {
    bool on = false;
    bool playing = false; // a phrase was started and hasn't finished yet
    int last = -1;
    uint32_t next_ms = 0; // when to start the next phrase

    void start() { on = true; playing = false; next_ms = 0; }
    void stop() { on = false; playing = false; }

    void step(Audio &audio)
    {
        if (!on)
            return;

        const uint32_t now_ms = to_ms_since_boot(get_absolute_time());

        if (playing) {
            if (audio.busy())
                return;
            playing = false;
            // mostly short gaps, now and then a long one
            const uint32_t gap_ms = (rand_below(100) < 12)
                                        ? 400 + rand_below(500)
                                        : 40 + rand_below(240);
            next_ms = now_ms + gap_ms;
            return;
        }

        if (int32_t(now_ms - next_ms) < 0)
            return;

        int i;
        if (last < 0) {
            i = int(rand_below(sound_droid_count));
        } else {
            i = int(rand_below(sound_droid_count - 1));
            if (i >= last)
                i++;
        }
        last = i;
        audio.play(*sound_droid_list[i]);
        playing = true;
    }
};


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

    rng_state ^= time_us_32(); // different phrases each run
    if (rng_state == 0)
        rng_state = 1;

    uint32_t tone_hz = 440;
    bool tone_on = false;
    Audio::Shape tone_shape = Audio::Shape::Square;
    Chatter chatter;

    while (true) {

        chatter.step(audio);

        const int c = getchar_timeout_us(10000);
        if (c < 0)
            continue;

        // anything but 'd' ends the chatter ('[' and ']' only retune the tone)
        if (c != 'd' && c != 'i' && c != '?')
            chatter.stop();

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
            case 'd':
                tone_on = false;
                if (chatter.on) {
                    chatter.stop();
                    audio.stop();
                    printf("chatter off\n");
                } else {
                    chatter.start();
                    printf("chatter on\n");
                }
                break;
            case 't':
            case 'n':
                tone_on = true;
                tone_shape = (c == 'n') ? Audio::Shape::Sine : Audio::Shape::Square;
                audio.play_tone(tone_hz, 64, tone_shape);
                printf("%s tone %lu Hz\n",
                       (c == 'n') ? "sine" : "square", (unsigned long)tone_hz);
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
                    audio.play_tone(tone_hz, 64, tone_shape);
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
