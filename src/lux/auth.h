/**
 * Pyintel Lux — Zero-Heap PSK Challenge-Response Authentication & Anti-Replay
 *
 * Replaces plaintext net_hash trust with:
 *  - Self-contained, zero-heap HMAC-SHA256 (truncated to 64-bit MAC tag)
 *  - Per-peer challenge-response handshake using a pre-shared key (PSK)
 *  - Monotonic epoch + 64-packet sliding-window anti-replay protection
 *  - Fixed-size static peer session table (zero dynamic allocation)
 *  - Explicit authorization gates for data frames and BORDER_LOCK / BORDER_UNLOCK
 *
 * Portable C++17 / C-compatible API: compiles on host (g++, clang++, MSVC)
 * and embedded targets (ESP32, AVR, RP2040, nRF52, STM32) without Arduino.h.
 */

#ifndef LUX_AUTH_H
#define LUX_AUTH_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lux.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Auth Configuration Constants ───────────────────────────────────── */
#define LUX_AUTH_MAX_PEERS              16
#define LUX_AUTH_MAX_PSK_LEN            64
#define LUX_AUTH_TAG_SIZE               8   /* 64-bit truncated HMAC-SHA256 */
#define LUX_AUTH_SHA256_SIZE            32
#define LUX_AUTH_REPLAY_WINDOW_SIZE     64  /* 64-bit sliding bitmap */

#define LUX_AUTH_DEFAULT_CHALLENGE_TIMEOUT_MS   5000u
#define LUX_AUTH_DEFAULT_SESSION_TIMEOUT_MS     300000u

/* ── Auth Handshake System Symbol IDs (defined in lux.h; guarded here) ─ */
#ifndef LUX_SYM_AUTH_CHALLENGE
#define LUX_SYM_AUTH_CHALLENGE          0x000A
#endif
#ifndef LUX_SYM_AUTH_RESPONSE
#define LUX_SYM_AUTH_RESPONSE           0x000B
#endif
#ifndef LUX_SYM_AUTH_ACK
#define LUX_SYM_AUTH_ACK                0x000C
#endif
#ifndef LUX_SYM_AUTH_REJECT
#define LUX_SYM_AUTH_REJECT             0x000D
#endif

/* ── Wire Sizes (Explicit Little-Endian Serialization) ──────────────── */
#define LUX_AUTH_CHALLENGE_WIRE_SIZE    20
#define LUX_AUTH_RESPONSE_WIRE_SIZE     32

/* ── Auth Result Codes ──────────────────────────────────────────────── */
typedef enum {
    LUX_AUTH_OK                     =  0,
    LUX_AUTH_ERR_INVALID_ARG        = -1,
    LUX_AUTH_ERR_NO_PSK             = -2,
    LUX_AUTH_ERR_INVALID_TAG        = -3,
    LUX_AUTH_ERR_EXPIRED_CHALLENGE  = -4,
    LUX_AUTH_ERR_REPLAY             = -5,
    LUX_AUTH_ERR_UNAUTHENTICATED    = -6,
    LUX_AUTH_ERR_TABLE_FULL         = -7,
    LUX_AUTH_ERR_NET_MISMATCH       = -8,
    LUX_AUTH_ERR_PEER_MISMATCH      = -9,
    LUX_AUTH_ERR_NONCE_MISMATCH     = -10,
    LUX_AUTH_ERR_EPOCH_STALE        = -11,
    LUX_AUTH_ERR_UNAUTHORIZED_CMD   = -12,
    LUX_AUTH_ERR_SESSION_EXPIRED    = -13
} lux_auth_result_t;

/* ── Handshake Messages ─────────────────────────────────────────────── */
typedef struct {
    uint32_t net_hash;
    uint16_t challenger_id;
    uint16_t target_id;
    uint32_t epoch;
    uint64_t nonce;
} lux_auth_challenge_t;

typedef struct {
    uint32_t net_hash;
    uint16_t responder_id;
    uint16_t challenger_id;
    uint32_t epoch;
    uint64_t challenge_nonce;
    uint32_t counter;
    uint8_t  tag[LUX_AUTH_TAG_SIZE];
} lux_auth_response_t;

/* ── Per-Peer Authentication & Anti-Replay State ────────────────────── */
typedef struct {
    uint16_t peer_id;
    bool     in_use;
    bool     authenticated;

    /* Pending challenge issued by local node to this peer */
    bool     has_pending_challenge;
    uint64_t pending_nonce;
    uint32_t pending_epoch;
    uint32_t challenge_issued_ms;

    /* Established session state */
    uint32_t session_epoch;
    uint32_t last_rx_counter;
    uint64_t replay_bitmap;
    bool     rx_counter_initialized;
    uint32_t auth_time_ms;
    uint32_t last_activity_ms;
} lux_auth_peer_t;

/* ── Auth Manager Context (Zero-Heap, Static Table) ─────────────────── */
typedef struct {
    uint16_t        local_node_id;
    uint32_t        net_hash;
    uint8_t         psk[LUX_AUTH_MAX_PSK_LEN];
    size_t          psk_len;
    bool            psk_set;

    uint32_t        local_epoch;
    uint32_t        tx_counter;
    uint64_t        prng_state;

    uint32_t        challenge_timeout_ms;
    uint32_t        session_timeout_ms;

    lux_auth_peer_t peers[LUX_AUTH_MAX_PEERS];
} lux_auth_ctx_t;

/* ── Cryptographic Primitives (Self-Contained, Zero-Heap) ───────────── */

/** Compute SHA-256 digest of data into 32-byte out_digest. */
void lux_auth_sha256(const uint8_t *data, size_t len, uint8_t out_digest[LUX_AUTH_SHA256_SIZE]);

/** Compute HMAC-SHA256(key, data) into 32-byte out_mac. */
void lux_auth_hmac_sha256(const uint8_t *key, size_t key_len,
                          const uint8_t *data, size_t data_len,
                          uint8_t out_mac[LUX_AUTH_SHA256_SIZE]);

/** Compute 64-bit truncated HMAC-SHA256 tag into out_tag[8]. */
void lux_auth_compute_tag64(const uint8_t *key, size_t key_len,
                            const uint8_t *data, size_t data_len,
                            uint8_t out_tag[LUX_AUTH_TAG_SIZE]);

/** Constant-time byte comparison (returns true if a[0..len-1] == b[0..len-1]). */
bool lux_auth_ct_equal(const uint8_t *a, const uint8_t *b, size_t len);

/* ── Context Lifecycle ──────────────────────────────────────────────── */

/**
 * Initialize an authentication context.
 * @param ctx            Auth context (caller-owned static/stack memory)
 * @param local_node_id  This node's 16-bit ID
 * @param net_hash       32-bit network UUID hash
 * @param psk            Pre-shared key bytes (1..LUX_AUTH_MAX_PSK_LEN)
 * @param psk_len        Length of PSK in bytes
 * @param entropy_seed   Seed for challenge nonce generation (hardware RNG / micros / deterministic test seed)
 */
lux_auth_result_t lux_auth_init(lux_auth_ctx_t *ctx,
                                uint16_t local_node_id,
                                uint32_t net_hash,
                                const uint8_t *psk,
                                size_t psk_len,
                                uint64_t entropy_seed);

/** Configure challenge and session timeouts (0 disables idle session expiry). */
lux_auth_result_t lux_auth_set_timeouts(lux_auth_ctx_t *ctx,
                                        uint32_t challenge_timeout_ms,
                                        uint32_t session_timeout_ms);

/** Advance local epoch (e.g., on reboot or rekey) and invalidate older epochs. */
void lux_auth_set_epoch(lux_auth_ctx_t *ctx, uint32_t epoch);

/* ── Challenge-Response Handshake ───────────────────────────────────── */

/**
 * Generate a fresh challenge for target_peer_id and store pending state.
 */
lux_auth_result_t lux_auth_create_challenge(lux_auth_ctx_t *ctx,
                                            uint16_t target_peer_id,
                                            uint32_t now_ms,
                                            lux_auth_challenge_t *out_challenge);

/**
 * Compute a signed challenge response using our PSK.
 */
lux_auth_result_t lux_auth_respond_challenge(lux_auth_ctx_t *ctx,
                                             const lux_auth_challenge_t *challenge,
                                             lux_auth_response_t *out_response);

/**
 * Verify an incoming challenge response against our pending challenge and PSK.
 * On success, marks responder_id as authenticated and initializes its anti-replay window.
 */
lux_auth_result_t lux_auth_verify_response(lux_auth_ctx_t *ctx,
                                           const lux_auth_response_t *response,
                                           uint32_t now_ms);

/* ── Authenticated Packet Signing & Anti-Replay Verification ────────── */

/**
 * Sign an outgoing payload with our PSK, local_epoch, and next monotonic tx_counter.
 * Outputs the assigned epoch, counter, and 64-bit MAC tag.
 */
lux_auth_result_t lux_auth_sign_packet(lux_auth_ctx_t *ctx,
                                       uint16_t dst_node,
                                       uint16_t symbol_id,
                                       const uint8_t *payload,
                                       size_t payload_len,
                                       uint32_t *out_epoch,
                                       uint32_t *out_counter,
                                       uint8_t out_tag[LUX_AUTH_TAG_SIZE]);

/**
 * Verify an incoming packet's authentication, epoch, anti-replay counter, and MAC tag.
 * Rejects unauthenticated peers, stale epochs, replayed counters, and invalid tags.
 */
lux_auth_result_t lux_auth_verify_packet(lux_auth_ctx_t *ctx,
                                         uint16_t src_node,
                                         uint16_t dst_node,
                                         uint16_t symbol_id,
                                         uint32_t epoch,
                                         uint32_t counter,
                                         const uint8_t *payload,
                                         size_t payload_len,
                                         const uint8_t tag[LUX_AUTH_TAG_SIZE],
                                         uint32_t now_ms);

/* ── Authorization & Session Management ─────────────────────────────── */

/** Returns true iff peer_id has an active, non-expired authenticated session. */
bool lux_auth_is_authenticated(const lux_auth_ctx_t *ctx,
                               uint16_t peer_id,
                               uint32_t now_ms);

/**
 * Explicit authorization check before accepting data or privileged commands
 * (including LUX_SYM_BORDER_LOCK and LUX_SYM_BORDER_UNLOCK).
 *
 * Handshake symbols (AUTH_CHALLENGE, AUTH_RESPONSE, AUTH_ACK, AUTH_REJECT)
 * are allowed prior to authentication. All data frames and control commands
 * (BORDER_LOCK, BORDER_UNLOCK, LUX_CMD_*) require an active authenticated session.
 */
lux_auth_result_t lux_auth_authorize_symbol(const lux_auth_ctx_t *ctx,
                                            uint16_t peer_id,
                                            uint16_t symbol_id,
                                            uint32_t now_ms);

/** Revoke a peer's authenticated session and clear its pending challenge. */
void lux_auth_revoke_peer(lux_auth_ctx_t *ctx, uint16_t peer_id);

/** Expire stale challenges and idle sessions. */
void lux_auth_prune_expired(lux_auth_ctx_t *ctx, uint32_t now_ms);

/** Look up a peer entry (returns nullptr if not present). */
const lux_auth_peer_t* lux_auth_find_peer(const lux_auth_ctx_t *ctx, uint16_t peer_id);

/** Count currently authenticated, non-expired peers. */
uint8_t lux_auth_authenticated_count(const lux_auth_ctx_t *ctx, uint32_t now_ms);

/* ── Wire Serialization (Little-Endian, Alignment-Safe) ─────────────── */

size_t lux_auth_encode_challenge(const lux_auth_challenge_t *challenge,
                                 uint8_t *buf, size_t max_len);
bool   lux_auth_decode_challenge(const uint8_t *buf, size_t len,
                                 lux_auth_challenge_t *out_challenge);

size_t lux_auth_encode_response(const lux_auth_response_t *response,
                                uint8_t *buf, size_t max_len);
bool   lux_auth_decode_response(const uint8_t *buf, size_t len,
                                lux_auth_response_t *out_response);

#ifdef __cplusplus
}
#endif

#endif /* LUX_AUTH_H */
