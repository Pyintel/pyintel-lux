/**
 * Pyintel Lux — LoRa Off-Grid Bearer Transport Implementation (Tier 3 Fallback)
 *
 * Strictly zero-heap, callback-backed HAL for SX1262 / SX127x LoRa radios.
 * Never pretends RF packets were transmitted when no hardware backend is attached:
 * returns explicit `LUX_ERR_NO_HARDWARE` / `false` when disconnected.
 */

#include "transport_lora.h"
#include <string.h>

namespace {

struct lora_state_t {
    lux_lora_config_t           config;
    const lux_lora_radio_ops_t *ops;
    void                       *user_ctx;
    bool                        initialized;
    int                         last_status;
    int8_t                      last_rssi_dbm;
    int8_t                      last_snr_db;
    uint32_t                    tx_packets;
    uint32_t                    rx_packets;
    uint32_t                    tx_errors;
    uint32_t                    rx_errors;
};

static lora_state_t g_lora = {
    {
        LUX_LORA_DEFAULT_FREQ_HZ,
        LUX_LORA_DEFAULT_BW_HZ,
        LUX_LORA_DEFAULT_SF,
        LUX_LORA_DEFAULT_CR,
        LUX_LORA_DEFAULT_TX_DBM,
        LUX_LORA_DEFAULT_SYNC_WORD,
        nullptr,
        nullptr
    },
    nullptr,
    nullptr,
    false,
    LUX_ERR_NO_HARDWARE,
    -127,
    0,
    0u,
    0u,
    0u,
    0u
};

static bool has_valid_ops(const lux_lora_radio_ops_t *ops) {
    return ops != nullptr &&
           ops->init != nullptr &&
           ops->tx != nullptr &&
           ops->rx != nullptr;
}

static bool is_hardware_ready(void) {
    if (!g_lora.initialized || !has_valid_ops(g_lora.ops)) {
        return false;
    }
    if (g_lora.ops->is_ready != nullptr) {
        return g_lora.ops->is_ready(g_lora.user_ctx);
    }
    return true;
}

static bool validate_rf_config(const lux_lora_config_t *cfg) {
    if (!cfg) {
        return false;
    }
    if (cfg->frequency_hz == 0u || cfg->bandwidth_hz == 0u) {
        return false;
    }
    if (cfg->spreading_factor < 7u || cfg->spreading_factor > 12u) {
        return false;
    }
    if (cfg->coding_rate < 5u || cfg->coding_rate > 8u) {
        return false;
    }
    return true;
}

static bool lora_init(void *config_ptr) {
    lux_lora_config_t cfg = lux_lora_default_config();
    if (config_ptr != nullptr) {
        cfg = *static_cast<const lux_lora_config_t *>(config_ptr);
    } else {
        /* Preserve previously registered radio_ops if init(nullptr) is called */
        cfg.radio_ops = g_lora.ops;
        cfg.radio_ctx = g_lora.user_ctx;
    }

    if (cfg.radio_ops != nullptr) {
        g_lora.ops = cfg.radio_ops;
        g_lora.user_ctx = cfg.radio_ctx;
    }

    if (!has_valid_ops(g_lora.ops)) {
        g_lora.initialized = false;
        g_lora.last_status = LUX_ERR_NO_HARDWARE;
        return false;
    }

    if (!validate_rf_config(&cfg)) {
        g_lora.initialized = false;
        g_lora.last_status = LUX_ERR_TRANSPORT;
        return false;
    }

    g_lora.config = cfg;
    g_lora.config.radio_ops = g_lora.ops;
    g_lora.config.radio_ctx = g_lora.user_ctx;

    if (!g_lora.ops->init(&g_lora.config, g_lora.user_ctx)) {
        g_lora.initialized = false;
        g_lora.last_status = LUX_ERR_NO_HARDWARE;
        return false;
    }

    g_lora.initialized = true;
    g_lora.last_status = LUX_OK;
    g_lora.last_rssi_dbm = -127;
    g_lora.last_snr_db = 0;
    return true;
}

static bool lora_is_available(void) {
    return is_hardware_ready();
}

static int lora_tx_internal(const uint8_t *buf, size_t len) {
    if (!is_hardware_ready()) {
        g_lora.last_status = LUX_ERR_NO_HARDWARE;
        g_lora.tx_errors += 1u;
        return LUX_ERR_NO_HARDWARE;
    }
    if (!buf) {
        g_lora.last_status = LUX_ERR_NULL;
        g_lora.tx_errors += 1u;
        return LUX_ERR_NULL;
    }
    if (len == 0u || len > LUX_LORA_MAX_PACKET_SIZE) {
        g_lora.last_status = LUX_ERR_OVERFLOW;
        g_lora.tx_errors += 1u;
        return LUX_ERR_OVERFLOW;
    }

    int sent = g_lora.ops->tx(buf, len, g_lora.user_ctx);
    if (sent <= 0) {
        g_lora.last_status = (sent < 0) ? sent : LUX_ERR_TRANSPORT;
        g_lora.tx_errors += 1u;
        return g_lora.last_status;
    }

    g_lora.tx_packets += 1u;
    g_lora.last_status = LUX_OK;
    return sent;
}

static int lora_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    (void)dst_node; /* LoRa RF frames carry dst_node inside the Lux mesh envelope */
    return lora_tx_internal(buf, len);
}

static int lora_broadcast(const uint8_t *buf, size_t len) {
    return lora_tx_internal(buf, len);
}

static int lora_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    if (!is_hardware_ready()) {
        g_lora.last_status = LUX_ERR_NO_HARDWARE;
        return LUX_ERR_NO_HARDWARE;
    }
    if (!buf) {
        g_lora.last_status = LUX_ERR_NULL;
        return LUX_ERR_NULL;
    }
    if (max_len == 0u) {
        g_lora.last_status = LUX_ERR_OVERFLOW;
        return LUX_ERR_OVERFLOW;
    }

    size_t read_cap = (max_len > LUX_LORA_MAX_PACKET_SIZE) ? LUX_LORA_MAX_PACKET_SIZE : max_len;
    int8_t rssi = -127;
    int8_t snr = 0;

    int rx_len = g_lora.ops->rx(buf, read_cap, &rssi, &snr, g_lora.user_ctx);
    if (rx_len < 0) {
        g_lora.last_status = rx_len;
        g_lora.rx_errors += 1u;
        return rx_len;
    }
    if (rx_len == 0) {
        return 0;
    }
    if (static_cast<size_t>(rx_len) > read_cap) {
        /* Defensive bounds guard against misbehaving radio driver */
        g_lora.last_status = LUX_ERR_OVERFLOW;
        g_lora.rx_errors += 1u;
        return LUX_ERR_OVERFLOW;
    }

    g_lora.last_rssi_dbm = rssi;
    g_lora.last_snr_db = snr;
    g_lora.rx_packets += 1u;
    g_lora.last_status = LUX_OK;

    /* Extract src_node from Lux mesh envelope ('MX', >= 12B) if present */
    if (src_node != nullptr) {
        if (rx_len >= 12 && buf[0] == 0x4Du && buf[1] == 0x58u) {
            *src_node = static_cast<uint16_t>(
                static_cast<uint16_t>(buf[6]) |
                (static_cast<uint16_t>(buf[7]) << 8));
        } else {
            *src_node = 0u;
        }
    }

    return rx_len;
}

static int8_t lora_get_rssi(void) {
    return g_lora.last_rssi_dbm;
}

static void lora_deinit(void) {
    if (g_lora.initialized && g_lora.ops != nullptr && g_lora.ops->deinit != nullptr) {
        g_lora.ops->deinit(g_lora.user_ctx);
    }
    g_lora.initialized = false;
    g_lora.last_status = LUX_ERR_NO_HARDWARE;
}

} /* anonymous namespace */

/* ── Public C API ───────────────────────────────────────────────────── */

extern "C" {

lux_transport_t lux_transport_lora = {
    LUX_TRANSPORT_LORA,
    "LoRa",
    lora_init,
    lora_is_available,
    lora_send,
    lora_broadcast,
    lora_receive,
    lora_get_rssi,
    lora_deinit
};

lux_lora_config_t lux_lora_default_config(void) {
    lux_lora_config_t cfg;
    cfg.frequency_hz     = LUX_LORA_DEFAULT_FREQ_HZ;
    cfg.bandwidth_hz     = LUX_LORA_DEFAULT_BW_HZ;
    cfg.spreading_factor = LUX_LORA_DEFAULT_SF;
    cfg.coding_rate      = LUX_LORA_DEFAULT_CR;
    cfg.tx_power_dbm     = LUX_LORA_DEFAULT_TX_DBM;
    cfg.sync_word        = LUX_LORA_DEFAULT_SYNC_WORD;
    cfg.radio_ops        = nullptr;
    cfg.radio_ctx        = nullptr;
    return cfg;
}

void lux_lora_register_radio(const lux_lora_radio_ops_t *ops, void *user_ctx) {
    if (g_lora.initialized) {
        lora_deinit();
    }
    g_lora.ops = ops;
    g_lora.user_ctx = user_ctx;
    g_lora.initialized = false;
    g_lora.last_status = has_valid_ops(ops) ? LUX_OK : LUX_ERR_NO_HARDWARE;
}

void lux_lora_unregister_radio(void) {
    lora_deinit();
    g_lora.ops = nullptr;
    g_lora.user_ctx = nullptr;
    g_lora.last_rssi_dbm = -127;
    g_lora.last_snr_db = 0;
    g_lora.tx_packets = 0u;
    g_lora.rx_packets = 0u;
    g_lora.tx_errors = 0u;
    g_lora.rx_errors = 0u;
    g_lora.last_status = LUX_ERR_NO_HARDWARE;
}

int8_t lux_lora_get_last_rssi(void) {
    return g_lora.last_rssi_dbm;
}

int8_t lux_lora_get_last_snr(void) {
    return g_lora.last_snr_db;
}

int lux_lora_get_last_status(void) {
    return g_lora.last_status;
}

void lux_lora_get_stats(lux_lora_stats_t *out_stats) {
    if (!out_stats) {
        return;
    }
    out_stats->initialized       = g_lora.initialized;
    out_stats->hardware_attached = has_valid_ops(g_lora.ops);
    out_stats->last_status       = g_lora.last_status;
    out_stats->last_rssi_dbm     = g_lora.last_rssi_dbm;
    out_stats->last_snr_db       = g_lora.last_snr_db;
    out_stats->tx_packets        = g_lora.tx_packets;
    out_stats->rx_packets        = g_lora.rx_packets;
    out_stats->tx_errors         = g_lora.tx_errors;
    out_stats->rx_errors         = g_lora.rx_errors;
}

} /* extern "C" */
