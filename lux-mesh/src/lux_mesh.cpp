/**
 * Pyintel Lux — Universal Multi-Bearer Mesh & Dynamic Transport Engine Implementation
 *
 * Delegates all full-frame CRC-16 integrity, bounds-checked wire framing,
 * multi-hop deduplication, loop prevention, and TTL decrement to the
 * canonical mesh core in src/lux/mesh.cpp.
 *
 * Contains NO fake/stub transport drivers. Callers register real drivers
 * (hardware or host test mocks) via lux_mesh_register_driver().
 */

#include "../include/lux_mesh.h"
#include <string.h>

/* ── Mesh Engine Initialization ───────────────────────────────────── */
void lux_mesh_init(lux_mesh_engine_t *mesh, const char *network_uuid, uint16_t node_id) {
    if (!mesh) return;
    memset(mesh, 0, sizeof(lux_mesh_engine_t));
    uint32_t net_hash = lux_crc32(network_uuid ? network_uuid : "pyintel-lux-default");
    uint16_t resolved_id = node_id ? node_id : 0x0042;
    lux_mesh_core_init(&mesh->core, net_hash, resolved_id);

    mesh->border_locked = false;
    mesh->auto_heal_enabled = true;
    mesh->auto_heal_timeout_ms = LUX_AUTO_HEAL_TIMEOUT_MS;
    mesh->boot_time_ms = 0;
    mesh->last_peer_discovered_ms = 0;
    mesh->last_peer_packet_ms = 0;
    mesh->auto_seal_deadline_ms = 0;
    mesh->is_initialized = true;
}

/* ── Driver Registration ──────────────────────────────────────────── */
bool lux_mesh_register_driver(lux_mesh_engine_t *mesh, lux_transport_driver_t *driver, void *config) {
    if (!mesh || !driver || mesh->driver_count >= LUX_MESH_MAX_DRIVERS) return false;

    if (driver->init && !driver->init(config)) {
        return false;
    }

    mesh->drivers[mesh->driver_count++] = driver;
    return true;
}

void lux_mesh_set_relay(lux_mesh_engine_t *mesh, bool enable) {
    if (mesh) lux_mesh_core_set_relay(&mesh->core, enable);
}

/* ── Peer Table Management ────────────────────────────────────────── */
static void update_peer(lux_mesh_engine_t *mesh, uint16_t node_id, lux_bearer_id_t bearer,
                        int8_t rssi, uint32_t uptime_ms, uint32_t now) {
    if (node_id == LUX_NODE_INVALID || node_id == mesh->core.node_id) return;

    mesh->last_peer_packet_ms = now;

    for (uint8_t i = 0; i < mesh->peer_count; i++) {
        if (mesh->peers[i].node_id == node_id) {
            mesh->peers[i].capabilities |= (uint8_t)(1U << bearer);
            mesh->peers[i].primary_bearer = bearer;
            mesh->peers[i].rssi = rssi;
            mesh->peers[i].last_seen_ms = now;
            if (uptime_ms > 0) mesh->peers[i].uptime_ms = uptime_ms;
            mesh->peers[i].rx_count++;
            mesh->peers[i].alive = true;
            return;
        }
    }

    if (mesh->peer_count < LUX_MAX_PEERS) {
        lux_peer_node_t *p = &mesh->peers[mesh->peer_count++];
        p->node_id = node_id;
        p->capabilities = (uint8_t)(1U << bearer);
        p->primary_bearer = bearer;
        p->rssi = rssi;
        p->last_seen_ms = now;
        p->uptime_ms = uptime_ms;
        p->rx_count = 1;
        p->tx_count = 0;
        p->alive = true;
        mesh->last_peer_discovered_ms = now;
    }
}

/* ── Frame Assembly and Multi-Bearer Emission ─────────────────────── */
static int emit_frame(lux_mesh_engine_t *mesh, uint16_t dst_node, uint16_t symbol,
                      uint8_t type, const uint8_t *payload, uint8_t len) {
    if (!mesh || !mesh->is_initialized) return -1;
    if (len > LUX_MAX_PAYLOAD_SIZE) return -1;
    if (len > 0 && !payload) return -1;

    uint8_t packet[LUX_MAX_PACKET_SIZE];
    size_t total_len = lux_mesh_pack_frame(
        packet, sizeof(packet),
        mesh->core.net_hash,
        mesh->core.node_id,
        dst_node,
        LUX_DEFAULT_HOP_LIMIT,
        0,
        mesh->core.seq_counter++,
        symbol,
        0,
        type,
        payload,
        len
    );
    if (total_len == 0) return -1;

    int sent_count = 0;
    for (uint8_t i = 0; i < mesh->driver_count; i++) {
        lux_transport_driver_t *drv = mesh->drivers[i];
        if (drv && drv->is_available && drv->is_available()) {
            if (dst_node == LUX_NODE_BROADCAST) {
                if (drv->broadcast && drv->broadcast(packet, total_len) >= 0) {
                    sent_count++;
                }
            } else {
                if (drv->send && drv->send(packet, total_len, dst_node) >= 0) {
                    sent_count++;
                }
            }
        }
    }
    return sent_count;
}

int lux_mesh_broadcast(lux_mesh_engine_t *mesh, uint16_t symbol, uint8_t type,
                       const uint8_t *payload, uint8_t len) {
    return emit_frame(mesh, LUX_NODE_BROADCAST, symbol, type, payload, len);
}

int lux_mesh_send_to(lux_mesh_engine_t *mesh, uint16_t dst_node, uint16_t symbol,
                     uint8_t type, const uint8_t *payload, uint8_t len) {
    return emit_frame(mesh, dst_node, symbol, type, payload, len);
}

/* ── Border Lock & Battery Saver Implementation ──────────────────── */
void lux_mesh_lock_topology(lux_mesh_engine_t *mesh) {
    if (!mesh || mesh->border_locked) return;
    mesh->border_locked = true;

    uint8_t active_mask = 0;
    for (uint8_t p = 0; p < mesh->peer_count; p++) {
        if (mesh->peers[p].alive) {
            active_mask |= mesh->peers[p].capabilities;
        }
    }
    active_mask |= LUX_CAP_SERIAL;

    for (uint8_t i = 0; i < mesh->driver_count; i++) {
        lux_transport_driver_t *drv = mesh->drivers[i];
        if (drv && !(active_mask & (1U << drv->id))) {
            if (drv->deinit) {
                drv->deinit();
            }
        }
    }
}

void lux_mesh_init_border(lux_mesh_engine_t *mesh) {
    if (!mesh) return;
    uint8_t flags = 0x01;
    lux_mesh_broadcast(mesh, LUX_SYM_BORDER_LOCK, LUX_TYPE_U8, &flags, 1);
    lux_mesh_lock_topology(mesh);
}

void lux_mesh_unlock_border(lux_mesh_engine_t *mesh) {
    if (!mesh || !mesh->border_locked) return;
    mesh->border_locked = false;
    mesh->auto_seal_deadline_ms = 0;

    for (uint8_t i = 0; i < mesh->driver_count; i++) {
        lux_transport_driver_t *drv = mesh->drivers[i];
        if (drv && drv->init) {
            drv->init(NULL);
        }
    }

    uint8_t flags = 0x00;
    lux_mesh_broadcast(mesh, LUX_SYM_BORDER_UNLOCK, LUX_TYPE_U8, &flags, 1);
}

bool lux_mesh_is_border_locked(lux_mesh_engine_t *mesh) {
    return mesh ? mesh->border_locked : false;
}

void lux_mesh_knock(lux_mesh_engine_t *mesh) {
    if (!mesh) return;
    for (uint8_t i = 0; i < mesh->driver_count; i++) {
        if (mesh->drivers[i] && mesh->drivers[i]->init) {
            mesh->drivers[i]->init(NULL);
        }
    }
    uint8_t caps = 0xFF;
    lux_mesh_broadcast(mesh, LUX_SYM_BORDER_KNOCK, LUX_TYPE_U8, &caps, 1);
}

void lux_mesh_set_auto_heal(lux_mesh_engine_t *mesh, bool enable, uint32_t timeout_ms) {
    if (!mesh) return;
    mesh->auto_heal_enabled = enable;
    mesh->auto_heal_timeout_ms = timeout_ms ? timeout_ms : LUX_AUTO_HEAL_TIMEOUT_MS;
}

/* ── Callback Registration ────────────────────────────────────────── */
void lux_mesh_on_message(lux_mesh_engine_t *mesh, uint16_t symbol, lux_mesh_rx_callback_t callback) {
    if (!mesh || !callback || mesh->handler_count >= LUX_MESH_MAX_HANDLERS) return;
    mesh->handler_symbols[mesh->handler_count] = symbol;
    mesh->handlers[mesh->handler_count] = callback;
    mesh->handler_count++;
}

void lux_mesh_on_all_messages(lux_mesh_engine_t *mesh, lux_mesh_rx_callback_t callback) {
    if (mesh) mesh->catchall_handler = callback;
}

/* ── Ingestion, Auto-Healing & Rendezvous Polling Engine ──────────── */
void lux_mesh_poll(lux_mesh_engine_t *mesh, uint32_t current_millis) {
    if (!mesh || !mesh->is_initialized) return;

    if (mesh->boot_time_ms == 0) {
        mesh->boot_time_ms = current_millis;
        mesh->last_peer_packet_ms = current_millis;
    }

    /* 1. Auto-Seal Rendezvous Window Check */
    if (mesh->auto_seal_deadline_ms > 0 && current_millis >= mesh->auto_seal_deadline_ms) {
        mesh->auto_seal_deadline_ms = 0;
        lux_mesh_lock_topology(mesh);
    }

    /* 2. Auto-Healing Watchdog Check */
    if (mesh->border_locked && mesh->auto_heal_enabled && mesh->peer_count > 0) {
        if ((uint32_t)(current_millis - mesh->last_peer_packet_ms) > mesh->auto_heal_timeout_ms) {
            lux_mesh_unlock_border(mesh);
            lux_mesh_knock(mesh);
        }
    }

    /* 3. Multi-Driver Ingest Loop via Canonical Core */
    uint8_t rx_buf[LUX_MAX_PACKET_SIZE];

    for (uint8_t i = 0; i < mesh->driver_count; i++) {
        lux_transport_driver_t *drv = mesh->drivers[i];
        if (!drv || !drv->is_available || !drv->is_available() || !drv->receive) continue;

        uint16_t src_node = 0;
        int received_bytes = drv->receive(rx_buf, sizeof(rx_buf), &src_node);
        if (received_bytes <= 0 || (size_t)received_bytes > sizeof(rx_buf)) continue;

        lux_mesh_parsed_frame_t parsed;
        lux_mesh_frame_status_t status = LUX_FRAME_OK;
        uint8_t action = lux_mesh_core_process_rx(
            &mesh->core, rx_buf, (size_t)received_bytes, current_millis, &parsed, &status
        );
        if (action == LUX_INGEST_DROP) continue;

        int8_t rssi = drv->get_rssi ? drv->get_rssi() : 0;
        update_peer(mesh, parsed.env.src_node, drv->id, rssi, 0, current_millis);

        if (action & LUX_INGEST_LOCAL) {
            if (parsed.inner.symbol_id == LUX_SYM_BORDER_LOCK) {
                lux_mesh_lock_topology(mesh);
            } else if (parsed.inner.symbol_id == LUX_SYM_BORDER_UNLOCK) {
                lux_mesh_unlock_border(mesh);
            } else if (parsed.inner.symbol_id == LUX_SYM_BORDER_KNOCK) {
                if (mesh->border_locked) {
                    lux_mesh_unlock_border(mesh);
                    mesh->auto_seal_deadline_ms = current_millis + LUX_KNOCK_WINDOW_MS;
                }
            }

            bool handled = false;
            for (uint8_t h = 0; h < mesh->handler_count; h++) {
                if (mesh->handler_symbols[h] == parsed.inner.symbol_id && mesh->handlers[h]) {
                    mesh->handlers[h](parsed.env.src_node, parsed.inner.symbol_id,
                                      parsed.payload, parsed.payload_len);
                    handled = true;
                }
            }
            if (!handled && mesh->catchall_handler) {
                mesh->catchall_handler(parsed.env.src_node, parsed.inner.symbol_id,
                                       parsed.payload, parsed.payload_len);
            }
        }

        if (action & LUX_INGEST_RELAY) {
            for (uint8_t j = 0; j < mesh->driver_count; j++) {
                if (j != i && mesh->drivers[j] && mesh->drivers[j]->is_available &&
                    mesh->drivers[j]->is_available() && mesh->drivers[j]->broadcast) {
                    mesh->drivers[j]->broadcast(rx_buf, parsed.total_len);
                }
            }
        }
    }
}

void lux_mesh_prune_peers(lux_mesh_engine_t *mesh, uint32_t current_millis) {
    if (!mesh) return;
    for (uint8_t i = 0; i < mesh->peer_count; i++) {
        if ((uint32_t)(current_millis - mesh->peers[i].last_seen_ms) > LUX_PEER_TIMEOUT_MS) {
            mesh->peers[i].alive = false;
        }
    }
}
