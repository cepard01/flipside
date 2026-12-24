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
                        'never flashes firmware', 'read-only'])
    assert.ok(html.includes(needle), 'missing: ' + needle);
});

test('metadata mirrors firmware sources (drift guard)', () => {
  const paramC = fw('dsp/flip_param.c');
  const rows = [...paramC.matchAll(
    /\{\s*FLIP_PID_\w+,\s*FLIP_MOD_\w+,\s*"(\w+)",\s*(-?\d+),\s*([^,]+),\s*(-?\d+),/g)];
  assert.equal(rows.length, F.PID_COUNT);
  const counts = { FLIP_DELAY_MODEL_COUNT: 9, FLIP_REVERB_MODEL_COUNT: 7,
                   FLIP_AMP_MODEL_COUNT: 20, FLIP_MOD_MODEL_COUNT: 7,
                   FLIP_CAB_MODEL_COUNT: 21 };
  rows.forEach(([, name, min, max, def], pid) => {
    const meta = F.PARAMS[pid];
    assert.equal(meta.name, name, 'pid ' + pid);
    assert.equal(meta.min, Number(min), name);
    const maxN = /COUNT/.test(max)
      ? counts[max.trim().split(' ')[0]] - 1 : Number(max);
    assert.equal(meta.max, maxN, name);
    assert.equal(meta.def, Number(def), name);
    if (F.MODELS[pid])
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
  assert.equal(ir.taps.length, 128);
  assert.equal(ir.truncated, true);
  assert.equal(ir.sourceRate, 48000);
  const peak = Math.max(...[...ir.taps].map(Math.abs));
  assert.ok(peak > 28000 && peak <= 32767, 'peak normalised: ' + peak);
  const short = F.wavToIr(makeWav({ rate: 44118, channels: 1, frames: 64 }));
  assert.equal(short.taps.length, 64);
  assert.equal(short.truncated, false);
  const f32 = F.wavToIr(makeWav({ format: 3, bits: 32, channels: 1 }));
  assert.equal(f32.taps.length, 128);
  const p24 = F.wavToIr(makeWav({ bits: 24, channels: 1 }));
  assert.equal(p24.taps.length, 128);
  assert.throws(() => F.wavToIr(makeWav({ fn: () => 0 })), /silent/);
  assert.throws(() => F.wavToIr(new ArrayBuffer(10)), /RIFF/);
  const chunks = F.irChunkPayloads(ir.taps);
  assert.equal(chunks.length, 2);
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
  assert.deepEqual(ping, { version: 1, slot: 0, pidCount: 26, irLen: 0 });
  const preset = await client.getPreset();
  assert.equal(preset.slot, 0);
  assert.equal(preset.name, 'CLEAN');
  assert.equal(preset.dirty, false);
  assert.equal(await client.setParam(3, 250), 100, 'clamped echo');
  assert.equal(await client.getParam(3), 100);
  assert.equal((await client.getPreset()).dirty, true);
  await assert.rejects(() => client.getParam(99), /ERROR/);
  assert.equal(await client.selectPreset(4), 4);
  const p4 = await client.getPreset();
  assert.equal(p4.name, 'GLASS LAKE');
  assert.equal(p4.dirty, false, 'select discards edits');
  const all = await client.getAllParams();
  assert.equal(all.length, 26);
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
  assert.deepEqual(up, { len: 128, persisted: true });
  assert.equal((await client.ping()).irLen, 128);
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
  assert.equal(records.length, 84);
  assert.equal(records.filter(r => r.present !== 0).length, 3 + 3 + 1);
  const text = F.serializeBackup(records);
  const parsed = F.parseBackup(text);
  const fresh = await mockClient();
  /* Dirty the fresh device first so restore visibly overwrites. */
  await fresh.client.selectPreset(1);
  await fresh.client.setParam(3, 11);
  const { outcomes, committed } =
    await fresh.client.restoreAll(parsed.records);
  assert.equal(committed, 7);
  assert.equal(outcomes.filter(o => o.status === 'committed').length, 7);
  assert.equal(outcomes.filter(o => o.status === 'skipped-absent').length,
               84 - 7);
  assert.equal((await fresh.client.ping()).irLen, 128,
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
