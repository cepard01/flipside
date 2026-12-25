/* FLIPSIDE editor tests (node --test editor/tests/editor.test.mjs).
 * Extracts the pure flip-core script from the single-file editor and
 * tests it against the wire format in firmware/ plus a full mock
 * loopback through EditorClient. No browser, no pedal, no network.
 * License: GPL-3.0-only
 */
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { createRequire } from 'node:module';

const here = dirname(fileURLToPath(import.meta.url));
const html = readFileSync(join(here, '..', 'flipside-editor.html'), 'utf8');
const coreSrc = html.match(/<script id="flip-core">([\s\S]*?)<\/script>/)[1];
const require_ = createRequire(import.meta.url);
const module_ = { exports: {} };
new Function('module', 'exports', coreSrc)(module_, module_.exports);
const F = module_.exports;
const fw = (p) => readFileSync(join(here, '..', '..', 'firmware', p), 'utf8');

test('editor is a single self-contained file with honest transports', () => {
  assert.ok(!/<script[^>]+src=/.test(html), 'no external scripts');
  assert.ok(!/<link[^>]+href="http/.test(html), 'no external stylesheets');
  assert.ok(!/src="http/.test(html), 'no external images');
  for (const needle of ['Mock device', 'WebMIDI', 'WebUSB',
                        'requestMIDIAccess', 'navigator.usb',
                        'never flashes firmware', 'read-only',
                        'id="morph-slider"', 'id="btn-morph-capture"',
                        'id="btn-morph-ramp"', 'id="btn-morph-auto"',
                        'id="btn-morph-hold"', 'id="morph-meta"',
                        'id="morph-cc"', 'id="morph-ramp-ms"',
                        'id="morph-auto-bars"', 'MORPH A↔B',
                        'id="morph-blocks"', 'id="morph-scenes"',
                        'id="btn-morph-reset"', 'Per-block morph',
                        'Scene morph targets',
                        'id="pitch-params"', 'Pitch / harmonizer',
                        'diatonic third'])
    assert.ok(html.includes(needle), 'missing: ' + needle);
});

test('version mirrors /VERSION everywhere (drift guard)', () => {
  const root = (p) => readFileSync(join(here, '..', '..', p), 'utf8');
  const version = root('VERSION').trim();
  assert.match(version, /^\d+\.\d+\.\d+(-[0-9A-Za-z.-]+)?$/,
    'VERSION is semver');
  assert.equal(F.FLIPSIDE_VERSION, version, 'editor const');
  assert.ok(html.includes('v' + version), 'editor header shows version');
  assert.ok(fw('include/flip_version.h')
    .includes('#define FLIP_VERSION_STRING "' + version + '"'),
    'firmware header');
  assert.ok(root('README.md').includes('v' + version), 'README');
  assert.ok(root('CHANGELOG.md').includes('[' + version + ']'),
    'CHANGELOG entry');
  assert.ok(F.buildDiagnostics({}).includes('version: v' + version),
    'diagnostics carry version');
});

test('metadata mirrors firmware sources (drift guard)', () => {
  const paramC = fw('dsp/flip_param.c');
  const rows = [...paramC.matchAll(
    /\{\s*FLIP_PID_\w+,\s*FLIP_MOD_\w+,\s*"(\w+)",\s*(-?\d+),\s*([^,]+),\s*([^,]+),/g)];
  assert.equal(rows.length, F.PID_COUNT);
  const counts = { FLIP_DELAY_MODEL_COUNT: 9, FLIP_REVERB_MODEL_COUNT: 8,
                   FLIP_AMP_MODEL_COUNT: 20, FLIP_MOD_MODEL_COUNT: 13,
                   FLIP_CAB_MODEL_COUNT: 21, FLIP_CAB_BUILTIN_COUNT: 20, FLIP_DRIVE_MODEL_COUNT: 7,
                   FLIP_PITCH_MODE_COUNT: 8, FLIP_PITCH_SCALE_COUNT: 3,
                   FLIP_AUTO_SHAPE_COUNT: 5, FLIP_AUTO_SYNC_COUNT: 7,
                   FLIP_PID_COUNT: 62, FLIP_SPLIT_MOD_COUNT: 4 };
  rows.forEach(([, name, min, max, def], pid) => {
    const meta = F.PARAMS[pid];
    assert.equal(meta.name, name, 'pid ' + pid);
    assert.equal(meta.min, Number(min), name);
    const maxN = /COUNT/.test(max)
      ? counts[max.trim().split(' ')[0]] - 1 : Number(max);
    assert.equal(meta.max, maxN, name);
    const defN = /FLIP_PID_/.test(def)
      ? { FLIP_PID_DELAY_MIX: 13, FLIP_PID_DRIVE: 3 }[def.trim()]
      : Number(def);
    assert.equal(meta.def, defN, name);
    if (F.MODELS[pid] && !F.AUTO_PARAMS.includes(pid))
      assert.equal(F.MODELS[pid].length, meta.max + 1, name + ' models');
  });
  const appC = fw('app/flip_app.c');
  const legacy = appC.match(/legacy\[4\] = \{([^}]+)\}/)[1];
  const names = [...legacy.matchAll(/"([^"]+)"/g)].map(m => m[1]);
  const table = appC.split('factory_table')[1].split('};')[0];
  names.push(...[...table.matchAll(/\{\s*"([^"]+)",/g)].map(m => m[1]));
  assert.deepEqual(F.FACTORY_NAMES, names);
  for (const [fn, pid] of [['drive_model_name', 4], ['amp_model_name', 20],
                           ['cab_model_name', 25], ['mod_model_name', 21],
                           ['delay_model_name', 18],
                           ['reverb_model_name', 19]]) {
    const seg = appC.split(fn)[1].split('};')[0];
    assert.deepEqual(F.MODELS[pid],
      [...seg.matchAll(/"([^"]+)"/g)].map(m => m[1]), fn);
  }
  /* Morph protocol + defaults mirror the firmware headers. */
  const protoH = fw('include/flip_proto.h');
  assert.match(protoH, /FLIP_CMD_GET_MORPH = 0x57, FLIP_CMD_SET_MORPH/);
  assert.equal(F.CMD.GET_MORPH, 0x57);
  assert.equal(F.CMD.SET_MORPH, 0x58);
  const morphH = fw('include/flip_morph.h');
  const def = (name) => Number(
    morphH.match(new RegExp('#define ' + name + ' (\\d+)'))[1]);
  assert.equal(F.MORPH_DEFAULTS.morphCc, def('FLIP_MORPH_CC_DEFAULT'));
  assert.equal(F.MORPH_DEFAULTS.rampMs,
               def('FLIP_MORPH_RAMP_MS_DEFAULT'));
  assert.equal(F.MORPH_DEFAULTS.autoBars,
               def('FLIP_MORPH_AUTO_BARS_DEFAULT'));
  assert.match(fw('app/flip_app.h'),
               /#define FLIP_EXPR_TARGET_MORPH 0xFFFFu/);
  assert.equal(F.EXPR_TARGET_MORPH, 0xFFFF);
  /* Block-3 morph blocks mirror flip_morph.h order/count. */
  assert.deepEqual(F.MORPH_BLOCKS,
    ['GATE','COMP','DRIVE','AMP','MOD','CAB','DLY','REV','MASTER']);
  assert.match(morphH, /FLIP_MORPH_BLOCK_MASTER, FLIP_MORPH_BLOCK_COUNT/);
  assert.equal(def('FLIP_MORPH_AMOUNT_MAX'), 200);
  const footNames = appC.split('flip_app_footswitch_action_name')[1]
    .split('};')[0];
  assert.deepEqual(F.FOOT_ACTIONS,
    [...footNames.matchAll(/"([^"]+)"/g)].map(m => m[1]));
  assert.deepEqual(F.MORPH_MODE_NAMES, ['MAN', 'RAMP', 'HOLD', 'AUTO']);
});

test('CRC known vectors', () => {
  const s = new TextEncoder().encode('123456789');
  assert.equal(F.crc16(s), 0x29B1);   /* CRC-16/CCITT-FALSE check */
  assert.equal(F.crc32(s), 0xCBF43926); /* CRC-32/ISO-HDLC check */
});

test('frame golden bytes match flip_proto_encode', () => {
  /* Cross-checked against compiled firmware/app/flip_proto.c. */
  assert.equal(F.hex(F.encodeFrame(0x11, [16, 0, 80, 0, 0, 0])),
    'f0 46 53 01 11 06 00 10 00 50 00 00 00 d5 d9 f7');
  assert.equal(F.hex(F.requestSysex(0x11, [16, 0, 80, 0, 0, 0])),
    'f0 46 53 00 01 11 06 00 10 00 50 18 00 00 00 55 59 f7');
  const dec = F.decodeFrame(F.sysexToFrame(
    F.requestSysex(0x11, [16, 0, 80, 0, 0, 0])));
  assert.equal(dec.cmd, 0x11);
  assert.deepEqual([...dec.payload], [16, 0, 80, 0, 0, 0]);
});

test('pack7 roundtrip and rejection', () => {
  let seed = 12345;
  const rnd = () => (seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF) >> 8;
  for (const len of [0, 1, 6, 7, 8, 131, 262]) {
    const src = Uint8Array.from({ length: len }, () => rnd() & 0xFF);
    const packed = F.pack7(src);
    assert.ok([...packed].every(b => b < 0x80), '7-bit clean');
    assert.deepEqual(F.unpack7(packed), src);
  }
  assert.throws(() => F.unpack7(Uint8Array.from([0x80, 0x00])));
  assert.throws(() => F.unpack7(Uint8Array.from([0x00, 0x80])));
});

test('decodeFrame rejects corruption', () => {
  const good = F.encodeFrame(F.CMD.PING, []);
  const badCrc = Uint8Array.from(good); badCrc[7] ^= 1;
  assert.throws(() => F.decodeFrame(badCrc), /CRC16/);
  const badVer = Uint8Array.from(good); badVer[3] = 2;
  assert.throws(() => F.decodeFrame(badVer), /version/);
  assert.throws(() => F.decodeFrame(good.subarray(0, 5)), /magic/);
  assert.throws(() => F.encodeFrame(1, new Uint8Array(257)), /256/);
  assert.throws(() => F.sysexToFrame(
    Uint8Array.from([0xF0, 0x7E, 0x00, 0xF7])), /SysEx/);
});

test('USB-MIDI packetisation roundtrip', () => {
  const sysex = F.requestSysex(F.CMD.BACKUP, [2, 83, 5]);
  const packets = F.sysexToUsbMidiPackets(sysex);
  for (const p of packets) assert.equal(p.length, 4);
  const rx = new F.UsbMidiSysexRx();
  let out = null;
  /* Interleave a CC packet: must be ignored, not corrupt SysEx. */
  assert.equal(rx.feed(Uint8Array.from([0x0B, 0xB0, 7, 100])), null);
  for (const p of packets) out = rx.feed(p) || out;
  assert.deepEqual(out, sysex);
});

test('preset record build/parse roundtrip with clamping', () => {
  const values = F.PARAMS.map(p => p.def);
  values[3] = 250;          /* drive clamps to 100 */
  values[11] = 512; values[20] = 5; values[25] = 3;
  const rec = F.buildPresetRecord({ name: 'my tone!! 123456789',
    enabled: 0xEF, dither: true, order: [0, 1, 2, 3, 4, 5, 6, 7], values });
  assert.equal(rec.length, 768);
  const parsed = F.parsePresetRecord(rec);
  assert.equal(parsed.name, 'MY TONE!! 12345');
  assert.equal(parsed.version, 3);
  assert.equal(parsed.enabled, 0xEF);
  assert.equal(parsed.values[3], 100);
  assert.equal(parsed.values[11], 512);
  assert.equal(parsed.values[20], 5);
  assert.equal(parsed.values[25], 3);
  const corrupt = Uint8Array.from(rec); corrupt[100] ^= 1;
  assert.throws(() => F.parsePresetRecord(corrupt), /CRC32/);
});

function makeWav({ rate = 48000, channels = 2, bits = 16, format = 1,
                   frames = 4800, fn = (i) => Math.exp(-i / 800) *
                     Math.sin(i / 9) } = {}) {
  const bytesPer = bits / 8;
  const dataLen = frames * channels * bytesPer;
  const buf = new ArrayBuffer(44 + dataLen);
  const v = new DataView(buf);
  const tag = (o, s) => [...s].forEach((c, i) => v.setUint8(o + i,
    c.charCodeAt(0)));
  tag(0, 'RIFF'); v.setUint32(4, 36 + dataLen, true); tag(8, 'WAVE');
  tag(12, 'fmt '); v.setUint32(16, 16, true);
  v.setUint16(20, format, true); v.setUint16(22, channels, true);
  v.setUint32(24, rate, true);
  v.setUint32(28, rate * channels * bytesPer, true);
  v.setUint16(32, channels * bytesPer, true); v.setUint16(34, bits, true);
  tag(36, 'data'); v.setUint32(40, dataLen, true);
  for (let f = 0; f < frames; f++)
    for (let c = 0; c < channels; c++) {
      const o = 44 + (f * channels + c) * bytesPer;
      const x = Math.max(-1, Math.min(1, fn(f)));
      if (format === 3) v.setFloat32(o, x, true);
      else if (bits === 16) v.setInt16(o, Math.round(x * 32767), true);
      else if (bits === 24) {
        let n = Math.round(x * 8388607); if (n < 0) n += 0x1000000;
        v.setUint8(o, n & 0xFF); v.setUint8(o + 1, (n >> 8) & 0xFF);
        v.setUint8(o + 2, (n >> 16) & 0xFF);
      }
    }
  return buf;
}

test('WAV to IR: downmix, resample, truncate, normalise', () => {
  const ir = F.wavToIr(makeWav({}));
  assert.equal(ir.taps.length, 256);
  assert.equal(ir.truncated, true);
  assert.equal(ir.sourceRate, 48000);
  const peak = Math.max(...[...ir.taps].map(Math.abs));
  assert.ok(peak > 28000 && peak <= 32767, 'peak normalised: ' + peak);
  const short = F.wavToIr(makeWav({ rate: 44118, channels: 1, frames: 64 }));
  assert.equal(short.taps.length, 64);
  assert.equal(short.truncated, false);
  const f32 = F.wavToIr(makeWav({ format: 3, bits: 32, channels: 1 }));
  assert.equal(f32.taps.length, 256);
  const p24 = F.wavToIr(makeWav({ bits: 24, channels: 1 }));
  assert.equal(p24.taps.length, 256);
  assert.throws(() => F.wavToIr(makeWav({ fn: () => 0 })), /silent/);
  assert.throws(() => F.wavToIr(new ArrayBuffer(10)), /RIFF/);
  const chunks = F.irChunkPayloads(ir.taps);
  assert.equal(chunks.length, 4);
  assert.equal(chunks[0][2], 64);
});

test('backup file roundtrip and validation', () => {
  const rec = F.buildPresetRecord({ name: 'X', enabled: 0xFF,
    dither: true, order: [0, 1, 2, 3, 4, 5, 6, 7],
    values: F.PARAMS.map(p => p.def) });
  const text = F.serializeBackup([
    { kind: 0, present: 1, data: rec },
    { kind: 1, present: 0, data: null },
  ], '2026-12-24T00:00:00.000Z');
  const parsed = F.parseBackup(text);
  assert.equal(parsed.records.length, 2);
  assert.deepEqual(parsed.records[0].data, rec);
  assert.equal(parsed.records[1].data, null);
  assert.throws(() => F.parseBackup('{}'), /flipside-backup/);
  assert.throws(() => F.parseBackup('not json'), /JSON/);
  const tampered = JSON.parse(text);
  tampered.records[0].crc32 = 'deadbeef';
  assert.throws(() => F.parseBackup(JSON.stringify(tampered)), /CRC32/);
  const dup = JSON.parse(text);
  dup.records.push(dup.records[0]);
  assert.throws(() => F.parseBackup(JSON.stringify(dup)), /duplicate/);
});

async function mockClient() {
  const device = new F.MockDevice();
  const client = new F.EditorClient(new F.MockTransport(device),
                                    { timeoutMs: 2000 });
  return { device, client };
}

test('mock loopback: ping/preset/params/select', async () => {
  const { client } = await mockClient();
  const ping = await client.ping();
  assert.deepEqual(ping, { version: 1, slot: 0, pidCount: 62, irLen: 0 });
  const preset = await client.getPreset();
  assert.equal(preset.slot, 0);
  assert.equal(preset.name, 'SUNDAY CLEAN');
  assert.equal(preset.dirty, false);
  assert.equal(await client.setParam(3, 250), 100, 'clamped echo');
  assert.equal(await client.getParam(3), 100);
  assert.equal((await client.getPreset()).dirty, true);
  await assert.rejects(() => client.getParam(99), /ERROR/);
  assert.equal(await client.selectPreset(4), 4);
  const p4 = await client.getPreset();
  assert.equal(p4.name, 'DOTTED GRACE');
  assert.equal(p4.dirty, false, 'select discards edits');
  const all = await client.getAllParams();
  assert.equal(all.length, 62);
});

test('mock loopback: EQ, setlist, footswitch', async () => {
  const { client } = await mockClient();
  const eq = await client.setGlobalEq(
    { enabled: true, gains: [-24, -6, 0, 6, 99] });
  assert.deepEqual(eq, { enabled: true, gains: [-24, -6, 0, 6, 24] });
  assert.deepEqual(await client.getGlobalEq(), eq);
  const sl = await client.setSetlist([4, 0, 79]);
  assert.deepEqual(sl.entries, [4, 0, 79]);
  await assert.rejects(() => client.setSetlist([80]), /ERROR/);
  await assert.rejects(() => client.setSetlist([]), /1\.\.32/);
  const step = await client.stepSetlist(1);
  assert.equal(step.slot, 0);
  const foot = await client.setFootswitch(
    { actions: [3, 4, 11, 12], exprCc: 11, exprPid: 3 });
  assert.deepEqual(foot.actions, [3, 4, 11, 12]);
  await assert.rejects(() => client.setFootswitch(
    { actions: [1, 2, 5, 6], exprCc: 21, exprPid: 16 }), /ERROR/);
});

test('mock loopback: IR upload/clear and preset record write', async () => {
  const { client } = await mockClient();
  const ir = F.wavToIr(makeWav({}));
  const up = await client.uploadIr(ir.taps);
  assert.deepEqual(up, { len: 256, persisted: true });
  assert.equal((await client.ping()).irLen, 256);
  assert.deepEqual(await client.clearIr(), { len: 0, persisted: true });
  const values = await client.getAllParams();
  values[20] = 5; values[3] = 66;
  const rec = F.buildPresetRecord({ name: 'RECTO TEST', enabled: 0xFF,
    dither: true, order: [0, 1, 2, 3, 4, 5, 6, 7], values });
  await client.writePresetRecord(9, rec);
  await client.selectPreset(9);
  assert.equal((await client.getPreset()).name, 'RECTO TEST');
  assert.equal(await client.getParam(20), 5);
  assert.equal(await client.getParam(3), 66);
});

test('mock loopback: full backup then restore to a fresh device', async () => {
  const { client } = await mockClient();
  await client.uploadIr(F.wavToIr(makeWav({})).taps);
  const records = await client.backupAll();
  assert.equal(records.length, 124);
  /* 3 presets + EQ/setlist/foot/IR + looper/drums/keys (NAM
   * meta/parts absent until a capture is stored) */
  assert.equal(records.filter(r => r.present !== 0).length, 3 + 4 + 3);
  const text = F.serializeBackup(records);
  const parsed = F.parseBackup(text);
  const fresh = await mockClient();
  /* Dirty the fresh device first so restore visibly overwrites. */
  await fresh.client.selectPreset(1);
  await fresh.client.setParam(3, 11);
  const { outcomes, committed } =
    await fresh.client.restoreAll(parsed.records);
  assert.equal(committed, 10);
  assert.equal(outcomes.filter(o => o.status === 'committed').length, 10);
  assert.equal(outcomes.filter(o => o.status === 'skipped-absent').length,
               124 - 10);
  assert.equal((await fresh.client.ping()).irLen, 256,
               'IR record kind restores taps presence');
});

test('restore rejects a corrupt record, commits the rest', async () => {
  const { client } = await mockClient();
  const good = F.buildPresetRecord({ name: 'GOOD', enabled: 0xFF,
    dither: true, order: [0, 1, 2, 3, 4, 5, 6, 7],
    values: F.PARAMS.map(p => p.def) });
  const corrupt = new Uint8Array(768).fill(0x41); /* not FLPR */
  const { outcomes, committed } = await client.restoreAll([
    { kind: 5, present: 2, data: corrupt },
    { kind: 6, present: 1, data: good },
    { kind: 7, present: 0, data: null },
  ]);
  assert.equal(committed, 1);
  assert.match(outcomes[0].status, /rejected/);
  assert.equal(outcomes[1].status, 'committed');
  assert.equal(outcomes[2].status, 'skipped-absent');
  await client.selectPreset(6);
  assert.equal((await client.getPreset()).name, 'GOOD');
});

test('client serialises concurrent requests and times out honestly', async () => {
  const { client } = await mockClient();
  const [a, b, c] = await Promise.all([
    client.setParam(3, 10), client.setParam(3, 20), client.getParam(3)]);
  assert.deepEqual([a, b, c], [10, 20, 20]);
  const silent = new F.EditorClient(
    { send() {}, close() {} }, { timeoutMs: 60 });
  await assert.rejects(() => silent.ping(), /timeout/);
  /* Queue survives the timeout for the next request. */
  await assert.rejects(() => silent.ping(), /timeout/);
});

test('preset record carries morph side B (fx_b)', () => {
  const values = F.PARAMS.map(p => p.def);
  const valuesB = F.PARAMS.map(p => p.def);
  values[3] = 20; valuesB[3] = 85; valuesB[20] = 5;
  const rec = F.buildPresetRecord({ name: 'MORPH', enabled: 0xFF,
    enabledB: 0xEF, dither: true, order: [0, 1, 2, 3, 4, 5, 6, 7],
    values, valuesB });
  const parsed = F.parsePresetRecord(rec);
  assert.equal(parsed.values[3], 20, 'side A');
  assert.equal(parsed.valuesB[3], 85, 'side B drive');
  assert.equal(parsed.valuesB[20], 5, 'side B amp model');
  assert.equal(parsed.enabledB, 0xEF);
  /* No valuesB: B clones A, morph is a no-op until Capture B. */
  const clone = F.parsePresetRecord(F.buildPresetRecord({
    name: 'CLONE', enabled: 0xFF, dither: true,
    order: [0, 1, 2, 3, 4, 5, 6, 7], values }));
  assert.deepEqual(clone.valuesB, clone.values);
});

test('mock loopback: morph set/capture/reset', async () => {
  const { device, client } = await mockClient();
  assert.deepEqual(await client.getMorph(),
    { permille: 0, target: 0, mode: 0, modeName: 'MAN', morphCc: 24,
      rampMs: 1500, autoBars: 1, bpm: 120,
      morphConfig: F.defaultMorphConfig(), activeScene: 0 });
  /* Direct set clamps and cancels modes; heard chases target. */
  let m = await client.setMorphPermille(1500);
  assert.equal(m.target, 1000, 'clamped to B');
  assert.equal(m.modeName, 'MAN');
  device.advanceMorph(5000);
  m = await client.getMorph();
  assert.equal(m.permille, 1000, 'heard settles exact at B');
  const preset = await client.getPreset();
  assert.equal(preset.morphPermille, 1000, 'GET_PRESET append');
  assert.equal(preset.morphMode, 0);
  /* Capture B copies side A, marks dirty, keeps position;
   * later A edits do not touch B. */
  await client.setParam(3, 44);
  m = await client.captureMorphB();
  assert.equal(m.target, 1000, 'capture does not move position');
  assert.equal(device.valuesB[3], 44);
  assert.equal((await client.getPreset()).dirty, true);
  await client.setParam(3, 10);
  assert.equal(device.valuesB[3], 44, 'edit while morphed edits A only');
  /* Invalid subop is a device ERROR, state untouched. */
  await assert.rejects(() => client.setMorph(9, 0), /ERROR/);
  assert.equal((await client.getMorph()).target, 1000);
  /* Preset select resets morph to pure A. */
  await client.selectPreset(1);
  m = await client.getMorph();
  assert.deepEqual([m.permille, m.target, m.mode], [0, 0, 0]);
});

test('preset record carries morph config extension', () => {
  const values = F.PARAMS.map(p => p.def);
  const morphConfig = { blockMask: 0x1FB,
    amounts: [100, 50, 200, 100, 100, 100, 25, 100, 0],
    sceneTargets: [60, 80, 0, 25], sceneTargetEnabled: 0x0B };
  const rec = F.buildPresetRecord({ name: 'BLK3', enabled: 0xFF,
    dither: true, order: [0, 1, 2, 3, 4, 5, 6, 7], values,
    morphConfig });
  assert.deepEqual(F.parsePresetRecord(rec).morphConfig, morphConfig);
  /* Pre-block-3 record (extension zeroed, CRC fixed) migrates. */
  const old = Uint8Array.from(rec);
  old.fill(0, 256, 276);
  const crc = F.crc32(old.subarray(0, 764));
  old[764] = crc & 0xFF; old[765] = (crc >> 8) & 0xFF;
  old[766] = (crc >> 16) & 0xFF; old[767] = (crc >> 24) & 0xFF;
  assert.deepEqual(F.parsePresetRecord(old).morphConfig,
                   F.defaultMorphConfig());
  /* Wild values sanitize on build and parse. */
  const wild = F.parsePresetRecord(F.buildPresetRecord({
    name: 'WILD', enabled: 0xFF, dither: true,
    order: [0, 1, 2, 3, 4, 5, 6, 7], values,
    morphConfig: { blockMask: 0xFFFF, amounts: Array(9).fill(255),
                   sceneTargets: [200, 0, 0, 0],
                   sceneTargetEnabled: 0xFF } })).morphConfig;
  assert.equal(wild.blockMask, 0x1FF);
  assert.deepEqual(wild.amounts, Array(9).fill(200));
  assert.equal(wild.sceneTargets[0], 100);
  assert.equal(wild.sceneTargetEnabled, 0x0F);
});

test('mock loopback: per-block morph + scene targets', async () => {
  const { device, client } = await mockClient();
  let m = await client.setMorphBlockAmount(3, 200); /* AMP */
  assert.equal(m.morphConfig.amounts[3], 200);
  m = await client.setMorphBlockEnabled(2, false);  /* DRIVE off */
  assert.equal(m.morphConfig.blockMask & (1 << 2), 0);
  m = await client.setMorphSceneTarget(0, 60, true);
  assert.deepEqual([m.morphConfig.sceneTargets[0],
                    m.morphConfig.sceneTargetEnabled], [60, 1]);
  assert.equal((await client.getPreset()).dirty, true,
               'config edits dirty the preset');
  /* Invalid block/scene/pct are device ERRORs, state kept. */
  await assert.rejects(() => client.setMorph(5, 9 | (100 << 8)),
                       /ERROR/);
  await assert.rejects(
    () => client.setMorph(7, 0 | (101 << 4) | (1 << 11)), /ERROR/);
  m = await client.getMorph();
  assert.equal(m.morphConfig.amounts[3], 200, 'state kept on error');
  /* Short GET_MORPH reply (older firmware) defaults config. */
  const short = F.parseMorphPayload(
    new Uint8Array([0, 0, 0, 0, 0, 24, 0xDC, 0x05, 1, 120, 0]));
  assert.deepEqual(short.morphConfig, F.defaultMorphConfig());
  /* Preset load ramps to scene A's enabled target. */
  device.records.set(2, F.buildPresetRecord({
    name: 'TGT', enabled: 0xFF, dither: true,
    order: [0, 1, 2, 3, 4, 5, 6, 7],
    values: F.PARAMS.map(p => p.def),
    morphConfig: { blockMask: 0x1FF, amounts: Array(9).fill(100),
                   sceneTargets: [60, 0, 0, 0],
                   sceneTargetEnabled: 1 } }));
  await client.selectPreset(2);
  m = await client.getMorph();
  assert.equal(m.modeName, 'RAMP', 'load ramps to scene A target');
  device.advanceMorph(5000);
  m = await client.getMorph();
  assert.deepEqual([m.permille, m.target, m.mode], [600, 600, 0]);
  /* Reset restores defaults. */
  m = await client.resetMorphConfig();
  assert.deepEqual(m.morphConfig, F.defaultMorphConfig());
});

test('mock loopback: morph ramp/hold/auto advance', async () => {
  const { device, client } = await mockClient();
  /* Ramp: half of 1500 ms reaches the midpoint, tap reverses. */
  let m = await client.toggleMorphRamp();
  assert.equal(m.modeName, 'RAMP');
  device.advanceMorph(750);
  m = await client.getMorph();
  assert.ok(Math.abs(m.target - 500) <= 2, 'midpoint: ' + m.target);
  assert.ok(m.permille > 400 && m.permille <= m.target,
            'heard chases target: ' + m.permille);
  await client.toggleMorphRamp(); /* mid-ramp tap reverses */
  device.advanceMorph(800);
  m = await client.getMorph();
  assert.deepEqual([m.target, m.mode], [0, 0], 'arrives A, manual');
  device.advanceMorph(5000);
  assert.equal((await client.getMorph()).permille, 0);
  /* A direct set cancels a ramp (newest control wins). */
  await client.toggleMorphRamp();
  m = await client.setMorphPermille(250);
  assert.deepEqual([m.target, m.mode], [250, 0]);
  device.advanceMorph(5000);
  assert.equal((await client.getMorph()).permille, 250);
  /* Hold: ramps while held, release freezes mid-way. */
  await client.setMorphPermille(0);
  device.advanceMorph(5000);
  m = await client.setMorphHold(true);
  assert.equal(m.modeName, 'HOLD');
  device.advanceMorph(375); /* quarter of the 1500 ms ramp */
  m = await client.setMorphHold(false);
  assert.equal(m.mode, 0, 'frozen at release');
  assert.ok(Math.abs(m.target - 250) <= 2, 'freeze point: ' + m.target);
  const frozenAt = m.target;
  device.advanceMorph(5000);
  m = await client.getMorph();
  assert.deepEqual([m.permille, m.target], [frozenAt, frozenAt]);
  /* Auto: 1 bar at 120 BPM = 2 s raised-cosine A->B->A cycle. */
  await client.setMorphPermille(0);
  device.advanceMorph(5000);
  m = await client.setMorphAuto(true);
  assert.equal(m.modeName, 'AUTO');
  device.advanceMorph(500); /* quarter cycle: smoothstep(0.5) */
  m = await client.getMorph();
  assert.ok(Math.abs(m.target - 500) <= 3, 'auto midpoint: ' + m.target);
  device.advanceMorph(500); /* half cycle: pure B */
  m = await client.getMorph();
  assert.ok(m.target >= 995, 'auto peak target: ' + m.target);
  assert.ok(m.permille > 850, 'auto reaches B side: ' + m.permille);
  device.advanceMorph(1000); /* full cycle back to A */
  m = await client.getMorph();
  assert.ok(m.target <= 5, 'auto returns to A: ' + m.target);
  m = await client.setMorphAuto(false);
  assert.equal(m.mode, 0, 'auto off freezes, manual');
  const frozen = m.target;
  device.advanceMorph(5000);
  assert.equal((await client.getMorph()).target, frozen);
});

test('mock loopback: footswitch morph fields + expr-to-morph', async () => {
  const { client } = await mockClient();
  const before = await client.getFootswitch();
  assert.deepEqual(
    [before.morphCc, before.morphRampMs, before.morphAutoBars],
    [24, 1500, 1], 'morph defaults');
  assert.deepEqual(before.holdActions, [0, 0, 0, 0]);
  const cfg = { ...before, actions: [14, 16, 15, 17],
                holdActions: [0, 0, 0, 13],
                exprCc: 11, exprPid: F.EXPR_TARGET_MORPH,
                morphCc: 25, morphRampMs: 2000, morphAutoBars: 2 };
  const saved = await client.setFootswitch(cfg);
  assert.deepEqual(saved, cfg);
  assert.deepEqual(await client.getFootswitch(), cfg);
  /* GET_MORPH reports the persisted morph settings. */
  const m = await client.getMorph();
  assert.deepEqual([m.morphCc, m.rampMs, m.autoBars], [25, 2000, 2]);
  /* Legacy 7 B set (tap/expression only) keeps morph fields. */
  const legacy = await client.setFootswitch(
    { actions: [1, 2, 5, 6], exprCc: 11, exprPid: 16 });
  assert.deepEqual(
    [legacy.morphCc, legacy.morphRampMs, legacy.morphAutoBars],
    [25, 2000, 2], 'legacy set preserves morph settings');
  assert.deepEqual(legacy.holdActions, [0, 0, 0, 13],
                   'legacy set preserves hold actions');
  /* Invalid morph fields are rejected whole, like the firmware. */
  for (const bad of [{ morphCc: 21 }, { morphCc: 200 },
                     { morphRampMs: 50 }, { morphRampMs: 20000 },
                     { morphAutoBars: 0 }, { morphAutoBars: 9 },
                     { exprPid: 99 }, { holdActions: [0, 0, 0, 99] }])
    await assert.rejects(
      () => client.setFootswitch({ ...cfg, ...bad }), /ERROR/,
      JSON.stringify(bad));
  assert.deepEqual(await client.getFootswitch(), legacy,
                   'rejected sets change nothing');
  /* Short legacy replies parse with appended defaults. */
  const parsed = F.parseFootswitchPayload(
    Uint8Array.from([1, 2, 5, 6, 11, 16, 0]));
  assert.deepEqual(
    [parsed.morphCc, parsed.morphRampMs, parsed.morphAutoBars,
     parsed.exprMin, parsed.exprMax],
    [24, 1500, 1, 0, 127]);
  assert.throws(() => F.parseMorphPayload(new Uint8Array(4)),
                /GET_MORPH/);
});

test('NAM A2-Lite subset parse, quantize and mock upload', async () => {
  /* Synthetic-shaped leaf (weights only; config checked when
   * present) and the A2 container form. */
  const weights = Array.from({length: F.NAM_WEIGHTS},
    (_, i) => Math.sin(i * 0.37) * 0.2);
  const leaf = {version:'0.7.0', architecture:'WaveNet',
    config:{layers_configs:[
      {channels:3,kernel_size:6,dilations:[1,3,7,17,41,101,239],
       activation:'LeakyReLU',gated:false},
      {channels:3,kernel_size:6,dilations:[1,3,7,17,41,101,239],
       activation:'LeakyReLU',gated:false},
      {channels:3,kernel_size:15,dilations:[1,13],
       activation:'LeakyReLU',gated:false},
      {channels:3,kernel_size:6,dilations:[1,3,7,17,41,101,239],
       activation:'LeakyReLU',gated:false}],
      head:{kernel_sizes:[16]}},
    metadata:{name:'TEST AMP', loudness:-24},
    weights, sample_rate:48000};
  const parsed = F.parseNamFile(JSON.stringify(leaf));
  assert.equal(parsed.name, 'TEST AMP');
  assert.equal(parsed.sampleRate, 48000);
  const built = F.namToBinary(parsed);
  assert.equal(built.binary.length, F.NAM_BINARY_SIZE);
  assert.equal(built.outputGain, 200, 'loudness -24 -> 200%');
  assert.equal(built.clipped, 0);
  assert.deepEqual([...built.binary.subarray(0,4)],
                   [0x46,0x4E,0x4D,0x31], 'FNM1 magic');
  /* Container picks the Lite leaf and container metadata. */
  const full = {...leaf, weights:Array(5000).fill(0)};
  const container = {architecture:'SlimmableContainer',
    config:{models:[leaf,full]}, weights:[], sample_rate:48000,
    metadata:{name:'CONTAINER AMP'}};
  assert.equal(F.parseNamFile(JSON.stringify(container)).name,
               'CONTAINER AMP');
  /* Rejections name the reason. */
  assert.throws(() => F.parseNamFile(JSON.stringify(
    {...leaf, weights:weights.slice(1)})), /1870 weights/);
  assert.throws(() => F.parseNamFile(JSON.stringify(
    {...leaf, architecture:'LSTM'})), /not WaveNet/);
  assert.throws(() => F.parseNamFile(JSON.stringify(
    {...leaf, architecture:'Sequential'})), /Sequential/);
  const badCfg = JSON.parse(JSON.stringify(leaf));
  badCfg.config.layers_configs[0].channels = 8;
  assert.throws(() => F.parseNamFile(JSON.stringify(badCfg)),
                /channels=8/);
  /* Mock loopback: upload + enable, trims, synthetic, clear. */
  const client = new F.EditorClient(new F.MockTransport());
  let st = await client.getNam();
  assert.equal(st.loaded, false);
  await assert.rejects(
    () => client.setNam(F.NAM_SUBOP.ON, 0), /ERROR/,
    'enable without model rejected');
  st = await client.uploadNam(built.binary, true);
  assert.deepEqual([st.dedicated, st.loaded, st.persisted,
                    st.name, st.outputGain],
                   [true, true, true, 'TEST AMP', 200]);
  st = await client.setNam(F.NAM_SUBOP.INPUT_GAIN, 150);
  assert.equal(st.inputGain, 150);
  st = await client.setNam(F.NAM_SUBOP.OFF, 0);
  assert.equal(st.dedicated, false);
  st = await client.setNam(F.NAM_SUBOP.SYNTHETIC, 0);
  assert.deepEqual([st.dedicated, st.synthetic, st.name],
                   [true, true, 'SYNTHETIC TEST']);
  st = await client.setNam(F.NAM_SUBOP.CLEAR, 0);
  assert.equal(st.loaded, false);
  /* Capture library: 6 stored, 1 active. Upload to slots
   * 2 and 5, list, select/next/clear, absent select errors. */
  assert.equal(F.CMD.GET_NAM_LIB, 0x46);
  assert.equal(F.NAM_LIB_COUNT, 6);
  st = await client.uploadNam(built.binary, false, 2);
  assert.deepEqual([st.libCount, st.libActive, st.libMask],
                   [6, 2, 0x04]);
  st = await client.uploadNam(built.binary, false, 5);
  assert.deepEqual([st.libActive, st.libMask], [5, 0x24]);
  let lib = await client.getNamLibrary();
  assert.equal(lib.length, 6);
  assert.deepEqual([lib[2].present, lib[2].active, lib[2].name],
                   [true, false, 'TEST AMP']);
  assert.deepEqual([lib[5].present, lib[5].active], [true, true]);
  assert.equal(lib[0].present, false);
  st = await client.setNam(F.NAM_SUBOP.INCHAIN, 0);
  st = await client.setNam(F.NAM_SUBOP.SELECT, 2);
  assert.deepEqual([st.libActive, st.inchain], [2, true],
                   'select restores in-chain mode');
  st = await client.setNam(F.NAM_SUBOP.NEXT, 0);
  assert.equal(st.libActive, 5);
  await assert.rejects(
    () => client.setNam(F.NAM_SUBOP.SELECT, 1), /ERROR/,
    'select absent capture rejected');
  await assert.rejects(
    () => client.getNamLibEntry(6), /ERROR/);
  st = await client.setNam(F.NAM_SUBOP.CLEAR_CAPTURE, 2);
  assert.equal(st.libMask, 0x20);
  lib = await client.getNamLibrary();
  assert.equal(lib[2].present, false);
  st = await client.setNam(F.NAM_SUBOP.CLEAR, 0);
  assert.deepEqual([st.loaded, st.libActive, st.libMask],
                   [false, -1, 0]);
  assert.ok(html.includes('id="nam-lib"'));
  assert.ok(html.includes('id="btn-nam-select"'));
  /* In-chain explicit UI: banner over the chain, the DRIVE
     position renders as the active NAM block/pedal, AMP stays
     greyed with an amber edge, status line names the
     unavailable blocks (st.inchain asserted above). */
  for (const needle of ['id="nam-inchain-banner"',
                        'NAM IN-CHAIN -',
                        'DRIVE/AMP unavailable',
                        'IN-CHAIN ON - DRIVE/AMP unavailable',
                        "classList.toggle('nam-off'",
                        "classList.toggle('nam-on'",
                        "namShown?'NAM'",
                        '.block.nam-off{',
                        '.block.nam-on{',
                        'border-color:var(--amber)'])
    assert.ok(html.includes(needle), 'missing: ' + needle);
  /* Corrupt binary is rejected by the mock commit CRC. */
  const corrupt = Uint8Array.from(built.binary);
  corrupt[500] ^= 0xFF;
  await assert.rejects(
    () => client.uploadNam(corrupt, false), /ERROR/);
});

test('looper: status/file codecs + mock transport/undo/transfer', async () => {
  /* Wire constants mirror firmware. */
  assert.equal(F.CMD.GET_LOOP, 0x59);
  assert.equal(F.CMD.SET_LOOP, 0x5A);
  assert.equal(F.CMD.LOOP_CHUNK, 0x5B);
  assert.deepEqual(F.FOOT_ACTIONS.slice(-22),
                   ['LOOP UNDO', 'LOOP REDO', 'LOOP STOP',
                    'DRUMS', 'DRUM PAT', 'PITCH', 'PITCH MODE',
                    'KEYS ARP', 'KEYS TIMBRE', 'AUTO LFO',
                    'AUTO ENV', 'FREEZE', 'MOMENT MOD',
                    'MOMENT DRV', 'RELIEVE', 'WHAMMY', 'KEYS MODE',
                    'STOMP A', 'STOMP B', 'STOMP C', 'STOMP D',
                    'BOARD']);
  assert.ok(html.includes('id="loop-status"'));
  assert.ok(html.includes('id="btn-loop-download"'));
  /* .flloop roundtrip + corruption rejection. */
  const bytes = Uint8Array.from({length: 5000},
                                (_, i) => (i * 37) & 0xFF);
  const file = F.loopFileEncode(
    {mode:1, quant:2, speed:90, reverse:true, sig:3, bpm:132},
    bytes);
  const back = F.loopFileDecode(file);
  assert.deepEqual([back.mode, back.quant, back.speed,
                    back.reverse, back.sig, back.bpm,
                    back.storedSamples],
                   [1, 2, 90, true, 3, 132, 5000]);
  assert.deepEqual(back.bytes, bytes);
  const corrupt = Uint8Array.from(file);
  corrupt[100] ^= 0xFF;
  assert.throws(() => F.loopFileDecode(corrupt), /CRC32/);
  /* Mock loopback: config, transport cycle, undo/redo. */
  const client = new F.EditorClient(new F.MockTransport());
  let st = await client.getLoop();
  assert.deepEqual([st.stateName, st.modeName, st.maxMs],
                   ['STOP', 'HI 3S', 3000]);
  st = await client.setLoop(F.LOOP_SUBOP.MODE, 1);
  assert.deepEqual([st.modeName, st.maxMs], ['LONG 6S', 6000]);
  st = await client.setLoop(F.LOOP_SUBOP.QUANT, 2);
  assert.equal(st.quantName, 'BAR');
  await assert.rejects(
    () => client.setLoop(F.LOOP_SUBOP.BPM, 500), /ERROR/);
  st = await client.setLoop(F.LOOP_SUBOP.TRANSPORT, 0);
  assert.equal(st.stateName, 'REC');
  st = await client.setLoop(F.LOOP_SUBOP.TRANSPORT, 0);
  assert.equal(st.stateName, 'PLAY');
  assert.ok(st.storedSamples > 0 && st.crc32 !== 0);
  await assert.rejects(
    () => client.setLoop(F.LOOP_SUBOP.MODE, 2), /ERROR/,
    'mode change with loop recorded rejected');
  const crcBase = st.crc32;
  st = await client.setLoop(F.LOOP_SUBOP.TRANSPORT, 0);
  assert.deepEqual([st.stateName, st.undo], ['OVERDUB', true]);
  st = await client.setLoop(F.LOOP_SUBOP.TRANSPORT, 0);
  assert.notEqual(st.crc32, crcBase);
  st = await client.setLoop(F.LOOP_SUBOP.UNDO, 0);
  assert.deepEqual([st.crc32, st.redo], [crcBase, true]);
  st = await client.setLoop(F.LOOP_SUBOP.REDO, 0);
  assert.notEqual(st.crc32, crcBase);
  /* Download then re-upload into a fresh mock. */
  st = await client.setLoop(F.LOOP_SUBOP.STOP_CLEAR, 0);
  const downloaded = await client.downloadLoop();
  const decoded = F.loopFileDecode(downloaded);
  assert.equal(decoded.mode, 1);
  assert.equal(decoded.quant, 2);
  const client2 = new F.EditorClient(new F.MockTransport());
  const up = await client2.uploadLoop(downloaded);
  assert.deepEqual([up.stateName, up.modeName, up.quantName,
                    up.storedSamples, up.crc32],
                   ['STOP', 'LONG 6S', 'BAR',
                    decoded.storedSamples, decoded.crc32]);
  /* Footswitch loop actions are assignable. */
  const foot = await client.getFootswitch();
  foot.actions = [6, 18, 19, 20];
  const foot2 = await client.setFootswitch(foot);
  assert.deepEqual(foot2.actions, [6, 18, 19, 20]);
});

test('drums: status codec + mock transport/config', async () => {
  /* Wire constants mirror firmware. */
  assert.equal(F.CMD.GET_DRUM, 0x5C);
  assert.equal(F.CMD.SET_DRUM, 0x5D);
  assert.ok(html.includes('id="drum-status"'));
  assert.ok(html.includes('id="btn-drum-toggle"'));
  /* Pattern names mirror flip_tools.c (drift guard). */
  const toolsC = fw('dsp/flip_tools.c');
  for (const name of F.DRUM_PATTERNS)
    assert.ok(toolsC.includes('"' + name + '"'),
              'pattern name in firmware: ' + name);
  const client = new F.EditorClient(new F.MockTransport());
  let st = await client.getDrum();
  assert.deepEqual([st.playing, st.patternName, st.level,
                    st.swing, st.fill, st.bpm, st.patternCount],
                   [false, 'ROCK', 70, 0, true, 120, 8]);
  st = await client.setDrum(F.DRUM_SUBOP.TOGGLE, 0);
  assert.equal(st.playing, true);
  st = await client.setDrum(F.DRUM_SUBOP.PATTERN, 6);
  assert.equal(st.patternName, 'BOSSA');
  await assert.rejects(
    () => client.setDrum(F.DRUM_SUBOP.PATTERN, 8), /ERROR/);
  await assert.rejects(
    () => client.setDrum(F.DRUM_SUBOP.LEVEL, 101), /ERROR/);
  await assert.rejects(
    () => client.setDrum(F.DRUM_SUBOP.SWING, 51), /ERROR/);
  await assert.rejects(
    () => client.setDrum(F.DRUM_SUBOP.BPM, 500), /ERROR/);
  st = await client.setDrum(F.DRUM_SUBOP.LEVEL, 55);
  st = await client.setDrum(F.DRUM_SUBOP.SWING, 12);
  st = await client.setDrum(F.DRUM_SUBOP.FILL, 0);
  st = await client.setDrum(F.DRUM_SUBOP.BPM, 132);
  st = await client.setDrum(F.DRUM_SUBOP.SIG, 3);
  assert.deepEqual([st.level, st.swing, st.fill, st.bpm, st.sig],
                   [55, 12, false, 132, 3]);
  st = await client.setDrum(F.DRUM_SUBOP.TOGGLE, 0);
  assert.equal(st.playing, false);
  /* Footswitch drum actions are assignable. */
  const foot = await client.getFootswitch();
  foot.actions = [21, 22, 5, 6];
  const foot2 = await client.setFootswitch(foot);
  assert.deepEqual(foot2.actions, [21, 22, 5, 6]);
});

test('keys: status codec + mock transport/config', async () => {
  /* Wire constants mirror firmware. */
  assert.equal(F.CMD.GET_KEYS, 0x5E);
  assert.equal(F.CMD.SET_KEYS, 0x5F);
  assert.ok(html.includes('id="keys-status"'));
  assert.ok(html.includes('id="btn-keys-arp"'));
  /* Timbre names mirror flip_keys.c (drift guard). */
  const keysC = fw('dsp/flip_keys.c');
  for (const name of F.KEYS_TIMBRES)
    assert.ok(keysC.includes('"' + name + '"'),
              'timbre name in firmware: ' + name);
  const client = new F.EditorClient(new F.MockTransport());
  let st = await client.getKeys();
  assert.deepEqual([st.timbreAName, st.timbreBName, st.modeName,
                    st.split, st.balance, st.level, st.arpOn,
                    st.arpDivName, st.bpm, st.arpNote],
                   ['EP TINE', 'BASS', 'SINGLE', 60, 80, 100,
                    false, '1/16', 120, -1]);
  st = await client.setKeys(F.KEYS_SUBOP.TIMBRE_A, 3);
  assert.equal(st.timbreAName, 'ORGAN');
  st = await client.setKeys(F.KEYS_SUBOP.MODE, 1);
  st = await client.setKeys(F.KEYS_SUBOP.SPLIT, 55);
  st = await client.setKeys(F.KEYS_SUBOP.ARP_MODE, 2);
  st = await client.setKeys(F.KEYS_SUBOP.ARP_DIV, 1);
  st = await client.setKeys(F.KEYS_SUBOP.ARP_TOGGLE, 0);
  assert.deepEqual([st.modeName, st.split, st.arpModeName,
                    st.arpDivName, st.arpOn],
                   ['SPLIT', 55, 'UP-DN', '1/8', true]);
  await assert.rejects(
    () => client.setKeys(F.KEYS_SUBOP.TIMBRE_A, 14), /ERROR/);
  await assert.rejects(
    () => client.setKeys(F.KEYS_SUBOP.SPLIT, 128), /ERROR/);
  await assert.rejects(
    () => client.setKeys(F.KEYS_SUBOP.ARP_GATE, 4), /ERROR/);
  await assert.rejects(
    () => client.setKeys(F.KEYS_SUBOP.BPM, 500), /ERROR/);
  st = await client.setKeys(F.KEYS_SUBOP.NEXT_TIMBRE, 0);
  assert.equal(st.timbreAName, 'PAD');
  st = await client.setKeys(F.KEYS_SUBOP.BPM, 132);
  assert.equal(st.bpm, 132);
  /* Dedicated mode + auto-enter (subops 14/15, status tail). */
  assert.deepEqual([st.dedicated, st.autoEnter], [false, true]);
  st = await client.setKeys(F.KEYS_SUBOP.TIMBRE_A, 9);
  assert.equal(st.timbreAName, 'GRAND');
  st = await client.setKeys(F.KEYS_SUBOP.DEDICATED, 1);
  assert.deepEqual([st.dedicated, st.sourceName], [true, 'MANUAL']);
  st = await client.setKeys(F.KEYS_SUBOP.AUTO_ENTER, 0);
  assert.equal(st.autoEnter, false);
  st = await client.setKeys(F.KEYS_SUBOP.DEDICATED, 0);
  assert.equal(st.dedicated, false);
  assert.ok(html.includes('id="btn-keys-dedicated"'));
  assert.ok(html.includes('id="keys-auto-enter"'));
  /* Footswitch keys actions are assignable. */
  const foot = await client.getFootswitch();
  foot.actions = [25, 26, 5, 6];
  const foot2 = await client.setFootswitch(foot);
  assert.deepEqual(foot2.actions, [25, 26, 5, 6]);
});

test('pitch: params, PH record extension, mock GET/SET', async () => {
  assert.equal(F.PID_COUNT, 62);
  assert.equal(F.COMPACT_PID_COUNT, 26);
  assert.deepEqual(F.PITCH_PARAMS, [26, 27, 28, 29, 30]);
  assert.deepEqual(F.MODELS[27],
    ['OCT DOWN', 'OCT UP', 'FIFTH UP', 'FIFTH DOWN',
     'THIRD UP', 'THIRD DOWN', 'WHAMMY', 'RETUNE']);
  assert.equal(F.PARAMS[27].def, 1); /* OCT UP */
  assert.equal(F.PARAMS[28].def, 50);
  /* Record roundtrip: pitch in fx, side B and scenes. */
  const values = F.PARAMS.map(p => p.def);
  values[26] = 1; values[27] = 4; values[28] = 65;
  values[29] = 9; values[30] = 1;
  const valuesB = [...values]; valuesB[27] = 2; valuesB[28] = 30;
  const scene = [...values]; scene[26] = 0; scene[27] = 0;
  const rec = F.buildPresetRecord({ name: 'HARM', enabled: 0xFF,
    dither: true, order: [0, 1, 2, 3, 4, 5, 6, 7], values, valuesB,
    pitchScenes: [scene, values, values, values] });
  assert.equal(rec[288], 0x50); assert.equal(rec[289], 0x48);
  assert.equal(rec[290], 1);
  const parsed = F.parsePresetRecord(rec);
  assert.deepEqual(F.PITCH_PARAMS.map(pid => parsed.values[pid]),
                   [1, 4, 65, 9, 1]);
  assert.deepEqual(F.PITCH_PARAMS.map(pid => parsed.valuesB[pid]),
                   [1, 2, 30, 9, 1]);
  assert.deepEqual(F.PITCH_PARAMS.map(pid => parsed.pitchScenes[0][pid]),
                   [0, 0, 65, 9, 1]);
  /* Pre-pitch record (extension zeroed, CRC fixed): defaults. */
  const old = Uint8Array.from(rec);
  old.fill(0, 288, 321);
  const crc = F.crc32(old.subarray(0, 764));
  old[764] = crc & 0xFF; old[765] = (crc >> 8) & 0xFF;
  old[766] = (crc >> 16) & 0xFF; old[767] = (crc >> 24) & 0xFF;
  const parsedOld = F.parsePresetRecord(old);
  assert.deepEqual(F.PITCH_PARAMS.map(pid => parsedOld.values[pid]),
                   [0, 1, 50, 0, 0]);
  /* Mock device accepts the new PIDs like the firmware. */
  const client = new F.EditorClient(new F.MockTransport());
  await client.setParam(26, 1);
  await client.setParam(27, 4);
  await client.setParam(28, 65);
  assert.equal(await client.getParam(26), 1);
  assert.equal(await client.getParam(27), 4);
  assert.equal(await client.getParam(28), 65);
  assert.equal((await client.getAllParams()).length, 62);
});

test('automation: params, AU record extension, mock GET/SET', async () => {
  assert.deepEqual(F.AUTO_PARAMS,
                   [31,32,33,34,35,36,37,38,39,40,41,42]);
  assert.ok(html.includes('id="auto-params"'));
  /* Target select offers only assignable (continuous) PIDs. */
  assert.deepEqual(Object.keys(F.MODELS[36]).map(Number),
                   F.AUTO_TARGETS);
  assert.equal(F.MODELS[36][13], 'DELAY MIX');
  assert.equal(F.PARAMS[38].min, -100); /* signed env depth */
  /* Record roundtrip: automation in fx, side B and scenes. */
  const values = F.PARAMS.map(p => p.def);
  values[31] = 1; values[32] = 4; values[33] = 80; values[34] = 5;
  values[35] = 65; values[36] = 14; values[37] = 1;
  values[38] = -60; values[39] = 16; values[40] = 10;
  values[41] = 90; values[42] = 75;
  const valuesB = [...values]; valuesB[31] = 0; valuesB[38] = 25;
  const scene = [...values]; scene[37] = 0; scene[38] = -100;
  const rec = F.buildPresetRecord({ name: 'AUTO', enabled: 0xFF,
    dither: true, order: [0,1,2,3,4,5,6,7], values, valuesB,
    autoScenes: [scene, values, values, values] });
  assert.deepEqual([...rec.subarray(324, 327)], [0x41, 0x55, 1]);
  const parsed = F.parsePresetRecord(rec);
  assert.deepEqual(F.AUTO_PARAMS.map(pid => parsed.values[pid]),
                   F.AUTO_PARAMS.map(pid => values[pid]));
  assert.equal(parsed.valuesB[31], 0);
  assert.equal(parsed.valuesB[38], 25);
  assert.equal(parsed.autoScenes[0][37], 0);
  assert.equal(parsed.autoScenes[0][38], -100);
  /* Pre-AU record (extension zeroed, CRC fixed): defaults. */
  const old = Uint8Array.from(rec);
  old.fill(0, 324, 404);
  const crc = F.crc32(old.subarray(0, 764));
  old[764] = crc & 0xFF; old[765] = (crc >> 8) & 0xFF;
  old[766] = (crc >> 16) & 0xFF; old[767] = (crc >> 24) & 0xFF;
  const parsedOld = F.parsePresetRecord(old);
  assert.deepEqual(F.AUTO_PARAMS.map(pid => parsedOld.values[pid]),
                   [0, 0, 35, 0, 50, 13, 0, 50, 3, 20, 40, 60]);
  /* Mock device accepts the new PIDs like the firmware. */
  const client = new F.EditorClient(new F.MockTransport());
  await client.setParam(31, 1);
  await client.setParam(36, 14);
  await client.setParam(38, -60);
  assert.equal(await client.getParam(31), 1);
  assert.equal(await client.getParam(36), 14);
  assert.equal(await client.getParam(38), -60);
  /* Footswitch automation actions are assignable. */
  const foot = await client.getFootswitch();
  foot.actions = [27, 28, 5, 6];
  const foot2 = await client.setFootswitch(foot);
  assert.deepEqual(foot2.actions, [27, 28, 5, 6]);
});

test('mock loopback: pedalboard stomp/swap/assign/model', async () => {
  for (const needle of ['id="pedal-sec"', 'id="pedal-grid"',
                        'Pedalboard (16 stompboxes)', 'STOMP A-D'])
    assert.ok(html.includes(needle), 'missing: ' + needle);
  const client = new F.EditorClient(new F.MockTransport());
  let pb = await client.getPedalboard();
  assert.deepEqual(pb.slots, [...Array(16).keys()]);
  assert.deepEqual(pb.fsSlot, [2, 4, 6, 7]);
  /* Stomp DRIVE (slot 2) flips its LED bit and back. */
  const driveBit = (pb.onMask >> 2) & 1;
  pb = await client.setPedalboard(F.PEDAL_SUBOP.STOMP, 2, 0);
  assert.equal((pb.onMask >> 2) & 1, driveBit ^ 1);
  pb = await client.setPedalboard(F.PEDAL_SUBOP.STOMP, 2, 0);
  assert.equal((pb.onMask >> 2) & 1, driveBit);
  /* Swap DRIVE<->DLY: footswitch A assignment follows DRIVE. */
  pb = await client.setPedalboard(F.PEDAL_SUBOP.SWAP, 2, 6);
  assert.equal(pb.slots[6], 2);
  assert.equal(pb.fsSlot[0], 6);
  /* Assign + model cycle + show. */
  pb = await client.setPedalboard(F.PEDAL_SUBOP.ASSIGN_FS, 0, 6);
  assert.equal(pb.fsSlot[0], 6);
  const model = pb.models[6];
  pb = await client.setPedalboard(F.PEDAL_SUBOP.CYCLE_MODEL, 6, 0);
  assert.equal(pb.models[6], (model + 1) % F.MODELS[4].length);
  pb = await client.setPedalboard(F.PEDAL_SUBOP.SHOW, 1, 0);
  assert.equal(pb.slots[6], 2);
  /* Duplicate-target layout and bad slot reject whole. */
  const bad = { slots: Array(16).fill(0), fsSlot: [2, 4, 6, 7] };
  await assert.rejects(
    () => client.setPedalboard(F.PEDAL_SUBOP.LAYOUT, 0, 0, bad),
    /ERROR/);
  await assert.rejects(
    () => client.setPedalboard(F.PEDAL_SUBOP.STOMP, 16, 0), /ERROR/);
  pb = await client.getPedalboard();
  assert.equal(pb.slots[6], 2, 'layout unchanged after rejects');
  /* Footswitch STOMP A-D + BOARD actions are assignable. */
  const foot = await client.getFootswitch();
  foot.actions = [35, 36, 37, 38];
  foot.holdActions = [39, 0, 0, 0];
  const foot2 = await client.setFootswitch(foot);
  assert.deepEqual(foot2.actions, [35, 36, 37, 38]);
  assert.deepEqual(foot2.holdActions, [39, 0, 0, 0]);
});

test('library: preset/IR entries, file roundtrip, tamper rejection', () => {
  for (const needle of ['id="library-sec"', 'id="library-search"',
                        'id="library-list"', 'Preset / IR library',
                        'flipside-library-v1', 'id="btn-library-share"',
                        'navigator.canShare'])
    assert.ok(html.includes(needle), 'missing: ' + needle);
  const values = F.PARAMS.map(p => p.def);
  const record = F.buildPresetRecord({ name: 'LIB ONE', enabled: 0xFF,
    dither: true, order: [0,1,2,3,4,5,6,7], values });
  const preset = F.libraryEntryFromPreset(record,
    { tags: 'Rock, live, rock', favorite: true, source: 'test' });
  assert.equal(preset.name, 'LIB ONE');
  assert.deepEqual(preset.tags, ['rock', 'live']);
  assert.deepEqual(F.libraryEntryData(preset), record);
  const taps = new Int16Array([12000, -8000, 4000, 0, 100]);
  const ir = F.libraryEntryFromIr(taps, { name: 'CAB A', tags: ['cab'] });
  assert.equal(ir.meta.taps, 5);
  assert.deepEqual([...F.bytesToTaps(F.libraryEntryData(ir))], [...taps]);
  const text = F.serializeLibrary([preset, ir], '2026-12-24T00:00:00Z');
  const parsed = F.parseLibrary(text);
  assert.equal(parsed.entries.length, 2);
  assert.equal(parsed.entries[0].favorite, true);
  /* Tampered payload / CRC / duplicate / silent IR all reject. */
  const doc = JSON.parse(text);
  doc.entries[0].data = Buffer.from(new Uint8Array(768)).toString('base64');
  assert.throws(() => F.parseLibrary(JSON.stringify(doc)), /CRC32|magic/);
  const dup = JSON.parse(text); dup.entries.push(dup.entries[0]);
  assert.throws(() => F.parseLibrary(JSON.stringify(dup)), /duplicate/);
  assert.throws(() => F.libraryEntryFromIr(new Int16Array([0, 0])),
                /silent/);
  assert.throws(() => F.parseLibrary('{"format":"nope"}'),
                /not a flipside-library/);
});

test('library: search, merge keeps local metadata, backup extraction', async () => {
  const client = new F.EditorClient(new F.MockTransport());
  const records = await client.backupAll();
  const { entries, skipped } = F.libraryFromBackup(
    F.parseBackup(F.serializeBackup(records)), 'mock-backup');
  assert.ok(entries.length >= 1, 'mock saved presets extracted');
  assert.ok(skipped > 0, 'absent slots reported as skipped');
  assert.ok(entries.every(e => e.tags.includes('backup')));
  /* Exact single-record capture matches the full backup bytes. */
  const one = await client.backupRecord(entries[0] &&
    records.find(r => r.present === 1 && r.kind < 80).kind);
  assert.equal(one.present, 1);
  assert.deepEqual(F.libraryEntryData(
    F.libraryEntryFromPreset(one.data)), one.data);
  await assert.rejects(() => client.backupRecord(124), /out of range/);
  /* Merge: re-import is a no-op and local favorite/tags survive. */
  const local = [{ ...entries[0], favorite: true, tags: ['mine'] }];
  const merged = F.mergeLibrary(local, entries);
  assert.equal(merged.skipped, 1);
  assert.equal(merged.entries[0].favorite, true);
  assert.deepEqual(merged.entries[0].tags, ['mine']);
  /* Search: terms AND together, fav + kind filters work. */
  assert.equal(F.searchLibrary(merged.entries, 'fav').length, 1);
  assert.equal(F.searchLibrary(merged.entries, '', 'ir')
    .every(e => e.kind === 'ir'), true);
  assert.equal(F.searchLibrary(merged.entries, 'no-such-term').length, 0);
  /* Apply a library preset to another slot through the mock. */
  const entry = entries.find(e => e.kind === 'preset');
  await client.writePresetRecord(79, F.libraryEntryData(entry));
  const back = await client.backupRecord(79);
  assert.deepEqual(back.data, F.libraryEntryData(entry));
  /* Device IR capture path: upload, read kind 83, parse FLIR. */
  const taps = new Int16Array(128);
  for (let i = 0; i < 128; i++) taps[i] = Math.round(9000 * Math.exp(-i / 18));
  await client.uploadIr(taps);
  const irRec = await client.backupRecord(83);
  assert.equal(irRec.present, 1);
  assert.deepEqual([...F.parseIrRecord(irRec.data)], [...taps]);
  const fromBackup = F.libraryFromBackup(
    { records: [irRec] }, 'mock');
  assert.equal(fromBackup.entries.length, 1);
  assert.equal(fromBackup.entries[0].kind, 'ir');
});

test('bundle/undo/diagnostics/battery/footswitch v4', async () => {
  /* Footswitch payload: double/switch-cc/learn roundtrip. */
  const client = new F.EditorClient(new F.MockTransport());
  const foot = await client.getFootswitch();
  assert.deepEqual(foot.doubleActions, [0,0,0,0]);
  assert.deepEqual(foot.switchCc, [20,21,22,23]);
  foot.doubleActions = [5,0,0,33]; /* TUNER, WHAMMY */
  foot.switchCc = [90,21,22,23];
  foot.learn[0] = {cc:85, pid:3};
  const foot2 = await client.setFootswitch(foot);
  assert.deepEqual(foot2.doubleActions, [5,0,0,33]);
  assert.deepEqual(foot2.switchCc, [90,21,22,23]);
  assert.deepEqual(foot2.learn[0], {cc:85, pid:3});
  assert.equal(F.buildFootswitchPayload(foot2).length, 51);
  /* Device status / battery label honesty. */
  const st = await client.getDeviceStatus();
  assert.equal(st.percent, -1);
  assert.equal(st.batteryLabel, '~70% EST');
  assert.equal(st.zoneName, 'NORMAL');
  assert.ok(html.includes('id="battery"'));
  /* Undo stack coalesces slider drags. */
  const undo = new F.UndoStack(10);
  undo.push(3, 40, 50); undo.push(3, 50, 70); undo.push(16, 80, 90);
  assert.deepEqual(undo.undo(), {pid:16, value:80});
  assert.deepEqual(undo.undo(), {pid:3, value:40});
  assert.deepEqual(undo.redo(), {pid:3, value:70});
  assert.ok(html.includes('id="btn-undo"'));
  /* Share bundle: preset + NAM + IR, tamper rejected. */
  const values = F.PARAMS.map(p => p.def);
  values[27] = 6; values[43] = 37; values[44] = -4;
  const record = F.buildPresetRecord({name:'BUNDLE', enabled:0xFF,
    dither:true, order:[0,1,2,3,4,5,6,7], values});
  assert.equal(record[400], 0x50); /* PW extension */
  const nam = F.namToBinary({weights:new Array(F.NAM_WEIGHTS).fill(0.01),
    sampleRate:48000, name:'TESTCAP'}).binary;
  const irTaps = Int16Array.from([20000, 10000, -5000, 1000]);
  const text = F.serializeBundle({name:'BUNDLE', presetRecord:record,
                                  namBinary:nam, irTaps});
  const bundle = F.parseBundle(text);
  assert.equal(bundle.name, 'BUNDLE');
  assert.equal(bundle.parsed.values[43], 37);
  assert.equal(bundle.parsed.values[44], -4);
  assert.deepEqual(bundle.namBinary, nam);
  assert.deepEqual(bundle.irTaps, irTaps);
  const tampered = text.replace(/"data": "([A-Za-z0-9+/])/, '"data": "A');
  assert.throws(() => F.parseBundle(tampered), /CRC32|magic|CRC/);
  assert.ok(html.includes('id="btn-bundle-export"'));
  assert.ok(html.includes('id="bundle-file"'));
  /* Diagnostics text carries battery + learn, no secrets. */
  const diag = F.buildDiagnostics({transport:'mock', deviceStatus:st,
    foot:foot2, values});
  assert.match(diag, /battery: ~70% EST/);
  assert.match(diag, /CC85->drive/);
  assert.ok(html.includes('id="btn-diagnostics"'));
});

test('split/16 duplicate blocks: block count + S2 record roundtrip', () => {
  const values = F.PARAMS.map(p => p.def);
  assert.equal(F.blockCount(values, 0xFF), 8, 'split off = main 8');
  values[45] = 1; /* MIX */
  assert.equal(F.blockCount(values, 0xFF), 11, 'split lite = 11');
  values[51] = 1; values[53] = 1; values[55] = 1;
  values[58] = 70; values[59] = 2;
  assert.equal(F.blockCount(values, 0xFF), F.BLOCK_MAX,
    'all extras = 16 instances');
  assert.equal(F.blockCount(values, 0), 8, 'main off, split on = 8');
  const rec = F.buildPresetRecord({ name: 'SPLIT16', enabled: 0xFF,
    dither: true, order: [0,1,2,3,4,5,6,7], values });
  assert.equal(rec[456], 0x53); assert.equal(rec[457], 0x32);
  assert.equal(rec[458], 1);
  const parsed = F.parsePresetRecord(rec);
  for (const pid of F.SPLIT_PARAMS)
    assert.equal(parsed.values[pid], values[pid], 'pid ' + pid);
  assert.equal(F.PID_COUNT, 62);
});

test('backup v3: 124 kinds, NAM parts, v2 fallback + parse', async () => {
  assert.equal(F.BACKUP_RECORDS, 124);
  assert.equal(F.BACKUP_KIND_LABEL(84), 'LOOPER CONFIG');
  assert.equal(F.BACKUP_KIND_LABEL(87), 'NAM META');
  assert.equal(F.BACKUP_KIND_LABEL(88), 'NAM CAP 1 PART 1');
  assert.equal(F.BACKUP_KIND_LABEL(123), 'NAM CAP 6 PART 6');
  /* Upload a NAM capture so its 6 part records exist, then a
   * full v3 backup -> file -> restore into a fresh device. */
  const { device, client } = await mockClient();
  const nam = F.namToBinary({ weights: new Array(F.NAM_WEIGHTS).fill(0.01),
    sampleRate: 48000, name: 'CAPX' }).binary;
  await client.uploadNam(nam, false, 2);
  const records = await client.backupAll();
  assert.equal(records.version, 3);
  assert.equal(records.length, 124);
  const parts = records.filter(r => r.kind >= 88 && r.present === 1);
  assert.deepEqual(parts.map(r => r.kind), [100, 101, 102, 103, 104, 105],
    'capture 3 parts present, other captures absent');
  for (const kind of [84, 85, 86, 87])
    assert.equal(records[kind].present, 1, 'config kind ' + kind);
  const text = F.serializeBackup(records, undefined, records.version);
  assert.equal(JSON.parse(text).version, 3);
  const parsed = F.parseBackup(text);
  assert.equal(parsed.version, 3);
  const fresh = await mockClient();
  const { outcomes, committed, version } =
    await fresh.client.restoreAll(parsed.records, null, parsed.version);
  assert.equal(version, 3);
  assert.equal(outcomes.filter(o => o.status === 'committed').length,
               committed);
  assert.ok(committed >= 3 + 6 + 1 + 6, 'presets+configs+meta+NAM parts: ' + committed);
  const back = await fresh.client.backupRecord(100);
  assert.deepEqual(back.data, records[100].data, 'NAM part roundtrip');
  assert.equal(fresh.device.namLib[2].name, 'NAM CAPTURE 3');
  /* v2 file: kinds capped at 83, still parses + restores. */
  const v2text = F.serializeBackup(
    records.filter(r => r.kind < 84), undefined, 2);
  assert.equal(JSON.parse(v2text).version, 2);
  const v2 = F.parseBackup(v2text);
  assert.equal(v2.version, 2);
  const bad = JSON.parse(v2text);
  bad.records.push({ kind: 90, present: 0, crc32: null, data: null });
  assert.throws(() => F.parseBackup(JSON.stringify(bad)), /bad record kind/);
  const v2dev = await mockClient();
  const r2 = await v2dev.client.restoreAll(v2.records, null, v2.version);
  assert.equal(r2.version, 2);
  assert.ok(r2.committed >= 3);
  /* v2-capped device: v3 manifest falls back to v2/84. */
  const old = new F.EditorClient(new F.MockTransport(
    new F.MockDevice({ backupVersion: 2 })), { timeoutMs: 2000 });
  const oldRecords = await old.backupAll();
  assert.equal(oldRecords.version, 2);
  assert.equal(oldRecords.length, 84);
  await assert.rejects(() => old.backupRecord(90), /needs backup v3|ERROR/);
  assert.ok(html.includes('Loop audio and BLE bonds are'));
});

function stockPreset(i, over = {}) {
  return { volume: 90, chain: ['FX', 'AMP', 'CAB', 'MOD', 'DLY', 'REV'],
    blocks: {
      FX: { on: true, model: 'MW-808', knobs: [60, 70, 80, 50, 50, 50] },
      AMP: { on: true, model: 12, knobs: [80, 60, 40, 70, 75, 65] },
      MOD: { on: true, model: 'Chorus', knobs: [30, 60, 50, 0, 0, 0] },
      DLY: { on: true, model: 'Analog', knobs: [50, 40, 30, 0, 0, 0] },
      REV: { on: true, model: 'Hall', knobs: [60, 35, 0, 0, 0, 0] },
      CAB: { on: true, model: 2, knobs: [80, 40, 60, 0, 0, 0] } },
    eq: { on: true, bands: [3, 2, 0, -2, -3] },
    ...over };
}

test('stock import @3: 80 presets, mapping, warnings, skips', () => {
  const presets = Array.from({ length: 80 }, (_, i) => stockPreset(i));
  presets[0].details = { name: 'Test Lead', tags: ['rock'], rating: 5 };
  presets[1] = { nope: true };                 /* invalid -> skipped */
  presets[2].blocks.MOD.model = 99;            /* unknown -> generic+warn */
  presets[2].blocks.AMP.model = 99;
  presets[3].blocks.FX = { on: true, model: 'NoiseGate',
                           knobs: { threshold: 42 } };
  presets[4].blocks.FX = { on: true, model: 'Compress',
                           knobs: { sustain: 66 } };
  presets[5].chain = ['FX', 'AMP', 'REV', 'MOD', 'CAB', 'DLY'];
  const doc = { format: 'pocket-amp-upgrader/presets@3',
    eq: { on: true, bands: [1, 1, 0, 0, 0] }, presets };
  assert.equal(F.isPocketAmpImport(doc), true);
  const r = F.parsePocketAmpImport(JSON.stringify(doc), 'stock.json');
  assert.equal(r.converted, 79);
  assert.equal(r.skipped, 1);
  assert.ok(r.warnings.some(w => /global EQ.*not overwritten/.test(w)));
  assert.ok(r.warnings.some(w => /unknown MOD model index 99/.test(w)));
  assert.ok(r.warnings.some(w => /unknown AMP model index 99/.test(w)));
  assert.ok(r.warnings.some(w => /tails last/.test(w)));
  assert.ok(r.warnings.some(w => /not an exact clone/.test(w)));
  const e0 = r.entries[0];
  assert.equal(e0.name, 'Test Lead');
  assert.equal(e0.favorite, true, 'rating>=4 -> favorite');
  assert.deepEqual(e0.tags, ['stock', 'imported', 'rock']);
  assert.equal(e0.meta.stock.approximate, true);
  const p0 = F.parsePresetRecord(F.libraryEntryData(e0));
  assert.equal(p0.values[4], 1, 'MW-808 -> OD drive model');
  assert.equal(p0.values[3], 60, 'drive gain knob');
  assert.equal(p0.values[20], 12, 'AMP ds category -> STACK');
  assert.deepEqual([p0.values[5], p0.values[6]], [60, 40], 'bass/mid');
  assert.equal(p0.values[16], 84, 'master = .6*volume+.4*amp level');
  assert.equal(p0.values[11], 164, 'delay time log 30..900 at knob 50');
  assert.equal(p0.values[18], 1, 'Analog -> ANALOG');
  assert.equal(p0.values[19], 0, 'Hall -> HALL');
  assert.equal(p0.values[25], 2, 'CAB index 2 -> 4X12');
  assert.equal(p0.values[9], 50, 'EQ mid band 0 -> 50');
  assert.ok(p0.enabled & 0x04 && !(p0.enabled & 0x03),
    'FX drive enables DRIVE only of gate/comp/drive');
  assert.deepEqual(p0.order, [0, 1, 2, 3, 5, 4, 6, 7],
    'FX expands in place, CAB before MOD, tails last');
  const gate = F.parsePresetRecord(F.libraryEntryData(r.entries[2]));
  assert.ok(gate.enabled & 0x01, 'NoiseGate -> GATE bit');
  assert.equal(gate.values[1], 42, 'named threshold knob');
  const comp = F.parsePresetRecord(F.libraryEntryData(r.entries[3]));
  assert.ok(comp.enabled & 0x02, 'Compress -> COMP bit');
  assert.equal(comp.values[2], 66, 'named sustain knob');
  assert.equal(r.entries[10].name, 'P12 STOCK', 'fallback name');
  /* Library roundtrip keeps stock meta. */
  const lib = F.parseLibrary(F.serializeLibrary([e0]));
  assert.equal(lib.entries[0].meta.stock.format,
               'pocket-amp-upgrader/presets@3');
});

test('stock import @1 raw 92B and single preset', () => {
  const raw = new Uint8Array(92);
  raw[0] = 88;                                /* volume */
  raw.set([0, 1, 2, 3, 4, 5], 1);             /* chain FX..CAB */
  const block = (i, on, model, knobs) => {
    const o = 7 + i * 8; raw[o] = on; raw[o + 1] = model;
    raw.set(knobs, o + 2);
  };
  block(0, 1, 4, [55, 60, 70, 50, 50, 50]);   /* FX MW-808 index */
  block(1, 1, 1, [70, 55, 45, 65, 80, 50]);   /* AMP clean cat */
  block(2, 1, 5, [40, 70, 45, 0, 0, 0]);      /* MOD Univibe index */
  block(3, 1, 3, [100, 50, 25, 0, 0, 0]);     /* DLY Dual, time max */
  block(4, 1, 5, [80, 40, 0, 0, 0, 0]);       /* REV Cloud */
  block(5, 1, 0, [80, 50, 50, 0, 0, 0]);      /* CAB guitar 0 */
  raw[55] = 1; raw[56] = 0;
  raw.set([2, 1, 0, 1, 2], 57);               /* EQ bands */
  const doc = { format: 'pocket-amp-upgrader/presets@1',
    eq: Buffer.from([1, 0, 1, 1, 0, 0, 0]).toString('base64'),
    presets: [Buffer.from(raw).toString('base64'),
              Buffer.from(new Uint8Array(10)).toString('base64')] };
  const r = F.parsePocketAmpImport(doc, 'raw.json');
  assert.equal(r.converted, 1);
  assert.equal(r.skipped, 1, 'short raw record skipped');
  assert.ok(r.warnings.some(w => /best-effort/.test(w)));
  const p = F.parsePresetRecord(F.libraryEntryData(r.entries[0]));
  assert.equal(p.values[4], 1, 'raw FX index 4 -> OD');
  assert.equal(p.values[21], 5, 'Univibe index -> ROTARY');
  assert.equal(p.values[18], 6, 'Dual -> DUAL');
  assert.equal(p.values[11], 900, 'time knob 100 -> 900 ms');
  assert.equal(p.values[19], 6, 'Cloud -> CLOUD');
  assert.equal(r.entries[0].name, 'P01 STOCK');
  /* Single preset, @2-style named knobs + details. */
  const single = stockPreset(0, { details: { name: 'Solo', rating: 3 } });
  single.blocks.DLY = { on: true, model: 'Duck',
                        knobs: { time: 0, feedback: 99, mix: 20 } };
  single.blocks.REV.model = 'Shimmer';
  single.blocks.MOD.model = 'Autofilter';
  assert.equal(F.isPocketAmpImport(single), true);
  const s = F.parsePocketAmpImport(single);
  assert.equal(s.converted, 1);
  assert.equal(s.entries[0].name, 'Solo');
  assert.equal(s.entries[0].favorite, false, 'rating 3 not favorite');
  const sp = F.parsePresetRecord(F.libraryEntryData(s.entries[0]));
  assert.equal(sp.values[18], 4, 'Duck -> DUCKING');
  assert.equal(sp.values[11], 30, 'time knob 0 -> 30 ms');
  assert.equal(sp.values[12], 95, 'feedback clamped to 95');
  assert.equal(sp.values[19], 5, 'Shimmer -> SHIMMER');
  assert.equal(sp.values[21], 6, 'Autofilter -> AUTO-WAH');
  assert.equal(F.isPocketAmpImport({ format: 'flipside-library' }), false);
  assert.throws(() => F.parsePocketAmpImport('{}'), /not a pocket-amp/);
});

test('install choice: pending -> backup keeps, stock seeds 80', async () => {
  assert.equal(F.CMD.GET_INSTALL, 0x69);
  assert.equal(F.CMD.SET_INSTALL, 0x6A);
  assert.equal(F.factoryCategory(0), 0);
  assert.equal(F.factoryCategory(11), 1);
  assert.equal(F.factoryCategory(79), 8);
  assert.equal(F.FACTORY_CATEGORIES.length, 9);
  assert.deepEqual(F.parseInstall(new Uint8Array([0,1,2,3])),
    {choice:0, choiceName:'UNDECIDED', pending:true,
     presetSetVersion:2, storedPresets:3});
  assert.throws(() => F.parseInstall(new Uint8Array([1])), /short/);
  const client = new F.EditorClient(new F.MockTransport());
  const before = await client.getInstall();
  assert.equal(before.pending, true, 'mock starts pending like first boot');
  assert.equal(before.storedPresets, 3);
  const kept = await client.setInstall(2);
  assert.equal(kept.choiceName, 'BACKUP');
  assert.equal(kept.storedPresets, 3, 'backup choice writes no presets');
  const seeded = await client.setInstall(1);
  assert.equal(seeded.choiceName, 'STOCK');
  assert.equal(seeded.pending, false);
  assert.equal(seeded.storedPresets, 80, 'stock seeds all 80');
  await assert.rejects(() => client.setInstall(9), /must be 1/);
  for (const needle of ['id="install-sec"', 'id="btn-install-stock"',
                        'id="btn-install-backup"', 'first install'])
    assert.ok(html.includes(needle), 'missing: ' + needle);
});

test('SysEx reassembly is capped at the largest legal frame', () => {
  /* MAX_PAYLOAD frame -> exactly MAX_SYSEX on the wire, and it
   * still roundtrips; one byte more is rejected whole. */
  const max = F.requestSysex(F.CMD.BACKUP, new Uint8Array(F.MAX_PAYLOAD));
  assert.equal(max.length, F.MAX_SYSEX);
  assert.equal(F.MAX_SYSEX, 304);
  assert.equal(F.decodeFrame(F.sysexToFrame(max)).payload.length,
               F.MAX_PAYLOAD);
  const over = new Uint8Array(F.MAX_SYSEX + 1);
  over.set(max); over[over.length - 1] = 0xF7;
  assert.throws(() => F.sysexToFrame(over), /> 304/);
  /* USB-MIDI RX: an endless F0.. stream (no F7) is dropped at
   * the cap instead of buffering forever, then resyncs. */
  const rx = new F.UsbMidiSysexRx();
  const endless = new Uint8Array([0xF0, 0x46, 0x53,
    ...new Array(600).fill(0x41)]);
  for (const p of F.sysexToUsbMidiPackets(endless))
    assert.equal(rx.feed(p), null);
  assert.equal(rx.buf.length, 0, 'oversize buffer dropped');
  assert.equal(rx.active, false);
  let out = null;
  for (const p of F.sysexToUsbMidiPackets(max)) out = rx.feed(p) || out;
  assert.deepEqual(out, max, 'valid max frame after oversize drop');
});

test('WebMidiTransport with fake ports: split, junk, cap, close', async () => {
  const sent = [];
  const output = { send: (b) => sent.push(Uint8Array.from(b)) };
  const listeners = new Map();
  const input = {
    addEventListener: (t, fn) => listeners.set(t, fn),
    removeEventListener: (t, fn) => {
      if (listeners.get(t) === fn) listeners.delete(t);
    },
  };
  const emit = (data) => listeners.get('midimessage')({ data });
  const t = new F.WebMidiTransport(output, input);
  const got = [];
  t.onSysex = (m) => got.push(m);
  const ping = F.requestSysex(F.CMD.PING, []);
  t.send(ping);
  assert.deepEqual(sent, [ping]);
  /* Junk before F0 ignored; one SysEx split across messages,
   * two in a single message, both delivered whole. */
  emit(Uint8Array.from([0x90, 60, 100, 0xF7]));
  emit(ping.subarray(0, 4));
  assert.equal(got.length, 0);
  emit(Uint8Array.from([...ping.subarray(4), ...ping]));
  assert.deepEqual(got, [ping, ping]);
  /* Oversize stream dropped at the cap; next F0 resyncs. */
  emit(Uint8Array.from([0xF0, ...new Array(400).fill(0x41)]));
  assert.equal(t.buf.length, 0, 'oversize buffer dropped');
  emit(Uint8Array.from([0x41, 0xF7, ...ping]));
  assert.deepEqual(got, [ping, ping, ping]);
  /* Full client roundtrip through the fake ports + mock device. */
  const device = new F.MockDevice();
  output.send = (b) => emit(device.handleSysex(Uint8Array.from(b)));
  const client = new F.EditorClient(t, { timeoutMs: 2000 });
  assert.equal((await client.ping()).pidCount, F.PID_COUNT);
  t.close();
  assert.equal(listeners.size, 0, 'close removes the listener');
});

test('WebUsbTransport with fake device: pump, send, errors, close', async () => {
  const tick = () => new Promise((r) => setImmediate(r));
  const logs = [];
  const inQueue = [];
  let pendingIn = null;
  const outWrites = [];
  let released = 0, closed = 0;
  const device = {
    transferIn: (ep, len) => {
      assert.equal(ep, F.USB_EP_MIDI_IN);
      assert.equal(len, 64);
      if (inQueue.length) return Promise.resolve(inQueue.shift());
      return new Promise((resolve) => { pendingIn = resolve; });
    },
    transferOut: (ep, data) => {
      assert.equal(ep, F.USB_EP_MIDI_OUT);
      outWrites.push(Uint8Array.from(data));
      return Promise.resolve({ status: 'ok' });
    },
    releaseInterface: async (iface) => {
      assert.equal(iface, F.USB_IF_MIDI); released++;
    },
    close: async () => {
      closed++;
      if (pendingIn) { const r = pendingIn; pendingIn = null;
        r({ data: new DataView(new ArrayBuffer(0)) }); }
    },
  };
  const feedIn = (bytes) => {
    const result = { data: new DataView(
      Uint8Array.from(bytes).buffer) };
    if (pendingIn) { const r = pendingIn; pendingIn = null; r(result); }
    else inQueue.push(result);
  };
  const t = new F.WebUsbTransport(device,
    (msg, cls) => logs.push([msg, cls]));
  const got = [];
  t.onSysex = (m) => got.push(m);
  /* Reply packets split across two bulk reads (with a CC packet
   * interleaved) reassemble into one SysEx. */
  const reply = F.requestSysex(F.CMD.RESPONSE, [1, 0, 62, 0, 0]);
  const packets = F.sysexToUsbMidiPackets(reply)
    .flatMap((p) => [...p]);
  feedIn([0x0B, 0xB0, 7, 100, ...packets.slice(0, 8)]);
  await tick();
  assert.equal(got.length, 0);
  feedIn(packets.slice(8));
  await tick();
  assert.deepEqual(got, [reply]);
  /* Send packetises onto the OUT endpoint. */
  const ping = F.requestSysex(F.CMD.PING, []);
  t.send(ping);
  assert.deepEqual([...outWrites[0]],
    F.sysexToUsbMidiPackets(ping).flatMap((p) => [...p]));
  /* Write failure is logged, not thrown into the client. */
  device.transferOut = () => Promise.reject(new Error('stall'));
  t.send(ping);
  await tick();
  assert.ok(logs.some(([m, c]) =>
    /WebUSB write failed: stall/.test(m) && c === 'err'));
  /* Close releases + closes the device and stops the pump. */
  t.close();
  await tick(); await tick();
  assert.deepEqual([released, closed], [1, 1]);
  /* Read failure on a live transport is logged once. */
  const dead = { transferIn: () => Promise.reject(new Error('gone')),
                 transferOut: async () => {},
                 releaseInterface: async () => {},
                 close: async () => {} };
  const logs2 = [];
  const t2 = new F.WebUsbTransport(dead,
    (msg, cls) => logs2.push([msg, cls]));
  await tick();
  assert.ok(logs2.some(([m, c]) =>
    /WebUSB read stopped: gone/.test(m) && c === 'err'));
  t2.close();
});

/* Headless DOM smoke: no jsdom/headless browser (the editor has
 * zero dependencies and so do its tests). A minimal element stub
 * is built from the ids actually present in the HTML, both
 * scripts run against it, and the mock-connect flow is clicked
 * through. This catches missing/renamed ids, duplicate ids,
 * top-level UI crashes and a broken render/connect path; it does
 * not check layout or real-browser APIs (WebMIDI/WebUSB are
 * faked above, canvas/clipboard/share stay unexercised). */
test('DOM smoke: scripts boot, ids unique, mock connect renders', async () => {
  const ids = [...html.matchAll(/ id="([^"]+)"/g)].map((m) => m[1]);
  assert.equal(new Set(ids).size, ids.length, 'duplicate element ids');
  const uiSrc = html.match(/<script>([\s\S]*?)<\/script>/)[1];
  for (const m of uiSrc.matchAll(/\$\('([^']+)'\)/g))
    assert.ok(ids.includes(m[1]), 'UI looks up missing id: ' + m[1]);

  class El {
    constructor(tag) {
      this.tagName = tag.toUpperCase();
      this.children = []; this.parent = null;
      this.listeners = new Map(); this.dataset = {};
      this.style = {}; this.files = []; this.value = '';
      this.checked = false; this.disabled = false;
      this.hidden = false; this.textContent = '';
      this.scrollTop = 0; this.scrollHeight = 0;
      this._classes = new Set(); this._qs = {};
      const classes = this._classes;
      this.classList = {
        toggle: (n, force) => {
          if (force === undefined) force = !classes.has(n);
          if (force) classes.add(n); else classes.delete(n);
          return force;
        },
        add: (n) => classes.add(n),
        remove: (n) => classes.delete(n),
        contains: (n) => classes.has(n),
      };
    }
    get className() { return [...this._classes].join(' '); }
    set className(v) {
      this._classes.clear();
      for (const n of String(v).split(/\s+/).filter(Boolean))
        this._classes.add(n);
    }
    set innerHTML(v) { this._html = v; if (!v) this.children = []; }
    get innerHTML() { return this._html || ''; }
    get firstChild() { return this.children[0] || null; }
    get options() {
      return this.children.filter((c) => c.tagName === 'OPTION');
    }
    appendChild(c) { c.parent = this; this.children.push(c); return c; }
    append(...cs) { for (const c of cs) this.appendChild(c); }
    removeChild(c) {
      this.children = this.children.filter((x) => x !== c); return c;
    }
    addEventListener(t, fn) {
      if (!this.listeners.has(t)) this.listeners.set(t, []);
      this.listeners.get(t).push(fn);
    }
    dispatch(t, ev = {}) {
      for (const fn of this.listeners.get(t) || []) fn(ev);
    }
    setAttribute(n, v) { this['attr_' + n] = v; }
    getAttribute(n) { return this['attr_' + n]; }
    querySelector(sel) {
      if (!this._qs[sel]) this._qs[sel] = new El(sel);
      return this._qs[sel];
    }
    getContext() {
      return new Proxy({}, { get: () => () => {}, set: () => true });
    }
    click() { this.dispatch('click', {}); }
  }
  const byId = new Map(ids.map((id) => {
    const el = new El('div'); el.id = id; return [id, el];
  }));
  const created = [];
  const documentStub = {
    activeElement: null,
    addEventListener: () => {},
    getElementById: (id) => byId.get(id) || null,
    createElement: (tag) => {
      const el = new El(tag); created.push(el); return el;
    },
    createTextNode: (text) => {
      const el = new El('#text'); el.textContent = text; return el;
    },
    querySelectorAll: (selector) => {
      const parts = selector.split(',').map((s) => s.trim());
      return created.filter((el) => parts.some((part) => {
        const m = part.match(/^#([\w-]+)\s+(\w+)$/);
        if (!m || el.tagName !== m[2].toUpperCase()) return false;
        for (let p = el.parent; p; p = p.parent)
          if (p.id === m[1]) return true;
        return false;
      }));
    },
  };
  const store = new Map();
  const sandbox = {
    document: documentStub,
    navigator: {}, /* no WebMIDI/WebUSB: honest-note path */
    localStorage: {
      getItem: (k) => (store.has(k) ? store.get(k) : null),
      setItem: (k, v) => store.set(k, String(v)),
    },
    confirm: () => true,
    prompt: () => null,
    console,
    setTimeout, clearTimeout,
  };
  const run = new Function(...Object.keys(sandbox),
    coreSrc + '\n' + uiSrc);
  run(...Object.values(sandbox));
  const $id = (id) => byId.get(id);
  /* Boot render: 80 preset buttons, chain blocks, ready log. */
  assert.equal($id('preset-grid').children.length, F.PRESET_COUNT);
  assert.equal($id('chain').children.length, F.BLOCKS.length);
  assert.ok($id('log').children.some((l) =>
    /FLIPSIDE editor ready/.test(l.textContent)));
  assert.ok($id('log').children.some((l) =>
    /no WebMIDI/.test(l.textContent)), 'honest no-WebMIDI note');
  assert.equal($id('btn-refresh').disabled, true,
               'device controls disabled before connect');
  /* Click mock connect and let the async refresh settle. */
  $id('btn-mock').click();
  for (let i = 0; i < 200 &&
       !/connected/.test($id('status').innerHTML); i++)
    await new Promise((r) => setTimeout(r, 5));
  assert.match($id('status').innerHTML, /connected/);
  assert.match($id('status').innerHTML, /62 PIDs/);
  assert.equal($id('now-slot').textContent, 'P01');
  assert.equal($id('now-name').textContent, 'SUNDAY CLEAN');
  assert.equal($id('btn-refresh').disabled, false);
  assert.ok($id('preset-grid').children[0].classList
    .contains('current'));
  assert.ok($id('log').children.some((l) =>
    /PING ok/.test(l.textContent)));
  /* Disconnect returns to the honest not-connected state. */
  $id('btn-disconnect').click();
  assert.equal($id('btn-refresh').disabled, true);
  assert.equal($id('now-slot').textContent, 'P--');
});
