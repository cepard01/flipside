#!/usr/bin/env python3
"""Block I DSP quality study: drive aliasing and cab FIR length.

Reproduces the numbers in docs/dsp-quality.md with the stdlib
only. The drive simulation mirrors dsp/flip_fx.c: rational
tanh shape x(27+x^2)/(27+9x^2), 1x vs the 2x path (Lagrange
midpoint interpolation, shape at 88.2 kHz, [1 2 1]/4
decimation), then the post-drive one-pole (k=0.35).

    python3 tools/dsp_quality_study.py
"""
import math

FS = 44118.0


def shape(x):
    # Exact legacy curve: mul_wide clamped x^2, the numerator
    # and the 9x^2 term to +/-32 (see dsp/flip_fx.c).
    x = max(-8.0, min(8.0, x))
    x2 = min(x * x, 32.0)
    num = max(-32.0, min(32.0, x * (27.0 + x2)))
    den = 27.0 + min(9.0 * x2, 32.0)
    return num / den


def drive(u, oversampled):
    if not oversampled:
        y = [shape(v) for v in u]
    else:
        sm = []
        for n in range(len(u)):
            if n < 2:
                mid = u[n]
            else:
                mid = -0.125 * u[n - 2] + 0.75 * u[n - 1] + 0.375 * u[n]
            sm.append(shape(mid))
        sx = [shape(v) for v in u]
        y = [sx[0]] + [
            0.25 * sm[n] + 0.5 * sx[n] + 0.25 * sm[n + 1]
            for n in range(len(u) - 1)
        ]
    out, state = [], 0.0
    for v in y:  # post-drive one-pole fizz control
        state += (v - state) * 0.35
        out.append(state)
    return out


def bin_power(y, freq):
    re = im = 0.0
    for n, v in enumerate(y):
        ph = 2.0 * math.pi * freq * n / FS
        re += v * math.cos(ph)
        im -= v * math.sin(ph)
    return re * re + im * im


def alias_table():
    print("Drive alias/legit (dB), sine into gain + bias 0.1, post-LP 0.35")
    print(f"{'f0':>6} {'gain':>5} {'1x':>7} {'2x':>7} {'improvement':>12}")
    for f0 in (3000.0, 5000.0, 6000.0):
        for gain in (5.0, 20.0, 60.0):
            n = int(FS)
            u = [gain * 0.5 * math.sin(2 * math.pi * f0 * i / FS) + 0.1
                 for i in range(n)]
            legit_f, alias_f = [], []
            k = 1
            while k * f0 < 200000:
                f = k * f0
                folded = abs(f - round(f / FS) * FS)
                if f < FS / 2:
                    legit_f.append(f)
                elif folded > 100:
                    alias_f.append(folded)
                k += 1
            row = []
            for os_ in (False, True):
                y = drive(u, os_)[5000:]
                legit = sum(bin_power(y, f) for f in legit_f)
                alias = sum(bin_power(y, f) for f in alias_f)
                row.append(10 * math.log10(alias / legit))
            print(f"{f0:6.0f} {gain:5.0f} {row[0]:7.1f} {row[1]:7.1f} "
                  f"{row[0] - row[1]:11.1f} dB")


def cab_taps(fc, n_taps):
    taps = []
    for i in range(n_taps):
        n = i - (n_taps - 1) / 2.0
        sinc = (2 * fc / FS if n == 0 else
                math.sin(2 * math.pi * fc * n / FS) / (math.pi * n))
        win = 0.54 - 0.46 * math.cos(2 * math.pi * i / (n_taps - 1))
        taps.append(sinc * win)
    total = sum(taps)
    return [t / total for t in taps]


def response(taps, freq):
    re = im = 0.0
    for i, t in enumerate(taps):
        ph = 2 * math.pi * freq * i / FS
        re += t * math.cos(ph)
        im -= t * math.sin(ph)
    return math.hypot(re, im)


def cab_table():
    print("\nCab FIR (Hamming sinc): ripple to 0.7fc, stopband max >1.6fc")
    for fc in (4000.0, 5600.0, 7000.0):
        print(f"fc={fc:.0f} Hz")
        print(f"  {'N':>4} {'MAC/ch':>7} {'latency':>8} {'ripple':>8} "
              f"{'stopmax':>8}")
        for n_taps in (32, 48, 64, 96, 128, 256):
            taps = cab_taps(fc, n_taps)
            pb = [response(taps, fc * 0.7 * i / 40) for i in range(41)]
            sb = [response(taps, fc * 1.6 + (FS / 2 - fc * 1.6) * i / 200)
                  for i in range(201)]
            ripple = 20 * math.log10(max(pb) / min(pb))
            stop = 20 * math.log10(max(sb))
            print(f"  {n_taps:4d} {n_taps // 2:7d} "
                  f"{(n_taps - 1) / 2 / FS * 1000:7.2f}ms "
                  f"{ripple:7.2f}dB {stop:7.1f}dB")


if __name__ == "__main__":
    alias_table()
    cab_table()
