#include "test_framework.h"
#include "lux/auth.h"
#include <cstring>

static const uint32_t AUTH_NET_HASH = 0x13579BDFU;
static const uint16_t AUTH_NODE_A = 0xA001;
static const uint16_t AUTH_NODE_B = 0xB002;
static const uint8_t  VALID_PSK[] = "pyintel-lux-super-secret-psk-2026";
static const uint8_t  WRONG_PSK[] = "wrong-psk-key-that-must-be-denied";

TEST_CASE("auth_valid_challenge_response_handshake_and_wire_codec") {
    lux_auth_ctx_t node_a, node_b;
    ASSERT_EQ(lux_auth_init(&node_a, AUTH_NODE_A, AUTH_NET_HASH, VALID_PSK, sizeof(VALID_PSK) - 1, 0x11223344ULL), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_init(&node_b, AUTH_NODE_B, AUTH_NET_HASH, VALID_PSK, sizeof(VALID_PSK) - 1, 0x55667788ULL), LUX_AUTH_OK);

    /* Unauthenticated initially */
    ASSERT_FALSE(lux_auth_is_authenticated(&node_a, AUTH_NODE_B, 1000));

    /* A creates challenge for B and serializes */
    lux_auth_challenge_t chal;
    ASSERT_EQ(lux_auth_create_challenge(&node_a, AUTH_NODE_B, 1000, &chal), LUX_AUTH_OK);
    uint8_t chal_wire[LUX_AUTH_CHALLENGE_WIRE_SIZE];
    ASSERT_EQ(lux_auth_encode_challenge(&chal, chal_wire, sizeof(chal_wire)), static_cast<size_t>(LUX_AUTH_CHALLENGE_WIRE_SIZE));

    /* B decodes challenge and responds */
    lux_auth_challenge_t chal_rx;
    ASSERT_TRUE(lux_auth_decode_challenge(chal_wire, sizeof(chal_wire), &chal_rx));
    lux_auth_response_t resp;
    ASSERT_EQ(lux_auth_respond_challenge(&node_b, &chal_rx, &resp), LUX_AUTH_OK);

    uint8_t resp_wire[LUX_AUTH_RESPONSE_WIRE_SIZE];
    ASSERT_EQ(lux_auth_encode_response(&resp, resp_wire, sizeof(resp_wire)), static_cast<size_t>(LUX_AUTH_RESPONSE_WIRE_SIZE));

    /* A decodes response and verifies */
    lux_auth_response_t resp_rx;
    ASSERT_TRUE(lux_auth_decode_response(resp_wire, sizeof(resp_wire), &resp_rx));
    ASSERT_EQ(lux_auth_verify_response(&node_a, &resp_rx, 1200), LUX_AUTH_OK);
    ASSERT_TRUE(lux_auth_is_authenticated(&node_a, AUTH_NODE_B, 1200));

    /* Replaying the exact same response must be rejected */
    ASSERT_NE(lux_auth_verify_response(&node_a, &resp_rx, 1300), LUX_AUTH_OK);
}

TEST_CASE("auth_wrong_psk_and_tampered_tag_rejected") {
    lux_auth_ctx_t node_a, node_bad, node_good;
    ASSERT_EQ(lux_auth_init(&node_a, AUTH_NODE_A, AUTH_NET_HASH, VALID_PSK, sizeof(VALID_PSK) - 1, 101ULL), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_init(&node_bad, AUTH_NODE_B, AUTH_NET_HASH, WRONG_PSK, sizeof(WRONG_PSK) - 1, 202ULL), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_init(&node_good, AUTH_NODE_B, AUTH_NET_HASH, VALID_PSK, sizeof(VALID_PSK) - 1, 303ULL), LUX_AUTH_OK);

    lux_auth_challenge_t chal;
    ASSERT_EQ(lux_auth_create_challenge(&node_a, AUTH_NODE_B, 1000, &chal), LUX_AUTH_OK);

    /* Wrong PSK response must fail with INVALID_TAG */
    lux_auth_response_t bad_resp;
    ASSERT_EQ(lux_auth_respond_challenge(&node_bad, &chal, &bad_resp), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_verify_response(&node_a, &bad_resp, 1100), LUX_AUTH_ERR_INVALID_TAG);
    ASSERT_FALSE(lux_auth_is_authenticated(&node_a, AUTH_NODE_B, 1100));

    /* Tampered tag on valid response must fail with INVALID_TAG */
    lux_auth_response_t tampered_resp;
    ASSERT_EQ(lux_auth_respond_challenge(&node_good, &chal, &tampered_resp), LUX_AUTH_OK);
    tampered_resp.tag[3] ^= 0x80;
    ASSERT_EQ(lux_auth_verify_response(&node_a, &tampered_resp, 1150), LUX_AUTH_ERR_INVALID_TAG);
    ASSERT_FALSE(lux_auth_is_authenticated(&node_a, AUTH_NODE_B, 1150));

    /* Expired challenge must fail with EXPIRED_CHALLENGE */
    lux_auth_response_t late_resp;
    ASSERT_EQ(lux_auth_respond_challenge(&node_good, &chal, &late_resp), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_verify_response(&node_a, &late_resp, 1000 + LUX_AUTH_DEFAULT_CHALLENGE_TIMEOUT_MS + 10),
              LUX_AUTH_ERR_EXPIRED_CHALLENGE);
}

TEST_CASE("auth_unauthenticated_border_lock_unlock_and_data_rejected") {
    lux_auth_ctx_t node_a, node_b;
    ASSERT_EQ(lux_auth_init(&node_a, AUTH_NODE_A, AUTH_NET_HASH, VALID_PSK, sizeof(VALID_PSK) - 1, 7ULL), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_init(&node_b, AUTH_NODE_B, AUTH_NET_HASH, VALID_PSK, sizeof(VALID_PSK) - 1, 9ULL), LUX_AUTH_OK);

    /* Before handshake: handshake symbols allowed, data & BORDER_LOCK/UNLOCK rejected */
    ASSERT_EQ(lux_auth_authorize_symbol(&node_a, AUTH_NODE_B, LUX_SYM_AUTH_CHALLENGE, 1000), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_authorize_symbol(&node_a, AUTH_NODE_B, LUX_SYM_AUTH_RESPONSE, 1000), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_authorize_symbol(&node_a, AUTH_NODE_B, LUX_SYM_BORDER_LOCK, 1000), LUX_AUTH_ERR_UNAUTHORIZED_CMD);
    ASSERT_EQ(lux_auth_authorize_symbol(&node_a, AUTH_NODE_B, LUX_SYM_BORDER_UNLOCK, 1000), LUX_AUTH_ERR_UNAUTHORIZED_CMD);
    ASSERT_EQ(lux_auth_authorize_symbol(&node_a, AUTH_NODE_B, 0x0100, 1000), LUX_AUTH_ERR_UNAUTHENTICATED);

    /* Complete valid handshake */
    lux_auth_challenge_t chal;
    lux_auth_response_t resp;
    ASSERT_EQ(lux_auth_create_challenge(&node_a, AUTH_NODE_B, 1000, &chal), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_respond_challenge(&node_b, &chal, &resp), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_verify_response(&node_a, &resp, 1050), LUX_AUTH_OK);

    /* After handshake: data and BORDER_LOCK/UNLOCK authorized */
    ASSERT_EQ(lux_auth_authorize_symbol(&node_a, AUTH_NODE_B, LUX_SYM_BORDER_LOCK, 1100), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_authorize_symbol(&node_a, AUTH_NODE_B, LUX_SYM_BORDER_UNLOCK, 1100), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_authorize_symbol(&node_a, AUTH_NODE_B, 0x0100, 1100), LUX_AUTH_OK);
}

TEST_CASE("auth_packet_mac_and_sliding_window_anti_replay") {
    lux_auth_ctx_t node_a, node_b;
    ASSERT_EQ(lux_auth_init(&node_a, AUTH_NODE_A, AUTH_NET_HASH, VALID_PSK, sizeof(VALID_PSK) - 1, 11ULL), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_init(&node_b, AUTH_NODE_B, AUTH_NET_HASH, VALID_PSK, sizeof(VALID_PSK) - 1, 22ULL), LUX_AUTH_OK);

    lux_auth_challenge_t chal;
    lux_auth_response_t resp;
    ASSERT_EQ(lux_auth_create_challenge(&node_a, AUTH_NODE_B, 1000, &chal), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_respond_challenge(&node_b, &chal, &resp), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_verify_response(&node_a, &resp, 1050), LUX_AUTH_OK);

    const uint8_t msg1[] = {0x01, 0x02, 0x03, 0x04};
    uint32_t epoch1 = 0, cnt1 = 0;
    uint8_t tag1[LUX_AUTH_TAG_SIZE];
    ASSERT_EQ(lux_auth_sign_packet(&node_b, AUTH_NODE_A, 0x0200, msg1, sizeof(msg1), &epoch1, &cnt1, tag1), LUX_AUTH_OK);

    /* Tampered payload must fail with INVALID_TAG and NOT burn counter cnt1 */
    uint8_t msg1_bad[] = {0x01, 0x02, 0x03, 0xFF};
    ASSERT_EQ(lux_auth_verify_packet(&node_a, AUTH_NODE_B, AUTH_NODE_A, 0x0200, epoch1, cnt1, msg1_bad, sizeof(msg1_bad), tag1, 1100),
              LUX_AUTH_ERR_INVALID_TAG);

    /* Authentic packet succeeds */
    ASSERT_EQ(lux_auth_verify_packet(&node_a, AUTH_NODE_B, AUTH_NODE_A, 0x0200, epoch1, cnt1, msg1, sizeof(msg1), tag1, 1100),
              LUX_AUTH_OK);

    /* Exact replay of cnt1 fails with LUX_AUTH_ERR_REPLAY */
    ASSERT_EQ(lux_auth_verify_packet(&node_a, AUTH_NODE_B, AUTH_NODE_A, 0x0200, epoch1, cnt1, msg1, sizeof(msg1), tag1, 1110),
              LUX_AUTH_ERR_REPLAY);

    /* Out-of-order delivery within 64-packet window: sign cnt2 and cnt3, deliver cnt3 then cnt2 */
    uint32_t epoch2 = 0, cnt2 = 0, epoch3 = 0, cnt3 = 0;
    uint8_t tag2[LUX_AUTH_TAG_SIZE], tag3[LUX_AUTH_TAG_SIZE];
    ASSERT_EQ(lux_auth_sign_packet(&node_b, AUTH_NODE_A, 0x0200, msg1, sizeof(msg1), &epoch2, &cnt2, tag2), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_sign_packet(&node_b, AUTH_NODE_A, 0x0200, msg1, sizeof(msg1), &epoch3, &cnt3, tag3), LUX_AUTH_OK);

    ASSERT_EQ(lux_auth_verify_packet(&node_a, AUTH_NODE_B, AUTH_NODE_A, 0x0200, epoch3, cnt3, msg1, sizeof(msg1), tag3, 1200), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_verify_packet(&node_a, AUTH_NODE_B, AUTH_NODE_A, 0x0200, epoch2, cnt2, msg1, sizeof(msg1), tag2, 1210), LUX_AUTH_OK);
    ASSERT_EQ(lux_auth_verify_packet(&node_a, AUTH_NODE_B, AUTH_NODE_A, 0x0200, epoch2, cnt2, msg1, sizeof(msg1), tag2, 1220), LUX_AUTH_ERR_REPLAY);
}
