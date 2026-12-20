#include <cstdint>
//
#include "pico/stdlib.h"
//
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
//
#include "misc/dma_extra.h"
//
#include "audio.pio.h"
//
#include "audio/audio.h"

// See audio.h for the overview, and audio.pio for the PWM.
//
// Everything is a sequence of DMA "segments", each a run of 8-bit samples that
// the DMA writes into the PIO TX FIFO, paced by a DMA timer at the sample rate.
// When a segment finishes, the DMA interrupt (advance()) starts the next one.
// The segments are:
//   RampUp    flash table: PWM level 0 -> mid-level (wake)
//   Ramp      RAM: a short smooth ramp from one level to another, in front of
//             and behind every sound, and when a sound is stopped or replaced
//   Body      the sound itself (flash), or the tone (ring in RAM)
//   RampDown  flash table: PWM level mid-level -> 0 (sleep)
// Between segments, and when idle, the PIO repeats the last sample, which is
// why there is no hurry (and no loop function) to keep it fed.
//
// The public functions run with interrupts disabled, so they never see a
// half-done transition by the interrupt.

namespace
{

constexpr uint8_t mid_level = 128;

// the PWM counts 255..0 (see audio.pio); this is what goes in the ISR
constexpr uint32_t pwm_period = 255;

// biggest dma transfer count that works on both RP2040 and RP2350
constexpr uint32_t max_dma_count = 0x0fffffff;

// the tone table is read as a ring of 1 << ring_bits bytes
constexpr uint32_t ring_bits = 5;
static_assert((1u << ring_bits) == Audio::tone_len, "ring size");

constexpr uint32_t tone_min_hz = 150;
constexpr uint32_t tone_max_hz = 6000;

// One cycle of a sine in Audio::tone_len (32) samples, peak 127
constexpr int8_t sine_table[Audio::tone_len] = {
    0, 25, 49, 71, 90, 106, 117, 125, 127, 125, 117, 106, 90, 71, 49, 25,
    0, -25, -49, -71, -90, -106, -117, -125, -127, -125, -117, -106, -90, -71, -49, -25
};
static_assert(Audio::tone_len == 32, "sine_table is for 32 samples");


// Smoothstep ramp, 0 up to mid_level: level after r samples is up[r - 1]
// (and 0 for r == 0). down[] is the same backwards. Both live in flash.
struct RampTables {
    uint8_t up[Audio::wake_ramp_samples];
    uint8_t down[Audio::wake_ramp_samples];

    constexpr RampTables() : up(), down()
    {
        constexpr uint64_t n = Audio::wake_ramp_samples;
        for (uint64_t i = 0; i < n; i++) {
            const uint64_t t = i + 1;
            const uint64_t num = t * t * (3 * n - 2 * t); // t^2 (3n - 2t)
            const uint64_t den = n * n * n;
            up[i] = uint8_t((mid_level * num + den / 2) / den);
        }
        for (uint64_t j = 0; j < n; j++)
            down[j] = up[n - 1 - j];
    }
};

constexpr RampTables ramps;

} // namespace


// ---------------------------------------------------------------------------
// setup and hardware
// ---------------------------------------------------------------------------

bool Audio::setup(const Config &config)
{
    if (config.pin < 0 || config.sample_rate_hz == 0 || config.dma_irq < 0 ||
        config.dma_irq >= int(NUM_DMA_IRQS))
        return false;

    _pin = config.pin;
    _rate_hz = config.sample_rate_hz;
    _irq = uint(config.dma_irq);

    if (!pio_claim_free_sm_and_add_program_for_gpio_range(
            &audio_pwm_program, &_pio, &_sm, &_offset, uint(_pin), 1, true))
        return false;

    _ch = dma_claim_unused_channel(false);
    _timer = dma_claim_unused_timer(false);
    if (_ch < 0 || _timer < 0) {
        if (_ch >= 0)
            dma_channel_unclaim(uint(_ch));
        if (_timer >= 0)
            dma_timer_unclaim(uint(_timer));
        _ch = -1;
        _timer = -1;
        pio_remove_program_and_unclaim_sm(&audio_pwm_program, _pio, _sm,
                                          _offset);
        return false;
    }

    _sm_cfg = audio_pwm_program_get_default_config(_offset);
    sm_config_set_sideset_pins(&_sm_cfg, uint(_pin));
    sm_config_set_out_shift(&_sm_cfg, true, false, 32); // shift right, no auto
    sm_config_set_clkdiv(&_sm_cfg, 1.0f);

    // asleep: pin driven low
    shutdown_hw();

    dmax_irqn_set_channel_handler(_irq, uint(_ch), dma_handler, intptr_t(this));
    dmax_irqn_set_channel_enabled(_irq, uint(_ch), true);

    _state = State::Asleep;
    _level = 0;
    _body_valid = false;
    return true;
}


// Start the PIO state machine, PWM level 0, pin handed over to the PIO.
void Audio::wake_hw()
{
    pio_sm_set_enabled(_pio, _sm, false);
    pio_sm_init(_pio, _sm, _offset, &_sm_cfg); // also clears the FIFOs

    // The pin is low (SIO); make the PIO output low too, then hand it over.
    pio_sm_set_pins_with_mask(_pio, _sm, 0, 1u << _pin);
    pio_sm_set_pindirs_with_mask(_pio, _sm, 1u << _pin, 1u << _pin);
    pio_gpio_init(_pio, uint(_pin));

    // ISR = PWM period, X = 0 (the sample used until the first one arrives)
    pio_sm_put_blocking(_pio, _sm, pwm_period);
    pio_sm_exec(_pio, _sm, pio_encode_pull(false, false));
    pio_sm_exec(_pio, _sm, pio_encode_out(pio_isr, 32));
    pio_sm_exec(_pio, _sm, pio_encode_set(pio_x, 0));

    pio_sm_set_enabled(_pio, _sm, true);
    _level = 0;
}


// Stop the PIO and drive the pin low from the CPU. The PWM was at level ~0, so
// the pin is low (or about to be) already; no audible step.
void Audio::shutdown_hw()
{
    pio_sm_set_enabled(_pio, _sm, false);
    gpio_init(uint(_pin)); // SIO function, output low
    gpio_set_dir(uint(_pin), GPIO_OUT);
}


// The dma timer runs at clk_sys * num / den, with 16 bit num and den. Use the
// biggest num that keeps den in range, to get the best accuracy.
void Audio::set_pacing(uint32_t rate_hz)
{
    const uint64_t clk = clock_get_hz(clk_sys);
    if (rate_hz == 0)
        rate_hz = 1;
    uint64_t num = (65535ull * rate_hz) / clk;
    if (num < 1)
        num = 1;
    uint64_t den = (num * clk + rate_hz / 2) / rate_hz;
    if (den > 65535)
        den = 65535; // rate is below what the timer can do; as slow as it goes
    if (den < num)
        den = num; // rate can't be above clk_sys
    dma_timer_set_fraction(uint(_timer), uint16_t(num), uint16_t(den));
}


// ---------------------------------------------------------------------------
// dma segments
// ---------------------------------------------------------------------------

// Start a segment: count bytes from src (or a ring of tone_len bytes that goes
// on for as long as the dma allows, if ring), one per sample-rate tick.
// start_level is the PWM level before the first sample.
void Audio::start_dma(const uint8_t *src, uint32_t count, bool ring,
                      uint32_t rate_hz, uint8_t start_level)
{
    _seg_base = src;
    _seg_len = ring ? tone_len : count;
    _seg_ring = ring;
    _seg_start_level = start_level;

    if (count == 0) {
        advance(); // nothing to send, so already done
        return;
    }

    if (count > max_dma_count)
        count = max_dma_count;

    set_pacing(rate_hz);

    dma_channel_config c = dma_channel_get_default_config(uint(_ch));
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, false);
    channel_config_set_dreq(&c, dma_get_timer_dreq(uint(_timer)));
    if (ring)
        channel_config_set_ring(&c, false, ring_bits); // wrap the read address

    dma_channel_configure(uint(_ch), &c, &_pio->txf[_sm], src,
                          ring ? max_dma_count : count, true);
}


// Stop the dma and make sure no interrupt for it is left.
void Audio::halt_dma()
{
    dmax_channel_abort(_irq, uint(_ch));
}


// How many samples of the current segment have been sent. For a ring, this is
// the position in the ring.
uint32_t Audio::dma_sent() const
{
    return dma_channel_hw_addr(uint(_ch))->read_addr -
           uint32_t(uintptr_t(_seg_base));
}


// PWM level of the last sample sent, i.e. where the output is now.
uint8_t Audio::current_level() const
{
    switch (_state) {
        case State::Asleep:
            return 0;
        case State::Idle:
            return _level;
        case State::RampUp:
        case State::RampDown: {
            const uint32_t r = ramp_position();
            return (r == 0) ? 0 : ramps.up[r - 1];
        }
        case State::Ramp:
        case State::Body: {
            const uint32_t idx = dma_sent();
            if (idx == 0) {
                // Nothing sent yet, so the level is what it was at the start
                // of the segment. (A looping sound is restarted for every
                // pass, and the start level is the last sample of the one
                // before.) But the tone ring wraps by itself: if it has sent
                // something, we are at the wrap, and the last sample is the
                // end of the ring.
                const bool sent_something =
                    _seg_ring &&
                    (dma_channel_hw_addr(uint(_ch))->transfer_count &
                     max_dma_count) != max_dma_count;
                return sent_something ? _seg_base[_seg_len - 1]
                                      : _seg_start_level;
            }
            return _seg_base[(idx > _seg_len ? _seg_len : idx) - 1];
        }
    }
    return mid_level;
}


// RampUp/RampDown: position along the ramp, 0 (level 0) to wake_ramp_samples
// (mid-level).
uint32_t Audio::ramp_position() const
{
    const uint32_t sent = dma_sent();
    if (_state == State::RampUp) {
        const uint32_t r = _ramp_r0 + sent;
        return (r > wake_ramp_samples) ? wake_ramp_samples : r;
    }
    return (sent > _ramp_r0) ? 0 : _ramp_r0 - sent;
}


// Smooth ramp from one level to another through RAM, then do what comes after.
void Audio::start_ramp(uint8_t from, uint8_t to, After after)
{
    _state = State::Ramp;
    _after = after;
    _ramp_target = to;

    if (from == to) {
        advance(); // nothing to ramp
        return;
    }

    // smoothstep: s = t^2 (3 - 2t), t = (i + 1) / ramp_len, scaled by 65536
    constexpr uint64_t n = ramp_len;
    const int64_t d = int64_t(to) - int64_t(from);
    for (uint64_t i = 0; i < n; i++) {
        const uint64_t t = i + 1;
        const uint64_t s = ((t * t * (3 * n - 2 * t)) << 16) / (n * n * n);
        _ramp_buf[i] = uint8_t(int64_t(from) + ((d * int64_t(s) + 32768) >> 16));
    }

    start_dma(_ramp_buf, ramp_len, false, _rate_hz, from);
}


void Audio::start_ramp_up(uint32_t r0)
{
    _state = State::RampUp;
    _ramp_r0 = r0;
    start_dma(ramps.up + r0, wake_ramp_samples - r0, false, _rate_hz,
              r0 ? ramps.up[r0 - 1] : 0);
}


void Audio::start_ramp_down(uint32_t r0)
{
    _state = State::RampDown;
    _ramp_r0 = r0;
    start_dma(ramps.down + (wake_ramp_samples - r0), r0, false, _rate_hz,
              r0 ? ramps.up[r0 - 1] : 0);
}


// Begin the body that's been loaded: ramp from where we are to its first sample.
void Audio::start_sound()
{
    _body_valid = false;
    const uint8_t first = _body.tone ? _tone_buf[0] : _body.data[0];
    start_ramp(_level, first, After::Body);
}


void Audio::start_body_dma()
{
    _state = State::Body;
    if (_body.tone)
        start_dma(_tone_buf, tone_len, true, _body.tone_rate_hz, _level);
    else
        start_dma(_body.data, _body.len, false, _rate_hz, _level);
}


// The segment that was running is done. Called from the dma interrupt, or
// directly (with interrupts off) for an empty segment.
void Audio::advance()
{
    switch (_state) {

        case State::RampUp:
            _level = mid_level;
            if (_body_valid)
                start_sound(); // play() was called while asleep
            else
                _state = State::Idle;
            break;

        case State::Ramp:
            _level = _ramp_target;
            if (_after == After::Body)
                start_body_dma();
            else if (_after == After::Sleep)
                start_ramp_down(wake_ramp_samples);
            else
                _state = State::Idle;
            break;

        case State::Body:
            if (_body.loop) {
                _level = _body.tone ? _tone_buf[tone_len - 1]
                                    : _body.data[_body.len - 1];
                start_body_dma(); // again
            } else {
                _level = _body.data[_body.len - 1];
                start_ramp(_level, mid_level, After::Idle);
            }
            break;

        case State::RampDown:
            shutdown_hw();
            _state = State::Asleep;
            _level = 0;
            break;

        case State::Asleep:
        case State::Idle:
            break; // spurious
    }
}


void Audio::dma_handler(intptr_t arg)
{
    reinterpret_cast<Audio *>(arg)->advance();
}


// ---------------------------------------------------------------------------
// public functions
// ---------------------------------------------------------------------------

void Audio::wake()
{
    if (_ch < 0)
        return;

    const uint32_t irq_state = save_and_disable_interrupts();

    switch (_state) {
        case State::Asleep:
            wake_hw();
            start_ramp_up(0);
            break;
        case State::RampDown: {
            const uint32_t r = ramp_position();
            halt_dma();
            start_ramp_up(r);
            break;
        }
        case State::Ramp:
            if (_after == After::Sleep)
                _after = After::Idle; // changed our mind
            break;
        default:
            break; // already awake or waking
    }

    restore_interrupts(irq_state);
}


void Audio::sleep()
{
    if (_ch < 0)
        return;

    const uint32_t irq_state = save_and_disable_interrupts();

    switch (_state) {
        case State::Asleep:
        case State::RampDown:
            break;
        case State::RampUp: {
            const uint32_t r = ramp_position();
            halt_dma();
            _body_valid = false;
            start_ramp_down(r);
            break;
        }
        case State::Idle:
            start_ramp_down(wake_ramp_samples);
            break;
        case State::Ramp:
            if (_after == After::Sleep)
                break; // already on the way
            [[fallthrough]];
        case State::Body:
            _level = current_level();
            halt_dma();
            start_ramp(_level, mid_level, After::Sleep);
            break;
    }

    restore_interrupts(irq_state);
}


void Audio::stop()
{
    if (_ch < 0)
        return;

    const uint32_t irq_state = save_and_disable_interrupts();

    switch (_state) {
        case State::RampUp:
            _body_valid = false; // wake, but don't play anything
            break;
        case State::Ramp:
            if (_after != After::Body)
                break; // already on the way out
            [[fallthrough]];
        case State::Body:
            _level = current_level();
            halt_dma();
            start_ramp(_level, mid_level, After::Idle);
            break;
        default:
            break;
    }

    restore_interrupts(irq_state);
}


// Put a body where start_sound() will find it. Nothing may be using the tone
// table at this point.
void Audio::load(const Body &body)
{
    _body = body;
    if (body.tone) {
        for (uint32_t i = 0; i < tone_len; i++) {
            if (body.shape == Shape::Sine) {
                // amplitude * sine / 127, rounded away from 0
                const int32_t v = int32_t(body.amplitude) * sine_table[i];
                const int32_t r = (v >= 0) ? (v + 63) / 127 : -((-v + 63) / 127);
                _tone_buf[i] = uint8_t(mid_level + r);
            } else {
                _tone_buf[i] = uint8_t(i < tone_len / 2 ? mid_level + body.amplitude
                                                        : mid_level - body.amplitude);
            }
        }
    }
}


// Interrupts are off.
void Audio::begin_play(const Body &body)
{
    switch (_state) {
        case State::Asleep:
            load(body);
            _body_valid = true;
            wake_hw();
            start_ramp_up(0);
            return;
        case State::RampUp:
            load(body); // starts when the ramp is done
            _body_valid = true;
            return;
        case State::Idle:
            break;
        case State::Ramp:
        case State::Body:
        case State::RampDown:
            // where the output is now is where the new sound ramps in from
            _level = current_level();
            halt_dma();
            break;
    }

    load(body);
    start_sound();
}


void Audio::play(const uint8_t *data, uint32_t len, bool loop)
{
    if (_ch < 0 || data == nullptr || len == 0)
        return;

    const Body body{data, len, loop, false, 0, 0, Shape::Square};

    const uint32_t irq_state = save_and_disable_interrupts();
    begin_play(body);
    restore_interrupts(irq_state);
}


void Audio::play_tone(uint32_t freq_hz, uint8_t amplitude, Shape shape)
{
    if (_ch < 0)
        return;

    if (freq_hz < tone_min_hz)
        freq_hz = tone_min_hz;
    if (freq_hz > tone_max_hz)
        freq_hz = tone_max_hz;
    if (amplitude < 1)
        amplitude = 1;
    if (amplitude > 127)
        amplitude = 127;

    const Body body{nullptr, 0, true, true, freq_hz * tone_len, amplitude,
                    shape};

    const uint32_t irq_state = save_and_disable_interrupts();
    begin_play(body);
    restore_interrupts(irq_state);
}


bool Audio::busy() const
{
    const State s = _state;
    return s == State::Body || s == State::Ramp ||
           (s == State::RampUp && _body_valid);
}


bool Audio::awake() const
{
    const State s = _state;
    return s == State::Idle || s == State::Ramp || s == State::Body;
}
