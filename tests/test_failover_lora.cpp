#include "test_framework.h"
#include "lux/failover.h"
#include "lux/transports/transport_lora.h"
#include <cstring>

struct TransitionRecord {
    uint16_t peer_id;
    lux_bearer_t old_b;
    lux_bearer_t new_b;
    lux_failover_reason_t reason;
    int count;
};

static void record_transition_cb(uint16_t peer_id,
                                 lux_bearer_t old_bearer,
                                 lux_bearer_t new_bearer,
                                 lux_failover_reason_t reason,
                                 void *user_ctx) {
    auto *rec = static_cast<TransitionRecord *>(user_ctx);
    rec->peer_id = peer_id;
    rec->old_b = old_bearer;
    rec->new_b = new_bearer;
    rec->reason = reason;
    rec->count++;
}

TEST_CASE("failover_espnow_to_wifi_on_timeout_and_low_rssi_to_lora") {
    lux_failover_mgr_t mgr;
    lux_failover_config_t cfg = lux_failover_default_config();
    cfg.espnow_local_available = true;
    cfg.wifi_local_available   = true;
    cfg.lora_local_available   = true;
    lux_failover_init(&mgr, &cfg);

    TransitionRecord rec{};
    lux_failover_set_callback(&mgr, record_transition_cb, &rec);

    const uint16_t PEER = 0x1010;
    ASSERT_TRUE(lux_failover_register_peer(&mgr, PEER, LUX_BEARER_MASK_ALL, 1000));
    ASSERT_EQ(lux_failover_select_bearer(&mgr, PEER), LUX_BEARER_ESPNOW);

    /* Healthy ESP-NOW heartbeat at -60 dBm keeps Tier 1 */
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -60, 1500), LUX_BEARER_ESPNOW);

    /* Low RSSI (-85 dBm < -82 dBm) demotes immediately to Tier 2 Wi-Fi UDP */
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -85, 2000), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(rec.new_b, LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(rec.reason, LUX_FAILOVER_REASON_ESPNOW_LOW_RSSI);

    /* Wi-Fi UDP heartbeat keeps Tier 2 alive */
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_WIFI_UDP, -55, 3000), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(lux_failover_evaluate_peer(&mgr, PEER, 8000), LUX_BEARER_WIFI_UDP);

    /* Wi-Fi UDP timeout (>= 6000ms after 3000 -> at 9000ms) demotes to Tier 3 LoRa */
    ASSERT_EQ(lux_failover_evaluate_peer(&mgr, PEER, 9000), LUX_BEARER_LORA);
    ASSERT_EQ(rec.old_b, LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(rec.new_b, LUX_BEARER_LORA);
    ASSERT_EQ(rec.reason, LUX_FAILOVER_REASON_WIFI_TIMEOUT);
}

TEST_CASE("failover_espnow_timeout_and_hysteresis_promotion_no_flapping") {
    lux_failover_mgr_t mgr;
    lux_failover_config_t cfg = lux_failover_default_config();
    cfg.espnow_local_available = true;
    cfg.wifi_local_available   = true;
    cfg.lora_local_available   = true;
    lux_failover_init(&mgr, &cfg);

    TransitionRecord rec{};
    lux_failover_set_callback(&mgr, record_transition_cb, &rec);

    const uint16_t PEER = 0x2020;
    ASSERT_TRUE(lux_failover_register_peer(&mgr, PEER, LUX_BEARER_MASK_ALL, 1000));
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -58, 1000), LUX_BEARER_ESPNOW);

    /* ESP-NOW silence for 3000ms -> failover to Wi-Fi UDP */
    ASSERT_EQ(lux_failover_evaluate_peer(&mgr, PEER, 4000), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(rec.reason, LUX_FAILOVER_REASON_ESPNOW_TIMEOUT);

    /* Keep Wi-Fi alive while testing ESP-NOW hysteresis */
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_WIFI_UDP, -50, 4500), LUX_BEARER_WIFI_UDP);

    /* 1. RSSI in hysteresis deadband (-75 dBm: above -82 failover, below -72 promote) must NOT promote */
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -75, 5000), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -75, 6500), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -75, 8500), LUX_BEARER_WIFI_UDP);

    /* 2. Strong RSSI (-65 dBm >= -72), but < debounce window (3000ms) -> must NOT promote yet */
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_WIFI_UDP, -50, 8800), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -65, 9000), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -65, 10000), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -65, 11000), LUX_BEARER_WIFI_UDP);

    /* 3. A single dip below promote threshold resets streak (prevents flapping) */
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -78, 11500), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -65, 12000), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_WIFI_UDP, -50, 12500), LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -65, 13500), LUX_BEARER_WIFI_UDP);

    /* 4. Sustained >= 3 healthy heartbeats over >= 3000ms (12000 -> 15000) promotes cleanly back to ESP-NOW */
    ASSERT_EQ(lux_failover_on_heartbeat(&mgr, PEER, LUX_BEARER_ESPNOW, -64, 15000), LUX_BEARER_ESPNOW);
    ASSERT_EQ(rec.old_b, LUX_BEARER_WIFI_UDP);
    ASSERT_EQ(rec.new_b, LUX_BEARER_ESPNOW);
    ASSERT_EQ(rec.reason, LUX_FAILOVER_REASON_PROMOTE_ESPNOW);
}

/* ── LoRa HAL Honesty & Mock Hardware Binding Tests ─────────────────── */
struct MockLoraRadio {
    bool ready;
    uint8_t last_tx[LUX_LORA_MAX_PACKET_SIZE];
    size_t last_tx_len;
    int8_t rx_rssi;
    int8_t rx_snr;
};

static bool mock_lora_init(const lux_lora_config_t *, void *ctx) {
    auto *r = static_cast<MockLoraRadio *>(ctx);
    r->ready = true;
    return true;
}
static void mock_lora_deinit(void *ctx) {
    auto *r = static_cast<MockLoraRadio *>(ctx);
    r->ready = false;
}
static bool mock_lora_is_ready(void *ctx) {
    return static_cast<MockLoraRadio *>(ctx)->ready;
}
static int mock_lora_tx(const uint8_t *buf, size_t len, void *ctx) {
    auto *r = static_cast<MockLoraRadio *>(ctx);
    if (!r->ready || len > sizeof(r->last_tx)) return LUX_ERR_TRANSPORT;
    std::memcpy(r->last_tx, buf, len);
    r->last_tx_len = len;
    return static_cast<int>(len);
}
static int mock_lora_rx(uint8_t *buf, size_t max_len, int8_t *rssi, int8_t *snr, void *ctx) {
    auto *r = static_cast<MockLoraRadio *>(ctx);
    if (!r->ready || r->last_tx_len == 0 || r->last_tx_len > max_len) return 0;
    std::memcpy(buf, r->last_tx, r->last_tx_len);
    if (rssi) *rssi = r->rx_rssi;
    if (snr) *snr = r->rx_snr;
    size_t n = r->last_tx_len;
    r->last_tx_len = 0;
    return static_cast<int>(n);
}

TEST_CASE("lora_hal_honest_no_hardware_and_bounded_radio_ops") {
    lux_lora_unregister_radio();

    /* Without hardware registered, init/is_available must be false and TX/RX must return LUX_ERR_NO_HARDWARE */
    ASSERT_FALSE(lux_transport_lora.init(nullptr));
    ASSERT_FALSE(lux_transport_lora.is_available());
    const uint8_t payload[8] = {1,2,3,4,5,6,7,8};
    uint8_t rx_buf[32];
    uint16_t src = 0;
    ASSERT_EQ(lux_transport_lora.send(payload, sizeof(payload), 0x1234), LUX_ERR_NO_HARDWARE);
    ASSERT_EQ(lux_transport_lora.broadcast(payload, sizeof(payload)), LUX_ERR_NO_HARDWARE);
    ASSERT_EQ(lux_transport_lora.receive(rx_buf, sizeof(rx_buf), &src), LUX_ERR_NO_HARDWARE);
    ASSERT_EQ(lux_lora_get_last_status(), LUX_ERR_NO_HARDWARE);

    /* Register mock SX1262 backend */
    MockLoraRadio radio{};
    radio.rx_rssi = -98;
    radio.rx_snr  = 7;
    lux_lora_radio_ops_t ops = {
        "MockSX1262",
        mock_lora_init,
        mock_lora_deinit,
        mock_lora_is_ready,
        mock_lora_tx,
        mock_lora_rx
    };
    lux_lora_register_radio(&ops, &radio);
    lux_lora_config_t cfg = lux_lora_default_config();
    cfg.radio_ops = &ops;
    cfg.radio_ctx = &radio;
    ASSERT_TRUE(lux_transport_lora.init(&cfg));
    ASSERT_TRUE(lux_transport_lora.is_available());

    /* Bounded TX/RX succeeds and populates RSSI/SNR */
    ASSERT_EQ(lux_transport_lora.send(payload, sizeof(payload), 0x1234), 8);
    ASSERT_EQ(lux_transport_lora.receive(rx_buf, sizeof(rx_buf), &src), 8);
    ASSERT_MEM_EQ(rx_buf, payload, sizeof(payload));
    ASSERT_EQ(lux_lora_get_last_rssi(), -98);
    ASSERT_EQ(lux_lora_get_last_snr(), 7);

    /* Oversized packet (> LUX_LORA_MAX_PACKET_SIZE) must be rejected */
    uint8_t huge[LUX_LORA_MAX_PACKET_SIZE + 1];
    std::memset(huge, 0xAA, sizeof(huge));
    ASSERT_TRUE(lux_transport_lora.send(huge, sizeof(huge), 0x1234) < 0);

    /* Detaching radio restores honest LUX_ERR_NO_HARDWARE */
    lux_lora_unregister_radio();
    ASSERT_FALSE(lux_transport_lora.is_available());
    ASSERT_EQ(lux_transport_lora.send(payload, sizeof(payload), 0x1234), LUX_ERR_NO_HARDWARE);
}
