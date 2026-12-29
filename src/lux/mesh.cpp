/**
 * Pyintel Lux — Canonical Zero-Heap Mesh Engine Implementation
 *
 * Portable C/C++17 implementation of full-frame CRC-16 integrity,
 * bounds-checked wire frame packing/parsing, multi-hop deduplication,
 * TTL/loop enforcement, CRC-32 UUID hashing, and Node ID derivation.
 */

#include "mesh.h"
#include <string.h>

#if defined(ESP32)
  #include <esp_system.h>
  #include <esp_mac.h>
#elif defined(ESP8266)
  #include <ESP8266WiFi.h>
#elif defined(ARDUINO_ARCH_RP2040)
  #include <pico/unique_id.h>
#elif defined(ARDUINO_ARCH_SAMD)
  #include <sam.h>
#elif defined(__AVR__) || defined(ARDUINO_ARCH_AVR)
  #include <Arduino.h>
  #include <avr/eeprom.h>
#elif defined(NRF52_SERIES) || defined(ARDUINO_ARCH_NRF52) || defined(ARDUINO_NRF52_ADAFRUIT) || defined(NRF51) || defined(ARDUINO_ARCH_NRF51)
  #include <Arduino.h>
#endif

/* ── Wire Offsets ─────────────────────────────────────────────────── */
#define LUX_INNER_PAYLOAD_LEN_OFFSET (LUX_MESH_HEADER_SIZE + 11)
#define LUX_INNER_CRC_OFFSET         (LUX_MESH_HEADER_SIZE + 12)
#define LUX_PAYLOAD_OFFSET           (LUX_MESH_HEADER_SIZE + LUX_HEADER_SIZE)

/* ── Full-Frame CRC-16/CCITT-FALSE ────────────────────────────────── */
uint16_t lux_mesh_compute_crc16(const uint8_t *frame, size_t frame_len) {
    if (!frame || frame_len < LUX_MESH_MIN_PACKET_SIZE) {
        return 0;
    }
    uint8_t payload_len = frame[LUX_INNER_PAYLOAD_LEN_OFFSET];
    if (payload_len > LUX_MAX_PAYLOAD_SIZE) {
        return 0;
    }
    size_t expected_len = (size_t)LUX_PAYLOAD_OFFSET + (size_t)payload_len;
    if (frame_len < expected_len) {
        return 0;
    }

    uint16_t crc = 0xFFFF;
    /* 1. Cover entire 12-byte mesh envelope */
    crc = lux_crc16_update(crc, frame, LUX_MESH_HEADER_SIZE);
    /* 2. Cover inner Lux header bytes [0..11] (all fields prior to crc16) */
    crc = lux_crc16_update(crc, frame + LUX_MESH_HEADER_SIZE, 12);
    /* 3. Cover entire payload */
    if (payload_len > 0) {
        crc = lux_crc16_update(crc, frame + LUX_PAYLOAD_OFFSET, payload_len);
    }
    return crc;
}

/* ── Bounds-Checked Frame Packing ─────────────────────────────────── */
size_t lux_mesh_pack_frame(uint8_t *out_buf, size_t out_cap,
                           uint32_t net_hash,
                           uint16_t src_node, uint16_t dst_node,
                           uint8_t hop_count, uint8_t flags,
                           uint16_t seq_num, uint16_t symbol_id,
                           uint32_t timestamp_us, uint8_t payload_type,
                           const uint8_t *payload, uint8_t payload_len) {
    if (!out_buf) return 0;
    if (payload_len > LUX_MAX_PAYLOAD_SIZE) return 0;
    if (payload_len > 0 && !payload) return 0;

    size_t total_len = (size_t)LUX_PAYLOAD_OFFSET + (size_t)payload_len;
    if (out_cap < total_len) return 0;

    lux_mesh_envelope_t env;
    env.sync[0]   = LUX_MESH_SYNC_0;
    env.sync[1]   = LUX_MESH_SYNC_1;
    env.net_hash  = net_hash;
    env.src_node  = src_node;
    env.dst_node  = dst_node;
    env.hop_count = hop_count;
    env.flags     = flags;

    lux_frame_header_t inner;
    inner.sync[0]      = LUX_SYNC_0;
    inner.sync[1]      = LUX_SYNC_1;
    inner.seq_num      = seq_num;
    inner.symbol_id    = symbol_id;
    inner.timestamp_us = timestamp_us;
    inner.payload_type = payload_type;
    inner.payload_len  = payload_len;
    inner.crc16        = 0;

    memcpy(out_buf, &env, sizeof(env));
    memcpy(out_buf + LUX_MESH_HEADER_SIZE, &inner, sizeof(inner));
    if (payload_len > 0) {
        memcpy(out_buf + LUX_PAYLOAD_OFFSET, payload, payload_len);
    }

    uint16_t crc = lux_mesh_compute_crc16(out_buf, total_len);
    out_buf[LUX_INNER_CRC_OFFSET]     = (uint8_t)(crc & 0xFF);
    out_buf[LUX_INNER_CRC_OFFSET + 1] = (uint8_t)((crc >> 8) & 0xFF);

    return total_len;
}

/* ── Bounds-Checked Frame Parsing & Full-Frame CRC Verification ───── */
lux_mesh_frame_status_t lux_mesh_parse_frame(const uint8_t *buf, size_t buf_len,
                                             lux_mesh_parsed_frame_t *out_frame) {
    if (!buf || !out_frame) {
        return LUX_FRAME_ERR_NULL;
    }

    /* Validate minimum header size before reading any header bytes */
    if (buf_len < LUX_MESH_MIN_PACKET_SIZE) {
        return LUX_FRAME_ERR_TOO_SHORT;
    }

    /* Validate mesh and inner sync bytes */
    if (buf[0] != LUX_MESH_SYNC_0 || buf[1] != LUX_MESH_SYNC_1) {
        return LUX_FRAME_ERR_SYNC;
    }
    if (buf[LUX_MESH_HEADER_SIZE] != LUX_SYNC_0 || buf[LUX_MESH_HEADER_SIZE + 1] != LUX_SYNC_1) {
        return LUX_FRAME_ERR_SYNC;
    }

    /* Validate payload_len and total buffer length BEFORE copying/reading payload */
    uint8_t payload_len = buf[LUX_INNER_PAYLOAD_LEN_OFFSET];
    if (payload_len > LUX_MAX_PAYLOAD_SIZE) {
        return LUX_FRAME_ERR_PAYLOAD_TOO_LARGE;
    }

    size_t total_len = (size_t)LUX_PAYLOAD_OFFSET + (size_t)payload_len;
    if (buf_len < total_len) {
        return LUX_FRAME_ERR_TRUNCATED;
    }

    lux_mesh_envelope_t env;
    lux_frame_header_t inner;
    memcpy(&env, buf, sizeof(env));
    memcpy(&inner, buf + LUX_MESH_HEADER_SIZE, sizeof(inner));

    uint16_t computed_crc = lux_mesh_compute_crc16(buf, total_len);
    if (computed_crc != inner.crc16) {
        return LUX_FRAME_ERR_CRC;
    }

    out_frame->env         = env;
    out_frame->inner       = inner;
    out_frame->payload     = (payload_len > 0) ? (buf + LUX_PAYLOAD_OFFSET) : NULL;
    out_frame->payload_len = payload_len;
    out_frame->total_len   = total_len;
    return LUX_FRAME_OK;
}

/* ── Relay Hop Decrement & Full-Frame CRC Update ──────────────────── */
bool lux_mesh_prepare_relay(uint8_t *frame_buf, size_t frame_len) {
    if (!frame_buf || frame_len < LUX_MESH_MIN_PACKET_SIZE) {
        return false;
    }
    if (frame_buf[0] != LUX_MESH_SYNC_0 || frame_buf[1] != LUX_MESH_SYNC_1) {
        return false;
    }
    uint8_t payload_len = frame_buf[LUX_INNER_PAYLOAD_LEN_OFFSET];
    if (payload_len > LUX_MAX_PAYLOAD_SIZE) {
        return false;
    }
    size_t total_len = (size_t)LUX_PAYLOAD_OFFSET + (size_t)payload_len;
    if (frame_len < total_len) {
        return false;
    }

    /* hop_count lives at offset 10 of lux_mesh_envelope_t */
    uint8_t hop = frame_buf[10];
    if (hop == 0) {
        return false;
    }
    frame_buf[10] = (uint8_t)(hop - 1);

    uint16_t new_crc = lux_mesh_compute_crc16(frame_buf, total_len);
    frame_buf[LUX_INNER_CRC_OFFSET]     = (uint8_t)(new_crc & 0xFF);
    frame_buf[LUX_INNER_CRC_OFFSET + 1] = (uint8_t)((new_crc >> 8) & 0xFF);
    return true;
}

/* ── Zero-Heap Deduplication Ring Cache ───────────────────────────── */
void lux_dedup_init(lux_dedup_cache_t *cache) {
    if (!cache) return;
    memset(cache, 0, sizeof(*cache));
}

bool lux_dedup_check_and_record(lux_dedup_cache_t *cache,
                                uint16_t origin_id, uint16_t seq_num,
                                uint32_t now_ms) {
    if (!cache) return false;

    for (uint8_t i = 0; i < LUX_DEDUP_CACHE_SIZE; i++) {
        if (cache->entries[i].valid &&
            cache->entries[i].origin_id == origin_id &&
            cache->entries[i].seq_num == seq_num) {
            if ((uint32_t)(now_ms - cache->entries[i].timestamp_ms) < LUX_DEDUP_WINDOW_MS) {
                return true;
            }
            /* Expired entry: refresh timestamp and treat as new */
            cache->entries[i].timestamp_ms = now_ms;
            return false;
        }
    }

    uint8_t idx = cache->head;
    cache->entries[idx].origin_id    = origin_id;
    cache->entries[idx].seq_num      = seq_num;
    cache->entries[idx].timestamp_ms = now_ms;
    cache->entries[idx].valid        = true;
    cache->head = (uint8_t)((idx + 1) % LUX_DEDUP_CACHE_SIZE);
    return false;
}

/* ── Canonical Multi-Hop Mesh Core ────────────────────────────────── */
void lux_mesh_core_init(lux_mesh_core_t *core, uint32_t net_hash, uint16_t node_id) {
    if (!core) return;
    memset(core, 0, sizeof(*core));
    core->net_hash      = net_hash;
    core->node_id       = node_id;
    core->seq_counter   = 0;
    core->relay_enabled = true;
    lux_dedup_init(&core->dedup);
}

void lux_mesh_core_set_relay(lux_mesh_core_t *core, bool enable) {
    if (core) core->relay_enabled = enable;
}

uint8_t lux_mesh_core_process_rx(lux_mesh_core_t *core,
                                 uint8_t *frame_buf, size_t frame_len,
                                 uint32_t now_ms,
                                 lux_mesh_parsed_frame_t *out_parsed,
                                 lux_mesh_frame_status_t *out_status) {
    if (!core || !frame_buf) {
        if (out_status) *out_status = LUX_FRAME_ERR_NULL;
        return LUX_INGEST_DROP;
    }

    lux_mesh_parsed_frame_t parsed;
    lux_mesh_frame_status_t st = lux_mesh_parse_frame(frame_buf, frame_len, &parsed);
    if (out_status) *out_status = st;
    if (st != LUX_FRAME_OK) {
        return LUX_INGEST_DROP;
    }

    /* Network hash filter */
    if (parsed.env.net_hash != core->net_hash) {
        return LUX_INGEST_DROP;
    }

    /* Loop prevention: drop packets originated by ourselves */
    if (parsed.env.src_node == core->node_id) {
        return LUX_INGEST_DROP;
    }

    /* Multi-hop deduplication by (origin_id, seq_num) */
    if (lux_dedup_check_and_record(&core->dedup, parsed.env.src_node, parsed.inner.seq_num, now_ms)) {
        return LUX_INGEST_DROP;
    }

    if (out_parsed) {
        *out_parsed = parsed;
    }

    uint8_t action = LUX_INGEST_DROP;
    if (parsed.env.dst_node == core->node_id || parsed.env.dst_node == LUX_NODE_BROADCAST) {
        action |= (uint8_t)LUX_INGEST_LOCAL;
    }

    /* Multi-hop relay if not solely for us and TTL > 0 */
    if (core->relay_enabled &&
        parsed.env.dst_node != core->node_id &&
        parsed.env.hop_count > 0) {
        if (lux_mesh_prepare_relay(frame_buf, parsed.total_len)) {
            action |= (uint8_t)LUX_INGEST_RELAY;
        }
    }

    return action;
}

/* ── Standard IEEE 802.3 CRC-32 ───────────────────────────────────── */
uint32_t lux_crc32(const char *str) {
    if (!str) return 0;
    uint32_t crc = 0xFFFFFFFFUL;
    while (*str) {
        uint8_t byte = (uint8_t)*str++;
        crc ^= byte;
        for (uint8_t i = 0; i < 8; i++) {
            uint32_t mask = (crc & 1U) ? 0xFFFFFFFFUL : 0x00000000UL;
            crc = (crc >> 1) ^ (0xEDB88320UL & mask);
        }
    }
    return ~crc;
}

/* ── CRC-16 helper for node ID generation ─────────────────────────── */
#if defined(ESP32) || defined(ESP8266) || defined(ARDUINO_ARCH_RP2040) || defined(ARDUINO_ARCH_SAMD) || defined(NRF52_SERIES) || defined(ARDUINO_ARCH_NRF52) || defined(ARDUINO_NRF52_ADAFRUIT) || defined(NRF51) || defined(ARDUINO_ARCH_NRF51)
static uint16_t calc_id_crc16(const uint8_t *data, size_t len) {
    uint16_t crc = lux_crc16(data, len);
    /* Reserve 0x0000 and 0xFFFF */
    if (crc == 0x0000) crc = 0x0001;
    if (crc == 0xFFFF) crc = 0xFFFE;
    return crc;
}
#endif

/* ── Platform-Specific Deterministic Node ID Derivation ───────────── */
uint16_t lux_generate_node_id(void) {
#if defined(ESP32)
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    return calc_id_crc16(mac, 6);

#elif defined(ESP8266)
    uint32_t chip_id = ESP.getChipId();
    uint8_t raw[4] = {
        (uint8_t)(chip_id & 0xFF),
        (uint8_t)((chip_id >> 8) & 0xFF),
        (uint8_t)((chip_id >> 16) & 0xFF),
        (uint8_t)((chip_id >> 24) & 0xFF)
    };
    return calc_id_crc16(raw, 4);

#elif defined(ARDUINO_ARCH_RP2040)
    pico_unique_board_id_t board_id;
    pico_get_unique_board_id(&board_id);
    return calc_id_crc16((const uint8_t *)board_id.id, PICO_UNIQUE_BOARD_ID_SIZE_BYTES);

#elif defined(ARDUINO_ARCH_SAMD)
    uint32_t serial[4];
    serial[0] = *(const uint32_t *)0x0080A00C;
    serial[1] = *(const uint32_t *)0x0080A040;
    serial[2] = *(const uint32_t *)0x0080A044;
    serial[3] = *(const uint32_t *)0x0080A048;
    return calc_id_crc16((const uint8_t *)serial, 16);

#elif defined(__AVR__) || defined(ARDUINO_ARCH_AVR)
    uint16_t eeprom_id = eeprom_read_word((uint16_t *)0);
    if (eeprom_id != 0x0000 && eeprom_id != 0xFFFF) {
        return eeprom_id;
    }
    uint16_t noise = (uint16_t)(analogRead(A0) ^ (analogRead(A1) << 6) ^ (micros() & 0xFFFF));
    if (noise == 0x0000 || noise == 0xFFFF) noise = 0x0042;
    eeprom_write_word((uint16_t *)0, noise);
    return noise;

#elif defined(NRF52_SERIES) || defined(ARDUINO_ARCH_NRF52) || defined(ARDUINO_NRF52_ADAFRUIT) || defined(NRF51) || defined(ARDUINO_ARCH_NRF51)
    uint32_t dev_addr[2];
    dev_addr[0] = NRF_FICR->DEVICEADDR[0];
    dev_addr[1] = NRF_FICR->DEVICEADDR[1];
    return calc_id_crc16((const uint8_t *)dev_addr, 8);

#else
    return 0x0042; /* Generic host fallback */
#endif
}
