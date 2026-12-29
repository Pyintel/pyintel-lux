/**
 * Pyintel Lux — Universal Multi-Bearer Mesh & Dynamic Transport Engine
 *
 * Thin multi-driver orchestrator built directly on the canonical zero-heap
 * mesh core in src/lux/mesh.h (shared with src/Lux.cpp).
 *
 * Callers must register real transport drivers via lux_mesh_register_driver();
 * no-op stub drivers have been removed so unregistered transports never
 * fabricate successful transmissions.
 */

#ifndef LUX_MESH_ENGINE_H
#define LUX_MESH_ENGINE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "../../src/lux/mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Compatibility Aliases ────────────────────────────────────────── */
#define LUX_FRAME_SYNC_0            LUX_SYNC_0
#define LUX_FRAME_SYNC_1            LUX_SYNC_1
#define LUX_FRAME_HEADER_SIZE       LUX_HEADER_SIZE
#define LUX_MAX_PACKET_SIZE         LUX_MESH_MAX_PACKET_SIZE

#define LUX_NODE_GATEWAY            LUX_NODE_INVALID
#define LUX_MESH_MAX_HANDLERS       16
#define LUX_MIN_DISCOVERY_MS        5000  /* Minimum stability window before locking */
#define LUX_AUTO_HEAL_TIMEOUT_MS    8000  /* Auto-heal if all peers lost for > 8s */
#define LUX_KNOCK_WINDOW_MS         6000  /* Temporary rendezvous window on knock */

/* ── Transport Bearer Identifiers (uses canonical lux_transport_id_t) ─ */
typedef lux_transport_id_t lux_bearer_id_t;
#define LUX_MESH_MAX_DRIVERS        7

/* ── Transport Capability Bitmasks ────────────────────────────────── */
#define LUX_CAP_SERIAL              LUX_FLAG_TRANSPORT_SERIAL
#define LUX_CAP_ESPNOW              LUX_FLAG_TRANSPORT_ESPNOW
#define LUX_CAP_WIFI_UDP            LUX_FLAG_TRANSPORT_WIFI_UDP
#define LUX_CAP_BLE                 LUX_FLAG_TRANSPORT_BLE
#define LUX_CAP_LORA                LUX_FLAG_TRANSPORT_LORA
#define LUX_CAP_NRF_RADIO           LUX_FLAG_TRANSPORT_NRF_RADIO

/* ── Abstract Transport Bearer Driver Interface ───────────────────── */
typedef struct lux_transport_driver {
    lux_bearer_id_t id;
    const char     *name;              /* e.g. "Serial", "nRF-Radio", "BLE", "ESP-NOW" */
    uint8_t         priority;          /* Lower number = preferred transport (1=Fastest) */

    bool (*init)(void *config);
    bool (*is_available)(void);
    int  (*send)(const uint8_t *buf, size_t len, uint16_t dst_node);
    int  (*broadcast)(const uint8_t *buf, size_t len);
    int  (*receive)(uint8_t *buf, size_t max_len, uint16_t *src_node);
    int8_t (*get_rssi)(void);          /* Link quality RSSI in dBm (0 for wired) */
    void (*deinit)(void);
} lux_transport_driver_t;

/* ── Discovered Peer Node Descriptor ──────────────────────────────── */
typedef struct {
    uint16_t node_id;
    uint8_t  capabilities;             /* Bitmask of active transports */
    lux_bearer_id_t primary_bearer;    /* Best detected transport route */
    int8_t   rssi;                     /* Last recorded RSSI */
    uint32_t last_seen_ms;             /* Millis timestamp of last packet */
    uint32_t uptime_ms;                /* Remote node reported uptime */
    uint32_t rx_count;                 /* Total packets received */
    uint32_t tx_count;                 /* Total packets sent to peer */
    bool     alive;                    /* True if active within timeout */
} lux_peer_node_t;

/* ── Callback Signatures ──────────────────────────────────────────── */
typedef void (*lux_mesh_rx_callback_t)(uint16_t src_node, uint16_t symbol, const uint8_t *payload, uint8_t len);

/* ── Unified Mesh Engine Context (delegates core framing/dedup to lux_mesh_core_t) ── */
typedef struct {
    lux_mesh_core_t         core;
    bool                    is_initialized;
    bool                    border_locked;
    bool                    auto_heal_enabled;
    uint32_t                auto_heal_timeout_ms;
    uint32_t                boot_time_ms;
    uint32_t                last_peer_discovered_ms;
    uint32_t                last_peer_packet_ms;
    uint32_t                auto_seal_deadline_ms;

    lux_transport_driver_t *drivers[LUX_MESH_MAX_DRIVERS];
    uint8_t                 driver_count;

    lux_peer_node_t         peers[LUX_MAX_PEERS];
    uint8_t                 peer_count;

    lux_mesh_rx_callback_t  handlers[LUX_MESH_MAX_HANDLERS];
    uint16_t                handler_symbols[LUX_MESH_MAX_HANDLERS];
    uint8_t                 handler_count;
    lux_mesh_rx_callback_t  catchall_handler;
} lux_mesh_engine_t;

/* ── Public Mesh Engine API ───────────────────────────────────────── */
void lux_mesh_init(lux_mesh_engine_t *mesh, const char *network_uuid, uint16_t node_id);
bool lux_mesh_register_driver(lux_mesh_engine_t *mesh, lux_transport_driver_t *driver, void *config);
void lux_mesh_set_relay(lux_mesh_engine_t *mesh, bool enable);

/* ── Border Lock & Battery Saver API ──────────────────────────────── */
void lux_mesh_init_border(lux_mesh_engine_t *mesh);
void lux_mesh_lock_topology(lux_mesh_engine_t *mesh);
void lux_mesh_unlock_border(lux_mesh_engine_t *mesh);
bool lux_mesh_is_border_locked(lux_mesh_engine_t *mesh);

/* ── Auto-Healing & Rendezvous Knock API ──────────────────────────── */
void lux_mesh_knock(lux_mesh_engine_t *mesh);
void lux_mesh_set_auto_heal(lux_mesh_engine_t *mesh, bool enable, uint32_t timeout_ms);

int  lux_mesh_broadcast(lux_mesh_engine_t *mesh, uint16_t symbol, uint8_t type, const uint8_t *payload, uint8_t len);
int  lux_mesh_send_to(lux_mesh_engine_t *mesh, uint16_t dst_node, uint16_t symbol, uint8_t type, const uint8_t *payload, uint8_t len);

void lux_mesh_on_message(lux_mesh_engine_t *mesh, uint16_t symbol, lux_mesh_rx_callback_t callback);
void lux_mesh_on_all_messages(lux_mesh_engine_t *mesh, lux_mesh_rx_callback_t callback);

void lux_mesh_poll(lux_mesh_engine_t *mesh, uint32_t current_millis);
void lux_mesh_prune_peers(lux_mesh_engine_t *mesh, uint32_t current_millis);

#ifdef __cplusplus
}
#endif

#endif /* LUX_MESH_ENGINE_H */
