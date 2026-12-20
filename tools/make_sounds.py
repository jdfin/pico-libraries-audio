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

  Both:
      "gain"      0..1, fraction of full scale (default 0.5). Full scale is
                  loud; most sounds want 0.1 to 0.5.
      "fade_ms"   fade in and out, in milliseconds (default 2; 0 for none)
      "loop"      true: make the sound safe to loop (tones only: cut at a whole
                  number of cycles, and no fade)

Also, with --wav-dir, writes each sound as <name>.wav there to listen to.
"""

import argparse
import array
import json
import math
import os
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

    out = bytearray()
    n = len(vals)
    for i, v in enumerate(vals):
        v *= gain
        if fade:
            if i < fade:
                v *= i / fade
            elif i >= n - fade:
                v *= (n - 1 - i) / fade
        q = 128 + int(round(127.0 * max(-1.0, min(1.0, v))))
        out.append(max(1, min(255, q)))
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

    sounds = []
    names = set()
    for spec in specs:
        name = spec.get("name", "")
        if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
            fail("bad or missing sound name: %r" % name)
        if name in names:
            fail("duplicate sound name '%s'" % name)
        names.add(name)
        kind = spec.get("type")
        if kind == "tone":
            vals = gen_tone(spec)
        elif kind == "wav":
            vals = gen_wav(spec, base_dir)
        else:
            fail("sound '%s': type must be 'tone' or 'wav'" % name)
        data = finish(vals, spec)
        sounds.append((name, data))
        if args.wav_dir:
            write_wav(os.path.join(args.wav_dir, name + ".wav"), data)

    with open(os.path.join(args.out_dir, "sounds.h"), "w") as h:
        h.write("// Generated by make_sounds.py from %s; do not edit.\n"
                % os.path.basename(args.spec))
        h.write("#pragma once\n\n#include \"audio/sound.h\"\n\n")
        for name, data in sounds:
            h.write("extern const AudioSound %s%s; // %d samples, %.0f ms\n"
                    % (args.prefix, name, len(data), len(data) * 1000.0 / RATE))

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

    total = sum(len(d) for _, d in sounds)
    print("make_sounds: %d sounds, %d bytes" % (len(sounds), total))


if __name__ == "__main__":
    main()
