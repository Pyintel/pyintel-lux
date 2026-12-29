/**
 * Pyintel Lux — Wi-Fi UDP Transport Implementation (Tier 2 Failover Bearer)
 * Zero-heap, bounds-checked UDP send/receive with static unicast IPv4 peer cache.
 */

#include "transport_wifi_udp.h"
#include <string.h>

#if defined(ESP32) || defined(ESP8266)

#include "../mesh.h"
#if defined(ESP32)
#include <WiFi.h>
#else
#include <ESP8266WiFi.h>
#endif
#include <WiFiUdp.h>

typedef struct {
    uint16_t node_id;
    uint8_t  ip[4];
    bool     active;
} lux_udp_peer_t;

static WiFiUDP        s_udp;
static bool           s_udp_initialized = false;
static uint16_t       s_udp_port = LUX_UDP_PORT;
static lux_udp_peer_t s_udp_peers[LUX_UDP_MAX_PEERS];

static bool ipv4_is_zero(const uint8_t ip[4]) {
    return (uint8_t)(ip[0] | ip[1] | ip[2] | ip[3]) == 0;
}

static bool ipv4_is_broadcast(const uint8_t ip[4]) {
    return (uint8_t)(ip[0] & ip[1] & ip[2] & ip[3]) == 0xFF;
}

bool lux_wifi_udp_register_peer(uint16_t node_id, const uint8_t ipv4[4]) {
    if (node_id == LUX_NODE_INVALID || node_id == LUX_NODE_BROADCAST) return false;
    if (!ipv4 || ipv4_is_zero(ipv4) || ipv4_is_broadcast(ipv4)) return false;

    int free_idx = -1;
    for (int i = 0; i < LUX_UDP_MAX_PEERS; i++) {
        if (s_udp_peers[i].active) {
            if (s_udp_peers[i].node_id == node_id) {
                memcpy(s_udp_peers[i].ip, ipv4, 4);
                return true;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    if (free_idx < 0) return false;

    s_udp_peers[free_idx].node_id = node_id;
    memcpy(s_udp_peers[free_idx].ip, ipv4, 4);
    s_udp_peers[free_idx].active = true;
    return true;
}

bool lux_wifi_udp_remove_peer(uint16_t node_id) {
    if (node_id == LUX_NODE_INVALID || node_id == LUX_NODE_BROADCAST) return false;
    for (int i = 0; i < LUX_UDP_MAX_PEERS; i++) {
        if (s_udp_peers[i].active && s_udp_peers[i].node_id == node_id) {
            memset(&s_udp_peers[i], 0, sizeof(s_udp_peers[i]));
            return true;
        }
    }
    return false;
}

bool lux_wifi_udp_has_peer(uint16_t node_id) {
    for (int i = 0; i < LUX_UDP_MAX_PEERS; i++) {
        if (s_udp_peers[i].active && s_udp_peers[i].node_id == node_id) {
            return true;
        }
    }
    return false;
}

uint8_t lux_wifi_udp_peer_count(void) {
    uint8_t count = 0;
    for (int i = 0; i < LUX_UDP_MAX_PEERS; i++) {
        if (s_udp_peers[i].active) count++;
    }
    return count;
}

static bool wifi_udp_init(void *config) {
    if (s_udp_initialized && !config) {
        return true;
    }

    if (s_udp_initialized) {
        s_udp.stop();
        s_udp_initialized = false;
    }

    if (config) {
        const lux_wifi_udp_config_t *cfg = (const lux_wifi_udp_config_t *)config;
        if (cfg->port > 0) {
            s_udp_port = cfg->port;
        }

        if (cfg->ssid && cfg->ssid[0] != '\0') {
            WiFi.mode(WIFI_STA);
            if (cfg->pass && cfg->pass[0] != '\0') {
                WiFi.begin(cfg->ssid, cfg->pass);
            } else {
                WiFi.begin(cfg->ssid);
            }
        }
    }

    if (s_udp.begin(s_udp_port) == 0) {
        return false;
    }

    memset(s_udp_peers, 0, sizeof(s_udp_peers));
    s_udp_initialized = true;
    return true;
}

static bool wifi_udp_is_available(void) {
    return s_udp_initialized && (WiFi.status() == WL_CONNECTED);
}

static int wifi_udp_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    if (!wifi_udp_is_available() || !buf || len == 0 || len > LUX_UDP_MAX_PKT_LEN) {
        return -1;
    }

    IPAddress target_ip(255, 255, 255, 255);
    if (dst_node != LUX_NODE_BROADCAST) {
        for (int i = 0; i < LUX_UDP_MAX_PEERS; i++) {
            if (s_udp_peers[i].active && s_udp_peers[i].node_id == dst_node) {
                target_ip = IPAddress(s_udp_peers[i].ip[0], s_udp_peers[i].ip[1],
                                      s_udp_peers[i].ip[2], s_udp_peers[i].ip[3]);
                break;
            }
        }
    }

    if (s_udp.beginPacket(target_ip, s_udp_port) == 0) {
        return -1;
    }
    size_t written = s_udp.write(buf, len);
    if (s_udp.endPacket() == 0) {
        return -1;
    }

    return (written == len) ? (int)len : -1;
}

static int wifi_udp_broadcast(const uint8_t *buf, size_t len) {
    return wifi_udp_send(buf, len, LUX_NODE_BROADCAST);
}

static int wifi_udp_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    if (!wifi_udp_is_available() || !buf || max_len == 0) return 0;

    int packet_size = s_udp.parsePacket();
    if (packet_size <= 0) return 0;

    /* Drop oversized packets cleanly instead of returning truncated frames */
    if ((size_t)packet_size > max_len || packet_size > LUX_UDP_MAX_PKT_LEN) {
#if defined(ESP32) && defined(ESP_ARDUINO_VERSION_MAJOR) && (ESP_ARDUINO_VERSION_MAJOR >= 3)
        s_udp.clear();
#else
        s_udp.flush();
#endif
        return 0;
    }

    int bytes_read = s_udp.read(buf, (size_t)packet_size);
    if (bytes_read <= 0) return 0;

    if ((size_t)bytes_read >= LUX_MESH_HEADER_SIZE) {
        lux_mesh_envelope_t env;
        memcpy(&env, buf, sizeof(env));
        if (env.sync[0] == LUX_MESH_SYNC_0 && env.sync[1] == LUX_MESH_SYNC_1) {
            if (src_node) {
                *src_node = env.src_node;
            }
            if (env.src_node != LUX_NODE_INVALID && env.src_node != LUX_NODE_BROADCAST) {
                IPAddress remote = s_udp.remoteIP();
                uint8_t ip_bytes[4] = { remote[0], remote[1], remote[2], remote[3] };
                lux_wifi_udp_register_peer(env.src_node, ip_bytes);
            }
        }
    }

    return bytes_read;
}

static int8_t wifi_udp_get_rssi(void) {
    if (!wifi_udp_is_available()) return LUX_UDP_RSSI_UNKNOWN;
    int32_t r = WiFi.RSSI();
    if (r < -127) return -127;
    if (r > 0)    return LUX_UDP_RSSI_UNKNOWN;
    return (int8_t)r;
}

static void wifi_udp_deinit(void) {
    if (!s_udp_initialized) return;
    s_udp.stop();
    memset(s_udp_peers, 0, sizeof(s_udp_peers));
    s_udp_initialized = false;
}

#else

/* Stubs for non-WiFi platforms */
static bool wifi_udp_init(void *config) { (void)config; return false; }
static bool wifi_udp_is_available(void) { return false; }
static int wifi_udp_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    (void)buf; (void)len; (void)dst_node; return -1;
}
static int wifi_udp_broadcast(const uint8_t *buf, size_t len) {
    (void)buf; (void)len; return -1;
}
static int wifi_udp_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    (void)buf; (void)max_len; (void)src_node; return 0;
}
static int8_t wifi_udp_get_rssi(void) { return LUX_UDP_RSSI_UNKNOWN; }
static void wifi_udp_deinit(void) {}

bool lux_wifi_udp_register_peer(uint16_t node_id, const uint8_t ipv4[4]) {
    (void)node_id; (void)ipv4; return false;
}
bool lux_wifi_udp_remove_peer(uint16_t node_id) { (void)node_id; return false; }
bool lux_wifi_udp_has_peer(uint16_t node_id) { (void)node_id; return false; }
uint8_t lux_wifi_udp_peer_count(void) { return 0; }

#endif

lux_transport_t lux_transport_wifi_udp = {
    LUX_TRANSPORT_WIFI_UDP,
    "WiFi-UDP",
    wifi_udp_init,
    wifi_udp_is_available,
    wifi_udp_send,
    wifi_udp_broadcast,
    wifi_udp_receive,
    wifi_udp_get_rssi,
    wifi_udp_deinit
};
