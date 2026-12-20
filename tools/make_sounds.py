#!/usr/bin/env python3
"""
Generate sound data for libraries/audio at build time (standard library only).

Reads a JSON spec, a list of sounds, and writes sounds.h and sounds.cpp with one
AudioSound per sound (8-bit unsigned mono, 128 = silence, 16 kHz), named
sound_<name>. The data is const, so it lives in flash.

Each sound has "name" and "type":

  "type": "tone"
      "freq"      start frequency, Hz
      "freq_end"  end frequency, Hz (optional; default is no sweep)
      "ms"        length, milliseconds
      "shape"     "sine" (default), "square" or "triangle"
      "sweep"     "exp" (default; equal octaves per second) or "lin"
      "pingpong"  true: sweep freq -> freq_end -> freq over the length

  "type": "wav"
      "file"      path of a PCM WAV file, relative to the spec file; any rate,
                  mono or stereo (mixed down), 8/16/24/32 bit
      "max_ms"    use only the first max_ms (optional)
      "normalize" scale so the peak is "gain" (default true); if false, "gain"
                  scales the original
      "dc_remove" subtract the mean (default true)

  "type": "droid"
      "seed"      random seed (default 1000); each phrase is different
      "count"     how many phrases (default 1). With count > 1 the sounds are
                  named <name>_0, <name>_1, ..., and sound.h also gets
                  sound_<name>_list[] (pointers to them) and
                  sound_<name>_count. Phrases use seeds seed, seed + 1, ...
                  Each is a few random chirps, warbles, blips, burbles and
                  whistles, shaped for a small speaker, at most about 0.6 s.
                  (Ported from the original tools/make_sounds.py.)

  All types:
      "gain"      0..1, fraction of full scale (default 0.5). Full scale is
                  loud; most sounds want 0.1 to 0.5.
      "fade_ms"   fade in and out, in milliseconds (default 2; 0 for none)
      "loop"      true: make the sound safe to loop (tones only: cut at a whole
                  number of cycles, and no fade)
      "dither"    add TPDF dither when going to 8 bits (default true, except
                  for tones)

Also, with --wav-dir, writes each sound as <name>.wav there to listen to.
"""

import argparse
import array
import json
import math
import os
import random
import re
import sys
import wave

RATE = 16000


def fail(msg):
    sys.stderr.write("make_sounds: error: %s\n" % msg)
    sys.exit(1)


def shape_value(shape, phase):
    frac = phase - math.floor(phase)
    if shape == "sine":
        return math.sin(2 * math.pi * frac)
    if shape == "square":
        return 1.0 if frac < 0.5 else -1.0
    if shape == "triangle":
        return 1.0 - 4.0 * abs(((frac + 0.25) % 1.0) - 0.5)
    fail("unknown shape '%s'" % shape)


def gen_tone(spec):
    freq = float(spec["freq"])
    freq_end = float(spec.get("freq_end", freq))
    n = int(round(float(spec["ms"]) * RATE / 1000.0))
    shape = spec.get("shape", "sine")
    sweep = spec.get("sweep", "exp")
    pingpong = bool(spec.get("pingpong", False))
    if n < 2 or freq <= 0 or freq_end <= 0:
        fail("tone '%s': bad freq or ms" % spec["name"])

    out = []
    cycle_starts = []  # sample indexes where a new cycle begins
    phase = 0.0
    for i in range(n):
        t = i / (n - 1)
        u = (1.0 - abs(2.0 * t - 1.0)) if pingpong else t
        if sweep == "exp":
            f = freq * (freq_end / freq) ** u
        elif sweep == "lin":
            f = freq + (freq_end - freq) * u
        else:
            fail("unknown sweep '%s'" % sweep)
        out.append(shape_value(shape, phase))
        new_phase = phase + f / RATE
        if math.floor(new_phase) > math.floor(phase):
            cycle_starts.append(i + 1)
        phase = new_phase

    if spec.get("loop", False) and cycle_starts:
        out = out[: cycle_starts[-1]]  # ends just before a new cycle begins
    return out


# ---------------------------------------------------------------------------
# droid chatter (ported from the original tools/make_sounds.py)
# ---------------------------------------------------------------------------

HIGHPASS_HZ = 400  # the speaker can't reproduce much below ~500 Hz
SHELF_HZ = 3000  # slight treble lift
SHELF_DB = 3.0
RMS_LIMIT = 0.70  # keep loud (square-ish) sounds from being much louder than a sine

# Slightly bright timbre: the fundamental carries well on a small speaker, the
# 2nd and 3rd harmonics add presence.
DROID_PARTIALS = ((1, 1.0), (2, 0.22), (3, 0.08))


def n_samples(seconds):
    return max(1, int(round(seconds * RATE)))


class Biquad:
    """RBJ cookbook biquad, direct form I."""

    def __init__(self, b0, b1, b2, a0, a1, a2):
        self.b = (b0 / a0, b1 / a0, b2 / a0)
        self.a = (a1 / a0, a2 / a0)

    @classmethod
    def highpass(cls, f, q=0.7071):
        w = 2 * math.pi * f / RATE
        alpha = math.sin(w) / (2 * q)
        c = math.cos(w)
        return cls((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + alpha, -2 * c, 1 - alpha)

    @classmethod
    def high_shelf(cls, f, gain_db, s=1.0):
        a = 10 ** (gain_db / 40)
        w = 2 * math.pi * f / RATE
        c = math.cos(w)
        alpha = math.sin(w) / 2 * math.sqrt((a + 1 / a) * (1 / s - 1) + 2)
        sa = 2 * math.sqrt(a) * alpha
        return cls(
            a * ((a + 1) + (a - 1) * c + sa),
            -2 * a * ((a - 1) + (a + 1) * c),
            a * ((a + 1) + (a - 1) * c - sa),
            (a + 1) - (a - 1) * c + sa,
            2 * ((a - 1) - (a + 1) * c),
            (a + 1) - (a - 1) * c - sa,
        )

    def run(self, x):
        b0, b1, b2 = self.b
        a1, a2 = self.a
        x1 = x2 = y1 = y2 = 0.0
        out = []
        for v in x:
            y = b0 * v + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
            x2, x1 = x1, v
            y2, y1 = y1, y
            out.append(y)
        return out


def edge_fade(x, attack_s, release_s):
    """Raised-cosine fade in and out, in place."""
    na = min(len(x), n_samples(attack_s))
    nr = min(len(x), n_samples(release_s))
    for i in range(na):
        x[i] *= 0.5 - 0.5 * math.cos(math.pi * i / na)
    for i in range(nr):
        x[len(x) - 1 - i] *= 0.5 - 0.5 * math.cos(math.pi * i / nr)
    return x


def osc(freqs, partials=((1, 1.0),), phase=0.0):
    """Phase-continuous oscillator following a per-sample frequency list.

    partials: (harmonic number, amplitude). Harmonics above 0.45 * RATE are
    dropped sample by sample, so sweeps stay alias-free.
    """
    out = []
    nyq = 0.45 * RATE
    for f in freqs:
        phase += 2 * math.pi * f / RATE
        s = 0.0
        for k, a in partials:
            if k * f < nyq:
                s += a * math.sin(k * phase)
        out.append(s)
    return out


def silence(seconds):
    return [0.0] * n_samples(seconds)


def prim_chirp(rng):
    dur = rng.uniform(0.04, 0.16)
    f0, f1 = rng.uniform(900, 4200), rng.uniform(900, 4500)
    curve = rng.choice((0.5, 1.0, 2.0))
    n = n_samples(dur)
    freqs = [f0 * (f1 / f0) ** ((i / n) ** curve) for i in range(n)]
    return edge_fade(osc(freqs, DROID_PARTIALS), 0.003, 0.006)


def prim_warble(rng):
    dur = rng.uniform(0.08, 0.22)
    fc = rng.uniform(1400, 3200)
    depth = rng.uniform(250, 900)
    rate = rng.uniform(14, 32)
    n = n_samples(dur)
    freqs = [fc + depth * math.sin(2 * math.pi * rate * i / RATE) for i in range(n)]
    return edge_fade(osc(freqs, DROID_PARTIALS), 0.004, 0.010)


def prim_blips(rng):
    out = []
    for _ in range(rng.randint(2, 5)):
        n = n_samples(rng.uniform(0.018, 0.045))
        f = rng.choice((1046, 1318, 1568, 1760, 2093, 2637, 3136, 3520))
        f *= rng.uniform(0.97, 1.03)
        out += edge_fade(osc([f] * n, DROID_PARTIALS), 0.002, 0.004)
        out += silence(rng.uniform(0.008, 0.025))
    return out


def prim_burble(rng):
    """Random pitch steps with portamento, ring-modulated for an electronic edge."""
    dur = rng.uniform(0.10, 0.25)
    step = n_samples(rng.uniform(0.010, 0.022))
    lo, hi = 1000, rng.uniform(2500, 4200)
    n = n_samples(dur)
    target = f = rng.uniform(lo, hi)
    glide = 1 - math.exp(-1 / n_samples(0.003))
    freqs = []
    for i in range(n):
        if i % step == 0:
            target = rng.uniform(lo, hi)
        f += (target - f) * glide
        freqs.append(f)
    a = osc(freqs)
    b = osc([v * 1.5 for v in freqs])
    x = [0.6 * a[i] + 0.8 * a[i] * b[i] for i in range(n)]
    return edge_fade(x, 0.004, 0.010)


def prim_whistle(rng):
    dur = rng.uniform(0.12, 0.30)
    f0, f1 = rng.uniform(1200, 2600), rng.uniform(1500, 3800)
    vib_rate, vib_depth = rng.uniform(5, 8), rng.uniform(0.01, 0.03)
    n = n_samples(dur)
    freqs = []
    for i in range(n):
        u = 0.5 - 0.5 * math.cos(math.pi * i / n)
        f = f0 + (f1 - f0) * u
        freqs.append(f * (1 + vib_depth * math.sin(2 * math.pi * vib_rate * i / RATE)))
    return edge_fade(osc(freqs, DROID_PARTIALS), 0.008, 0.020)


PRIMITIVES = (
    (prim_chirp, 4),
    (prim_warble, 2),
    (prim_blips, 3),
    (prim_burble, 2),
    (prim_whistle, 2),
)


def speaker_shape(x, peak=0.9):
    """High-pass and treble shelf for the speaker, normalize, fade the edges."""
    x = Biquad.highpass(HIGHPASS_HZ).run(x)
    x = Biquad.high_shelf(SHELF_HZ, SHELF_DB).run(x)
    edge_fade(x, 0.0005, 0.002)
    m = max(abs(v) for v in x) or 1.0
    x = [v * peak / m for v in x]
    rms = math.sqrt(sum(v * v for v in x) / len(x))
    if rms > RMS_LIMIT:
        x = [v * RMS_LIMIT / rms for v in x]
    return x


def gen_droid(seed):
    rng = random.Random(seed)
    funcs = [f for f, w in PRIMITIVES for _ in range(w)]
    parts = []
    total = 0.0
    for _ in range(rng.randint(2, 5)):
        p = rng.choice(funcs)(rng)
        parts.append(p)
        total += len(p) / RATE
        if total > 0.6:
            break
        parts.append(silence(rng.uniform(0.0, 0.035)))
    return speaker_shape([v for p in parts for v in p])


def read_wav(path):
    try:
        w = wave.open(path, "rb")
    except (wave.Error, EOFError) as e:
        fail("%s: %s (only PCM WAV is supported)" % (path, e))
    with w:
        nch, width, rate, nframes = (
            w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes())
        raw = w.readframes(nframes)

    if width == 1:
        vals = [(b - 128) / 128.0 for b in raw]
    elif width == 2:
        a = array.array("h")
        a.frombytes(raw)
        if sys.byteorder == "big":
            a.byteswap()
        vals = [v / 32768.0 for v in a]
    elif width == 3:
        vals = []
        for i in range(0, len(raw) - 2, 3):
            v = int.from_bytes(raw[i:i + 3], "little", signed=True)
            vals.append(v / 8388608.0)
    elif width == 4:
        a = array.array("i")
        a.frombytes(raw)
        if sys.byteorder == "big":
            a.byteswap()
        vals = [v / 2147483648.0 for v in a]
    else:
        fail("%s: unsupported sample width %d" % (path, width))

    if nch > 1:  # mix down to mono
        vals = [sum(vals[i:i + nch]) / nch for i in range(0, len(vals) - nch + 1, nch)]
    return vals, rate


def resample(vals, rate):
    """To RATE: average over each output sample's span (down) or interpolate (up)."""
    if rate == RATE or not vals:
        return list(vals)
    n_out = int(len(vals) * RATE / rate)
    ratio = rate / RATE
    out = []
    if ratio > 1.0:
        cs = [0.0]
        for v in vals:
            cs.append(cs[-1] + v)

        def cum(x):  # area under the samples up to position x
            i = int(x)
            if i >= len(vals):
                return cs[-1]
            return cs[i] + (x - i) * vals[i]

        for j in range(n_out):
            a, b = j * ratio, (j + 1) * ratio
            out.append((cum(b) - cum(a)) / (b - a))
    else:
        for j in range(n_out):
            x = j * ratio
            i = int(x)
            frac = x - i
            nxt = vals[i + 1] if i + 1 < len(vals) else vals[i]
            out.append(vals[i] * (1.0 - frac) + nxt * frac)
    return out


def gen_wav(spec, base_dir):
    path = os.path.join(base_dir, spec["file"])
    vals, rate = read_wav(path)
    vals = resample(vals, rate)
    if "max_ms" in spec:
        vals = vals[: int(float(spec["max_ms"]) * RATE / 1000.0)]
    if spec.get("dc_remove", True) and vals:
        mean = sum(vals) / len(vals)
        vals = [v - mean for v in vals]
    if spec.get("normalize", True) and vals:
        peak = max(abs(v) for v in vals)
        if peak > 0:
            vals = [v / peak for v in vals]
    return vals


def finish(vals, spec):
    """Gain, fades, then 8-bit unsigned."""
    gain = float(spec.get("gain", 0.5))
    if not 0.0 < gain <= 1.0:
        fail("sound '%s': gain must be in (0, 1]" % spec["name"])
    loop = bool(spec.get("loop", False)) and spec["type"] == "tone"
    fade = int(round(float(spec.get("fade_ms", 0 if loop else 2)) * RATE / 1000.0))
    fade = min(fade, len(vals) // 2)

    dither = bool(spec.get("dither", spec["type"] != "tone"))
    rng = random.Random(1)  # same dither every build

    out = bytearray()
    n = len(vals)
    for i, v in enumerate(vals):
        v *= gain
        if fade:
            if i < fade:
                v *= i / fade
            elif i >= n - fade:
                v *= (n - 1 - i) / fade
        d = (rng.random() - rng.random()) if dither else 0.0  # TPDF dither
        q = 128 + int(round(127.0 * max(-1.0, min(1.0, v)) + d))
        out.append(max(1, min(255, q)))
    # begin and end exactly at silence, so nothing starts or ends with a step
    for i in range(min(4, len(out))):
        if fade:
            out[i] = 128
            out[-1 - i] = 128
    if not out:
        fail("sound '%s' is empty" % spec["name"])
    return bytes(out)


def write_wav(path, data):
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(1)
        w.setframerate(RATE)
        w.writeframes(data)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--spec", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--wav-dir", help="also write each sound as a WAV file here")
    ap.add_argument("--prefix", default="sound_")
    args = ap.parse_args()

    with open(args.spec) as f:
        specs = json.load(f)
    if not isinstance(specs, list):
        fail("the spec must be a JSON list of sounds")
    base_dir = os.path.dirname(os.path.abspath(args.spec))

    os.makedirs(args.out_dir, exist_ok=True)
    if args.wav_dir:
        os.makedirs(args.wav_dir, exist_ok=True)

    sounds = []  # (name, data)
    groups = []  # (group name, [sound names])
    names = set()
    for spec in specs:
        name = spec.get("name", "")
        if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
            fail("bad or missing sound name: %r" % name)
        kind = spec.get("type")
        if kind not in ("tone", "wav", "droid"):
            fail("sound '%s': type must be 'tone', 'wav' or 'droid'" % name)

        if kind == "droid":
            count = int(spec.get("count", 1))
            seed = int(spec.get("seed", 1000))
            if count < 1:
                fail("sound '%s': count must be at least 1" % name)
            made = []
            for i in range(count):
                sub = "%s_%d" % (name, i) if count > 1 else name
                made.append((sub, gen_droid(seed + i)))
            if count > 1:
                groups.append((name, [s for s, _ in made]))
        else:
            made = [(name, gen_tone(spec) if kind == "tone" else gen_wav(spec, base_dir))]

        for sub, vals in made:
            if sub in names:
                fail("duplicate sound name '%s'" % sub)
            names.add(sub)
            data = finish(vals, dict(spec, name=sub))
            sounds.append((sub, data))
            if args.wav_dir:
                write_wav(os.path.join(args.wav_dir, sub + ".wav"), data)

    with open(os.path.join(args.out_dir, "sounds.h"), "w") as h:
        h.write("// Generated by make_sounds.py from %s; do not edit.\n"
                % os.path.basename(args.spec))
        h.write("#pragma once\n\n#include \"audio/sound.h\"\n\n")
        for name, data in sounds:
            h.write("extern const AudioSound %s%s; // %d samples, %.0f ms\n"
                    % (args.prefix, name, len(data), len(data) * 1000.0 / RATE))
        for gname, members in groups:
            h.write("\n#define %s%s_count %d\n" % (args.prefix, gname, len(members)))
            h.write("extern const AudioSound *const %s%s_list[]; // %s_0 ... %s_%d\n"
                    % (args.prefix, gname, gname, gname, len(members) - 1))

    with open(os.path.join(args.out_dir, "sounds.cpp"), "w") as c:
        c.write("// Generated by make_sounds.py from %s; do not edit.\n"
                % os.path.basename(args.spec))
        c.write("#include <cstdint>\n\n#include \"sounds.h\"\n\n")
        for name, data in sounds:
            c.write("static const uint8_t %s_data[] = {\n" % name)
            for i in range(0, len(data), 16):
                c.write("    " + ", ".join(str(b) for b in data[i:i + 16]) + ",\n")
            c.write("};\n")
            c.write("const AudioSound %s%s = {%s_data, sizeof(%s_data)};\n\n"
                    % (args.prefix, name, name, name))
        for gname, members in groups:
            c.write("const AudioSound *const %s%s_list[] = {\n" % (args.prefix, gname))
            for m in members:
                c.write("    &%s%s,\n" % (args.prefix, m))
            c.write("};\n\n")

    total = sum(len(d) for _, d in sounds)
    print("make_sounds: %d sounds, %d bytes" % (len(sounds), total))


if __name__ == "__main__":
    main()
