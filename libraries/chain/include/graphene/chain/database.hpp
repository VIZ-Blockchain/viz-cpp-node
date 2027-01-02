#pragma once

#include <graphene/chain/global_property_object.hpp>
#include <graphene/chain/node_property_object.hpp>
#include <graphene/chain/fork_database.hpp>
#include <graphene/chain/block_log.hpp>
#include <graphene/chain/dlt_block_log.hpp>
#include <graphene/chain/hardfork.hpp>
#include <graphene/chain/timeout_vote_journal.hpp>
#include <graphene/chain/key_history_objects.hpp>
#include <graphene/protocol/protocol.hpp>

#include <fc/signals.hpp>
#include <fc/optional.hpp>

#include <fc/log/logger.hpp>

#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include <thread>

namespace graphene { namespace chain {

        struct agent_proofs;

        /// Custom combiner for applied_block signal that logs per-slot timing.
        /// This allows diagnosing which plugin callback is slow without
        /// modifying each plugin individually.
        struct applied_block_timing_combiner {
            typedef void result_type;
            template<typename InputIterator>
            result_type operator()(InputIterator first, InputIterator last) const {
                int slot_idx = 0;
                for (auto it = first; it != last; ++it, ++slot_idx) {
                    auto slot_start = fc::time_point::now();
                    *it;  // invoke the slot
                    auto slot_ms = (fc::time_point::now() - slot_start).count() / 1000;
                    if (slot_ms > 100) {
                        wlog("applied_block slot #${idx} took ${ms}ms",
                             ("idx", slot_idx)("ms", slot_ms));
                    }
                }
            }
        };

        using graphene::protocol::signed_transaction;
        using graphene::protocol::operation;
        using graphene::protocol::authority;
        using graphene::protocol::asset;
        using graphene::protocol::asset_symbol_type;
        using graphene::protocol::price;
        using graphene::protocol::public_key_type;

        class database_impl;

        class custom_operation_interpreter;

        struct operation_notification;

        /**
         *   @class database
         *   @brief tracks the blockchain state in an extensible manner
         */
        class database : public chainbase::database {
        public:
            database();

            ~database();

            using chainbase::database::remove;

            bool is_producing() const {
                return _is_producing;
            }

            void set_producing(bool p) {
                _is_producing = p;
            }

            bool _is_producing = false;

            bool _log_hardforks = true;

            // DLT mode: node was loaded from a snapshot, block_log is empty/partial.
            // When true, block_log append operations are skipped.
            bool _dlt_mode = false;

            // The shared-memory segment is mapped by open()/open_from_snapshot().
            // Startup can defer that open (--snapshot waiting for the snapshot plugin
            // to register its callback) while other plugins are already running, so
            // "the object exists" is NOT the same as "the database is open": reading a
            // chainbase object before the open dereferences a null segment and kills
            // the process with SIGSEGV (measured 01.11.2026: --snapshot without
            // 'plugin = snapshot' crashed 250 ms after the banner).
            // Atomic: P2P threads read it while the chain thread opens/rebinds the
            // segment; a stale "true" across the unmap in open_from_snapshot() would
            // be the very crash this flag prevents.
            std::atomic<bool> _state_open{false};

            bool is_state_open() const {
                return _state_open.load(std::memory_order_acquire);
            }
            bool _debug_block_production = false;

            /// Set DLT mode flag. Should be called before loading snapshot data
            /// so that all subsequent code sees a consistent state.
            void set_dlt_mode(bool enabled) {
                _dlt_mode = enabled;
                if (enabled) {
                    ilog("DLT mode enabled: block_log writes will be skipped");
                }
            }

            // DLT rolling block_log: number of recent blocks to keep.
            // 0 = no DLT block_log (original behavior).
            // > 0 = keep a rolling window of this many blocks in the separate dlt_block_log.
            uint32_t _dlt_block_log_max_blocks = 0;

            // Rolling DLT block-log truncation must never run inside the chainbase write
            // lock. On 29.12.2026 a 15 s truncate_before() on the production node held the
            // write lock, the validator loop could not take its READ lock (wait_ms=2000)
            // and one slot was lost. The locked paths only record the request here; the
            // rewrite itself runs once the lock is released (push_block / apply_block),
            // and dlt_block_log::truncate_before copies in bounded slices that release the
            // log mutex between them, so appends/reads wait at most one slice.
            std::atomic<uint32_t> _dlt_truncate_pending_start{0};
            void schedule_dlt_block_log_truncation();
            void run_pending_dlt_block_log_truncation();

            // Suppress repeated "block not in fork_db" warnings after snapshot import.
            // Set to true after logging once; resets when the gap is filled.
            bool _dlt_gap_logged = false;

            enum validation_steps {
                skip_nothing = 0,
                skip_validator_signature = 1 << 0,  ///< used while reindexing
                skip_transaction_signatures = 1 << 1,  ///< used by non-validator nodes
                skip_transaction_dupe_check = 1 << 2,  ///< used while reindexing
                skip_fork_db = 1 << 3,  ///< used while reindexing
                skip_block_size_check = 1 << 4,  ///< used when applying locally generated transactions
                skip_tapos_check = 1 << 5,  ///< used while reindexing -- note this skips expiration check as well
                skip_authority_check = 1 << 6,  ///< used while reindexing -- disables any checking of authority on transactions
                skip_merkle_check = 1 << 7,  ///< used while reindexing
                skip_undo_history_check = 1 << 8,  ///< used while reindexing
                skip_validator_schedule_check = 1 << 9,  ///< used while reindexing
                skip_validate_operations = 1 << 10, ///< used prior to checkpoint, skips validate() call on transaction
                skip_undo_block = 1 << 11, ///< used to skip undo db on reindex
                skip_block_log = 1 << 12,  ///< used to skip block logging on reindex
                skip_apply_transaction = 1 << 13, ///< used to skip apply transaction
                skip_database_locking = 1 << 14 ///< used to skip locking of database
            };

            /**
             * @brief Open a database, creating a new one if necessary
             *
             * Opens a database in the specified directory. If no initialized database is found the database
             * will be initialized with the default state.
             *
             * @param data_dir Path to open or create database in
             */
            void open(const fc::path &data_dir, const fc::path &shared_mem_dir, uint64_t initial_supply = CHAIN_INIT_SUPPLY, uint64_t shared_file_size = 0, uint32_t chainbase_flags = 0);

            /**
             * @brief Open database from a snapshot file
             *
             * Initializes the database from a pre-serialized state snapshot,
             * bypassing full blockchain replay. The snapshot must contain all
             * consensus-critical objects.
             */
            void open_from_snapshot(
                const fc::path &data_dir,
                const fc::path &shared_mem_dir,
                uint64_t initial_supply,
                uint64_t shared_file_size,
                uint32_t chainbase_flags);

            /**
             * @brief Initialize hardfork schedule data
             *
             * Must be called after loading state from a snapshot so that
             * the hardfork version/time arrays are populated correctly.
             */
            void initialize_hardforks();

            /**
             * @brief Rebuild object graph from block history and open detabase
             *
             * This method may be called after or instead of @ref database::open, and will rebuild the object graph by
             * replaying blockchain history. When this method exits successfully, the database will be open.
             */
            void reindex(const fc::path &data_dir, const fc::path &shared_mem_dir, uint32_t from_block_num, uint64_t shared_file_size = (
                    1024l * 1024l * 1024l * 8Ull));

            /**
             * @brief Rebuild object graph from dlt_block_log after snapshot import
             *
             * Replays blocks from the DLT rolling block log starting at from_block_num
             * through the last available block. Used for crash recovery when shared
             * memory is corrupted but dlt_block_log has blocks beyond the snapshot.
             */
            void reindex_from_dlt(uint32_t from_block_num);

            void set_min_free_shared_memory_size(size_t);
            void set_inc_shared_memory_size(size_t);
            void set_block_num_check_free_size(uint32_t);
            void check_free_memory(bool skip_print, uint32_t current_block_num, bool immediate_resize = false);

            /**
             * @brief Apply a deferred shared memory resize if one is pending.
             *
             * During normal block processing, check_free_memory() does NOT resize
             * immediately — it sets a flag instead. The actual resize is performed
             * here, at a safe point where no read locks are held and no lockless
             * reads are in progress.
             *
             * Call sites: top of push_block() and _generate_block(), before any
             * database reads or lock acquisitions.
             */
            void apply_pending_resize();

            void set_skip_virtual_ops();

            /**
             * @brief wipe Delete database from disk, and potentially the raw chain as well.
             * @param include_blocks If true, delete the raw chain as well as the database.
             *
             * Will close the database before wiping. Database will be closed when this function returns.
             */
            void wipe(const fc::path &data_dir, const fc::path &shared_mem_dir, bool include_blocks);

            void close(bool rewind = true);

            //////////////////// db_block.cpp ////////////////////

            /**
             *  @return true if the block is in our fork DB or saved to disk as
             *  part of the official chain, otherwise return false
             */
            bool is_known_block(const block_id_type &id) const;

            bool is_known_transaction(const transaction_id_type &id) const;

            block_id_type get_block_id_for_num( uint32_t block_num )const;

            block_id_type find_block_id_for_num(uint32_t block_num) const;

            optional<signed_block> fetch_block_by_id(const block_id_type &id) const;

            optional<signed_block> fetch_block_by_number(uint32_t num) const;

            /// Same lookup as fetch_block_by_number(), but reads only the header from the
            /// block log. Serving get_block_header through the full-block path costs
            /// ~129 KB of heap per unique block (the transactions are unpacked and thrown
            /// away), which a client enumerating blocks turns into gigabytes of RSS.
            optional<block_header> fetch_block_header_by_number(uint32_t num) const;

            /// Return only the applied-chain block at this height, or nothing if its identity is unknown.
            optional<signed_block> fetch_applied_block_by_number(uint32_t num) const;

            const signed_transaction get_recent_transaction(const transaction_id_type &trx_id) const;

            std::vector<block_id_type> get_block_ids_on_fork(block_id_type head_of_fork) const;

            chain_id_type get_chain_id() const;


            const validator_object &get_validator(const account_name_type &name) const;

            const validator_object *find_validator(const account_name_type &name) const;

            const account_object &get_account(const account_name_type &name) const;

            const account_object *find_account(const account_name_type &name) const;

            const proposal_object& get_proposal(const account_name_type&, const std::string&) const;

            const proposal_object* find_proposal(const account_name_type&, const std::string&) const;

            const content_object &get_content(const account_name_type &author, const shared_string &permlink) const;

            const content_object *find_content(const account_name_type &author, const shared_string &permlink) const;

            const content_object &get_content(const account_name_type &author, const string &permlink) const;

            const content_object *find_content(const account_name_type &author, const string &permlink) const;

            const content_type_object &get_content_type(const content_id_type &content) const;

            const content_type_object *find_content_type(const content_id_type &content) const;

            const escrow_object &get_escrow(const account_name_type &name, uint32_t escrow_id) const;

            const escrow_object *find_escrow(const account_name_type &name, uint32_t escrow_id) const;

            const dynamic_global_property_object &get_dynamic_global_properties() const;

            const validator_schedule_object &get_validator_schedule_object() const;

            const hardfork_property_object &get_hardfork_property_object() const;


            const time_point_sec calculate_discussion_payout_time(const content_object &content) const;

            /**
             * Update an account's bandwidth and returns if the account had the requisite bandwidth for the trx
             */
            bool update_account_bandwidth(const account_object &a, uint32_t trx_size);

            void max_bandwidth_per_share() const;

            /**
             *  Calculate the percent of block production slots that were missed in the
             *  past 128 blocks, not including the current block.
             */
            uint32_t validator_participation_rate() const;

            void add_checkpoints(const flat_map<uint32_t, block_id_type> &checkpts);

            const flat_map<uint32_t, block_id_type> get_checkpoints() const {
                return _checkpoints;
            }

            bool before_last_checkpoint() const;

            uint32_t validate_block(const signed_block &b, uint32_t skip = skip_nothing);

            bool push_block(const signed_block &b, uint32_t skip = skip_nothing);

            void enable_plugins_on_push_transaction(bool);

            void push_transaction(const signed_transaction &trx, uint32_t skip = skip_nothing);

            void _maybe_warn_multiple_production(uint32_t height) const;

            bool _push_block(const signed_block &b, uint32_t skip);

            void _push_transaction(const signed_transaction &trx, uint32_t skip);

            void push_proposal(const proposal_object&);

            void remove(const proposal_object&);

            void clear_expired_proposals();

            signed_block generate_block(
                    const fc::time_point_sec when,
                    const account_name_type &validator_owner,
                    const fc::ecc::private_key &block_signing_private_key,
                    uint32_t skip,
                    // HF16: TC of the skipped round when building past a QC-less head
                    const fc::optional<protocol::block_timeout_certificate> &tc =
                            fc::optional<protocol::block_timeout_certificate>(),
                    // HF16 late-QC fallback: certificate to carry instead of QC(head)
                    const fc::optional<protocol::block_qc_certificate> &qc_override =
                            fc::optional<protocol::block_qc_certificate>(),
                    // HF18: the TC to carry when building past a QC-less head. Exactly one
                    // of `tc` (pre-HF18) and `tc_v2` (from HF18) is ever set.
                    const fc::optional<protocol::block_timeout_certificate_v2> &tc_v2 =
                            fc::optional<protocol::block_timeout_certificate_v2>()
            );

            signed_block _generate_block(
                    const fc::time_point_sec when,
                    const account_name_type &validator_owner,
                    const fc::ecc::private_key &block_signing_private_key,
                    uint32_t skip,
                    // HF16: TC of the skipped round when building past a QC-less head
                    const fc::optional<protocol::block_timeout_certificate> &tc =
                            fc::optional<protocol::block_timeout_certificate>(),
                    // HF16 late-QC fallback: certificate to carry instead of QC(head)
                    const fc::optional<protocol::block_qc_certificate> &qc_override =
                            fc::optional<protocol::block_qc_certificate>(),
                    // HF18: the TC to carry when building past a QC-less head. Exactly one
                    // of `tc` (pre-HF18) and `tc_v2` (from HF18) is ever set.
                    const fc::optional<protocol::block_timeout_certificate_v2> &tc_v2 =
                            fc::optional<protocol::block_timeout_certificate_v2>()
            );

            void pop_block();

            void clear_pending();

            /**
             *  This method is used to track applied operations during the evaluation of a block, these
             *  operations should include any operation actually included in a transaction as well
             *  as any implied/virtual operations that resulted, such as filling an order.
             *  The applied operations are cleared after post_apply_operation.
             */
            void notify_pre_apply_operation(operation_notification &note);

            void notify_post_apply_operation(const operation_notification &note);

            const void push_virtual_operation(const operation &op, bool force = false); // vops are not needed for low mem. Force will push them on low mem.
            void notify_applied_block(const signed_block &block);

            void notify_on_pending_transaction(const signed_transaction &tx);

            void notify_on_applied_transaction(const signed_transaction &tx);

            /**
             *  This signal is emitted for plugins to process every operation after it has been fully applied.
             */
            fc::signal<void(operation_notification &)> pre_apply_operation;
            fc::signal<void(const operation_notification &)> post_apply_operation;

            /**
             *  This signal is emitted after all operations and virtual operation for a
             *  block have been applied but before the get_applied_operations() are cleared.
             *
             *  You may not yield from this callback because the blockchain is holding
             *  the write lock and may be in an "inconstant state" until after it is
             *  released.
             */
            boost::signals2::signal<void(const signed_block &), applied_block_timing_combiner> applied_block;

            /**
             * Emitted synchronously after a successful push_block has selected its
             * committed head, before pending transactions are restored. Includes
             * fork switches and changes not represented in the incoming block.
             * Runs under the database write lock: callbacks must not yield, acquire
             * database locks, or retain references into chain state.
             */
            fc::signal<void()> committed_chain_state;

            /**
             * Emitted when dlt_block_log is reset due to a gap between
             * dlt_block_log end and fork_db start.  The snapshot plugin
             * listens for this to create a fresh snapshot so other DLT
             * nodes can bootstrap from us.
             */
            fc::signal<void()> dlt_block_log_was_reset;

            /**
             * This signal is emitted any time a new transaction is added to the pending
             * block state.
             */
            fc::signal<void(const signed_transaction &)> on_pending_transaction;

            /**
             * This signal is emitted any time a new transaction has been applied to the
             * chain state.
             */
            fc::signal<void(const signed_transaction &)> on_applied_transaction;

            /**
             *  Emitted After a block has been applied and committed.  The callback
             *  should not yield and should execute quickly.
             */
            //fc::signal<void(const vector< graphene::db2::generic_id >&)> changed_objects;

            /** this signal is emitted any time an object is removed and contains a
             * pointer to the last value of every object that was removed.
             */
            //fc::signal<void(const vector<const object*>&)>  removed_objects;

            //////////////////// db_validator_schedule.cpp ////////////////////

            /**
             * @brief Get the validator scheduled for block production in a slot.
             *
             * slot_num always corresponds to a time in the future.
             *
             * If slot_num == 1, returns the next scheduled validator.
             * If slot_num == 2, returns the next scheduled validator after
             * 1 block gap.
             *
             * Use the get_slot_time() and get_slot_at_time() functions
             * to convert between slot_num and timestamp.
             *
             * Passing slot_num == 0 returns CHAIN_NULL_WITNESS
             */
            account_name_type get_scheduled_validator(uint32_t slot_num) const;

            /**
             * Get the time at which the given slot occurs.
             *
             * If slot_num == 0, return time_point_sec().
             *
             * If slot_num == N for N > 0, return the Nth next
             * block-interval-aligned time greater than head_block_time().
             */
            fc::time_point_sec get_slot_time(uint32_t slot_num) const;

            /**
             * Get the last slot which occurs AT or BEFORE the given time.
             *
             * The return value is the greatest value N such that
             * get_slot_time( N ) <= when.
             *
             * If no such N exists, return 0.
             */
            uint32_t get_slot_at_time(fc::time_point_sec when) const;

            /** Slot length in seconds for slots after the head (HF16: 3 -> 1). */
            uint32_t block_interval() const;

            /**
             * Consensus round of a slot time, contiguous across the HF16 switch:
             * t/3 up to the switch block S, then S/3 + (t - S). Rounds of QC/TC must use this,
             * never t / CHAIN_BLOCK_INTERVAL, or round r-1 does not exist on the first 1 s slot.
             */
            uint32_t round_of(fc::time_point_sec t) const;

            void shares_sender_recalc_energy(const account_object &receiver, asset tokens);

            asset create_vesting(const account_object &to_account, asset tokens);

            void adjust_total_payout(const content_object &a, const asset &payout, const asset &shares_payout, const asset &curator_value, const asset& beneficiary_value);

            void update_bandwidth_reserve_candidates();

            void update_validator_schedule();

            void adjust_balance(const account_object &a, const asset &delta);

            // PM frozen-funds telemetry (display-only; account_object.pm_*). kind:
            // 0 = liquidity_committed, 1 = bets_staked, 2 = leverage_collateral.
            // NEVER gate consensus on these; they only feed get_accounts for clients.
            void pm_adjust_frozen(const account_name_type &account, uint8_t kind, share_type delta);
            // One-time seed of the pm_* counters from existing objects on the first block
            // processed after the upgrade (guarded by dgpo.pm_frozen_counters_seeded).
            void pm_seed_frozen_counters();
            // Debug drift-check: recompute the frozen counters straight from the live objects and
            // compare against the stored per-account aggregates. Logs every mismatch and returns
            // false if any is found. Read-only; safe to call any time (walks accounts + PM objects).
            bool pm_verify_frozen_counters() const;
            // One-time seed of pm_oracle_object.active_markets from live markets (guarded by
            // dgpo.pm_active_markets_seeded). Display-only O(1) live-market count per oracle.
            void pm_seed_oracle_active_markets();
            // Debug drift-check for active_markets: recompute per-oracle from live markets and diff
            // against the stored counter. Read-only; logs mismatches; returns false if any is found.
            bool pm_verify_oracle_active_markets() const;
            // One-time seed of the per-oracle workload gauges (markets_in_dispute_window,
            // disputes_awaiting_response, disputes_awaiting_decision) from live markets/disputes
            // (guarded by dgpo.pm_oracle_gauges_seeded). Display-only; never gates consensus.
            void pm_seed_oracle_gauges();
            // Debug drift-check for the workload gauges: recompute per-oracle from live state and
            // diff against the stored counters. Read-only; logs mismatches; returns false on drift.
            bool pm_verify_oracle_gauges() const;

            void burn_asset(const asset &delta);

            void adjust_rshares(const content_object &content, fc::uint128_t old_rshares, fc::uint128_t new_rshares);

            void update_master_authority(const account_object &account, const authority &master_authority);

            /// HF15 agent access: drop every agent `name` has issued. Called in the same step as any
            /// change of the account's master/active authority, recovery and sale, so an agent key
            /// never survives the owner keys it was issued under. No-op below HF15.
            void wipe_agent_permissions(const account_name_type &name);

            /// HF15 key history: the keys an account holds right now, to compare after a change.
            account_keys_snapshot capture_account_keys(const account_name_type &name) const;

            /// HF15 key history: for every role that differs from `before`, write one key_history row
            /// per member of the OLD authority (and one for the old memo key), valid until the current
            /// block. Unchanged roles write nothing. No-op below HF15.
            void record_key_changes(const account_name_type &name, const account_keys_snapshot &before);

            /// HF15 key history: time of the last recorded change of `role` for `name`
            /// (time_point_sec::min() when there is none). Backs the once-an-hour limit.
            time_point_sec last_key_change(const account_name_type &name, uint8_t role) const;

            asset get_balance(const account_object &a, asset_symbol_type symbol) const;

            asset get_balance(const string &aname, asset_symbol_type symbol) const {
                return get_balance(get_account(aname), symbol);
            }

            /** this updates the votes for validators as a result of account voting proxy changing */
            void adjust_proxied_validator_votes(const account_object &a,
                    const std::array<share_type,
                            CHAIN_MAX_PROXY_RECURSION_DEPTH + 1> &delta,
                    int depth = 0);

            /** this updates the votes for all validators as a result of account SHARES changing */
            void adjust_proxied_validator_votes(const account_object &a, share_type delta, int depth = 0);

            /** this is called by `adjust_proxied_validator_votes` when account proxy to self */
            void adjust_validator_votes(const account_object &a, share_type delta);

            /** this updates the vote of a single validator as a result of a vote being added or removed*/
            void adjust_validator_vote(const validator_object &obj, share_type delta);

            /** clears all vote records for a particular account but does not update the
             * validator vote totals.  Vote totals should be updated first via a call to
             * adjust_proxied_validator_votes( a, -a.validator_vote_weight() )
             */
            void clear_validator_votes(const account_object &a);

            void process_vesting_withdrawals();

            void cashout_content_helper(const content_object &content);

            void process_content_cashout();

            void process_inflation_recalc();
            void process_funds();
            void process_validator_epoch_distribution(); ///< HF13: distribute accumulated delegator TOKEN rewards
            void committee_processing();
            void paid_subscribe_processing();
            void process_pm_markets();               ///< HF14: bounded per-block PM cron

            void expire_award_shares_processing();

            void account_recovery_processing();

            void expire_escrow_ratification();

            void account_on_auction_expiration();

            share_type claim_rshare_reward(share_type rshares);
            share_type claim_rshare_award(share_type rshares);

            share_type calc_rshare_award(share_type rshares);
            int64_t calc_rshare_by_reward(const asset &reward_amount);

            time_point_sec head_block_time() const;

            uint32_t head_block_num() const;

            block_id_type head_block_id() const;

            /// Milliseconds the current push_block() has held the chainbase write
            /// lock, or 0 if push_block is not currently holding it. Lock-free and
            /// safe to call from any thread (e.g. a healthcheck/RPC).
            ///
            /// NOTE: a high value alone is NOT a wedge signal — a legitimately heavy
            /// block (a hardfork batch, a large reorg) can hold the lock for a long
            /// time while making real progress. Such blocks are DETERMINISTIC at the
            /// same height on every node, so restarting purely on hold time would
            /// restart the whole network at once. Drive restart decisions off
            /// push_block_appears_stalled() (held long AND no progress), never off
            /// this raw timer.
            int64_t push_block_lock_held_ms() const;

            /// True only when push_block() has held the write lock past
            /// PUSH_BLOCK_STALL_WARN_SEC AND no operation has been applied in that
            /// window — i.e. the node is wedged, not just doing heavy work. This is
            /// the progress-aware signal an external healthcheck/orchestrator should
            /// use to decide whether to restart; it cannot false-positive on a heavy
            /// deterministic block the way raw hold time can. Lock-free; safe from any
            /// thread. Updated by the stall monitor, so it lags reality by up to its
            /// ~1s poll interval (irrelevant at the 60s threshold).
            bool push_block_appears_stalled() const;

            uint32_t last_non_undoable_block_num() const;
            //////////////////// db_init.cpp ////////////////////

            void initialize_evaluators();

            void set_custom_operation_interpreter(const std::string &id, std::shared_ptr<custom_operation_interpreter> registry);

            std::shared_ptr<custom_operation_interpreter> get_custom_evaluator(const std::string &id);

            /// Reset the object graph in-memory
            void initialize_indexes();

            void init_schema();

            void init_genesis(uint64_t initial_supply = CHAIN_INIT_SUPPLY);

            /**
             * Opens the on-disk cache of accepted timeout votes and, unless the chain state was
             * just wiped (snapshot import), replays it through push_timeout_vote. Called at the end
             * of open()/open_from_snapshot(), i.e. before p2p starts, so the votes are back in
             * memory before the first round of the new process.
             */
            void open_timeout_vote_journal(const fc::path &data_dir, bool replay_votes);

            /**
             * Replays the timeout-vote journal that a state rebuild (block-log reindex, snapshot
             * import) kept on disk, once that rebuild has given the node a head to judge the votes
             * against. A no-op when nothing is pending. Nothing from the file is trusted by itself:
             * the digest binds the chain id, and every line is re-checked for schedule membership,
             * key, signature and the one-hour window, so votes of another chain are refused rather
             * than replayed.
             */
            void resume_timeout_vote_journal(const fc::path &data_dir);

            /**
             *  This method validates transactions without adding it to the pending state.
             *  @throw if an error occurs
             *  @return modified skip flags
             */
            uint32_t validate_transaction(const signed_transaction &trx, uint32_t skip = skip_nothing);

            /** when popping a block, the transactions that were removed get cached here so they
             * can be reapplied at the proper time */
            std::deque<signed_transaction> _popped_tx;
            vector<signed_transaction> _pending_tx;

            bool has_hardfork(uint32_t hardfork) const;

            /* For testing and debugging only. Given a hardfork
               with id N, applies all hardforks with id <= N */
            void set_hardfork(uint32_t hardfork, bool process_now = true);

            /* For testing and debugging only. Number of the hardfork whose version equals the
               given one, so a caller can feed set_hardfork() a version like 4.1.0 instead of a
               number. Empty when this binary knows no hardfork with that version. */
            fc::optional<uint32_t> get_hardfork_number(const protocol::hardfork_version &v) const;

            /* For testing and debugging only. Recomputes the supply invariants from the live
               state — SHARES (dgp.total_vesting_shares vs sum of account vesting_shares) and
               TOKEN (dgp.current_supply vs every pool that holds TOKEN outside account
               balances, PM pools included) — logs the full breakdown, and THROWS on any
               divergence from the expected residual. O(state): one pass over accounts and the
               PM indexes. Wired by the chain plugin to --validate-database-invariants, which
               runs it once at startup and after every applied block.

               `pm_legacy_residual` is the frozen pre-fix leverage-exit dust some TESTNET
               snapshots carry. Default 0 is the only value valid on mainnet; the snapshot
               plugin keeps its own copy of these checks with its configurable anchor.

               `verbose` prints the per-pool breakdown (~600 bytes); a divergence is always
               reported in full, so a per-block caller passes false to keep node.log quiet. */
            void validate_invariants(int64_t pm_legacy_residual = 0, bool verbose = true) const;

            /**
             * @}
             */

            const std::string &get_json_schema() const;

            void set_flush_interval(uint32_t flush_blocks);

            const block_log &get_block_log() const;

            const dlt_block_log &get_dlt_block_log() const { return _dlt_block_log; }
            dlt_block_log &get_dlt_block_log() { return _dlt_block_log; }

            /// Returns the lowest block number for which this node can serve
            /// full block data (block_log, dlt_block_log, or fork_db).
            /// In DLT mode after snapshot import, this is typically the head
            /// block number (only the head block is in dlt_block_log).
            /// Used by P2P layer to avoid advertising blocks we can't serve.
            uint32_t earliest_available_block_num() const;

            fork_database &get_fork_db() {
                return _fork_db;
            }

            const fork_database &get_fork_db() const {
                return _fork_db;
            }

            public_key_type get_validator_key(const account_name_type &name);

            void create_block_post_validation(uint32_t block_num, block_id_type block_id, const account_name_type &validator_account);

            std::array<validator_confirmation_object, CHAIN_MAX_BLOCK_POST_VALIDATION_COUNT> get_validator_confirmations(const account_name_type &validator_account);

            void apply_block_post_validation(block_id_type block_id, const account_name_type &validator_account);

            void check_block_post_validation_chain();

            // ── Block votes and quorum certificates (QC) ─────────────────
            // In-memory, node-local: votes are gossiped (dlt_block_vote_message),
            // not stored in chainbase, so they never enter undo sessions.
            // Step 0 of the QC plan: verify, tally, detect a quorum and
            // equivocation, and expose the certificate. Under HF16 the
            // highest QC on our branch also advances LIB (node-local, like the
            // pre-DLT post-validation LIB); parent_qc in the header is next.
            struct block_qc {
                uint32_t block_num = 0;
                block_id_type block_id;
                uint32_t round = 0;
                std::vector<std::pair<account_name_type, signature_type>> signatures;
                fc::microseconds formed_after;   // first vote -> quorum, for measurement
            };

            /// Verify and tally a vote. Caller holds at least a weak read lock.
            /// Returns true when the vote is valid and new (worth relaying).
            bool push_block_vote(uint32_t block_num, const block_id_type &block_id, uint32_t round,
                                 const account_name_type &validator, const signature_type &signature);

            /// The certificate formed for a height, if any (node-local view).
            fc::optional<block_qc> get_block_qc(uint32_t block_num) const;
            // A sibling of head at the same height holds a re-verified QC while head holds none:
            // make the sibling head. Returns true when head changed. Producer-side only.
            bool switch_head_to_certified_sibling();

            /// Make `sib` (same height as head, same parent) head, restoring head if it fails.
            ///
            /// Shared by the certified-sibling rule and the voted-sibling rule on purpose: the
            /// no-progress guard after pop_block() and the re-apply of the previous head are the
            /// two places where a copy would drift, and drift there leaves state and _fork_db
            /// pointing at different blocks. `why` names the rule in the log lines.
            bool make_sibling_head(const item_ptr &sib,
                                   const item_ptr &head_item,
                                   const char *why);

            /// The sibling of head that the network's own votes name as canonical, or empty.
            ///
            /// Ranking is (distinct votes across every round at head's height, then the smaller
            /// block id). Every input is a property of the block or of a signed vote we received,
            /// so every node computes the same answer without talking to anyone: that is what
            /// makes it a convergence rule and not a preference. Head itself is a candidate and
            /// wins ties by its smaller id, so the rule never moves back and forth.
            fc::optional<block_id_type> canonical_sibling_id(size_t *out_head_votes = nullptr,
                                                             size_t *out_best_votes = nullptr) const;

            /// Make canonical_sibling_id() head. Returns true when head changed.
            ///
            /// Mainnet 18.11.2026: a QC-less head at #86227200 was dropped by the TC path and
            /// rebuilt on its parent, and every producer did that to ITS OWN head, so each slot
            /// minted one more sibling (27 of them in 95 s). Nothing then moved the heads
            /// together: switch_head_to_certified_sibling() needs a QC that can no longer form
            /// (votes are keyed by round and the round window is an hour), and the same-height
            /// comparison returns "tie" for equal length. This rule closes that hole without
            /// needing a vote it cannot get. Producer-side only.
            bool converge_to_canonical_sibling();

            /// True when a QC we hold certifies a block at b's parent height other than
            /// b's parent, at b's height other than b, or at any height above b (a
            /// descendant cannot be told apart from a rival cheaply, and voting for b is
            /// moot either way). Jolteon's rule for a block carrying no QC: never vote
            /// past a certified block we know of.
            bool qc_conflicts_with(const signed_block &b) const;

            /// Everything a stalled chain needs to explain itself in one place: the QC we
            /// hold for the head (if any), whether it still re-verifies against the current
            /// schedule, the highest QC round we know, and who timed out on the head's round
            /// claiming which high QC. Printed by the validator plugin when the head goes
            /// stale: on 01.11.2026 mainnet stood for hours and the log said only
            /// "Waiting for QC of head", leaving no way to tell a missing QC from a QC for
            /// another block or one whose signatures no longer verify.
            std::string qc_state_report() const;

            /// Highest height H such that H and H+1 (both <= max_num) are certified
            /// on our main branch (2-chain finality); 0 if none. Feeds LIB under HF16.
            uint32_t highest_qc_on_main_branch(uint32_t max_num) const;

            /// HF16 header rule: a handoff block carries a valid QC of its parent.
            void validate_block_qc(const signed_block &next_block, uint32_t skip) const;

            /// Round of the certificate a block claims to carry (0 = none). Used by
            /// HF16 fork choice; validity is checked when the block is applied.
            static uint32_t block_cert_round(const signed_block &b);
            uint32_t verified_fork_cert_round(const signed_block &b) const;

            /// Votes needed for a QC with the given number of scheduled validators:
            /// strictly more than 2/3 and not below the irreversibility threshold.
            static uint32_t block_qc_quorum(uint32_t num_scheduled);

            /// Consensus check of one vote against current state: validator is
            /// scheduled, has a signing key, and the signature recovers to it.
            bool verify_block_vote(uint32_t block_num, const block_id_type &block_id, uint32_t round,
                                   const account_name_type &validator, const signature_type &signature) const;

            /// Consensus check of one timeout vote: validator is scheduled, has a
            /// signing key, and the signature over block_timeout_digest recovers to it.
            bool verify_timeout_vote(uint32_t round, uint32_t high_qc_round,
                                     const account_name_type &validator, const signature_type &signature) const;

            /// The scheduled validator allowed to cast a timeout vote (with a signing key),
            /// or nullptr. Shared by the v1 and v2 vote checks so schedule membership is
            /// decided in one place.
            const validator_object *scheduled_timeout_voter(const account_name_type &validator) const;

            /// Verify and tally a timeout vote (validator gave up on `round`).
            /// Returns true when the vote is valid and new (worth relaying).
            /// Refused from HF18 on: a v1 vote can never join a v2 certificate.
            bool push_timeout_vote(uint32_t round, uint32_t high_qc_round,
                                   const account_name_type &validator, const signature_type &signature);

            /// HF18: consensus check of one timeout vote that names the block whose QC the
            /// voter holds at high_qc_round. A zero block id is legal only with
            /// high_qc_round == 0 ("I hold no QC").
            bool verify_timeout_vote_v2(uint32_t round, uint32_t high_qc_round,
                                        const block_id_type &high_qc_block_id,
                                        const account_name_type &validator, const signature_type &signature) const;

            /// HF18: verify and tally a timeout vote that names the certified block.
            /// Refused before HF18.
            bool push_timeout_vote_v2(uint32_t round, uint32_t high_qc_round,
                                      const block_id_type &high_qc_block_id,
                                      const account_name_type &validator, const signature_type &signature);

            /// The common path behind both public push_* forms: window, verification,
            /// one vote per (validator, round), journal and certificate assembly.
            bool push_timeout_vote_impl(uint32_t round, uint32_t high_qc_round,
                                        const block_id_type &high_qc_block_id,
                                        const account_name_type &validator, const signature_type &signature,
                                        bool v2);

            /// HF16 late-QC fallback. QC(head) has not formed in time, but head is of
            /// round own_round-1 and certifies its own parent of round own_round-2:
            /// then a block of own_round may carry that grandparent QC instead, so a
            /// late quorum costs one slot of finality rather than the slot itself.
            fc::optional<protocol::block_qc_certificate> grandparent_qc_for_next_block(
                    const account_name_type &producer, uint32_t own_round) const;

            /// Keep a parent QC that arrived inside a validated block header, so a
            /// node that missed the votes still knows the height is certified
            /// (LIB, and a producer building past a QC-less child of it).
            void remember_block_qc(const protocol::block_qc_certificate &cert);

            /// Drop cached block QCs that can no longer raise LIB nor serve as the
            /// parent QC of a future header (same window the vote path keeps).
            /// Replay applies blocks without live votes, so nothing else trims the
            /// cache and LIB advancement would cost O(cache) per block.
            void prune_block_qc_cache(uint32_t lib);

            /// Accept a QC that came over P2P from another node instead of from our own
            /// tally. Everything is re-checked locally: the certified block must be on our
            /// chain, the round must be that block's slot, and every signature must verify
            /// against the current schedule with at least a quorum of them left. Returns
            /// true when the certificate was stored (or superseded one we already held).
            ///
            /// Why it exists: certificates are not gossiped with the votes, so a QC formed
            /// by three nodes never reached the producer of the next slot and mainnet sat on
            /// a certified head for 5 h 20 min (01.11.2026).
            bool accept_block_qc_certificate(const protocol::block_qc_certificate &cert,
                                             protocol::block_qc_certificate *verified_out = nullptr);

            /// HF16: check double-vote proofs a block carries and punish each validator
            /// like for a missed block (once per validator and round, newest first).
            void apply_equivocation_proofs(const signed_block &b, uint32_t skip);

            /// The timeout certificate formed for a round, if any (node-local view).
            fc::optional<protocol::block_timeout_certificate> get_timeout_cert(uint32_t round) const;

            /**
             * The newest timeout certificate whose round lies strictly between
             * `lo_exclusive` and `hi_exclusive`, among those usable against a parent QC
             * of round `max_high_qc_round` (every vote must have high_qc_round ≤ it).
             *
             * This is exactly the set `validate_block_qc()` accepts: a TC(r) is valid with
             * `tc->round > cert->round && tc->round < own_round` and no vote above the
             * parent QC. A producer that needs to drop a QC-less head must therefore look
             * for ANY such certificate, not only for the round right before its own: a
             * stalled chain forms TCs on whichever rounds the validators time out, and
             * "exactly own_round-1" is a lottery (mainnet stall 31.10.2026, TC(245..372)
             * never matched own_round-1).
             */
            fc::optional<protocol::block_timeout_certificate> get_timeout_cert_between(
                    uint32_t lo_exclusive, uint32_t hi_exclusive, uint32_t max_high_qc_round) const;

            /// HF18 view of the same question: the parent QC the certificate will be checked
            /// against is (round, block id), so a vote that names the parent's round must name
            /// the parent's block. A vote that names a lower round is compatible with any block
            /// (a voter that is behind has seen nothing at the parent's round).
            fc::optional<protocol::block_timeout_certificate_v2> get_timeout_cert_v2(uint32_t round) const;
            fc::optional<protocol::block_timeout_certificate_v2> get_timeout_cert_between_v2(
                    uint32_t lo_exclusive, uint32_t hi_exclusive, uint32_t max_high_qc_round,
                    const block_id_type &max_high_qc_block_id) const;

            /// Why the search above came back empty. `get_timeout_cert_between_v2` answers only
            /// "none", so a producer that then refuses to drop a QC-less head cannot say whether
            /// the votes were missing, claimed a higher high-QC round, or named another block at
            /// the parent's round. Mainnet 01.11.2026 paid for that: 12 usable votes of 13
            /// needed, three voters on a divergent tip, and the log said only "no usable TC".
            struct timeout_cert_window_diagnosis {
                uint32_t rounds_scanned = 0;    ///< rounds walked inside (lo, hi), newest first
                uint32_t rounds_verified = 0;   ///< of those, how many had signatures checked
                uint32_t best_round = 0;        ///< round the counts below belong to
                uint32_t usable = 0;            ///< votes that passed every check
                uint32_t quorum = 0;            ///< votes a TC needs
                uint32_t above_parent_qc = 0;   ///< dropped: high_qc_round > the parent's round
                uint32_t other_block = 0;       ///< dropped: same round, another block id
                uint32_t bad_signature = 0;     ///< dropped: signature does not verify
                bool sig_budget_spent = false;  ///< older rounds were counted but not verified
            };
            /// Read-only twin of the search: reports the NEWEST round that had any usable vote
            /// (that is the one the search would have taken), or the newest round that could
            /// have counted when no vote is usable anywhere. Never builds a certificate.
            ///
            /// Cost model: the round and block-id filters are hash comparisons, the signature
            /// check is the expensive part. So the WHOLE window is walked for counters and only
            /// rounds that could answer are signature-checked, newest first, at most
            /// `max_verified_rounds` of them (`sig_budget_spent` says when that ran out).
            /// Capping the WALK instead — the first version did, at 128 rounds — silently missed
            /// the case this exists for: in the 01.11.2026 stall the votes that survived sat
            /// 22 714 rounds below the newest, because the head had stood still for six hours,
            /// so a capped walk reported "0 usable, scanned 128 of 22 716" and named nothing.
            timeout_cert_window_diagnosis diagnose_timeout_cert_window_v2(
                    uint32_t lo_exclusive, uint32_t hi_exclusive, uint32_t max_high_qc_round,
                    const block_id_type &max_high_qc_block_id, uint32_t max_verified_rounds = 8) const;

            /// HF16: does a block by `producer` on top of head need the parent's QC?
            bool block_needs_parent_qc(const account_name_type &producer) const;

            /// HF16 unstick: may a block with timestamp `when` be produced and accepted
            /// WITHOUT a QC of its parent?
            ///
            /// True only when the chain itself has stood still for at least
            /// CHAIN_EMERGENCY_UNSTICK_TIMEOUT_SEC: `when` is that far ahead of head's own
            /// timestamp. Both sides of the decision read the same chain data, so a
            /// producer and every validator judge one block identically. This is the last
            /// line of the emergency plan: when QCs and TCs both fail, the chain still has
            /// to creep forward instead of standing for hours (mainnet 01.11.2026: 5 h 20 min
            /// on a head that three nodes held a quorum QC for).
            ///
            /// Liveness bought with safety: such a block certifies nothing, so two producers
            /// that each see a gap can build different chains. It fires only after a minute
            /// of silence, and the pre-unstick build of the node has no such rule at all --
            /// every validator must run the same build (flag day).
            bool emergency_unstick_block(const fc::time_point_sec &when) const;

            /// May this block switch emergency consensus on?
            ///
            /// Mainnet 18.11.2026: the chain entered emergency with ten signing keys on the
            /// schedule. Entry blanks EVERY real validator's key and pads the schedule with
            /// `committee`, whose key nobody holds, while the quorum for a certificate in
            /// emergency is measured against the padded 21 slots (15 votes) although at most
            /// eleven identities exist. The exit threshold is the quorum of the schedule size
            /// measured on entry, floored at half the maximum (10 of 21), and the keys are
            /// blanked — so with fewer keys than that, entering is a one-way door: the chain
            /// can never certify another block, by committee (no key) or by validators (no key).
            ///
            /// Refusing keeps the node in the normal mode it can actually leave: QC of seven of
            /// ten is reachable, emergency's fifteen of eleven is not. The count reads chain
            /// data only, so every node reaches the same verdict in the same block.
            bool emergency_entry_allowed() const;

            /// HF16: the parent certificate `producer` would put into its next
            /// block, built from the node-local QC of head and re-verified against
            /// state; empty when not needed or not formed yet.
            fc::optional<protocol::block_qc_certificate> parent_qc_for_next_block(const account_name_type &producer) const;

            /**
             * Compare two fork branches by vote weight (HF12 logic).
             * Sums wit_obj.votes (on-chain stake) for all unique validators in each branch,
             * from the tip back to the common ancestor.
             * The longer chain gets a +10% bonus on its total weight (reflects that more
             * validators kept producing on it by consensus rules without deferring).
             * @return >0 if branch_a is heavier, <0 if branch_b is heavier, 0 if tied
             * @return 0 if either tip is not in fork_db (cannot compare)
             */
            int compare_fork_branches(const block_id_type& branch_a_tip, const block_id_type& branch_b_tip) const;

        protected:
            //Mark pop_undo() as protected -- we do not want outside calling pop_undo(); it should call pop_block() instead
            //void pop_undo() { object_database::pop_undo(); }
            void notify_changed_objects();

        private:
            optional<chainbase::database::session> _pending_tx_session;

            void apply_block(const signed_block &next_block, uint32_t skip = skip_nothing);

            void apply_transaction(const signed_transaction &trx, uint32_t skip = skip_nothing);

            void _validate_block(const signed_block& next_block, uint32_t skip);

            void _apply_block(const signed_block &next_block, uint32_t skip);

            void _apply_transaction(const signed_transaction &trx, uint32_t skip, const agent_proofs* proofs = nullptr);

            void _validate_transaction(const signed_transaction& trx, uint32_t skip, agent_proofs* proofs = nullptr);

            void apply_operation(const operation &op, bool is_virtual = false);


            ///Steps involved in applying a new block
            ///@{

            const validator_object &validate_block_header(uint32_t skip, const signed_block &next_block) const;

            void create_block_summary(const signed_block &next_block);

            void update_median_validator_props();

            void clear_null_account_balance();

            void clear_anonymous_account_balance();

            void claim_committee_account_balance();

            void update_global_dynamic_data(const signed_block &b, uint32_t skip);

            void update_signing_validator(const validator_object &signing_validator, const signed_block &new_block);

            void update_last_irreversible_block(uint32_t skip);

            void clear_expired_transactions();
            void clear_expired_delegations();
            void clear_used_invites();
            void clear_closed_committee_requests();

            void process_header_extensions(const signed_block &next_block);

            void reset_virtual_schedule_time();

            void init_hardforks();

            void process_hardforks();

            void apply_hardfork(uint32_t hardfork);

            bool _resize(uint32_t block_num, bool immediate = false);

            ///@}

            std::unique_ptr<database_impl> _my;

            fork_database _fork_db;

            struct block_vote_tally {
                fc::time_point first_seen;
                std::map<account_name_type, signature_type> votes;
            };
            // (block_num, round, block_id) -> votes for exactly that triple
            std::map<std::tuple<uint32_t, uint32_t, block_id_type>, block_vote_tally> _block_vote_tallies;
            // (validator, round) -> (height, id) it voted for. Round = slot: one vote
            // per round, so a second id in the same round is equivocation.
            std::map<std::pair<account_name_type, uint32_t>, std::pair<uint32_t, block_id_type>> _block_vote_by_validator;
            // Signature of each counted vote (same key), kept to build double-vote proofs
            std::map<std::pair<account_name_type, uint32_t>, signature_type> _block_vote_sigs;
            // Double votes seen and not yet carried in a block (one per validator, round)
            std::map<std::pair<account_name_type, uint32_t>, protocol::block_equivocation_proof> _pending_equivocations;
            std::map<uint32_t, block_qc> _block_qcs;
            /// One timeout vote as the pool holds it. high_qc_block_id is zero for a pre-HF18
            /// vote and names the certified block from HF18 on. The pool never mixes the two
            /// kinds: apply_hardfork(18) clears it, and a vote of the other kind is refused.
            struct timeout_vote_entry {
                uint32_t high_qc_round = 0;
                block_id_type high_qc_block_id;
                signature_type signature;
            };
            // HF16 timeouts: round -> (validator -> vote); one vote per (validator, round)
            std::map<uint32_t, std::map<account_name_type, timeout_vote_entry>> _timeout_votes;
            std::map<uint32_t, protocol::block_timeout_certificate> _timeout_certs;
            std::map<uint32_t, protocol::block_timeout_certificate_v2> _timeout_certs_v2;

            /// Disk cache of accepted timeout votes (survives restarts); null when it cannot be
            /// opened, in which case the node runs exactly as before. See timeout_vote_journal.
            std::unique_ptr<timeout_vote_journal> _timeout_vote_journal;
            /// True while re-feeding the journal through push_timeout_vote: those votes are already
            /// on disk and must not be appended again.
            bool _timeout_vote_journal_replaying = false;
            /// Set when the journal was opened before a reindex (head 0, block log intact) and its
            /// votes could not be judged yet: the state is being rebuilt from the same chain, so the
            /// cache is kept on disk and restored once reindex() has a head to judge it against.
            bool _timeout_vote_journal_restore_pending = false;
            mutable std::mutex _block_votes_mutex;

            /// Last height at which emergency entry was refused (log once per height).
            mutable uint32_t _emergency_refusal_head = 0;
            std::atomic<uint32_t> _head_reject_logged{0};
            // Diagnostics: (validator, height) / (validator, claimed QC round) already named
            // in the log, so a fork or a QC we do not hold is reported once, not per vote.
            std::set<std::pair<account_name_type, uint32_t>> _foreign_head_votes_logged;
            std::set<std::pair<account_name_type, uint32_t>> _timeout_qc_claims;
            fc::time_point_sec _hardfork_times[CHAIN_NUM_HARDFORKS + 1];
            protocol::hardfork_version _hardfork_versions[CHAIN_NUM_HARDFORKS + 1];

            block_log _block_log;
            dlt_block_log _dlt_block_log;

            // this function needs access to _plugin_index_signal
            template<typename MultiIndexType>
            friend void add_plugin_index(database &db);

            fc::signal<void()> _plugin_index_signal;

            transaction_id_type _current_trx_id;
            uint32_t _current_block_num = 0;
            uint16_t _current_trx_in_block = 0;
            uint16_t _current_op_in_trx = 0;
            uint32_t _current_virtual_op = 0;

            flat_map<uint32_t, block_id_type> _checkpoints;

            uint32_t _flush_blocks = 0;
            uint32_t _next_flush_block = 0;

            uint32_t _last_free_gb_printed = 0;

            size_t _inc_shared_memory_size = 0;
            size_t _min_free_shared_memory_size = 0;

            uint32_t _block_num_check_free_memory = 1000;

            std::atomic<bool> _pending_resize{false};
            std::atomic<size_t> _pending_resize_target{0};
            // Serializes concurrent apply_pending_resize() calls from the
            // validator thread and the P2P thread.  Both call it before their
            // respective write locks, so without this mutex both threads can
            // see _pending_resize==true simultaneously and double-resize,
            // corrupting the chainbase segment.
            std::mutex _apply_resize_mutex;

            // ── push_block write-lock stall monitor (observability only) ────────
            // A wedged push_block() holding the global chainbase write lock takes the
            // whole node down (every reader + block production block on it). A monitor
            // thread watches the hold time and, when a single push_block holds the lock
            // past PUSH_BLOCK_STALL_WARN_SEC with no operation applied, emits a loud,
            // throttled diagnostic and exposes the held time via push_block_lock_held_ms().
            // It is LOG-ONLY: it never terminates the process or mutates state, so a
            // false positive can only add a log line. Restart decisions are left to the
            // operator / orchestrator / healthcheck — deliberately NOT std::_Exit, which
            // on a deterministic heavy block would self-destruct the whole network at once.
            static constexpr uint32_t PUSH_BLOCK_STALL_WARN_SEC  = 60;
            static constexpr uint32_t PUSH_BLOCK_STALL_RELOG_SEC = 30;
            std::atomic<uint64_t> _apply_progress{0};
            std::atomic<int64_t>  _push_block_lock_since_us{0};
            std::atomic<uint32_t> _push_block_watch_num{0};
            std::atomic<bool>     _push_block_monitor_run{false};
            // Progress-aware "wedged" verdict published by the monitor each poll:
            // true only while (held > WARN_SEC AND no operation applied in that
            // window). Backs push_block_appears_stalled() for external consumers so
            // they never key a restart off raw hold time. (Maintained solely by the
            // monitor thread; read lock-free elsewhere.)
            std::atomic<bool>     _push_block_stalled{false};
            std::thread           _push_block_monitor;
            // start/stop are expected to be called only from the single block-apply
            // path (start, on each push_block) and shutdown (stop, in close()/dtor),
            // which are never concurrent. The lazy start CAS + thread assignment is
            // not hardened against a concurrent stop; keep that single-caller
            // assumption if this is ever reused.
            void start_push_block_monitor();
            void stop_push_block_monitor();
            void push_block_monitor_loop();

            bool _skip_virtual_ops = false;
            bool _enable_plugins_on_push_transaction = false;

            /// Deferred applied_block notification support.
            /// When _defer_block_notifications is true (set by push_block),
            /// applied_block notifications are collected in
            /// _pending_block_notifications and delivered after the write
            /// lock is released.  This prevents slow plugin callbacks
            /// from blocking P2P/RPC threads (p32.log 13.8s lock hold).
            bool _defer_block_notifications = false;
            std::vector<signed_block> _pending_block_notifications;
            void flush_pending_block_notifications();


            flat_map<std::string, std::shared_ptr<custom_operation_interpreter>> _custom_operation_interpreters;

            std::string _json_schema;
        };

} } // graphene::chain
