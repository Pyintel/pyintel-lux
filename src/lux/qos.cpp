/**
 * Pyintel Lux — Zero-Heap Delivery Mode (QoS) & ACK_RETRY Engine
 * Implementation.
 */

#include "qos.h"
#include <string.h>

namespace {

static inline uint32_t qos_elapsed_ms(uint32_t now_ms, uint32_t then_ms) {
    return static_cast<uint32_t>(now_ms - then_ms);
}

static inline void write_u16_le(uint8_t *dst, uint16_t val) {
    dst[0] = static_cast<uint8_t>(val & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
}

static inline uint16_t read_u16_le(const uint8_t *src) {
    return static_cast<uint16_t>(
        static_cast<uint16_t>(src[0]) |
        (static_cast<uint16_t>(src[1]) << 8)
    );
}

static lux_qos_slot_t *find_slot(lux_qos_mgr_t *mgr, uint16_t dst_peer, uint16_t seq_num) {
    for (size_t i = 0u; i < LUX_QOS_MAX_INFLIGHT; ++i) {
        lux_qos_slot_t *s = &mgr->slots[i];
        if (s->in_use && s->dst_peer == dst_peer && s->seq_num == seq_num) {
            return s;
        }
    }
    return nullptr;
}

static lux_qos_slot_t *find_free_slot(lux_qos_mgr_t *mgr) {
    for (size_t i = 0u; i < LUX_QOS_MAX_INFLIGHT; ++i) {
        if (!mgr->slots[i].in_use) {
            return &mgr->slots[i];
        }
    }
    return nullptr;
}

static void complete_and_release(lux_qos_mgr_t *mgr,
                                 lux_qos_slot_t *slot,
                                 lux_qos_result_t result) {
    uint16_t dst_peer = slot->dst_peer;
    uint16_t seq_num  = slot->seq_num;
    uint8_t  attempts = slot->attempts;
    memset(slot, 0, sizeof(*slot));

    if (mgr->complete_fn) {
        mgr->complete_fn(dst_peer, seq_num, result, attempts, mgr->complete_ctx);
    }
}

} /* anonymous namespace */

extern "C" {

lux_qos_config_t lux_qos_default_config(void) {
    lux_qos_config_t cfg;
    cfg.retry_interval_ms = LUX_QOS_DEFAULT_RETRY_MS;
    cfg.max_retries       = LUX_QOS_DEFAULT_MAX_RETRIES;
    return cfg;
}

void lux_qos_init(lux_qos_mgr_t *mgr,
                  const lux_qos_config_t *cfg,
                  lux_qos_emit_fn emit_fn,
                  void *emit_ctx,
                  lux_qos_complete_fn complete_fn,
                  void *complete_ctx) {
    if (!mgr) {
        return;
    }
    memset(mgr, 0, sizeof(*mgr));
    mgr->config       = cfg ? *cfg : lux_qos_default_config();
    mgr->emit_fn      = emit_fn;
    mgr->emit_ctx     = emit_ctx;
    mgr->complete_fn  = complete_fn;
    mgr->complete_ctx = complete_ctx;
}

void lux_qos_set_config(lux_qos_mgr_t *mgr, const lux_qos_config_t *cfg) {
    if (!mgr || !cfg) {
        return;
    }
    mgr->config = *cfg;
}

size_t lux_qos_serialize_ack(const lux_qos_ack_t *ack,
                             uint8_t *out_buf,
                             size_t out_cap) {
    if (!ack || !out_buf || out_cap < LUX_QOS_ACK_PAYLOAD_SIZE) {
        return 0u;
    }
    out_buf[0] = LUX_QOS_ACK_MAGIC_0;
    out_buf[1] = LUX_QOS_ACK_MAGIC_1;
    write_u16_le(out_buf + 2u, ack->target_peer);
    write_u16_le(out_buf + 4u, ack->seq_num);
    out_buf[6] = ack->status;
    return LUX_QOS_ACK_PAYLOAD_SIZE;
}

bool lux_qos_parse_ack(const uint8_t *in_buf,
                       size_t in_len,
                       lux_qos_ack_t *out_ack) {
    if (!in_buf || !out_ack || in_len < LUX_QOS_ACK_PAYLOAD_SIZE) {
        return false;
    }
    if (in_buf[0] != LUX_QOS_ACK_MAGIC_0 || in_buf[1] != LUX_QOS_ACK_MAGIC_1) {
        return false;
    }
    out_ack->target_peer = read_u16_le(in_buf + 2u);
    out_ack->seq_num     = read_u16_le(in_buf + 4u);
    out_ack->status      = in_buf[6];
    return true;
}

lux_status_t lux_qos_send(lux_qos_mgr_t *mgr,
                          uint16_t dst_peer,
                          uint16_t seq_num,
                          lux_qos_t qos,
                          const uint8_t *frame,
                          size_t frame_len,
                          uint32_t now_ms) {
    if (!mgr || !mgr->emit_fn || !frame) {
        return LUX_ERR_NULL;
    }
    if (frame_len == 0u || frame_len > LUX_QOS_MAX_FRAME_SIZE) {
        return LUX_ERR_OVERFLOW;
    }

    if (qos == LUX_QOS_FIRE_FORGET || qos == LUX_QOS_STREAM) {
        bool ok = mgr->emit_fn(dst_peer, seq_num, qos, frame, frame_len, mgr->emit_ctx);
        return ok ? LUX_OK : LUX_ERR_TRANSPORT;
    }

    if (qos != LUX_QOS_ACK_RETRY) {
        return LUX_ERR_TRANSPORT;
    }

    /* Prevent duplicate active (dst_peer, seq_num) collision in tracking table */
    if (find_slot(mgr, dst_peer, seq_num) != nullptr) {
        return LUX_ERR_OVERFLOW;
    }

    lux_qos_slot_t *slot = find_free_slot(mgr);
    if (!slot) {
        return LUX_ERR_OVERFLOW;
    }

    slot->in_use       = true;
    slot->dst_peer     = dst_peer;
    slot->seq_num      = seq_num;
    slot->retries_used = 0u;
    slot->attempts     = 1u;
    slot->last_tx_ms   = now_ms;
    slot->frame_len    = static_cast<uint16_t>(frame_len);
    memcpy(slot->frame, frame, frame_len);

    (void)mgr->emit_fn(dst_peer, seq_num, LUX_QOS_ACK_RETRY,
                       slot->frame, slot->frame_len, mgr->emit_ctx);
    return LUX_OK;
}

void lux_qos_tick(lux_qos_mgr_t *mgr, uint32_t now_ms) {
    if (!mgr) {
        return;
    }

    for (size_t i = 0u; i < LUX_QOS_MAX_INFLIGHT; ++i) {
        lux_qos_slot_t *s = &mgr->slots[i];
        if (!s->in_use) {
            continue;
        }
        if (qos_elapsed_ms(now_ms, s->last_tx_ms) < mgr->config.retry_interval_ms) {
            continue;
        }

        if (s->retries_used < mgr->config.max_retries) {
            s->retries_used = static_cast<uint8_t>(s->retries_used + 1u);
            if (s->attempts < 255u) {
                s->attempts = static_cast<uint8_t>(s->attempts + 1u);
            }
            s->last_tx_ms = now_ms;
            mgr->tx_retries += 1u;
            if (mgr->emit_fn) {
                (void)mgr->emit_fn(s->dst_peer, s->seq_num, LUX_QOS_ACK_RETRY,
                                   s->frame, s->frame_len, mgr->emit_ctx);
            }
        } else {
            mgr->tx_exhausted += 1u;
            complete_and_release(mgr, s, LUX_QOS_RESULT_EXHAUSTED);
        }
    }
}

bool lux_qos_on_ack(lux_qos_mgr_t *mgr,
                    uint16_t from_peer,
                    const lux_qos_ack_t *ack) {
    if (!mgr || !ack) {
        return false;
    }
    lux_qos_slot_t *s = find_slot(mgr, from_peer, ack->seq_num);
    if (!s) {
        mgr->stale_acks += 1u;
        return false;
    }
    mgr->tx_acked += 1u;
    complete_and_release(mgr, s, LUX_QOS_RESULT_OK);
    return true;
}

bool lux_qos_on_ack_payload(lux_qos_mgr_t *mgr,
                            uint16_t from_peer,
                            const uint8_t *payload,
                            size_t payload_len) {
    lux_qos_ack_t ack;
    if (!lux_qos_parse_ack(payload, payload_len, &ack)) {
        return false;
    }
    return lux_qos_on_ack(mgr, from_peer, &ack);
}

bool lux_qos_cancel(lux_qos_mgr_t *mgr, uint16_t dst_peer, uint16_t seq_num) {
    if (!mgr) {
        return false;
    }
    lux_qos_slot_t *s = find_slot(mgr, dst_peer, seq_num);
    if (!s) {
        return false;
    }
    complete_and_release(mgr, s, LUX_QOS_RESULT_CANCELLED);
    return true;
}

uint8_t lux_qos_inflight_count(const lux_qos_mgr_t *mgr) {
    if (!mgr) {
        return 0u;
    }
    uint8_t count = 0u;
    for (size_t i = 0u; i < LUX_QOS_MAX_INFLIGHT; ++i) {
        if (mgr->slots[i].in_use) {
            ++count;
        }
    }
    return count;
}

const char *lux_qos_name(lux_qos_t qos) {
    switch (qos) {
        case LUX_QOS_FIRE_FORGET: return "FIRE_FORGET";
        case LUX_QOS_ACK_RETRY:   return "ACK_RETRY";
        case LUX_QOS_STREAM:      return "STREAM";
        default:                  return "UNKNOWN";
    }
}

} /* extern "C" */
