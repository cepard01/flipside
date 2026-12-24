#!/usr/bin/env python3
"""Tests for tools/nam_convert.py (run by `make test`)."""
import binascii
import copy
import json
import struct
import sys

sys.path.insert(0, "tools")
import nam_convert as nc  # noqa: E402

failures = 0


def check(cond, msg):
    global failures
    if not cond:
        failures += 1
        print(f"FAIL: {msg}")


# Synthetic generated model round-trips through the subset parser.
synth = nc.synthetic_nam()
parsed = nc.parse_nam(json.dumps(synth))
check(len(parsed["weights"]) == 1871, "synthetic weight count")
check(parsed["sample_rate"] == 48000, "synthetic sample rate")
check(parsed["name"] == "SYNTHETIC TEST", "synthetic name")
binary, clipped = nc.build_binary(parsed, synthetic=True)
check(len(binary) == nc.BINARY_SIZE == 3878, "binary size")
check(binary[:4] == b"FNM1" and binary[4] == 1 and
      binary[5] == 1, "binary header")
crc = binascii.crc32(binary[:132] + binary[nc.HEADER:]) & 0xFFFFFFFF
check(crc == struct.unpack_from("<I", binary, 132)[0],
      "binary crc32")
check(clipped == 0, "synthetic clips nothing")

# Quantization: dequantized weights stay within one step of the
# originals, and q bounds hold (the firmware overflow proof).
q = struct.unpack_from("<1871h", binary, nc.HEADER)
exponents = [struct.unpack_from("<b", binary, 40 + g)[0]
             for g in range(nc.GROUPS)]
group_of = {}
for gi, (indices, qmax) in enumerate(nc.group_indices()):
    for i in indices:
        group_of[i] = (gi, qmax)
worst = 0.0
for i, w in enumerate(parsed["weights"]):
    if i in group_of:
        gi, qmax = group_of[i]
        check(abs(q[i]) <= qmax, f"q bound at {i}")
        step = (2.0 ** exponents[gi]) / 2048.0
        worst = max(worst, abs(q[i] * step - w) / step)
    else:
        worst = max(worst, abs(q[i] / 2048.0 - w) * 2048.0)
check(worst <= 0.51, f"quantization within half step ({worst})")

# A2 container: Lite leaf is picked, Full leaf ignored.
full = copy.deepcopy(synth)
full["weights"] = [0.0] * 5000
full["config"]["layers_configs"][0]["channels"] = 8
container = {
    "version": "0.7.0",
    "architecture": "SlimmableContainer",
    "config": {"models": [synth, full]},
    "weights": [],
    "sample_rate": 48000,
    "metadata": {"name": "CONTAINER TEST", "loudness": -24.0},
}
parsed_c = nc.parse_nam(json.dumps(container))
check(parsed_c["name"] == "CONTAINER TEST", "container metadata")
check(len(parsed_c["weights"]) == 1871, "container picks Lite")
binary_c, _ = nc.build_binary(parsed_c)
check(struct.unpack_from("<H", binary_c, 14)[0] == 200,
      "loudness -24 -> output gain 200%")

# Rejections name the reason.
def rejects(model, needle, msg):
    try:
        nc.parse_nam(json.dumps(model))
        check(False, msg + " (accepted!)")
    except nc.NamError as exc:
        check(needle in str(exc), f"{msg} (got: {exc})")

bad = copy.deepcopy(synth)
bad["weights"] = bad["weights"][:-1]
rejects(bad, "1870 weights", "short weights rejected")
bad = copy.deepcopy(synth)
bad["architecture"] = "LSTM"
rejects(bad, "not WaveNet", "LSTM rejected")
bad = copy.deepcopy(synth)
bad["architecture"] = "Sequential"
rejects(bad, "Sequential", "Sequential rejected")
bad = copy.deepcopy(synth)
bad["config"]["layers_configs"][0]["channels"] = 8
rejects(bad, "channels=8", "8-channel config rejected")
bad = copy.deepcopy(synth)
bad["config"]["layers_configs"][2]["dilations"] = [1, 7]
rejects(bad, "dilations", "wrong dilations rejected")
bad = copy.deepcopy(synth)
bad["config"]["layers_configs"][0]["activation"] = "Tanh"
rejects(bad, "activation", "Tanh rejected")
bad = copy.deepcopy(synth)
bad["weights"][0] = float("inf")
try:
    nc.parse_nam(json.dumps(bad))
    check(False, "inf weight accepted")
except (nc.NamError, ValueError):
    pass

# Large weights normalize by exponent instead of clipping.
big = copy.deepcopy(synth)
big["weights"][0] = 30.0
parsed_b = nc.parse_nam(json.dumps(big))
binary_b, clipped_b = nc.build_binary(parsed_b)
check(clipped_b == 0, "large weight normalized, not clipped")
q_b = struct.unpack_from("<1871h", binary_b, nc.HEADER)
e0 = struct.unpack_from("<b", binary_b, 40)[0]
check(abs(q_b[0] * (2.0 ** e0) / 2048.0 - 30.0) < 0.02,
      "large weight value preserved")

print("nam_convert: FAIL" if failures else "nam_convert: PASS")
sys.exit(1 if failures else 0)
