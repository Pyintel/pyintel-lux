# Pyintel Lux — Wire Frame Specification

**Version:** 0.2.0-draft  
**Status:** Draft — reflects actual `src/lux/` implementation at `master` @ `f62b86a`; not yet frozen  
**License:** CC0 1.0 (Public Domain)

> For the 3-layer stack architecture (`lux-link`, `lux-sec`, `lux-telemetry`), see [`spec/lux-comm-layer.md`](lux-comm-layer.md).  
> For routing, deduplication, and failover rules, see [`spec/network-topology.md`](network-topology.md).

---

## 1. Sync Magic Bytes

| Layer | Magic Bytes | ASCII | Source |
|---|---|---|---|
| Inner Lux Frame (`lux-telemetry` / base frame) | `0x4C 0x58` | `'L' 'X'` | `src/lux/lux.h` (`LUX_SYNC_0`, `LUX_SYNC_1`) |
| Mesh Envelope (`lux-link`) | `0x4D 0x58` | `'M' 'X'` | `src/lux/mesh.h` (`LUX_MESH_SYNC_0`, `LUX_MESH_SYNC_1`) |
| BLE 4.2 Legacy ADV Fragment PDU (`lux-link`) | `0x4C 0x42` | `'L' 'B'` | `src/lux/transports/transport_ble.h` (`LUX_BLE_FRAG_MAGIC_0/1`) |
| QoS ACK Payload (`lux-link`, newly added) | `0x4C 0x41` | `'L' 'A'` | `src/lux/qos.h` (`LUX_QOS_ACK_MAGIC_0/1`) |

All multi-byte integer fields are **little-endian**.

---

## 2. Inner Fixed Frame Header (`lux_frame_header_t`, 14 bytes)

Used standalone over byte streams (e.g., UART telemetry) and embedded directly after the 12-byte mesh envelope in multi-bearer mesh packets.

```text
Offset  Size   Field              Description
------  ----   -----------------  -------------------------------------------
0       2B     sync               0x4C 0x58 magic ('LX')
2       2B     seq_num            Monotonic sequence counter (LE uint16)
4       2B     symbol_id          Compile-time symbol/command ID (LE uint16)
6       4B     timestamp_us       Monotonic microsecond clock (LE uint32)
10      1B     payload_type       Enum lux_payload_type_t (0x00..0x07)
11      1B     payload_len        Number of payload bytes following header
12      2B     crc16              CRC-16/CCITT-FALSE (LE uint16) — see §7
--- header end ---
14+     N B    payload            Raw packed bytes (length from offset 11)
```

- Minimum standalone frame size: **14 bytes** (`LUX_HEADER_SIZE`, zero-payload event).
- Mesh payload bound: `LUX_MAX_PAYLOAD_SIZE = 128` bytes (`src/lux/transport.h`). Standalone `lux_emit_bytes()` takes `uint8_t len` (0–255), while `lux_mesh_parse_frame()` rejects `payload_len > 128` with `LUX_FRAME_ERR_PAYLOAD_TOO_LARGE`.

---

## 3. Mesh Frame Envelope (`lux_mesh_envelope_t`, 12 bytes)

Prepended to the 14-byte inner `LX` header in all `lux-link` multi-bearer mesh packets (`src/lux/mesh.h`).

```text
Offset  Size   Field              Description
------  ----   -----------------  -------------------------------------------
0       2B     sync               0x4D 0x58 magic ('MX')
2       4B     net_hash           IEEE 802.3 CRC-32 of Network UUID string (LE uint32)
6       2B     src_node           Originator 16-bit Node ID (LE uint16)
8       2B     dst_node           Target Node ID or 0xFFFF broadcast (LE uint16)
10      1B     hop_count          TTL / remaining hops (decremented on relay)
11      1B     flags              [7:4] = flags, [3:0] = lux_transport_id_t
--- envelope end ---
12      14B    inner              lux_frame_header_t ('LX' ...)
26+     N B    payload            Payload bytes (0..128 bytes)
```

- Minimum mesh packet size: `LUX_MESH_MIN_PACKET_SIZE = 26` bytes (`12 + 14`).
- Maximum mesh packet size: `LUX_MESH_MAX_PACKET_SIZE = 154` bytes (`12 + 14 + 128`).
- Reserved node IDs: `LUX_NODE_INVALID = 0x0000`, `LUX_NODE_BROADCAST = 0xFFFF`.
- Default hop limit: `LUX_DEFAULT_HOP_LIMIT = 4`.

> **Security note:** `net_hash` provides logical network filtering only — **not** cryptographic authentication. See §8 for `lux-sec` authentication wire payloads.

---

## 4. Symbol & Command IDs

Symbol IDs are 16-bit unsigned integers (`src/lux/lux.h`, `src/lux/auth.h`).

| Range | Purpose |
|---|---|
| `0x0000` | NULL / invalid |
| `0x0001–0x0009` | Core system, telemetry & border-control events |
| `0x000A–0x000D` | `lux-sec` authentication handshake symbols |
| `0x0010–0x00FF` | Reserved system control commands (`LUX_CMD_*`) |
| `0x0100–0xFFFE` | User-defined application symbols (e.g., via `lux-dict-gen`) |
| `0xFFFF` | Reserved |

### Built-in System & Auth Symbols

| Symbol ID | Name | Payload | Auth Gate (`lux_auth_authorize_symbol`) | Meaning |
|---|---|---|---|---|
| `0x0001` | `LUX_SYM_HEARTBEAT` | `u32` (uptime ms) | Authenticated | Periodic keepalive |
| `0x0002` | `LUX_SYM_RESET` | `u8` (reset cause) | Authenticated | Device reset event |
| `0x0003` | `LUX_SYM_OVERFLOW` | `u16` (dropped count) | Authenticated | Frame buffer overflow |
| `0x0004` | `LUX_SYM_TRANSPORT_SWITCH` | `u8` (transport ID) | Authenticated | Transport failover event |
| `0x0005` | `LUX_SYM_DEVICE_INFO` | `bytes` (caps) | Authenticated | Hardware capability report |
| `0x0006` | `LUX_SYM_PIN_REPORT` | `bytes` (pin, mode, val) | Authenticated | Hardware pin state report |
| `0x0007` | `LUX_SYM_BORDER_LOCK` | `u8` (flags / `0`=freeze) | **Privileged** (`UNAUTHORIZED_CMD` if unauth) | Freeze topology & reduce radio duty |
| `0x0008` | `LUX_SYM_BORDER_UNLOCK` | `u8` (`0x00`) | **Privileged** (`UNAUTHORIZED_CMD` if unauth) | Resume discovery across bearers |
| `0x0009` | `LUX_SYM_BORDER_KNOCK` | `u8` (capabilities) | Authenticated | Request temporary rendezvous window |
| `0x000A` | `LUX_SYM_AUTH_CHALLENGE` | 20B LE (`lux_auth_challenge_t`) | Allowed pre-auth | PSK handshake challenge |
| `0x000B` | `LUX_SYM_AUTH_RESPONSE` | 32B LE (`lux_auth_response_t`) | Allowed pre-auth | Signed PSK handshake response |
| `0x000C` | `LUX_SYM_AUTH_ACK` | none / status | Allowed pre-auth | Handshake accepted |
| `0x000D` | `LUX_SYM_AUTH_REJECT` | none / status | Allowed pre-auth | Handshake rejected *(guarded in `auth.h`)* |

### Reserved Control Commands (`src/lux/lux.h`)

| Symbol ID | Name | Auth Gate |
|---|---|---|
| `0x0010` | `LUX_CMD_PIN_MODE` | **Privileged** (`UNAUTHORIZED_CMD` if unauth) |
| `0x0011` | `LUX_CMD_PIN_WRITE` | **Privileged** (`UNAUTHORIZED_CMD` if unauth) |
| `0x0012` | `LUX_CMD_PIN_READ` | **Privileged** (`UNAUTHORIZED_CMD` if unauth) |
| `0x0020` | `LUX_CMD_ENTER_FLASH` | **Privileged** (`UNAUTHORIZED_CMD` if unauth) |
| `0x0030` | `LUX_CMD_RESET` | **Privileged** (`UNAUTHORIZED_CMD` if unauth) |

---

## 5. Payload Types (`lux_payload_type_t`)

| Code | Name | Size | C Type |
|---|---|---|---|
| `0x00` | `LUX_TYPE_NONE` | 0 | — |
| `0x01` | `LUX_TYPE_U8` | 1 | `uint8_t` |
| `0x02` | `LUX_TYPE_U16` | 2 | `uint16_t` |
| `0x03` | `LUX_TYPE_U32` | 4 | `uint32_t` |
| `0x04` | `LUX_TYPE_I32` | 4 | `int32_t` |
| `0x05` | `LUX_TYPE_F32` | 4 | `float` |
| `0x06` | `LUX_TYPE_BYTES` | N | raw byte array |
| `0x07` | `LUX_TYPE_STRREF` | 2 | symbol ID of string token |

---

## 6. Status Codes (`lux_status_t`, `src/lux/lux.h`)

| Code | Value | Meaning |
|---|---|---|
| `LUX_OK` | `0` | Success |
| `LUX_ERR_NULL` | `-1` | Invalid / null argument |
| `LUX_ERR_OVERFLOW` | `-2` | Buffer overflow |
| `LUX_ERR_TRANSPORT` | `-3` | Underlying transport failure |
| `LUX_ERR_CRC` | `-4` | CRC mismatch |
| `LUX_ERR_TRUNCATED` | `-5` | Incomplete frame |
| `LUX_ERR_UNAUTH` | `-6` | Peer not authenticated |
| `LUX_ERR_NO_HARDWARE` | `-7` | Required radio backend not attached or ready (e.g., LoRa HAL) |

---

## 7. CRC-16/CCITT-FALSE Integrity

Algorithm: **CRC-16/CCITT-FALSE** (polynomial `0x1021`, init `0xFFFF`, no reflection, no final XOR), implemented with a 256-entry LUT (`PROGMEM` on AVR) in `src/lux/lux.c`.

Coverage differs between standalone frames and mesh frames — implementations must handle both explicitly:

1. **Standalone `LX` frame (`src/lux/lux.c` `emit_frame()`):**
   - Covers inner header bytes `[0..11]` only. Stored at offset `[12..13]` (LE).
2. **Mesh `MX`+`LX` frame (`src/lux/mesh.cpp` `lux_mesh_compute_crc16()`):**
   - Covers **(a)** entire 12-byte mesh envelope `[0..11]`, **(b)** inner `LX` header bytes `[0..11]` (packet offsets `[12..23]`), and **(c)** entire payload `[0..payload_len-1]` (packet offsets `[26..26+payload_len-1]`).
   - Stored in `inner.crc16` at packet offsets `[24..25]` (LE).
   - When a relay node decrements `hop_count` (packet offset `10`), it **must** recompute the full-frame CRC-16 (`lux_mesh_prepare_relay()`).

Receivers detecting a CRC mismatch must discard the frame (`LUX_FRAME_ERR_CRC`).

---

## 8. `lux-sec` Authentication Wire Payloads (`src/lux/auth.{h,cpp}`)

All integers are encoded explicitly in little-endian via alignment-safe helpers (`write_le*` / `read_le*`).

### 8.1 Auth Challenge (`LUX_SYM_AUTH_CHALLENGE` = `0x000A`, 20 bytes)

```text
Offset  Size   Field              Type
------  ----   -----------------  -----------
0       4B     net_hash           LE uint32
4       2B     challenger_id      LE uint16
6       2B     target_id          LE uint16
8       4B     epoch              LE uint32
12      8B     nonce              LE uint64
```

### 8.2 Auth Response (`LUX_SYM_AUTH_RESPONSE` = `0x000B`, 32 bytes)

```text
Offset  Size   Field              Type
------  ----   -----------------  -----------
0       4B     net_hash           LE uint32
4       2B     responder_id       LE uint16
6       2B     challenger_id      LE uint16
8       4B     epoch              LE uint32
12      8B     challenge_nonce    LE uint64
20      4B     counter            LE uint32
24      8B     tag                Truncated HMAC-SHA256 (64-bit)
```

### 8.3 Domain-Separated HMAC-SHA256 Tag Inputs

Both tags use self-contained FIPS 180-4 SHA-256 / HMAC-SHA256 keyed with the PSK (`1..64` bytes), truncated to `LUX_AUTH_TAG_SIZE = 8` bytes, and compared in constant time (`lux_auth_ct_equal()`):

- **Challenge response tag:** `HMAC-SHA256(PSK, "LUX-AUTH-RESP" || net_hash_le32 || challenger_id_le16 || responder_id_le16 || epoch_le32 || challenge_nonce_le64 || counter_le32)[0..7]`
- **Packet authentication tag (`lux_auth_sign_packet` / `lux_auth_verify_packet`):** `HMAC-SHA256(PSK, "LUX-AUTH-PKT" || net_hash_le32 || src_node_le16 || dst_node_le16 || symbol_id_le16 || epoch_le32 || counter_le32 || payload_len_le32 || payload)[0..7]`

> Note: An encrypted AEAD wire envelope is **planned** as an optional `lux-sec` profile and is **not** defined or implemented in v0.2.0.

---

## 9. BLE 4.2 Legacy Advertising Fragmentation PDU (`src/lux/transports/transport_ble.h`)

To carry full `MX`+`LX` mesh frames (up to `LUX_BLE_MAX_FRAME_SIZE = 256` bytes) across BLE 4.2 Legacy Advertising packets (max **31 bytes**), `transport_ble` uses the following Manufacturer Specific Data (`AD type = 0xFF`, `Company ID = 0xFFFF`) layout:

```text
ADV PDU (max 31 bytes):
  [0..2]   3B  Flags AD structure
  [3..4]   2B  Manufacturer AD header (len, 0xFF)
  [5..6]   2B  Company ID (0xFF, 0xFF)
  [7..30]  <=24B Lux BLE Fragment PDU:
             [0..1]  Magic: 0x4C 0x42 ('L', 'B')
             [2]     msg_id (uint8)
             [3]     (frag_idx << 4) | frag_total   (max 15 fragments)
             [4]     total_len_lo (uint8)
             [5]     total_len_hi (uint8)
             [6..]   chunk payload (1..18 bytes, LUX_BLE_FRAG_MAX_CHUNK)
```

Reassembly uses 4 static slots (`LUX_BLE_REASSEMBLY_SLOTS`) with a `5000 ms` timeout (`LUX_BLE_REASSEMBLY_TIMEOUT_MS`) and a bitmask for out-of-order / duplicate idempotency.

## 10. Unified `lux-link` Fragmentation & QoS ACK Payloads *(Host-Tested — Not Yet Wired Into `src/Lux.cpp`)*

The following wire layouts match the portable headers `src/lux/frag.h` and `src/lux/qos.h` (verified in `tests/run_tests.ps1`: 26/26 MSVC `/W4 /WX` passing, 622 assertions; not yet wired into `src/Lux.cpp`).

### 10.1 Unified Fragment Header (`lux_frag_header_t`, 6 bytes LE, `src/lux/frag.h`)

```text
Offset  Size   Field      Type / Bounds
------  ----   ---------  -------------------------------------------
0       2B     msg_id     LE uint16 (scoped per sender)
2       1B     frag_idx   uint8 (0 .. frag_cnt - 1)
3       1B     frag_cnt   uint8 (1 .. LUX_FRAG_MAX_FRAGS = 32)
4       2B     data_len   LE uint16 (chunk payload bytes following)
6+      N B    chunk      Payload slice (total PDU <= bearer_mtu)
```

Reference MTUs (including the 6-byte header): `LUX_FRAG_MTU_ESPNOW = 240B` (`234B` chunk), `LUX_FRAG_MTU_NRF = 240B` (`234B` chunk), `LUX_FRAG_MTU_LORA = 128B` (`122B` chunk), `LUX_FRAG_MTU_BLE = 20B` (`14B` chunk). Max reassembled message: `LUX_FRAG_MAX_MSG_SIZE = 256B`. Static reassembly table: `4` slots (`LUX_FRAG_REASSEMBLY_SLOTS`), default timeout `5000 ms`.

### 10.2 QoS ACK Wire Payload (`lux_qos_ack_t`, 7 bytes LE, `src/lux/qos.h`)

```text
Offset  Size   Field         Type
------  ----   ------------  -------------------------------------------
0       2B     magic         0x4C 0x41 ('L', 'A')
2       2B     target_peer   LE uint16 (original sender acknowledged)
4       2B     seq_num       LE uint16 (sequence number acknowledged)
6       1B     status        uint8 (lux_qos_ack_status_t, 0 = OK)
```

---

## 11. Symbol Dictionary (`symbols.json` — `lux-telemetry` profile)

Generated by `tools/lux-dict-gen` from annotated C/Rust source for the optional `lux-telemetry` profile:

```json
{
  "version": "0.1.0",
  "generated_at": "<ISO8601>",
  "symbols": [
    {
      "id": 256,
      "name": "APP_MOTOR_OVERTEMP",
      "payload_type": "u32",
      "description": "Motor temperature exceeded threshold",
      "source_file": "src/motor.c",
      "source_line": 42
    }
  ]
}
```
