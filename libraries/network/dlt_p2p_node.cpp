#include <graphene/network/dlt_p2p_node.hpp>
#include <graphene/network/config.hpp>
#include <graphene/network/exceptions.hpp>

#include <fc/network/resolve.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/io/raw.hpp>
#include <fc/log/log_message.hpp>
#include <fc/thread/thread.hpp>

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <random>
#include <chrono>
#include <thread>
#include <functional>

namespace graphene {
namespace network {

// ── Static constexpr out-of-line definitions (required for C++14 ODR-use) ─
constexpr uint32_t dlt_peer_state::PEER_EXCHANGE_MAX_REQUESTS;
constexpr uint32_t dlt_peer_state::PEER_EXCHANGE_WINDOW_SEC;
constexpr uint32_t dlt_peer_state::PENDING_BATCH_TIMEOUT_SEC;
constexpr uint32_t dlt_peer_state::INITIAL_RECONNECT_BACKOFF_SEC;
constexpr uint32_t dlt_peer_state::MAX_RECONNECT_BACKOFF_SEC;
constexpr size_t dlt_peer_state::SEND_QUEUE_MAX_DEPTH;

constexpr uint32_t dlt_fork_resolution_state::CONFIRMATION_BLOCKS;

constexpr uint32_t dlt_p2p_node::SYNC_STAGNATION_SEC;
constexpr uint32_t dlt_p2p_node::SYNC_STAGNATION_MAX_RETRIES;
constexpr uint32_t dlt_p2p_node::DLT_PRUNE_BATCH_SIZE;
constexpr uint32_t dlt_p2p_node::KNOWN_PEER_STALE_HOURS;
constexpr uint32_t dlt_p2p_node::BAN_DURATION_SEC;
constexpr uint32_t dlt_p2p_node::GAP_FILL_MAX_BLOCKS;
constexpr uint32_t dlt_p2p_node::GAP_FILL_COOLDOWN_SEC;
constexpr uint32_t dlt_p2p_node::GAP_FILL_TIMEOUT_SEC;
constexpr uint32_t dlt_p2p_node::FORWARD_STAGNATION_SEC;
constexpr uint32_t dlt_p2p_node::ISOLATION_RESET_SEC;
constexpr uint32_t dlt_p2p_node::GAP_REJECT_BLACKLIST_SEC;
constexpr uint32_t dlt_p2p_node::BLOCKED_IP_DURATION_SEC;
constexpr uint32_t dlt_p2p_node::WEDGE_BEHIND_THRESHOLD;
constexpr uint32_t dlt_p2p_node::WEDGE_CONFIRM_SEC;
constexpr uint32_t dlt_p2p_node::WEDGE_RELOG_SEC;

// ── Construction / destruction ───────────────────────────────────────

dlt_p2p_node::dlt_p2p_node(const std::string& user_agent)
    : _user_agent(user_agent),
      _node_id(fc::ecc::private_key::generate().get_public_key()) {}

dlt_p2p_node::~dlt_p2p_node() {
    close();
}

// ── Configuration ────────────────────────────────────────────────────

void dlt_p2p_node::set_delegate(dlt_p2p_delegate* del) { _delegate = del; }
uint32_t dlt_p2p_node::slot_scale() const {
    const uint32_t iv = _delegate ? _delegate->block_interval() : CHAIN_BLOCK_INTERVAL;
    return (iv > 0 && iv < CHAIN_BLOCK_INTERVAL) ? CHAIN_BLOCK_INTERVAL / iv : 1;
}
void dlt_p2p_node::set_listen_endpoint(const fc::ip::endpoint& ep, bool wait) {
    _listen_endpoint = ep;
    _wait_if_busy = wait;
}
void dlt_p2p_node::add_seed_node(const fc::ip::endpoint& ep) { _seed_nodes.push_back(ep); }
void dlt_p2p_node::set_max_connections(uint32_t max_conn) { _max_connections = max_conn; }
void dlt_p2p_node::set_thread(fc::thread& t) { _thread = &t; }
void dlt_p2p_node::set_dlt_block_log_max_blocks(uint32_t max_blocks) { _dlt_block_log_max_blocks = max_blocks; }
void dlt_p2p_node::set_peer_max_disconnect_hours(uint32_t hours) { _peer_max_disconnect_hours = hours; }
void dlt_p2p_node::set_mempool_limits(uint32_t max_tx, uint32_t max_bytes, uint32_t max_tx_size, uint32_t max_expiration_hours) {
    _mempool_max_tx = max_tx;
    _mempool_max_bytes = max_bytes;
    _mempool_max_tx_size = max_tx_size;
    _mempool_max_expiration_hours = max_expiration_hours;
}
void dlt_p2p_node::set_peer_exchange_limits(uint32_t max_per_reply, uint32_t max_per_subnet, uint32_t min_uptime_sec) {
    _peer_exchange_max_per_reply = max_per_reply;
    _peer_exchange_max_per_subnet = max_per_subnet;
    _peer_exchange_min_uptime_sec = min_uptime_sec;
}

void dlt_p2p_node::set_stats_log_interval(uint32_t seconds) {
    _stats_log_interval_sec = std::max(seconds, uint32_t(30));  // minimum 30s
}

void dlt_p2p_node::set_isolated_peers(bool isolated) {
    _isolated_peers = isolated;
    if (isolated)
        ilog("DLT P2P: isolated-peers mode enabled — only seed connections allowed");
}

void dlt_p2p_node::set_witness_diag_provider(std::function<std::string()> fn) {
    _witness_diag_provider = std::move(fn);
}

void dlt_p2p_node::set_state_dir(const std::string& dir) { _state_dir = dir; }

void dlt_p2p_node::set_auto_resync_on_wedge(bool enabled) {
    _auto_resync_on_wedge = enabled;
    if (enabled)
        ilog("DLT P2P: auto-resync-on-wedge ENABLED — a confirmed network wedge will "
             "write a force_resync marker and exit for supervised snapshot re-bootstrap");
    else
        ilog("DLT P2P: auto-resync-on-wedge disabled — wedge watchdog will elog only (no auto-exit)");
}

void dlt_p2p_node::block_incoming_ip(uint32_t ip, const std::string& reason, bool lifted_by_peer_reset) {
    // NAT safety: if multiple active peers share this IP (nodes behind the same NAT),
    // blocking the IP would kill all of them.  Only block when a single peer is using
    // this IP — that's the typical single-machine attacker scenario.
    uint32_t peers_with_ip = 0;
    for (const auto& item : _peer_states) {
        const auto& s = item.second;
        if ((uint32_t)s.endpoint.get_address() == ip &&
            (s.lifecycle_state == DLT_PEER_LIFECYCLE_CONNECTING  ||
             s.lifecycle_state == DLT_PEER_LIFECYCLE_HANDSHAKING ||
             s.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING     ||
             s.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE)) {
            ++peers_with_ip;
        }
    }
    if (peers_with_ip > 1) {
        wlog(DLT_LOG_ORANGE "NAT: NOT blocking IP ${ip} (${n} active peers share this IP) — reason was: ${r}" DLT_LOG_RESET,
             ("ip", std::string(fc::ip::address(ip)))("n", peers_with_ip)("r", reason));
        return;  // Don't punish NAT peers for one misbehaving connection
    }
    fc::time_point unblock_at = fc::time_point::now() + fc::seconds(BLOCKED_IP_DURATION_SEC);
    // A block that must run its full time stays that way if a resettable one lands on top of it.
    if (!lifted_by_peer_reset) _reset_lifts_block.erase(ip);
    else if (!is_ip_blocked(ip)) _reset_lifts_block.insert(ip);
    _blocked_ips[ip] = unblock_at;
    wlog(DLT_LOG_ORANGE "Blocking IP ${ip} for ${d}s: ${r}" DLT_LOG_RESET,
         ("ip", std::string(fc::ip::address(ip)))("d", BLOCKED_IP_DURATION_SEC)("r", reason));
}

bool dlt_p2p_node::is_ip_blocked(uint32_t ip) {
    auto it = _blocked_ips.find(ip);
    if (it == _blocked_ips.end()) return false;
    if (fc::time_point::now() >= it->second) {
        _blocked_ips.erase(it);
        _reset_lifts_block.erase(ip);
        return false;
    }
    return true;
}

// ── Lifecycle ────────────────────────────────────────────────────────

void dlt_p2p_node::start() {
    _running = true;
    _node_start_time = fc::time_point::now();

    try {
        if (_listen_endpoint.port() != 0) {
            _tcp_server.listen(_listen_endpoint);
            ilog("DLT P2P listening on ${ep}", ("ep", _listen_endpoint));
        }
    } catch (const fc::exception& e) {
        wlog("DLT P2P failed to listen on ${ep}: ${e}", ("ep", _listen_endpoint)("e", e.to_detail_string()));
    }

    // Add seed nodes to known peers and register for immediate async reconnection.
    // Do NOT connect synchronously — an unreachable seed can block startup
    // for 2+ minutes on TCP SYN timeout, preventing witness block production.
    for (const auto& ep : _seed_nodes) {
        dlt_known_peer kp;
        kp.endpoint = ep;
        kp.node_id = node_id_t();
        kp.last_seen = fc::time_point::now();
        _known_peers.insert(kp);

        // Register as DISCONNECTED with immediate reconnect so periodic_reconnect_check()
        // picks them up on the first cycle (within 5 seconds).
        peer_id pid = _next_peer_id++;
        auto& state = _peer_states[pid];
        state.endpoint = ep;
        state.lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;
        state.disconnected_since = fc::time_point::now();
        state.next_reconnect_attempt = fc::time_point::now();  // immediate
        state.reconnect_backoff_sec = dlt_peer_state::INITIAL_RECONNECT_BACKOFF_SEC;
    }

    // Start accept loop as a fiber on the p2p thread
    if (_thread && _listen_endpoint.port() != 0) {
        _accept_fiber = _thread->async([this]() {
            accept_loop();
        }, "dlt accept_loop");
    }

    // Start periodic task fiber
    if (_thread) {
        _periodic_fiber = _thread->async([this]() {
            // Busy-loop safety net.  A healthy loop errors at most about once
            // per 5s (the usleep above sleeps between attempts).  If errors pile
            // up far faster than that, the usleep is not actually sleeping —
            // the signature of a poisoned per-thread exception state (a yield
            // from inside a catch, p97): the fiber spins forever and the node
            // stops processing blocks.  No in-process recovery is possible, so
            // exit and let runit restart vizd.
            constexpr uint32_t SPIN_ERROR_LIMIT = 1000;
            constexpr int64_t  SPIN_WINDOW_US   = 10 * 1000000LL; // 10s

            uint32_t consecutive_errors = 0;
            fc::time_point last_error_log;
            fc::time_point streak_start;

            auto note_error = [&](const std::string& what) {
                consecutive_errors++;
                auto now = fc::time_point::now();
                if (consecutive_errors == 1) streak_start = now;
                if (consecutive_errors == 1 || (now - last_error_log).count() > 60 * 1000000LL) {
                    elog("Error in DLT P2P periodic task (#${n}): ${e}",
                         ("n", consecutive_errors)("e", what));
                    last_error_log = now;
                }
                if (consecutive_errors >= SPIN_ERROR_LIMIT &&
                    (now - streak_start).count() < SPIN_WINDOW_US) {
                    std::cerr << "FATAL: DLT P2P periodic task busy-looping ("
                              << consecutive_errors << " errors in "
                              << ((now - streak_start).count() / 1000)
                              << "ms) — poisoned fiber exception state. "
                              << "Exiting so runit restarts vizd." << std::endl;
                    std::cerr.flush();
                    std::_Exit(1);
                }
            };

            while (_running) {
                try {
                    fc::usleep(fc::seconds(5));
                    if (!_running) break;
                    periodic_task();
                    publish_connection_count();   // catches transitions made off the read loops
                    consecutive_errors = 0;
                } catch (const fc::exception& e) {
                    note_error(e.to_detail_string());
                } catch (const std::exception& e) {
                    note_error(std::string(e.what()));
                }
            }
        }, "dlt periodic_task");
    }

    ilog("DLT P2P node started, connecting to ${n} seed nodes", ("n", _seed_nodes.size()));
}

void dlt_p2p_node::close() {
    _running = false;

    // Cancel the accept loop fiber
    try {
        if (_accept_fiber.valid()) _accept_fiber.cancel_and_wait(__FUNCTION__);
    } catch (...) {}

    // Cancel the periodic task fiber
    try {
        if (_periodic_fiber.valid()) _periodic_fiber.cancel_and_wait(__FUNCTION__);
    } catch (...) {}

    // Cancel all read fibers
    for (auto& _fib_item : _read_fibers) {
            auto& fiber = _fib_item.second;
        try { if (fiber.valid()) fiber.cancel_and_wait(__FUNCTION__); } catch (...) {}
    }
    _read_fibers.clear();

    try {
        _tcp_server.close();
    } catch (...) {}

    for (auto& _conn_item : _connections) {
            auto& conn = _conn_item.second;
        try { if (conn) conn->close(); } catch (...) {}
    }
    _connections.clear();
    // The status senders may be blocked in writesome. Close their sockets first,
    // then wait before destroying the state they reference.
    for (auto& item : _status_send_fibers) {
        try { if (item.second.valid()) item.second.cancel_and_wait(__FUNCTION__); } catch (...) {}
    }
    _status_send_fibers.clear();
    _status_sends_inflight.clear();
    _peer_states.clear();
    _peer_sending.clear();
    ilog("DLT P2P node closed");
}

// ── Connection management ────────────────────────────────────────────

// ── Backward-compatible hello deserializer ───────────────────────────────────
// FC_REFLECT-based deserialization (msg.as<dlt_hello_message>()) expects ALL
// fields to be present in the byte stream.  Old nodes (protocol_version=1,
// 62-byte payload) do NOT include the node_id field (added in v2, 33 bytes).
// Calling msg.as<>() on such a message throws out_of_range_exception ("over by 1"
// — the first byte of the missing node_id cannot be read).
//
// This helper deserializes field-by-field and treats node_id as OPTIONAL:
// it is read only when the stream still has >= sizeof(node_id_t) bytes left.
// Unknown trailing bytes (future fields) are silently ignored.
static dlt_hello_message unpack_hello_compat(const message& msg) {
    FC_ASSERT(msg.msg_type == dlt_hello_message_type);
    dlt_hello_message hello;
    if (msg.data.empty()) return hello;
    fc::datastream<const char*> ds(msg.data.data(), msg.data.size());
    fc::raw::unpack(ds, hello.protocol_version);
    fc::raw::unpack(ds, hello.head_block_id);
    fc::raw::unpack(ds, hello.head_block_num);
    fc::raw::unpack(ds, hello.lib_block_id);
    fc::raw::unpack(ds, hello.lib_block_num);
    fc::raw::unpack(ds, hello.dlt_earliest_block);
    fc::raw::unpack(ds, hello.dlt_latest_block);
    fc::raw::unpack(ds, hello.emergency_active);
    fc::raw::unpack(ds, hello.has_emergency_key);
    fc::raw::unpack(ds, hello.fork_status);
    fc::raw::unpack(ds, hello.node_status);
    // node_id (sizeof = 33 bytes for compressed secp256k1 key) is optional:
    //   - absent   → old protocol (v1 peer, 62-byte hello) — treat as zero_id
    //   - present  → new protocol (v2+ peer, 95-byte hello) — use for NAT dedup
    if (ds.remaining() >= sizeof(node_id_t)) {
        fc::raw::unpack(ds, hello.node_id);
    }
    // capabilities (uint32) follows node_id; absent on peers that predate it.
    if (ds.remaining() >= sizeof(uint32_t)) {
        fc::raw::unpack(ds, hello.capabilities);
    }
    // Any remaining bytes are future protocol fields — ignored for forward compat.
    return hello;
}

// ── Per-node-id dedup: find any existing active connection to the same node ─
// We identify nodes by the node_id they advertise in their hello message.
// This correctly handles multiple nodes behind the same NAT (same IP, different
// ports) — each node has a unique keypair, so only true duplicates are rejected.
// Returns INVALID_PEER_ID for zero node_id (old peer that didn't send one).
dlt_p2p_node::peer_id dlt_p2p_node::find_active_peer_by_node_id(const node_id_t& nid,
                                                                peer_id exclude) const {
    static const node_id_t zero_id;
    if (nid == zero_id) return INVALID_PEER_ID;
    for (const auto& item : _peer_states) {
        if (item.first == exclude) continue;
        const auto& state = item.second;
        if (state.node_id == nid &&
            (state.lifecycle_state == DLT_PEER_LIFECYCLE_CONNECTING ||
             state.lifecycle_state == DLT_PEER_LIFECYCLE_HANDSHAKING ||
             state.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING ||
             state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE)) {
            return item.first;
        }
    }
    return INVALID_PEER_ID;
}

void dlt_p2p_node::connect_to_peer(const fc::ip::endpoint& ep) {
    if (_connections.size() >= _max_connections) return;

    // Check for existing entry — reuse DISCONNECTED, skip if active/handshaking
    peer_id pid = 0;
    bool found_existing = false;
    for (auto& item : _peer_states) {
        auto& state = item.second;
        if (state.endpoint == ep) {
            if (state.lifecycle_state != DLT_PEER_LIFECYCLE_DISCONNECTED
                && state.lifecycle_state != DLT_PEER_LIFECYCLE_BANNED) {
                return;  // already connected or connecting
            }
            // Reuse existing DISCONNECTED entry instead of creating a duplicate
            pid = item.first;
            found_existing = true;
            break;
        }
    }

    // Per-IP dedup: skip if we already have an active connection to this IP.
    // This prevents cross-direction duplication (outbound + inbound to same node)
    // which causes broadcast amplification.
    // EXCEPTION: Allow reconnect if the target peer itself is DISCONNECTED,
    // even if another connection to the same IP exists (different port).
   /* if (!found_existing) {
        fc::ip::address target_ip = ep.get_address();
        peer_id existing_ip_conn = find_active_peer_by_ip(target_ip);
        if (existing_ip_conn != INVALID_PEER_ID) {
            dlog(DLT_LOG_DGRAY "Skipping connect to ${ep} (already connected to this IP as peer ${pid})" DLT_LOG_RESET,
                 ("ep", ep)("pid", existing_ip_conn));
            return;
        }
    }*/
   // NOTE: We no longer skip outbound connections based on IP address alone.
    // Multiple nodes behind the same NAT share the same public IP but have
    // different P2P ports and unique node_ids.  Deduplication happens post-hello
    // in on_dlt_hello() where we compare node_id values.

    if (!found_existing) {
        pid = _next_peer_id++;
    }

    // Preserve only cross-session data (backoff, node_id, endpoint)
    // and reset all per-session fields that are stale from the old connection.
    // Without this, exchange_enabled=true leaks into the new session,
    // peer_head_num is stale, spam_strikes are unfair, etc.
    auto& state = _peer_states[pid];
    uint32_t saved_backoff = state.reconnect_backoff_sec;
    fc::microseconds saved_duration = state.last_connection_duration;
    node_id_t saved_node_id = state.node_id;

    state = dlt_peer_state();           // zero-init everything
    state.endpoint = ep;
    state.reconnect_backoff_sec = saved_backoff;
    state.last_connection_duration = saved_duration;
    state.node_id = saved_node_id;
    state.lifecycle_state = DLT_PEER_LIFECYCLE_CONNECTING;
    state.state_entered_time = fc::time_point::now();
    const uint64_t attempt = ++_connect_attempt_seq;
    state.connect_attempt = attempt;

    // Run the TCP connect asynchronously in a fiber so an unreachable
    // seed node doesn't block the periodic task or startup.
    if (_thread) {
        _thread->async([this, pid, ep, attempt]() {
            // connect_to yields for as long as the dial takes. Meanwhile the entry may be
            // erased, or time out of CONNECTING (5 s) and be reused under the same pid by a
            // later attempt: only the attempt that is still current may touch it.
            auto current_state = [this, pid, attempt]() -> dlt_peer_state* {
                auto it = _peer_states.find(pid);
                if (it == _peer_states.end() || it->second.connect_attempt != attempt
                    || it->second.lifecycle_state != DLT_PEER_LIFECYCLE_CONNECTING) return nullptr;
                return &it->second;
            };

            // Once the socket is registered the entry is HANDSHAKING, and the attempt owns it
            // while it is still the current attempt and _connections holds this socket: a
            // disconnect takes the socket out, a later attempt replaces both.
            auto sock = std::make_shared<fc::tcp_socket>();
            bool registered = false;
            auto owns_socket = [this, pid, attempt, &sock]() -> dlt_peer_state* {
                auto it = _peer_states.find(pid);
                auto conn = _connections.find(pid);
                if (it == _peer_states.end() || it->second.connect_attempt != attempt
                    || conn == _connections.end() || conn->second != sock) return nullptr;
                return &it->second;
            };

            try {
                sock->connect_to(ep);
                auto* current = current_state();
                if (!current) {
                    dlog(DLT_LOG_DGRAY "Connect to ${ep} finished after its attempt was superseded; dropped" DLT_LOG_RESET,
                         ("ep", ep));
                    sock->close();
                    return;
                }
                auto& state = *current;
                _connections[pid] = sock;
                registered = true;

                state.lifecycle_state = DLT_PEER_LIFECYCLE_HANDSHAKING;
                state.state_entered_time = fc::time_point::now();
                state.connected_since = fc::time_point::now();

                // Send hello
                send_message(pid, message(build_hello_message()));
                // The send yields. A failed send has already disconnected the peer, and the
                // entry may belong to a later attempt by now: start_read_loop() looks the
                // socket up by peer id, so it must still be ours.
                if (!owns_socket()) {
                    dlog(DLT_LOG_DGRAY "Connect to ${ep} lost its entry while sending hello; no read loop" DLT_LOG_RESET,
                         ("ep", ep));
                    return;
                }
                dlog(DLT_LOG_GREEN "Connected to peer ${ep}, sent DLT hello" DLT_LOG_RESET, ("ep", ep));

                // Start read loop as a fiber on the p2p thread
                start_read_loop(pid);

            } catch (const fc::exception& e) {
                // Connection refused / timeout are expected transient conditions — debug level.
                // Only warn on unexpected errors.
                // Note: e.what() returns "0 exception: unspecified" for ASIO errors;
                // the actual error text (e.g. "Connection refused") is in to_detail_string().
                std::string detail = e.to_detail_string();
                bool is_expected = (detail.find("Connection refused") != std::string::npos)
                               || (detail.find("connection refused") != std::string::npos)
                               || (detail.find("actively refused") != std::string::npos)       // Windows WSA 10061
                               || (detail.find("Connection timed out") != std::string::npos)
                               || (detail.find("timed out") != std::string::npos)
                               || (detail.find("Host unreachable") != std::string::npos)
                               || (detail.find("host unreachable") != std::string::npos)       // Windows WSA 10065
                               || (detail.find("No route to host") != std::string::npos)
                               || (detail.find("network is unreachable") != std::string::npos) // Windows WSA 10051
                               || (detail.find("End of file") != std::string::npos)
                               || (detail.find("end of file") != std::string::npos)
                               || (detail.find("Operation aborted") != std::string::npos)
                               || (detail.find("operation aborted") != std::string::npos);     // Windows WSA 10004
                if (is_expected)
                    dlog(DLT_LOG_DGRAY "Connect to ${ep} failed: ${w}" DLT_LOG_RESET, ("ep", ep)("w", e.what()));
                else
                    wlog("Failed to connect to ${ep}: ${e}", ("ep", ep)("e", e.to_detail_string()));
                // Before the socket is registered the attempt is checked by CONNECTING; after
                // (the hello failed) by the socket, which is then taken out again. No read
                // fiber exists yet, so this does not yield inside the catch.
                auto* current = registered ? owns_socket() : current_state();
                if (!current) return;   // a later attempt owns the entry now
                if (registered) {
                    try { sock->close(); } catch (...) {}
                    _connections.erase(pid);
                }
                auto& state = *current;
                state.lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;
                state.disconnected_since = fc::time_point::now();
                state.next_reconnect_attempt = fc::time_point::now() + fc::seconds(30);
            }
        }, "dlt connect_to_peer");
    }
}

void dlt_p2p_node::handle_disconnect(peer_id peer, const std::string& reason, bool skip_backoff_increase) {
    // cancel_and_wait below yields the current fiber.  During that yield,
    // drain_send_queue may resume from a canceled writesome() and call
    // handle_disconnect again for the same peer.  Without this guard the
    // reentrant call erases the peer from _peer_states, leaving the first
    // call's iterator and state reference dangling → UB → silent crash.
    if (!_disconnect_in_progress.insert(peer).second)
        return;
    struct Guard {
        std::set<peer_id>& s; peer_id p;
        ~Guard() { s.erase(p); }
    } _guard{_disconnect_in_progress, peer};

    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;

    auto& state = it->second;

    // Calculate connection duration for backoff reset
    if (state.connected_since != fc::time_point()) {
        state.last_connection_duration = fc::time_point::now() - state.connected_since;
        // Reset backoff if connection was stable > 5 min
        if (state.last_connection_duration.count() > 300000000) { // 5 min in microseconds
            state.reconnect_backoff_sec = dlt_peer_state::INITIAL_RECONNECT_BACKOFF_SEC;
        }
    }

    // Close the socket FIRST — this immediately unblocks any pending readsome/writesome
    // in the read fiber and drain_send_queue fiber, causing them to throw and exit.
    // drain_send_queue holds sock by owning shared_ptr copy, so erasing _connections
    // here does not leave it with a dangling reference.
    // If we closed AFTER cancel_and_wait, the fiber would be stuck waiting for network
    // I/O that can never arrive on a dead peer — causing a multi-second hang per peer,
    // and a full deadlock when N peers disconnect simultaneously (p82: silent reboot).
    auto conn_it = _connections.find(peer);
    if (conn_it != _connections.end()) {
        try { if (conn_it->second) conn_it->second->close(); } catch (...) {}
        _connections.erase(conn_it);
    }

    // Cancel read fiber — cancel_and_wait yields, but the fiber exits immediately
    // because its socket I/O is already unblocked by the close() above.
    // The reentrancy guard above ensures that reentrant handle_disconnect calls
    // return immediately without touching _peer_states, so state/it remain valid.
    auto fiber_it = _read_fibers.find(peer);
    if (fiber_it != _read_fibers.end()) {
        try { if (fiber_it->second.valid()) fiber_it->second.cancel_and_wait(__FUNCTION__); } catch (...) {}
        _read_fibers.erase(fiber_it);
    }

    // Clear send guard and drain any queued messages
    _peer_sending.erase(peer);
    state.send_queue.clear();

    // Incoming peers (from accept_loop) have ephemeral random ports —
    // there is no P2P server to reconnect to. Remove them immediately
    // instead of putting them in the DISCONNECTED reconnection cycle.
    if (state.is_incoming) {
        wlog(DLT_LOG_DGRAY "Incoming peer ${ep} disconnected: ${reason} (removed, no reconnect)" DLT_LOG_RESET,
             ("ep", state.endpoint)("reason", reason));
        _peer_states.erase(it);
        refresh_peer_lib_cache();  // a removed peer's LIB must stop counting
        publish_connection_count();
        return;
    }

    state.lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;
    state.disconnected_since = fc::time_point::now();
    state.expected_next_block = 0;
    refresh_peer_lib_cache();      // a disconnected peer's LIB must stop counting
    publish_connection_count();

    // Double backoff, cap at max (skip for non-DLT peers sending garbage)
    if (!skip_backoff_increase) {
        state.reconnect_backoff_sec = std::min(state.reconnect_backoff_sec * 2,
                                                dlt_peer_state::MAX_RECONNECT_BACKOFF_SEC);
    }

    // Add jitter (±25%)
    uint32_t jitter_range = state.reconnect_backoff_sec / 2;
    thread_local std::mt19937 rng(std::hash<std::thread::id>{}(std::this_thread::get_id()) ^ uint32_t(fc::time_point::now().sec_since_epoch()));
    uint32_t jitter = (jitter_range > 0) ? (rng() % jitter_range) - (jitter_range / 2) : 0;
    state.next_reconnect_attempt = fc::time_point::now() + fc::seconds(state.reconnect_backoff_sec + jitter);

    wlog(DLT_LOG_DGRAY "Disconnected from peer ${ep}: ${reason} (backoff=${b}s)" DLT_LOG_RESET,
         ("ep", state.endpoint)("reason", reason)("b", state.reconnect_backoff_sec));
}

void dlt_p2p_node::periodic_reconnect_check() {
    auto now = fc::time_point::now();
    auto expire_threshold = now - fc::hours(_peer_max_disconnect_hours);

    for (auto it = _known_peers.begin(); it != _known_peers.end(); ) {
        auto state_it = std::find_if(_peer_states.begin(), _peer_states.end(),
            [&it](const auto& p) { return p.second.endpoint == it->endpoint; });

        if (state_it != _peer_states.end() &&
            state_it->second.lifecycle_state == DLT_PEER_LIFECYCLE_DISCONNECTED) {
            auto& state = state_it->second;

            // Permanently remove after max disconnect hours
            if (state.disconnected_since < expire_threshold) {
                wlog("Removing peer ${ep} after ${h}h of non-response",
                     ("ep", it->endpoint)("h", _peer_max_disconnect_hours));
                _peer_states.erase(state_it);
                it = _known_peers.erase(it);
                continue;
            }

            // Attempt reconnection if backoff elapsed
            if (now >= state.next_reconnect_attempt && _connections.size() < _max_connections) {
                dlog(DLT_LOG_DGRAY "Reconnecting to peer ${ep} (backoff=${b}s)" DLT_LOG_RESET,
                     ("ep", it->endpoint)("b", state.reconnect_backoff_sec));
                connect_to_peer(it->endpoint);
            }
        }
        ++it;
    }

    // Also check directly-tracked peer states
    for (auto it = _peer_states.begin(); it != _peer_states.end(); ) {
        if (it->second.lifecycle_state == DLT_PEER_LIFECYCLE_DISCONNECTED) {
            if (it->second.disconnected_since < expire_threshold) {
                // Remove from known peers too (keyed on endpoint only)
                dlt_known_peer kp;
                kp.endpoint = it->second.endpoint;
                _known_peers.erase(kp);
                it = _peer_states.erase(it);
                continue;
            }
        }
        ++it;
    }

    // Hard cap: if _peer_states is too large, evict oldest DISCONNECTED entries.
    // This is a safety net against any edge case that causes accumulation.
    static constexpr uint32_t MAX_PEER_STATES = 200;
    if (_peer_states.size() > MAX_PEER_STATES) {
        uint32_t excess = static_cast<uint32_t>(_peer_states.size()) - MAX_PEER_STATES;
        uint32_t removed = 0;
        // Collect DISCONNECTED peers sorted by disconnect time (oldest first)
        std::vector<std::pair<fc::time_point, peer_id>> disc_peers;
        for (const auto& item : _peer_states) {
            if (item.second.lifecycle_state == DLT_PEER_LIFECYCLE_DISCONNECTED) {
                disc_peers.emplace_back(item.second.disconnected_since, item.first);
            }
        }
        std::sort(disc_peers.begin(), disc_peers.end());
        for (uint32_t i = 0; i < std::min(excess, static_cast<uint32_t>(disc_peers.size())) && removed < excess; ++i) {
            wlog("Evicting stale peer ${ep} (peer_states cap exceeded, ${n} entries)",
                 ("ep", _peer_states[disc_peers[i].second].endpoint)
                 ("n", _peer_states.size()));
            _peer_states.erase(disc_peers[i].second);
            removed++;
        }
    }
}

void dlt_p2p_node::periodic_lifecycle_timeout_check() {
    // P40 fix: collect timed-out peers first to avoid iterator invalidation
    // when handle_disconnect erases incoming peers from _peer_states.
    std::vector<peer_id> timed_out;
    for (const auto& _peer_item : _peer_states) {
        if (_peer_item.second.has_lifecycle_timeout()) {
            dlog(DLT_LOG_DGRAY "Peer ${ep} timed out in state ${s}" DLT_LOG_RESET,
                 ("ep", _peer_item.second.endpoint)("s", (int)_peer_item.second.lifecycle_state));
            timed_out.push_back(_peer_item.first);
        }
    }
    for (auto id : timed_out) {
        handle_disconnect(id, "lifecycle timeout");
    }
}

// ── Message send/receive ─────────────────────────────────────────────

namespace {
// Read the msg_type field out of an already-serialized wire frame.
// Frame layout matches message_header: [uint32 size][uint32 msg_type][payload].
inline uint32_t frame_msg_type(const std::vector<char>& frame) {
    uint32_t t = 0;
    if (frame.size() >= sizeof(message_header))
        std::memcpy(&t, frame.data() + sizeof(uint32_t), sizeof(uint32_t));
    return t;
}

// Messages safe to drop (rather than disconnect) when the send queue is full.
// fork_status carries only the latest head/lib/fork snapshot, so a missed one
// is superseded by the next; transactions are gossiped redundantly by peers.
// Blocks and request/reply messages are NOT droppable — losing them would
// stall a peer's sync or leave a request unanswered.
inline bool is_droppable_when_full(uint32_t msg_type) {
    return msg_type == dlt_fork_status_message_type
        || msg_type == dlt_transaction_message_type
        || msg_type == dlt_block_vote_message_type    // superseded by the QC / next round
        || msg_type == dlt_timeout_vote_message_type  // superseded by the TC / next round
        || msg_type == dlt_timeout_vote_v2_message_type;
}
} // anonymous namespace

void dlt_p2p_node::send_message(peer_id peer, const message& msg) {
    auto it = _connections.find(peer);
    if (it == _connections.end() || !it->second) return;

    // Serialize the complete wire frame into a single contiguous buffer.
    // Wire format: [8-byte header (size + msg_type)][payload bytes]
    // Do NOT use fc::raw::pack(msg) which adds a varint length prefix.
    static constexpr size_t HDR_SIZE = sizeof(message_header); // 8 bytes
    const size_t total = HDR_SIZE + msg.data.size();
    std::vector<char> buf(total);
    {
        message_header hdr;
        hdr.size     = static_cast<uint32_t>(msg.data.size());
        hdr.msg_type = msg.msg_type;
        std::memcpy(buf.data(), &hdr, HDR_SIZE);
        if (!msg.data.empty()) {
            std::memcpy(buf.data() + HDR_SIZE, msg.data.data(), msg.data.size());
        }
    }

    // Per-peer send serialization: if a fiber is already writing to this
    // peer's socket (_peer_sending is set), enqueue the buffer instead.
    // The active writer will drain the queue after finishing its write.
    if (_peer_sending.count(peer)) {
        auto state_it = _peer_states.find(peer);
        if (state_it != _peer_states.end()) {
            auto& state = state_it->second;

            // (A) Coalesce superseded status snapshots: a fork_status frame
            // only carries the latest head/lib/fork state, so a queued one is
            // obsolete the moment a newer is produced.  Replace the pending
            // frame of the same type in place instead of growing the queue —
            // this is the main source of queue bloat during a catch-up burst.
            if (msg.msg_type == dlt_fork_status_message_type) {
                for (auto& frame : state.send_queue) {
                    if (frame_msg_type(frame) == dlt_fork_status_message_type) {
                        frame = std::move(buf);
                        return;
                    }
                }
            }

            if (state.send_queue.size() < dlt_peer_state::SEND_QUEUE_MAX_DEPTH) {
                state.send_queue.push_back(std::move(buf));
                ++state.send_queue_total;
            } else if (is_droppable_when_full(msg.msg_type)) {
                // (B) Queue full but this message is recoverable (status snapshot
                // or gossiped transaction).  Drop it and keep the peer instead of
                // tearing down a healthy connection over a transient local stall.
                // Drops surface in the periodic status line (qd=) for visibility.
                ++state.send_queue_dropped;
                return;
            } else {
                // Queue at max depth with a message we cannot safely drop
                // (block / request reply) — the peer genuinely can't keep up.
                // Skip if disconnect is already in progress: handle_disconnect yields
                // at cancel_and_wait, allowing other fibers to call send_message for
                // the same peer, which would re-enter this branch and spam the log.
                if (_disconnect_in_progress.count(peer)) return;
                // Capture info before handle_disconnect potentially erases the state.
                std::string ep = std::string(state.endpoint);
                uint32_t dropped = state.send_queue_dropped;
                wlog("Send queue full (depth=${d}, previously dropped=${n}, msg_type=${t}), "
                     "disconnecting slow peer ${ep}",
                     ("d", dlt_peer_state::SEND_QUEUE_MAX_DEPTH)("n", dropped)
                     ("t", msg.msg_type)("ep", ep));
                handle_disconnect(peer, "send queue full");
            }
        }
        return;
    }

    // No send in progress — claim the peer and start draining.
    _peer_sending.insert(peer);
    drain_send_queue(peer, std::move(buf));
}

void dlt_p2p_node::drain_send_queue(peer_id peer, std::vector<char> buf) {
    auto conn_it = _connections.find(peer);
    if (conn_it == _connections.end() || !conn_it->second) {
        _peer_sending.erase(peer);
        return;
    }
    auto sock = conn_it->second; // owning copy — handle_disconnect may erase _connections while we yield in writesome

    // Cache endpoint before entering the try block — handle_disconnect may
    // remove the peer from _peer_states before the catch block runs, making
    // the endpoint lookup fail and falling back to the numeric peer id.
    std::string peer_ep;
    {
        auto ep_it = _peer_states.find(peer);
        peer_ep = (ep_it != _peer_states.end()) ? std::string(ep_it->second.endpoint) : std::to_string(peer);
    }

    bool send_failed = false;
    try {
        while (true) {
            // Write the current buffer to the socket in a loop —
            // writesome() may return after writing only a subset of
            // the requested bytes (partial write).
            const char* ptr = buf.data();
            size_t remaining = buf.size();
            while (remaining > 0) {
                size_t written = sock->writesome(ptr, remaining);
                if (written == 0) {
                    FC_THROW_EXCEPTION(fc::exception,
                        "writesome returned 0 bytes — peer connection stalled");
                }
                ptr       += written;
                remaining -= written;
            }

            // Check for queued messages
            auto state_it = _peer_states.find(peer);
            if (state_it == _peer_states.end() || state_it->second.send_queue.empty()) {
                break; // nothing more to send
            }
            buf = std::move(state_it->second.send_queue.front());
            state_it->second.send_queue.pop_front();
        }
    } catch (const fc::exception& e) {
        wlog("Failed to send to peer ${ep}: ${e}", ("ep", peer_ep)("e", e.to_detail_string()));
        send_failed = true;
    }
    _peer_sending.erase(peer);

    // handle_disconnect() yields (cancel_and_wait on the read fiber).  It MUST
    // run here, after the catch has fully unwound — never from inside the catch.
    // FC fibers share one OS thread, and the C++ runtime's current-exception
    // state is per-thread, not per-fiber: yielding while std::current_exception()
    // is set leaves that state permanently non-null, after which every
    // fc::usleep/yield on this thread trips the yield_until assert and the
    // periodic fiber busy-loops forever (p97 dead loop).
    if (send_failed) {
        handle_disconnect(peer, "send failed");
    }
}

void dlt_p2p_node::send_to_all_our_fork_peers(const message& msg, peer_id exclude, const block_id_type& block_id) {
    // Per-IP dedup: send to each unique IP only once, even if multiple
    // peer entries exist for the same IP (belt-and-suspenders safety net).
     // Dedup by node_id: send to each unique node only once, even if multiple
    // peer entries exist for the same node (e.g. duplicate connections still
    // being cleaned up).  We do NOT dedup by IP address — multiple distinct
    // nodes can share the same NAT IP and each deserves its own copy.
    // Falls back to endpoint dedup for peers without a node_id (old protocol).
    std::set<node_id_t>        sent_to_node_ids;
    std::set<fc::ip::endpoint> sent_to_endpoints;
    static const node_id_t zero_id;

    // Diagnostic: count eligible vs skipped peers
    uint32_t eligible = 0, skipped_not_exchange = 0, skipped_not_active = 0, skipped_echo = 0, skipped_peer_syncing = 0;
    const bool is_block_broadcast = (block_id != block_id_type());
    const bool is_tx_broadcast = (msg.msg_type == dlt_transaction_message_type);

    // fix: collect target peers first to avoid iterator invalidation
    // when send_message -> handle_disconnect erases incoming peers.
    std::vector<peer_id> targets;
    for (const auto& _peer_item : _peer_states) {
        const auto& id = _peer_item.first;
        const auto& state = _peer_item.second;
        if (id == exclude) continue;
        if (state.lifecycle_state != DLT_PEER_LIFECYCLE_ACTIVE) {
            if (state.lifecycle_state == DLT_PEER_LIFECYCLE_HANDSHAKING ||
                state.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING ||
                state.lifecycle_state == DLT_PEER_LIFECYCLE_CONNECTING)
                skipped_not_active++;
            continue;
        }
        if (!state.exchange_enabled) {
            skipped_not_exchange++;
            continue;
        }
        // Skip transaction broadcast to peers still in SYNC mode: they cannot
        // validate TaPoS for recent txs (their block_summary buffer holds
        // older blocks at the referenced slots), so the trx is wasted
        // bandwidth. Blocks and other message types still flow normally so
        // the peer can finish catching up. peer_node_status is set from the
        // peer's hello (line 843) and refreshed via fork_status (line 1543).
        if (is_tx_broadcast && state.peer_node_status == DLT_NODE_STATUS_SYNC) {
            skipped_peer_syncing++;
            continue;
        }
        // Echo suppression: skip peers already known to have this block
        if (is_block_broadcast && state.has_block(block_id)) {
            skipped_echo++;
            continue;
        }
        // Dedup: skip if we already queued a send to the same node.
        // Use node_id when available (correctly handles NAT), fall back to
        // full endpoint (IP:port) for old peers without a node_id.
        if (state.node_id != zero_id) {
            if (sent_to_node_ids.count(state.node_id)) continue;
            sent_to_node_ids.insert(state.node_id);
        } else {
            if (sent_to_endpoints.count(state.endpoint)) continue;
            sent_to_endpoints.insert(state.endpoint);
        }
        targets.push_back(id);
        eligible++;
    }
    for (auto id : targets) {
        send_message(id, msg);
        // Record that this peer now has this block
        if (is_block_broadcast) {
            auto it = _peer_states.find(id);
            if (it != _peer_states.end()) {
                it->second.record_known_block(block_id);
            }
        }
    }

    // diagnostic: log relay stats for block messages
    if (msg.msg_type == dlt_block_reply_message_type) {
        dlog(DLT_LOG_DGRAY "Relay block_reply to ${e} peers (${nx} skipped: no_exchange, ${na} skipped: not_active, ${ne} skipped: echo)" DLT_LOG_RESET,
             ("e", eligible)("nx", skipped_not_exchange)("na", skipped_not_active)("ne", skipped_echo));
    }
    if (msg.msg_type == dlt_transaction_message_type) {
        dlog(DLT_LOG_DGRAY "Relay transaction to ${e} peers (${nx} skipped: no_exchange, ${na} skipped: not_active, ${ns} skipped: peer_syncing)" DLT_LOG_RESET,
             ("e", eligible)("nx", skipped_not_exchange)("na", skipped_not_active)("ns", skipped_peer_syncing));
    }
}

bool dlt_p2p_node::on_message(peer_id peer, const message& msg) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return true;  // peer already gone, not a desync issue

    // Block processing pause check
    if (_block_processing_paused) {
        switch (msg.msg_type) {
            // Always allow hello messages for peer state maintenance
            case dlt_hello_message_type:
            case dlt_hello_reply_message_type:
                break; // fall through to normal processing

            // Allow fork status to keep peer_head_num up to date
            case dlt_fork_status_message_type:
                break; // fall through to normal processing

            // Buffer block-carrying messages for processing after pause
            case dlt_block_reply_message_type:
                try {
                    auto reply = msg.as<dlt_block_reply_message>();
                    if (_paused_block_queue.size() < PAUSED_QUEUE_MAX)
                        _paused_block_queue.push_back(std::move(reply.block));
                } catch (const fc::exception& e) {
                    wlog("Failed to buffer block during pause: ${e}", ("e", e.what()));
                }
                return true;

            case dlt_block_range_reply_message_type:
                try {
                    auto reply = msg.as<dlt_block_range_reply_message>();
                    for (auto& b : reply.blocks) {
                        if (_paused_block_queue.size() >= PAUSED_QUEUE_MAX)
                            break;
                        _paused_block_queue.push_back(std::move(b));
                    }
                } catch (const fc::exception& e) {
                    wlog("Failed to buffer block range during pause: ${e}", ("e", e.what()));
                }
                return true;

            case dlt_gap_fill_reply_type:
                try {
                    auto reply = msg.as<dlt_gap_fill_reply>();
                    for (auto& b : reply.blocks) {
                        if (_paused_block_queue.size() >= PAUSED_QUEUE_MAX)
                            break;
                        _paused_block_queue.push_back(std::move(b));
                    }
                } catch (const fc::exception& e) {
                    wlog("Failed to buffer gap-fill block during pause: ${e}", ("e", e.what()));
                }
                return true;

            // Drop everything else (transactions, peer exchange, etc.)
            default:
                return true;
        }
    }

    try {
        switch (msg.msg_type) {
            case dlt_hello_message_type:
                // unpack_hello_compat handles both v1 (no node_id, 62 bytes) and
                // v2+ (with node_id, 95 bytes) — avoids out_of_range_exception.
                on_dlt_hello(peer, unpack_hello_compat(msg));
                break;
            case dlt_hello_reply_message_type:
                on_dlt_hello_reply(peer, msg.as<dlt_hello_reply_message>());
                break;
            case dlt_range_request_message_type:
                on_dlt_range_request(peer, msg.as<dlt_range_request_message>());
                break;
            case dlt_range_reply_message_type:
                on_dlt_range_reply(peer, msg.as<dlt_range_reply_message>());
                break;
            case dlt_get_block_range_message_type:
                on_dlt_get_block_range(peer, msg.as<dlt_get_block_range_message>());
                break;
            case dlt_block_range_reply_message_type: {
                // Deserialization of range reply may fail (corrupted block data
                // from peer's dlt_block_log, protocol mismatch, etc.).  The
                // message was fully read from TCP — stream is still aligned.
                // The catch ONLY records the failure: the fallback below does
                // delegate reads and send_message, both of which can yield, and
                // yielding while std::current_exception() is set poisons the P2P
                // thread's exception state (p97 dead loop).  So run it after the
                // catch has unwound, never inside it.
                bool range_reply_failed = false;
                try {
                    on_dlt_block_range_reply(peer, msg.as<dlt_block_range_reply_message>());
                } catch (const fc::exception& e) {
                    range_reply_failed = true;
                }
                if (range_reply_failed) {
                    // Fall back to single-block requests to isolate the bad block.
                    auto ep_it_rr = _peer_states.find(peer);
                    if (ep_it_rr != _peer_states.end()) {
                        auto& rr_state = ep_it_rr->second;
                        rr_state.range_fallback_mode = true;
                        wlog(DLT_LOG_ORANGE "Range reply deserialization failed from ${ep}, switching to single-block mode" DLT_LOG_RESET,
                             ("ep", rr_state.endpoint));
                        // Start single-block fetch from our head
                        if (_node_status == DLT_NODE_STATUS_SYNC) {
                            uint32_t fallback_start = _delegate->get_head_block_num();
                            uint32_t our_lib = _delegate->get_lib_block_num();
                            if (our_lib > 0 && our_lib < fallback_start) {
                                fallback_start = our_lib;
                            }
                            dlt_get_block_message single_req;
                            single_req.block_num = fallback_start;
                            single_req.prev_block_id = _delegate->get_head_block_id();
                            send_message(peer, message(single_req));
                        }
                    }
                }
                break;
            }
            case dlt_get_block_message_type:
                on_dlt_get_block(peer, msg.as<dlt_get_block_message>());
                break;
            case dlt_block_reply_message_type:
                on_dlt_block_reply(peer, msg.as<dlt_block_reply_message>());
                break;
            case dlt_not_available_message_type:
                on_dlt_not_available(peer, msg.as<dlt_not_available_message>());
                break;
            case dlt_fork_status_message_type:
                on_dlt_fork_status(peer, msg.as<dlt_fork_status_message>());
                break;
            case dlt_peer_exchange_request_type:
                on_dlt_peer_exchange_request(peer, msg.as<dlt_peer_exchange_request>());
                break;
            case dlt_peer_exchange_reply_type:
                on_dlt_peer_exchange_reply(peer, msg.as<dlt_peer_exchange_reply>());
                break;
            case dlt_peer_exchange_rate_limited_type:
                on_dlt_peer_exchange_rate_limited(peer, msg.as<dlt_peer_exchange_rate_limited>());
                break;
            case dlt_transaction_message_type:
                on_dlt_transaction(peer, msg.as<dlt_transaction_message>());
                break;
            case dlt_soft_ban_message_type:
                on_dlt_soft_ban(peer, msg.as<dlt_soft_ban_message>());
                break;
            case dlt_gap_fill_request_type:
                on_dlt_gap_fill_request(peer, msg.as<dlt_gap_fill_request>());
                break;
            case dlt_gap_fill_reply_type:
                on_dlt_gap_fill_reply(peer, msg.as<dlt_gap_fill_reply>());
                break;
            case dlt_block_vote_message_type:
                on_dlt_block_vote(peer, msg.as<dlt_block_vote_message>());
                break;
            case dlt_timeout_vote_message_type:
                on_dlt_timeout_vote(peer, msg.as<dlt_timeout_vote_message>());
                break;
            case dlt_timeout_vote_v2_message_type:
                on_dlt_timeout_vote_v2(peer, msg.as<dlt_timeout_vote_v2_message>());
                break;
            case dlt_block_qc_message_type:
                on_dlt_block_qc(peer, msg.as<dlt_block_qc_message>());
                break;
            default:
                auto ep_it_unk = _peer_states.find(peer);
                auto ep_unk = (ep_it_unk != _peer_states.end()) ? std::string(ep_it_unk->second.endpoint) : std::to_string(peer);
                wlog("Unknown DLT message type ${t} from peer ${ep}", ("t", msg.msg_type)("ep", ep_unk));
                record_packet_result(peer, false);
                break;
        }
    } catch (const fc::exception& e) {
        auto ep_it_msg = _peer_states.find(peer);
        auto ep_msg = (ep_it_msg != _peer_states.end()) ? std::string(ep_it_msg->second.endpoint) : std::to_string(peer);
        wlog("Error processing message type ${t} from peer ${ep}: ${e}",
             ("t", msg.msg_type)("ep", ep_msg)("e", e.to_detail_string()));
        // Deserialization failures leave the TCP stream desynchronized —
        // the read cursor is at an unknown offset relative to the next
        // real message boundary.  Continuing would interpret payload
        // bytes as headers, producing garbage (e.g. oversized-message)
        // and eventual cascading disconnects.  Close immediately.
        return false;
    }
    return true;
}

// ── Hello handlers ───────────────────────────────────────────────────

dlt_hello_message dlt_p2p_node::build_hello_message() const {
    dlt_hello_message hello;
    hello.protocol_version = 1;  // keep at 1 for backward compat — node_id is read optionally by unpack_hello_compat
    const auto position = _delegate->get_chain_position();
    hello.head_block_id = position.head_id;
    hello.head_block_num = position.head_num;
    hello.lib_block_id = position.lib_id;
    hello.lib_block_num = position.lib_num;
    hello.dlt_earliest_block = _delegate->get_dlt_earliest_block();
    hello.dlt_latest_block = _delegate->get_dlt_latest_block();
    hello.emergency_active = _delegate->is_emergency_consensus_active();
    hello.has_emergency_key = _delegate->has_emergency_private_key();
    hello.fork_status = _fork_status;
    hello.node_status = _node_status;
    hello.node_id = _node_id;  // identify ourselves so NAT peers can dedup by node, not IP
    hello.capabilities = DLT_CAP_BLOCK_VOTE | DLT_CAP_TIMEOUT_VOTE | DLT_CAP_BLOCK_QC
                       | DLT_CAP_TIMEOUT_VOTE_V2;
    return hello;
}

dlt_hello_reply_message dlt_p2p_node::build_hello_reply(peer_id peer, const dlt_hello_message& hello) const {
    dlt_hello_reply_message reply;
    reply.our_dlt_earliest = _delegate->get_dlt_earliest_block();
    reply.our_dlt_latest = _delegate->get_dlt_latest_block();
    reply.our_fork_status = _fork_status;
    reply.our_node_status = _node_status;

    // Check fork alignment using DLT-range-aware logic
    block_id_type recognized_head, recognized_lib;
    reply.fork_alignment = check_fork_alignment(hello, recognized_head, recognized_lib);
    reply.initiator_head_seen = recognized_head;
    reply.initiator_lib_seen = recognized_lib;
    reply.exchange_enabled = reply.fork_alignment; // exchange enabled if fork-aligned

    return reply;
}

bool dlt_p2p_node::check_fork_alignment(const dlt_hello_message& hello,
                                          block_id_type& recognized_head_out, block_id_type& recognized_lib_out) const {
    if (!_delegate) return false;

    // ── Empty peer (no blocks at all) ──────────────────────────
    // An empty peer has no fork to be on — accept it so it stays connected
    // and can eventually receive a snapshot. Don't mark any block as
    // recognized since it has none.
    if (hello.head_block_num == 0) {
        return true;
    }

    // ── We are empty, peer serves the chain from genesis ────────
    // Mirror of the rule above. A node started from genesis (fresh testnet, no snapshot)
    // has no block to recognise the peer by, so every peer was "not fork-aligned": exchange
    // stayed off, blocks #1..#2 were never requested and every later block was unlinkable.
    // Only nodes that were connected while #1 was being produced ever got the chain (6 of 21
    // on the HF16 QC stand, #6741). Every block will still be fully validated from genesis on
    // apply against the locally configured genesis/chain id and checkpoints. This hello
    // grants transport eligibility, not trust in the advertised head or canonical history.
    // Operators needing a pinned bootstrap history must configure known checkpoints or
    // a trusted snapshot; a peer that cannot serve from #1 (a DLT node
    // with a pruned range) still needs a snapshot and is not accepted here.
    if (_delegate->get_head_block_num() == 0 && hello.dlt_earliest_block <= 1) {
        return true;
    }

    uint32_t our_earliest = _delegate->get_dlt_earliest_block();
    uint32_t our_latest = _delegate->get_dlt_latest_block();

    // ── Range overlap: peer's head is within our DLT range ─────
    if (hello.head_block_num >= our_earliest && hello.head_block_num <= our_latest) {
        if (_delegate->is_block_known(hello.head_block_id)) {
            recognized_head_out = hello.head_block_id;
        }
    }

    // ── Boundary link: peer's head is just before our earliest ─
    // In DLT mode, blocks below our_earliest are pruned so is_block_known()
    // returns false. But if our earliest block's previous links to the
    // peer's head, the peer IS on our chain.
    if (hello.head_block_num + 1 == our_earliest && our_earliest > 0) {
        auto our_earliest_block = _delegate->read_block_by_num(our_earliest);
        if (our_earliest_block.valid() && our_earliest_block->previous == hello.head_block_id) {
            recognized_head_out = hello.head_block_id;
        }
    }

    // ── LIB-based fallback ─────────────────────────────────────
    // If head check didn't match, try the LIB — it may be within our range
    // even when the head is on a competing tip.
    if (_delegate->is_block_known(hello.lib_block_id)) {
        recognized_lib_out = hello.lib_block_id;
    }

    return (recognized_head_out != block_id_type() || recognized_lib_out != block_id_type());
}

void dlt_p2p_node::on_dlt_hello(peer_id peer, const dlt_hello_message& hello) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;
    auto& state = it->second;

    // Protocol version check.
    // We stay at v1 for wire compatibility — old nodes reject mismatched versions.
    // node_id (added in this codebase) is parsed optionally by unpack_hello_compat,
    // so the version number does not need to change.
    // Log unknown future versions but don't disconnect — be forward-compatible.
    uint16_t our_major = 1;
    uint16_t their_major = hello.protocol_version;
    if (their_major != our_major) {
        wlog("Peer ${ep} has unexpected protocol version ${theirs} (ours=${ours}) — continuing anyway",
             ("ep", state.endpoint)("theirs", their_major)("ours", our_major));
    }

    // Persist node_id — used for dedup and peer-exchange identity.
    state.node_id = hello.node_id;
    state.peer_capabilities = hello.capabilities;

    // ── Self-connection guard ───────────────────────────────────────────────
    // The hello carries OUR node_id ⇒ this socket ends at our own listener.
    // Happens whenever a loopback/LAN endpoint reaches us (peer exchange
    // gossips whatever its sender has connected, and a seed entry can point at
    // us).  Both directions of the self-dial then live on as ACTIVE peers:
    // they inflate the peer count, dilute the wedge watchdog's corroboration
    // set, re-advertise the bogus endpoint to everyone else — and a soft-ban
    // aimed at "that peer" is delivered right back to us, so the node bans
    // itself.  Drop the connection and forget the endpoint so
    // periodic_reconnect_check() does not immediately dial it again.
    static const node_id_t zero_node_id;
    if (hello.node_id != zero_node_id && hello.node_id == _node_id) {
        wlog(DLT_LOG_RED "Connected to ourselves at ${ep} — dropping and forgetting the endpoint" DLT_LOG_RESET,
             ("ep", state.endpoint));
        dlt_known_peer self_kp;
        self_kp.endpoint = state.endpoint;
        _known_peers.erase(self_kp);
        handle_disconnect(peer, "self-connection");
        return;
    }

    // ── Post-hello node_id dedup ────────────────────────────────────────────
    // Now that we know the remote node's identity, check if we already have an
    // active connection to the exact same node.  This correctly handles:
    //   • A node reconnecting before the old connection was cleaned up
    //   • Simultaneous inbound + outbound to the same node
    // It does NOT fire for two different nodes sharing the same NAT IP, because
    // each node generates a unique keypair (node_id).
    static const node_id_t zero_id;
    if (hello.node_id != zero_id) {
        // Exclude ourselves from the scan: state.node_id was just set above, so
        // an unexcluded scan can return `peer` itself (map order is by peer_id)
        // and the `dup != peer` test would silently skip the disconnect.
        peer_id dup = find_active_peer_by_node_id(hello.node_id, /*exclude=*/peer);
        if (dup != INVALID_PEER_ID) {
            auto dup_it = _peer_states.find(dup);
            auto dup_ep = (dup_it != _peer_states.end()) ? dup_it->second.endpoint : fc::ip::endpoint();
            dlog(DLT_LOG_DGRAY "Closing duplicate connection from ${ep} "
                 "(same node_id already active as peer ${dup} at ${dep})" DLT_LOG_RESET,
                 ("ep", state.endpoint)("dup", dup)("dep", dup_ep));
            handle_disconnect(peer, "duplicate node_id");
            return;
        }
    }

    // Store peer's chain state
    state.peer_head_id = hello.head_block_id;
    state.peer_head_num = hello.head_block_num;
    state.peer_lib_id = hello.lib_block_id;
    state.peer_lib_num = hello.lib_block_num;
    state.peer_dlt_earliest = hello.dlt_earliest_block;
    state.peer_dlt_latest = hello.dlt_latest_block;
    state.peer_emergency_active = hello.emergency_active;
    state.peer_has_emergency_key = hello.has_emergency_key;
    state.peer_fork_status = hello.fork_status;
    state.peer_node_status = hello.node_status;

    // Build and send reply
    auto reply = build_hello_reply(peer, hello);
    state.exchange_enabled = reply.exchange_enabled;
    state.fork_alignment = reply.fork_alignment;
    state.recognized_head = reply.initiator_head_seen;
    state.recognized_lib = reply.initiator_lib_seen;
    send_message(peer, message(reply));

    // Transition to active
    if (state.lifecycle_state == DLT_PEER_LIFECYCLE_HANDSHAKING) {
        if (reply.exchange_enabled || _node_status == DLT_NODE_STATUS_SYNC
            || hello.node_status == DLT_NODE_STATUS_SYNC) {
            state.lifecycle_state = DLT_PEER_LIFECYCLE_ACTIVE;
            state.state_entered_time = fc::time_point::now();
        }
    }

    record_packet_result(peer, true);
    refresh_peer_lib_cache();  // hello carries the peer's first LIB claim

    // If we're in SYNC mode and exchange is enabled, start fetching blocks.
    if (_node_status == DLT_NODE_STATUS_SYNC && reply.exchange_enabled) {
        request_blocks_from_peer(peer);
    }

    if (!reply.exchange_enabled && hello.node_status == DLT_NODE_STATUS_SYNC) {
        ilog(DLT_LOG_ORANGE "SYNC peer ${ep} at head #${hn} not yet fork-aligned (needs snapshot or boundary catch-up)" DLT_LOG_RESET,
             ("ep", state.endpoint)("hn", hello.head_block_num));
    }

    dlog(DLT_LOG_DGRAY "Received DLT hello from ${ep}: head=#${hn} lib=#${ln} fork=${f} node=${ns} exchange=${ex}" DLT_LOG_RESET,
         ("ep", state.endpoint)("hn", hello.head_block_num)("ln", hello.lib_block_num)
         ("f", (int)hello.fork_status)("ns", (int)hello.node_status)("ex", reply.exchange_enabled));
}

void dlt_p2p_node::on_dlt_hello_reply(peer_id peer, const dlt_hello_reply_message& reply) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;
    auto& state = it->second;

    // P27 fix: Use OR to combine local and remote exchange_enabled determinations.
    //
    // The local determination (set in on_dlt_hello) reflects whether WE can
    // verify the peer's chain (their head/LIB is known to us). The remote
    // determination (in reply) reflects whether THEY can verify OUR chain.
    //
    // Without OR, a slave that can't verify the master's ahead-of-us chain
    // sends hello_reply with exchange_enabled=false. The master then
    // overwrites its own exchange_enabled=true with false, which stops ALL
    // block broadcasts to the slave — even though the master knows the slave
    // IS on its fork.
    //
    // With OR: if EITHER side considers the peer fork-aligned, exchange is
    // enabled. This is correct because:
    //  - If we think the peer is on our fork → we should send blocks to them
    //  - If they think we're on their fork → we should request blocks from them
    //  - If both are false → truly different forks, no exchange
    state.exchange_enabled = state.exchange_enabled || reply.exchange_enabled;
    state.fork_alignment = state.fork_alignment || reply.fork_alignment;
    state.recognized_head = reply.initiator_head_seen;
    state.recognized_lib = reply.initiator_lib_seen;

    // Transition to active
    if (state.lifecycle_state == DLT_PEER_LIFECYCLE_HANDSHAKING ||
        state.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) {
        state.lifecycle_state = DLT_PEER_LIFECYCLE_ACTIVE;
        state.state_entered_time = fc::time_point::now();
    }

    record_packet_result(peer, true);

    // If exchange is enabled, request blocks when appropriate
    if (state.exchange_enabled) {
        if (_node_status == DLT_NODE_STATUS_SYNC) {
            // SYNC mode: always request blocks from exchange-enabled peers
            request_blocks_from_peer(peer);
        } else if (_node_status == DLT_NODE_STATUS_FORWARD) {
            // FORWARD mode: if the peer is significantly ahead of us, we've
            // fallen behind (missed broadcast blocks) — transition to SYNC
            // and request the missing range.
            uint32_t our_head = _delegate->get_head_block_num();
            // A same-height peer can have a different reversible head even
            // though neither side is numerically ahead. Ask once per hello;
            // do not enter SYNC or claim that the peer's block is preferred.
            // The common LIB gate avoids using this for unrelated histories.
            if (_delegate->get_lib_block_num() > 0 &&
                our_head > _delegate->get_lib_block_num() &&
                state.peer_head_num == our_head &&
                state.peer_head_id != _delegate->get_head_block_id() &&
                state.peer_lib_num == _delegate->get_lib_block_num() &&
                state.peer_lib_id != block_id_type() &&
                state.peer_lib_id == _delegate->get_lib_block_id()) {
                dlt_get_block_range_message req;
                req.start_block_num = our_head;
                req.end_block_num = our_head;
                req.prev_block_id = _delegate->get_head_block_id();
                send_message(peer, message(req));
                ilog(DLT_LOG_ORANGE "Equal-height competing head #${h} from ${ep}: requesting one block" DLT_LOG_RESET,
                     ("h", our_head)("ep", state.endpoint));
            }
            if (state.peer_head_num > our_head + FORWARD_FALLBEHIND_THRESHOLD * slot_scale()) {
                ilog(DLT_LOG_ORANGE "Falling behind in FORWARD mode: peer ${ep} at #${pn}, our head #${hn} — transitioning to SYNC" DLT_LOG_RESET,
                     ("ep", state.endpoint)("pn", state.peer_head_num)("hn", our_head));
                transition_to_sync();
                request_blocks_from_peer(peer);
            }
        }
    } else {
        ilog(DLT_LOG_ORANGE "Peer ${ep} says we are NOT on its fork (fork_alignment=false)" DLT_LOG_RESET,
             ("ep", state.endpoint));
    }
}

// ── Block request/reply handlers ─────────────────────────────────────

void dlt_p2p_node::request_blocks_from_peer(peer_id peer) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;

    uint32_t our_head = _delegate->get_head_block_num();
    // P42 fix: Use the freshest view of the peer's highest block.
    // peer_dlt_latest is set during hello exchange and goes stale
    // as blocks arrive.  peer_head_num is updated from received
    // blocks (P37) and reflects the real chain tip.
    uint32_t peer_latest = std::max(it->second.peer_dlt_latest, it->second.peer_head_num);

    if (our_head >= peer_latest) {
        // We're caught up with this peer
        if (_node_status == DLT_NODE_STATUS_SYNC) {
            // Check if ALL peers are caught up
            bool all_caught_up = true;
            for (auto& _peer_item : _peer_states) {
            auto& s = _peer_item.second;
                uint32_t s_latest = std::max(s.peer_dlt_latest, s.peer_head_num);
                if ((s.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
                     s.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) && s_latest > our_head) {
                    all_caught_up = false;
                    break;
                }
            }
            if (all_caught_up) {
                transition_to_forward();
            }
        }
        return;
    }

    // P49 fix: Start from our_head (not our_head+1) so the peer's version
    // of our head block is fetched. If two validators signed different blocks
    // at the same height, the peer may have the competing version. Without
    // this, the sync range skips the divergence point and blocks from the
    // competing fork accumulate as unlinkable in fork_db forever.
    // If the block is the same as ours, accept_block returns ALREADY_KNOWN
    // with no side effects.
    //
    // LIB fallback: When significantly behind a peer (gap > threshold),
    // start from LIB instead of head. If our head diverged from the
    // network (e.g. our validator produced blocks the network rejected),
    // requesting from head only gets ALREADY_KNOWN for head, then all
    // subsequent blocks go to fork_db as unlinkable. LIB is guaranteed
    // on the majority fork, giving the chain a chance to switch forks.
    uint32_t start = our_head;
    uint32_t gap = (peer_latest > our_head) ? (peer_latest - our_head) : 0;
    if (gap > FORWARD_FALLBEHIND_THRESHOLD * slot_scale()) {
        uint32_t our_lib = _delegate->get_lib_block_num();
        if (our_lib > 0 && our_lib < our_head) {
            ilog(DLT_LOG_ORANGE "Large gap (${g} blocks behind peer ${ep}), starting sync from LIB #${lib} instead of head #${head}" DLT_LOG_RESET,
                 ("g", gap)("ep", it->second.endpoint)("lib", our_lib)("head", our_head));
            start = our_lib;
        }
    }

    // Don't request blocks below the peer's DLT range — those blocks
    // are pruned and the peer can't serve them.  Clamp start to the
    // peer's earliest available block.
    uint32_t peer_earliest = it->second.peer_dlt_earliest;
    if (start < peer_earliest && peer_earliest > 0) {
        // P19 fix: Detect unbridgeable gap. If no peer has the missing
        // blocks, we need a snapshot. Try to find a peer that can bridge.
        ilog(DLT_LOG_ORANGE "Gap detected: blocks ${a}-${b} missing (our head=#${h}, peer ${ep} DLT starts at ${c})" DLT_LOG_RESET,
             ("a", our_head + 1)("b", peer_earliest - 1)("h", our_head)("ep", it->second.endpoint)("c", peer_earliest));

        // Check if any other peer can serve the missing blocks
        peer_id bridging_peer = peer_id();
        for (const auto& _pi : _peer_states) {
            if (_pi.first == peer) continue;
            const auto& ps = _pi.second;
            if (ps.lifecycle_state != DLT_PEER_LIFECYCLE_ACTIVE &&
                ps.lifecycle_state != DLT_PEER_LIFECYCLE_SYNCING) continue;
            uint32_t ps_latest = std::max(ps.peer_dlt_latest, ps.peer_head_num);
            if (ps.peer_dlt_earliest > 0 && ps.peer_dlt_earliest <= start &&
                ps_latest > our_head) {
                bridging_peer = _pi.first;
                ilog(DLT_LOG_GREEN "Peer ${ep2} can bridge gap (DLT range ${e}-${l})" DLT_LOG_RESET,
                     ("ep2", ps.endpoint)("e", ps.peer_dlt_earliest)("l", ps.peer_dlt_latest));
                break;
            }
        }

        if (bridging_peer != peer_id()) {
            // Another peer can fill the gap — actively request from it.
            ilog(DLT_LOG_ORANGE "Deferring sync from ${ep} — requesting from bridge peer ${ep2} instead" DLT_LOG_RESET,
                 ("ep", it->second.endpoint)("ep2", _peer_states[bridging_peer].endpoint));
            request_blocks_from_peer(bridging_peer);
            return;
        }

        // No peer can bridge the gap — we may need a snapshot.
        wlog(DLT_LOG_RED "No peer has blocks ${a}-${b}. Snapshot may be required to continue sync." DLT_LOG_RESET,
             ("a", our_head + 1)("b", peer_earliest - 1));

        // Still attempt clamped request — the blocks might be linkable
        // via fork_db or boundary link, even if they don't directly
        // follow our head.
        start = peer_earliest;
    }

    // After clamping, start may now be beyond peer_latest (gap case).
    if (start > peer_latest) {
        return;
    }

    uint32_t end = std::min(start + 200 - 1, peer_latest); // max 200 blocks per request

    dlt_get_block_range_message req;
    req.start_block_num = start;
    req.end_block_num = end;
    req.prev_block_id = _delegate->get_head_block_id();

    it->second.pending_sync_start = start;
    it->second.pending_sync_end = end;
    it->second.lifecycle_state = DLT_PEER_LIFECYCLE_SYNCING;
    it->second.state_entered_time = fc::time_point::now();

    // Reset expected_next_block for the new range request to prevent
    // false "out of order" errors when the response arrives. The
    // expected_next_block may be stale from previous sync attempts
    // or from blocks received from other peers.
    it->second.expected_next_block = 0;

    send_message(peer, message(req));
    ilog(DLT_LOG_GREEN "Requesting blocks ${s}-${e} from ${ep}" DLT_LOG_RESET,
         ("s", start)("e", end)("ep", it->second.endpoint));
}

void dlt_p2p_node::on_dlt_range_request(peer_id peer, const dlt_range_request_message& req) {
    dlt_range_reply_message reply;
    block_id_type found_id;

    if (_delegate->block_exists_in_log_or_fork_db(req.block_num, found_id)) {
        reply.has_blocks = true;
        reply.range_start = _delegate->get_dlt_earliest_block();
        reply.range_end = _delegate->get_dlt_latest_block();
    } else {
        reply.has_blocks = false;
        reply.range_start = 0;
        reply.range_end = 0;
    }

    send_message(peer, message(reply));
    record_packet_result(peer, true);
}

void dlt_p2p_node::on_dlt_range_reply(peer_id peer, const dlt_range_reply_message& reply) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;

    if (reply.has_blocks) {
        it->second.peer_dlt_earliest = reply.range_start;
        it->second.peer_dlt_latest = reply.range_end;
        // Now request the actual blocks
        request_blocks_from_peer(peer);
    } else {
        record_packet_result(peer, true);
    }
}

void dlt_p2p_node::on_dlt_get_block_range(peer_id peer, const dlt_get_block_range_message& req) {
    dlt_block_range_reply_message reply;
    // The DLT log normally ends at LIB, but peers also need the applied
    // reversible suffix through head. read_block_by_num identifies that
    // suffix by applied block ID and returns empty when it cannot prove it.
    uint32_t our_latest = _delegate->get_head_block_num();

    // Leave 64KB headroom for the reply wrapper fields
    // (last_block_next_available, is_last, vector overhead)
    static constexpr uint32_t REPLY_SIZE_HEADROOM = 64 * 1024;
    uint32_t budget = (MAX_MESSAGE_SIZE > REPLY_SIZE_HEADROOM)
                     ? MAX_MESSAGE_SIZE - REPLY_SIZE_HEADROOM : MAX_MESSAGE_SIZE;

    // The peer names the range. Unbounded, {1, UINT32_MAX} walked every height up to our
    // head on the p2p thread without yielding. Requesters ask for at most 200 blocks.
    const uint64_t first = std::max(req.start_block_num, _delegate->get_dlt_earliest_block());
    const uint64_t last = std::min<uint64_t>({req.end_block_num, our_latest, first + 200 - 1});

    for (uint64_t i = first; i <= last; ++i) {
        const uint32_t n = static_cast<uint32_t>(i);
        auto block = _delegate->read_block_by_num(n);
        if (block.valid()) {
            // The head may reorganize between reads; never splice branches.
            if (!reply.blocks.empty() && n == reply.blocks.back().block_num() + 1 &&
                block->previous != reply.blocks.back().id()) {
                wlog("Range reply branch changed at #${n}; returning linked prefix", ("n", n));
                break;
            }
            // Check if adding this block would exceed the message size budget.
            // pack_size is expensive but we only call it per-block here.
            uint32_t block_size = static_cast<uint32_t>(fc::raw::pack_size(*block));
            uint32_t current_size = static_cast<uint32_t>(fc::raw::pack_size(reply));
            if (current_size + block_size > budget && !reply.blocks.empty()) {
                // This block would push us over the limit — stop here and
                // report that more blocks are available.
                uint32_t last_num = reply.blocks.back().block_num();
                reply.last_block_next_available = n;
                reply.is_last = false;
                ilog(DLT_LOG_DGRAY "Range reply size limit reached after ${c} blocks (#${f}-#${l}), continuing from #${n}" DLT_LOG_RESET,
                     ("c", reply.blocks.size())("f", reply.blocks.front().block_num())
                     ("l", last_num)("n", n));
                send_message(peer, message(reply));
                record_packet_result(peer, true);
                return;
            }
            reply.blocks.push_back(std::move(*block));
        }
    }

    if (!reply.blocks.empty()) {
        // Check if there are more blocks after the range
        uint32_t last_num = reply.blocks.back().block_num();
        reply.last_block_next_available = (last_num < our_latest) ? last_num + 1 : 0;
        reply.is_last = (last_num >= our_latest);
    }

    send_message(peer, message(reply));
    record_packet_result(peer, true);
}

// Fiber-aware serialization wrapper around accept_block.
// Per-peer read loops run as separate FC fibers on the same OS thread.
// If fiber A holds the chainbase write lock (inside push_block) and yields
// at a cooperative point (e.g. fc::thread::async in update_lib's signal),
// fiber B wakes up and tries accept_block → push_block → write lock →
// waiter_tid == writer_tid deadlock.  Spinning here with fc::usleep yields
// fiber B back to the scheduler so fiber A can finish and release the lock.
dlt_block_accept_result dlt_p2p_node::call_accept_block(
        const graphene::protocol::signed_block& block, bool sync_mode) {
    while (_accept_block_in_progress) fc::usleep(fc::microseconds(100));
    _accept_block_in_progress = true;
    try {
        auto result = _delegate->accept_block(block, sync_mode);
        _accept_block_in_progress = false;
        return result;
    } catch (...) {
        _accept_block_in_progress = false;
        throw;
    }
}

void dlt_p2p_node::on_dlt_block_range_reply(peer_id peer, const dlt_block_range_reply_message& reply) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;

    if (reply.blocks.empty()) {
        record_packet_result(peer, true);
        return;
    }

    // Validate first block's prev_hash link
    const auto& first = reply.blocks.front();
    if (first.previous != _delegate->get_head_block_id()) {
        wlog(DLT_LOG_RED "Block #${n} from ${ep} does NOT link to our head — possible fork" DLT_LOG_RESET,
             ("n", first.block_num())("ep", it->second.endpoint));
        // Still process — fork_db will handle it
    }

    bool any_block_applied = false;
    bool any_fork_db_only = false;
    auto& state = it->second;

    ilog(DLT_LOG_GREEN "Received block range #${first}-#${last} (${count} blocks) from ${ep}" DLT_LOG_RESET,
         ("first", reply.blocks.front().block_num())
         ("last", reply.blocks.back().block_num())("count", reply.blocks.size())
         ("ep", state.endpoint));

    // P37 fix: Update peer head from the range's last block.
    // The peer can serve blocks up to at least this number.
    uint32_t range_last = reply.blocks.back().block_num();
    if (range_last > state.peer_head_num) {
        state.peer_head_num = range_last;
    }
    if (range_last > _highest_seen_block_num) {
        _highest_seen_block_num = range_last;
    }

    state.pending_block_batch_time = fc::time_point::now();

    // If this range starts at head+1 but expected_next_block was advanced
    // ahead by single-block broadcasts from the same peer, reset tracking so
    // we don't generate spurious "stale tracking" messages for every block in
    // the batch.  Single-block broadcasts can race with range replies and push
    // expected_next_block to a value that doesn't match the range's start.
    if (!reply.blocks.empty() && state.expected_next_block != 0) {
        uint32_t first_num = reply.blocks.front().block_num();
        uint32_t head_at_start = _delegate->get_head_block_num();
        if (first_num == head_at_start + 1 && first_num != state.expected_next_block) {
            state.expected_next_block = 0;
        }
    }

    for (const auto& block : reply.blocks) {
        if (_block_processing_paused) break;

        // Out-of-order check: duplicate blocks from another peer are fine
        if (state.expected_next_block != 0 && block.block_num() != state.expected_next_block) {
            if (block.block_num() < state.expected_next_block && _delegate->is_block_known(block.id())) {
                dlog("Skipping duplicate block #${n} in range from ${ep} (already applied)",
                     ("n", block.block_num())("ep", state.endpoint));
                continue;
            }
            // Out-of-order check: when multiple peers send us the same blocks,
            // one peer's reply may arrive after we already advanced past that block.
            // After fix 8.1+8.2, expected_next_block is advanced by on_block_applied()
            // for ALL block sources, so stale tracking should be rare.  When it still
            // happens (narrow race), demote to debug if the block links directly to
            // our head (block_num == head + 1) — it's not a real gap or fork issue.
            uint32_t head_num = _delegate->get_head_block_num();
            if (block.block_num() <= head_num) {
                dlog(DLT_LOG_DGRAY "Block #${n} from ${ep} at or behind head #${h} (expected #${e}) — stale tracking" DLT_LOG_RESET,
                     ("n", block.block_num())("ep", state.endpoint)("h", head_num)("e", state.expected_next_block));
            } else if (block.block_num() == head_num + 1) {
                dlog(DLT_LOG_DGRAY "Block #${n} from ${ep} matches head+1 but expected #${e} — stale tracking" DLT_LOG_RESET,
                     ("n", block.block_num())("ep", state.endpoint)("e", state.expected_next_block));
            } else {
                wlog(DLT_LOG_RED "Block #${n} from ${ep} out of order (expected #${e}, head=#${h})" DLT_LOG_RESET,
                     ("n", block.block_num())("ep", state.endpoint)("e", state.expected_next_block)("h", head_num));
            }
            // Fall through — fork_db or push_block will handle it
        }

        dlt_block_accept_result result;
        try {
            result = call_accept_block(block, /*sync_mode=*/(_node_status == DLT_NODE_STATUS_SYNC));
        } catch (const graphene::network::deferred_resize_exception&) {
            // Transient local out-of-memory: stop processing this range,
            // don't punish the peer, and trigger resync after resize.
            wlog("Deferred resize on block #${n} from ${ep}, stopping range processing",
                 ("n", block.block_num())("ep", state.endpoint));
            record_packet_result(peer, true);
            break;
        }

        if (result == dlt_block_accept_result::ACCEPTED) {
            any_block_applied = true;
            _last_block_received_time = fc::time_point::now();
            _last_network_block_time = fc::time_point::now();

            ilog(DLT_LOG_BWHITE "Got block #${n} with ${tx} transaction(s) validated by " DLT_LOG_YELLOW "${w}" DLT_LOG_BWHITE " [${ep}]" DLT_LOG_RESET,
                 ("n", block.block_num())("tx", block.transactions.size())
                 ("w", block.validator)("ep", state.endpoint));

            on_block_applied(block, /*caused_fork_switch=*/false);

            // P25 fix: If this peer has exchange_enabled=false but its block was
            // accepted, it must be on our chain — enable exchange so we receive
            // future blocks from it.
            if (!state.exchange_enabled) {
                ilog(DLT_LOG_GREEN "Enabling exchange for peer ${ep} after accepting its block #${n}" DLT_LOG_RESET,
                     ("ep", state.endpoint)("n", block.block_num()));
                state.exchange_enabled = true;
                state.fork_alignment = true;
            }
        } else if (result == dlt_block_accept_result::ALREADY_KNOWN) {
            dlog(DLT_LOG_DGRAY "Block #${n} from ${ep} is already on our chain (duplicate)" DLT_LOG_RESET,
                 ("n", block.block_num())("ep", state.endpoint));
        } else if (result == dlt_block_accept_result::FORK_DB_ONLY) {
            any_fork_db_only = true;
            dlog("Stored block #${n} in fork_db (not yet applied) from ${ep}",
                 ("n", block.block_num())("ep", state.endpoint));
        } else if (result == dlt_block_accept_result::DEAD_FORK) {
            // Peer sent a block from a dead fork (parent not in fork_db,
            // block at or below our head).  This peer is on a competing
            // fork that diverged before our fork_db window — soft-ban it
            // immediately and stop processing blocks from it.
            wlog(DLT_LOG_RED "Peer ${ep} sent dead-fork block #${n} (parent not in fork_db, head=${h}) — soft-banning" DLT_LOG_RESET,
                 ("ep", state.endpoint)("n", block.block_num())("h", _delegate->get_head_block_num()));
            soft_ban_peer(peer, "dead-fork block #" + std::to_string(block.block_num()));
            break;
        } else {
            wlog(DLT_LOG_RED "Rejected block #${n} from ${ep}" DLT_LOG_RESET,
                 ("n", block.block_num())("ep", state.endpoint));
            continue; // skip updating expected_next_block for rejected blocks
        }

        state.expected_next_block = std::max(state.expected_next_block, block.block_num() + 1);
    }
    state.pending_block_batch_time = fc::time_point();

    // If the peer was banned during the loop (e.g. dead-fork block),
    // skip all post-loop state updates and block requests.
    if (state.lifecycle_state == DLT_PEER_LIFECYCLE_BANNED) {
        return;
    }

    // fork_db-only means the peer sent valid blocks we can't apply yet
    // (competing fork accumulating, or large-gap sync from LIB) — not spam.
    record_packet_result(peer, any_block_applied || any_fork_db_only);

    // If SYNC, continue fetching or transition to FORWARD.
    // When blocks were applied, follow the normal transition logic.
    // When blocks only went to fork_db (competing fork case), continue
    // fetching so fork_db accumulates the full competing chain and can
    // evaluate a fork switch.  A range full of dead-fork rejects
    // (no applied, no fork_db) should NOT end sync mode.
    if (_node_status == DLT_NODE_STATUS_SYNC) {
        if (any_block_applied) {
            state.fork_only_batch_count = 0;
            if (reply.is_last) {
                transition_to_forward();
            } else if (reply.last_block_next_available > 0) {
                // Continue fetching
                request_blocks_from_peer(peer);
            }
        } else if (any_fork_db_only && reply.last_block_next_available > 0) {
            // Blocks went to fork_db but weren't applied — competing fork.
            // Continue fetching so fork_db accumulates the full competing
            // chain and can evaluate a fork switch.
            // P77 fix: if after FORK_ONLY_BATCH_LIMIT consecutive batches
            // nothing is applied, this peer is on a permanently diverging
            // fork — soft-ban to break the infinite fetch loop.
            state.fork_only_batch_count++;
            if (state.fork_only_batch_count >= dlt_peer_state::FORK_ONLY_BATCH_LIMIT) {
                wlog(DLT_LOG_RED "Peer ${ep}: ${n} consecutive fork-only batches with no blocks applied — soft-banning" DLT_LOG_RESET,
                     ("ep", state.endpoint)("n", state.fork_only_batch_count));
                soft_ban_peer(peer, "fork-only spam: " + std::to_string(state.fork_only_batch_count) + " batches with no progress");
            } else {
                ilog(DLT_LOG_ORANGE "Range stored in fork_db only (competing fork?), continuing fetch from #${n}" DLT_LOG_RESET,
                     ("n", reply.last_block_next_available));
                request_blocks_from_peer(peer);
            }
        }
    }
}

void dlt_p2p_node::on_dlt_get_block(peer_id peer, const dlt_get_block_message& req) {
    auto block = _delegate->read_block_by_num(req.block_num);
    if (block.valid()) {
        dlt_block_reply_message reply;
        reply.block = std::move(*block);
        uint32_t our_latest = _delegate->get_dlt_latest_block();
        reply.next_available = (block->block_num() < our_latest) ? block->block_num() + 1 : 0;
        reply.is_last = (block->block_num() >= our_latest);
        send_message(peer, message(reply));
    } else {
        send_message(peer, message(dlt_not_available_message{req.block_num}));
    }
    record_packet_result(peer, true);
}

void dlt_p2p_node::on_dlt_block_reply(peer_id peer, const dlt_block_reply_message& reply) {
    if (_block_processing_paused) return;

    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;
    auto& state = it->second;

    uint32_t block_num = reply.block.block_num();

    // P37 fix: Update peer's head from the block it sent us.
    // If a peer can send us block #N, its chain head must be >= N.
    // Without this, peer_head_num stays stale (only set from hello
    // exchange), which breaks gap fill and fallbehind detection.
    if (block_num > state.peer_head_num) {
        state.peer_head_num = block_num;
        dlog(DLT_LOG_DGRAY "Updated peer ${ep} head to #${n} from received block" DLT_LOG_RESET, ("ep", state.endpoint)("n", block_num));
    }
    if (block_num > _highest_seen_block_num) {
        _highest_seen_block_num = block_num;
    }

    // Out-of-order check: when multiple peers send us the same blocks,
    // one peer's reply may arrive after we already advanced past that block.
    if (state.expected_next_block != 0 && block_num != state.expected_next_block) {
        // Block we already have (duplicate from another peer): don't punish
        if (block_num < state.expected_next_block && _delegate->is_block_known(reply.block.id())) {
            dlog(DLT_LOG_DGRAY "Ignoring duplicate block #${n} from ${ep} (already applied, head=${h})" DLT_LOG_RESET,
                 ("n", block_num)("ep", state.endpoint)("h", _delegate->get_head_block_num()));
            record_packet_result(peer, true);
            return;
        }

        // Out-of-order log: after fix 8.1+8.2, expected_next_block is advanced
        // by on_block_applied() for ALL block sources.  When still stale (narrow
        // race), demote to debug if block_num <= head or block_num == head + 1 —
        // the block is not truly out of order, just the per-peer tracker lagging.
        // Only warn at wlog level for genuine gaps (block_num > head + 1).
        uint32_t head_num = _delegate->get_head_block_num();
        if (block_num <= head_num) {
            dlog(DLT_LOG_DGRAY "Block #${n} from ${ep} at or behind head #${h} (expected #${e}) — stale tracking" DLT_LOG_RESET,
                 ("n", block_num)("ep", state.endpoint)("h", head_num)("e", state.expected_next_block));
        } else if (block_num == head_num + 1) {
            dlog(DLT_LOG_DGRAY "Block #${n} from ${ep} matches head+1 but expected #${e} — stale tracking" DLT_LOG_RESET,
                 ("n", block_num)("ep", state.endpoint)("e", state.expected_next_block));
        } else {
            wlog(DLT_LOG_RED "Block #${n} from ${ep} out of order (expected #${e}, head=#${h})" DLT_LOG_RESET,
                 ("n", block_num)("ep", state.endpoint)("e", state.expected_next_block)("h", head_num));
        }
        // P36: An out-of-order block indicates a gap. Trigger gap fill
        // to quickly request the missing blocks from exchange-enabled peers
        // instead of oscillating SYNC↔FORWARD.
        // P40 fix: Only request gap fill when there's a REAL gap (at least
        // one block missing between our head and the received block).
        // When block_num == head + 1, there's no gap — the block links
        // directly to our head. The "out of order" is just stale
        // expected_next_block tracking from receiving blocks via other peers.
        if (block_num > _delegate->get_head_block_num() + 1) {
            request_gap_fill();
        }

        // Detect competing fork parent at our head height.
        // When a received block's previous hash points to a block at the
        // same height as our head but with a DIFFERENT ID, the peer is on
        // a competing fork. We must request that competing parent block
        // so fork_db can evaluate both forks and potentially switch.
        //
        // Example: our head is social's #79693402, but the received
        // #79693403 links to committee's #79693402 (different block).
        // Without this fix, we'd only request gap fill by block number
        // which returns the same committee block we already can't link —
        // leaving the competing fork unevaluated.
        if (block_num > _delegate->get_head_block_num()) {
            uint32_t parent_num = protocol::block_header::num_from_id(reply.block.previous);
            block_id_type our_head_id = _delegate->get_head_block_id();
            if (parent_num == _delegate->get_head_block_num() &&
                reply.block.previous != our_head_id &&
                reply.block.previous != block_id_type()) {
                wlog(DLT_LOG_ORANGE "Competing fork parent detected: block #${n} links to "
                     "a different #${pn} than our head (our=${ours}, theirs=${theirs}). "
                     "Requesting competing block from ${ep}" DLT_LOG_RESET,
                     ("n", block_num)("pn", parent_num)
                     ("ours", our_head_id)("theirs", reply.block.previous)("ep", state.endpoint));
                dlt_get_block_message req;
                req.block_num = parent_num;
                send_message(peer, message(req));
            }
        }

        // Fall through and try to apply — fork_db or push_block will handle it
    }

    dlt_block_accept_result result;
    try {
        result = call_accept_block(reply.block, false);
    } catch (const graphene::network::deferred_resize_exception&) {
        // Transient local out-of-memory: not the peer's fault.
        // The missed block will be re-fetched after the deferred resize
        // completes.  Don't punish the peer, don't update sync state.
        wlog("Deferred resize on block #${n} from ${ep}, will retry after resize",
             ("n", block_num)("ep", state.endpoint));
        record_packet_result(peer, true);
        return;
    }

    if (result == dlt_block_accept_result::REJECTED) {
        wlog(DLT_LOG_RED "Rejected block #${n} from ${ep}" DLT_LOG_RESET,
             ("n", block_num)("ep", state.endpoint));
        // Monotonic total (never reset) — the wedge watchdog uses this to prove
        // rejections are still climbing.  _gap_rejected_count oscillates
        // (resets to 0 on blacklist), so it cannot be used for a "still rejecting" signal.
        _gap_rejected_total++;
        // Track rejected blocks to prevent gap fill infinite retry loop
        if (block_num == _gap_rejected_block_num) {
            _gap_rejected_count++;
        } else {
            _gap_rejected_block_num = block_num;
            _gap_rejected_count = 1;
        }
        if (_gap_rejected_count >= GAP_REJECT_MAX_RETRIES) {
            elog(DLT_LOG_RED "Block #${n} rejected ${c} times from peers — blacklisting gap fill for ${t}s "
                 "(validator key likely invalid on this fork)" DLT_LOG_RESET,
                 ("n", block_num)("c", _gap_rejected_count)("t", GAP_REJECT_BLACKLIST_SEC));
            _gap_rejected_blacklist_until = fc::time_point::now() + fc::seconds(GAP_REJECT_BLACKLIST_SEC);
            _gap_rejected_count = 0;
            _gap_rejected_block_num = 0;
        }
        record_packet_result(peer, false);
        return;
    }

    if (result == dlt_block_accept_result::DEAD_FORK) {
        // Peer sent a block from a dead fork that diverged before our
        // fork_db window — soft-ban immediately.
        wlog(DLT_LOG_RED "Peer ${ep} sent dead-fork block #${n} (parent not in fork_db, head=${h}) — soft-banning" DLT_LOG_RESET,
             ("ep", state.endpoint)("n", block_num)("h", _delegate->get_head_block_num()));
        soft_ban_peer(peer, "dead-fork block #" + std::to_string(block_num));
        return;
    }

    if (result == dlt_block_accept_result::ACCEPTED) {
        ilog(DLT_LOG_BWHITE "Got block #${n} with ${tx} transaction(s) validated by " DLT_LOG_YELLOW "${w}" DLT_LOG_BWHITE " [${ep}]" DLT_LOG_RESET,
             ("n", reply.block.block_num())("tx", reply.block.transactions.size())
             ("w", reply.block.validator)("ep", state.endpoint));

        _last_network_block_time = fc::time_point::now();
        _last_block_received_time = fc::time_point::now();

        on_block_applied(reply.block, /*caused_fork_switch=*/false);

        // If this peer has exchange_enabled=false but its block was
        // accepted, it must be on our chain — enable exchange.
        if (!state.exchange_enabled) {
            ilog(DLT_LOG_GREEN "Enabling exchange for peer ${ep} after accepting its block #${n}" DLT_LOG_RESET,
                 ("ep", state.endpoint)("n", reply.block.block_num()));
            state.exchange_enabled = true;
            state.fork_alignment = true;
        }

        // Record that the sender has this block (for echo suppression).
        // If we later receive this same block from another peer, we won't
        // retransmit it back to the original sender.
        state.record_known_block(reply.block.id());

        // Retransmit to our-fork peers
        dlog(DLT_LOG_DGRAY "Retransmitting block #${n} by ${w} to fork peers (excluding ${ep})" DLT_LOG_RESET,
             ("n", reply.block.block_num())("w", reply.block.validator)("ep", state.endpoint));
        send_to_all_our_fork_peers(message(dlt_block_reply_message(reply)), peer, reply.block.id());

        // P26 fix: Check if we've caught up to all peers via single-block replies
        check_sync_catchup();
    } else if (result == dlt_block_accept_result::ALREADY_KNOWN) {
        dlog(DLT_LOG_DGRAY "Block #${n} from ${ep} is already on our chain (duplicate)" DLT_LOG_RESET,
             ("n", block_num)("ep", state.endpoint));
    } else {
        // FORK_DB_ONLY: block stored in fork_db but not applied to chain.
        // Do NOT call on_block_applied (which would corrupt mempool),
        // do NOT retransmit (block is not on our main chain).
        dlog(DLT_LOG_ORANGE "Stored block #${n} by validator ${w} in fork_db (not applied, head=${h}) from ${ep}" DLT_LOG_RESET,
             ("n", block_num)("w", reply.block.validator)("h", _delegate->get_head_block_num())("ep", state.endpoint));
    }

    // Update peer's expected_next_block regardless of outcome so the
    // sync state stays consistent with this peer's view.
    state.expected_next_block = std::max(state.expected_next_block, block_num + 1);

    record_packet_result(peer, true);

    // Single-block fallback continuation: when range_fallback_mode is
    // set (range deserialization failed), keep requesting blocks one
    // at a time instead of switching to range requests.
    if (state.range_fallback_mode && _node_status == DLT_NODE_STATUS_SYNC) {
        if (reply.next_available > 0) {
            dlt_get_block_message next_req;
            next_req.block_num = reply.next_available;
            next_req.prev_block_id = _delegate->get_head_block_id();
            send_message(peer, message(next_req));
        } else if (reply.is_last) {
            // Caught up to this peer — use check_sync_catchup() instead of
            // transition_to_forward() directly so we don't enter FORWARD when
            // no block was actually applied (e.g. all ALREADY_KNOWN replies).
            state.range_fallback_mode = false;
            check_sync_catchup();
        }
    }
}

void dlt_p2p_node::on_dlt_not_available(peer_id peer, const dlt_not_available_message& msg) {
    auto it = _peer_states.find(peer);
    auto ep = (it != _peer_states.end()) ? std::string(it->second.endpoint) : std::to_string(peer);
    ilog(DLT_LOG_ORANGE "Peer ${ep} doesn't have block #${n}" DLT_LOG_RESET,
         ("ep", ep)("n", msg.block_num));
    record_packet_result(peer, true);
}

void dlt_p2p_node::on_dlt_fork_status(peer_id peer, const dlt_fork_status_message& msg) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;
    auto& state = it->second;

    // Track what the peer's node_status was before this update, so we can
    // detect a SYNC→FORWARD transition and react to it.
    uint8_t prev_node_status = state.peer_node_status;

    state.peer_fork_status = msg.fork_status;
    state.peer_head_id = msg.head_block_id;
    state.peer_head_num = msg.head_block_num;
    state.peer_lib_id = msg.lib_block_id;
    state.peer_lib_num = msg.lib_block_num;
    state.peer_dlt_earliest = msg.dlt_earliest_block;
    state.peer_dlt_latest = msg.dlt_latest_block;
    state.peer_node_status = msg.node_status;
    refresh_peer_lib_cache();  // the peer just moved its claim; the master gate reads this

    // When a peer transitions from SYNC to FORWARD (or is already FORWARD)
    // and we haven't enabled exchange with it yet, re-evaluate. The peer
    // just finished syncing — its head block may now be within our known
    // chain, meaning we should enable block/transaction exchange.
    if (!state.exchange_enabled &&
        msg.node_status == DLT_NODE_STATUS_FORWARD &&
        prev_node_status == DLT_NODE_STATUS_SYNC &&
        state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE &&
        msg.head_block_num > 0 && _delegate) {
        if (_delegate->is_block_known(msg.head_block_id)) {
            ilog(DLT_LOG_GREEN "Peer ${ep} transitioned to FORWARD, re-enabling exchange (head #${hn} now recognized)" DLT_LOG_RESET,
                 ("ep", state.endpoint)("hn", msg.head_block_num));
            state.exchange_enabled = true;
            state.fork_alignment = true;
        }
    }

    // Also update _highest_seen_block_num for gap detection (P37)
    if (msg.head_block_num > _highest_seen_block_num) {
        _highest_seen_block_num = msg.head_block_num;
    }

    record_packet_result(peer, true);
}

// ── Peer exchange handlers ───────────────────────────────────────────

void dlt_p2p_node::on_dlt_peer_exchange_request(peer_id peer, const dlt_peer_exchange_request&) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;
    auto& state = it->second;

    if (_isolated_peers) {
        send_message(peer, message(dlt_peer_exchange_reply{}));
        return;
    }

    // Rate-limit check (sliding window: 3 requests per 5 min)
    if (state.is_peer_exchange_rate_limited()) {
        send_message(peer, message(dlt_peer_exchange_rate_limited{state.peer_exchange_wait_seconds()}));
        return;
    }

    state.record_peer_exchange_request();

    // Step 1: collect all eligible candidates (no subnet filter here — the
    // pre-existing check counted same-subnet peers in our entire connection
    // set, which silently excluded whole datacenter clusters from sharing.
    // Subnet diversity is enforced WITHIN the reply below).
    std::vector<peer_id> candidates;
    candidates.reserve(_peer_states.size());
    auto now = fc::time_point::now();
    for (auto& _peer_item : _peer_states) {
        auto& id = _peer_item.first;
        auto& s  = _peer_item.second;
        if (id == peer) continue;
        if (!s.exchange_enabled) continue;
        if (s.lifecycle_state != DLT_PEER_LIFECYCLE_ACTIVE) continue;
        if (s.is_incoming) continue;  // ephemeral source ports are not reconnectable
        if (!is_routable_endpoint(s.endpoint)) continue;  // loopback/LAN: meaningless off this host
        if (s.connected_since == fc::time_point()) continue;
        auto uptime = (now - s.connected_since).count() / 1000000;
        if (uptime < _peer_exchange_min_uptime_sec) continue;
        candidates.push_back(id);
    }

    // Step 2: shuffle so every eligible peer has a chance to propagate.
    // Without this, std::map iteration order (peer_id, monotonically
    // increasing) means the same N oldest peers are shared to every
    // requester forever and newer peers are starved of discovery.
    thread_local std::mt19937 share_rng(
        std::hash<std::thread::id>{}(std::this_thread::get_id())
        ^ uint32_t(fc::time_point::now().sec_since_epoch()));
    std::shuffle(candidates.begin(), candidates.end(), share_rng);

    // Step 3: build the reply, capping per-/24 within the reply itself.
    dlt_peer_exchange_reply reply;
    std::map<uint32_t /*subnet_24*/, uint32_t> per_subnet_in_reply;
    for (auto id : candidates) {
        auto& s = _peer_states[id];
        uint32_t subnet24 = static_cast<uint32_t>(s.endpoint.get_address()) >> 8;
        if (per_subnet_in_reply[subnet24] >= _peer_exchange_max_per_subnet) continue;

        dlt_peer_endpoint_info info;
        info.endpoint = s.endpoint;
        info.node_id  = s.node_id;
        reply.peers.push_back(info);
        ++per_subnet_in_reply[subnet24];

        if (reply.peers.size() >= _peer_exchange_max_per_reply) break;
    }

    send_message(peer, message(reply));
    record_packet_result(peer, true);
}

void dlt_p2p_node::on_dlt_peer_exchange_reply(peer_id peer, const dlt_peer_exchange_reply& reply) {
    if (_isolated_peers) return;
    // Only an answer to our own request, and no more entries than we would send ourselves:
    // every new endpoint below is remembered and dialed, so an unsolicited 2 MB reply was
    // ~50k connect attempts to addresses of the sender's choice.
    auto sender = _peer_states.find(peer);
    // Dropped without a strike: two of our requests may cross one reply.
    if (sender == _peer_states.end() || !sender->second.peer_exchange_reply_pending) return;
    sender->second.peer_exchange_reply_pending = false;

    auto now = fc::time_point::now();
    uint32_t taken = 0;
    for (auto& info : reply.peers) {
        if (taken++ >= _peer_exchange_max_per_reply) break;
        // Filter out self by node_id (NAT-aware: same public IP, different node)
        if (info.node_id == _node_id) continue;

        // Never adopt an endpoint that only means something on the sender's
        // host — 127.0.0.1:2001 from a peer running a local pair would make us
        // dial our OWN listener.  Peers still running the unfiltered code keep
        // gossiping these, so the adopt side must reject them too.  Explicitly
        // configured seeds are unaffected: they never pass through here.
        if (!is_routable_endpoint(info.endpoint)) continue;

        // _known_peers is keyed on endpoint only.  If we already have this
        // endpoint, just refresh metadata (last_seen + best-effort node_id)
        // and skip starting a new connection — connect_to_peer() handles
        // reconnection of DISCONNECTED entries via periodic_reconnect_check.
        dlt_known_peer kp;
        kp.endpoint = info.endpoint;
        kp.node_id = info.node_id;
        kp.last_seen = now;

        auto it = _known_peers.find(kp);
        if (it != _known_peers.end()) {
            // Refresh mutable metadata in place — endpoint (the key) is unchanged.
            it->last_seen = now;
            if (info.node_id != node_id_t()) {
                it->node_id = info.node_id;
            }
            continue;
        }

        // New endpoint — apply subnet diversity check before adopting.
        if (count_peers_in_subnet(info.endpoint.get_address()) >= _peer_exchange_max_per_subnet) continue;

        _known_peers.insert(kp);

        if (_connections.size() < _max_connections) {
            connect_to_peer(info.endpoint);
        }
    }
    record_packet_result(peer, true);
}

void dlt_p2p_node::on_dlt_peer_exchange_rate_limited(peer_id peer, const dlt_peer_exchange_rate_limited& msg) {
    auto it = _peer_states.find(peer);
    auto ep = (it != _peer_states.end()) ? std::string(it->second.endpoint) : std::to_string(peer);
    dlog(DLT_LOG_DGRAY "Peer ${ep} rate-limited our exchange request, wait ${w}s" DLT_LOG_RESET,
         ("ep", ep)("w", msg.wait_seconds));

    // Record the rate-limit locally so periodic_peer_exchange() stops
    // sending requests to this peer until the window expires.
    if (it != _peer_states.end()) {
        it->second.peer_exchange_request_count = dlt_peer_state::PEER_EXCHANGE_MAX_REQUESTS;
        it->second.peer_exchange_window_start = fc::time_point::now();
    }

    record_packet_result(peer, true);
}

// ── Transaction handler ──────────────────────────────────────────────

void dlt_p2p_node::on_dlt_transaction(peer_id peer, const dlt_transaction_message& msg) {
    auto it = _peer_states.find(peer);
    auto ep = (it != _peer_states.end()) ? std::string(it->second.endpoint) : std::to_string(peer);

    bool accepted = add_to_mempool(msg.trx, /*from_peer=*/true, peer);
    if (!accepted) {
        // Dedup or validation failure — already in mempool or invalid TaPoS/expiry/size
        dlog(DLT_LOG_DGRAY "Transaction ${id} from peer ${ep} rejected by mempool" DLT_LOG_RESET,
             ("id", msg.trx.id())("ep", ep));
        return;
    }

    dlog(DLT_LOG_DGRAY "Got transaction ${id} from peer ${ep}" DLT_LOG_RESET,
         ("id", msg.trx.id())("ep", ep));

    // Push to chain database so the local witness can include it in a block.
    // Without this, P2P-received transactions only exist in the P2P mempool
    // and never enter the chain's pending transaction queue.
    if (_delegate) {
        bool chain_accepted = _delegate->accept_transaction(msg.trx);
        if (!chain_accepted) {
            dlog(DLT_LOG_DGRAY "Transaction ${id} from peer ${ep} rejected by chain (already known or invalid)" DLT_LOG_RESET,
                 ("id", msg.trx.id())("ep", ep));
        }
    }
}

void dlt_p2p_node::on_dlt_soft_ban(peer_id peer, const dlt_soft_ban_message& msg) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;

    ilog(DLT_LOG_ORANGE "Peer ${ep} soft-banned us for ${d}s (reason: ${r})" DLT_LOG_RESET,
         ("ep", it->second.endpoint)("d", msg.ban_duration_sec)("r", msg.reason));

    // Enter BANNED state with the duration specified by the remote peer
    it->second.lifecycle_state = DLT_PEER_LIFECYCLE_BANNED;
    it->second.state_entered_time = fc::time_point::now();
    it->second.ban_reason = "remote: " + msg.reason;
    it->second.ban_duration_sec = msg.ban_duration_sec;
    it->second.reconnect_backoff_sec = msg.ban_duration_sec;
    it->second.next_reconnect_attempt = fc::time_point::now() + fc::seconds(msg.ban_duration_sec);

    // Close connection — stop sending data to the peer that banned us
    auto conn_it = _connections.find(peer);
    if (conn_it != _connections.end()) {
        try { if (conn_it->second) conn_it->second->close(); } catch (...) {}
        _connections.erase(conn_it);
    }
}

// ── Gap fill handlers (exchange-only) ─────────────────────────────────

void dlt_p2p_node::on_dlt_gap_fill_request(peer_id peer, const dlt_gap_fill_request& req) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;

    // P39 fix: Accept gap fill requests from any active peer, not just
    // exchange-enabled.  Gap fill is a lightweight read from block_log
    // (same as SYNC range requests), so there's no security reason to
    // restrict it.  This allows newly-FORWARD peers (whose exchange
    // status may not be set yet) to fill gaps immediately.

    // Validate request: limit number of blocks requested
    if (req.block_nums.empty() || req.block_nums.size() > GAP_FILL_MAX_BLOCKS) {
        wlog("Gap fill request from ${ep} has invalid block count (${n})",
             ("ep", it->second.endpoint)("n", req.block_nums.size()));
        record_packet_result(peer, false, true);
        return;
    }

    // Verify requested blocks are within reasonable range of our head
    uint32_t our_head = _delegate->get_head_block_num();
    uint32_t our_earliest = _delegate->get_dlt_earliest_block();
    dlt_gap_fill_reply reply;

    for (uint32_t num : req.block_nums) {
        // Only serve blocks within our DLT log range and not too far from head
        if (num < our_earliest || num > our_head + GAP_FILL_MAX_BLOCKS) continue;
        auto block = _delegate->read_block_by_num(num);
        if (block.valid()) {
            // A reorg can occur between separate reads. Never splice two
            // branches into a consecutive gap-fill response.
            if (!reply.blocks.empty() && num == reply.blocks.back().block_num() + 1 &&
                block->previous != reply.blocks.back().id()) {
                wlog("Gap fill branch changed at #${n}; returning linked prefix", ("n", num));
                break;
            }
            reply.blocks.push_back(std::move(*block));
        }
    }

    if (!reply.blocks.empty()) {
        ilog(DLT_LOG_GREEN "Serving gap fill: ${n} blocks to ${ep}" DLT_LOG_RESET,
             ("n", reply.blocks.size())("ep", it->second.endpoint));
    } else {
        ilog(DLT_LOG_ORANGE "Gap fill request from ${ep}: no blocks available" DLT_LOG_RESET,
             ("ep", it->second.endpoint));
    }
    // Always send the reply, even when empty: the requester clears
    // _gap_fill_in_progress on receipt and can switch peer/strategy
    // immediately, instead of waiting GAP_FILL_TIMEOUT_SEC for a stuck
    // request to time out and then retrying the same peer in a loop.
    send_message(peer, message(reply));

    record_packet_result(peer, true);
}

void dlt_p2p_node::on_dlt_gap_fill_reply(peer_id peer, const dlt_gap_fill_reply& reply) {
    if (_block_processing_paused) return;

    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;

    _gap_fill_in_progress = false;
    _gap_fill_start_time = fc::time_point();

    if (reply.blocks.empty()) {
        ilog(DLT_LOG_ORANGE "Gap fill reply from ${ep}: no blocks" DLT_LOG_RESET,
             ("ep", it->second.endpoint));
        record_packet_result(peer, true);
        return;
    }

    ilog(DLT_LOG_GREEN "Gap fill: received ${n} blocks from ${ep}" DLT_LOG_RESET,
         ("n", reply.blocks.size())("ep", it->second.endpoint));

    // Apply received blocks via normal accept_block flow
    bool any_applied = false;
    for (const auto& block : reply.blocks) {
        if (_block_processing_paused) break;

        dlt_block_accept_result result;
        try {
            result = call_accept_block(block, /*sync_mode=*/false);
        } catch (const graphene::network::deferred_resize_exception&) {
            wlog("Deferred resize during gap fill, stopping");
            break;
        }

        if (result == dlt_block_accept_result::ACCEPTED) {
            any_applied = true;
            _last_block_received_time = fc::time_point::now();
            _last_network_block_time = fc::time_point::now();

            ilog(DLT_LOG_BWHITE "Got block #${n} with ${tx} transaction(s) validated by " DLT_LOG_YELLOW "${w}" DLT_LOG_BWHITE " [${ep}] (gap fill)" DLT_LOG_RESET,
                 ("n", block.block_num())("tx", block.transactions.size())
                 ("w", block.validator)("ep", it->second.endpoint));

            on_block_applied(block, /*caused_fork_switch=*/false);

            // P25 fix: enable exchange after accepting block from non-exchange peer
            if (!it->second.exchange_enabled) {
                ilog(DLT_LOG_GREEN "Enabling exchange for peer ${ep} after gap fill block #${n}" DLT_LOG_RESET,
                     ("ep", it->second.endpoint)("n", block.block_num()));
                it->second.exchange_enabled = true;
                it->second.fork_alignment = true;
            }
        } else if (result == dlt_block_accept_result::ALREADY_KNOWN) {
            dlog(DLT_LOG_DGRAY "Gap fill block #${n} already on chain" DLT_LOG_RESET,
                 ("n", block.block_num()));
        } else if (result == dlt_block_accept_result::FORK_DB_ONLY) {
            dlog("Gap fill block #${n} stored in fork_db", ("n", block.block_num()));
        } else if (result == dlt_block_accept_result::DEAD_FORK) {
            // P69 fix: If the peer has a longer chain our locally produced blocks
            // (e.g. emergency witness blocks) are on the losing fork — the dead-fork
            // block is the peer's legitimate version of that slot.  Re-sync from LIB
            // so fork_db can reconnect the winning chain.  Only ban when the peer's
            // chain is shorter-or-equal (the genuine misbehavior case).
            uint32_t our_head_now   = _delegate->get_head_block_num();
            uint32_t peer_latest    = std::max(it->second.peer_dlt_latest, it->second.peer_head_num);
            if (peer_latest > our_head_now) {
                uint32_t our_lib = _delegate->get_lib_block_num();
                wlog(DLT_LOG_ORANGE "Gap fill: dead-fork block #${n} from peer ${ep} (peer=#${p} > our head #${h})"
                     " — our fork is losing, next gap fill will start from LIB #${lib}" DLT_LOG_RESET,
                     ("n", block.block_num())("ep", it->second.endpoint)("p", peer_latest)
                     ("h", our_head_now)("lib", our_lib));
                // Set override so request_gap_fill() starts from LIB on the
                // next call: blocks from LIB include the divergence point and
                // land in fork_db as FORK_DB_ONLY, allowing a fork switch once
                // the majority chain reaches sufficient length.
                if (our_lib > 0 && our_lib < our_head_now) {
                    _gap_fill_fork_override_start = our_lib;
                }
                transition_to_sync();
                request_blocks_from_peer(peer);
            } else {
                wlog(DLT_LOG_RED "Gap fill: peer ${ep} sent dead-fork block #${n}" DLT_LOG_RESET,
                     ("ep", it->second.endpoint)("n", block.block_num()));
                soft_ban_peer(peer, "dead-fork block in gap fill");
            }
            break;
        } else {
            wlog(DLT_LOG_RED "Gap fill: rejected block #${n} from ${ep}" DLT_LOG_RESET,
                 ("n", block.block_num())("ep", it->second.endpoint));
            // Monotonic total (never reset) — see note at the other rejection site.
            _gap_rejected_total++;
            // Track rejected blocks to prevent infinite retry loop
            if (block.block_num() == _gap_rejected_block_num) {
                _gap_rejected_count++;
            } else {
                _gap_rejected_block_num = block.block_num();
                _gap_rejected_count = 1;
            }
            if (_gap_rejected_count >= GAP_REJECT_MAX_RETRIES) {
                elog(DLT_LOG_RED "Gap fill: block #${n} rejected ${c} times — blacklisting for ${t}s "
                     "(validator key likely invalid on this fork)" DLT_LOG_RESET,
                     ("n", block.block_num())("c", _gap_rejected_count)("t", GAP_REJECT_BLACKLIST_SEC));
                _gap_rejected_blacklist_until = fc::time_point::now() + fc::seconds(GAP_REJECT_BLACKLIST_SEC);
                _gap_rejected_count = 0;
                _gap_rejected_block_num = 0;
            }
        }
    }

    // A non-empty gap fill reply means the peer served us faithfully.
    // DEAD_FORK already calls soft_ban_peer() directly (above).
    // REJECTED blocks are tracked by _gap_rejected_count / blacklist.
    // Penalising here for FORK_DB_ONLY/ALREADY_KNOWN is a false positive
    // that causes the slave to ban a good peer after 10 rounds where all
    // blocks land in fork_db or are already known (p57 mutual-ban fix).
    record_packet_result(peer, true);
}

void dlt_p2p_node::request_gap_fill() {
    if (!_delegate) return;

    // P37 fix: timeout stale _gap_fill_in_progress.  If the peer
    // we asked disconnected or is slow, the flag gets stuck and
    // blocks all future gap fill attempts forever.
    if (_gap_fill_in_progress) {
        if (_gap_fill_start_time != fc::time_point()) {
            auto elapsed = fc::time_point::now() - _gap_fill_start_time;
            if (elapsed.count() > GAP_FILL_TIMEOUT_SEC * 1000000) {
                wlog("Gap fill timed out after ${t}s, resetting", ("t", GAP_FILL_TIMEOUT_SEC));
                _gap_fill_in_progress = false;
            } else {
                return;  // still waiting for reply
            }
        } else {
            return;  // in progress but no start time (shouldn't happen)
        }
    }

    // Cooldown: don't spam gap fill requests
    if (_last_gap_fill_time != fc::time_point()) {
        auto elapsed = fc::time_point::now() - _last_gap_fill_time;
        if (elapsed.count() < GAP_FILL_COOLDOWN_SEC * 1000000) return;
    }

    // Blacklist: if a block was permanently rejected (e.g. null witness key),
    // don't keep requesting it in a tight loop.
    if (_gap_rejected_blacklist_until != fc::time_point()) {
        if (fc::time_point::now() < _gap_rejected_blacklist_until) {
            return;
        }
        _gap_rejected_blacklist_until = fc::time_point();  // blacklist expired
    }

    uint32_t our_head = _delegate->get_head_block_num();
    if (our_head == 0) return;

    // Fork-losing override: when on_dlt_gap_fill_repl detected that our fork
    // is losing (dead-fork block, peer is ahead), it sets this to our LIB.
    // Starting from LIB instead of our_head ensures the request covers the
    // divergence point; the majority-chain blocks land in fork_db as
    // FORK_DB_ONLY and eventually trigger a fork switch.  One-shot: cleared
    // after use so normal gap fill resumes from our_head on subsequent calls.
    if (_gap_fill_fork_override_start > 0 && _gap_fill_fork_override_start < our_head) {
        ilog(DLT_LOG_ORANGE "Gap fill fork override: starting from LIB #${lib} instead of head #${h} to find majority chain divergence" DLT_LOG_RESET,
             ("lib", _gap_fill_fork_override_start)("h", our_head));
        our_head = _gap_fill_fork_override_start;
    }
    _gap_fill_fork_override_start = 0;

    // Gap fill works in both FORWARD and SYNC modes.
    // In SYNC mode, when request_blocks_from_peer() can't bridge a gap
    // (blocks below the syncing peer's DLT range), gap fill provides an
    // alternative path by asking exchange-enabled peers for specific blocks.

    // P37 fix: Use _highest_seen_block_num as the upper bound for
    // gap detection, NOT just peer_head_num.  When broadcast blocks
    // arrive from peers whose peer_head_num is stale (not updated
    // since the last hello exchange), the old code saw no peer with
    // head > our_head and silently returned — the gap grew forever.
    //
    // _highest_seen_block_num is updated whenever we receive any
    // block with a higher number, so it reflects reality even when
    // peer_head_num hasn't caught up.
    //
    // P39 fix: Prefer exchange-enabled peers (they're confirmed on our
    // fork), but fall back to ANY active or syncing peer.  The serving side
    // validates the request independently — refusing if not exchange-enabled.
    // Requiring exchange_enabled on the requesting side was too strict:
    // right after SYNC→FORWARD transition, no peer may have exchange=true
    // yet, causing gap fill to silently fail and the gap to grow forever.
    uint32_t max_peer_head = our_head;
    peer_id best_peer = INVALID_PEER_ID;
    peer_id any_active_peer = INVALID_PEER_ID;  // P39 fallback
    for (const auto& _pi : _peer_states) {
        const auto& state = _pi.second;
        // Include SYNCING peers — in SYNC mode the best candidate
        // may be in SYNCING lifecycle (set by request_blocks_from_peer).
        if (state.lifecycle_state != DLT_PEER_LIFECYCLE_ACTIVE &&
            state.lifecycle_state != DLT_PEER_LIFECYCLE_SYNCING) continue;
        // Skip peers whose DLT log explicitly starts after the first block we
        // need (our_head + 1). They will always return an empty reply, wasting
        // the 15s gap-fill timeout each round.
        // peer_dlt_earliest == 0 means unknown — still worth trying (p57 fix).
        bool can_serve_gap = (state.peer_dlt_earliest == 0 ||
                              state.peer_dlt_earliest <= our_head + 1);
        // Track any active/syncing peer that can serve our gap as fallback
        if (can_serve_gap && any_active_peer == INVALID_PEER_ID &&
            state.peer_head_num > our_head) {
            any_active_peer = _pi.first;
        }
        if (!state.exchange_enabled) continue;
        if (can_serve_gap && state.peer_head_num > max_peer_head) {
            max_peer_head = state.peer_head_num;
            best_peer = _pi.first;
        }
    }

    // If no peer reports a higher head, use _highest_seen_block_num
    // as the gap ceiling.  This covers the case where we're receiving
    // broadcast blocks from peers with stale peer_head_num.
    uint32_t gap_ceiling = std::max(max_peer_head, _highest_seen_block_num);

    if (gap_ceiling <= our_head) return;  // truly no gap

    uint32_t gap = gap_ceiling - our_head;

    // For large gaps, request only the first GAP_FILL_MAX_BLOCKS blocks.
    // Subsequent chunks will be requested on the next periodic call
    // after this chunk completes or times out.
    //
    // Include our_head to detect competing fork at our tip (same logic as
    // P49 fix in request_blocks_from_peer). If our witness produced a block
    // at our_head that the network rejected, the peer's version is needed
    // so fork_db can link subsequent blocks. If it's the same as ours,
    // accept_block returns ALREADY_KNOWN with no side effects.
    uint32_t request_ceiling = std::min(gap_ceiling, our_head + GAP_FILL_MAX_BLOCKS - 1);

    // Build request for the missing blocks (capped to chunk size)
    dlt_gap_fill_request req;
    for (uint32_t n = our_head; n <= request_ceiling; ++n) {
        req.block_nums.push_back(n);
    }

    ilog(DLT_LOG_GREEN "Requesting gap fill for blocks ${s}-${e} (${n} blocks, total_gap=${g}) (highest_seen=${hs})" DLT_LOG_RESET,
         ("s", our_head)("e", request_ceiling)("n", req.block_nums.size())("g", gap)("hs", _highest_seen_block_num));

    _gap_fill_in_progress = true;
    _gap_fill_start_time = fc::time_point::now();
    _last_gap_fill_time = fc::time_point::now();

    // Send to the best exchange-enabled peer (the one with highest head)
    if (best_peer != INVALID_PEER_ID) {
        send_message(best_peer, message(req));
    } else if (any_active_peer != INVALID_PEER_ID) {
        // P39 fix: No exchange-enabled peer, but we have an active peer
        // with a higher head.  Try it — the serving side will validate
        // and refuse if not allowed.
        auto& peer_state = _peer_states[any_active_peer];
        ilog(DLT_LOG_ORANGE "Gap fill: no exchange-enabled peer, trying active peer ${ep} (peer_head=#${ph}, exchange=${ex})" DLT_LOG_RESET,
             ("ep", peer_state.endpoint)("ph", peer_state.peer_head_num)("ex", peer_state.exchange_enabled));
        send_message(any_active_peer, message(req));
    } else {
        // No peer with a higher head is available for gap fill.
        // Do NOT transition to SYNC — without a peer ahead of us,
        // request_blocks_from_peer() would immediately see all peers
        // as "caught up" and call transition_to_forward(), producing
        // rapid SYNC→FORWARD oscillation.  Instead, just log and let
        // the periodic task retry when new peers connect or existing
        // peers advance their head.
        wlog("Gap fill: no peer available with higher head — waiting for peers");
        _gap_fill_in_progress = false;
        _gap_fill_start_time = fc::time_point();
    }
}

// ── Broadcast methods ────────────────────────────────────────────────

void dlt_p2p_node::broadcast_block(const signed_block& block) {
    dlt_block_reply_message reply;
    reply.block = block;
    reply.next_available = 0;
    reply.is_last = true;
    send_to_all_our_fork_peers(message(reply), INVALID_PEER_ID, block.id());

    // Track our own block application: clean mempool of included
    // transactions, advance fork state, and update all peers'
    // expected_next_block so the next incoming block from any peer
    // is not falsely flagged as "out of order".
    on_block_applied(block, /*caused_fork_switch=*/false);
}

void dlt_p2p_node::broadcast_block_post_validation(
    const block_id_type& block_id,
    const std::string& witness_account,
    const signature_type& validator_signature,
    uint32_t round) {
    // The signature is a block vote (block_vote_digest; round = slot of the
    // block) made by the validator plugin. Until the DLT redesign is fully QC-aware it travels as
    // dlt_block_vote_message; before this the call sent a fork_status and the
    // signature never left the node, so LIB fell back to the producer rule.
    dlt_block_vote_message msg;
    msg.block_num = graphene::protocol::block_header::num_from_id(block_id);
    msg.block_id = block_id;
    msg.round = round;
    msg.validator = witness_account;
    msg.signature = validator_signature;
    // A re-send of our own vote (the validator retries until a QC forms) would
    // die in the relay dedup and in the pool's one-vote-per-round check, so it
    // goes straight to the peers. Peers that already have it drop it there.
    const auto key = fc::sha256::hash(fc::raw::pack(msg));
    const auto now = fc::time_point::now();
    if (_local_block_votes_seen.contains(key, now)) {
        gossip_to_capable(message(msg), DLT_CAP_BLOCK_VOTE, INVALID_PEER_ID);
        return;
    }
    if (_block_votes_seen.contains(key, now)) {
        _local_block_votes_seen.insert(key, now);
        gossip_to_capable(message(msg), DLT_CAP_BLOCK_VOTE, INVALID_PEER_ID);
        return;
    }
    process_block_vote(msg, INVALID_PEER_ID);
}

void dlt_p2p_node::on_dlt_block_vote(peer_id peer, const dlt_block_vote_message& msg) {
    process_block_vote(msg, peer);
}

void dlt_p2p_node::process_block_vote(const dlt_block_vote_message& msg, peer_id from) {
    const auto now = fc::time_point::now();
    if (msg.validator.empty() || msg.validator.size() > CHAIN_MAX_ACCOUNT_NAME_LENGTH ||
        msg.block_num == 0 || graphene::protocol::block_header::num_from_id(msg.block_id) != msg.block_num) {
        if (from != INVALID_PEER_ID) record_packet_result(from, false, true);
        return;
    }
    const auto key = fc::sha256::hash(fc::raw::pack(msg));
    if (_block_votes_seen.contains(key, now)) return;

    // Verification lives in the chain: scheduled validator + signature over
    // block_vote_digest. An invalid vote is neither counted nor relayed, so a
    // peer cannot use us to amplify garbage.
    if (!_delegate || !_delegate->accept_block_vote(msg)) {
        if (from != INVALID_PEER_ID) {
            dlog(DLT_LOG_DGRAY "Block vote #${n} by ${v} from peer ${p} not accepted" DLT_LOG_RESET,
                 ("n", msg.block_num)("v", msg.validator)("p", from));
        }
        return;
    }

    _block_votes_seen.insert(key, now);
    // Socket writes may yield to remote traffic. Enrol accepted local retries
    // before gossip, while the accepted hash cannot yet have been evicted.
    if (from == INVALID_PEER_ID) _local_block_votes_seen.insert(key, now);
    // Gossip to capable fork peers only: a peer without DLT_CAP_BLOCK_VOTE
    // would score the message as an unknown packet against us.
    gossip_to_capable(message(msg), DLT_CAP_BLOCK_VOTE, from);
}

void dlt_p2p_node::gossip_to_capable(const message& out, uint32_t cap, peer_id from) {
    std::set<node_id_t> sent_to_node_ids;
    static const node_id_t zero_id;
    std::vector<peer_id> targets;
    for (const auto& item : _peer_states) {
        const auto& st = item.second;
        if (item.first == from) continue;
        if (st.lifecycle_state != DLT_PEER_LIFECYCLE_ACTIVE || !st.exchange_enabled) continue;
        if (!(st.peer_capabilities & cap)) continue;
        if (st.node_id != zero_id && !sent_to_node_ids.insert(st.node_id).second) continue;
        targets.push_back(item.first);
    }
    for (auto id : targets) send_message(id, out);
}

void dlt_p2p_node::broadcast_timeout_vote(uint32_t round, uint32_t high_qc_round,
                                          const std::string& validator, const signature_type& signature) {
    dlt_timeout_vote_message msg;
    msg.round = round;
    msg.high_qc_round = high_qc_round;
    msg.validator = validator;
    msg.signature = signature;
    process_timeout_vote(msg, INVALID_PEER_ID);
}

void dlt_p2p_node::on_dlt_timeout_vote(peer_id peer, const dlt_timeout_vote_message& msg) {
    process_timeout_vote(msg, peer);
}

void dlt_p2p_node::broadcast_timeout_vote_v2(uint32_t round, uint32_t high_qc_round,
                                             const block_id_type& high_qc_block_id,
                                             const std::string& validator, const signature_type& signature) {
    dlt_timeout_vote_v2_message msg;
    msg.round = round;
    msg.high_qc_round = high_qc_round;
    msg.high_qc_block_id = high_qc_block_id;
    msg.validator = validator;
    msg.signature = signature;
    process_timeout_vote_v2(msg, INVALID_PEER_ID);
}

void dlt_p2p_node::on_dlt_timeout_vote_v2(peer_id peer, const dlt_timeout_vote_v2_message& msg) {
    process_timeout_vote_v2(msg, peer);
}

void dlt_p2p_node::process_timeout_vote_v2(const dlt_timeout_vote_v2_message& msg, peer_id from) {
    const auto now = fc::time_point::now();
    if (msg.validator.empty() || msg.validator.size() > CHAIN_MAX_ACCOUNT_NAME_LENGTH) {
        if (from != INVALID_PEER_ID) record_packet_result(from, false, true);
        return;
    }
    // The v2 struct is a superset of v1, so the dedup key differs from the v1 key of the
    // same (round, validator) -- deliberate: those are different claims under different
    // digests, and the chain decides which one it can use.
    const auto key = fc::sha256::hash(fc::raw::pack(msg));
    if (_timeout_votes_seen.contains(key, now)) return;

    if (!_delegate || !_delegate->accept_timeout_vote_v2(msg)) {
        if (from != INVALID_PEER_ID) {
            dlog(DLT_LOG_DGRAY "Timeout vote v2 r${r} by ${v} from peer ${p} not accepted" DLT_LOG_RESET,
                 ("r", msg.round)("v", msg.validator)("p", from));
        }
        return;
    }
    _timeout_votes_seen.insert(key, now);
    // Only peers that advertise the capability: an older node cannot parse this struct.
    gossip_to_capable(message(msg), DLT_CAP_TIMEOUT_VOTE_V2, from);
}

void dlt_p2p_node::process_timeout_vote(const dlt_timeout_vote_message& msg, peer_id from) {
    const auto now = fc::time_point::now();
    if (msg.validator.empty() || msg.validator.size() > CHAIN_MAX_ACCOUNT_NAME_LENGTH) {
        if (from != INVALID_PEER_ID) record_packet_result(from, false, true);
        return;
    }
    const auto key = fc::sha256::hash(fc::raw::pack(msg));
    if (_timeout_votes_seen.contains(key, now)) return;

    // Invalid votes are neither counted nor relayed (no amplification).
    if (!_delegate || !_delegate->accept_timeout_vote(msg)) {
        if (from != INVALID_PEER_ID) {
            dlog(DLT_LOG_DGRAY "Timeout vote r${r} by ${v} from peer ${p} not accepted" DLT_LOG_RESET,
                 ("r", msg.round)("v", msg.validator)("p", from));
        }
        return;
    }
    _timeout_votes_seen.insert(key, now);
    gossip_to_capable(message(msg), DLT_CAP_TIMEOUT_VOTE, from);
}

void dlt_p2p_node::broadcast_block_qc(const graphene::protocol::block_qc_certificate& cert) {
    if (cert.block_num == 0 || cert.signatures.empty()) return;
    dlt_block_qc_message msg;
    msg.cert = cert;
    // Straight to the capable peers: a QC we keep re-sending must reach a node that
    // restarted and forgot it, and that node's relay dedup is not our business here.
    gossip_to_capable(message(msg), DLT_CAP_BLOCK_QC, INVALID_PEER_ID);
}

void dlt_p2p_node::on_dlt_block_qc(peer_id peer, const dlt_block_qc_message& msg) {
    process_block_qc(msg, peer);
}

void dlt_p2p_node::process_block_qc(const dlt_block_qc_message& incoming, peer_id from) {
    auto msg = incoming; // The delegate strips signatures it cannot verify before relay.
    const auto now = fc::time_point::now();
    // Cheap shape checks before the (much dearer) signature verification in the chain.
    const auto& cert = msg.cert;
    if (cert.block_num == 0 || cert.signatures.empty() ||
        graphene::protocol::block_header::num_from_id(cert.block_id) != cert.block_num) {
        if (from != INVALID_PEER_ID) record_packet_result(from, false, true);
        return;
    }
    const auto key = fc::sha256::hash(fc::raw::pack(msg));
    if (_block_qcs_seen.contains(key, now)) return;

    // Only a certificate every signature of which verifies locally is kept or relayed:
    // a peer cannot use us to amplify a made-up QC.
    if (!_delegate || !_delegate->accept_block_qc(msg)) {
        if (from != INVALID_PEER_ID) {
            dlog(DLT_LOG_DGRAY "QC for #${n} round ${r} from peer ${p} not accepted" DLT_LOG_RESET,
                 ("n", cert.block_num)("r", cert.round)("p", from));
        }
        return;
    }
    const auto verified_key = fc::sha256::hash(fc::raw::pack(msg));
    _block_qcs_seen.insert(key, now);
    if (_block_qcs_seen.contains(verified_key, now) && verified_key != key) return;
    _block_qcs_seen.insert(verified_key, now);
    gossip_to_capable(message(msg), DLT_CAP_BLOCK_QC, from);
}

void dlt_p2p_node::broadcast_transaction(const signed_transaction& trx) {
    add_to_mempool(trx, /*from_peer=*/false, INVALID_PEER_ID);
    dlt_transaction_message msg;
    msg.trx = trx;
    dlog(DLT_LOG_DGRAY "Broadcasting transaction ${id} to fork peers" DLT_LOG_RESET,
         ("id", trx.id()));
    send_to_all_our_fork_peers(message(msg));
}

void dlt_p2p_node::broadcast_chain_status() {
    if (!_delegate || !_thread || !_running) return;
    auto hello = build_hello_message();
    dlt_fork_status_message msg;
    msg.fork_status = _fork_status;
    msg.head_block_id = hello.head_block_id;
    msg.head_block_num = hello.head_block_num;
    msg.lib_block_id = hello.lib_block_id;
    msg.lib_block_num = hello.lib_block_num;
    msg.dlt_earliest_block = hello.dlt_earliest_block;
    msg.dlt_latest_block = hello.dlt_latest_block;
    msg.node_status = hello.node_status;
    // Unlike blocks and transactions, status must also reach an ACTIVE peer
    // whose fork is not currently aligned: that is exactly the peer which
    // needs to learn that our LIB has advanced. Collect first because a failed
    // send can disconnect and erase a peer.
    std::vector<peer_id> targets;
    for (const auto& item : _peer_states)
        if (item.second.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE)
            targets.push_back(item.first);
    // A slow socket must not hold the periodic watchdog fiber or prevent other
    // peers from receiving status. The in-flight set bounds this to one task
    // per peer; completed futures are pruned before the next broadcast.
    for (auto it = _status_send_fibers.begin(); it != _status_send_fibers.end(); ) {
        if (!_status_sends_inflight.count(it->first)) it = _status_send_fibers.erase(it);
        else ++it;
    }
    const message frame(msg);
    for (auto id : targets) {
        if (!_status_sends_inflight.insert(id).second) continue;
        try {
            _status_send_fibers[id] = _thread->async([this, id, frame]() {
                struct done {
                    std::set<peer_id>& pending;
                    peer_id id;
                    ~done() { pending.erase(id); }
                } guard{_status_sends_inflight, id};
                if (_running) send_message(id, frame);
            }, "dlt chain status send");
        } catch (...) {
            _status_sends_inflight.erase(id);
            throw;
        }
    }
    // Одна строка на рассылку (интервал 30 с) — это и есть наблюдаемость на стенде с одним узлом:
    // ноль активных пиров больше не означает «нечего измерять», видно, что периодика тикает.
    //
    // УРОВЕНЬ — INFO, а не debug: живой замер 24.11.2026 показал, что при `[logger.default] level = info`
    // (так на тестнете) `dlog` в вывод не попадает ВООБЩЕ, и прибор наблюдаемости молчал, хотя тикал.
    // Дороже одна строка в 30 с, чем «не видно» — это цена той же ошибки, что «лог есть, а читателя нет».
    // БЕЗ локальной переменной: offline-харнесы подменяют ilog на ((void)0), и любая переменная,
    // живущая только ради лога, ловит -Werror=unused-variable (живой прогон CI 24.11.2026). Счётчик
    // читается прямо в аргументах — тогда подмена лога ничего не оставляет «неиспользованным».
    _chain_status_broadcast_count.fetch_add(1, std::memory_order_relaxed);
    ilog("Chain status broadcast #${n}: ${targets} active peer(s), head ${head}",
         ("n", _chain_status_broadcast_count.load(std::memory_order_relaxed))
         ("targets", targets.size())("head", msg.head_block_num));
}

void dlt_p2p_node::periodic_chain_status() {
    // Do not touch the database while a snapshot holds its read lock.
    if (_block_processing_paused || !_delegate) return;
    const auto now = fc::time_point::now();
    if (_last_chain_status_broadcast != fc::time_point() &&
        now >= _last_chain_status_broadcast &&
        (now - _last_chain_status_broadcast).count() <
            int64_t(CHAIN_STATUS_BROADCAST_INTERVAL_SEC) * 1000000LL) return;
    // Also recover after the wall clock moves backwards; otherwise a clock
    // correction could suppress status broadcasts until it catches up.
    _last_chain_status_broadcast = now;
    broadcast_chain_status();
}

// ── State queries ────────────────────────────────────────────────────

uint32_t dlt_p2p_node::get_connection_count() const {
    uint32_t count = 0;
    for (auto& _peer_item : _peer_states) {
            auto& state = _peer_item.second;
        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
            state.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) {
            count++;
        }
    }
    return count;
}

fc::time_point dlt_p2p_node::get_last_network_block_time() const {
    return _last_network_block_time;
}

void dlt_p2p_node::set_block_production(bool producing) {
    _producing_blocks = producing;
}

void dlt_p2p_node::resync_from_lib(bool force_emergency) {
    ilog(DLT_LOG_GREEN "DLT P2P: resync from LIB requested (force_emergency=${f})" DLT_LOG_RESET,
         ("f", force_emergency));

    // Reset fork tracking
    _fork_detected = false;
    _fork_detection_block_num = 0;
    _fork_resolution_state = dlt_fork_resolution_state();
    _fork_status = DLT_FORK_STATUS_NORMAL;

    transition_to_sync();

    // Re-send hello to all peers to get updated chain state
    // P40 fix: collect peers first to avoid iterator invalidation
    // when send_message -> handle_disconnect erases incoming peers.
    auto hello = build_hello_message();
    std::vector<peer_id> targets;
    for (const auto& _peer_item : _peer_states) {
        const auto& state = _peer_item.second;
        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
            state.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) {
            targets.push_back(_peer_item.first);
        }
    }
    for (auto id : targets) {
        send_message(id, message(hello));
        request_blocks_from_peer(id);
    }
}

void dlt_p2p_node::trigger_resync() {
    ilog(DLT_LOG_GREEN "DLT P2P: resync triggered" DLT_LOG_RESET);
    // Re-send hello to all active peers
    // P40 fix: collect peers first to avoid iterator invalidation
    // when send_message -> handle_disconnect erases incoming peers.
    auto hello = build_hello_message();
    std::vector<peer_id> targets;
    for (const auto& _peer_item : _peer_states) {
        const auto& state = _peer_item.second;
        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE) {
            targets.push_back(_peer_item.first);
        }
    }
    for (auto id : targets) {
        send_message(id, message(hello));
    }
}

void dlt_p2p_node::reconnect_seeds() {
    ilog(DLT_LOG_GREEN "DLT P2P: reconnecting seed nodes" DLT_LOG_RESET);
    for (const auto& ep : _seed_nodes) {
        // Reset backoff for seeds
        for (auto& _peer_item : _peer_states) {
            auto& state = _peer_item.second;
            if (state.endpoint == ep) {
                state.reconnect_backoff_sec = dlt_peer_state::INITIAL_RECONNECT_BACKOFF_SEC;
                state.next_reconnect_attempt = fc::time_point();
                break;
            }
        }
        connect_to_peer(ep);
    }
}

void dlt_p2p_node::pause_block_processing() {
    _block_processing_paused = true;
    ilog(DLT_LOG_ORANGE "DLT P2P: block processing paused" DLT_LOG_RESET);
}

void dlt_p2p_node::drain_paused_block_queue() {
    // One owner. The resume fiber and the periodic task both call this, and accepting a
    // block yields: a second caller returns at once, and the owner picks up whatever was
    // queued meanwhile before it lets go.
    if (_paused_queue_draining || _paused_block_queue.empty()) return;
    _paused_queue_draining = true;
    struct release { bool& flag; ~release() { flag = false; } } release_owner{_paused_queue_draining};

    while (!_paused_block_queue.empty() && !_block_processing_paused) {
        std::vector<graphene::protocol::signed_block> batch;
        batch.swap(_paused_block_queue);

        // Sort by block number so blocks are applied in chain order.
        // They may arrive out of order from multiple peers.
        std::sort(batch.begin(), batch.end(),
            [](const graphene::protocol::signed_block& a,
               const graphene::protocol::signed_block& b) {
                return a.block_num() < b.block_num();
            });

        ilog(DLT_LOG_GREEN "Draining ${n} queued blocks from pause" DLT_LOG_RESET,
             ("n", batch.size()));

        for (size_t i = 0; i < batch.size(); ++i) {
            const auto& block = batch[i];
            if (_block_processing_paused) {
                // Re-paused during the drain: the rest waits for the next resume.
                requeue_paused_tail(batch, i);
                return;
            }

            dlt_block_accept_result result;
            try {
                result = call_accept_block(block, false);
            } catch (const graphene::network::deferred_resize_exception&) {
                // This block was not applied; it and the rest wait for the resize. The
                // periodic task drains again while the queue is not empty.
                wlog("Deferred resize on queued block #${n}, stopping drain", ("n", block.block_num()));
                requeue_paused_tail(batch, i);
                return;
            } catch (...) {
                continue;
            }

            if (result == dlt_block_accept_result::ACCEPTED) {
                _last_block_received_time = fc::time_point::now();
                _last_network_block_time = fc::time_point::now();

                ilog(DLT_LOG_BWHITE "Got queued block #${n} with ${tx} transaction(s) by validator ${w}" DLT_LOG_RESET,
                     ("n", block.block_num())("tx", block.transactions.size())("w", block.validator));

                on_block_applied(block, /*caused_fork_switch=*/false);
            }
        }
    }
}

void dlt_p2p_node::requeue_paused_tail(std::vector<graphene::protocol::signed_block>& batch, size_t from) {
    // Ahead of anything queued while we were draining; still under the queue cap, keeping
    // the lowest heights (higher ones are fetched again by sync).
    std::vector<graphene::protocol::signed_block> merged(
        std::make_move_iterator(batch.begin() + from), std::make_move_iterator(batch.end()));
    for (auto& b : _paused_block_queue) merged.push_back(std::move(b));
    if (merged.size() > PAUSED_QUEUE_MAX) {
        std::stable_sort(merged.begin(), merged.end(),
            [](const graphene::protocol::signed_block& a, const graphene::protocol::signed_block& b) {
                return a.block_num() < b.block_num();
            });
        merged.resize(PAUSED_QUEUE_MAX);
    }
    _paused_block_queue.swap(merged);
}

bool dlt_p2p_node::clear_catchup_after_pause_if_caught_up() {
    // A drain in flight holds its blocks in a local batch, so the shared queue looks empty
    // to any other fiber. The flag stays up until the owner is done and nothing is queued:
    // a tail requeued by a deferred resize still needs the periodic drain.
    if (_paused_queue_draining || !_paused_block_queue.empty()) return false;

    uint32_t our_head = _delegate->get_head_block_num();
    for (const auto& _pi : _peer_states) {
        const auto& s = _pi.second;
        if ((s.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
             s.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) &&
            s.peer_head_num > our_head) {
            return false;
        }
    }
    if (_catchup_after_pause.exchange(false)) {
        ilog(DLT_LOG_GREEN "Post-pause catchup complete, no gap remaining (head=#${h})" DLT_LOG_RESET,
             ("h", our_head));
    }
    return true;
}

void dlt_p2p_node::clear_catchup_after_pause_on_forward() {
    // Reaching FORWARD says the peers have nothing more for us, so there is no peer check
    // here. It says nothing about paused blocks we have not applied yet: the validator gates
    // production on this flag, and it must not produce on a head those blocks will replace.
    // The periodic task drains them and then clears the flag.
    if (_paused_queue_draining || !_paused_block_queue.empty()) return;
    if (_catchup_after_pause.exchange(false)) {
        ilog(DLT_LOG_GREEN "Post-pause catchup complete, clearing flag (validator production may resume)" DLT_LOG_RESET);
    }
}

void dlt_p2p_node::run_resume_on_p2p_thread() {
    ilog("DLT P2P: block processing resumed");

    if (!_delegate) return;

    // Drain queued blocks on the P2P thread.
    // _paused_block_queue is P2P-thread-only; accept_block/push_block
    // must run here.
    if (!_paused_block_queue.empty()) {
        if (_thread) {
            _thread->async([this]() {
                drain_paused_block_queue();

                // Gap fill / sync is triggered by periodic_task(), which also clears the flag later.
                if (!clear_catchup_after_pause_if_caught_up()) {
                    ilog(DLT_LOG_ORANGE "Post-pause queue drain not finished or peers still ahead (head=#${h})" DLT_LOG_RESET,
                         ("h", _delegate->get_head_block_num()));
                }
            });
        }
    } else {
        // No queued blocks — send hello to refresh peer info and let
        // periodic_task() decide if a gap exists.
        dlt_hello_message hello = build_hello_message();
        message hello_msg(hello);
        for (auto& _peer_item : _peer_states) {
            auto& state = _peer_item.second;
            if (state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
                state.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) {
                send_message(_peer_item.first, hello_msg);
            }
        }
    }
}

void dlt_p2p_node::resume_block_processing() {
    set_resume_flags();
    run_resume_on_p2p_thread();
}

void dlt_p2p_node::reset_peers_after_recovery() {
    // Called from the P2P thread after auto-recovery completes.
    // Clears all soft-bans so peers that were banned before the
    // corruption (and may carry the majority fork) can reconnect
    // and serve blocks immediately.
    emergency_peer_reset();
}

bool dlt_p2p_node::is_on_majority_fork() const {
    return _fork_status != DLT_FORK_STATUS_MINORITY;
}

// Recompute the peer-LIB corroboration cache. P2P thread only: it walks _peer_states.
//
// Only peers that can actually take part in consensus count: a CONNECTING or
// DISCONNECTED entry still carries the last claim it made, and letting a departed
// peer's LIB hold the emergency master back would turn a dropped connection into a
// self-inflicted stall. The reported LIB is only an unsigned operational claim:
// this cache does not verify a QC, the remote chain, or peer identity.
void dlt_p2p_node::refresh_peer_lib_cache() {
    const uint32_t our_lib = _delegate ? _delegate->get_lib_block_num() : 0;
    uint32_t above = 0;
    uint32_t best = 0;
    uint32_t witnesses = 0;
    for (const auto& entry : _peer_states) {
        const auto& state = entry.second;
        if (state.lifecycle_state != DLT_PEER_LIFECYCLE_ACTIVE) continue;
        if (state.peer_lib_num == 0) continue;  // peer advertised nothing yet
        // The claim is an unsigned number in hello/fork_status. Two of them halt the
        // emergency master, so only connections we opened to a configured seed or an
        // operator-trusted endpoint count; an inbound peer (random port) never matches.
        bool witness = _trusted_peers.count(state.endpoint) > 0;
        for (const auto& sep : _seed_nodes) if (sep == state.endpoint) { witness = true; break; }
        if (!witness) continue;
        witnesses++;
        if (state.peer_lib_num > best) best = state.peer_lib_num;
        if (state.peer_lib_num > our_lib) above++;
    }
    // Single writer on the P2P thread; odd means publication is in progress. Все поля снимка
    // публикуются ВНУТРИ секции, иначе читатель получит пару head/LIB от разных обновлений
    // (witnesses добавлен master-ом, его тоже кладём под секцию).
    _peer_lib_version.fetch_add(1, std::memory_order_seq_cst);
    _cached_our_lib.store(our_lib, std::memory_order_seq_cst);
    _best_peer_lib.store(best, std::memory_order_seq_cst);
    _peers_above_our_lib.store(above, std::memory_order_seq_cst);
    _lib_witnesses.store(witnesses, std::memory_order_seq_cst);
    _peer_lib_version.fetch_add(1, std::memory_order_seq_cst);
}

// ── Node status transitions ──────────────────────────────────────────

void dlt_p2p_node::transition_to_forward() {
    // Clear the post-pause catchup flag BEFORE the early return check.
    // This ensures witness production can resume even if we're already
    // in FORWARD mode when this is called (e.g., from periodic sync checks).
    // Without this, _catchup_after_pause stays true forever after the first
    // transition, blocking witness production indefinitely.
    clear_catchup_after_pause_on_forward();

    // Clear chain's currently_syncing flag so the witness plugin can produce.
    // call_accept_block(sync_mode=true) during SYNC sets currently_syncing=true;
    // it only self-clears when the next accept_block(sync_mode=false) runs.
    // If our validators are the only producers and they're blocked by
    // is_syncing()→not_synced, no FORWARD block ever arrives to clear it —
    // indefinite deadlock.  Must clear here on every SYNC→FORWARD transition.
    if (_delegate) _delegate->clear_syncing();

    if (_node_status == DLT_NODE_STATUS_FORWARD) return;
    _node_status = DLT_NODE_STATUS_FORWARD;
    _sync_stagnation_retries = 0;
    _last_forward_head_num = 0;   // P37: reset so check_forward_stagnation initializes
    _last_forward_progress_time = fc::time_point();
    _forward_entered_time = fc::time_point::now();

    ilog(DLT_LOG_GREEN "=== DLT P2P: transitioning to FORWARD mode ===" DLT_LOG_RESET);

    // Emit peer stats immediately upon entering FORWARD mode
    log_peer_stats();
    _stats_log_counter = 0;  // reset interval timer from this point

    // P42 fix: Reset SYNCING peers to ACTIVE.  After transition_to_forward(),
    // any peer still in SYNCING lifecycle is one we just finished syncing from.
    // Without this reset, request_gap_fill() filters for ACTIVE peers only
    // and skips SYNCING ones — so it finds no eligible peer and falls back
    // to transition_to_sync(), causing the SYNC↔FORWARD oscillation.
    for (auto& _peer_item : _peer_states) {
        auto& state = _peer_item.second;
        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) {
            state.lifecycle_state = DLT_PEER_LIFECYCLE_ACTIVE;
            state.state_entered_time = fc::time_point::now();
        }
    }

    // P25 fix: Re-evaluate exchange_enabled for all peers now that
    // we're in FORWARD mode. Peers that were SYNC when we first
    // handshaked may now be fork-aligned (their blocks are in our
    // chain after sync). Re-run fork alignment check for peers
    // that currently have exchange_enabled=false.
    for (auto& _peer_item : _peer_states) {
        auto& state = _peer_item.second;
        if (!state.exchange_enabled &&
            state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE &&
            state.peer_head_num > 0) {
            // Re-check: if the peer's head block is now known to us,
            // enable exchange. The peer is on our chain.
            if (_delegate->is_block_known(state.peer_head_id)) {
                ilog(DLT_LOG_GREEN "Re-enabling exchange for peer ${ep} (head #${hn} now recognized)" DLT_LOG_RESET,
                     ("ep", state.endpoint)("hn", state.peer_head_num));
                state.exchange_enabled = true;
                state.fork_alignment = true;
            }
        }
    }

    // Notify ALL connected peers (not just exchange-enabled) that we are
    // now in FORWARD mode. Peers that still have us listed as SYNC need
    // this update to re-evaluate their exchange_enabled flag for us.
    // Without this, a peer that connected while we were SYNC may still
    // have exchange_enabled=false for us and won't send us blocks/txs.
    {
        dlt_fork_status_message status_msg;
        if (_delegate) {
            dlt_hello_message hello = build_hello_message();
            status_msg.fork_status = _fork_status;
            status_msg.head_block_id = hello.head_block_id;
            status_msg.head_block_num = hello.head_block_num;
            status_msg.lib_block_id = hello.lib_block_id;
            status_msg.lib_block_num = hello.lib_block_num;
            status_msg.dlt_earliest_block = hello.dlt_earliest_block;
            status_msg.dlt_latest_block = hello.dlt_latest_block;
        }
        status_msg.node_status = DLT_NODE_STATUS_FORWARD;

        message fwd_msg(status_msg);
        for (auto& _peer_item : _peer_states) {
            auto& state = _peer_item.second;
            if (state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
                state.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) {
                send_message(_peer_item.first, fwd_msg);
            }
        }
        ilog(DLT_LOG_GREEN "Sent FORWARD status notification to all connected peers" DLT_LOG_RESET);
    }

    // Revalidate provisional mempool entries
    for (auto it = _mempool_by_id.begin(); it != _mempool_by_id.end(); ) {
        if (it->second.is_provisional) {
            if (!is_tapos_valid(it->second.trx)) {
                _mempool_total_bytes -= it->second.estimated_size();
                auto range = _mempool_by_expiry.equal_range(it->second.trx.expiration);
                for (auto exp_it = range.first; exp_it != range.second; ++exp_it) {
                    if (exp_it->second == it->first) {
                        _mempool_by_expiry.erase(exp_it);
                        break;
                    }
                }
                it = _mempool_by_id.erase(it);
                continue;
            }
            it->second.is_provisional = false;
        }
        ++it;
    }
}

void dlt_p2p_node::transition_to_sync() {
    if (_node_status == DLT_NODE_STATUS_SYNC) return;
    _node_status = DLT_NODE_STATUS_SYNC;
    _sync_stagnation_retries = 0;
    _last_block_received_time = fc::time_point::now();
    ilog(DLT_LOG_ORANGE "=== DLT P2P: transitioning to SYNC mode ===" DLT_LOG_RESET);
}

// ── Sync stagnation ──────────────────────────────────────────────────

void dlt_p2p_node::sync_stagnation_check() {
    if (_node_status != DLT_NODE_STATUS_SYNC) return;
    if (_last_block_received_time == fc::time_point()) return;

    auto elapsed = fc::time_point::now() - _last_block_received_time;
    if (elapsed.count() < SYNC_STAGNATION_SEC * 1000000) return;

    _sync_stagnation_retries++;
    ilog(DLT_LOG_ORANGE "Sync stagnation: no block for ${s}s (retry ${r}/${m})" DLT_LOG_RESET,
         ("s", SYNC_STAGNATION_SEC)("r", _sync_stagnation_retries)("m", SYNC_STAGNATION_MAX_RETRIES));

    if (_sync_stagnation_retries >= SYNC_STAGNATION_MAX_RETRIES) {
        wlog("Sync stagnation max retries reached, transitioning to FORWARD");
        transition_to_forward();
        return;
    }

    // Re-request from all active peers
    for (auto& _peer_item : _peer_states) {
            auto& id = _peer_item.first;
            auto& state = _peer_item.second;
        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
            state.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) {
            request_blocks_from_peer(id);
        }
    }
    _last_block_received_time = fc::time_point::now(); // reset timer
}

void dlt_p2p_node::check_sync_catchup() {
    if (_node_status != DLT_NODE_STATUS_SYNC) return;
    if (!_delegate) return;

    uint32_t our_head = _delegate->get_head_block_num();
    if (our_head == 0) return;  // nothing to catch up to

    // Count active peers and check if our head is at or ahead of them.
    // known_head_peers counts only peers that have reported a non-zero head.
    // Empty peers (head=0 from hello, e.g. new nodes with no blocks) are
    // skipped for the "ahead" check but still count toward active_peer_count
    // so isolation logic works correctly.
    uint32_t active_peer_count = 0;
    uint32_t known_head_peers = 0;
    bool has_peer_ahead = false;
    for (const auto& _peer_item : _peer_states) {
        const auto& state = _peer_item.second;
        if (state.lifecycle_state != DLT_PEER_LIFECYCLE_ACTIVE &&
            state.lifecycle_state != DLT_PEER_LIFECYCLE_SYNCING) continue;
        active_peer_count++;
        if (state.peer_head_num == 0) continue;  // empty peer — no head info
        known_head_peers++;
        if (our_head < state.peer_head_num) {
            has_peer_ahead = true;
            break;
        }
    }

    // Isolation: no active peers at all — cannot claim "caught up".
    // Track when isolation started and reset peers after ISOLATION_RESET_SEC.
    if (active_peer_count == 0) {
        if (_isolation_detected_time == fc::time_point()) {
            _isolation_detected_time = fc::time_point::now();
            wlog(DLT_LOG_ORANGE "Sync isolation: no active peers, head=#${h}. Will reset peers in ${t}s" DLT_LOG_RESET,
                 ("h", our_head)("t", ISOLATION_RESET_SEC));
        } else {
            auto iso_elapsed = fc::time_point::now() - _isolation_detected_time;
            if (iso_elapsed.count() > ISOLATION_RESET_SEC * 1000000) {
                emergency_peer_reset();
            }
        }
        return;  // never claim caught up while isolated
    }

    // We have active peers — clear isolation tracking
    _isolation_detected_time = fc::time_point();

    // Only transition to FORWARD if at least one peer reported its head AND
    // none of those peers is ahead of us.  Requiring known_head_peers > 0
    // prevents a false "caught up" when all connected peers are empty nodes
    // (e.g. slaveC with head=0) — they give us no evidence about network state.
    if (known_head_peers > 0 && !has_peer_ahead) {
        // Don't transition to FORWARD when we have blocks in fork_db that we
        // haven't been able to apply yet (e.g. we're on a wrong fork and the
        // canonical chain blocks are accumulating in fork_db ahead of us).
        // In that state the peers' known heads happen to be <= our fork head,
        // but _highest_seen_block_num reflects the real network tip.
        // Transitioning to FWD here would cause request_gap_fill to fail with
        // "no peer available" and immediately cycle back to SYNC, resetting
        // the stagnation timer each time and delaying fork-switch recovery by
        // many minutes (p68 scenario).  Stay in SYNC so the stagnation check
        // can fire at the right time and request the full alternative chain.
        if (_highest_seen_block_num > our_head + FORWARD_FALLBEHIND_THRESHOLD * slot_scale()) {
            dlog("Staying in SYNC: highest seen block #${h} is ${d} blocks ahead of our head #${o} — unlinked fork_db blocks pending",
                 ("h", _highest_seen_block_num)("d", _highest_seen_block_num - our_head)("o", our_head));
            return;
        }
        ilog(DLT_LOG_GREEN "Sync catchup detected: our head (#${h}) >= all ${k} known-head peers, transitioning to FORWARD" DLT_LOG_RESET,
             ("h", our_head)("k", known_head_peers));
        transition_to_forward();
    }
}

// ── Emergency peer reset ─────────────────────────────────────────────

void dlt_p2p_node::emergency_peer_reset() {
    wlog(DLT_LOG_RED "Emergency peer reset: all peers disconnected/banned, resetting backoffs and clearing bans" DLT_LOG_RESET);

    for (auto& _peer_item : _peer_states) {
        auto& state = _peer_item.second;

        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_BANNED) {
            ilog(DLT_LOG_GREEN "  Clearing soft-ban for ${ep} (was: ${r})" DLT_LOG_RESET,
                 ("ep", state.endpoint)("r", state.ban_reason));
            state.ban_reason.clear();
            state.ban_duration_sec = 0;
            state.spam_strikes = 0;
            state.lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;
            state.disconnected_since = fc::time_point::now();
        }

        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_DISCONNECTED) {
            state.reconnect_backoff_sec = dlt_peer_state::INITIAL_RECONNECT_BACKOFF_SEC;
            state.next_reconnect_attempt = fc::time_point::now();  // immediate
            state.spam_strikes = 0;
            ilog(DLT_LOG_GREEN "  Reset backoff for ${ep} -> ${b}s, immediate reconnect" DLT_LOG_RESET,
                 ("ep", state.endpoint)("b", state.reconnect_backoff_sec));
        }
    }

    // An isolated node must not stay cut off by the blocks it placed for malformed-packet runs:
    // a healthy node can sit behind the same IP. Oversized-message blocks run their full time.
    for (uint32_t ip : _reset_lifts_block) _blocked_ips.erase(ip);
    _reset_lifts_block.clear();

    _sync_stagnation_retries = 0;
    _isolation_detected_time = fc::time_point();  // reset so it can trigger again later
}

void dlt_p2p_node::check_forward_behind() {
    if (_node_status != DLT_NODE_STATUS_FORWARD) return;
    if (!_delegate) return;

    // Grace period: don't check for falling behind immediately after
    // entering FORWARD. SYNC stagnation fires transition_to_forward()
    // and then check_forward_behind() runs on the SAME periodic tick —
    // instant SYNC→FORWARD→SYNC oscillation.  Give FORWARD mode a
    // chance to receive broadcast blocks before checking peer heads.
    if (_forward_entered_time != fc::time_point()) {
        auto grace = fc::time_point::now() - _forward_entered_time;
        if (grace.count() < FORWARD_BEHIND_GRACE_SEC * 1000000) {
            return;
        }
    }

    uint32_t our_head = _delegate->get_head_block_num();

    // Check if any active peer is significantly ahead of us.
    // In FORWARD mode, blocks arrive via broadcast. If we've fallen
    // behind by more than FORWARD_FALLBEHIND_THRESHOLD blocks, we likely
    // missed broadcast blocks (e.g. connection dropped during production)
    // and need to catch up via SYNC range requests.
    for (const auto& _peer_item : _peer_states) {
        const auto& state = _peer_item.second;
        if (state.lifecycle_state != DLT_PEER_LIFECYCLE_ACTIVE) continue;
        if (state.peer_head_num == 0) continue;
        if (state.peer_head_num > our_head + FORWARD_FALLBEHIND_THRESHOLD * slot_scale()) {
            ilog(DLT_LOG_ORANGE "Falling behind in FORWARD mode: our head #${h}, peer ${ep} at #${p} — transitioning to SYNC" DLT_LOG_RESET,
                 ("h", our_head)("ep", state.endpoint)("p", state.peer_head_num));
            transition_to_sync();
            // Request blocks from all exchange-enabled peers that are ahead
            for (auto& pi : _peer_states) {
                auto& s = pi.second;
                if (s.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE &&
                    s.exchange_enabled && s.peer_head_num > our_head) {
                    request_blocks_from_peer(pi.first);
                }
            }
            return;
        }
    }
}

void dlt_p2p_node::check_forward_stagnation() {
    if (_node_status != DLT_NODE_STATUS_FORWARD) return;
    if (!_delegate) return;

    uint32_t our_head = _delegate->get_head_block_num();

    // Initialize on first call in FORWARD mode
    if (_last_forward_head_num == 0 || _last_forward_progress_time == fc::time_point()) {
        _last_forward_head_num = our_head;
        _last_forward_progress_time = fc::time_point::now();
        return;
    }

    // If our head has advanced, reset the timer
    if (our_head > _last_forward_head_num) {
        _last_forward_head_num = our_head;
        _last_forward_progress_time = fc::time_point::now();
        return;
    }

    // Head hasn't advanced — check how long we've been stuck
    auto elapsed = fc::time_point::now() - _last_forward_progress_time;
    if (elapsed.count() > FORWARD_STAGNATION_SEC * 1000000) {
        // Check if we're isolated (no active connections)
        uint32_t active_count = 0;
        for (const auto& pi : _peer_states) {
            const auto& s = pi.second;
            if (s.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
                s.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) {
                active_count++;
            }
        }

        if (active_count == 0) {
            // Isolated: track when isolation started and reset after ISOLATION_RESET_SEC
            if (_isolation_detected_time == fc::time_point()) {
                _isolation_detected_time = fc::time_point::now();
                wlog(DLT_LOG_ORANGE "FORWARD isolation: head stuck at #${h} for ${s}s, no active peers. Will reset in ${t}s" DLT_LOG_RESET,
                     ("h", our_head)("s", FORWARD_STAGNATION_SEC)("t", ISOLATION_RESET_SEC));
            } else {
                auto iso_elapsed = fc::time_point::now() - _isolation_detected_time;
                if (iso_elapsed.count() > ISOLATION_RESET_SEC * 1000000) {
                    transition_to_sync();
                    emergency_peer_reset();
                }
            }
            return;  // don't oscillate to SYNC without a plan
        }

        // We have active peers but head is stuck — normal stagnation path
        _isolation_detected_time = fc::time_point();  // clear isolation if peers are back

        // Only transition to SYNC if at least one peer is ahead of us.
        // If no peer is ahead, SYNC mode has nothing to offer — we'd just
        // oscillate back to FORWARD on the next tick via check_sync_catchup().
        bool has_peer_ahead = false;
        for (const auto& pi : _peer_states) {
            const auto& s = pi.second;
            if ((s.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
                 s.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) &&
                s.peer_head_num > our_head) {
                has_peer_ahead = true;
                break;
            }
        }

        if (!has_peer_ahead) {
            std::string witness_diag;
            if (_witness_diag_provider) {
                try { witness_diag = " | " + _witness_diag_provider(); } catch (...) {}
            }
            ilog(DLT_LOG_ORANGE "FORWARD stagnation: head stuck at #${h} for ${s}s, but no peer ahead — resetting stagnation timer${wd}" DLT_LOG_RESET,
                 ("h", our_head)("s", FORWARD_STAGNATION_SEC)("wd", witness_diag));
            _last_forward_head_num = our_head;
            _last_forward_progress_time = fc::time_point::now();
            return;
        }

        wlog(DLT_LOG_ORANGE "FORWARD stagnation: head stuck at #${h} for ${s}s — transitioning to SYNC" DLT_LOG_RESET,
             ("h", our_head)("s", FORWARD_STAGNATION_SEC));
        transition_to_sync();
        // Request blocks from all exchange-enabled peers that are ahead
        for (auto& pi : _peer_states) {
            auto& s = pi.second;
            if (s.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE &&
                s.exchange_enabled && s.peer_head_num > our_head) {
                request_blocks_from_peer(pi.first);
            }
        }
    }
}

// ── Mempool ──────────────────────────────────────────────────────────

bool dlt_p2p_node::add_to_mempool(const signed_transaction& trx, bool from_peer, peer_id sender) {
    auto trx_id = trx.id();

    // Dedup
    if (_mempool_by_id.count(trx_id)) return false;

    // Check expiry
    if (trx.expiration < fc::time_point_sec(fc::time_point::now())) {
        if (from_peer && sender != INVALID_PEER_ID) record_packet_result(sender, false);
        return false;
    }

    // Check expiration headroom
    auto max_exp = fc::time_point_sec(fc::time_point::now()) + fc::hours(_mempool_max_expiration_hours);
    if (trx.expiration > max_exp) {
        if (from_peer && sender != INVALID_PEER_ID) record_packet_result(sender, false);
        return false;
    }

    // Check size
    uint32_t tx_size = static_cast<uint32_t>(fc::raw::pack_size(trx));
    if (tx_size > _mempool_max_tx_size) {
        if (from_peer && sender != INVALID_PEER_ID) record_packet_result(sender, false);
        return false;
    }

    // Check TaPoS validity.
    // Do NOT strike the sender on TaPoS failure: TaPoS validity is a function
    // of OUR chain state (block_summary_object circular buffer), not the
    // sender's behavior. When we are behind, recently-issued txs reference
    // blocks past our head whose ref_block_num slot still holds an older
    // block — the prefix check fails through no fault of the sender. Striking
    // here caused a feedback loop where a slave node soft-banned the very peer
    // that had the blocks it needed to catch up. Genuinely-bad packets
    // (expiry past, oversized, far-future expiration) still strike above.
    if (!is_tapos_valid(trx)) {
        dlog(DLT_LOG_DGRAY "TaPoS-invalid trx ${id} from peer ${s} (we may be behind) — not striking" DLT_LOG_RESET,
             ("id", trx_id)("s", sender));
        return false;
    }

    // Enforce mempool size limits
    if (is_mempool_full()) {
        evict_oldest_expiry_mempool_entries(1);
        if (is_mempool_full()) return false; // still full after eviction
    }

    // Add entry
    dlt_mempool_entry entry;
    entry.trx_id = trx_id;
    entry.trx = trx;
    entry.received_time = fc::time_point::now();
    entry.is_provisional = (_node_status == DLT_NODE_STATUS_SYNC);
    entry.expected_head = _delegate->get_head_block_id();

    _mempool_by_id[trx_id] = entry;
    _mempool_by_expiry.insert({trx.expiration, trx_id});
    _mempool_total_bytes += tx_size;

    // Retranslate to our-fork peers (if from peer)
    if (from_peer && sender != INVALID_PEER_ID) {
        dlog(DLT_LOG_DGRAY "Relaying transaction ${id} to fork peers (excluding sender)" DLT_LOG_RESET,
             ("id", trx_id));
        dlt_transaction_message msg;
        msg.trx = trx;
        send_to_all_our_fork_peers(message(msg), sender);
    }

    return true;
}

void dlt_p2p_node::remove_transactions_in_block(const signed_block& block) {
    for (const auto& trx : block.transactions) {
        auto trx_id = trx.id();
        auto it = _mempool_by_id.find(trx_id);
        if (it != _mempool_by_id.end()) {
            _mempool_total_bytes -= it->second.estimated_size();
            auto range = _mempool_by_expiry.equal_range(it->second.trx.expiration);
            for (auto exp_it = range.first; exp_it != range.second; ++exp_it) {
                if (exp_it->second == trx_id) {
                    _mempool_by_expiry.erase(exp_it);
                    break;
                }
            }
            _mempool_by_id.erase(it);
        }
    }
}

void dlt_p2p_node::prune_mempool_on_fork_switch() {
    for (auto it = _mempool_by_id.begin(); it != _mempool_by_id.end(); ) {
        if (!is_tapos_valid(it->second.trx)) {
            _mempool_total_bytes -= it->second.estimated_size();
            auto range = _mempool_by_expiry.equal_range(it->second.trx.expiration);
            for (auto exp_it = range.first; exp_it != range.second; ++exp_it) {
                if (exp_it->second == it->first) {
                    _mempool_by_expiry.erase(exp_it);
                    break;
                }
            }
            it = _mempool_by_id.erase(it);
        } else {
            ++it;
        }
    }
}

void dlt_p2p_node::periodic_mempool_cleanup() {
    auto now = fc::time_point_sec(fc::time_point::now());

    // Prune expired
    while (!_mempool_by_expiry.empty()) {
        auto it = _mempool_by_expiry.begin();
        if (it->first >= now) break;
        auto trx_id = it->second;
        auto map_it = _mempool_by_id.find(trx_id);
        if (map_it != _mempool_by_id.end()) {
            _mempool_total_bytes -= map_it->second.estimated_size();
            _mempool_by_id.erase(map_it);
        }
        _mempool_by_expiry.erase(it);
    }

    // Prune TaPoS-invalid (if in FORWARD mode)
    if (_node_status == DLT_NODE_STATUS_FORWARD) {
        prune_mempool_on_fork_switch();
    }
}

bool dlt_p2p_node::is_tapos_valid(const signed_transaction& trx) const {
    if (trx.ref_block_num == 0) return true; // no TaPoS
    // Use the same block_summary_object circular buffer check as the chain.
    // The chain stores block IDs in a 65536-slot circular buffer
    // (block_num & 0xFFFF) and validates TaPoS by comparing
    // ref_block_prefix against the stored block_id._hash[1].
    // Previously this used find_block_id_for_num() which fails for
    // blocks that have been pruned from the DLT block log (causing
    // transactions from cli_wallet to be rejected by peer mempools).
    return _delegate->check_tapos_block_summary(trx.ref_block_num, trx.ref_block_prefix);
}

bool dlt_p2p_node::is_mempool_full() const {
    return _mempool_by_id.size() >= _mempool_max_tx ||
           _mempool_total_bytes >= _mempool_max_bytes;
}

void dlt_p2p_node::evict_oldest_expiry_mempool_entries(uint32_t count) {
    for (uint32_t i = 0; i < count && !_mempool_by_expiry.empty(); ++i) {
        auto it = _mempool_by_expiry.begin();
        auto trx_id = it->second;
        auto map_it = _mempool_by_id.find(trx_id);
        if (map_it != _mempool_by_id.end()) {
            _mempool_total_bytes -= map_it->second.estimated_size();
            _mempool_by_id.erase(map_it);
        }
        _mempool_by_expiry.erase(it);
    }
}

// ── Fork resolution ──────────────────────────────────────────────────

void dlt_p2p_node::on_block_applied(const signed_block& block, bool caused_fork_switch) {
    // Remove transactions in this block from mempool
    remove_transactions_in_block(block);

    // Track fork state
    track_fork_state(block);

    // If fork switch, prune mempool
    if (caused_fork_switch) {
        prune_mempool_on_fork_switch();
    }

    // DLT block log pruning check
    periodic_dlt_prune_check();

    // Our LIB may have moved with this block: a peer that was "above our LIB" a
    // slot ago may no longer be, and a stale count would keep the emergency
    // master from producing for no reason.
    refresh_peer_lib_cache();

    // Advance stale expected_next_block for all peers.
    // When a block is applied (from any source: own production, network
    // peer A, gap fill), other peers' expected_next_block may still be
    // at the old value, causing false "out of order" warnings when those
    // peers send the next block. Advancing here keeps per-peer tracking
    // consistent with our actual chain head.
    uint32_t next = block.block_num() + 1;
    for (auto& item : _peer_states) {
        if (item.second.expected_next_block != 0 &&
            item.second.expected_next_block < next) {
            item.second.expected_next_block = next;
        }
    }
}

void dlt_p2p_node::track_fork_state(const signed_block& block) {
    if (!_delegate) return;

    auto tips = _delegate->get_fork_branch_tips();
    if (tips.size() > 1) {
        if (!_fork_detected) {
            _fork_detected = true;
            _fork_detection_block_num = block.block_num();
            _fork_status = DLT_FORK_STATUS_LOOKING_RESOLUTION;
            ilog(DLT_LOG_RED "Fork detected at block #${n}, ${t} competing branches" DLT_LOG_RESET,
                 ("n", block.block_num())("t", tips.size()));
        }
    }

    if (_fork_detected &&
        block.block_num() - _fork_detection_block_num >= FORK_RESOLUTION_BLOCK_THRESHOLD * slot_scale()) {
        resolve_fork();
        // _fork_detected is cleared inside resolve_fork() only when resolution completes
    }
}

void dlt_p2p_node::resolve_fork() {
    auto tips = _delegate->get_fork_branch_tips();
    if (tips.size() < 2) {
        _fork_status = DLT_FORK_STATUS_NORMAL;
        _fork_detected = false;  // fork resolved: only 1 branch remains
        return;
    }

    // Find the heaviest branch using vote-weighted comparison
    block_id_type winner_tip = tips[0];
    for (size_t i = 1; i < tips.size(); ++i) {
        if (_delegate->compare_fork_branches(tips[i], winner_tip) > 0) {
            winner_tip = tips[i];
        }
    }
    dlt_fork_branch_info winner;
    winner.tip = winner_tip;

    // Hysteresis check
    if (winner.tip == _fork_resolution_state.current_winner_tip) {
        _fork_resolution_state.consecutive_blocks_as_winner++;
    } else {
        _fork_resolution_state.current_winner_tip = winner.tip;
        _fork_resolution_state.consecutive_blocks_as_winner = 1;
    }

    if (!_fork_resolution_state.is_confirmed()) {
        ilog(DLT_LOG_ORANGE "Fork resolution: candidate has ${n}/${c} confirmations" DLT_LOG_RESET,
             ("n", _fork_resolution_state.consecutive_blocks_as_winner)
             ("c", dlt_fork_resolution_state::CONFIRMATION_BLOCKS));
        return;
    }

    // We have a confirmed winner
    if (_delegate->is_head_on_branch(winner.tip)) {
        _fork_status = DLT_FORK_STATUS_NORMAL;
        ilog(DLT_LOG_GREEN "Fork resolved: we are on majority fork (weight=${w})" DLT_LOG_RESET,
             ("w", winner.total_vote_weight));
    } else {
        _fork_status = DLT_FORK_STATUS_MINORITY;
        wlog(DLT_LOG_RED "We are on MINORITY fork! Switching to majority." DLT_LOG_RESET);
        _delegate->switch_to_fork(winner.tip);
        prune_mempool_on_fork_switch();
    }

    // Reset hysteresis
    _fork_resolution_state = dlt_fork_resolution_state();
    _fork_detected = false;  // fork resolution completed
}

dlt_fork_branch_info dlt_p2p_node::compute_branch_info(const block_id_type& tip) const {
    dlt_fork_branch_info info;
    info.tip = tip;
    // Detailed computation requires fork_db traversal — delegate provides comparison
    // For now, use a simplified approach: just set the tip
    // The actual vote-weight computation is done by the delegate's compare_fork_branches
    info.block_count = 1;
    info.total_vote_weight = 0;
    return info;
}

// ── Anti-spam ────────────────────────────────────────────────────────

bool dlt_p2p_node::record_packet_result(peer_id peer, bool is_good, bool malformed) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return is_good;

    if (is_good) {
        it->second.spam_strikes = 0;
        it->second.malformed_strikes = 0;
        it->second.last_good_packet_time = fc::time_point::now();
        return true;
    }

    it->second.spam_strikes++;
    it->second.malformed_strikes = malformed ? it->second.malformed_strikes + 1 : 0;
    if (it->second.spam_strikes >= SPAM_STRIKE_THRESHOLD) {
        // The soft-ban is a request the peer may ignore by reconnecting. Refuse its IP as well
        // only when the whole run was malformed packets: the other strikes (dead-fork blocks,
        // expired transactions, our own validation timeout) happen to honest nodes during a
        // fork, and those must be able to come back after their emergency peer reset.
        soft_ban_peer(peer, "spam strike threshold exceeded",
                      it->second.malformed_strikes >= SPAM_STRIKE_THRESHOLD);
        return false;
    }
    return true;
}

void dlt_p2p_node::soft_ban_peer(peer_id peer, const std::string& reason, bool block_ip) {
    auto it = _peer_states.find(peer);
    if (it == _peer_states.end()) return;

    // A trusted peer is never soft-banned: we drop the connection and retry shortly instead.
    // Trusted nodes are declared by the operator (admin.p2p.add_trusted), and turning one
    // bad packet into an hour of silence defeats the purpose of trusting it.
    if (_trusted_peers.count(it->second.endpoint)) {
        wlog(DLT_LOG_ORANGE "Trusted peer ${ep}: not banning (${r}); disconnecting and retrying" DLT_LOG_RESET,
             ("ep", it->second.endpoint)("r", reason));
        it->second.lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;
        it->second.state_entered_time = fc::time_point::now();
        it->second.ban_reason.clear();
        it->second.ban_duration_sec = 0;
        it->second.reconnect_backoff_sec = dlt_peer_state::INITIAL_RECONNECT_BACKOFF_SEC;
        it->second.next_reconnect_attempt = fc::time_point::now() + fc::seconds(30);
        auto conn_it = _connections.find(peer);
        if (conn_it != _connections.end()) {
            try { if (conn_it->second) conn_it->second->close(); } catch (...) {}
            _connections.erase(conn_it);
        }
        return;
    }

    wlog(DLT_LOG_RED "Soft-banning peer ${ep} for ${d}s (reason: ${r})" DLT_LOG_RESET,
         ("ep", it->second.endpoint)("d", BAN_DURATION_SEC)("r", reason));

    // Before the state changes: the NAT check inside counts this peer among the active ones.
    if (block_ip) {
        const uint32_t ip = (uint32_t)it->second.endpoint.get_address();
        if (ip) block_incoming_ip(ip, reason, true);
    }

    // Notify the peer before disconnecting so they can stop spamming us
    try {
        dlt_soft_ban_message ban_msg;
        ban_msg.ban_duration_sec = BAN_DURATION_SEC;
        ban_msg.reason = reason;
        send_message(peer, message(ban_msg));
    } catch (...) {
        // Best-effort send — peer may already be disconnected
    }

    it->second.lifecycle_state = DLT_PEER_LIFECYCLE_BANNED;
    it->second.state_entered_time = fc::time_point::now();
    it->second.ban_reason = reason;
    it->second.ban_duration_sec = BAN_DURATION_SEC;
    it->second.reconnect_backoff_sec = BAN_DURATION_SEC;
    it->second.next_reconnect_attempt = fc::time_point::now() + fc::seconds(BAN_DURATION_SEC);

    auto conn_it = _connections.find(peer);
    if (conn_it != _connections.end()) {
        try { if (conn_it->second) conn_it->second->close(); } catch (...) {}
        _connections.erase(conn_it);
    }
}

// ── Operator control (admin API) ─────────────────────────────────────

namespace {

const char* lifecycle_name(dlt_peer_lifecycle_state s) {
    switch (s) {
        case DLT_PEER_LIFECYCLE_CONNECTING:   return "CONNECTING";
        case DLT_PEER_LIFECYCLE_HANDSHAKING:  return "HANDSHAKING";
        case DLT_PEER_LIFECYCLE_SYNCING:      return "SYNCING";
        case DLT_PEER_LIFECYCLE_ACTIVE:       return "ACTIVE";
        case DLT_PEER_LIFECYCLE_DISCONNECTED: return "DISCONNECTED";
        case DLT_PEER_LIFECYCLE_BANNED:       return "BANNED";
    }
    return "?";
}

const char* node_status_name(uint8_t s) {
    return s == DLT_NODE_STATUS_FORWARD ? "FORWARD" : "SYNC";
}

const char* fork_status_name(uint8_t s) {
    switch (s) {
        case DLT_FORK_STATUS_NORMAL:              return "NORMAL";
        case DLT_FORK_STATUS_LOOKING_RESOLUTION:  return "LOOKING_RESOLUTION";
        case DLT_FORK_STATUS_MINORITY:            return "MINORITY";
    }
    return "?";
}

std::string node_id_hex(const node_id_t &id) {
    static const char digits[] = "0123456789abcdef";
    bool zero = true;
    for (size_t i = 0; i < sizeof(id.data); ++i) {
        if (id.data[i] != 0) { zero = false; break; }
    }
    if (zero) return std::string();
    std::string out;
    out.reserve(sizeof(id.data) * 2);
    for (size_t i = 0; i < sizeof(id.data); ++i) {
        const unsigned char b = static_cast<unsigned char>(id.data[i]);
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0f]);
    }
    return out;
}

} // namespace

void dlt_p2p_node::add_peer(const fc::ip::endpoint& ep, bool trusted) {
    if (trusted) _trusted_peers.insert(ep);

    dlt_known_peer kp;
    kp.endpoint = ep;
    kp.last_seen = fc::time_point::now();
    _known_peers.insert(kp);

    // An endpoint we already track may be parked in DISCONNECTED/BANNED with a long
    // backoff; clear that so add_peer dials now rather than in an hour.
    for (auto& item : _peer_states) {
        auto& s = item.second;
        if (s.endpoint != ep) continue;
        s.ban_reason.clear();
        s.ban_duration_sec = 0;
        s.reconnect_backoff_sec = dlt_peer_state::INITIAL_RECONNECT_BACKOFF_SEC;
        s.next_reconnect_attempt = fc::time_point();
        break;
    }

    connect_to_peer(ep);
    ilog(DLT_LOG_GREEN "DLT P2P: operator added peer ${ep}${t}" DLT_LOG_RESET,
         ("ep", ep)("t", trusted ? " as trusted" : ""));
}

uint32_t dlt_p2p_node::clear_banned_peers() {
    uint32_t cleared = 0;
    for (auto& item : _peer_states) {
        auto& s = item.second;
        const bool banned = s.lifecycle_state == DLT_PEER_LIFECYCLE_BANNED || !s.ban_reason.empty();
        if (!banned) continue;

        ilog(DLT_LOG_GREEN "DLT P2P: clearing ban for ${ep} (was: ${r})" DLT_LOG_RESET,
             ("ep", s.endpoint)("r", s.ban_reason.empty() ? std::string("remote") : s.ban_reason));
        ++cleared;
        s.ban_reason.clear();
        s.ban_duration_sec = 0;
        s.reconnect_backoff_sec = dlt_peer_state::INITIAL_RECONNECT_BACKOFF_SEC;
        s.next_reconnect_attempt = fc::time_point();

        dlt_known_peer kp;
        kp.endpoint = s.endpoint;
        kp.last_seen = fc::time_point::now();
        _known_peers.insert(kp);

        // connect_to_peer() reuses this peer_id and resets the per-session fields.
        connect_to_peer(s.endpoint);
    }
    ilog(DLT_LOG_GREEN "DLT P2P: clearing banned peer list — ${n} entries reset" DLT_LOG_RESET,
         ("n", cleared));
    return cleared;
}

dlt_peer_report dlt_p2p_node::get_peer_report() const {
    dlt_peer_report r;
    const auto now = fc::time_point::now();

    r.uptime_sec = (_node_start_time.sec_since_epoch() > 0)
        ? static_cast<uint64_t>((now - _node_start_time).count() / 1000000)
        : 0;
    r.node_status = node_status_name(_node_status);
    r.fork_status = fork_status_name(_fork_status);
    r.paused = _block_processing_paused;
    r.isolated_peers = _isolated_peers;
    r.catching_up = is_catching_up_after_pause();
    r.our_head = _delegate ? _delegate->get_head_block_num() : 0;
    r.our_lib = _delegate ? _delegate->get_lib_block_num() : 0;
    r.dlt_earliest = _delegate ? _delegate->get_dlt_earliest_block() : 0;
    r.dlt_latest = _delegate ? _delegate->get_dlt_latest_block() : 0;
    r.max_connections = _max_connections;
    r.known_peers = static_cast<uint32_t>(_known_peers.size());
    r.trusted_peers = static_cast<uint32_t>(_trusted_peers.size());

    for (const auto& item : _peer_states) {
        const auto& s = item.second;
        dlt_peer_report_entry e;
        e.endpoint = std::string(s.endpoint);
        e.node_id = node_id_hex(s.node_id);
        e.lifecycle = lifecycle_name(s.lifecycle_state);
        e.node_status = node_status_name(s.peer_node_status);
        e.fork_status = fork_status_name(s.peer_fork_status);
        e.incoming = s.is_incoming;
        e.trusted = _trusted_peers.count(s.endpoint) > 0;
        e.exchange_enabled = s.exchange_enabled;
        e.fork_alignment = s.fork_alignment;
        if (s.connected_since.sec_since_epoch() > 0) {
            const int64_t sec = (now - s.connected_since).count() / 1000000;
            e.connected_sec = sec > 0 ? static_cast<uint32_t>(sec) : 0;
        }
        e.peer_head = s.peer_head_num;
        e.peer_lib = s.peer_lib_num;
        e.peer_dlt_earliest = s.peer_dlt_earliest;
        e.peer_dlt_latest = s.peer_dlt_latest;
        e.head_lag = static_cast<int64_t>(r.our_head) - static_cast<int64_t>(s.peer_head_num);
        e.spam_strikes = s.spam_strikes;
        e.ban_reason = s.ban_reason;
        e.ban_duration_sec = s.ban_duration_sec;
        e.reconnect_backoff_sec = s.reconnect_backoff_sec;
        if (s.next_reconnect_attempt.sec_since_epoch() > 0 && s.next_reconnect_attempt > now) {
            e.next_reconnect_in_sec = static_cast<uint32_t>(
                (s.next_reconnect_attempt - now).count() / 1000000);
        }

        if (s.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
            s.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) {
            ++r.active_count;
        }
        if (s.lifecycle_state == DLT_PEER_LIFECYCLE_BANNED || !s.ban_reason.empty()) {
            ++r.banned_peers;
        }
        if (s.peer_head_num > r.best_peer_head) r.best_peer_head = s.peer_head_num;
        if (s.peer_head_num > r.our_head) ++r.peers_ahead;

        r.peers.push_back(std::move(e));
    }

    r.connection_count = static_cast<uint32_t>(_connections.size());
    r.best_peer_head_lag = static_cast<int64_t>(r.our_head) - static_cast<int64_t>(r.best_peer_head);
    std::sort(r.peers.begin(), r.peers.end(),
              [](const dlt_peer_report_entry& a, const dlt_peer_report_entry& b) {
                  return a.endpoint < b.endpoint;
              });
    return r;
}

// ── Diagnostics ──────────────────────────────────────────────────────

void dlt_p2p_node::log_node_status() {
    const char* G = DLT_LOG_GREEN;
    const char* R = DLT_LOG_RESET;

    const char* status_str = (_node_status == DLT_NODE_STATUS_SYNC) ? "SYNC" : "FWD";
    const char* fork_str;
    switch (_fork_status) {
        case DLT_FORK_STATUS_NORMAL: fork_str = "NORMAL"; break;
        case DLT_FORK_STATUS_LOOKING_RESOLUTION: fork_str = "LOOKING"; break;
        case DLT_FORK_STATUS_MINORITY: fork_str = "MINORITY"; break;
        default: fork_str = "?"; break;
    }
    uint32_t our_head = _delegate ? _delegate->get_head_block_num() : 0;
    uint32_t our_lib  = _delegate ? _delegate->get_lib_block_num() : 0;
    uint32_t dlt_earliest = _delegate ? _delegate->get_dlt_earliest_block() : 0;
    uint32_t dlt_latest   = _delegate ? _delegate->get_dlt_latest_block() : 0;

    // Count connected / active peers
    uint32_t connected = 0, active = 0;
    for (const auto& item : _peer_states) {
        const auto& s = item.second;
        if (s.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE ||
            s.lifecycle_state == DLT_PEER_LIFECYCLE_SYNCING) { active++; connected++; }
        else if (s.lifecycle_state == DLT_PEER_LIFECYCLE_HANDSHAKING) { connected++; }
    }

    std::string flags;
    if (_block_processing_paused) flags += "PAUSED ";
    if (_fork_status != DLT_FORK_STATUS_NORMAL) flags += "FORK:" + std::string(fork_str) + " ";
    if (flags.empty()) flags = "ok";

    int64_t uptime_sec = (_node_start_time.sec_since_epoch() > 0)
        ? (fc::time_point::now() - _node_start_time).count() / 1000000
        : 0;
    int up_h = (int)(uptime_sec / 3600);
    int up_m = (int)((uptime_sec % 3600) / 60);
    int up_s = (int)(uptime_sec % 60);

    ilog("${G}DLT Status | ${st} | head=#${h} lib=#${lib} | dlt_range=${de}-${dl} | peers=${a}active/${c}conn | uptime=${uh}h${um}m${us}s | ${fl}${R}",
         ("G", G)("st", status_str)("h", our_head)("lib", our_lib)
         ("de", dlt_earliest)("dl", dlt_latest)
         ("a", active)("c", connected)
         ("uh", up_h)("um", up_m)("us", up_s)
         ("fl", flags)("R", R));

    // Emit peer stats on the first node status log (1 min after startup)
    if (!_first_node_status_logged) {
        _first_node_status_logged = true;
        log_peer_stats();
    }
}

void dlt_p2p_node::log_peer_stats() {
    const char* C = DLT_LOG_CYAN;
    const char* R = DLT_LOG_RESET;

    // Node-level summary
    const char* status_str = (_node_status == DLT_NODE_STATUS_SYNC) ? "SYNC" : "FWD";
    const char* fork_str;
    switch (_fork_status) {
        case DLT_FORK_STATUS_NORMAL: fork_str = "NORMAL"; break;
        case DLT_FORK_STATUS_LOOKING_RESOLUTION: fork_str = "LOOKING"; break;
        case DLT_FORK_STATUS_MINORITY: fork_str = "MINORITY"; break;
        default: fork_str = "?"; break;
    }
    uint32_t our_head = _delegate ? _delegate->get_head_block_num() : 0;
    uint32_t our_lib  = _delegate ? _delegate->get_lib_block_num() : 0;

    int64_t uptime_sec = (_node_start_time.sec_since_epoch() > 0)
        ? (fc::time_point::now() - _node_start_time).count() / 1000000
        : 0;
    int up_h = (int)(uptime_sec / 3600);
    int up_m = (int)((uptime_sec % 3600) / 60);
    int up_s = (int)(uptime_sec % 60);
    ilog("${C}=== DLT P2P Stats | status=${st} fork=${fk} head=${h} lib=${lib} peers=${n} conn=${c} paused=${p} uptime=${uh}h${um}m${us}s ===${R}",
         ("C", C)("st", status_str)("fk", fork_str)("h", our_head)("lib", our_lib)
         ("n", _peer_states.size())("c", _connections.size())
         ("p", _block_processing_paused ? "YES" : "no")
         ("uh", up_h)("um", up_m)("us", up_s)("R", R));

    // Per-peer details
    // NOTE: peer_head_num is from the last hello/fork_status exchange or
    // block relay — it is NOT real-time. The peer's actual head may be
    // higher. It should not be used as an authoritative measure of the
    // peer's current chain state.
    for (auto& _peer_item : _peer_states) {
        auto& state = _peer_item.second;
        auto ep = std::string(state.endpoint);

        // Lifecycle state label
        const char* ls;
        switch (state.lifecycle_state) {
            case DLT_PEER_LIFECYCLE_CONNECTING:   ls = "CONNECT"; break;
            case DLT_PEER_LIFECYCLE_HANDSHAKING:  ls = "HANDSHAKE"; break;
            case DLT_PEER_LIFECYCLE_SYNCING:      ls = "SYNCING"; break;
            case DLT_PEER_LIFECYCLE_ACTIVE:       ls = "ACTIVE"; break;
            case DLT_PEER_LIFECYCLE_DISCONNECTED: ls = "DISC"; break;
            case DLT_PEER_LIFECYCLE_BANNED:       ls = "BANNED"; break;
            default:                              ls = "?"; break;
        }

        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_BANNED) {
            auto ban_elapsed = (fc::time_point::now() - state.state_entered_time).count() / 1000000;
            auto ban_dur = (state.ban_duration_sec > 0) ? state.ban_duration_sec : BAN_DURATION_SEC;
            auto ban_remaining = (ban_dur > ban_elapsed) ? (ban_dur - ban_elapsed) : 0;
            ilog("${C}  ${ep} | ${ls} | ban_remaining=${br}s | reason=${reason}${R}",
                 ("C", C)("ep", ep)("ls", ls)("br", ban_remaining)("reason", state.ban_reason)("R", R));
            continue;
        }

        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_DISCONNECTED) {
            auto disc_sec = (fc::time_point::now() - state.disconnected_since).count() / 1000000;
            auto recon_sec = (state.next_reconnect_attempt != fc::time_point())
                             ? (state.next_reconnect_attempt - fc::time_point::now()).count() / 1000000 : 0;
            ilog("${C}  ${ep} | ${ls} | disconnected=${ds}s | backoff=${bo}s | reconnect_in=${ri}s | spam=${s}${R}",
                 ("C", C)("ep", ep)("ls", ls)("ds", disc_sec)("bo", state.reconnect_backoff_sec)
                 ("ri", (recon_sec > 0 ? recon_sec : 0))("s", state.spam_strikes)("R", R));
            continue;
        }

        // Active/handshaking/syncing peers — show exchange status, fork alignment, ranges, flags
        std::string flags;
        if (state.fork_alignment) flags += "+align";
        if (state.peer_emergency_active) flags += "+emrg";
        if (state.peer_has_emergency_key) flags += "+ekey";
        if (state.pending_sync_start > 0) flags += "+sync";
        if (flags.empty()) flags = "-";

        const char* exch_str = state.exchange_enabled ? "YES" : "no";

        const char* peer_fork_str;
        switch (state.peer_fork_status) {
            case DLT_FORK_STATUS_NORMAL: peer_fork_str = "NORM"; break;
            case DLT_FORK_STATUS_LOOKING_RESOLUTION: peer_fork_str = "LOOK"; break;
            case DLT_FORK_STATUS_MINORITY: peer_fork_str = "MINO"; break;
            default: peer_fork_str = "?"; break;
        }
        const char* peer_node_str = (state.peer_node_status == DLT_NODE_STATUS_SYNC) ? "SYNC" : "FWD";

        ilog("${C}  ${ep} | ${ls} | exch=${ex} | head=${ph} lib=${pl} | range=${pe}-${pt} | peer_fork=${pf} peer_node=${pn} | spam=${s} | ${fl}${sq}${R}",
             ("C", C)("ep", ep)("ls", ls)("ex", exch_str)
             ("ph", state.peer_head_num)("pl", state.peer_lib_num)
             ("pe", state.peer_dlt_earliest)("pt", state.peer_dlt_latest)
             ("pf", peer_fork_str)("pn", peer_node_str)
             ("s", state.spam_strikes)("fl", flags)
             ("sq", (state.send_queue.empty() && state.send_queue_dropped == 0) ? std::string() : " sq=" + std::to_string(state.send_queue.size()) + "/qd=" + std::to_string(state.send_queue_dropped))
             ("R", R));
    }

    ilog("${C}=== End DLT P2P Stats ===${R}", ("C", C)("R", R));
}

// ── DLT block log pruning ────────────────────────────────────────────

void dlt_p2p_node::periodic_dlt_prune_check() {
    if (!_delegate) return;
    uint32_t earliest = _delegate->get_dlt_earliest_block();
    uint32_t latest = _delegate->get_dlt_latest_block();
    if (latest == 0 || earliest == 0) return;

    uint32_t current_range = latest - earliest + 1;
    if (current_range <= _dlt_block_log_max_blocks) return;

    // Only prune in batches of DLT_PRUNE_BATCH_SIZE (10000)
    if (latest - _last_prune_block_num < DLT_PRUNE_BATCH_SIZE) return;

    ilog(DLT_LOG_GREEN "DLT block log exceeds max (${r} > ${m}), pruning ${b} blocks" DLT_LOG_RESET,
         ("r", current_range)("m", _dlt_block_log_max_blocks)("b", DLT_PRUNE_BATCH_SIZE));

    // The actual pruning is done at the chain level via truncate_before()
    // We signal the delegate to prune, passing the new start block number
    uint32_t new_start = earliest + DLT_PRUNE_BATCH_SIZE;
    // TODO: Add dlt_p2p_delegate::prune_dlt_block_log(uint32_t new_start)
    (void)new_start;  // suppress unused variable warning until delegate method is added
    _last_prune_block_num = latest;
}

// ── Peer exchange periodic ───────────────────────────────────────────

void dlt_p2p_node::periodic_peer_exchange() {
    if (_isolated_peers) return;
    if (_node_status != DLT_NODE_STATUS_FORWARD) return;

    // Pick a random active peer to request exchange from.
    // Candidate filter uses the SEND-side counter (requests we have sent
    // TO this peer) so we self-throttle before hitting the remote 3/300s
    // limit; the receive-side counter tracks how often this peer asked us
    // and is irrelevant for choosing whom to ask next.
    std::vector<peer_id> candidates;
    for (auto& _peer_item : _peer_states) {
            auto& id = _peer_item.first;
            auto& state = _peer_item.second;
        if (state.lifecycle_state == DLT_PEER_LIFECYCLE_ACTIVE && state.exchange_enabled) {
            if (!state.is_peer_exchange_send_rate_limited()) {
                candidates.push_back(id);
            }
        }
    }

    if (candidates.empty()) return;

    // Dynamic throttle: ensure no single peer is asked more than 3 times per 300s.
    //
    // With N exchange-enabled peers and a random pick each loop (5s interval):
    //   requests per peer per 300s ≈ 300s / 5s / N = 60 / N
    //   rate-limit threshold        = 3 requests / 300s
    //   safe minimum loop interval  = 300s / (3 × N) = 100s / N
    //
    // Examples:
    //   N=1  → min interval 100s  (was hardcoded 90s, now exact)
    //   N=2  → min interval  50s
    //   N=5  → min interval  20s
    //   N=20 → min interval   5s  (≥ loop tick, no extra throttle needed)
    //
    // We track _last_peer_exchange globally; the random peer pick spreads
    // load evenly across candidates so this global gate is sufficient.
    {
        size_t n = candidates.size();
        int64_t min_interval_us = (n >= 20)
            ? 0LL
            : static_cast<int64_t>(100'000'000LL / static_cast<int64_t>(n)); // 100s / N in microseconds
        if (min_interval_us > 0) {
            auto now = fc::time_point::now();
            if ((now - _last_peer_exchange_time).count() < min_interval_us) return;
            _last_peer_exchange_time = now;
        }
    }



    thread_local std::mt19937 peer_rng(std::hash<std::thread::id>{}(std::this_thread::get_id()) ^ uint32_t(fc::time_point::now().sec_since_epoch()));
    size_t idx = peer_rng() % candidates.size();
    peer_id chosen = candidates[idx];

    // Account for this outbound request so future calls of this function
    // can see we've already asked `chosen` and pick another candidate.
    auto cs_it = _peer_states.find(chosen);
    if (cs_it != _peer_states.end()) {
        cs_it->second.record_peer_exchange_request_sent();
        cs_it->second.peer_exchange_reply_pending = true;
    }

    send_message(chosen, message(dlt_peer_exchange_request()));
}

// ── Subnet diversity ─────────────────────────────────────────────────

uint32_t dlt_p2p_node::count_peers_in_subnet(const fc::ip::address& addr) const {
    uint32_t count = 0;
    for (auto& _peer_item : _peer_states) {
            auto& state = _peer_item.second;
        if (is_same_subnet(state.endpoint.get_address(), addr)) {
            count++;
        }
    }
    return count;
}

bool dlt_p2p_node::is_same_subnet(const fc::ip::address& a, const fc::ip::address& b) const {
    // /24 subnet check — compare first 3 bytes
    uint32_t a_ip = static_cast<uint32_t>(a);
    uint32_t b_ip = static_cast<uint32_t>(b);
    return (a_ip >> 8) == (b_ip >> 8);
}

// ── Block validation timeout ─────────────────────────────────────────

void dlt_p2p_node::block_validation_timeout() {
    for (auto& _peer_item : _peer_states) {
            auto& id = _peer_item.first;
            auto& state = _peer_item.second;
        if (state.has_pending_batch_timeout()) {
            wlog(DLT_LOG_RED "Block validation timeout for peer ${ep} (30s)" DLT_LOG_RESET,
                 ("ep", state.endpoint));
            record_packet_result(id, false);
            state.pending_block_batch_time = fc::time_point();
            // If spam threshold reached, soft_ban will happen via record_packet_result
        }
    }
}

// ── Periodic task ────────────────────────────────────────────────────

void dlt_p2p_node::periodic_known_peers_cleanup() {
    // Evict entries that have not been re-advertised in a peer-exchange reply
    // for KNOWN_PEER_STALE_HOURS, except those still tracked in _peer_states
    // (which manages their own lifecycle / reconnect schedule) or matching a
    // configured seed.
    auto now = fc::time_point::now();
    auto stale_threshold = now - fc::hours(KNOWN_PEER_STALE_HOURS);

    size_t removed = 0;
    for (auto it = _known_peers.begin(); it != _known_peers.end(); ) {
        // Entries created before last_seen existed carry a default time;
        // treat that as "unknown" and refresh once instead of evicting.
        if (it->last_seen == fc::time_point()) {
            it->last_seen = now;
            ++it;
            continue;
        }
        if (it->last_seen >= stale_threshold) {
            ++it;
            continue;
        }

        // Skip seeds and operator-trusted peers (always retry-worthy)
        bool is_seed = _trusted_peers.count(it->endpoint) > 0;
        for (const auto& sep : _seed_nodes) {
            if (sep == it->endpoint) { is_seed = true; break; }
        }
        if (is_seed) {
            it->last_seen = now;
            ++it;
            continue;
        }

        // Skip entries still actively tracked in _peer_states
        bool tracked = false;
        for (const auto& ps : _peer_states) {
            if (ps.second.endpoint == it->endpoint) { tracked = true; break; }
        }
        if (tracked) {
            it->last_seen = now;
            ++it;
            continue;
        }

        it = _known_peers.erase(it);
        ++removed;
    }

    if (removed > 0) {
        dlog(DLT_LOG_DGRAY "Evicted ${n} stale known-peer entries (>${h}h, total now=${t})" DLT_LOG_RESET,
             ("n", removed)("h", KNOWN_PEER_STALE_HOURS)("t", _known_peers.size()));
    }
}

void dlt_p2p_node::check_wedge_watchdog() {
    if (!_delegate) return;

    uint32_t our_head = _delegate->get_head_block_num();
    if (our_head == 0) return;  // not bootstrapped yet (or mid snapshot import)

    auto now = fc::time_point::now();

    // ── Corroborated network tip (anti-eclipse) ──────────────────────
    // _highest_seen_block_num is monotonic and peer-influenced: a single
    // malicious/buggy peer advertising an impossibly-high head would pin
    // `behind` open forever and, with the flag ON, drive an operator-invisible
    // auto-wipe under an eclipse scenario.  For this DESTRUCTIVE decision we
    // require corroboration — use the SECOND-highest head across established
    // (SYNCING/ACTIVE) peers, so no single outlier can move the tip.  Fewer
    // than WEDGE_MIN_CORROBORATING_PEERS established peers ⇒ we cannot
    // corroborate ⇒ do not arm the watchdog (network_tip collapses to 0).
    uint32_t highest_peer_head = 0, second_peer_head = 0, established_peers = 0;
    for (const auto& kv : _peer_states) {
        const auto& ps = kv.second;
        if (ps.lifecycle_state != DLT_PEER_LIFECYCLE_SYNCING &&
            ps.lifecycle_state != DLT_PEER_LIFECYCLE_ACTIVE) continue;
        uint32_t h = ps.peer_head_num;
        if (h == 0) continue;
        ++established_peers;
        if (h > highest_peer_head) { second_peer_head = highest_peer_head; highest_peer_head = h; }
        else if (h > second_peer_head) { second_peer_head = h; }
    }
    uint32_t network_tip = (established_peers >= WEDGE_MIN_CORROBORATING_PEERS)
                         ? second_peer_head : 0;

    uint32_t behind = (network_tip > our_head) ? (network_tip - our_head) : 0;

    // "Stuck behind" gate: far enough behind the CORROBORATED tip to be
    // suspicious.  An under-corroborated tip is 0, collapsing `behind` to 0 and
    // tripping this branch — so an eclipsed / low-peer node never arms.
    const uint32_t wedge_behind_threshold = WEDGE_BEHIND_THRESHOLD * slot_scale();
    if (behind <= wedge_behind_threshold) {
        if (_wedge_since != fc::time_point()) {
            ilog(DLT_LOG_GREEN "Wedge watchdog: caught up / under-corroborated (behind=${b} <= ${thr}, "
                 "corroborating_peers=${p}), clearing wedge timer (our_head=#${h})" DLT_LOG_RESET,
                 ("b", behind)("thr", wedge_behind_threshold)("p", established_peers)("h", our_head));
        }
        _wedge_since = fc::time_point();
        return;
    }

    // Behind this tick.  Open the window if not already open.
    if (_wedge_since == fc::time_point()) {
        _wedge_since = now;
        _wedge_window_head = our_head;
        _wedge_reject_last_total = _gap_rejected_total;
        _wedge_last_reject = fc::time_point();   // no rejection observed yet this window
        _wedge_last_relog = now;
        elog(DLT_LOG_RED "Wedge watchdog: node is ${b} blocks behind corroborated network tip "
             "(our_head=#${h}, network_tip=#${t}, corroborating_peers=${p}) — watching for a rejection "
             "livelock. Will confirm over ${c}s if head stays flat and rejections keep climbing." DLT_LOG_RESET,
             ("b", behind)("h", our_head)("t", network_tip)("p", established_peers)("c", WEDGE_CONFIRM_SEC));
        return;
    }

    // Window is open.  Head advancing at all means we are syncing, not wedged —
    // reset and re-arm (we're still behind, so a fresh window opens next tick).
    bool head_advanced = (our_head != _wedge_window_head);
    if (head_advanced) {
        ilog(DLT_LOG_GREEN "Wedge watchdog: head advanced (#${p} → #${h}) while behind — syncing, not wedged; "
             "resetting timer" DLT_LOG_RESET, ("p", _wedge_window_head)("h", our_head));
        _wedge_since = fc::time_point();
        return;
    }

    // "Rejections still climbing" = a NEW gap-fill rejection observed within the
    // last WEDGE_RELOG_SEC.  A once-captured baseline stays tripped for the whole
    // window after a single early rejection, so a node that took one rejection
    // then went silent (partial isolation) would falsely confirm.  Track the last
    // increment time instead, so "climbing" means SUSTAINED, not "happened once".
    if (_gap_rejected_total > _wedge_reject_last_total) {
        _wedge_reject_last_total = _gap_rejected_total;
        _wedge_last_reject = now;
    }
    bool rejects_climbed = (_wedge_last_reject != fc::time_point())
        && (now - _wedge_last_reject).count() <= int64_t(WEDGE_RELOG_SEC) * 1000000LL;
    uint32_t elapsed_sec = static_cast<uint32_t>((now - _wedge_since).count() / 1000000LL);

    // Loud periodic re-log while the wedge builds toward confirmation.
    if ((now - _wedge_last_relog).count() >= int64_t(WEDGE_RELOG_SEC) * 1000000LL) {
        _wedge_last_relog = now;
        elog(DLT_LOG_RED "Wedge watchdog: head flat at #${h} for ${s}s / ${c}s — behind=${b} "
             "(network_tip=#${t}, corroborating_peers=${p}), rejections ${rc} (total=${r})" DLT_LOG_RESET,
             ("h", our_head)("s", elapsed_sec)("c", WEDGE_CONFIRM_SEC)("b", behind)
             ("t", network_tip)("p", established_peers)
             ("rc", rejects_climbed ? "climbing" : "flat")("r", _gap_rejected_total));
    }

    if (!is_wedged(behind, head_advanced, rejects_climbed, elapsed_sec, wedge_behind_threshold)) return;

    // ── Confirmed wedge ──────────────────────────────────────────
    elog(DLT_LOG_RED "Wedge watchdog: CONFIRMED network wedge — head frozen at #${h} for ${s}s while "
         "${b} blocks behind (corroborated network_tip=#${t}), gap rejections total=${r}. State has "
         "diverged at/below LIB; fork-switch cannot recover — only wipe + snapshot re-import can." DLT_LOG_RESET,
         ("h", our_head)("s", elapsed_sec)("b", behind)("t", network_tip)("r", _gap_rejected_total));

    if (!_auto_resync_on_wedge) {
        elog(DLT_LOG_RED "Wedge watchdog: auto-resync-on-wedge is OFF — NOT exiting. Enable "
             "'auto-resync-on-wedge = true' for automatic snapshot re-bootstrap. Manual recovery: "
             "restart with a fresh state dir (docker compose up -d --force-recreate)." DLT_LOG_RESET);
        // Keep the window open but re-arm the relog timer so we emit the CONFIRMED
        // line at WEDGE_RELOG_SEC cadence rather than every 5s tick.
        _wedge_last_relog = now;
        return;
    }

    // Write the force_resync marker next to shared_memory.bin so the supervised
    // restart re-bootstraps from a trusted snapshot (see chain plugin_startup).
    bool marker_written = false;
    if (!_state_dir.empty()) {
        std::string marker_path = _state_dir;
        if (marker_path.back() != '/' && marker_path.back() != '\\') marker_path += '/';
        marker_path += "force_resync";
        try {
            std::ofstream f(marker_path);
            f << "reason=wedged-behind-network\n"
              << "our_head=" << our_head << "\n"
              << "network_tip=" << network_tip << "\n"
              << "highest_seen=" << _highest_seen_block_num << "\n"
              << "behind=" << behind << "\n"
              << "gap_rejected_total=" << _gap_rejected_total << "\n"
              << "sustained_sec=" << elapsed_sec << "\n"
              << "detected_at_us=" << now.time_since_epoch().count() << "\n";
            f.flush();
            marker_written = f.good();
        } catch (...) {
            marker_written = false;
        }
        if (marker_written)
            elog(DLT_LOG_RED "Wedge watchdog: wrote force_resync marker at ${p}" DLT_LOG_RESET, ("p", marker_path));
        else
            elog(DLT_LOG_RED "Wedge watchdog: FAILED to write force_resync marker at ${p}" DLT_LOG_RESET, ("p", marker_path));
    } else {
        elog(DLT_LOG_RED "Wedge watchdog: no state dir configured — cannot write force_resync marker. "
             "Exiting anyway; operator must re-bootstrap manually." DLT_LOG_RESET);
    }

    elog(DLT_LOG_RED "Wedge watchdog: exiting process (code 2) for supervised snapshot re-bootstrap." DLT_LOG_RESET);
    std::cerr << "FATAL: node wedged behind network (behind=" << behind
              << ", head=" << our_head << ", tip=" << network_tip
              << "). Wrote force_resync marker=" << (marker_written ? "yes" : "no")
              << "; exiting for snapshot re-bootstrap." << std::endl;
    std::_Exit(2);
}

void dlt_p2p_node::periodic_task() {
    if (!_dead_fibers.empty()) {
    std::vector<fc::future<void>> to_clean;
    to_clean.swap(_dead_fibers);
    for (auto& f : to_clean) {
        try {
            // Nu apela ready() — poate crapa dacă promise e distrus
            // cancel_and_wait are acum garda valid() după fix-ul din future.hpp
            f.cancel_and_wait(__FUNCTION__);
        } catch (...) {}
        // Eliberează explicit promise-ul imediat după
        f = fc::future<void>();
    }
}
    // Non-DB-access housekeeping always runs.
    try { periodic_reconnect_check(); }
        catch (const fc::exception& e) { wlog("periodic_reconnect_check: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("periodic_reconnect_check: ${e}", ("e", std::string(e.what()))); }
    try { periodic_lifecycle_timeout_check(); }
        catch (const fc::exception& e) { wlog("periodic_lifecycle_timeout_check: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("periodic_lifecycle_timeout_check: ${e}", ("e", std::string(e.what()))); }
    try { block_validation_timeout(); }
        catch (const fc::exception& e) { wlog("block_validation_timeout: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("block_validation_timeout: ${e}", ("e", std::string(e.what()))); }
    try { periodic_mempool_cleanup(); }
        catch (const fc::exception& e) { wlog("periodic_mempool_cleanup: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("periodic_mempool_cleanup: ${e}", ("e", std::string(e.what()))); }

    // When block processing is paused (snapshot creation in progress),
    // skip periodic operations that need database read locks.  The snapshot
    // holds a strong read lock for 30-120s; trying to acquire another read
    // lock from this fiber would time out and cascade into peer disconnections.
    if (_block_processing_paused) {
        // Still check banned peers for unban -- no DB access needed.
        try {
            for (auto& _peer_item : _peer_states) {
                    auto& state = _peer_item.second;
                if (state.lifecycle_state == DLT_PEER_LIFECYCLE_BANNED) {
                    auto ban_dur = (state.ban_duration_sec > 0) ? state.ban_duration_sec : BAN_DURATION_SEC;
                    auto elapsed = fc::time_point::now() - state.state_entered_time;
                    if (elapsed.count() > ban_dur * 1000000) {
                        state.lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;
                        state.disconnected_since = fc::time_point::now();
                        state.next_reconnect_attempt = fc::time_point::now() + fc::seconds(30);
                        ilog("Unbanning peer ${ep}", ("ep", state.endpoint));
                    }
                }
            }
        } catch (const fc::exception& e) { wlog("unban_check(paused): ${e}", ("e", e.to_detail_string())); }
          catch (const std::exception& e) { wlog("unban_check(paused): ${e}", ("e", std::string(e.what()))); }
        return;
    }

    // Normal path: all periodic operations run.
    // A hello reports a snapshot, not a subscription. Refresh the advertised
    // LIB even in a quiet but healthy network. This helps a peer only when this
    // node has upgraded; old nodes do not send periodic statuses themselves.
    try { periodic_chain_status(); }
        catch (const fc::exception& e) { wlog("periodic_chain_status: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("periodic_chain_status: ${e}", ("e", std::string(e.what()))); }
    try { sync_stagnation_check(); }
        catch (const fc::exception& e) { wlog("sync_stagnation_check: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("sync_stagnation_check: ${e}", ("e", std::string(e.what()))); }
    try { check_sync_catchup(); }   // P26 fix: periodic catch-up detection
        catch (const fc::exception& e) { wlog("check_sync_catchup: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("check_sync_catchup: ${e}", ("e", std::string(e.what()))); }
    try { check_forward_behind(); } // P27 fix: detect falling behind in FORWARD mode
        catch (const fc::exception& e) { wlog("check_forward_behind: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("check_forward_behind: ${e}", ("e", std::string(e.what()))); }
    try { check_forward_stagnation(); } // P37 fix: detect head stuck in FORWARD mode
        catch (const fc::exception& e) { wlog("check_forward_stagnation: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("check_forward_stagnation: ${e}", ("e", std::string(e.what()))); }
    try { request_gap_fill(); }     // P36 fix: fill gaps via exchange-enabled peers
        catch (const fc::exception& e) { wlog("request_gap_fill: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("request_gap_fill: ${e}", ("e", std::string(e.what()))); }
    try { check_wedge_watchdog(); } // self-heal: detect rejection-livelock wedge behind the network
        catch (const fc::exception& e) { wlog("check_wedge_watchdog: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("check_wedge_watchdog: ${e}", ("e", std::string(e.what()))); }
    try { periodic_peer_exchange(); }
        catch (const fc::exception& e) { wlog("periodic_peer_exchange: ${e}", ("e", e.to_detail_string())); }
        catch (const std::exception& e) { wlog("periodic_peer_exchange: ${e}", ("e", std::string(e.what()))); }

    // Hourly: prune stale _known_peers entries (older than KNOWN_PEER_STALE_HOURS).
    {
        auto now = fc::time_point::now();
        if (_last_known_peers_cleanup == fc::time_point() ||
            (now - _last_known_peers_cleanup).count() >= 3600LL * 1000000LL) {
            _last_known_peers_cleanup = now;
            try { periodic_known_peers_cleanup(); }
                catch (const fc::exception& e) { wlog("periodic_known_peers_cleanup: ${e}", ("e", e.to_detail_string())); }
                catch (const std::exception& e) { wlog("periodic_known_peers_cleanup: ${e}", ("e", std::string(e.what()))); }
        }
    }

    // Post-pause catchup: drain queued blocks and/or clear the flag
    // when caught up.
    // A queued tail is drained even with the flag down: transition_to_forward() clears the
    // flag without looking at the queue.
    if ((_catchup_after_pause || !_paused_block_queue.empty()) && _delegate) {
        try {
            drain_paused_block_queue();
            clear_catchup_after_pause_if_caught_up();
        } catch (const fc::exception& e) { wlog("catchup_after_pause: ${e}", ("e", e.to_detail_string())); }
          catch (const std::exception& e) { wlog("catchup_after_pause: ${e}", ("e", std::string(e.what()))); }
    }

    // Log node status every 1 minute (12 cycles at 5s)
    _status_log_counter++;
    if (_status_log_counter >= 12) {
        _status_log_counter = 0;
        try { log_node_status(); }
            catch (const fc::exception& e) { wlog("log_node_status: ${e}", ("e", e.to_detail_string())); }
            catch (const std::exception& e) { wlog("log_node_status: ${e}", ("e", std::string(e.what()))); }
    }

    // Log peer stats at configured interval (counter tracks seconds, ticks are 5s)
    _stats_log_counter += 5;
    if (_stats_log_counter >= _stats_log_interval_sec) {
        _stats_log_counter = 0;
        try { log_peer_stats(); }
            catch (const fc::exception& e) { wlog("log_peer_stats: ${e}", ("e", e.to_detail_string())); }
            catch (const std::exception& e) { wlog("log_peer_stats: ${e}", ("e", std::string(e.what()))); }
    }

    // Check banned peers for unban
    try {
        for (auto& _peer_item : _peer_states) {
                auto& state = _peer_item.second;
            if (state.lifecycle_state == DLT_PEER_LIFECYCLE_BANNED) {
                auto ban_dur = (state.ban_duration_sec > 0) ? state.ban_duration_sec : BAN_DURATION_SEC;
                auto elapsed = fc::time_point::now() - state.state_entered_time;
                if (elapsed.count() > ban_dur * 1000000) {
                    state.lifecycle_state = DLT_PEER_LIFECYCLE_DISCONNECTED;
                    state.disconnected_since = fc::time_point::now();
                    state.next_reconnect_attempt = fc::time_point::now() + fc::seconds(30);
                    ilog("Unbanning peer ${ep}", ("ep", state.endpoint));
                }
            }
        }
    } catch (const fc::exception& e) { wlog("unban_check: ${e}", ("e", e.to_detail_string())); }
      catch (const std::exception& e) { wlog("unban_check: ${e}", ("e", std::string(e.what()))); }
}

// ── Accept loop ─────────────────────────────────────────────────

void dlt_p2p_node::accept_loop() {
    ilog("DLT P2P accept loop started");

    while (_running) {
        try {
            auto sock = std::make_shared<fc::tcp_socket>();
            _tcp_server.accept(*sock);

            if (!_running) {
                sock->close();
                return;
            }

            // Check max connections
            if (_connections.size() >= _max_connections) {
                wlog("Rejecting incoming connection: max connections reached (${m})",
                     ("m", _max_connections));
                sock->close();
                continue;
            }

            peer_id pid = _next_peer_id++;
            _connections[pid] = sock;

            auto& state = _peer_states[pid];
            try {
                state.endpoint = sock->remote_endpoint();
            } catch (...) {
                state.endpoint = fc::ip::endpoint();
            }

            // Per-IP dedup: if we already have an active connection from this
            // IP address, reject the duplicate to prevent broadcast amplification.
            // The existing connection may be outbound (port 2001) or a prior
            // incoming connection on a different ephemeral port.
            fc::ip::address incoming_ip = state.endpoint.get_address();

            // Blocklist check: reject IPs that recently sent oversized/malformed data.
            if (is_ip_blocked((uint32_t)incoming_ip)) {
                dlog("Rejecting blocked IP ${ip} (sent oversized/malformed message)",
                     ("ip", incoming_ip));
                _peer_states.erase(pid);
                _connections.erase(pid);
                sock->close();
                continue;
            }

           /* peer_id existing = find_active_peer_by_ip(incoming_ip);
            if (existing != INVALID_PEER_ID) {
                auto ex_it = _peer_states.find(existing);
                auto ex_ep = (ex_it != _peer_states.end()) ? ex_it->second.endpoint : fc::ip::endpoint();
                dlog(DLT_LOG_DGRAY "Rejecting duplicate incoming connection from ${ip} "
                     "(already connected as peer ${existing} at ${ex_ep})" DLT_LOG_RESET,
                     ("ip", state.endpoint)("existing", existing)("ex_ep", ex_ep));
                _peer_states.erase(pid);
                _connections.erase(pid);
                sock->close();
                continue;
            }*/
             // NOTE: We do NOT reject here based on IP address alone.
            // Multiple nodes behind the same NAT share the same public IP but
            // have different P2P ports and unique node_ids.  Deduplication of
            // truly-duplicate connections (same node reconnecting) is done
            // post-hello in on_dlt_hello() by comparing node_id values.

            // Isolated-peers: only accept inbound from configured seed IPs.
            if (_isolated_peers) {
                bool is_seed = false;
                for (const auto& seed_ep : _seed_nodes) {
                    if (seed_ep.get_address() == incoming_ip) { is_seed = true; break; }
                }
                if (!is_seed) {
                    dlog(DLT_LOG_DGRAY "Isolated-peers: rejecting inbound from non-seed ${ip}" DLT_LOG_RESET,
                         ("ip", state.endpoint));
                    _peer_states.erase(pid);
                    _connections.erase(pid);
                    sock->close();
                    continue;
                }
            }

            state.lifecycle_state = DLT_PEER_LIFECYCLE_HANDSHAKING;
            state.state_entered_time = fc::time_point::now();
            state.connected_since = fc::time_point::now();
            state.is_incoming = true;

            // Do NOT add incoming random-port endpoints to _known_peers.
            // Ephemeral client ports (e.g. 35048) are not listening P2P servers
            // and should never be reconnected to or shared in peer exchange.

            // Send hello
            send_message(pid, message(build_hello_message()));
            ilog(DLT_LOG_GREEN "Accepted incoming connection from ${ep}" DLT_LOG_RESET,
                 ("ep", state.endpoint));

            // Start read loop as a fiber
            start_read_loop(pid);

        } catch (const fc::canceled_exception&) {
            ilog("DLT P2P accept loop canceled");
            return;
        } catch (const fc::exception& e) {
            elog("Error in accept loop: ${e}", ("e", e.to_detail_string()));
            if (_running) fc::usleep(fc::seconds(1));
        }
    }
}

// ── Read loop (runs as fiber on p2p thread) ──────────────────────────

void dlt_p2p_node::start_read_loop(peer_id peer) {
    auto it = _connections.find(peer);
    if (it == _connections.end() || !it->second) return;

    // Capture socket by value for the fiber
    auto sock = it->second;

    _read_fibers[peer] = _thread->async([this, peer, sock]() -> void {
        auto ep_it_rl = _peer_states.find(peer);
        auto ep_str_rl = (ep_it_rl != _peer_states.end()) ? std::string(ep_it_rl->second.endpoint) : std::to_string(peer);
        ilog(DLT_LOG_DGRAY "Read loop started for peer ${ep}" DLT_LOG_RESET, ("ep", ep_str_rl));

        // handle_disconnect() yields (cancel_and_wait).  Yielding while an
        // exception is being handled poisons the P2P thread's per-thread
        // current-exception state, after which every fc::usleep/yield trips the
        // yield_until assert and the periodic fiber busy-loops forever (p97).
        // So no disconnect path below calls it from inside a catch: each records
        // the reason and breaks, and the single call runs after all catches have
        // unwound.
        const char* disconnect_reason = nullptr;
        bool disconnect_skip_backoff = false;
        try {
            while (_running) {
                // Read message header (8 bytes: size + msg_type)
                message_header hdr;
                try {
                    size_t total_read = 0;
                    while (total_read < sizeof(message_header)) {
                        auto r = sock->readsome(
                            reinterpret_cast<char*>(&hdr) + total_read,
                            sizeof(message_header) - total_read);
                        if (r == 0) throw fc::eof_exception();
                        total_read += r;
                    }
                } catch (const fc::eof_exception&) {
                    disconnect_reason = "connection closed";
                    break;
                }

                // Validate message size
                if (hdr.size > MAX_MESSAGE_SIZE) {
                    auto ep_it = _peer_states.find(peer);
                    std::string ep_str;
                    uint32_t peer_ip = 0;
                    if (ep_it != _peer_states.end()) {
                        ep_str = std::string(ep_it->second.endpoint);
                        peer_ip = (uint32_t)ep_it->second.endpoint.get_address();
                    } else {
                        ep_str = std::to_string(peer);
                    }
                    wlog(DLT_LOG_ORANGE "Oversized message (${s} bytes, max=${m}) from peer ${ep} — blocking IP for ${d}s" DLT_LOG_RESET,
                         ("s", hdr.size)("m", MAX_MESSAGE_SIZE)("ep", ep_str)("d", BLOCKED_IP_DURATION_SEC));
                    if (peer_ip) block_incoming_ip(peer_ip, "oversized message (" + std::to_string(hdr.size) + " bytes)");
                    disconnect_reason = "oversized message";
                    disconnect_skip_backoff = true;
                    break;
                }

                // Read message data
                std::vector<char> data(hdr.size);
                if (hdr.size > 0) {
                    try {
                        size_t total_read = 0;
                        while (total_read < hdr.size) {
                            auto r = sock->readsome(
                                data.data() + total_read,
                                hdr.size - total_read);
                            if (r == 0) throw fc::eof_exception();
                            total_read += r;
                        }
                    } catch (const fc::eof_exception&) {
                        disconnect_reason = "connection closed during read";
                        break;
                    }
                }

                // Construct message and dispatch
                message msg;
                msg.size = hdr.size;
                msg.msg_type = hdr.msg_type;
                msg.data = std::move(data);

                // Dispatch and check for stream desync.
                // on_message returns false when a deserialization error
                // left the TCP read cursor at an unknown offset —
                // no recovery possible, disconnect immediately.
                bool msg_ok = on_message(peer, msg);
                publish_connection_count();   // hello, sync and ban change the count here
                if (!msg_ok || !_running) {
                    disconnect_reason = "deserialization error";
                    break;
                }
            }
        } catch (const fc::canceled_exception&) {
            // Normal cancellation during shutdown
        } catch (const fc::exception& e) {
            // Detect common transient TCP errors and log them at info level
            // with a short, human-friendly message instead of the full stack trace.
            const auto& detail = e.to_detail_string();
            bool is_transient =
                detail.find("Connection reset by peer") != std::string::npos ||
                detail.find("forcibly closed") != std::string::npos ||           // Windows WSA 10054
                detail.find("Connection refused") != std::string::npos ||
                detail.find("actively refused") != std::string::npos ||          // Windows WSA 10061
                detail.find("Broken pipe") != std::string::npos ||
                detail.find("connection was aborted") != std::string::npos ||    // Windows WSA 10053
                detail.find("end of stream") != std::string::npos ||
                detail.find("End of file") != std::string::npos ||
                detail.find("Operation aborted") != std::string::npos ||
                detail.find("operation aborted") != std::string::npos ||         // Windows WSA 10004
                detail.find("Network is unreachable") != std::string::npos ||
                detail.find("network is unreachable") != std::string::npos ||    // Windows WSA 10051
                detail.find("No route to host") != std::string::npos ||
                detail.find("Connection timed out") != std::string::npos ||
                detail.find("timed out") != std::string::npos ||
                detail.find("Host is unreachable") != std::string::npos ||
                detail.find("host unreachable") != std::string::npos;            // Windows WSA 10065
            // Backup: match on numeric Windows error codes in case the message
            // text was garbled by locale encoding before the asio.cpp UTF-8 fix.
            if (!is_transient) {
                static const std::string kSysTag = "[system:";
                auto pos = detail.find(kSysTag);
                if (pos != std::string::npos) {
                    auto end = detail.find(']', pos);
                    if (end != std::string::npos) {
                        int sys_code = std::stoi(detail.substr(pos + kSysTag.size(), end - pos - kSysTag.size()));
                        if (sys_code == 10054 ||  // WSAECONNRESET  — connection reset by peer
                            sys_code == 10061 ||  // WSAECONNREFUSED — connection refused
                            sys_code == 10053 ||  // WSAECONNABORTED — connection aborted
                            sys_code == 10065 ||  // WSAEHOSTUNREACH — host unreachable
                            sys_code == 10051 ||  // WSAENETUNREACH  — network unreachable
                            sys_code == 10004 ||  // WSAEINTR        — operation aborted
                            sys_code == 121)      // ERROR_SEM_TIMEOUT — semaphore timeout
                            is_transient = true;
                    }
                }
            }
            bool is_benign_close =
                detail.find("Bad file descriptor") != std::string::npos ||
                detail.find("bad file descriptor") != std::string::npos ||
                detail.find("invalid argument") != std::string::npos;            // Windows: closed socket reuse

            if (is_benign_close) {
                dlog(DLT_LOG_DGRAY "Peer ${ep} read canceled (socket already closed)" DLT_LOG_RESET,
                     ("ep", ep_str_rl));
            } else if (is_transient) {
                ilog(DLT_LOG_DGRAY "Peer ${ep} disconnected: ${msg}" DLT_LOG_RESET,
                     ("ep", ep_str_rl)("msg", std::string(e.what())));
            } else {
                wlog("Read loop error for peer ${ep}: ${e}",
                     ("ep", ep_str_rl)("e", detail));
            }
            disconnect_reason = "read error";
        }

        // All catches above have unwound, so std::current_exception() is null
        // again and it is safe to yield here.  Calling handle_disconnect() from
        // inside any of the catches would poison this thread's exception state
        // (p97) — see the note at the top of this fiber.
        if (disconnect_reason) handle_disconnect(peer, disconnect_reason, disconnect_skip_backoff);

        ilog("Read loop ended for peer ${ep}", ("ep", ep_str_rl));
    }, "dlt read_loop");
}

} // namespace network
} // namespace graphene
