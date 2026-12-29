/**
 * Pyintel Lux — Wi-Fi UDP Transport Driver (Tier 2 Failover Bearer)
 * Multi-board LAN unicast/broadcast transport over UDP port 4210.
 * Zero-heap implementation with static peer IP cache and strict bounds checks.
 */

#ifndef LUX_TRANSPORT_WIFI_UDP_H
#define LUX_TRANSPORT_WIFI_UDP_H

#include "../transport.h"

#define LUX_UDP_PORT         4210
#define LUX_UDP_MAX_PKT_LEN  256
#define LUX_UDP_MAX_PEERS    16
#define LUX_UDP_RSSI_UNKNOWN ((int8_t)-127)

typedef struct {
    const char *ssid;
    const char *pass;
    uint16_t    port;
} lux_wifi_udp_config_t;

#ifdef __cplusplus
extern "C" {
#endif

extern lux_transport_t lux_transport_wifi_udp;

/**
 * Register or update a peer's IPv4 address for direct UDP unicast delivery.
 */
bool lux_wifi_udp_register_peer(uint16_t node_id, const uint8_t ipv4[4]);

/**
 * Remove a peer from the static UDP IPv4 cache.
 */
bool lux_wifi_udp_remove_peer(uint16_t node_id);

/**
 * Check whether an IPv4 address is cached for node_id.
 */
bool lux_wifi_udp_has_peer(uint16_t node_id);

/**
 * Return the number of active peers in the static UDP IPv4 cache.
 */
uint8_t lux_wifi_udp_peer_count(void);

#ifdef __cplusplus
}
#endif

#endif /* LUX_TRANSPORT_WIFI_UDP_H */
