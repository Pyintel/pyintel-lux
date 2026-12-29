/**
 * Pyintel Lux — ESP-NOW P2P Wireless Transport Driver
 * Zero-router, peer-to-peer 802.11 frame transport for ESP32 and ESP8266.
 *
 * Features:
 *  - Per-packet real RSSI capture from hardware rx_ctrl (ESP-IDF v5 / Arduino-ESP32 v3)
 *  - Thread-safe static RX ring buffer (portMUX critical sections on ESP32)
 *  - Static zero-heap unicast peer table with optional 16-byte LMK encryption
 */

#ifndef LUX_TRANSPORT_ESPNOW_H
#define LUX_TRANSPORT_ESPNOW_H

#include "../transport.h"

#define LUX_ESPNOW_MAX_PEERS     16
#define LUX_ESPNOW_LMK_LEN       16
#define LUX_ESPNOW_MAX_PKT_LEN   250
#define LUX_ESPNOW_RSSI_UNKNOWN  ((int8_t)-127)

/**
 * Unicast peer entry stored in the static ESP-NOW peer table (zero-heap).
 */
typedef struct {
    uint16_t node_id;
    uint8_t  mac[6];
    uint8_t  channel;
    bool     encrypted;
    int8_t   last_rssi;
    bool     active;
} lux_espnow_peer_t;

#ifdef __cplusplus
extern "C" {
#endif

extern lux_transport_t lux_transport_espnow;

/**
 * Set the 16-byte ESP-NOW Primary Master Key (PMK).
 * Must be called before registering encrypted unicast peers with an LMK.
 */
bool lux_espnow_set_pmk(const uint8_t pmk[LUX_ESPNOW_LMK_LEN]);

/**
 * Register or update a unicast ESP-NOW peer in both the static peer table
 * and the ESP-NOW driver (esp_now_add_peer / esp_now_mod_peer).
 *
 * @param node_id  16-bit Lux node ID (must not be 0x0000 or 0xFFFF).
 * @param mac      6-byte peer MAC address (must not be all-zero or broadcast).
 * @param lmk      Optional 16-byte Local Master Key for CCMP encryption, or NULL.
 * @param channel  Wi-Fi channel (0 = current interface channel, 1-14 = explicit).
 * @return true on success, false on invalid arguments, full table, or driver error.
 */
bool lux_espnow_register_peer(uint16_t node_id, const uint8_t mac[6],
                              const uint8_t *lmk, uint8_t channel);

/**
 * Remove a unicast ESP-NOW peer from the static table and ESP-NOW driver.
 */
bool lux_espnow_remove_peer(uint16_t node_id);

/**
 * Check whether a unicast peer is registered for node_id.
 */
bool lux_espnow_has_peer(uint16_t node_id);

/**
 * Copy peer metadata (MAC, channel, encryption flag, last RSSI) for node_id.
 */
bool lux_espnow_get_peer(uint16_t node_id, lux_espnow_peer_t *out_peer);

/**
 * Return the number of active unicast peers in the static peer table.
 */
uint8_t lux_espnow_peer_count(void);

/**
 * Return the real per-packet RSSI (in dBm) of the most recently dequeued
 * ESP-NOW packet, or LUX_ESPNOW_RSSI_UNKNOWN (-127) if none observed.
 */
int8_t lux_espnow_get_last_rssi(void);

/**
 * Query the last observed real per-packet RSSI (in dBm) for a specific peer.
 */
bool lux_espnow_get_peer_rssi(uint16_t node_id, int8_t *out_rssi);

/**
 * Copy the 6-byte source MAC address of the most recently dequeued packet.
 */
bool lux_espnow_get_last_src_mac(uint8_t out_mac[6]);

/**
 * Set the ESP-NOW operating Wi-Fi channel (1-14).
 */
bool lux_espnow_set_channel(uint8_t channel);

#ifdef __cplusplus
}
#endif

#endif /* LUX_TRANSPORT_ESPNOW_H */
