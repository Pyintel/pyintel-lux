/**
 * Pyintel Lux — Zero-Heap PSK Challenge-Response Authentication & Anti-Replay
 * Implementation: Self-contained SHA-256, HMAC-SHA256, constant-time compare,
 * challenge-response handshake, 64-packet sliding anti-replay window.
 */

#include "auth.h"
#include <string.h>

namespace {

/* ── Endian Helpers (Alignment-Safe) ────────────────────────────────── */
static inline void write_le16(uint8_t *dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

static inline void write_le32(uint8_t *dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

static inline void write_le64(uint8_t *dst, uint64_t v) {
    for (unsigned i = 0; i < 8u; ++i) {
        dst[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
    }
}

static inline uint16_t read_le16(const uint8_t *src) {
    return static_cast<uint16_t>(
        static_cast<uint16_t>(src[0]) |
        (static_cast<uint16_t>(src[1]) << 8));
}

static inline uint32_t read_le32(const uint8_t *src) {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

static inline uint64_t read_le64(const uint8_t *src) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; ++i) {
        v |= (static_cast<uint64_t>(src[i]) << (i * 8u));
    }
    return v;
}

static inline uint32_t read_be32(const uint8_t *src) {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) |
           static_cast<uint32_t>(src[3]);
}

static inline void write_be32(uint8_t *dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

/* ── Self-Contained FIPS 180-4 SHA-256 (Zero-Heap Streaming) ────────── */
struct sha256_state_t {
    uint32_t h[8];
    uint8_t  block[64];
    size_t   block_len;
    uint64_t total_bits;
};

static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static void sha256_init(sha256_state_t *s) {
    s->h[0] = 0x6a09e667u;
    s->h[1] = 0xbb67ae85u;
    s->h[2] = 0x3c6ef372u;
    s->h[3] = 0xa54ff53au;
    s->h[4] = 0x510e527fu;
    s->h[5] = 0x9b05688cu;
    s->h[6] = 0x1f83d9abu;
    s->h[7] = 0x5be0cd19u;
    s->block_len = 0;
    s->total_bits = 0;
}

static void sha256_compress(sha256_state_t *s, const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = read_be32(block + (i * 4));
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = s->h[0];
    uint32_t b = s->h[1];
    uint32_t c = s->h[2];
    uint32_t d = s->h[3];
    uint32_t e = s->h[4];
    uint32_t f = s->h[5];
    uint32_t g = s->h[6];
    uint32_t h = s->h[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

static void sha256_update(sha256_state_t *s, const uint8_t *data, size_t len) {
    if (!data || len == 0) {
        return;
    }
    s->total_bits += static_cast<uint64_t>(len) * 8ULL;

    size_t offset = 0;
    if (s->block_len > 0) {
        size_t need = 64u - s->block_len;
        size_t take = (len < need) ? len : need;
        memcpy(s->block + s->block_len, data, take);
        s->block_len += take;
        offset += take;
        if (s->block_len == 64u) {
            sha256_compress(s, s->block);
            s->block_len = 0;
        }
    }

    while (offset + 64u <= len) {
        sha256_compress(s, data + offset);
        offset += 64u;
    }

    if (offset < len) {
        size_t rem = len - offset;
        memcpy(s->block, data + offset, rem);
        s->block_len = rem;
    }
}

static void sha256_final(sha256_state_t *s, uint8_t out_digest[LUX_AUTH_SHA256_SIZE]) {
    s->block[s->block_len++] = 0x80u;
    if (s->block_len > 56u) {
        memset(s->block + s->block_len, 0, 64u - s->block_len);
        sha256_compress(s, s->block);
        s->block_len = 0;
    }
    memset(s->block + s->block_len, 0, 56u - s->block_len);

    uint64_t bits = s->total_bits;
    for (int i = 0; i < 8; ++i) {
        s->block[56 + i] = static_cast<uint8_t>((bits >> (56 - i * 8)) & 0xFFu);
    }
    sha256_compress(s, s->block);

    for (int i = 0; i < 8; ++i) {
        write_be32(out_digest + (i * 4), s->h[i]);
    }
}

/* ── Streaming HMAC-SHA256 (avoids large stack buffers for arbitrary payloads) */
struct hmac_sha256_state_t {
    sha256_state_t inner;
    uint8_t        opad[64];
};

static void hmac_init(hmac_sha256_state_t *h, const uint8_t *key, size_t key_len) {
    uint8_t key_block[64];
    memset(key_block, 0, sizeof(key_block));

    if (key_len > 64u) {
        lux_auth_sha256(key, key_len, key_block);
    } else if (key_len > 0 && key != nullptr) {
        memcpy(key_block, key, key_len);
    }

    uint8_t ipad[64];
    for (size_t i = 0; i < 64u; ++i) {
        ipad[i] = static_cast<uint8_t>(key_block[i] ^ 0x36u);
        h->opad[i] = static_cast<uint8_t>(key_block[i] ^ 0x5cu);
    }

    sha256_init(&h->inner);
    sha256_update(&h->inner, ipad, sizeof(ipad));
    memset(key_block, 0, sizeof(key_block));
    memset(ipad, 0, sizeof(ipad));
}

static void hmac_update(hmac_sha256_state_t *h, const uint8_t *data, size_t len) {
    sha256_update(&h->inner, data, len);
}

static void hmac_final(hmac_sha256_state_t *h, uint8_t out_mac[LUX_AUTH_SHA256_SIZE]) {
    uint8_t inner_hash[LUX_AUTH_SHA256_SIZE];
    sha256_final(&h->inner, inner_hash);

    sha256_state_t outer;
    sha256_init(&outer);
    sha256_update(&outer, h->opad, sizeof(h->opad));
    sha256_update(&outer, inner_hash, sizeof(inner_hash));
    sha256_final(&outer, out_mac);

    memset(inner_hash, 0, sizeof(inner_hash));
    memset(h->opad, 0, sizeof(h->opad));
}

/* ── SplitMix64 Nonce Generator (Deterministic from Seed + PSK) ─────── */
static uint64_t next_nonce(lux_auth_ctx_t *ctx) {
    ctx->prng_state += 0x9e3779b97f4a7c15ULL;
    uint64_t z = ctx->prng_state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    z = z ^ (z >> 31);
    /* Mix with PSK-derived tag to prevent nonce predictability across networks */
    uint8_t seed_buf[16];
    write_le64(seed_buf, z);
    write_le32(seed_buf + 8, ctx->local_epoch);
    write_le32(seed_buf + 12, ctx->net_hash);
    uint8_t tag[LUX_AUTH_TAG_SIZE];
    lux_auth_compute_tag64(ctx->psk, ctx->psk_len, seed_buf, sizeof(seed_buf), tag);
    return read_le64(tag);
}

/* ── Peer Table Helpers ─────────────────────────────────────────────── */
static lux_auth_peer_t* find_peer_mut(lux_auth_ctx_t *ctx, uint16_t peer_id) {
    for (size_t i = 0; i < LUX_AUTH_MAX_PEERS; ++i) {
        if (ctx->peers[i].in_use && ctx->peers[i].peer_id == peer_id) {
            return &ctx->peers[i];
        }
    }
    return nullptr;
}

static const lux_auth_peer_t* find_peer_const(const lux_auth_ctx_t *ctx, uint16_t peer_id) {
    for (size_t i = 0; i < LUX_AUTH_MAX_PEERS; ++i) {
        if (ctx->peers[i].in_use && ctx->peers[i].peer_id == peer_id) {
            return &ctx->peers[i];
        }
    }
    return nullptr;
}

static bool is_session_expired(const lux_auth_ctx_t *ctx,
                               const lux_auth_peer_t *peer,
                               uint32_t now_ms) {
    if (!peer->authenticated) {
        return true;
    }
    if (ctx->session_timeout_ms == 0u) {
        return false;
    }
    uint32_t elapsed = static_cast<uint32_t>(now_ms - peer->last_activity_ms);
    return elapsed >= ctx->session_timeout_ms;
}

static lux_auth_peer_t* find_or_alloc_peer(lux_auth_ctx_t *ctx, uint16_t peer_id, uint32_t now_ms) {
    lux_auth_peer_t *existing = find_peer_mut(ctx, peer_id);
    if (existing != nullptr) {
        return existing;
    }

    /* Prefer an unused slot */
    for (size_t i = 0; i < LUX_AUTH_MAX_PEERS; ++i) {
        if (!ctx->peers[i].in_use) {
            memset(&ctx->peers[i], 0, sizeof(lux_auth_peer_t));
            ctx->peers[i].in_use = true;
            ctx->peers[i].peer_id = peer_id;
            return &ctx->peers[i];
        }
    }

    /* Reclaim an expired/unauthenticated stale slot if table is full */
    for (size_t i = 0; i < LUX_AUTH_MAX_PEERS; ++i) {
        lux_auth_peer_t *p = &ctx->peers[i];
        bool expired_auth = p->authenticated && is_session_expired(ctx, p, now_ms);
        bool expired_chal = !p->authenticated && p->has_pending_challenge &&
                            (static_cast<uint32_t>(now_ms - p->challenge_issued_ms) >= ctx->challenge_timeout_ms);
        bool idle_unauth = !p->authenticated && !p->has_pending_challenge;
        if (expired_auth || expired_chal || idle_unauth) {
            memset(p, 0, sizeof(lux_auth_peer_t));
            p->in_use = true;
            p->peer_id = peer_id;
            return p;
        }
    }

    return nullptr;
}

/* ── Domain-Separated Tag Builders ──────────────────────────────────── */
static void compute_response_tag(const uint8_t *psk, size_t psk_len,
                                 const lux_auth_response_t *resp,
                                 uint8_t out_tag[LUX_AUTH_TAG_SIZE]) {
    static const uint8_t DOMAIN[13] = {
        'L','U','X','-','A','U','T','H','-','R','E','S','P'
    };
    uint8_t meta[24];
    write_le32(meta + 0,  resp->net_hash);
    write_le16(meta + 4,  resp->challenger_id);
    write_le16(meta + 6,  resp->responder_id);
    write_le32(meta + 8,  resp->epoch);
    write_le64(meta + 12, resp->challenge_nonce);
    write_le32(meta + 20, resp->counter);

    hmac_sha256_state_t h;
    hmac_init(&h, psk, psk_len);
    hmac_update(&h, DOMAIN, sizeof(DOMAIN));
    hmac_update(&h, meta, sizeof(meta));

    uint8_t full_mac[LUX_AUTH_SHA256_SIZE];
    hmac_final(&h, full_mac);
    memcpy(out_tag, full_mac, LUX_AUTH_TAG_SIZE);
    memset(full_mac, 0, sizeof(full_mac));
}

static void compute_packet_tag(const uint8_t *psk, size_t psk_len,
                               uint32_t net_hash,
                               uint16_t src_node,
                               uint16_t dst_node,
                               uint16_t symbol_id,
                               uint32_t epoch,
                               uint32_t counter,
                               const uint8_t *payload,
                               size_t payload_len,
                               uint8_t out_tag[LUX_AUTH_TAG_SIZE]) {
    static const uint8_t DOMAIN[12] = {
        'L','U','X','-','A','U','T','H','-','P','K','T'
    };
    uint8_t meta[22];
    write_le32(meta + 0,  net_hash);
    write_le16(meta + 4,  src_node);
    write_le16(meta + 6,  dst_node);
    write_le16(meta + 8,  symbol_id);
    write_le32(meta + 10, epoch);
    write_le32(meta + 14, counter);
    write_le32(meta + 18, static_cast<uint32_t>(payload_len));

    hmac_sha256_state_t h;
    hmac_init(&h, psk, psk_len);
    hmac_update(&h, DOMAIN, sizeof(DOMAIN));
    hmac_update(&h, meta, sizeof(meta));
    if (payload != nullptr && payload_len > 0u) {
        hmac_update(&h, payload, payload_len);
    }

    uint8_t full_mac[LUX_AUTH_SHA256_SIZE];
    hmac_final(&h, full_mac);
    memcpy(out_tag, full_mac, LUX_AUTH_TAG_SIZE);
    memset(full_mac, 0, sizeof(full_mac));
}

static bool is_handshake_symbol(uint16_t symbol_id) {
    return symbol_id == LUX_SYM_AUTH_CHALLENGE ||
           symbol_id == LUX_SYM_AUTH_RESPONSE ||
           symbol_id == LUX_SYM_AUTH_ACK ||
           symbol_id == LUX_SYM_AUTH_REJECT;
}

static bool is_privileged_control_symbol(uint16_t symbol_id) {
    return symbol_id == LUX_SYM_BORDER_LOCK ||
           symbol_id == LUX_SYM_BORDER_UNLOCK ||
           symbol_id == LUX_CMD_PIN_MODE ||
           symbol_id == LUX_CMD_PIN_WRITE ||
           symbol_id == LUX_CMD_PIN_READ ||
           symbol_id == LUX_CMD_ENTER_FLASH ||
           symbol_id == LUX_CMD_RESET;
}

} /* anonymous namespace */

/* ── Public C API ───────────────────────────────────────────────────── */

extern "C" {

void lux_auth_sha256(const uint8_t *data, size_t len, uint8_t out_digest[LUX_AUTH_SHA256_SIZE]) {
    if (!out_digest) {
        return;
    }
    sha256_state_t s;
    sha256_init(&s);
    sha256_update(&s, data, len);
    sha256_final(&s, out_digest);
}

void lux_auth_hmac_sha256(const uint8_t *key, size_t key_len,
                          const uint8_t *data, size_t data_len,
                          uint8_t out_mac[LUX_AUTH_SHA256_SIZE]) {
    if (!out_mac) {
        return;
    }
    hmac_sha256_state_t h;
    hmac_init(&h, key, key_len);
    hmac_update(&h, data, data_len);
    hmac_final(&h, out_mac);
}

void lux_auth_compute_tag64(const uint8_t *key, size_t key_len,
                            const uint8_t *data, size_t data_len,
                            uint8_t out_tag[LUX_AUTH_TAG_SIZE]) {
    if (!out_tag) {
        return;
    }
    uint8_t full_mac[LUX_AUTH_SHA256_SIZE];
    lux_auth_hmac_sha256(key, key_len, data, data_len, full_mac);
    memcpy(out_tag, full_mac, LUX_AUTH_TAG_SIZE);
    memset(full_mac, 0, sizeof(full_mac));
}

bool lux_auth_ct_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    if (!a || !b) {
        return false;
    }
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0u;
}

lux_auth_result_t lux_auth_init(lux_auth_ctx_t *ctx,
                                uint16_t local_node_id,
                                uint32_t net_hash,
                                const uint8_t *psk,
                                size_t psk_len,
                                uint64_t entropy_seed) {
    if (!ctx || !psk || psk_len == 0u || psk_len > LUX_AUTH_MAX_PSK_LEN) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }
    if (local_node_id == 0u || local_node_id == 0xFFFFu) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }

    memset(ctx, 0, sizeof(lux_auth_ctx_t));
    ctx->local_node_id = local_node_id;
    ctx->net_hash = net_hash;
    memcpy(ctx->psk, psk, psk_len);
    ctx->psk_len = psk_len;
    ctx->psk_set = true;

    ctx->local_epoch = 1u;
    ctx->tx_counter = 0u;
    ctx->prng_state = entropy_seed ^ (static_cast<uint64_t>(local_node_id) << 32) ^ net_hash;
    ctx->challenge_timeout_ms = LUX_AUTH_DEFAULT_CHALLENGE_TIMEOUT_MS;
    ctx->session_timeout_ms = LUX_AUTH_DEFAULT_SESSION_TIMEOUT_MS;

    return LUX_AUTH_OK;
}

lux_auth_result_t lux_auth_set_timeouts(lux_auth_ctx_t *ctx,
                                        uint32_t challenge_timeout_ms,
                                        uint32_t session_timeout_ms) {
    if (!ctx || challenge_timeout_ms == 0u) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }
    ctx->challenge_timeout_ms = challenge_timeout_ms;
    ctx->session_timeout_ms = session_timeout_ms;
    return LUX_AUTH_OK;
}

void lux_auth_set_epoch(lux_auth_ctx_t *ctx, uint32_t epoch) {
    if (!ctx || epoch == 0u) {
        return;
    }
    ctx->local_epoch = epoch;
    ctx->tx_counter = 0u;
}

lux_auth_result_t lux_auth_create_challenge(lux_auth_ctx_t *ctx,
                                            uint16_t target_peer_id,
                                            uint32_t now_ms,
                                            lux_auth_challenge_t *out_challenge) {
    if (!ctx || !out_challenge || target_peer_id == 0u || target_peer_id == 0xFFFFu) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }
    if (!ctx->psk_set) {
        return LUX_AUTH_ERR_NO_PSK;
    }

    lux_auth_peer_t *peer = find_or_alloc_peer(ctx, target_peer_id, now_ms);
    if (!peer) {
        return LUX_AUTH_ERR_TABLE_FULL;
    }

    uint64_t nonce = next_nonce(ctx);
    peer->has_pending_challenge = true;
    peer->pending_nonce = nonce;
    peer->pending_epoch = ctx->local_epoch;
    peer->challenge_issued_ms = now_ms;

    out_challenge->net_hash = ctx->net_hash;
    out_challenge->challenger_id = ctx->local_node_id;
    out_challenge->target_id = target_peer_id;
    out_challenge->epoch = ctx->local_epoch;
    out_challenge->nonce = nonce;

    return LUX_AUTH_OK;
}

lux_auth_result_t lux_auth_respond_challenge(lux_auth_ctx_t *ctx,
                                             const lux_auth_challenge_t *challenge,
                                             lux_auth_response_t *out_response) {
    if (!ctx || !challenge || !out_response) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }
    if (!ctx->psk_set) {
        return LUX_AUTH_ERR_NO_PSK;
    }
    if (challenge->net_hash != ctx->net_hash) {
        return LUX_AUTH_ERR_NET_MISMATCH;
    }
    if (challenge->target_id != ctx->local_node_id && challenge->target_id != 0xFFFFu) {
        return LUX_AUTH_ERR_PEER_MISMATCH;
    }

    ctx->tx_counter += 1u;

    out_response->net_hash = ctx->net_hash;
    out_response->responder_id = ctx->local_node_id;
    out_response->challenger_id = challenge->challenger_id;
    out_response->epoch = ctx->local_epoch;
    out_response->challenge_nonce = challenge->nonce;
    out_response->counter = ctx->tx_counter;

    compute_response_tag(ctx->psk, ctx->psk_len, out_response, out_response->tag);
    return LUX_AUTH_OK;
}

lux_auth_result_t lux_auth_verify_response(lux_auth_ctx_t *ctx,
                                           const lux_auth_response_t *response,
                                           uint32_t now_ms) {
    if (!ctx || !response) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }
    if (!ctx->psk_set) {
        return LUX_AUTH_ERR_NO_PSK;
    }
    if (response->net_hash != ctx->net_hash) {
        return LUX_AUTH_ERR_NET_MISMATCH;
    }
    if (response->challenger_id != ctx->local_node_id) {
        return LUX_AUTH_ERR_PEER_MISMATCH;
    }

    lux_auth_peer_t *peer = find_peer_mut(ctx, response->responder_id);
    if (!peer) {
        return LUX_AUTH_ERR_NONCE_MISMATCH;
    }

    if (!peer->has_pending_challenge) {
        /* Replaying a response after the challenge was already consumed */
        return peer->authenticated ? LUX_AUTH_ERR_REPLAY : LUX_AUTH_ERR_NONCE_MISMATCH;
    }

    uint32_t elapsed = static_cast<uint32_t>(now_ms - peer->challenge_issued_ms);
    if (elapsed >= ctx->challenge_timeout_ms) {
        peer->has_pending_challenge = false;
        peer->pending_nonce = 0u;
        return LUX_AUTH_ERR_EXPIRED_CHALLENGE;
    }

    if (response->challenge_nonce != peer->pending_nonce) {
        return LUX_AUTH_ERR_NONCE_MISMATCH;
    }

    if (peer->authenticated && response->epoch < peer->session_epoch) {
        return LUX_AUTH_ERR_EPOCH_STALE;
    }

    uint8_t expected_tag[LUX_AUTH_TAG_SIZE];
    compute_response_tag(ctx->psk, ctx->psk_len, response, expected_tag);
    bool tag_ok = lux_auth_ct_equal(expected_tag, response->tag, LUX_AUTH_TAG_SIZE);
    memset(expected_tag, 0, sizeof(expected_tag));

    if (!tag_ok) {
        return LUX_AUTH_ERR_INVALID_TAG;
    }

    /* Consume pending challenge so it can never be replayed */
    peer->has_pending_challenge = false;
    peer->pending_nonce = 0u;

    peer->authenticated = true;
    peer->session_epoch = response->epoch;
    peer->last_rx_counter = response->counter;
    peer->replay_bitmap = 1ULL;
    peer->rx_counter_initialized = true;
    peer->auth_time_ms = now_ms;
    peer->last_activity_ms = now_ms;

    return LUX_AUTH_OK;
}

lux_auth_result_t lux_auth_sign_packet(lux_auth_ctx_t *ctx,
                                       uint16_t dst_node,
                                       uint16_t symbol_id,
                                       const uint8_t *payload,
                                       size_t payload_len,
                                       uint32_t *out_epoch,
                                       uint32_t *out_counter,
                                       uint8_t out_tag[LUX_AUTH_TAG_SIZE]) {
    if (!ctx || !out_epoch || !out_counter || !out_tag) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }
    if (!ctx->psk_set) {
        return LUX_AUTH_ERR_NO_PSK;
    }
    if (payload_len > 0u && !payload) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }

    ctx->tx_counter += 1u;
    if (ctx->tx_counter == 0u) {
        /* Monotonic counter wrapped: bump epoch and start at 1 */
        ctx->local_epoch += 1u;
        ctx->tx_counter = 1u;
    }

    *out_epoch = ctx->local_epoch;
    *out_counter = ctx->tx_counter;

    compute_packet_tag(ctx->psk, ctx->psk_len,
                       ctx->net_hash, ctx->local_node_id, dst_node,
                       symbol_id, *out_epoch, *out_counter,
                       payload, payload_len, out_tag);
    return LUX_AUTH_OK;
}

lux_auth_result_t lux_auth_verify_packet(lux_auth_ctx_t *ctx,
                                         uint16_t src_node,
                                         uint16_t dst_node,
                                         uint16_t symbol_id,
                                         uint32_t epoch,
                                         uint32_t counter,
                                         const uint8_t *payload,
                                         size_t payload_len,
                                         const uint8_t tag[LUX_AUTH_TAG_SIZE],
                                         uint32_t now_ms) {
    if (!ctx || !tag) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }
    if (payload_len > 0u && !payload) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }
    if (!ctx->psk_set) {
        return LUX_AUTH_ERR_NO_PSK;
    }

    lux_auth_peer_t *peer = find_peer_mut(ctx, src_node);
    if (!peer || !peer->authenticated) {
        return is_privileged_control_symbol(symbol_id)
                   ? LUX_AUTH_ERR_UNAUTHORIZED_CMD
                   : LUX_AUTH_ERR_UNAUTHENTICATED;
    }

    if (is_session_expired(ctx, peer, now_ms)) {
        peer->authenticated = false;
        return LUX_AUTH_ERR_SESSION_EXPIRED;
    }

    if (epoch < peer->session_epoch) {
        return LUX_AUTH_ERR_EPOCH_STALE;
    }

    /* Read-only anti-replay check BEFORE mutating window */
    if (epoch == peer->session_epoch && peer->rx_counter_initialized) {
        if (counter == peer->last_rx_counter) {
            return LUX_AUTH_ERR_REPLAY;
        }
        if (counter < peer->last_rx_counter) {
            uint32_t diff = peer->last_rx_counter - counter;
            if (diff >= LUX_AUTH_REPLAY_WINDOW_SIZE) {
                return LUX_AUTH_ERR_REPLAY;
            }
            if ((peer->replay_bitmap & (1ULL << diff)) != 0ULL) {
                return LUX_AUTH_ERR_REPLAY;
            }
        }
    }

    /* Verify cryptographic MAC tag BEFORE committing replay state */
    uint8_t expected_tag[LUX_AUTH_TAG_SIZE];
    compute_packet_tag(ctx->psk, ctx->psk_len,
                       ctx->net_hash, src_node, dst_node,
                       symbol_id, epoch, counter,
                       payload, payload_len, expected_tag);
    bool tag_ok = lux_auth_ct_equal(expected_tag, tag, LUX_AUTH_TAG_SIZE);
    memset(expected_tag, 0, sizeof(expected_tag));

    if (!tag_ok) {
        return LUX_AUTH_ERR_INVALID_TAG;
    }

    /* Commit anti-replay window update */
    if (epoch > peer->session_epoch || !peer->rx_counter_initialized) {
        peer->session_epoch = epoch;
        peer->last_rx_counter = counter;
        peer->replay_bitmap = 1ULL;
        peer->rx_counter_initialized = true;
    } else if (counter > peer->last_rx_counter) {
        uint32_t shift = counter - peer->last_rx_counter;
        if (shift >= LUX_AUTH_REPLAY_WINDOW_SIZE) {
            peer->replay_bitmap = 1ULL;
        } else {
            peer->replay_bitmap = (peer->replay_bitmap << shift) | 1ULL;
        }
        peer->last_rx_counter = counter;
    } else {
        uint32_t diff = peer->last_rx_counter - counter;
        peer->replay_bitmap |= (1ULL << diff);
    }

    peer->last_activity_ms = now_ms;
    return LUX_AUTH_OK;
}

bool lux_auth_is_authenticated(const lux_auth_ctx_t *ctx,
                               uint16_t peer_id,
                               uint32_t now_ms) {
    if (!ctx) {
        return false;
    }
    const lux_auth_peer_t *peer = find_peer_const(ctx, peer_id);
    if (!peer || !peer->authenticated) {
        return false;
    }
    return !is_session_expired(ctx, peer, now_ms);
}

lux_auth_result_t lux_auth_authorize_symbol(const lux_auth_ctx_t *ctx,
                                            uint16_t peer_id,
                                            uint16_t symbol_id,
                                            uint32_t now_ms) {
    if (!ctx) {
        return LUX_AUTH_ERR_INVALID_ARG;
    }
    if (is_handshake_symbol(symbol_id)) {
        return LUX_AUTH_OK;
    }
    if (lux_auth_is_authenticated(ctx, peer_id, now_ms)) {
        return LUX_AUTH_OK;
    }
    return is_privileged_control_symbol(symbol_id)
               ? LUX_AUTH_ERR_UNAUTHORIZED_CMD
               : LUX_AUTH_ERR_UNAUTHENTICATED;
}

void lux_auth_revoke_peer(lux_auth_ctx_t *ctx, uint16_t peer_id) {
    if (!ctx) {
        return;
    }
    lux_auth_peer_t *peer = find_peer_mut(ctx, peer_id);
    if (peer) {
        memset(peer, 0, sizeof(lux_auth_peer_t));
    }
}

void lux_auth_prune_expired(lux_auth_ctx_t *ctx, uint32_t now_ms) {
    if (!ctx) {
        return;
    }
    for (size_t i = 0; i < LUX_AUTH_MAX_PEERS; ++i) {
        lux_auth_peer_t *p = &ctx->peers[i];
        if (!p->in_use) {
            continue;
        }
        if (p->has_pending_challenge) {
            uint32_t elapsed = static_cast<uint32_t>(now_ms - p->challenge_issued_ms);
            if (elapsed >= ctx->challenge_timeout_ms) {
                p->has_pending_challenge = false;
                p->pending_nonce = 0u;
            }
        }
        if (p->authenticated && is_session_expired(ctx, p, now_ms)) {
            p->authenticated = false;
        }
        if (!p->authenticated && !p->has_pending_challenge) {
            memset(p, 0, sizeof(lux_auth_peer_t));
        }
    }
}

const lux_auth_peer_t* lux_auth_find_peer(const lux_auth_ctx_t *ctx, uint16_t peer_id) {
    if (!ctx) {
        return nullptr;
    }
    return find_peer_const(ctx, peer_id);
}

uint8_t lux_auth_authenticated_count(const lux_auth_ctx_t *ctx, uint32_t now_ms) {
    if (!ctx) {
        return 0u;
    }
    uint8_t count = 0u;
    for (size_t i = 0; i < LUX_AUTH_MAX_PEERS; ++i) {
        if (ctx->peers[i].in_use &&
            ctx->peers[i].authenticated &&
            !is_session_expired(ctx, &ctx->peers[i], now_ms)) {
            ++count;
        }
    }
    return count;
}

/* ── Wire Serialization ─────────────────────────────────────────────── */

size_t lux_auth_encode_challenge(const lux_auth_challenge_t *challenge,
                                 uint8_t *buf, size_t max_len) {
    if (!challenge || !buf || max_len < LUX_AUTH_CHALLENGE_WIRE_SIZE) {
        return 0u;
    }
    write_le32(buf + 0,  challenge->net_hash);
    write_le16(buf + 4,  challenge->challenger_id);
    write_le16(buf + 6,  challenge->target_id);
    write_le32(buf + 8,  challenge->epoch);
    write_le64(buf + 12, challenge->nonce);
    return LUX_AUTH_CHALLENGE_WIRE_SIZE;
}

bool lux_auth_decode_challenge(const uint8_t *buf, size_t len,
                               lux_auth_challenge_t *out_challenge) {
    if (!buf || !out_challenge || len < LUX_AUTH_CHALLENGE_WIRE_SIZE) {
        return false;
    }
    out_challenge->net_hash      = read_le32(buf + 0);
    out_challenge->challenger_id = read_le16(buf + 4);
    out_challenge->target_id     = read_le16(buf + 6);
    out_challenge->epoch         = read_le32(buf + 8);
    out_challenge->nonce         = read_le64(buf + 12);
    return true;
}

size_t lux_auth_encode_response(const lux_auth_response_t *response,
                                uint8_t *buf, size_t max_len) {
    if (!response || !buf || max_len < LUX_AUTH_RESPONSE_WIRE_SIZE) {
        return 0u;
    }
    write_le32(buf + 0,  response->net_hash);
    write_le16(buf + 4,  response->responder_id);
    write_le16(buf + 6,  response->challenger_id);
    write_le32(buf + 8,  response->epoch);
    write_le64(buf + 12, response->challenge_nonce);
    write_le32(buf + 20, response->counter);
    memcpy(buf + 24, response->tag, LUX_AUTH_TAG_SIZE);
    return LUX_AUTH_RESPONSE_WIRE_SIZE;
}

bool lux_auth_decode_response(const uint8_t *buf, size_t len,
                              lux_auth_response_t *out_response) {
    if (!buf || !out_response || len < LUX_AUTH_RESPONSE_WIRE_SIZE) {
        return false;
    }
    out_response->net_hash        = read_le32(buf + 0);
    out_response->responder_id    = read_le16(buf + 4);
    out_response->challenger_id   = read_le16(buf + 6);
    out_response->epoch           = read_le32(buf + 8);
    out_response->challenge_nonce = read_le64(buf + 12);
    out_response->counter         = read_le32(buf + 20);
    memcpy(out_response->tag, buf + 24, LUX_AUTH_TAG_SIZE);
    return true;
}

} /* extern "C" */
