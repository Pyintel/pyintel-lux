/**
 * Pyintel Lux - Universal BLE GAP Broadcast & Fragmentation Transport
 * Enables zero-heap cross-vendor mesh communication between ESP32/ESP32-S3
 * and Nordic nRF52 without truncating mesh payloads.
 */

#include "transport_ble.h"
#include <string.h>

#define LUX_BLE_RX_QUEUE_MASK   (LUX_BLE_RX_QUEUE_SIZE - 1u)
#define LUX_BLE_AD_TYPE_FLAGS   0x01u
#define LUX_BLE_AD_TYPE_MFG     0xFFu
#define LUX_BLE_AD_FLAGS_LE_GEN 0x06u

#if defined(ESP32)
#include <sdkconfig.h>
#include <Arduino.h>
#if !defined(LUX_ESP32_USE_BLUEDROID) && defined(__has_include)
  #if __has_include(<NimBLEDevice.h>)
    #define LUX_ESP32_USE_NIMBLE_ARDUINO 1
  #endif
#endif
#if defined(LUX_ESP32_USE_NIMBLE_ARDUINO)
#include <NimBLEDevice.h>
#include <NimBLEScan.h>
#include <NimBLEAdvertising.h>
#include <NimBLEAdvertisementData.h>
#include <NimBLEAdvertisedDevice.h>
#elif defined(CONFIG_BLUEDROID_ENABLED)
#include <esp_gap_ble_api.h>
#include <BLEDevice.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>
#elif defined(CONFIG_NIMBLE_ENABLED)
#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <BLEDevice.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>
#endif
static portMUX_TYPE s_ble_mux = portMUX_INITIALIZER_UNLOCKED;
#endif

/* =========================================================================
   0. PORTABLE ZERO-HEAP FRAGMENTATION, REASSEMBLY & RX QUEUE ENGINE
      (Compiled on all platforms including host C++ unit tests)
   ========================================================================= */

uint8_t lux_ble_frag_count(size_t frame_len) {
    if (frame_len == 0u || frame_len > LUX_BLE_MAX_FRAME_SIZE) {
        return 0u;
    }
    size_t count = (frame_len + LUX_BLE_FRAG_MAX_CHUNK - 1u) / LUX_BLE_FRAG_MAX_CHUNK;
    if (count == 0u || count > LUX_BLE_MAX_FRAGS) {
        return 0u;
    }
    return (uint8_t)count;
}

size_t lux_ble_encode_fragment(const uint8_t *frame, size_t frame_len,
                               uint8_t msg_id, uint8_t frag_idx,
                               uint8_t *out_pdu, size_t out_cap) {
    if (!frame || !out_pdu) {
        return 0u;
    }
    uint8_t frag_total = lux_ble_frag_count(frame_len);
    if (frag_total == 0u || frag_idx >= frag_total) {
        return 0u;
    }

    size_t offset = (size_t)frag_idx * LUX_BLE_FRAG_MAX_CHUNK;
    if (offset >= frame_len) {
        return 0u;
    }

    size_t remaining = frame_len - offset;
    size_t chunk_len = (remaining > LUX_BLE_FRAG_MAX_CHUNK) ? LUX_BLE_FRAG_MAX_CHUNK : remaining;
    size_t pdu_len = LUX_BLE_FRAG_HEADER_SIZE + chunk_len;
    if (pdu_len > out_cap || pdu_len > LUX_BLE_FRAG_MAX_PDU) {
        return 0u;
    }

    out_pdu[0] = LUX_BLE_FRAG_MAGIC_0;
    out_pdu[1] = LUX_BLE_FRAG_MAGIC_1;
    out_pdu[2] = msg_id;
    out_pdu[3] = (uint8_t)(((frag_idx & 0x0Fu) << 4) | (frag_total & 0x0Fu));
    out_pdu[4] = (uint8_t)(frame_len & 0xFFu);
    out_pdu[5] = (uint8_t)((frame_len >> 8) & 0xFFu);
    memcpy(out_pdu + LUX_BLE_FRAG_HEADER_SIZE, frame + offset, chunk_len);
    return pdu_len;
}

size_t lux_ble_build_adv_packet(const uint8_t *frag_pdu, size_t frag_len,
                                uint8_t *out_adv, size_t out_cap) {
    if (!frag_pdu || !out_adv) {
        return 0u;
    }
    if (frag_len <= LUX_BLE_FRAG_HEADER_SIZE || frag_len > LUX_BLE_FRAG_MAX_PDU) {
        return 0u;
    }

    /* 3B Flags AD + 2B Mfg AD Header + 2B Company ID + frag_len */
    size_t total_len = 3u + 2u + 2u + frag_len;
    if (total_len > LUX_BLE_ADV_MAX_LEN || total_len > out_cap) {
        return 0u;
    }

    out_adv[0] = 2u;                      /* Flags AD length */
    out_adv[1] = LUX_BLE_AD_TYPE_FLAGS;
    out_adv[2] = LUX_BLE_AD_FLAGS_LE_GEN;

    out_adv[3] = (uint8_t)(1u + 2u + frag_len); /* AD type + CID + frag_pdu */
    out_adv[4] = LUX_BLE_AD_TYPE_MFG;
    out_adv[5] = LUX_BLE_COMPANY_ID_0;
    out_adv[6] = LUX_BLE_COMPANY_ID_1;
    memcpy(out_adv + 7u, frag_pdu, frag_len);
    return total_len;
}

size_t lux_ble_extract_adv_fragment(const uint8_t *adv_payload, size_t adv_len,
                                    const uint8_t **out_frag_ptr) {
    if (!adv_payload || !out_frag_ptr || adv_len == 0u) {
        return 0u;
    }
    *out_frag_ptr = nullptr;

    size_t pos = 0u;
    while (pos < adv_len) {
        uint8_t ad_len = adv_payload[pos];
        if (ad_len == 0u) {
            break; /* Standard BLE zero-padding terminator */
        }
        if ((size_t)ad_len > adv_len - pos - 1u) {
            break; /* Truncated / malformed AD LTV structure */
        }

        uint8_t ad_type = adv_payload[pos + 1u];
        if (ad_type == LUX_BLE_AD_TYPE_MFG && ad_len >= (1u + 2u + LUX_BLE_FRAG_HEADER_SIZE + 1u)) {
            const uint8_t *mfg = adv_payload + pos + 2u;
            size_t mfg_len = (size_t)ad_len - 1u;
            if (mfg[0] == LUX_BLE_COMPANY_ID_0 && mfg[1] == LUX_BLE_COMPANY_ID_1) {
                const uint8_t *frag = mfg + 2u;
                size_t frag_len = mfg_len - 2u;
                if (frag_len <= LUX_BLE_FRAG_MAX_PDU &&
                    frag[0] == LUX_BLE_FRAG_MAGIC_0 &&
                    frag[1] == LUX_BLE_FRAG_MAGIC_1) {
                    *out_frag_ptr = frag;
                    return frag_len;
                }
            }
        }
        pos += 1u + (size_t)ad_len;
    }
    return 0u;
}

void lux_ble_reassembler_init(lux_ble_reassembler_t *ctx) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
}

lux_ble_reasm_status_t lux_ble_reassembler_feed(lux_ble_reassembler_t *ctx,
                                                uint16_t sender_tag,
                                                const uint8_t *frag_pdu,
                                                size_t frag_len,
                                                uint32_t now_ms,
                                                uint8_t *out_frame,
                                                size_t out_cap,
                                                size_t *out_len) {
    if (!ctx || !frag_pdu || !out_frame || !out_len) {
        return LUX_BLE_REASM_INVALID;
    }
    *out_len = 0u;

    /* 1. Strict fragment PDU bounds and header validation */
    if (frag_len <= LUX_BLE_FRAG_HEADER_SIZE || frag_len > LUX_BLE_FRAG_MAX_PDU) {
        return LUX_BLE_REASM_INVALID;
    }
    if (frag_pdu[0] != LUX_BLE_FRAG_MAGIC_0 || frag_pdu[1] != LUX_BLE_FRAG_MAGIC_1) {
        return LUX_BLE_REASM_INVALID;
    }

    uint8_t msg_id     = frag_pdu[2];
    uint8_t frag_idx   = (uint8_t)((frag_pdu[3] >> 4) & 0x0Fu);
    uint8_t frag_total = (uint8_t)(frag_pdu[3] & 0x0Fu);
    uint16_t total_len = (uint16_t)((uint16_t)frag_pdu[4] | ((uint16_t)frag_pdu[5] << 8));

    if (frag_total == 0u || frag_total > LUX_BLE_MAX_FRAGS || frag_idx >= frag_total) {
        return LUX_BLE_REASM_INVALID;
    }
    if (total_len == 0u || total_len > LUX_BLE_MAX_FRAME_SIZE) {
        return LUX_BLE_REASM_INVALID;
    }
    if (lux_ble_frag_count(total_len) != frag_total) {
        return LUX_BLE_REASM_INVALID;
    }

    size_t chunk_len = frag_len - LUX_BLE_FRAG_HEADER_SIZE;
    size_t offset = (size_t)frag_idx * LUX_BLE_FRAG_MAX_CHUNK;

    /* Non-last fragments must be full chunk; last fragment must land exactly on total_len */
    if ((uint8_t)(frag_idx + 1u) < frag_total) {
        if (chunk_len != LUX_BLE_FRAG_MAX_CHUNK) {
            return LUX_BLE_REASM_INVALID;
        }
    } else {
        if (offset + chunk_len != (size_t)total_len) {
            return LUX_BLE_REASM_INVALID;
        }
    }
    if (offset + chunk_len > LUX_BLE_MAX_FRAME_SIZE) {
        return LUX_BLE_REASM_INVALID;
    }

    /* Fast path for single-fragment frames (no reassembly slot needed) */
    if (frag_total == 1u) {
        if (out_cap < total_len) {
            return LUX_BLE_REASM_INVALID;
        }
        memcpy(out_frame, frag_pdu + LUX_BLE_FRAG_HEADER_SIZE, total_len);
        *out_len = total_len;
        return LUX_BLE_REASM_COMPLETE;
    }

    /* 2. Expire stale slots and locate matching or free/completed/oldest slot */
    lux_ble_reasm_slot_t *match = nullptr;
    lux_ble_reasm_slot_t *free_slot = nullptr;
    lux_ble_reasm_slot_t *completed_slot = nullptr;
    lux_ble_reasm_slot_t *oldest_slot = &ctx->slots[0];

    for (size_t i = 0u; i < LUX_BLE_REASSEMBLY_SLOTS; i++) {
        lux_ble_reasm_slot_t *s = &ctx->slots[i];
        if (s->active && (uint32_t)(now_ms - s->last_update_ms) >= LUX_BLE_REASSEMBLY_TIMEOUT_MS) {
            s->active = false;
        }
        if (s->active && s->sender_tag == sender_tag && s->msg_id == msg_id) {
            match = s;
        } else if (!s->active && !free_slot) {
            free_slot = s;
        } else if (s->active && !completed_slot &&
                   s->frag_total > 0u &&
                   s->received_mask == (uint16_t)((1u << s->frag_total) - 1u)) {
            completed_slot = s;
        }
        if (s->active && (uint32_t)(now_ms - s->last_update_ms) > (uint32_t)(now_ms - oldest_slot->last_update_ms)) {
            oldest_slot = s;
        }
    }

    lux_ble_reasm_slot_t *slot = match;
    if (slot) {
        /* Reject conflicting geometry for the same in-flight (sender_tag, msg_id) */
        if (slot->total_len != total_len || slot->frag_total != frag_total) {
            return LUX_BLE_REASM_INVALID;
        }
    } else {
        slot = free_slot ? free_slot : (completed_slot ? completed_slot : oldest_slot);
        slot->active         = true;
        slot->sender_tag     = sender_tag;
        slot->msg_id         = msg_id;
        slot->frag_total     = frag_total;
        slot->total_len      = total_len;
        slot->received_mask  = 0u;
        slot->last_update_ms = now_ms;
    }

    uint16_t bit = (uint16_t)(1u << frag_idx);
    if ((slot->received_mask & bit) != 0u) {
        slot->last_update_ms = now_ms;
        return LUX_BLE_REASM_DUPLICATE;
    }

    memcpy(slot->buf + offset, frag_pdu + LUX_BLE_FRAG_HEADER_SIZE, chunk_len);
    slot->received_mask |= bit;
    slot->last_update_ms = now_ms;

    uint16_t complete_mask = (uint16_t)((1u << frag_total) - 1u);
    if (slot->received_mask == complete_mask) {
        /* Keep slot marked complete (received_mask == complete_mask) until expiry/eviction
           so trailing pass-2 duplicate fragments return LUX_BLE_REASM_DUPLICATE cleanly. */
        if (out_cap < total_len) {
            slot->active = false;
            return LUX_BLE_REASM_INVALID;
        }
        memcpy(out_frame, slot->buf, total_len);
        *out_len = total_len;
        return LUX_BLE_REASM_COMPLETE;
    }

    return LUX_BLE_REASM_INCOMPLETE;
}

void lux_ble_rx_queue_init(lux_ble_rx_queue_t *q) {
    if (!q) return;
#if defined(ESP32)
    portENTER_CRITICAL(&s_ble_mux);
    q->head.store(0u, std::memory_order_relaxed);
    q->tail.store(0u, std::memory_order_relaxed);
    q->last_rssi = -127;
    portEXIT_CRITICAL(&s_ble_mux);
#else
    q->head.store(0u, std::memory_order_relaxed);
    q->tail.store(0u, std::memory_order_relaxed);
    q->last_rssi = -127;
#endif
}

bool lux_ble_rx_queue_push(lux_ble_rx_queue_t *q, const uint8_t *data, size_t len, int8_t rssi) {
    if (!q || !data || len == 0u || len > LUX_BLE_MAX_FRAME_SIZE) {
        return false;
    }
#if defined(ESP32)
    bool pushed = false;
    portENTER_CRITICAL(&s_ble_mux);
    uint8_t head = q->head.load(std::memory_order_relaxed);
    uint8_t tail = q->tail.load(std::memory_order_relaxed);
    if ((uint8_t)(head - tail) < LUX_BLE_RX_QUEUE_SIZE) {
        lux_ble_rx_packet_t *slot = &q->slots[head & LUX_BLE_RX_QUEUE_MASK];
        memcpy(slot->data, data, len);
        slot->len  = (uint16_t)len;
        slot->rssi = rssi;
        q->last_rssi = rssi;
        q->head.store((uint8_t)(head + 1u), std::memory_order_relaxed);
        pushed = true;
    }
    portEXIT_CRITICAL(&s_ble_mux);
    return pushed;
#else
    /* Lock-free SPSC producer push */
    uint8_t head = q->head.load(std::memory_order_relaxed);
    uint8_t tail = q->tail.load(std::memory_order_acquire);
    if ((uint8_t)(head - tail) >= LUX_BLE_RX_QUEUE_SIZE) {
        return false;
    }
    lux_ble_rx_packet_t *slot = &q->slots[head & LUX_BLE_RX_QUEUE_MASK];
    memcpy(slot->data, data, len);
    slot->len  = (uint16_t)len;
    slot->rssi = rssi;
    q->last_rssi = rssi;
    q->head.store((uint8_t)(head + 1u), std::memory_order_release);
    return true;
#endif
}

size_t lux_ble_rx_queue_pop(lux_ble_rx_queue_t *q, uint8_t *out_buf, size_t max_len, int8_t *out_rssi) {
    if (!q || !out_buf || max_len == 0u) {
        return 0u;
    }
#if defined(ESP32)
    size_t copy_len = 0u;
    portENTER_CRITICAL(&s_ble_mux);
    uint8_t head = q->head.load(std::memory_order_relaxed);
    uint8_t tail = q->tail.load(std::memory_order_relaxed);
    if (head != tail) {
        const lux_ble_rx_packet_t *slot = &q->slots[tail & LUX_BLE_RX_QUEUE_MASK];
        copy_len = slot->len;
        if (copy_len > max_len) {
            copy_len = max_len;
        }
        memcpy(out_buf, slot->data, copy_len);
        if (out_rssi) {
            *out_rssi = slot->rssi;
        }
        q->tail.store((uint8_t)(tail + 1u), std::memory_order_relaxed);
    }
    portEXIT_CRITICAL(&s_ble_mux);
    return copy_len;
#else
    /* Lock-free SPSC consumer pop */
    uint8_t tail = q->tail.load(std::memory_order_relaxed);
    uint8_t head = q->head.load(std::memory_order_acquire);
    if (head == tail) {
        return 0u;
    }
    const lux_ble_rx_packet_t *slot = &q->slots[tail & LUX_BLE_RX_QUEUE_MASK];
    size_t copy_len = slot->len;
    if (copy_len > max_len) {
        copy_len = max_len;
    }
    memcpy(out_buf, slot->data, copy_len);
    if (out_rssi) {
        *out_rssi = slot->rssi;
    }
    q->tail.store((uint8_t)(tail + 1u), std::memory_order_release);
    return copy_len;
#endif
}

uint8_t lux_ble_rx_queue_count(const lux_ble_rx_queue_t *q) {
    if (!q) return 0u;
#if defined(ESP32)
    portENTER_CRITICAL(&s_ble_mux);
    uint8_t count = (uint8_t)(q->head.load(std::memory_order_relaxed) -
                              q->tail.load(std::memory_order_relaxed));
    portEXIT_CRITICAL(&s_ble_mux);
    return count;
#else
    uint8_t head = q->head.load(std::memory_order_acquire);
    uint8_t tail = q->tail.load(std::memory_order_acquire);
    return (uint8_t)(head - tail);
#endif
}

#if LUX_BLE_HAS_RX
static uint16_t hash_ble_addr6(const uint8_t addr[6]) {
    uint16_t h = 0x811Cu;
    for (size_t i = 0u; i < 6u; i++) {
        h ^= addr[i];
        h = (uint16_t)(h * 0x0101u);
    }
    return h;
}

static void extract_mesh_src_node(const uint8_t *frame, size_t len, uint16_t *src_node) {
    /* Lux mesh envelope: [0..1]='MX', [2..5]=net_hash, [6..7]=src_node (LE) */
    if (!src_node) return;
    if (frame && len >= 12u && frame[0] == 0x4Du && frame[1] == 0x58u) {
        *src_node = (uint16_t)((uint16_t)frame[6] | ((uint16_t)frame[7] << 8));
    } else {
        *src_node = 0u;
    }
}
#endif

/* =========================================================================
   1. NORDIC nRF52 (ADAFRUIT CLUE / FEATHER nRF52840)
   ========================================================================= */
#if defined(ARDUINO_NRF52_ADAFRUIT) || defined(NRF52_SERIES) || defined(ARDUINO_ARCH_NRF52)

#include <bluefruit.h>

static bool s_ble_initialized = false;
static uint8_t s_nrf_tx_msg_id = 0u;
static lux_ble_reassembler_t s_nrf_reassembler;
static lux_ble_rx_queue_t s_nrf_rx_queue;

static void nrf52_scan_callback(ble_gap_evt_adv_report_t *report) {
    if (report && report->data.p_data && report->data.len > 0u) {
        const uint8_t *frag = nullptr;
        size_t frag_len = lux_ble_extract_adv_fragment(report->data.p_data, report->data.len, &frag);
        if (frag && frag_len > 0u) {
            uint8_t assembled[LUX_BLE_MAX_FRAME_SIZE];
            size_t assembled_len = 0u;
            uint16_t sender_tag = hash_ble_addr6(report->peer_addr.addr);
            lux_ble_reasm_status_t st = lux_ble_reassembler_feed(
                &s_nrf_reassembler, sender_tag, frag, frag_len,
                millis(), assembled, sizeof(assembled), &assembled_len);
            if (st == LUX_BLE_REASM_COMPLETE && assembled_len > 0u) {
                (void)lux_ble_rx_queue_push(&s_nrf_rx_queue, assembled, assembled_len, report->rssi);
            }
        }
    }
    Bluefruit.Scanner.resume();
}

static bool ble_init(void *config) {
    (void)config;
    if (s_ble_initialized) return true;

    lux_ble_reassembler_init(&s_nrf_reassembler);
    lux_ble_rx_queue_init(&s_nrf_rx_queue);

    /* 1 peripheral (advertising TX) + 1 central (scanning RX) */
    if (!Bluefruit.begin(1, 1)) return false;
    Bluefruit.setTxPower(4);
    Bluefruit.setName("Lux-CLUE");

    Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);
    Bluefruit.Advertising.restartOnDisconnect(true);
    Bluefruit.Advertising.setInterval(32, 32); /* 20 ms fast & slow */
    Bluefruit.Advertising.setFastTimeout(30);

    Bluefruit.Scanner.setRxCallback(nrf52_scan_callback);
    Bluefruit.Scanner.restartOnDisconnect(true);
    Bluefruit.Scanner.setInterval(80, 79); /* 50 ms interval, 49.4 ms window */
    Bluefruit.Scanner.useActiveScan(false);
    Bluefruit.Scanner.start(0);

    s_ble_initialized = true;
    return true;
}

static bool ble_is_available(void) { return s_ble_initialized; }

static int ble_broadcast(const uint8_t *buf, size_t len) {
    if (!s_ble_initialized || !buf || len == 0u || len > LUX_BLE_MAX_FRAME_SIZE) {
        return -1;
    }

    uint8_t total_frags = lux_ble_frag_count(len);
    if (total_frags == 0u) return -1;

    uint8_t msg_id = s_nrf_tx_msg_id++;
    uint8_t passes = (total_frags > 1u) ? 2u : 1u;
    uint32_t dwell_ms = (total_frags > 1u) ? 100u : 140u;
    uint8_t mfg_data[2u + LUX_BLE_FRAG_MAX_PDU];
    mfg_data[0] = LUX_BLE_COMPANY_ID_0;
    mfg_data[1] = LUX_BLE_COMPANY_ID_1;

    for (uint8_t pass = 0u; pass < passes; pass++) {
        for (uint8_t idx = 0u; idx < total_frags; idx++) {
            size_t frag_len = lux_ble_encode_fragment(
                buf, len, msg_id, idx, mfg_data + 2u, LUX_BLE_FRAG_MAX_PDU);
            if (frag_len == 0u) return -1;

            Bluefruit.Advertising.stop();
            Bluefruit.Advertising.clearData();
            Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);
            Bluefruit.Advertising.addManufacturerData(mfg_data, (uint8_t)(2u + frag_len));
            Bluefruit.Advertising.start(0);

            delay(dwell_ms);
        }
    }
    Bluefruit.Advertising.stop();
    return (int)len;
}

static int ble_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    (void)dst_node;
    return ble_broadcast(buf, len);
}

static int ble_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    if (!s_ble_initialized || !buf || max_len == 0u) return 0;

    int8_t pkt_rssi = -127;
    size_t copy_len = lux_ble_rx_queue_pop(&s_nrf_rx_queue, buf, max_len, &pkt_rssi);
    if (copy_len > 0u) {
        extract_mesh_src_node(buf, copy_len, src_node);
        return (int)copy_len;
    }
    return 0;
}

static int8_t ble_get_rssi(void) { return s_nrf_rx_queue.last_rssi; }

static void ble_deinit(void) {
    if (s_ble_initialized) {
        Bluefruit.Scanner.stop();
        Bluefruit.Advertising.stop();
        lux_ble_reassembler_init(&s_nrf_reassembler);
        lux_ble_rx_queue_init(&s_nrf_rx_queue);
        s_ble_initialized = false;
    }
}

/* =========================================================================
   2. ESP32 & ESP32-S3 (Zero-Heap Raw GAP Advertising + Critical-Section RX)
      Prefers NimBLE-Arduino 2.x when installed (unless LUX_ESP32_USE_BLUEDROID
      is defined); falls back transparently to Bluedroid or IDF NimBLE.
   ========================================================================= */
#elif defined(ESP32) && (defined(LUX_ESP32_USE_NIMBLE_ARDUINO) || defined(CONFIG_BLUEDROID_ENABLED) || defined(CONFIG_NIMBLE_ENABLED))

static bool s_esp32_ble_initialized = false;
static uint8_t s_esp32_tx_msg_id = 0u;
static lux_ble_reassembler_t s_esp32_reassembler;
static lux_ble_rx_queue_t s_esp32_rx_queue;
#if defined(LUX_ESP32_USE_NIMBLE_ARDUINO)
static NimBLEScan *s_nimble_scan = nullptr;
static NimBLEAdvertising *s_nimble_adv = nullptr;

class LuxNimBLEScanCallbacks : public NimBLEScanCallbacks {
    void onResult(const NimBLEAdvertisedDevice *advertisedDevice) override {
        if (!advertisedDevice) return;
        const std::vector<uint8_t> &payload = advertisedDevice->getPayload();
        if (payload.empty()) return;

        const uint8_t *frag = nullptr;
        size_t frag_len = lux_ble_extract_adv_fragment(payload.data(), payload.size(), &frag);
        if (!frag || frag_len == 0u) return;

        const uint8_t *native_addr = advertisedDevice->getAddress().getVal();
        uint16_t sender_tag = native_addr ? hash_ble_addr6(native_addr) : 0u;
        int8_t rssi = advertisedDevice->getRSSI();

        uint8_t assembled[LUX_BLE_MAX_FRAME_SIZE];
        size_t assembled_len = 0u;
        lux_ble_reasm_status_t st = LUX_BLE_REASM_INVALID;

        portENTER_CRITICAL(&s_ble_mux);
        st = lux_ble_reassembler_feed(
            &s_esp32_reassembler, sender_tag, frag, frag_len,
            millis(), assembled, sizeof(assembled), &assembled_len);
        portEXIT_CRITICAL(&s_ble_mux);

        if (st == LUX_BLE_REASM_COMPLETE && assembled_len > 0u) {
            (void)lux_ble_rx_queue_push(&s_esp32_rx_queue, assembled, assembled_len, rssi);
        }
    }
};

static LuxNimBLEScanCallbacks s_nimble_scan_callbacks;
#elif defined(CONFIG_BLUEDROID_ENABLED)
static BLEScan *s_ble_scan = nullptr;
static volatile bool s_ble_scan_active = false;
static esp_ble_adv_params_t s_esp32_adv_params;

static void esp32_scan_complete_cb(BLEScanResults results) {
    (void)results;
    if (s_ble_scan) {
        s_ble_scan->clearResults();
    }
    s_ble_scan_active = false;
}

class LuxBLEAdvertisedDeviceCallbacks : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice advertisedDevice) {
        const uint8_t *payload = advertisedDevice.getPayload();
        size_t payload_len = advertisedDevice.getPayloadLength();
        if (!payload || payload_len == 0u) return;

        const uint8_t *frag = nullptr;
        size_t frag_len = lux_ble_extract_adv_fragment(payload, payload_len, &frag);
        if (!frag || frag_len == 0u) return;

        BLEAddress addr = advertisedDevice.getAddress();
        const uint8_t *native_addr = (const uint8_t *)addr.getNative();
        uint16_t sender_tag = native_addr ? hash_ble_addr6(native_addr) : 0u;
        int8_t rssi = (int8_t)advertisedDevice.getRSSI();

        uint8_t assembled[LUX_BLE_MAX_FRAME_SIZE];
        size_t assembled_len = 0u;
        lux_ble_reasm_status_t st = LUX_BLE_REASM_INVALID;

        portENTER_CRITICAL(&s_ble_mux);
        st = lux_ble_reassembler_feed(
            &s_esp32_reassembler, sender_tag, frag, frag_len,
            millis(), assembled, sizeof(assembled), &assembled_len);
        portEXIT_CRITICAL(&s_ble_mux);

        if (st == LUX_BLE_REASM_COMPLETE && assembled_len > 0u) {
            (void)lux_ble_rx_queue_push(&s_esp32_rx_queue, assembled, assembled_len, rssi);
        }
    }
};

static LuxBLEAdvertisedDeviceCallbacks s_ble_callbacks;
#else
static struct ble_gap_adv_params s_esp32_nimble_adv_params;
static struct ble_gap_disc_params s_esp32_nimble_disc_params;
static uint8_t s_nimble_own_addr_type = BLE_OWN_ADDR_PUBLIC;

static int nimble_scan_event_cb(struct ble_gap_event *event, void *arg) {
    (void)arg;
    if (!event) return 0;
    if (event->type == BLE_GAP_EVENT_DISC) {
        const uint8_t *payload = event->disc.data;
        size_t payload_len = event->disc.length_data;
        if (!payload || payload_len == 0u) return 0;

        const uint8_t *frag = nullptr;
        size_t frag_len = lux_ble_extract_adv_fragment(payload, payload_len, &frag);
        if (!frag || frag_len == 0u) return 0;

        uint16_t sender_tag = hash_ble_addr6(event->disc.addr.val);
        int8_t rssi = event->disc.rssi;

        uint8_t assembled[LUX_BLE_MAX_FRAME_SIZE];
        size_t assembled_len = 0u;
        lux_ble_reasm_status_t st = LUX_BLE_REASM_INVALID;

        portENTER_CRITICAL(&s_ble_mux);
        st = lux_ble_reassembler_feed(
            &s_esp32_reassembler, sender_tag, frag, frag_len,
            millis(), assembled, sizeof(assembled), &assembled_len);
        portEXIT_CRITICAL(&s_ble_mux);

        if (st == LUX_BLE_REASM_COMPLETE && assembled_len > 0u) {
            (void)lux_ble_rx_queue_push(&s_esp32_rx_queue, assembled, assembled_len, rssi);
        }
    }
    return 0;
}
#endif

static bool ble_init(void *config) {
    (void)config;
    if (s_esp32_ble_initialized) return true;

    lux_ble_reassembler_init(&s_esp32_reassembler);
    lux_ble_rx_queue_init(&s_esp32_rx_queue);

#if defined(LUX_ESP32_USE_NIMBLE_ARDUINO)
    if (!NimBLEDevice::init("Lux-ESP32")) return false;

    s_nimble_adv = NimBLEDevice::getAdvertising();
    s_nimble_scan = NimBLEDevice::getScan();
    if (!s_nimble_adv || !s_nimble_scan) return false;

    s_nimble_adv->setConnectableMode(BLE_GAP_CONN_MODE_NON);
    s_nimble_adv->setDiscoverableMode(BLE_GAP_DISC_MODE_GEN);
    s_nimble_adv->setMinInterval(0x20u); /* 20 ms */
    s_nimble_adv->setMaxInterval(0x28u); /* 25 ms */
    s_nimble_adv->enableScanResponse(false);

    /* wantDuplicates=true (receive all fragments), maxResults=0 (callback-only) */
    s_nimble_scan->setScanCallbacks(&s_nimble_scan_callbacks, true);
    s_nimble_scan->setActiveScan(false);
    s_nimble_scan->setInterval(50);  /* ms */
    s_nimble_scan->setWindow(49);    /* ms */
    s_nimble_scan->setMaxResults(0);
    (void)s_nimble_scan->start(0, false, true);
#elif defined(CONFIG_BLUEDROID_ENABLED)
    BLEDevice::init("Lux-ESP32");

    memset(&s_esp32_adv_params, 0, sizeof(s_esp32_adv_params));
    s_esp32_adv_params.adv_int_min       = 0x20u; /* 20 ms */
    s_esp32_adv_params.adv_int_max       = 0x28u; /* 25 ms */
    s_esp32_adv_params.adv_type          = ADV_TYPE_NONCONN_IND;
    s_esp32_adv_params.own_addr_type     = BLE_ADDR_TYPE_PUBLIC;
    s_esp32_adv_params.channel_map       = ADV_CHNL_ALL;
    s_esp32_adv_params.adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY;

    s_ble_scan = BLEDevice::getScan();
    if (!s_ble_scan) return false;

    /* wantDuplicates=true (receive all fragments), shouldParse=false (avoid heap String parsing) */
    s_ble_scan->setAdvertisedDeviceCallbacks(&s_ble_callbacks, true, false);
    s_ble_scan->setActiveScan(false);
    s_ble_scan->setInterval(50);
    s_ble_scan->setWindow(49);

    s_ble_scan_active = true;
    if (!s_ble_scan->start(1, esp32_scan_complete_cb, false)) {
        s_ble_scan_active = false;
    }
#else
    BLEDevice::init("Lux-ESP32");

    if (ble_hs_id_infer_auto(0, &s_nimble_own_addr_type) != 0) {
        s_nimble_own_addr_type = BLE_OWN_ADDR_PUBLIC;
    }

    memset(&s_esp32_nimble_adv_params, 0, sizeof(s_esp32_nimble_adv_params));
    s_esp32_nimble_adv_params.conn_mode = BLE_GAP_CONN_MODE_NON;
    s_esp32_nimble_adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    s_esp32_nimble_adv_params.itvl_min  = 0x20u; /* 20 ms */
    s_esp32_nimble_adv_params.itvl_max  = 0x28u; /* 25 ms */

    memset(&s_esp32_nimble_disc_params, 0, sizeof(s_esp32_nimble_disc_params));
    s_esp32_nimble_disc_params.itvl              = 0x50u; /* 50 ms (80 * 0.625 ms) */
    s_esp32_nimble_disc_params.window            = 0x4Fu; /* 49.4 ms (79 * 0.625 ms) */
    s_esp32_nimble_disc_params.filter_policy     = BLE_HCI_SCAN_FILT_NO_WL;
    s_esp32_nimble_disc_params.limited           = 0u;
    s_esp32_nimble_disc_params.passive           = 1u;
    s_esp32_nimble_disc_params.filter_duplicates = 0u;

    (void)ble_gap_disc(s_nimble_own_addr_type, BLE_HS_FOREVER,
                       &s_esp32_nimble_disc_params, nimble_scan_event_cb, nullptr);
#endif

    s_esp32_ble_initialized = true;
    return true;
}

static bool ble_is_available(void) {
    return s_esp32_ble_initialized;
}

static int ble_broadcast(const uint8_t *buf, size_t len) {
    if (!s_esp32_ble_initialized || !buf || len == 0u || len > LUX_BLE_MAX_FRAME_SIZE) {
        return -1;
    }

    uint8_t total_frags = lux_ble_frag_count(len);
    if (total_frags == 0u) return -1;

    uint8_t msg_id = s_esp32_tx_msg_id++;
    uint8_t passes = (total_frags > 1u) ? 2u : 1u;
    uint32_t dwell_ms = (total_frags > 1u) ? 100u : 140u;
    uint8_t frag_pdu[LUX_BLE_FRAG_MAX_PDU];
    uint8_t raw_adv[LUX_BLE_ADV_MAX_LEN];

    for (uint8_t pass = 0u; pass < passes; pass++) {
        for (uint8_t idx = 0u; idx < total_frags; idx++) {
            size_t frag_len = lux_ble_encode_fragment(
                buf, len, msg_id, idx, frag_pdu, sizeof(frag_pdu));
            if (frag_len == 0u) return -1;

            size_t adv_len = lux_ble_build_adv_packet(
                frag_pdu, frag_len, raw_adv, sizeof(raw_adv));
            if (adv_len == 0u) return -1;

#if defined(LUX_ESP32_USE_NIMBLE_ARDUINO)
            if (!s_nimble_adv) return -1;
            NimBLEAdvertisementData adv_data;
            if (!adv_data.addData(raw_adv, adv_len)) {
                return -1;
            }
            (void)s_nimble_adv->stop();
            if (!s_nimble_adv->setAdvertisementData(adv_data)) {
                return -1;
            }
            if (!s_nimble_adv->start(0)) {
                return -1;
            }
#elif defined(CONFIG_BLUEDROID_ENABLED)
            (void)esp_ble_gap_stop_advertising();
            if (esp_ble_gap_config_adv_data_raw(raw_adv, (uint32_t)adv_len) != ESP_OK) {
                return -1;
            }
            if (esp_ble_gap_start_advertising(&s_esp32_adv_params) != ESP_OK) {
                return -1;
            }
#else
            (void)ble_gap_adv_stop();
            if (ble_gap_adv_set_data(raw_adv, (uint8_t)adv_len) != 0) {
                return -1;
            }
            if (ble_gap_adv_start(s_nimble_own_addr_type, nullptr, BLE_HS_FOREVER,
                                  &s_esp32_nimble_adv_params, nullptr, nullptr) != 0) {
                return -1;
            }
#endif

            delay(dwell_ms);
        }
    }

    /* Stop advertising after last fragment so TX does not starve RX scanning */
#if defined(LUX_ESP32_USE_NIMBLE_ARDUINO)
    if (s_nimble_adv) {
        (void)s_nimble_adv->stop();
    }
#elif defined(CONFIG_BLUEDROID_ENABLED)
    (void)esp_ble_gap_stop_advertising();
#else
    (void)ble_gap_adv_stop();
#endif

    return (int)len;
}

static int ble_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    (void)dst_node;
    return ble_broadcast(buf, len);
}

static int ble_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    if (!s_esp32_ble_initialized || !buf || max_len == 0u) return 0;

#if defined(LUX_ESP32_USE_NIMBLE_ARDUINO)
    if (s_nimble_scan && !s_nimble_scan->isScanning()) {
        (void)s_nimble_scan->start(0, false, true);
    }
#elif defined(CONFIG_BLUEDROID_ENABLED)
    /* Immediately restart non-blocking 1s async scan with 0ms gap */
    if (s_ble_scan && !s_ble_scan_active) {
        s_ble_scan_active = true;
        if (!s_ble_scan->start(1, esp32_scan_complete_cb, false)) {
            s_ble_scan_active = false;
        }
    }
#else
    if (!ble_gap_disc_active()) {
        (void)ble_gap_disc(s_nimble_own_addr_type, BLE_HS_FOREVER,
                           &s_esp32_nimble_disc_params, nimble_scan_event_cb, nullptr);
    }
#endif

    int8_t pkt_rssi = -127;
    size_t copy_len = lux_ble_rx_queue_pop(&s_esp32_rx_queue, buf, max_len, &pkt_rssi);
    if (copy_len > 0u) {
        extract_mesh_src_node(buf, copy_len, src_node);
        return (int)copy_len;
    }

    return 0;
}

static int8_t ble_get_rssi(void) {
    int8_t rssi = -127;
    portENTER_CRITICAL(&s_ble_mux);
    rssi = s_esp32_rx_queue.last_rssi;
    portEXIT_CRITICAL(&s_ble_mux);
    return rssi;
}

static void ble_deinit(void) {
    if (s_esp32_ble_initialized) {
#if defined(LUX_ESP32_USE_NIMBLE_ARDUINO)
        if (s_nimble_scan) {
            (void)s_nimble_scan->stop();
            s_nimble_scan->clearResults();
            s_nimble_scan = nullptr;
        }
        if (s_nimble_adv) {
            (void)s_nimble_adv->stop();
            s_nimble_adv = nullptr;
        }
        NimBLEDevice::deinit(false);
#elif defined(CONFIG_BLUEDROID_ENABLED)
        if (s_ble_scan) {
            s_ble_scan->stop();
            s_ble_scan->clearResults();
        }
        (void)esp_ble_gap_stop_advertising();
        s_ble_scan_active = false;
        BLEDevice::deinit(false);
#else
        (void)ble_gap_disc_cancel();
        (void)ble_gap_adv_stop();
        BLEDevice::deinit(false);
#endif
        portENTER_CRITICAL(&s_ble_mux);
        lux_ble_reassembler_init(&s_esp32_reassembler);
        portEXIT_CRITICAL(&s_ble_mux);
        lux_ble_rx_queue_init(&s_esp32_rx_queue);
        s_esp32_ble_initialized = false;
    }
}

/* =========================================================================
   3. UNSUPPORTED / HOST TARGETS (LUX_BLE_HAS_TX == 0, LUX_BLE_HAS_RX == 0)
   ========================================================================= */
#else

static bool ble_init(void *config) { (void)config; return false; }
static bool ble_is_available(void) { return false; }
static int ble_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    (void)buf; (void)len; (void)dst_node; return -1;
}
static int ble_broadcast(const uint8_t *buf, size_t len) {
    (void)buf; (void)len; return -1;
}
static int ble_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    (void)buf; (void)max_len; (void)src_node; return -1;
}
static int8_t ble_get_rssi(void) { return -127; }
static void ble_deinit(void) {}

#endif

lux_transport_t lux_transport_ble = {
    LUX_TRANSPORT_BLE,
    "BLE",
    ble_init,
    ble_is_available,
    ble_send,
    ble_broadcast,
    ble_receive,
    ble_get_rssi,
    ble_deinit
};
