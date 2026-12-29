/**
 * Pyintel Lux — LoRa Off-Grid Bearer Transport Interface (Tier 3 Fallback)
 *
 * Zero-heap, callback-backed Hardware Abstraction Layer (HAL) for LoRa
 * transceivers (Semtech SX1262 / SX127x / SX1276 / SX1278).
 *
 * HARDWARE REQUIREMENT:
 *   This module does NOT emulate RF transmission without hardware. An actual
 *   LoRa transceiver driver implementing `lux_lora_radio_ops_t` must be
 *   registered via `lux_lora_config_t` or `lux_lora_register_radio()`.
 *   When no radio backend is registered or ready, `init()` returns false,
 *   `is_available()` returns false, and `send()` / `broadcast()` / `receive()`
 *   explicitly return `LUX_ERR_NO_HARDWARE` (from lux.h).
 *
 * Portable C++17 / C-compatible API without requiring Arduino.h.
 */

#ifndef LUX_TRANSPORT_LORA_H
#define LUX_TRANSPORT_LORA_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "../lux.h"
#include "../transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Bearer Tier Identifier (shared guard with failover.h) ──────────── */
#ifndef LUX_BEARER_T_DEFINED
#define LUX_BEARER_T_DEFINED
typedef enum {
    LUX_BEARER_NONE     = 0,
    LUX_BEARER_ESPNOW   = 1, /* Tier 1: Preferred local proximity */
    LUX_BEARER_WIFI_UDP = 2, /* Tier 2: LAN Wi-Fi UDP failover    */
    LUX_BEARER_LORA     = 3  /* Tier 3: Off-grid LoRa fallback    */
} lux_bearer_t;
#endif

/* ── LoRa-Specific Bounds & RF Defaults (LUX_ERR_NO_HARDWARE in lux.h) ─ */
#define LUX_LORA_MAX_PACKET_SIZE    LUX_MAX_PAYLOAD_SIZE /* 128 bytes (bounded <= 255B FIFO) */
#define LUX_LORA_DEFAULT_FREQ_HZ    915000000u           /* US915 ISM band */
#define LUX_LORA_DEFAULT_BW_HZ      125000u              /* 125 kHz */
#define LUX_LORA_DEFAULT_SF         9u                   /* SF9 */
#define LUX_LORA_DEFAULT_CR         5u                   /* 4/5 */
#define LUX_LORA_DEFAULT_TX_DBM     14                   /* +14 dBm */
#define LUX_LORA_DEFAULT_SYNC_WORD  0x12u                /* Private LoRa network */

/* Forward declaration */
struct lux_lora_config;

/**
 * Hardware Radio Driver Callbacks (SX1262 / SX127x binding).
 * All functions must be zero-heap and safe for bounded packet sizes.
 */
typedef struct {
    const char *driver_name; /* e.g., "SX1262", "SX1276" */

    /** Initialize transceiver with RF parameters. Returns true on hardware ready. */
    bool (*init)(const struct lux_lora_config *cfg, void *user_ctx);

    /** Power down or release transceiver. Optional (may be nullptr). */
    void (*deinit)(void *user_ctx);

    /** Return true iff hardware radio is initialized and ready for TX/RX. */
    bool (*is_ready)(void *user_ctx);

    /**
     * Transmit a raw bounded LoRa RF frame (1..LUX_LORA_MAX_PACKET_SIZE bytes).
     * Returns bytes transmitted (>0) on success, or negative error code on failure.
     */
    int  (*tx)(const uint8_t *buf, size_t len, void *user_ctx);

    /**
     * Poll/read a received LoRa RF frame into `buf` (up to `max_len`).
     * Must populate `*out_rssi_dbm` and `*out_snr_db` when returning > 0.
     * Returns bytes read (>0), 0 if no packet pending, or negative on error.
     */
    int  (*rx)(uint8_t *buf, size_t max_len,
               int8_t *out_rssi_dbm, int8_t *out_snr_db,
               void *user_ctx);
} lux_lora_radio_ops_t;

/**
 * LoRa RF & Radio Binding Configuration
 */
typedef struct lux_lora_config {
    uint32_t                    frequency_hz;
    uint32_t                    bandwidth_hz;
    uint8_t                     spreading_factor; /* 7..12 */
    uint8_t                     coding_rate;      /* 5..8 (4/5..4/8) */
    int8_t                      tx_power_dbm;     /* -9..22 dBm */
    uint8_t                     sync_word;
    const lux_lora_radio_ops_t *radio_ops;        /* Required for hardware RF */
    void                       *radio_ctx;        /* Passed to radio_ops callbacks */
} lux_lora_config_t;

/**
 * LoRa Transport Telemetry & Diagnostics
 */
typedef struct {
    bool     initialized;
    bool     hardware_attached;
    int      last_status;
    int8_t   last_rssi_dbm;
    int8_t   last_snr_db;
    uint32_t tx_packets;
    uint32_t rx_packets;
    uint32_t tx_errors;
    uint32_t rx_errors;
} lux_lora_stats_t;

/* ── Unified lux_transport_t Instance ───────────────────────────────── */
extern lux_transport_t lux_transport_lora;

/* ── LoRa HAL Management API ────────────────────────────────────────── */

/** Return default RF parameters with `radio_ops = nullptr` (no hardware bound). */
lux_lora_config_t lux_lora_default_config(void);

/**
 * Register a hardware radio backend (SX1262 / SX127x) before or during init.
 * Passing nullptr detaches the radio and marks hardware unavailable.
 */
void lux_lora_register_radio(const lux_lora_radio_ops_t *ops, void *user_ctx);

/** Detach any registered radio backend and reset state. */
void lux_lora_unregister_radio(void);

/** Return last received packet RSSI in dBm (-127 if none). */
int8_t lux_lora_get_last_rssi(void);

/** Return last received packet SNR in dB (0 if none). */
int8_t lux_lora_get_last_snr(void);

/** Return last transport status (LUX_OK, LUX_ERR_NO_HARDWARE, etc.). */
int lux_lora_get_last_status(void);

/** Copy current LoRa driver statistics into `out_stats`. */
void lux_lora_get_stats(lux_lora_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* LUX_TRANSPORT_LORA_H */
