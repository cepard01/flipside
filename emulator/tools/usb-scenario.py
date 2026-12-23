#!/usr/bin/env python3
"""USB enumeration + class-data scenario: plug a cable into the headless
emulator (`fm1-emu --usb-data`) and assert the firmware enumerates -- bus
reset, GET_DESCRIPTOR device/configuration/strings, SET_ADDRESS,
SET_CONFIGURATION -- with the descriptor bytes captured in the report,
then exercises the class data paths the captured configuration
advertises (MIDI bulk note on/off + IN polls, audio iso IN recording +
iso OUT playback, interrupt IN polls; ACK/NAK/STALL counted in the
report's `usb data` line). Interfaces/endpoints are parsed from the
report and cross-checked against the configuration descriptor bytes.
Per-firmware data expectations (EXPECT) pin only what a real run
proved; other firmwares must still enumerate and report their data
counters honestly (a NAK/stall/no-response is printed, not hidden).

Firmware binaries are validation-only and never committed; each scenario
names an env var pointing at a local file (unset/missing = SKIP, unless
--require):

    STOCK_FWSC=/path/Pocket_AMP.fwsc \
    ONYX_FWSC=/path/Onyx_1.19.fwsc \
    PENDEL_BIN=/path/pendel-app.bin \
    FLIPSIDE_BIN=/path/flipside.bin \
    python3 tools/usb-scenario.py [--only stock]

Each scenario runs twice and the captured descriptor lines must be
byte-identical across the runs (deterministic enumeration). The descriptor
structure is checked, not pinned to one firmware's bytes: device descriptor
18 bytes/type 1 with the report's VID:PID, configuration type 2 whose
wTotalLength is the captured length, string descriptors type 3, a non-empty
product string, and a Configured event. FLIPSIDE enumerates as a USB-MIDI
editor device (1209:4653, provisional PID); its editor data path is proven
separately by tools/flipside-usb-check.py.
"""
import argparse, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SCENARIOS = [
    # name, env var, kind (fwsc package | bare app.bin), emulated ms
    ("stock", "STOCK_FWSC", "fwsc", 3000),
    ("onyx", "ONYX_FWSC", "fwsc", 3700),
    ("pendel", "PENDEL_BIN", "bin", 3100),
    ("flipside", "FLIPSIDE_BIN", "bin", 7000),
]

DESC_RE = re.compile(r"^usb (.+) descriptor \((\d+) bytes\): ([0-9a-f]+)$", re.M)
IFACE_RE = re.compile(
    r"^usb interface (\d+) alt (\d+) class 0x([0-9a-f]+)/0x([0-9a-f]+)/0x([0-9a-f]+) "
    r"(\S+) endpoints=\[(.*)\]$", re.M)
EP_RE = re.compile(r"ep0x([0-9a-f]+) (\w+) (in|out) max(\d+) int(\d+)")
DATA_RE = re.compile(r"^usb data probe=(true|false) (.*)$", re.M)
KV_RE = re.compile(r"(\w+)=(\[[^\]]*\]|[^\s\]]+)")
# Data-path floors proven by a real run of that firmware (2026-12-23
# stock: MIDI bulk + 24-bit/44.1k audio iso both ways; continuation
# run: Onyx MIDI bulk both ways + audio iso both ways, Pendel MIDI
# bulk OUT only, no audio iso packets). Absent = the generic checks
# only (enumerate, report counters, no Failed).
EXPECT = {
    "stock": {"midi_out_packets": 2, "audio_in_packets": 100,
              "audio_out_ack": 100, "audio_peak_min": 1},
    "onyx": {"midi_out_packets": 2, "midi_in_packets": 1,
             "audio_in_packets": 100, "audio_out_ack": 100,
             "audio_peak_min": 1},
    "pendel": {"midi_out_packets": 2},
    # FLIPSIDE: probe notes are ACKed/read (no reply to notes is
    # expected, so midi_in is not floored here; the editor reply
    # path is flipside-usb-check.py's job).
    "flipside": {"midi_out_packets": 1},
}
HEAD_RE = re.compile(
    r'^usb: cable=true configured=(true|false) address=(\d+) vid=([0-9a-f]{4}) '
    r'pid=([0-9a-f]{4}) product="([^"]*)" manufacturer="([^"]*)" serial="([^"]*)"',
    re.M)


def run_once(emu, kind, fw, ms):
    cmd = [emu, "--fast", "--usb-data", "--ms", str(ms)]
    tmp = None
    if kind == "fwsc":
        cmd += ["--fwsc", fw]
    else:  # bare app.bin: 0x120 XIP pad, board flag, entry (see POCKETAMP.md)
        fd, tmp = tempfile.mkstemp(suffix="-xip.bin")
        with os.fdopen(fd, "wb") as f:
            f.write(b"\0" * 0x120 + open(fw, "rb").read())
        cmd += ["--bin", tmp, "--board", "pocketamp", "--entry", "02000120"]
    try:
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                           timeout=int(os.environ.get("USB_TIMEOUT", "600")))
    finally:
        if tmp:
            os.remove(tmp)
    return r.returncode, r.stdout + r.stderr


def check(name, rc, log):
    errs = []
    if rc != 0:
        errs.append(f"emu exit {rc}")
    m = HEAD_RE.search(log)
    if not m:
        return errs + ["no usb report line"], {}
    configured, addr, vid, pid, product, manuf, serial = m.groups()
    if configured != "true":
        errs.append("not configured at end of run")
    if int(addr) == 0:
        errs.append("address 0 (SET_ADDRESS never landed)")
    if not product:
        errs.append("empty product string")
    if name == "flipside" and (vid, pid, product) != \
            ("1209", "4653", "FLIPSIDE Pocket AMP"):
        errs.append(f"flipside identity {vid}:{pid} {product!r}")
    if "Configured {" not in log:
        errs.append("no Configured event")
    if "Failed(" in log:
        errs.append("enumeration Failed event")
    descs = {dname: bytes.fromhex(hexs) for dname, _n, hexs in DESC_RE.findall(log)}
    for dname, _n, hexs in DESC_RE.findall(log):
        if int(_n) != len(hexs) // 2:
            errs.append(f"{dname}: byte count {_n} != hex length")
    dev = descs.get("device", b"")
    if len(dev) != 18 or dev[0] != 18 or dev[1] != 1:
        errs.append(f"device descriptor malformed: {dev.hex()}")
    elif (dev[8] | dev[9] << 8, dev[10] | dev[11] << 8) != (int(vid, 16), int(pid, 16)):
        errs.append("device descriptor VID:PID != report VID:PID")
    conf = descs.get("configuration", b"")
    if len(conf) < 9 or conf[1] != 2:
        errs.append(f"configuration descriptor malformed: {conf[:9].hex()}")
    elif conf[2] | conf[3] << 8 != len(conf):
        errs.append(f"configuration wTotalLength {conf[2] | conf[3] << 8} != captured {len(conf)}")
    for sname in ("string lang", "string manufacturer", "string product", "string serial"):
        d = descs.get(sname)
        if d is not None and (len(d) < 2 or d[1] != 3 or d[0] != len(d)):
            errs.append(f"{sname} descriptor malformed: {d.hex()}")
    if "string product" not in descs:
        errs.append("no product string descriptor captured")
    # interfaces/endpoints: report lines must match the configuration
    # descriptor's own interface/endpoint descriptors, in order
    want_ifs, i = [], 0
    while i + 2 <= len(conf):
        ln, ty = conf[i], conf[i + 1]
        if ln < 2 or i + ln > len(conf):
            break
        d = conf[i:i + ln]
        if ty == 4 and ln >= 9:
            want_ifs.append((d[2], d[3], d[5], d[6], d[7], []))
        elif ty == 5 and ln >= 7 and want_ifs:
            want_ifs[-1][5].append((d[2], d[3] & 3,
                                    (d[4] | d[5] << 8) & 0x7ff, d[6]))
        i += ln
    got_ifs = []
    for num, alt, cls, sub, proto, _name, eps in IFACE_RE.findall(log):
        got_ifs.append((int(num), int(alt), int(cls, 16), int(sub, 16),
                        int(proto, 16),
                        [(int(a, 16), {"control": 0, "isochronous": 1,
                                        "bulk": 2, "interrupt": 3}[t],
                          int(mx), int(iv))
                         for a, t, _dir, mx, iv in EP_RE.findall(eps)]))
    if not got_ifs:
        errs.append("no usb interface lines")
    elif got_ifs != want_ifs:
        errs.append(f"interface report != configuration descriptor: {got_ifs} vs {want_ifs}")
    # class data probe counters
    dm = DATA_RE.search(log)
    data = {}
    if not dm or dm.group(1) != "true":
        errs.append("no usb data probe=true line")
    else:
        for k, v in KV_RE.findall(dm.group(2)):
            data[k] = v
        for k in ("midi_out_packets", "midi_in_packets", "audio_in_packets",
                  "audio_out_ack", "audio_out_nak", "audio_out_stall"):
            if k not in data:
                errs.append(f"usb data line missing {k}")
        exp = EXPECT.get(name, {})
        for k, floor in exp.items():
            key = "audio_peak" if k == "audio_peak_min" else k
            try:
                if int(data.get(key, "0")) < floor:
                    errs.append(f"{key}={data.get(key)} < expected {floor}")
            except ValueError:
                errs.append(f"{key} not a number: {data.get(key)!r}")
    info = {"vid": vid, "pid": pid, "product": product, "manufacturer": manuf,
            "serial": serial, "conf_bytes": len(conf), "data": data,
            "interfaces": len(got_ifs),
            "descs": {k: v.hex() for k, v in descs.items()}}
    return errs, info


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--only", help="comma-separated scenario names")
    ap.add_argument("--require", action="store_true",
                    help="fail instead of skip when firmware unset")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    args = ap.parse_args()
    only = set(args.only.split(",")) if args.only else None
    failed = 0
    for name, env, kind, ms in SCENARIOS:
        if only and name not in only:
            continue
        fw = os.environ.get(env, "")
        if not fw or not os.path.exists(fw):
            print(f"SKIP {name}: ${env} unset/missing")
            failed += 1 if args.require else 0
            continue
        print(f"RUN  {name} ({ms} ms emulated, --usb-data, twice for determinism)", flush=True)
        errs, infos = [], []
        for _ in range(2):
            rc, log = run_once(args.emu, kind, fw, ms)
            e, info = check(name, rc, log)
            errs += e
            infos.append(info)
            os.makedirs(os.path.join(ROOT, "out"), exist_ok=True)
            with open(os.path.join(ROOT, "out", f"usb-{name}.log"), "w") as f:
                f.write(log)
        if infos[0].get("descs") != infos[1].get("descs"):
            errs.append("descriptor bytes differ between the two runs")
        if errs:
            failed += 1
            print(f"FAIL {name}: " + "; ".join(sorted(set(errs))))
        else:
            i = infos[0]
            d = i.get("data", {})
            print(f"PASS {name}: {i['vid']}:{i['pid']} product={i['product']!r} "
                  f"manufacturer={i['manufacturer']!r} serial={i['serial']!r} "
                  f"configuration={i['conf_bytes']} bytes, interfaces={i.get('interfaces')} "
                  f"midi_out={d.get('midi_out_packets')} midi_in={d.get('midi_in_packets')} "
                  f"audio_in_pkts={d.get('audio_in_packets')} audio_peak={d.get('audio_peak')} "
                  f"audio_out_ack={d.get('audio_out_ack')} nak={d.get('audio_out_nak')} "
                  f"stall={d.get('audio_out_stall')} errors={d.get('probe_errors')} "
                  f"descriptors identical x2")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
