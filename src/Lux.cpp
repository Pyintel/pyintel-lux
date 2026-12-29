/**
 * Pyintel Lux — Official Arduino Library C++ Implementation
 * Ultra-lightweight, zero-heap binary telemetry and autonomous mesh networking engine.
 */

#include "Lux.h"
#include "lux/transports/transport_serial.h"
#include "lux/transports/transport_espnow.h"
#include "lux/transports/transport_wifi_udp.h"
#include "lux/transports/transport_ble.h"
#include "lux/transports/transport_nrf_radio.h"

LuxClass Lux;

#if defined(__AVR__) || defined(ARDUINO_ARCH_AVR)
#include <avr/io.h>
#include <avr/interrupt.h>

extern unsigned int __bss_end;
extern unsigned int __heap_start;
extern void *__brkval;

ISR(TIMER1_COMPA_vect) {
    Lux.tick();
}
#endif

/* ── Constructor ──────────────────────────────────────────────────── */
LuxClass::LuxClass()
    : _stream(nullptr),
      _last_heartbeat_ms(0),
      _heartbeat_interval_ms(1000),
      _last_flush_ms(0),
      _flush_timeout_ms(10),
      _is_initialized(false),
      _mesh_active(false),
      _border_locked(false),
      _auto_heal_enabled(true),
      _auto_heal_timeout_ms(8000),
      _boot_time_ms(0),
      _last_peer_packet_ms(0),
      _auto_seal_deadline_ms(0),
      _net_hash(0),
      _node_id(0x0042),
      _mesh_seq(0),
      _auth_enabled(false),
      _psk_len(0),
      _transport_count(0),
      _peer_count(0),
      _handler_count(0),
      _catchall_handler(nullptr),
      _debug_enabled(false),
      _debug_stream(&Serial),
      _debug_level(LUX_DEBUG_FULL),
      _last_debug_table_ms(0) {
    memset(&_ctx, 0, sizeof(_ctx));
    memset(&_auth_ctx, 0, sizeof(_auth_ctx));
    memset(_psk_buf, 0, sizeof(_psk_buf));
    memset(_transports, 0, sizeof(_transports));
    memset(_peers, 0, sizeof(_peers));
    memset(_handlers, 0, sizeof(_handlers));
    memset(_qos_cb_slots, 0, sizeof(_qos_cb_slots));
    lux_mesh_core_init(&_mesh_core, 0, _node_id);
    lux_failover_init(&_failover_mgr, nullptr);
    lux_frag_reasm_init(&_frag_reasm, LUX_FRAG_DEFAULT_TIMEOUT_MS);
    lux_qos_init(&_qos_mgr, nullptr, qosEmitCallback, this, qosCompleteCallback, this);
}

lux_status_t LuxClass::streamWriteCallback(const uint8_t *buf, size_t len, void *ctx) {
    LuxClass *self = (LuxClass *)ctx;
    if (!self) return LUX_ERR_NULL;

    if (self->_mesh_active) {
        // Route via highest-priority available tier (ESP-NOW -> Wi-Fi UDP -> LoRa -> Serial)
        static const lux_transport_id_t tier_order[] = {
            LUX_TRANSPORT_ESPNOW,
            LUX_TRANSPORT_WIFI_UDP,
            LUX_TRANSPORT_LORA,
            LUX_TRANSPORT_BLE,
            LUX_TRANSPORT_NRF_RADIO,
            LUX_TRANSPORT_SERIAL
        };
        for (size_t k = 0; k < sizeof(tier_order) / sizeof(tier_order[0]); k++) {
            lux_transport_t *t = self->findTransportById(tier_order[k]);
            if (t && t->is_available && t->is_available() && t->broadcast) {
                if (t->broadcast(buf, len) >= 0) {
                    return LUX_OK;
                }
            }
        }
        return LUX_ERR_TRANSPORT;
    }

    if (!self->_stream) return LUX_ERR_NULL;
    size_t written = self->_stream->write(buf, len);
    return (written == len) ? LUX_OK : LUX_ERR_TRANSPORT;
}

uint32_t LuxClass::arduinoMicrosSource() {
    return micros();
}

/* ── Standard Single-Node Initialization ──────────────────────────── */
lux_status_t LuxClass::begin(Stream &stream, unsigned long baud) {
    (void)baud;
    _stream = &stream;
    _mesh_active = false;
    lux_transport_serial_set_stream(&stream);

    lux_status_t status = lux_init(&_ctx, streamWriteCallback, this, arduinoMicrosSource);
    if (status != LUX_OK) return status;

    _last_heartbeat_ms = millis();
    _last_flush_ms = millis();
    _is_initialized = true;

    return lux_emit_u8(&_ctx, LUX_SYM_RESET, 0x00);
}

lux_status_t LuxClass::begin(lux_write_fn custom_write, void *ctx) {
    _stream = nullptr;
    _mesh_active = false;

    lux_status_t status = lux_init(&_ctx, custom_write, ctx, arduinoMicrosSource);
    if (status != LUX_OK) return status;

    _last_heartbeat_ms = millis();
    _last_flush_ms = millis();
    _is_initialized = true;

    return lux_emit_u8(&_ctx, LUX_SYM_RESET, 0x00);
}

lux_status_t LuxClass::beginMesh(const char *network_uuid, Stream &stream, unsigned long baud) {
    (void)baud;
    _stream = &stream;
    lux_transport_serial_set_stream(&stream);
    return beginMesh(network_uuid, nullptr, nullptr);
}

/* ── Autonomous Multi-Transport Mesh Initialization ──────────────── */
lux_status_t LuxClass::beginMesh(const char *network_uuid, const char *wifi_ssid, const char *wifi_pass) {
    if (!network_uuid) return LUX_ERR_NULL;

    _mesh_active = true;
    _net_hash = lux_crc32(network_uuid);
    _node_id = lux_generate_node_id();
    _mesh_seq = 0;
    lux_mesh_core_init(&_mesh_core, _net_hash, _node_id);
    _transport_count = 0;
    _peer_count = 0;

    // 1. Register Serial transport (always present)
    lux_transport_serial.init(_stream ? _stream : &Serial);
    _transports[_transport_count++] = &lux_transport_serial;

#if LUX_HAS_ESPNOW
    // 2. Register ESP-NOW transport (ESP32/ESP8266)
    if (lux_transport_espnow.init(nullptr)) {
        _transports[_transport_count++] = &lux_transport_espnow;
    }
#endif

#if LUX_HAS_WIFI_UDP
    // 3. Register Wi-Fi UDP transport if SSID provided
    if (wifi_ssid && strlen(wifi_ssid) > 0) {
        lux_wifi_udp_config_t cfg = {
            .ssid = wifi_ssid,
            .pass = wifi_pass,
            .port = LUX_UDP_PORT
        };
        if (lux_transport_wifi_udp.init(&cfg)) {
            _transports[_transport_count++] = &lux_transport_wifi_udp;
        }
    }
#endif

#if LUX_HAS_BLE
    // 4. Register BLE transport (Nordic nRF52 / ESP32)
    if (lux_transport_ble.init(nullptr)) {
        _transports[_transport_count++] = &lux_transport_ble;
    }
#endif

#if LUX_HAS_NRF_RADIO
    // 5. Register Nordic 2.4GHz Hardware Radio (BBC micro:bit / Adafruit CLUE)
    if (lux_transport_nrf_radio.init(nullptr) && _transport_count < LUX_MAX_TRANSPORTS) {
        _transports[_transport_count++] = &lux_transport_nrf_radio;
    }
#endif

    // 6. Register LoRa transport if hardware radio backend was attached
    if (lux_transport_lora.init(nullptr) && _transport_count < LUX_MAX_TRANSPORTS) {
        _transports[_transport_count++] = &lux_transport_lora;
    }

    // 7. Initialize Connection Manager (Dynamic Bearer Failover), Fragmentation & QoS
    lux_failover_init(&_failover_mgr, nullptr);
    syncFailoverLocalAvailability();
    lux_frag_reasm_init(&_frag_reasm, LUX_FRAG_DEFAULT_TIMEOUT_MS);
    memset(_qos_cb_slots, 0, sizeof(_qos_cb_slots));
    lux_qos_config_t saved_qos_cfg = _qos_mgr.config;
    lux_qos_init(&_qos_mgr, &saved_qos_cfg, qosEmitCallback, this, qosCompleteCallback, this);

    // 8. Initialize Zero-Heap PSK Challenge-Response Auth
    uint64_t seed = ((uint64_t)micros() << 32) ^ ((uint64_t)_node_id << 16) ^ (uint64_t)_net_hash;
    if (seed == 0) seed = 0x517CC1B727220A95ULL;
    if (_psk_len > 0) {
        lux_auth_init(&_auth_ctx, _node_id, _net_hash, _psk_buf, _psk_len, seed);
    } else {
        size_t uuid_len = strlen(network_uuid);
        if (uuid_len > LUX_AUTH_MAX_PSK_LEN) uuid_len = LUX_AUTH_MAX_PSK_LEN;
        if (uuid_len > 0) {
            lux_auth_init(&_auth_ctx, _node_id, _net_hash,
                          (const uint8_t *)network_uuid, uuid_len, seed);
        }
    }
    _auth_enabled = _auth_ctx.psk_set;

    lux_status_t status = lux_init(&_ctx, streamWriteCallback, this, arduinoMicrosSource);
    if (status != LUX_OK) return status;

    _last_heartbeat_ms = millis();
    _last_flush_ms = millis();
    _last_debug_table_ms = millis();
    _is_initialized = true;

    // Broadcast startup heartbeat to announce ourselves to the mesh
    heartbeat();

    return LUX_OK;
}

/* ── PSK Authentication & Failover Helper Methods ─────────────────── */
lux_status_t LuxClass::setPSK(const uint8_t *psk, size_t len) {
    if (!psk || len == 0 || len > LUX_AUTH_MAX_PSK_LEN) return LUX_ERR_NULL;
    memcpy(_psk_buf, psk, len);
    _psk_len = len;
    uint64_t seed = ((uint64_t)micros() << 32) ^ ((uint64_t)_node_id << 16) ^ (uint64_t)_net_hash;
    if (seed == 0) seed = 0x517CC1B727220A95ULL;
    lux_auth_result_t r = lux_auth_init(&_auth_ctx, _node_id, _net_hash, _psk_buf, _psk_len, seed);
    _auth_enabled = (r == LUX_AUTH_OK);
    return (r == LUX_AUTH_OK) ? LUX_OK : LUX_ERR_UNAUTH;
}

lux_status_t LuxClass::setPSK(const char *psk_str) {
    if (!psk_str) return LUX_ERR_NULL;
    return setPSK((const uint8_t *)psk_str, strlen(psk_str));
}

lux_status_t LuxClass::authenticatePeer(uint16_t peer_id) {
    if (!_is_initialized || !_auth_enabled) return LUX_ERR_UNAUTH;
    if (peer_id == LUX_NODE_INVALID || peer_id == LUX_NODE_BROADCAST || peer_id == _node_id) {
        return LUX_ERR_NULL;
    }

    lux_auth_challenge_t chal;
    if (lux_auth_create_challenge(&_auth_ctx, peer_id, millis(), &chal) != LUX_AUTH_OK) {
        return LUX_ERR_UNAUTH;
    }

    uint8_t wire[LUX_AUTH_CHALLENGE_WIRE_SIZE];
    size_t wire_len = lux_auth_encode_challenge(&chal, wire, sizeof(wire));
    if (wire_len == 0) return LUX_ERR_OVERFLOW;

    return emitMeshFrame(peer_id, LUX_SYM_AUTH_CHALLENGE, LUX_TYPE_BYTES, wire, (uint8_t)wire_len);
}

bool LuxClass::isPeerAuthenticated(uint16_t peer_id) const {
    if (!_auth_enabled) return true;
    return lux_auth_is_authenticated(&_auth_ctx, peer_id, millis());
}

bool LuxClass::registerLoRaRadio(const lux_lora_radio_ops_t *ops, void *user_ctx,
                                 const lux_lora_config_t *cfg) {
    lux_lora_register_radio(ops, user_ctx);
    lux_lora_config_t local_cfg = cfg ? *cfg : lux_lora_default_config();
    local_cfg.radio_ops = ops;
    local_cfg.radio_ctx = user_ctx;

    if (!lux_transport_lora.init(&local_cfg)) {
        syncFailoverLocalAvailability();
        return false;
    }

    if (!findTransportById(LUX_TRANSPORT_LORA) && _transport_count < LUX_MAX_TRANSPORTS) {
        _transports[_transport_count++] = &lux_transport_lora;
    }
    syncFailoverLocalAvailability();
    return true;
}

lux_transport_t* LuxClass::findTransportById(lux_transport_id_t id) const {
    for (uint8_t i = 0; i < _transport_count; i++) {
        if (_transports[i] && _transports[i]->id == id) {
            return _transports[i];
        }
    }
    return nullptr;
}

void LuxClass::syncFailoverLocalAvailability() {
    lux_transport_t *t_esp  = findTransportById(LUX_TRANSPORT_ESPNOW);
    lux_transport_t *t_wifi = findTransportById(LUX_TRANSPORT_WIFI_UDP);
    lux_transport_t *t_lora = findTransportById(LUX_TRANSPORT_LORA);

    bool esp_up  = (t_esp  && t_esp->is_available  && t_esp->is_available());
    bool wifi_up = (t_wifi && t_wifi->is_available && t_wifi->is_available());
    bool lora_up = (t_lora && t_lora->is_available && t_lora->is_available());
    lux_failover_set_local_availability(&_failover_mgr, esp_up, wifi_up, lora_up);
}

/* ── Reliable Delivery (QoS ACK_RETRY + Fragmentation) ────────────── */
uint16_t LuxClass::effectiveFragMtu(lux_transport_id_t id) const {
    if (id == LUX_TRANSPORT_BLE) {
        return LUX_FRAG_MTU_BLE;
    }
    return LUX_MAX_PAYLOAD_SIZE; /* 128B matches lux_mesh_pack_frame payload cap */
}

lux_transport_id_t LuxClass::selectUnicastTransport(uint16_t dst_node, const uint8_t *packet, size_t total_len) const {
    lux_bearer_t selected = lux_failover_select_bearer(&_failover_mgr, dst_node);
    if (selected != LUX_BEARER_NONE) {
        lux_transport_t *t = findTransportById(lux_bearer_to_transport(selected));
        if (t && t->is_available && t->is_available() && t->send) {
            if (t->send(packet, total_len, dst_node) >= 0) {
                return t->id;
            }
        }
    }

    static const lux_transport_id_t tier_order[] = {
        LUX_TRANSPORT_ESPNOW,
        LUX_TRANSPORT_WIFI_UDP,
        LUX_TRANSPORT_LORA,
        LUX_TRANSPORT_BLE,
        LUX_TRANSPORT_NRF_RADIO,
        LUX_TRANSPORT_SERIAL
    };
    for (size_t k = 0; k < sizeof(tier_order) / sizeof(tier_order[0]); k++) {
        lux_transport_t *t = findTransportById(tier_order[k]);
        if (t && t->is_available && t->is_available() && t->send) {
            if (t->send(packet, total_len, dst_node) >= 0) {
                return t->id;
            }
        }
    }
    return LUX_TRANSPORT_UNKNOWN;
}

void LuxClass::sendQosAck(uint16_t target_node, uint16_t seq_num) {
    if (!_is_initialized || target_node == LUX_NODE_INVALID || target_node == LUX_NODE_BROADCAST) {
        return;
    }
    lux_qos_ack_t ack;
    ack.target_peer = target_node;
    ack.seq_num     = seq_num;
    ack.status      = LUX_QOS_ACK_STATUS_OK;

    uint8_t wire[LUX_QOS_ACK_PAYLOAD_SIZE];
    size_t wire_len = lux_qos_serialize_ack(&ack, wire, sizeof(wire));
    if (wire_len == 0u) return;

    uint8_t packet[LUX_MESH_MAX_PACKET_SIZE];
    uint16_t ack_tx_seq = _mesh_seq++;
    _mesh_core.seq_counter = _mesh_seq;
    size_t total_len = lux_mesh_pack_frame(
        packet, sizeof(packet),
        _net_hash, _node_id, target_node,
        LUX_DEFAULT_HOP_LIMIT, 0u,
        ack_tx_seq, LUX_SYM_QOS_ACK, micros(),
        (uint8_t)LUX_TYPE_BYTES, wire, (uint8_t)wire_len
    );
    if (total_len > 0u) {
        (void)selectUnicastTransport(target_node, packet, total_len);
    }
}

bool LuxClass::qosEmitCallback(uint16_t dst_peer, uint16_t seq_num, lux_qos_t qos,
                               const uint8_t *frame, size_t frame_len, void *user_ctx) {
    (void)qos;
    LuxClass *self = (LuxClass *)user_ctx;
    if (!self || !frame || frame_len < 2u) return false;

    uint8_t tag = frame[0];
    if (tag == 0x00u) {
        /* Single pre-packed mesh frame */
        return self->selectUnicastTransport(dst_peer, frame + 1u, frame_len - 1u) != LUX_TRANSPORT_UNKNOWN;
    }
    if (tag == 0x01u && frame_len >= 4u) {
        /* Fragmented payload: [0x01, orig_sym_lo, orig_sym_hi, data...] */
        const uint8_t *msg = frame + 1u;
        size_t msg_len = frame_len - 1u;
        lux_bearer_t b = lux_failover_select_bearer(&self->_failover_mgr, dst_peer);
        lux_transport_id_t tid = (b != LUX_BEARER_NONE) ? lux_bearer_to_transport(b) : LUX_TRANSPORT_ESPNOW;
        uint16_t mtu = self->effectiveFragMtu(tid);
        uint8_t frag_cnt = lux_frag_count(msg_len, mtu);
        if (frag_cnt == 0u) return false;

        bool any_sent = false;
        for (uint8_t idx = 0u; idx < frag_cnt; idx++) {
            uint8_t frag_pdu[LUX_MAX_PAYLOAD_SIZE];
            size_t pdu_len = lux_frag_encode_one(msg, msg_len, seq_num, idx, mtu, frag_pdu, sizeof(frag_pdu));
            if (pdu_len == 0u) return false;

            bool is_last = ((uint8_t)(idx + 1u) == frag_cnt);
            uint8_t env_flags = is_last ? LUX_MESH_FLAG_ACK_REQ : 0u;
            uint16_t fseq = is_last ? seq_num : self->_mesh_seq++;
            self->_mesh_core.seq_counter = self->_mesh_seq;

            uint8_t packet[LUX_MESH_MAX_PACKET_SIZE];
            size_t total_len = lux_mesh_pack_frame(
                packet, sizeof(packet),
                self->_net_hash, self->_node_id, dst_peer,
                LUX_DEFAULT_HOP_LIMIT, env_flags,
                fseq, LUX_SYM_FRAG, micros(),
                (uint8_t)LUX_TYPE_BYTES, frag_pdu, (uint8_t)pdu_len
            );
            if (total_len == 0u) return false;
            if (self->selectUnicastTransport(dst_peer, packet, total_len) != LUX_TRANSPORT_UNKNOWN) {
                any_sent = true;
            }
        }
        return any_sent;
    }
    return false;
}

void LuxClass::qosCompleteCallback(uint16_t dst_peer, uint16_t seq_num,
                                   lux_qos_result_t result, uint8_t attempts, void *user_ctx) {
    LuxClass *self = (LuxClass *)user_ctx;
    if (!self) return;

    lux_qos_done_cb_t cb = nullptr;
    void *ctx = nullptr;
    for (size_t i = 0u; i < LUX_QOS_MAX_INFLIGHT; i++) {
        if (self->_qos_cb_slots[i].in_use &&
            self->_qos_cb_slots[i].dst_peer == dst_peer &&
            self->_qos_cb_slots[i].seq_num == seq_num) {
            cb = self->_qos_cb_slots[i].cb;
            ctx = self->_qos_cb_slots[i].ctx;
            memset(&self->_qos_cb_slots[i], 0, sizeof(self->_qos_cb_slots[i]));
            break;
        }
    }
    if (cb) {
        cb(dst_peer, seq_num, result, attempts, ctx);
    }
}

void LuxClass::setQosConfig(const lux_qos_config_t &cfg) {
    lux_qos_set_config(&_qos_mgr, &cfg);
}

lux_status_t LuxClass::sendReliable(uint16_t target_node,
                                    uint16_t symbol,
                                    const uint8_t *data,
                                    uint16_t len,
                                    lux_qos_done_cb_t cb,
                                    void *cb_ctx) {
    if (!_is_initialized) return LUX_ERR_NULL;
    if (target_node == LUX_NODE_INVALID || target_node == LUX_NODE_BROADCAST) return LUX_ERR_NULL;
    if (len > 0u && !data) return LUX_ERR_NULL;
    if (len > (LUX_QOS_MAX_FRAME_SIZE - 3u)) return LUX_ERR_OVERFLOW;

    uint32_t now = millis();
    if (_auth_enabled && !lux_auth_is_authenticated(&_auth_ctx, target_node, now)) {
        const lux_auth_peer_t *ap = lux_auth_find_peer(&_auth_ctx, target_node);
        if (!ap || !ap->has_pending_challenge) {
            authenticatePeer(target_node);
        }
        return LUX_ERR_UNAUTH;
    }

    uint16_t seq = _mesh_seq++;
    _mesh_core.seq_counter = _mesh_seq;

    int cb_idx = -1;
    if (cb) {
        for (size_t i = 0u; i < LUX_QOS_MAX_INFLIGHT; i++) {
            if (!_qos_cb_slots[i].in_use) {
                _qos_cb_slots[i].in_use   = true;
                _qos_cb_slots[i].dst_peer = target_node;
                _qos_cb_slots[i].seq_num  = seq;
                _qos_cb_slots[i].cb       = cb;
                _qos_cb_slots[i].ctx      = cb_ctx;
                cb_idx = (int)i;
                break;
            }
        }
        if (cb_idx < 0) return LUX_ERR_OVERFLOW;
    }

    lux_bearer_t b = lux_failover_select_bearer(&_failover_mgr, target_node);
    lux_transport_id_t tid = (b != LUX_BEARER_NONE) ? lux_bearer_to_transport(b) : LUX_TRANSPORT_ESPNOW;
    uint16_t mtu = effectiveFragMtu(tid);
    uint16_t chunk_cap = lux_frag_chunk_size(mtu);
    bool needs_frag = (len > chunk_cap) || (len > LUX_MAX_PAYLOAD_SIZE);

    uint8_t tagged[LUX_QOS_MAX_FRAME_SIZE];
    size_t tagged_len = 0u;

    if (!needs_frag) {
        tagged[0] = 0x00u;
        size_t packed = lux_mesh_pack_frame(
            tagged + 1u, sizeof(tagged) - 1u,
            _net_hash, _node_id, target_node,
            LUX_DEFAULT_HOP_LIMIT, LUX_MESH_FLAG_ACK_REQ,
            seq, symbol, micros(),
            (uint8_t)LUX_TYPE_BYTES, data, (uint8_t)len
        );
        if (packed == 0u) {
            if (cb_idx >= 0) memset(&_qos_cb_slots[cb_idx], 0, sizeof(_qos_cb_slots[cb_idx]));
            return LUX_ERR_OVERFLOW;
        }
        tagged_len = 1u + packed;
    } else {
        tagged[0] = 0x01u;
        tagged[1] = (uint8_t)(symbol & 0xFFu);
        tagged[2] = (uint8_t)((symbol >> 8) & 0xFFu);
        if (len > 0u) {
            memcpy(tagged + 3u, data, len);
        }
        tagged_len = 3u + len;
    }

    lux_status_t st = lux_qos_send(&_qos_mgr, target_node, seq, LUX_QOS_ACK_RETRY,
                                   tagged, tagged_len, now);
    if (st != LUX_OK && cb_idx >= 0) {
        memset(&_qos_cb_slots[cb_idx], 0, sizeof(_qos_cb_slots[cb_idx]));
    }
    return st;
}

void LuxClass::handleAuthSymbol(uint16_t src_node, uint16_t symbol,
                                const uint8_t *payload, uint8_t len, uint32_t now_ms) {
    if (!_auth_enabled) return;

    if (symbol == LUX_SYM_AUTH_CHALLENGE) {
        lux_auth_challenge_t chal;
        if (!payload || !lux_auth_decode_challenge(payload, len, &chal)) return;
        if (chal.target_id != _node_id && chal.target_id != LUX_NODE_BROADCAST) return;

        lux_auth_response_t resp;
        if (lux_auth_respond_challenge(&_auth_ctx, &chal, &resp) != LUX_AUTH_OK) return;

        uint8_t wire[LUX_AUTH_RESPONSE_WIRE_SIZE];
        size_t wire_len = lux_auth_encode_response(&resp, wire, sizeof(wire));
        if (wire_len > 0) {
            emitMeshFrame(src_node, LUX_SYM_AUTH_RESPONSE, LUX_TYPE_BYTES, wire, (uint8_t)wire_len);
        }

        // Mutual authentication: challenge the peer back if not already authenticated or pending
        const lux_auth_peer_t *ap = lux_auth_find_peer(&_auth_ctx, src_node);
        if (!lux_auth_is_authenticated(&_auth_ctx, src_node, now_ms) &&
            (!ap || !ap->has_pending_challenge)) {
            authenticatePeer(src_node);
        }
    } else if (symbol == LUX_SYM_AUTH_RESPONSE) {
        lux_auth_response_t resp;
        if (!payload || !lux_auth_decode_response(payload, len, &resp)) return;

        lux_auth_result_t vr = lux_auth_verify_response(&_auth_ctx, &resp, now_ms);
        if (vr == LUX_AUTH_OK) {
            uint8_t ok_flag = 1;
            emitMeshFrame(src_node, LUX_SYM_AUTH_ACK, LUX_TYPE_U8, &ok_flag, 1);
            if (_debug_enabled && _debug_stream) {
                _debug_stream->print(F("[AUTH OK] Peer 0x"));
                _debug_stream->println(src_node, HEX);
            }
        } else if (_debug_enabled && _debug_stream) {
            _debug_stream->print(F("[AUTH REJECT] Peer 0x"));
            _debug_stream->print(src_node, HEX);
            _debug_stream->print(F(" err="));
            _debug_stream->println((int)vr);
        }
    }
}

/* ── Mesh Frame Packing & Tiered Failover Emission ────────────────── */
static bool isDiscoveryOrHandshakeSymbol(uint16_t sym) {
    return sym == LUX_SYM_HEARTBEAT ||
           sym == LUX_SYM_BORDER_KNOCK ||
           sym == LUX_SYM_AUTH_CHALLENGE ||
           sym == LUX_SYM_AUTH_RESPONSE ||
           sym == LUX_SYM_AUTH_ACK;
}

lux_status_t LuxClass::emitMeshFrame(uint16_t dst_node, uint16_t symbol, lux_payload_type_t type, const uint8_t *payload, uint8_t len) {
    if (!_is_initialized) return LUX_ERR_NULL;
    if (len > LUX_MAX_PAYLOAD_SIZE) return LUX_ERR_OVERFLOW;
    if (len > 0 && !payload) return LUX_ERR_NULL;

    uint32_t now = millis();

    // Enforce PSK authentication before sending unicast data or privileged commands
    if (_auth_enabled && dst_node != LUX_NODE_BROADCAST && !isDiscoveryOrHandshakeSymbol(symbol)) {
        if (!lux_auth_is_authenticated(&_auth_ctx, dst_node, now)) {
            const lux_auth_peer_t *ap = lux_auth_find_peer(&_auth_ctx, dst_node);
            if (!ap || !ap->has_pending_challenge) {
                authenticatePeer(dst_node);
            }
            return LUX_ERR_UNAUTH;
        }
    }

    uint8_t packet[LUX_MESH_MAX_PACKET_SIZE];
    uint16_t seq = _mesh_seq++;
    _mesh_core.seq_counter = _mesh_seq;

    size_t total_len = lux_mesh_pack_frame(
        packet, sizeof(packet),
        _net_hash,
        _node_id,
        dst_node,
        LUX_DEFAULT_HOP_LIMIT,
        0,
        seq,
        symbol,
        micros(),
        (uint8_t)type,
        payload,
        len
    );
    if (total_len == 0) return LUX_ERR_OVERFLOW;

    bool sent = false;
    lux_transport_id_t used_transport = LUX_TRANSPORT_UNKNOWN;

    if (dst_node != LUX_NODE_BROADCAST) {
        // Unicast: route via Connection Manager's selected bearer (Tier 1 ESP-NOW -> Tier 2 Wi-Fi UDP -> Tier 3 LoRa)
        lux_bearer_t selected = lux_failover_select_bearer(&_failover_mgr, dst_node);
        if (selected != LUX_BEARER_NONE) {
            lux_transport_t *t = findTransportById(lux_bearer_to_transport(selected));
            if (t && t->is_available && t->is_available() && t->send) {
                if (t->send(packet, total_len, dst_node) >= 0) {
                    sent = true;
                    used_transport = t->id;
                }
            }
        }

        // Ordered tier fallback if peer not yet in failover table or selected bearer unavailable
        if (!sent) {
            static const lux_transport_id_t tier_order[] = {
                LUX_TRANSPORT_ESPNOW,
                LUX_TRANSPORT_WIFI_UDP,
                LUX_TRANSPORT_LORA,
                LUX_TRANSPORT_BLE,
                LUX_TRANSPORT_NRF_RADIO,
                LUX_TRANSPORT_SERIAL
            };
            for (size_t k = 0; k < sizeof(tier_order) / sizeof(tier_order[0]); k++) {
                lux_transport_t *t = findTransportById(tier_order[k]);
                if (t && t->is_available && t->is_available() && t->send) {
                    if (t->send(packet, total_len, dst_node) >= 0) {
                        sent = true;
                        used_transport = t->id;
                        break;
                    }
                }
            }
        }
    } else if (symbol == LUX_SYM_HEARTBEAT ||
               symbol == LUX_SYM_BORDER_KNOCK ||
               symbol == LUX_SYM_BORDER_LOCK ||
               symbol == LUX_SYM_BORDER_UNLOCK) {
        // Discovery / heartbeat / border control broadcasts span active bearers so
        // peers observe per-bearer RSSI for failover and hysteresis promotion
        for (uint8_t i = 0; i < _transport_count; i++) {
            if (_transports[i] && _transports[i]->is_available && _transports[i]->is_available() &&
                _transports[i]->broadcast) {
                if (_transports[i]->broadcast(packet, total_len) >= 0) {
                    sent = true;
                    if (used_transport == LUX_TRANSPORT_UNKNOWN) {
                        used_transport = _transports[i]->id;
                    }
                }
            }
        }
    } else {
        // General broadcast data: use highest-priority available tier (no blind flooding)
        static const lux_transport_id_t tier_order[] = {
            LUX_TRANSPORT_ESPNOW,
            LUX_TRANSPORT_WIFI_UDP,
            LUX_TRANSPORT_LORA,
            LUX_TRANSPORT_BLE,
            LUX_TRANSPORT_NRF_RADIO,
            LUX_TRANSPORT_SERIAL
        };
        for (size_t k = 0; k < sizeof(tier_order) / sizeof(tier_order[0]); k++) {
            lux_transport_t *t = findTransportById(tier_order[k]);
            if (t && t->is_available && t->is_available() && t->broadcast) {
                if (t->broadcast(packet, total_len) >= 0) {
                    sent = true;
                    used_transport = t->id;
                    break;
                }
            }
        }
    }

    // Debug Monitor Logging
    if (_debug_enabled && _debug_stream && _debug_level >= LUX_DEBUG_TRAFFIC) {
        printDebugFrame(false, _node_id, dst_node, symbol, (uint8_t)type, payload, len,
                        used_transport, LUX_DEFAULT_HOP_LIMIT, true);
    }

    return sent ? LUX_OK : LUX_ERR_TRANSPORT;
}

/* ── Typed Mesh Send & Broadcast ─────────────────────────────────── */
lux_status_t LuxClass::send(uint16_t target_node, uint16_t symbol, uint8_t val) {
    return emitMeshFrame(target_node, symbol, LUX_TYPE_U8, &val, 1);
}

lux_status_t LuxClass::send(uint16_t target_node, uint16_t symbol, uint16_t val) {
    uint8_t raw[2] = { (uint8_t)(val & 0xFF), (uint8_t)((val >> 8) & 0xFF) };
    return emitMeshFrame(target_node, symbol, LUX_TYPE_U16, raw, 2);
}

lux_status_t LuxClass::send(uint16_t target_node, uint16_t symbol, uint32_t val) {
    uint8_t raw[4] = {
        (uint8_t)(val & 0xFF), (uint8_t)((val >> 8) & 0xFF),
        (uint8_t)((val >> 16) & 0xFF), (uint8_t)((val >> 24) & 0xFF)
    };
    return emitMeshFrame(target_node, symbol, LUX_TYPE_U32, raw, 4);
}

lux_status_t LuxClass::send(uint16_t target_node, uint16_t symbol, int32_t val) {
    return send(target_node, symbol, (uint32_t)val);
}

lux_status_t LuxClass::send(uint16_t target_node, uint16_t symbol, float val) {
    uint8_t raw[4];
    memcpy(raw, &val, 4);
    return emitMeshFrame(target_node, symbol, LUX_TYPE_F32, raw, 4);
}

lux_status_t LuxClass::send(uint16_t target_node, uint16_t symbol, const uint8_t *data, uint8_t len) {
    return emitMeshFrame(target_node, symbol, LUX_TYPE_BYTES, data, len);
}

lux_status_t LuxClass::send(uint16_t target_node, uint16_t symbol, const char *str) {
    if (!str) return LUX_ERR_NULL;
    return emitMeshFrame(target_node, symbol, LUX_TYPE_BYTES, (const uint8_t *)str, (uint8_t)strlen(str));
}

lux_status_t LuxClass::broadcast(uint16_t symbol, uint8_t val) {
    return send(LUX_NODE_BROADCAST, symbol, val);
}

lux_status_t LuxClass::broadcast(uint16_t symbol, uint16_t val) {
    return send(LUX_NODE_BROADCAST, symbol, val);
}

lux_status_t LuxClass::broadcast(uint16_t symbol, uint32_t val) {
    return send(LUX_NODE_BROADCAST, symbol, val);
}

lux_status_t LuxClass::broadcast(uint16_t symbol, int32_t val) {
    return send(LUX_NODE_BROADCAST, symbol, val);
}

lux_status_t LuxClass::broadcast(uint16_t symbol, float val) {
    return send(LUX_NODE_BROADCAST, symbol, val);
}

lux_status_t LuxClass::broadcast(uint16_t symbol, const uint8_t *data, uint8_t len) {
    return send(LUX_NODE_BROADCAST, symbol, data, len);
}

lux_status_t LuxClass::broadcast(uint16_t symbol, const char *str) {
    return send(LUX_NODE_BROADCAST, symbol, str);
}

/* ── Message Callbacks & Ingestion ───────────────────────────────── */
void LuxClass::onMessage(uint16_t symbol, LuxMessageHandler handler) {
    if (!handler) return;
    for (uint8_t i = 0; i < _handler_count; i++) {
        if (_handlers[i].symbol_id == symbol) {
            _handlers[i].handler = handler;
            return;
        }
    }
    if (_handler_count < LUX_MAX_HANDLERS) {
        _handlers[_handler_count].symbol_id = symbol;
        _handlers[_handler_count].handler = handler;
        _handler_count++;
    }
}

void LuxClass::onMessage(LuxMessageHandler handler) {
    _catchall_handler = handler;
}

void LuxClass::dispatchMessage(uint16_t from_node, uint16_t symbol, const uint8_t *payload, uint8_t len) {
    bool handled = false;
    for (uint8_t i = 0; i < _handler_count; i++) {
        if (_handlers[i].symbol_id == symbol && _handlers[i].handler) {
            _handlers[i].handler(from_node, symbol, payload, len);
            handled = true;
        }
    }
    if (!handled && _catchall_handler) {
        _catchall_handler(from_node, symbol, payload, len);
    }
}

/* ── Peer Table Management ────────────────────────────────────────── */
void LuxClass::updatePeer(uint16_t node_id, lux_transport_id_t transport_id, int8_t rssi, uint32_t uptime_ms) {
    if (node_id == 0x0000 || node_id == _node_id) return;

    for (uint8_t i = 0; i < _peer_count; i++) {
        if (_peers[i].node_id == node_id) {
            _peers[i].transports |= (1 << transport_id);
            _peers[i].rssi = rssi;
            _peers[i].last_seen_ms = millis();
            if (uptime_ms > 0) _peers[i].uptime_ms = uptime_ms;
            _peers[i].rx_count++;
            _peers[i].alive = true;
            return;
        }
    }

    if (_peer_count < LUX_MAX_PEERS) {
        LuxPeer &p = _peers[_peer_count++];
        p.node_id = node_id;
        p.transports = (1 << transport_id);
        p.rssi = rssi;
        p.last_seen_ms = millis();
        p.uptime_ms = uptime_ms;
        p.rx_count = 1;
        p.tx_count = 0;
        p.alive = true;

        if (_debug_enabled && _debug_stream) {
            _debug_stream->print(F("[PEER DISCOVERED] Node: 0x"));
            _debug_stream->print(node_id, HEX);
            _debug_stream->print(F(" | RSSI: "));
            _debug_stream->print(rssi);
            _debug_stream->println(F(" dBm"));
        }
    }
}

void LuxClass::pruneDeadPeers() {
    uint32_t now = millis();
    for (uint8_t i = 0; i < _peer_count; i++) {
        if (now - _peers[i].last_seen_ms > LUX_PEER_TIMEOUT_MS) {
            _peers[i].alive = false;
        }
    }
}

LuxPeer LuxClass::getPeer(uint8_t index) const {
    if (index < _peer_count) {
        return _peers[index];
    }
    LuxPeer empty;
    memset(&empty, 0, sizeof(empty));
    return empty;
}

const LuxPeer* LuxClass::findPeer(uint16_t node_id) const {
    for (uint8_t i = 0; i < _peer_count; i++) {
        if (_peers[i].node_id == node_id) {
            return &_peers[i];
        }
    }
    return nullptr;
}

/* ── ASCII Mesh Device List Table ─────────────────────────────────── */
void LuxClass::list(Stream &out) {
    out.println();
    out.println(F("┌────────┬────────────────────────────┬───────┬─────────┬────────┐"));
    out.println(F("│ Node   │ Transports                 │ RSSI  │ Uptime  │ Status │"));
    out.println(F("├────────┼────────────────────────────┼───────┼─────────┼────────┤"));

    // Self
    out.print(F("│ 0x"));
    if (_node_id < 0x1000) out.print('0');
    if (_node_id < 0x0100) out.print('0');
    if (_node_id < 0x0010) out.print('0');
    out.print(_node_id, HEX);
    out.print(F(" │ Serial"));
#if LUX_HAS_ESPNOW
    out.print(F("+NOW"));
#endif
#if LUX_HAS_WIFI_UDP
    out.print(F("+WiFi"));
#endif
#if LUX_HAS_NRF_RADIO
    out.print(F("+nRF-Radio"));
#endif
    out.print(F(" (ME)           │   0   │ "));
    out.print(millis() / 1000);
    out.print(F("s   │ ● LIVE │\n"));

    // Peers
    for (uint8_t i = 0; i < _peer_count; i++) {
        out.print(F("│ 0x"));
        if (_peers[i].node_id < 0x1000) out.print('0');
        if (_peers[i].node_id < 0x0100) out.print('0');
        if (_peers[i].node_id < 0x0010) out.print('0');
        out.print(_peers[i].node_id, HEX);
        out.print(F(" │ "));

        if (_peers[i].transports & LUX_FLAG_TRANSPORT_ESPNOW) out.print(F("ESP-NOW "));
        if (_peers[i].transports & LUX_FLAG_TRANSPORT_WIFI_UDP) out.print(F("WiFi-UDP "));
        if (_peers[i].transports & LUX_FLAG_TRANSPORT_NRF_RADIO) out.print(F("nRF-Radio "));
        if (_peers[i].transports & LUX_FLAG_TRANSPORT_SERIAL) out.print(F("Serial "));

        out.print(F("         │  "));
        out.print(_peers[i].rssi);
        out.print(F("  │ "));
        out.print(_peers[i].uptime_ms / 1000);
        out.print(F("s   │ "));
        out.println(_peers[i].alive ? F("● LIVE │") : F("○ IDLE │"));
    }

    out.println(F("└────────┴────────────────────────────┴───────┴─────────┴────────┘"));
    out.println();
}

const char* LuxClass::getActiveTransport() const {
    if (_transport_count == 0) return "None";
    return _transports[0]->name;
}

int8_t LuxClass::getRSSI() const {
    int8_t best = -127;
    for (uint8_t i = 0; i < _transport_count; i++) {
        if (_transports[i] && _transports[i]->is_available()) {
            int8_t r = _transports[i]->get_rssi();
            if (r > best) best = r;
        }
    }
    return best;
}

/* ── Debug Monitor Mode ───────────────────────────────────────────── */
void LuxClass::debug(bool enable, Stream &output) {
    _debug_enabled = enable;
    _debug_stream = &output;

    if (enable && _debug_stream) {
        _debug_stream->println();
        _debug_stream->println(F("╔══════════════════════════════════════════════════════════════╗"));
        _debug_stream->println(F("║  PYINTEL LUX — PROMISCUOUS MESH MONITOR                      ║"));
        _debug_stream->print(F("║  This Node: 0x"));
        _debug_stream->print(_node_id, HEX);
        _debug_stream->print(F(" | Net Hash: 0x"));
        _debug_stream->print(_net_hash, HEX);
        _debug_stream->println(F("                   ║"));
        _debug_stream->println(F("╚══════════════════════════════════════════════════════════════╝"));
    }
}

void LuxClass::printDebugFrame(bool is_rx, uint16_t src, uint16_t dst, uint16_t sym, uint8_t type, const uint8_t *payload, uint8_t len, lux_transport_id_t transport_id, uint8_t hop, bool crc_ok) {
    (void)transport_id;
    if (!_debug_stream) return;

    _debug_stream->print(is_rx ? F("← RX ") : F("→ TX "));
    _debug_stream->print(F("src=0x")); _debug_stream->print(src, HEX);
    _debug_stream->print(F(" dst="));
    if (dst == LUX_NODE_BROADCAST) {
        _debug_stream->print(F("BCAST"));
    } else {
        _debug_stream->print(F("0x")); _debug_stream->print(dst, HEX);
    }
    _debug_stream->print(F(" sym=0x")); _debug_stream->print(sym, HEX);
    _debug_stream->print(F(" type=")); _debug_stream->print(type);
    _debug_stream->print(F(" len=")); _debug_stream->print(len);

    if (payload && len > 0) {
        _debug_stream->print(F(" val="));
        if (type == LUX_TYPE_U8) {
            _debug_stream->print(payload[0]);
        } else if (type == LUX_TYPE_U16 && len >= 2) {
            uint16_t v = payload[0] | (payload[1] << 8);
            _debug_stream->print(v);
        } else if (type == LUX_TYPE_U32 && len >= 4) {
            uint32_t v = (uint32_t)payload[0] | ((uint32_t)payload[1] << 8) | ((uint32_t)payload[2] << 16) | ((uint32_t)payload[3] << 24);
            _debug_stream->print(v);
        } else if (type == LUX_TYPE_F32 && len >= 4) {
            float f;
            memcpy(&f, payload, 4);
            _debug_stream->print(f, 2);
        } else {
            for (uint8_t i = 0; i < len && i < 8; i++) {
                _debug_stream->print((char)payload[i]);
            }
        }
    }

    _debug_stream->print(F(" hop=")); _debug_stream->print(hop);
    _debug_stream->print(F(" crc=")); _debug_stream->println(crc_ok ? F("OK") : F("ERR"));
}

/* ── Background Ingestion & Non-Blocking Tick Engine ──────────────── */
lux_status_t LuxClass::tick() {
    if (!_is_initialized) return LUX_ERR_NULL;

    uint32_t now = millis();
    if (_boot_time_ms == 0) {
        _boot_time_ms = now;
        _last_peer_packet_ms = now;
    }

    // 0. Auto-Seal Temporary Rendezvous Window Check
    if (_auto_seal_deadline_ms > 0 && now >= _auto_seal_deadline_ms) {
        _auto_seal_deadline_ms = 0;
        initBorder();
    }

    // 0.1 Auto-Healing Watchdog Check: if locked and lost all peers, heal network
    if (_mesh_active && _border_locked && _auto_heal_enabled && _peer_count > 0) {
        if (now - _last_peer_packet_ms > _auto_heal_timeout_ms) {
            unlockBorder();
            knock();
            if (_debug_enabled && _debug_stream) {
                _debug_stream->println(F("🩹 [AUTO-HEAL TRIGGERED] Link lost. Promiscuous discovery re-enabled."));
            }
        }
    }

    // 1. Heartbeat generator
    if (_heartbeat_interval_ms > 0 && (now - _last_heartbeat_ms >= _heartbeat_interval_ms)) {
        heartbeat();
        _last_heartbeat_ms = now;
    }

    // 2. Buffer flush timeout
    if (_ctx.tx_buf_len > 0 && (now - _last_flush_ms >= _flush_timeout_ms)) {
        flush();
    }

    // 3. Multi-Transport Ingestion Loop (via Canonical Mesh Core + Auth + Failover)
    uint8_t rx_buf[LUX_MESH_MAX_PACKET_SIZE];

    for (uint8_t i = 0; i < _transport_count; i++) {
        if (!_transports[i] || !_transports[i]->is_available()) continue;

        uint16_t src_node = 0;
        int received_bytes = _transports[i]->receive(rx_buf, sizeof(rx_buf), &src_node);
        if (received_bytes <= 0 || (size_t)received_bytes > sizeof(rx_buf)) continue;

        lux_mesh_parsed_frame_t parsed;
        lux_mesh_frame_status_t frame_status = LUX_FRAME_OK;
        uint8_t action = lux_mesh_core_process_rx(
            &_mesh_core, rx_buf, (size_t)received_bytes, now, &parsed, &frame_status
        );

        if (frame_status == LUX_FRAME_ERR_CRC && _debug_enabled && _debug_stream) {
            _debug_stream->println(F("[CRC ERROR] Full-frame CRC-16 mismatch"));
        }
        if (action == LUX_INGEST_DROP) continue;

        _last_peer_packet_ms = now;
        const uint8_t *payload_ptr = parsed.payload;
        uint8_t payload_len = parsed.payload_len;

        // Capture real per-packet RSSI and learn ESP-NOW unicast MAC
        int8_t pkt_rssi = _transports[i]->get_rssi ? _transports[i]->get_rssi() : 0;
#if LUX_HAS_ESPNOW
        if (_transports[i]->id == LUX_TRANSPORT_ESPNOW) {
            pkt_rssi = lux_espnow_get_last_rssi();
            uint8_t src_mac[6] = {0};
            if (!lux_espnow_has_peer(parsed.env.src_node) && lux_espnow_get_last_src_mac(src_mac)) {
                lux_espnow_register_peer(parsed.env.src_node, src_mac, nullptr, 0);
            }
        }
#endif

        // Update peer table & Connection Manager (Failover State Machine)
        uint32_t peer_uptime = 0;
        if (parsed.inner.symbol_id == LUX_SYM_HEARTBEAT &&
            parsed.inner.payload_type == LUX_TYPE_U32 &&
            payload_ptr && payload_len >= 4) {
            peer_uptime = (uint32_t)payload_ptr[0] | ((uint32_t)payload_ptr[1] << 8) |
                          ((uint32_t)payload_ptr[2] << 16) | ((uint32_t)payload_ptr[3] << 24);
        }
        updatePeer(parsed.env.src_node, _transports[i]->id, pkt_rssi, peer_uptime);

        lux_bearer_t rx_bearer = lux_transport_to_bearer(_transports[i]->id);
        if (rx_bearer != LUX_BEARER_NONE) {
            lux_failover_on_heartbeat(&_failover_mgr, parsed.env.src_node, rx_bearer, pkt_rssi, now);
        }

        // Debug print
        if (_debug_enabled && _debug_stream && _debug_level >= LUX_DEBUG_TRAFFIC) {
            printDebugFrame(true, parsed.env.src_node, parsed.env.dst_node, parsed.inner.symbol_id,
                            parsed.inner.payload_type, payload_ptr, payload_len,
                            _transports[i]->id, parsed.env.hop_count, true);
        }

        // Deliver to local handlers if addressed to us or broadcast
        if (action & LUX_INGEST_LOCAL) {
            uint16_t sym = parsed.inner.symbol_id;

            // 3a. Auth handshake & QoS ACK frames are always processed immediately
            if (sym == LUX_SYM_AUTH_CHALLENGE ||
                sym == LUX_SYM_AUTH_RESPONSE ||
                sym == LUX_SYM_AUTH_ACK) {
                handleAuthSymbol(parsed.env.src_node, sym, payload_ptr, payload_len, now);
            } else if (sym == LUX_SYM_QOS_ACK) {
                (void)lux_qos_on_ack_payload(&_qos_mgr, parsed.env.src_node, payload_ptr, payload_len);
            } else if (sym == LUX_SYM_HEARTBEAT || sym == LUX_SYM_BORDER_KNOCK) {
                // Discovery / straggler knock: trigger challenge if peer not yet authenticated
                if (sym == LUX_SYM_BORDER_KNOCK && _border_locked) {
                    unlockBorder();
                    _auto_seal_deadline_ms = now + 6000;
                    if (_debug_enabled && _debug_stream) {
                        _debug_stream->println(F("🚪 [RENDEZVOUS WINDOW OPENED] Admitting new node for 6s."));
                    }
                }
                if (_auth_enabled && !lux_auth_is_authenticated(&_auth_ctx, parsed.env.src_node, now)) {
                    const lux_auth_peer_t *ap = lux_auth_find_peer(&_auth_ctx, parsed.env.src_node);
                    if (!ap || !ap->has_pending_challenge) {
                        authenticatePeer(parsed.env.src_node);
                    }
                } else {
                    dispatchMessage(parsed.env.src_node, sym, payload_ptr, payload_len);
                }
            } else {
                // 3b. Authorization gate: reject unauthenticated data & BORDER_LOCK / BORDER_UNLOCK
                if (_auth_enabled &&
                    lux_auth_authorize_symbol(&_auth_ctx, parsed.env.src_node, sym, now) != LUX_AUTH_OK) {
                    const lux_auth_peer_t *ap = lux_auth_find_peer(&_auth_ctx, parsed.env.src_node);
                    if (!ap || !ap->has_pending_challenge) {
                        authenticatePeer(parsed.env.src_node);
                    }
                    if (_debug_enabled && _debug_stream) {
                        _debug_stream->print(F("[UNAUTH DROP] Peer 0x"));
                        _debug_stream->print(parsed.env.src_node, HEX);
                        _debug_stream->print(F(" sym=0x"));
                        _debug_stream->println(sym, HEX);
                    }
                } else {
                    // Authenticated BORDER_LOCK / BORDER_UNLOCK & user data dispatch
                    if (sym == LUX_SYM_BORDER_LOCK && !_border_locked) {
                        _border_locked = true;
                        uint8_t active_mask = 0;
                        for (uint8_t p = 0; p < _peer_count; p++) {
                            if (_peers[p].alive) active_mask |= _peers[p].transports;
                        }
                        active_mask |= LUX_FLAG_TRANSPORT_SERIAL;
                        for (uint8_t t = 0; t < _transport_count; t++) {
                            if (_transports[t] && !(active_mask & (1U << _transports[t]->id))) {
                                if (_transports[t]->deinit) _transports[t]->deinit();
                            }
                        }
                        syncFailoverLocalAvailability();
                    } else if (sym == LUX_SYM_BORDER_UNLOCK && _border_locked) {
                        _border_locked = false;
                        for (uint8_t t = 0; t < _transport_count; t++) {
                            if (_transports[t] && _transports[t]->init) _transports[t]->init(nullptr);
                        }
                        syncFailoverLocalAvailability();
                    }

                    if (sym == LUX_SYM_FRAG) {
                        uint8_t reasm_buf[LUX_FRAG_MAX_MSG_SIZE];
                        size_t reasm_len = 0u;
                        uint16_t rx_mtu = effectiveFragMtu(_transports[i]->id);
                        lux_frag_reasm_status_t fst = lux_frag_reasm_feed(
                            &_frag_reasm, parsed.env.src_node, rx_mtu,
                            payload_ptr, payload_len, now,
                            reasm_buf, sizeof(reasm_buf), &reasm_len
                        );
                        if (fst == LUX_FRAG_REASM_COMPLETE && reasm_len >= 2u) {
                            if ((parsed.env.flags & LUX_MESH_FLAG_ACK_REQ) &&
                                parsed.env.dst_node == _node_id) {
                                sendQosAck(parsed.env.src_node, parsed.inner.seq_num);
                            }
                            uint16_t orig_sym = (uint16_t)((uint16_t)reasm_buf[0] |
                                                           ((uint16_t)reasm_buf[1] << 8));
                            dispatchMessage(parsed.env.src_node, orig_sym,
                                            reasm_buf + 2u, (uint8_t)(reasm_len - 2u));
                        }
                    } else {
                        if ((parsed.env.flags & LUX_MESH_FLAG_ACK_REQ) &&
                            parsed.env.dst_node == _node_id) {
                            sendQosAck(parsed.env.src_node, parsed.inner.seq_num);
                        }
                        dispatchMessage(parsed.env.src_node, sym, payload_ptr, payload_len);
                    }
                }
            }
        }

        // Multi-hop relay: hop_count already decremented & CRC-16 updated by canonical core
        if (action & LUX_INGEST_RELAY) {
            for (uint8_t j = 0; j < _transport_count; j++) {
                if (j != i && _transports[j] && _transports[j]->is_available()) {
                    _transports[j]->broadcast(rx_buf, parsed.total_len);
                }
            }
        }
    }

    // 4. Prune dead peers, expire stale auth/frag state, tick failover & QoS retries
    pruneDeadPeers();
    if (_auth_enabled) {
        lux_auth_prune_expired(&_auth_ctx, now);
    }
    lux_frag_reasm_gc(&_frag_reasm, now);
    lux_qos_tick(&_qos_mgr, now);
    syncFailoverLocalAvailability();
    lux_failover_tick(&_failover_mgr, now);

    // 5. Periodic Full Debug Status Table
    if (_debug_enabled && _debug_stream && _debug_level == LUX_DEBUG_FULL && (now - _last_debug_table_ms >= 5000)) {
        list(*_debug_stream);
        _last_debug_table_ms = now;
    }

    return LUX_OK;
}

lux_status_t LuxClass::relayRawMeshFrame(const uint8_t *frame_data, size_t len, lux_transport_id_t incoming_transport) {
    if (!frame_data) return LUX_ERR_NULL;
    if (len < LUX_MESH_MIN_PACKET_SIZE) return LUX_ERR_TRUNCATED;
    if (len > LUX_MESH_MAX_PACKET_SIZE) return LUX_ERR_OVERFLOW;

    uint8_t relay_buf[LUX_MESH_MAX_PACKET_SIZE];
    memcpy(relay_buf, frame_data, len);

    lux_mesh_parsed_frame_t parsed;
    lux_mesh_frame_status_t frame_status = LUX_FRAME_OK;
    uint8_t action = lux_mesh_core_process_rx(
        &_mesh_core, relay_buf, len, millis(), &parsed, &frame_status
    );

    if (frame_status == LUX_FRAME_ERR_CRC) return LUX_ERR_CRC;
    if (frame_status == LUX_FRAME_ERR_TRUNCATED || frame_status == LUX_FRAME_ERR_TOO_SHORT) return LUX_ERR_TRUNCATED;
    if (frame_status != LUX_FRAME_OK) return LUX_ERR_TRANSPORT;
    if (action == LUX_INGEST_DROP) return LUX_OK; // Filtered by net_hash, loop, or dedup

    const uint8_t *payload_ptr = parsed.payload;
    uint8_t payload_len = parsed.payload_len;

    // 1. Update peer table for the originating wired node (Pico / Uno)
    uint32_t peer_uptime = 0;
    if (parsed.inner.symbol_id == LUX_SYM_HEARTBEAT &&
        parsed.inner.payload_type == LUX_TYPE_U32 &&
        payload_ptr && payload_len >= 4) {
        peer_uptime = (uint32_t)payload_ptr[0] | ((uint32_t)payload_ptr[1] << 8) |
                      ((uint32_t)payload_ptr[2] << 16) | ((uint32_t)payload_ptr[3] << 24);
    }
    updatePeer(parsed.env.src_node, incoming_transport, 0, peer_uptime);

    // 2. Print debug stream to PC USB Serial
    if (_debug_enabled && _debug_stream) {
        printDebugFrame(true, parsed.env.src_node, parsed.env.dst_node,
                        parsed.inner.symbol_id, parsed.inner.payload_type,
                        payload_ptr, payload_len, incoming_transport,
                        parsed.env.hop_count, true);
    }

    // 3. Forward updated envelope over alternate transports if relay permitted
    if (action & LUX_INGEST_RELAY) {
        for (uint8_t i = 0; i < _transport_count; i++) {
            if (_transports[i] && _transports[i]->id != incoming_transport && _transports[i]->is_available()) {
                if (parsed.env.dst_node == LUX_NODE_BROADCAST) {
                    _transports[i]->broadcast(relay_buf, parsed.total_len);
                } else {
                    _transports[i]->send(relay_buf, parsed.total_len, parsed.env.dst_node);
                }
            }
        }
    }

    // 4. Dispatch to registered local handlers (enforcing auth gate when enabled)
    if (action & LUX_INGEST_LOCAL) {
        uint32_t now = millis();
        uint16_t sym = parsed.inner.symbol_id;
        if (sym == LUX_SYM_AUTH_CHALLENGE || sym == LUX_SYM_AUTH_RESPONSE || sym == LUX_SYM_AUTH_ACK) {
            handleAuthSymbol(parsed.env.src_node, sym, payload_ptr, payload_len, now);
        } else if (!_auth_enabled ||
                   lux_auth_authorize_symbol(&_auth_ctx, parsed.env.src_node, sym, now) == LUX_AUTH_OK) {
            dispatchMessage(parsed.env.src_node, sym, payload_ptr, payload_len);
        }
    }

    return LUX_OK;
}

lux_status_t LuxClass::flush() {
    if (!_is_initialized) return LUX_ERR_NULL;
    _last_flush_ms = millis();
    return lux_flush(&_ctx);
}

void LuxClass::setHeartbeatInterval(uint32_t interval_ms) {
    _heartbeat_interval_ms = interval_ms;
}

void LuxClass::setFlushTimeout(uint32_t timeout_ms) {
    _flush_timeout_ms = timeout_ms;
}

/* ── Standard Telemetry Tracing Overloads ─────────────────────────── */
lux_status_t LuxClass::trace(uint16_t symbol_id) {
    if (_mesh_active) return broadcast(symbol_id, (uint8_t)0);
    return lux_emit_none(&_ctx, symbol_id);
}

lux_status_t LuxClass::trace_none(uint16_t symbol_id) {
    return trace(symbol_id);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, uint8_t val) {
    if (_mesh_active) return broadcast(symbol_id, val);
    return lux_emit_u8(&_ctx, symbol_id, val);
}

lux_status_t LuxClass::trace_u8(uint16_t symbol_id, uint8_t val) {
    return trace(symbol_id, val);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, uint16_t val) {
    if (_mesh_active) return broadcast(symbol_id, val);
    return lux_emit_u16(&_ctx, symbol_id, val);
}

lux_status_t LuxClass::trace_u16(uint16_t symbol_id, uint16_t val) {
    return trace(symbol_id, val);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, uint32_t val) {
    if (_mesh_active) return broadcast(symbol_id, val);
    return lux_emit_u32(&_ctx, symbol_id, val);
}

lux_status_t LuxClass::trace_u32(uint16_t symbol_id, uint32_t val) {
    return trace(symbol_id, val);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, int8_t val) {
    return trace(symbol_id, (int32_t)val);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, int16_t val) {
    return trace(symbol_id, (int32_t)val);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, int32_t val) {
    if (_mesh_active) return broadcast(symbol_id, val);
    return lux_emit_i32(&_ctx, symbol_id, val);
}

lux_status_t LuxClass::trace_i32(uint16_t symbol_id, int32_t val) {
    return trace(symbol_id, val);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, float val) {
    if (_mesh_active) return broadcast(symbol_id, val);
    return lux_emit_f32(&_ctx, symbol_id, val);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, double val) {
    return trace(symbol_id, (float)val);
}

lux_status_t LuxClass::trace_f32(uint16_t symbol_id, float val) {
    return trace(symbol_id, val);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, const uint8_t *data, uint8_t len) {
    if (_mesh_active) return broadcast(symbol_id, data, len);
    return lux_emit_bytes(&_ctx, symbol_id, data, len);
}

lux_status_t LuxClass::trace_bytes(uint16_t symbol_id, const uint8_t *data, uint8_t len) {
    return trace(symbol_id, data, len);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, const char *str) {
    if (!str) return LUX_ERR_NULL;
    if (_mesh_active) return broadcast(symbol_id, str);
    return lux_emit_bytes(&_ctx, symbol_id, (const uint8_t *)str, (uint8_t)strlen(str));
}

lux_status_t LuxClass::trace_str(uint16_t symbol_id, const char *str) {
    return trace(symbol_id, str);
}

lux_status_t LuxClass::trace(uint16_t symbol_id, const String &str) {
    return trace(symbol_id, str.c_str());
}

lux_status_t LuxClass::trace_str(uint16_t symbol_id, const String &str) {
    return trace(symbol_id, str.c_str());
}

/* ── System Helpers ──────────────────────────────────────────────── */
lux_status_t LuxClass::heartbeat() {
    uint32_t uptime_ms = millis();
    if (_mesh_active) {
        return broadcast(LUX_SYM_HEARTBEAT, uptime_ms);
    }
    return lux_emit_u32(&_ctx, LUX_SYM_HEARTBEAT, uptime_ms);
}

lux_status_t LuxClass::deviceInfo(const char *board_name, uint32_t version) {
    (void)version;
    if (!board_name) return LUX_ERR_NULL;
    uint8_t len = (uint8_t)strlen(board_name);
    if (_mesh_active) {
        return broadcast(LUX_SYM_DEVICE_INFO, (const uint8_t *)board_name, len);
    }
    return lux_emit_bytes(&_ctx, LUX_SYM_DEVICE_INFO, (const uint8_t *)board_name, len);
}

lux_status_t LuxClass::pinReport(uint8_t pin, uint16_t value) {
    uint8_t payload[3];
    payload[0] = pin;
    payload[1] = (uint8_t)(value & 0xFF);
    payload[2] = (uint8_t)((value >> 8) & 0xFF);
    if (_mesh_active) {
        return broadcast(LUX_SYM_PIN_REPORT, payload, 3);
    }
    return lux_emit_bytes(&_ctx, LUX_SYM_PIN_REPORT, payload, 3);
}

uint16_t LuxClass::getFreeRam() {
#if defined(__AVR__) || defined(ARDUINO_ARCH_AVR)
    int free_memory;
    if ((int)__brkval == 0) {
        free_memory = ((int)&free_memory) - ((int)&__bss_end);
    } else {
        free_memory = ((int)&free_memory) - ((int)__brkval);
    }
    return (uint16_t)(free_memory > 0 ? free_memory : 0);
#elif defined(ESP32)
    return (uint16_t)(ESP.getFreeHeap() > 0xFFFF ? 0xFFFF : ESP.getFreeHeap());
#elif defined(ESP8266)
    return (uint16_t)(ESP.getFreeHeap() > 0xFFFF ? 0xFFFF : ESP.getFreeHeap());
#else
    return 2048;
#endif
}

#if defined(__AVR__) || defined(ARDUINO_ARCH_AVR)
bool LuxClass::enableTimer1Interrupt(uint16_t freq_hz) {
    if (freq_hz == 0 || freq_hz > 1000) return false;

    cli();
    TCCR1A = 0;
    TCCR1B = 0;
    TCNT1  = 0;

    uint32_t ocr = (16000000UL / (256UL * freq_hz)) - 1;
    if (ocr > 65535) ocr = 65535;

    OCR1A = (uint16_t)ocr;
    TCCR1B |= (1 << WGM12);
    TCCR1B |= (1 << CS12);
    TIMSK1 |= (1 << OCIE1A);
    sei();

    return true;
}

void LuxClass::disableTimer1Interrupt() {
    TIMSK1 &= ~(1 << OCIE1A);
}
#endif

/* ── Topology Border Lock & Battery Saver Implementation ──────────── */
void LuxClass::initBorder() {
    if (!_is_initialized) return;
    _border_locked = true;

    // Broadcast LUX_SYM_BORDER_LOCK (0x0007) so all peers freeze simultaneously
    uint8_t flags = 0x01;
    broadcast(LUX_SYM_BORDER_LOCK, flags);

    // Identify which transports have active peers
    uint8_t active_mask = 0;
    for (uint8_t p = 0; p < _peer_count; p++) {
        if (_peers[p].alive) {
            active_mask |= _peers[p].transports;
        }
    }
    active_mask |= LUX_FLAG_TRANSPORT_SERIAL; // Keep serial for host UI

    // Power down unused radio transports for maximum power savings
    for (uint8_t i = 0; i < _transport_count; i++) {
        if (_transports[i]) {
            if (!(active_mask & (1 << _transports[i]->id))) {
                if (_transports[i]->deinit) {
                    _transports[i]->deinit();
                }
            }
        }
    }

    if (_debug_enabled && _debug_stream) {
        _debug_stream->println(F("🛡️ [BORDER LOCKED] Topology frozen. Unused radios powered down for battery savings."));
    }
}

void LuxClass::unlockBorder() {
    if (!_is_initialized) return;
    _border_locked = false;

    // Re-initialize all transports back into promiscuous discovery
    for (uint8_t i = 0; i < _transport_count; i++) {
        if (_transports[i] && _transports[i]->init) {
            _transports[i]->init(nullptr);
        }
    }

    uint8_t flags = 0x00;
    broadcast(LUX_SYM_BORDER_UNLOCK, flags);

    if (_debug_enabled && _debug_stream) {
        _debug_stream->println(F("🔓 [BORDER UNLOCKED] Promiscuous multi-bearer discovery resumed."));
    }
}

void LuxClass::knock() {
    if (!_is_initialized) return;

    // Ensure all transports are briefly initialized to transmit the knock
    for (uint8_t i = 0; i < _transport_count; i++) {
        if (_transports[i] && _transports[i]->init) {
            _transports[i]->init(nullptr);
        }
    }

    uint8_t caps = 0xFF;
    broadcast(LUX_SYM_BORDER_KNOCK, caps);

    if (_debug_enabled && _debug_stream) {
        _debug_stream->println(F("🚪 [KNOCK TRANSMITTED] Requesting rendezvous window from locked peers."));
    }
}

void LuxClass::setAutoHealing(bool enable, uint32_t timeout_ms) {
    _auto_heal_enabled = enable;
    _auto_heal_timeout_ms = timeout_ms ? timeout_ms : 8000;
}
