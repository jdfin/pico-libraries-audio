#pragma once

#include <cstdint>
//
#include "hardware/pio.h"
//
#include "audio/sound.h"

// Audio output: 8-bit PWM through a PIO state machine, fed by DMA straight
// from flash.
//
// Hardware: one GPIO drives an RC filter and a class-D amp that wakes up on its
// own while the pin toggles. The pin is held low when the audio is asleep.
// Sounds are 8-bit unsigned mono (128 = silence) at Config::sample_rate_hz.
//
// Resources (PIO state machine, DMA channel, DMA pacing timer) are claimed
// dynamically in setup(). Nothing needs the system clock to be any particular
// value, but call setup() after the system clock is final. The DMA completion
// interrupt goes through libraries/misc's dmax mux (dma_extra.h).
//
// States:
//   asleep   amp off, pin low; costs (almost) nothing.
//   idle     awake and silent (the PWM sits at mid-level); a sound starts
//            right away.
//   playing  a sound is playing.
// wake() and sleep() fade the PWM level between 0 and mid-level over about 40
// ms so the amp does not thump. Every sound is ramped in from and back to
// mid-level in a few ms, and a sound that is stopped or interrupted is ramped
// down from wherever it is, so none of that clicks.
//
// All the work after a call happens in the DMA interrupt; there is no loop().
// Call the public functions from the main loop of the core that called
// setup(), not from interrupt handlers.

class Audio
{

public:

    struct Config {
        int pin = -1; // GPIO that drives the amp (via the RC filter)
        uint32_t sample_rate_hz = 16000; // sounds are played at this rate
        int dma_irq = 1; // which DMA IRQ line (see libraries/misc dma_extra.h)
    };

    // Makes no SDK calls; setup() does the work.
    Audio() :
        _pio(nullptr),
        _sm(0),
        _offset(0),
        _pin(-1),
        _ch(-1),
        _timer(-1),
        _irq(0),
        _rate_hz(16000),
        _state(State::Asleep),
        _after(After::Idle),
        _level(0),
        _ramp_target(0),
        _ramp_r0(0),
        _seg_base(nullptr),
        _seg_len(0),
        _seg_ring(false),
        _seg_start_level(0),
        _body{},
        _body_valid(false),
        _sm_cfg{},
        _ramp_buf{},
        _tone_buf{}
    {
    }

    // Claim resources and install the interrupt handler. Starts out asleep.
    // Returns false (and leaves things as they were, mostly) if the resources
    // are not available or the config is bad.
    bool setup(const Config &config);

    // Start the amp (fade in). Not needed before play(); a sound played while
    // asleep wakes the audio first and starts when the amp is up.
    void wake();

    // Stop any sound (ramping down), then fade out and shut the amp off.
    void sleep();

    // Play a sound once, or over and over until stop() or sleep() or another
    // play(). Replaces anything playing. The data must stay valid while
    // playing (flash is fine).
    void play(const AudioSound &sound, bool loop = false)
    {
        play(sound.data, sound.len, loop);
    }
    void play(const uint8_t *data, uint32_t len, bool loop = false);

    enum class Shape : uint8_t {
        Square, // bright: strong odd harmonics, can sound harsh above ~1 kHz
        Sine, // pure
    };

    // Play a tone until stop() or another play(). Needs no sound data; it is
    // generated from a small table in RAM and the DMA pacing rate. About 150 Hz
    // up to about 6 kHz; outside that it is clamped. amplitude is the peak
    // deviation from mid-level (1..127).
    void play_tone(uint32_t freq_hz, uint8_t amplitude = 64,
                   Shape shape = Shape::Square);

    // Stop whatever is playing, ramping down to silence. The audio stays awake.
    void stop();

    // True while a sound is playing (including its short ramps in and out) or
    // about to start.
    bool busy() const;

    // True if a sound would start immediately (idle or playing).
    bool awake() const;

    // Samples in the ramp that wakes/sleeps the amp (40 ms at 16 kHz).
    static constexpr uint32_t wake_ramp_samples = 640;

    // Samples in the ramp that starts, stops and interrupts sounds.
    static constexpr uint32_t ramp_len = 64;

    // Samples in the RAM table for play_tone(): one cycle, read as a ring, so
    // it must be a power of 2 that matches ring_bits in audio.cpp.
    static constexpr uint32_t tone_len = 32;

private:

    enum class State : uint8_t {
        Asleep,
        RampUp, // wake: DC level 0 -> mid, from flash
        Idle, // awake, silent
        Ramp, // short RAM ramp between two levels
        Body, // sound (or tone) data
        RampDown, // sleep: DC level mid -> 0, from flash
    };

    // what comes after a Ramp
    enum class After : uint8_t {
        Idle, // done, stay awake
        Body, // start the sound
        Sleep, // go on to RampDown
    };

    struct Body {
        const uint8_t *data;
        uint32_t len;
        bool loop;
        bool tone;
        uint32_t tone_rate_hz; // dma rate for a tone
        uint8_t amplitude; // for a tone
        Shape shape; // for a tone
    };

    // hardware
    PIO _pio;
    uint _sm;
    uint _offset;
    int _pin;
    int _ch; // dma channel
    int _timer; // dma pacing timer
    uint _irq; // dma irq line
    uint32_t _rate_hz;

    // state
    volatile State _state;
    After _after;
    uint8_t _level; // pwm level when no dma is running
    uint8_t _ramp_target; // end of the RAM ramp
    uint32_t _ramp_r0; // RampUp/RampDown: starting position

    // the dma segment in progress (State::RampUp/Ramp/Body/RampDown)
    const uint8_t *_seg_base;
    uint32_t _seg_len;
    bool _seg_ring;
    uint8_t _seg_start_level;

    Body _body;
    bool _body_valid;

    pio_sm_config _sm_cfg;

    uint8_t _ramp_buf[ramp_len];
    alignas(tone_len) uint8_t _tone_buf[tone_len];  // DMA ring wraps on tone_len-byte boundaries

    static void dma_handler(intptr_t arg);

    void wake_hw();
    void shutdown_hw();
    void set_pacing(uint32_t rate_hz);
    void start_dma(const uint8_t *src, uint32_t count, bool ring,
                   uint32_t rate_hz, uint8_t start_level);
    void halt_dma();
    uint32_t dma_sent() const;
    uint8_t current_level() const;
    uint32_t ramp_position() const;
    void start_ramp(uint8_t from, uint8_t to, After after);
    void start_ramp_up(uint32_t r0);
    void start_ramp_down(uint32_t r0);
    void start_sound();
    void start_body_dma();
    void advance();
    void load(const Body &body);
    void begin_play(const Body &body);
};
