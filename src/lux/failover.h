/**
 * Pyintel Lux — Dynamic Bearer Failover State Machine (Connection Manager)
 *
 * Zero-heap, per-peer bearer selection with hysteresis debounce:
 *  - Tier 1 (LUX_BEARER_ESPNOW):   Preferred local proximity bearer when peer
 *                                  advertises ESP-NOW, RSSI >= failover threshold,
 *                                  and heartbeat is fresh.
 *  - Tier 2 (LUX_BEARER_WIFI_UDP): Automatic failover when ESP-NOW heartbeat times
 *                                  out or RSSI drops below failover threshold.
 *  - Tier 3 (LUX_BEARER_LORA):     Final off-grid fallback when Tier 1 & Tier 2 are
 *                                  unavailable and LoRa is configured/available.
 *  - Hysteresis Promotion:         Promotes back to a higher tier only after sustained
 *                                  healthy heartbeats AND RSSI >= higher promote
 *                                  threshold for the full debounce window.
 *
 * All APIs take deterministic injected time (`now_ms`) for host unit testing.
 * Portable C++17 / C-compatible API without requiring Arduino.h.
 */

#ifndef LUX_FAILOVER_H
#define LUX_FAILOVER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Bearer Tier Identifiers (shared guard with transport_lora.h) ───── */
#ifndef LUX_BEARER_T_DEFINED
#define LUX_BEARER_T_DEFINED
typedef enum {
    LUX_BEARER_NONE     = 0,
    LUX_BEARER_ESPNOW   = 1, /* Tier 1: Preferred local proximity */
    LUX_BEARER_WIFI_UDP = 2, /* Tier 2: LAN Wi-Fi UDP failover    */
    LUX_BEARER_LORA     = 3  /* Tier 3: Off-grid LoRa fallback    */
} lux_bearer_t;
#endif

/* ── Peer Bearer Capability Bitmasks ────────────────────────────────── */
#define LUX_BEARER_MASK_ESPNOW      (1u << 0)
#define LUX_BEARER_MASK_WIFI_UDP    (1u << 1)
#define LUX_BEARER_MASK_LORA        (1u << 2)
#define LUX_BEARER_MASK_ALL         (LUX_BEARER_MASK_ESPNOW | LUX_BEARER_MASK_WIFI_UDP | LUX_BEARER_MASK_LORA)

/* ── Table Capacity & Default Thresholds ────────────────────────────── */
#define LUX_FAILOVER_MAX_PEERS                  16
#define LUX_FAILOVER_DEFAULT_ESPNOW_FAIL_RSSI   (-82)   /* dBm: failover below this */
#define LUX_FAILOVER_DEFAULT_ESPNOW_PROMO_RSSI  (-72)   /* dBm: promote at/above this */
#define LUX_FAILOVER_DEFAULT_ESPNOW_TIMEOUT_MS  3000u
#define LUX_FAILOVER_DEFAULT_WIFI_TIMEOUT_MS    6000u
#define LUX_FAILOVER_DEFAULT_LORA_TIMEOUT_MS    30000u
#define LUX_FAILOVER_DEFAULT_PROMOTE_DEBOUNCE_MS 3000u
#define LUX_FAILOVER_DEFAULT_PROMOTE_MIN_HB     3u

/* ── Transition Reasons ─────────────────────────────────────────────── */
typedef enum {
    LUX_FAILOVER_REASON_NONE                = 0,
    LUX_FAILOVER_REASON_INITIAL_SELECT      = 1,
    LUX_FAILOVER_REASON_ESPNOW_TIMEOUT      = 2,
    LUX_FAILOVER_REASON_ESPNOW_LOW_RSSI     = 3,
    LUX_FAILOVER_REASON_ESPNOW_UNAVAILABLE  = 4,
    LUX_FAILOVER_REASON_WIFI_TIMEOUT        = 5,
    LUX_FAILOVER_REASON_WIFI_UNAVAILABLE    = 6,
    LUX_FAILOVER_REASON_LORA_UNAVAILABLE    = 7,
    LUX_FAILOVER_REASON_PROMOTE_ESPNOW      = 8,
    LUX_FAILOVER_REASON_PROMOTE_WIFI_UDP    = 9,
    LUX_FAILOVER_REASON_FALLBACK_LORA       = 10
} lux_failover_reason_t;

/* ── Optional Transition Callback ───────────────────────────────────── */
typedef void (*lux_failover_cb_t)(uint16_t peer_id,
                                  lux_bearer_t old_bearer,
                                  lux_bearer_t new_bearer,
                                  lux_failover_reason_t reason,
                                  void *user_ctx);

/* ── Failover Policy Configuration ──────────────────────────────────── */
typedef struct {
    int8_t   espnow_failover_rssi_dbm;  /* Demote ESP-NOW if RSSI < this */
    int8_t   espnow_promote_rssi_dbm;   /* Promote to ESP-NOW only if RSSI >= this */
    uint32_t espnow_timeout_ms;         /* ESP-NOW heartbeat timeout */
    uint32_t wifi_timeout_ms;           /* Wi-Fi UDP heartbeat timeout */
    uint32_t lora_timeout_ms;           /* LoRa heartbeat staleness threshold */
    uint32_t promote_debounce_ms;       /* Sustained healthy duration before promotion */
    uint8_t  promote_min_heartbeats;    /* Minimum healthy heartbeats before promotion */
    bool     espnow_local_available;    /* Local node has ESP-NOW radio up */
    bool     wifi_local_available;      /* Local node has Wi-Fi UDP up */
    bool     lora_local_available;      /* Local node has LoRa radio configured & up */
} lux_failover_config_t;

/* ── Per-Peer Failover State ────────────────────────────────────────── */
typedef struct {
    uint16_t              peer_id;
    bool                  in_use;
    lux_bearer_t          active_bearer;
    uint8_t               advertised_bearers;

    /* Tier 1: ESP-NOW */
    int8_t                espnow_rssi_dbm;
    uint32_t              espnow_last_rx_ms;
    bool                  espnow_seen;
    uint8_t               espnow_promote_streak;
    uint32_t              espnow_promote_since_ms;
    bool                  espnow_promote_tracking;

    /* Tier 2: Wi-Fi UDP */
    int8_t                wifi_rssi_dbm;
    uint32_t              wifi_last_rx_ms;
    bool                  wifi_seen;
    uint32_t              wifi_entered_ms;
    uint8_t               wifi_promote_streak;
    uint32_t              wifi_promote_since_ms;
    bool                  wifi_promote_tracking;

    /* Tier 3: LoRa */
    int8_t                lora_rssi_dbm;
    uint32_t              lora_last_rx_ms;
    bool                  lora_seen;

    /* Diagnostics */
    uint32_t              last_transition_ms;
    uint16_t              transition_count;
    lux_failover_reason_t last_reason;
} lux_failover_peer_t;

/* ── Connection Manager Context (Zero-Heap, Static Table) ───────────── */
typedef struct {
    lux_failover_config_t config;
    lux_failover_cb_t     on_transition;
    void                 *cb_ctx;
    lux_failover_peer_t   peers[LUX_FAILOVER_MAX_PEERS];
} lux_failover_mgr_t;

/* ── Public API ─────────────────────────────────────────────────────── */

/** Return default failover policy configuration. */
lux_failover_config_t lux_failover_default_config(void);

/** Initialize Connection Manager with optional config (nullptr uses defaults). */
void lux_failover_init(lux_failover_mgr_t *mgr, const lux_failover_config_t *cfg);

/** Register an optional callback invoked whenever a peer changes active bearer. */
void lux_failover_set_callback(lux_failover_mgr_t *mgr, lux_failover_cb_t cb, void *user_ctx);

/** Update which bearers are currently available on the local node. */
void lux_failover_set_local_availability(lux_failover_mgr_t *mgr,
                                         bool espnow_available,
                                         bool wifi_available,
                                         bool lora_available);

/**
 * Register or update a peer's advertised bearer capabilities.
 * Returns true on success, false if arguments invalid or peer table full.
 */
bool lux_failover_register_peer(lux_failover_mgr_t *mgr,
                                uint16_t peer_id,
                                uint8_t advertised_bearers,
                                uint32_t now_ms);

/** Remove a peer from the failover manager. */
void lux_failover_remove_peer(lux_failover_mgr_t *mgr, uint16_t peer_id);

/**
 * Record an incoming heartbeat/packet from peer_id over `bearer` with `rssi_dbm`.
 * Auto-registers the peer if not already tracked and updates promotion tracking.
 * Returns the peer's resulting active bearer after evaluation.
 */
lux_bearer_t lux_failover_on_heartbeat(lux_failover_mgr_t *mgr,
                                       uint16_t peer_id,
                                       lux_bearer_t bearer,
                                       int8_t rssi_dbm,
                                       uint32_t now_ms);

/**
 * Evaluate timeouts, RSSI failover, and hysteresis promotion for one peer at `now_ms`.
 * Returns the peer's active bearer after evaluation (or LUX_BEARER_NONE if unknown).
 */
lux_bearer_t lux_failover_evaluate_peer(lux_failover_mgr_t *mgr,
                                        uint16_t peer_id,
                                        uint32_t now_ms);

/** Evaluate all tracked peers at `now_ms`. */
void lux_failover_tick(lux_failover_mgr_t *mgr, uint32_t now_ms);

/** Query the current active bearer for peer_id without mutating state. */
lux_bearer_t lux_failover_select_bearer(const lux_failover_mgr_t *mgr, uint16_t peer_id);

/** Look up a peer's read-only state (returns nullptr if not found). */
const lux_failover_peer_t* lux_failover_get_peer(const lux_failover_mgr_t *mgr, uint16_t peer_id);

/** Map between lux_bearer_t and lux_transport_id_t. */
lux_transport_id_t lux_bearer_to_transport(lux_bearer_t bearer);
lux_bearer_t       lux_transport_to_bearer(lux_transport_id_t transport_id);
const char*        lux_bearer_name(lux_bearer_t bearer);

#ifdef __cplusplus
}
#endif

#endif /* LUX_FAILOVER_H */
