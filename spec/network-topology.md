# Pyintel Lux — Network Topology & Multi-Bearer Architecture Specification

**Version:** 0.2.0-draft  
**Status:** Draft — aligned with `src/lux/` at `master` @ `f62b86a`  
**License:** CC0 1.0 (Public Domain)

> **Core Philosophy:** Pure Peer-to-Peer (P2P) Sovereign Swarm — Zero Master/Slave Hierarchy, Authenticated Multi-Bearer Bridging, and Hysteresis-Backed Dynamic Failover.  
> For the 3-layer stack overview, see [`spec/lux-comm-layer.md`](lux-comm-layer.md). For wire layouts, see [`spec/wire-format.md`](wire-format.md).

---

## 1. Fundamental Principles

### Rule 1: No Master / Slave Hierarchy
- **Pure Symmetric Peer-to-Peer (P2P):** There are no masters, no slaves, no central brokers, and no single points of failure.
- Every node possesses a 16-bit Node ID (`0x0001–0xFFFE`), derived deterministically from platform hardware IDs in `lux_generate_node_id()` (ESP32 MAC, ESP8266 Chip ID, RP2040 unique board ID, SAMD serial, nRF `NRF_FICR->DEVICEADDR`, AVR EEPROM + entropy fallback).
- Any node can originate frames, receive events, send targeted commands, or act as a multi-hop relay.

### Rule 2: Logical Network Isolation (`net_hash`) vs. Cryptographic Trust (`lux-sec`)
- **Network Filtering (`lux-link`):** Each node hashes its Network UUID string (e.g., `"f47ac10b-58cc-4372-a567-0e02b2c3d479"`) using IEEE 802.3 CRC-32 (`net_hash`, `lux_crc32()`). Frames with a mismatched `net_hash` are dropped immediately in `lux_mesh_core_process_rx()`.
- **Authentication (`lux-sec`):** Matching `net_hash` is **NOT** authentication. In v0.2.0, peer trust is enforced by `src/lux/auth.{h,cpp}` using a PSK challenge-response HMAC-SHA256 handshake (`LUX_SYM_AUTH_CHALLENGE` / `LUX_SYM_AUTH_RESPONSE`), truncated 64-bit MAC tags, monotonic epochs, and a 64-packet sliding-window anti-replay filter.
- Data frames and privileged control commands (`LUX_SYM_BORDER_LOCK`, `LUX_SYM_BORDER_UNLOCK`, `LUX_CMD_*`) are gated by `lux_auth_authorize_symbol()` and rejected if the sender lacks an active authenticated session.

### Rule 3: Protocol-Agnostic Multi-Bearer Mesh Bridging
- Nodes do **not** need to share a single physical radio technology.
- Multi-radio nodes dynamically forward validated `MX`+`LX` frames across heterogeneous bearers:

```text
┌────────────────────────┐                               ┌────────────────────────┐
│     BBC micro:bit      │                               │       ESP32 Node       │
│  (nRF51 1Mbps Ch 37)   │                               │  (ESP-NOW / Wi-Fi UDP) │
└───────────┬────────────┘                               └───────────┬────────────┘
            │                                                        │
            │ (Nordic RF / BLE)                                      │ (ESP-NOW / UDP / BLE)
            ▼                                                        ▼
┌─────────────────────────────────────────────────────────────────────────────────┐
│                       PYINTEL LUX UNIFIED MESH FABRIC                           │
│          (Filtered by net_hash · Authenticated by lux-sec PSK HMAC)             │
└─────────────────────────────────────────────────────────────────────────────────┘
            ▲                                                        ▲
            │ (nRF52 2Mbps / BLE ADV)                                │ (Serial / UDP / LoRa*)
            │                                                        │
┌───────────┴────────────┐                               ┌───────────┴────────────┐
│     Adafruit CLUE      │                               │   PC / Gateway / Field │
│     (nRF52840 / BLE)   │                               │  (USB Serial / UDP)    │
└────────────────────────┘                               └────────────────────────┘
  * LoRa HAL (`transport_lora.{h,cpp}`) requires an attached SPI radio backend.
```

---

## 2. Canonical Multi-Hop Relay Pipeline (`src/lux/mesh.cpp`)

Every received frame passes through `lux_mesh_core_process_rx()` in exact order:

1. **Bounds-checked parse & full-frame CRC-16:** `lux_mesh_parse_frame()` verifies buffer length (`>= 26` bytes), `MX` and `LX` sync magic, `payload_len <= 128`, total length `>= 26 + payload_len`, and full-frame CRC-16/CCITT-FALSE over envelope `[0..11]` + inner header `[0..11]` + payload.
2. **Network Hash Match:** Drops frame if `env.net_hash != core->net_hash`.
3. **Loop Prevention:** Drops frame if `env.src_node == core->node_id`.
4. **Deduplication:** A 32-entry circular cache (`LUX_DEDUP_CACHE_SIZE = 32`) checks `(origin_id, seq_num)` against `LUX_DEDUP_WINDOW_MS = 5000` (5 seconds). Duplicates are dropped; unseen entries are recorded.
5. **Local Dispatch:** If `dst_node == core->node_id` or `dst_node == 0xFFFF` (`LUX_NODE_BROADCAST`), sets `LUX_INGEST_LOCAL`. Upper layer applies `lux-sec` authorization before invoking application handlers.
6. **Relay (Flood):** If `core->relay_enabled && dst_node != core->node_id && hop_count > 0`, `lux_mesh_prepare_relay()` decrements `hop_count` by 1, recomputes the full-frame CRC-16 in place, and sets `LUX_INGEST_RELAY`.

---

## 3. Dynamic Bearer Failover (`src/lux/failover.{h,cpp}`)

The Connection Manager selects the best bearer **per peer** using static tables (`LUX_FAILOVER_MAX_PEERS = 16`), deterministic injected timestamps (`now_ms`), and hysteresis debounce to prevent route flapping:

| Tier | Bearer (`lux_bearer_t`) | Transport ID (`lux_transport_id_t`) | Failover Condition | Default Timeout |
|---|---|---|---|---|
| **Tier 1** | `LUX_BEARER_ESPNOW` (`1`) | `LUX_TRANSPORT_ESPNOW` (`1`) | Preferred proximity bearer; demotes if timeout or `RSSI < -82 dBm` | `3000 ms` |
| **Tier 2** | `LUX_BEARER_WIFI_UDP` (`2`) | `LUX_TRANSPORT_WIFI_UDP` (`2`) | Active LAN fallback; demotes on timeout or local unavailability | `6000 ms` |
| **Tier 3** | `LUX_BEARER_LORA` (`3`) | `LUX_TRANSPORT_LORA` (`4`) | Off-grid fallback when Tiers 1 & 2 are unavailable and LoRa hardware backend is ready | `30000 ms` |

### Hysteresis Promotion Rules
- Returning from Tier 2 → Tier 1 (ESP-NOW) requires sustained healthy heartbeats with `RSSI >= -72 dBm` (`10 dB` hysteresis gap above the `-82 dBm` demotion threshold).
- Default debounce requirements: `promote_debounce_ms = 3000 ms` **and** `promote_min_heartbeats = 3`.
- Verified in host unit test `failover_espnow_timeout_and_hysteresis_promotion_no_flapping` (`tests/test_failover_lora.cpp`).

### Honest LoRa Hardware Fallback
- `LUX_BEARER_LORA` is only selected when both the peer advertises `LUX_BEARER_MASK_LORA` and `lora_local_available` is `true` (backed by a registered `lux_lora_radio_ops_t` driver).
- Without hardware attached, `lux_transport_lora` reports `init() == false`, `is_available() == false`, and `send()`/`broadcast()`/`receive()` return `LUX_ERR_NO_HARDWARE` (`-7`). A concrete SX1262/SX127x SPI driver is still pending.

---

## 4. Transport Bearers & Cross-Silicon Intersection

| Transport (`transport.h`) | ID | Silicon / Scope | Implementation Notes | Status |
|---|---|---|---|---|
| `LUX_TRANSPORT_SERIAL` | `0` | All MCUs / USB-CDC | Arduino `Stream` framing driver | Active |
| `LUX_TRANSPORT_ESPNOW` | `1` | ESP32 / ESP8266 | Real `rx_ctrl` per-packet RSSI, static 16-peer table, optional 16B LMK CCMP encryption, initial RSSI `-127` (unknown) | Active |
| `LUX_TRANSPORT_WIFI_UDP` | `2` | ESP32 / ESP8266 / Pico W | Port `4210`, max `256B` pkt, static 16-peer IPv4 cache | Active |
| `LUX_TRANSPORT_BLE` | `3` | ESP32 / nRF52 | Connectionless BLE 4.2 Legacy ADV (`LB` frag, 31B ADV PDU, 256B max frame, 4 reassembly slots, 8-deep atomic RX ring) | Host-tested; ESP32 Bluedroid compile hangs on Windows |
| `LUX_TRANSPORT_LORA` | `4` | External SPI radio | Zero-heap HAL (`lux_lora_radio_ops_t`), max `128B` pkt, US915 SF9/BW125k default | HAL host-tested; concrete SX1262 driver pending |
| `LUX_TRANSPORT_NRF_RADIO` | `5` | nRF51 / nRF52 | nRF52: 2 Mbps proprietary @ 2468 MHz (`FREQUENCY=68`, +8 dBm, up to `240B` intact frames). nRF51: 1 Mbps Ch 37 compat mode | Implemented; `15_MeshClueNode` compiles for `cluenrf52840` |

### Cross-Vendor Silicon Reality
- Nordic chips (micro:bit / CLUE) lack Wi-Fi silicon (cannot receive ESP-NOW).
- ESP32 chips lack Nordic ShockBurst silicon (cannot receive proprietary `NRF_RADIO`).
- **BLE 2402 MHz (Channel 37)** is the common physical radio shared across ESP32 and Nordic nRF52/nRF51. On ESP32, Wi-Fi/ESP-NOW and BLE share a single 2.4 GHz antenna, requiring time-sliced coexistence scanning to avoid starving ESP-NOW RX (see [`SESSION_SUMMARY.md`](../SESSION_SUMMARY.md)).

> **Unified Note:** `lux-mesh/README.md` contains an older transport ID table (`LUX_BEARER_NRF_RADIO=1`, etc.) and states a `5 ms` dedup window. The canonical implementation in `src/lux/transport.h`, `src/lux/failover.h`, and `src/lux/mesh.h` (`5000 ms` dedup window) is authoritative.

---

## 5. Topology Border Lock & Auto-Healing

- **`initBorder()` / `LUX_SYM_BORDER_LOCK` (`0x0007`):** Broadcasts a topology freeze signal so nodes can power down unused radios for battery savings.
- **`unlockBorder()` / `LUX_SYM_BORDER_UNLOCK` (`0x0008`):** Resumes promiscuous discovery across active bearers.
- **`knock()` / `LUX_SYM_BORDER_KNOCK` (`0x0009`):** Requests a temporary rendezvous window (`LUX_KNOCK_WINDOW_MS = 6000 ms` in `lux-mesh/include/lux_mesh.h`).
- **Auto-Healing:** When enabled, re-opens discovery if no peer traffic is heard within `LUX_AUTO_HEAL_TIMEOUT_MS = 8000 ms`.
- **Security Gate:** Both `LUX_SYM_BORDER_LOCK` and `LUX_SYM_BORDER_UNLOCK` are privileged symbols in `lux-sec` and are rejected with `LUX_AUTH_ERR_UNAUTHORIZED_CMD` when received from an unauthenticated peer.
