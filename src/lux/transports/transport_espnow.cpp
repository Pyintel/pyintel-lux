/**
 * Pyintel Lux — ESP-NOW P2P Wireless Transport Implementation
 */

#include "transport_espnow.h"
#include <string.h>

#if defined(ESP32)

#include "../mesh.h"
#include <WiFi.h>
#include <esp_idf_version.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>

#if (defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3) || \
    (defined(ESP_IDF_VERSION_MAJOR) && ESP_IDF_VERSION_MAJOR >= 5)
#define LUX_ESPNOW_RECV_V3 1
#else
#define LUX_ESPNOW_RECV_V3 0
#endif

#define ESPNOW_QUEUE_SIZE 16

typedef struct {
    uint8_t  data[LUX_ESPNOW_MAX_PKT_LEN];
    uint16_t len;
    uint8_t  src_mac[6];
    int8_t   rssi;
} espnow_packet_t;

static espnow_packet_t   s_espnow_queue[ESPNOW_QUEUE_SIZE];
static uint8_t           s_queue_head = 0;
static uint8_t           s_queue_tail = 0;
static uint8_t           s_queue_count = 0;
static portMUX_TYPE      s_rx_mux = portMUX_INITIALIZER_UNLOCKED;

static lux_espnow_peer_t s_peers[LUX_ESPNOW_MAX_PEERS];
static portMUX_TYPE      s_peer_mux = portMUX_INITIALIZER_UNLOCKED;

static bool              s_espnow_initialized = false;
static uint8_t           s_espnow_channel = 1;
static int8_t            s_last_rx_rssi = LUX_ESPNOW_RSSI_UNKNOWN;
static uint8_t           s_last_src_mac[6] = {0, 0, 0, 0, 0, 0};
static bool              s_has_last_src_mac = false;
static const uint8_t     s_bcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static bool mac_is_zero(const uint8_t mac[6]) {
    return (uint8_t)(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

static bool mac_is_broadcast(const uint8_t mac[6]) {
    return (uint8_t)(mac[0] & mac[1] & mac[2] & mac[3] & mac[4] & mac[5]) == 0xFF;
}

static bool mac_in_use_by_other(const uint8_t mac[6], int skip_index) {
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (i != skip_index && s_peers[i].active &&
            memcmp(s_peers[i].mac, mac, 6) == 0) {
            return true;
        }
    }
    return false;
}

static void enqueue_rx_packet(const uint8_t *src_mac, const uint8_t *data,
                              int data_len, int8_t rssi) {
    if (!data || data_len <= 0 || data_len > LUX_ESPNOW_MAX_PKT_LEN) return;

    portENTER_CRITICAL(&s_rx_mux);
    if (s_queue_count < ESPNOW_QUEUE_SIZE) {
        espnow_packet_t *slot = &s_espnow_queue[s_queue_head];
        memcpy(slot->data, data, (size_t)data_len);
        slot->len = (uint16_t)data_len;
        if (src_mac) {
            memcpy(slot->src_mac, src_mac, 6);
        } else {
            memset(slot->src_mac, 0, 6);
        }
        slot->rssi = rssi;
        s_queue_head = (uint8_t)((s_queue_head + 1U) % ESPNOW_QUEUE_SIZE);
        s_queue_count++;
    }
    portEXIT_CRITICAL(&s_rx_mux);
}

#if LUX_ESPNOW_RECV_V3
static void on_esp_now_recv(const esp_now_recv_info_t *info, const uint8_t *data, int data_len) {
    const uint8_t *src_mac = (info && info->src_addr) ? info->src_addr : NULL;
    int8_t pkt_rssi = LUX_ESPNOW_RSSI_UNKNOWN;
    if (info && info->rx_ctrl) {
        int raw_rssi = info->rx_ctrl->rssi;
        if (raw_rssi < -127) raw_rssi = -127;
        if (raw_rssi > 127)  raw_rssi = 127;
        pkt_rssi = (int8_t)raw_rssi;
    }
    enqueue_rx_packet(src_mac, data, data_len, pkt_rssi);
}
#else
static void on_esp_now_recv(const uint8_t *mac_addr, const uint8_t *data, int data_len) {
    enqueue_rx_packet(mac_addr, data, data_len, LUX_ESPNOW_RSSI_UNKNOWN);
}
#endif

static bool espnow_init(void *config) {
    (void)config;
    if (s_espnow_initialized) return true;

    if (WiFi.getMode() == WIFI_OFF) {
        WiFi.mode(WIFI_STA);
    }

    if (WiFi.status() != WL_CONNECTED) {
        WiFi.disconnect();
        esp_wifi_set_channel(s_espnow_channel, WIFI_SECOND_CHAN_NONE);
    } else {
        uint8_t primary = 0;
        wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
        if (esp_wifi_get_channel(&primary, &second) == ESP_OK && primary >= 1 && primary <= 14) {
            s_espnow_channel = primary;
        }
    }

    if (esp_now_init() != ESP_OK) {
        return false;
    }

    esp_now_peer_info_t peer_info;
    memset(&peer_info, 0, sizeof(peer_info));
    memcpy(peer_info.peer_addr, s_bcast_mac, 6);
    peer_info.channel = 0; /* Use current interface channel for Wi-Fi coexistence */
    peer_info.ifidx   = WIFI_IF_STA;
    peer_info.encrypt = false;

    esp_err_t peer_err = esp_now_is_peer_exist(s_bcast_mac)
                             ? esp_now_mod_peer(&peer_info)
                             : esp_now_add_peer(&peer_info);
    if (peer_err != ESP_OK) {
        esp_now_deinit();
        return false;
    }

    if (esp_now_register_recv_cb(on_esp_now_recv) != ESP_OK) {
        esp_now_deinit();
        return false;
    }

    portENTER_CRITICAL(&s_rx_mux);
    s_queue_head = 0;
    s_queue_tail = 0;
    s_queue_count = 0;
    portEXIT_CRITICAL(&s_rx_mux);

    portENTER_CRITICAL(&s_peer_mux);
    memset(s_peers, 0, sizeof(s_peers));
    portEXIT_CRITICAL(&s_peer_mux);

    s_last_rx_rssi = LUX_ESPNOW_RSSI_UNKNOWN;
    memset(s_last_src_mac, 0, sizeof(s_last_src_mac));
    s_has_last_src_mac = false;
    s_espnow_initialized = true;
    return true;
}

static bool espnow_is_available(void) {
    return s_espnow_initialized;
}

bool lux_espnow_set_pmk(const uint8_t pmk[LUX_ESPNOW_LMK_LEN]) {
    if (!s_espnow_initialized || !pmk) return false;
    return (esp_now_set_pmk(pmk) == ESP_OK);
}

bool lux_espnow_set_channel(uint8_t channel) {
    if (channel < 1 || channel > 14) return false;
    s_espnow_channel = channel;
    if (s_espnow_initialized && WiFi.status() != WL_CONNECTED) {
        return (esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE) == ESP_OK);
    }
    return true;
}

bool lux_espnow_register_peer(uint16_t node_id, const uint8_t mac[6],
                              const uint8_t *lmk, uint8_t channel) {
    if (!s_espnow_initialized) return false;
    if (node_id == LUX_NODE_INVALID || node_id == LUX_NODE_BROADCAST) return false;
    if (!mac || mac_is_zero(mac) || mac_is_broadcast(mac)) return false;
    if (channel > 14) return false;

    int existing_idx = -1;
    int free_idx = -1;
    uint8_t old_mac[6] = {0, 0, 0, 0, 0, 0};
    bool mac_changed = false;
    bool del_old_mac = false;

    portENTER_CRITICAL(&s_peer_mux);
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active) {
            if (s_peers[i].node_id == node_id) {
                existing_idx = i;
                if (memcmp(s_peers[i].mac, mac, 6) != 0) {
                    memcpy(old_mac, s_peers[i].mac, 6);
                    mac_changed = true;
                    del_old_mac = !mac_in_use_by_other(old_mac, i);
                }
                break;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    portEXIT_CRITICAL(&s_peer_mux);

    int target_idx = (existing_idx >= 0) ? existing_idx : free_idx;
    if (target_idx < 0) return false;

    esp_now_peer_info_t peer_info;
    memset(&peer_info, 0, sizeof(peer_info));
    memcpy(peer_info.peer_addr, mac, 6);
    peer_info.channel = channel;
    peer_info.ifidx   = WIFI_IF_STA;
    if (lmk != NULL) {
        peer_info.encrypt = true;
        memcpy(peer_info.lmk, lmk, LUX_ESPNOW_LMK_LEN);
    } else {
        peer_info.encrypt = false;
    }

    esp_err_t err = esp_now_is_peer_exist(mac)
                        ? esp_now_mod_peer(&peer_info)
                        : esp_now_add_peer(&peer_info);
    if (err != ESP_OK) {
        return false;
    }

    if (mac_changed && del_old_mac && esp_now_is_peer_exist(old_mac)) {
        esp_now_del_peer(old_mac);
    }

    portENTER_CRITICAL(&s_peer_mux);
    s_peers[target_idx].node_id   = node_id;
    memcpy(s_peers[target_idx].mac, mac, 6);
    s_peers[target_idx].channel   = channel;
    s_peers[target_idx].encrypted = (lmk != NULL);
    if (existing_idx < 0) {
        s_peers[target_idx].last_rssi = LUX_ESPNOW_RSSI_UNKNOWN;
    }
    s_peers[target_idx].active    = true;
    portEXIT_CRITICAL(&s_peer_mux);

    return true;
}

bool lux_espnow_remove_peer(uint16_t node_id) {
    if (!s_espnow_initialized || node_id == LUX_NODE_INVALID || node_id == LUX_NODE_BROADCAST) {
        return false;
    }

    uint8_t mac_to_del[6] = {0, 0, 0, 0, 0, 0};
    bool found = false;
    bool should_del_driver = false;

    portENTER_CRITICAL(&s_peer_mux);
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == node_id) {
            memcpy(mac_to_del, s_peers[i].mac, 6);
            should_del_driver = !mac_in_use_by_other(mac_to_del, i);
            memset(&s_peers[i], 0, sizeof(s_peers[i]));
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_peer_mux);

    if (found && should_del_driver && esp_now_is_peer_exist(mac_to_del)) {
        esp_now_del_peer(mac_to_del);
    }
    return found;
}

bool lux_espnow_has_peer(uint16_t node_id) {
    bool found = false;
    portENTER_CRITICAL(&s_peer_mux);
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == node_id) {
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_peer_mux);
    return found;
}

bool lux_espnow_get_peer(uint16_t node_id, lux_espnow_peer_t *out_peer) {
    if (!out_peer) return false;
    bool found = false;
    portENTER_CRITICAL(&s_peer_mux);
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == node_id) {
            *out_peer = s_peers[i];
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_peer_mux);
    return found;
}

uint8_t lux_espnow_peer_count(void) {
    uint8_t count = 0;
    portENTER_CRITICAL(&s_peer_mux);
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active) count++;
    }
    portEXIT_CRITICAL(&s_peer_mux);
    return count;
}

int8_t lux_espnow_get_last_rssi(void) {
    return s_last_rx_rssi;
}

bool lux_espnow_get_peer_rssi(uint16_t node_id, int8_t *out_rssi) {
    if (!out_rssi) return false;
    bool found = false;
    portENTER_CRITICAL(&s_peer_mux);
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == node_id) {
            *out_rssi = s_peers[i].last_rssi;
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_peer_mux);
    return found;
}

bool lux_espnow_get_last_src_mac(uint8_t out_mac[6]) {
    if (!out_mac || !s_has_last_src_mac) return false;
    memcpy(out_mac, s_last_src_mac, 6);
    return true;
}

static void update_peer_rssi_locked(uint16_t node_id, int8_t rssi) {
    if (rssi == LUX_ESPNOW_RSSI_UNKNOWN) return;
    portENTER_CRITICAL(&s_peer_mux);
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == node_id) {
            s_peers[i].last_rssi = rssi;
            break;
        }
    }
    portEXIT_CRITICAL(&s_peer_mux);
}

static int espnow_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    if (!s_espnow_initialized || !buf || len == 0 || len > LUX_ESPNOW_MAX_PKT_LEN) {
        return -1;
    }

    if (dst_node == LUX_NODE_BROADCAST) {
        esp_err_t err = esp_now_send(s_bcast_mac, buf, len);
        return (err == ESP_OK) ? (int)len : -1;
    }

    uint8_t target_mac[6] = {0, 0, 0, 0, 0, 0};
    bool found = false;

    portENTER_CRITICAL(&s_peer_mux);
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == dst_node) {
            memcpy(target_mac, s_peers[i].mac, 6);
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_peer_mux);

    if (!found) {
        return -1;
    }

    esp_err_t err = esp_now_send(target_mac, buf, len);
    return (err == ESP_OK) ? (int)len : -1;
}

static int espnow_broadcast(const uint8_t *buf, size_t len) {
    return espnow_send(buf, len, LUX_NODE_BROADCAST);
}

static int espnow_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    if (!s_espnow_initialized || !buf || max_len == 0) return 0;

    uint8_t src_mac[6] = {0, 0, 0, 0, 0, 0};
    int8_t  pkt_rssi = LUX_ESPNOW_RSSI_UNKNOWN;
    size_t  pkt_len = 0;
    bool    has_pkt = false;
    bool    oversized = false;

    portENTER_CRITICAL(&s_rx_mux);
    if (s_queue_count > 0) {
        const espnow_packet_t *slot = &s_espnow_queue[s_queue_tail];
        pkt_len = slot->len;
        if (pkt_len <= max_len) {
            memcpy(buf, slot->data, pkt_len);
            memcpy(src_mac, slot->src_mac, 6);
            pkt_rssi = slot->rssi;
            has_pkt = true;
        } else {
            oversized = true;
        }
        s_queue_tail = (uint8_t)((s_queue_tail + 1U) % ESPNOW_QUEUE_SIZE);
        s_queue_count--;
    }
    portEXIT_CRITICAL(&s_rx_mux);

    if (!has_pkt || oversized) return 0;

    s_last_rx_rssi = pkt_rssi;
    if (!mac_is_zero(src_mac)) {
        memcpy(s_last_src_mac, src_mac, 6);
        s_has_last_src_mac = true;
    } else {
        s_has_last_src_mac = false;
    }

    if (pkt_len >= LUX_MESH_HEADER_SIZE) {
        lux_mesh_envelope_t env;
        memcpy(&env, buf, sizeof(env));
        if (env.sync[0] == LUX_MESH_SYNC_0 && env.sync[1] == LUX_MESH_SYNC_1) {
            if (src_node) {
                *src_node = env.src_node;
            }
            if (env.src_node != LUX_NODE_INVALID && env.src_node != LUX_NODE_BROADCAST) {
                if (!lux_espnow_has_peer(env.src_node) &&
                    s_has_last_src_mac && !mac_is_broadcast(src_mac)) {
                    lux_espnow_register_peer(env.src_node, src_mac, NULL, 0);
                }
                update_peer_rssi_locked(env.src_node, pkt_rssi);
            }
        }
    }

    return (int)pkt_len;
}

static int8_t espnow_get_rssi(void) {
    if (s_last_rx_rssi != LUX_ESPNOW_RSSI_UNKNOWN) {
        return s_last_rx_rssi;
    }
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return ap_info.rssi;
    }
    return LUX_ESPNOW_RSSI_UNKNOWN;
}

static void espnow_deinit(void) {
    if (!s_espnow_initialized) return;

    esp_now_unregister_recv_cb();
    esp_now_deinit();

    portENTER_CRITICAL(&s_rx_mux);
    s_queue_head = 0;
    s_queue_tail = 0;
    s_queue_count = 0;
    portEXIT_CRITICAL(&s_rx_mux);

    portENTER_CRITICAL(&s_peer_mux);
    memset(s_peers, 0, sizeof(s_peers));
    portEXIT_CRITICAL(&s_peer_mux);

    s_last_rx_rssi = LUX_ESPNOW_RSSI_UNKNOWN;
    memset(s_last_src_mac, 0, sizeof(s_last_src_mac));
    s_has_last_src_mac = false;
    s_espnow_initialized = false;
}

#elif defined(ESP8266)

#include "../mesh.h"
#include <ESP8266WiFi.h>
#include <espnow.h>

#define ESPNOW_QUEUE_SIZE 4
#define ESPNOW_8266_MAX_PKT_LEN 160

typedef struct {
    uint8_t  data[ESPNOW_8266_MAX_PKT_LEN];
    uint16_t len;
    uint8_t  src_mac[6];
} espnow_packet_t;

static espnow_packet_t   s_espnow_queue[ESPNOW_QUEUE_SIZE];
static volatile uint8_t  s_queue_head = 0;
static volatile uint8_t  s_queue_tail = 0;
static volatile uint8_t  s_queue_count = 0;
static lux_espnow_peer_t s_peers[LUX_ESPNOW_MAX_PEERS];
static bool              s_espnow_initialized = false;
static uint8_t           s_espnow_channel = 1;
static uint8_t           s_last_src_mac[6] = {0, 0, 0, 0, 0, 0};
static bool              s_has_last_src_mac = false;
static uint8_t           s_bcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static bool mac_is_zero(const uint8_t mac[6]) {
    return (uint8_t)(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

static bool mac_is_broadcast(const uint8_t mac[6]) {
    return (uint8_t)(mac[0] & mac[1] & mac[2] & mac[3] & mac[4] & mac[5]) == 0xFF;
}

static void on_esp_now_recv_8266(uint8_t *mac_addr, uint8_t *data, uint8_t data_len) {
    if (!data || data_len == 0 || data_len > ESPNOW_8266_MAX_PKT_LEN) return;

    noInterrupts();
    if (s_queue_count < ESPNOW_QUEUE_SIZE) {
        uint8_t head = s_queue_head;
        memcpy(s_espnow_queue[head].data, data, data_len);
        s_espnow_queue[head].len = data_len;
        if (mac_addr) {
            memcpy(s_espnow_queue[head].src_mac, mac_addr, 6);
        } else {
            memset(s_espnow_queue[head].src_mac, 0, 6);
        }
        s_queue_head = (uint8_t)((head + 1U) % ESPNOW_QUEUE_SIZE);
        s_queue_count++;
    }
    interrupts();
}

static bool espnow_init(void *config) {
    (void)config;
    if (s_espnow_initialized) return true;

    WiFi.mode(WIFI_STA);
    if (esp_now_init() != 0) return false;

    esp_now_set_self_role(ESP_NOW_ROLE_COMBO);
    esp_now_add_peer(s_bcast_mac, ESP_NOW_ROLE_COMBO, s_espnow_channel, NULL, 0);
    esp_now_register_recv_cb(on_esp_now_recv_8266);

    noInterrupts();
    s_queue_head = 0;
    s_queue_tail = 0;
    s_queue_count = 0;
    interrupts();

    memset(s_peers, 0, sizeof(s_peers));
    memset(s_last_src_mac, 0, sizeof(s_last_src_mac));
    s_has_last_src_mac = false;
    s_espnow_initialized = true;
    return true;
}

static bool espnow_is_available(void) {
    return s_espnow_initialized;
}

bool lux_espnow_set_pmk(const uint8_t pmk[LUX_ESPNOW_LMK_LEN]) {
    if (!s_espnow_initialized || !pmk) return false;
    return (esp_now_set_kok((uint8_t *)pmk, LUX_ESPNOW_LMK_LEN) == 0);
}

bool lux_espnow_set_channel(uint8_t channel) {
    if (channel < 1 || channel > 14) return false;
    s_espnow_channel = channel;
    return true;
}

bool lux_espnow_register_peer(uint16_t node_id, const uint8_t mac[6],
                              const uint8_t *lmk, uint8_t channel) {
    if (!s_espnow_initialized) return false;
    if (node_id == LUX_NODE_INVALID || node_id == LUX_NODE_BROADCAST) return false;
    if (!mac || mac_is_zero(mac) || mac_is_broadcast(mac)) return false;
    if (channel > 14) return false;

    int existing_idx = -1;
    int free_idx = -1;
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active) {
            if (s_peers[i].node_id == node_id) {
                existing_idx = i;
                break;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    int target_idx = (existing_idx >= 0) ? existing_idx : free_idx;
    if (target_idx < 0) return false;

    uint8_t mac_copy[6];
    memcpy(mac_copy, mac, 6);
    uint8_t lmk_copy[LUX_ESPNOW_LMK_LEN];
    uint8_t *lmk_ptr = NULL;
    uint8_t lmk_len = 0;
    if (lmk) {
        memcpy(lmk_copy, lmk, LUX_ESPNOW_LMK_LEN);
        lmk_ptr = lmk_copy;
        lmk_len = LUX_ESPNOW_LMK_LEN;
    }

    uint8_t ch = (channel == 0) ? s_espnow_channel : channel;
    if (esp_now_is_peer_exist(mac_copy) > 0) {
        esp_now_del_peer(mac_copy);
    }
    if (esp_now_add_peer(mac_copy, ESP_NOW_ROLE_COMBO, ch, lmk_ptr, lmk_len) != 0) {
        return false;
    }

    s_peers[target_idx].node_id   = node_id;
    memcpy(s_peers[target_idx].mac, mac, 6);
    s_peers[target_idx].channel   = ch;
    s_peers[target_idx].encrypted = (lmk != NULL);
    if (existing_idx < 0) {
        s_peers[target_idx].last_rssi = LUX_ESPNOW_RSSI_UNKNOWN;
    }
    s_peers[target_idx].active = true;
    return true;
}

bool lux_espnow_remove_peer(uint16_t node_id) {
    if (!s_espnow_initialized || node_id == LUX_NODE_INVALID || node_id == LUX_NODE_BROADCAST) {
        return false;
    }
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == node_id) {
            uint8_t mac_copy[6];
            memcpy(mac_copy, s_peers[i].mac, 6);
            memset(&s_peers[i], 0, sizeof(s_peers[i]));
            esp_now_del_peer(mac_copy);
            return true;
        }
    }
    return false;
}

bool lux_espnow_has_peer(uint16_t node_id) {
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == node_id) return true;
    }
    return false;
}

bool lux_espnow_get_peer(uint16_t node_id, lux_espnow_peer_t *out_peer) {
    if (!out_peer) return false;
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == node_id) {
            *out_peer = s_peers[i];
            return true;
        }
    }
    return false;
}

uint8_t lux_espnow_peer_count(void) {
    uint8_t count = 0;
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active) count++;
    }
    return count;
}

int8_t lux_espnow_get_last_rssi(void) {
    return LUX_ESPNOW_RSSI_UNKNOWN;
}

bool lux_espnow_get_peer_rssi(uint16_t node_id, int8_t *out_rssi) {
    if (!out_rssi) return false;
    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == node_id) {
            *out_rssi = s_peers[i].last_rssi;
            return true;
        }
    }
    return false;
}

bool lux_espnow_get_last_src_mac(uint8_t out_mac[6]) {
    if (!out_mac || !s_has_last_src_mac) return false;
    memcpy(out_mac, s_last_src_mac, 6);
    return true;
}

static int espnow_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    if (!s_espnow_initialized || !buf || len == 0 || len > ESPNOW_8266_MAX_PKT_LEN) {
        return -1;
    }

    if (dst_node == LUX_NODE_BROADCAST) {
        int res = esp_now_send(s_bcast_mac, (uint8_t *)buf, (int)len);
        return (res == 0) ? (int)len : -1;
    }

    for (int i = 0; i < LUX_ESPNOW_MAX_PEERS; i++) {
        if (s_peers[i].active && s_peers[i].node_id == dst_node) {
            uint8_t mac_copy[6];
            memcpy(mac_copy, s_peers[i].mac, 6);
            int res = esp_now_send(mac_copy, (uint8_t *)buf, (int)len);
            return (res == 0) ? (int)len : -1;
        }
    }
    return -1;
}

static int espnow_broadcast(const uint8_t *buf, size_t len) {
    return espnow_send(buf, len, LUX_NODE_BROADCAST);
}

static int espnow_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    if (!s_espnow_initialized || !buf || max_len == 0) return 0;

    uint8_t src_mac[6] = {0, 0, 0, 0, 0, 0};
    size_t  pkt_len = 0;
    bool    has_pkt = false;
    bool    oversized = false;

    noInterrupts();
    if (s_queue_count > 0) {
        const espnow_packet_t *slot = &s_espnow_queue[s_queue_tail];
        pkt_len = slot->len;
        if (pkt_len <= max_len) {
            memcpy(buf, slot->data, pkt_len);
            memcpy(src_mac, slot->src_mac, 6);
            has_pkt = true;
        } else {
            oversized = true;
        }
        s_queue_tail = (uint8_t)((s_queue_tail + 1U) % ESPNOW_QUEUE_SIZE);
        s_queue_count--;
    }
    interrupts();

    if (!has_pkt || oversized) return 0;

    if (!mac_is_zero(src_mac)) {
        memcpy(s_last_src_mac, src_mac, 6);
        s_has_last_src_mac = true;
    } else {
        s_has_last_src_mac = false;
    }

    if (pkt_len >= LUX_MESH_HEADER_SIZE) {
        lux_mesh_envelope_t env;
        memcpy(&env, buf, sizeof(env));
        if (env.sync[0] == LUX_MESH_SYNC_0 && env.sync[1] == LUX_MESH_SYNC_1) {
            if (src_node) {
                *src_node = env.src_node;
            }
            if (env.src_node != LUX_NODE_INVALID && env.src_node != LUX_NODE_BROADCAST &&
                !lux_espnow_has_peer(env.src_node) && s_has_last_src_mac && !mac_is_broadcast(src_mac)) {
                lux_espnow_register_peer(env.src_node, src_mac, NULL, 0);
            }
        }
    }

    return (int)pkt_len;
}

static int8_t espnow_get_rssi(void) {
    if (WiFi.status() == WL_CONNECTED) {
        int32_t r = WiFi.RSSI();
        if (r < -127) r = -127;
        if (r > 0)    r = LUX_ESPNOW_RSSI_UNKNOWN;
        return (int8_t)r;
    }
    return LUX_ESPNOW_RSSI_UNKNOWN;
}

static void espnow_deinit(void) {
    if (!s_espnow_initialized) return;
    esp_now_deinit();
    memset(s_peers, 0, sizeof(s_peers));
    s_has_last_src_mac = false;
    s_espnow_initialized = false;
}

#else

/* Stubs for non-ESP platforms (host tests, AVR, nRF52, RP2040, etc.) */
static bool espnow_init(void *config) { (void)config; return false; }
static bool espnow_is_available(void) { return false; }
static int espnow_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    (void)buf; (void)len; (void)dst_node; return -1;
}
static int espnow_broadcast(const uint8_t *buf, size_t len) {
    (void)buf; (void)len; return -1;
}
static int espnow_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    (void)buf; (void)max_len; (void)src_node; return 0;
}
static int8_t espnow_get_rssi(void) { return LUX_ESPNOW_RSSI_UNKNOWN; }
static void espnow_deinit(void) {}

bool lux_espnow_set_pmk(const uint8_t pmk[LUX_ESPNOW_LMK_LEN]) {
    (void)pmk; return false;
}
bool lux_espnow_register_peer(uint16_t node_id, const uint8_t mac[6],
                              const uint8_t *lmk, uint8_t channel) {
    (void)node_id; (void)mac; (void)lmk; (void)channel; return false;
}
bool lux_espnow_remove_peer(uint16_t node_id) { (void)node_id; return false; }
bool lux_espnow_has_peer(uint16_t node_id) { (void)node_id; return false; }
bool lux_espnow_get_peer(uint16_t node_id, lux_espnow_peer_t *out_peer) {
    (void)node_id; (void)out_peer; return false;
}
uint8_t lux_espnow_peer_count(void) { return 0; }
int8_t lux_espnow_get_last_rssi(void) { return LUX_ESPNOW_RSSI_UNKNOWN; }
bool lux_espnow_get_peer_rssi(uint16_t node_id, int8_t *out_rssi) {
    (void)node_id; (void)out_rssi; return false;
}
bool lux_espnow_get_last_src_mac(uint8_t out_mac[6]) { (void)out_mac; return false; }
bool lux_espnow_set_channel(uint8_t channel) { (void)channel; return false; }

#endif

lux_transport_t lux_transport_espnow = {
    LUX_TRANSPORT_ESPNOW,
    "ESP-NOW",
    espnow_init,
    espnow_is_available,
    espnow_send,
    espnow_broadcast,
    espnow_receive,
    espnow_get_rssi,
    espnow_deinit
};
