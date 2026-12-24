# BLE radio HAL, crypto and connection-event scheduler

What landed (original code, GPL-3.0-only, from the public
specification facts — FIPS-197 and Bluetooth Core Vol. 3
Part H / Vol. 6 Parts B+E; no third-party stack or crypto
code consulted):

- `app/flip_ble_crypto.c` — AES-128 (S-box computed from its
  GF(2^8) definition, no copied table), the BLE security
  functions `e`, `c1` (confirm), `s1` (STK) and `ah`, session
  key derivation, negotiated key-size truncation, and AES-CCM
  link encryption (M=4, L=2, 13-octet nonce: 39-bit packet
  counter + direction bit + IV; additional data is the LL
  header octet with NESN/SN/MD masked out). All BLE values
  are wire order (least significant octet first); only
  `flip_aes128_encrypt` is FIPS order. Proven against the
  FIPS-197 vectors, the Part H c1/s1 examples and the
  Vol. 6 Part C encryption sample data (session key,
  LL_START_ENC_RSP both directions, data packet 1) in
  `tests/flip_ble_radio_test.c`.
- `app/flip_ble_radio.c` — the radio HAL seam
  (`flip_ble_radio_hal_t`: transmit one whole air packet on a
  physical channel), a connection endpoint owning the
  scheduler (anchor/interval timing, channel selection
  algorithm #1, TX queue with SN/NESN retransmission and MD,
  duplicate suppression before CCM decryption, slave-latency
  skipping, supervision timeout, LL encryption setup
  ENC_REQ/RSP + START_ENC_REQ/RSP driving AES-CCM with
  per-direction counters; empty PDUs are not encrypted and
  do not advance the counter), glue to `flip_ble_stack`
  (LL/L2CAP/SMP with real c1/s1) and `flip_ble_gatt`
  (ATT/GATT BLE-MIDI), and the emulator loopback link: a
  central and a peripheral exchanging whitened/CRC air
  packets with 150 us IFS and 1 Mbit/s airtime accounting,
  plus drop/corrupt/ack-loss/MIC-tamper fault injection.
- `app/flip_ble_bond.c` — bonding persistence: up to 6 bonds
  (LTK/EDIV/Rand both directions, peer IRK/CSRK, local CSRK,
  device IRK) in journal slot 124 of the preset bank
  (presets 0..79, spare 80..123, bonds 124, footswitch 125,
  global EQ 126, setlist 127), LRU eviction, partial
  key-distribution merge, RPA resolution against stored
  IRKs, corrupt record loads empty. Deliberately excluded
  from editor backup/restore. The radio glue generates or
  reuses local key material per connection, journals every
  bond update, identifies stored LTKs by Rand/EDIV in
  LL_ENC_REQ, and re-encrypts a bonded central without
  re-pairing.
- LL control procedures in the endpoint: feature exchange
  (central- and peripheral-initiated), LL_VERSION_IND, LE
  ping, connection update and channel map update applied
  by both sides at the connection-event instant (latency
  skipping never skips an instant), LL_TERMINATE_IND with
  reason (disconnect on ack), data-length exchange
  (LL_LENGTH_REQ/RSP; effective maxTx/maxRx start at 27 and
  only grow by negotiation, stack fragmentation and the
  MIC room follow, oversize RX is a counted violation),
  PHY update procedure (LL_PHY_REQ/RSP/UPDATE_IND executed
  honestly on LE 1M only: 2M/Coded requests are refused
  locally / rejected 0x1A on the wire and never claimed),
  CSA#1 and CSA#2 channel selection (CONNECT_IND ChSel;
  CSA#2 prn_e pinned to the Core Specification sample
  sequence AA 0x8E89BED6 -> 25/20/6/21), LL_UNKNOWN_RSP
  and LL_REJECT_EXT_IND for the rest. The advertised
  feature set claims encryption, extended reject,
  peripheral-initiated feature exchange, LE ping, data
  packet length extension and CSA#2 — not 2M/Coded PHY,
  privacy or extended advertising.
- `app/flip_ble_app.c` — the endpoint wired into the
  app/chip path (block G): `flip_app_init` instantiates the
  peripheral with the opened bank (bond journal slot 124
  load/save), GATT BLE-MIDI and advertising data;
  `flip_app_main_iter` polls it (one ADV_IND attempt per
  second through the radio HAL, refusals counted); CONNECT
  and SYSTEM render the real status (RF UNVERIF on chip,
  CONNECTED/ENCRYPTED with CSA/PHY/DLE on loopback, bond
  count). Single-endpoint drive API
  (advertise_air/rx_connect/tx_next/rx_air, HAL refusal
  rolls back queue/counters/stats) plus `pump_pair` let a
  host loopback central (Chocolate Plus model) connect to
  the app-owned peripheral: bonding pairing, encrypted
  CC20/CC21 preset moves, reboot bond reload and bonded
  re-encryption without re-pairing are proven in
  `tests/flip_ble_block_g_test.c` against the real app and
  emulator flash.
- `app/flip_ble_lesc.c` — LE Secure Connections mathematics:
  original P-256 ECDH (Jacobian arithmetic, Fermat inverse,
  point validation), AES-CMAC and SMP f4/f5/f6, wired into
  SMP as Just Works SC (public keys, f4 confirms, randoms,
  DHKey checks, derived LTK). P-256/CMAC are pinned to
  published/independently cross-checked vectors and
  f4/f5/f6 to the Core Specification Vol. 3 Part H
  Appendix D sample data (D.2/D.3/D.4) in
  `tests/flip_ble_block_d_test.c`. Pinning those vectors
  caught three interop bugs loopback symmetry could not:
  the f5 salt tail was transposed, the MacKey/LTK counters
  were 1/2 instead of 0/1, and f5/f6 fed addresses in wire
  order instead of the spec's MSO-first form. Both loopback
  sides derived the same wrong keys, so pairing "worked".
  The app now offers SC by default (`flip_ble_app` sets
  `secure_connections`); block G proves SC pairing, bond
  journal, reboot reload and bonded re-encryption through
  the real app endpoint, and a peer without the SC bit
  still pairs legacy.
- Emulator: `ConnSchedule` in `emulator/crates/fm1-soc/src/ble.rs`
  mirrors the same anchor/CSA#1/latency/supervision model so
  emulator and firmware agree on event timing and channels.

End to end, in the loopback test: ADV_IND on 37/38/39 ->
CONNECT_IND -> connection events -> ATT MTU/CCCD -> SMP Just
Works pairing (real c1/s1, same STK both sides) -> LL
encryption setup -> AES-CCM-protected BLE-MIDI CC20/PC into
the app handlers, editor PING SysEx in and its notification
back out, unsolicited notify, and CC delivery surviving a
dropped packet, a CRC-corrupted packet, ack loss (duplicate
suppression) and a MIC-tampered packet (CCM reject +
retransmit with the same counter). Latency skipping,
supervision timeout, and refusal to encrypt without entropy
are pinned too.

## Honest scope — what this does not prove

- **AC791N RF is UNVERIFIED.** `flip_ble_radio_ac791n_hal()`
  returns `FLIP_BLE_RADIO_ERR_UNVERIFIED` for every
  transmission and never claims a packet was sent. The
  baseband descriptor/column interface, RF timing, sleep
  clock and on-air interoperability with a phone/footswitch
  remain unproven (see `emulator/docs/ble-radio.md` for the
  register-fact inventory). Nothing here transmits on real
  hardware, and the CONNECT screen wording stays as it is.
- **LE Secure Connections is Just Works only.** f4/f5/f6
  now match the specification's Appendix D sample data and
  the app offers SC by default, but no real phone or
  footswitch has paired (RF UNVERIFIED, no chip RNG), and
  passkey, numeric comparison (g2) and OOB methods are
  not implemented, so there is no MITM protection.
- **Bonding is wired, entropy is not.** The app instantiates
  the endpoint with the bank journal, so a bond would be
  written on the chip path — but no RNG source is wired on
  chip yet (`flip_app` passes NULL), so pairing/encryption
  refuse honestly until a real entropy source exists, and
  the identity address is a fixed locally administered
  placeholder until RF/MAC provisioning. Tests inject a
  deterministic RNG double; that is not entropy.
- **Crypto is not constant-time.** The computed S-box, GF
  multiplies and P-256 double-and-add have data-dependent
  timing. Acceptable for the emulator-proven base; revisit
  before hardware claims.
- **PHY is 1M only.** The PHY procedure executes, but 2M and
  Coded PHY have no RF here and are refused/rejected, never
  claimed. Extended advertising, RPA generation/privacy
  advertising and isochronous channels are absent. One
  connection, one link.
- **Bluetooth audio is unchanged**: A2DP/RTP unpacking and
  an SBC-shaped synthesis pipeline (own conventions,
  own-encoder roundtrip) exist; spec-exact SBC decoding
  and any classic-BT transport do not
  (`docs/sbc-decoder-research.md`).

Coverage effect: bonding persistence, LL control procedures
and Secure Connections math close most of the remaining
protocol-code gap. Block G (app/chip wiring, CONNECT real
state, bond journal on the app path, Chocolate via loopback,
CSA#2, PHY/data-length procedures) closes the integration
gap; what is left in Bluetooth is hardware RF + entropy,
real-peer pairing, passkey/numeric/OOB, extended
advertising, 2M/Coded PHY and Bluetooth audio.
Bluetooth ~65% -> ~68% at that point, footswitch
~70% -> ~75%. The Appendix D f4/f5/f6 pin + SC-by-default
in the app (2026-12-24) moves Bluetooth ~68% -> ~70%;
see `docs/parity-map.md` for how the overall figure is
computed (the earlier ~83% headline was not derivable
from the category table).
