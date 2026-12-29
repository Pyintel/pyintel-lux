/**
 * Pyintel Lux — Live Hardware RF Verification Sketch (ESP32 / ESP32-S3 on COM12)
 * Verifies:
 *  1. Initial ESP-NOW RSSI == -127 (never hardcoded -45)
 *  2. LoRa HAL honesty: init(nullptr) == false, status == LUX_ERR_NO_HARDWARE (-7)
 *  3. Bidirectional >26B BLE 4.2 fragmented advertising & reassembly (90B Lux mesh frames = 5 frags)
 *  4. Full-frame CRC-16 validation + real BLE RSSI
 *  5. Live over-the-air PSK challenge-response authentication with Adafruit CLUE nRF52840
 */

#include <Arduino.h>
#include <Pyintel_Lux.h>
#include <lux/mesh.h>
#include <lux/auth.h>
#include <lux/transports/transport_ble.h>
#include <lux/transports/transport_espnow.h>
#include <lux/transports/transport_lora.h>

static const char *NET_UUID = "pyintel-lux-hw-verify";
static const char *NET_PSK  = "pyintel-lux-hw-psk-2026";
static const uint16_t SYM_ESP_DATA  = 0x0500;
static const uint16_t SYM_CLUE_DATA = 0x0501;

static lux_mesh_core_t g_core;
static lux_auth_ctx_t  g_auth;
static uint16_t        g_node_id = 0;
static uint32_t        g_net_hash = 0;
static uint16_t        g_tx_seq = 1;
static uint32_t        g_last_tx_ms = 0;
static uint32_t        g_last_chal_ms = 0;
static uint16_t        g_clue_node_id = 0;

static void send_ble_mesh_frame(uint16_t dst, uint16_t sym, const uint8_t *payload, uint8_t plen) {
    uint8_t frame[LUX_MESH_MAX_PACKET_SIZE];
    size_t flen = lux_mesh_pack_frame(
        frame, sizeof(frame),
        g_net_hash, g_node_id, dst, LUX_DEFAULT_HOP_LIMIT, 0,
        g_tx_seq++, sym, micros(), LUX_TYPE_BYTES, payload, plen
    );
    if (flen > 0) {
        int rc = lux_transport_ble.broadcast(frame, flen);
        Serial.printf("[ESP32S3] BLE_TX sym=0x%04X frame_len=%u payload_len=%u frags=%u rc=%d\n",
                      sym, (unsigned)flen, (unsigned)plen, (unsigned)lux_ble_frag_count(flen), rc);
    }
}

void setup() {
    Serial.begin(115200);
    delay(1500);

    g_node_id  = lux_generate_node_id();
    g_net_hash = lux_crc32(NET_UUID);
    lux_mesh_core_init(&g_core, g_net_hash, g_node_id);
    lux_auth_init(&g_auth, g_node_id, g_net_hash,
                  (const uint8_t *)NET_PSK, strlen(NET_PSK),
                  ((uint64_t)micros() << 32) ^ g_node_id ^ 0xA5A5A5A5ULL);

    Serial.println();
    Serial.printf("[ESP32S3] BOOT node_id=0x%04X net_hash=0x%08lX\n",
                  g_node_id, (unsigned long)g_net_hash);

    /* 1. Verify ESP-NOW initial RSSI is -127 (no hardcoded -45) */
    bool espnow_ok = lux_transport_espnow.init(nullptr);
    int8_t init_rssi = lux_espnow_get_last_rssi();
    Serial.printf("[ESP32S3] CHECK espnow_init=%d espnow_rssi_initial=%d (expect -127)\n",
                  espnow_ok ? 1 : 0, (int)init_rssi);

    /* 2. Verify LoRa HAL honesty when no SX1262/SX127x hardware is attached */
    bool lora_ok = lux_transport_lora.init(nullptr);
    int lora_st  = lux_lora_get_last_status();
    Serial.printf("[ESP32S3] CHECK lora_init=%d lora_status=%d (expect 0 / -7 LUX_ERR_NO_HARDWARE)\n",
                  lora_ok ? 1 : 0, lora_st);

    /* 3. Initialize BLE transport */
    bool ble_ok = lux_transport_ble.init(nullptr);
    Serial.printf("[ESP32S3] CHECK ble_init=%d LUX_BLE_HAS_TX=%d LUX_BLE_HAS_RX=%d\n",
                  ble_ok ? 1 : 0, LUX_BLE_HAS_TX, LUX_BLE_HAS_RX);
}

void loop() {
    uint32_t now = millis();

    /* Poll BLE RX */
    uint8_t rx_buf[LUX_BLE_MAX_FRAME_SIZE];
    uint16_t raw_src = 0;
    int rx_len = lux_transport_ble.receive(rx_buf, sizeof(rx_buf), &raw_src);
    if (rx_len > 0) {
        int8_t rssi = lux_transport_ble.get_rssi();
        lux_mesh_parsed_frame_t parsed;
        lux_mesh_frame_status_t st = LUX_FRAME_OK;
        uint8_t act = lux_mesh_core_process_rx(&g_core, rx_buf, (size_t)rx_len, now, &parsed, &st);

        if (st == LUX_FRAME_OK && (act & LUX_INGEST_LOCAL)) {
            if (parsed.inner.symbol_id == SYM_CLUE_DATA) {
                g_clue_node_id = parsed.env.src_node;
                char preview_head[17] = {0};
                char preview_tail[17] = {0};
                if (parsed.payload && parsed.payload_len >= 16) {
                    memcpy(preview_head, parsed.payload, 16);
                    memcpy(preview_tail, parsed.payload + (parsed.payload_len - 16), 16);
                }
                bool authed = lux_auth_is_authenticated(&g_auth, g_clue_node_id, now);
                Serial.printf("[ESP32S3] BLE_RX_OK from=0x%04X sym=0x%04X seq=%u frame=%uB payload=%uB rssi=%ddBm authed=%d head=%.16s tail=%.16s\n",
                              parsed.env.src_node, parsed.inner.symbol_id, parsed.inner.seq_num,
                              (unsigned)parsed.total_len, (unsigned)parsed.payload_len,
                              (int)rssi, authed ? 1 : 0, preview_head, preview_tail);
            } else if (parsed.inner.symbol_id == LUX_SYM_AUTH_RESPONSE) {
                lux_auth_response_t resp;
                if (parsed.payload && lux_auth_decode_response(parsed.payload, parsed.payload_len, &resp)) {
                    lux_auth_result_t r = lux_auth_verify_response(&g_auth, &resp, now);
                    lux_auth_result_t b_authz = lux_auth_authorize_symbol(&g_auth, parsed.env.src_node, LUX_SYM_BORDER_LOCK, now);
                    Serial.printf("[ESP32S3] AUTH_VERIFY from=0x%04X result=%d border_lock_authz=%d rssi=%ddBm\n",
                                  parsed.env.src_node, (int)r, (int)b_authz, (int)rssi);
                }
            }
        } else if (st != LUX_FRAME_OK) {
            Serial.printf("[ESP32S3] BLE_RX_ERR len=%d status=%d rssi=%ddBm\n", rx_len, (int)st, (int)rssi);
        }
    }

    /* Send PSK challenge to discovered CLUE peer until authenticated */
    if (g_clue_node_id != 0 &&
        !lux_auth_is_authenticated(&g_auth, g_clue_node_id, now) &&
        (now - g_last_chal_ms) >= 3000) {
        g_last_chal_ms = now;
        lux_auth_challenge_t chal;
        if (lux_auth_create_challenge(&g_auth, g_clue_node_id, now, &chal) == LUX_AUTH_OK) {
            uint8_t wire[LUX_AUTH_CHALLENGE_WIRE_SIZE];
            size_t wlen = lux_auth_encode_challenge(&chal, wire, sizeof(wire));
            if (wlen > 0) {
                Serial.printf("[ESP32S3] AUTH_CHALLENGE_TX to=0x%04X nonce=0x%08lX\n",
                              g_clue_node_id, (unsigned long)(chal.nonce & 0xFFFFFFFFULL));
                send_ble_mesh_frame(g_clue_node_id, LUX_SYM_AUTH_CHALLENGE, wire, (uint8_t)wlen);
            }
        }
    }

    /* Broadcast 64-byte payload (90-byte Lux mesh frame = 5 BLE fragments) every 3500ms */
    if ((now - g_last_tx_ms) >= 3500) {
        g_last_tx_ms = now;
        char payload[66];
        snprintf(payload, sizeof(payload),
                 "ESP32S3_64B_FRAG_SEQ_%04u_ABCDEFGHIJKLMNOPQRSTUVWXYZ_TAIL_OK_END",
                 (unsigned)g_tx_seq);
        send_ble_mesh_frame(LUX_NODE_BROADCAST, SYM_ESP_DATA, (const uint8_t *)payload, 64);
    }

    delay(10);
}
