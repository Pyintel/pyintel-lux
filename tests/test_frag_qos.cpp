#include "test_framework.h"
#include "lux/frag.h"
#include "lux/qos.h"
#include <cstring>

/* ── Fragmentation Tests ────────────────────────────────────────────── */

TEST_CASE("frag_header_le_serialize_and_parse_roundtrip") {
    lux_frag_header_t in{};
    in.msg_id   = 0x1234u;
    in.frag_idx = 2u;
    in.frag_cnt = 5u;
    in.data_len = 0x00ABu;

    uint8_t wire[LUX_FRAG_HEADER_SIZE];
    ASSERT_EQ(lux_frag_serialize_header(&in, wire, sizeof(wire)),
              static_cast<size_t>(LUX_FRAG_HEADER_SIZE));

    /* Verify explicit little-endian wire layout */
    ASSERT_EQ(wire[0], 0x34u);
    ASSERT_EQ(wire[1], 0x12u);
    ASSERT_EQ(wire[2], 2u);
    ASSERT_EQ(wire[3], 5u);
    ASSERT_EQ(wire[4], 0xABu);
    ASSERT_EQ(wire[5], 0x00u);

    lux_frag_header_t out{};
    ASSERT_TRUE(lux_frag_parse_header(wire, sizeof(wire), &out));
    ASSERT_EQ(out.msg_id, in.msg_id);
    ASSERT_EQ(out.frag_idx, in.frag_idx);
    ASSERT_EQ(out.frag_cnt, in.frag_cnt);
    ASSERT_EQ(out.data_len, in.data_len);

    /* Reject truncated buffer or invalid header fields */
    ASSERT_FALSE(lux_frag_parse_header(wire, LUX_FRAG_HEADER_SIZE - 1u, &out));
    ASSERT_EQ(lux_frag_serialize_header(&in, wire, LUX_FRAG_HEADER_SIZE - 1u), static_cast<size_t>(0));

    lux_frag_header_t bad = in;
    bad.frag_cnt = 0u;
    ASSERT_EQ(lux_frag_serialize_header(&bad, wire, sizeof(wire)), static_cast<size_t>(0));
    bad = in;
    bad.frag_idx = bad.frag_cnt;
    ASSERT_EQ(lux_frag_serialize_header(&bad, wire, sizeof(wire)), static_cast<size_t>(0));
    bad = in;
    bad.data_len = 0u;
    ASSERT_EQ(lux_frag_serialize_header(&bad, wire, sizeof(wire)), static_cast<size_t>(0));
}

TEST_CASE("frag_mtu_slicing_20B_128B_240B_roundtrip") {
    uint8_t msg[256];
    for (size_t i = 0u; i < sizeof(msg); ++i) {
        msg[i] = static_cast<uint8_t>((i * 7u) ^ 0x5Au);
    }

    const uint16_t mtus[3] = {
        LUX_FRAG_MTU_BLE,     /*  20B -> 14B chunk -> ceil(256/14) = 19 frags */
        LUX_FRAG_MTU_LORA,    /* 128B -> 122B chunk -> ceil(256/122) = 3 frags */
        LUX_FRAG_MTU_ESPNOW   /* 240B -> 234B chunk -> ceil(256/234) = 2 frags */
    };
    const uint8_t expected_cnt[3] = {19u, 3u, 2u};

    for (size_t m = 0u; m < 3u; ++m) {
        uint16_t mtu = mtus[m];
        uint8_t nfrags = lux_frag_count(sizeof(msg), mtu);
        ASSERT_EQ(nfrags, expected_cnt[m]);

        lux_frag_reassembler_t reasm;
        lux_frag_reasm_init(&reasm, 5000u);

        uint8_t out_msg[LUX_FRAG_MAX_MSG_SIZE];
        size_t out_len = 0u;

        for (uint8_t idx = 0u; idx < nfrags; ++idx) {
            uint8_t pdu[256];
            size_t pdu_len = lux_frag_encode_one(msg, sizeof(msg),
                                                 static_cast<uint16_t>(0x300u + m),
                                                 idx, mtu, pdu, sizeof(pdu));
            ASSERT_TRUE(pdu_len > LUX_FRAG_HEADER_SIZE);
            ASSERT_TRUE(pdu_len <= mtu);

            lux_frag_reasm_status_t st = lux_frag_reasm_feed(
                &reasm, 0x0101u, mtu, pdu, pdu_len, 1000u + idx,
                out_msg, sizeof(out_msg), &out_len
            );
            if (static_cast<uint8_t>(idx + 1u) < nfrags) {
                ASSERT_EQ(st, LUX_FRAG_REASM_INCOMPLETE);
            } else {
                ASSERT_EQ(st, LUX_FRAG_REASM_COMPLETE);
                ASSERT_EQ(out_len, sizeof(msg));
                ASSERT_MEM_EQ(out_msg, msg, sizeof(msg));
            }
        }
    }

    /* Single-fragment fast path for a 200B message over 240B MTU */
    uint8_t single_out[LUX_FRAG_MAX_MSG_SIZE];
    size_t single_len = 0u;
    uint8_t single_pdu[LUX_FRAG_MTU_ESPNOW];
    ASSERT_EQ(lux_frag_count(200u, LUX_FRAG_MTU_ESPNOW), 1u);
    size_t sp_len = lux_frag_encode_one(msg, 200u, 0x0042u, 0u, LUX_FRAG_MTU_ESPNOW,
                                        single_pdu, sizeof(single_pdu));
    ASSERT_EQ(sp_len, static_cast<size_t>(LUX_FRAG_HEADER_SIZE + 200u));

    lux_frag_reassembler_t reasm;
    lux_frag_reasm_init(&reasm, 5000u);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0x0202u, LUX_FRAG_MTU_ESPNOW,
                                  single_pdu, sp_len, 500u,
                                  single_out, sizeof(single_out), &single_len),
              LUX_FRAG_REASM_COMPLETE);
    ASSERT_EQ(single_len, static_cast<size_t>(200u));
    ASSERT_MEM_EQ(single_out, msg, 200u);
    ASSERT_EQ(lux_frag_reasm_active_count(&reasm), 0u);
}

TEST_CASE("frag_out_of_order_and_duplicate_idempotency") {
    uint8_t msg[60];
    for (size_t i = 0u; i < sizeof(msg); ++i) {
        msg[i] = static_cast<uint8_t>(0x80u + i);
    }

    /* 60B over 20B BLE MTU -> 14B chunks -> 5 fragments (last = 4B) */
    const uint16_t mtu = LUX_FRAG_MTU_BLE;
    ASSERT_EQ(lux_frag_count(sizeof(msg), mtu), 5u);

    uint8_t pdus[5][LUX_FRAG_MTU_BLE];
    size_t  lens[5];
    for (uint8_t i = 0u; i < 5u; ++i) {
        lens[i] = lux_frag_encode_one(msg, sizeof(msg), 0x0099u, i, mtu, pdus[i], sizeof(pdus[i]));
        ASSERT_TRUE(lens[i] > LUX_FRAG_HEADER_SIZE);
    }

    lux_frag_reassembler_t reasm;
    lux_frag_reasm_init(&reasm, 1000u);
    uint8_t out[LUX_FRAG_MAX_MSG_SIZE];
    size_t out_len = 0u;

    /* Feed last fragment first, then out-of-order with duplicates interleaved */
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0xAAAAu, mtu, pdus[4], lens[4], 100u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INCOMPLETE);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0xAAAAu, mtu, pdus[4], lens[4], 110u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_DUPLICATE);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0xAAAAu, mtu, pdus[1], lens[1], 120u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INCOMPLETE);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0xAAAAu, mtu, pdus[3], lens[3], 130u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INCOMPLETE);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0xAAAAu, mtu, pdus[1], lens[1], 140u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_DUPLICATE);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0xAAAAu, mtu, pdus[0], lens[0], 150u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INCOMPLETE);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0xAAAAu, mtu, pdus[2], lens[2], 160u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_COMPLETE);
    ASSERT_EQ(out_len, sizeof(msg));
    ASSERT_MEM_EQ(out, msg, sizeof(msg));

    /* Late trailing duplicate after completion must still report DUPLICATE */
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0xAAAAu, mtu, pdus[2], lens[2], 170u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_DUPLICATE);
}

TEST_CASE("frag_timeout_expiry_resets_incomplete_slot") {
    uint8_t msg[30];
    std::memset(msg, 0x3Cu, sizeof(msg));
    const uint16_t mtu = LUX_FRAG_MTU_BLE; /* 3 fragments */

    uint8_t pdu0[LUX_FRAG_MTU_BLE];
    uint8_t pdu1[LUX_FRAG_MTU_BLE];
    uint8_t pdu2[LUX_FRAG_MTU_BLE];
    size_t l0 = lux_frag_encode_one(msg, sizeof(msg), 7u, 0u, mtu, pdu0, sizeof(pdu0));
    size_t l1 = lux_frag_encode_one(msg, sizeof(msg), 7u, 1u, mtu, pdu1, sizeof(pdu1));
    size_t l2 = lux_frag_encode_one(msg, sizeof(msg), 7u, 2u, mtu, pdu2, sizeof(pdu2));

    lux_frag_reassembler_t reasm;
    lux_frag_reasm_init(&reasm, 500u);
    uint8_t out[LUX_FRAG_MAX_MSG_SIZE];
    size_t out_len = 0u;

    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0x0010u, mtu, pdu0, l0, 1000u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INCOMPLETE);
    ASSERT_EQ(lux_frag_reasm_active_count(&reasm), 1u);

    /* Duplicate at 1400ms must NOT extend slot timeout beyond 1500ms */
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0x0010u, mtu, pdu0, l0, 1400u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_DUPLICATE);

    /* At 1500ms (elapsed 500ms >= timeout), old slot expires; pdu1 starts a fresh slot */
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0x0010u, mtu, pdu1, l1, 1500u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INCOMPLETE);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0x0010u, mtu, pdu2, l2, 1510u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INCOMPLETE); /* Missing pdu0 because original expired */

    /* Re-sending pdu0 now completes cleanly */
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 0x0010u, mtu, pdu0, l0, 1520u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_COMPLETE);
    ASSERT_EQ(out_len, sizeof(msg));
    ASSERT_MEM_EQ(out, msg, sizeof(msg));

    /* Explicit GC clears expired completed slot */
    lux_frag_reasm_gc(&reasm, 2020u);
    ASSERT_EQ(lux_frag_reasm_active_count(&reasm), 0u);
}

TEST_CASE("frag_rejects_malformed_oversized_and_oob_fragments") {
    ASSERT_EQ(lux_frag_chunk_size(LUX_FRAG_HEADER_SIZE), 0u);
    ASSERT_EQ(lux_frag_count(0u, LUX_FRAG_MTU_LORA), 0u);
    ASSERT_EQ(lux_frag_count(LUX_FRAG_MAX_MSG_SIZE + 1u, LUX_FRAG_MTU_LORA), 0u);
    /* Too many fragments (> 32) for tiny MTU (7B -> 1B chunk -> 40B needs 40 frags) */
    ASSERT_EQ(lux_frag_count(40u, 7u), 0u);

    lux_frag_reassembler_t reasm;
    lux_frag_reasm_init(&reasm, 5000u);
    uint8_t out[LUX_FRAG_MAX_MSG_SIZE];
    size_t out_len = 0u;

    /* 1. Too short PDU */
    uint8_t short_pdu[LUX_FRAG_HEADER_SIZE] = {1, 0, 0, 1, 1, 0};
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 1u, LUX_FRAG_MTU_BLE, short_pdu, sizeof(short_pdu),
                                  100u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INVALID);

    /* 2. Mismatched data_len vs actual PDU length */
    uint8_t mismatch_pdu[LUX_FRAG_HEADER_SIZE + 5] = {1, 0, 0, 1, 4, 0, 1, 2, 3, 4, 5};
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 1u, LUX_FRAG_MTU_BLE, mismatch_pdu, sizeof(mismatch_pdu),
                                  100u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INVALID);

    /* 3. frag_idx >= frag_cnt */
    uint8_t oob_idx[LUX_FRAG_HEADER_SIZE + 4] = {1, 0, 2, 2, 4, 0, 1, 2, 3, 4};
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 1u, LUX_FRAG_MTU_BLE, oob_idx, sizeof(oob_idx),
                                  100u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INVALID);

    /* 4. Short non-final fragment (must equal chunk_size = 14 for 20B MTU) */
    uint8_t short_mid[LUX_FRAG_HEADER_SIZE + 10] = {1, 0, 0, 2, 10, 0};
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 1u, LUX_FRAG_MTU_BLE, short_mid, sizeof(short_mid),
                                  100u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INVALID);

    /* 5. Oversized offset + data_len > LUX_FRAG_MAX_MSG_SIZE (3 * 122 = 366 > 256) */
    uint8_t huge_pdu[LUX_FRAG_HEADER_SIZE + 122];
    std::memset(huge_pdu, 0, sizeof(huge_pdu));
    lux_frag_header_t huge_hdr{9u, 3u, 4u, 122u};
    ASSERT_EQ(lux_frag_serialize_header(&huge_hdr, huge_pdu, sizeof(huge_pdu)),
              static_cast<size_t>(LUX_FRAG_HEADER_SIZE));
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 1u, LUX_FRAG_MTU_LORA, huge_pdu, sizeof(huge_pdu),
                                  100u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INVALID);

    /* 6. Output buffer too small for completed multi-fragment message preserves slot */
    uint8_t msg[20];
    for (size_t i = 0u; i < sizeof(msg); ++i) msg[i] = static_cast<uint8_t>(i + 1u);
    uint8_t f0[LUX_FRAG_MTU_BLE], f1[LUX_FRAG_MTU_BLE];
    size_t l0 = lux_frag_encode_one(msg, sizeof(msg), 55u, 0u, LUX_FRAG_MTU_BLE, f0, sizeof(f0));
    size_t l1 = lux_frag_encode_one(msg, sizeof(msg), 55u, 1u, LUX_FRAG_MTU_BLE, f1, sizeof(f1));
    uint8_t tiny[8];
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 99u, LUX_FRAG_MTU_BLE, f0, l0, 100u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_INCOMPLETE);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 99u, LUX_FRAG_MTU_BLE, f1, l1, 105u, tiny, sizeof(tiny), &out_len),
              LUX_FRAG_REASM_INVALID);
    ASSERT_EQ(lux_frag_reasm_feed(&reasm, 99u, LUX_FRAG_MTU_BLE, f1, l1, 110u, out, sizeof(out), &out_len),
              LUX_FRAG_REASM_COMPLETE);
    ASSERT_EQ(out_len, sizeof(msg));
    ASSERT_MEM_EQ(out, msg, sizeof(msg));
}

TEST_CASE("frag_concurrent_senders_four_slots_isolated") {
    const uint16_t mtu = LUX_FRAG_MTU_BLE;
    uint8_t msgs[LUX_FRAG_REASSEMBLY_SLOTS][28]; /* 2 fragments each */
    uint8_t f0[LUX_FRAG_REASSEMBLY_SLOTS][LUX_FRAG_MTU_BLE];
    uint8_t f1[LUX_FRAG_REASSEMBLY_SLOTS][LUX_FRAG_MTU_BLE];
    size_t  l0[LUX_FRAG_REASSEMBLY_SLOTS];
    size_t  l1[LUX_FRAG_REASSEMBLY_SLOTS];

    for (size_t s = 0u; s < LUX_FRAG_REASSEMBLY_SLOTS; ++s) {
        std::memset(msgs[s], static_cast<int>(0x10u + s * 0x11u), sizeof(msgs[s]));
        /* Intentionally use the SAME msg_id across distinct senders */
        l0[s] = lux_frag_encode_one(msgs[s], sizeof(msgs[s]), 0x0001u, 0u, mtu, f0[s], sizeof(f0[s]));
        l1[s] = lux_frag_encode_one(msgs[s], sizeof(msgs[s]), 0x0001u, 1u, mtu, f1[s], sizeof(f1[s]));
    }

    lux_frag_reassembler_t reasm;
    lux_frag_reasm_init(&reasm, 5000u);
    uint8_t out[LUX_FRAG_MAX_MSG_SIZE];
    size_t out_len = 0u;

    /* Interleave first fragment from all 4 senders */
    for (size_t s = 0u; s < LUX_FRAG_REASSEMBLY_SLOTS; ++s) {
        ASSERT_EQ(lux_frag_reasm_feed(&reasm, static_cast<uint16_t>(0x100u + s), mtu,
                                      f0[s], l0[s], 1000u + static_cast<uint32_t>(s),
                                      out, sizeof(out), &out_len),
                  LUX_FRAG_REASM_INCOMPLETE);
    }
    ASSERT_EQ(lux_frag_reasm_active_count(&reasm), static_cast<uint8_t>(LUX_FRAG_REASSEMBLY_SLOTS));

    /* Complete them in reverse order and confirm zero cross-sender mixing */
    for (int s = static_cast<int>(LUX_FRAG_REASSEMBLY_SLOTS) - 1; s >= 0; --s) {
        ASSERT_EQ(lux_frag_reasm_feed(&reasm, static_cast<uint16_t>(0x100u + s), mtu,
                                      f1[s], l1[s], 1100u,
                                      out, sizeof(out), &out_len),
                  LUX_FRAG_REASM_COMPLETE);
        ASSERT_EQ(out_len, sizeof(msgs[s]));
        ASSERT_MEM_EQ(out, msgs[s], sizeof(msgs[s]));
    }
}

/* ── QoS & ACK_RETRY Tests ──────────────────────────────────────────── */

struct QosTestHarness {
    int emit_count;
    uint16_t last_dst;
    uint16_t last_seq;
    lux_qos_t last_qos;
    uint8_t last_frame[LUX_QOS_MAX_FRAME_SIZE];
    size_t last_frame_len;

    int complete_count;
    uint16_t complete_dst;
    uint16_t complete_seq;
    lux_qos_result_t complete_result;
    uint8_t complete_attempts;
};

static bool test_qos_emit(uint16_t dst_peer,
                          uint16_t seq_num,
                          lux_qos_t qos,
                          const uint8_t *frame,
                          size_t frame_len,
                          void *user_ctx) {
    auto *h = static_cast<QosTestHarness *>(user_ctx);
    h->emit_count++;
    h->last_dst = dst_peer;
    h->last_seq = seq_num;
    h->last_qos = qos;
    h->last_frame_len = frame_len;
    if (frame_len <= sizeof(h->last_frame)) {
        std::memcpy(h->last_frame, frame, frame_len);
    }
    return true;
}

static void test_qos_complete(uint16_t dst_peer,
                              uint16_t seq_num,
                              lux_qos_result_t result,
                              uint8_t attempts,
                              void *user_ctx) {
    auto *h = static_cast<QosTestHarness *>(user_ctx);
    h->complete_count++;
    h->complete_dst = dst_peer;
    h->complete_seq = seq_num;
    h->complete_result = result;
    h->complete_attempts = attempts;
}

TEST_CASE("qos_ack_payload_le_serialize_parse_roundtrip") {
    lux_qos_ack_t in{0xBEEFu, 0x0123u, LUX_QOS_ACK_STATUS_OK};
    uint8_t wire[LUX_QOS_ACK_PAYLOAD_SIZE];
    ASSERT_EQ(lux_qos_serialize_ack(&in, wire, sizeof(wire)),
              static_cast<size_t>(LUX_QOS_ACK_PAYLOAD_SIZE));
    ASSERT_EQ(wire[0], 'L');
    ASSERT_EQ(wire[1], 'A');
    ASSERT_EQ(wire[2], 0xEFu);
    ASSERT_EQ(wire[3], 0xBEu);
    ASSERT_EQ(wire[4], 0x23u);
    ASSERT_EQ(wire[5], 0x01u);
    ASSERT_EQ(wire[6], LUX_QOS_ACK_STATUS_OK);

    lux_qos_ack_t out{};
    ASSERT_TRUE(lux_qos_parse_ack(wire, sizeof(wire), &out));
    ASSERT_EQ(out.target_peer, in.target_peer);
    ASSERT_EQ(out.seq_num, in.seq_num);
    ASSERT_EQ(out.status, in.status);

    /* Reject bad magic and truncated buffer */
    wire[0] = 'X';
    ASSERT_FALSE(lux_qos_parse_ack(wire, sizeof(wire), &out));
    ASSERT_FALSE(lux_qos_parse_ack(wire, LUX_QOS_ACK_PAYLOAD_SIZE - 1u, &out));
}

TEST_CASE("qos_fire_forget_and_stream_bypass_inflight_table") {
    QosTestHarness h{};
    lux_qos_mgr_t mgr;
    lux_qos_init(&mgr, nullptr, test_qos_emit, &h, test_qos_complete, &h);

    const uint8_t frame[6] = {1, 2, 3, 4, 5, 6};
    ASSERT_EQ(lux_qos_send(&mgr, 0x2222u, 10u, LUX_QOS_FIRE_FORGET, frame, sizeof(frame), 100u), LUX_OK);
    ASSERT_EQ(lux_qos_send(&mgr, 0x2222u, 11u, LUX_QOS_STREAM, frame, sizeof(frame), 105u), LUX_OK);
    ASSERT_EQ(h.emit_count, 2);
    ASSERT_EQ(h.last_qos, LUX_QOS_STREAM);
    ASSERT_EQ(lux_qos_inflight_count(&mgr), 0u);
    ASSERT_EQ(h.complete_count, 0);
}

TEST_CASE("qos_ack_retry_happy_path") {
    QosTestHarness h{};
    lux_qos_config_t cfg{200u, 3u};
    lux_qos_mgr_t mgr;
    lux_qos_init(&mgr, &cfg, test_qos_emit, &h, test_qos_complete, &h);

    const uint8_t frame[12] = {0x4C, 0x58, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    ASSERT_EQ(lux_qos_send(&mgr, 0x3333u, 42u, LUX_QOS_ACK_RETRY, frame, sizeof(frame), 1000u), LUX_OK);
    ASSERT_EQ(h.emit_count, 1);
    ASSERT_EQ(lux_qos_inflight_count(&mgr), 1u);

    /* Duplicate active (dst_peer, seq_num) is rejected */
    ASSERT_EQ(lux_qos_send(&mgr, 0x3333u, 42u, LUX_QOS_ACK_RETRY, frame, sizeof(frame), 1010u), LUX_ERR_OVERFLOW);

    /* Tick before timeout emits nothing */
    lux_qos_tick(&mgr, 1199u);
    ASSERT_EQ(h.emit_count, 1);

    /* Tick at timeout emits retry #1 (attempt 2) */
    lux_qos_tick(&mgr, 1200u);
    ASSERT_EQ(h.emit_count, 2);
    ASSERT_MEM_EQ(h.last_frame, frame, sizeof(frame));

    /* Matching wire ACK completes with OK and releases slot */
    lux_qos_ack_t ack{0x1111u, 42u, LUX_QOS_ACK_STATUS_OK};
    uint8_t ack_wire[LUX_QOS_ACK_PAYLOAD_SIZE];
    ASSERT_EQ(lux_qos_serialize_ack(&ack, ack_wire, sizeof(ack_wire)),
              static_cast<size_t>(LUX_QOS_ACK_PAYLOAD_SIZE));
    ASSERT_TRUE(lux_qos_on_ack_payload(&mgr, 0x3333u, ack_wire, sizeof(ack_wire)));
    ASSERT_EQ(lux_qos_inflight_count(&mgr), 0u);
    ASSERT_EQ(h.complete_count, 1);
    ASSERT_EQ(h.complete_dst, 0x3333u);
    ASSERT_EQ(h.complete_seq, 42u);
    ASSERT_EQ(h.complete_result, LUX_QOS_RESULT_OK);
    ASSERT_EQ(h.complete_attempts, 2u);
}

TEST_CASE("qos_ack_retry_exhaustion_and_stale_ack_ignored") {
    QosTestHarness h{};
    lux_qos_config_t cfg{100u, 2u}; /* Initial TX + 2 retries = 3 total attempts */
    lux_qos_mgr_t mgr;
    lux_qos_init(&mgr, &cfg, test_qos_emit, &h, test_qos_complete, &h);

    const uint8_t frame[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    ASSERT_EQ(lux_qos_send(&mgr, 0x4444u, 7u, LUX_QOS_ACK_RETRY, frame, sizeof(frame), 500u), LUX_OK);
    ASSERT_EQ(h.emit_count, 1);

    /* ACK from wrong peer or wrong seq must be ignored */
    lux_qos_ack_t wrong_seq{0x1111u, 99u, LUX_QOS_ACK_STATUS_OK};
    lux_qos_ack_t right_seq{0x1111u, 7u, LUX_QOS_ACK_STATUS_OK};
    ASSERT_FALSE(lux_qos_on_ack(&mgr, 0x4444u, &wrong_seq));
    ASSERT_FALSE(lux_qos_on_ack(&mgr, 0x5555u, &right_seq));
    ASSERT_EQ(mgr.stale_acks, 2u);
    ASSERT_EQ(lux_qos_inflight_count(&mgr), 1u);

    /* Retry #1 at 600ms, retry #2 at 700ms, exhaustion at 800ms */
    lux_qos_tick(&mgr, 600u);
    ASSERT_EQ(h.emit_count, 2);
    ASSERT_EQ(h.complete_count, 0);

    lux_qos_tick(&mgr, 700u);
    ASSERT_EQ(h.emit_count, 3);
    ASSERT_EQ(h.complete_count, 0);

    lux_qos_tick(&mgr, 800u);
    ASSERT_EQ(h.emit_count, 3);
    ASSERT_EQ(lux_qos_inflight_count(&mgr), 0u);
    ASSERT_EQ(h.complete_count, 1);
    ASSERT_EQ(h.complete_result, LUX_QOS_RESULT_EXHAUSTED);
    ASSERT_EQ(h.complete_attempts, 3u);
    ASSERT_EQ(mgr.tx_exhausted, 1u);

    /* Late/stale ACK arriving after exhaustion must be ignored */
    ASSERT_FALSE(lux_qos_on_ack(&mgr, 0x4444u, &right_seq));
    ASSERT_EQ(mgr.stale_acks, 3u);
    ASSERT_EQ(h.complete_count, 1);
}
