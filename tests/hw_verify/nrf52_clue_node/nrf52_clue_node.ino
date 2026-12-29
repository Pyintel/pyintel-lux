/**
 * Pyintel Lux — Live Hardware RF Verification Sketch (Adafruit CLUE nRF52840 on COM7)
 * Verifies:
 *  1. Bidirectional >26B BLE 4.2 fragmented advertising & reassembly (90B Lux mesh frames = 5 frags)
 *  2. Full-frame CRC-16 validation + real Bluefruit Scanner RSSI
 *  3. Live over-the-air PSK challenge-response authentication with ESP32-S3
 */

#include <Arduino.h>
#include <Pyintel_Lux.h>
#include <lux/mesh.h>
#include <lux/auth.h>
#include <lux/transports/transport_ble.h>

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

static void send_ble_mesh_frame(uint16_t dst, uint16_t sym, const uint8_t *payload, uint8_t plen) {
    uint8_t frame[LUX_MESH_MAX_PACKET_SIZE];
    size_t flen = lux_mesh_pack_frame(
        frame, sizeof(frame),
        g_net_hash, g_node_id, dst, LUX_DEFAULT_HOP_LIMIT, 0,
        g_tx_seq++, sym, micros(), LUX_TYPE_BYTES, payload, plen
    );
    if (flen > 0) {
        int rc = lux_transport_ble.broadcast(frame, flen);
        Serial.print("[NRF52] BLE_TX sym=0x");
        Serial.print(sym, HEX);
        Serial.print(" frame_len=");
        Serial.print((unsigned)flen);
        Serial.print(" payload_len=");
        Serial.print((unsigned)plen);
        Serial.print(" frags=");
        Serial.print((unsigned)lux_ble_frag_count(flen));
        Serial.print(" rc=");
        Serial.println(rc);
    }
}

void setup() {
    Serial.begin(115200);
    uint32_t t0 = millis();
    while (!Serial && (millis() - t0) < 3000) {
        delay(10);
    }
    delay(500);

    g_node_id  = lux_generate_node_id();
    g_net_hash = lux_crc32(NET_UUID);
    lux_mesh_core_init(&g_core, g_net_hash, g_node_id);
    lux_auth_init(&g_auth, g_node_id, g_net_hash,
                  (const uint8_t *)NET_PSK, strlen(NET_PSK),
                  ((uint64_t)micros() << 32) ^ g_node_id ^ 0x5A5A5A5AULL);

    Serial.println();
    Serial.print("[NRF52] BOOT node_id=0x");
    Serial.print(g_node_id, HEX);
    Serial.print(" net_hash=0x");
    Serial.println(g_net_hash, HEX);

    bool ble_ok = lux_transport_ble.init(nullptr);
    Serial.print("[NRF52] CHECK ble_init=");
    Serial.print(ble_ok ? 1 : 0);
    Serial.print(" LUX_BLE_HAS_TX=");
    Serial.print(LUX_BLE_HAS_TX);
    Serial.print(" LUX_BLE_HAS_RX=");
    Serial.println(LUX_BLE_HAS_RX);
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
            if (parsed.inner.symbol_id == SYM_ESP_DATA) {
                char head[17] = {0};
                char tail[17] = {0};
                if (parsed.payload && parsed.payload_len >= 16) {
                    memcpy(head, parsed.payload, 16);
                    memcpy(tail, parsed.payload + (parsed.payload_len - 16), 16);
                }
                Serial.print("[NRF52] BLE_RX_OK from=0x");
                Serial.print(parsed.env.src_node, HEX);
                Serial.print(" sym=0x");
                Serial.print(parsed.inner.symbol_id, HEX);
                Serial.print(" seq=");
                Serial.print(parsed.inner.seq_num);
                Serial.print(" frame=");
                Serial.print((unsigned)parsed.total_len);
                Serial.print("B payload=");
                Serial.print((unsigned)parsed.payload_len);
                Serial.print("B rssi=");
                Serial.print((int)rssi);
                Serial.print("dBm head=");
                Serial.print(head);
                Serial.print(" tail=");
                Serial.println(tail);
            } else if (parsed.inner.symbol_id == LUX_SYM_AUTH_CHALLENGE) {
                lux_auth_challenge_t chal;
                if (parsed.payload && lux_auth_decode_challenge(parsed.payload, parsed.payload_len, &chal)) {
                    lux_auth_response_t resp;
                    if (lux_auth_respond_challenge(&g_auth, &chal, &resp) == LUX_AUTH_OK) {
                        uint8_t wire[LUX_AUTH_RESPONSE_WIRE_SIZE];
                        size_t wlen = lux_auth_encode_response(&resp, wire, sizeof(wire));
                        if (wlen > 0) {
                            Serial.print("[NRF52] AUTH_CHALLENGE_RX from=0x");
                            Serial.print(parsed.env.src_node, HEX);
                            Serial.print(" rssi=");
                            Serial.print((int)rssi);
                            Serial.println("dBm -> sending AUTH_RESPONSE");
                            send_ble_mesh_frame(parsed.env.src_node, LUX_SYM_AUTH_RESPONSE, wire, (uint8_t)wlen);
                        }
                    }
                }
            }
        } else if (st != LUX_FRAME_OK) {
            Serial.print("[NRF52] BLE_RX_ERR len=");
            Serial.print(rx_len);
            Serial.print(" status=");
            Serial.print((int)st);
            Serial.print(" rssi=");
            Serial.println((int)rssi);
        }
    }

    /* Broadcast 64-byte payload (90-byte Lux mesh frame = 5 BLE fragments) every 4100ms */
    if ((now - g_last_tx_ms) >= 4100) {
        g_last_tx_ms = now;
        uint8_t payload[64];
        snprintf((char *)payload, sizeof(payload),
                 "NRF52CLUE_64B_FRAG_SEQ_%04u_0123456789_QRSTUVWXYZ_TAIL_OK_END!",
                 (unsigned)g_tx_seq);
        send_ble_mesh_frame(LUX_NODE_BROADCAST, SYM_CLUE_DATA, payload, 64);
    }

    delay(10);
}
