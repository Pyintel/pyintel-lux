/**
 * Pyintel Lux — Official Arduino Library C++ API
 * Ultra-lightweight, zero-heap binary telemetry and autonomous mesh networking engine.
 * 
 * Supports AVR (Uno/Nano/Mega), SAMD21, RP2040/RP2350, ESP32 (S3/C3/C6), ESP8266, STM32.
 */

#ifndef PYINTEL_LUX_ARDUINO_H
#define PYINTEL_LUX_ARDUINO_H

#include <Arduino.h>
#include "lux/lux.h"
#include "lux/mesh.h"
#include "lux/transport.h"
#include "lux/auth.h"
#include "lux/failover.h"
#include "lux/frag.h"
#include "lux/qos.h"
#include "lux/transports/transport_lora.h"

/* Mesh envelope flag bit (upper nibble [7:4] of lux_mesh_envelope_t.flags) */
#define LUX_MESH_FLAG_ACK_REQ 0x10u

/* Completion callback for Lux.sendReliable() */
typedef lux_qos_complete_fn lux_qos_done_cb_t;

class LuxClass {
public:
    LuxClass();

    /* ── Standard Single-Node Telemetry Mode (Backward Compatible) ──── */
    lux_status_t begin(Stream &stream = Serial, unsigned long baud = 115200);
    lux_status_t begin(lux_write_fn custom_write, void *ctx = nullptr);

    /* ── Autonomous Multi-Transport Mesh Mode ───────────────────────── */

    /**
     * Join a UUID-based mesh network across all available communication channels.
     * @param network_uuid String UUID (e.g. "f47ac10b-58cc-4372-a567-0e02b2c3d479")
     * @param wifi_ssid    Optional Wi-Fi SSID (nullptr to skip router Wi-Fi)
     * @param wifi_pass    Optional Wi-Fi password
     * @return LUX_OK on success
     */
    lux_status_t beginMesh(const char *network_uuid,
                           const char *wifi_ssid = nullptr,
                           const char *wifi_pass = nullptr);

    /**
     * Join a UUID-based mesh network specifying a dedicated Serial/UART stream.
     * Useful for Arduino Uno (Pins 0/1), SoftwareSerial, or ESP32 hardware UART2.
     */
    lux_status_t beginMesh(const char *network_uuid,
                           Stream &stream,
                           unsigned long baud = 115200);

    /** Get this board's unique 16-bit Node ID */
    uint16_t getNodeId() const { return _node_id; }

    /** Override this board's Node ID manually */
    void setNodeId(uint16_t id) { _node_id = id; _mesh_core.node_id = id; }

    /** Get the 32-bit hash of the configured Network UUID */
    uint32_t getNetworkHash() const { return _net_hash; }

    /** Is this node running in mesh mode? */
    bool isMeshActive() const { return _mesh_active; }

    /* ── PSK Challenge-Response Authentication API ───────────────────── */
    lux_status_t    setPSK(const uint8_t *psk, size_t len);
    lux_status_t    setPSK(const char *psk_str);
    lux_status_t    authenticatePeer(uint16_t peer_id);
    bool            isPeerAuthenticated(uint16_t peer_id) const;
    lux_auth_ctx_t* getAuthContext() { return &_auth_ctx; }

    /* ── Dynamic Bearer Failover & LoRa Radio API ────────────────────── */
    lux_failover_mgr_t* getFailoverManager() { return &_failover_mgr; }
    lux_bearer_t        getPeerBearer(uint16_t peer_id) const {
        return lux_failover_select_bearer(&_failover_mgr, peer_id);
    }
    bool registerLoRaRadio(const lux_lora_radio_ops_t *ops, void *user_ctx,
                           const lux_lora_config_t *cfg = nullptr);

    /* ── Reliable Delivery (QoS ACK_RETRY + Fragmentation) API ───────── */
    lux_status_t sendReliable(uint16_t target_node,
                              uint16_t symbol,
                              const uint8_t *data,
                              uint16_t len,
                              lux_qos_done_cb_t cb = nullptr,
                              void *cb_ctx = nullptr);
    void         setQosConfig(const lux_qos_config_t &cfg);
    uint8_t      getInflightCount() const { return lux_qos_inflight_count(&_qos_mgr); }

    /* ── Mesh Messaging (Unicast & Broadcast) ────────────────────────── */
    lux_status_t send(uint16_t target_node, uint16_t symbol, uint8_t val);
    lux_status_t send(uint16_t target_node, uint16_t symbol, uint16_t val);
    lux_status_t send(uint16_t target_node, uint16_t symbol, uint32_t val);
    lux_status_t send(uint16_t target_node, uint16_t symbol, int32_t val);
    lux_status_t send(uint16_t target_node, uint16_t symbol, float val);
    lux_status_t send(uint16_t target_node, uint16_t symbol, const uint8_t *data, uint8_t len);
    lux_status_t send(uint16_t target_node, uint16_t symbol, const char *str);

    lux_status_t broadcast(uint16_t symbol, uint8_t val);
    lux_status_t broadcast(uint16_t symbol, uint16_t val);
    lux_status_t broadcast(uint16_t symbol, uint32_t val);
    lux_status_t broadcast(uint16_t symbol, int32_t val);
    lux_status_t broadcast(uint16_t symbol, float val);
    lux_status_t broadcast(uint16_t symbol, const uint8_t *data, uint8_t len);
    lux_status_t broadcast(uint16_t symbol, const char *str);

    /** Relay an intact mesh envelope from a secondary UART/Serial stream to the wireless swarm */
    lux_status_t relayRawMeshFrame(const uint8_t *frame_data, size_t len, lux_transport_id_t incoming_transport = LUX_TRANSPORT_SERIAL);

    /* ── Message Callbacks & Ingestion ───────────────────────────────── */
    void onMessage(uint16_t symbol, LuxMessageHandler handler);
    void onMessage(LuxMessageHandler handler);

    /* ── Peer Discovery & Mesh Visibility ────────────────────────────── */
    uint8_t        getPeerCount() const { return _peer_count; }
    LuxPeer        getPeer(uint8_t index) const;
    const LuxPeer* findPeer(uint16_t node_id) const;
    void           list(Stream &output = Serial);

    const char*    getActiveTransport() const;
    int8_t         getRSSI() const;

    /* ── Live Debug / Monitor Mode ───────────────────────────────────── */
    void debug(bool enable, Stream &output = Serial);
    void setDebugVerbosity(lux_debug_level_t level) { _debug_level = level; }

    /* ── Topology Border Lock & Battery Saver API ────────────────────── */
    /**
     * Initializes network border: broadcasts a topology freeze frame to the entire mesh.
     * All nodes freeze their learned peer routes and power down unused radio protocols
     * (shutting off Wi-Fi/BLE/scan engines) to save massive battery power.
     */
    void initBorder();
    void lockTopology() { initBorder(); }
    void sealBorder()   { initBorder(); }

    void unlockBorder();
    void openBorder()   { unlockBorder(); }
    bool isBorderLocked() const { return _border_locked; }

    /* ── Auto-Healing & Rendezvous Knock ─────────────────────────────── */
    /**
     * Broadcasts a join knock over all radios to request an open rendezvous window
     * from any locked neighbors.
     */
    void knock();
    void setAutoHealing(bool enable = true, uint32_t timeout_ms = 8000);
    bool isAutoHealingEnabled() const { return _auto_heal_enabled; }

    /* ── Core Background Engine ──────────────────────────────────────── */
    lux_status_t tick();
    lux_status_t flush();
    void         setHeartbeatInterval(uint32_t interval_ms);
    void         setFlushTimeout(uint32_t timeout_ms);

    /* ── Direct Telemetry Emit Methods ───────────────────────────────── */
    lux_status_t trace(uint16_t symbol_id);
    lux_status_t trace_none(uint16_t symbol_id);

    lux_status_t trace(uint16_t symbol_id, uint8_t val);
    lux_status_t trace_u8(uint16_t symbol_id, uint8_t val);

    lux_status_t trace(uint16_t symbol_id, uint16_t val);
    lux_status_t trace_u16(uint16_t symbol_id, uint16_t val);

    lux_status_t trace(uint16_t symbol_id, uint32_t val);
    lux_status_t trace_u32(uint16_t symbol_id, uint32_t val);

    lux_status_t trace(uint16_t symbol_id, int8_t val);
    lux_status_t trace(uint16_t symbol_id, int16_t val);
    lux_status_t trace(uint16_t symbol_id, int32_t val);
    lux_status_t trace_i32(uint16_t symbol_id, int32_t val);

    lux_status_t trace(uint16_t symbol_id, float val);
    lux_status_t trace(uint16_t symbol_id, double val);
    lux_status_t trace_f32(uint16_t symbol_id, float val);

    lux_status_t trace(uint16_t symbol_id, const uint8_t *data, uint8_t len);
    lux_status_t trace_bytes(uint16_t symbol_id, const uint8_t *data, uint8_t len);

    lux_status_t trace(uint16_t symbol_id, const char *str);
    lux_status_t trace_str(uint16_t symbol_id, const char *str);
    lux_status_t trace(uint16_t symbol_id, const String &str);
    lux_status_t trace_str(uint16_t symbol_id, const String &str);

    /* ── System Helpers ──────────────────────────────────────────────── */
    lux_status_t heartbeat();
    lux_status_t deviceInfo(const char *board_name, uint32_t version = 1);
    lux_status_t pinReport(uint8_t pin, uint16_t value);
    static uint16_t getFreeRam();
    lux_ctx_t*   getContext() { return &_ctx; }

#if defined(__AVR__) || defined(ARDUINO_ARCH_AVR)
    bool enableTimer1Interrupt(uint16_t freq_hz = 100);
    void disableTimer1Interrupt();
#endif

private:
    lux_ctx_t          _ctx;
    Stream            *_stream;
    uint32_t           _last_heartbeat_ms;
    uint32_t           _heartbeat_interval_ms;
    uint32_t           _last_flush_ms;
    uint32_t           _flush_timeout_ms;
    bool               _is_initialized;

    /* Mesh State */
    bool               _mesh_active;
    bool               _border_locked;
    bool               _auto_heal_enabled;
    uint32_t           _auto_heal_timeout_ms;
    uint32_t           _boot_time_ms;
    uint32_t           _last_peer_packet_ms;
    uint32_t           _auto_seal_deadline_ms;
    uint32_t           _net_hash;
    uint16_t           _node_id;
    uint16_t           _mesh_seq;
    lux_mesh_core_t    _mesh_core;
    lux_auth_ctx_t     _auth_ctx;
    bool               _auth_enabled;
    uint8_t            _psk_buf[LUX_AUTH_MAX_PSK_LEN];
    size_t             _psk_len;
    lux_failover_mgr_t _failover_mgr;
    lux_frag_reassembler_t _frag_reasm;
    lux_qos_mgr_t      _qos_mgr;
    struct QosCbSlot {
        bool              in_use;
        uint16_t          dst_peer;
        uint16_t          seq_num;
        lux_qos_done_cb_t cb;
        void             *ctx;
    };
    QosCbSlot          _qos_cb_slots[LUX_QOS_MAX_INFLIGHT];
    lux_transport_t   *_transports[LUX_MAX_TRANSPORTS];
    uint8_t            _transport_count;

    /* Peer Table */
    LuxPeer            _peers[LUX_MAX_PEERS];
    uint8_t            _peer_count;

    /* Handlers */
    lux_handler_slot_t _handlers[LUX_MAX_HANDLERS];
    uint8_t            _handler_count;
    LuxMessageHandler  _catchall_handler;

    /* Debug Monitor */
    bool               _debug_enabled;
    Stream            *_debug_stream;
    lux_debug_level_t  _debug_level;
    uint32_t           _last_debug_table_ms;

    /* Internal Methods */
    void updatePeer(uint16_t node_id, lux_transport_id_t transport_id, int8_t rssi, uint32_t uptime_ms = 0);
    void pruneDeadPeers();
    void dispatchMessage(uint16_t from_node, uint16_t symbol, const uint8_t *payload, uint8_t len);
    lux_status_t emitMeshFrame(uint16_t dst_node, uint16_t symbol, lux_payload_type_t type, const uint8_t *payload, uint8_t len);
    lux_transport_t* findTransportById(lux_transport_id_t id) const;
    void syncFailoverLocalAvailability();
    void handleAuthSymbol(uint16_t src_node, uint16_t symbol, const uint8_t *payload, uint8_t len, uint32_t now_ms);
    uint16_t effectiveFragMtu(lux_transport_id_t id) const;
    lux_transport_id_t selectUnicastTransport(uint16_t dst_node, const uint8_t *packet, size_t total_len) const;
    void sendQosAck(uint16_t target_node, uint16_t seq_num);
    void printDebugFrame(bool is_rx, uint16_t src, uint16_t dst, uint16_t sym, uint8_t type, const uint8_t *payload, uint8_t len, lux_transport_id_t transport_id, uint8_t hop, bool crc_ok);

    static bool         qosEmitCallback(uint16_t dst_peer, uint16_t seq_num, lux_qos_t qos,
                                        const uint8_t *frame, size_t frame_len, void *user_ctx);
    static void         qosCompleteCallback(uint16_t dst_peer, uint16_t seq_num,
                                            lux_qos_result_t result, uint8_t attempts, void *user_ctx);
    static lux_status_t streamWriteCallback(const uint8_t *buf, size_t len, void *ctx);
    static uint32_t     arduinoMicrosSource();
};

extern LuxClass Lux;

#endif /* PYINTEL_LUX_ARDUINO_H */
