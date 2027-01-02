#pragma once

#include <graphene/network/dlt_p2p_messages.hpp>
#include <graphene/network/dlt_p2p_peer_state.hpp>
#include <graphene/network/dlt_vote_cache.hpp>
#include <graphene/network/message.hpp>

#include <graphene/protocol/block.hpp>
#include <graphene/protocol/transaction.hpp>

#include <fc/crypto/elliptic.hpp>
#include <fc/network/ip.hpp>
#include <fc/network/tcp_socket.hpp>
#include <fc/time.hpp>
#include <fc/thread/future.hpp>

#include <map>
#include <set>
#include <string>
#include <vector>
#include <functional>
#include <atomic>
#include <algorithm>

namespace graphene {
namespace network {

/**
 *  Result of accepting a block via dlt_p2p_delegate::accept_block().
 *  Distinguishes between full application, fork-db-only storage, and
 *  outright rejection so the P2P layer can decide whether to
 *  retransmit, update peer state, etc.
 */
enum class dlt_block_accept_result {
    ACCEPTED,       ///< Block was pushed to the chain (became head or fork_db head)
    FORK_DB_ONLY,  ///< Block stored in fork_db but not applied (unlinkable / competing fork)
    ALREADY_KNOWN, ///< Block is already on our chain (duplicate from another peer)
    DEAD_FORK,     ///< Block from a different fork whose parent is not in fork_db (at/below head)
    REJECTED       ///< Block failed validation entirely (bad signature, etc.)
};

// ── Operator-facing snapshots ─────────────────────────────────────────
// Plain data copies of the P2P state, returned on demand by the admin API. They must be
// read on the P2P thread (the maps they copy belong to it); everything here is already
// formatted (no fc types) so the HTTP layer stays free of network internals.

struct dlt_peer_report_entry {
    std::string endpoint;
    std::string node_id;            ///< hex of public_key_data, empty before hello
    std::string lifecycle;          ///< CONNECTING / HANDSHAKING / SYNCING / ACTIVE / DISCONNECTED / BANNED
    std::string node_status;        ///< SYNC / FORWARD, as last seen from the peer
    std::string fork_status;        ///< NORMAL / LOOKING_RESOLUTION / MINORITY
    bool        incoming = false;
    bool        trusted = false;
    bool        exchange_enabled = false;
    bool        fork_alignment = false;
    uint32_t    connected_sec = 0;
    uint32_t    peer_head = 0;
    uint32_t    peer_lib = 0;
    uint32_t    peer_dlt_earliest = 0;
    uint32_t    peer_dlt_latest = 0;
    int64_t     head_lag = 0;       ///< our head - peer head; negative = the peer is ahead
    uint32_t    spam_strikes = 0;
    std::string ban_reason;
    uint32_t    ban_duration_sec = 0;
    uint32_t    reconnect_backoff_sec = 0;
    uint32_t    next_reconnect_in_sec = 0;
};

struct dlt_peer_report {
    uint64_t    uptime_sec = 0;
    std::string node_status;
    std::string fork_status;
    bool        paused = false;
    bool        isolated_peers = false;
    bool        catching_up = false;
    uint32_t    our_head = 0;
    uint32_t    our_lib = 0;
    uint32_t    dlt_earliest = 0;
    uint32_t    dlt_latest = 0;
    uint32_t    connection_count = 0;
    uint32_t    active_count = 0;
    uint32_t    max_connections = 0;
    uint32_t    known_peers = 0;
    uint32_t    trusted_peers = 0;
    uint32_t    banned_peers = 0;
    uint32_t    best_peer_head = 0;
    int64_t     best_peer_head_lag = 0;  ///< our head - best peer head; negative = behind
    uint32_t    peers_ahead = 0;
    std::vector<dlt_peer_report_entry> peers;
};

/**
 *  @class dlt_p2p_delegate
 *  @brief Callback interface between dlt_p2p_node and the chain/plugin layer.
 *
 *  Implemented by p2p_plugin_impl to provide chain state queries
 *  and block/transaction handling. Similar to the old node_delegate.
 */
struct dlt_chain_position {
    block_id_type head_id, lib_id;
    uint32_t head_num = 0, lib_num = 0;
};

class dlt_p2p_delegate {
public:
    virtual ~dlt_p2p_delegate() = default;

    // ── Chain state queries ──────────────────────────────────────
    // These four values must describe the same chain state.
    virtual dlt_chain_position get_chain_position() const = 0;
    virtual block_id_type  get_head_block_id() const = 0;
    virtual uint32_t       get_head_block_num() const = 0;
    virtual block_id_type  get_lib_block_id() const = 0;
    virtual uint32_t       get_lib_block_num() const = 0;
    virtual uint32_t       get_dlt_earliest_block() const = 0;
    virtual uint32_t       get_dlt_latest_block() const = 0;
    virtual bool           is_emergency_consensus_active() const = 0;
    virtual bool           has_emergency_private_key() const = 0;
    virtual bool           is_dlt_mode() const = 0;
    /// Live slot length in seconds (3 before HF16, 1 after). Block-count
    /// thresholds in the node are multiplied by CHAIN_BLOCK_INTERVAL / this.
    virtual uint32_t       block_interval() const { return CHAIN_BLOCK_INTERVAL; }

    // ── Block queries ────────────────────────────────────────────
    virtual fc::optional<signed_block> read_block_by_num(uint32_t block_num) const = 0;
    virtual bool           block_exists_in_log_or_fork_db(uint32_t block_num, block_id_type& id_out) const = 0;
    virtual bool           is_block_known(const block_id_type& id) const = 0;

    // ── Block/transaction handling ───────────────────────────────
    virtual dlt_block_accept_result accept_block(const signed_block& block, bool sync_mode) = 0;
    virtual bool           accept_transaction(const signed_transaction& trx) = 0;
    // Verify a block vote (scheduled validator, signature over block_vote_digest)
    // and record it. True = valid and not seen before, so it is worth relaying.
    // Non-pure: test delegates that never see votes need not implement it.
    virtual bool           accept_block_vote(const dlt_block_vote_message& vote) { return false; }
    // Same contract for a timeout vote (scheduled validator, signature over
    // block_timeout_digest). True = valid and new, worth relaying.
    virtual bool           accept_timeout_vote(const dlt_timeout_vote_message& vote) { return false; }
    // Same contract for an HF18 vote, which also names the block whose QC it saw.
    virtual bool           accept_timeout_vote_v2(const dlt_timeout_vote_v2_message& vote) { return false; }
    // Re-verify a gossiped block QC against our own schedule and keep it if it is
    // better than the one we hold. On success, replace msg.cert with the verified
    // quorum so the network relays only signatures checked by the chain.
    virtual bool           accept_block_qc(dlt_block_qc_message& msg) { return false; }

    // ── Fork resolution ──────────────────────────────────────────
    virtual int            compare_fork_branches(const block_id_type& a, const block_id_type& b) const = 0;
    virtual std::vector<block_id_type> get_fork_branch_tips() const = 0;
    virtual void           switch_to_fork(const block_id_type& new_head) = 0;
    virtual bool           is_head_on_branch(const block_id_type& tip) const = 0;

    // ── TaPoS / mempool helpers ──────────────────────────────────
    virtual bool           is_tapos_block_known(uint32_t ref_block_num, uint32_t ref_block_prefix) const = 0;
    virtual bool           check_tapos_block_summary(uint32_t ref_block_num, uint32_t ref_block_prefix) const = 0;
    virtual void           resync_from_lib(bool force_emergency) = 0;

    // Called on every SYNC→FORWARD transition so the chain plugin's
    // currently_syncing flag is cleared.  P2P sets currently_syncing=true
    // via call_accept_block(sync_mode=true) during bulk sync; without this
    // call the flag stays true after sync ends until the next FORWARD-mode
    // block arrives.  If our validators are the only remaining producers and
    // are themselves blocked by is_syncing()→not_synced, that arrival never
    // happens — causing indefinite silent production deadlock (p72: 570 s gap).
    virtual void           clear_syncing() = 0;
};

/**
 *  @class dlt_p2p_node
 *  @brief DLT-specific P2P node replacing the old Graphene synopsis-based node.
 */
class dlt_p2p_node {
    friend struct dlt_p2p_node_test_access;  // tests/consensus_sim/scenarios/test_p2p_slot_scale.cpp
public:
    explicit dlt_p2p_node(const std::string& user_agent);
    ~dlt_p2p_node();

    // ── Configuration ────────────────────────────────────────────
    void set_delegate(dlt_p2p_delegate* del);
    void set_listen_endpoint(const fc::ip::endpoint& ep, bool wait_if_busy = true);
    void add_seed_node(const fc::ip::endpoint& ep);
    void set_max_connections(uint32_t max_conn);
    void set_thread(fc::thread& t);

    void set_dlt_block_log_max_blocks(uint32_t max_blocks);
    void set_peer_max_disconnect_hours(uint32_t hours);
    void set_mempool_limits(uint32_t max_tx, uint32_t max_bytes, uint32_t max_tx_size, uint32_t max_expiration_hours);
    void set_peer_exchange_limits(uint32_t max_per_reply, uint32_t max_per_subnet, uint32_t min_uptime_sec);
    void set_stats_log_interval(uint32_t seconds);
    // When enabled, the node only connects to configured seed nodes and rejects
    // all inbound connections from non-seed IPs.  Peer exchange is suppressed
    // both outbound (no requests sent) and inbound (empty reply returned).
    void set_isolated_peers(bool isolated);

    // Wedged-behind-network watchdog configuration.
    // _state_dir is the directory that holds shared_memory.bin — the force_resync
    // marker must live there so it persists exactly as long as the state it
    // condemns.  auto_resync_on_wedge gates the destructive std::_Exit action:
    // when OFF (default) the watchdog only elogs on a confirmed wedge.
    void set_state_dir(const std::string& dir);
    void set_auto_resync_on_wedge(bool enabled);

    // Registers a callback that returns a compact witness-state string.
    // Called during FORWARD stagnation logs so the P2P layer can include
    // witness production state without taking a plugin dependency.
    void set_witness_diag_provider(std::function<std::string()> fn);

    // ── Lifecycle ────────────────────────────────────────────────
    void start();
    void close();

    // ── Broadcast (called by p2p_plugin) ─────────────────────────
    void broadcast_block(const signed_block& block);
    void broadcast_block_post_validation(
        const block_id_type& block_id,
        const std::string& witness_account,
        const signature_type& validator_signature,
        uint32_t round);
    void broadcast_timeout_vote(uint32_t round, uint32_t high_qc_round,
                                const std::string& validator, const signature_type& signature);
    // HF18: the same vote with the block whose QC it names. Goes only to peers that
    // advertise DLT_CAP_TIMEOUT_VOTE_V2 (a 4.3.x node cannot parse the struct).
    void broadcast_timeout_vote_v2(uint32_t round, uint32_t high_qc_round,
                                   const block_id_type& high_qc_block_id,
                                   const std::string& validator, const signature_type& signature);
    // Re-broadcast a QC we hold. Sent to every capable peer, not deduplicated: this
    // is how a certificate formed before a restart finds the nodes that lost it.
    void broadcast_block_qc(const graphene::protocol::block_qc_certificate& cert);
    void broadcast_transaction(const signed_transaction& trx);
    void broadcast_chain_status();

    // ── State queries (called by p2p_plugin) ─────────────────────
    uint32_t    get_connection_count() const;   // p2p thread only: walks the peer map
    // Any thread: the count as of the p2p thread's last publish (after each message,
    // each disconnect and each 5 s periodic tick), without waiting on the p2p thread.
    uint32_t    get_published_connection_count() const {
        return _published_connection_count.load(std::memory_order_relaxed);
    }
    fc::time_point get_last_network_block_time() const;
    void        set_block_production(bool producing);
    void        resync_from_lib(bool force_emergency = false);
    void        trigger_resync();
    void        reconnect_seeds();
    void        pause_block_processing();
    void        resume_block_processing();
    void        reset_peers_after_recovery();

    // ── Our node state ───────────────────────────────────────────
    dlt_node_status get_node_status() const { return _node_status; }
    dlt_fork_status get_fork_status() const { return _fork_status; }
    bool is_on_majority_fork() const;

    // ── Peer last-irreversible-block corroboration (read from ANY thread) ──
    // How many active configured seed/trusted endpoints report a LIB above ours,
    // and the highest such reported number. These numeric claims are unsigned;
    // the cache does not verify a certificate, peer identity, or branch ancestry.
    //
    // The emergency master consults this before signing a committee block. It is
    // exempt from the "last N blocks are all ours" isolation scan by design (every
    // block IS ours), and its own head keeps moving, so neither the isolation scan
    // nor the stalled-sync escalation can see that the network went elsewhere --
    // measured 02.11.2026: api.viz.world served a minority committee fork for 18 min.
    //
    // Pure atomics: safe on the witness production thread, no p2p-thread hop. The
    // values are refreshed on the p2p thread whenever a peer's claim changes.
    struct peer_lib_view {
        uint32_t peers_above_our_lib = 0;  ///< active seed/trusted peers whose LIB is strictly above ours
        uint32_t best_peer_lib = 0;        ///< highest LIB claimed by any active seed/trusted peer
        uint32_t our_lib = 0;              ///< our LIB at the last refresh
        bool consistent = true;           ///< false only if a concurrent update prevented a stable read
        uint32_t witnesses = 0;            ///< active seed/trusted peers that advertised any LIB
    };
    peer_lib_view get_peer_lib_view() const noexcept {
        for (unsigned attempt = 0; attempt < 4; ++attempt) {
            const auto version = _peer_lib_version.load(std::memory_order_seq_cst);
            if (version & 1) continue;
            peer_lib_view v;
            v.peers_above_our_lib = _peers_above_our_lib.load(std::memory_order_seq_cst);
            v.best_peer_lib = _best_peer_lib.load(std::memory_order_seq_cst);
            v.our_lib = _cached_our_lib.load(std::memory_order_seq_cst);
            v.witnesses = _lib_witnesses.load(std::memory_order_seq_cst);
            if (_peer_lib_version.load(std::memory_order_seq_cst) == version) return v;
        }
        peer_lib_view v;
        // Не удалось взять согласованный снимок за 4 попытки: значения читаем, но помечаем
        // несогласованность — потребитель обязан считать пару head/LIB недоказанной.
        v.consistent = false;
        v.peers_above_our_lib = _peers_above_our_lib.load(std::memory_order_acquire);
        v.best_peer_lib = _best_peer_lib.load(std::memory_order_acquire);
        v.our_lib = _cached_our_lib.load(std::memory_order_acquire);
        v.witnesses = _lib_witnesses.load(std::memory_order_acquire);
        return v;
    }

    // ── Operator control (admin API) ─────────────────────────────
    // All three must be called on the P2P thread: they touch the peer maps.
    //
    // add_peer() starts dialing immediately and remembers the endpoint so the periodic
    // reconnect loop keeps retrying it. trusted=true additionally makes the peer
    // exempt from soft-bans: a trusted node that sends bad data is disconnected and
    // retried instead of being banned for an hour.
    void add_peer(const fc::ip::endpoint& ep, bool trusted);
    // Clears local and remote soft-bans, resets backoff and re-dials. Returns the number
    // of peer entries that carried a ban.
    uint32_t clear_banned_peers();
    // Read-only copy of the state served by admin.p2p.status / the /ui/ page.
    dlt_peer_report get_peer_report() const;

    // True when block production should be deferred: either during
    // a block-processing pause (snapshot creation holding DB read lock)
    // or while catching up after the pause ends (draining queued
    // blocks).  The witness plugin checks this to avoid producing
    // blocks that would conflict with the read lock or stale head.
    bool is_catching_up_after_pause() const { return _block_processing_paused || _catchup_after_pause; }

    // Force-clear both pause-related flags.  Used by the
    // witness watchdog recovery to unstick production when
    // a snapshot/hot-reload pause failed to resume properly.
    void clear_catchup_after_pause() {
        _catchup_after_pause = false;
        _block_processing_paused = false;
    }

    // Set the resume flags atomically from any thread.
    // Both are std::atomic<bool> so no P2P-thread dispatch is needed.
    // _catchup_after_pause must be set to true BEFORE clearing _block_processing_paused
    // so that is_catching_up_after_pause() never returns false between the two stores —
    // a witness thread reading false/false in that window would produce on a stale head.
    void set_resume_flags() noexcept {
        _catchup_after_pause.store(true, std::memory_order_release);
        _block_processing_paused.store(false, std::memory_order_release);
    }

    // Logging + drain after resume — must run on the P2P thread.
    void run_resume_on_p2p_thread();

    // ── Called by plugin when a block is applied to chain ────────
    void on_block_applied(const signed_block& block, bool caused_fork_switch);

private:
    typedef uint64_t peer_id;
    static constexpr peer_id INVALID_PEER_ID = 0;

    // ── Message send ─────────────────────────────────────────────
    void send_message(peer_id peer, const message& msg);
    void send_to_all_our_fork_peers(const message& msg, peer_id exclude = INVALID_PEER_ID, const block_id_type& block_id = block_id_type());

    // ── Connection management ────────────────────────────────────
    void connect_to_peer(const fc::ip::endpoint& ep);
    void handle_disconnect(peer_id peer, const std::string& reason, bool skip_backoff_increase = false);
    void periodic_reconnect_check();
    void periodic_lifecycle_timeout_check();
    void accept_loop();
    void start_read_loop(peer_id peer);

    // ── Send queue drain ─────────────────────────────────────────
    // Writes one wire frame to the peer's socket, then drains any
    // queued frames.  Called from send_message when no send is in
    // progress, or recursively after each successful write.
    void drain_send_queue(peer_id peer, std::vector<char> buf);

    // ── Message handlers ─────────────────────────────────────────
    bool on_message(peer_id peer, const message& msg);

    void on_dlt_hello(peer_id peer, const dlt_hello_message& hello);
    void on_dlt_hello_reply(peer_id peer, const dlt_hello_reply_message& reply);
    void on_dlt_range_request(peer_id peer, const dlt_range_request_message& req);
    void on_dlt_range_reply(peer_id peer, const dlt_range_reply_message& reply);
    void on_dlt_get_block_range(peer_id peer, const dlt_get_block_range_message& req);
    void on_dlt_block_range_reply(peer_id peer, const dlt_block_range_reply_message& reply);
    void on_dlt_get_block(peer_id peer, const dlt_get_block_message& req);
    void on_dlt_block_reply(peer_id peer, const dlt_block_reply_message& reply);
    void on_dlt_not_available(peer_id peer, const dlt_not_available_message& msg);
    void on_dlt_fork_status(peer_id peer, const dlt_fork_status_message& msg);
    void on_dlt_peer_exchange_request(peer_id peer, const dlt_peer_exchange_request& req);
    void on_dlt_peer_exchange_reply(peer_id peer, const dlt_peer_exchange_reply& reply);
    void on_dlt_peer_exchange_rate_limited(peer_id peer, const dlt_peer_exchange_rate_limited& msg);
    void on_dlt_transaction(peer_id peer, const dlt_transaction_message& msg);
    void on_dlt_soft_ban(peer_id peer, const dlt_soft_ban_message& msg);

    // ── Gap fill handlers (exchange-only) ────────────────────────
    void on_dlt_gap_fill_request(peer_id peer, const dlt_gap_fill_request& req);
    void on_dlt_gap_fill_reply(peer_id peer, const dlt_gap_fill_reply& reply);
    void on_dlt_block_vote(peer_id peer, const dlt_block_vote_message& msg);
    // Accept a vote (local or relayed) and gossip it to capable fork peers.
    void process_block_vote(const dlt_block_vote_message& msg, peer_id from);
    void on_dlt_timeout_vote(peer_id peer, const dlt_timeout_vote_message& msg);
    void process_timeout_vote(const dlt_timeout_vote_message& msg, peer_id from);
    void on_dlt_timeout_vote_v2(peer_id peer, const dlt_timeout_vote_v2_message& msg);
    void process_timeout_vote_v2(const dlt_timeout_vote_v2_message& msg, peer_id from);
    void on_dlt_block_qc(peer_id peer, const dlt_block_qc_message& msg);
    void process_block_qc(const dlt_block_qc_message& msg, peer_id from);
    // Send to active fork peers advertising `cap`, except `from`, once per node id.
    void gossip_to_capable(const message& out, uint32_t cap, peer_id from);
    void request_gap_fill();

    // ── Hello construction ───────────────────────────────────────
    dlt_hello_message        build_hello_message() const;
    dlt_hello_reply_message  build_hello_reply(peer_id peer, const dlt_hello_message& hello) const;

    // ── Fork alignment check ─────────────────────────────────────
    // Accepts the full hello to perform DLT-range-aware alignment:
    //  - Range overlap: peer head within [our_dlt_earliest, our_dlt_latest]
    //  - Boundary link: peer head + 1 == our_dlt_earliest && our_earliest_block.previous == peer head
    //  - LIB-based fallback
    //  - Empty peer (head=0): always aligned (needs snapshot, not a fork)
    bool check_fork_alignment(const dlt_hello_message& hello,
                              block_id_type& recognized_head_out, block_id_type& recognized_lib_out) const;

    // ── Node status transitions ──────────────────────────────────
    void transition_to_forward();
    void transition_to_sync();

    // ── Sync logic ───────────────────────────────────────────────
    void request_blocks_from_peer(peer_id peer);
    void sync_stagnation_check();
    void check_sync_catchup();   ///< Transition SYNC→FORWARD if caught up to all peers
    void check_forward_behind(); ///< Transition FORWARD→SYNC if fallen behind peers

    // ── Mempool ──────────────────────────────────────────────────
    bool add_to_mempool(const signed_transaction& trx, bool from_peer, peer_id sender);
    void remove_transactions_in_block(const signed_block& block);
    void prune_mempool_on_fork_switch();
    void periodic_mempool_cleanup();
    bool is_tapos_valid(const signed_transaction& trx) const;
    bool is_mempool_full() const;
    void evict_oldest_expiry_mempool_entries(uint32_t count);

    // ── Fork resolution ──────────────────────────────────────────
    void track_fork_state(const signed_block& block);
    void resolve_fork();
    dlt_fork_branch_info compute_branch_info(const block_id_type& tip) const;

    // ── Anti-spam ────────────────────────────────────────────────
    bool record_packet_result(peer_id peer, bool is_good, bool malformed = false);
    void soft_ban_peer(peer_id peer, const std::string& reason = "", bool block_ip = false);

    // ── Diagnostics ───────────────────────────────────────────────
    void log_peer_stats();
    void log_node_status();

    // ── DLT block log pruning ────────────────────────────────────
    void periodic_dlt_prune_check();

    // ── Peer exchange ────────────────────────────────────────────
    void periodic_peer_exchange();

    // ── Periodic tasks ───────────────────────────────────────────
    void periodic_task();
    void periodic_chain_status();
    void block_validation_timeout();

    // ── Wedged-behind-network watchdog ───────────────────────────
    // Detects the "rejection livelock": our head frozen far behind the network
    // tip while we actively reject the canonical chain — state divergence at or
    // below LIB that fork-switching cannot repair (only wipe + snapshot re-import
    // does).  This is DISTINCT from the push_block write-lock deadlock monitors
    // (#117–#120): there push_block is *held* too long; here it fails *fast* on
    // every canonical block, so those monitors never fire.
    void check_wedge_watchdog();

public:
    // Thresholds feeding the pure wedge predicate below.  Public (with the
    // predicate) so the truth-table unit test can assert the boundaries
    // symbolically rather than hard-coding magic numbers.
    static constexpr uint32_t       WEDGE_BEHIND_THRESHOLD = 200;  ///< Blocks (3 s slots) behind network tip to be considered "behind"; × slot_scale() at runtime
    static constexpr uint32_t       WEDGE_CONFIRM_SEC      = 900;  ///< Wedge condition must hold this long (15 min) before acting

    // Pure predicate for the wedge state machine — no I/O, table-testable.
    // Aggregated over the sustained observation window:
    //   behind         — how far our head trails the CORROBORATED network tip (blocks)
    //   head_advanced   — did our head move at all during the window
    //   rejects_climbed — was a gap-fill rejection observed within the last
    //                     WEDGE_RELOG_SEC (i.e. rejections are STILL climbing now,
    //                     not merely "happened once early in the window")
    //   elapsed_sec     — how long the (behind && head-flat) condition has held
    // Verdict CONFIRMED only when the node is far behind, its head never moved,
    // it is still actively rejecting the chain, and this has been sustained.
    //   - a syncing node advances its head          → head_advanced ⇒ not wedged
    //   - a partitioned/silent node stops rejecting → !rejects_climbed ⇒ not wedged
    //     (recency matters: one early rejection then silence must NOT confirm)
    //   - genuine divergence trips all three, and only after WEDGE_CONFIRM_SEC.
    static bool is_wedged(uint32_t behind, bool head_advanced,
                          bool rejects_climbed, uint32_t elapsed_sec,
                          uint32_t behind_threshold = WEDGE_BEHIND_THRESHOLD) {
        return behind > behind_threshold
            && !head_advanced
            && rejects_climbed
            && elapsed_sec >= WEDGE_CONFIRM_SEC;
    }

    // Is this endpoint meaningful to anyone but the host that advertises it?
    // Loopback, RFC1918, link-local, multicast, 0.0.0.0 and port 0 are not:
    // gossiping one through peer exchange makes every receiver dial its OWN
    // box.  A node that adopts 127.0.0.1:2001 connects to itself, keeps both
    // directions of that connection as peers, and then re-advertises the same
    // endpoint — so a single poisoned entry spreads across the network and is
    // self-sustaining.  fc's is_public_address() covers RFC1918/link-local/
    // multicast but NOT 127/8 or 0/8, so those are checked explicitly.
    // Pure and I/O-free — table-testable, hence public alongside is_wedged().
    static bool is_routable_endpoint(const fc::ip::endpoint& ep) {
        if (ep.port() == 0) return false;
        const uint32_t first_octet = static_cast<uint32_t>(ep.get_address()) >> 24;
        if (first_octet == 127 || first_octet == 0) return false;
        return ep.get_address().is_public_address();
    }

private:
    // ── Subnet diversity ─────────────────────────────────────────
    uint32_t count_peers_in_subnet(const fc::ip::address& addr) const;
    bool is_same_subnet(const fc::ip::address& a, const fc::ip::address& b) const;

    // ── Per-IP dedup ─────────────────────────────────────────────
    /// @param exclude peer to skip — the caller's own peer_id, which already
    ///        carries @p nid by the time it asks (otherwise the scan returns
    ///        the caller itself and the duplicate check silently no-ops).
    peer_id find_active_peer_by_node_id(const node_id_t& nid,
                                        peer_id exclude = INVALID_PEER_ID) const;

private:
    dlt_p2p_delegate*               _delegate = nullptr;
    /// CHAIN_BLOCK_INTERVAL / live slot (1 pre-HF16, 3 after). Block-count
    /// thresholds below are written for 3 s slots; multiply by this to keep
    /// their wall-clock meaning.
    uint32_t                        slot_scale() const;
    std::string                     _user_agent;
    fc::ip::endpoint                _listen_endpoint;
    bool                            _wait_if_busy = true;
    uint32_t                        _max_connections = 50;

    // ── Our node state ───────────────────────────────────────────
    dlt_node_status                 _node_status = DLT_NODE_STATUS_SYNC;
    dlt_fork_status                 _fork_status = DLT_FORK_STATUS_NORMAL;
    node_id_t                       _node_id;
    bool                            _producing_blocks = false;
    fc::time_point                  _last_network_block_time;
    fc::time_point                  _last_block_received_time;

    // ── Fork tracking ────────────────────────────────────────────
    bool                            _fork_detected = false;
    uint32_t                        _fork_detection_block_num = 0;
    dlt_fork_resolution_state       _fork_resolution_state;

    // ── Sync stagnation ──────────────────────────────────────────
    uint32_t                        _sync_stagnation_retries = 0;
    static constexpr uint32_t       SYNC_STAGNATION_SEC = 30;
    static constexpr uint32_t       SYNC_STAGNATION_MAX_RETRIES = 3;

    // ── FORWARD fallbehind ──────────────────────────────────────
    static constexpr uint32_t       FORWARD_FALLBEHIND_THRESHOLD = 2; ///< Blocks (3 s slots) behind peer before FORWARD→SYNC; × slot_scale() at runtime
    static constexpr uint32_t       FORWARD_BEHIND_GRACE_SEC = 15;   ///< Grace period after SYNC→FORWARD before checking peers
    fc::time_point                  _forward_entered_time;            ///< When we last entered FORWARD mode

    // ── Peer state ───────────────────────────────────────────────
    peer_id                         _next_peer_id = 1;
    uint64_t                        _connect_attempt_seq = 0;   // numbers every outbound dial
    std::map<peer_id, dlt_peer_state> _peer_states;
    std::set<dlt_known_peer>        _known_peers;
    std::vector<fc::ip::endpoint>   _seed_nodes;
    // Endpoints the operator marked trusted at runtime (admin.p2p.add_trusted). They are
    // kept out of the known-peer GC and never soft-banned. Not persisted: a restart drops
    // them unless the operator re-adds them (or lists them in p2p-seed-node).
    std::set<fc::ip::endpoint>      _trusted_peers;

    // ── Active connections ───────────────────────────────────────
    std::map<peer_id, fc::tcp_socket_ptr> _connections;
    fc::tcp_server                  _tcp_server;

    // ── Per-peer send serialization ────────────────────────────────
    // Prevents concurrent fiber writes to the same socket.
    // When a fiber's writesome() yields (async write), another
    // fiber must not interleave writes to the same peer.
    std::set<peer_id>               _peer_sending;

    // ── handle_disconnect reentrancy guard ───────────────────────
    // cancel_and_wait inside handle_disconnect yields the fiber.
    // drain_send_queue may resume during that yield and call
    // handle_disconnect again for the same peer.  This set prevents
    // the reentrant call from erasing _peer_states while the first
    // call still holds live iterators into it.
    std::set<peer_id>               _disconnect_in_progress;

    // ── Fiber tracking ────────────────────────────────────────────
    fc::thread*                     _thread = nullptr;
    bool                            _running = false;
    std::map<peer_id, fc::future<void>> _read_fibers;
    // At most one asynchronous status sender per peer. Keep its future until
    // it has finished or close() has closed sockets and waited for it.
    std::map<peer_id, fc::future<void>> _status_send_fibers;
    std::set<peer_id>               _status_sends_inflight;
    std::vector<fc::future<void>> _dead_fibers;
    fc::future<void>                _accept_fiber;
    fc::future<void>                _periodic_fiber;

    // ── Mempool ──────────────────────────────────────────────────
    std::map<graphene::protocol::transaction_id_type, dlt_mempool_entry> _mempool_by_id;
    // Accepted vote hashes only, with hard capacity and bounded expiry work.
    dlt_vote_cache _block_votes_seen;
    dlt_vote_cache _timeout_votes_seen;
    dlt_vote_cache _block_qcs_seen;
    // Local accepted retries must not be evicted by remote relay traffic.
    dlt_vote_cache _local_block_votes_seen;
    std::multimap<fc::time_point_sec, graphene::protocol::transaction_id_type> _mempool_by_expiry;
    uint32_t                        _mempool_total_bytes = 0;

    uint32_t                        _mempool_max_tx = 10000;
    uint32_t                        _mempool_max_bytes = 100 * 1024 * 1024;
    uint32_t                        _mempool_max_tx_size = 64 * 1024;
    uint32_t                        _mempool_max_expiration_hours = 24;

    // ── DLT config ───────────────────────────────────────────────
    uint32_t                        _dlt_block_log_max_blocks = 100000;
    uint32_t                        _peer_max_disconnect_hours = 8;
    uint32_t                        _last_prune_block_num = 0;
    static constexpr uint32_t       DLT_PRUNE_BATCH_SIZE = 10000;

    // ── Peer exchange config ─────────────────────────────────────
    uint32_t                        _peer_exchange_max_per_reply = 10;
    uint32_t                        _peer_exchange_max_per_subnet = 2;
    uint32_t                        _peer_exchange_min_uptime_sec = 600;
    bool                            _isolated_peers = false;

    // ── Known-peer cache GC ──────────────────────────
    // _known_peers is keyed on endpoint only; entries that have not been
    // re-advertised in a peer-exchange reply for KNOWN_PEER_STALE_HOURS and
    // are not currently tracked in _peer_states are evicted to bound memory.
    static constexpr uint32_t       KNOWN_PEER_STALE_HOURS = 24;
    fc::time_point                  _last_known_peers_cleanup;
    void                            periodic_known_peers_cleanup();
    // Status carries LIB; block gossip updates head but not the peer's LIB.
    fc::time_point                  _last_chain_status_broadcast;
    /// Наблюдаемость периодической рекламы состояния цепи. Heartbeat шлёт статус ПИРАМ и в лог ничего не
    /// писал, поэтому на стенде с одним узлом (и нулём пиров) проверить его было НЕЧЕМ: «фича работает» и
    /// «фича не работает» выглядели одинаково. Счётчик считает КАЖДУЮ состоявшуюся рассылку, а лог печатает
    /// номер и число активных пиров — так факт тикания виден на одном узле, даже когда пиров ноль.
    std::atomic<uint64_t>           _chain_status_broadcast_count{0};
    static constexpr uint32_t       CHAIN_STATUS_BROADCAST_INTERVAL_SEC = 30;

    // ── Anti-spam ────────────────────────────────────────────────
    static constexpr uint32_t       SPAM_STRIKE_THRESHOLD = 10;
    static constexpr uint32_t       BAN_DURATION_SEC = 3600;

    // ── Fork resolution ──────────────────────────────────────────
    static constexpr uint32_t       FORK_RESOLUTION_BLOCK_THRESHOLD = 42;  ///< 3 s slots; × slot_scale() at runtime

    // ── Gap fill ──────────────────────────────────────────────
    static constexpr uint32_t       GAP_FILL_MAX_BLOCKS = 100;  ///< Max blocks per gap fill request
    bool                            _gap_fill_in_progress = false;
    fc::time_point                  _last_gap_fill_time;
    fc::time_point                  _gap_fill_start_time;        ///< When current gap fill request was sent
    static constexpr uint32_t       GAP_FILL_COOLDOWN_SEC = 5;  ///< Min seconds between gap fill attempts
    static constexpr uint32_t       GAP_FILL_TIMEOUT_SEC = 15;  ///< Max seconds to wait for gap fill reply
    uint32_t                        _highest_seen_block_num = 0; ///< Highest block num seen from any source

    // When "our fork is losing" is detected in gap fill reply, this is set to
    // our LIB so the next request_gap_fill() starts from LIB instead of
    // our_head.  Blocks from LIB onward include the divergence point, giving
    // fork_db the majority chain blocks it needs to trigger a fork switch.
    // Reset to 0 after use (one-shot).
    uint32_t                        _gap_fill_fork_override_start = 0;

    // ── Gap fill rejection tracking ──────────────────────────────
    uint32_t                        _gap_rejected_block_num = 0;  ///< Last block num rejected by gap fill
    uint32_t                        _gap_rejected_count = 0;      ///< How many times that block was rejected
    uint64_t                        _gap_rejected_total = 0;      ///< Monotonic total rejections (never reset; wedge watchdog signal)
    static constexpr uint32_t       GAP_REJECT_MAX_RETRIES = 3;   ///< Give up after this many rejections of same block
    static constexpr uint32_t       GAP_REJECT_BLACKLIST_SEC = 120; ///< Blacklist a permanently-rejected block for this long
    fc::time_point                  _gap_rejected_blacklist_until;   ///< Don't gap-fill any block until this time

    // ── Wedged-behind-network watchdog ───────────────────────────
    // (WEDGE_BEHIND_THRESHOLD / WEDGE_CONFIRM_SEC are public, declared with
    //  the is_wedged predicate above.)
    static constexpr uint32_t       WEDGE_RELOG_SEC        = 60;   ///< Loud re-log cadence while a wedge is building
    bool                            _auto_resync_on_wedge = false; ///< Gate the destructive _Exit action (default OFF: elog only)
    std::string                     _state_dir;                    ///< Directory holding shared_memory.bin (force_resync marker lives here)
    fc::time_point                  _wedge_since;                  ///< When the (behind && head-flat) window began (unset when not behind)
    uint32_t                        _wedge_window_head = 0;        ///< our_head at window start — any change ⇒ head advanced ⇒ reset
    uint64_t                        _wedge_reject_last_total = 0;  ///< _gap_rejected_total at last observed increment (edge detect)
    fc::time_point                  _wedge_last_reject;            ///< When a rejection was last observed; "climbing" ⇒ one within WEDGE_RELOG_SEC
    fc::time_point                  _wedge_last_relog;             ///< Last loud re-log while a wedge is building
    static constexpr uint32_t       WEDGE_MIN_CORROBORATING_PEERS = 2; ///< Network tip must be corroborated by >=N peers (anti-eclipse)

    // ── FORWARD stagnation ──────────────────────────────────────
    uint32_t                        _last_forward_head_num = 0;
    fc::time_point                  _last_forward_progress_time; ///< Last time our head advanced in FORWARD mode
    static constexpr uint32_t       FORWARD_STAGNATION_SEC = 30; ///< Seconds without head progress → SYNC
    void                            check_forward_stagnation();

    // ── Peer isolation recovery ─────────────────────────────────────
    fc::time_point                  _isolation_detected_time;  ///< When we first noticed all peers disconnected
    static constexpr uint32_t       ISOLATION_RESET_SEC = 60;  ///< Seconds of isolation before emergency reset
    void                            emergency_peer_reset();

    // ── Block processing pause ───────────────────────────────────
    // Atomic: written by snapshot/P2P thread, read by witness thread (th_0)
    std::atomic<bool>               _block_processing_paused{false};

    // Serializes accept_block calls across per-peer FC fibers.  Two fibers
    // on the same OS thread can both call accept_block concurrently if one
    // yields (e.g. during the snapshot-thread async post inside update_lib).
    // The OS-level chainbase write lock is not fiber-aware: both fibers share
    // the same thread ID, so the second fiber deadlocks waiting for a lock
    // the first fiber already holds on the same OS thread.
    // This flag + fc::usleep spin acts as a fiber-aware mutex — the waiting
    // fiber yields cooperatively, allowing the first fiber to complete.
    bool                            _accept_block_in_progress = false;
    dlt_block_accept_result         call_accept_block(const graphene::protocol::signed_block& block, bool sync_mode);

    // Maximum number of blocks to buffer while P2P processing is
    // paused (e.g. during snapshot creation).  Prevents unbounded
    // memory growth on slow disks where a pause can last minutes.
    static constexpr size_t         PAUSED_QUEUE_MAX = 1000;

    // Blocks received during a pause are buffered here instead of
    // being dropped.  When the pause ends, drain_paused_block_queue()
    // applies them in order before the witness plugin is allowed to
    // produce new blocks.
    std::vector<graphene::protocol::signed_block> _paused_block_queue;
    bool                            _paused_queue_draining = false;   // a drain owns the queue (p2p thread)
    void                            drain_paused_block_queue();
    void                            requeue_paused_tail(std::vector<graphene::protocol::signed_block>& batch, size_t from);
    void                            clear_catchup_after_pause_on_forward();     // transition_to_forward(): refuses while paused blocks are in flight or queued
    bool                            clear_catchup_after_pause_if_caught_up();   // false: still draining, queued or behind

    // True while queued blocks are being applied or a gap still
    // exists after draining.  The witness plugin checks this via
    // is_catching_up_after_pause() to defer block production.
    // Atomic: written by snapshot/P2P thread and watchdog (th_0),
    // read by witness production loop (th_0).
    std::atomic<bool>               _catchup_after_pause{false};

    // ── Peer LIB corroboration (see get_peer_lib_view above) ─────
    // Written ONLY on the P2P thread (hello, fork_status, disconnect refresh);
    // read from the witness production thread through get_peer_lib_view().
    // Stale-but-higher is safe in one direction only: a peer that drops has its
    // value dropped with it in refresh_peer_lib_cache(), so a vanished peer cannot
    // keep blocking production forever.
    std::atomic<uint32_t>           _peers_above_our_lib{0};
    std::atomic<uint32_t>           _lib_witnesses{0};
    std::atomic<uint32_t>           _best_peer_lib{0};
    std::atomic<uint32_t>           _cached_our_lib{0};
    std::atomic<uint64_t>           _peer_lib_version{0};
    void                            refresh_peer_lib_cache();
    void                            publish_connection_count() {
        _published_connection_count.store(get_connection_count(), std::memory_order_relaxed);
    }
    std::atomic<uint32_t>           _published_connection_count{0};

    // ── Incoming IP blocklist ─────────────────────────────────────
    // IPs that sent oversized/malformed messages are blocked temporarily
    // so they cannot reconnect and repeat the attack.
    std::map<uint32_t, fc::time_point>  _blocked_ips;
    std::set<uint32_t>                  _reset_lifts_block;   // blocks an emergency peer reset ends early (malformed-packet runs)
    static constexpr uint32_t           BLOCKED_IP_DURATION_SEC = 3600; // 1 hour
    void                                block_incoming_ip(uint32_t ip, const std::string& reason, bool lifted_by_peer_reset = false);
    bool                                is_ip_blocked(uint32_t ip);
      // Last time a peer exchange request was sent — used by periodic_peer_exchange()
    // to dynamically throttle based on the number of active peers (see impl).
    fc::time_point                      _last_peer_exchange_time;

    // ── Diagnostics ───────────────────────────────────────────────
    fc::time_point                  _node_start_time;
    uint32_t                        _stats_log_counter = 0;
    uint32_t                        _stats_log_interval_sec = 300;  // default 5 minutes
    uint32_t                        _status_log_counter = 0;       // 1-minute node status heartbeat
    bool                            _first_node_status_logged = false;  // trigger peer stats at 1 min
    std::function<std::string()>    _witness_diag_provider;  // set by p2p_plugin; queried in stagnation logs

    // ── Color-coded logging macros ─────────────────────────────
    // Must be #define (not constexpr) so they concatenate with
    // adjacent string literals in ilog/wlog format arguments.
};

// ── Color-coded logging macros (must be #define for string-literal concatenation) ─
#define DLT_LOG_GREEN   "\033[32m"
#define DLT_LOG_WHITE   "\033[37m"
#define DLT_LOG_BWHITE  "\033[1;37m"
#define DLT_LOG_RED     "\033[91m"
#define DLT_LOG_DGRAY   "\033[90m"
#define DLT_LOG_ORANGE  "\033[33m"
#define DLT_LOG_CYAN    "\033[36m"
#define DLT_LOG_YELLOW  "\033[93m"
#define DLT_LOG_RESET   "\033[0m"

} // namespace network
} // namespace graphene
