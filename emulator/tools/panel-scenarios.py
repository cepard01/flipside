#!/usr/bin/env python3
"""Scripted Pocket AMP panel scenarios with frame-hash assertions.

Scenarios live in tests/panel-scenarios.json. Firmware binaries are
validation-only and never committed; each scenario names an env var
pointing at a local file:

    STOCK_FWSC=/path/Pocket_AMP.fwsc \
    ONYX_FWSC=/path/Onyx_1.19.fwsc \
    PENDEL_BIN=/path/pendel-app.bin \
    FLIPSIDE_BIN=/path/flipside.bin \
    python3 tools/panel-scenarios.py [--only stock,flipside]

A scenario whose env var is unset (or file missing) is SKIPped, unless
--require is given. --record writes the observed snapshot hashes back
into the manifest (review the frames before committing them).
--validate only parses/checks the manifest (used by CI, no firmware).
--emu overrides the emulator path (default target/release/fm1-emu,
or $FM1_EMU). Runs are slow: the interpreter is ~40x slower than real
time on a small VM, so a 4.6 s scenario can take minutes of wall time.
"""
import argparse, hashlib, json, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MANIFEST = os.path.join(ROOT, "tests", "panel-scenarios.json")


def load():
    with open(MANIFEST) as f:
        return json.load(f)


def validate(doc):
    names = set()
    for sc in doc["scenarios"]:
        assert sc["name"] not in names, f"duplicate scenario {sc['name']}"
        names.add(sc["name"])
        assert sc["kind"] in ("fwsc", "bin"), sc
        labels = [s["label"] for s in sc["snaps"]]
        assert len(labels) == len(set(labels)), sc["name"]
        for s in sc["snaps"]:
            assert 0 < s["ms"] < sc["ms"], (sc["name"], s)
            assert s["sha256"] is None or re.fullmatch(r"[0-9a-f]{64}", s["sha256"]), s
        for a, b in sc.get("distinct", []):
            assert a in labels and b in labels, (sc["name"], a, b)
        for item in sc["keys"].split(","):
            assert re.fullmatch(r"\d+(-\d+)?:[A-Za-z0-9]+(:.+)?", item), item
    return names


def run(sc, fw, emu):
    os.makedirs(os.path.join(ROOT, "out"), exist_ok=True)
    os.makedirs(os.path.join(ROOT, "work"), exist_ok=True)
    snaps = ",".join(str(s["ms"]) for s in sc["snaps"])
    for s in sc["snaps"]:  # no stale frame may pass for this run
        p = os.path.join(ROOT, "work", f"lcd_{s['ms']}.bmp")
        if os.path.exists(p):
            os.remove(p)
    wav = os.path.join("out", f"panel-{sc['name']}.wav")
    cmd = [emu, "--fast", "--ms", str(sc["ms"]), "--snap", snaps,
           "--wav", wav, "--keys", sc["keys"]]
    tmp = None
    if sc["kind"] == "fwsc":
        cmd += ["--fwsc", fw]
    else:  # bare app.bin: 0x120 XIP pad, board flag, entry (see POCKETAMP.md)
        fd, tmp = tempfile.mkstemp(suffix="-xip.bin")
        with os.fdopen(fd, "wb") as f:
            f.write(b"\0" * 0x120 + open(fw, "rb").read())
        cmd += ["--bin", tmp, "--board", "pocketamp", "--entry", "02000120"]
    log_path = os.path.join(ROOT, "out", f"panel-{sc['name']}.log")
    try:
        with open(log_path, "w") as log:
            rc = subprocess.run(cmd, cwd=ROOT, stdout=log,
                                stderr=subprocess.STDOUT, timeout=int(os.environ.get("PANEL_TIMEOUT", "1800"))).returncode
    finally:
        if tmp:
            os.remove(tmp)
    log = open(log_path).read()
    errs = []
    if rc != 0:
        errs.append(f"emu exit {rc}")
    if not re.search(r"lcd frames=[1-9]", log):
        errs.append("no LCD frames")
    if "display_on=true" not in log:
        errs.append("display off")
    if "audio halves" not in log:
        errs.append("no audio halves")
    if sc.get("ble_state"):
        m = re.search(r"ble state=(\S+) advertising_since_ms=(\S+) events=(\d+)", log)
        if not m:
            errs.append("no ble state line")
        elif m.group(1) != sc["ble_state"]:
            errs.append(f"ble state {m.group(1)} != {sc['ble_state']}")
        elif sc["ble_state"] == "advertising-ready" and int(m.group(3)) < 1:
            errs.append("ble advertising-ready but no engine events serviced")
    hashes = {}
    for s in sc["snaps"]:
        p = os.path.join(ROOT, "work", f"lcd_{s['ms']}.bmp")
        if not (os.path.exists(p) and os.path.getsize(p) > 0):
            errs.append(f"missing snapshot {s['label']}@{s['ms']}")
            continue
        data = open(p, "rb").read()
        if not any(data[54:]):  # header-only/black frame: UI blanked or not drawn
            errs.append(f"blank frame {s['label']}@{s['ms']}")
        h = hashlib.sha256(data).hexdigest()
        hashes[s["label"]] = h
        keep = os.path.join(ROOT, "out", f"panel-{sc['name']}-{s['label']}.bmp")
        os.replace(p, keep)
        if s["sha256"] and s["sha256"] != h:
            errs.append(f"hash mismatch {s['label']}: got {h} want {s['sha256']}")
    for a, b in sc.get("distinct", []):
        if a in hashes and b in hashes and hashes[a] == hashes[b]:
            errs.append(f"frames {a} and {b} identical (panel input had no effect?)")
    frames = re.search(r"lcd frames=(\d+)", log)
    return errs, hashes, frames.group(1) if frames else "?"


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--only", help="comma-separated scenario names")
    ap.add_argument("--record", action="store_true", help="write observed hashes to manifest")
    ap.add_argument("--require", action="store_true", help="fail instead of skip when firmware unset")
    ap.add_argument("--validate", action="store_true", help="check manifest only, run nothing")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    args = ap.parse_args()
    doc = load()
    validate(doc)
    if args.validate:
        print(f"OK manifest: {len(doc['scenarios'])} scenarios")
        return 0
    only = set(args.only.split(",")) if args.only else None
    failed = 0
    for sc in doc["scenarios"]:
        if only and sc["name"] not in only:
            continue
        fw = os.environ.get(sc["env"], "")
        if not fw or not os.path.exists(fw):
            print(f"SKIP {sc['name']}: ${sc['env']} unset/missing")
            failed += 1 if args.require else 0
            continue
        print(f"RUN  {sc['name']} ({sc['ms']} ms emulated, keys {sc['keys']})", flush=True)
        errs, hashes, frames = run(sc, fw, args.emu)
        for label, h in hashes.items():
            print(f"  {label}: sha256 {h}")
        if args.record and not [e for e in errs if "hash mismatch" not in e]:
            for s in sc["snaps"]:
                if s["label"] in hashes:
                    s["sha256"] = hashes[s["label"]]
        if errs:
            failed += 1
            print(f"FAIL {sc['name']}: " + "; ".join(errs))
        else:
            print(f"PASS {sc['name']}: lcd frames={frames}")
    if args.record:
        with open(MANIFEST, "w") as f:
            json.dump(doc, f, indent=2)
            f.write("\n")
        print("recorded hashes into tests/panel-scenarios.json")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
