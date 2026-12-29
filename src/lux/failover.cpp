/**
 * Pyintel Lux — Dynamic Bearer Failover State Machine (Connection Manager)
 * Implementation: Zero-heap per-peer Tier 1 (ESP-NOW) -> Tier 2 (Wi-Fi UDP)
 * -> Tier 3 (LoRa) failover with RSSI + time-window hysteresis promotion.
 */

#include "failover.h"
#include <string.h>

namespace {

static inline uint32_t elapsed_ms(uint32_t now_ms, uint32_t then_ms) {
    return static_cast<uint32_t>(now_ms - then_ms);
}

static inline uint8_t bearer_to_mask(lux_bearer_t b) {
    switch (b) {
        case LUX_BEARER_ESPNOW:   return LUX_BEARER_MASK_ESPNOW;
        case LUX_BEARER_WIFI_UDP: return LUX_BEARER_MASK_WIFI_UDP;
        case LUX_BEARER_LORA:     return LUX_BEARER_MASK_LORA;
        default:                  return 0u;
    }
}

static lux_failover_peer_t* find_peer_mut(lux_failover_mgr_t *mgr, uint16_t peer_id) {
    for (size_t i = 0; i < LUX_FAILOVER_MAX_PEERS; ++i) {
        if (mgr->peers[i].in_use && mgr->peers[i].peer_id == peer_id) {
            return &mgr->peers[i];
        }
    }
    return nullptr;
}

static const lux_failover_peer_t* find_peer_const(const lux_failover_mgr_t *mgr, uint16_t peer_id) {
    for (size_t i = 0; i < LUX_FAILOVER_MAX_PEERS; ++i) {
        if (mgr->peers[i].in_use && mgr->peers[i].peer_id == peer_id) {
            return &mgr->peers[i];
        }
    }
    return nullptr;
}

static void reset_espnow_promote(lux_failover_peer_t *p) {
    p->espnow_promote_tracking = false;
    p->espnow_promote_streak = 0u;
    p->espnow_promote_since_ms = 0u;
}

static void reset_wifi_promote(lux_failover_peer_t *p) {
    p->wifi_promote_tracking = false;
    p->wifi_promote_streak = 0u;
    p->wifi_promote_since_ms = 0u;
}

static void transition_peer(lux_failover_mgr_t *mgr,
                            lux_failover_peer_t *p,
                            lux_bearer_t new_bearer,
                            lux_failover_reason_t reason,
                            uint32_t now_ms) {
    lux_bearer_t old_bearer = p->active_bearer;
    if (old_bearer == new_bearer) {
        return;
    }

    p->active_bearer = new_bearer;
    p->last_transition_ms = now_ms;
    p->last_reason = reason;
    if (p->transition_count < 0xFFFFu) {
        p->transition_count += 1u;
    }

    if (new_bearer == LUX_BEARER_ESPNOW) {
        reset_espnow_promote(p);
        reset_wifi_promote(p);
    } else if (new_bearer == LUX_BEARER_WIFI_UDP) {
        p->wifi_entered_ms = now_ms;
        reset_wifi_promote(p);
        if (old_bearer == LUX_BEARER_ESPNOW) {
            reset_espnow_promote(p);
        }
    } else if (new_bearer == LUX_BEARER_LORA) {
        if (old_bearer == LUX_BEARER_ESPNOW) {
            reset_espnow_promote(p);
        }
        if (old_bearer == LUX_BEARER_WIFI_UDP) {
            reset_wifi_promote(p);
        }
    } else {
        reset_espnow_promote(p);
        reset_wifi_promote(p);
    }

    if (mgr->on_transition) {
        mgr->on_transition(p->peer_id, old_bearer, new_bearer, reason, mgr->cb_ctx);
    }
}

static bool can_use_espnow(const lux_failover_mgr_t *mgr, const lux_failover_peer_t *p) {
    return mgr->config.espnow_local_available &&
           ((p->advertised_bearers & LUX_BEARER_MASK_ESPNOW) != 0u);
}

static bool can_use_wifi(const lux_failover_mgr_t *mgr, const lux_failover_peer_t *p) {
    return mgr->config.wifi_local_available &&
           ((p->advertised_bearers & LUX_BEARER_MASK_WIFI_UDP) != 0u);
}

static bool can_use_lora(const lux_failover_mgr_t *mgr, const lux_failover_peer_t *p) {
    return mgr->config.lora_local_available &&
           ((p->advertised_bearers & LUX_BEARER_MASK_LORA) != 0u);
}

static bool is_espnow_healthy(const lux_failover_mgr_t *mgr,
                              const lux_failover_peer_t *p,
                              uint32_t now_ms,
                              lux_failover_reason_t *out_fail_reason) {
    if (!can_use_espnow(mgr, p)) {
        if (out_fail_reason) {
            *out_fail_reason = LUX_FAILOVER_REASON_ESPNOW_UNAVAILABLE;
        }
        return false;
    }
    if (elapsed_ms(now_ms, p->espnow_last_rx_ms) >= mgr->config.espnow_timeout_ms) {
        if (out_fail_reason) {
            *out_fail_reason = LUX_FAILOVER_REASON_ESPNOW_TIMEOUT;
        }
        return false;
    }
    if (p->espnow_seen && p->espnow_rssi_dbm < mgr->config.espnow_failover_rssi_dbm) {
        if (out_fail_reason) {
            *out_fail_reason = LUX_FAILOVER_REASON_ESPNOW_LOW_RSSI;
        }
        return false;
    }
    return true;
}

static bool is_wifi_healthy(const lux_failover_mgr_t *mgr,
                            const lux_failover_peer_t *p,
                            uint32_t now_ms,
                            lux_failover_reason_t *out_fail_reason) {
    if (!can_use_wifi(mgr, p)) {
        if (out_fail_reason) {
            *out_fail_reason = LUX_FAILOVER_REASON_WIFI_UNAVAILABLE;
        }
        return false;
    }
    bool grace_expired = elapsed_ms(now_ms, p->wifi_entered_ms) >= mgr->config.wifi_timeout_ms;
    bool rx_expired = !p->wifi_seen ||
                      (elapsed_ms(now_ms, p->wifi_last_rx_ms) >= mgr->config.wifi_timeout_ms);
    if (grace_expired && rx_expired) {
        if (out_fail_reason) {
            *out_fail_reason = LUX_FAILOVER_REASON_WIFI_TIMEOUT;
        }
        return false;
    }
    return true;
}

static void evaluate_peer_internal(lux_failover_mgr_t *mgr,
                                   lux_failover_peer_t *p,
                                   uint32_t now_ms) {
    /* 1. Check current active bearer for demotion / failover */
    if (p->active_bearer == LUX_BEARER_ESPNOW) {
        lux_failover_reason_t reason = LUX_FAILOVER_REASON_NONE;
        if (!is_espnow_healthy(mgr, p, now_ms, &reason)) {
            if (can_use_wifi(mgr, p)) {
                transition_peer(mgr, p, LUX_BEARER_WIFI_UDP, reason, now_ms);
            } else if (can_use_lora(mgr, p)) {
                transition_peer(mgr, p, LUX_BEARER_LORA, reason, now_ms);
            } else {
                transition_peer(mgr, p, LUX_BEARER_NONE, reason, now_ms);
            }
        }
        return;
    }

    if (p->active_bearer == LUX_BEARER_WIFI_UDP) {
        /* Check hysteresis promotion back to Tier 1 (ESP-NOW) first */
        if (p->espnow_promote_tracking) {
            if (!can_use_espnow(mgr, p) ||
                elapsed_ms(now_ms, p->espnow_last_rx_ms) >= mgr->config.espnow_timeout_ms ||
                p->espnow_rssi_dbm < mgr->config.espnow_promote_rssi_dbm) {
                reset_espnow_promote(p);
            } else if (p->espnow_promote_streak >= mgr->config.promote_min_heartbeats &&
                       elapsed_ms(now_ms, p->espnow_promote_since_ms) >= mgr->config.promote_debounce_ms) {
                transition_peer(mgr, p, LUX_BEARER_ESPNOW, LUX_FAILOVER_REASON_PROMOTE_ESPNOW, now_ms);
                return;
            }
        }

        /* Check Tier 2 health for demotion to Tier 3 (LoRa) */
        lux_failover_reason_t reason = LUX_FAILOVER_REASON_NONE;
        if (!is_wifi_healthy(mgr, p, now_ms, &reason)) {
            if (can_use_lora(mgr, p)) {
                transition_peer(mgr, p, LUX_BEARER_LORA, reason, now_ms);
            } else {
                transition_peer(mgr, p, LUX_BEARER_NONE, reason, now_ms);
            }
        }
        return;
    }

    if (p->active_bearer == LUX_BEARER_LORA) {
        /* Check hysteresis promotion to Tier 1 (ESP-NOW) */
        if (p->espnow_promote_tracking) {
            if (!can_use_espnow(mgr, p) ||
                elapsed_ms(now_ms, p->espnow_last_rx_ms) >= mgr->config.espnow_timeout_ms ||
                p->espnow_rssi_dbm < mgr->config.espnow_promote_rssi_dbm) {
                reset_espnow_promote(p);
            } else if (p->espnow_promote_streak >= mgr->config.promote_min_heartbeats &&
                       elapsed_ms(now_ms, p->espnow_promote_since_ms) >= mgr->config.promote_debounce_ms) {
                transition_peer(mgr, p, LUX_BEARER_ESPNOW, LUX_FAILOVER_REASON_PROMOTE_ESPNOW, now_ms);
                return;
            }
        }

        /* Check hysteresis promotion to Tier 2 (Wi-Fi UDP) */
        if (p->wifi_promote_tracking) {
            if (!can_use_wifi(mgr, p) ||
                elapsed_ms(now_ms, p->wifi_last_rx_ms) >= mgr->config.wifi_timeout_ms) {
                reset_wifi_promote(p);
            } else if (p->wifi_promote_streak >= mgr->config.promote_min_heartbeats &&
                       elapsed_ms(now_ms, p->wifi_promote_since_ms) >= mgr->config.promote_debounce_ms) {
                transition_peer(mgr, p, LUX_BEARER_WIFI_UDP, LUX_FAILOVER_REASON_PROMOTE_WIFI_UDP, now_ms);
                return;
            }
        }

        /* Demote if LoRa radio is no longer configured/available */
        if (!can_use_lora(mgr, p)) {
            transition_peer(mgr, p, LUX_BEARER_NONE, LUX_FAILOVER_REASON_LORA_UNAVAILABLE, now_ms);
        }
        return;
    }

    /* Currently LUX_BEARER_NONE: attempt recovery via promotion or available fallback */
    if (p->espnow_promote_tracking) {
        if (!can_use_espnow(mgr, p) ||
            elapsed_ms(now_ms, p->espnow_last_rx_ms) >= mgr->config.espnow_timeout_ms ||
            p->espnow_rssi_dbm < mgr->config.espnow_promote_rssi_dbm) {
            reset_espnow_promote(p);
        } else if (p->espnow_promote_streak >= mgr->config.promote_min_heartbeats &&
                   elapsed_ms(now_ms, p->espnow_promote_since_ms) >= mgr->config.promote_debounce_ms) {
            transition_peer(mgr, p, LUX_BEARER_ESPNOW, LUX_FAILOVER_REASON_PROMOTE_ESPNOW, now_ms);
            return;
        }
    }

    if (p->wifi_promote_tracking) {
        if (!can_use_wifi(mgr, p) ||
            elapsed_ms(now_ms, p->wifi_last_rx_ms) >= mgr->config.wifi_timeout_ms) {
            reset_wifi_promote(p);
        } else if (p->wifi_promote_streak >= mgr->config.promote_min_heartbeats &&
                   elapsed_ms(now_ms, p->wifi_promote_since_ms) >= mgr->config.promote_debounce_ms) {
            transition_peer(mgr, p, LUX_BEARER_WIFI_UDP, LUX_FAILOVER_REASON_PROMOTE_WIFI_UDP, now_ms);
            return;
        }
    }

    if (can_use_lora(mgr, p)) {
        transition_peer(mgr, p, LUX_BEARER_LORA, LUX_FAILOVER_REASON_FALLBACK_LORA, now_ms);
    }
}

} /* anonymous namespace */

/* ── Public C API ───────────────────────────────────────────────────── */

extern "C" {

lux_failover_config_t lux_failover_default_config(void) {
    lux_failover_config_t cfg;
    cfg.espnow_failover_rssi_dbm = LUX_FAILOVER_DEFAULT_ESPNOW_FAIL_RSSI;
    cfg.espnow_promote_rssi_dbm  = LUX_FAILOVER_DEFAULT_ESPNOW_PROMO_RSSI;
    cfg.espnow_timeout_ms        = LUX_FAILOVER_DEFAULT_ESPNOW_TIMEOUT_MS;
    cfg.wifi_timeout_ms          = LUX_FAILOVER_DEFAULT_WIFI_TIMEOUT_MS;
    cfg.lora_timeout_ms          = LUX_FAILOVER_DEFAULT_LORA_TIMEOUT_MS;
    cfg.promote_debounce_ms      = LUX_FAILOVER_DEFAULT_PROMOTE_DEBOUNCE_MS;
    cfg.promote_min_heartbeats   = LUX_FAILOVER_DEFAULT_PROMOTE_MIN_HB;
    cfg.espnow_local_available   = true;
    cfg.wifi_local_available     = true;
    cfg.lora_local_available     = false;
    return cfg;
}

void lux_failover_init(lux_failover_mgr_t *mgr, const lux_failover_config_t *cfg) {
    if (!mgr) {
        return;
    }
    memset(mgr, 0, sizeof(lux_failover_mgr_t));
    mgr->config = cfg ? *cfg : lux_failover_default_config();
    /* Ensure promote threshold is never below failover threshold */
    if (mgr->config.espnow_promote_rssi_dbm < mgr->config.espnow_failover_rssi_dbm) {
        mgr->config.espnow_promote_rssi_dbm = mgr->config.espnow_failover_rssi_dbm;
    }
    if (mgr->config.promote_min_heartbeats == 0u) {
        mgr->config.promote_min_heartbeats = 1u;
    }
}

void lux_failover_set_callback(lux_failover_mgr_t *mgr, lux_failover_cb_t cb, void *user_ctx) {
    if (!mgr) {
        return;
    }
    mgr->on_transition = cb;
    mgr->cb_ctx = user_ctx;
}

void lux_failover_set_local_availability(lux_failover_mgr_t *mgr,
                                         bool espnow_available,
                                         bool wifi_available,
                                         bool lora_available) {
    if (!mgr) {
        return;
    }
    mgr->config.espnow_local_available = espnow_available;
    mgr->config.wifi_local_available   = wifi_available;
    mgr->config.lora_local_available   = lora_available;
}

bool lux_failover_register_peer(lux_failover_mgr_t *mgr,
                                uint16_t peer_id,
                                uint8_t advertised_bearers,
                                uint32_t now_ms) {
    if (!mgr || peer_id == 0u || peer_id == 0xFFFFu) {
        return false;
    }

    lux_failover_peer_t *p = find_peer_mut(mgr, peer_id);
    if (p) {
        p->advertised_bearers = advertised_bearers;
        evaluate_peer_internal(mgr, p, now_ms);
        return true;
    }

    for (size_t i = 0; i < LUX_FAILOVER_MAX_PEERS; ++i) {
        if (!mgr->peers[i].in_use) {
            p = &mgr->peers[i];
            memset(p, 0, sizeof(lux_failover_peer_t));
            p->in_use = true;
            p->peer_id = peer_id;
            p->advertised_bearers = advertised_bearers;
            p->espnow_rssi_dbm = -127;
            p->wifi_rssi_dbm = -127;
            p->lora_rssi_dbm = -127;
            p->espnow_last_rx_ms = now_ms;
            p->wifi_entered_ms = now_ms;

            /* Initial highest-tier selection */
            if (can_use_espnow(mgr, p)) {
                transition_peer(mgr, p, LUX_BEARER_ESPNOW, LUX_FAILOVER_REASON_INITIAL_SELECT, now_ms);
            } else if (can_use_wifi(mgr, p)) {
                transition_peer(mgr, p, LUX_BEARER_WIFI_UDP, LUX_FAILOVER_REASON_INITIAL_SELECT, now_ms);
            } else if (can_use_lora(mgr, p)) {
                transition_peer(mgr, p, LUX_BEARER_LORA, LUX_FAILOVER_REASON_INITIAL_SELECT, now_ms);
            }
            return true;
        }
    }

    return false;
}

void lux_failover_remove_peer(lux_failover_mgr_t *mgr, uint16_t peer_id) {
    if (!mgr) {
        return;
    }
    lux_failover_peer_t *p = find_peer_mut(mgr, peer_id);
    if (p) {
        memset(p, 0, sizeof(lux_failover_peer_t));
    }
}

lux_bearer_t lux_failover_on_heartbeat(lux_failover_mgr_t *mgr,
                                       uint16_t peer_id,
                                       lux_bearer_t bearer,
                                       int8_t rssi_dbm,
                                       uint32_t now_ms) {
    if (!mgr || peer_id == 0u || peer_id == 0xFFFFu || bearer == LUX_BEARER_NONE) {
        return LUX_BEARER_NONE;
    }

    lux_failover_peer_t *p = find_peer_mut(mgr, peer_id);
    if (!p) {
        if (!lux_failover_register_peer(mgr, peer_id, bearer_to_mask(bearer), now_ms)) {
            return LUX_BEARER_NONE;
        }
        p = find_peer_mut(mgr, peer_id);
        if (!p) {
            return LUX_BEARER_NONE;
        }
    } else {
        p->advertised_bearers |= bearer_to_mask(bearer);
    }

    if (bearer == LUX_BEARER_ESPNOW) {
        p->espnow_rssi_dbm = rssi_dbm;
        p->espnow_last_rx_ms = now_ms;
        p->espnow_seen = true;

        if (p->active_bearer != LUX_BEARER_ESPNOW) {
            if (rssi_dbm >= mgr->config.espnow_promote_rssi_dbm) {
                if (!p->espnow_promote_tracking) {
                    p->espnow_promote_tracking = true;
                    p->espnow_promote_since_ms = now_ms;
                    p->espnow_promote_streak = 1u;
                } else if (p->espnow_promote_streak < 255u) {
                    p->espnow_promote_streak += 1u;
                }
            } else {
                reset_espnow_promote(p);
            }
        }
    } else if (bearer == LUX_BEARER_WIFI_UDP) {
        p->wifi_rssi_dbm = rssi_dbm;
        p->wifi_last_rx_ms = now_ms;
        p->wifi_seen = true;

        if (p->active_bearer == LUX_BEARER_LORA || p->active_bearer == LUX_BEARER_NONE) {
            if (!p->wifi_promote_tracking) {
                p->wifi_promote_tracking = true;
                p->wifi_promote_since_ms = now_ms;
                p->wifi_promote_streak = 1u;
            } else if (p->wifi_promote_streak < 255u) {
                p->wifi_promote_streak += 1u;
            }
        }
    } else if (bearer == LUX_BEARER_LORA) {
        p->lora_rssi_dbm = rssi_dbm;
        p->lora_last_rx_ms = now_ms;
        p->lora_seen = true;
    }

    evaluate_peer_internal(mgr, p, now_ms);
    return p->active_bearer;
}

lux_bearer_t lux_failover_evaluate_peer(lux_failover_mgr_t *mgr,
                                        uint16_t peer_id,
                                        uint32_t now_ms) {
    if (!mgr) {
        return LUX_BEARER_NONE;
    }
    lux_failover_peer_t *p = find_peer_mut(mgr, peer_id);
    if (!p) {
        return LUX_BEARER_NONE;
    }
    evaluate_peer_internal(mgr, p, now_ms);
    return p->active_bearer;
}

void lux_failover_tick(lux_failover_mgr_t *mgr, uint32_t now_ms) {
    if (!mgr) {
        return;
    }
    for (size_t i = 0; i < LUX_FAILOVER_MAX_PEERS; ++i) {
        if (mgr->peers[i].in_use) {
            evaluate_peer_internal(mgr, &mgr->peers[i], now_ms);
        }
    }
}

lux_bearer_t lux_failover_select_bearer(const lux_failover_mgr_t *mgr, uint16_t peer_id) {
    if (!mgr) {
        return LUX_BEARER_NONE;
    }
    const lux_failover_peer_t *p = find_peer_const(mgr, peer_id);
    return p ? p->active_bearer : LUX_BEARER_NONE;
}

const lux_failover_peer_t* lux_failover_get_peer(const lux_failover_mgr_t *mgr, uint16_t peer_id) {
    if (!mgr) {
        return nullptr;
    }
    return find_peer_const(mgr, peer_id);
}

lux_transport_id_t lux_bearer_to_transport(lux_bearer_t bearer) {
    switch (bearer) {
        case LUX_BEARER_ESPNOW:   return LUX_TRANSPORT_ESPNOW;
        case LUX_BEARER_WIFI_UDP: return LUX_TRANSPORT_WIFI_UDP;
        case LUX_BEARER_LORA:     return LUX_TRANSPORT_LORA;
        default:                  return LUX_TRANSPORT_UNKNOWN;
    }
}

lux_bearer_t lux_transport_to_bearer(lux_transport_id_t transport_id) {
    switch (transport_id) {
        case LUX_TRANSPORT_ESPNOW:   return LUX_BEARER_ESPNOW;
        case LUX_TRANSPORT_WIFI_UDP: return LUX_BEARER_WIFI_UDP;
        case LUX_TRANSPORT_LORA:     return LUX_BEARER_LORA;
        default:                     return LUX_BEARER_NONE;
    }
}

const char* lux_bearer_name(lux_bearer_t bearer) {
    switch (bearer) {
        case LUX_BEARER_ESPNOW:   return "ESP-NOW";
        case LUX_BEARER_WIFI_UDP: return "WiFi-UDP";
        case LUX_BEARER_LORA:     return "LoRa";
        default:                  return "None";
    }
}

} /* extern "C" */
