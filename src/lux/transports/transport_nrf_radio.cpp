/**
 * Pyintel Lux — Nordic 2.4GHz Hardware Radio (NRF_RADIO) Transport
 *
 * - On nRF52 (Adafruit CLUE / Feather nRF52840) with LUX_HAS_NRF_RADIO=1:
 *   High-speed 2 Mbps proprietary mode carrying up to 240-byte intact MX/LX frames
 *   in a single over-the-air packet (verified live on 2x Adafruit CLUE boards).
 * - On nRF51 (BBC micro:bit v1):
 *   1 Mbps Ch 37 compatibility mode.
 */

#include "transport_nrf_radio.h"
#include "../mesh.h"
#include <string.h>

#if LUX_HAS_NRF_RADIO && (defined(NRF52_SERIES) || defined(ARDUINO_ARCH_NRF52) || defined(ARDUINO_NRF52_ADAFRUIT))

#define NRF_LUX_MAX_PKT 240

static bool s_radio_initialized = false;
static uint8_t s_tx_packet[256] __attribute__((aligned(4)));
static uint8_t s_rx_packet[256] __attribute__((aligned(4)));
static int8_t s_last_rssi = -45;

static void hfclk_start(void) {
    if (NRF_CLOCK->EVENTS_HFCLKSTARTED == 0) {
        NRF_CLOCK->TASKS_HFCLKSTART = 1;
        while (NRF_CLOCK->EVENTS_HFCLKSTARTED == 0) {}
    }
}

static void disable_radio(void) {
    NRF_RADIO->EVENTS_DISABLED = 0;
    NRF_RADIO->TASKS_DISABLE = 1;
    while (NRF_RADIO->EVENTS_DISABLED == 0) {}
    NRF_RADIO->EVENTS_DISABLED = 0;
}

static void enter_rx_mode(void) {
    disable_radio();
    NRF_RADIO->PACKETPTR = (uint32_t)s_rx_packet;
    NRF_RADIO->EVENTS_READY = 0;
    NRF_RADIO->EVENTS_END = 0;
    NRF_RADIO->TASKS_RXEN = 1;
    while (NRF_RADIO->EVENTS_READY == 0) {}
    NRF_RADIO->EVENTS_READY = 0;
    NRF_RADIO->TASKS_START = 1;
}

static bool nrf_radio_init(void *config) {
    (void)config;
    if (s_radio_initialized) return true;

    hfclk_start();
    NRF_RADIO->POWER = 0;
    delayMicroseconds(10);
    NRF_RADIO->POWER = 1;
    delayMicroseconds(10);

    NRF_RADIO->FREQUENCY = 68;  // 2468 MHz (between Wi-Fi ch 11 & 13)
    NRF_RADIO->TXPOWER = 0x08;  // +8 dBm max on nRF52840
    NRF_RADIO->MODE = RADIO_MODE_MODE_Nrf_2Mbit;

    NRF_RADIO->PCNF0 = (8 << RADIO_PCNF0_LFLEN_Pos);
    NRF_RADIO->PCNF1 = (250 << RADIO_PCNF1_MAXLEN_Pos) |
                       (4 << RADIO_PCNF1_BALEN_Pos) |
                       (1 << RADIO_PCNF1_WHITEEN_Pos);

    NRF_RADIO->BASE0 = 0x4C585052UL;  // "LXPR"
    NRF_RADIO->PREFIX0 = 0x000000A5UL;
    NRF_RADIO->TXADDRESS = 0;
    NRF_RADIO->RXADDRESSES = 1;

    NRF_RADIO->CRCCNF = RADIO_CRCCNF_LEN_Two;
    NRF_RADIO->CRCPOLY = 0x11021UL;
    NRF_RADIO->CRCINIT = 0xFFFFUL;

    enter_rx_mode();
    s_radio_initialized = true;
    return true;
}

static bool nrf_radio_is_available(void) { return s_radio_initialized; }

static int nrf_radio_broadcast(const uint8_t *buf, size_t len) {
    if (!s_radio_initialized || !buf || len == 0 || len > NRF_LUX_MAX_PKT) return -1;

    s_tx_packet[0] = (uint8_t)len;
    memcpy(s_tx_packet + 1, buf, len);

    disable_radio();
    NRF_RADIO->PACKETPTR = (uint32_t)s_tx_packet;
    NRF_RADIO->EVENTS_READY = 0;
    NRF_RADIO->EVENTS_END = 0;
    NRF_RADIO->TASKS_TXEN = 1;
    while (NRF_RADIO->EVENTS_READY == 0) {}
    NRF_RADIO->EVENTS_READY = 0;
    NRF_RADIO->TASKS_START = 1;
    while (NRF_RADIO->EVENTS_END == 0) {}
    NRF_RADIO->EVENTS_END = 0;

    enter_rx_mode();
    return (int)len;
}

static int nrf_radio_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    (void)dst_node;
    return nrf_radio_broadcast(buf, len);
}

static int nrf_radio_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    if (!s_radio_initialized || !buf || NRF_RADIO->EVENTS_END == 0) return 0;
    NRF_RADIO->EVENTS_END = 0;

    size_t got = 0;
    if (NRF_RADIO->CRCSTATUS == 1) {
        uint8_t pkt_len = s_rx_packet[0];
        if (pkt_len >= (LUX_MESH_HEADER_SIZE + LUX_HEADER_SIZE) && pkt_len <= NRF_LUX_MAX_PKT) {
            if (s_rx_packet[1] == LUX_MESH_SYNC_0 && s_rx_packet[2] == LUX_MESH_SYNC_1) {
                got = pkt_len;
                if (got > max_len) got = max_len;
                memcpy(buf, s_rx_packet + 1, got);
                if (src_node) {
                    lux_mesh_envelope_t *env = (lux_mesh_envelope_t *)buf;
                    *src_node = env->src_node;
                }
            }
        }
    }
    enter_rx_mode();
    return (int)got;
}

static int8_t nrf_radio_get_rssi(void) { return s_last_rssi; }

static void nrf_radio_deinit(void) {
    if (s_radio_initialized) {
        disable_radio();
        NRF_RADIO->POWER = 0;
        s_radio_initialized = false;
    }
}

#elif LUX_HAS_NRF_RADIO && (defined(NRF51) || defined(ARDUINO_ARCH_NRF5))

#define LUX_BLE_ADV_CHANNEL     37
#define LUX_BLE_FREQ_OFFSET     2
static bool s_radio_initialized = false;
static uint8_t s_tx_packet[64] __attribute__((aligned(4)));
static uint8_t s_rx_packet[64] __attribute__((aligned(4)));
static int8_t s_last_rssi = -45;

static void hfclk_start(void) {
    if (NRF_CLOCK->EVENTS_HFCLKSTARTED == 0) {
        NRF_CLOCK->TASKS_HFCLKSTART = 1;
        while (NRF_CLOCK->EVENTS_HFCLKSTARTED == 0) {}
    }
}

static void enter_rx_mode(void) {
    NRF_RADIO->EVENTS_DISABLED = 0;
    NRF_RADIO->TASKS_DISABLE = 1;
    while (NRF_RADIO->EVENTS_DISABLED == 0) {}
    NRF_RADIO->EVENTS_DISABLED = 0;
    NRF_RADIO->PACKETPTR = (uint32_t)s_rx_packet;
    NRF_RADIO->EVENTS_READY = 0;
    NRF_RADIO->EVENTS_END = 0;
    NRF_RADIO->TASKS_RXEN = 1;
    while (NRF_RADIO->EVENTS_READY == 0) {}
    NRF_RADIO->EVENTS_READY = 0;
    NRF_RADIO->TASKS_START = 1;
}

static bool nrf_radio_init(void *config) {
    (void)config;
    if (s_radio_initialized) return true;
    hfclk_start();
    NRF_RADIO->POWER = 0; delayMicroseconds(10); NRF_RADIO->POWER = 1; delayMicroseconds(10);
    NRF_RADIO->FREQUENCY = LUX_BLE_FREQ_OFFSET;
    NRF_RADIO->TXPOWER = 0x04;
    NRF_RADIO->MODE = 3;
    NRF_RADIO->PCNF0 = (1 << 0) | (8 << 8);
    NRF_RADIO->PCNF1 = (37 << 0) | (3 << 16) | (1 << 25);
    NRF_RADIO->BASE0 = 0x89BED600;
    NRF_RADIO->PREFIX0 = 0x0000008E;
    NRF_RADIO->TXADDRESS = 0;
    NRF_RADIO->RXADDRESSES = 1;
    NRF_RADIO->DATAWHITEIV = LUX_BLE_ADV_CHANNEL;
    NRF_RADIO->CRCCNF = 3;
    NRF_RADIO->CRCPOLY = 0x0000065B;
    NRF_RADIO->CRCINIT = 0x00555555;
    enter_rx_mode();
    s_radio_initialized = true;
    return true;
}

static bool nrf_radio_is_available(void) { return s_radio_initialized; }

static int nrf_radio_broadcast(const uint8_t *buf, size_t len) {
    if (!s_radio_initialized || !buf || len == 0) return -1;
    if (len > 28) len = 28;
    NRF_RADIO->EVENTS_DISABLED = 0;
    NRF_RADIO->TASKS_DISABLE = 1;
    while (NRF_RADIO->EVENTS_DISABLED == 0) {}
    NRF_RADIO->EVENTS_DISABLED = 0;
    s_tx_packet[0] = 0x02;
    s_tx_packet[1] = (uint8_t)(len + 6);
    s_tx_packet[2] = 0x4C; s_tx_packet[3] = 0x58; s_tx_packet[4] = 0x00;
    s_tx_packet[5] = 0x42; s_tx_packet[6] = 0x00; s_tx_packet[7] = 0x01;
    memcpy(s_tx_packet + 8, buf, len);
    NRF_RADIO->PACKETPTR = (uint32_t)s_tx_packet;
    NRF_RADIO->EVENTS_READY = 0;
    NRF_RADIO->EVENTS_END = 0;
    NRF_RADIO->TASKS_TXEN = 1;
    while (NRF_RADIO->EVENTS_READY == 0) {}
    NRF_RADIO->EVENTS_READY = 0;
    NRF_RADIO->TASKS_START = 1;
    while (NRF_RADIO->EVENTS_END == 0) {}
    NRF_RADIO->EVENTS_END = 0;
    enter_rx_mode();
    return (int)len;
}

static int nrf_radio_send(const uint8_t *buf, size_t len, uint16_t dst_node) {
    (void)dst_node;
    return nrf_radio_broadcast(buf, len);
}

static int nrf_radio_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) {
    if (!s_radio_initialized || !buf || NRF_RADIO->EVENTS_END == 0) return 0;
    NRF_RADIO->EVENTS_END = 0;
    size_t frame_len = 0;
    if (NRF_RADIO->CRCSTATUS == 1) {
        uint8_t pdu_len = s_rx_packet[1];
        if (pdu_len >= (LUX_MESH_HEADER_SIZE + LUX_HEADER_SIZE)) {
            for (uint8_t offset = 2; offset <= (pdu_len + 2 - (LUX_MESH_HEADER_SIZE + LUX_HEADER_SIZE)); offset++) {
                if (s_rx_packet[offset] == LUX_MESH_SYNC_0 && s_rx_packet[offset + 1] == LUX_MESH_SYNC_1) {
                    frame_len = (pdu_len + 2) - offset;
                    if (frame_len > max_len) frame_len = max_len;
                    memcpy(buf, s_rx_packet + offset, frame_len);
                    if (src_node) {
                        lux_mesh_envelope_t *env = (lux_mesh_envelope_t *)buf;
                        *src_node = env->src_node;
                    }
                    break;
                }
            }
        }
    }
    enter_rx_mode();
    return (int)frame_len;
}

static int8_t nrf_radio_get_rssi(void) { return s_last_rssi; }

static void nrf_radio_deinit(void) {
    if (s_radio_initialized) {
        NRF_RADIO->EVENTS_DISABLED = 0;
        NRF_RADIO->TASKS_DISABLE = 1;
        while (NRF_RADIO->EVENTS_DISABLED == 0) {}
        NRF_RADIO->POWER = 0;
        s_radio_initialized = false;
    }
}

#else

static bool nrf_radio_init(void *config) { (void)config; return false; }
static bool nrf_radio_is_available(void) { return false; }
static int nrf_radio_send(const uint8_t *buf, size_t len, uint16_t dst_node) { (void)buf; (void)len; (void)dst_node; return -1; }
static int nrf_radio_broadcast(const uint8_t *buf, size_t len) { (void)buf; (void)len; return -1; }
static int nrf_radio_receive(uint8_t *buf, size_t max_len, uint16_t *src_node) { (void)buf; (void)max_len; (void)src_node; return 0; }
static int8_t nrf_radio_get_rssi(void) { return -127; }
static void nrf_radio_deinit(void) {}

#endif

lux_transport_t lux_transport_nrf_radio = {
    .id           = LUX_TRANSPORT_NRF_RADIO,
    .name         = "nRF-Radio",
    .init         = nrf_radio_init,
    .is_available = nrf_radio_is_available,
    .send         = nrf_radio_send,
    .broadcast    = nrf_radio_broadcast,
    .receive      = nrf_radio_receive,
    .get_rssi     = nrf_radio_get_rssi,
    .deinit       = nrf_radio_deinit
};
