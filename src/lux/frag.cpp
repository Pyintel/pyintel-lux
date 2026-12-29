/**
 * Pyintel Lux — Unified Zero-Heap Mesh Fragmentation & Reassembly Engine
 * Implementation.
 */

#include "frag.h"
#include <string.h>

namespace {

static inline uint32_t frag_elapsed_ms(uint32_t now_ms, uint32_t then_ms) {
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

static inline uint32_t expected_mask_for(uint8_t frag_cnt) {
    if (frag_cnt == 32u) {
        return 0xFFFFFFFFu;
    }
    return (static_cast<uint32_t>(1u) << frag_cnt) - 1u;
}

static void expire_stale_slots(lux_frag_reassembler_t *ctx, uint32_t now_ms) {
    for (size_t i = 0u; i < LUX_FRAG_REASSEMBLY_SLOTS; ++i) {
        lux_frag_slot_t *s = &ctx->slots[i];
        if (s->active && frag_elapsed_ms(now_ms, s->last_update_ms) >= ctx->timeout_ms) {
            memset(s, 0, sizeof(*s));
        }
    }
}

} /* anonymous namespace */

extern "C" {

size_t lux_frag_serialize_header(const lux_frag_header_t *hdr,
                                 uint8_t *out_buf,
                                 size_t out_cap) {
    if (!hdr || !out_buf || out_cap < LUX_FRAG_HEADER_SIZE) {
        return 0u;
    }
    if (hdr->frag_cnt == 0u || hdr->frag_cnt > LUX_FRAG_MAX_FRAGS ||
        hdr->frag_idx >= hdr->frag_cnt || hdr->data_len == 0u) {
        return 0u;
    }

    write_u16_le(out_buf + 0u, hdr->msg_id);
    out_buf[2] = hdr->frag_idx;
    out_buf[3] = hdr->frag_cnt;
    write_u16_le(out_buf + 4u, hdr->data_len);
    return LUX_FRAG_HEADER_SIZE;
}

bool lux_frag_parse_header(const uint8_t *in_buf,
                           size_t in_len,
                           lux_frag_header_t *out_hdr) {
    if (!in_buf || !out_hdr || in_len < LUX_FRAG_HEADER_SIZE) {
        return false;
    }

    uint16_t msg_id   = read_u16_le(in_buf + 0u);
    uint8_t  frag_idx = in_buf[2];
    uint8_t  frag_cnt = in_buf[3];
    uint16_t data_len = read_u16_le(in_buf + 4u);

    if (frag_cnt == 0u || frag_cnt > LUX_FRAG_MAX_FRAGS ||
        frag_idx >= frag_cnt || data_len == 0u) {
        return false;
    }

    out_hdr->msg_id   = msg_id;
    out_hdr->frag_idx = frag_idx;
    out_hdr->frag_cnt = frag_cnt;
    out_hdr->data_len = data_len;
    return true;
}

uint16_t lux_frag_chunk_size(uint16_t bearer_mtu) {
    if (bearer_mtu <= LUX_FRAG_HEADER_SIZE) {
        return 0u;
    }
    return static_cast<uint16_t>(bearer_mtu - LUX_FRAG_HEADER_SIZE);
}

uint8_t lux_frag_count(size_t msg_len, uint16_t bearer_mtu) {
    uint16_t chunk = lux_frag_chunk_size(bearer_mtu);
    if (chunk == 0u || msg_len == 0u || msg_len > LUX_FRAG_MAX_MSG_SIZE) {
        return 0u;
    }
    size_t count = (msg_len + static_cast<size_t>(chunk) - 1u) / static_cast<size_t>(chunk);
    if (count == 0u || count > LUX_FRAG_MAX_FRAGS) {
        return 0u;
    }
    return static_cast<uint8_t>(count);
}

size_t lux_frag_encode_one(const uint8_t *msg,
                           size_t msg_len,
                           uint16_t msg_id,
                           uint8_t frag_idx,
                           uint16_t bearer_mtu,
                           uint8_t *out_pdu,
                           size_t out_cap) {
    if (!msg || !out_pdu) {
        return 0u;
    }
    uint16_t chunk_cap = lux_frag_chunk_size(bearer_mtu);
    uint8_t  frag_cnt  = lux_frag_count(msg_len, bearer_mtu);
    if (chunk_cap == 0u || frag_cnt == 0u || frag_idx >= frag_cnt) {
        return 0u;
    }

    size_t offset = static_cast<size_t>(frag_idx) * static_cast<size_t>(chunk_cap);
    if (offset >= msg_len) {
        return 0u;
    }

    size_t remaining = msg_len - offset;
    size_t data_len  = (remaining > static_cast<size_t>(chunk_cap))
                           ? static_cast<size_t>(chunk_cap)
                           : remaining;
    size_t pdu_len   = LUX_FRAG_HEADER_SIZE + data_len;
    if (pdu_len > out_cap || pdu_len > static_cast<size_t>(bearer_mtu)) {
        return 0u;
    }

    lux_frag_header_t hdr;
    hdr.msg_id   = msg_id;
    hdr.frag_idx = frag_idx;
    hdr.frag_cnt = frag_cnt;
    hdr.data_len = static_cast<uint16_t>(data_len);

    if (lux_frag_serialize_header(&hdr, out_pdu, out_cap) != LUX_FRAG_HEADER_SIZE) {
        return 0u;
    }
    memcpy(out_pdu + LUX_FRAG_HEADER_SIZE, msg + offset, data_len);
    return pdu_len;
}

void lux_frag_reasm_init(lux_frag_reassembler_t *ctx, uint32_t timeout_ms) {
    if (!ctx) {
        return;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->timeout_ms = (timeout_ms == 0u) ? LUX_FRAG_DEFAULT_TIMEOUT_MS : timeout_ms;
}

void lux_frag_reasm_reset(lux_frag_reassembler_t *ctx) {
    if (!ctx) {
        return;
    }
    memset(ctx->slots, 0, sizeof(ctx->slots));
}

void lux_frag_reasm_gc(lux_frag_reassembler_t *ctx, uint32_t now_ms) {
    if (!ctx) {
        return;
    }
    expire_stale_slots(ctx, now_ms);
}

uint8_t lux_frag_reasm_active_count(const lux_frag_reassembler_t *ctx) {
    if (!ctx) {
        return 0u;
    }
    uint8_t count = 0u;
    for (size_t i = 0u; i < LUX_FRAG_REASSEMBLY_SLOTS; ++i) {
        if (ctx->slots[i].active) {
            ++count;
        }
    }
    return count;
}

lux_frag_reasm_status_t lux_frag_reasm_feed(lux_frag_reassembler_t *ctx,
                                            uint16_t sender_id,
                                            uint16_t bearer_mtu,
                                            const uint8_t *frag_pdu,
                                            size_t frag_len,
                                            uint32_t now_ms,
                                            uint8_t *out_msg,
                                            size_t out_cap,
                                            size_t *out_len) {
    if (!ctx || !frag_pdu || !out_msg || !out_len) {
        return LUX_FRAG_REASM_INVALID;
    }
    *out_len = 0u;

    /* 1. Validate bearer MTU and fragment wire header */
    uint16_t chunk_size = lux_frag_chunk_size(bearer_mtu);
    if (chunk_size == 0u || frag_len <= LUX_FRAG_HEADER_SIZE) {
        return LUX_FRAG_REASM_INVALID;
    }

    lux_frag_header_t hdr;
    if (!lux_frag_parse_header(frag_pdu, frag_len, &hdr)) {
        return LUX_FRAG_REASM_INVALID;
    }

    /* Wire length must match header data_len exactly (reject truncation / trailing junk) */
    if (LUX_FRAG_HEADER_SIZE + static_cast<size_t>(hdr.data_len) != frag_len) {
        return LUX_FRAG_REASM_INVALID;
    }
    if (hdr.data_len > chunk_size) {
        return LUX_FRAG_REASM_INVALID;
    }

    /* Non-final fragments must be full chunk size */
    bool is_last = (static_cast<uint8_t>(hdr.frag_idx + 1u) == hdr.frag_cnt);
    if (!is_last && hdr.data_len != chunk_size) {
        return LUX_FRAG_REASM_INVALID;
    }

    size_t offset = static_cast<size_t>(hdr.frag_idx) * static_cast<size_t>(chunk_size);
    if (offset > LUX_FRAG_MAX_MSG_SIZE ||
        static_cast<size_t>(hdr.data_len) > (LUX_FRAG_MAX_MSG_SIZE - offset)) {
        return LUX_FRAG_REASM_INVALID;
    }

    /* Fast path: single-fragment message does not consume a reassembly slot */
    if (hdr.frag_cnt == 1u) {
        if (out_cap < static_cast<size_t>(hdr.data_len)) {
            return LUX_FRAG_REASM_INVALID;
        }
        memcpy(out_msg, frag_pdu + LUX_FRAG_HEADER_SIZE, hdr.data_len);
        *out_len = hdr.data_len;
        return LUX_FRAG_REASM_COMPLETE;
    }

    /* 2. Expire stale slots and locate matching or victim slot */
    expire_stale_slots(ctx, now_ms);

    lux_frag_slot_t *match          = nullptr;
    lux_frag_slot_t *free_slot      = nullptr;
    lux_frag_slot_t *completed_slot = nullptr;
    lux_frag_slot_t *oldest_slot    = &ctx->slots[0];

    for (size_t i = 0u; i < LUX_FRAG_REASSEMBLY_SLOTS; ++i) {
        lux_frag_slot_t *s = &ctx->slots[i];
        if (s->active && s->sender_id == sender_id && s->msg_id == hdr.msg_id) {
            match = s;
        } else if (!s->active && !free_slot) {
            free_slot = s;
        } else if (s->active && s->complete && !completed_slot) {
            completed_slot = s;
        }
        if (s->active &&
            frag_elapsed_ms(now_ms, s->last_update_ms) >
                frag_elapsed_ms(now_ms, oldest_slot->last_update_ms)) {
            oldest_slot = s;
        }
    }

    lux_frag_slot_t *slot = match;
    if (slot) {
        /* Reject conflicting geometry for an active (sender_id, msg_id) */
        if (slot->frag_cnt != hdr.frag_cnt || slot->chunk_size != chunk_size) {
            return LUX_FRAG_REASM_INVALID;
        }
        /* Duplicate check before mutating state or refreshing timeout */
        uint32_t bit = static_cast<uint32_t>(1u) << hdr.frag_idx;
        if (slot->complete || (slot->received_mask & bit) != 0u) {
            return LUX_FRAG_REASM_DUPLICATE;
        }
    } else {
        slot = free_slot ? free_slot : (completed_slot ? completed_slot : oldest_slot);
        memset(slot, 0, sizeof(*slot));
        slot->active     = true;
        slot->sender_id  = sender_id;
        slot->msg_id     = hdr.msg_id;
        slot->frag_cnt   = hdr.frag_cnt;
        slot->chunk_size = chunk_size;
    }

    uint32_t bit = static_cast<uint32_t>(1u) << hdr.frag_idx;
    uint32_t next_mask = slot->received_mask | bit;
    bool     next_has_last = slot->has_last_frag || is_last;
    uint16_t next_total_len = is_last
                                  ? static_cast<uint16_t>(offset + hdr.data_len)
                                  : slot->total_len;

    bool will_complete = (next_mask == expected_mask_for(slot->frag_cnt)) && next_has_last;
    if (will_complete && out_cap < static_cast<size_t>(next_total_len)) {
        /* Keep slot intact without marking final bit so retry with larger buffer can succeed */
        return LUX_FRAG_REASM_INVALID;
    }

    /* 3. Commit fragment bytes and slot metadata */
    memcpy(slot->buf + offset, frag_pdu + LUX_FRAG_HEADER_SIZE, hdr.data_len);
    slot->received_mask  = next_mask;
    slot->has_last_frag  = next_has_last;
    slot->total_len      = next_total_len;
    slot->last_update_ms = now_ms;

    if (will_complete) {
        memcpy(out_msg, slot->buf, slot->total_len);
        *out_len = slot->total_len;
        slot->complete = true;
        return LUX_FRAG_REASM_COMPLETE;
    }

    return LUX_FRAG_REASM_INCOMPLETE;
}

} /* extern "C" */
