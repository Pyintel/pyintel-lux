#include "test_framework.h"
#include "lux/mesh.h"
#include <cstring>

static const uint32_t TEST_NET_HASH = 0xCAFEBABEU;
static const uint16_t NODE_A = 0x1111;
static const uint16_t NODE_B = 0x2222;
static const uint16_t NODE_C = 0x3333;

TEST_CASE("mesh_crc16_valid_pack_and_parse") {
    uint8_t payload[48];
    for (uint8_t i = 0; i < sizeof(payload); ++i) {
        payload[i] = static_cast<uint8_t>(i * 3 + 7);
    }

    uint8_t buf[LUX_MESH_MAX_PACKET_SIZE];
    size_t len = lux_mesh_pack_frame(
        buf, sizeof(buf),
        TEST_NET_HASH, NODE_A, NODE_B, 4, 0x01,
        42, 0x1234, 987654U, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    ASSERT_EQ(len, static_cast<size_t>(LUX_MESH_MIN_PACKET_SIZE + sizeof(payload)));

    lux_mesh_parsed_frame_t parsed;
    lux_mesh_frame_status_t st = lux_mesh_parse_frame(buf, len, &parsed);
    ASSERT_EQ(st, LUX_FRAME_OK);
    ASSERT_EQ(parsed.env.net_hash, TEST_NET_HASH);
    ASSERT_EQ(parsed.env.src_node, NODE_A);
    ASSERT_EQ(parsed.env.dst_node, NODE_B);
    ASSERT_EQ(parsed.env.hop_count, 4);
    ASSERT_EQ(parsed.inner.seq_num, 42);
    ASSERT_EQ(parsed.inner.symbol_id, 0x1234);
    ASSERT_EQ(parsed.payload_len, static_cast<uint8_t>(sizeof(payload)));
    ASSERT_TRUE(parsed.payload != nullptr);
    ASSERT_MEM_EQ(parsed.payload, payload, sizeof(payload));
}

TEST_CASE("mesh_crc16_detects_bitflip_in_every_byte") {
    const uint8_t payload[] = {
        0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x23, 0x45, 0x67,
        0x89, 0xAB, 0xCD, 0xEF, 0x10, 0x20, 0x30, 0x40,
        0x55, 0xAA, 0xFF, 0x00, 0x11, 0x22, 0x33, 0x44,
        0x77, 0x88, 0x99, 0x66, 0x42, 0x99, 0x0A, 0x0B
    };
    uint8_t buf[LUX_MESH_MAX_PACKET_SIZE];
    size_t len = lux_mesh_pack_frame(
        buf, sizeof(buf),
        TEST_NET_HASH, NODE_A, LUX_NODE_BROADCAST, 3, 0x02,
        100, 0x0050, 12345U, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    ASSERT_EQ(len, static_cast<size_t>(LUX_MESH_MIN_PACKET_SIZE + sizeof(payload)));

    for (size_t i = 0; i < len; ++i) {
        uint8_t corrupted[LUX_MESH_MAX_PACKET_SIZE];
        std::memcpy(corrupted, buf, len);
        corrupted[i] ^= 0x01; /* Flip LSB in byte i */

        lux_mesh_parsed_frame_t parsed;
        lux_mesh_frame_status_t st = lux_mesh_parse_frame(corrupted, len, &parsed);
        ASSERT_NE(st, LUX_FRAME_OK);

        /* Payload bytes and non-sync/non-len header bytes MUST fail specifically on CRC */
        if (i >= 2 && i < 12) {
            ASSERT_EQ(st, LUX_FRAME_ERR_CRC);
        } else if (i >= 26) {
            ASSERT_EQ(st, LUX_FRAME_ERR_CRC);
        }
    }
}

TEST_CASE("mesh_parse_rejects_truncated_and_oversized_frames") {
    const uint8_t payload[20] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20};
    uint8_t buf[LUX_MESH_MAX_PACKET_SIZE];
    size_t len = lux_mesh_pack_frame(
        buf, sizeof(buf),
        TEST_NET_HASH, NODE_A, NODE_B, 2, 0,
        7, 0x0001, 0, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    ASSERT_EQ(len, static_cast<size_t>(LUX_MESH_MIN_PACKET_SIZE + 20));

    lux_mesh_parsed_frame_t parsed;
    ASSERT_EQ(lux_mesh_parse_frame(nullptr, len, &parsed), LUX_FRAME_ERR_NULL);
    ASSERT_EQ(lux_mesh_parse_frame(buf, len, nullptr), LUX_FRAME_ERR_NULL);

    /* Shorter than minimum header */
    for (size_t trunc = 0; trunc < LUX_MESH_MIN_PACKET_SIZE; ++trunc) {
        ASSERT_EQ(lux_mesh_parse_frame(buf, trunc, &parsed), LUX_FRAME_ERR_TOO_SHORT);
    }

    /* Header present, payload truncated by 1..20 bytes */
    for (size_t trunc = LUX_MESH_MIN_PACKET_SIZE; trunc < len; ++trunc) {
        ASSERT_EQ(lux_mesh_parse_frame(buf, trunc, &parsed), LUX_FRAME_ERR_TRUNCATED);
    }

    /* Malicious payload_len > LUX_MAX_PAYLOAD_SIZE (128) */
    uint8_t oversized[LUX_MESH_MAX_PACKET_SIZE];
    std::memcpy(oversized, buf, len);
    oversized[LUX_MESH_HEADER_SIZE + 11] = LUX_MAX_PAYLOAD_SIZE + 1;
    ASSERT_EQ(lux_mesh_parse_frame(oversized, sizeof(oversized), &parsed), LUX_FRAME_ERR_PAYLOAD_TOO_LARGE);
}

TEST_CASE("mesh_dedup_loop_prevention_and_ttl") {
    lux_mesh_core_t core;
    lux_mesh_core_init(&core, TEST_NET_HASH, NODE_B);

    const uint8_t payload[] = {0x11, 0x22, 0x33, 0x44};
    uint8_t frame[LUX_MESH_MAX_PACKET_SIZE];
    size_t len = lux_mesh_pack_frame(
        frame, sizeof(frame),
        TEST_NET_HASH, NODE_A, LUX_NODE_BROADCAST, 3, 0,
        10, 0x0100, 1000U, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    ASSERT_TRUE(len > 0);

    /* 1. First reception of (NODE_A, seq=10): delivered locally AND relayed */
    uint8_t rx1[LUX_MESH_MAX_PACKET_SIZE];
    std::memcpy(rx1, frame, len);
    lux_mesh_parsed_frame_t parsed;
    lux_mesh_frame_status_t st = LUX_FRAME_OK;
    uint8_t act = lux_mesh_core_process_rx(&core, rx1, len, 1000, &parsed, &st);
    ASSERT_EQ(st, LUX_FRAME_OK);
    ASSERT_EQ(act, static_cast<uint8_t>(LUX_INGEST_LOCAL_RELAY));
    /* Relayed frame must have decremented hop_count (3 -> 2) and valid full-frame CRC */
    ASSERT_EQ(rx1[10], 2);
    lux_mesh_parsed_frame_t relayed_parsed;
    ASSERT_EQ(lux_mesh_parse_frame(rx1, len, &relayed_parsed), LUX_FRAME_OK);
    ASSERT_EQ(relayed_parsed.env.hop_count, 2);

    /* 2. Duplicate (NODE_A, seq=10) within dedup window -> dropped */
    uint8_t rx_dup[LUX_MESH_MAX_PACKET_SIZE];
    std::memcpy(rx_dup, frame, len);
    act = lux_mesh_core_process_rx(&core, rx_dup, len, 2000, &parsed, &st);
    ASSERT_EQ(act, static_cast<uint8_t>(LUX_INGEST_DROP));

    /* 3. Distinct seq (NODE_A, seq=11) -> accepted & relayed */
    uint8_t frame2[LUX_MESH_MAX_PACKET_SIZE];
    size_t len2 = lux_mesh_pack_frame(
        frame2, sizeof(frame2),
        TEST_NET_HASH, NODE_A, LUX_NODE_BROADCAST, 2, 0,
        11, 0x0100, 2000U, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    act = lux_mesh_core_process_rx(&core, frame2, len2, 2000, &parsed, &st);
    ASSERT_EQ(act, static_cast<uint8_t>(LUX_INGEST_LOCAL_RELAY));

    /* 4. Same seq=10 from different origin NODE_C -> accepted & relayed */
    uint8_t frame3[LUX_MESH_MAX_PACKET_SIZE];
    size_t len3 = lux_mesh_pack_frame(
        frame3, sizeof(frame3),
        TEST_NET_HASH, NODE_C, LUX_NODE_BROADCAST, 2, 0,
        10, 0x0100, 2500U, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    act = lux_mesh_core_process_rx(&core, frame3, len3, 2500, &parsed, &st);
    ASSERT_EQ(act, static_cast<uint8_t>(LUX_INGEST_LOCAL_RELAY));

    /* 5. Loop prevention: packet with src_node == NODE_B (self) -> dropped */
    uint8_t self_frame[LUX_MESH_MAX_PACKET_SIZE];
    size_t self_len = lux_mesh_pack_frame(
        self_frame, sizeof(self_frame),
        TEST_NET_HASH, NODE_B, LUX_NODE_BROADCAST, 3, 0,
        99, 0x0100, 3000U, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    act = lux_mesh_core_process_rx(&core, self_frame, self_len, 3000, &parsed, &st);
    ASSERT_EQ(act, static_cast<uint8_t>(LUX_INGEST_DROP));

    /* 6. TTL=0 broadcast: local delivery only, NO relay */
    uint8_t ttl0_bcast[LUX_MESH_MAX_PACKET_SIZE];
    size_t ttl0_len = lux_mesh_pack_frame(
        ttl0_bcast, sizeof(ttl0_bcast),
        TEST_NET_HASH, NODE_A, LUX_NODE_BROADCAST, 0, 0,
        12, 0x0100, 3500U, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    act = lux_mesh_core_process_rx(&core, ttl0_bcast, ttl0_len, 3500, &parsed, &st);
    ASSERT_EQ(act, static_cast<uint8_t>(LUX_INGEST_LOCAL));

    /* 7. TTL=0 transit unicast for NODE_C: neither local nor relay -> DROP */
    uint8_t ttl0_uni[LUX_MESH_MAX_PACKET_SIZE];
    size_t ttl0_uni_len = lux_mesh_pack_frame(
        ttl0_uni, sizeof(ttl0_uni),
        TEST_NET_HASH, NODE_A, NODE_C, 0, 0,
        13, 0x0100, 3600U, LUX_TYPE_BYTES,
        payload, static_cast<uint8_t>(sizeof(payload))
    );
    act = lux_mesh_core_process_rx(&core, ttl0_uni, ttl0_uni_len, 3600, &parsed, &st);
    ASSERT_EQ(act, static_cast<uint8_t>(LUX_INGEST_DROP));

    /* 8. After LUX_DEDUP_WINDOW_MS (5000ms), (NODE_A, seq=10) expires and is accepted again */
    uint8_t rx_exp[LUX_MESH_MAX_PACKET_SIZE];
    std::memcpy(rx_exp, frame, len);
    act = lux_mesh_core_process_rx(&core, rx_exp, len, 1000 + LUX_DEDUP_WINDOW_MS + 1, &parsed, &st);
    ASSERT_EQ(act, static_cast<uint8_t>(LUX_INGEST_LOCAL_RELAY));
}

TEST_CASE("mesh_network_hash_mismatch_dropped") {
    lux_mesh_core_t core;
    lux_mesh_core_init(&core, TEST_NET_HASH, NODE_B);

    uint8_t frame[LUX_MESH_MAX_PACKET_SIZE];
    size_t len = lux_mesh_pack_frame(
        frame, sizeof(frame),
        0x12345678U, NODE_A, LUX_NODE_BROADCAST, 3, 0,
        1, 0x0001, 0, LUX_TYPE_NONE, nullptr, 0
    );
    lux_mesh_parsed_frame_t parsed;
    lux_mesh_frame_status_t st = LUX_FRAME_OK;
    uint8_t act = lux_mesh_core_process_rx(&core, frame, len, 500, &parsed, &st);
    ASSERT_EQ(st, LUX_FRAME_OK);
    ASSERT_EQ(act, static_cast<uint8_t>(LUX_INGEST_DROP));
}
