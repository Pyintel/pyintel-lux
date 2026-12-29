# Pyintel Lux — Three-Layer Communication Layer Architecture (`lux-comm-layer`)

**Version:** 0.2.0-draft  
**Status:** Draft — distinguishes verified v0.2.0 code (`master` @ `f62b86a`) from in-progress and planned profiles  
**License:** CC0 1.0 (Public Domain)

> Companion specs: [`spec/wire-format.md`](wire-format.md) (exact byte layouts) · [`spec/network-topology.md`](network-topology.md) (routing, failover & cross-silicon bridging)

---

## 1. Purpose & Repositioning

Pyintel Lux is positioned as a **zero-heap, authenticated, multi-bearer communication layer for microcontrollers**. Binary telemetry — its original focus — is now one optional application profile (`lux-telemetry`) layered cleanly on top of reusable link and security primitives:

```text
┌─────────────────────────────────────────────────────────────────────────┐
│  Layer 3: lux-telemetry   (OPTIONAL application profile)                │
│  · 14B LX telemetry frame (`src/lux/lux.{h,c}`)                         │
│  · Compile-time symbol dictionary (`tools/lux-dict-gen/`)               │
│  · Host ingest / OTLP bridge (`luxd` prototype; Rust bridge planned)    │
│  · Web dashboard (`tools/mesh-dashboard/`; TS/WASM pkg planned)         │
├─────────────────────────────────────────────────────────────────────────┤
│  Layer 2: lux-sec         (authentication & anti-replay)                │
│  · Self-contained SHA-256 & HMAC-SHA256 (`src/lux/auth.{h,cpp}`)        │
│  · PSK challenge-response + 64-bit truncated MAC + CT compare           │
│  · Monotonic epoch + 64-pkt sliding anti-replay window                  │
│  · Authorization gates for data & privileged cmds (`BORDER_*`, `CMD_*`) │
│  · Optional AEAD confidentiality profile (PLANNED — not implemented)    │
├─────────────────────────────────────────────────────────────────────────┤
│  Layer 1: lux-link        (transports, routing, failover, frag, QoS)    │
│  · Transport HAL (`src/lux/transport.h`, 6 bearer IDs)                  │
│  · Mesh core: 12B MX envelope, full-frame CRC-16, 32-entry dedup, TTL   │
│  · Dynamic bearer failover w/ hysteresis (`src/lux/failover.{h,cpp}`)   │
│  · BLE 4.2 Legacy ADV fragmentation (`src/lux/transports/transport_ble`)│
│  · Unified multi-MTU fragmentation (`frag.{h,cpp}` — newly added)       │
│  · Delivery QoS: FIRE_FORGET / ACK_RETRY / STREAM (`qos.{h,cpp}` — new) │
└─────────────────────────────────────────────────────────────────────────┘
```

---

## 2. Core Architectural Invariants

1. **Zero dynamic heap allocation:** Core modules (`src/lux/*.{h,c,cpp}`) allocate no heap memory. Peer tables (`16` entries), dedup ring (`32` entries), BLE reassembly slots (`4`), and BLE RX queue (`8`) are all fixed static arrays.
2. **Host-portable C/C++17 core:** `lux.c`, `mesh.cpp`, `auth.cpp`, `failover.cpp`, `transport_lora.cpp`, and `transport_ble.cpp` do not require `Arduino.h`. They compile cleanly under MSVC `/std:c++17 /EHsc /W4 /WX` for deterministic unit testing.
3. **Deterministic time injection:** Stateful engines (`auth`, `failover`, BLE reassembler) accept caller-supplied `now_ms` timestamps so timeouts, expiry, and debounce windows are testable without wall-clock sleeps.
4. **Fail-closed bounds checking:** Frame parsers validate total buffer length and `payload_len <= LUX_MAX_PAYLOAD_SIZE` (`128`) before accessing header fields or payload bytes.
5. **Honest hardware abstraction:** Missing hardware backends return explicit errors (`LUX_ERR_NO_HARDWARE = -7`) rather than fabricating TX/RX success.

---

## 3. Layer 1 — `lux-link`

### 3.1 Transport Abstraction (`src/lux/transport.h`)

All bearers implement `lux_transport_t`: `init`, `is_available`, `send`, `broadcast`, `receive`, `get_rssi`, `deinit`.

| ID | Macro | Header | Max Packet | Notes |
|---|---|---|---|---|
| `0` | `LUX_TRANSPORT_SERIAL` | `transports/transport_serial.h` | stream | Arduino `Stream` (UART / USB-CDC) |
| `1` | `LUX_TRANSPORT_ESPNOW` | `transports/transport_espnow.h` | `250B` | ESP32/ESP8266; real `rx_ctrl` RSSI, 16-peer table, optional 16B LMK CCMP |
| `2` | `LUX_TRANSPORT_WIFI_UDP` | `transports/transport_wifi_udp.h` | `256B` | UDP port `4210`, 16-peer static IPv4 cache |
| `3` | `LUX_TRANSPORT_BLE` | `transports/transport_ble.h` | `256B` (frag) | BLE 4.2 Legacy ADV 31B PDU, `LB` frag (`18B` max chunk, max `15` frags) |
| `4` | `LUX_TRANSPORT_LORA` | `transports/transport_lora.h` | `128B` | Callback HAL (`lux_lora_radio_ops_t`), US915 SF9/BW125k defaults; SX1262 driver pending |
| `5` | `LUX_TRANSPORT_NRF_RADIO` | `transports/transport_nrf_radio.h` | `240B` (nRF52) | nRF52 2 Mbps @ 2468 MHz (+8 dBm); nRF51 1 Mbps Ch 37 compat |

### 3.2 Mesh Framing, Integrity & Routing (`src/lux/mesh.{h,cpp}`)

- 12-byte `MX` envelope + 14-byte `LX` inner header + `0..128B` payload (`26..154B` total).
- Full-frame CRC-16/CCITT-FALSE over envelope `[0..11]` + inner header `[0..11]` + payload.
- 32-entry ring deduplication cache keyed by `(origin_id, seq_num)` with `5000 ms` expiry window.
- Self-originated loop prevention (`src_node == core->node_id`).
- In-place TTL decrement + CRC recompute on relay when `relay_enabled && dst_node != node_id && hop_count > 0`.

### 3.3 Dynamic Bearer Failover (`src/lux/failover.{h,cpp}`)

- Per-peer static table (`LUX_FAILOVER_MAX_PEERS = 16`).
- Tier priority: `LUX_BEARER_ESPNOW` (Tier 1) → `LUX_BEARER_WIFI_UDP` (Tier 2) → `LUX_BEARER_LORA` (Tier 3).
- Default thresholds: ESP-NOW failover `< -82 dBm` / timeout `3000 ms`; Wi-Fi timeout `6000 ms`; LoRa timeout `30000 ms`.
- Hysteresis promotion back to ESP-NOW: `RSSI >= -72 dBm` sustained for `>= 3000 ms` and `>= 3` heartbeats.
- Transition diagnostics recorded per peer (`last_transition_ms`, `transition_count`, `last_reason`) plus optional `lux_failover_cb_t` callback.

### 3.4 Unified Fragmentation & Reassembly (`src/lux/frag.{h,cpp}` — Host-Tested)

- **Existing BLE-specific framing (verified in v0.2.0):** `LB` fragmentation inside `src/lux/transports/transport_ble.{h,cpp}` (`4` concurrent slots, out-of-order bitmask, duplicate idempotency, `5000 ms` timeout).
- **Unified engine (`src/lux/frag.{h,cpp}`):** Bearer-agnostic 6-byte LE header (`msg_id`, `frag_idx`, `frag_cnt`, `data_len`), adapting to arbitrary MTUs (reference constants: `20B` BLE, `128B` LoRa, `240B` ESP-NOW/nRF), `4` static `(sender_id, msg_id)` reassembly slots, `LUX_FRAG_MAX_MSG_SIZE = 256B`, `LUX_FRAG_MAX_FRAGS = 32`, `5000 ms` default timeout, single-fragment fast path, and duplicate idempotency. **Wired into `tests/run_tests.ps1` (6 `frag` tests passing); not yet wired into `src/Lux.cpp`.**

### 3.5 Delivery Modes / QoS (`src/lux/qos.{h,cpp}` — Host-Tested)

Three delivery modes with fixed-size zero-heap tracking (`LUX_QOS_MAX_INFLIGHT = 8`, `LUX_QOS_MAX_FRAME_SIZE = 256B`):
- `LUX_QOS_FIRE_FORGET (0)`: Single best-effort emit; no tracking.
- `LUX_QOS_ACK_RETRY (1)`: Static in-flight slot tracking using injected `now_ms`, configurable `retry_interval_ms` (default `250 ms`) and `max_retries` (default `3`), 7-byte `'LA'` LE ACK wire payload, stale/wrong-peer ACK tracking, and completion callback (`OK` / `EXHAUSTED` / `CANCELLED`).
- `LUX_QOS_STREAM (2)`: Single unacked streaming emit; no tracking.

**Status:** **Wired into `tests/run_tests.ps1` (4 `qos` tests passing); not yet wired into `src/Lux.cpp`.**

---

## 4. Layer 2 — `lux-sec`

Implemented in `src/lux/auth.{h,cpp}` (verified by 4 host unit tests in `tests/test_auth.cpp`).

### 4.1 Primitives & Constants

- Self-contained FIPS 180-4 **SHA-256** and **HMAC-SHA256** (zero external crypto dependencies, zero heap).
- Truncated **64-bit MAC tag** (`LUX_AUTH_TAG_SIZE = 8`).
- **Constant-time comparison** (`lux_auth_ct_equal`).
- Static peer table: `LUX_AUTH_MAX_PEERS = 16`, max PSK length `LUX_AUTH_MAX_PSK_LEN = 64` bytes.
- Default timeouts: `challenge_timeout_ms = 5000 ms`, `session_timeout_ms = 300000 ms` (`0` disables idle session expiry).

### 4.2 Handshake & Anti-Replay Lifecycle

1. Challenger calls `lux_auth_create_challenge()` → emits `LUX_SYM_AUTH_CHALLENGE` (`0x000A`, 20B LE).
2. Responder calls `lux_auth_respond_challenge()` → computes domain-separated `"LUX-AUTH-RESP"` HMAC-SHA256 tag → emits `LUX_SYM_AUTH_RESPONSE` (`0x000B`, 32B LE).
3. Challenger calls `lux_auth_verify_response()` → checks `net_hash`, target peer ID, pending challenge expiry, nonce match, non-stale epoch, and constant-time MAC → consumes challenge (preventing replay) and initializes session epoch + 64-bit replay bitmap.
4. Data frames are signed with `lux_auth_sign_packet()` (monotonic `tx_counter`; wraps by incrementing `local_epoch`) and verified with `lux_auth_verify_packet()` using domain `"LUX-AUTH-PKT"`.
   - **Check-before-mutate:** Replay window checks and MAC verification run read-only; replay state is committed **only** after the MAC tag passes.
5. Authorization gates (`lux_auth_authorize_symbol()`):
   - Handshake symbols (`0x000A–0x000D`) are allowed before authentication.
   - All data frames require an active non-expired session (`LUX_AUTH_ERR_UNAUTHENTICATED`).
   - Privileged control commands (`BORDER_LOCK`, `BORDER_UNLOCK`, `LUX_CMD_*`) fail with `LUX_AUTH_ERR_UNAUTHORIZED_CMD` when unauthenticated.

### 4.3 Security Limitations & Roadmap (Honest Disclosure)

- **No payload encryption in `lux-sec` yet:** v0.2.0 provides **authentication, integrity, and anti-replay only** — payloads travel in plaintext unless encrypted by the underlying bearer (e.g., ESP-NOW unicast LMK CCMP) or an application layer. An optional **AEAD profile** is planned, not implemented.
- **Static PSK provisioning:** No asymmetric key agreement (e.g., X25519) or forward secrecy yet.
- **Entropy seed responsibility:** Nonce unpredictability depends on the caller passing a hardware RNG seed to `lux_auth_init()`.
- **64-bit truncated MAC:** Chosen for embedded bandwidth efficiency; not intended as a substitute for 128-bit+ tags in high-security Internet-exposed environments.

---

## 5. Layer 3 — `lux-telemetry` (Optional Profile)

Applications that need compact observability run `lux-telemetry` on top of `lux-link` (+ optionally `lux-sec`):

- **Device emit API:** `src/lux/lux.{h,c}` (`lux_emit_none/u8/u16/u32/i32/f32/bytes`) with static TX batch buffer (`128B` AVR, `256B` otherwise) and `PROGMEM` CRC-16 LUT on AVR.
- **Symbol compression:** 16-bit compile-time tokens mapped to names on the host via `symbols.json` (`tools/lux-dict-gen/`).
- **Host ingest / dashboard:**
  - Working Python prototypes: `archive/research/host/luxd-ingest/` (SQLite) and `tools/mesh-dashboard/` (WebSocket + multi-COM auto-discovery).
  - Planned production components (currently empty placeholder dirs): `lux-bridge/` (Rust `luxd` + OTLP exporter) and `lux-web/` (TypeScript/WASM decoder).

---

## 6. Verification & Honesty Matrix

| Item | State | Evidence / Caveat |
|---|---|---|
| Core v0.2.0 + `frag`/`qos` host unit tests | **Verified (26/26 pass, 622 assertions)** | MSVC `/std:c++17 /EHsc /W4 /WX` (zero warnings) via `tests/run_tests.ps1` (`mesh_crc_dedup`: 5, `auth`: 4, `failover_lora`: 3, `ble_framing`: 4, `frag_qos`: 10) |
| `15_MeshClueNode` compile | **Verified** | Compiles cleanly for `adafruit:nrf52:cluenrf52840` |
| External package sync (`v0.2.0`) | **Synced (submodules lag)** | `master` @ `f62b86a` synced to `pyintel-lux-arduino` and `pyintel-lux-platformio`; submodule pointers in this repo still at `v0.1.2` |
| Athera Probe & multi-board hardware | **Notes recorded** | Live RF verification sketches in `tests/hw_verify/`; historical ESP32 benchmarks in `archive/research/`; Athera Probe notes tracked outside automated host tests |
| `src/lux/frag.{h,cpp}` & `src/lux/qos.{h,cpp}` runtime wiring | **Pending (`src/Lux.cpp`)** | Host-tested in `tests/run_tests.ps1` (10/10 tests); not yet wired into the `LuxClass` Arduino facade |
| LoRa SX1262 concrete SPI driver | **Pending** | HAL returns `LUX_ERR_NO_HARDWARE` (`-7`) without registered backend |
| ESP32 Bluedroid Windows compile | **Known issue (hangs)** | Windows Bluedroid compile hangs; Linux CI compile check added in `.github/workflows/lux-ci.yml` |
| GitHub Actions CI & sync workflows | **Newly added / unverified on GitHub** | `.github/workflows/lux-ci.yml` and `sync-packages.yml` passed local PyYAML parsing; not yet executed on GitHub Actions |
| `lux-sec` AEAD encryption profile | **Planned / not implemented** | Plaintext authenticated payloads only in v0.2.0 |
| CAN 2.0 / CAN-FD bearer | **Planned / not implemented** | Mentioned in `docs/GOALS.md` only |
| Rust `luxd` (`lux-bridge/`) & `@pyintel/lux-web` (`lux-web/`) | **Planned / placeholder dirs** | Only Python prototypes exist today |
