#!/usr/bin/env python3
"""nam_convert.py — .nam (A2-Lite subset) -> FLIPSIDE FNM1 binary.

Original converter written from the public .nam file-format
facts (JSON envelope: version/architecture/config/weights/
sample_rate/metadata) and the public A2-Lite topology (23
layers, 3 channels, 1,871 weights). No NAM code or weights are
copied; this tool only reads a model file the user supplies.

Accepted subset (anything else is rejected with the reason):
  - a plain "WaveNet" model with exactly 1,871 weights whose
    config, when present, matches the A2-Lite shape (3
    channels, kernels 6x7+15,15+6x7, dilations
    1,3,7,17,41,101,239 / 1,13, LeakyReLU, no gating/FiLM,
    head kernel 16), or
  - a "SlimmableContainer" (the usual A2 file) containing such
    a leaf among config.models — the 1,871-weight leaf is the
    A2-Lite; the larger leaf is ignored.
Sequential/LSTM/standard-WaveNet models are NOT accepted.

The device runs at 44,118 Hz with no resampler, so a 48 kHz
model's time constants shift ~8%; non-48 kHz models need
--allow-sr. Quantization: per-group exponents, value =
q/2048 * 2^e, |q| <= 4095 (2047 for the k=15 conv groups);
biases are Q11. See include/flip_nam.h for the binary layout.

    python3 tools/nam_convert.py model.nam -o model.fnm
    python3 tools/nam_convert.py --synthetic test.nam
    python3 tools/nam_convert.py --info model.nam
License: GPL-3.0-only.
"""
import argparse
import binascii
import json
import math
import struct
import sys

LAYERS = 23
CHANNELS = 3
WEIGHTS = 1871
GROUPS = 72
HEADER = 136
BINARY_SIZE = HEADER + 2 * WEIGHTS
KERNEL = [6] * 14 + [15, 15] + [6] * 7
DILATION = [1, 3, 7, 17, 41, 101, 239] * 2 + [1, 13] + \
    [1, 3, 7, 17, 41, 101, 239]
STACK_DILATIONS = [[1, 3, 7, 17, 41, 101, 239],
                   [1, 3, 7, 17, 41, 101, 239],
                   [1, 13],
                   [1, 3, 7, 17, 41, 101, 239]]
STACK_KERNELS = [6, 6, 15, 6]
W_HEAD = 1821


class NamError(ValueError):
    pass


def layer_offset(layer):
    off = 3
    for i in range(layer):
        off += 9 * KERNEL[i] + 18
    return off


def group_indices():
    """72 weight groups: (stream indices, qmax). Biases are not
    in any group (plain Q11)."""
    groups = [(list(range(3)), 4095)]  # rechannel
    for layer in range(LAYERS):
        base = layer_offset(layer)
        k = KERNEL[layer]
        groups.append((list(range(base, base + 9 * k)),
                        2047 if k == 15 else 4095))       # conv
        groups.append((list(range(base + 9 * k + 3,
                                   base + 9 * k + 6)), 4095))  # mixin
        groups.append((list(range(base + 9 * k + 6,
                                   base + 9 * k + 15)), 4095))  # 1x1
    groups.append((list(range(W_HEAD, W_HEAD + 48)), 4095))  # head
    groups.append(([W_HEAD + 49], 4095))                     # scale
    assert len(groups) == GROUPS
    return groups


def bias_indices():
    out = []
    for layer in range(LAYERS):
        base = layer_offset(layer)
        k = KERNEL[layer]
        out += list(range(base + 9 * k, base + 9 * k + 3))
        out += list(range(base + 9 * k + 15, base + 9 * k + 18))
    out.append(W_HEAD + 48)
    return out


def _check_config(config):
    """Validate recognized config fields against A2-Lite.
    Unknown keys are ignored (format facts only); a recognized
    mismatch is a hard reject so a different topology can never
    be silently misread as A2-Lite."""
    if not isinstance(config, dict):
        return
    stacks = config.get("layers_configs") or config.get("layers")
    if isinstance(stacks, list) and stacks:
        if len(stacks) != 4:
            raise NamError(
                f"config has {len(stacks)} layer stacks, "
                "A2-Lite has 4")
        for i, st in enumerate(stacks):
            if not isinstance(st, dict):
                continue
            ch = st.get("channels")
            if ch is not None and ch != CHANNELS:
                raise NamError(
                    f"stack {i} channels={ch}, A2-Lite is 3 "
                    "(this looks like A2-Full or standard NAM)")
            dil = st.get("dilations")
            if dil is not None and list(dil) != STACK_DILATIONS[i]:
                raise NamError(
                    f"stack {i} dilations {dil} != A2-Lite "
                    f"{STACK_DILATIONS[i]}")
            kern = st.get("kernel_size", st.get("kernel_sizes"))
            if kern is not None:
                want = STACK_KERNELS[i]
                got = kern if isinstance(kern, int) else \
                    (kern[0] if kern else None)
                if got != want:
                    raise NamError(
                        f"stack {i} kernel {kern} != A2-Lite {want}")
            act = st.get("activation")
            if act is not None:
                name = act.get("type") if isinstance(act, dict) \
                    else act
                if isinstance(name, str) and \
                        name.lower() not in ("leakyrelu",
                                             "leaky_relu"):
                    raise NamError(
                        f"stack {i} activation {name!r} != "
                        "LeakyReLU")
            if st.get("gated"):
                raise NamError(f"stack {i} is gated; unsupported")
            for key in ("film", "condition_dsp", "groups"):
                if st.get(key):
                    raise NamError(
                        f"stack {i} uses {key}; unsupported")
    head = config.get("head")
    if isinstance(head, dict):
        ks = head.get("kernel_sizes") or head.get("kernel_size")
        if ks is not None:
            got = ks if isinstance(ks, int) else (ks[0] if ks
                                                  else None)
            if got != 16:
                raise NamError(f"head kernel {ks} != 16")


def find_leaf(model):
    """Return the A2-Lite leaf model dict or raise NamError."""
    if not isinstance(model, dict):
        raise NamError("top level is not a JSON object")
    arch = model.get("architecture")
    config = model.get("config") or {}
    children = config.get("models") if isinstance(config, dict) \
        else None
    if arch == "SlimmableContainer" or (
            arch != "WaveNet" and isinstance(children, list)):
        if not isinstance(children, list) or not children:
            raise NamError("container without config.models")
        errors = []
        for child in children:
            try:
                return find_leaf(child)
            except NamError as exc:
                errors.append(str(exc))
        raise NamError(
            "no A2-Lite (1871-weight WaveNet) leaf in container: "
            + "; ".join(errors))
    if arch == "Sequential":
        raise NamError(
            "Sequential models are not supported (single "
            "A2-Lite WaveNet only)")
    if arch != "WaveNet":
        raise NamError(
            f"architecture {arch!r} is not WaveNet; only the "
            "A2-Lite WaveNet subset is supported")
    weights = model.get("weights")
    if not isinstance(weights, list):
        raise NamError("weights is not a list")
    if len(weights) != WEIGHTS:
        raise NamError(
            f"{len(weights)} weights, A2-Lite has {WEIGHTS} "
            "(A2-Full/standard NAM do not fit this device mode)")
    for w in weights:
        if not isinstance(w, (int, float)) or \
                not math.isfinite(w):
            raise NamError("weights contain a non-finite value")
    _check_config(config)
    return model


def parse_nam(text):
    try:
        model = json.loads(text)
    except json.JSONDecodeError as exc:
        raise NamError(f"not valid JSON: {exc}") from exc
    leaf = find_leaf(model)
    meta = {}
    for src in (leaf, model):  # container metadata wins
        if isinstance(src.get("metadata"), dict):
            meta.update(src["metadata"])
    sr = leaf.get("sample_rate", model.get("sample_rate", 48000))
    return {
        "weights": [float(w) for w in leaf["weights"]],
        "sample_rate": int(round(float(sr))),
        "name": str(meta.get("name") or "NAM MODEL"),
        "loudness": meta.get("loudness"),
        "metadata": meta,
    }


def output_gain_from_loudness(loudness):
    """NAM player convention: gain_dB = -18 - loudness."""
    if not isinstance(loudness, (int, float)) or \
            not math.isfinite(loudness):
        return 100
    pct = 100.0 * 10.0 ** ((-18.0 - float(loudness)) / 20.0)
    return int(round(max(25.0, min(300.0, pct))))


def quantize(weights):
    """Float stream weights -> (int16 list, exponents, clipped)."""
    q = [0] * WEIGHTS
    exponents = [0] * GROUPS
    clipped = 0
    for gi, (indices, qmax) in enumerate(group_indices()):
        peak = max(abs(weights[i]) for i in indices)
        if peak == 0:
            continue
        e = math.ceil(math.log2(peak * 2048.0 / qmax))
        e = max(-8, min(8, e))
        exponents[gi] = e
        scale = 2048.0 / (2.0 ** e)
        for i in indices:
            v = round(weights[i] * scale)
            if v > qmax or v < -qmax:
                clipped += 1
                v = max(-qmax, min(qmax, v))
            q[i] = v
    for i in bias_indices():
        v = round(weights[i] * 2048.0)
        if v > 32767 or v < -32768:
            clipped += 1
            v = max(-32768, min(32767, v))
        q[i] = v
    return q, exponents, clipped


def build_binary(parsed, input_gain=100, output_gain=None,
                 synthetic=False, name=None):
    weights = parsed["weights"]
    q, exponents, clipped = quantize(weights)
    if output_gain is None:
        output_gain = output_gain_from_loudness(
            parsed.get("loudness"))
    input_gain = max(10, min(400, int(input_gain)))
    output_gain = max(10, min(400, int(output_gain)))
    buf = bytearray(BINARY_SIZE)
    buf[0:4] = b"FNM1"
    buf[4] = 1
    buf[5] = 1 if synthetic else 0
    struct.pack_into("<I", buf, 6, parsed["sample_rate"])
    struct.pack_into("<H", buf, 10, WEIGHTS)
    struct.pack_into("<H", buf, 12, input_gain)
    struct.pack_into("<H", buf, 14, output_gain)
    raw_name = (name or parsed["name"]).encode(
        "ascii", "replace")[:24]
    buf[16:16 + len(raw_name)] = raw_name
    for gi, e in enumerate(exponents):
        buf[40 + gi] = e & 0xFF
    struct.pack_into("<1871h", buf, HEADER, *q)
    crc = binascii.crc32(bytes(buf[:132]) +
                         bytes(buf[HEADER:])) & 0xFFFFFFFF
    struct.pack_into("<I", buf, 132, crc)
    return bytes(buf), clipped


def synthetic_weights():
    """Deterministic test-model recipe; identical floats to the
    firmware built-in synthetic (dsp/flip_nam.c)."""
    w = [0.0] * WEIGHTS

    def put(idx, q):
        w[idx] = q / 2048.0

    put(0, 1600); put(1, 900); put(2, -500)
    for layer in range(LAYERS):
        base = layer_offset(layer)
        k = KERNEL[layer]
        for oc in range(3):
            for ic in range(3):
                for tap in range(k):
                    age = k - 1 - tap
                    if oc == ic and age == 0:
                        q = 370
                    elif oc == ic:
                        q = -(70 // age) if age % 2 else 70 // age
                    elif age == 0:
                        q = 60
                    else:
                        q = ((layer * 37 + oc * 17 + ic * 11 +
                              tap * 7) % 61) - 30
                    put(base + (oc * 3 + ic) * k + tap, q)
        at = base + 9 * k
        put(at + 3, 160); put(at + 4, 80); put(at + 5, -40)
        for oc in range(3):
            for ic in range(3):
                put(at + 6 + oc * 3 + ic, 245 if oc == ic else 40)
    head0 = [130, 90, 60, 40, 28, 19, 13, 9,
             6, 4, 3, 2, 2, 1, 1, 1]
    for age in range(16):
        tap = 15 - age
        put(W_HEAD + tap, head0[age])
        put(W_HEAD + 16 + tap, head0[age] // 2)
        put(W_HEAD + 32 + tap, -(head0[age] // 4))
    put(W_HEAD + 49, 2048)
    return w


def synthetic_nam():
    return {
        "version": "0.7.0",
        "architecture": "WaveNet",
        "config": {
            "layers_configs": [
                {"input_size": 1, "condition_size": 1,
                 "channels": 3, "head_size": 3,
                 "kernel_size": STACK_KERNELS[i],
                 "dilations": STACK_DILATIONS[i],
                 "activation": "LeakyReLU", "gated": False}
                for i in range(4)],
            "head": {"in_channels": 3, "out_channels": 1,
                     "kernel_sizes": [16]},
            "head_scale": 1.0,
        },
        "metadata": {"name": "SYNTHETIC TEST",
                     "gear_type": "amp", "tone_type": "crunch"},
        "weights": synthetic_weights(),
        "sample_rate": 48000,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input", nargs="?",
                    help=".nam file to convert (or --info)")
    ap.add_argument("-o", "--output", help="FNM1 output path")
    ap.add_argument("--synthetic", metavar="PATH",
                    help="write the generated test .nam to PATH")
    ap.add_argument("--info", action="store_true",
                    help="print model facts, convert nothing")
    ap.add_argument("--name", help="override model name (24 ch)")
    ap.add_argument("--input-gain", type=int, default=100,
                    help="input trim percent (default 100)")
    ap.add_argument("--output-gain", type=int, default=None,
                    help="output trim percent (default: from "
                         "loudness metadata, else 100)")
    ap.add_argument("--allow-sr", action="store_true",
                    help="accept a non-48000 sample rate")
    args = ap.parse_args(argv)

    if args.synthetic:
        with open(args.synthetic, "w") as fh:
            json.dump(synthetic_nam(), fh)
        print(f"wrote synthetic test model {args.synthetic} "
              f"({WEIGHTS} weights)")
        if not args.input:
            return 0
    if not args.input:
        ap.error("input .nam required (or --synthetic)")
    with open(args.input) as fh:
        parsed = parse_nam(fh.read())
    if parsed["sample_rate"] != 48000 and not args.allow_sr:
        raise NamError(
            f"sample_rate {parsed['sample_rate']} != 48000; "
            "the device has no resampler (use --allow-sr to "
            "accept the time-constant shift)")
    binary, clipped = build_binary(
        parsed, input_gain=args.input_gain,
        output_gain=args.output_gain, name=args.name)
    out_gain = struct.unpack_from("<H", binary, 14)[0]
    print(f"{parsed['name']}: {WEIGHTS} weights, "
          f"sr {parsed['sample_rate']}, output gain {out_gain}%, "
          f"{clipped} clipped values, binary {len(binary)} B, "
          f"crc32 {struct.unpack_from('<I', binary, 132)[0]:08x}")
    if clipped:
        print("warning: clipped weights lose accuracy; the "
              "model still loads", file=sys.stderr)
    if args.info:
        return 0
    if not args.output:
        ap.error("-o output required (or --info)")
    with open(args.output, "wb") as fh:
        fh.write(binary)
    print(f"wrote {args.output}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (NamError, OSError) as exc:
        print(f"nam_convert: {exc}", file=sys.stderr)
        sys.exit(1)
