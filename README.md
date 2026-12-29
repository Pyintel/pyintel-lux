# Pyintel Lux

> Zero-heap, authenticated, multi-bearer communication layer for microcontrollers — with binary telemetry as an optional top-level profile.

**Short-form:** `lux` | **Frame magic:** `MX` (`0x4D 0x58` mesh envelope) / `LX` (`0x4C 0x58` inner frame) | **Version:** `0.2.0` (`master` @ `f62b86a`)

> This project is in active development. Core v0.2.0 modules (`lux-link` framing/failover/BLE/LoRa HAL and `lux-sec` PSK auth) plus the newly added `frag`/`qos` engines pass **26/26** MSVC host unit tests (622 assertions); several higher-layer integrations and hardware drivers are still in progress. See the [Status & Verification Matrix](#status--verification-matrix) below before relying on any feature.

---

## What is Pyintel Lux?

Pyintel Lux started as a compact binary telemetry format and has grown into a **three-layer, zero-heap embedded communication stack** built for resource-constrained microcontrollers (AVR, SAMD, RP2040/RP2350, nRF51/nRF52, ESP32/ESP8266, STM32):

| Layer | Responsibility | Key Modules in This Repo |
|---|---|---|
| **1. `lux-link`** | Physical/wireless transport HAL, full-frame CRC-16 mesh routing & deduplication, dynamic bearer failover, unified fragmentation, and QoS delivery modes (`FIRE_FORGET`, `ACK_RETRY`, `STREAM`) | `src/lux/transport.h`, `src/lux/mesh.{h,cpp}`, `src/lux/failover.{h,cpp}`, `src/lux/frag.{h,cpp}`, `src/lux/qos.{h,cpp}`, `src/lux/transports/*`, `lux-mesh/` |
| **2. `lux-sec`** | Zero-heap PSK challenge-response authentication (HMAC-SHA256 truncated to 64-bit MAC tags), constant-time verification, monotonic epoch + 64-packet anti-replay window, authorization gates, and optional future AEAD profile | `src/lux/auth.{h,cpp}` *(AEAD confidentiality profile planned, not yet implemented)* |
| **3. `lux-telemetry`** *(optional profile)* | 14-byte `LX` binary telemetry frame, compile-time symbol tokenization, dictionary generator, ingest proxy (`luxd`), and OTLP/web observability bridge | `src/lux/lux.{h,c}`, `tools/lux-dict-gen/`, `tools/mesh-dashboard/`, `archive/research/host/` *(`lux-bridge/` & `lux-web/` are empty placeholders)* |

```text
┌──────────────────────────────────────────────────────────────────────┐
│  Layer 3: lux-telemetry  (optional profile)                          │
│  LX 14B frames · Symbol Dictionary · luxd / OTLP · Web Dashboard     │
├──────────────────────────────────────────────────────────────────────┤
│  Layer 2: lux-sec                                                    │
│  SHA-256 / HMAC-SHA256 PSK auth · 64-pkt anti-replay · cmd gating    │
│  (Optional AEAD encryption profile: planned, not yet implemented)     │
├──────────────────────────────────────────────────────────────────────┤
│  Layer 1: lux-link                                                   │
│  MX 12B mesh envelope · Full-frame CRC-16 · 32-entry dedup / relay   │
│  Dynamic failover (ESP-NOW → Wi-Fi UDP → LoRa) · Frag & QoS          │
│  Serial · ESP-NOW · Wi-Fi UDP · BLE 4.2 ADV · nRF 2.4 GHz · LoRa HAL│
└──────────────────────────────────────────────────────────────────────┘
```

### Core Design Constraints

- **Zero heap allocation** in core C/C++17 modules (`src/lux/*.{h,c,cpp}`) — all peer tables, replay bitmaps, dedup rings, and RX queues use fixed static sizing.
- **Portable core without `Arduino.h`** — `lux.c`, `mesh.cpp`, `auth.cpp`, `failover.cpp`, `transport_lora.cpp`, and `transport_ble.cpp` compile directly on host toolchains (`MSVC /std:c++17 /W4 /WX`) for deterministic unit testing with injected `now_ms` clocks.
- **Honest hardware abstraction** — unattached or unconfigured radios (e.g., LoRa without a registered `lux_lora_radio_ops_t` backend) explicitly return `LUX_ERR_NO_HARDWARE` (`-7`) instead of emulating RF delivery.

---

## Specifications

- [`spec/lux-comm-layer.md`](spec/lux-comm-layer.md) — Three-layer communication architecture (`lux-link`, `lux-sec`, `lux-telemetry`), design invariants, security boundaries, and verification matrix.
- [`spec/wire-format.md`](spec/wire-format.md) — Wire layouts for the 14-byte `LX` frame, 12-byte `MX` mesh envelope, full-frame CRC-16, auth handshake payloads (`20B` / `32B`), BLE 4.2 `LB` fragmentation PDU, system/command symbol IDs, and `symbols.json` schema.
- [`spec/network-topology.md`](spec/network-topology.md) — P2P mesh routing, `net_hash` vs. authentication separation, 32-entry dedup cache, dynamic bearer failover thresholds, and cross-silicon bridging.

---

## Status & Verification Matrix

### Verified Today (v0.2.0 — `master` @ `f62b86a`)

| Component | Verification Evidence |
|---|---|
| Host unit test suite (26/26 passing, 622 assertions) | Compiled and run with MSVC `/std:c++17 /EHsc /W4 /WX` (zero warnings) via `tests/run_tests.ps1`: `test_mesh_crc_dedup.cpp` (5), `test_auth.cpp` (4), `test_failover_lora.cpp` (3), `test_ble_framing.cpp` (4), `test_frag_qos.cpp` (10). *(v0.2.0 baseline at `f62b86a` was 16/16; `frag`/`qos` added +10 tests in this working tree.)* |
| `lux-sec` PSK auth & anti-replay (`src/lux/auth.{h,cpp}`) | 4 host unit tests covering valid challenge-response + LE wire codec, wrong-PSK/tampered-tag rejection, unauthenticated `BORDER_LOCK`/`BORDER_UNLOCK`/data rejection, and 64-packet sliding-window anti-replay. |
| `lux-link` mesh framing, CRC-16 & dedup (`src/lux/mesh.{h,cpp}`) | 5 host unit tests covering valid pack/parse, single-bitflip detection across every byte, truncated/oversized rejection, loop prevention + TTL decrement, and `net_hash` mismatch drop. |
| `lux-link` dynamic failover & LoRa HAL (`failover.{h,cpp}`, `transport_lora.{h,cpp}`) | 3 host unit tests covering `ESP-NOW → Wi-Fi UDP → LoRa` failover, RSSI hysteresis promotion without flapping, and honest `LUX_ERR_NO_HARDWARE` / bounded radio ops behavior. |
| BLE 4.2 Legacy Advertising fragmentation (`transport_ble.{h,cpp}`) | 4 host unit tests covering >26B mesh frames via 31B ADV packets, 256B max frame + duplicate idempotency, malformed/OOB rejection, and RX ring buffer FIFO bounds. |
| `15_MeshClueNode` compile (`cluenrf52840`) | Verified compile target on `adafruit:nrf52:cluenrf52840`. |
| Standalone `Lux` Arduino package (`v0.2.0`) | `library.properties` at `0.2.0` on `master` (`f62b86a`), synced externally to `pyintel-lux-arduino` and `pyintel-lux-platformio` (note: submodule pointers in this repo under `lux-emb/arduino` and `lux-emb/platformio` still point at `v0.1.2`). |
| Live Athera Probe & historical ESP32/Nordic hardware notes | Historical 5-phase ESP32 benchmarks are archived in [`archive/research/README.md`](archive/research/README.md). Multi-board session notes are in [`SESSION_SUMMARY.md`](SESSION_SUMMARY.md). Dual-node RF verification sketches live in [`tests/hw_verify/`](tests/hw_verify/) (live Athera Probe hardware notes are tracked separately from the automated host test suite). |

### In Progress / Pending Verification

| Component | Current Status & Honest Limitations |
|---|---|
| Unified `lux-link` fragmentation (`src/lux/frag.{h,cpp}`) | **Host-tested (10/10 shared w/ `qos`); not yet wired into `src/Lux.cpp`.** Bearer-agnostic 6B LE header, 4 static reassembly slots, MTUs `20B`/`128B`/`240B`. Wired into `tests/run_tests.ps1` and passing in the 26/26 MSVC `/W4 /WX` suite. |
| Unified `lux-link` QoS engine (`src/lux/qos.{h,cpp}`) | **Host-tested (10/10 shared w/ `frag`); not yet wired into `src/Lux.cpp`.** `LUX_QOS_FIRE_FORGET`, `LUX_QOS_ACK_RETRY` (8-slot static table, 7B `'LA'` ACK payload), `LUX_QOS_STREAM`. Wired into `tests/run_tests.ps1` and passing in the 26/26 MSVC `/W4 /WX` suite. |
| LoRa SX1262 / SX127x concrete hardware driver | **Pending.** Only the callback-backed HAL (`lux_lora_radio_ops_t`) exists; without a concrete SPI radio driver registered, LoRa returns `LUX_ERR_NO_HARDWARE` (`-7`). |
| ESP32 Bluedroid BLE compile on Windows | **Known issue.** ESP32 Bluedroid Arduino compiles have exhibited hangs on Windows; Linux CI compile verification added in `.github/workflows/lux-ci.yml`. |
| GitHub Actions CI & automated package sync | **Newly added / unverified on GitHub.** `.github/workflows/lux-ci.yml` and `.github/workflows/sync-packages.yml` passed local PyYAML syntax parsing, but have **not** yet executed on GitHub Actions runners. |

### Planned / Not Yet Implemented

- **`lux-sec` AEAD encryption profile** — `src/lux/auth.{h,cpp}` authenticates payloads and headers in plaintext; it does **not** currently encrypt payloads for confidentiality. (ESP-NOW optionally supports 16-byte LMK CCMP link-layer encryption on unicast peers.)
- **CAN 2.0 / CAN-FD bearer** — documented in roadmap (`docs/GOALS.md`); no driver in `src/lux/transports/` yet.
- **Production `lux-bridge/` (Rust `luxd` + OTLP) and `lux-web/` (TypeScript/WASM)** — directories exist as placeholders; working prototypes live in `archive/research/host/` and `tools/mesh-dashboard/`.
- **Production `lux-emb/c/` and `lux-emb/rust/` standalone packages** — directories exist as placeholders; canonical embedded C/C++17 sources currently live in `src/`.

---

## Comparison: OpenTelemetry vs. `lux-telemetry` Profile

| | OpenTelemetry | Pyintel Lux (`lux-telemetry` profile) |
|---|---|---|
| Wire format | JSON / Protobuf (HTTP/gRPC) | 14-byte `LX` binary frame (+ 12-byte `MX` mesh envelope when routed) |
| MCU support | None natively | Zero-heap C/C++17 (`src/lux/`); Rust `no_std` planned |
| Runtime RAM | MBs | Static buffers only (ATmega328P serial telemetry example measured at 345 B dynamic RAM incl. `Serial` — see [`TASKS.md`](TASKS.md)) |
| Transport | HTTP / gRPC | Serial, ESP-NOW, Wi-Fi UDP, BLE 4.2 ADV, Nordic `NRF_RADIO`, LoRa HAL |
| Security | TLS at HTTP/gRPC layer | `lux-sec` PSK HMAC-SHA256 + 64-pkt anti-replay (AEAD planned) |
| Topology | Cloud-centric | Symmetric P2P mesh + gateway bridge |
| String handling | Runtime formatting | Compile-time 16-bit symbol IDs (`symbols.json`) |

---

## Repository Structure

```text
pyintel-lux/
├── spec/                    Architecture, wire format, and network topology specs
├── src/                     Canonical v0.2.0 Arduino / portable C & C++17 library
│   ├── Lux.{h,cpp}          Arduino C++ facade (`LuxClass`)
│   ├── Pyintel_Lux.h        Arduino library entry header
│   └── lux/                 Zero-heap portable core (`lux.c`, `mesh.cpp`, `auth.cpp`, `failover.cpp`, `transports/`)
├── lux-core/                Standalone `lux.h` / `lux.c` copy
├── lux-mesh/                Multi-driver mesh orchestrator wrapping `src/lux/mesh.h`
├── lux-emb/                 Submodules (`arduino/`, `platformio/`, pinned at v0.1.2 in git) + empty `c/`, `rust/` placeholders
├── lux-bridge/              Placeholder for future Rust `luxd` ingest proxy & OTLP bridge
├── lux-web/                 Placeholder for future `@pyintel/lux-web` TypeScript/WASM decoder
├── lux-client/              Desktop SDK directories
├── tools/                   `lux-dict-gen/`, `mesh-dashboard/`, capture & monitor scripts
├── examples/                18 Arduino example sketches (`01_BasicTrace` … `18_MeshESP32S3Node`)
├── tests/                   MSVC host unit tests (`run_tests.ps1`, `test_*.cpp`) & `hw_verify/` sketches
├── docs/                    Goals & roadmap notes
└── archive/                 Historical 5-phase research experiments & empirical lab data
```

---

## Historical Research & Empirical Benchmarks

The original 5-phase ESP32 telemetry benchmarks (archived under `archive/research/`) are preserved as historical evidence for the `lux-telemetry` profile:

- **[Research Overview & Results](archive/research/README.md)** — Complete 5-phase empirical hardware benchmarks.
- **[Phase 1 — UART Emit](archive/research/esp32/phase1-uart-emit/README.md)** — USB-Serial emission (100.0% PDR over 121 frames, 4 µs ESP32 clock delta).
- **[Phase 2 — UDP Stream over Wi-Fi](archive/research/esp32/phase2-udp-stream/README.md)** — Wireless UDP broadcast (90.3% PDR 56/62 delivered, 100% CRC pass on delivered frames, 0.00 ms batched intra-delay).
- **[Phase 3 — ESP-NOW P2P Mesh](archive/research/esp32/phase3-esp-now-mesh/README.md)** — Offline 2-board wireless mesh bridge (100.0% PDR over 59 frames, 4.06 ± 2.96 ms latency).
- **[Phase 4 — Host `luxd` Ingest Proxy](archive/research/host/luxd-ingest/README.md)** — Python prototype symbol de-tokenization & SQLite storage.
- **[Phase 5 — Web Dashboard](archive/research/host/web-dashboard/README.md)** — WebSocket bridge & in-browser `DataView` Chart.js rendering.

---

## License

| Asset | License |
|---|---|
| `spec/` — Protocol & wire specifications | CC0 1.0 (Public Domain) |
| `src/`, `lux-emb/` — MCU SDK | MIT |
| `lux-bridge/` — `luxd` ingest proxy | Apache 2.0 |
| `lux-client/`, `lux-web/` — SDKs | MIT |
| Documentation | CC-BY-4.0 |
