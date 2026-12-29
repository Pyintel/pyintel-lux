#include "test_framework.h"
#include "lux/transports/transport_ble.h"
#include "lux/mesh.h"
#include <cstring>

TEST_CASE("ble_preserves_full_mesh_payload_gt_26B_via_adv_fragmentation") {
    /* Build a real 90-byte Lux mesh frame (12B env + 14B inner + 64B payload > 26B) */
    uint8_t payload[64];
    for (uint8_t i = 0; i < sizeof(payload); ++i) {
        payload[i] = static_cast<uint8_t>(0xA0u + (i & 0x3Fu));
    }

    uint8_t tx_frame[LUX_MESH_MAX_PACKET_SIZE];
    size_t tx_len = lux_mesh_pack_frame(
        tx_frame, sizeof(tx_frame),
        0xDEADBEEFU, 0x1234, 0xFFFF, 4, 0x03,
        77, 0x0505, 54321U, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    ASSERT_EQ(tx_len, static_cast<size_t>(26 + 64));

    uint8_t total_frags = lux_ble_frag_count(tx_len);
    ASSERT_EQ(total_frags, 5); /* ceil(90 / 18) = 5 */

    lux_ble_reassembler_t reasm;
    lux_ble_reassembler_init(&reasm);

    uint8_t out_frame[LUX_BLE_MAX_FRAME_SIZE];
    size_t out_len = 0;

    /* Deliver fragments out-of-order (4, 2, 0, 3, 1) through full BLE ADV packet encode/extract */
    const uint8_t order[5] = {4, 2, 0, 3, 1};
    for (int i = 0; i < 5; ++i) {
        uint8_t frag_pdu[LUX_BLE_FRAG_MAX_PDU];
        size_t frag_len = lux_ble_encode_fragment(tx_frame, tx_len, 0x42, order[i], frag_pdu, sizeof(frag_pdu));
        ASSERT_TRUE(frag_len > LUX_BLE_FRAG_HEADER_SIZE && frag_len <= LUX_BLE_FRAG_MAX_PDU);

        uint8_t adv[LUX_BLE_ADV_MAX_LEN];
        size_t adv_len = lux_ble_build_adv_packet(frag_pdu, frag_len, adv, sizeof(adv));
        ASSERT_TRUE(adv_len > 0 && adv_len <= LUX_BLE_ADV_MAX_LEN);

        const uint8_t *extracted = nullptr;
        size_t extracted_len = lux_ble_extract_adv_fragment(adv, adv_len, &extracted);
        ASSERT_EQ(extracted_len, frag_len);
        ASSERT_TRUE(extracted != nullptr);

        lux_ble_reasm_status_t st = lux_ble_reassembler_feed(
            &reasm, 0xABCD, extracted, extracted_len, 1000u + static_cast<uint32_t>(i * 20),
            out_frame, sizeof(out_frame), &out_len
        );

        if (i < 4) {
            ASSERT_EQ(st, LUX_BLE_REASM_INCOMPLETE);
            ASSERT_EQ(out_len, static_cast<size_t>(0));
        } else {
            ASSERT_EQ(st, LUX_BLE_REASM_COMPLETE);
            ASSERT_EQ(out_len, tx_len);
            ASSERT_MEM_EQ(out_frame, tx_frame, tx_len);
        }
    }

    /* Verify reassembled frame passes full-frame CRC-16 mesh parse intact */
    lux_mesh_parsed_frame_t parsed;
    ASSERT_EQ(lux_mesh_parse_frame(out_frame, out_len, &parsed), LUX_FRAME_OK);
    ASSERT_EQ(parsed.payload_len, static_cast<uint8_t>(sizeof(payload)));
    ASSERT_MEM_EQ(parsed.payload, payload, sizeof(payload));
}

TEST_CASE("ble_max_256B_frame_and_duplicate_fragment_idempotency") {
    uint8_t big_frame[LUX_BLE_MAX_FRAME_SIZE];
    for (size_t i = 0; i < sizeof(big_frame); ++i) {
        big_frame[i] = static_cast<uint8_t>(i ^ 0x5Au);
    }

    uint8_t nfrags = lux_ble_frag_count(sizeof(big_frame));
    ASSERT_EQ(nfrags, 15); /* ceil(256 / 18) = 15 */

    lux_ble_reassembler_t reasm;
    lux_ble_reassembler_init(&reasm);
    uint8_t out[LUX_BLE_MAX_FRAME_SIZE];
    size_t out_len = 0;

    uint32_t now = 2000;
    for (uint8_t idx = 0; idx < nfrags; ++idx) {
        uint8_t pdu[LUX_BLE_FRAG_MAX_PDU];
        size_t plen = lux_ble_encode_fragment(big_frame, sizeof(big_frame), 7, idx, pdu, sizeof(pdu));
        ASSERT_TRUE(plen > 0);

        lux_ble_reasm_status_t st = lux_ble_reassembler_feed(&reasm, 0x1111, pdu, plen, now, out, sizeof(out), &out_len);
        now += 5;
        if (idx + 1 < nfrags) {
            ASSERT_EQ(st, LUX_BLE_REASM_INCOMPLETE);
            /* Feeding duplicate of idx must return DUPLICATE */
            ASSERT_EQ(lux_ble_reassembler_feed(&reasm, 0x1111, pdu, plen, now, out, sizeof(out), &out_len),
                      LUX_BLE_REASM_DUPLICATE);
            now += 5;
        } else {
            ASSERT_EQ(st, LUX_BLE_REASM_COMPLETE);
            ASSERT_EQ(out_len, sizeof(big_frame));
            ASSERT_MEM_EQ(out, big_frame, sizeof(big_frame));
        }
    }
}

TEST_CASE("ble_rejects_malformed_oversized_and_oob_fragments_safely") {
    ASSERT_EQ(lux_ble_frag_count(0), 0);
    ASSERT_EQ(lux_ble_frag_count(LUX_BLE_MAX_FRAME_SIZE + 1), 0);

    lux_ble_reassembler_t reasm;
    lux_ble_reassembler_init(&reasm);
    uint8_t out[LUX_BLE_MAX_FRAME_SIZE];
    size_t out_len = 0;

    /* 1. Truncated / too short PDU */
    uint8_t short_pdu[6] = {'L', 'B', 1, 0x01, 10, 0};
    ASSERT_EQ(lux_ble_reassembler_feed(&reasm, 1, short_pdu, sizeof(short_pdu), 100, out, sizeof(out), &out_len),
              LUX_BLE_REASM_INVALID);

    /* 2. Bad magic */
    uint8_t bad_magic[10] = {'X', 'Y', 1, 0x01, 4, 0, 1, 2, 3, 4};
    ASSERT_EQ(lux_ble_reassembler_feed(&reasm, 1, bad_magic, sizeof(bad_magic), 100, out, sizeof(out), &out_len),
              LUX_BLE_REASM_INVALID);

    /* 3. frag_idx >= frag_total */
    uint8_t oob_idx[10] = {'L', 'B', 1, 0x22, 20, 0, 1, 2, 3, 4}; /* idx=2, total=2 */
    ASSERT_EQ(lux_ble_reassembler_feed(&reasm, 1, oob_idx, sizeof(oob_idx), 100, out, sizeof(out), &out_len),
              LUX_BLE_REASM_INVALID);

    /* 4. Oversized total_len > 256 (e.g., 300 = 0x012C) */
    uint8_t huge_len[24] = {'L', 'B', 1, 0x0F, 0x2C, 0x01};
    ASSERT_EQ(lux_ble_reassembler_feed(&reasm, 1, huge_len, sizeof(huge_len), 100, out, sizeof(out), &out_len),
              LUX_BLE_REASM_INVALID);

    /* 5. Malformed ADV LTV where ad_len exceeds remaining bytes */
    uint8_t bad_adv[8] = {0x20, 0xFF, 0xFF, 0xFF, 'L', 'B', 0, 0};
    const uint8_t *frag_ptr = nullptr;
    ASSERT_EQ(lux_ble_extract_adv_fragment(bad_adv, sizeof(bad_adv), &frag_ptr), static_cast<size_t>(0));
    ASSERT_TRUE(frag_ptr == nullptr);

    /* 6. Output buffer too small for single-fragment frame */
    uint8_t valid_small[16] = {'L', 'B', 1, 0x01, 10, 0, 1,2,3,4,5,6,7,8,9,10};
    uint8_t tiny_out[5];
    ASSERT_EQ(lux_ble_reassembler_feed(&reasm, 1, valid_small, sizeof(valid_small), 100, tiny_out, sizeof(tiny_out), &out_len),
              LUX_BLE_REASM_INVALID);
}

TEST_CASE("ble_rx_queue_fifo_bounds_and_rssi") {
    lux_ble_rx_queue_t q;
    lux_ble_rx_queue_init(&q);
    ASSERT_EQ(lux_ble_rx_queue_count(&q), 0);

    uint8_t pkt[40];
    for (uint8_t i = 0; i < LUX_BLE_RX_QUEUE_SIZE; ++i) {
        std::memset(pkt, i + 1, sizeof(pkt));
        ASSERT_TRUE(lux_ble_rx_queue_push(&q, pkt, sizeof(pkt), static_cast<int8_t>(-50 - i)));
    }
    ASSERT_EQ(lux_ble_rx_queue_count(&q), static_cast<uint8_t>(LUX_BLE_RX_QUEUE_SIZE));

    /* Queue full: extra push must return false without corrupting existing slots */
    ASSERT_FALSE(lux_ble_rx_queue_push(&q, pkt, sizeof(pkt), -90));
    /* Invalid zero/oversized push must return false */
    ASSERT_FALSE(lux_ble_rx_queue_push(&q, pkt, 0, -60));
    ASSERT_FALSE(lux_ble_rx_queue_push(&q, pkt, LUX_BLE_MAX_FRAME_SIZE + 1, -60));

    /* Pop all in FIFO order and verify data + RSSI */
    uint8_t out[64];
    for (uint8_t i = 0; i < LUX_BLE_RX_QUEUE_SIZE; ++i) {
        int8_t rssi = 0;
        size_t n = lux_ble_rx_queue_pop(&q, out, sizeof(out), &rssi);
        ASSERT_EQ(n, sizeof(pkt));
        ASSERT_EQ(out[0], static_cast<uint8_t>(i + 1));
        ASSERT_EQ(rssi, static_cast<int8_t>(-50 - i));
    }
    ASSERT_EQ(lux_ble_rx_queue_count(&q), 0);
    ASSERT_EQ(lux_ble_rx_queue_pop(&q, out, sizeof(out), nullptr), static_cast<size_t>(0));
}
