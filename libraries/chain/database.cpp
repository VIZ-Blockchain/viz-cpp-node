#include <openssl/md5.h>

#include <boost/iostreams/device/mapped_file.hpp>
#include <boost/interprocess/exceptions.hpp>

#include <graphene/protocol/chain_operations.hpp>

#include <graphene/chain/block_summary_object.hpp>
#include <graphene/chain/compound.hpp>
#include <graphene/chain/custom_operation_interpreter.hpp>
#include <graphene/chain/database.hpp>
#include <graphene/chain/database_exceptions.hpp>
#include <graphene/chain/db_with.hpp>
#include <graphene/chain/emergency_exit.hpp>
#include <graphene/chain/evaluator_registry.hpp>
#include <graphene/chain/index.hpp>
#include <graphene/chain/chain_evaluator.hpp>
#include <graphene/chain/chain_objects.hpp>
#include <graphene/chain/transaction_object.hpp>
#include <graphene/chain/shared_db_merkle.hpp>
#include <graphene/chain/operation_notification.hpp>
#include <graphene/chain/proposal_object.hpp>
#include <graphene/chain/committee_objects.hpp>
#include <graphene/chain/pm_objects.hpp>
#include <graphene/chain/agent_objects.hpp>
#include <graphene/chain/agent_evaluator.hpp>
#include <graphene/chain/pm_evaluator.hpp>
#include <graphene/chain/invite_objects.hpp>
#include <graphene/chain/paid_subscription_objects.hpp>
#include <graphene/protocol/block_vote.hpp>

#include <fc/bitutil.hpp>
#include <fc/scoped_exit.hpp>
#include <fc/smart_ref_impl.hpp>

#include <fc/container/deque.hpp>

// ANSI escape for dark-grey console log color (matches DLT_LOG_DGRAY in network lib)
#define DB_LOG_DGRAY  "\033[90m"
#define DB_LOG_YELLOW "\033[93m"
#define DB_LOG_RESET  "\033[0m"

#include <fc/io/fstream.hpp>
#include <fc/io/json.hpp>

#include <appbase/application.hpp>
#include <csignal>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <thread>
#include <atomic>
#include <chrono>

#ifdef _WIN32
#include <signal.h>
#endif

#define VIRTUAL_SCHEDULE_LAP_LENGTH  ( fc::uint128_t(uint64_t(-1)) )
#define VIRTUAL_SCHEDULE_LAP_LENGTH2 ( fc::uint128_t::max_value() )

namespace graphene { namespace chain {

struct object_schema_repr {
    std::pair<uint16_t, uint16_t> space_type;
    std::string type;
};

struct operation_schema_repr {
    std::string id;
    std::string type;
};

struct db_schema {
    std::map<std::string, std::string> types;
    std::vector<object_schema_repr> object_types;
    std::string operation_type;
    std::vector<operation_schema_repr> custom_operation_types;
};

struct snapshot_account
{
    std::string login;
    std::string public_key;//authority
    uint64_t shares_amount;
};

struct snapshot_items
{
    vector <snapshot_account> accounts;
};

} } // graphene::chain

FC_REFLECT((graphene::chain::object_schema_repr), (space_type)(type))
FC_REFLECT((graphene::chain::operation_schema_repr), (id)(type))
FC_REFLECT((graphene::chain::db_schema), (types)(object_types)(operation_type)(custom_operation_types))
FC_REFLECT((graphene::chain::snapshot_account), (login)(public_key)(shares_amount))
FC_REFLECT((graphene::chain::snapshot_items), (accounts))



namespace graphene { namespace chain {

        using std::sig_atomic_t;
        using boost::container::flat_set;

        inline u256 to256(const fc::uint128_t &t) {
            u256 v(t.hi);
            v <<= 64;
            v += t.lo;
            return v;
        }

        // Depth of block/transaction application on THIS thread. Only the thread that holds the
        // exclusive write lock ever raises it, so a non-zero value means "no concurrent writer can
        // be re-hanging an index under us" and a by_name miss can be tested against by_id without a
        // race. thread_local on purpose: an API/P2P reader on another thread must keep seeing 0 and
        // must never turn its own lockless miss into a corruption verdict (and a recovery).
        static thread_local uint32_t apply_depth = 0;

        struct apply_depth_guard {
            apply_depth_guard() { ++apply_depth; }
            ~apply_depth_guard() { --apply_depth; }
        };

#ifndef _WIN32
        class signal_guard {
            struct sigaction old_hup_action, old_int_action, old_term_action;

            static volatile sig_atomic_t is_interrupted;

            bool is_restored = true;

            static inline void throw_exception();

            public:
                inline signal_guard();

                inline ~signal_guard();

                void setup();

                void restore();

                static inline sig_atomic_t get_is_interrupted() noexcept;
        };

        volatile sig_atomic_t signal_guard::is_interrupted = false;

        inline void signal_guard::throw_exception() {
            FC_THROW_EXCEPTION(database_signal_exception,
                               "Error setup signal handler: ${e}.",
                               ("e", strerror(errno)));
        }

        inline signal_guard::signal_guard() {
            setup();
        }

        inline signal_guard::~signal_guard() {
            try {
                restore();
            }
            FC_CAPTURE_AND_LOG(())
        }

        void signal_guard::setup() {
            if (is_restored) {
                struct sigaction new_action;

                new_action.sa_handler = [](int signum) {
                    is_interrupted = true;
                };
                new_action.sa_flags = SA_RESTART;

                if (sigemptyset(&new_action.sa_mask) == -1) {
                    throw_exception();
                }

                if (sigaction(SIGHUP, &new_action, &old_hup_action) == -1) {
                    throw_exception();
                }

                if (sigaction(SIGINT, &new_action, &old_int_action) == -1) {
                    throw_exception();
                }

                if (sigaction(SIGTERM, &new_action, &old_term_action) == -1) {
                    throw_exception();
                }

                is_restored = false;
            }
        }

        void signal_guard::restore() {
            if (!is_restored) {
                if (sigaction(SIGHUP, &old_hup_action, nullptr) == -1) {
                    throw_exception();
                }

                if (sigaction(SIGINT, &old_int_action, nullptr) == -1) {
                    throw_exception();
                }

                if (sigaction(SIGTERM, &old_term_action, nullptr) == -1) {
                    throw_exception();
                }

                is_interrupted = false;
                is_restored = true;
            }
        }

        inline sig_atomic_t signal_guard::get_is_interrupted() noexcept {
            return is_interrupted;
        }
#else // _WIN32
        // Windows stub: signal handling not available
        class signal_guard {
            static volatile std::sig_atomic_t is_interrupted;
            bool is_restored = true;
        public:
            inline signal_guard() {}
            inline ~signal_guard() {}
            void setup() {}
            void restore() {}
            static inline std::sig_atomic_t get_is_interrupted() noexcept { return is_interrupted; }
        };
        volatile std::sig_atomic_t signal_guard::is_interrupted = false;
#endif

        class database_impl {
        public:
            database_impl(database &self);

            database &_self;
            evaluator_registry<operation> _evaluator_registry;
        };

        database_impl::database_impl(database &self)
                : _self(self), _evaluator_registry(self) {
        }

        database::database()
                : _my(new database_impl(*this)) {
        }

        database::~database() {
            stop_push_block_monitor();
            clear_pending();
        }

        void database::open(const fc::path &data_dir, const fc::path &shared_mem_dir, uint64_t initial_supply, uint64_t shared_file_size, uint32_t chainbase_flags) {
            try {
                auto start = fc::time_point::now();
                wlog("Start opening database. Please wait, don't break application...");

                _state_open = false;  // from here until the indexes exist, object reads must not run
                init_schema();
                chainbase::database::open(shared_mem_dir, chainbase_flags, shared_file_size);

                initialize_indexes();
                initialize_evaluators();
                _state_open = true;  // segment is mapped: object reads are now safe

                auto end = fc::time_point::now();
                wlog("Done opening database, elapsed time ${t} sec", ("t", double((end - start).count()) / 1000000.0));

                if (chainbase_flags & chainbase::database::read_write) {
                    start = fc::time_point::now();
                    wlog("Start opening block log. Please wait, don't break application...");

                    if (!find<dynamic_global_property_object>()) {
                        with_strong_write_lock([&]() {
                            init_genesis(initial_supply);
                        });
                    }

                    _block_log.open(data_dir / "block_log");
                    ilog("block_log opened, head=${h}", ("h", _block_log.head() ? std::to_string(_block_log.head()->block_num()) : std::string("none")));
                    _dlt_block_log.open(data_dir / "dlt_block_log");
                    ilog("dlt_block_log opened, head=${h}", ("h", _dlt_block_log.head() ? std::to_string(_dlt_block_log.head_block_num()) : std::string("none")));

                    // Rewind all undo state. This should return us to the state at the last irreversible block.
                    //
                    // Crash guard: detect incomplete resize from a previous run.
                    // resize() writes a marker before the destructive grow/remap
                    // and removes it after success.  If the marker survived, the
                    // shared memory file may be in an inconsistent state (file was
                    // grown but the mapping was never rebuilt).  Treat this the
                    // same as undo_all corruption and trigger recovery.
                    auto resize_marker = shared_mem_dir / "resize_in_progress";
                    if (boost::filesystem::exists(resize_marker)) {
                        wlog("Detected incomplete resize from previous startup. "
                             "Shared memory is likely corrupted. "
                             "Throwing revision mismatch to trigger recovery.");
                        FC_THROW_EXCEPTION(database_revision_exception,
                            "Shared memory corrupted: previous resize() crashed (marker detected)");
                    }

                    // Crash guard: undo_all() walks shared-memory data structures that may
                    // be corrupted after a hard crash (SIGSEGV). Since a segfault kills the
                    // process instantly, no C++ exception handler can catch it.  We use a
                    // marker file to detect that a previous run died inside undo_all() and
                    // throw database_revision_exception to trigger the recovery path instead.
                    auto undo_marker = shared_mem_dir / "undo_all_in_progress";
                    if (boost::filesystem::exists(undo_marker)) {
                        wlog("Detected incomplete undo_all from previous startup. "
                             "Shared memory is likely corrupted. "
                             "Throwing revision mismatch to trigger recovery.");
                        FC_THROW_EXCEPTION(database_revision_exception,
                            "Shared memory corrupted: previous undo_all() crashed (marker detected)");
                    }

                    // Write marker — will be removed after undo_all() succeeds.
                    // If the process crashes inside undo_all(), the marker survives
                    // and triggers recovery on the next startup.
                    { std::ofstream f(undo_marker.string()); }
                    ilog("Calling undo_all()...");

                    // Stall watchdog: a corrupted segment can make undo() spin
                    // forever (infinite loop over broken multi_index links). That
                    // froze a node for tens of minutes until it was killed by hand.
                    // We cannot safely interrupt a thread mutating shared memory, and
                    // undo_all() cannot run off the main thread (the recovery path
                    // needs the same process-local write mutex — moving it would just
                    // re-deadlock there).  So undo_all() stays here and a watchdog
                    // thread force-exits the process if undo_all_progress() stops
                    // advancing.  The undo_all_in_progress marker written just above
                    // stays on disk, so the supervised restart hits the marker guard
                    // (a few lines up) and recovers from snapshot cleanly instead of
                    // hanging again.  The counter is monotonic and only frozen by a
                    // genuine stall, so a slow-but-progressing unwind never trips it.
                    constexpr int UNDO_ALL_STALL_TIMEOUT_SEC = 60;
                    std::atomic<bool> undo_done{false};
                    std::thread undo_watchdog([&]() {
                        uint64_t last_progress_val = undo_all_progress();
                        auto last_change = std::chrono::steady_clock::now();
                        while (!undo_done.load(std::memory_order_acquire)) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(500));
                            if (undo_done.load(std::memory_order_acquire)) break;
                            uint64_t cur = undo_all_progress();
                            if (cur != last_progress_val) {
                                last_progress_val = cur;
                                last_change = std::chrono::steady_clock::now();
                            } else if (std::chrono::steady_clock::now() - last_change
                                       > std::chrono::seconds(UNDO_ALL_STALL_TIMEOUT_SEC)) {
                                std::cerr << "FATAL: undo_all() made no progress for "
                                          << UNDO_ALL_STALL_TIMEOUT_SEC
                                          << "s. Shared memory is corrupted. Exiting so the "
                                          << "restart recovers from snapshot via the "
                                          << "undo_all_in_progress marker." << std::endl;
                                std::_Exit(1);
                            }
                        }
                    });
                    // Always stop+join the watchdog before leaving this block, on any
                    // path — so the post-undo stable counter cannot trip a false exit,
                    // and an unexpected throw cannot leave the thread running.
                    auto stop_undo_watchdog = [&]() {
                        undo_done.store(true, std::memory_order_release);
                        if (undo_watchdog.joinable()) undo_watchdog.join();
                    };

                    // Wrap in a try-catch for boost::interprocess::lock_exception:
                    // After a hard crash, the previous process may have died while holding
                    // shared-memory internal mutexes (e.g., inside managed_mapped_file allocator).
                    // When undo_all() touches those allocations, boost throws lock_exception.
                    // Convert it to database_revision_exception so the chain plugin's existing
                    // recovery path (snapshot reload / replay) handles it instead of std::terminate.
                    try {
                        with_strong_write_lock([&]() {
                            undo_all();
                        });
                    } catch (const boost::interprocess::lock_exception& e) {
                        stop_undo_watchdog();
                        wlog("Shared memory lock exception during undo_all(): ${e}. "
                             "The previous process may have crashed while holding a lock. "
                             "Throwing revision mismatch to trigger recovery path.",
                             ("e", e.what()));
                        FC_THROW_EXCEPTION(database_revision_exception,
                            "Shared memory lock corrupted (previous crash): ${what}",
                            ("what", e.what()));
                    } catch (...) {
                        stop_undo_watchdog();
                        throw;
                    }
                    stop_undo_watchdog();
                    // undo_all() completed successfully — remove the crash marker.
                    boost::filesystem::remove(undo_marker);
                    ilog("undo_all() completed, revision=${rev} head_block_num=${hbn}",
                         ("rev", revision())("hbn", head_block_num()));

                    if (revision() != head_block_num()) {
                        ilog("Revision mismatch: revision=${rev} != head_block_num=${hbn}, calling init_hardforks()",
                             ("rev", revision())("hbn", head_block_num()));
                        with_strong_read_lock([&]() {
                            init_hardforks(); // Writes to local state, but reads from db
                        });

                        FC_THROW_EXCEPTION(database_revision_exception,
                                           "Chainbase revision does not match head block num, "
                                           "current revision is ${rev}, "
                                           "current head block num is ${head}",
                                           ("rev", revision())
                                           ("head", head_block_num()));
                    }

                    if (head_block_num()) {
                        ilog("Validating block log consistency, head_block_num=${h}", ("h", head_block_num()));
                        // Validate DLT block log consistency before seeding fork_db.
                        // After a crash, the DLT block log index/data files can become
                        // truncated (e.g., only 1 block when database has thousands).
                        // Using corrupted DLT data for fork_db seeding causes cascading
                        // P2P failures (dead forks, sync stalls, crash loops).
                        if (!_dlt_block_log.is_consistent_with(head_block_num())) {
                            elog("DLT block log is corrupted (db_head=${db_h}). "
                                 "Resetting DLT block log to prevent cascading failures. "
                                 "P2P sync will rebuild it.",
                                 ("db_h", head_block_num()));
                            _dlt_block_log.reset();
                        }

                        ilog("Reading head block #${n} from block_log", ("n", head_block_num()));
                        auto head_block = _block_log.read_block_by_num(head_block_num());
                        if (head_block.valid()) {
                            // Block_log has the head block
                            FC_ASSERT(head_block->id() == head_block_id(),
                                "Chain state does not match block log. Please reindex blockchain.");
                            ilog("Head block found in block_log, starting fork_db and seeding");
                            _fork_db.start_block(*head_block);

                            // Seed fork_db with recent blocks (up to 100)
                            // so that incoming sync blocks from peers near our head
                            // can find their parent chain. After restart, fork_db only
                            // has the head block; if peers send blocks a few behind
                            // head (e.g., because their DLT range overlaps), those
                            // blocks get rejected as "dead fork" because their parent
                            // isn't in fork_db.
                            const uint32_t FORK_DB_SEED_DEPTH = 100;
                            uint32_t seed_start = head_block_num() > FORK_DB_SEED_DEPTH
                                ? head_block_num() - FORK_DB_SEED_DEPTH + 1
                                : 1;
                            uint32_t seeded = 0;
                            for (uint32_t n = seed_start; n < head_block_num(); ++n) {
                                auto blk = _block_log.read_block_by_num(n);
                                if (blk.valid()) {
                                    _fork_db.push_block(*blk);
                                    ++seeded;
                                } else if (_dlt_block_log.is_open()) {
                                    blk = _dlt_block_log.read_block_by_num(n);
                                    if (blk.valid()) {
                                        _fork_db.push_block(*blk);
                                        ++seeded;
                                    }
                                }
                            }
                            if (seeded > 0) {
                                ilog("fork_db seeded with ${n} recent blocks (${first}-${last}) for P2P sync resilience",
                                     ("n", seeded)("first", seed_start)("last", head_block_num() - 1));
                            }

                        } else {
                            // DLT mode: block_log is empty but chainbase has state (loaded from snapshot).
                            set_dlt_mode(true);
                            ilog("DLT mode: block_log empty, seeding fork_db from DLT log for head_block_num=${h}",
                                 ("h", head_block_num()));

                            // Seed fork_db bottom-up from the oldest available DLT block
                            // within a seeding window so that all blocks from oldest to
                            // head have correct prev-chain linkage.  This allows
                            // fetch_branch_from to walk both branches during a fork switch.
                            //
                            // Single-block (head-only) seeding leaves 79740483..485 out of
                            // fork_db.  When a competing fork arrives starting at 79740483,
                            // fetch_branch_from crashes walking the slave branch past the
                            // null prev on the start_block root.
                            //
                            // The snapshot block itself (e.g. 79740482) is typically absent
                            // from the DLT log; it is handled at runtime via insert_as_base()
                            // in _push_block's ALREADY_KNOWN path when the peer re-sends it.
                            if (head_block_num() > 0) {
                                const uint32_t FORK_DB_SEED_DEPTH = 100;
                                uint32_t h = head_block_num();
                                uint32_t seed_start = h > FORK_DB_SEED_DEPTH
                                    ? h - FORK_DB_SEED_DEPTH + 1 : 1;

                                // Find the oldest DLT block in the seeding window.
                                uint32_t actual_start = 0;
                                for (uint32_t n = seed_start; n <= h; ++n) {
                                    if (_dlt_block_log.read_block_by_num(n).valid()) {
                                        actual_start = n;
                                        break;
                                    }
                                }

                                if (actual_start > 0) {
                                    auto root_blk = _dlt_block_log.read_block_by_num(actual_start);
                                    if (root_blk.valid()) {
                                        _fork_db.start_block(*root_blk);
                                        uint32_t seeded = 1;
                                        for (uint32_t n = actual_start + 1; n <= h; ++n) {
                                            auto blk = _dlt_block_log.read_block_by_num(n);
                                            if (!blk.valid()) break;
                                            try {
                                                _fork_db.push_block(*blk);
                                                ++seeded;
                                            } catch (const fc::exception& e) {
                                                wlog("DLT mode: fork_db seeding stopped at ${n}: ${r}",
                                                     ("n", n)("r", e.what()));
                                                break;
                                            }
                                        }
                                        // Verify fork_db head matches database head.
                                        if (!_fork_db.head() ||
                                            _fork_db.head()->id != head_block_id()) {
                                            wlog("DLT mode: fork_db head mismatch after seeding "
                                                 "(expected=${exp} got=${got}), resetting",
                                                 ("exp", head_block_id())
                                                 ("got", _fork_db.head()
                                                     ? _fork_db.head()->id
                                                     : block_id_type()));
                                            _fork_db.reset();
                                        } else {
                                            ilog("DLT mode: fork_db seeded bottom-up "
                                                 "${n} blocks (${s}-${e})",
                                                 ("n", seeded)("s", actual_start)
                                                 ("e", actual_start + seeded - 1));
                                        }
                                    }
                                }

                                if (!_fork_db.head()) {
                                    ilog("DLT mode: fork_db empty after seeding "
                                         "(DLT log does not reach head #${n}); "
                                         "fork_db fills once first block is applied",
                                         ("n", h));
                                }
                            }
                        }
                    }
                    end = fc::time_point::now();
                    wlog("Done opening block log, elapsed time ${t} sec", ("t", double((end - start).count()) / 1000000.0));
                }

                ilog("Block log open complete, calling init_hardforks()");
                with_strong_read_lock([&]() {
                    init_hardforks(); // Writes to local state, but reads from db
                });
                ilog("init_hardforks() completed");

                // === HARDFORK 12: EMERGENCY SCHEDULE RECOVERY ===
                ilog("Checking validator schedule integrity at head_block_num=${h}", ("h", head_block_num()));
                // If the node shut down (or crashed) during emergency mode while
                // update_validator_schedule() had zeroed the schedule but before the
                // hybrid override could fill it with committee, the schedule may
                // contain empty (null) validator names.  Since commit(LIB) may have
                // already made these changes permanent, the normal undo rollback
                // cannot fix this.  Detect and repair it here on startup.
                if (head_block_num() > 0) {
                    const dynamic_global_property_object &startup_dgp = get_dynamic_global_properties();
                    const validator_schedule_object &startup_wso = get_validator_schedule_object();

                    bool schedule_broken = false;
                    for (int i = 0; i < startup_wso.num_scheduled_validators; i += CHAIN_BLOCK_VALIDATOR_REPEAT) {
                        if (startup_wso.current_shuffled_validators[i] == account_name_type()) {
                            schedule_broken = true;
                            break;
                        }
                    }

                    if (schedule_broken) {
                        wlog("EMERGENCY SCHEDULE RECOVERY: detected empty validator slots "
                             "in schedule at startup (head=${h}, emergency=${e}). "
                             "Filling all slots with committee validator.",
                             ("h", head_block_num())("e", startup_dgp.emergency_consensus_active));

                        with_strong_write_lock([&]() {
                            // Ensure emergency mode is active
                            if (!startup_dgp.emergency_consensus_active) {
                                modify(startup_dgp, [&](dynamic_global_property_object &_dgp) {
                                    _dgp.emergency_consensus_active = true;
                                    _dgp.emergency_consensus_start_block = head_block_num();
                                    // The schedule here is BROKEN (that is why we are in this
                                    // branch), so there is no size to measure on entry: reset to
                                    // "not measured" so the exit threshold falls back to the
                                    // legacy full-schedule quorum. A stale value from an earlier
                                    // episode would otherwise decide this episode's exit, and the
                                    // repair is about keeping the chain alive, not about changing
                                    // when it leaves emergency.
                                    _dgp.emergency_schedule_size_on_entry = 0;
                                });
                                _fork_db.set_emergency_mode(true);
                                wlog("EMERGENCY SCHEDULE RECOVERY: re-activated emergency consensus mode");
                            }

                            // Fill all schedule slots with committee
                            modify(startup_wso, [&](validator_schedule_object &_wso) {
                                for (int i = 0; i < CHAIN_MAX_VALIDATORS * CHAIN_BLOCK_VALIDATOR_REPEAT; i++) {
                                    _wso.current_shuffled_validators[i] = CHAIN_EMERGENCY_VALIDATOR_ACCOUNT;
                                }
                                _wso.num_scheduled_validators = CHAIN_MAX_VALIDATORS * CHAIN_BLOCK_VALIDATOR_REPEAT;
                                _wso.next_shuffle_block_num = head_block_num() + _wso.num_scheduled_validators;
                            });

                            wlog("EMERGENCY SCHEDULE RECOVERY: schedule repaired, all ${n} slots set to committee",
                                 ("n", CHAIN_MAX_VALIDATORS));
                        });
                    } else if (startup_dgp.emergency_consensus_active) {
                        // Schedule is valid but emergency mode is active — restore fork_db flag
                        _fork_db.set_emergency_mode(true);
                        ilog("Emergency consensus mode is active at startup (head=${h})",
                             ("h", head_block_num()));
                    }
                }

                // Last step of the open: the schedule and the head are final, so replayed votes
                // are judged against the same window a live vote would be. p2p starts after this
                // plugin, so nothing can slip in between.
                open_timeout_vote_journal(data_dir, /*replay_votes=*/true);
            }
            FC_CAPTURE_LOG_AND_RETHROW((data_dir)(shared_mem_dir)(shared_file_size))
        }

        void database::open_from_snapshot(
            const fc::path &data_dir,
            const fc::path &shared_mem_dir,
            uint64_t initial_supply,
            uint64_t shared_file_size,
            uint32_t chainbase_flags
        ) {
            try {
                auto start = fc::time_point::now();
                wlog("Opening database for snapshot import. Please wait...");

                _dlt_mode = true;  // Set before init_genesis so all subsequent code sees DLT mode
                // The wipe below unmaps the segment this object may still be pointing at,
                // and this path can run while P2P is live (snapshot hot-reload). Until the
                // new segment and its indexes exist, readers must be told "no state".
                _state_open = false;

                // Clean up undo_all crash marker if present from a previous failed startup.
                // chainbase::database::wipe() only removes shared_memory.bin, not other files
                // in the directory, so we must do this explicitly.
                auto undo_marker = shared_mem_dir / "undo_all_in_progress";
                if (boost::filesystem::exists(undo_marker)) {
                    wlog("Removing stale undo_all crash marker before snapshot import");
                    boost::filesystem::remove(undo_marker);
                }

                // Always wipe shared memory before snapshot import to ensure clean state.
                // This prevents conflicts if:
                //  - A previous snapshot import attempt failed mid-way
                //  - The node previously ran in normal mode and has existing state
                wlog("Wiping shared memory for clean snapshot import...");
                chainbase::database::wipe(shared_mem_dir);
                
                // chainbase::database::wipe() removes shared_memory.bin but not other files in the directory, so we must do this explicitly to ensure all state is cleared.
                // Note: we must call chainbase::database::close() after wipe() to fully reset internal state (e.g., _shared_file_size) before calling open() again.
                // If we don't call close() here, the subsequent open() call will detect that shared_memory.bin already exists (because wipe() only removes the file but not the directory) and will throw an exception instead of creating a new shared memory file.
                // This is a bit inelegant, but it works and avoids the complexity of adding a "force wipe" option to chainbase::database::wipe() that would allow it to remove the entire directory (which could be dangerous if used incorrectly).
                 
                // On Windows (MinGW), _index_map and _index_list are not automatically reset
                // between wipe() and open() calls on the same object. close() clears them explicitly.
                chainbase::database::close(); // Ensure internal state is fully reset after wipe

                init_schema();
                chainbase::database::open(shared_mem_dir, chainbase_flags, shared_file_size);

                initialize_indexes();
                initialize_evaluators();

                if (chainbase_flags & chainbase::database::read_write) {
                    with_strong_write_lock([&]() {
                        init_genesis(initial_supply);
                    });

                    // The chain state was just wiped, so votes cached for the chain that used to
                    // live here no longer describe anything: reset the journal instead of
                    // replaying it. Only the file is opened, for votes this run will collect.
                    open_timeout_vote_journal(data_dir, /*replay_votes=*/false);
                }
                // Indexes exist and the genesis DGP exists: queries are safe again.
                // Set here rather than right after chainbase::open() because this path
                // can race a live P2P periodic task (hot reload), and between the two
                // points get_dynamic_global_properties() has nothing to return.
                _state_open = true;

                // Open block_log (creates empty files if they don't exist).
                // In DLT mode we don't write to it, but it must be open so that
                // code referencing _block_log doesn't crash on an unopened object.
                _block_log.open(data_dir / "block_log");
                _dlt_block_log.open(data_dir / "dlt_block_log");

                auto end = fc::time_point::now();
                wlog("Database opened for snapshot import (DLT mode), elapsed time ${t} sec",
                    ("t", double((end - start).count()) / 1000000.0));
            }
            FC_CAPTURE_LOG_AND_RETHROW((data_dir)(shared_mem_dir)(shared_file_size))
        }

        void database::initialize_hardforks() {
            init_hardforks();
        }

        void database::reindex(const fc::path &data_dir, const fc::path &shared_mem_dir, uint32_t from_block_num, uint64_t shared_file_size) {
            try {
                signal_guard sg;
                _fork_db.reset();    // override effect of _fork_db.start_block() call in open()

                auto start = fc::time_point::now();
                CHAIN_ASSERT(_block_log.head(), block_log_exception, "No blocks in block log. Cannot reindex an empty chain.");

                ilog("Replaying blocks...");

                // Full replay holds the write lock for the whole run; mark it so
                // the deadlock watchdog does not mistake it for a wedged writer.
                expected_long_write_guard long_write_guard(*this);

                uint64_t skip_flags =
                        skip_block_size_check |
                        skip_validator_signature |
                        skip_transaction_signatures |
                        skip_transaction_dupe_check |
                        skip_tapos_check |
                        skip_merkle_check |
                        skip_validator_schedule_check |
                        skip_authority_check |
                        skip_validate_operations | /// no need to validate operations
                        skip_block_log;

                with_strong_write_lock([&]() {
                    auto cur_block_num = from_block_num;
                    auto last_block_num = _block_log.head()->block_num();
                    auto last_block_pos = _block_log.get_block_pos(last_block_num);
                    int last_reindex_percent = 0;

                    set_reserved_memory(1024*1024*1024); // protect from memory fragmentations ...
                    while (cur_block_num < last_block_num) {
                        if (signal_guard::get_is_interrupted()) {
                            return;
                        }

                        auto end = fc::time_point::now();
                        auto cur_block_pos = _block_log.get_block_pos(cur_block_num);
                        auto cur_block = *_block_log.read_block_by_num(cur_block_num);

                        auto reindex_percent = cur_block_pos * 100 / last_block_pos;
                        if (reindex_percent - last_reindex_percent >= 1) {
                            std::cerr
                                << "   " << reindex_percent << "%   "
                                << cur_block_num << " of " << last_block_num
                                << "   ("  << (free_memory() / (1024 * 1024)) << "M free"
                                << ", elapsed " << double((end - start).count()) / 1000000.0 << " sec)\n";

                            last_reindex_percent = reindex_percent;
                        }

                        apply_block(cur_block, skip_flags);

                        if (cur_block_num % 1000 == 0) {
                            set_revision(head_block_num());
                        }

                        check_free_memory(true, cur_block_num, true);
                        cur_block_num++;
                    }

                    auto cur_block = *_block_log.read_block_by_num(cur_block_num);
                    apply_block(cur_block, skip_flags);
                    set_reserved_memory(0);
                    set_revision(head_block_num());
                });

                // The state was rebuilt from the block log while the journal was left open but not
                // replayed (see open_timeout_vote_journal). The chain is the same one and the head
                // exists now, so the cached votes can be judged exactly as on a normal start.
                resume_timeout_vote_journal(data_dir);

                if (signal_guard::get_is_interrupted()) {
                    sg.restore();

                    appbase::app().quit();
                }

                if (_block_log.head()->block_num()) {
                    _fork_db.start_block(*_block_log.head());
                }
                auto end = fc::time_point::now();
                ilog("Done reindexing, elapsed time: ${t} sec", ("t",
                        double((end - start).count()) / 1000000.0));
            }
            FC_CAPTURE_AND_RETHROW((data_dir)(shared_mem_dir))

        }

        void database::reindex_from_dlt(uint32_t from_block_num) {
            try {
                // Ensure DLT mode is set (defensive: may already be true from open_from_snapshot)
                _dlt_mode = true;

                signal_guard sg;
                _fork_db.reset();

                auto start = fc::time_point::now();

                auto dlt_head = _dlt_block_log.head();
                CHAIN_ASSERT(dlt_head, block_log_exception,
                    "No blocks in dlt_block_log. Cannot reindex from empty DLT log.");

                uint32_t dlt_start = _dlt_block_log.start_block_num();
                uint32_t dlt_last = dlt_head->block_num();

                if (from_block_num < dlt_start) {
                    wlog("DLT replay: requested from_block ${from} is before dlt_block_log start ${start}, adjusting",
                         ("from", from_block_num)("start", dlt_start));
                    from_block_num = dlt_start;

                    // Verify the first DLT block actually chains from our current head.
                    // If there is a gap (snapshot head < dlt_start - 1), the first DLT
                    // block's "previous" hash won't match head_block_id() and apply_block
                    // would throw.  Detect this early and bail out gracefully.
                    auto first_block = _dlt_block_log.read_block_by_num(dlt_start);
                    if (first_block && first_block->previous != head_block_id()) {
                        wlog("DLT replay: first available block ${n} does not link to current head "
                             "(head_id=${hid}, block.previous=${prev}). "
                             "Gap of ${gap} blocks cannot be filled from dlt_block_log, skipping replay.",
                             ("n", dlt_start)
                             ("hid", head_block_id())
                             ("prev", first_block->previous)
                             ("gap", dlt_start - head_block_num() - 1));
                        return;
                    }
                }

                if (from_block_num > dlt_last) {
                    ilog("DLT replay: no blocks to replay (from_block ${from} > dlt_head ${head})",
                         ("from", from_block_num)("head", dlt_last));
                    return;
                }

                ilog("Replaying blocks from dlt_block_log (${from}..${to}, ${count} blocks)...",
                     ("from", from_block_num)("to", dlt_last)("count", dlt_last - from_block_num + 1));

                // Replaying many blocks legitimately holds the write lock for a
                // long time; tell the deadlock watchdog not to mistake it for a
                // wedged writer.
                expected_long_write_guard long_write_guard(*this);

                uint64_t skip_flags =
                        skip_block_size_check |
                        skip_validator_signature |
                        skip_transaction_signatures |
                        skip_transaction_dupe_check |
                        skip_tapos_check |
                        skip_merkle_check |
                        skip_validator_schedule_check |
                        skip_authority_check |
                        skip_validate_operations |
                        skip_block_log;

                with_strong_write_lock([&]() {
                    uint32_t cur_block_num = from_block_num;
                    uint32_t total_blocks = dlt_last - from_block_num + 1;
                    uint32_t blocks_applied = 0;
                    int last_pct = -1;

                    set_reserved_memory(1024*1024*1024);

                    while (cur_block_num <= dlt_last) {
                        if (signal_guard::get_is_interrupted()) {
                            return;
                        }

                        auto block_opt = _dlt_block_log.read_block_by_num(cur_block_num);
                        if (!block_opt) {
                            elog("DLT replay: block ${n} not found in dlt_block_log, stopping", ("n", cur_block_num));
                            break;
                        }

                        apply_block(*block_opt, skip_flags);
                        blocks_applied++;

                        int pct = (total_blocks > 0) ? (blocks_applied * 100 / total_blocks) : 100;
                        if (pct != last_pct && pct % 10 == 0) {
                            auto elapsed = double((fc::time_point::now() - start).count()) / 1000000.0;
                            std::cerr
                                << "   " << pct << "%   "
                                << blocks_applied << " of " << total_blocks
                                << "   (block " << cur_block_num
                                << ", " << (free_memory() / (1024 * 1024)) << "M free"
                                << ", elapsed " << elapsed << " sec)\n";
                            last_pct = pct;
                        }

                        if (cur_block_num % 1000 == 0) {
                            set_revision(head_block_num());
                        }

                        check_free_memory(true, cur_block_num, true);
                        cur_block_num++;
                    }

                    set_reserved_memory(0);
                    set_revision(head_block_num());
                });

                if (signal_guard::get_is_interrupted()) {
                    sg.restore();
                    appbase::app().quit();
                }

                // Seed fork_db with the head block so P2P can link incoming blocks
                auto final_head = _dlt_block_log.head();
                if (final_head) {
                    _fork_db.start_block(*final_head);
                }

                auto end = fc::time_point::now();
                ilog("Done replaying from dlt_block_log, head_block=${h}, elapsed time: ${t} sec",
                     ("h", head_block_num())("t", double((end - start).count()) / 1000000.0));
            }
            FC_CAPTURE_AND_RETHROW((from_block_num))
        }

        void database::set_min_free_shared_memory_size(size_t value) {
            _min_free_shared_memory_size = value;
        }

        void database::set_inc_shared_memory_size(size_t value) {
            _inc_shared_memory_size = value;
        }

        void database::set_block_num_check_free_size(uint32_t value) {
            _block_num_check_free_memory = value;
        }

        void database::set_skip_virtual_ops() {
            _skip_virtual_ops = true;
        }

        bool database::_resize(uint32_t current_block_num, bool immediate) {
            if (_inc_shared_memory_size == 0) {
                elog("Auto-scaling of shared file size is not configured!. Do it immediately!");
                return false;
            }

            uint64_t max_mem = max_memory();
            uint64_t free_mem_before = free_memory();
            uint64_t used_mem_before = max_mem - free_mem_before;
            size_t new_max = max_mem + _inc_shared_memory_size;

            if (!immediate) {
                // Deferred mode: just set the flag. The actual resize will be
                // performed by apply_pending_resize() using the resize barrier,
                // which pauses all operations (including lockless reads).
                ilog(
                    "\033[33mShared memory resize deferred on block ${block}: actual data ${used_before}M / current ${max_before}M -> will grow to ${mem}M\033[0m",
                    ("block", current_block_num)("mem", new_max / (1024 * 1024))
                    ("used_before", used_mem_before / (1024 * 1024))("max_before", max_mem / (1024 * 1024)));
                _pending_resize = true;
                _pending_resize_target = new_max;
                return true;
            }

            // Immediate mode: used during reindex when we already hold an
            // exclusive write lock and no API threads are running.
            // NOTE: This path intentionally does NOT use begin_resize_barrier()
            // because during reindex there are no concurrent readers or lockless
            // operations. Using the barrier here would deadlock since the caller
            // already holds a write lock (which itself holds an operation guard).
            ilog(
                "\033[33mShared memory growing on block ${block}: actual data ${used_before}M / current ${max_before}M -> new ${mem}M\033[0m",
                ("block", current_block_num)("mem", new_max / (1024 * 1024))
                ("used_before", used_mem_before / (1024 * 1024))("max_before", max_mem / (1024 * 1024)));
            dlog("Shared memory resize: flushing segment and remapping ${cur}M -> ${new}M",
                 ("cur", max_mem / (1024 * 1024))("new", new_max / (1024 * 1024)));
            resize(new_max);
            dlog("Shared memory resize: remap complete, validating segment");

            // Post-resize validation: verify key objects survived the remap.
            // A silent grow failure (file unchanged but open succeeds with
            // old size) or corrupted segment metadata would cause later
            // operations to fail in confusing ways.  Catch it early here.
            if (max_memory() < new_max) {
                elog("CRITICAL: shared memory resize did not increase capacity! "
                     "expected=${exp} actual=${act}. File may be corrupted.",
                     ("exp", new_max)("act", max_memory()));
                FC_THROW_EXCEPTION(shared_memory_corruption_exception,
                    "Resize failed: capacity ${act} < expected ${exp}",
                    ("act", max_memory())("exp", new_max));
            }
            if (!find<dynamic_global_property_object>()) {
                elog("CRITICAL: dynamic_global_property_object MISSING after resize. "
                     "Shared memory is corrupted.");
                FC_THROW_EXCEPTION(shared_memory_corruption_exception,
                    "dynamic_global_property_object missing after resize");
            }

            uint64_t free_mem = free_memory();
            uint64_t reserved_mem = reserved_memory();
            uint64_t used_mem_after = new_max - free_mem;

            if (free_mem > reserved_mem) {
                free_mem -= reserved_mem;
            }

            uint32_t free_mb = uint32_t(free_mem / (1024 * 1024));
            ilog("\033[33mShared memory grow complete: actual data ${used_after}M / new ${max_after}M (free ${free}M)\033[0m",
                 ("used_after", used_mem_after / (1024 * 1024))("max_after", new_max / (1024 * 1024))("free", free_mb));
            _last_free_gb_printed = free_mb / 1024;
            return true;
        }

        void database::apply_pending_resize() {
            if (!_pending_resize) {
                return;
            }

            // Serialize concurrent resize attempts: the P2P thread (push_block)
            // and the validator thread (generate_block) both call this before
            // acquiring their respective write locks.  Without this mutex both
            // can see _pending_resize==true simultaneously, both pass
            // begin_resize_barrier(), and both call resize() concurrently —
            // corrupting the chainbase segment (double-resize race).
            std::unique_lock<std::mutex> resize_entry_guard(_apply_resize_mutex);
            if (!_pending_resize) {
                return; // another thread completed the resize while we waited
            }

            // Use the resize barrier to pause ALL database operations.
            // This is stronger than with_strong_write_lock: it also blocks
            // lockless reads (e.g. get_slot_at_time, get_scheduled_validator,
            // find_account in _generate_block and validator plugin) that do not
            // acquire any chainbase lock.  After begin_resize_barrier()
            // returns, no thread holds any reference into shared memory.
            ilog("Resize barrier: pausing all database operations...");
            begin_resize_barrier();

            try {
                size_t target = _pending_resize_target;
                _pending_resize = false;
                _pending_resize_target = 0;

                uint64_t max_mem_before = max_memory();
                uint64_t free_mem_before = free_memory();
                uint64_t used_mem_before = max_mem_before - free_mem_before;

                ilog("\033[33mApplying deferred shared memory resize: actual data ${used_before}M / current ${max_before}M -> new ${mem}M\033[0m",
                     ("used_before", used_mem_before / (1024 * 1024))("max_before", max_mem_before / (1024 * 1024))
                     ("mem", target / (1024 * 1024)));
                dlog("Shared memory resize: flushing segment and remapping ${cur}M -> ${new}M",
                     ("cur", max_mem_before / (1024 * 1024))("new", target / (1024 * 1024)));
                resize(target);
                dlog("Shared memory resize: remap complete, validating segment");

                // Post-resize validation: verify key objects survived the remap.
                if (max_memory() < target) {
                    elog("CRITICAL: deferred shared memory resize did not increase capacity! "
                         "expected=${exp} actual=${act}. File may be corrupted.",
                         ("exp", target)("act", max_memory()));
                    FC_THROW_EXCEPTION(shared_memory_corruption_exception,
                        "Deferred resize failed: capacity ${act} < expected ${exp}",
                        ("act", max_memory())("exp", target));
                }
                if (!find<dynamic_global_property_object>()) {
                    elog("CRITICAL: dynamic_global_property_object MISSING after deferred resize. "
                         "Shared memory is corrupted.");
                    FC_THROW_EXCEPTION(shared_memory_corruption_exception,
                        "dynamic_global_property_object missing after resize");
                }

                uint64_t free_mem = free_memory();
                uint64_t reserved_mem = reserved_memory();
                uint64_t used_mem_after = target - free_mem;
                if (free_mem > reserved_mem) {
                    free_mem -= reserved_mem;
                }
                uint32_t free_mb = uint32_t(free_mem / (1024 * 1024));
                ilog("\033[33mDeferred shared memory grow complete: actual data ${used_after}M / new ${max_after}M (free ${free}M)\033[0m",
                     ("used_after", used_mem_after / (1024 * 1024))("max_after", target / (1024 * 1024))("free", free_mb));
                _last_free_gb_printed = free_mb / 1024;
            } catch (...) {
                end_resize_barrier();
                ilog("Resize barrier: all database operations resumed (after resize failure).");
                throw;
            }

            end_resize_barrier();
            ilog("Resize barrier: all database operations resumed.");
        }

        void database::check_free_memory(bool skip_print, uint32_t current_block_num, bool immediate_resize) {
            if (0 != current_block_num % _block_num_check_free_memory) {
                return;
            }

            uint64_t reserved_mem = reserved_memory();
            uint64_t free_mem = free_memory();

            if (free_mem > reserved_mem) {
                free_mem -= reserved_mem;
            } else {
                set_reserved_memory(0);
            }

            if (_inc_shared_memory_size != 0 && _min_free_shared_memory_size != 0 &&
                free_mem < _min_free_shared_memory_size
            ) {
                _resize(current_block_num, immediate_resize);
            } else if (!skip_print && _inc_shared_memory_size == 0 && _min_free_shared_memory_size == 0) {
                uint32_t free_gb = uint32_t(free_mem / (1024 * 1024 * 1024));
                if ((free_gb < _last_free_gb_printed) || (free_gb > _last_free_gb_printed + 1)) {
                    ilog(
                        "Free memory is now ${n}G. Current block number: ${block}",
                        ("n", free_gb)("block", current_block_num));
                    _last_free_gb_printed = free_gb;
                }

                if (free_gb == 0) {
                    uint32_t free_mb = uint32_t(free_mem / (1024 * 1024));
                    if (free_mb <= 500 && current_block_num % 10 == 0) {
                        elog("Free memory is now ${n}M. Increase shared file size immediately!", ("n", free_mb));
                    }
                }
            }
        }

        void database::wipe(const fc::path &data_dir, const fc::path &shared_mem_dir, bool include_blocks) {
            close();
            chainbase::database::wipe(shared_mem_dir);
            // Remove undo_all crash marker if present (chainbase::wipe only removes shared_memory.bin)
            auto undo_marker = shared_mem_dir / "undo_all_in_progress";
            if (boost::filesystem::exists(undo_marker)) {
                boost::filesystem::remove(undo_marker);
            }
            // Remove resize crash marker if present
            auto resize_marker = shared_mem_dir / "resize_in_progress";
            if (boost::filesystem::exists(resize_marker)) {
                boost::filesystem::remove(resize_marker);
            }
            if (include_blocks) {
                fc::remove_all(data_dir / "block_log");
                fc::remove_all(data_dir / "block_log.index");
                fc::remove_all(data_dir / "dlt_block_log");
                fc::remove_all(data_dir / "dlt_block_log.index");
            }
        }

        int64_t database::push_block_lock_held_ms() const {
            const int64_t since = _push_block_lock_since_us.load(std::memory_order_acquire);
            if (since == 0) return 0;
            const int64_t held_us = fc::time_point::now().time_since_epoch().count() - since;
            return held_us > 0 ? held_us / 1000 : 0;
        }

        bool database::push_block_appears_stalled() const {
            // Progress-aware verdict maintained by the monitor thread (held long AND
            // no operation applied in that window). Use THIS, not raw hold time, to
            // drive any external restart — a heavy deterministic block holds the lock
            // long but keeps making progress, and is identical network-wide.
            return _push_block_stalled.load(std::memory_order_acquire);
        }

        void database::start_push_block_monitor() {
            bool expected = false;
            if (!_push_block_monitor_run.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
                return; // already running
            // Clear any stale verdict before the new monitor's first poll. Without
            // this, after a close()->open() recovery cycle push_block_appears_stalled()
            // could return a stale `true` for ~1s (the poll interval) until the loop
            // re-evaluates.
            _push_block_stalled.store(false, std::memory_order_release);
            _push_block_monitor = std::thread([this]() { push_block_monitor_loop(); });
        }

        void database::stop_push_block_monitor() {
            if (_push_block_monitor_run.exchange(false, std::memory_order_acq_rel)) {
                if (_push_block_monitor.joinable())
                    _push_block_monitor.join();
            }
            // A stopped monitor reports not-stalled: clear the verdict so a reader
            // between stop and the next lazy start never sees a stale `true`.
            _push_block_stalled.store(false, std::memory_order_release);
        }

        void database::push_block_monitor_loop() {
            // Observability backstop for the global chainbase write lock. Runs on its
            // own thread so it stays responsive while the main thread is wedged. When a
            // single push_block() has held the write lock past PUSH_BLOCK_STALL_WARN_SEC
            // with no operation applied in that window, it emits a loud, throttled
            // diagnostic (stderr, so the monitor itself can never block on node locks).
            // LOG-ONLY: it never calls std::_Exit and never mutates state — a false
            // positive can only produce an extra log line. Auto-restart, if wanted, is
            // an external decision driven by push_block_appears_stalled() (the same
            // held-AND-frozen verdict this loop publishes), never raw hold time.
            // NB: a future hardfork block whose migration runs long in pure C++
            // without calling apply_operation could trip the WARNING (and the stalled
            // verdict) on every node at that height. It is log-only, so the cost is
            // synchronized log noise, not a synchronized restart — provided external
            // consumers gate on a SUSTAINED stalled verdict rather than acting on the
            // first true reading.
            const int64_t warn_us  = (int64_t)PUSH_BLOCK_STALL_WARN_SEC  * 1000000;
            const int64_t relog_us = (int64_t)PUSH_BLOCK_STALL_RELOG_SEC * 1000000;
            uint64_t last_progress    = _apply_progress.load(std::memory_order_acquire);
            int64_t  last_progress_us = fc::time_point::now().time_since_epoch().count();
            bool     warned     = false;
            int64_t  last_log_us = 0;
            while (_push_block_monitor_run.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                if (!_push_block_monitor_run.load(std::memory_order_acquire)) break;
                const int64_t now_us = fc::time_point::now().time_since_epoch().count();
                const uint64_t cur = _apply_progress.load(std::memory_order_acquire);
                if (cur != last_progress) { last_progress = cur; last_progress_us = now_us; }
                const int64_t since = _push_block_lock_since_us.load(std::memory_order_acquire);
                if (since == 0) {
                    _push_block_stalled.store(false, std::memory_order_release);
                    if (warned) {
                        std::cerr << "[push_block-monitor] write lock released; the node has recovered from the stall."
                                  << std::endl;
                        warned = false;
                    }
                    continue;
                }
                const int64_t held_us   = now_us - since;
                const int64_t frozen_us = now_us - last_progress_us;
                if (held_us > warn_us && frozen_us > warn_us) {
                    // Held long AND no progress in that window: publish the wedged
                    // verdict for push_block_appears_stalled() and log (throttled).
                    _push_block_stalled.store(true, std::memory_order_release);
                    if (!warned || (now_us - last_log_us) > relog_us) {
                        const uint32_t num = _push_block_watch_num.load(std::memory_order_acquire);
                        std::cerr << "[push_block-monitor] WARNING: push_block() has held the chainbase write lock for "
                                  << (held_us / 1000000) << "s with no operation applied, processing block #" << num
                                  << ". The node is likely wedged under the write lock (reads and block production are "
                                     "blocked). This is a diagnostic only -- no automatic action is taken; restart the "
                                     "node if this persists." << std::endl;
                        warned = true;
                        last_log_us = now_us;
                    }
                } else {
                    // Holding the lock but still under threshold, or progress is
                    // recent (heavy-but-healthy block): not wedged.
                    _push_block_stalled.store(false, std::memory_order_release);
                }
            }
        }

        void database::close(bool rewind) {
            _state_open = false;
            stop_push_block_monitor();
            try {
                if (rewind) {
                    // Normal shutdown: persist a clean, consistent segment.
                    // Since pop_block() will move tx's in the popped blocks into
                    // pending, we have to clear_pending() after we're done popping
                    // to get a clean DB state (issue #336).
                    clear_pending();
                    chainbase::database::flush();
                } else {
                    // Corruption-recovery close (rewind == false): the shared-memory
                    // segment is known to be inconsistent.  Do NOT clear_pending() —
                    // it resets the pending undo session, whose destructor undo()s
                    // over the corrupted indices and throws "Could not modify object"
                    // from a noexcept destructor (this is the std::terminate seen on
                    // auto-recovery).  Abandon the pending session WITHOUT replaying
                    // its undo: session::push() drops the revert work and clears the
                    // index sessions without touching the segment.  Skip flush() too,
                    // so the corruption is not written back to disk.  The caller wipes
                    // and rebuilds the segment from a snapshot (open_from_snapshot())
                    // right after this returns.
                    if (_pending_tx_session.valid()) {
                        _pending_tx_session->push();
                        _pending_tx_session.reset();
                    }
                }

                chainbase::database::close();

                _block_log.close();
                _dlt_block_log.close();

                _fork_db.reset();
            }
            FC_CAPTURE_AND_RETHROW()
        }

        bool database::is_known_block(const block_id_type &id) const {
            try {
                // In non-DLT mode, the block_summary table (TAPOS buffer, last 65536 blocks)
                // provides a fast existence check — if the block ID matches, block data
                // is guaranteed to be in block_log.
                // In DLT mode, block_summary survives snapshot import but block data may
                // not be available (block_log empty, dlt_block_log may not cover the range).
                // Returning true here would lie to P2P peers who then fail to fetch the block
                // via get_item().
                //
                // However, in DLT mode we still need is_known_block() to return true for
                // blocks on our own chain so that P2P's has_item() works correctly during
                // sync negotiation. Without this, the sync mechanism can't skip blocks we
                // already have, and the synopsis exchange breaks.
                //
                // Solution: in DLT mode, check block_summary as a hint, then verify the
                // block is actually on our preferred chain (which means we have its state).
                // This is safe because blocks on our preferred chain are part of our state
                // even if we can't serve their full data to peers.
                if (!_dlt_mode) {
                    uint32_t block_num = protocol::block_header::num_from_id(id);
                    if (block_num > 0) {
                        block_summary_id_type bsid = block_num & 0xFFFF;
                        const auto* bs = find<block_summary_object, by_id>(bsid);
                        if (bs != nullptr && bs->block_id == id) {
                            return true;
                        }
                    }
                } else {
                    // DLT mode: use block_summary as a hint, then verify the block
                    // is on our preferred chain by checking if its block_num maps
                    // to this exact block_id.
                    uint32_t block_num = protocol::block_header::num_from_id(id);
                    if (block_num > 0 && block_num <= head_block_num()) {
                        block_summary_id_type bsid = block_num & 0xFFFF;
                        const auto* bs = find<block_summary_object, by_id>(bsid);
                        if (bs != nullptr && bs->block_id == id) {
                            // Verify it's on our preferred chain — block_summary could
                            // have stale entries from a fork
                            block_id_type chain_id = find_block_id_for_num(block_num);
                            if (chain_id == id) {
                                return true;
                            }
                        }
                    }
                }
                return fetch_block_by_id(id).valid();
            } FC_CAPTURE_AND_RETHROW()
        }

/**
 * Only return true *if* the transaction has not expired or been invalidated. If this
 * method is called with a VERY old transaction we will return false, they should
 * query things by blocks if they are that old.
 */
        bool database::is_known_transaction(const transaction_id_type &id) const {
            try {
                const auto &trx_idx = get_index<transaction_index>().indices().get<by_trx_id>();
                return trx_idx.find(id) != trx_idx.end();
            } FC_CAPTURE_AND_RETHROW()
        }

        block_id_type database::find_block_id_for_num(uint32_t block_num) const {
            try {
                if (block_num == 0) {
                    return block_id_type();
                }

                // Reversible blocks are *usually* in the TAPOS buffer. Since this
                // is the fastest check, we do it first.
                block_summary_id_type bsid = block_num & 0xFFFF;
                const block_summary_object *bs = find<block_summary_object, by_id>(bsid);
                if (bs != nullptr) {
                    if (protocol::block_header::num_from_id(bs->block_id) ==
                        block_num) {
                        return bs->block_id;
                    }
                }

                // Next we query the block log. Irreversible blocks are here.

                auto b = _block_log.read_block_by_num(block_num);
                if (b.valid()) {
                    return b->id();
                }

                // DLT rolling block_log fallback
                b = _dlt_block_log.read_block_by_num(block_num);
                if (b.valid()) {
                    return b->id();
                }

                // Finally we query the fork DB.
                shared_ptr<fork_item> fitem = _fork_db.fetch_block_on_main_branch_by_number(block_num);
                if (fitem) {
                    return fitem->id;
                }

                return block_id_type();
            }
            FC_CAPTURE_AND_RETHROW((block_num))
        }

        block_id_type database::get_block_id_for_num(uint32_t block_num) const {
            block_id_type bid = find_block_id_for_num(block_num);
            FC_ASSERT(bid != block_id_type());
            return bid;
        }

        uint32_t database::earliest_available_block_num() const {
            // In non-DLT mode, block_log contains all irreversible blocks from genesis.
            if (!_dlt_mode) {
                auto blog_head = _block_log.head();
                if (blog_head) {
                    return 1; // block_log always starts from block 1
                }
                // No block_log — check fork_db
                return head_block_num(); // only head in fork_db
            }

            // DLT mode: blocks come from dlt_block_log and fork_db.
            // After snapshot import, dlt_block_log may have only the head block.
            uint32_t earliest = head_block_num();

            // Check dlt_block_log range
            uint32_t dlt_start = _dlt_block_log.start_block_num();
            if (dlt_start > 0 && dlt_start < earliest) {
                earliest = dlt_start;
            }

            // fork_db blocks are typically at/above head, so they don't lower the floor.
            return earliest;
        }

        optional<signed_block> database::fetch_block_by_id(const block_id_type &id) const {
            try {
                auto b = _fork_db.fetch_block(id);
                if (b && b->anchor_only) {
                    // An anchor entry carries no block data (see
                    // fork_database::insert_anchor_block).  Treat it as "block
                    // data unavailable" so callers keep the distinction between
                    // "no data" and "block exists", and so the block logs are
                    // still consulted below.
                    b.reset();
                }
                if (!b) {
                    auto tmp = _block_log.read_block_by_num(protocol::block_header::num_from_id(id));

                    if (tmp && tmp->id() == id) {
                        return tmp;
                    }

                    // DLT rolling block_log fallback
                    tmp = _dlt_block_log.read_block_by_num(protocol::block_header::num_from_id(id));
                    if (tmp && tmp->id() == id) {
                        return tmp;
                    }

                    tmp.reset();
                    return tmp;
                }

                return b->data;
            } FC_CAPTURE_AND_RETHROW()
        }

        optional<signed_block> database::fetch_applied_block_by_number(uint32_t block_num) const {
            if (block_num == 0 || block_num > head_block_num()) return {};
            // Recent applied blocks have their exact ID in the TAPOS ring. Do not
            // guess a reversible block from the DLT log or the fork DB ordering.
            if (block_num > get_dynamic_global_properties().last_irreversible_block_num) {
                const auto *summary = find<block_summary_object, by_id>(block_summary_id_type(block_num & 0xFFFF));
                if (!summary || protocol::block_header::num_from_id(summary->block_id) != block_num) return {};
                return fetch_block_by_id(summary->block_id);
            }
            // At or below LIB the durable logs represent irreversible history.
            optional<signed_block> block;
            if (_block_log.is_open()) block = _block_log.read_block_by_num(block_num);
            if (!block.valid() && _dlt_block_log.is_open()) block = _dlt_block_log.read_block_by_num(block_num);
            if (block.valid()) return block;
            // If logs lack this height, use only a known applied ID.
            const auto *summary = find<block_summary_object, by_id>(block_summary_id_type(block_num & 0xFFFF));
            if (!summary || protocol::block_header::num_from_id(summary->block_id) != block_num) return {};
            return fetch_block_by_id(summary->block_id);
        }

        optional<signed_block> database::fetch_block_by_number(uint32_t block_num) const {
            try {
                optional<signed_block> b;

                // fetch_block_by_number() skips anchor entries (they carry no
                // block data), so anything it returns is a real block.
                auto results = _fork_db.fetch_block_by_number(block_num);
                if (results.size() > 1) {
                    // Competing blocks at this height. fork_db's head may sit on a
                    // rival branch (a longer QC-less fork we refused to switch to),
                    // so walking from it can hand back the rival; callers reading
                    // head's QC extension or matching a peer's QC certificate need
                    // the applied chain's block, which the TAPOS buffer names.
                    const auto *bs = find<block_summary_object, by_id>(block_summary_id_type(block_num & 0xFFFF));
                    if (bs && protocol::block_header::num_from_id(bs->block_id) == block_num)
                        for (const auto &r : results)
                            if (r->id == bs->block_id) { b = r->data; break; }
                }
                if (!b.valid() && results.size() == 1) {
                    b = results[0]->data;
                } else if (!b.valid()) {
                    // fork_db by-number index returned 0 or >1 results.
                    // Walk the main branch from fork_db head — this
                    // handles the case where set_max_size() pruned the
                    // by-number index (e.g. when fork_db's _head
                    // advanced past database head via pushed-but-
                    // unapplied broadcast blocks) but the block is
                    // still reachable via the prev-pointer chain.
                    if (_fork_db.head()) {
                        auto fitem = _fork_db.walk_main_branch_to_num(block_num);
                        // The walk follows prev pointers and may land on the
                        // data-less anchor at the snapshot head (insert_anchor_block).
                        if (fitem && !fitem->anchor_only) {
                            b = fitem->data;
                        }
                    }
                    if (!b.valid()) {
                        b = _block_log.read_block_by_num(block_num);
                        // DLT rolling block_log fallback
                        if (!b.valid()) {
                            b = _dlt_block_log.read_block_by_num(block_num);
                        }
                    }
                }

                return b;
            } FC_LOG_AND_RETHROW()
        }

        optional<block_header> database::fetch_block_header_by_number(uint32_t block_num) const {
            try {
                /* Same source order as fetch_block_by_number(): fork_db first (recent blocks
                   that may not be in the block log yet, including a rival branch that the
                   block_summary disambiguates), and only then the block log. The difference
                   is the block_log step: it unpacks the header alone instead of the whole
                   signed_block, because get_block_header() never looks at transactions and
                   unpacking them is what costs the node ~129 KB per unique block. */
                optional<block_header> h;

                auto results = _fork_db.fetch_block_by_number(block_num);
                if (results.size() > 1) {
                    const auto *bs = find<block_summary_object, by_id>(block_summary_id_type(block_num & 0xFFFF));
                    if (bs && protocol::block_header::num_from_id(bs->block_id) == block_num)
                        for (const auto &r : results)
                            if (r->id == bs->block_id) { h = static_cast<const block_header&>(r->data); break; }
                }
                if (!h.valid() && results.size() == 1) {
                    h = static_cast<const block_header&>(results[0]->data);
                } else if (!h.valid()) {
                    if (_fork_db.head()) {
                        auto fitem = _fork_db.walk_main_branch_to_num(block_num);
                        if (fitem && !fitem->anchor_only) {
                            h = static_cast<const block_header&>(fitem->data);
                        }
                    }
                    if (!h.valid()) {
                        h = _block_log.read_block_header_by_num(block_num);
                        // DLT rolling block_log fallback keeps the full-block path: the DLT log
                        // has no header-only read and is bounded to _dlt_block_log_max_blocks.
                        if (!h.valid()) {
                            auto full = _dlt_block_log.read_block_by_num(block_num);
                            if (full.valid()) h = static_cast<const block_header&>(*full);
                        }
                    }
                }

                return h;
            } FC_LOG_AND_RETHROW()
        }

        const signed_transaction database::get_recent_transaction(const transaction_id_type &trx_id) const {
            try {
                auto &index = get_index<transaction_index>().indices().get<by_trx_id>();
                auto itr = index.find(trx_id);
                FC_ASSERT(itr != index.end());
                signed_transaction trx;
                fc::raw::unpack(itr->packed_trx, trx);
                return trx;;
            } FC_CAPTURE_AND_RETHROW()
        }

        std::vector<block_id_type> database::get_block_ids_on_fork(block_id_type head_of_fork) const {
            try {
                pair<fork_database::branch_type, fork_database::branch_type> branches = _fork_db.fetch_branch_from(head_block_id(), head_of_fork);
                if (!((branches.first.back()->previous_id() ==
                       branches.second.back()->previous_id()))) {
                    edump((head_of_fork)
                            (head_block_id())
                            (branches.first.size())
                            (branches.second.size()));
                    assert(branches.first.back()->previous_id() ==
                           branches.second.back()->previous_id());
                }
                std::vector<block_id_type> result;
                for (const item_ptr &fork_block : branches.second) {
                    result.emplace_back(fork_block->id);
                }
                result.emplace_back(branches.first.back()->previous_id());
                return result;
            } FC_CAPTURE_AND_RETHROW()
        }

        chain_id_type database::get_chain_id() const {
            return CHAIN_ID;
        }

        const validator_object &database::get_validator(const account_name_type &name) const {
            try {
                return get<validator_object, by_name>(name);
            } FC_CAPTURE_AND_RETHROW((name))
        }

        const validator_object *database::find_validator(const account_name_type &name) const {
            return find<validator_object, by_name>(name);
        }

        const account_object &database::get_account(const account_name_type &name) const {
            try {
                if (apply_depth > 0 && !find_account(name)) {
                    // Every caller on the apply path (signers, transfer receivers, escrow agents,
                    // award beneficiaries...) needs the account to exist. Under the write lock a
                    // by_name miss is either a truly absent name (reject the op as before) or a
                    // live object the by_name index lost. by_id is an independent index, so an
                    // object reachable only by id proves index damage: fail with the typed
                    // exception the chain/p2p/validator handlers turn into recovery, not with the
                    // bare "unknown key" that leaves the node stuck behind head (incident 14.10).
                    // The O(accounts) scan runs only on a miss, which already rejects the op.
                    const auto& by_id_idx = get_index<account_index>().indices().get<by_id>();
                    for (const auto& a : by_id_idx) {
                        if (a.name == name) {
                            elog("CRITICAL: Account ${a} is present in the id index but unreachable by name "
                                 "(head=${h} trx=${t} account_index_size=${n})! Shared memory index damage.",
                                 ("a", name)("h", head_block_num())("t", _current_trx_id)("n", by_id_idx.size()));
                            FC_THROW_EXCEPTION(shared_memory_corruption_exception,
                                      "CRITICAL: Account ${a} is present by id but missing from the by_name "
                                      "index! Shared memory corruption suspected.",
                                      ("a", name));
                        }
                    }
                }
                return get<account_object, by_name>(name);
            } FC_CAPTURE_AND_RETHROW((name))
        }

        const account_object *database::find_account(const account_name_type &name) const {
            return find<account_object, by_name>(name);
        }

        const content_object &database::get_content(const account_name_type &author, const shared_string &permlink) const {
            try {
                return get<content_object, by_permlink>(boost::make_tuple(author, permlink));
            } FC_CAPTURE_AND_RETHROW((author)(permlink))
        }

        const content_object *database::find_content(const account_name_type &author, const shared_string &permlink) const {
            return find<content_object, by_permlink>(boost::make_tuple(author, permlink));
        }

        const content_object &database::get_content(const account_name_type &author, const string &permlink) const {
            try {
                return get<content_object, by_permlink>(boost::make_tuple(author, permlink));
            } FC_CAPTURE_AND_RETHROW((author)(permlink))
        }

        const content_object *database::find_content(const account_name_type &author, const string &permlink) const {
            return find<content_object, by_permlink>(boost::make_tuple(author, permlink));
        }


        const content_type_object &database::get_content_type(const content_id_type &content) const {
            try {
                return get<content_type_object, by_content>(content);
            } FC_CAPTURE_AND_RETHROW((content))
        }

        const content_type_object *database::find_content_type(const content_id_type &content) const {
            return find<content_type_object, by_content>(content);
        }

        const escrow_object &database::get_escrow(const account_name_type &name, uint32_t escrow_id) const {
            try {
                return get<escrow_object, by_from_id>(boost::make_tuple(name, escrow_id));
            } FC_CAPTURE_AND_RETHROW((name)(escrow_id))
        }

        const escrow_object *database::find_escrow(const account_name_type &name, uint32_t escrow_id) const {
            return find<escrow_object, by_from_id>(boost::make_tuple(name, escrow_id));
        }

        const dynamic_global_property_object &database::get_dynamic_global_properties() const {
            try {
                return get<dynamic_global_property_object>();
            } FC_CAPTURE_AND_RETHROW()
        }

        const validator_schedule_object &database::get_validator_schedule_object() const {
            try {
                return get<validator_schedule_object>();
            } FC_CAPTURE_AND_RETHROW()
        }

        const hardfork_property_object &database::get_hardfork_property_object() const {
            try {
                return get<hardfork_property_object>();
            } FC_CAPTURE_AND_RETHROW()
        }

        const time_point_sec database::calculate_discussion_payout_time(const content_object &content) const {
            return content.cashout_time;
        }

        bool database::update_account_bandwidth(const account_object &a, uint32_t trx_size) {
            const auto &props = get_dynamic_global_properties();
            bool has_bandwidth = true;
            const validator_schedule_object &consensus = get_validator_schedule_object();

            if (props.total_vesting_shares.amount > 0) {
                share_type new_bandwidth;
                share_type trx_bandwidth = trx_size * CHAIN_BANDWIDTH_PRECISION;
                auto delta_time = (head_block_time() - a.last_bandwidth_update).to_seconds();
                if (delta_time > CHAIN_BANDWIDTH_AVERAGE_WINDOW_SECONDS) {
                    new_bandwidth = 0;
                } else {
                    new_bandwidth = (
                            ((CHAIN_BANDWIDTH_AVERAGE_WINDOW_SECONDS -
                              delta_time) *
                             fc::uint128_t(a.average_bandwidth.value))
                            /
                            CHAIN_BANDWIDTH_AVERAGE_WINDOW_SECONDS).to_uint64();
                }

                new_bandwidth += trx_bandwidth;
                modify(a, [&](account_object &acnt) {
                    acnt.average_bandwidth = new_bandwidth;
                    acnt.lifetime_bandwidth += trx_bandwidth;
                    acnt.last_bandwidth_update = head_block_time();
                });

                fc::uint128_t account_vshares(a.effective_vesting_shares().amount.value);
                fc::uint128_t total_vshares(props.total_vesting_shares.amount.value);
                fc::uint128_t account_average_bandwidth(a.average_bandwidth.value);
                fc::uint128_t max_virtual_bandwidth(props.max_virtual_bandwidth);

                if(account_vshares < consensus.median_props.bandwidth_reserve_below.amount.value){
                    account_vshares = total_vshares * consensus.median_props.bandwidth_reserve_percent / CHAIN_100_PERCENT / props.bandwidth_reserve_candidates;
                }
                else{
                    account_vshares = account_vshares * (CHAIN_100_PERCENT - consensus.median_props.bandwidth_reserve_percent) / CHAIN_100_PERCENT;
                }

                has_bandwidth = (account_vshares * max_virtual_bandwidth) > (account_average_bandwidth * total_vshares);

                if (is_producing())
                    FC_ASSERT(has_bandwidth, "Account exceeded maximum allowed bandwidth per vesting share.",
                        ("account_vshares", account_vshares)
                        ("account_average_bandwidth", account_average_bandwidth)
                        ("max_virtual_bandwidth", max_virtual_bandwidth)
                        ("total_vesting_shares", total_vshares));
            }

            return has_bandwidth;
        }

        uint32_t database::validator_participation_rate() const {
            const dynamic_global_property_object &dpo = get_dynamic_global_properties();
            return uint64_t(CHAIN_100_PERCENT) *
                   dpo.recent_slots_filled.popcount() / 128;
        }

        void database::add_checkpoints(const flat_map<uint32_t, block_id_type> &checkpts) {
            for (const auto &i : checkpts) {
                _checkpoints[i.first] = i.second;
            }
        }

        bool database::before_last_checkpoint() const {
            return (_checkpoints.size() > 0) &&
                   (_checkpoints.rbegin()->first >= head_block_num());
        }

        uint32_t database::validate_block(const signed_block& new_block, uint32_t skip) {
            uint32_t validate_block_steps =
                skip_merkle_check |
                skip_block_size_check;

            if ((skip & validate_block_steps) != validate_block_steps) {
                with_strong_read_lock([&](){
                    _validate_block(new_block, skip);
                });

                skip |= validate_block_steps;

                // it's tempting but very dangerous to check transaction signatures here
                //   because block can contain transactions with changing of authorizity
                //   and state can too contain changes of authorizity
            }

            return skip;
        }

        void database::_validate_block(const signed_block& new_block, uint32_t skip) {
            uint32_t new_block_num = new_block.block_num();

            if (!(skip & skip_merkle_check)) {
                auto merkle_root = new_block.calculate_merkle_root();

                try {
                    FC_ASSERT(
                        new_block.transaction_merkle_root == merkle_root,
                        "Merkle check failed",
                        ("next_block.transaction_merkle_root", new_block.transaction_merkle_root)
                        ("calc", merkle_root)
                        ("next_block", new_block)
                        ("id", new_block.id()));
                } catch (fc::assert_exception &e) {
                    const auto &merkle_map = get_shared_db_merkle();
                    auto itr = merkle_map.find(new_block_num);

                    if (itr == merkle_map.end() || itr->second != merkle_root) {
                        throw e;
                    }
                }
            }

            if (!(skip & skip_block_size_check)) {
                const auto &gprops = get_dynamic_global_properties();
                auto block_size = fc::raw::pack_size(new_block);
                FC_ASSERT(
                    block_size <= gprops.maximum_block_size,
                    "Block Size is too Big",
                    ("next_block_num", new_block_num)
                    ("block_size", block_size)
                    ("max", gprops.maximum_block_size));
            }
        }

       /**
        * Push block "may fail" in which case every partial change is unwound. After
        * push block is successful the block is appended to the chain database on disk.
        *
        * @return true if we switched forks as a result of this push.
        */
        bool database::push_block(const signed_block &new_block, uint32_t skip) {
            //fc::time_point begin_time = fc::time_point::now();
            start_push_block_monitor();

            // Apply any deferred resize BEFORE acquiring the main write lock.
            // apply_pending_resize() uses the resize barrier to pause ALL operations
            // (including lockless reads), ensuring no thread has any reference into
            // the shared memory segment during the remap.
            apply_pending_resize();

            // Defer applied_block notifications until after the write lock is
            // released.  Plugin callbacks (MongoDB, operation_history, etc.)
            // can take seconds — holding the write lock during that time
            // blocks P2P and RPC threads (p32.log: 13.8s lock hold).
            _defer_block_notifications = true;

            bool result = false;
            try {
                with_strong_write_lock([&]() {
                    // Mark write-lock hold start for the stall monitor (observability only).
                    _push_block_watch_num.store(new_block.block_num(), std::memory_order_release);
                    _push_block_lock_since_us.store(fc::time_point::now().time_since_epoch().count(), std::memory_order_release);
                    detail::without_pending_transactions(*this, skip, std::move(_pending_tx), [&]() {
                        try {
                            result = _push_block(new_block, skip);
                            check_free_memory(false, new_block.block_num());
                            CHAIN_TRY_NOTIFY(committed_chain_state);
                        } catch (const fc::exception &e) {
                            auto msg = std::string(e.what());
                            // TODO: there is no easy way to catch boost::interprocess::bad_alloc
                            if (msg.find("boost::interprocess::bad_alloc") == msg.npos) {
                                throw;  // preserve derived exception type (e.g. unlinkable_block_exception)
                            }
                            // Out of shared memory. Schedule a deferred resize.
                            // Throw a specific exception so the P2P layer can distinguish
                            // this transient condition from a permanently invalid block.
                            // apply_pending_resize() at the top of the next push_block() call
                            // will perform the resize safely before any database access, and
                            // the missed block will be re-received during normal sync.
                            wlog("Received bad_alloc exception. Scheduling deferred resize.");
                            set_reserved_memory(free_memory());
                            _resize(new_block.block_num()); // deferred (immediate=false by default)
                            FC_THROW_EXCEPTION(deferred_resize_exception,
                                "Shared memory exhausted on block ${block}, resize deferred. Retry next block.",
                                ("block", new_block.block_num()));
                        }
                    });
                });
                _push_block_lock_since_us.store(0, std::memory_order_release); // write lock released
            } catch (...) {
                // Exception during push_block: discard pending notifications
                // (they are for blocks that were rolled back by the undo stack).
                _push_block_lock_since_us.store(0, std::memory_order_release); // write lock released
                _defer_block_notifications = false;
                _pending_block_notifications.clear();
                throw;
            }

            // Write lock released — deliver deferred notifications now.
            // P2P and RPC threads can proceed concurrently while plugins
            // process the block at their own pace.
            _defer_block_notifications = false;
            flush_pending_block_notifications();

            // Write lock released — run the deferred DLT rolling truncation here, never inside
            // the lock (15 s rewrite under the lock cost a block slot on 29.12.2026).
            run_pending_dlt_block_log_truncation();

            //fc::time_point end_time = fc::time_point::now();
            //fc::microseconds dt = end_time - begin_time;
            //if( ( new_block.block_num() % 10000 ) == 0 )
            //   ilog( "push_block ${b} took ${t} microseconds", ("b", new_block.block_num())("t", dt.count()) );
            return result;
        }

        void database::_maybe_warn_multiple_production(uint32_t height) const {
            auto blocks = _fork_db.fetch_block_by_number(height);
            if (blocks.size() > 1) {
                vector<std::pair<account_name_type, fc::time_point_sec>> validator_time_pairs;
                vector<block_id_type> previous_ids;
                for (const auto &b : blocks) {
                    validator_time_pairs.push_back(std::make_pair(b->data.validator, b->data.timestamp));
                    previous_ids.push_back(b->data.previous);
                }

                // Determine if collisions share the same parent (same-slot double production)
                // or different parents (fork from different chain tips)
                bool same_parent = std::all_of(previous_ids.begin() + 1, previous_ids.end(),
                    [&](const block_id_type &id) { return id == previous_ids[0]; });

                // Compute timestamp delta between colliding blocks
                int64_t time_delta_sec = 0;
                if (blocks.size() >= 2) {
                    time_delta_sec = std::abs((blocks[0]->data.timestamp - blocks[1]->data.timestamp).to_seconds());
                }

                // Rate-limit the warning: only log once per block height to avoid log spam
                // during sustained fork conditions
                static uint32_t last_warned_height = 0;
                static fc::time_point_sec last_warned_time;
                auto now = fc::time_point::now();
                bool should_log = true;

                if (last_warned_height == height) {
                    // Same height: suppress if logged within last 5 seconds
                    if ((now - last_warned_time).to_seconds() < 5) {
                        should_log = false;
                    }
                }

                if (should_log) {
                    last_warned_height = height;
                    last_warned_time = now;

                    if (same_parent) {
                        wlog("Block num collision at block ${n}: ${cnt} blocks with SAME parent "
                             "(possible double-production), time_delta=${td}s, validators: ${w}",
                             ("n", height)("cnt", blocks.size())("td", time_delta_sec)("w", validator_time_pairs));
                    } else {
                        wlog("Block num collision at block ${n}: ${cnt} blocks with DIFFERENT parents "
                             "(fork from divergent chain tips), time_delta=${td}s, validators: ${w}",
                             ("n", height)("cnt", blocks.size())("td", time_delta_sec)("w", validator_time_pairs));
                    }

                    // Log previous block IDs for fork topology analysis
                    ilog("Collision parents at block ${n}: ${p}",
                         ("n", height)("p", previous_ids));
                }
            }
            return;
        }

        int database::compare_fork_branches(const block_id_type& branch_a_tip, const block_id_type& branch_b_tip) const {
            try {
                if (!_fork_db.is_known_block(branch_a_tip) || !_fork_db.is_known_block(branch_b_tip))
                    return 0;  // Cannot compare — one or both tips not in fork_db

                auto branches = _fork_db.fetch_branch_from(branch_a_tip, branch_b_tip);

                auto compute_branch_info = [&](const fork_database::branch_type& branch) -> std::pair<share_type, bool> {
                    flat_set<account_name_type> seen_validators;
                    share_type total_weight = 0;
                    bool has_emergency = false;
                    for (const auto& item : branch) {
                        const auto& wit_name = item->data.validator;
                        if (wit_name == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT) {
                            has_emergency = true;
                            continue;
                        }
                        if (seen_validators.insert(wit_name).second) {
                            try {
                                const auto& wit_obj = get_validator(wit_name);
                                total_weight += wit_obj.votes;
                            } catch (...) {}
                        }
                    }
                    return {total_weight, has_emergency};
                };

                auto branch_info_a = compute_branch_info(branches.first);
                auto weight_a = branch_info_a.first;
                auto emergency_a = branch_info_a.second;
                auto branch_info_b = compute_branch_info(branches.second);
                auto weight_b = branch_info_b.first;
                auto emergency_b = branch_info_b.second;

                // In emergency consensus mode, the emergency committee validator
                // represents the collective authority of the committee.  Since
                // the committee account has no vote weight, directly assign its
                // chain as the main fork: if one branch has emergency committee
                // blocks and the other doesn't, the emergency branch wins
                // unconditionally.  If both or neither have emergency blocks,
                // fall through to the normal vote-weight comparison.
                if (get_dynamic_global_properties().emergency_consensus_active) {
                    if (emergency_a && !emergency_b) return 1;   // branch_a has emergency → heavier
                    if (!emergency_a && emergency_b) return -1;  // branch_b has emergency → heavier
                }

                // Longer chain gets +10% bonus on its vote weight.
                // Each block produced is a consensus "vote" — validators on the longer
                // chain didn't defer and kept producing by consensus rules.
                // This reflects the stronger network support signal.
                auto a_num = block_header::num_from_id(branch_a_tip);
                auto b_num = block_header::num_from_id(branch_b_tip);
                if (a_num > b_num) {
                    weight_a = weight_a + weight_a / 10;  // +10%
                } else if (b_num > a_num) {
                    weight_b = weight_b + weight_b / 10;  // +10%
                }

                if (weight_a > weight_b) return 1;   // branch_a is heavier
                if (weight_b > weight_a) return -1;  // branch_b is heavier
                return 0;  // tied
            } catch (...) {
                return 0;  // Cannot compare
            }
        }

        bool database::_push_block(const signed_block &new_block, uint32_t skip) {
            try {
                if (!(skip & skip_fork_db)) {
                    // A retained nonpreferred fork can advance fork_db's head without
                    // applying a block, so the window last set during LIB update is
                    // stale. Refresh the same LIB-bounded window before admission,
                    // including parent seeding, or a valid canonical child can be
                    // rejected as too old before the linear-extension path runs.
                    const auto &dpo = get_dynamic_global_properties();
                    _fork_db.set_max_size(
                        std::max(dpo.head_block_number,
                                 _fork_db.head() ? _fork_db.head()->num : uint32_t(0)) -
                        dpo.last_irreversible_block_num + 1);
                }
                // Early rejection: if the block is at or before our head block number
                // and its ID matches the block on our preferred chain, it's already
                // applied. This prevents unnecessary fork_db push attempts that would
                // fail with unlinkable_block_exception (common after snapshot import
                // where fork_db only contains the head block).
                if (new_block.block_num() <= head_block_num()) {
                    block_id_type existing_id = find_block_id_for_num(new_block.block_num());
                    if (existing_id == new_block.id()) {
                        dlog(DB_LOG_DGRAY "Ignoring block ${n} that is already on our chain" DB_LOG_RESET, ("n", new_block.block_num()));
                        // Seed fork_db with this block as a competing-fork anchor.
                        // After DLT snapshot import the snapshot block is absent from
                        // the DLT block log, so fetch_block_by_id() cannot find it.
                        // When a peer later sends a competing fork starting at
                        // block_num+1, that block's parent (this block) is not in
                        // fork_db → dead-fork rejection.  Adding it here — while we
                        // have the full signed_block from the peer — fixes that.
                        // _repair_child_prev_links reconnects the start_block root
                        // so fetch_branch_from can walk the full slave chain.
                        // insert_as_base also fills an existing data-less anchor.
                        _fork_db.insert_as_base(new_block);
                        return false;
                    }
                    // Block is at or before head but on a different fork.
                    // If the block's parent is not in fork_db, check whether it
                    // is on the main chain.  When syncing from LIB, blocks near
                    // LIB may have parents on the main chain but absent from
                    // fork_db.  Seed fork_db with the parent in that case so the
                    // block can be processed normally.  If the parent is neither
                    // in fork_db nor on the main chain, this is a genuine dead
                    // fork — throw so the P2P layer can soft-ban the peer.
                    if (new_block.previous != block_id_type() &&
                        !_fork_db.is_known_block(new_block.previous)) {
                        // Parent not in fork_db — but it may still be on our
                        // main chain.  During sync from LIB, the starting blocks
                        // have parents that are on the main chain but absent from
                        // fork_db (which only tracks blocks near head).  If the
                        // parent exists on our chain, seed fork_db with it so the
                        // block can be processed normally (potential fork switch).
                        auto parent_block = fetch_block_by_id(new_block.previous);
                        if (parent_block) {
                            wlog("Block #${n} parent not in fork_db but on main chain — seeding fork_db with parent #${p}",
                                 ("n", new_block.block_num())("p", parent_block->block_num()));
                            try {
                                _fork_db.push_block(*parent_block);
                            } catch (const fc::assert_exception&) {
                                // Parent already in fork_db or duplicate — safe to
                                // continue.  Only catch assert_exception (covers
                                // duplicate insert and index conflicts).  Memory
                                // errors and corruption must propagate.
                            }
                            // Fall through to normal push logic below
                        } else {
                            wlog("Rejecting block ${n} from a different fork: parent not in fork_db and not on main chain (head=${h})",
                                 ("n", new_block.block_num())("h", head_block_num()));
                            FC_THROW_EXCEPTION(unlinkable_block_exception,
                                               "Block from a different fork whose parent is not in fork_db (block ${n}, head=${h})",
                                               ("n", new_block.block_num())("h", head_block_num()));
                        }
                    }
                    // Parent IS in fork_db — fall through to normal push logic
                    // which may trigger a fork switch (if the other fork has
                    // more weight).
                }

                // Early rejection for blocks far ahead of our head whose parent we
                // don't know.  When a node is far behind (e.g. after snapshot import
                // at block N while the network is at block N+1000), broadcast blocks
                // arrive that are way ahead.  If we push them into fork_db, they
                // throw unlinkable_block_exception which triggers P2P sync restart,
                // clearing the sync queue and preventing any forward progress.
                //
                // Instead, silently reject these blocks so the sync mechanism can
                // fetch blocks sequentially without being constantly interrupted.
                // The sync mechanism works on a separate path and is not affected
                // by returning false here.
                //
                // We always allow blocks whose previous == head_block_id() because:
                //   - We know our head block ID from database state even if fork_db
                //     is empty (DLT mode restart).
                //   - fork_db skips the link check when _head is null, so these
                //     blocks will be accepted and correctly become the new head.
                //   - This covers the critical sync case: the very first block after
                //     head must always be accepted for sync to make progress.
                //
                // We intentionally do NOT check _fork_db.is_known_block() here.
                // is_known_block() returns true for blocks in _unlinked_index,
                // which are NOT actually linked to the chain.  When a dead-fork
                // block D+1 is deferred to _unlinked_index, its child D+2 will
                // find its parent via is_known_block() → expect_unlinkable stays
                // false → the exception propagates uncaught → DEFERRED_RESIZE
                // cascade → crash.  By omitting the check, any block whose
                // parent differs from head_id AND is not the immediate successor
                // will have expect_unlinkable=true, safely deferring it.
                //
                // Track whether this block is expected to be unlinkable.
                // When true, fork_db.push_block() will throw unlinkable_block_exception
                // (expected) — we catch it below and return false instead of letting
                // it propagate to the P2P layer which would trigger a sync restart,
                // clearing any in-progress sync and preventing forward progress.
                bool expect_unlinkable = false;

                if (new_block.block_num() > head_block_num() &&
                    new_block.previous != block_id_type() &&
                    new_block.previous != head_block_id()) {
                    // Parent block does not directly extend our head.
                    // For blocks close to head (small gap), let them through to
                    // fork_db which stores them in _unlinked_index.  When the
                    // missing parent arrives, fork_db._push_next() will
                    // automatically link the whole chain.  This handles the
                    // common case of a single missed broadcast block.
                    //
                    // For blocks far from head (gap > 100), reject immediately
                    // to avoid memory bloat from dead-fork blocks.
                    uint32_t gap = new_block.block_num() - head_block_num();
                    if (gap > 100) {
                        dlog("Rejecting unlinkable block ${n} (parent unknown, head=${h}, gap=${g})",
                             ("n", new_block.block_num())("h", head_block_num())("g", gap));
                        return false;
                    }
                    // Not necessarily unlinkable: the parent may be a known fork_db block
                    // (a fork extension); only a truly unknown parent lands in _unlinked_index.
                    dlog(DB_LOG_DGRAY "Block ${n} does not extend head (head=${h}, gap=${g}); deferred to fork_db unlinked index if its parent is unknown" DB_LOG_RESET,
                         ("n", new_block.block_num())("h", head_block_num())("g", gap));
                    expect_unlinkable = true;
                }


                if (!(skip & skip_fork_db)) {
                    // Ensure fork_db contains the current database head block
                    // so the new block can link to it.  After snapshot import,
                    // stale sync recovery, or fork_db trimming, the head block
                    // may be absent from fork_db.  Without this seed, any block
                    // whose previous == head_block_id() would throw
                    // unlinkable_block_exception inside fork_db::_push_block()
                    // ("block does not link to known chain"), silently rejecting
                    // valid next-blocks and preventing head advancement.
                    // This also fixes validator nodes that generate their own
                    // blocks: generate_block() sets pending_block.previous =
                    // head_block_id(), and without the seed the self-generated
                    // block would fail to push into fork_db.
                    if (new_block.previous == head_block_id() &&
                        !_fork_db.is_known_block(head_block_id())) {
                        auto head_blk = fetch_block_by_id(head_block_id());
                        if (head_blk) {
                            wlog("Seeding fork_db with current database head #${h} "
                                 "(was missing, required for block linkage)",
                                 ("h", head_block_num()));
                            _fork_db.start_block(*head_blk);
                        } else {
                            // After snapshot import the head block is known from
                            // chain state but its full data is absent from the
                            // (empty) DLT block log.  Insert a minimal anchor
                            // so incoming blocks whose previous == head_block_id()
                            // can find their parent in fork_db.
                            wlog("Seeding fork_db with anchor for head #${h} "
                                 "(block data unavailable, DLT log empty)",
                                 ("h", head_block_num()));
                            _fork_db.insert_anchor_block(head_block_id(), head_block_num());
                        }
                    }

                    shared_ptr<fork_item> new_head;
                    try {
                        new_head = _fork_db.push_block(new_block);
                    } catch (const unlinkable_block_exception& e) {
                        if (expect_unlinkable) {
                            // Expected: the block has been stored in fork_db's
                            // _unlinked_index.  Return false silently so the P2P
                            // layer does NOT restart sync — the ongoing sync (or
                            // the next one) will deliver the missing parent, and
                            // fork_db._push_next() will link this block then.
                            //
                            // Previously the exception propagated up to the P2P
                            // layer which called start_synchronizing_with_peer(),
                            // resetting the sync queue and killing any in-progress
                            // fetch.  This caused a loop: broadcast block → exception
                            // → sync restart → synopsis exchange → peer says
                            // "up-to-date" → next broadcast block → repeat.
                            return false;
                        }
                        throw;
                    }
                    _maybe_warn_multiple_production(new_head->num);

                    // Signature admission controls certificate priority only. A legitimate
                    // competing branch can have a different key/schedule from current state;
                    // if cheap verification cannot establish its certificate, retain the
                    // historical longer-chain path and let full branch replay validate it.
                    const auto admitted_round = [&](const signed_block &b) -> uint32_t {
                        try { return verified_fork_cert_round(b); }
                        catch (const fc::exception &) { return 0; }
                    };

                    // An equal TC can certify the same parent for two different
                    // proposals.  Use the block id as a deterministic final key,
                    // but only for siblings whose nonzero certificate scores
                    // have both passed admission.  A QC of the head still wins.
                    bool equal_tc_tiebreak = false;
                    if (has_hardfork(CHAIN_HARDFORK_16) &&
                        !get_dynamic_global_properties().emergency_consensus_active &&
                        new_head && !new_head->anchor_only &&
                        new_head->id == head_block_id() &&
                        new_block.block_num() == new_head->num &&
                        new_block.block_num() > get_dynamic_global_properties().last_irreversible_block_num &&
                        new_block.previous == new_head->data.previous &&
                        new_block.id() < new_head->id) {
                        const auto tc_for_parent = [](const signed_block &b)
                            -> const protocol::block_header_extensions * {
                            bool parent_qc = false;
                            const protocol::block_header_extensions *tc = nullptr;
                            for (const auto &e : b.extensions)
                                if (e.which() == 3)
                                    parent_qc = e.get<protocol::block_qc_certificate>().block_id == b.previous;
                                else if (e.which() == 4 || e.which() == 6) tc = &e;
                            return parent_qc ? tc : nullptr;
                        };
                        const auto a = admitted_round(new_block);
                        const auto b = admitted_round(new_head->data);
                        const auto own = get_block_qc(new_head->num);
                        const auto *tc_a = tc_for_parent(new_block);
                        const auto *tc_b = tc_for_parent(new_head->data);
                        equal_tc_tiebreak = tc_a && tc_b &&
                            fc::raw::pack(*tc_a) == fc::raw::pack(*tc_b) &&
                            a != 0 && a == b && !(own && own->block_id == new_head->id);
                    }

                    // HF16: fork_db keeps the first block at a height as its head, so a
                    // same-height sibling never reached the certificate comparison below:
                    // a TC replacement of a QC-less head (Jolteon) was stored and never
                    // applied, every next producer built one more sibling and the chain
                    // stalled for good (21-validator stand, netem 300 ms: 5 blocks #194).
                    // Offer the pushed block as the candidate when it proves a later
                    // round; signatures and quorum are checked before changing the fork head.
                    // It may also sit LOWER than head: after a TC the proposal extends the
                    // highest certified block, below a late-QC head and its parent.
                    if (has_hardfork(CHAIN_HARDFORK_16) &&
                        !get_dynamic_global_properties().emergency_consensus_active &&
                        new_head && !new_head->anchor_only &&
                        new_head->id != new_block.id() &&
                        new_block.block_num() <= new_head->num &&   // equal, or below a late-QC head
                        new_block.block_num() > get_dynamic_global_properties().last_irreversible_block_num &&
                        (admitted_round(new_block) > admitted_round(new_head->data) || equal_tc_tiebreak) &&
                        ![&]() {
                            // A head certified by its own QC is not given up for a block that
                            // only carries a later certificate (05.11.2026 stall: TC siblings
                            // claiming QC r683 displaced a sibling holding QC r688).
                            const auto own = get_block_qc(new_head->num);
                            return own && own->block_id == new_head->id;
                        }()) {
                        auto pushed = _fork_db.fetch_block(new_block.id());
                        if (pushed && !pushed->invalid) {
                            _fork_db.set_head(pushed);
                            new_head = pushed;
                        }
                    }

                    // If the block we just pushed directly extends our database head,
                    // it is a simple linear extension regardless of what fork_db thinks
                    // is the longest chain. This handles the case where fork_db's _head
                    // points to a stale higher block from previous sync cycles (stale
                    // sync recovery does not reset fork_db), but the block we're pushing
                    // is the correct next block after our actual chain head.
                    if (new_block.previous == head_block_id()) {
                        // Fall through to apply_block below
                    } else if (new_head->anchor_only) {
                        // fork_db returned a data-less anchor as its head: the
                        // block we pushed sits at or below the snapshot head and
                        // did not become a chain tip.  An anchor is not a
                        // competing block, and reading data.* from it would
                        // compare garbage (data.block_num() reports 1), so skip
                        // the fork-switch logic entirely.  The block stays in
                        // fork_db and can still be linked later.
                        return false;
                    } else if (new_head->data.previous != head_block_id()) {
                        //If the newly pushed block is the same height as head, we get head back in new_head
                        //Only switch forks if new_head is actually higher than head
                        bool should_switch = false;
                        try {
                        // HF16: the branch whose tip carries the certificate of the
                        // later round wins, even at the same height. The certificate
                        // has passed signature/quorum admission before rollback. Full
                        // branch-dependent validation still runs during apply_block.
                        // Equal rounds fall through to the HF12 rule.
                        int cert_cmp = 0;
                        if (has_hardfork(CHAIN_HARDFORK_16) &&
                            !get_dynamic_global_properties().emergency_consensus_active) {
                            const auto head_blk = fetch_block_by_id(head_block_id());
                            if (head_blk) {
                                const uint32_t new_r = admitted_round(new_head->data);
                                const uint32_t head_r = block_cert_round(*head_blk);
                                // Compared even when the new tip carries nothing (new_r == 0): a
                                // certified head is never left for an uncertified branch on stake
                                // weight alone. An unstick block (#236) is QC-less by design; its
                                // branch competes only once it is certified. Both zero -> HF12.
                                cert_cmp = new_r > head_r ? 1 : (new_r < head_r ? -1 : 0);
                            }
                        }
                        if (equal_tc_tiebreak && new_head->id == new_block.id()) {
                            should_switch = true;
                        } else if (cert_cmp != 0) {
                            should_switch = cert_cmp > 0;
                        } else if (has_hardfork(CHAIN_HARDFORK_12)) {
                            // HF12: Vote-weighted chain comparison with +10% longer-chain bonus
                            if (new_head->data.block_num() >= head_block_num() &&
                                _fork_db.is_known_block(head_block_id())) {
                                int cmp = compare_fork_branches(new_head->data.id(), head_block_id());
                                if (cmp > 0) {
                                    should_switch = true;
                                } else if (cmp == 0) {
                                    // Tie: longer chain wins
                                    should_switch = (new_head->data.block_num() > head_block_num());
                                }
                                // else: old branch has more vote weight, don't switch
                            }
                        } else {
                            // Pre-HF12: simple longest-chain rule
                            should_switch = (new_head->data.block_num() > head_block_num());
                        }
                        } catch (const fc::exception& e) {
                            // compare_fork_branches -> fetch_branch_from can fail with
                            // an assertion when the fork_db prev-pointer chain is broken
                            // (e.g., a previous failed sync cycle removed a block that
                            // is still referenced by a child's weak_ptr).  Without
                            // recovery, fork_db._head stays at the stale high block and
                            // every subsequent sync block triggers the same assertion,
                            // creating an infinite restart loop.
                            //
                            // Recovery: reset fork_db to contain only the current
                            // database head block, clearing all orphaned / broken chains.
                            // Then throw unlinkable_block_exception so the P2P layer
                            // restarts sync cleanly.
                            wlog("Fork branch comparison failed (broken prev chain in fork_db): ${e}. "
                                 "Resetting fork_db to database head #${h}.",
                                 ("e", e.what())("h", head_block_num()));
                            auto head_blk = fetch_block_by_id(head_block_id());
                            _fork_db.reset();
                            if (head_blk) {
                                _fork_db.start_block(*head_blk);
                            } else {
                                _fork_db.insert_anchor_block(head_block_id(), head_block_num());
                            }
                            FC_THROW_EXCEPTION(unlinkable_block_exception,
                                "fork switch failed: broken prev chain in fork_db, reset to head #${h}",
                                ("h", head_block_num()));
                        }
                        if (should_switch) {
                            // wlog( "Switching to fork: ${id}", ("id",new_head->data.id()) );
                            // Ensure the current head block exists in the fork DB before attempting fork switch.
                            // During initial sync or after fork DB trimming, head_block_id() may not be
                            // present in the fork DB, making it impossible to compute the branch back
                            // to the common ancestor. In that case, the block is unlinkable from our
                            // current state and should be rejected.
                            if (!_fork_db.is_known_block(head_block_id())) {
                                wlog("Cannot switch forks: current head block ${h} is not in the fork database (likely still syncing or fork DB trimmed). Rejecting block ${id} at height ${n}",
                                     ("h", head_block_id())("id", new_head->data.id())("n", new_head->data.block_num()));
                                _fork_db.remove(new_head->data.id());
                                FC_THROW_EXCEPTION(unlinkable_block_exception,
                                                   "current head block not in fork database, cannot switch forks");
                            }
                            pair<fork_database::branch_type, fork_database::branch_type> branches;
                            try {
                                branches = _fork_db.fetch_branch_from(new_head->data.id(), head_block_id());
                            } catch (const fc::exception& e) {
                                // Broken prev-pointer chain — same recovery as above.
                                wlog("fetch_branch_from failed during fork switch (broken prev chain): ${e}. "
                                     "Resetting fork_db to database head #${h}.",
                                     ("e", e.what())("h", head_block_num()));
                                auto head_blk = fetch_block_by_id(head_block_id());
                                _fork_db.reset();
                                if (head_blk) {
                                    _fork_db.start_block(*head_blk);
                                } else {
                                    _fork_db.insert_anchor_block(head_block_id(), head_block_num());
                                }
                                FC_THROW_EXCEPTION(unlinkable_block_exception,
                                    "fork switch failed: broken prev chain in fork_db, reset to head #${h}",
                                    ("h", head_block_num()));
                            }

                            // fetch_branch_from() always appends the common ancestor
                            // to BOTH branches.  For a linear extension (no actual
                            // fork), the common ancestor IS the current database head
                            // AND the same block in both branches:
                            //   branches.first  = [new_tip, ..., HEAD]
                            //   branches.second = [HEAD]
                            // We must NOT pop the common ancestor in this case — in
                            // DLT mode the undo stack is empty (committed) so undo()
                            // is a no-op, causing an infinite pop loop and crash.
                            //
                            // For a real 1-block fork (e.g. two different blocks at
                            // the same height), branches.second also has size 1 and
                            // back()->id == head_block_id(), BUT branches.first.back()
                            // is a DIFFERENT block (the competing block).  We must
                            // pop and re-apply in that case.
                            bool is_linear_extension =
                                (!branches.second.empty() &&
                                 branches.second.size() == 1 &&
                                 branches.second.back()->data.id() == head_block_id() &&
                                 branches.first.back()->data.id() == branches.second.back()->data.id());

                            ilog("Fork switch: new_head=#${nh}, db_head=#${dh}, branches.first=${f}, branches.second=${s}, linear=${lin}",
                                 ("nh", new_head->data.block_num())("dh", head_block_num())
                                 ("f", branches.first.size())("s", branches.second.size())
                                 ("lin", is_linear_extension));

                            // Pop blocks from the old fork back to the common ancestor.
                            // For a linear extension the common ancestor IS the head —
                            // nothing to pop.  For an actual fork, pop all old-fork
                            // blocks AND the common ancestor (it will be re-applied
                            // from branches.first).
                            if (!is_linear_extension && !branches.second.empty()) {
                                // Guard: in DLT mode, committed undo sessions make
                                // pop_block() a no-op (undo() has nothing to undo for
                                // committed blocks).  head_block_id() never changes,
                                // causing an infinite loop or hitting fork_db's
                                // FC_ASSERT("popping head block would leave fork DB empty").
                                // Abort the fork switch if we'd pop below LIB.
                                auto lib_num = get_dynamic_global_properties().last_irreversible_block_num;
                                while (head_block_id() !=
                                       branches.second.back()->data.previous) {
                                    if (head_block_num() <= lib_num) {
                                        wlog("Fork switch requires popping below committed LIB=${lib} in DLT mode. "
                                             "Aborting fork switch to prevent crash.",
                                             ("lib", lib_num));
                                        _fork_db.remove(new_head->data.id());
                                        FC_THROW_EXCEPTION(unlinkable_block_exception,
                                            "fork switch would pop below committed LIB");
                                    }
                                    ilog("FORK-SWITCH-POP: popping head #${h} (target=${t}, branches.second.back=#${b})",
                                         ("h", head_block_num())
                                         ("t", branches.second.back()->data.previous)
                                         ("b", branches.second.back()->data.block_num()));
                                    block_id_type _pop_prev_id = head_block_id();
                                    pop_block();
                                    if (head_block_id() == _pop_prev_id) {
                                        // pop_block() made no progress: undo() had nothing to revert
                                        // (committed/empty undo session) while head is still above LIB, so
                                        // head_block_id() never changes and head_block_num() never reaches the
                                        // LIB guard above. Without this check the loop spins forever holding
                                        // the global chainbase write lock, wedging every reader and block
                                        // production (observed: writer_held_ms climbing for hours during a
                                        // minority-fork reorg). Abort the fork switch to release the lock.
                                        wlog("Fork switch: pop_block() made no progress at head #${h} "
                                             "(committed/empty undo session). Aborting fork switch to release the write lock.",
                                             ("h", head_block_num()));
                                        _fork_db.remove(new_head->data.id());
                                        FC_THROW_EXCEPTION(unlinkable_block_exception,
                                            "fork switch aborted: pop_block() made no progress (undo no-op above LIB)");
                                    }
                                }
                            }

                            // Apply blocks from the new fork.
                            // For a linear extension, skip the common ancestor (last
                            // element in branches.first) — it is already applied.
                            auto common_ancestor_id = branches.second.empty()
                                ? block_id_type()
                                : branches.second.back()->data.id();

                            bool schedule_was_relaxed = false;

                            for (auto ritr = branches.first.rbegin();
                                 ritr != branches.first.rend(); ++ritr) {
                                if (is_linear_extension &&
                                    (*ritr)->data.id() == common_ancestor_id) {
                                    continue;  // already applied
                                }
                                optional<fc::exception> except;
                                try {
                                    auto session = start_undo_session();
                                    apply_block((*ritr)->data, skip);
                                    session.push();
                                }
                                catch (const wrong_scheduled_validator_exception &e) {
                                    // Hash order is not evidence of collective producer
                                    // support. Never weaken slot validation for a tie-break.
                                    if (equal_tc_tiebreak) {
                                        except = e;
                                    } else {
                                    // Schedule mismatch on a branch already chosen
                                    // as heavier by vote-weighted comparison.  The
                                    // branch represents collective consensus of
                                    // its producers — retry with the schedule
                                    // check skipped so the heavier chain can win.
                                    wlog("Fork switch: relaxing schedule check for block #${n} (validator=${w}); branch chosen by vote-weighted comparison: ${e}",
                                         ("n", (*ritr)->data.block_num())("w", (*ritr)->data.validator)("e", e.to_detail_string()));
                                    try {
                                        auto session = start_undo_session();
                                        apply_block((*ritr)->data, skip | skip_validator_schedule_check);
                                        session.push();
                                        schedule_was_relaxed = true;
                                    } catch (const shared_memory_corruption_exception&) {
                                        throw; // Recovery must reach the chain/P2P handler with its type intact.
                                    } catch (const fc::exception &e2) {
                                        except = e2;
                                    }
                                    }
                                }
                                catch (const shared_memory_corruption_exception&) {
                                    throw; // Do not roll back/reapply a fork on a damaged database.
                                }
                                catch (const fc::exception &e) {
                                    except = e;
                                }
                                if (except) {
                                    wlog("Exception during fork switch at block #${n}: ${e}",
                                         ("n", (*ritr)->data.block_num())("e", except->to_detail_string()));
                                    // remove the rest of branches.first from the fork_db
                                    while (ritr != branches.first.rend()) {
                                        _fork_db.remove((*ritr)->data.id());
                                        ++ritr;
                                    }

                                    if (is_linear_extension) {
                                        // Linear extension error: pop any new blocks
                                        // that were applied after the common ancestor,
                                        // restoring the database to the original head.
                                        auto lib_num_recover = get_dynamic_global_properties().last_irreversible_block_num;
                                        while (head_block_id() != common_ancestor_id) {
                                            if (head_block_num() <= lib_num_recover) {
                                                wlog("Linear extension recovery: would pop below committed LIB=${lib}. Aborting.",
                                                     ("lib", lib_num_recover));
                                                break;
                                            }
                                            ilog("FORK-RECOVER-POP: popping head #${h} (restoring to common ancestor)",
                                                 ("h", head_block_num()));
                                            block_id_type _pop_prev_id = head_block_id();
                                            pop_block();
                                            if (head_block_id() == _pop_prev_id) {
                                                // pop_block() made no progress (committed/empty undo session while
                                                // head is above LIB). Stop instead of spinning forever under the
                                                // global write lock.
                                                wlog("Fork recovery: pop_block() made no progress at head #${h}. Stopping.",
                                                     ("h", head_block_num()));
                                                break;
                                            }
                                        }
                                        _fork_db.set_head(branches.second.back());
                                        wlog("Linear extension failed. Restored head to #${h}.",
                                             ("h", head_block_num()));
                                    } else if (!branches.second.empty()) {
                                        // Actual fork: pop applied blocks from new fork,
                                        // restore original fork blocks.
                                        auto lib_num_recover = get_dynamic_global_properties().last_irreversible_block_num;
                                        while (head_block_id() !=
                                               branches.second.back()->data.previous) {
                                            if (head_block_num() <= lib_num_recover) {
                                                wlog("Fork recovery: would pop below committed LIB=${lib}. Aborting.",
                                                     ("lib", lib_num_recover));
                                                break;
                                            }
                                            ilog("FORK-RECOVER-POP: popping head #${h} (target=${t})",
                                                 ("h", head_block_num())("t", branches.second.back()->data.previous));
                                            block_id_type _pop_prev_id = head_block_id();
                                            pop_block();
                                            if (head_block_id() == _pop_prev_id) {
                                                // pop_block() made no progress (committed/empty undo session while
                                                // head is above LIB). Stop instead of spinning forever under the
                                                // global write lock.
                                                wlog("Fork recovery: pop_block() made no progress at head #${h}. Stopping.",
                                                     ("h", head_block_num()));
                                                break;
                                            }
                                        }

                                        for (auto ritr2 = branches.second.rbegin();
                                             ritr2 != branches.second.rend(); ++ritr2) {
                                            auto session = start_undo_session();
                                            apply_block((*ritr2)->data, skip);
                                            session.push();
                                        }

                                        _fork_db.set_head(branches.second.front());
                                    } else {
                                        // branches.second empty — should not happen
                                        // after fetch_branch_from, but keep as safety.
                                        auto head_blk = fetch_block_by_id(head_block_id());
                                        if (head_blk) {
                                            _fork_db.reset();
                                            _fork_db.start_block(*head_blk);
                                        }
                                        wlog("Fork switch failed with empty branches. DB head=#${h}, fork_db reset.",
                                             ("h", head_block_num()));
                                    }

                                    // The invalid branch has been removed from fork_db and
                                    // the original head restored.  Do not propagate the
                                    // exception to the P2P layer — returning false signals
                                    // "block rejected" without triggering sync restarts or
                                    // peer backoff.  Network fork resolution proceeds
                                    // naturally: nodes on the invalid fork eventually switch
                                    // to the valid chain when it becomes longer.
                                    return false;
                                }
                            }

                            // Auto-correct current_aslot if a persistent schedule
                            // offset was detected during a linear extension.  In a
                            // linear extension the blocks ARE the correct next blocks
                            // for this chain — a schedule mismatch means our
                            // current_aslot drifted (e.g. from snapshot import or a
                            // prior unclean fork switch).  Verify by checking that
                            // the head block's validator occupies the expected
                            // position in the schedule: after apply_block,
                            // shuffled[current_aslot % num] must equal block.validator.
                            if (schedule_was_relaxed && is_linear_extension) {
                                const auto &corr_dpo = get_dynamic_global_properties();
                                const auto &corr_wso = get_validator_schedule_object();
                                uint32_t num = corr_wso.num_scheduled_validators;
                                if (num > 0) {
                                    uint64_t cur_pos = corr_dpo.current_aslot % num;
                                    // Find actual position of head block's validator
                                    int actual_pos = -1;
                                    for (int i = 0; i < num; ++i) {
                                        if (corr_wso.current_shuffled_validators[i] == new_head->data.validator) {
                                            actual_pos = i;
                                            break;
                                        }
                                    }
                                    if (actual_pos >= 0 && (uint64_t)actual_pos != cur_pos) {
                                        int64_t delta = (int64_t)actual_pos - (int64_t)cur_pos;
                                        if (delta < 0) delta += num;
                                        wlog("Schedule offset auto-correction: current_aslot=${a} "
                                             "(pos=${cp}) but head validator '${v}' is at pos=${ap}. "
                                             "Adjusting current_aslot by +${d}.",
                                             ("a", corr_dpo.current_aslot)("cp", cur_pos)
                                             ("v", new_head->data.validator)("ap", actual_pos)
                                             ("d", delta));
                                        modify(corr_dpo, [&](dynamic_global_property_object &dgp) {
                                            dgp.current_aslot += delta;
                                        });
                                    }
                                }
                            }

                            // After successfully switching to the new fork, update the
                            // fork_db head to point to the new chain tip.  pop_block()
                            // moves _head backwards via _fork_db.pop_block(), but
                            // apply_block() does NOT advance it forward.  Without this,
                            // _head stays at the fork point, causing fetch_branch_from()
                            // to fail when get_blockchain_synopsis() later tries to
                            // locate the current head_block_id().
                            _fork_db.set_head(new_head);

                            return true;
                        } else {
                            return false;
                        }
                    }
                }

                try {
                    // Heap-allocate the undo session so we can explicitly
                    // destroy it before exception unwinding reaches it.
                    // If bad_alloc fires inside apply_block(), the session
                    // destructor would call undo() which writes to shared
                    // memory.  With memory exhausted, undo() throws another
                    // bad_alloc during stack unwinding -> double exception
                    // -> std::terminate.  By resetting the unique_ptr in
                    // our catch block, the session is destroyed cleanly
                    // before the exception propagates further.
                    auto session = std::unique_ptr<chainbase::database::session>(
                        new chainbase::database::session(start_undo_session()));
                    try {
                        apply_block(new_block, skip);
                    } catch (const fc::exception& e) {
                        // fc::exception is the actual type thrown by apply_block()
                        // (FC_CAPTURE_AND_RETHROW wraps std::exception into fc::exception).
                        // Same bad_alloc guard as the std::exception handler below.
                        try { session.reset(); } catch (...) {}
                        throw;
                    } catch (const std::exception& e) {
                        // Attempt explicit undo before rethrowing.  If undo()
                        // throws (shared memory exhausted), suppress it — the
                        // chainbase session destructor's uncaught_exceptions()
                        // guard will NOT fire here (we're in a catch block, not
                        // in stack unwinding), so we must protect manually.
                        // The original exception is preserved and rethrown.
                        try { session.reset(); } catch (...) {}
                        throw;
                    }
                    session->push();
                    session.reset();
                }
                catch (const wrong_scheduled_validator_exception &e) {
                    // Schedule mismatch: keep the block in fork_db as a
                    // competing tip so descendants can link to it.  When
                    // a heavier branch builds upon this block, fork-switch
                    // will apply it with skip_validator_schedule_check.
                    // Returning false signals "not applied" without
                    // triggering the P2P rejection / soft-ban path.
                    wlog("Block #${n} from validator ${w} kept in fork_db as competing tip (schedule mismatch): ${e}",
                         ("n", new_block.block_num())("w", new_block.validator)
                         ("e", e.to_detail_string()));
                    return false;
                }
                catch (const fc::exception &e) {
                    elog("Failed to push new block:\n${e}", ("e", e.to_detail_string()));
                    _fork_db.remove(new_block.id());
                    throw;
                }

                // Prune stale competing blocks from dead forks at this height.
                // A competing block is only safe to remove if its parent is no longer
                // in the fork_db — without a parent the fork cannot be extended, so
                // the block is truly dead. Removing blocks whose parent is still known
                // would break legitimate fork switches when later blocks arrive.
                {
                    auto competing = _fork_db.fetch_block_by_number(new_block.block_num());
                    for (const auto& cb : competing) {
                        if (cb->id != new_block.id() && !_fork_db.is_known_block(cb->data.previous)) {
                            wlog("Pruning stale competing block ${id} at height ${n} from fork_db (dead fork)",
                                 ("id", cb->id)("n", new_block.block_num()));
                            _fork_db.remove(cb->id);
                        }
                    }
                }

                // P39 fix: _push_next cascade. When fork_db.push_block()
                // triggered _push_next, which linked previously-deferred blocks
                // from _unlinked_index, fork_db._head may now be far ahead of
                // the database head.  The blocks between the current database
                // head and fork_db._head are valid linear extensions (they were
                // linked by _push_next), so we apply them here to keep the
                // database in sync with fork_db.
                //
                // Without this fix, the database head stays at the original
                // block while fork_db._head jumps ahead.  Subsequent blocks
                // in a range reply are then rejected as "too old" by fork_db's
                // sliding window, and the P36 fix returns ALREADY_KNOWN —
                // causing the range reply handler to skip them and the node
                // to oscillate between FORWARD and SYNC mode.
                auto fb_head = _fork_db.head();
                if (fb_head && fb_head->data.block_num() > new_block.block_num()) {
                    if (fb_head->data.block_num() > head_block_num() &&
                        _fork_db.is_known_block(head_block_id())) {
                        // Save original head before cascade so we can
                        // roll back on partial failure.
                        uint32_t original_head = head_block_num();

                        try {
                            auto branches = _fork_db.fetch_branch_from(
                                fb_head->data.id(), head_block_id());

                            // These blocks are all on the same chain (linked
                            // by _push_next), so this is always a linear
                            // extension.  branches.second should be just
                            // [head_block_id] (the common ancestor).
                            bool is_cascade_linear =
                                (!branches.second.empty() &&
                                 branches.second.size() == 1 &&
                                 branches.second.back()->data.id() == head_block_id() &&
                                 branches.first.back()->data.id() == branches.second.back()->data.id());

                            if (is_cascade_linear) {
                                dlog(DB_LOG_DGRAY "_push_next cascade \u2014 applying ${n} blocks from fork_db "
                                     "(db_head=#${dh}, fork_db_head=#${fh})" DB_LOG_RESET,
                                     ("n", branches.first.size() - 1)("dh", head_block_num())
                                     ("fh", fb_head->data.block_num()));

                                for (auto ritr = branches.first.rbegin();
                                     ritr != branches.first.rend(); ++ritr) {
                                    // Skip common ancestor (already applied)
                                    if ((*ritr)->data.id() == head_block_id()) continue;

                                    auto session = start_undo_session();
                                    apply_block((*ritr)->data, skip);
                                    session.push();
                                }
                                _fork_db.set_head(fb_head);
                            } else {
                                // Non-linear cascade: _push_next linked blocks
                                // from a competing fork that has more weight.
                                // Do a proper fork switch using the existing
                                // logic above.  This is rare but possible.
                                wlog("P39: _push_next cascade is non-linear, "
                                     "skipping cascade apply (db_head=#${dh}, fork_db_head=#${fh})",
                                     ("dh", head_block_num())("fh", fb_head->data.block_num()));
                            }
                        } catch (const shared_memory_corruption_exception&) {
                            throw; // Snapshot recovery, rather than ordinary cascade rollback.
                        } catch (const fc::exception& e) {
                            wlog("P39: Failed to apply _push_next cascade blocks: ${e}",
                                 ("e", e.what()));
                            // Don't throw — the original block was applied
                            // successfully.  Roll back any cascade blocks
                            // that were applied before the failure, then
                            // reset fork_db to database head so subsequent
                            // blocks aren't rejected as "too old".
                            auto head_blk = fetch_block_by_id(head_block_id());
                            // Pop cascade blocks that were applied but
                            // not caught by the undo stack (session.push
                            // already committed them).  Pop back to the
                            // original head before the cascade started.
                            auto lib_num = get_dynamic_global_properties().last_irreversible_block_num;
                            while (head_block_num() > original_head &&
                                   head_block_num() > lib_num) {
                                ilog("P39 cascade recovery: popping head #${h} (restoring to #${t})",
                                     ("h", head_block_num())("t", original_head));
                                block_id_type _pop_prev_id = head_block_id();
                                pop_block();
                                if (head_block_id() == _pop_prev_id) {
                                    // pop_block() made no progress (committed/empty undo session
                                    // while head is above LIB): undo() reverts nothing, so
                                    // head_block_num() never decreases and neither loop condition
                                    // can become false. Without this check the loop spins forever
                                    // holding the global chainbase write lock — the same wedge
                                    // fixed for the fork-switch loops in #117, here in the P39
                                    // cascade-recovery path. Stop; the _fork_db.reset() below
                                    // restores fork_db to the database head.
                                    wlog("P39 cascade recovery: pop_block() made no progress at head #${h}. Stopping.",
                                         ("h", head_block_num()));
                                    break;
                                }
                            }
                            _fork_db.reset();
                            if (head_blk) {
                                _fork_db.start_block(*head_blk);
                            }
                        }
                    }
                }

                return true;
            } FC_CAPTURE_AND_RETHROW()
        }

       /**
        * Attempts to push the transaction into the pending queue
        *
        * When called to push a locally generated transaction, set the skip_block_size_check bit on the skip argument. This
        * will allow the transaction to be pushed even if it causes the pending block size to exceed the maximum block size.
        * Although the transaction will probably not propagate further now, as the peers are likely to have their pending
        * queues full as well, it will be kept in the queue to be propagated later when a new block flushes out the pending
        * queues.
        */
        void database::push_transaction(const signed_transaction &trx, uint32_t skip) {
            try {
                FC_ASSERT(fc::raw::pack_size(trx) <= (get_dynamic_global_properties().maximum_block_size - 256));
                with_weak_write_lock([&]() {
                    detail::with_producing(*this, [&]() {
                        _push_transaction(trx, skip);
                    });
                });
            }
            FC_CAPTURE_AND_RETHROW((trx))
        }

        void database::_push_transaction(const signed_transaction &trx, uint32_t skip) {
            // If this is the first transaction pushed after applying a block, start a new undo session.
            // This allows us to quickly rewind to the clean state of the head block, in case a new block arrives.
            if (!_pending_tx_session.valid()) {
                _pending_tx_session = start_undo_session();
            }

            // Create a temporary undo session as a child of _pending_tx_session.
            // The temporary session will be discarded by the destructor if
            // _apply_transaction fails. If we make it to merge(), we
            // apply the changes.

            auto temp_session = start_undo_session();
            _apply_transaction(trx, skip);
            _pending_tx.push_back(trx);

            notify_changed_objects();
            // The transaction applied successfully. Merge its changes into the pending block session.
            temp_session.squash();

            // notify anyone listening to pending transactions
            notify_on_pending_transaction(trx);
        }

        signed_block database::generate_block(
                fc::time_point_sec when,
                const account_name_type &validator_owner,
                const fc::ecc::private_key &block_signing_private_key,
                uint32_t skip /* = 0 */,
                const fc::optional<protocol::block_timeout_certificate> &tc,
                const fc::optional<protocol::block_qc_certificate> &qc_override,
                const fc::optional<protocol::block_timeout_certificate_v2> &tc_v2
        ) {
            signed_block result;
            try {
                result = _generate_block(when, validator_owner, block_signing_private_key, skip, tc, qc_override, tc_v2);
            }
            FC_CAPTURE_AND_RETHROW((validator_owner))
            return result;
        }


        signed_block database::_generate_block(
                fc::time_point_sec when,
                const account_name_type &validator_owner,
                const fc::ecc::private_key &block_signing_private_key,
                uint32_t skip,
                const fc::optional<protocol::block_timeout_certificate> &tc,
                const fc::optional<protocol::block_qc_certificate> &qc_override,
                const fc::optional<protocol::block_timeout_certificate_v2> &tc_v2
        ) {
            // Apply any deferred resize BEFORE the lockless reads below.
            // This is critical: get_slot_at_time(), get_validator(), find_account()
            // all read from chainbase indices without holding a read lock.
            // If resize happened on another thread, those pointers could be stale.
            apply_pending_resize();

            // Guard all lockless reads with the resize barrier operation guard.
            // This prevents a concurrent resize from remapping shared memory
            // while we hold raw pointers/references into the mapped segment.
            // The guard is scoped so it is released before with_strong_write_lock
            // (which acquires its own operation guard internally).
            // Diagnostic fields saved from validator_obj for the locked re-check below.
            // validator_obj is a shared-memory reference valid only inside the op_guard scope;
            // copy before the scope ends so we can log them if the re-check confirms missing.
            bool lockless_validator_account_missing = false;
            public_key_type diag_signing_key;
            uint32_t diag_total_missed = 0;
            uint16_t diag_penalty = 0;
            uint32_t diag_last_confirmed = 0;
            size_t   diag_account_index_size = 0;
            {
                auto op_guard = make_operation_guard();

                uint32_t slot_num = get_slot_at_time(when);
                FC_ASSERT(slot_num > 0);
                string scheduled_validator = get_scheduled_validator(slot_num);
                FC_ASSERT(scheduled_validator == validator_owner);

                const auto &validator_obj = get_validator(validator_owner);

                // NOTE: the signing-key check is deliberately NOT done here. At this point
                // the session-visible validator object may already contain a pending
                // validator_update that changes our own signing key, while the block header
                // is validated against the pre-block (committed) key by
                // validate_block_header(). The check is done below, after
                // _pending_tx_session.reset() has restored committed head state.

                // Lockless hint: does the validator account exist?
                // op_guard coordinates with resize only — it does NOT exclude writers.
                // A concurrent P2P writer rebalancing the by_name red-black tree can make
                // this lookup transiently return null for an existing key. Save the hint
                // and re-verify under a read lock AFTER this scope (op_guard released),
                // to avoid a deadlock: with_strong_read_lock() nests its own op_guard, and
                // if resize set _resize_in_progress between now and then, the nested
                // enter_operation() would wait for resize while resize waits for us → deadlock.
                if (!find_account(validator_owner)) {
                    lockless_validator_account_missing = true;
                    diag_signing_key    = validator_obj.signing_key;
                    diag_total_missed   = validator_obj.total_missed;
                    diag_penalty        = validator_obj.penalty_percent;
                    diag_last_confirmed = validator_obj.last_confirmed_block_num;
                    diag_account_index_size =
                        get_index<account_index>().indices().get<by_name>().size();
                }
            } // op_guard released here

            // Re-verify suspected missing account under a read lock, which blocks writers
            // and yields a consistent index traversal. If still missing — real corruption.
            if (lockless_validator_account_missing) {
                with_strong_read_lock([&]() {
                    if (find_account(validator_owner)) {
                        return; // false alarm: lockless read raced a concurrent P2P writer
                    }
                    elog("CRITICAL: Validator ${w} account object MISSING from database! "
                         "This is impossible state - shared memory may be corrupted. "
                         "signing_key=${k} total_missed=${m} penalty=${p} last_confirmed=${lc} "
                         "account_index_size=${idx_size}",
                         ("w", validator_owner)("k", diag_signing_key)
                         ("m", diag_total_missed)("p", diag_penalty)
                         ("lc", diag_last_confirmed)("idx_size", diag_account_index_size));
                    FC_THROW_EXCEPTION(shared_memory_corruption_exception,
                              "CRITICAL: Validator ${w} account not found in database! Shared memory corruption suspected.",
                              ("w", validator_owner));
                });
            }

            // Second operation guard covers all remaining lockless reads
            // in this function: get_dynamic_global_properties(), head_block_id(),
            // get_validator(), get_hardfork_property_object(). Released before
            // push_block() which has its own guards.
            auto op_guard2 = make_operation_guard();

            static const size_t max_block_header_size =
                    fc::raw::pack_size(signed_block_header()) + 4;
            auto maximum_block_size = get_dynamic_global_properties().maximum_block_size; //CHAIN_BLOCK_SIZE;
            size_t total_block_size = max_block_header_size;

            signed_block pending_block;
            // Signing key of our validator as committed at the head block, captured
            // while no pending session is active (see the assert below).
            public_key_type committed_signing_key;

            auto assemble_header = [&]() {
                pending_block.previous = head_block_id();
                pending_block.timestamp = when;
                pending_block.validator = validator_owner;

                const auto &validator = get_validator(validator_owner);

                // The header of THIS block is validated against the validator signing key
                // committed at the previous (head) block — a pending validator_update that
                // changes our own key takes effect only for the NEXT block. Verify against
                // the committed object (visible again after the session reset above), not
                // against the session-visible one used at the top of this function.
                if (!(skip & skip_validator_signature))
                    FC_ASSERT(committed_signing_key == block_signing_private_key.get_public_key(),
                              "Block signing key does not match the signing key committed at head "
                              "(a pending validator_update must not change the key used to sign "
                              "the current block)",
                              ("validator", validator_owner)
                              ("committed_key", committed_signing_key)
                              ("signing_key", block_signing_private_key.get_public_key()));

                if (validator.running_version != CHAIN_VERSION) {
                    pending_block.extensions.insert(block_header_extensions(CHAIN_VERSION));
                }

                // HF16: hand the turn over only on a certified parent. The validator
                // plugin waits for the QC before calling us; reaching here without
                // one is a bug, and the block would be rejected anyway.
                if (block_needs_parent_qc(validator_owner)) {
                    fc::optional<protocol::block_qc_certificate> cert = qc_override;
                    if (!cert) cert = parent_qc_for_next_block(validator_owner);
                    // HF16 unstick (emergency): after a minute of chain-time silence a block
                    // may go out without a parent QC -- otherwise a head nobody can certify
                    // stops the chain for good. A QC we do hold is still attached: it costs
                    // nothing and keeps the block certified.
                    const bool attach_cert = cert.valid();
                    if (!attach_cert) {
                        FC_ASSERT(emergency_unstick_block(when),
                                  "No QC for head #${n} yet: cannot hand over the turn",
                                  ("n", head_block_num()));
                        FC_ASSERT(!tc && !tc_v2, "An unstick block carries no TC");
                        wlog("Unstick block #${n}: no QC for head #${h}, the chain has stood still for ${g}s",
                             ("n", head_block_num() + 1)("h", head_block_num())
                             ("g", (when - head_block_time()).to_seconds()));
                    }
                    if (attach_cert) {
                        FC_ASSERT(!(qc_override && (tc || tc_v2)), "The late-QC fallback carries no TC");
                        pending_block.extensions.insert(block_header_extensions(*cert));
                        if (tc) pending_block.extensions.insert(block_header_extensions(*tc));
                        if (tc_v2) pending_block.extensions.insert(block_header_extensions(*tc_v2));
                    }

                    // Double-vote proofs: newest round per validator that the chain has
                    // not punished yet; a few per block keeps headers small.
                    std::lock_guard<std::mutex> guard(_block_votes_mutex);
                    const uint32_t own_round = round_of(when);
                    std::map<account_name_type, const protocol::block_equivocation_proof *> pick;
                    for (auto it = _pending_equivocations.begin(); it != _pending_equivocations.end(); ) {
                        const auto &p = it->second;
                        const auto *v = find_validator(p.validator);
                        if (!v || p.round <= v->last_equivocation_round || uint64_t(p.round) + 3600 / block_interval() < own_round) {
                            it = _pending_equivocations.erase(it);          // punished already or too old
                            continue;
                        }
                        // Votes may arrive up to 64 rounds ahead of head. Keep such
                        // evidence queued, but it cannot be punished in this block.
                        if (p.round >= own_round) {
                            ++it;
                            continue;
                        }
                        // The schedule/key may have changed since these votes arrived.
                        // Match apply_equivocation_proofs() against committed head state,
                        // not pending validator_update transactions.
                        if (!verify_block_vote(p.first.block_num, p.first.block_id, p.round, p.validator, p.first.signature) ||
                            !verify_block_vote(p.second.block_num, p.second.block_id, p.round, p.validator, p.second.signature)) {
                            it = _pending_equivocations.erase(it);
                            continue;
                        }
                        auto &slot = pick[p.validator];
                        if (!slot || slot->round < p.round) slot = &p;
                        ++it;
                    }
                    size_t n = 0;
                    for (const auto &kv : pick) {
                        if (n++ >= 5) break;
                        pending_block.extensions.insert(block_header_extensions(*kv.second));
                    }
                }
                FC_ASSERT(!(tc || tc_v2) || block_needs_parent_qc(validator_owner),
                          "A TC goes only next to a parent QC");

                const auto &hfp = get_hardfork_property_object();

                // Emergency committee validator should NOT vote for future hardforks
                // via block extensions. Its on-chain vote is set to
                // current_hardfork_version (status quo) and is synced every
                // schedule update. Auto-injection would overwrite this and
                // make committee vote for the next hardfork, defeating its
                // neutral-voter design.
                const auto &dgp_block = get_dynamic_global_properties();
                bool is_emergency_committee =
                    has_hardfork(CHAIN_HARDFORK_12) &&
                    dgp_block.emergency_consensus_active &&
                    validator_owner == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT;

                if (!is_emergency_committee) {
                    if (hfp.current_hardfork_version <
                        CHAIN_HARDFORK_VERSION // Binary is newer hardfork than has been applied
                        && (validator.hardfork_version_vote !=
                            _hardfork_versions[hfp.last_hardfork + 1] ||
                            validator.hardfork_time_vote !=
                            _hardfork_times[hfp.last_hardfork +
                                            1])) // Witness vote does not match binary configuration
                    {
                        // Make vote match binary configuration
                        pending_block.extensions.insert(block_header_extensions(hardfork_version_vote(_hardfork_versions[
                                hfp.last_hardfork + 1], _hardfork_times[
                                hfp.last_hardfork + 1])));
                    } else if (hfp.current_hardfork_version ==
                               CHAIN_HARDFORK_VERSION // Binary does not know of a new hardfork
                               && validator.hardfork_version_vote >
                                  CHAIN_HARDFORK_VERSION) // Voting for hardfork in the future, that we do not know of...
                    {
                        // Make vote match binary configuration. This is vote to not apply the new hardfork.
                        pending_block.extensions.insert(block_header_extensions(hardfork_version_vote(_hardfork_versions[hfp.last_hardfork], _hardfork_times[hfp.last_hardfork])));
                    }
                }

            };

            with_strong_write_lock([&]() {
                //
                // The following code throws away existing pending_tx_session and
                // rebuilds it by re-applying pending transactions.
                //
                // This rebuild is necessary because pending transactions' validity
                // and semantics may have changed since they were received, because
                // time-based semantics are evaluated based on the current block
                // time. These changes can only be reflected in the database when
                // the value of the "when" variable is known, which means we need to
                // re-apply pending transactions in this method.
                //
                _pending_tx_session.reset();
                if (has_hardfork(CHAIN_HARDFORK_16)) {
                    committed_signing_key = get_validator(validator_owner).signing_key;
                    assemble_header();
                    // QC, TC, proofs and version votes are fixed before packing
                    // transactions. Reserve four additional bytes for growth of
                    // the transaction-vector varuint (one byte is already packed).
                    total_block_size = fc::raw::pack_size(pending_block) + 4;
                    maximum_block_size = std::min(get_dynamic_global_properties().maximum_block_size, uint32_t(CHAIN_BLOCK_SIZE));
                }
                _pending_tx_session = start_undo_session();

                uint64_t postponed_tx_count = 0;
                // pop pending state (reset to head block state)
                for (const signed_transaction &tx : _pending_tx) {
                    // Only include transactions that have not expired yet for currently generating block,
                    // this should clear problem transactions and allow block production to continue

                    if (tx.expiration < when) {
                        continue;
                    }

                    uint64_t new_total_size =
                            total_block_size + fc::raw::pack_size(tx);

                    // postpone transaction if it would make block too big
                    if (new_total_size >= maximum_block_size) {
                        if( postponed_tx_count > CHAIN_BLOCK_GENERATION_POSTPONED_TX_LIMIT )
                            break;
                        postponed_tx_count++;
                        continue;
                    }

                    try {
                        auto temp_session = start_undo_session();
                        _apply_transaction(tx, skip);
                        temp_session.squash();

                        total_block_size += fc::raw::pack_size(tx);
                        pending_block.transactions.push_back(tx);
                    }
                    catch (const shared_memory_corruption_exception&) {
                        throw; // Let the validator trigger recovery instead of dropping the transaction.
                    }
                    catch (const fc::exception &e) {
                        // Transaction will not be re-applied. Log why so silently-dropped
                        // txs (valid at pending push, but failing block-gen apply) are debuggable.
                        wlog( "Transaction was not processed while generating block due to ${e}", ("e", e.to_detail_string()) );
                        //wlog( "The transaction was ${t}", ("t", tx) );
                    }
                }
                if (postponed_tx_count > 0) {
                    wlog("Postponed ${n} transactions due to block size limit", ("n", _pending_tx.size() - pending_block.transactions.size()));
                }

                _pending_tx_session.reset();

                // Committed head state is visible again. Capture the key here, under the
                // same write lock: a concurrent push_transaction() after the lock is
                // released could otherwise re-apply a pending key change and make the
                // post-lock read see uncommitted state again.
                committed_signing_key = get_validator(validator_owner).signing_key;
            });

            // We have temporarily broken the invariant that
            // _pending_tx_session is the result of applying _pending_tx, as
            // _pending_tx now consists of the set of postponed transactions.
            // However, the push_block() call below will re-create the
            // _pending_tx_session.

            if (!has_hardfork(CHAIN_HARDFORK_16)) assemble_header();
            pending_block.transaction_merkle_root = pending_block.calculate_merkle_root();

            if (!(skip & skip_validator_signature)) {
                pending_block.sign(block_signing_private_key);
            }

            // TODO: Move this to _push_block() so session is restored.
            if (!(skip & skip_block_size_check)) {
                FC_ASSERT(fc::raw::pack_size(pending_block) <= CHAIN_BLOCK_SIZE);
            }

            op_guard2.release();  // release before push_block(), which has its own guards

            if (_debug_block_production) ilog("DEBUG_CRASH: push_block start for block by ${w}", ("w", validator_owner));
            push_block(pending_block, skip);
            if (_debug_block_production) ilog("DEBUG_CRASH: push_block done");

            return pending_block;
        }

/**
 * Removes the most recent block from the database and
 * undoes any changes it made.
 */
        void database::pop_block() {
            try {
                _pending_tx_session.reset();
                auto head_id = head_block_id();

                /// save the head block so we can recover its transactions
                optional<signed_block> head_block = fetch_block_by_id(head_id);
                CHAIN_ASSERT(head_block.valid(), pop_empty_chain, "there are no blocks to pop");

                // Debug: log fork_db state before pop to diagnose crashes
                auto fork_head = _fork_db.head();
                ilog("POP_BLOCK: db_head=#${dh}, fork_db_head=#${fh}, fork_db_head_prev=${prev}",
                     ("dh", head_block_num())
                     ("fh", fork_head ? fork_head->num : 0)
                     ("prev", (fork_head && fork_head->prev.lock()) ? fork_head->prev.lock()->num : 0));

                const bool was_hf18 = has_hardfork(CHAIN_HARDFORK_18);
                _fork_db.pop_block();
                undo();
                if (head_block_id() == head_id) {
                    // undo() reverted nothing (committed/empty undo session): leave no trace, so the
                    // fork_db head stays on the db head and _popped_tx does not grow on every retry.
                    // The caller's own no-progress guard decides what happens next.
                    _fork_db.set_head(fork_head);
                    return;
                }
                if (was_hf18 && !has_hardfork(CHAIN_HARDFORK_18)) {
                    std::lock_guard<std::mutex> guard(_block_votes_mutex);
                    _timeout_votes.clear();
                    _timeout_certs.clear();
                    _timeout_certs_v2.clear();
                    _timeout_qc_claims.clear();
                }

                _popped_tx.insert(_popped_tx.begin(), head_block->transactions.begin(), head_block->transactions.end());

            }
            FC_CAPTURE_AND_RETHROW()
        }

        void database::clear_pending() {
            try {
                assert((_pending_tx.size() == 0) ||
                       _pending_tx_session.valid());
                _pending_tx.clear();
                _pending_tx_session.reset();
            }
            FC_CAPTURE_AND_RETHROW()
        }

        void database::enable_plugins_on_push_transaction(bool value) {
            _enable_plugins_on_push_transaction = value;
        }

        void database::notify_pre_apply_operation(operation_notification &note) {
            note.trx_id = _current_trx_id;
            note.block = _current_block_num;
            note.trx_in_block = _current_trx_in_block;
            note.op_in_trx = _current_op_in_trx;

            if (!is_producing() || _enable_plugins_on_push_transaction) {
                CHAIN_TRY_NOTIFY(pre_apply_operation, note);
            }
        }

        void database::notify_post_apply_operation(const operation_notification &note) {
            if (!is_producing() || _enable_plugins_on_push_transaction) {
                CHAIN_TRY_NOTIFY(post_apply_operation, note);
            }
        }

        const void database::push_virtual_operation(const operation &op, bool force) {
            if (!force && _skip_virtual_ops ) {
                return;
            }

            FC_ASSERT(is_virtual_operation(op));
            operation_notification note(op);
            ++_current_virtual_op;
            note.virtual_op = _current_virtual_op;
            notify_pre_apply_operation(note);
            notify_post_apply_operation(note);
        }

        void database::notify_applied_block(const signed_block &block) {
            // Timing diagnostics for applied_block signal.
            // The applied_block_timing_combiner (database.hpp) logs per-slot timing
            // when any individual slot exceeds 100ms. This outer log shows the total.
            auto notify_start = fc::time_point::now();
            size_t num_slots = applied_block.num_slots();

            CHAIN_TRY_NOTIFY(applied_block, block)

            auto notify_end = fc::time_point::now();
            auto total_ms = (notify_end - notify_start).count() / 1000;
            if (total_ms > 100) {
                wlog("applied_block notification took ${ms}ms for block #${bnum} "
                     "(${slots} connected plugins)",
                     ("ms", total_ms)("bnum", block.block_num())("slots", num_slots));
            }
        }

        void database::flush_pending_block_notifications() {
            // Move the pending list to a local so we can deliver without
            // holding any lock on the vector (notifications may take seconds).
            auto pending = std::move(_pending_block_notifications);
            _pending_block_notifications.clear();
            // Wrap each notification in a read lock so plugins see
            // consistent state.  Without this, a concurrent push_block
            // could acquire the write lock and modify objects while
            // plugins are reading them in applied_block callbacks.
            for (const auto& blk : pending) {
                with_weak_read_lock([&]() {
                    notify_applied_block(blk);
                });
            }
        }

        void database::notify_on_pending_transaction(const signed_transaction &tx) {
            CHAIN_TRY_NOTIFY(on_pending_transaction, tx)
        }

        void database::notify_on_applied_transaction(const signed_transaction &tx) {
            CHAIN_TRY_NOTIFY(on_applied_transaction, tx)
        }

        account_name_type database::get_scheduled_validator(uint32_t slot_num) const {
            const dynamic_global_property_object &dpo = get_dynamic_global_properties();
            const validator_schedule_object &wso = get_validator_schedule_object();
            uint64_t current_aslot = dpo.current_aslot + slot_num;
            return wso.current_shuffled_validators[current_aslot %
                                                  wso.num_scheduled_validators];
        }

        fc::time_point_sec database::get_slot_time(uint32_t slot_num) const {
            if (slot_num == 0) {
                return fc::time_point_sec();
            }

            auto interval = block_interval();
            const dynamic_global_property_object &dpo = get_dynamic_global_properties();

            if (head_block_num() == 0) {
                // n.b. first block is at genesis_time plus one block interval
                fc::time_point_sec genesis_time = dpo.time - fc::seconds(CHAIN_BLOCK_INTERVAL);;
                return genesis_time + slot_num * interval;
            }

            int64_t head_block_abs_slot = head_block_time().sec_since_epoch() / interval;
            fc::time_point_sec head_slot_time(head_block_abs_slot * interval);

            // "slot 0" is head_slot_time
            // "slot 1" is head_slot_time,
            //   plus maint interval if head block is a maint block
            //   plus block interval if head block is not a maint block
            return head_slot_time + (slot_num * interval);
        }

        uint32_t database::get_slot_at_time(fc::time_point_sec when) const {
            fc::time_point_sec first_slot_time = get_slot_time(1);
            if (when < first_slot_time) {
                return 0;
            }
            return (when - first_slot_time).to_seconds() /
                   block_interval() + 1;
        }

        uint32_t database::block_interval() const {
            return has_hardfork(CHAIN_HARDFORK_16) ? CHAIN_BLOCK_INTERVAL_HF16 : CHAIN_BLOCK_INTERVAL;
        }

        uint32_t database::round_of(fc::time_point_sec t) const {
            const auto& dgp = get_dynamic_global_properties();
            const auto a = dgp.round_anchor_time;
            if (a == fc::time_point_sec()) {
                return t.sec_since_epoch() / CHAIN_BLOCK_INTERVAL;
            }
            if (t <= a) {
                // Parents/QCs just before the anchor. Only one re-anchor exists (HF16), so the
                // segment before it is 3 s; a later re-anchoring HF must keep its own previous
                // interval here instead of CHAIN_BLOCK_INTERVAL.
                return dgp.round_anchor_round - (a.sec_since_epoch() - t.sec_since_epoch()) / CHAIN_BLOCK_INTERVAL;
            }
            return dgp.round_anchor_round + (t.sec_since_epoch() - a.sec_since_epoch()) / block_interval();
        }

        void database::shares_sender_recalc_energy(const account_object &sender, asset tokens) {
            try {
                if(sender.effective_vesting_shares().amount.value>0){
                    asset shares = tokens;
                    modify(sender, [&](account_object &s) {
                        int64_t elapsed_seconds = (head_block_time() - s.last_vote_time).to_seconds();
                        int64_t regenerated_energy = (CHAIN_100_PERCENT * elapsed_seconds) / CHAIN_ENERGY_REGENERATION_SECONDS;
                        int64_t current_energy = std::min(int64_t(s.energy + regenerated_energy), int64_t(CHAIN_100_PERCENT));
                        int64_t new_energy = std::max(int64_t(current_energy - ((CHAIN_100_PERCENT * shares.amount.value) / s.effective_vesting_shares().amount.value)), int64_t(-CHAIN_100_PERCENT));
                        s.energy = int16_t(new_energy);
                        s.last_vote_time = head_block_time();
                    });
                }
            }
            FC_CAPTURE_AND_RETHROW((sender.name)(tokens))
        }
/**
 * @param to_account - the account to receive the new vesting shares
 * @param tokens - TOKEN to be converted to vesting shares
 */
        asset database::create_vesting(const account_object &to_account, asset tokens) {
            try {
                const auto &cprops = get_dynamic_global_properties();

                /**
                 *  The ratio of total_vesting_shares / total_vesting_fund should not
                 *  change as the result of the user adding funds
                 *
                 *  V / C = (V+Vn) / (C+Cn)
                 *
                 *  Simplifies to Vn = (V * Cn ) / C
                 *
                 *  If Cn equals o.amount, then we must solve for Vn to know how many new vesting shares
                 *  the user should receive.
                 *
                 *  128 bit math is requred due to multiplying of 64 bit numbers. This is done in asset and price.
                 */
                asset new_vesting = tokens * cprops.get_vesting_share_price();

                modify(to_account, [&](account_object &to) {
                    to.vesting_shares += new_vesting;
                });

                modify(cprops, [&](dynamic_global_property_object &props) {
                    props.total_vesting_fund += tokens;
                    props.total_vesting_shares += new_vesting;
                });

                adjust_proxied_validator_votes(to_account, new_vesting.amount);

                return new_vesting;
            }
            FC_CAPTURE_AND_RETHROW((to_account.name)(tokens))
        }

        void database::update_bandwidth_reserve_candidates() {
            // HF16: CHAIN_BLOCKS_PER_HOUR is already in native 1 s blocks, so no runtime scaling.
            if ((head_block_num() % CHAIN_BLOCKS_PER_HOUR) != 0) return;
            uint32_t bandwidth_reserve_candidates = 1;
            const auto &gprops = get_dynamic_global_properties();
            const validator_schedule_object &consensus = get_validator_schedule_object();

            const auto &widx = get_index<account_index>().indices().get<by_id>();
            for (auto itr = widx.begin(); itr != widx.end(); ++itr) {
                if(itr->effective_vesting_shares().amount.value < consensus.median_props.bandwidth_reserve_below.amount.value){
                    if(time_point_sec(itr->last_bandwidth_update + CHAIN_BANDWIDTH_RESERVE_ACTIVE_TIME) >= head_block_time()){
                        ++bandwidth_reserve_candidates;
                    }
                }
            }
            modify(gprops, [&](dynamic_global_property_object &dgp) {
                dgp.bandwidth_reserve_candidates = bandwidth_reserve_candidates;
            });
        }

        void database::paid_subscribe_processing() {
            const auto &idx = get_index<paid_subscribe_index>().indices().get<by_next_time>();
            for (auto itr = idx.lower_bound(fc::time_point_sec::min());
                 itr != idx.end() && (itr->next_time <= head_block_time());
                 ++itr) {
                if(itr->active){
                    const auto &idx2 = get_index<paid_subscription_index>().indices().get<by_creator>();
                    auto itr2 = idx2.find(itr->creator);
                    bool close_subscribe=false;
                    if (itr2 != idx2.end()) {//paid subscription exist
                        if(itr->auto_renewal){//calc subscription changes
                            const auto& subscriber = get_account(itr->subscriber);
                            const auto& account = get_account(itr->creator);
                            share_type old_summary_token_amount=itr->amount * itr->level;

                            uint16_t new_level=std::min(itr->level,itr2->levels);
                            if(itr2->period >= itr->period){//positive changes for subscriber
                                share_type subscription_summary_token_amount=itr2->amount * new_level;
                                asset subscription_summary_amount=asset(subscription_summary_token_amount,TOKEN_SYMBOL);
                                uint64_t subscription_period_sec=itr2->period * 86400;

                                if(old_summary_token_amount >= subscription_summary_token_amount){// positive changes for subscriber
                                    if(get_balance(subscriber, TOKEN_SYMBOL) >= subscription_summary_amount){
                                        adjust_balance(subscriber, -subscription_summary_amount);
                                        adjust_balance(account, subscription_summary_amount);
                                        modify(*itr, [&](paid_subscribe_object& ps) {
                                            ps.amount=itr2->amount;
                                            ps.level=new_level;
                                            ps.start_time = head_block_time();
                                            ps.next_time = ps.start_time + fc::seconds(subscription_period_sec);
                                            ps.end_time = fc::time_point_sec::maximum();
                                        });
                                        push_virtual_operation(paid_subscription_action_operation(itr->subscriber, itr->creator, new_level, itr2->amount, itr2->period, subscription_period_sec, subscription_summary_amount));
                                    }
                                    else{//not enought balance
                                        close_subscribe=true;
                                    }
                                }
                                else{//new summary amount is more than in old subscribe model - negative
                                    close_subscribe=true;
                                }
                            }
                            else{//period reduction is negative changes for subscriber
                                close_subscribe=true;
                            }
                        }
                        else{//subscribe without auto_renewal
                            close_subscribe=true;
                        }
                    }
                    else{//paid subscription not found
                        close_subscribe=true;
                    }
                    if(close_subscribe){
                        modify(*itr, [&](paid_subscribe_object& ps) {
                            ps.end_time = ps.next_time;
                            ps.next_time = fc::time_point_sec::maximum();
                            ps.active = false;
                            ps.auto_renewal = false;
                        });
                        push_virtual_operation(cancel_paid_subscription_operation(itr->subscriber, itr->creator));
                    }
                }
            }
        }

        void database::committee_processing() {
            const auto &props = get_dynamic_global_properties();
            const validator_schedule_object &consensus = get_validator_schedule_object();

            // HF14 governance bridge: VIZ parked in the PM lazy pool keeps its DAO-committee voting
            // weight — a voter's pool claim (NAV × their shares / total shares) is converted to
            // vesting-shares with the SAME price as create_vesting and added to their vote weight.
            // GATED on the PM hardfork: pre-HF14 the pool does not exist and this contributes 0.
            const bool pm_active = has_hardfork(CHAIN_HARDFORK_14);
            const auto vsh_price = props.get_vesting_share_price();
            const pm_lazy_pool_object* lpool = pm_active
                ? find<pm_lazy_pool_object>(pm_lazy_pool_id_type(0)) : nullptr;
            const int64_t lp_nav = (lpool && lpool->total_shares.value > 0)
                ? lpool->free_balance.value + lpool->allocated_balance.value + lpool->leverage_fund_used.value : 0;
            const int64_t lp_total_shares = (lpool ? lpool->total_shares.value : 0);
            const int64_t lp_nav_shares = (lp_nav > 0)
                ? (asset(share_type(lp_nav), TOKEN_SYMBOL) * vsh_price).amount.value : 0;
            auto lazy_vote_weight = [&](const account_name_type& acct) -> int64_t {
                if (lp_nav <= 0 || lp_total_shares <= 0) return 0;
                const auto& ldidx = get_index<pm_lazy_deposit_index>().indices().get<by_deposit_account>();
                auto d = ldidx.find(acct);
                if (d == ldidx.end() || d->shares.value <= 0) return 0;
                int64_t viz = (int64_t)(fc::uint128_t((uint64_t)lp_nav)
                              * fc::uint128_t((uint64_t)d->shares.value)
                              / fc::uint128_t((uint64_t)lp_total_shares)).lo;
                if (viz <= 0) return 0;
                return (asset(share_type(viz), TOKEN_SYMBOL) * vsh_price).amount.value;
            };

            const auto &idx0 = get_index<committee_request_index>().indices().get<by_status>();
            auto itr0 = idx0.lower_bound(0);
            while (itr0 != idx0.end() &&
                   itr0->status == 0) {
                const auto &cur_request = *itr0;
                ++itr0;
                if(cur_request.end_time <= head_block_time()){
                    share_type max_rshares = 0;
                    share_type actual_rshares = 0;
                    share_type calculated_payment = 0;
                    share_type approve_min_shares = 0;
                    const auto &vote_idx = get_index<committee_vote_index>().indices().get<by_request_id>();
                    auto vote_itr = vote_idx.lower_bound(cur_request.request_id);
                    while (vote_itr != vote_idx.end() &&
                           vote_itr->request_id == cur_request.request_id) {
                        const auto &cur_vote = *vote_itr;
                        ++vote_itr;
                        const auto &voter_account = get_account(cur_vote.voter);
                        int64_t vw = voter_account.effective_vesting_shares().amount.value
                                   + lazy_vote_weight(cur_vote.voter); // + lazy-pool stake (HF14)
                        max_rshares+=vw;
                        actual_rshares+=vw*cur_vote.vote_percent/CHAIN_100_PERCENT;
                    }
                    approve_min_shares=(props.total_vesting_shares.amount + share_type(lp_nav_shares)) * consensus.median_props.committee_request_approve_min_percent / CHAIN_100_PERCENT;
                    if(has_hardfork(CHAIN_HARDFORK_2)){
                        if(approve_min_shares > max_rshares){
                            modify(cur_request, [&](committee_request_object &c) {
                                c.conclusion_time = head_block_time();
                                c.status = 2;
                            });
                            push_virtual_operation(committee_cancel_request_operation(cur_request.request_id));
                        }
                        else{
                            if(actual_rshares<=0){//negative result
                                modify(cur_request, [&](committee_request_object &c) {
                                    c.conclusion_payout_amount=asset(0,TOKEN_SYMBOL);
                                    c.conclusion_time = head_block_time();
                                    c.status = 3;
                                });
                                push_virtual_operation(committee_cancel_request_operation(cur_request.request_id));
                            }
                            else{
                                calculated_payment=( ( fc::uint128_t(cur_request.required_amount_max.amount) * ( fc::uint128_t(CHAIN_100_PERCENT) * fc::uint128_t(actual_rshares) / fc::uint128_t(max_rshares) ) ) / fc::uint128_t(CHAIN_100_PERCENT) ).to_uint64();
                                asset conclusion_payout_amount = asset(calculated_payment, TOKEN_SYMBOL);
                                if(cur_request.required_amount_min.amount > conclusion_payout_amount.amount){
                                    modify(cur_request, [&](committee_request_object &c) {
                                        c.conclusion_payout_amount=conclusion_payout_amount;
                                        c.conclusion_time = head_block_time();
                                        c.status = 3;
                                    });
                                    push_virtual_operation(committee_cancel_request_operation(cur_request.request_id));
                                }
                                else{
                                    modify(cur_request, [&](committee_request_object &c) {
                                        c.conclusion_payout_amount=conclusion_payout_amount;
                                        c.conclusion_time = head_block_time();
                                        c.remain_payout_amount=conclusion_payout_amount;
                                        c.status = 4;
                                    });
                                    push_virtual_operation(committee_approve_request_operation(cur_request.request_id));
                                }
                            }
                        }
                    }
                    else{
                        modify(cur_request, [&](committee_request_object &c) {
                            c.conclusion_time = head_block_time();
                            c.status = 2;
                        });
                        push_virtual_operation(committee_cancel_request_operation(cur_request.request_id));
                    }
                }
            }
            // HF16: COMMITTEE_REQUEST_PROCESSING is already in native 1 s blocks (10 min cadence).
            if ((head_block_num() % COMMITTEE_REQUEST_PROCESSING) != 0) return;
            uint32_t committee_payment_request_count = 1;
            const auto &idx4_count = get_index<committee_request_index>().indices().get<by_status>();
            auto itr3 = idx4_count.lower_bound(4);
            while (itr3 != idx4_count.end() &&
                   itr3->status == 4) {
                committee_payment_request_count++;
                ++itr3;
            }

            const auto &dgp = get_dynamic_global_properties();
            asset max_payment_per_request=asset(dgp.committee_fund.amount/committee_payment_request_count, TOKEN_SYMBOL);

            const auto &idx4 = get_index<committee_request_index>().indices().get<by_status>();
            auto itr = idx4.lower_bound(4);
            while (itr != idx4.end() &&
                   itr->status == 4) {
                const auto &cur_request = *itr;
                ++itr;
                share_type current_payment=std::min(max_payment_per_request.amount, cur_request.remain_payout_amount.amount).value;//int64
                const auto &worker_account = get_account(cur_request.worker);
                modify(worker_account, [&](account_object& w) {
                    w.balance += current_payment;
                });
                modify(dgp, [&](dynamic_global_property_object& dgpo) {
                    dgpo.committee_fund.amount -= current_payment;
                });
                push_virtual_operation(committee_pay_request_operation(cur_request.worker, cur_request.request_id, asset(current_payment, TOKEN_SYMBOL)));
                modify(cur_request, [&](committee_request_object& c) {
                    c.payout_amount.amount += current_payment;
                    c.remain_payout_amount.amount -= current_payment;
                    c.last_payout_time = head_block_time();
                    if(c.remain_payout_amount.amount.value<=0){
                        c.status = 5;
                        c.payout_time = head_block_time();
                        push_virtual_operation(committee_payout_request_operation(cur_request.request_id));
                    }
                });
            }
        }

        void database::update_validator_schedule() {
            if ((head_block_num() % ( CHAIN_MAX_VALIDATORS * CHAIN_BLOCK_VALIDATOR_REPEAT ) ) != 0) return;

            if (_debug_block_production) ilog("DEBUG_CRASH: update_validator_schedule ENTER at block ${b}", ("b", head_block_num()));

            if(has_hardfork(CHAIN_HARDFORK_6)){//remove expired validator penalty
                const auto &idx = get_index<validator_penalty_expire_index>().indices().get<by_expiration>();
                auto itr = idx.begin();

                while(itr != idx.end()) {
                    const auto &current = *itr;
                    ++itr;
                    if(current.expires <= head_block_time()){
                        const auto &validator_obj = get_validator(current.validator);
                        modify(validator_obj, [&](validator_object &w) {
                            w.penalty_percent-=current.penalty_percent;
                            w.counted_votes=(fc::uint128_t(w.votes) - (fc::uint128_t(w.votes) * std::min(w.penalty_percent,uint32_t(CHAIN_100_PERCENT)) / CHAIN_100_PERCENT )).to_uint64();
                        });
                        remove(current);
                    }
                }
            }

            vector<account_name_type> active_validators;
            active_validators.reserve(CHAIN_MAX_VALIDATORS);

            vector<account_name_type> support_validators;
            support_validators.reserve(CHAIN_MAX_VALIDATORS);

            /// Add the highest voted validators
            flat_set<validator_id_type> selected_voted;
            selected_voted.reserve(CHAIN_MAX_TOP_VALIDATORS);

            const auto &widx = get_index<validator_index>().indices().get<by_counted_vote_name>();
            for (auto itr = widx.begin();
                 itr != widx.end() &&
                 selected_voted.size() < CHAIN_MAX_TOP_VALIDATORS;
                 ++itr) {
                if (itr->signing_key == public_key_type()) {
                    continue;
                }
                // Exclude committee/emergency validator from top validator selection.
                // It fills gaps via the hybrid schedule, not through normal voting.
                if (has_hardfork(CHAIN_HARDFORK_12) &&
                    itr->owner == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT) {
                    continue;
                }
                selected_voted.insert(itr->id);
                active_validators.push_back(itr->owner);
                modify(*itr, [&](validator_object &wo) { wo.schedule = validator_object::top; });
            }

            /// Add the running validators in the lead
            const validator_schedule_object &wso = get_validator_schedule_object();
            fc::uint128_t new_virtual_time = wso.current_virtual_time;
            const auto &schedule_idx = get_index<validator_index>().indices().get<by_schedule_time>();
            auto sitr = schedule_idx.begin();
            vector<decltype(sitr)> processed_validators;
            for (auto validator_count = selected_voted.size();
                 sitr != schedule_idx.end() &&
                 validator_count < CHAIN_MAX_VALIDATORS;
                 ++sitr) {
                new_virtual_time = sitr->virtual_scheduled_time; /// everyone advances to at least this time
                processed_validators.push_back(sitr);

                if (sitr->signing_key == public_key_type()) {
                    continue;
                } /// skip validators without a valid block signing key

                // Exclude committee/emergency validator from support selection
                if (has_hardfork(CHAIN_HARDFORK_12) &&
                    sitr->owner == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT) {
                    continue;
                }

                if (selected_voted.find(sitr->id) == selected_voted.end()) {
                    support_validators.push_back(sitr->owner);
                    modify(*sitr, [&](validator_object &wo) { wo.schedule = validator_object::support; });
                    ++validator_count;
                }
            }

            /// Update virtual schedule of processed validators
            bool reset_virtual_time = false;
            for (auto itr = processed_validators.begin();
                 itr != processed_validators.end(); ++itr) {
                auto new_virtual_scheduled_time = new_virtual_time +
                                                  VIRTUAL_SCHEDULE_LAP_LENGTH2 /
                                                  ((*itr)->counted_votes.value + 1);
                if (new_virtual_scheduled_time < new_virtual_time) {
                    reset_virtual_time = true; /// overflow
                    break;
                }
                modify(*(*itr), [&](validator_object &wo) {
                    wo.virtual_position = fc::uint128_t();
                    wo.virtual_last_update = new_virtual_time;
                    wo.virtual_scheduled_time = new_virtual_scheduled_time;
                });
            }
            if (reset_virtual_time) {
                new_virtual_time = fc::uint128_t();
                reset_virtual_schedule_time();
            }

            // HF12 excludes the committee validator from the normal top/support selection:
            // it is supposed to fill gaps through the emergency hybrid schedule. On a fresh
            // committee-only chain (vizd:testnet) that has just crossed HF12 while NOT in
            // emergency mode, that leaves every slot empty: the normal build stores an empty name,
            // and the update_median_validator_props() below then calls get_validator("") on
            // the apply path, so block 13 can never be applied (issue #301). Fall back to
            // the committee validator when no other validator holds a signing key so the
            // genesis schedule stays non-empty. Non-emergency only on purpose: during
            // emergency the hybrid override pads the schedule, and counting committee as a
            // real validator here would break the exit-quorum rule (real_validator_slots).
            if (has_hardfork(CHAIN_HARDFORK_12) &&
                !get_dynamic_global_properties().emergency_consensus_active &&
                active_validators.empty() && support_validators.empty()) {
                const auto& committee_idx = get_index<validator_index>().indices().get<by_name>();
                auto committee_itr = committee_idx.find(CHAIN_EMERGENCY_VALIDATOR_ACCOUNT);
                if (committee_itr != committee_idx.end() &&
                    committee_itr->signing_key != public_key_type()) {
                    active_validators.push_back(committee_itr->owner);
                    modify(*committee_itr, [&](validator_object& wo) { wo.schedule = validator_object::top; });
                }
            }

            FC_ASSERT( ( active_validators.size() + support_validators.size() ) <= CHAIN_MAX_VALIDATORS, "Number of active validators cannot be more than CHAIN_MAX_VALIDATORS",
                    ("active_validators.size()", active_validators.size())("support_validators.size()", support_validators.size())("CHAIN_MAX_VALIDATORS", CHAIN_MAX_VALIDATORS));

            auto majority_version = wso.majority_version;

            flat_map<version, uint32_t, std::greater<version>> validator_versions;
            flat_map<std::tuple<hardfork_version, time_point_sec>, uint32_t> hardfork_version_votes;

            const dynamic_global_property_object &_dgp = get_dynamic_global_properties();

            for (uint32_t i = 0; i < wso.num_scheduled_validators; i+=CHAIN_BLOCK_VALIDATOR_REPEAT) {
                auto wname = wso.current_shuffled_validators[i];

                // During emergency mode, exclude committee validator from hardfork vote tally.
                // Committee occupies multiple schedule slots but is a single entity with
                // default (0.0.0) version fields. Counting it would:
                //   - Inflate its vote weight (counted once per slot, not once per validator)
                //   - Drag majority_version to 0.0.0
                //   - Block any hardfork from reaching CHAIN_HARDFORK_REQUIRED_VALIDATORS
                if (has_hardfork(CHAIN_HARDFORK_12) && _dgp.emergency_consensus_active &&
                    wname == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT) {
                    continue;
                }

                auto validator = get_validator(wname);
                if (validator_versions.find(validator.running_version) ==
                    validator_versions.end()) {
                    validator_versions[validator.running_version] = 1;
                } else {
                    validator_versions[validator.running_version] += 1;
                }

                auto version_vote = std::make_tuple(validator.hardfork_version_vote, validator.hardfork_time_vote);
                if (hardfork_version_votes.find(version_vote) ==
                    hardfork_version_votes.end()) {
                    hardfork_version_votes[version_vote] = 1;
                } else {
                    hardfork_version_votes[version_vote] += 1;
                }
            }

            int validators_on_version = 0;
            auto ver_itr = validator_versions.begin();

            // The map should be sorted highest version to smallest, so we iterate until we hit the majority of validators on at least this version
            while (ver_itr != validator_versions.end()) {
                validators_on_version += ver_itr->second;

                if (validators_on_version >=
                    CHAIN_HARDFORK_REQUIRED_VALIDATORS) {
                    majority_version = ver_itr->first;
                    break;
                }

                ++ver_itr;
            }

            auto hf_itr = hardfork_version_votes.begin();

            while (hf_itr != hardfork_version_votes.end()) {
                if (hf_itr->second >= CHAIN_HARDFORK_REQUIRED_VALIDATORS) {
                    const auto &hfp = get_hardfork_property_object();
                    if (hfp.next_hardfork != std::get<0>(hf_itr->first) ||
                        hfp.next_hardfork_time !=
                        std::get<1>(hf_itr->first)) {

                        modify(hfp, [&](hardfork_property_object &hpo) {
                            hpo.next_hardfork = std::get<0>(hf_itr->first);
                            hpo.next_hardfork_time = std::get<1>(hf_itr->first);
                        });
                    }
                    break;
                }

                ++hf_itr;
            }

            // We no longer have a majority
            if (hf_itr == hardfork_version_votes.end()) {
                modify(get_hardfork_property_object(), [&](hardfork_property_object &hpo) {
                    hpo.next_hardfork = hpo.current_hardfork_version;
                });
            }

            if (_debug_block_production) ilog("DEBUG_CRASH: schedule normal build: active=${a} support=${s}",
                 ("a", active_validators.size())("s", support_validators.size()));

            modify(wso, [&](validator_schedule_object &_wso) {
                // active validators has exactly CHAIN_MAX_VALIDATORS elements, asserted above
                size_t j = 0;
                size_t support_validators_count = support_validators.size();
                size_t active_validators_count = active_validators.size();
                size_t sum_validators_count = support_validators_count+active_validators_count;
                for( size_t i = 0; i < sum_validators_count; i++ )
                {
                    if(active_validators_count > 0){
                        --active_validators_count;
                        for(int repeat=0; repeat < CHAIN_BLOCK_VALIDATOR_REPEAT; ++repeat){
                            _wso.current_shuffled_validators[j] = active_validators[i];
                            ++j;
                        }
                    }
                    if(support_validators_count > 0){
                        --support_validators_count;
                        for(int repeat=0; repeat < CHAIN_BLOCK_VALIDATOR_REPEAT; ++repeat){
                            _wso.current_shuffled_validators[j] = support_validators[i];
                            ++j;
                        }
                    }
                }

                for (size_t i = sum_validators_count * CHAIN_BLOCK_VALIDATOR_REPEAT;
                     i < ( CHAIN_MAX_VALIDATORS * CHAIN_BLOCK_VALIDATOR_REPEAT ); i++) {
                    _wso.current_shuffled_validators[i] = account_name_type();
                }

                _wso.num_scheduled_validators = std::max<uint8_t>(sum_validators_count * CHAIN_BLOCK_VALIDATOR_REPEAT , 1);

                /* // VIZ remove randomization
                /// shuffle current shuffled validators
                auto now_hi =
                        uint64_t(head_block_time().sec_since_epoch()) << 32;
                for (uint32_t i = 0; i < _wso.num_scheduled_validators; ++i) {
                    /// High performance random generator
                    /// http://xorshift.di.unimi.it/
                    uint64_t k = now_hi + uint64_t(i) * 2685821657736338717ULL;
                    k ^= (k >> 12);
                    k ^= (k << 25);
                    k ^= (k >> 27);
                    k *= 2685821657736338717ULL;

                    uint32_t jmax = _wso.num_scheduled_validators - i;
                    uint32_t j = i + k % jmax;
                    std::swap(_wso.current_shuffled_validators[i],
                            _wso.current_shuffled_validators[j]);
                }
                */

                _wso.current_virtual_time = new_virtual_time;
                _wso.next_shuffle_block_num =
                        head_block_num() + _wso.num_scheduled_validators;
                _wso.majority_version = majority_version;
            });

            if (_debug_block_production) ilog("DEBUG_CRASH: schedule normal build done, num_scheduled=${n}",
                 ("n", wso.num_scheduled_validators));

            // === HARDFORK 12: EMERGENCY HYBRID SCHEDULE ===
            // Must run BEFORE update_median_validator_props() because the normal
            // schedule above may have zeroed all slots (no validators have valid keys
            // during emergency). The hybrid override fills empty slots with committee.
            const dynamic_global_property_object &emergency_dgp = get_dynamic_global_properties();

            // === HARDFORK 17: DECIDE THE EXIT BEFORE THE HYBRID OVERRIDE ===
            //
            // Two things change here, and they only make sense together:
            //  * the threshold is the quorum of the schedule size measured on entry into this
            //    episode (floored at half the maximum schedule), not the constant
            //    75% of CHAIN_MAX_VALIDATORS — see emergency_exit_threshold_effective();
            //  * the check runs on the NORMAL schedule built a few lines above, so an exiting
            //    block never runs the hybrid override. Previously the override padded the
            //    schedule to 21 slots and only then did the old check fire, which left up to 20
            //    blocks (until the next 21-block rebuild) demanding quorum(21) = 15 signatures
            //    from at most R real signers.
            //
            // The count is of slots whose name is not empty: the normal build only schedules
            // validators that hold a signing key (and never the committee account), so a
            // non-empty slot at this point is a real validator that can sign right now.
            bool exited_emergency = false;
            if (has_hardfork(CHAIN_HARDFORK_12) && has_hardfork(CHAIN_HARDFORK_17) &&
                emergency_dgp.emergency_consensus_active) {
                const validator_schedule_object &normal_wso = get_validator_schedule_object();
                uint32_t real_validator_slots = 0;
                for (uint32_t i = 0; i < normal_wso.num_scheduled_validators; i += CHAIN_BLOCK_VALIDATOR_REPEAT) {
                    if (normal_wso.current_shuffled_validators[i] != account_name_type())
                        ++real_validator_slots;
                }

                const uint32_t exit_threshold =
                    emergency_exit_threshold_effective(emergency_dgp.emergency_schedule_size_on_entry);

                if (real_validator_slots >= exit_threshold) {
                    modify(emergency_dgp, [&](dynamic_global_property_object &_dgp) {
                        _dgp.emergency_consensus_active = false;
                    });
                    _fork_db.set_emergency_mode(false);
                    ilog("EMERGENCY CONSENSUS MODE deactivated at block ${b} (HF17 rule). "
                         "${r} real validators active, ${n} scheduled on entry (threshold: ${t}).",
                         ("b", head_block_num())
                         ("r", real_validator_slots)
                         ("n", emergency_dgp.emergency_schedule_size_on_entry)
                         ("t", exit_threshold));
                    exited_emergency = true;
                }
            }

            if (has_hardfork(CHAIN_HARDFORK_12) && !exited_emergency &&
                get_dynamic_global_properties().emergency_consensus_active) {
                if (_debug_block_production) ilog("DEBUG_CRASH: hybrid override ENTER");
                const validator_schedule_object &emergency_wso = get_validator_schedule_object();
                uint32_t real_validator_slots = 0;
                uint32_t committee_slots = 0;

                modify(emergency_wso, [&](validator_schedule_object &_wso) {

                    // First pass: replace unavailable/empty slots with committee
                    // Iterate the FULL schedule (CHAIN_MAX_VALIDATORS), not just
                    // num_scheduled_validators, because the normal schedule may have
                    // set num_scheduled_validators < CHAIN_MAX_VALIDATORS when fewer
                    // validators have valid signing keys.
                    for (int i = 0; i < CHAIN_MAX_VALIDATORS;
                         i += CHAIN_BLOCK_VALIDATOR_REPEAT) {
                        // Read from slot i, but only if within current num_scheduled_validators
                        const auto &wname = (i < _wso.num_scheduled_validators)
                            ? _wso.current_shuffled_validators[i]
                            : account_name_type();

                        if (wname == account_name_type()) {
                            // Empty slot -> assign committee
                            for (int j = 0; j < CHAIN_BLOCK_VALIDATOR_REPEAT; ++j) {
                                _wso.current_shuffled_validators[i+j] =
                                    CHAIN_EMERGENCY_VALIDATOR_ACCOUNT;
                            }
                            committee_slots++;
                            continue;
                        }

                        const auto *w = find_validator(wname);
                        bool validator_available = w &&
                            w->signing_key != public_key_type();

                        if (!validator_available) {
                            for (int j = 0; j < CHAIN_BLOCK_VALIDATOR_REPEAT; ++j) {
                                _wso.current_shuffled_validators[i+j] =
                                    CHAIN_EMERGENCY_VALIDATOR_ACCOUNT;
                            }
                            committee_slots++;
                        } else {
                            real_validator_slots++;
                        }
                    }

                    // Expand num_scheduled_validators to CHAIN_MAX_VALIDATORS so that
                    // committee slots are included in the production cycle.
                    _wso.num_scheduled_validators = CHAIN_MAX_VALIDATORS * CHAIN_BLOCK_VALIDATOR_REPEAT;
                    _wso.next_shuffle_block_num =
                        head_block_num() + _wso.num_scheduled_validators;

                    dlog(DB_LOG_YELLOW "Emergency hybrid schedule: ${r} real validator slots, "
                         "${c} committee slots" DB_LOG_RESET,
                         ("r", real_validator_slots)
                         ("c", committee_slots));
                });

                if (_debug_block_production) ilog("DEBUG_CRASH: hybrid override done, real=${r} committee=${c} num_scheduled=${n}",
                     ("r", real_validator_slots)("c", committee_slots)("n", emergency_wso.num_scheduled_validators));

                // Sync committee validator props/hardfork-vote with the latest median
                // and current hardfork state. This runs every schedule update so that
                // if real validators change their chain_properties during emergency, the
                // committee's props stay in sync and don't skew the next median
                // computation. Also keeps hardfork vote aligned with the currently
                // applied on-chain version.
                auto committee_wit_itr = get_index<validator_index>().indices().get<by_name>().find(CHAIN_EMERGENCY_VALIDATOR_ACCOUNT);
                if (committee_wit_itr != get_index<validator_index>().indices().get<by_name>().end()) {
                    const auto &latest_hfp = get_hardfork_property_object();
                    const auto &latest_wso = get_validator_schedule_object();
                    modify(*committee_wit_itr, [&](validator_object &w) {
                        w.props = latest_wso.median_props;
                        w.running_version = CHAIN_VERSION;
                        w.hardfork_version_vote = latest_hfp.current_hardfork_version;
                        w.hardfork_time_vote = latest_hfp.processed_hardforks[latest_hfp.last_hardfork];
                        // Re-assert the committee signing key every schedule update while
                        // emergency is active. If it was ever blanked (e.g. by the missed-
                        // block logic before the is_emergency_committee guard, or any other
                        // path), production halts because the validator plugin treats a zero
                        // key as not_my_turn. Restoring it here lets a stuck network self-heal
                        // on the next schedule update instead of needing a manual transaction.
                        if (w.signing_key != CHAIN_EMERGENCY_VALIDATOR_PUBLIC_KEY) {
                            elog("Emergency consensus: restoring blanked committee signing_key "
                                 "(was ${k}) at block ${b}",
                                 ("k", w.signing_key)("b", head_block_num()));
                            w.signing_key = CHAIN_EMERGENCY_VALIDATOR_PUBLIC_KEY;
                        }
                    });
                }


                // EXIT CONDITION: enough real validators have re-enabled.
                //
                // What this number actually is: a constant derived from CHAIN_MAX_VALIDATORS
                // (21 * 75% -> 15), NOT a share of the validators that currently hold a key.
                // Two consequences, both read off the code rather than intended by it:
                //   * the hybrid override above pads the schedule to CHAIN_MAX_VALIDATORS slots,
                //     so at this point the schedule always numbers 21 and 15 of them is 71%, not
                //     ">= 75%" (21 * 7500 / 10000 truncates 15.75 down to 15);
                //   * if fewer than 15 validators hold a signing key, the exit never fires, even
                //     though normal consensus afterwards would only need emergency_quorum_for(n)
                //     of them (10 for 14 validators).
                // Changing the number changes the moment the chain leaves emergency and therefore
                // needs a hardfork gate; this comment only states what the code does today. From
                // HF17 on, exits are decided earlier in this function (before the override) and
                // this path is switched off entirely: on the production config its threshold (15)
                // can never be below the HF17 one, but the testnet build (CHAIN_MAX_VALIDATORS=1)
                // computes 0 here and would end emergency with zero real validators — leaving a
                // committee-only padded schedule behind a rule that then demands a parent QC.
                uint32_t exit_threshold = (CHAIN_MAX_VALIDATORS * CHAIN_IRREVERSIBLE_THRESHOLD) / CHAIN_100_PERCENT;
                if (!has_hardfork(CHAIN_HARDFORK_17) && real_validator_slots >= exit_threshold) {
                    modify(emergency_dgp, [&](dynamic_global_property_object &_dgp) {
                        _dgp.emergency_consensus_active = false;
                    });

                    // Notify fork_db that emergency mode has ended
                    _fork_db.set_emergency_mode(false);

                    ilog("EMERGENCY CONSENSUS MODE deactivated at block ${b}. "
                         "${r} real validators active (threshold: ${t}).",
                         ("b", head_block_num())
                         ("r", real_validator_slots)
                         ("t", exit_threshold));
                }
            }

            update_median_validator_props();
        }

        void database::update_median_validator_props() {
            const validator_schedule_object &wso = get_validator_schedule_object();
            const dynamic_global_property_object &median_dgp = get_dynamic_global_properties();

            /// fetch all validator objects (excluding committee during emergency)
            vector<const validator_object *> active;
            active.reserve(wso.num_scheduled_validators);
            for (int i = 0; i < wso.num_scheduled_validators; i+=CHAIN_BLOCK_VALIDATOR_REPEAT) {
                const auto &wname = wso.current_shuffled_validators[i];
                // An empty slot has no validator object; get_validator("") throws on the
                // apply path. Skip it (the same guard as the missed-slot loop in
                // update_global_dynamic_data). If every slot is empty, active stays empty
                // and the median is left unchanged just below.
                if (wname == account_name_type()) {
                    continue;
                }
                // During emergency mode, exclude committee validator from median computation.
                // Committee has default chain_properties (zero fees, zero sizes) and
                // occupies multiple schedule slots, which would skew the median.
                if (has_hardfork(CHAIN_HARDFORK_12) && median_dgp.emergency_consensus_active &&
                    wname == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT) {
                    continue;
                }
                active.push_back(&get_validator(wname));
            }

            if (active.empty()) {
                // All committee, no real validators to compute median from.
                // Keep existing median_props unchanged.
                return;
            }

            chain_properties_pm median_props;
            auto median = active.size() / 2;

            auto calc_median = [&](auto&& param) {
                std::nth_element(
                    active.begin(), active.begin() + median, active.end(),
                    [&](const auto* a, const auto* b) {
                        return a->props.*param < b->props.*param;
                    }
                );
                median_props.*param = active[median]->props.*param;
            };

            calc_median(&chain_properties_init::account_creation_fee);
            calc_median(&chain_properties_init::maximum_block_size);
            calc_median(&chain_properties_init::create_account_delegation_ratio);
            calc_median(&chain_properties_init::create_account_delegation_time);
            calc_median(&chain_properties_init::min_delegation);
            calc_median(&chain_properties_init::min_curation_percent);
            if(has_hardfork(CHAIN_HARDFORK_1)){
                calc_median(&chain_properties_init::max_curation_percent);
            }
            calc_median(&chain_properties_init::bandwidth_reserve_percent);
            calc_median(&chain_properties_init::bandwidth_reserve_below);
            calc_median(&chain_properties_init::flag_energy_additional_cost);
            calc_median(&chain_properties_init::vote_accounting_min_rshares);
            calc_median(&chain_properties_init::committee_request_approve_min_percent);
            if(has_hardfork(CHAIN_HARDFORK_4)){
                calc_median(&chain_properties_hf4::inflation_validator_percent);
                calc_median(&chain_properties_hf4::inflation_ratio_committee_vs_reward_fund);
                calc_median(&chain_properties_hf4::inflation_recalc_period);
            }
            if(has_hardfork(CHAIN_HARDFORK_6)){
                calc_median(&chain_properties_hf6::data_operations_cost_additional_bandwidth);
                calc_median(&chain_properties_hf6::validator_miss_penalty_percent);
                calc_median(&chain_properties_hf6::validator_miss_penalty_duration);
            }
            if(has_hardfork(CHAIN_HARDFORK_9)){
                calc_median(&chain_properties_hf9::create_invite_min_balance);
                calc_median(&chain_properties_hf9::committee_create_request_fee);
                calc_median(&chain_properties_hf9::create_paid_subscription_fee);
                calc_median(&chain_properties_hf9::account_on_sale_fee);
                calc_median(&chain_properties_hf9::subaccount_on_sale_fee);
                calc_median(&chain_properties_hf9::validator_declaration_fee);
                calc_median(&chain_properties_hf9::withdraw_intervals);
            }
            if(has_hardfork(CHAIN_HARDFORK_13)){
                calc_median(&chain_properties_hf13::distribution_epoch_length);
            }
            if(has_hardfork(CHAIN_HARDFORK_14)){
                calc_median(&chain_properties_pm::pm_oracle_registration_fee);
                calc_median(&chain_properties_pm::pm_min_oracle_insurance);
                calc_median(&chain_properties_pm::pm_market_creation_fee);
                calc_median(&chain_properties_pm::pm_min_liquidity);
                calc_median(&chain_properties_pm::pm_max_outcomes);
                calc_median(&chain_properties_pm::pm_max_market_duration);
                calc_median(&chain_properties_pm::pm_max_oracle_fee_percent);
                calc_median(&chain_properties_pm::pm_oracle_accept_window_sec);
                calc_median(&chain_properties_pm::pm_listing_min_coverage_percent);
                calc_median(&chain_properties_pm::pm_betting_min_coverage_percent);
                calc_median(&chain_properties_pm::pm_default_time_penalty_percent);
                calc_median(&chain_properties_pm::pm_max_time_penalty);
                calc_median(&chain_properties_pm::pm_dispute_fee);
                calc_median(&chain_properties_pm::pm_dispute_grace_sec);
                calc_median(&chain_properties_pm::pm_oracle_dispute_response_sec);
                calc_median(&chain_properties_pm::pm_dispute_auto_close_sec);
                calc_median(&chain_properties_pm::pm_dispute_vote_period_sec);
                calc_median(&chain_properties_pm::pm_dispute_approve_min_percent);
                calc_median(&chain_properties_pm::pm_oracle_penalty_percent);
                calc_median(&chain_properties_pm::pm_no_contest_penalty_percent);
                calc_median(&chain_properties_pm::pm_dispute_reward_multiplier);
                calc_median(&chain_properties_pm::pm_batch_epoch_blocks);
                calc_median(&chain_properties_pm::pm_reveal_window_blocks);
                calc_median(&chain_properties_pm::pm_commit_no_reveal_penalty_percent);
                calc_median(&chain_properties_pm::pm_min_batch_bet);
                calc_median(&chain_properties_pm::pm_commit_reveal_enabled);
                calc_median(&chain_properties_pm::pm_processing_cap_per_block);
                // #432 A/D: both must be median-voted like every sibling — a PM param that is
                // declared and validated but never enters this loop stays frozen at the code
                // default and is silently un-votable (the pm_closed_market_retention_sec bug).
                calc_median(&chain_properties_pm::pm_min_bet);
                calc_median(&chain_properties_pm::pm_settle_rows_per_block);
                calc_median(&chain_properties_pm::committee_votes_per_request);
                calc_median(&chain_properties_pm::committee_vote_min_vesting);
                calc_median(&chain_properties_pm::pm_dispute_votes_per_market);
                calc_median(&chain_properties_pm::pm_dispute_vote_min_vesting);
                calc_median(&chain_properties_pm::pm_lazy_pool_enabled);
                calc_median(&chain_properties_pm::pm_lazy_alloc_percent);
                calc_median(&chain_properties_pm::pm_lazy_max_total_alloc_percent);
                calc_median(&chain_properties_pm::pm_lazy_lock_sec);
                calc_median(&chain_properties_pm::pm_lazy_recall_step_percent);
                calc_median(&chain_properties_pm::pm_lazy_emergency_penalty_percent);
                calc_median(&chain_properties_pm::pm_lazy_min_liquidity_fee_percent);
                calc_median(&chain_properties_pm::pm_leverage_enabled);
                calc_median(&chain_properties_pm::pm_leverage_fund_percent);
                calc_median(&chain_properties_pm::pm_leverage_max_per_position_bp);
                calc_median(&chain_properties_pm::pm_leverage_pool_profit_percent);
                calc_median(&chain_properties_pm::pm_leverage_safety_margin_percent);
                calc_median(&chain_properties_pm::pm_leverage_max_slippage_percent);
                calc_median(&chain_properties_pm::pm_leverage_min_market_liquidity);
                calc_median(&chain_properties_pm::pm_leverage_max_position_ratio_percent);
                calc_median(&chain_properties_pm::pm_leverage_expiration_buffer_sec);
                calc_median(&chain_properties_pm::pm_leverage_m_factor_percent);
                calc_median(&chain_properties_pm::pm_leverage_funding_rate_ppm_per_day);
                calc_median(&chain_properties_pm::pm_conversion_profit_cost_percent);
                calc_median(&chain_properties_pm::pm_early_exit_reward_cap_percent);
                calc_median(&chain_properties_pm::pm_closed_market_retention_sec);
            }

            modify(wso, [&](validator_schedule_object &_wso) {
                _wso.median_props = median_props;
            });

            modify(get_dynamic_global_properties(), [&](dynamic_global_property_object &_dgpo) {
                _dgpo.maximum_block_size = median_props.maximum_block_size;
            });
        }

        void database::adjust_proxied_validator_votes(const account_object &a,
                const std::array<share_type,
                        CHAIN_MAX_PROXY_RECURSION_DEPTH + 1> &delta,
                int depth) {
            if (a.proxy != CHAIN_PROXY_TO_SELF_ACCOUNT) {
                /// nested proxies are not supported, vote will not propagate
                if (depth >= CHAIN_MAX_PROXY_RECURSION_DEPTH) {
                    return;
                }

                const auto &proxy = get_account(a.proxy);

                modify(proxy, [&](account_object &a) {
                    for (int i = CHAIN_MAX_PROXY_RECURSION_DEPTH - depth - 1;
                         i >= 0; --i) {
                        a.proxied_vsf_votes[i + depth] += delta[i];
                    }
                });

                adjust_proxied_validator_votes(proxy, delta, depth + 1);
            } else {
                share_type total_delta = 0;
                for (int i = CHAIN_MAX_PROXY_RECURSION_DEPTH - depth;
                     i >= 0; --i) {
                    total_delta += delta[i];
                }
                adjust_validator_votes(a, total_delta);
            }
        }

        void database::adjust_proxied_validator_votes(const account_object &a, share_type delta, int depth) {
            if (a.proxy != CHAIN_PROXY_TO_SELF_ACCOUNT) {
                /// nested proxies are not supported, vote will not propagate
                if (depth >= CHAIN_MAX_PROXY_RECURSION_DEPTH) {
                    return;
                }

                const auto &proxy = get_account(a.proxy);

                modify(proxy, [&](account_object &a) {
                    a.proxied_vsf_votes[depth] += delta;
                });

                adjust_proxied_validator_votes(proxy, delta, depth + 1);
            } else {
                adjust_validator_votes(a, delta);
            }
        }

        void database::adjust_validator_votes(const account_object &a, share_type delta) {
            if(has_hardfork(CHAIN_HARDFORK_5)){//need to clear validator vote weight
                if(a.validators_voted_for > 0){
                    share_type fair_delta = delta / a.validators_voted_for;
                    modify(a, [&](account_object &acc) {
                        acc.validators_vote_weight += fair_delta;
                    });

                    const auto &vidx = get_index<validator_vote_index>().indices().get<by_account_validator>();
                    auto itr = vidx.lower_bound(boost::make_tuple(a.id, validator_id_type()));
                    while (itr != vidx.end() && itr->account == a.id) {
                        adjust_validator_vote(get(itr->validator), fair_delta);
                        ++itr;
                    }
                }
            }
            else{
                const auto &vidx = get_index<validator_vote_index>().indices().get<by_account_validator>();
                auto itr = vidx.lower_bound(boost::make_tuple(a.id, validator_id_type()));
                while (itr != vidx.end() && itr->account == a.id) {
                    adjust_validator_vote(get(itr->validator), delta);
                    ++itr;
                }
            }
        }

        void database::adjust_validator_vote(const validator_object &validator, share_type delta) {
            const validator_schedule_object &wso = get_validator_schedule_object();
            modify(validator, [&](validator_object &w) {
                auto delta_pos = w.counted_votes.value * (wso.current_virtual_time -
                                                  w.virtual_last_update);
                w.virtual_position += delta_pos;

                w.virtual_last_update = wso.current_virtual_time;

                w.votes += delta;
                if(has_hardfork(CHAIN_HARDFORK_5)){
                    if(w.votes < 0){
                        w.votes = 0;
                    }
                }
                if(has_hardfork(CHAIN_HARDFORK_6)){
                    w.counted_votes=(fc::uint128_t(w.votes) - (fc::uint128_t(w.votes) * std::min(w.penalty_percent,uint32_t(CHAIN_100_PERCENT)) / CHAIN_100_PERCENT )).to_uint64();
                }
                else{
                    w.counted_votes=w.votes;
                }

                FC_ASSERT(w.votes <=
                          get_dynamic_global_properties().total_vesting_shares.amount, "", ("w.votes", w.votes)("props", get_dynamic_global_properties().total_vesting_shares));

                w.virtual_scheduled_time = w.virtual_last_update +
                                           (VIRTUAL_SCHEDULE_LAP_LENGTH2 -
                                            w.virtual_position) /
                                           (w.counted_votes.value + 1);

                /** validators with a low number of votes could overflow the time field and end up with a scheduled time in the past */
                if (w.virtual_scheduled_time < wso.current_virtual_time) {
                    w.virtual_scheduled_time = fc::uint128_t::max_value();
                }
            });
        }

        void database::clear_validator_votes(const account_object &a) {
            const auto &vidx = get_index<validator_vote_index>().indices().get<by_account_validator>();
            auto itr = vidx.lower_bound(boost::make_tuple(a.id, validator_id_type()));
            while (itr != vidx.end() && itr->account == a.id) {
                const auto &current = *itr;
                ++itr;
                remove(current);
            }

            modify(a, [&](account_object &acc) {
                acc.validators_voted_for = 0;
                if(has_hardfork(CHAIN_HARDFORK_5)){//need to clear validator vote weight
                    acc.validators_vote_weight = 0;
                }
            });
        }

        void database::clear_null_account_balance() {
            const auto &null_account = get_account(CHAIN_NULL_ACCOUNT);
            asset total_tokens(0, TOKEN_SYMBOL);

            if (null_account.balance.amount > 0) {
                total_tokens += null_account.balance;
                adjust_balance(null_account, -null_account.balance);
            }

            if (null_account.vesting_shares.amount > 0) {
                const auto &gpo = get_dynamic_global_properties();
                auto converted_tokens = null_account.vesting_shares *
                                       gpo.get_vesting_share_price();

            modify(gpo, [&](dynamic_global_property_object &g) {
                g.total_vesting_shares -= null_account.vesting_shares;
                g.total_vesting_fund -= converted_tokens;
            });

            modify(null_account, [&](account_object &a) {
                a.vesting_shares.amount = 0;
            });

                total_tokens += converted_tokens;
            }

            if (total_tokens.amount > 0) {
                burn_asset(-total_tokens);
            }
        }

        void database::clear_anonymous_account_balance() {
            const auto &anonymous_account = get_account(CHAIN_ANONYMOUS_ACCOUNT);
            asset total_tokens(0, TOKEN_SYMBOL);

            if (anonymous_account.balance.amount > 0) {
                total_tokens += anonymous_account.balance;
                adjust_balance(anonymous_account, -anonymous_account.balance);
            }

            if (anonymous_account.vesting_shares.amount > 0) {
                const auto &gpo = get_dynamic_global_properties();
                auto converted_tokens = anonymous_account.vesting_shares *
                                       gpo.get_vesting_share_price();

            modify(gpo, [&](dynamic_global_property_object &g) {
                g.total_vesting_shares -= anonymous_account.vesting_shares;
                g.total_vesting_fund -= converted_tokens;
            });

            modify(anonymous_account, [&](account_object &a) {
                a.vesting_shares.amount = 0;
            });

                total_tokens += converted_tokens;
            }

            if (total_tokens.amount > 0) {
                burn_asset(-total_tokens);
            }
        }

        void database::claim_committee_account_balance() {
            const auto &gpo = get_dynamic_global_properties();
            const auto &committee_account = get_account(CHAIN_COMMITTEE_ACCOUNT);
            asset total_tokens(0, TOKEN_SYMBOL);

            if (committee_account.balance.amount > 0) {
                total_tokens += committee_account.balance;
                adjust_balance(committee_account, -committee_account.balance);
            }

            if (committee_account.vesting_shares.amount > 0) {
                auto converted_tokens = committee_account.vesting_shares *
                                       gpo.get_vesting_share_price();

                modify(gpo, [&](dynamic_global_property_object &g) {
                    g.total_vesting_shares -= committee_account.vesting_shares;
                    g.total_vesting_fund -= converted_tokens;
                });

                modify(committee_account, [&](account_object &a) {
                    a.vesting_shares.amount = 0;
                });

                total_tokens += converted_tokens;
            }

            if (total_tokens.amount > 0) {
                modify(gpo, [&](dynamic_global_property_object &g) {
                    g.committee_fund += total_tokens;
                });
            }
        }

/**
 * This method recursively tallies children_rshares for this post plus all of its parents,
 * TODO: this method can be skipped for validation-only nodes
 */
        void database::adjust_rshares(const content_object &c, fc::uint128_t old_rshares, fc::uint128_t new_rshares) {
            modify(c, [&](content_object &content) {
                content.children_rshares -= old_rshares;
                content.children_rshares += new_rshares;
            });
            if (c.depth) {
                adjust_rshares(get_content(c.parent_author, c.parent_permlink), old_rshares, new_rshares);
            } else {
                const auto &cprops = get_dynamic_global_properties();
                modify(cprops, [&](dynamic_global_property_object &p) {
                    p.total_reward_shares -= old_rshares;
                    p.total_reward_shares += new_rshares;
                });
            }
        }

        void database::update_master_authority(const account_object &account, const authority &master_authority) {
            if (head_block_num() >= 1) {
                create<master_authority_history_object>([&](master_authority_history_object &hist) {
                    hist.account = account.name;
                    hist.previous_master_authority = get<account_authority_object, by_account>(account.name).master;
                    hist.last_valid_time = head_block_time();
                });
            }

            modify(get<account_authority_object, by_account>(account.name), [&](account_authority_object &auth) {
                auth.master = master_authority;
                auth.last_master_update = head_block_time();
            });
            // Master change (account_update, recover_account): the agents die with the keys.
            wipe_agent_permissions(account.name);
        }

        account_keys_snapshot database::capture_account_keys(const account_name_type &name) const {
            const auto &auth = get<account_authority_object, by_account>(name);
            account_keys_snapshot k;
            k.master = auth.master;
            k.active = auth.active;
            k.regular = auth.regular;
            k.memo = get_account(name).memo_key;
            return k;
        }

        void database::record_key_changes(const account_name_type &name, const account_keys_snapshot &before) {
            if (!has_hardfork(CHAIN_HARDFORK_15))
                return;
            const account_keys_snapshot now = capture_account_keys(name);
            // The last block in which the old keys still held, and its time. While a block is being
            // applied the head is still the previous block, so this pair is deterministic and
            // consistent (number and time of the same block); the change itself lands in the next one.
            const uint32_t until_block = head_block_num();
            const time_point_sec until_time = head_block_time();

            auto write_authority = [&](uint8_t role, const authority &old_auth, const authority &new_auth) {
                if (old_auth == new_auth)
                    return;
                for (const auto &k : old_auth.key_auths) {
                    create<key_history_object>([&](key_history_object &h) {
                        h.account = name;
                        h.role = role;
                        h.key = k.first;
                        h.weight = k.second;
                        h.weight_threshold = old_auth.weight_threshold;
                        h.valid_until_block = until_block;
                        h.valid_until_time = until_time;
                    });
                }
                for (const auto &a : old_auth.account_auths) {
                    create<key_history_object>([&](key_history_object &h) {
                        h.account = name;
                        h.role = role;
                        h.auth_account = a.first;
                        h.weight = a.second;
                        h.weight_threshold = old_auth.weight_threshold;
                        h.valid_until_block = until_block;
                        h.valid_until_time = until_time;
                    });
                }
                // A change from an empty authority has no former signer to
                // record. Keep a zero-weight marker so last_key_change still
                // enforces the per-role cooldown on the next rotation.
                if (old_auth.key_auths.empty() && old_auth.account_auths.empty()) {
                    create<key_history_object>([&](key_history_object &h) {
                        h.account = name;
                        h.role = role;
                        h.weight_threshold = old_auth.weight_threshold;
                        h.valid_until_block = until_block;
                        h.valid_until_time = until_time;
                    });
                }
            };
            write_authority(key_role_master, before.master, now.master);
            write_authority(key_role_active, before.active, now.active);
            write_authority(key_role_regular, before.regular, now.regular);
            if (before.memo != now.memo) {
                create<key_history_object>([&](key_history_object &h) {
                    h.account = name;
                    h.role = key_role_memo;
                    h.key = before.memo;
                    h.valid_until_block = until_block;
                    h.valid_until_time = until_time;
                });
            }
        }

        time_point_sec database::last_key_change(const account_name_type &name, uint8_t role) const {
            const auto &idx = get_index<key_history_index>().indices().get<by_account_role>();
            // Rows of (name, role) are ordered by id = creation order; the last one is the latest change.
            auto itr = idx.upper_bound(boost::make_tuple(name, role));
            if (itr == idx.begin())
                return time_point_sec::min();
            --itr;
            if (itr->account != name || itr->role != role)
                return time_point_sec::min();
            return itr->valid_until_time;
        }

        void database::wipe_agent_permissions(const account_name_type &name) {
            if (!has_hardfork(CHAIN_HARDFORK_15))
                return;
            const auto &by_principal = get_index<agent_permission_index>().indices().get<by_permission_account>();
            for (auto it = by_principal.lower_bound(boost::make_tuple(name));
                 it != by_principal.end() && it->account == name;) {
                const auto &row = *it++;   // advance before remove: remove invalidates `it`
                remove(row);
            }
        }

        void database::process_vesting_withdrawals() {
            const auto &widx = get_index<account_index>().indices().get<by_next_vesting_withdrawal>();
            const auto &didx = get_index<withdraw_vesting_route_index>().indices().get<by_withdraw_route>();
            auto current = widx.begin();

            const auto &cprops = get_dynamic_global_properties();

            while (current != widx.end() &&
                   current->next_vesting_withdrawal <= head_block_time()) {
                const auto &from_account = *current;
                ++current;

                /**
      *  Let T = total tokens in vesting fund
      *  Let V = total vesting shares
      *  Let v = total vesting shares being cashed out
      *
      *  The user may withdraw vT / V tokens
      */
                share_type to_withdraw;
                if (from_account.to_withdraw - from_account.withdrawn <
                    from_account.vesting_withdraw_rate.amount) {
                    to_withdraw = std::min(from_account.vesting_shares.amount,
                            from_account.to_withdraw %
                            from_account.vesting_withdraw_rate.amount).value;
                } else {
                    to_withdraw = std::min(from_account.vesting_shares.amount, from_account.vesting_withdraw_rate.amount).value;
                }

                if(to_withdraw<0){
                    to_withdraw=0;
                }

                share_type vests_deposited_as_tokens = 0;
                share_type vests_deposited_as_vests = 0;
                asset total_tokens_converted = asset(0, TOKEN_SYMBOL);

                // Do two passes, the first for shares, the second for tokens. Try to maintain as much accuracy for shares as possible.
                for (auto itr = didx.upper_bound(boost::make_tuple(from_account.id, account_id_type()));
                     itr != didx.end() && itr->from_account == from_account.id;
                     ++itr) {
                    if (itr->auto_vest) {
                        share_type to_deposit = (
                                (fc::uint128_t(to_withdraw.value) *
                                 itr->percent) /
                                CHAIN_100_PERCENT).to_uint64();
                        vests_deposited_as_vests += to_deposit;

                        if (to_deposit > 0) {
                            const auto &to_account = get(itr->to_account);

                            modify(to_account, [&](account_object &a) {
                                a.vesting_shares.amount += to_deposit;
                            });

                            adjust_proxied_validator_votes(to_account, to_deposit);

                            push_virtual_operation(fill_vesting_withdraw_operation(from_account.name, to_account.name, asset(to_deposit, SHARES_SYMBOL), asset(to_deposit, SHARES_SYMBOL)));
                        }
                    }
                }

                for (auto itr = didx.upper_bound(boost::make_tuple(from_account.id, account_id_type()));
                     itr != didx.end() && itr->from_account == from_account.id;
                     ++itr) {
                    if (!itr->auto_vest) {
                        const auto &to_account = get(itr->to_account);

                        share_type to_deposit = (
                                (fc::uint128_t(to_withdraw.value) *
                                 itr->percent) /
                                CHAIN_100_PERCENT).to_uint64();
                        vests_deposited_as_tokens += to_deposit;
                        auto converted_tokens = asset(to_deposit, SHARES_SYMBOL) *
                                               cprops.get_vesting_share_price();
                        total_tokens_converted += converted_tokens;

                        if (to_deposit > 0) {
                            modify(to_account, [&](account_object &a) {
                                a.balance += converted_tokens;
                            });

                            modify(cprops, [&](dynamic_global_property_object &o) {
                                o.total_vesting_fund -= converted_tokens;
                                o.total_vesting_shares.amount -= to_deposit;
                            });

                            push_virtual_operation(fill_vesting_withdraw_operation(from_account.name, to_account.name, asset(to_deposit, SHARES_SYMBOL), converted_tokens));
                        }
                    }
                }

                share_type to_convert = to_withdraw - vests_deposited_as_tokens -
                                        vests_deposited_as_vests;
                if(to_convert<0){
                    to_convert=0;
                }

                auto converted_tokens = asset(to_convert, SHARES_SYMBOL) *
                                       cprops.get_vesting_share_price();

                shares_sender_recalc_energy(from_account,asset(vests_deposited_as_tokens, SHARES_SYMBOL)+asset(to_convert, SHARES_SYMBOL));

                modify(from_account, [&](account_object &a) {
                    a.vesting_shares.amount -= to_withdraw;
                    a.balance += converted_tokens;
                    a.withdrawn += to_withdraw;

                    if (a.withdrawn >= a.to_withdraw ||
                        a.vesting_shares.amount == 0) {
                        a.vesting_withdraw_rate.amount = 0;
                        a.next_vesting_withdrawal = fc::time_point_sec::maximum();
                    } else {
                        a.next_vesting_withdrawal += fc::seconds(CHAIN_VESTING_WITHDRAW_INTERVAL_SECONDS);
                    }
                });

                modify(cprops, [&](dynamic_global_property_object &o) {
                    o.total_vesting_fund -= converted_tokens;
                    o.total_vesting_shares.amount -= to_convert;
                });

                if (to_withdraw > 0) {
                    adjust_proxied_validator_votes(from_account, -to_withdraw);
                    push_virtual_operation(fill_vesting_withdraw_operation(from_account.name, from_account.name, asset(to_withdraw, SHARES_SYMBOL), converted_tokens));
                }
            }
        }

        void database::adjust_total_payout(
                const content_object &cur,
                const asset &payout,
                const asset &shares_payout,
                const asset &curator_value,
                const asset &beneficiary_value
        ) {
            modify(cur, [&](content_object &c) {
                if (c.payout_value.symbol == payout.symbol) {
                    c.payout_value += payout;
                    c.shares_payout_value += shares_payout;
                    c.curator_payout_value += curator_value;
                    c.beneficiary_payout_value += beneficiary_value;
                }
            });
        }

        void database::cashout_content_helper(const content_object &content) {
            try {
                if (content.net_rshares > 0) {
                    uint128_t reward_tokens = uint128_t(
                         claim_rshare_reward(content.net_rshares));

                    asset total_payout;
                    if (reward_tokens > 0) {
                        const validator_schedule_object &props = get_validator_schedule_object();
                        auto consensus_curation_percent=std::min(content.curation_percent,props.median_props.max_curation_percent);
                        consensus_curation_percent=std::max(consensus_curation_percent,props.median_props.min_curation_percent);
                        share_type curation_tokens = ((reward_tokens *
                                                      consensus_curation_percent) /
                                                      CHAIN_100_PERCENT).to_uint64();

                        share_type author_tokens = reward_tokens.to_uint64() - curation_tokens;

                        // VIZ: pay_curators
                        asset total_curation_shares = asset(0, SHARES_SYMBOL);
                        uint128_t total_weight(content.total_vote_weight);
                        share_type unclaimed_rewards = curation_tokens;
                        if (content.total_vote_weight > 0) {
                            const auto &cvidx = get_index<content_vote_index>().indices().get<by_content_weight_voter>();
                            auto itr = cvidx.lower_bound(content.id);
                            while (itr != cvidx.end() && itr->content == content.id) {
                                uint128_t weight(itr->weight);
                                auto claim = ((curation_tokens.value * weight) /
                                              total_weight).to_uint64();
                                if (claim > 0) // min_amt is non-zero satoshis
                                {
                                    unclaimed_rewards -= claim;
                                    const auto &voter = get(itr->voter);
                                    auto reward = create_vesting(voter, asset(claim, TOKEN_SYMBOL));
                                    total_curation_shares += asset( reward.amount, SHARES_SYMBOL );
                                    push_virtual_operation(curation_reward_operation(voter.name, reward, content.author, to_string(content.permlink)));
#ifndef IS_LOW_MEM
                                    modify(voter, [&](account_object &a) {
                                        a.curation_rewards += claim;
                                    });
#endif
                                }
                                ++itr;
                            }
                        }

                        author_tokens += unclaimed_rewards;

                        share_type total_beneficiary = 0;
                        asset total_beneficiary_shares = asset(0, SHARES_SYMBOL);

                        for (auto &b : content.beneficiaries) {
                            auto benefactor_tokens = (author_tokens * b.weight) / CHAIN_100_PERCENT;
                            auto shares_created = create_vesting(get_account(b.account), benefactor_tokens);
                            total_beneficiary_shares += asset( shares_created.amount, SHARES_SYMBOL );
                            push_virtual_operation(
                                content_benefactor_reward_operation(
                                    b.account, content.author, to_string(content.permlink), shares_created));
                            total_beneficiary += benefactor_tokens;
                        }

                        author_tokens -= total_beneficiary;

                        auto payout_value = author_tokens / 2;
                        auto shares_payout_value = author_tokens - payout_value;

                        const auto &author = get_account(content.author);
                        auto shares_created = create_vesting(author, shares_payout_value);
                        adjust_balance(author, payout_value);

                        adjust_total_payout(
                                content,
                                asset(payout_value, TOKEN_SYMBOL),
                                shares_created,
                                total_curation_shares,
                                total_beneficiary_shares
                        );

                        // stats only.. TODO: Move to plugin...
                        total_payout = asset(reward_tokens.to_uint64(), TOKEN_SYMBOL);

                        push_virtual_operation(author_reward_operation(content.author, to_string(content.permlink), payout_value, shares_created));
                        push_virtual_operation(content_reward_operation(content.author, to_string(content.permlink), total_payout));

#ifndef IS_LOW_MEM
                        modify(content, [&](content_object &c) {
                            c.author_rewards += author_tokens;
                            c.consensus_curation_percent = consensus_curation_percent;
                        });

                        modify(get_account(content.author), [&](account_object &a) {
                            a.posting_rewards += author_tokens;
                        });
#endif

                    }

                    fc::uint128_t old_rshares = content.net_rshares.value;
                    adjust_rshares(content, old_rshares, 0);
                }

                modify(content, [&](content_object &c) {
                    /**
                    * A payout is only made for positive rshares, negative rshares hang around
                    * for the next time this post might get an upvote.
                    */
                    if (c.net_rshares > 0) {
                        c.net_rshares = 0;
                    }
                    c.abs_rshares = 0;
                    c.vote_rshares = 0;
                    c.total_vote_weight = 0;
                    c.cashout_time = fc::time_point_sec::maximum();
                    c.last_payout = head_block_time();
                });

                push_virtual_operation(content_payout_update_operation(content.author, to_string(content.permlink)));

                const auto &vote_idx = get_index<content_vote_index>().indices().get<by_content_voter>();
                auto vote_itr = vote_idx.lower_bound(content.id);
                while (vote_itr != vote_idx.end() &&
                       vote_itr->content == content.id) {
                    const auto &cur_vote = *vote_itr;
                    ++vote_itr;
                    if (calculate_discussion_payout_time(content) != fc::time_point_sec::maximum()) {
                        modify(cur_vote, [&](content_vote_object &cvo) {
                            cvo.num_changes = -1;
                        });
                    }
                }
            } FC_CAPTURE_AND_RETHROW()
        }

        void database::process_content_cashout() {
            const auto &cidx = get_index<content_index>().indices().get<by_cashout_time>();
            const auto block_time = head_block_time();

            auto current = cidx.begin();
            while (current != cidx.end() && current->cashout_time <= block_time) {
                cashout_content_helper(*current);
                current = cidx.begin();
            }
        }

        void database::process_inflation_recalc(){
            const auto &props = get_dynamic_global_properties();
            const validator_schedule_object &consensus = get_validator_schedule_object();
            if(props.inflation_calc_block_num + consensus.median_props.inflation_recalc_period < props.head_block_number){
                modify( props, [&]( dynamic_global_property_object& p ){
                   p.inflation_calc_block_num = props.head_block_number;
                   p.inflation_validator_percent = consensus.median_props.inflation_validator_percent;
                   p.inflation_ratio = consensus.median_props.inflation_ratio_committee_vs_reward_fund;
                });
            }
        }

        void database::process_funds() {
            const auto &props = get_dynamic_global_properties();
            if(has_hardfork(CHAIN_HARDFORK_11)){//new emission model (fixed amount of digital asset per block)
                share_type digital_asset_per_block = int64_t( CHAIN_DIGITAL_ASSET_ISSUED_PER_BLOCK );
                auto validator_reward = ( digital_asset_per_block * props.inflation_validator_percent ) / CHAIN_100_PERCENT;
                auto ratio_reward = digital_asset_per_block - validator_reward;
                auto committee_part = ( ratio_reward * props.inflation_ratio ) / CHAIN_100_PERCENT;
                auto reward_fund_part = ratio_reward - committee_part;
                digital_asset_per_block = validator_reward + committee_part + reward_fund_part;
                modify( props, [&]( dynamic_global_property_object& p )
                {
                    p.committee_fund += asset( committee_part, TOKEN_SYMBOL );
                    p.total_reward_fund += asset( reward_fund_part, TOKEN_SYMBOL );
                    p.current_supply += asset( digital_asset_per_block, TOKEN_SYMBOL );
                });

                const auto& cwit = get_validator( props.current_validator );
                const auto* validator_account = find_account(cwit.owner);
                if (!validator_account) {
                    auto& acc_idx = get_index<account_index>().indices().get<by_name>();
                    elog("CRITICAL: Validator ${w} account object MISSING from database! "
                         "This is impossible state - shared memory may be corrupted. "
                         "signing_key=${k} total_missed=${m} penalty=${p} last_confirmed=${lc} "
                         "account_index_size=${idx_size}",
                         ("w", cwit.owner)("k", cwit.signing_key)("m", cwit.total_missed)
                         ("p", cwit.penalty_percent)("lc", cwit.last_confirmed_block_num)
                         ("idx_size", acc_idx.size()));
                    FC_THROW_EXCEPTION(shared_memory_corruption_exception,
                              "CRITICAL: Validator ${w} account not found in database! Shared memory corruption suspected.",
                              ("w", cwit.owner));
                }
                if (has_hardfork(CHAIN_HARDFORK_13) && cwit.sharing_rate > 0) {
                    // HF13: split validator_reward between validator and stakeholder pool (both in TOKEN).
                    // Validator receives SHARES immediately via create_vesting.
                    // Stakeholder portion is accumulated as TOKEN in pending_stakeholder_reward and
                    // distributed to stakeholders via create_vesting at each epoch end.
                    share_type stakeholder_token = (fc::uint128_t(validator_reward.value) *
                        cwit.sharing_rate / CHAIN_100_PERCENT).to_uint64();
                    share_type validator_token = validator_reward - stakeholder_token;

                    if (validator_token > 0) {
                        auto validator_vshares = create_vesting(*validator_account, asset(validator_token, TOKEN_SYMBOL));
                        push_virtual_operation(validator_reward_operation(cwit.owner, validator_vshares));
                    }

                    if (stakeholder_token > 0) {
                        modify(cwit, [&](validator_object& w) {
                            w.pending_stakeholder_reward += stakeholder_token;
                        });
                    }
                } else {
                    auto validator_reward_shares = create_vesting(*validator_account, asset(validator_reward, TOKEN_SYMBOL));
                    push_virtual_operation(validator_reward_operation(cwit.owner, validator_reward_shares));
                }
            }
            else{
                share_type inflation_rate = int64_t( CHAIN_FIXED_INFLATION );
                share_type new_supply = int64_t( CHAIN_INIT_SUPPLY );
                share_type inflation_per_year = inflation_rate * int64_t( CHAIN_INIT_SUPPLY ) / int64_t( CHAIN_100_PERCENT );
                new_supply += inflation_per_year;
                int circles = props.head_block_number / CHAIN_BLOCKS_PER_YEAR;
                if(circles > 0)
                {
                for( int itr = 0; itr < circles; ++itr )
                {
                    inflation_per_year = ( new_supply * inflation_rate ) / int64_t( CHAIN_100_PERCENT );
                    new_supply += inflation_per_year;
                }
                }
                share_type inflation_per_block = inflation_per_year / int64_t( CHAIN_BLOCKS_PER_YEAR );

                if(has_hardfork(CHAIN_HARDFORK_4)){//consensus inflation model
                    auto validator_reward = ( inflation_per_block * props.inflation_validator_percent ) / CHAIN_100_PERCENT;
                    auto inflation_ratio_reward = inflation_per_block - validator_reward;
                    auto committee_reward = ( inflation_ratio_reward * props.inflation_ratio ) / CHAIN_100_PERCENT;
                    auto content_reward = inflation_ratio_reward - committee_reward;
                    inflation_per_block = validator_reward + committee_reward + content_reward;

                    modify( props, [&]( dynamic_global_property_object& p )
                    {
                        p.committee_fund += asset( committee_reward, TOKEN_SYMBOL );
                        p.total_reward_fund += asset( content_reward, TOKEN_SYMBOL );
                        p.current_supply += asset( inflation_per_block, TOKEN_SYMBOL );
                    });

                    const auto& cwit = get_validator( props.current_validator );
                    const auto* validator_account = find_account(cwit.owner);
                    if (!validator_account) {
                        auto& acc_idx = get_index<account_index>().indices().get<by_name>();
                        elog("CRITICAL: Validator ${w} account object MISSING from database (HF4 path)! "
                             "This is impossible state - shared memory may be corrupted. "
                             "signing_key=${k} total_missed=${m} penalty=${p} last_confirmed=${lc} "
                             "account_index_size=${idx_size}",
                             ("w", cwit.owner)("k", cwit.signing_key)("m", cwit.total_missed)
                             ("p", cwit.penalty_percent)("lc", cwit.last_confirmed_block_num)
                             ("idx_size", acc_idx.size()));
                        FC_THROW_EXCEPTION(shared_memory_corruption_exception,
                                  "CRITICAL: Validator ${w} account not found in database (HF4 path)! Shared memory corruption suspected.",
                                  ("w", cwit.owner));
                    }
                    auto validator_reward_shares = create_vesting(*validator_account, asset(validator_reward, TOKEN_SYMBOL));
                    push_virtual_operation(validator_reward_operation(cwit.owner,validator_reward_shares));
                }
                else{
                    /*ilog( "Inflation status: props.head_block_number=${h1}, inflation_per_year=${h2}, new_supply=${h3}, inflation_per_block=${h4}",
                    ("h1",props.head_block_number)("h2", inflation_per_year)("h3",new_supply)("h4",inflation_per_block)
                    );*/
                    auto content_reward = ( inflation_per_block * CHAIN_REWARD_FUND_PERCENT ) / CHAIN_100_PERCENT;
                    auto vesting_reward = ( inflation_per_block * CHAIN_VESTING_FUND_PERCENT ) / CHAIN_100_PERCENT; /// 15% to vesting fund
                    auto committee_reward = ( inflation_per_block * CHAIN_COMMITTEE_FUND_PERCENT ) / CHAIN_100_PERCENT;
                    auto validator_reward = inflation_per_block - content_reward - vesting_reward - committee_reward; /// Remaining 10% to validator pay

                    const auto& cwit = get_validator( props.current_validator );

                    inflation_per_block = content_reward + vesting_reward + committee_reward + validator_reward;
                    /*
                    elog( "Final inflation_per_block=${h1}, content_reward=${h2}, committee_reward=${h3}, validator_reward=${h4}, vesting_reward=${h5}",
                    ("h1",inflation_per_block)("h2", content_reward)("h3",committee_reward)("h4",validator_reward)("h5",vesting_reward)
                    );
                    */
                    modify( props, [&]( dynamic_global_property_object& p )
                    {
                        p.total_vesting_fund += asset( vesting_reward, TOKEN_SYMBOL );
                        p.committee_fund += asset( committee_reward, TOKEN_SYMBOL );
                        p.total_reward_fund += asset( content_reward, TOKEN_SYMBOL );
                        p.current_supply += asset( inflation_per_block, TOKEN_SYMBOL );
                    });

                    auto validator_reward_shares = create_vesting(get_account(cwit.owner), asset(validator_reward, TOKEN_SYMBOL));
                    push_virtual_operation(validator_reward_operation(cwit.owner,validator_reward_shares));
                }
            }
        }

        void database::process_validator_epoch_distribution() {
            const auto& wso = get_validator_schedule_object();
            uint32_t epoch_length = wso.median_props.distribution_epoch_length;

            // Only run at epoch boundaries; guard against zero (shouldn't happen).
            if (epoch_length == 0 || head_block_num() % epoch_length != 0) return;

            // First block of the current epoch (inclusive).
            // Votes cast at or before this block contributed for the whole epoch.
            // epoch_length is guaranteed >= CHAIN_MIN_DISTRIBUTION_EPOCH_LENGTH > 0.
            uint32_t epoch_start_block = head_block_num() - epoch_length + 1;

            const auto& vote_idx = get_index<validator_vote_index>().indices().get<by_validator_account>();
            const auto& widx = get_index<validator_index>().indices().get<by_name>();

            for (const auto& wit : widx) {
                if (wit.pending_stakeholder_reward == 0) continue;

                const auto* validator_account = find_account(wit.owner);
                if (!validator_account) continue;

                share_type total_token = wit.pending_stakeholder_reward;

                // Compute time-weighted contributions for every stakeholder.
                // weighted_contribution[i] = vote_weight * blocks_in_epoch
                // where blocks_in_epoch counts how many blocks of this epoch the stakeholder was
                // actually voting for this validator.
                // Votes cast before epoch_start_block (including pre-HF13 votes with
                // vote_created_block==0) get full weight (blocks_in_epoch = epoch_length).
                fc::uint128_t total_weighted = 0;
                struct stakeholder_entry {
                    const account_object* account;
                    fc::uint128_t weighted; // vote_weight * blocks_in_epoch
                };
                std::vector<stakeholder_entry> entries;
                {
                    auto itr = vote_idx.lower_bound(boost::make_tuple(wit.id, account_id_type()));
                    while (itr != vote_idx.end() && itr->validator == wit.id) {
                        const auto& stakeholder = get(itr->account);
                        // Fair weight: total stake divided by number of validators voted for,
                        // matching the actual per-validator weight used in consensus scheduling.
                        share_type vote_weight = stakeholder.validator_vote_fair_weight();
                        if (vote_weight > 0) {
                            uint32_t first_block = (itr->vote_created_block > epoch_start_block)
                                ? itr->vote_created_block : epoch_start_block;
                            // +1: stakeholder was present on both first_block and head_block_num
                            uint32_t blocks_in_epoch = head_block_num() - first_block + 1;
                            fc::uint128_t weighted = fc::uint128_t(vote_weight.value) * blocks_in_epoch;
                            total_weighted += weighted;
                            entries.push_back({&stakeholder, weighted});
                        }
                        ++itr;
                    }
                }

                if (!total_weighted) {
                    // No stakeholders — entire pool returns to validator.
                    auto dust_shares = create_vesting(*validator_account, asset(total_token, TOKEN_SYMBOL));
                    push_virtual_operation(validator_reward_operation(wit.owner, dust_shares));
                    modify(wit, [&](validator_object& w) { w.pending_stakeholder_reward = 0; });
                    continue;
                }

                share_type total_distributed_token = 0;

                for (const auto& entry : entries) {
                    // stakeholder_token = total_token * weighted / total_weighted
                    share_type stakeholder_token = (fc::uint128_t(total_token.value) *
                        entry.weighted / total_weighted).to_uint64();

                    if (stakeholder_token.value < CHAIN_MIN_STAKEHOLDER_REWARD_PAYOUT) continue;

                    auto stakeholder_shares = create_vesting(*entry.account, asset(stakeholder_token, TOKEN_SYMBOL));
                    push_virtual_operation(stakeholder_reward_operation(
                        wit.owner, entry.account->name, stakeholder_shares));
                    total_distributed_token += stakeholder_token;
                }

                // Remaining TOKEN (dust from rounding + sub-threshold shares) goes back to the validator.
                share_type dust_token = total_token - total_distributed_token;
                if (dust_token > 0) {
                    auto dust_shares = create_vesting(*validator_account, asset(dust_token, TOKEN_SYMBOL));
                    push_virtual_operation(validator_reward_operation(wit.owner, dust_shares));
                }

                modify(wit, [&](validator_object& w) { w.pending_stakeholder_reward = 0; });
            }
        }

/**
 *  This method reduces the rshare^2 supply and returns the number of tokens are
 *  redeemed.
 */
        share_type database::claim_rshare_reward(share_type rshares) {
        try {
                FC_ASSERT(rshares > 0);

                const auto &props = get_dynamic_global_properties();

                u256 rs(rshares.value);
                u256 rf(props.total_reward_fund.amount.value);
                u256 total_rshares = to256(props.total_reward_shares);

                u256 rs2 = to256(rshares.value);

                u256 payout_u256 = (rf * rs2) / total_rshares;
                FC_ASSERT(payout_u256 <=
                          u256(uint64_t(std::numeric_limits<int64_t>::max())));
                uint64_t payout = static_cast< uint64_t >( payout_u256 );

                modify(props, [&](dynamic_global_property_object &p) {
                    p.total_reward_fund.amount -= payout;
                });

                return payout;
            } FC_CAPTURE_AND_RETHROW((rshares))
        }

        share_type database::claim_rshare_award(share_type rshares) {
        try {
                FC_ASSERT(rshares > 0);

                const auto &props = get_dynamic_global_properties();

                u256 rs(rshares.value);
                u256 rf(props.total_reward_fund.amount.value);
                u256 total_rshares = to256(props.total_reward_shares);
                total_rshares += to256(rshares.value);

                u256 payout_u256 = (rf * rs) / total_rshares;
                FC_ASSERT(payout_u256 <=
                          u256(uint64_t(std::numeric_limits<int64_t>::max())));
                uint64_t payout = static_cast< uint64_t >( payout_u256 );

                modify(props, [&](dynamic_global_property_object &p) {
                    p.total_reward_fund.amount -= payout;
                    p.total_reward_shares += rshares.value;
                });

                create<award_shares_expire_object>([&](award_shares_expire_object& ase) {
                    ase.expires = head_block_time() + fc::seconds(CHAIN_ENERGY_REGENERATION_SECONDS);
                    ase.rshares = rshares;
                });
                return payout;
            } FC_CAPTURE_AND_RETHROW((rshares))
        }

        share_type database::calc_rshare_award(share_type rshares) {
        try {
                FC_ASSERT(rshares > 0);

                const auto &props = get_dynamic_global_properties();

                u256 rs(rshares.value);
                u256 rf(props.total_reward_fund.amount.value);
                u256 total_rshares = to256(props.total_reward_shares);
                total_rshares += to256(rshares.value);

                u256 payout_u256 = (rf * rs) / total_rshares;
                FC_ASSERT(payout_u256 <=
                          u256(uint64_t(std::numeric_limits<int64_t>::max())));
                uint64_t payout = static_cast< uint64_t >( payout_u256 );

                return payout;
            } FC_CAPTURE_AND_RETHROW((rshares))
        }

        int64_t database::calc_rshare_by_reward(const asset &reward_amount) {
        try {
                const auto &props = get_dynamic_global_properties();

                //calc reward shares (rs) by fixed reward amount (ra)
                u256 rs(0);//unknown reward shares
                u256 ra(reward_amount.amount.value);//fixed reward amount
                u256 rf(props.total_reward_fund.amount.value);//reward fund
                u256 total_rshares = to256(props.total_reward_shares);//competition for reward fund

                //ra = rf * rs / (total_rshares + rs)
                //ra * total_rshares + ra * rs = rf * rs
                //ra * total_rshares = rf * rs - ra * rs
                //ra * total_rshares = rs * (rf - ra)
                //rs = (ra * total_rshares) / (rf - ra)
                rs = (ra * total_rshares) / (rf - ra);

                //check rs not exceed int64_t
                FC_ASSERT(rs <=
                          u256(uint64_t(std::numeric_limits<int64_t>::max())));

                return static_cast< int64_t >( rs );
            } FC_CAPTURE_AND_RETHROW()
        }

        void database::expire_award_shares_processing() {
            const auto &props = get_dynamic_global_properties();
            const auto &idx = get_index<award_shares_expire_index>().indices().get<by_expiration>();
            auto itr = idx.begin();

            // H4 (2026-08-20): stop at the first not-yet-expired entry. The by_expiration index is
            // ordered by expires, so everything past it is also in the future — walking the whole
            // index every block was an unbounded idle scan as award shares accumulated.
            while(itr != idx.end() && itr->expires <= head_block_time()) {
                const auto &current = *itr;
                ++itr;
                modify(props, [&](dynamic_global_property_object &p) {
                    p.total_reward_shares -= current.rshares.value;
                });
                remove(current);
            }
        }

        void database::account_recovery_processing() {
            // Clear expired recovery requests
            const auto &rec_req_idx = get_index<account_recovery_request_index>().indices().get<by_expiration>();
            auto rec_req = rec_req_idx.begin();

            while (rec_req != rec_req_idx.end() &&
                   rec_req->expires <= head_block_time()) {
                remove(*rec_req);
                rec_req = rec_req_idx.begin();
            }

            // Clear invalid historical authorities.
            // M2 (2026-08-20): walk by_last_valid instead of by_id. Walking by_id could stall the
            // sweep on a fresh head entry while stale tail entries stayed behind (a backlog that
            // never gets reclaimed); last_valid_time is the natural expiry order.
            const auto &hist_idx = get_index<master_authority_history_index>().indices().get<by_last_valid>();
            auto hist = hist_idx.begin();

            while (hist != hist_idx.end() && time_point_sec(
                    hist->last_valid_time +
                    CHAIN_MASTER_AUTH_RECOVERY_PERIOD) < head_block_time()) {
                remove(*hist);
                hist = hist_idx.begin();
            }

            // Apply effective recovery_account changes
            const auto &change_req_idx = get_index<change_recovery_account_request_index>().indices().get<by_effective_date>();
            auto change_req = change_req_idx.begin();

            while (change_req != change_req_idx.end() &&
                   change_req->effective_on <= head_block_time()) {
                modify(get_account(change_req->account_to_recover), [&](account_object &a) {
                    a.recovery_account = change_req->recovery_account;
                });

                remove(*change_req);
                change_req = change_req_idx.begin();
            }
        }

        void database::expire_escrow_ratification() {
            const auto &escrow_idx = get_index<escrow_index>().indices().get<by_ratification_deadline>();
            auto escrow_itr = escrow_idx.lower_bound(false);

            while (escrow_itr != escrow_idx.end() &&
                   !escrow_itr->is_approved() &&
                   escrow_itr->ratification_deadline <= head_block_time()) {
                const auto &old_escrow = *escrow_itr;
                ++escrow_itr;

                const auto &from_account = get_account(old_escrow.from);
                adjust_balance(from_account, old_escrow.token_balance);
                adjust_balance(from_account, old_escrow.pending_fee);

                push_virtual_operation(
                    expire_escrow_ratification_operation(old_escrow.from,old_escrow.to,old_escrow.agent,old_escrow.escrow_id,old_escrow.token_balance,old_escrow.pending_fee,old_escrow.ratification_deadline));

                remove(old_escrow);
            }
        }

        void database::account_on_auction_expiration() {
            // H5 (2026-08-20): walk by_auction_start (account_on_auction, start_time) so we only
            // touch accounts whose auction has actually expired, instead of scanning every
            // on-auction account every block with an in-loop expiry test.
            const auto &idx = get_index<account_index>().indices().get<by_auction_start>();
            auto itr = idx.lower_bound(boost::make_tuple(true, fc::time_point_sec::min()));
            while(itr != idx.end() && itr->account_on_auction &&
                  itr->account_on_sale_start_time <= head_block_time()) {
                const auto &current = *itr;
                ++itr;
                {//expiration
                    modify(current, [&](account_object &account){
                        if(account.target_buyer == ""){//no target buyer
                            if(account.current_bidder == ""){//no bidder - empty auction data
                                account.account_on_auction=false;
                                account.current_bid = asset(0, TOKEN_SYMBOL);
                                account.current_bidder = "";
                                account.current_bidder_key = public_key_type();
                                account.last_bid = asset(0, TOKEN_SYMBOL);
                            }
                            else{//if bidder exist
                                const auto& account_bidder = get_account(account.current_bidder);
                                if(account.account_on_sale){
                                    if(account.current_bid.amount >= account.account_offer_price.amount){
                                        //check account recovery request
                                        const auto &recovery_request_idx = get_index<account_recovery_request_index>().indices().get<by_account>();
                                        auto request = recovery_request_idx.find(account.name);
                                        if(request != recovery_request_idx.end()){//some recovery found
                                            //empty on sale status and need to return the tokens

                                            modify(account_bidder, [&](account_object &ab) {
                                                ab.reserved_balance -= account.current_bid;
                                                ab.balance += account.current_bid;
                                            });

                                            push_virtual_operation(
                                                outbid_operation(account.name,account_bidder.name,account.current_bid));

                                            //account_seller as indicator that fee was paid in set_account_price or arget_account_sale
                                            //account.account_seller = "";
                                            account.account_on_sale=false;
                                            account.account_offer_price = asset(0, TOKEN_SYMBOL);
                                            account.account_on_sale_start_time = fc::time_point_sec::min();

                                            account.account_on_auction=false;
                                            account.current_bid = asset(0, TOKEN_SYMBOL);
                                            account.current_bidder = "";
                                            account.current_bidder_key = public_key_type();
                                            account.last_bid = asset(0, TOKEN_SYMBOL);
                                        }
                                        else{
                                            const auto& account_seller = get_account(account.account_seller);

                                            modify(account_bidder, [&](account_object &ab) {
                                                ab.reserved_balance -= account.current_bid;
                                            });

                                            modify(account_seller, [&](account_object &as) {
                                                as.balance += account.current_bid;
                                            });

                                            push_virtual_operation(
                                                account_sale_operation(account.name,account.current_bid,account.current_bidder,account_seller.name));

                                            public_key_type account_authorities_key(account.current_bidder_key);

                                            const account_keys_snapshot keys_before = capture_account_keys(account.name);

                                            const auto& account_auth = get<account_authority_object, by_account>(account.name);
                                            modify(account_auth, [&](account_authority_object &auth) {
                                                auth.master.clear();
                                                auth.master.add_authority( account_authorities_key, 1 );
                                                auth.master.weight_threshold = 1;
                                                auth.active  = auth.master;
                                                auth.regular = auth.active;
                                                auth.last_master_update = head_block_time();
                                            });
                                            // Auction closed: the account has a new owner.
                                            wipe_agent_permissions(account.name);

                                            account.account_seller = "";
                                            account.account_on_sale=false;
                                            account.account_offer_price = asset(0, TOKEN_SYMBOL);
                                            account.account_on_sale_start_time = fc::time_point_sec::min();

                                            account.account_on_auction=false;
                                            account.current_bid = asset(0, TOKEN_SYMBOL);
                                            account.current_bidder = "";
                                            account.current_bidder_key = public_key_type();
                                            account.last_bid = asset(0, TOKEN_SYMBOL);

                                            account.subaccount_seller = "";
                                            account.subaccount_offer_price = asset(0, TOKEN_SYMBOL);
                                            account.subaccount_on_sale=false;

                                            account.memo_key = account_authorities_key;
                                            account.recovery_account = account_bidder.name;
                                            account.last_account_update = head_block_time();

                                            record_key_changes(account.name, keys_before);   // HF15 key history (memo just changed in place)
                                        }
                                    }
                                    else{//imposible condition
                                        //return reserve to bidder
                                        modify(account_bidder, [&](account_object &ab) {
                                            ab.reserved_balance -= account.current_bid;
                                            ab.balance += account.current_bid;
                                        });

                                        push_virtual_operation(
                                            outbid_operation(account.name,account_bidder.name,account.current_bid));

                                        account.account_on_auction=false;
                                        account.current_bid = asset(0, TOKEN_SYMBOL);
                                        account.current_bidder = "";
                                        account.current_bidder_key = public_key_type();
                                        account.last_bid = asset(0, TOKEN_SYMBOL);
                                    }
                                }
                                else{//imposible condition
                                    //return bid reserve to bidder
                                    modify(account_bidder, [&](account_object &ab) {
                                        ab.reserved_balance -= account.current_bid;
                                        ab.balance += account.current_bid;
                                    });

                                    push_virtual_operation(
                                        outbid_operation(account.name,account_bidder.name,account.current_bid));

                                    account.account_on_auction=false;
                                    account.current_bid = asset(0, TOKEN_SYMBOL);
                                    account.current_bidder = "";
                                    account.current_bidder_key = public_key_type();
                                    account.last_bid = asset(0, TOKEN_SYMBOL);
                                }
                            }
                        }
                        else{//target buyer exist
                            if(account.current_bidder == ""){//no bidder - empty auction data
                                    account.account_on_auction=false;
                                    account.current_bid = asset(0, TOKEN_SYMBOL);
                                    account.current_bidder = "";
                                    account.current_bidder_key = public_key_type();
                                    account.last_bid = asset(0, TOKEN_SYMBOL);
                            }
                            else{
                                const auto& account_bidder = get_account(account.current_bidder);
                                if(account.current_bidder == account.target_buyer){
                                    //buyer already reserved balance as bidder
                                    if(account.account_on_sale){
                                        if(account.current_bid.amount >= account.account_offer_price.amount){
                                            //check account recovery request
                                            const auto &recovery_request_idx = get_index<account_recovery_request_index>().indices().get<by_account>();
                                            auto request = recovery_request_idx.find(account.name);
                                            if(request != recovery_request_idx.end()){//some recovery found
                                                //empty on sale status and need to return the tokens

                                                modify(account_bidder, [&](account_object &ab) {
                                                    ab.reserved_balance -= account.current_bid;
                                                    ab.balance += account.current_bid;
                                                });

                                                push_virtual_operation(
                                                    outbid_operation(account.name,account_bidder.name,account.current_bid));

                                                //account_seller as indicator that fee was paid in set_account_price or arget_account_sale
                                                //account.account_seller = "";
                                                account.account_on_sale=false;
                                                account.account_offer_price = asset(0, TOKEN_SYMBOL);
                                                account.account_on_sale_start_time = fc::time_point_sec::min();

                                                account.account_on_auction=false;
                                                account.current_bid = asset(0, TOKEN_SYMBOL);
                                                account.current_bidder = "";
                                                account.current_bidder_key = public_key_type();
                                                account.last_bid = asset(0, TOKEN_SYMBOL);

                                                account.target_buyer = "";
                                            }
                                            else{
                                                const auto& account_seller = get_account(account.account_seller);

                                                modify(account_bidder, [&](account_object &ab) {
                                                    ab.reserved_balance -= account.current_bid;
                                                });

                                                modify(account_seller, [&](account_object &as) {
                                                    as.balance += account.current_bid;
                                                });

                                                push_virtual_operation(
                                                    account_sale_operation(account.name,account.current_bid,account.current_bidder,account_seller.name));

                                                public_key_type account_authorities_key(account.current_bidder_key);

                                                const account_keys_snapshot keys_before = capture_account_keys(account.name);

                                                const auto& account_auth = get<account_authority_object, by_account>(account.name);
                                                modify(account_auth, [&](account_authority_object &auth) {
                                                    auth.master.clear();
                                                    auth.master.add_authority( account_authorities_key, 1 );
                                                    auth.master.weight_threshold = 1;
                                                    auth.active  = auth.master;
                                                    auth.regular = auth.active;
                                                    auth.last_master_update = head_block_time();
                                                });
                                                // Auction closed: the account has a new owner.
                                                wipe_agent_permissions(account.name);

                                                account.account_seller = "";
                                                account.account_on_sale=false;
                                                account.account_offer_price = asset(0, TOKEN_SYMBOL);
                                                account.account_on_sale_start_time = fc::time_point_sec::min();

                                                account.target_buyer = "";

                                                account.account_on_auction=false;
                                                account.current_bid = asset(0, TOKEN_SYMBOL);
                                                account.current_bidder = "";
                                                account.current_bidder_key = public_key_type();
                                                account.last_bid = asset(0, TOKEN_SYMBOL);

                                                account.subaccount_seller = "";
                                                account.subaccount_offer_price = asset(0, TOKEN_SYMBOL);
                                                account.subaccount_on_sale=false;

                                                account.memo_key = account_authorities_key;
                                                account.recovery_account = account_bidder.name;
                                                account.last_account_update = head_block_time();

                                                record_key_changes(account.name, keys_before);   // HF15 key history (memo just changed in place)
                                            }
                                        }
                                        else{//imposible condition
                                            //return reserve to bidder
                                            modify(account_bidder, [&](account_object &ab) {
                                                ab.reserved_balance -= account.current_bid;
                                                ab.balance += account.current_bid;
                                            });

                                            push_virtual_operation(
                                                outbid_operation(account.name,account_bidder.name,account.current_bid));

                                            account.account_on_auction=false;
                                            account.current_bid = asset(0, TOKEN_SYMBOL);
                                            account.current_bidder = "";
                                            account.current_bidder_key = public_key_type();
                                            account.last_bid = asset(0, TOKEN_SYMBOL);
                                        }
                                    }
                                    else{//imposible condition
                                        //return bid reserve to bidder
                                        modify(account_bidder, [&](account_object &ab) {
                                            ab.reserved_balance -= account.current_bid;
                                            ab.balance += account.current_bid;
                                        });

                                        push_virtual_operation(
                                            outbid_operation(account.name,account_bidder.name,account.current_bid));

                                        account.account_on_auction=false;
                                        account.current_bid = asset(0, TOKEN_SYMBOL);
                                        account.current_bidder = "";
                                        account.current_bidder_key = public_key_type();
                                        account.last_bid = asset(0, TOKEN_SYMBOL);
                                    }
                                }
                                else{//if current bidder is not target buyer (imposible condition)
                                    //return bid reserve to bidder
                                    modify(account_bidder, [&](account_object &ab) {
                                        ab.reserved_balance -= account.current_bid;
                                        ab.balance += account.current_bid;
                                    });

                                    push_virtual_operation(
                                        outbid_operation(account.name,account_bidder.name,account.current_bid));

                                    account.account_on_auction=false;
                                    account.current_bid = asset(0, TOKEN_SYMBOL);
                                    account.current_bidder = "";
                                    account.current_bidder_key = public_key_type();
                                    account.last_bid = asset(0, TOKEN_SYMBOL);
                                }
                            }
                        }
                    });
                }
            }
        }

        time_point_sec database::head_block_time() const {
            return get_dynamic_global_properties().time;
        }

        uint32_t database::head_block_num() const {
            // Before open()/open_from_snapshot() there is no segment to read: the
            // startup paths that defer the open leave P2P running against a database
            // that does not exist yet (see _state_open in database.hpp). "No state" is
            // block 0, not a segfault.
            if (!_state_open) return 0;
            return get_dynamic_global_properties().head_block_number;
        }

        block_id_type database::head_block_id() const {
            if (!_state_open) return block_id_type();
            return get_dynamic_global_properties().head_block_id;
        }

        uint32_t database::last_non_undoable_block_num() const {
            return get_dynamic_global_properties().last_irreversible_block_num;
        }

        void database::initialize_evaluators() {
            _my->_evaluator_registry.register_evaluator<vote_evaluator>();
            _my->_evaluator_registry.register_evaluator<content_evaluator>();
            _my->_evaluator_registry.register_evaluator<delete_content_evaluator>();
            _my->_evaluator_registry.register_evaluator<transfer_evaluator>();
            _my->_evaluator_registry.register_evaluator<transfer_to_vesting_evaluator>();
            _my->_evaluator_registry.register_evaluator<withdraw_vesting_evaluator>();
            _my->_evaluator_registry.register_evaluator<set_withdraw_vesting_route_evaluator>();
            _my->_evaluator_registry.register_evaluator<account_create_evaluator>();
            _my->_evaluator_registry.register_evaluator<account_update_evaluator>();
            _my->_evaluator_registry.register_evaluator<account_metadata_evaluator>();
            _my->_evaluator_registry.register_evaluator<validator_update_evaluator>();
            _my->_evaluator_registry.register_evaluator<account_validator_vote_evaluator>();
            _my->_evaluator_registry.register_evaluator<account_validator_proxy_evaluator>();
            _my->_evaluator_registry.register_evaluator<custom_evaluator>();
            _my->_evaluator_registry.register_evaluator<request_account_recovery_evaluator>();
            _my->_evaluator_registry.register_evaluator<recover_account_evaluator>();
            _my->_evaluator_registry.register_evaluator<change_recovery_account_evaluator>();
            _my->_evaluator_registry.register_evaluator<escrow_transfer_evaluator>();
            _my->_evaluator_registry.register_evaluator<escrow_approve_evaluator>();
            _my->_evaluator_registry.register_evaluator<escrow_dispute_evaluator>();
            _my->_evaluator_registry.register_evaluator<escrow_release_evaluator>();
            _my->_evaluator_registry.register_evaluator<delegate_vesting_shares_evaluator>();
            _my->_evaluator_registry.register_evaluator<proposal_create_evaluator>();
            _my->_evaluator_registry.register_evaluator<proposal_update_evaluator>();
            _my->_evaluator_registry.register_evaluator<proposal_delete_evaluator>();
            _my->_evaluator_registry.register_evaluator<chain_properties_update_evaluator>();
            _my->_evaluator_registry.register_evaluator<versioned_chain_properties_update_evaluator>();
            _my->_evaluator_registry.register_evaluator<committee_worker_create_request_evaluator>();
            _my->_evaluator_registry.register_evaluator<committee_worker_cancel_request_evaluator>();
            _my->_evaluator_registry.register_evaluator<committee_vote_request_evaluator>();
            _my->_evaluator_registry.register_evaluator<create_invite_evaluator>();
            _my->_evaluator_registry.register_evaluator<claim_invite_balance_evaluator>();
            _my->_evaluator_registry.register_evaluator<invite_registration_evaluator>();
            _my->_evaluator_registry.register_evaluator<award_evaluator>();
            _my->_evaluator_registry.register_evaluator<set_paid_subscription_evaluator>();
            _my->_evaluator_registry.register_evaluator<paid_subscribe_evaluator>();
            _my->_evaluator_registry.register_evaluator<set_account_price_evaluator>();
            _my->_evaluator_registry.register_evaluator<set_subaccount_price_evaluator>();
            _my->_evaluator_registry.register_evaluator<buy_account_evaluator>();
            _my->_evaluator_registry.register_evaluator<use_invite_balance_evaluator>();
            _my->_evaluator_registry.register_evaluator<fixed_award_evaluator>();
            _my->_evaluator_registry.register_evaluator<target_account_sale_evaluator>();
            _my->_evaluator_registry.register_evaluator<set_reward_sharing_evaluator>();

            _my->_evaluator_registry.register_evaluator<pm_oracle_register_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_oracle_update_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_create_market_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_oracle_accept_market_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_place_bet_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_commit_bet_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_reveal_bet_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_cancel_bet_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_add_liquidity_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_withdraw_liquidity_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_resolve_market_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_no_contest_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_dispute_create_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_dispute_vote_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_dispute_resolve_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_transfer_position_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_lazy_deposit_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_lazy_withdraw_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_leverage_open_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_leverage_close_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_leverage_convert_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_dispute_oracle_respond_evaluator>();
            _my->_evaluator_registry.register_evaluator<pm_unban_evaluator>();
            _my->_evaluator_registry.register_evaluator<set_agent_permission_evaluator>();   // HF15
        }

        void database::set_custom_operation_interpreter(const std::string &id, std::shared_ptr<custom_operation_interpreter> registry) {
            bool inserted = _custom_operation_interpreters.emplace(id, registry).second;
            // This assert triggering means we're mis-configured (multiple registrations of custom JSON evaluator for same ID)
            FC_ASSERT(inserted);
        }

        std::shared_ptr<custom_operation_interpreter> database::get_custom_evaluator(const std::string &id) {
            auto it = _custom_operation_interpreters.find(id);
            if (it != _custom_operation_interpreters.end()) {
                return it->second;
            }
            return std::shared_ptr<custom_operation_interpreter>();
        }

        void database::initialize_indexes() {
            add_core_index<dynamic_global_property_index>(*this);
            add_core_index<account_index>(*this);
            add_core_index<account_authority_index>(*this);
            add_core_index<validator_index>(*this);
            add_core_index<transaction_index>(*this);
            add_core_index<block_summary_index>(*this);
            add_core_index<validator_schedule_index>(*this);
            add_core_index<content_index>(*this);
            add_core_index<content_type_index>(*this);
            add_core_index<content_vote_index>(*this);
            add_core_index<validator_vote_index>(*this);
            add_core_index<hardfork_property_index>(*this);
            add_core_index<withdraw_vesting_route_index>(*this);
            add_core_index<master_authority_history_index>(*this);
            add_core_index<account_recovery_request_index>(*this);
            add_core_index<change_recovery_account_request_index>(*this);
            add_core_index<escrow_index>(*this);
            add_core_index<vesting_delegation_index>(*this);
            add_core_index<fix_vesting_delegation_index>(*this);
            add_core_index<vesting_delegation_expiration_index>(*this);
            add_core_index<account_metadata_index>(*this);
            add_core_index<proposal_index>(*this);
            add_core_index<required_approval_index>(*this);
            add_core_index<committee_request_index>(*this);
            add_core_index<committee_vote_index>(*this);
            add_core_index<invite_index>(*this);
            add_core_index<award_shares_expire_index>(*this);
            add_core_index<paid_subscription_index>(*this);
            add_core_index<paid_subscribe_index>(*this);
            add_core_index<validator_penalty_expire_index>(*this);
            add_core_index<validator_confirmation_index>(*this);

            // HF14 Prediction Markets (Onix) — consensus objects, registered as core indexes.
            add_core_index<pm_oracle_index>(*this);
            add_core_index<pm_market_index>(*this);
            add_core_index<pm_outcome_index>(*this);
            add_core_index<pm_bet_index>(*this);
            add_core_index<pm_liquidity_index>(*this);
            add_core_index<pm_commit_index>(*this);
            add_core_index<pm_dispute_index>(*this);
            add_core_index<pm_dispute_vote_index>(*this);
            add_core_index<pm_lazy_pool_index>(*this);
            add_core_index<pm_lazy_deposit_index>(*this);
            add_core_index<pm_lazy_allocation_index>(*this);
            add_core_index<pm_leverage_position_index>(*this);
            add_core_index<pm_creator_ban_index>(*this);
            add_core_index<pm_lazy_withdraw_request_index>(*this);
            add_core_index<pm_deferred_claim_index>(*this);
            add_core_index<pm_settlement_index>(*this);
            add_core_index<agent_permission_index>(*this);   // HF15 agent access
            add_core_index<key_history_index>(*this);        // HF15 key history

            _plugin_index_signal();
        }

        const std::string &database::get_json_schema() const {
            return _json_schema;
        }

        void database::init_schema() {
            /*done_adding_indexes();

   db_schema ds;

   std::vector< std::shared_ptr< abstract_schema > > schema_list;

   std::vector< object_schema > object_schemas;
   get_object_schemas( object_schemas );

   for( const object_schema& oschema : object_schemas )
   {
      ds.object_types.emplace_back();
      ds.object_types.back().space_type.first = oschema.space_id;
      ds.object_types.back().space_type.second = oschema.type_id;
      oschema.schema->get_name( ds.object_types.back().type );
      schema_list.push_back( oschema.schema );
   }

   std::shared_ptr< abstract_schema > operation_schema = get_schema_for_type< operation >();
   operation_schema->get_name( ds.operation_type );
   schema_list.push_back( operation_schema );

   for( const std::pair< std::string, std::shared_ptr< custom_operation_interpreter > >& p : _custom_operation_interpreters )
   {
      ds.custom_operation_types.emplace_back();
      ds.custom_operation_types.back().id = p.first;
      schema_list.push_back( p.second->get_operation_schema() );
      schema_list.back()->get_name( ds.custom_operation_types.back().type );
   }

   graphene::db::add_dependent_schemas( schema_list );
   std::sort( schema_list.begin(), schema_list.end(),
      []( const std::shared_ptr< abstract_schema >& a,
          const std::shared_ptr< abstract_schema >& b )
      {
         return a->id < b->id;
      } );
   auto new_end = std::unique( schema_list.begin(), schema_list.end(),
      []( const std::shared_ptr< abstract_schema >& a,
          const std::shared_ptr< abstract_schema >& b )
      {
         return a->id == b->id;
      } );
   schema_list.erase( new_end, schema_list.end() );

   for( std::shared_ptr< abstract_schema >& s : schema_list )
   {
      std::string tname;
      s->get_name( tname );
      FC_ASSERT( ds.types.find( tname ) == ds.types.end(), "types with different ID's found for name ${tname}", ("tname", tname) );
      std::string ss;
      s->get_str_schema( ss );
      ds.types.emplace( tname, ss );
   }

   _json_schema = fc::json::to_string( ds );
   return;*/
        }

        void database::init_genesis(uint64_t init_supply) {
            try {
                // Create blockchain accounts
                public_key_type initiator_public_key(CHAIN_INITIATOR_PUBLIC_KEY);
                public_key_type committee_public_key(CHAIN_COMMITTEE_PUBLIC_KEY);
                uint32_t bandwidth_reserve_candidates = 1;

                create<account_object>([&](account_object &a) {
                    a.name = CHAIN_NULL_ACCOUNT;
                });
#ifndef IS_LOW_MEM
                create<account_metadata_object>([&](account_metadata_object& m) {
                    m.account = CHAIN_NULL_ACCOUNT;
                });
#endif
                create<account_authority_object>([&](account_authority_object &auth) {
                    auth.account = CHAIN_NULL_ACCOUNT;
                    auth.master.weight_threshold = 1;
                    auth.active.weight_threshold = 1;
                    auth.regular.weight_threshold = 1;
                });

                create<account_object>([&](account_object &a) {
                    a.name = CHAIN_COMMITTEE_ACCOUNT;
                });
#ifndef IS_LOW_MEM
                create<account_metadata_object>([&](account_metadata_object& m) {
                    m.account = CHAIN_COMMITTEE_ACCOUNT;
                });
#endif
                create<account_authority_object>([&](account_authority_object &auth) {
                    auth.account = CHAIN_COMMITTEE_ACCOUNT;
                    auth.master.weight_threshold = 1;
                    auth.active.weight_threshold = 1;
                    auth.regular.weight_threshold = 1;
                });
                create<validator_object>([&](validator_object &w) {
                    w.owner = CHAIN_COMMITTEE_ACCOUNT;
                    w.signing_key = committee_public_key;
                    w.schedule = validator_object::top;
                });

                create<account_object>([&](account_object &a) {
                    a.name = CHAIN_ANONYMOUS_ACCOUNT;
                });
#ifndef IS_LOW_MEM
                create<account_metadata_object>([&](account_metadata_object& m) {
                    m.account = CHAIN_ANONYMOUS_ACCOUNT;
                    from_string(m.json_metadata,"0");
                });
#endif
                create<account_authority_object>([&](account_authority_object &auth) {
                    auth.account = CHAIN_ANONYMOUS_ACCOUNT;
                    auth.master.weight_threshold = 1;
                    auth.active.weight_threshold = 1;
                    auth.regular.weight_threshold = 1;
                });

                // VIZ: invite account
                public_key_type invite_public_key(CHAIN_INVITE_PUBLIC_KEY);
                create<account_object>([&](account_object& a)
                {
                    a.name = CHAIN_INVITE_ACCOUNT;
                    a.balance = asset(0, TOKEN_SYMBOL);
                });
                ++bandwidth_reserve_candidates;

                #ifndef IS_LOW_MEM
                create< account_metadata_object >([&](account_metadata_object& m) {
                    m.account = CHAIN_INVITE_ACCOUNT;
                });
                #endif

                create<account_authority_object>([&](account_authority_object& auth)
                {
                    auth.account = CHAIN_INVITE_ACCOUNT;
                    auth.master.weight_threshold = 1;
                    auth.active.add_authority( invite_public_key, 1 );
                    auth.active.weight_threshold = 1;
                    auth.regular.weight_threshold = 1;
                });

                if(CHAIN_NUM_INITIATORS>0){
                    for (int i = 0; i < CHAIN_NUM_INITIATORS; ++i) {
                        const auto& name = CHAIN_INITIATOR_NAME + (i ? fc::to_string(i) : std::string());
                        create<account_object>([&](account_object &a) {
                            a.name = name;
                            a.memo_key = initiator_public_key;
                            a.balance = asset(i ? 0 : init_supply, TOKEN_SYMBOL);
                        });
                        ++bandwidth_reserve_candidates;
    #ifndef IS_LOW_MEM
                        create<account_metadata_object>([&](account_metadata_object& m) {
                            m.account = name;
                        });
    #endif
                        create<account_authority_object>([&](account_authority_object &auth) {
                            auth.account = name;
                            auth.master.add_authority(initiator_public_key, 1);
                            auth.master.weight_threshold = 1;
                            auth.active = auth.master;
                            auth.regular = auth.active;
                        });
                        create<validator_object>([&](validator_object &w) {
                            w.owner = name;
                            w.signing_key = initiator_public_key;
                            w.schedule = validator_object::top;
                        });
                    }
                }
                else{
                    create<account_object>([&](account_object &a) {
                        a.name = CHAIN_INITIATOR_NAME;
                        a.memo_key = initiator_public_key;
                        a.balance = asset(init_supply, TOKEN_SYMBOL);
                    });
                    ++bandwidth_reserve_candidates;
#ifndef IS_LOW_MEM
                    create<account_metadata_object>([&](account_metadata_object& m) {
                        m.account = CHAIN_INITIATOR_NAME;
                    });
#endif
                    create<account_authority_object>([&](account_authority_object &auth) {
                        auth.account = CHAIN_INITIATOR_NAME;
                        auth.master.add_authority(initiator_public_key, 1);
                        auth.master.weight_threshold = 1;
                        auth.active = auth.master;
                        auth.regular = auth.active;
                    });
                }

                time_point_sec genesis_time=fc::time_point::now();

                for (int i = 0; i < 0x10000; i++) {
                    create<block_summary_object>([&](block_summary_object &) {});
                }
                create<hardfork_property_object>([&](hardfork_property_object &hpo) {
                    hpo.current_hardfork_version=CHAIN_HARDFORK_STARTUP_VERSION;
                    hpo.processed_hardforks.push_back(genesis_time);
                });

                // Create validator scheduler
                create<validator_schedule_object>([&](validator_schedule_object &wso) {
                    wso.current_shuffled_validators[0] = CHAIN_COMMITTEE_ACCOUNT;
                });

                if(CHAIN_STARTUP_HARDFORKS>0){
                    const hardfork_property_object& hardfork_state = get_hardfork_property_object();
                    uint32_t n=0;
                    for(n=0;n<=CHAIN_STARTUP_HARDFORKS;n++){
                        ilog( "Processing ${n} hardfork", ("n", n) );
                        set_hardfork( n, true );
                    }

                    FC_ASSERT( hardfork_state.current_hardfork_version == _hardfork_versions[n], "Unexpected genesis hardfork state" );

                    const auto& validator_idx = get_index<validator_index>().indices().get<by_id>();
                    vector<validator_id_type> wit_ids_to_update;
                    for( auto it=validator_idx.begin(); it!=validator_idx.end(); ++it )
                     wit_ids_to_update.push_back(it->id);

                    for( validator_id_type wit_id : wit_ids_to_update )
                    {
                        modify( get( wit_id ), [&]( validator_object& wit )
                        {
                            wit.running_version = _hardfork_versions[n];
                            wit.hardfork_version_vote = _hardfork_versions[n];
                            wit.hardfork_time_vote = _hardfork_times[n];
                        } );
                    }
                }
                else{
                    const auto& validator_idx = get_index<validator_index>().indices().get<by_id>();
                    vector<validator_id_type> wit_ids_to_update;
                    for( auto it=validator_idx.begin(); it!=validator_idx.end(); ++it )
                     wit_ids_to_update.push_back(it->id);

                    for( validator_id_type wit_id : wit_ids_to_update )
                    {
                        modify( get( wit_id ), [&]( validator_object& wit )
                        {
                            wit.running_version = _hardfork_versions[0];
                            wit.hardfork_version_vote = _hardfork_versions[0];
                            //wit.hardfork_time_vote = genesis_time;
                        } );
                    }
                }

                create<dynamic_global_property_object>([&](dynamic_global_property_object &p) {
                    p.current_validator = CHAIN_COMMITTEE_ACCOUNT;
                    p.recent_slots_filled = fc::uint128_t::max_value();
                    p.participation_count = 128;
                    p.committee_fund = asset(0, TOKEN_SYMBOL);
                    p.current_supply = asset(init_supply, TOKEN_SYMBOL);
                    p.maximum_block_size = CHAIN_BLOCK_SIZE;
                    p.bandwidth_reserve_candidates = bandwidth_reserve_candidates;
                    p.genesis_time=genesis_time;
                });

                /* VIZ Snapshot */
                auto snapshot_json = fc::path(appbase::app().data_dir() / "snapshot.json");

                if(fc::exists(snapshot_json))
                {
                    share_type init_supply = int64_t( CHAIN_INIT_SUPPLY );
                    ilog("Import snapshot.json");
                    snapshot_items snapshot=fc::json::from_file(snapshot_json).as<snapshot_items>();;
                    for(snapshot_account &account : snapshot.accounts)
                    {
                        public_key_type account_public_key(account.public_key);
                        create< account_object >( [&]( account_object& a )
                        {
                            a.name = account.login;
                            a.memo_key = account_public_key;
                            a.recovery_account = CHAIN_INITIATOR_NAME;
                        } );
                        ++bandwidth_reserve_candidates;

                        create< account_authority_object >( [&]( account_authority_object& auth )
                        {
                            auth.account = account.login;
                            auth.master.add_authority( account_public_key, 1 );
                            auth.master.weight_threshold = 1;
                            auth.active  = auth.master;
                            auth.regular = auth.active;
                            auth.last_master_update = fc::time_point_sec::min();
                        });
                        #ifndef IS_LOW_MEM
                        create< account_metadata_object >([&](account_metadata_object& m) {
                            m.account = account.login;
                        });
                        #endif
                        create_vesting( get_account( account.login ), asset( account.shares_amount, TOKEN_SYMBOL ) );
                        init_supply-=account.shares_amount;

                        ilog( "Import account ${a} with public key ${k}, shares: ${s} (remaining init supply: ${i})", ("a", account.login)("k", account.public_key)("s", account.shares_amount)("i", init_supply) );
                    }
                    const auto& initiator = get_account( CHAIN_INITIATOR_NAME );
                    modify( initiator, [&]( account_object& a )
                    {
                        a.balance  = asset( init_supply, TOKEN_SYMBOL );
                    } );
                    ilog( "Modify initiator account ${a}, remaining balance: ${i}", ("a", CHAIN_INITIATOR_NAME)("i", init_supply) );
                    const auto &gprops = get_dynamic_global_properties();
                    modify(gprops, [&](dynamic_global_property_object &dgp) {
                        dgp.bandwidth_reserve_candidates = bandwidth_reserve_candidates;
                    });
                }
            }
            FC_CAPTURE_AND_RETHROW()
        }

        uint32_t database::validate_transaction(const signed_transaction &trx, uint32_t skip) {
            const uint32_t validate_transaction_steps =
                skip_authority_check |
                skip_transaction_signatures |
                skip_validate_operations |
                skip_tapos_check;

            // in case of multi-thread application, it's allow to validate transaction in read-thread
            agent_proofs proofs;
            if ((skip & validate_transaction_steps) != validate_transaction_steps) {
                // this method can be used only for push_transaction(),
                //  because such transactions only added to pending list,
                //  and they will be rechecked on block generation
                auto validate_action = [&]() {
                    _validate_transaction(trx, skip, &proofs);
                };

                if (!(skip & skip_database_locking)) {
                    with_weak_read_lock(std::move(validate_action));
                } else {
                    validate_action();
                }

                skip |= validate_transaction_steps;
            }

            if (!(skip & skip_apply_transaction)) {
                auto apply_action = [&]() {
                    auto session = start_undo_session();
                    _apply_transaction(trx, skip, &proofs);
                    session.undo();
                };

                if (!(skip & skip_database_locking)) {
                    with_weak_write_lock(std::move(apply_action));
                } else {
                    apply_action();
                }
            }

            // The chain plugin validates with skip_apply_transaction, then pushes
            // using these returned flags. Agent-dependent transactions must collect
            // fresh entry proofs under the write lock, not inherit the signature skip.
            // Keep the legacy fast path for every ordinary-only transaction.
            for (const auto& operation_proofs : proofs.operations) {
                if (!operation_proofs.empty()) {
                    skip &= ~(skip_transaction_signatures | skip_authority_check);
                    break;
                }
            }
            return skip;
        }


        public_key_type database::get_validator_key(const account_name_type& name) {
            return get_validator(name).signing_key;
        }

        void database::_validate_transaction(const signed_transaction &trx, uint32_t skip, agent_proofs* proofs) {
            if (!(skip & skip_validate_operations)) {   /* issue #505 explains why this skip_flag is disabled */
                trx.validate();
            }

            if (!(skip & (skip_transaction_signatures | skip_authority_check))) {
                const chain_id_type &chain_id = CHAIN_ID;

                try {
                    verify_agent_transaction(*this, trx, trx.get_signature_keys(chain_id), false, nullptr, proofs);
                }
                catch (protocol::tx_missing_active_auth &e) {
                    if (get_shared_db_merkle().find(head_block_num() + 1) == get_shared_db_merkle().end()) {
                        throw e;
                    }
                    if (proofs) proofs->operations.clear();
                }
            }

            //Skip all manner of expiration and TaPoS checking if we're on block 1;
            // It's impossible that the transaction is expired, and TaPoS makes no sense as no blocks exist.
            if (BOOST_LIKELY(head_block_num() > 0)) {
                if (!(skip & skip_tapos_check)) {
                    const auto &tapos_block_summary = get<block_summary_object>(trx.ref_block_num);
                    //Verify TaPoS block summary has correct ID prefix,
                    //   and that this block's time is not past the expiration
                    FC_ASSERT(
                        trx.ref_block_prefix == tapos_block_summary.block_id._hash[1], "",
                        ("trx.ref_block_prefix", trx.ref_block_prefix)
                        ("tapos_block_summary", tapos_block_summary.block_id._hash[1]));
                }

                fc::time_point_sec now = head_block_time();

                FC_ASSERT(
                    trx.expiration <= now + fc::seconds(CHAIN_MAX_TIME_UNTIL_EXPIRATION), "",
                    ("trx.expiration", trx.expiration)("now", now)
                    ("max_til_exp", CHAIN_MAX_TIME_UNTIL_EXPIRATION));

                FC_ASSERT(now < trx.expiration, "", ("now", now)("trx.exp", trx.expiration));
            }
        }

        void database::notify_changed_objects() {
            try {
                /*vector< graphene::chainbase::generic_id > ids;
      get_changed_ids( ids );
      CHAIN_TRY_NOTIFY( changed_objects, ids )*/
                /*
      if( _undo_db.enabled() )
      {
         const auto& head_undo = _undo_db.head();
         vector<object_id_type> changed_ids;  changed_ids.reserve(head_undo.old_values.size());
         for( const auto& item : head_undo.old_values ) changed_ids.push_back(item.first);
         for( const auto& item : head_undo.new_ids ) changed_ids.push_back(item);
         vector<const object*> removed;
         removed.reserve( head_undo.removed.size() );
         for( const auto& item : head_undo.removed )
         {
            changed_ids.push_back( item.first );
            removed.emplace_back( item.second.get() );
         }
         CHAIN_TRY_NOTIFY( changed_objects, changed_ids )
      }
      */
            }
            FC_CAPTURE_AND_RETHROW()

        }

        void database::set_flush_interval(uint32_t flush_blocks) {
            _flush_blocks = flush_blocks;
            _next_flush_block = 0;
        }

        const block_log &database::get_block_log() const {
            return _block_log;
        }

//////////////////// private methods ////////////////////

        void database::apply_block(const signed_block &next_block, uint32_t skip) {
            try {
                //fc::time_point begin_time = fc::time_point::now();

                auto block_num = next_block.block_num();
                if (_checkpoints.size() &&
                    _checkpoints.rbegin()->second != block_id_type()) {
                    auto itr = _checkpoints.find(block_num);
                    if (itr != _checkpoints.end())
                        FC_ASSERT(next_block.id() ==
                                  itr->second, "Block did not match checkpoint", ("checkpoint", *itr)("block_id", next_block.id()));

                    if (_checkpoints.rbegin()->first >= block_num) {
                        skip = skip_validator_signature
                               | skip_transaction_signatures
                               | skip_transaction_dupe_check
                               | skip_fork_db
                               | skip_block_size_check
                               | skip_tapos_check
                               | skip_authority_check
                               /* | skip_merkle_check While blockchain is being downloaded, txs need to be validated against block headers */
                               | skip_undo_history_check
                               | skip_validator_schedule_check
                               | skip_validate_operations;
                    }
                }

                _apply_block(next_block, skip);

                // Standalone apply_block (replay / tests): no push_block wrapper will pump the
                // deferred DLT truncation, so do it here. In push_block the flag is true and
                // the pump runs after its write lock is released.
                if (!_defer_block_notifications)
                    run_pending_dlt_block_log_truncation();

                //fc::time_point end_time = fc::time_point::now();
                //fc::microseconds dt = end_time - begin_time;
                if (_flush_blocks != 0) {
                    if (_next_flush_block == 0) {
                        uint32_t lep = block_num + 1 + _flush_blocks * 9 / 10;
                        uint32_t rep = block_num + 1 + _flush_blocks;

                        // use time_point::now() as RNG source to pick block randomly between lep and rep
                        uint32_t span = rep - lep;
                        uint32_t x = lep;
                        if (span > 0) {
                            uint64_t now = uint64_t(fc::time_point::now().time_since_epoch().count());
                            x += now % span;
                        }
                        _next_flush_block = x;
//                        ilog("Next flush scheduled at block ${b}", ("b", x));
                    }

                    if (_next_flush_block == block_num) {
                        _next_flush_block = 0;
//                        ilog("Flushing database shared memory at block ${b}", ("b", block_num));
                        chainbase::database::flush();
                    }
                }

            } FC_CAPTURE_AND_RETHROW((next_block))
        }

        void database::_apply_block(const signed_block &next_block, uint32_t skip) {
            apply_depth_guard depth_guard;
            try {
                uint32_t next_block_num = next_block.block_num();
                const auto &gprops = get_dynamic_global_properties();
                const auto &hardfork_state = get_hardfork_property_object();
                block_id_type next_block_id = block_id_type(next_block.id());

                _validate_block(next_block, skip);

                const validator_object &signing_validator = validate_block_header(skip, next_block);

                // HF16: must run before current_validator is set to this block's
                // producer below — the handoff rule compares against the parent's.
                validate_block_qc(next_block, skip);
                apply_equivocation_proofs(next_block, skip);
                for (const auto &e : next_block.extensions) {
                    if (e.which() == 3) remember_block_qc(e.get<protocol::block_qc_certificate>());
                }

                _current_block_num = next_block_num;
                _current_trx_in_block = 0;
                _current_virtual_op = 0;

                /// modify current validator so transaction evaluators can know who included the transaction,
                /// this is mostly for POW operations which must pay the current_validator
                modify(gprops, [&](dynamic_global_property_object &dgp) {
                    dgp.current_validator = next_block.validator;
                });

                if( BOOST_UNLIKELY( next_block_num == 1 ) )//change genesis
                {
                    time_point_sec genesis_time=next_block.timestamp - fc::seconds(CHAIN_BLOCK_INTERVAL);
                    modify(gprops, [&](dynamic_global_property_object &dgp) {
                        dgp.genesis_time=genesis_time;
                    });
                    modify(hardfork_state, [&](hardfork_property_object &hpo) {
                        hpo.processed_hardforks[0]=genesis_time;
                    });
                }

                /// parse validator version reporting
                process_header_extensions(next_block);

                const auto &validator = get_validator(next_block.validator);
                FC_ASSERT(validator.running_version >= hardfork_state.current_hardfork_version,
                        "Block produced by validator that is not running current hardfork",
                        ("validator", validator)("next_block.validator", next_block.validator)("hardfork_state", hardfork_state)
                );

                for (const auto &trx : next_block.transactions) {
                    /* We do not need to push the undo state for each transaction
                     * because they either all apply and are valid or the
                     * entire block fails to apply.  We only need an "undo" state
                     * for transactions when validating broadcast transactions or
                     * when building a block.
                     */
                    apply_transaction(trx, skip);
                    ++_current_trx_in_block;
                }

                _current_trx_in_block = -1;
                _current_op_in_trx = 0;
                _current_virtual_op = 0;

                update_global_dynamic_data(next_block, skip);
                update_signing_validator(signing_validator, next_block);

                update_last_irreversible_block(skip);

                create_block_summary(next_block);
                clear_expired_proposals();
                clear_expired_transactions();
                clear_expired_delegations();
                if(has_hardfork(CHAIN_HARDFORK_9)){
                    clear_used_invites();
                    clear_closed_committee_requests();
                }
                update_bandwidth_reserve_candidates();
                update_validator_schedule();
                if (_debug_block_production) ilog("DEBUG_CRASH: update_validator_schedule done");

                if (_debug_block_production) ilog("DEBUG_CRASH: process_funds start");
                if(has_hardfork(CHAIN_HARDFORK_4)){
                    process_inflation_recalc();
                    expire_award_shares_processing();
                }
                process_funds();
                if (_debug_block_production) ilog("DEBUG_CRASH: process_funds done");
                if (has_hardfork(CHAIN_HARDFORK_13)) {
                    process_validator_epoch_distribution();
                }
                process_content_cashout();
                process_vesting_withdrawals();

                account_recovery_processing();
                expire_escrow_ratification();

                if(has_hardfork(CHAIN_HARDFORK_11)){
                    account_on_auction_expiration();
                }

                clear_null_account_balance();
                clear_anonymous_account_balance();
                claim_committee_account_balance();

                committee_processing();
                paid_subscribe_processing();
                process_pm_markets();
                process_hardforks();

                check_block_post_validation_chain();
                create_block_post_validation(next_block_num,next_block_id,next_block.validator);

                // notify observers that the block has been applied
                if (_debug_block_production) ilog("DEBUG_CRASH: notify_applied_block start");
                if (_defer_block_notifications) {
                    // Defer notification until after the write lock is released.
                    // This prevents slow plugin callbacks (MongoDB, etc.) from
                    // blocking P2P/RPC threads while the write lock is held.
                    _pending_block_notifications.push_back(next_block);
                } else {
                    // Direct call (replay / standalone apply_block) — no
                    // write lock contention, safe to notify immediately.
                    notify_applied_block(next_block);
                }
                if (_debug_block_production) ilog("DEBUG_CRASH: notify_applied_block done");

                if (_debug_block_production) ilog("DEBUG_CRASH: notify_changed_objects start");
                notify_changed_objects();
                if (_debug_block_production) ilog("DEBUG_CRASH: _apply_block EXIT");
            } FC_CAPTURE_LOG_AND_RETHROW((next_block.block_num()))
        }

        void database::process_header_extensions(const signed_block &next_block) {
            auto itr = next_block.extensions.begin();

            while (itr != next_block.extensions.end()) {
                switch (itr->which()) {
                    case 0: // void_t
                        break;
                    case 1: // version
                    {
                        auto reported_version = itr->get<version>();
                        const auto &signing_validator = get_validator(next_block.validator);
                        //idump( (next_block.validator)(signing_validator.running_version)(reported_version) );

                        if (reported_version !=
                            signing_validator.running_version) {
                            modify(signing_validator, [&](validator_object &wo) {
                                wo.running_version = reported_version;
                            });
                        }
                        break;
                    }
                    case 2: // hardfork_version vote
                    {
                        auto hfv = itr->get<hardfork_version_vote>();
                        const auto &signing_validator = get_validator(next_block.validator);
                        //idump( (next_block.validator)(signing_validator.running_version)(hfv) );

                        if (hfv.hf_version !=
                            signing_validator.hardfork_version_vote ||
                            hfv.hf_time != signing_validator.hardfork_time_vote) {
                            modify(signing_validator, [&](validator_object &wo) {
                                wo.hardfork_version_vote = hfv.hf_version;
                                wo.hardfork_time_vote = hfv.hf_time;
                            });
                        }

                        break;
                    }
                    case 3: // block_qc_certificate — verified in validate_block_qc()
                    case 4: // block_timeout_certificate — verified in validate_block_qc()
                    case 5: // block_equivocation_proof — verified in apply_equivocation_proofs()
                    case 6: // block_timeout_certificate_v2 — verified in validate_block_qc()
                        break;
                    default:
                        FC_ASSERT(false, "Unknown extension in block header");
                }

                ++itr;
            }
        }

        void database::apply_transaction(const signed_transaction &trx, uint32_t skip) {
            _apply_transaction(trx, skip);
            notify_on_applied_transaction(trx);
        }

        void database::_apply_transaction(const signed_transaction &trx, uint32_t skip, const agent_proofs* proofs) {
            apply_depth_guard depth_guard;
            try {
                // Block-level notifications must also see an empty ID after a rejected transaction.
                const auto clear_trx_id = fc::make_scoped_exit([this] {
                    _current_trx_id = transaction_id_type();
                });
                _current_trx_id = trx.id();
                _current_virtual_op = 0;

                auto &trx_idx = get_index<transaction_index>();
                auto trx_id = trx.id();
                // idump((trx_id)(skip&skip_transaction_dupe_check));
                FC_ASSERT((skip & skip_transaction_dupe_check) ||
                          trx_idx.indices().get<by_trx_id>().find(trx_id) == trx_idx.indices().get<by_trx_id>().end(),
                          "Duplicate transaction check failed", ("trx_ix", trx_id));

                // Retain entry-time proofs across the read-validation/dry-apply split.
                // Full block application collects them in its existing validation pass;
                // ordinary proofs are never rechecked after authority rotation.
                agent_proofs entry_proofs;
                _validate_transaction(trx, skip, &entry_proofs);
                if (!proofs) proofs = &entry_proofs;

                flat_set<account_name_type> required;
                vector<authority> other;
                trx.get_required_authorities(required, required, required, other);

                auto trx_size = fc::raw::pack_size(trx);

                const validator_schedule_object &consensus = get_validator_schedule_object();

                for (const auto& auth : required) {
                    // A by_name miss of a live account is reported as corruption inside get_account().
                    const auto& acnt = get_account(auth);
                    update_account_bandwidth(acnt, trx_size);
                    if(has_hardfork(CHAIN_HARDFORK_6)){
                        for (const auto& op : trx.operations) {
                            if (is_data_operation(op)) {
                                 update_account_bandwidth(acnt, uint32_t(trx_size * consensus.median_props.data_operations_cost_additional_bandwidth / CHAIN_100_PERCENT));
                            }
                        }
                    }
                }

                //Insert transaction into unique transactions database.
                if (!(skip & skip_transaction_dupe_check)) {
                    create<transaction_object>([&](transaction_object &transaction) {
                        transaction.trx_id = trx_id;
                        transaction.expiration = trx.expiration;
                        fc::raw::pack(transaction.packed_trx, trx);
                    });
                }

                //Finally process the operations
                _current_op_in_trx = 0;
                for (const auto &op : trx.operations) {
                    try {
                        if (!proofs->operations.empty()) {
                            for (const auto& proof : proofs->operations[_current_op_in_trx])
                                FC_ASSERT(agent_operation_allowed(*this, op, proof.first, proof.second),
                                          "Agent permission revoked before operation", ("account", proof.first));
                        }
                        apply_operation(op);
                        ++_current_op_in_trx;
                    } FC_CAPTURE_AND_RETHROW((op));
                }
            } FC_CAPTURE_AND_RETHROW((trx))
        }

        void database::apply_operation(const operation &op, bool is_virtual /* false */) {
            _apply_progress.fetch_add(1, std::memory_order_relaxed); // push_block stall monitor progress signal
            operation_notification note(op);
            if (is_virtual) {
                ++_current_virtual_op;
                note.virtual_op = _current_virtual_op;
            }
            notify_pre_apply_operation(note);
            _my->_evaluator_registry.get_evaluator(op).apply(op);
            notify_post_apply_operation(note);
        }

        const validator_object &database::validate_block_header(uint32_t skip, const signed_block &next_block) const {
            try {
                FC_ASSERT(head_block_id() ==
                          next_block.previous, "", ("head_block_id", head_block_id())("next.prev", next_block.previous));
                FC_ASSERT(head_block_time() <
                          next_block.timestamp, "", ("head_block_time", head_block_time())("next", next_block.timestamp)("blocknum", next_block.block_num()));
                const validator_object &validator = get_validator(next_block.validator);

                if (!(skip & skip_validator_signature)) {
                    FC_ASSERT(validator.signing_key != public_key_type(),
                              "Validator '${w}' has null signing key — cannot validate block #${n}. "
                              "The validator disabled their key or the node is on a different fork.",
                              ("w", next_block.validator)("n", next_block.block_num()));
                    FC_ASSERT(next_block.validate_signee(validator.signing_key));
                }

                if (!(skip & skip_validator_schedule_check)) {
                    uint32_t slot_num = get_slot_at_time(next_block.timestamp);
                    FC_ASSERT(slot_num > 0);

                    string scheduled_validator = get_scheduled_validator(slot_num);

                    // During emergency consensus, the validator schedule can diverge
                    // between competing forks (different blocks → different shuffle).
                    // A block from another fork may have a different validator for the
                    // same slot — that block is still valid, just from a different
                    // chain view.  Accept it: if a competing block from the
                    // "correct" validator arrives, fork_db picks the winner via
                    // vote-weighted comparison.  If no competition arrives, this
                    // block IS the correct one.
                    //
                    // We still validate the signature (the validator must hold the
                    // correct signing key) and all other block properties — we only
                    // relax the strict slot-to-validator mapping.
                    const dynamic_global_property_object &dgp = get_dynamic_global_properties();
                    if (has_hardfork(CHAIN_HARDFORK_12) && dgp.emergency_consensus_active) {
                        if (validator.owner != scheduled_validator) {
                            // Relax strict slot-to-validator mapping, but still
                            // require the validator to be IN the current schedule.
                            // This prevents arbitrary key holders from producing
                            // blocks in random slots while allowing competing
                            // forks with different shuffles to interoperate.
                            const validator_schedule_object &wso = get_validator_schedule_object();
                            bool in_schedule = false;
                            for (int i = 0; i < wso.num_scheduled_validators; i += CHAIN_BLOCK_VALIDATOR_REPEAT) {
                                if (wso.current_shuffled_validators[i] == validator.owner) {
                                    in_schedule = true;
                                    break;
                                }
                            }
                            FC_ASSERT(in_schedule,
                                "Emergency mode: block from validator ${w} not in current schedule",
                                ("w", validator.owner));
                            dlog("Emergency mode: accepting block from ${bw} at slot scheduled for ${sw} "
                                 "(slot_num=${slot}, block=#${num})",
                                 ("bw", next_block.validator)("sw", scheduled_validator)
                                 ("slot", slot_num)("num", next_block.block_num()));
                        }
                    } else {
                        if (validator.owner != scheduled_validator) {
                            // Throw a typed exception so the caller can
                            // distinguish a schedule mismatch from other
                            // validation failures.  Schedule mismatch is
                            // a soft fork-resolution condition: the block
                            // is kept in fork_db, and a heavier branch can
                            // win via vote-weighted comparison.
                            FC_THROW_EXCEPTION(wrong_scheduled_validator_exception,
                                "Validator produced block at wrong time",
                                ("block validator", next_block.validator)("scheduled", scheduled_validator)("slot_num", slot_num));
                        }
                    }
                }

                return validator;
            } FC_CAPTURE_AND_RETHROW()
        }

        void database::create_block_summary(const signed_block &next_block) {
            try {
                block_summary_id_type sid(next_block.block_num() & 0xffff);
                modify(get<block_summary_object>(sid), [&](block_summary_object &p) {
                    p.block_id = next_block.id();
                });
            } FC_CAPTURE_AND_RETHROW()
        }

        void database::update_global_dynamic_data(const signed_block &b, uint32_t skip) {
            try {
                auto block_size = fc::raw::pack_size(b);
                const dynamic_global_property_object &_dgp =
                        get_dynamic_global_properties();
                const validator_schedule_object &consensus = get_validator_schedule_object();

                uint32_t missed_blocks = 0;
                if (head_block_time() != fc::time_point_sec()) {
                    missed_blocks = get_slot_at_time(b.timestamp);
                    // assert() is compiled out in release builds: a slot of 0 (block time
                    // before the first slot, e.g. post-HF16 1 s blocks replayed while the
                    // node still applies the 3 s interval) wrapped missed_blocks to 2^32-1
                    // and the miss loop below ran for hours (21-validator stand, replay with
                    // the fork forced only after replay: block numbers past #20M, 7 GB log).
                    FC_ASSERT(missed_blocks != 0,
                              "Block #${n} time ${t} is before the first slot ${s} (interval ${i} s)",
                              ("n", b.block_num())("t", b.timestamp)("s", get_slot_time(1))("i", block_interval()));
                    missed_blocks--;
                    for (uint32_t i = 0; i < missed_blocks; ++i) {
                        // A schedule slot can be EMPTY. `validator_schedule_object` is filled with
                        // `num_scheduled_validators` names, but the chain may have fewer validators
                        // than that (and on the 21-validator HF16 stand one genesis candidate never
                        // got a validator object), so the shuffled array carries empty strings.
                        // get_validator("") throws `unknown key`, and this loop runs on the APPLY
                        // path: the throw rejects the very block that would carry the chain past
                        // the empty slot, on every node, forever. Measured 01.11.2026 on the HF16
                        // stand: freeze at #21, `_apply_block: unknown key {"name":""}` repeated.
                        // There is nobody to charge for an empty slot -- it was not produced by a
                        // validator and no validator can be blamed -- so skip it. The slot is
                        // still counted in the slot arithmetic above; only the penalty is skipped.
                        const string missed_validator = get_scheduled_validator(i + 1);
                        if (missed_validator.empty())
                            continue;
                        const auto &validator_missed = get_validator(missed_validator);

                        // During emergency mode, skip penalties for offline validators.
                        // The hybrid schedule assigns committee to fill their slots, but
                        // their slots still get counted as "missed" when committee produces.
                        // Without this guard, offline validators accumulate penalties and
                        // eventually get signing_key=null (shutdown), which defeats the
                        // purpose of emergency penalty reset and prevents recovery.
                        bool is_emergency_offline_validator =
                            has_hardfork(CHAIN_HARDFORK_12) &&
                            _dgp.emergency_consensus_active &&
                            validator_missed.owner != b.validator &&
                            validator_missed.owner != CHAIN_EMERGENCY_VALIDATOR_ACCOUNT;

                        // The committee (emergency) validator is the recovery anchor.
                        // In the hybrid emergency schedule it occupies many slots it
                        // cannot all fill, so every block produced by a real validator
                        // marks committee's other slots as "missed". It must NEVER be
                        // penalized or have its signing_key blanked by the miss logic:
                        // blanking it makes every committee slot return not_my_turn in
                        // the validator plugin, permanently disabling the only validator
                        // that can sustain emergency consensus and deadlocking recovery.
                        // Its key is managed solely by emergency activation/deactivation.
                        bool is_emergency_committee =
                            has_hardfork(CHAIN_HARDFORK_12) &&
                            _dgp.emergency_consensus_active &&
                            validator_missed.owner == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT;

                        if (!is_emergency_offline_validator && !is_emergency_committee && validator_missed.owner != b.validator) {
                            ilog("\033[91mMissed block: validator ${w} did not produce block #${n} at ${t} (next: ${next})\033[0m",
                                 ("w", validator_missed.owner)
                                 ("n", head_block_num() + i + 1)
                                 ("t", get_slot_time(i + 1))
                                 ("next", get_scheduled_validator(i + 2)));
                        }

                        modify(validator_missed, [&](validator_object &w) {
                            // Only reset current_run for validators that actually missed their slot.
                            // In emergency hybrid mode, the committee validator occupies multiple
                            // schedule slots and produces the current block.  If we reset current_run
                            // for the committee validator's duplicate slots (which are also "missed"
                            // because committee can't fill all slots simultaneously), current_run
                            // never reaches CHAIN_IRREVERSIBLE_SUPPORT_MIN_RUN, so
                            // last_supported_block_num never advances and LIB stalls.
                            if (w.owner != b.validator) {
                                w.current_run = 0;
                            }
                            if(is_emergency_committee) {
                                // Recovery anchor: never penalize or blank the committee
                                // key for missed slots. See is_emergency_committee above.
                            } else if(is_emergency_offline_validator) {
                                // Emergency mode: skip per-block vote penalties and total_missed.
                                // Key-blanking uses a deterministic consensus check:
                                // head_block_num - last_confirmed_block_num (both on-chain state)
                                // against CHAIN_EMERGENCY_MAX_VALIDATOR_MISSED_BLOCKS.
                                // All nodes compute the same result.
                                if (w.signing_key != public_key_type() &&
                                    head_block_num() -
                                    w.last_confirmed_block_num >
                                    CHAIN_EMERGENCY_MAX_VALIDATOR_MISSED_BLOCKS) {
                                    elog("Emergency consensus: Validator ${w} missed ${missed} blocks since last confirmed ${lc} "
                                         "(threshold=${t}), blanking signing_key",
                                         ("w", w.owner)("missed", head_block_num() - w.last_confirmed_block_num)
                                         ("lc", w.last_confirmed_block_num)("t", CHAIN_EMERGENCY_MAX_VALIDATOR_MISSED_BLOCKS));
                                    w.signing_key = public_key_type();
                                    push_virtual_operation(shutdown_validator_operation(w.owner));
                                }
                            } else if(validator_missed.owner != b.validator){
                                // total_missed does not increment when validator_missed.owner == b.validator
                                // because a low total_missed is a "prestige" item and a validator that
                                // restarts a dead network is "rewarded" by not having total_missed
                                // increase for any blocks they missed in the gap.
                                // Also, this prevents initminer from having a large total_missed.
                                w.total_missed++;

                                if(has_hardfork(CHAIN_HARDFORK_6)){// Consensus counted votes penalty to validator for block missing
                                    w.penalty_percent+=consensus.median_props.validator_miss_penalty_percent;
                                    w.counted_votes=(fc::uint128_t(w.votes) - (fc::uint128_t(w.votes) * std::min(w.penalty_percent,uint32_t(CHAIN_100_PERCENT)) / CHAIN_100_PERCENT )).to_uint64();

                                    create<validator_penalty_expire_object>([&](validator_penalty_expire_object& wpe) {
                                        wpe.validator = validator_missed.owner;
                                        wpe.penalty_percent = consensus.median_props.validator_miss_penalty_percent;
                                        wpe.expires = head_block_time() + fc::seconds(consensus.median_props.validator_miss_penalty_duration);
                                    });
                                }

                                if (w.signing_key != public_key_type() &&
                                    head_block_num() -
                                    w.last_confirmed_block_num >
                                    CHAIN_MAX_VALIDATOR_MISSED_BLOCKS) {
                                    elog("Validator ${w} missed too many blocks (${missed} since last confirmed ${lc}), blanking signing_key (was ${k})",
                                         ("w", w.owner)("missed", head_block_num() - w.last_confirmed_block_num)
                                         ("lc", w.last_confirmed_block_num)("k", w.signing_key));
                                    w.signing_key = public_key_type();
                                    push_virtual_operation(shutdown_validator_operation(w.owner));
                                }
                            }
                        });
                    }
                }

                // dynamic global properties updating
                modify(_dgp, [&](dynamic_global_property_object &dgp) {
                    // This is constant time assuming 100% participation. It is O(B) otherwise (B = Num blocks between update)
                    for (uint32_t i = 0; i < missed_blocks + 1; i++) {
                        dgp.participation_count -= dgp.recent_slots_filled.hi & 0x8000000000000000ULL ? 1 : 0;
                        dgp.recent_slots_filled = (dgp.recent_slots_filled << 1) + (i == 0 ? 1 : 0);
                        dgp.participation_count += (i == 0 ? 1 : 0);
                    }

                    dgp.head_block_number = b.block_num();
                    dgp.head_block_id = b.id();
                    dgp.time = b.timestamp;
                    dgp.current_aslot += missed_blocks + 1;
                    dgp.average_block_size =
                            (99 * dgp.average_block_size + block_size) / 100;

       /*
       *  About once per minute the average network use is consulted and used to adjust
       *  the reserve ratio. Anything above 25% usage
       *  reduces the ratio by half which should instantly bring the network from 50% to
       *  25% use unless the demand comes from users who have surplus capacity. In other
       *  words, a 50% reduction in reserve ratio does not result in a 50% reduction in
       *  usage, it will only impact users who where attempting to use more than 50% of
       *  their capacity.
       *
       *  When the reserve ratio is at its max (check CHAIN_MAX_RESERVE_RATIO) a 50%
       *  reduction will take 3 to 4 days to return back to maximum. When it is at its
       *  minimum it will return back to its prior level in just a few minutes.
       *
       *  If the network reserve ratio falls under 100 then it is probably time to
       *  increase the capacity of the network.
       */
                    if (dgp.head_block_number % (60 / block_interval()) == 0) {
                        if (dgp.average_block_size > dgp.maximum_block_size / 4) {
                            dgp.current_reserve_ratio /= 2; /// exponential back up
                        } else { /// linear growth... not much fine grain control near full capacity
                            dgp.current_reserve_ratio++;
                        }

                        if (dgp.current_reserve_ratio >
                            CHAIN_MAX_RESERVE_RATIO) {
                            dgp.current_reserve_ratio = CHAIN_MAX_RESERVE_RATIO;
                        }

                        //Add minimum reserve ratio (10% from maximum) for preventing spam causes too big falls for small network activity
                        if (dgp.current_reserve_ratio <
                            ( CHAIN_MAX_RESERVE_RATIO / 10 ) ) {
                            dgp.current_reserve_ratio = CHAIN_MAX_RESERVE_RATIO / 10;
                        }
                    }
                    dgp.max_virtual_bandwidth = (dgp.maximum_block_size *
                                                 dgp.current_reserve_ratio *
                                                 CHAIN_BANDWIDTH_PRECISION *
                                                 CHAIN_BANDWIDTH_AVERAGE_WINDOW_SECONDS) /
                                                block_interval();
                });

                if (!(skip & skip_undo_history_check)) {
                    // HF16 (1 s blocks, Q#3108=A): CHAIN_MAX_UNDO_HISTORY is already in native 1 s blocks
                    // (same 8.3 h wall-clock window), so no runtime scaling.
                    const uint32_t max_undo = CHAIN_MAX_UNDO_HISTORY;
                    CHAIN_ASSERT(
                        _dgp.head_block_number - _dgp.last_irreversible_block_num < max_undo,
                        undo_database_exception,
                        "The database does not have enough undo history to support a blockchain with so many missed blocks. "
                        "Please add a checkpoint if you would like to continue applying blocks beyond this point.",
                        ("last_irreversible_block_num", _dgp.last_irreversible_block_num)
                        ("head", _dgp.head_block_number)
                        ("max_undo", max_undo));
                }

                // === HARDFORK 12: EMERGENCY CONSENSUS MODE ACTIVATION ===
                if (has_hardfork(CHAIN_HARDFORK_12) && !_dgp.emergency_consensus_active) {
                    // Activate emergency mode when nobody produced a block for
                    // at least CHAIN_EMERGENCY_CONSENSUS_TIMEOUT_SEC seconds, i.e.
                    // there was a single continuous production gap of that length
                    // between the previous head block and THIS block.
                    //
                    // We measure the REAL gap, not the distance from LIB. LIB is
                    // frozen while emergency is active (check_block_post_validation_chain
                    // returns early) and only catches up one block at a time after
                    // recovery, so a LIB-based check re-fires the instant emergency
                    // is deactivated — LIB is still far behind head — producing an
                    // activation/deactivation flip-flop. The continuous gap is
                    //   (missed_blocks + 1) * CHAIN_BLOCK_INTERVAL
                    // and collapses back to one interval as soon as blocks flow
                    // again, so it cannot re-trigger right after recovery.
                    //
                    // DETERMINISM: missed_blocks is derived purely from block
                    // timestamps via get_slot_at_time() (computed above, before
                    // dgp.time is advanced to b.timestamp), so it is identical on
                    // every node and during every replay. No block_log fetch,
                    // config flag, wall-clock time, or skip-flag gates it.
                    uint32_t gap_sec = (missed_blocks + 1) * block_interval();

                    {
                        if (gap_sec >= CHAIN_EMERGENCY_CONSENSUS_TIMEOUT_SEC && emergency_entry_allowed()) {
                            // Enter emergency consensus mode
                            //
                            // HF17: remember the schedule that is in force NOW. After this block the
                            // hybrid override pads it to CHAIN_MAX_VALIDATORS with committee slots
                            // and blanked keys make "who was here" unanswerable, so the exit
                            // threshold has to be derived from this measurement, not from a later
                            // count. The schedule read here is the NORMAL one (emergency is only
                            // being switched on): update_validator_schedule() ran earlier in this
                            // block and, if it rebuilt, did so before this code. Both the fork test
                            // and the schedule read are taken outside modify().
                            const bool record_entry_size = has_hardfork(CHAIN_HARDFORK_17);
                            const uint32_t schedule_size_on_entry = record_entry_size
                                ? uint32_t(get_validator_schedule_object().num_scheduled_validators / CHAIN_BLOCK_VALIDATOR_REPEAT)
                                : 0;
                            modify(_dgp, [&](dynamic_global_property_object &dgp) {
                                dgp.emergency_consensus_active = true;
                                dgp.emergency_consensus_start_block = b.block_num();
                                if (record_entry_size)
                                    dgp.emergency_schedule_size_on_entry = schedule_size_on_entry;
                            });

                            // Change 5: Ensure emergency validator object exists with correct key
                            const auto &validator_by_name = get_index<validator_index>().indices().get<by_name>();
                            auto wit_itr = validator_by_name.find(CHAIN_EMERGENCY_VALIDATOR_ACCOUNT);

                            if (wit_itr == validator_by_name.end()) {
                                create<validator_object>([&](validator_object &w) {
                                    w.owner = CHAIN_EMERGENCY_VALIDATOR_ACCOUNT;
                                    w.signing_key = CHAIN_EMERGENCY_VALIDATOR_PUBLIC_KEY;
                                    w.created = head_block_time();
                                    w.schedule = validator_object::top;
                                    // Set running version to match the binary
                                    w.running_version = CHAIN_VERSION;
                                    // Vote for the CURRENTLY APPLIED hardfork version, not
                                    // CHAIN_HARDFORK_VERSION (which may be ahead). This makes
                                    // committee a neutral voter that reinforces the status quo
                                    // and does not push for a new hardfork on its own.
                                    const auto &hfp = get_hardfork_property_object();
                                    w.hardfork_version_vote = hfp.current_hardfork_version;
                                    w.hardfork_time_vote = hfp.processed_hardforks[hfp.last_hardfork];
                                    // Copy the current median chain properties so that the
                                    // committee validator does not skew the median when it's
                                    // counted in update_median_validator_props(). With median
                                    // props, N committee entries are invisible to the median
                                    // computation (they just reinforce the existing median).
                                    w.props = get_validator_schedule_object().median_props;
                                });
                            } else {
                                modify(*wit_itr, [&](validator_object &w) {
                                    w.signing_key = CHAIN_EMERGENCY_VALIDATOR_PUBLIC_KEY;
                                    w.schedule = validator_object::top;
                                    // Update version fields on re-activation too
                                    w.running_version = CHAIN_VERSION;
                                    const auto &hfp = get_hardfork_property_object();
                                    w.hardfork_version_vote = hfp.current_hardfork_version;
                                    w.hardfork_time_vote = hfp.processed_hardforks[hfp.last_hardfork];
                                    // Sync chain properties with current median
                                    w.props = get_validator_schedule_object().median_props;
                                });
                            }

                            // Change 7: Disable all real validators and reset penalties.
                            // On emergency start, zero signing_key so ONLY committee produces.
                            // Operators must manually re-enable validators via update_validator tx.
                            const auto &validator_idx = get_index<validator_index>().indices().get<by_id>();
                            uint32_t blanked_count = 0;
                            for (auto witr = validator_idx.begin(); witr != validator_idx.end(); ++witr) {
                                if (witr->owner == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT) continue;
                                if (witr->signing_key != public_key_type()) blanked_count++;
                                modify(*witr, [&](validator_object &w) {
                                    w.signing_key = public_key_type();
                                    w.penalty_percent = 0;
                                    w.counted_votes = w.votes;
                                    w.current_run = 0;
                                });
                            }
                            elog("Emergency consensus started: blanked signing_key for ${n} validators. "
                                 "Operators must send update_validator tx to re-enable after emergency ends.",
                                 ("n", blanked_count));

                            // Remove all pending penalty expiration objects
                            const auto &penalty_idx = get_index<validator_penalty_expire_index>().indices().get<by_id>();
                            auto pen_itr = penalty_idx.begin();
                            while (pen_itr != penalty_idx.end()) {
                                const auto &current = *pen_itr;
                                ++pen_itr;
                                remove(current);
                            }

                            // Override validator schedule: all slots -> emergency validator.
                            // The hybrid schedule replaces it at the next update_validator_schedule,
                            // which runs when head % (CHAIN_MAX_VALIDATORS * REPEAT) == 0.
                            // next_shuffle_block_num is informational only: nothing reads it.
                            const validator_schedule_object &wso = get_validator_schedule_object();
                            modify(wso, [&](validator_schedule_object &_wso) {
                                for (int i = 0; i < _wso.num_scheduled_validators; i++) {
                                    _wso.current_shuffled_validators[i] = CHAIN_EMERGENCY_VALIDATOR_ACCOUNT;
                                }
                                _wso.next_shuffle_block_num = head_block_num() + _wso.num_scheduled_validators;
                            });

                            // Notify fork_db about emergency mode
                            _fork_db.set_emergency_mode(true);

                            ilog("EMERGENCY CONSENSUS MODE activated at block ${b}. "
                                "No block produced for ${sec} seconds (${m} missed slots) "
                                "before this block. Emergency validator: ${w}",
                                ("b", b.block_num())("sec", gap_sec)("m", missed_blocks)
                                ("w", CHAIN_EMERGENCY_VALIDATOR_ACCOUNT));
                        } // end if (gap_sec >= TIMEOUT)
                    } // end bare scope (replaces former lib_time_available else)
                } // end if (has_hardfork(HF12) && !emergency_active)
            } FC_CAPTURE_AND_RETHROW()
        }

        //after block is applied check block post validation chain step by step
        //if count of validation is more than 2/3 of validators, then update last irreversible block num
        void database::check_block_post_validation_chain(){
            try {
                // Don't advance LIB via post-validation chain during emergency mode
                const dynamic_global_property_object &emergency_dpo2 = get_dynamic_global_properties();
                if (has_hardfork(CHAIN_HARDFORK_12) && emergency_dpo2.emergency_consensus_active) {
                    return;
                }

                const auto& validation_list = get_index<validator_confirmation_index>().indices().get<by_id>();
                if(!validation_list.empty()){
                    const dynamic_global_property_object &dpo = get_dynamic_global_properties();
                    const validator_schedule_object &wso = get_validator_schedule_object();
                    //ilog("! check_block_post_validation_chain = ${n}", ("n", validation_list.size()));
                    auto itr = validation_list.begin();
                    while(itr != validation_list.end())
                    {
                        bool remove_validated = false;
                        const auto& current = *itr;
                        itr++;
                        if((1 + dpo.last_irreversible_block_num) == current.block_num){
                            const auto count = current.count_confirmations();
                            if(count >= (size_t(wso.num_scheduled_validators) * CHAIN_IRREVERSIBLE_THRESHOLD / CHAIN_100_PERCENT)){
                                modify(dpo, [&](dynamic_global_property_object &_dpo) {
                                    _dpo.last_irreversible_block_num = current.block_num;
                                    _dpo.last_irreversible_block_id = block_id_type();
                                    _dpo.last_irreversible_block_ref_num = 0;
                                    _dpo.last_irreversible_block_ref_prefix = 0;
                                });

                                commit(dpo.last_irreversible_block_num);

                                if (!_dlt_mode) {
                                    // output to block log based on new last irreverisible block num
                                    const auto &tmp_head = _block_log.head();
                                    uint64_t log_head_num = 0;

                                    if (tmp_head) {
                                        log_head_num = tmp_head->block_num();
                                    }

                                    if (log_head_num < dpo.last_irreversible_block_num) {
                                        while (log_head_num < dpo.last_irreversible_block_num) {
                                            std::shared_ptr<fork_item> block = _fork_db.fetch_block_on_main_branch_by_number(
                                                    log_head_num + 1);
                                            FC_ASSERT(block, "Current fork in the fork database does not contain the last_irreversible_block");
                                            _block_log.append(block->data);
                                            log_head_num++;
                                        }

                                        _block_log.flush();
                                    }
                                } else if (_dlt_block_log_max_blocks > 0) {
                                    // DLT mode: write irreversible blocks to the rolling dlt_block_log
                                    const auto &dlt_head = _dlt_block_log.head();
                                    uint64_t dlt_head_num = 0;

                                    if (dlt_head) {
                                        dlt_head_num = dlt_head->block_num();
                                    }

                                    // If dlt_block_log is empty (fresh from snapshot), skip past
                                    // already-irreversible blocks -- the snapshot is trusted.
                                    // Use LIB-1 so the current newly-irreversible block IS written.
                                    if (dlt_head_num == 0 && dpo.last_irreversible_block_num > 0) {
                                        dlt_head_num = dpo.last_irreversible_block_num - 1;
                                    }

                                    if (dlt_head_num < dpo.last_irreversible_block_num) {
                                        bool wrote_any = false;
                                        while (dlt_head_num < dpo.last_irreversible_block_num) {
                                            std::shared_ptr<fork_item> block = _fork_db.fetch_block_on_main_branch_by_number(
                                                    dlt_head_num + 1);
                                            if (!block) {
                                                // Block not in fork database — after DLT restart there
                                                // can be a gap between dlt_block_log end and fork_db start.
                                                // Find the earliest block fork_db has and reset dlt_block_log
                                                // to start from there so future blocks are saved.
                                                uint32_t fork_start = 0;
                                                for (uint32_t n = dlt_head_num + 2; n <= dpo.last_irreversible_block_num; ++n) {
                                                    if (_fork_db.fetch_block_on_main_branch_by_number(n)) {
                                                        fork_start = n;
                                                        break;
                                                    }
                                                }
                                                if (fork_start > 0) {
                                                    ilog("DLT block log: gap detected between dlt_end=${dlt_end} and "
                                                         "fork_db_start=${fork_start} (LIB=${lib}). "
                                                         "Resetting dlt_block_log to start from fork_db.",
                                                         ("dlt_end", dlt_head_num)
                                                         ("fork_start", fork_start)
                                                         ("lib", dpo.last_irreversible_block_num));
                                                    _dlt_block_log.reset();
                                                    // Write all available blocks from fork_start to LIB
                                                    for (uint32_t n = fork_start; n <= dpo.last_irreversible_block_num; ++n) {
                                                        auto fb = _fork_db.fetch_block_on_main_branch_by_number(n);
                                                        if (fb) {
                                                            _dlt_block_log.append(fb->data);
                                                            wrote_any = true;
                                                        } else {
                                                            break; // end of contiguous range
                                                        }
                                                    }
                                                    // Signal snapshot plugin to create a fresh snapshot
                                                    // so other DLT nodes can catch up from us
                                                    try { dlt_block_log_was_reset(); } catch (...) {}
                                                }
                                                break;
                                            }
                                            _dlt_block_log.append(block->data);
                                            dlt_head_num++;
                                            wrote_any = true;
                                        }

                                        if (wrote_any) {
                                            _dlt_block_log.flush();
                                        }
                                    }

                                    // Rolling truncation: when size exceeds 2x limit, trim to 1x.
                                    // Only records the request — the rewrite runs after the
                                    // chainbase write lock is released (see run_pending_...).
                                    schedule_dlt_block_log_truncation();
                                }

                                //modify dpo after block log commit
                                if (current.block_num == dpo.last_irreversible_block_num) {
                                    modify(dpo, [&](dynamic_global_property_object &_dpo) {
                                        if (!_dlt_mode) {
                                            auto irreversible_block = _block_log.read_block_by_num(_dpo.last_irreversible_block_num);
                                            if (!irreversible_block.valid()) {
                                                auto fork_block = _fork_db.fetch_block_on_main_branch_by_number(_dpo.last_irreversible_block_num);
                                                if (fork_block) {
                                                    irreversible_block = fork_block->data;
                                                }
                                            }
                                            if (irreversible_block.valid()) {
                                                _dpo.last_irreversible_block_id = irreversible_block->id();
                                                _dpo.last_irreversible_block_ref_num = _dpo.last_irreversible_block_num & 0xFFFF;
                                                _dpo.last_irreversible_block_ref_prefix= _dpo.last_irreversible_block_id._hash[1];
                                            }
                                        } else if (_dlt_block_log_max_blocks > 0) {
                                            auto irreversible_block = _dlt_block_log.read_block_by_num(_dpo.last_irreversible_block_num);
                                            if (!irreversible_block.valid()) {
                                                auto fork_block = _fork_db.fetch_block_on_main_branch_by_number(_dpo.last_irreversible_block_num);
                                                if (fork_block) {
                                                    irreversible_block = fork_block->data;
                                                }
                                            }
                                            if (irreversible_block.valid()) {
                                                _dpo.last_irreversible_block_id = irreversible_block->id();
                                                _dpo.last_irreversible_block_ref_num = _dpo.last_irreversible_block_num & 0xFFFF;
                                                _dpo.last_irreversible_block_ref_prefix= _dpo.last_irreversible_block_id._hash[1];
                                            }
                                        }
                                    });
                                }

                                // fork_db may be ahead of applied state after linking a deferred batch.
                                // Its pruning window is measured from ITS head, so retain through
                                // our LIB rather than pruning still-needed ancestors during catchup.
                                _fork_db.set_max_size(
                                    std::max(dpo.head_block_number,
                                             _fork_db.head() ? _fork_db.head()->num : uint32_t(0)) -
                                    dpo.last_irreversible_block_num + 1);
                                remove_validated=true;
                            }
                        }
                        if(remove_validated){
                            remove(current);
                        }
                    }
                }
            } FC_CAPTURE_AND_RETHROW()
        }

        //p2p plugin check validator signature on handle_message
        //and apply block post validation for block id by validator account
        //if count of validation is more than 2/3 of validators, then update last irreversible block num
        void database::apply_block_post_validation(block_id_type block_id, const account_name_type &validator_account){
            try {
                // Don't advance LIB via post-validation during emergency mode
                const dynamic_global_property_object &emergency_dpo = get_dynamic_global_properties();
                if (has_hardfork(CHAIN_HARDFORK_12) && emergency_dpo.emergency_consensus_active) {
                    return;
                }

                // Reject post-validations from validators not in the current schedule.
                // Only scheduled validators can contribute to LIB advancement; accepting
                // validations from non-scheduled validators is pointless and could be
                // exploited for spam.
                const validator_schedule_object &wso = get_validator_schedule_object();
                bool is_scheduled = false;
                for (int i = 0; i < wso.num_scheduled_validators; i += CHAIN_BLOCK_VALIDATOR_REPEAT) {
                    if (wso.current_shuffled_validators[i] == validator_account) {
                        is_scheduled = true;
                        break;
                    }
                }
                if (!is_scheduled) {
                    return;
                }

                const auto& validation_list = get_index<validator_confirmation_index>().indices().get<by_id>();
                if(!validation_list.empty()){
                    auto itr = validation_list.begin();
                    bool find = false;
                    uint32_t find_block_num = 0;
                    auto find_obj = *itr;
                    size_t count = 0;
                    while(itr != validation_list.end())
                    {
                        const auto& current = *itr;
                        if(current.block_id == block_id){
                            find_block_num = current.block_num;
                            modify(current, [&](validator_confirmation_object &o) {
                                //remove validator from shuffled validators
                                for (size_t j = 0; j< CHAIN_MAX_VALIDATORS; j++) {
                                    if(o.current_shuffled_validators[j] == validator_account){
                                        o.current_shuffled_validators_validations[j] = true;
                                        //need update
                                        find = true;
                                        find_obj=*itr;
                                    }
                                }
                                count = o.count_confirmations();
                            });
                            break;
                        }
                        ++itr;
                    }
                    if(find){
                        const dynamic_global_property_object &dpo = get_dynamic_global_properties();
                        if((1 + dpo.last_irreversible_block_num) == find_block_num){
                            const validator_schedule_object &wso = get_validator_schedule_object();
                            if(count >= (size_t(wso.num_scheduled_validators) * CHAIN_IRREVERSIBLE_THRESHOLD / CHAIN_100_PERCENT)){
                                modify(dpo, [&](dynamic_global_property_object &_dpo) {
                                    _dpo.last_irreversible_block_num = find_block_num;
                                    _dpo.last_irreversible_block_id = block_id_type();
                                    _dpo.last_irreversible_block_ref_num = 0;
                                    _dpo.last_irreversible_block_ref_prefix = 0;
                                });

                                commit(dpo.last_irreversible_block_num);

                                if (!_dlt_mode) {
                                    // output to block log based on new last irreverisible block num
                                    const auto &tmp_head = _block_log.head();
                                    uint64_t log_head_num = 0;

                                    if (tmp_head) {
                                        log_head_num = tmp_head->block_num();
                                    }

                                    if (log_head_num < dpo.last_irreversible_block_num) {
                                        while (log_head_num < dpo.last_irreversible_block_num) {
                                            std::shared_ptr<fork_item> block = _fork_db.fetch_block_on_main_branch_by_number(
                                                    log_head_num + 1);
                                            FC_ASSERT(block, "Current fork in the fork database does not contain the last_irreversible_block");
                                            _block_log.append(block->data);
                                            log_head_num++;
                                        }

                                        _block_log.flush();
                                    }
                                } else if (_dlt_block_log_max_blocks > 0) {
                                    const auto &dlt_head = _dlt_block_log.head();
                                    uint64_t dlt_head_num = 0;

                                    if (dlt_head) {
                                        dlt_head_num = dlt_head->block_num();
                                    }

                                    // If dlt_block_log is empty (fresh from snapshot), skip past
                                    // already-irreversible blocks -- the snapshot is trusted.
                                    // Use LIB-1 so the current newly-irreversible block IS written.
                                    if (dlt_head_num == 0 && dpo.last_irreversible_block_num > 0) {
                                        dlt_head_num = dpo.last_irreversible_block_num - 1;
                                    }

                                    if (dlt_head_num < dpo.last_irreversible_block_num) {
                                        bool wrote_any = false;
                                        while (dlt_head_num < dpo.last_irreversible_block_num) {
                                            std::shared_ptr<fork_item> block = _fork_db.fetch_block_on_main_branch_by_number(
                                                    dlt_head_num + 1);
                                            if (!block) {
                                                // Block not in fork database — after DLT restart there
                                                // can be a gap between dlt_block_log end and fork_db start.
                                                // Find the earliest block fork_db has and reset dlt_block_log
                                                // to start from there so future blocks are saved.
                                                uint32_t fork_start = 0;
                                                for (uint32_t n = dlt_head_num + 2; n <= dpo.last_irreversible_block_num; ++n) {
                                                    if (_fork_db.fetch_block_on_main_branch_by_number(n)) {
                                                        fork_start = n;
                                                        break;
                                                    }
                                                }
                                                if (fork_start > 0) {
                                                    ilog("DLT block log: gap detected between dlt_end=${dlt_end} and "
                                                         "fork_db_start=${fork_start} (LIB=${lib}). "
                                                         "Resetting dlt_block_log to start from fork_db.",
                                                         ("dlt_end", dlt_head_num)
                                                         ("fork_start", fork_start)
                                                         ("lib", dpo.last_irreversible_block_num));
                                                    _dlt_block_log.reset();
                                                    // Write all available blocks from fork_start to LIB
                                                    for (uint32_t n = fork_start; n <= dpo.last_irreversible_block_num; ++n) {
                                                        auto fb = _fork_db.fetch_block_on_main_branch_by_number(n);
                                                        if (fb) {
                                                            _dlt_block_log.append(fb->data);
                                                            wrote_any = true;
                                                        } else {
                                                            break; // end of contiguous range
                                                        }
                                                    }
                                                    // Signal snapshot plugin to create a fresh snapshot
                                                    try { dlt_block_log_was_reset(); } catch (...) {}
                                                }
                                                break;
                                            }
                                            _dlt_block_log.append(block->data);
                                            dlt_head_num++;
                                            wrote_any = true;
                                        }

                                        if (wrote_any) {
                                            _dlt_block_log.flush();
                                        }
                                    }

                                    // Deferred: the rewrite runs once the chainbase write lock is released.
                                    schedule_dlt_block_log_truncation();
                                }

                                //modify dpo after block log commit
                                if (find_block_num == dpo.last_irreversible_block_num) {
                                    modify(dpo, [&](dynamic_global_property_object &_dpo) {
                                        if (!_dlt_mode) {
                                            auto irreversible_block = _block_log.read_block_by_num(_dpo.last_irreversible_block_num);
                                            if (!irreversible_block.valid()) {
                                                auto fork_block = _fork_db.fetch_block_on_main_branch_by_number(_dpo.last_irreversible_block_num);
                                                if (fork_block) {
                                                    irreversible_block = fork_block->data;
                                                }
                                            }
                                            if (irreversible_block.valid()) {
                                                _dpo.last_irreversible_block_id = irreversible_block->id();
                                                _dpo.last_irreversible_block_ref_num = _dpo.last_irreversible_block_num & 0xFFFF;
                                                _dpo.last_irreversible_block_ref_prefix= _dpo.last_irreversible_block_id._hash[1];
                                            }
                                        } else if (_dlt_block_log_max_blocks > 0) {
                                            auto irreversible_block = _dlt_block_log.read_block_by_num(_dpo.last_irreversible_block_num);
                                            if (!irreversible_block.valid()) {
                                                auto fork_block = _fork_db.fetch_block_on_main_branch_by_number(_dpo.last_irreversible_block_num);
                                                if (fork_block) {
                                                    irreversible_block = fork_block->data;
                                                }
                                            }
                                            if (irreversible_block.valid()) {
                                                _dpo.last_irreversible_block_id = irreversible_block->id();
                                                _dpo.last_irreversible_block_ref_num = _dpo.last_irreversible_block_num & 0xFFFF;
                                                _dpo.last_irreversible_block_ref_prefix= _dpo.last_irreversible_block_id._hash[1];
                                            }
                                        }
                                    });
                                }

                                // fork_db may be ahead of applied state after linking a deferred batch.
                                // Its pruning window is measured from ITS head, so retain through
                                // our LIB rather than pruning still-needed ancestors during catchup.
                                _fork_db.set_max_size(
                                    std::max(dpo.head_block_number,
                                             _fork_db.head() ? _fork_db.head()->num : uint32_t(0)) -
                                    dpo.last_irreversible_block_num + 1);
                            }
                        }
                    }
                }
            } FC_CAPTURE_AND_RETHROW()
        }

        //get block post validation objects for validator
        //return array of validator_confirmation_object event if it is empty
        std::array<validator_confirmation_object, CHAIN_MAX_BLOCK_POST_VALIDATION_COUNT> database::get_validator_confirmations(const account_name_type &validator_account){
            std::array<validator_confirmation_object, CHAIN_MAX_BLOCK_POST_VALIDATION_COUNT> result;
            const auto& validation_list = get_index<validator_confirmation_index>().indices().get<by_id>();
            auto itr = validation_list.begin();
            size_t i = 0;
            while(itr != validation_list.end() && i < CHAIN_MAX_BLOCK_POST_VALIDATION_COUNT)
            {
                const auto& current = *itr;
                ++itr;
                //if validator is in the list add it to result
                //only count the first match per validation object (committee can occupy multiple slots)
                bool matched = false;
                for (size_t j = 0; j < CHAIN_MAX_VALIDATORS && !matched; j++) {
                    if(current.current_shuffled_validators[j] == validator_account){
                        if(current.current_shuffled_validators_validations[j] == false){//need validate
                            result[i] = validator_confirmation_object(current);
                            ++i;
                            matched = true;
                        }
                    }
                }
            }
            //fill result with empty objects to return array with fixed size
            for(; i < CHAIN_MAX_BLOCK_POST_VALIDATION_COUNT; i++){
                result[i] = validator_confirmation_object();
            }
            return result;
        }

        //create block post validation object with current shuffled validators
        //remove old block post validation objects
        //remove old blocks from post validation list if it is full (CHAIN_MAX_BLOCK_POST_VALIDATION_COUNT)
        uint32_t database::block_qc_quorum(uint32_t num_scheduled) {
            // The expression lives in emergency_exit.hpp so that the exit-from-emergency
            // threshold can be stated as the very same function (and unit-tested without a
            // database). Moving it does not change a single result.
            return emergency_quorum_for(num_scheduled);
        }

        bool database::verify_block_vote(uint32_t block_num, const block_id_type &block_id, uint32_t round,
                                         const account_name_type &validator, const signature_type &signature) const {
            const auto &wso = get_validator_schedule_object();
            bool scheduled = false;
            for (int i = 0; i < wso.num_scheduled_validators; i += CHAIN_BLOCK_VALIDATOR_REPEAT) {
                if (wso.current_shuffled_validators[i] == validator) { scheduled = true; break; }
            }
            if (!scheduled) return false;

            const auto *v = find_validator(validator);
            if (!v || v->signing_key == public_key_type()) return false;

            const auto digest = protocol::block_vote_digest(get_chain_id(), block_num, block_id, round);
            try {
                return public_key_type(fc::ecc::public_key(signature, digest)) == v->signing_key;
            } catch (const fc::exception &) {
                return false;                                                 // unrecoverable signature
            }
        }

        const validator_object *database::scheduled_timeout_voter(const account_name_type &validator) const {
            const auto &wso = get_validator_schedule_object();
            bool scheduled = false;
            for (int i = 0; i < wso.num_scheduled_validators; i += CHAIN_BLOCK_VALIDATOR_REPEAT) {
                if (wso.current_shuffled_validators[i] == validator) { scheduled = true; break; }
            }
            if (!scheduled) return nullptr;
            const auto *v = find_validator(validator);
            if (!v || v->signing_key == public_key_type()) return nullptr;
            return v;
        }

        bool database::verify_timeout_vote(uint32_t round, uint32_t high_qc_round,
                                           const account_name_type &validator, const signature_type &signature) const {
            // A QC seen while timing out round r is from an earlier round.
            if (high_qc_round >= round) return false;
            const auto *v = scheduled_timeout_voter(validator);
            if (!v) return false;

            const auto digest = protocol::block_timeout_digest(get_chain_id(), round, high_qc_round);
            try {
                return public_key_type(fc::ecc::public_key(signature, digest)) == v->signing_key;
            } catch (const fc::exception &) {
                return false;                                                 // unrecoverable signature
            }
        }

        bool database::verify_timeout_vote_v2(uint32_t round, uint32_t high_qc_round,
                                              const block_id_type &high_qc_block_id,
                                              const account_name_type &validator, const signature_type &signature) const {
            // A QC seen while timing out round r is from an earlier round.
            if (high_qc_round >= round) return false;
            // "I hold no QC" is round 0 AND the zero id, together or not at all. A vote that
            // names a round must name the block certified at that round: without the id the
            // claim is unverifiable and two blocks of one round look alike again, which is
            // exactly what HF18 closes.
            if ((high_qc_round == 0) != (high_qc_block_id == block_id_type())) return false;
            const auto *v = scheduled_timeout_voter(validator);
            if (!v) return false;

            const auto digest = protocol::block_timeout_digest_v2(get_chain_id(), round, high_qc_round,
                                                                  high_qc_block_id);
            try {
                return public_key_type(fc::ecc::public_key(signature, digest)) == v->signing_key;
            } catch (const fc::exception &) {
                return false;                                                 // unrecoverable signature
            }
        }

        bool database::push_timeout_vote(uint32_t round, uint32_t high_qc_round,
                                         const account_name_type &validator, const signature_type &signature) {
            // From HF18 on, every vote inside a certificate is signed over the v2 digest, so a
            // v1 vote can never join one. Do not keep it: the pool is cleared at the fork and
            // stays single-kind. Pre-fork this is the only kind that exists.
            if (has_hardfork(CHAIN_HARDFORK_18)) return false;
            return push_timeout_vote_impl(round, high_qc_round, block_id_type(), validator, signature, false);
        }

        bool database::push_timeout_vote_v2(uint32_t round, uint32_t high_qc_round,
                                            const block_id_type &high_qc_block_id,
                                            const account_name_type &validator, const signature_type &signature) {
            if (!has_hardfork(CHAIN_HARDFORK_18)) return false;
            return push_timeout_vote_impl(round, high_qc_round, high_qc_block_id, validator, signature, true);
        }

        bool database::push_timeout_vote_impl(uint32_t round, uint32_t high_qc_round,
                                              const block_id_type &high_qc_block_id,
                                              const account_name_type &validator, const signature_type &signature,
                                              bool v2) {
            // Same window as block votes: bounded memory for valid-but-absurd rounds.
            static constexpr uint32_t MAX_VOTE_AHEAD_ROUNDS = 64;
            const uint32_t MAX_VOTE_ROUND_BEHIND = 3600 / block_interval(); // preserve the one-hour evidence window
            const uint32_t head_round = round_of(head_block_time());
            if (uint64_t(round) + MAX_VOTE_ROUND_BEHIND < head_round) return false;
            // Bound "ahead" by the wall-clock round, not head's: timeout votes exist
            // precisely while head is stuck. Measured from head, every vote is refused
            // ~64 s into a stall, no TC can form any more and the chain never recovers,
            // even after the network heals (21-validator stand, netem 300 ms, 22.10).
            // The vote pool is off-chain state, so a local clock bound is fine here.
            const uint32_t now_round = std::max(head_round,
                    round_of(fc::time_point_sec(fc::time_point::now())));
            if (round > now_round + MAX_VOTE_AHEAD_ROUNDS) return false;

            if (v2 ? !verify_timeout_vote_v2(round, high_qc_round, high_qc_block_id, validator, signature)
                   : !verify_timeout_vote(round, high_qc_round, validator, signature)) return false;

            const auto &wso = get_validator_schedule_object();
            const uint32_t quorum = block_qc_quorum(uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT);

            std::lock_guard<std::mutex> guard(_block_votes_mutex);

            const uint32_t floor_round = head_round > MAX_VOTE_ROUND_BEHIND ? head_round - MAX_VOTE_ROUND_BEHIND : 0;
            for (auto it = _timeout_votes.begin(); it != _timeout_votes.end() && it->first < floor_round; )
                it = _timeout_votes.erase(it);
            for (auto it = _timeout_certs.begin(); it != _timeout_certs.end() && it->first < floor_round; )
                it = _timeout_certs.erase(it);
            for (auto it = _timeout_certs_v2.begin(); it != _timeout_certs_v2.end() && it->first < floor_round; )
                it = _timeout_certs_v2.erase(it);

            // One timeout vote per (validator, round); a repeat (even with another
            // high_qc_round) is ignored, the first one stands.
            auto &votes = _timeout_votes[round];
            if (votes.count(validator)) return false;
            timeout_vote_entry tv;
            tv.high_qc_round = high_qc_round;
            tv.high_qc_block_id = high_qc_block_id;
            tv.signature = signature;
            votes.emplace(validator, tv);

            // A timeout vote is the only evidence that a peer holds a QC this node cannot
            // see (its own signature covers the claim, nobody else can prove it). While the
            // head is stale, name a claim above our highest QC round once per validator and
            // claimed round: on 01.11.2026 nine validators timed out on the head's QC round
            // and four on the round after it, and no node printed that split anywhere.
            if (high_qc_round > 0 && now_round > head_round + 3) {
                uint32_t ours = 0;
                for (const auto &q : _block_qcs) ours = std::max(ours, q.second.round);
                if (high_qc_round > ours) {
                    if (_timeout_qc_claims.size() > 1024) _timeout_qc_claims.clear();
                    if (_timeout_qc_claims.emplace(validator, high_qc_round).second)
                        wlog("Timeout: ${w} gives up on round ${r} claiming QC round ${q}${b}; we hold no QC above round ${o}",
                             ("w", validator)("r", round)("q", high_qc_round)
                             ("b", v2 ? " on block " + std::string(high_qc_block_id) : std::string())
                             ("o", ours));
                }
            }

            // Cache the accepted vote so a restart does not reset the round to zero. During a
            // replay the vote is already on disk -- appending it again would grow the file on
            // every start. Only a vote that passed every check above reaches this line.
            if (_timeout_vote_journal && !_timeout_vote_journal_replaying) {
                timeout_vote_journal::signature_type raw_signature;
                std::memcpy(raw_signature.data(), signature.data, raw_signature.size());
                _timeout_vote_journal->append(round, high_qc_round, validator, raw_signature,
                                              v2 ? std::string(high_qc_block_id) : std::string());
            }

            // TC assembly (emergency, 01.11.2026). A TC is usable only if EVERY vote in it is
            // compatible with the parent QC the producer attaches (validate_block_qc); one
            // vote above that poisons the whole certificate. The old code froze the TC at the
            // first quorum, so 12 honest votes plus 3 from nodes that held a QC of the head
            // made that head unskippable forever -- and mainnet stood on it for 5 h 20 min.
            // Assemble from the quorum-compatible subset instead: order the votes by the round
            // they claim and cut where a quorum fits below the cut. A later vote that lowers
            // the cut replaces the certificate, so a poisoned TC heals as soon as honest votes
            // arrive.
            if (votes.size() >= quorum) {
                if (!v2) {
                    std::vector<std::pair<uint32_t, account_name_type>> by_round;
                    by_round.reserve(votes.size());
                    for (const auto &v : votes) by_round.emplace_back(v.second.high_qc_round, v.first);
                    std::sort(by_round.begin(), by_round.end());
                    const uint32_t cut = by_round[quorum - 1].first;   // smallest round a quorum fits under
                    auto held = _timeout_certs.find(round);
                    // Lower claimed round = usable against a lower parent QC = strictly more
                    // useful, so replace the certificate whenever the cut improves.
                    bool better = held == _timeout_certs.end();
                    if (!better) {
                        for (const auto &tv : held->second.votes)
                            if (tv.second.high_qc_round > cut) { better = true; break; }
                    }
                    if (better) {
                        protocol::block_timeout_certificate tc;
                        tc.round = round;
                        for (const auto &v : by_round) {
                            if (v.first > cut) continue;
                            const auto &entry = votes.at(v.second);
                            protocol::block_timeout_vote vote;
                            vote.high_qc_round = entry.high_qc_round;
                            vote.signature = entry.signature;
                            tc.votes.emplace(v.second, vote);
                        }
                        ilog("TC formed for round ${r}: ${k}/${q} timeout votes, highest claimed QC round ${m}",
                             ("r", round)("k", tc.votes.size())("q", quorum)("m", cut));
                        _timeout_certs[round] = std::move(tc);
                        // A node that crashes right after producing the block carrying this
                        // certificate must find the votes behind it on the next start.
                        if (_timeout_vote_journal) _timeout_vote_journal->flush();
                    }
                } else {
                    // HF18. The cut works on (round, block): a vote below the cut is
                    // compatible with any parent QC (a voter that is behind has seen nothing
                    // at the parent's round), but a vote AT the cut round is compatible only
                    // with the block it names. So at each candidate cut take the largest
                    // single-block group; a quorum that is split across two block ids at the
                    // same round is not a quorum for either block and must not be mixed.
                    std::map<uint32_t, std::map<block_id_type, uint32_t>> at_round;
                    for (const auto &v : votes) ++at_round[v.second.high_qc_round][v.second.high_qc_block_id];
                    uint32_t below = 0, cut = 0;
                    block_id_type cut_block;
                    bool formed = false;
                    for (const auto &r : at_round) {
                        uint32_t best = 0;
                        const block_id_type *best_id = nullptr;
                        for (const auto &b : r.second)
                            if (b.second > best) { best = b.second; best_id = &b.first; }
                        if (below + best >= quorum) { cut = r.first; cut_block = *best_id; formed = true; break; }
                        for (const auto &b : r.second) below += b.second;
                    }
                    auto held = _timeout_certs_v2.find(round);
                    bool better = held == _timeout_certs_v2.end();
                    if (!better) {
                        uint32_t held_cut = 0;
                        for (const auto &tv : held->second.votes)
                            held_cut = std::max(held_cut, tv.second.high_qc_round);
                        better = held_cut > cut;
                    }
                    if (formed && better) {
                        protocol::block_timeout_certificate_v2 tc;
                        tc.round = round;
                        for (const auto &v : votes) {
                            const bool compatible = v.second.high_qc_round < cut ||
                                    (v.second.high_qc_round == cut && v.second.high_qc_block_id == cut_block);
                            if (!compatible) continue;
                            protocol::block_timeout_vote_v2 vote;
                            vote.high_qc_round = v.second.high_qc_round;
                            vote.high_qc_block_id = v.second.high_qc_block_id;
                            vote.signature = v.second.signature;
                            tc.votes.emplace(v.first, vote);
                        }
                        ilog("TC formed for round ${r}: ${k}/${q} timeout votes, highest claimed QC round ${m} on block ${b}",
                             ("r", round)("k", tc.votes.size())("q", quorum)("m", cut)("b", cut_block));
                        _timeout_certs_v2[round] = std::move(tc);
                    }
                    // On-demand assembly can reach quorum even when the single cached cut
                    // cannot, or when later votes make another parent usable. Persist those
                    // votes as well so a restart can reconstruct that certificate.
                    if (_timeout_vote_journal) _timeout_vote_journal->flush();
                }
            }
            return true;
        }

        void database::open_timeout_vote_journal(const fc::path &data_dir, bool replay_votes) {
            // The cache has TWO owners on a live node: this function (open(), open_from_snapshot()
            // during a stalled-sync hot reload, resume_*()) and the P2P thread, which appends to it
            // from push_timeout_vote_impl() while holding _block_votes_mutex. Destroying and
            // replacing the pointer WITHOUT that mutex let the writer append into a journal whose
            // destructor was already flushing and fclose()ing the same FILE: a use-after-free of
            // the object and of its stdio handle. Measured on the 21-validator stand, 20.11.2026:
            // SIGSEGV inside fclose() from ~timeout_vote_journal, with a FILE pointer that was
            // already a reused stack address (see knowledge/testnet-node-segfault-20nov.md).
            //
            // Lock scope is deliberately narrow. It may NOT cover journal->open()/replay(): the
            // replay callback re-enters push_timeout_vote(), which takes this same non-recursive
            // mutex -- holding it across the replay would deadlock the node on every start.
            {
                std::lock_guard<std::mutex> guard(_block_votes_mutex);
                _timeout_vote_journal.reset();
            }
            const std::string path = (data_dir / "timeout-votes.log").string();
            std::unique_ptr<timeout_vote_journal> journal(new timeout_vote_journal(path));
            // Every path below publishes the new journal through this lambda, never by direct
            // assignment: the same first-use-after-destruction window applies to the swap.
            auto install = [this](std::unique_ptr<timeout_vote_journal> j) {
                std::lock_guard<std::mutex> guard(_block_votes_mutex);
                _timeout_vote_journal = std::move(j);
            };
            std::string error;
            if (!journal->open(error)) {
                // Not fatal: without the cache the node behaves exactly like before this feature.
                elog("Timeout vote journal disabled: cannot open ${p}: ${e}", ("p", path)("e", error));
                return;
            }

            if (!replay_votes) {
                // A snapshot import wipes the state and rebuilds it -- but from the SAME chain:
                // the production image ships `plugin = snapshot`, `snapshot-every-n-blocks = 2400`
                // and auto-recovery takes the latest snapshot first, so THIS is the door a
                // production node goes through on a restart under a stall (the stand had no
                // snapshots, hence the reindex door). Nothing in the file is trusted by itself:
                // the vote digest binds the chain id, and the replay re-checks schedule
                // membership, the signing key, the signature and the one-hour window, so votes of
                // another chain are refused. Keep the file and let do_snapshot_load() replay it
                // once the snapshot (and the dlt replay on top of it) has a head.
                ilog("Timeout vote journal: snapshot import, keeping ${p} for restore after the load", ("p", path));
                _timeout_vote_journal_restore_pending = true;
                install(std::move(journal));
                return;
            }

            // A chain without a single block cannot have accepted a timeout vote: anything in the
            // file belongs to an instance that used to live in this data dir (genesis rebuild,
            // wiped blockchain/ but kept data dir). Replaying it would seed the pool of a fresh
            // chain with votes its validators never cast here.
            //
            // A REINDEX is the exception. The block log is intact and the reopened state is only
            // being rebuilt from it, so this is the SAME chain: the cached votes describe rounds
            // inside the same one-hour window and can be judged normally once the replay has a
            // head. Discarding them here is what made a mid-stall restart lose its cache --
            // measured 08.11.2026 on the 21-validator stand: "Shared memory corrupted (open
            // failed)" -> replay -> "chain is at genesis, discarding", 435 cached votes gone.
            // Keep the file open (no truncate, no replay yet) and let reindex() restore it.
            if (head_block_num() == 0) {
                if (_block_log.head() && _block_log.head()->block_num() > 0) {
                    ilog("Timeout vote journal: reindex pending (block log head ${h}), keeping ${p} "
                         "for restore after the replay", ("h", _block_log.head()->block_num())("p", path));
                    _timeout_vote_journal_restore_pending = true;
                    install(std::move(journal));
                    return;
                }
                if (!journal->truncate(error))
                    elog("Timeout vote journal: cannot reset ${p}: ${e}", ("p", path)("e", error));
                else
                    ilog("Timeout vote journal: chain is at genesis, discarding ${p}", ("p", path));
                _timeout_vote_journal_restore_pending = false;
                install(std::move(journal));
                return;
            }

            // Same window push_timeout_vote() enforces, applied before the signature check so
            // ageing-out a stale file costs no ECDSA work.
            const uint32_t MAX_VOTE_ROUND_BEHIND = 3600 / block_interval();
            const uint32_t head_round = round_of(head_block_time());
            const uint32_t min_round = head_round > MAX_VOTE_ROUND_BEHIND ? head_round - MAX_VOTE_ROUND_BEHIND : 0;

            timeout_vote_journal::replay_result result;
            bool replay_failed = false;
            // Same mutex as the flag's readers: push_timeout_vote_impl() tests it while appending,
            // so a plain bool written here was a data race of its own (and the value decides
            // whether a vote is written to disk). Only the flag moves under the lock -- the replay
            // below must run without it, see the note at the top of this function.
            {
                std::lock_guard<std::mutex> guard(_block_votes_mutex);
                _timeout_vote_journal_replaying = true;
            }
            try {
                result = journal->replay(
                        [this](uint32_t round, uint32_t high_qc_round, const std::string &validator,
                               const timeout_vote_journal::signature_type &raw_signature,
                               const std::string &high_qc_block_id_hex) {
                            // Re-check every line exactly as a live vote: schedule membership, a
                            // non-empty signing key, the signature and both window edges. Nothing
                            // from the file is trusted by itself.
                            signature_type signature;
                            std::memcpy(signature.data, raw_signature.data(), raw_signature.size());
                            // A four-field line is a pre-HF18 vote and has no block id; a
                            // five-field one names its block. Each path refuses the other fork
                            // state, so the pool stays single-kind across a restart too.
                            if (high_qc_block_id_hex.empty())
                                return push_timeout_vote(round, high_qc_round, account_name_type(validator), signature);
                            return push_timeout_vote_v2(round, high_qc_round, block_id_type(high_qc_block_id_hex),
                                                        account_name_type(validator), signature);
                        },
                        min_round, error);
            } catch (const fc::exception &e) {
                error = e.to_string();
                replay_failed = true;
            } catch (const std::exception &e) {
                error = e.what();
                replay_failed = true;
            } catch (...) {
                error = "unknown exception";
                replay_failed = true;
            }
            {
                std::lock_guard<std::mutex> guard(_block_votes_mutex);
                _timeout_vote_journal_replaying = false;
            }

            if (!error.empty())
                wlog("Timeout vote journal: ${e}", ("e", error));
            if (replay_failed) {
                // The file may be half-rewritten. Do not share it with this run: a cache that
                // cannot be read must never become a startup blocker (or a silent data sink).
                elog("Timeout vote journal disabled after a failed replay: ${p}", ("p", path));
                return;
            }
            // The two halves of "stale or invalid" mean opposite things: aged votes are the
            // normal compaction of a file that keeps hours of history, while a refusal (key or
            // window mismatch) and a line cut short by a crash mid-write are both defects.
            // One total hid that split until 09.11.2026.
            if (result.lines > 0)
                ilog("Timeout vote journal: restored ${a} of ${l} cached votes from ${p} "
                     "(${d} stale or invalid: ${g} older than the round window, "
                     "${r} rejected or unparsable)",
                     ("a", result.accepted)("l", result.lines)("p", path)("d", result.dropped)
                     ("g", result.aged)("r", result.dropped - result.aged));

            install(std::move(journal));
        }

        void database::resume_timeout_vote_journal(const fc::path &data_dir) {
            // Called once a state rebuild has a head: block-log reindex (open() kept the cache
            // because head was 0 while the block log was intact) or snapshot import
            // (open_from_snapshot() keeps it for the same reason). Nothing to do on a normal
            // start -- the journal was already replayed at the end of open().
            if (!_timeout_vote_journal_restore_pending) return;
            _timeout_vote_journal_restore_pending = false;
            open_timeout_vote_journal(data_dir, /*replay_votes=*/true);
        }

        void database::apply_equivocation_proofs(const signed_block &b, uint32_t skip) {
            std::vector<const protocol::block_equivocation_proof *> proofs;
            for (const auto &e : b.extensions)
                if (e.which() == 5) proofs.push_back(&e.get<protocol::block_equivocation_proof>());
            if (proofs.empty()) return;
            FC_ASSERT(has_hardfork(CHAIN_HARDFORK_16), "Double-vote proof in block #${n} before HF16", ("n", b.block_num()));
            FC_ASSERT(proofs.size() <= 5, "Block #${n} carries ${k} double-vote proofs, at most 5",
                      ("n", b.block_num())("k", proofs.size()));

            const uint32_t own_round = round_of(b.timestamp);
            std::set<account_name_type> seen;
            const auto &props = get_validator_schedule_object().median_props;
            for (const auto *p : proofs) {
                FC_ASSERT(seen.insert(p->validator).second, "Two double-vote proofs for ${v} in one block", ("v", p->validator));
                FC_ASSERT(p->first.block_id != p->second.block_id, "Double-vote proof for ${v}: same block twice", ("v", p->validator));
                FC_ASSERT(p->round < own_round && uint64_t(p->round) + 3600 / block_interval() >= own_round,
                          "Double-vote proof for ${v}: round ${r} outside the window", ("v", p->validator)("r", p->round));
                const auto &w = get_validator(p->validator);
                FC_ASSERT(p->round > w.last_equivocation_round,
                          "Double vote of ${v} in round ${r} is already punished", ("v", p->validator)("r", p->round));
                if (!(skip & skip_validator_signature)) {
                    FC_ASSERT(verify_block_vote(p->first.block_num, p->first.block_id, p->round, p->validator, p->first.signature) &&
                              verify_block_vote(p->second.block_num, p->second.block_id, p->round, p->validator, p->second.signature),
                              "Double-vote proof for ${v} does not verify", ("v", p->validator));
                }

                // Same punishment as a missed block (owner 20.10): penalty for the
                // configured duration and one more total_missed.
                modify(w, [&](validator_object &v) {
                    v.last_equivocation_round = p->round;
                    v.total_missed++;
                    v.penalty_percent += props.validator_miss_penalty_percent;
                    v.counted_votes = (fc::uint128_t(v.votes) - (fc::uint128_t(v.votes) *
                            std::min(v.penalty_percent, uint32_t(CHAIN_100_PERCENT)) / CHAIN_100_PERCENT)).to_uint64();
                });
                create<validator_penalty_expire_object>([&](validator_penalty_expire_object &wpe) {
                    wpe.validator = p->validator;
                    wpe.penalty_percent = props.validator_miss_penalty_percent;
                    wpe.expires = b.timestamp + fc::seconds(props.validator_miss_penalty_duration);
                });
                push_virtual_operation(protocol::validator_equivocation_operation(
                        p->validator, p->round, p->first.block_id, p->second.block_id));
                wlog("Validator ${v} punished for a double vote in round ${r} (block #${n})",
                     ("v", p->validator)("r", p->round)("n", b.block_num()));
            }
        }

        void database::remember_block_qc(const protocol::block_qc_certificate &cert) {
            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            // Same rule as the tally path: per height keep the QC with the HIGHEST round. A re-proposal after a
            // TC carries a newer-round QC; keeping the first (possibly for an equivocating twin) pinned the height.
            auto held = _block_qcs.find(cert.block_num);
            if (held != _block_qcs.end()) {
                if (held->second.round > cert.round) return;
                if (held->second.round == cert.round) {
                    // Never mix certificates for different blocks in the same round.
                    // Keep signatures from both sources for this block. Block replay
                    // may skip signature checks, so do not overwrite an existing vote.
                    if (held->second.block_id != cert.block_id) return;
                    for (const auto &sv : cert.signatures) {
                        auto &sigs = held->second.signatures;
                        auto existing = std::find_if(sigs.begin(), sigs.end(),
                            [&](const auto &entry) { return entry.first == sv.first; });
                        if (existing == sigs.end()) sigs.emplace_back(sv.first, sv.second);
                    }
                    return;
                }
                _block_qcs.erase(held);
            }
            block_qc qc;
            qc.block_num = cert.block_num;
            qc.block_id = cert.block_id;
            qc.round = cert.round;
            qc.signatures.assign(cert.signatures.begin(), cert.signatures.end());
            _block_qcs.emplace(cert.block_num, std::move(qc));
        }

        void database::prune_block_qc_cache(uint32_t lib) {
            // Same window as the vote path (push_block_vote): a certificate just
            // below LIB may still be the parent QC a new header carries, older ones
            // can never raise LIB again. During a DLT replay no votes arrive, so
            // without this the cache grows by one entry per applied block and
            // highest_qc_on_main_branch() walks it for every block (80 000 blocks:
            // 199 s, versus seconds once the cache is trimmed).
            static constexpr uint32_t KEEP_BELOW_LIB = 64;
            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            for (auto it = _block_qcs.begin();
                 it != _block_qcs.end() && it->first + KEEP_BELOW_LIB <= lib; )
                it = _block_qcs.erase(it);
        }

        bool database::accept_block_qc_certificate(const protocol::block_qc_certificate &cert,
                                                   protocol::block_qc_certificate *verified_out) {
            // No HF16, no parent QCs at all: a peer must not be able to plant one.
            if (!has_hardfork(CHAIN_HARDFORK_16)) return false;
            if (cert.block_num == 0 ||
                protocol::block_header::num_from_id(cert.block_id) != cert.block_num) return false;

            // Only a block on OUR chain: a certificate for a block we do not have proves
            // nothing to us and would be stale the moment fork choice moved. This also
            // stops a peer from feeding us a QC for a competing fork's height.
            const auto block = fetch_block_by_number(cert.block_num);
            if (!block || block->id() != cert.block_id) return false;
            // A QC's round is the slot of the block it certifies (see validate_block_qc);
            // anything else could never be carried in a block header anyway.
            if (cert.round != round_of(block->timestamp)) return false;

            const auto &wso = get_validator_schedule_object();
            const uint32_t scheduled = uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT;
            if (cert.signatures.size() > scheduled) return false;

            // Re-verify every signature against OUR schedule: the sender's word is worth
            // nothing, only the votes are. Invalid votes are dropped, not the certificate,
            // so one stale signature does not cost us the whole QC.
            protocol::block_qc_certificate verified;
            verified.block_num = cert.block_num;
            verified.block_id = cert.block_id;
            verified.round = cert.round;
            for (const auto &sv : cert.signatures) {
                if (verify_block_vote(cert.block_num, cert.block_id, cert.round, sv.first, sv.second))
                    verified.signatures.emplace(sv.first, sv.second);
            }
            if (verified.signatures.size() < block_qc_quorum(scheduled)) return false;

            remember_block_qc(verified);
            if (verified_out) *verified_out = verified;
            ilog("Accepted QC for #${n} round ${r} from a peer: ${k}/${q} votes verified locally",
                 ("n", verified.block_num)("r", verified.round)
                 ("k", verified.signatures.size())("q", block_qc_quorum(scheduled)));
            return true;
        }

        fc::optional<protocol::block_timeout_certificate> database::get_timeout_cert(uint32_t round) const {
            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            auto it = _timeout_certs.find(round);
            if (it == _timeout_certs.end()) return {};
            return it->second;
        }

        fc::optional<protocol::block_timeout_certificate> database::get_timeout_cert_between(
                uint32_t lo_exclusive, uint32_t hi_exclusive, uint32_t max_high_qc_round) const {
            if (lo_exclusive + 1 >= hi_exclusive) return {};
            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            // Newest round first: the freshest timeout proof keeps our block's proven
            // round as close to its own as the window allows, and an older TC is only
            // taken when every newer one carries a vote above our parent QC (such a
            // block would be invalid, not merely stale).
            auto it = _timeout_certs.lower_bound(hi_exclusive);
            while (it != _timeout_certs.begin()) {
                --it;
                if (it->first <= lo_exclusive) break;
                bool usable = true;
                for (const auto &tv : it->second.votes)
                    if (tv.second.high_qc_round > max_high_qc_round) { usable = false; break; }
                if (usable) return it->second;
            }
            return {};
        }

        fc::optional<protocol::block_timeout_certificate_v2> database::get_timeout_cert_v2(uint32_t round) const {
            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            auto it = _timeout_certs_v2.find(round);
            if (it == _timeout_certs_v2.end()) return {};
            return it->second;
        }

        fc::optional<protocol::block_timeout_certificate_v2> database::get_timeout_cert_between_v2(
                uint32_t lo_exclusive, uint32_t hi_exclusive, uint32_t max_high_qc_round,
                const block_id_type &max_high_qc_block_id) const {
            if (lo_exclusive + 1 >= hi_exclusive) return {};
            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            // Build for the requested parent, not the single cached winning block. Several
            // parent IDs can each have a quorum and the first cached one may be a decoy.
            const auto &wso = get_validator_schedule_object();
            const uint32_t quorum = block_qc_quorum(uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT);
            auto it = _timeout_votes.lower_bound(hi_exclusive);
            while (it != _timeout_votes.begin()) {
                --it;
                if (it->first <= lo_exclusive) break;
                protocol::block_timeout_certificate_v2 tc;
                tc.round = it->first;
                for (const auto &tv : it->second) {
                    const auto &entry = tv.second;
                    if (entry.high_qc_round > max_high_qc_round ||
                        (entry.high_qc_round == max_high_qc_round && entry.high_qc_block_id != max_high_qc_block_id)) continue;
                    if (!verify_timeout_vote_v2(it->first, entry.high_qc_round, entry.high_qc_block_id, tv.first, entry.signature)) continue;
                    protocol::block_timeout_vote_v2 vote;
                    vote.high_qc_round = entry.high_qc_round;
                    vote.high_qc_block_id = entry.high_qc_block_id;
                    vote.signature = entry.signature;
                    tc.votes.emplace(tv.first, vote);
                }
                if (tc.votes.size() >= quorum) return tc;
            }
            return {};
        }

        database::timeout_cert_window_diagnosis database::diagnose_timeout_cert_window_v2(
                uint32_t lo_exclusive, uint32_t hi_exclusive, uint32_t max_high_qc_round,
                const block_id_type &max_high_qc_block_id, uint32_t max_verified_rounds) const {
            timeout_cert_window_diagnosis d;
            const auto &wso = get_validator_schedule_object();
            d.quorum = block_qc_quorum(uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT);
            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            if (lo_exclusive + 1 >= hi_exclusive) return d;
            // The round and block-id filters are hash comparisons; only the signature check is
            // expensive. So walk the WHOLE window counting, and verify signatures only in rounds
            // that could be the answer, newest first, at most `max_verified_rounds` of them.
            // Capping the walk itself (the first version did, at 128 rounds) is blind by design:
            // in the 01.11.2026 stall the surviving votes sat 22 714 rounds below the newest,
            // because the head had stood still for six hours.
            bool have_report = false;
            auto it = _timeout_votes.lower_bound(hi_exclusive);
            while (it != _timeout_votes.begin()) {
                --it;
                if (it->first <= lo_exclusive) break;
                ++d.rounds_scanned;
                uint32_t above = 0, other = 0;
                for (const auto &tv : it->second) {
                    const auto &entry = tv.second;
                    if (entry.high_qc_round > max_high_qc_round) ++above;
                    else if (entry.high_qc_round == max_high_qc_round && entry.high_qc_block_id != max_high_qc_block_id) ++other;
                }
                if (it->second.size() <= above + other) continue;  // nothing left to verify here
                if (d.rounds_verified >= max_verified_rounds) { d.sig_budget_spent = true; continue; }
                ++d.rounds_verified;
                uint32_t usable = 0, bad_sig = 0;
                for (const auto &tv : it->second) {
                    const auto &entry = tv.second;
                    if (entry.high_qc_round > max_high_qc_round) continue;
                    if (entry.high_qc_round == max_high_qc_round && entry.high_qc_block_id != max_high_qc_block_id) continue;
                    if (!verify_timeout_vote_v2(it->first, entry.high_qc_round, entry.high_qc_block_id, tv.first, entry.signature)) { ++bad_sig; continue; }
                    ++usable;
                }
                if (usable > 0 || !have_report) {
                    have_report = true;
                    d.best_round = it->first;
                    d.usable = usable;
                    d.above_parent_qc = above;
                    d.other_block = other;
                    d.bad_signature = bad_sig;
                }
                if (usable > 0) break;   // the search would have taken this round
            }
            if (!have_report) {
                // No round held a vote that could count at all: name the newest round anyway so
                // the log says where it looked, with zeroed counters.
                auto newest = _timeout_votes.lower_bound(hi_exclusive);
                if (newest != _timeout_votes.begin()) {
                    --newest;
                    if (newest->first > lo_exclusive) d.best_round = newest->first;
                }
            }
            return d;
        }

        bool database::block_needs_parent_qc(const account_name_type &producer) const {
            if (!has_hardfork(CHAIN_HARDFORK_16)) return false;
            const auto &dgp = get_dynamic_global_properties();
            if (dgp.emergency_consensus_active) return false;      // committee alone cannot form a QC
            if (dgp.head_block_number < 1) return false;
            const auto &parent_producer = dgp.current_validator;    // producer of head
            if (parent_producer == account_name_type()) return false;
            // No exemption for a validator's own series: the Jolteon commit rule
            // needs every block certified, or a series could build past a parent
            // that never gathered a quorum and LIB would stall on it.
            (void)producer;
            // First block after an emergency: committee blocks never get a QC
            // (validators re-enter with fresh keys), so their child is exempt.
            if (parent_producer == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT) return false;
            // Child of the HF16 activation block (the round anchor, the last 3 s slot):
            // nothing below it carries a QC, so if its own QC does not form (votes lost to
            // a network-wide restart, a hiccup at the switch) a TC cannot rescue it either
            // (a TC needs the head's parent certified) and the chain stalls for good.
            // 21-validator stand, 22.10: head #65 waited for a QC over 100+ slots.
            if (dgp.round_anchor_time != fc::time_point_sec() && dgp.time <= dgp.round_anchor_time) return false;
            return true;
        }

        bool database::emergency_entry_allowed() const {
            const uint32_t scheduled = uint32_t(get_validator_schedule_object().num_scheduled_validators
                                                / CHAIN_BLOCK_VALIDATOR_REPEAT);
            const uint32_t required = emergency_exit_threshold_effective(scheduled);
            uint32_t keyed = 0;
            for (const auto &w : get_index<validator_index>().indices()) {
                if (w.owner == CHAIN_EMERGENCY_VALIDATOR_ACCOUNT) continue;
                if (w.signing_key != public_key_type()) ++keyed;
            }
            if (keyed >= required) return true;
            // Said once per height, not once per block: the reason has to be readable, and a
            // stall applies no blocks anyway, but a quiet refusal is how the 18.11 mode locked
            // the chain for six hours without anyone naming the arithmetic.
            const uint32_t head = head_block_num();
            if (head != _emergency_refusal_head) {
                _emergency_refusal_head = head;
                elog("Emergency consensus REFUSED at block #${h}: ${k} validators with a signing key, "
                     "entry needs ${r} (exit threshold for a schedule of ${s}). Entering would blank every "
                     "key and leave the chain unable to certify: staying in normal mode.",
                     ("h", head)("k", keyed)("r", required)("s", scheduled));
            }
            return false;
        }

        bool database::emergency_unstick_block(const fc::time_point_sec &when) const {
            if (!has_hardfork(CHAIN_HARDFORK_16)) return false;
            const auto &dgp = get_dynamic_global_properties();
            if (dgp.emergency_consensus_active) return false;   // the committee path owns that mode
            if (dgp.head_block_number < 1) return false;
            const fc::time_point_sec head_time = head_block_time();
            if (when <= head_time) return false;
            return (when - head_time).to_seconds() >= CHAIN_EMERGENCY_UNSTICK_TIMEOUT_SEC;
        }

        fc::optional<protocol::block_qc_certificate> database::parent_qc_for_next_block(const account_name_type &producer) const {
            fc::optional<protocol::block_qc_certificate> result;
            if (!block_needs_parent_qc(producer)) return result;
            const auto qc = get_block_qc(head_block_num());
            // Every exit below is named. Without a name the node says only "waiting for a QC of
            // head", while its timeout path calls the same height CERTIFIED (that check compares
            // the block id alone, this one re-verifies the signatures): on 01.11.2026 mainnet
            // stood for hours with a 13/13 QC of the head in memory, and the log could not say
            // which of the four exits was taken.
            if (!qc) {
                wlog("Parent QC of head #${n} refused for production: no QC for it in memory",
                     ("n", head_block_num()));
                return result;
            }
            if (qc->block_id != head_block_id()) {
                wlog("Parent QC of head #${n} refused for production: QC is for ${a}, head is ${b}",
                     ("n", head_block_num())("a", qc->block_id)("b", head_block_id()));
                return result;
            }

            protocol::block_qc_certificate cert;
            cert.block_num = qc->block_num;
            cert.block_id = qc->block_id;
            cert.round = qc->round;
            // Re-verify against current state: the schedule or a signing key may
            // have changed since the votes were tallied (round boundary), and the
            // block must carry only signatures the consensus check will accept.
            std::string rejected;
            for (const auto &sv : qc->signatures) {
                if (verify_block_vote(cert.block_num, cert.block_id, cert.round, sv.first, sv.second))
                    cert.signatures.emplace(sv.first, sv.second);
                else {
                    if (!rejected.empty()) rejected += ",";
                    rejected += sv.first;
                }
            }
            const auto &wso = get_validator_schedule_object();
            const uint32_t quorum = block_qc_quorum(uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT);
            if (cert.signatures.size() < quorum) {
                wlog("Parent QC of #${n} ${id} refused for production: ${k}/${q} signatures re-verified, ${all} in QC, round ${r}, rejected: [${f}]",
                     ("n", qc->block_num)("id", qc->block_id)("k", cert.signatures.size())("q", quorum)
                     ("all", qc->signatures.size())("r", qc->round)("f", rejected));
                return result;
            }
            result = std::move(cert);
            return result;
        }

        fc::optional<protocol::block_qc_certificate> database::grandparent_qc_for_next_block(
                const account_name_type &producer, uint32_t own_round) const {
            fc::optional<protocol::block_qc_certificate> result;
            if (!block_needs_parent_qc(producer) || head_block_num() < 2) return result;
            const uint32_t head_round = round_of(head_block_time());
            if (head_round + 1 != own_round) return result;          // rounds must run on, no gap
            const auto head = fetch_block_by_number(head_block_num());
            if (!head) return result;
            const protocol::block_qc_certificate *gp = nullptr;
            for (const auto &e : head->extensions)
                if (e.which() == 3) gp = &e.get<protocol::block_qc_certificate>();
            if (!gp || gp->block_id != head->previous || gp->round + 1 != head_round) return result;

            protocol::block_qc_certificate cert;
            cert.block_num = gp->block_num;
            cert.block_id = gp->block_id;
            cert.round = gp->round;
            for (const auto &sv : gp->signatures) {
                if (verify_block_vote(cert.block_num, cert.block_id, cert.round, sv.first, sv.second))
                    cert.signatures.emplace(sv.first, sv.second);
            }
            const auto &wso = get_validator_schedule_object();
            if (cert.signatures.size() < block_qc_quorum(uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT))
                return result;
            result = std::move(cert);
            return result;
        }

        uint32_t database::block_cert_round(const signed_block &b) {
            // Highest round a block proves: its parent QC, or a TC it carries
            // (a TC for round r outranks any QC below r). Validity is checked
            // when the block is applied.
            uint32_t r = 0;
            for (const auto &e : b.extensions) {
                if (e.which() == 3)        // block_qc_certificate
                    r = std::max(r, e.get<protocol::block_qc_certificate>().round);
                else if (e.which() == 4)   // block_timeout_certificate (pre-HF18)
                    r = std::max(r, e.get<protocol::block_timeout_certificate>().round);
                else if (e.which() == 6)   // block_timeout_certificate_v2
                    r = std::max(r, e.get<protocol::block_timeout_certificate_v2>().round);
            }
            return r;
        }

        // Admission check only: branch-dependent parent/schedule checks still run in apply_block.
        // An unauthenticated peer must not buy a rollback with a made-up certificate round.
        uint32_t database::verified_fork_cert_round(const signed_block &b) const {
            const uint32_t round = block_cert_round(b);
            if (!round) return 0;
            const auto *producer = find_validator(b.validator);
            FC_ASSERT(producer && b.validate_signee(producer->signing_key), "Invalid fork producer signature");
            const auto &wso = get_validator_schedule_object();
            const uint32_t scheduled = uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT;
            bool producer_scheduled = false;
            for (int i = 0; i < wso.num_scheduled_validators; i += CHAIN_BLOCK_VALIDATOR_REPEAT)
                if (wso.current_shuffled_validators[i] == b.validator) producer_scheduled = true;
            FC_ASSERT(producer_scheduled, "Fork producer is not in the current schedule");
            const uint32_t quorum = block_qc_quorum(scheduled);
            unsigned qcs = 0, tcs = 0;
            const protocol::block_qc_certificate* admitted_qc = nullptr;
            const protocol::block_timeout_certificate* admitted_tc = nullptr;
            const protocol::block_timeout_certificate_v2* admitted_tc_v2 = nullptr;
            for (const auto &e : b.extensions) {
                if (e.which() == 3) {
                    FC_ASSERT(++qcs == 1, "Duplicate fork QC");
                    const auto &qc = e.get<protocol::block_qc_certificate>();
                    admitted_qc = &qc;
                    FC_ASSERT(qc.signatures.size() >= quorum && qc.signatures.size() <= scheduled,
                              "Fork QC does not have a scheduled quorum");
                    FC_ASSERT(protocol::block_header::num_from_id(qc.block_id) == qc.block_num &&
                              qc.block_num < b.block_num() && qc.round < round_of(b.timestamp),
                              "Invalid fork QC height/round");
                    // The full validator allows only the parent or the late-QC
                    // grandparent. Parent identity is already available here.
                    const uint32_t distance = b.block_num() - qc.block_num;
                    FC_ASSERT(distance == 1 || distance == 2, "Fork QC is too far behind");
                    FC_ASSERT(distance != 1 || qc.block_id == b.previous,
                              "Fork parent QC certifies a different block");
                    FC_ASSERT(distance != 2 || round_of(b.timestamp) - qc.round == 2,
                              "Fork late QC is not two consecutive rounds behind");
                    for (const auto &v : qc.signatures)
                        FC_ASSERT(verify_block_vote(qc.block_num, qc.block_id, qc.round, v.first, v.second),
                                  "Invalid fork QC vote");
                } else if (e.which() == 4) {
                    FC_ASSERT(++tcs == 1, "Duplicate fork TC");
                    FC_ASSERT(!has_hardfork(CHAIN_HARDFORK_18),
                              "Fork carries the pre-HF18 timeout certificate after HF18");
                    const auto &tc = e.get<protocol::block_timeout_certificate>();
                    admitted_tc = &tc;
                    FC_ASSERT(tc.votes.size() >= quorum && tc.votes.size() <= scheduled &&
                              tc.round < round_of(b.timestamp), "Invalid fork TC quorum/round");
                    for (const auto &v : tc.votes)
                        FC_ASSERT(verify_timeout_vote(tc.round, v.second.high_qc_round, v.first, v.second.signature),
                                  "Invalid fork timeout vote");
                } else if (e.which() == 6) {
                    FC_ASSERT(++tcs == 1, "Duplicate fork TC");
                    FC_ASSERT(has_hardfork(CHAIN_HARDFORK_18),
                              "Fork carries an HF18 timeout certificate before HF18");
                    const auto &tc = e.get<protocol::block_timeout_certificate_v2>();
                    admitted_tc_v2 = &tc;
                    FC_ASSERT(tc.votes.size() >= quorum && tc.votes.size() <= scheduled &&
                              tc.round < round_of(b.timestamp), "Invalid fork TC quorum/round");
                    for (const auto &v : tc.votes)
                        FC_ASSERT(verify_timeout_vote_v2(tc.round, v.second.high_qc_round,
                                                         v.second.high_qc_block_id, v.first, v.second.signature),
                                  "Invalid fork timeout vote");
                }
            }
            FC_ASSERT(!tcs || qcs, "Fork TC without QC");
            FC_ASSERT(!tcs || b.block_num() - admitted_qc->block_num == 1,
                      "Fork late-QC fallback cannot carry a TC");
            // These relationships depend only on the certificates in this
            // signed header, not on the state of the competing branch. Reject
            // an incompatible TC before it can prioritize a fork and trigger
            // rollback; full branch-dependent checks still run on apply.
            if (admitted_tc) {
                FC_ASSERT(admitted_tc->round > admitted_qc->round, "Fork TC is not after its QC");
                for (const auto &v : admitted_tc->votes)
                    FC_ASSERT(v.second.high_qc_round <= admitted_qc->round,
                              "Fork TC vote names a newer QC than the attached QC");
            }
            if (admitted_tc_v2) {
                FC_ASSERT(admitted_tc_v2->round > admitted_qc->round, "Fork TC is not after its QC");
                for (const auto &v : admitted_tc_v2->votes) {
                    FC_ASSERT(v.second.high_qc_round <= admitted_qc->round,
                              "Fork TC vote names a newer QC than the attached QC");
                    FC_ASSERT(v.second.high_qc_round != admitted_qc->round ||
                              v.second.high_qc_block_id == admitted_qc->block_id,
                              "Fork TC vote names a different block at the attached QC round");
                }
            }
            return round;
        }

        void database::validate_block_qc(const signed_block &next_block, uint32_t skip) const {
            const protocol::block_qc_certificate *cert = nullptr;
            const protocol::block_timeout_certificate *tc = nullptr;
            const protocol::block_timeout_certificate_v2 *tc_v2 = nullptr;
            for (const auto &e : next_block.extensions) {
                if (e.which() == 3) {        // block_qc_certificate (index in block_header_extensions)
                    FC_ASSERT(cert == nullptr, "Block #${n} carries two parent QCs", ("n", next_block.block_num()));
                    cert = &e.get<protocol::block_qc_certificate>();
                } else if (e.which() == 4) { // block_timeout_certificate (pre-HF18)
                    FC_ASSERT(tc == nullptr && tc_v2 == nullptr,
                              "Block #${n} carries two TCs", ("n", next_block.block_num()));
                    tc = &e.get<protocol::block_timeout_certificate>();
                } else if (e.which() == 6) { // block_timeout_certificate_v2 (HF18)
                    FC_ASSERT(tc == nullptr && tc_v2 == nullptr,
                              "Block #${n} carries two TCs", ("n", next_block.block_num()));
                    tc_v2 = &e.get<protocol::block_timeout_certificate_v2>();
                }
            }
            const bool hf18 = has_hardfork(CHAIN_HARDFORK_18);
            if (!has_hardfork(CHAIN_HARDFORK_16)) {
                FC_ASSERT(cert == nullptr, "Parent QC in block #${n} before HF16", ("n", next_block.block_num()));
                FC_ASSERT(tc == nullptr, "TC in block #${n} before HF16", ("n", next_block.block_num()));
                FC_ASSERT(tc_v2 == nullptr, "TC in block #${n} before HF16", ("n", next_block.block_num()));
                return;
            }
            // The TC form follows the fork, in both directions: the v1 certificate does not
            // bind the certified block (that is what HF18 adds), and the v2 form predates
            // nothing, so a 4.3.x peer cannot parse it at all.
            FC_ASSERT(tc == nullptr || !hf18,
                      "Block #${n} carries the pre-HF18 timeout certificate after HF18",
                      ("n", next_block.block_num()));
            FC_ASSERT(tc_v2 == nullptr || hf18,
                      "Block #${n} carries an HF18 timeout certificate before HF18",
                      ("n", next_block.block_num()));
            // HF16 unstick (emergency, no hardfork): after CHAIN_EMERGENCY_UNSTICK_TIMEOUT_SEC
            // of chain time with no block, a block may be born without the parent's QC. The
            // rule reads only chain data (the parent's timestamp), so every node reaches the
            // same verdict, and the block header time bound keeps a producer from claiming a
            // gap that has not happened.
            const bool unstick = emergency_unstick_block(next_block.timestamp);
            if (block_needs_parent_qc(next_block.validator) && !unstick) {
                FC_ASSERT(cert != nullptr,
                          "Block #${n} by ${w} carries no QC of its parent (produced by ${p})",
                          ("n", next_block.block_num())("w", next_block.validator)
                          ("p", get_dynamic_global_properties().current_validator));
            }
            // A TC only makes sense next to the parent QC it is checked against.
            FC_ASSERT(cert != nullptr || (tc == nullptr && tc_v2 == nullptr),
                      "Block #${n} carries a TC without a parent QC", ("n", next_block.block_num()));
            if (cert == nullptr) return;

            const uint32_t parent_round = round_of(head_block_time());
            if (cert->block_id == next_block.previous) {
                FC_ASSERT(cert->block_num + 1 == next_block.block_num(),
                          "Parent QC certifies #${qn}, not the parent", ("qn", cert->block_num));
                // Round = slot of the certified block. The parent is head here.
                FC_ASSERT(cert->round == parent_round,
                          "Parent QC round ${r} is not the parent's slot", ("r", cert->round));
            } else {
                // Late-QC fallback: QC of the grandparent, three consecutive rounds
                // (grandparent r-2, parent r-1, this block r). The parent must itself
                // carry this very QC, so nothing certified is skipped. Safety rests on
                // one QC per round and the commit rule needing consecutive rounds.
                const uint32_t own_round = round_of(next_block.timestamp);
                FC_ASSERT(tc == nullptr && tc_v2 == nullptr, "The late-QC fallback carries no TC");
                FC_ASSERT(parent_round + 1 == own_round && cert->round + 1 == parent_round &&
                          cert->block_num + 2 == next_block.block_num(),
                          "QC #${qn} round ${r} is neither the parent's nor a consecutive grandparent's",
                          ("qn", cert->block_num)("r", cert->round));
                const auto parent = fetch_block_by_id(next_block.previous);
                FC_ASSERT(parent.valid(), "Parent of block #${n} not found", ("n", next_block.block_num()));
                bool parent_carries = false;
                for (const auto &e : parent->extensions)
                    if (e.which() == 3) {
                        const auto &pc = e.get<protocol::block_qc_certificate>();
                        parent_carries = pc.block_id == cert->block_id && pc.round == cert->round;
                    }
                FC_ASSERT(parent_carries && parent->previous == cert->block_id,
                          "Grandparent QC #${qn} is not the one the parent carries", ("qn", cert->block_num));
            }
            const auto &wso = get_validator_schedule_object();
            const uint32_t scheduled = uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT;
            FC_ASSERT(cert->signatures.size() <= scheduled, "Parent QC has more signatures than scheduled validators");
            FC_ASSERT(cert->signatures.size() >= block_qc_quorum(scheduled),
                      "Parent QC has ${k} signatures, quorum is ${q}",
                      ("k", cert->signatures.size())("q", block_qc_quorum(scheduled)));

            // TC(r): a quorum gave up on round r, i.e. on a QC-less block that was
            // built on our parent. Jolteon: r lies strictly between the parent's
            // round and ours, and our parent QC is at least as high as every QC a
            // timeout voter reported (nobody saw a newer certified block we skip).
            if (tc != nullptr) {
                const uint32_t own_round = round_of(next_block.timestamp);
                FC_ASSERT(tc->round > cert->round && tc->round < own_round,
                          "TC round ${t} not between parent round ${p} and block round ${o}",
                          ("t", tc->round)("p", cert->round)("o", own_round));
                FC_ASSERT(tc->votes.size() <= scheduled, "TC has more votes than scheduled validators");
                FC_ASSERT(tc->votes.size() >= block_qc_quorum(scheduled),
                          "TC has ${k} votes, quorum is ${q}",
                          ("k", tc->votes.size())("q", block_qc_quorum(scheduled)));
                for (const auto &tv : tc->votes) {
                    FC_ASSERT(tv.second.high_qc_round <= cert->round,
                              "TC vote by ${v} saw QC round ${h}, above the parent QC round ${p}",
                              ("v", tv.first)("h", tv.second.high_qc_round)("p", cert->round));
                }
            }
            // HF18: the same Jolteon window, plus the block binding. A vote that is BEHIND
            // the parent's round is compatible with any parent (it has seen nothing at that
            // round); a vote that names the parent's round must name the parent's block.
            // Without this, two blocks certified in one round were indistinguishable and a
            // quorum for one of them could be read as a quorum for the other (#9968).
            if (tc_v2 != nullptr) {
                const uint32_t own_round = round_of(next_block.timestamp);
                FC_ASSERT(tc_v2->round > cert->round && tc_v2->round < own_round,
                          "TC round ${t} not between parent round ${p} and block round ${o}",
                          ("t", tc_v2->round)("p", cert->round)("o", own_round));
                FC_ASSERT(tc_v2->votes.size() <= scheduled, "TC has more votes than scheduled validators");
                FC_ASSERT(tc_v2->votes.size() >= block_qc_quorum(scheduled),
                          "TC has ${k} votes, quorum is ${q}",
                          ("k", tc_v2->votes.size())("q", block_qc_quorum(scheduled)));
                for (const auto &tv : tc_v2->votes) {
                    FC_ASSERT(tv.second.high_qc_round <= cert->round,
                              "TC vote by ${v} saw QC round ${h}, above the parent QC round ${p}",
                              ("v", tv.first)("h", tv.second.high_qc_round)("p", cert->round));
                    FC_ASSERT(tv.second.high_qc_round != cert->round || tv.second.high_qc_block_id == cert->block_id,
                              "TC vote by ${v} names block ${b} at the parent QC round ${p}, "
                              "but the parent QC certifies ${c}",
                              ("v", tv.first)("b", tv.second.high_qc_block_id)("p", cert->round)
                              ("c", cert->block_id));
                }
            }

            if (skip & skip_validator_signature) return;
            for (const auto &sv : cert->signatures) {
                FC_ASSERT(verify_block_vote(cert->block_num, cert->block_id, cert->round, sv.first, sv.second),
                          "Parent QC carries an invalid vote by ${v}", ("v", sv.first));
            }
            if (tc != nullptr) {
                for (const auto &tv : tc->votes) {
                    FC_ASSERT(verify_timeout_vote(tc->round, tv.second.high_qc_round, tv.first, tv.second.signature),
                              "TC carries an invalid timeout vote by ${v}", ("v", tv.first));
                }
            }
            if (tc_v2 != nullptr) {
                for (const auto &tv : tc_v2->votes) {
                    FC_ASSERT(verify_timeout_vote_v2(tc_v2->round, tv.second.high_qc_round,
                                                     tv.second.high_qc_block_id, tv.first, tv.second.signature),
                              "TC carries an invalid timeout vote by ${v}", ("v", tv.first));
                }
            }
        }

        bool database::push_block_vote(uint32_t block_num, const block_id_type &block_id, uint32_t round,
                                       const account_name_type &validator, const signature_type &signature) {
            // Bounds first: a scheduled validator's valid signature over an
            // absurd (height, round) must still not buy unbounded memory.
            static constexpr uint32_t MAX_VOTE_AHEAD_BLOCKS = 64;
            // Round = slot (block timestamp / interval). Accept a window around
            // head: far-past rounds are below LIB anyway, far-future ones are junk.
            const uint32_t MAX_VOTE_ROUND_BEHIND = 3600 / block_interval(); // preserve the one-hour evidence window
            if (block_num == 0 || block_id == block_id_type()) return false;
            if (protocol::block_header::num_from_id(block_id) != block_num) return false;

            const auto &dpo = get_dynamic_global_properties();
            const uint32_t head_round = round_of(head_block_time());
            if (uint64_t(round) + MAX_VOTE_ROUND_BEHIND < head_round) return false;
            if (round > head_round + MAX_VOTE_AHEAD_BLOCKS) return false;
            // With a tiny schedule (one validator: testnet, consensus_sim) the
            // classic LIB reaches head itself, yet head still needs a QC before
            // the next block can be produced. Settle only what lies below head.
            const uint32_t lib = std::min(dpo.last_irreversible_block_num,
                                          dpo.head_block_number > 0 ? dpo.head_block_number - 1 : 0);
            // HF16 diagnostics (21-validator stand): a vote for head that is turned away
            // is logged once per block, so a QC that never forms names its cause.
            const auto reject_head = [&](const char *why) {
                if (block_num == dpo.head_block_number && _head_reject_logged.exchange(block_num) != block_num) {
                    wlog("Vote for head #${n} from ${w} round ${r} rejected: ${why} (LIB ${l}, head round ${h})",
                         ("n", block_num)("w", validator)("r", round)("why", why)("l", lib)("h", head_round));
                }
                return false;
            };
            if (block_num <= lib) return reject_head("at or below LIB");     // already final
            if (block_num > dpo.head_block_number + MAX_VOTE_AHEAD_BLOCKS) return false;

            if (!verify_block_vote(block_num, block_id, round, validator, signature)) return reject_head("signature/schedule check failed");

            const auto &wso = get_validator_schedule_object();
            const uint32_t quorum = block_qc_quorum(uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT);

            std::lock_guard<std::mutex> guard(_block_votes_mutex);

            // Forget everything at or below LIB: those heights are settled.
            for (auto it = _block_vote_tallies.begin(); it != _block_vote_tallies.end() && std::get<0>(it->first) <= lib; )
                it = _block_vote_tallies.erase(it);
            for (auto it = _block_vote_by_validator.begin(); it != _block_vote_by_validator.end(); ) {
                if (it->second.first <= lib) { _block_vote_sigs.erase(it->first); it = _block_vote_by_validator.erase(it); }
                else ++it;
            }
            // Keep certificates a little below LIB: the next block header (and
            // a lagging peer) may still need the parent's QC.
            for (auto it = _block_qcs.begin(); it != _block_qcs.end() && it->first + MAX_VOTE_AHEAD_BLOCKS <= lib; )
                it = _block_qcs.erase(it);

            // A vote for a block that is not our head but sits at the head's own height:
            // normal right after a TC (the height is rebuilt in a later round), but a vote
            // for a different id in the SAME round is a fork. Name each (validator, height)
            // once so a split network shows in the log, not only in a tally nobody prints.
            if (block_num == dpo.head_block_number && block_id != dpo.head_block_id) {
                for (auto it = _foreign_head_votes_logged.begin(); it != _foreign_head_votes_logged.end(); ) {
                    if (it->second + MAX_VOTE_AHEAD_BLOCKS < block_num) it = _foreign_head_votes_logged.erase(it);
                    else ++it;
                }
                if (_foreign_head_votes_logged.emplace(validator, block_num).second)
                    wlog("Vote from ${w} for #${n} ${id} round ${r}: not our head ${h}",
                         ("w", validator)("n", block_num)("id", block_id)("r", round)("h", dpo.head_block_id));
            }

            // One vote per (validator, round). A second, different id in the same
            // round is equivocation: never counted, logged as evidence (both
            // signatures verify against the same signing key).
            const auto vkey = std::make_pair(validator, round);
            auto prev = _block_vote_by_validator.find(vkey);
            if (prev != _block_vote_by_validator.end()) {
                if (prev->second.second != block_id) {
                    wlog("Equivocation: validator ${v} voted for two blocks in round ${r}: #${an} ${a} and #${n} ${b}",
                         ("v", validator)("r", round)("an", prev->second.first)("a", prev->second.second)
                         ("n", block_num)("b", block_id));
                    // Both signatures verified against the same key: keep the pair as
                    // a proof for the next block we produce.
                    auto sig = _block_vote_sigs.find(vkey);
                    if (sig != _block_vote_sigs.end() && _pending_equivocations.size() < 256 &&
                        !_pending_equivocations.count(vkey)) {
                        protocol::block_equivocation_proof proof;
                        proof.validator = validator;
                        proof.round = round;
                        proof.first = protocol::block_vote_evidence{prev->second.first, prev->second.second, sig->second};
                        proof.second = protocol::block_vote_evidence{block_num, block_id, signature};
                        _pending_equivocations.emplace(vkey, std::move(proof));
                    }
                }
                return false;
            }
            _block_vote_by_validator.emplace(vkey, std::make_pair(block_num, block_id));
            _block_vote_sigs.emplace(vkey, signature);

            auto &tally = _block_vote_tallies[std::make_tuple(block_num, round, block_id)];
            if (tally.votes.empty()) tally.first_seen = fc::time_point::now();
            tally.votes.emplace(validator, signature);

            // One QC per height, but the HIGHEST round wins: after a TC the height is
            // rebuilt in a later round, and keeping the first QC forever made every
            // rebuild uncertifiable (21-validator stand, double signer: QC for one twin
            // of #546 in round 649, fork choice took another, then 40+ rebuilds of #546
            // with 15/15 votes each and no QC; chain stuck for 20+ min).
            auto held_qc = _block_qcs.find(block_num);
            if (held_qc != _block_qcs.end() && held_qc->second.round == round &&
                held_qc->second.block_id == block_id) {
                // The certificate may have formed at quorum before later valid
                // votes arrived. Retain those votes for production-time rechecking.
                auto &sigs = held_qc->second.signatures;
                auto existing = std::find_if(sigs.begin(), sigs.end(),
                    [&](const auto &entry) { return entry.first == validator; });
                if (existing == sigs.end()) sigs.emplace_back(validator, signature);
                else existing->second = signature;
            }
            if (tally.votes.size() >= quorum && (held_qc == _block_qcs.end() || held_qc->second.round < round)) {
                if (held_qc != _block_qcs.end()) _block_qcs.erase(held_qc);
                block_qc qc;
                qc.block_num = block_num;
                qc.block_id = block_id;
                qc.round = round;
                qc.signatures.assign(tally.votes.begin(), tally.votes.end());
                qc.formed_after = fc::time_point::now() - tally.first_seen;
                ilog("QC formed for #${n} ${id} round ${r}: ${k}/${q} votes, ${ms} ms after first vote",
                     ("n", block_num)("id", block_id)("r", round)("k", qc.signatures.size())("q", quorum)
                     ("ms", qc.formed_after.count() / 1000));
                _block_qcs.emplace(block_num, std::move(qc));
            }
            return true;
        }

        uint32_t database::highest_qc_on_main_branch(uint32_t max_num) const {
            // Candidates are taken one height at a time from the top of the cache.
            // Copying the whole cache first made every applied block cost O(cache):
            // replaying 80 000 blocks took 199 s with 91% of the CPU in the copy's
            // Rb-tree walk. The answer, if any, is the first pair that passes below.
            const auto take_next = [this](uint64_t exclusive_upper) -> fc::optional<std::pair<uint32_t, block_id_type>> {
                std::lock_guard<std::mutex> guard(_block_votes_mutex);
                auto it = _block_qcs.lower_bound(uint32_t(exclusive_upper));
                if (it == _block_qcs.begin()) return fc::optional<std::pair<uint32_t, block_id_type>>();
                --it;
                return fc::optional<std::pair<uint32_t, block_id_type>>(std::make_pair(it->first, it->second.block_id));
            };
            fc::optional<std::pair<uint32_t, block_id_type>> child;
            // 2-chain rule: a certified block is final only when its child at the
            // next height is certified too, both on our branch. One QC is not
            // enough once voting has rounds: a validator that voted for X need
            // not see X's QC, may vote for Y in a later round, and a second QC
            // at the same height becomes possible. Requiring a certified child
            // (whose header carries X's QC) closes that window. Highest first.
            uint64_t cursor = uint64_t(max_num) + 1;
            while (true) {
                const auto next = take_next(cursor);
                if (!next.valid()) return 0;
                cursor = next->first;
                if (!child.valid()) {
                    child = next;
                    continue;
                }
                const auto &parent = *next;
                if (child->first != parent.first + 1) {
                    child = next;
                    continue;
                }
                if (find_block_id_for_num(child->first) != child->second ||
                    find_block_id_for_num(parent.first) != parent.second) {
                    child = next;
                    continue;
                }
                // Jolteon commit rule: the two certified blocks must also be in
                // consecutive ROUNDS (round = slot). A child after skipped slots
                // was built on a timeout certificate, and a parent certified
                // before that timeout is not yet safe to commit.
                const auto pb = fetch_block_by_id(parent.second);
                const auto cb = fetch_block_by_id(child->second);
                if (!pb || !cb) {
                    child = next;
                    continue;
                }
                // Compare rounds, not timestamps: the slot is 1 s after HF16, and a
                // compile-time 3 s step never matched there, so QC-LIB was always 0
                // and LIB fell back to post-validation (stand: lag exactly 14 blocks).
                if (round_of(cb->timestamp) != round_of(pb->timestamp) + 1) {
                    child = next;
                    continue;
                }
                // The late-QC exception permits a child justified by its grandparent.
                // A locally collected QC for the parent does not prove that the
                // child's quorum learned it before voting. Require that causal link
                // in the signed child header, not merely two adjacent cached QCs.
                bool carries_parent_qc = false;
                for (const auto &ext : cb->extensions) {
                    if (ext.which() != 3) continue;
                    const auto &qc = ext.get<protocol::block_qc_certificate>();
                    if (qc.block_num == parent.first && qc.block_id == parent.second &&
                        qc.round == round_of(pb->timestamp)) carries_parent_qc = true;
                }
                if (!carries_parent_qc) {
                    child = next;
                    continue;
                }
                return parent.first;
            }
        }

        fc::optional<database::block_qc> database::get_block_qc(uint32_t block_num) const {
            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            auto it = _block_qcs.find(block_num);
            if (it == _block_qcs.end()) return fc::optional<block_qc>();
            return it->second;
        }

        bool database::switch_head_to_certified_sibling() {
            // Mainnet 05.11.2026 09:44-10:04Z: two siblings of #85147200 gathered a QC (15 and
            // 20 votes), but head was a third, QC-less one. Each producer then took the TC path,
            // dropped head and built one more QC-less #85147200 on the parent; nobody votes for
            // a block whose TC claims a QC older than one already seen, so the chain stood
            // until emergency. The certified sibling never became head: the same-height
            // comparison ranks blocks by the certificate they CARRY, and a TC sibling always
            // carries a later round than the parent QC of a certified one.
            if (!has_hardfork(CHAIN_HARDFORK_16)) return false;
            const auto &dpo = get_dynamic_global_properties();
            if (dpo.emergency_consensus_active) return false;
            const uint32_t num = dpo.head_block_number;
            if (num <= dpo.last_irreversible_block_num) return false;
            const auto qc = get_block_qc(num);
            if (!qc || qc->block_num != num || qc->block_id == head_block_id()) return false;
            const auto head_item = _fork_db.fetch_block(head_block_id());
            const auto sib = _fork_db.fetch_block(qc->block_id);
            if (!head_item || !sib || sib->invalid || sib->anchor_only) return false;
            if (sib->num != num || sib->data.previous != head_item->data.previous) return false;

            // Same re-verification as parent_qc_for_next_block: the votes must still pass the
            // check the next block's consensus validation runs.
            uint32_t ok = 0;
            for (const auto &sv : qc->signatures)
                if (verify_block_vote(qc->block_num, qc->block_id, qc->round, sv.first, sv.second)) ++ok;
            const auto &wso = get_validator_schedule_object();
            const uint32_t quorum = block_qc_quorum(uint32_t(wso.num_scheduled_validators) / CHAIN_BLOCK_VALIDATOR_REPEAT);
            if (ok < quorum) {
                wlog("Certified sibling ${id} of head #${n} not taken: ${k}/${q} QC signatures re-verified",
                     ("id", qc->block_id)("n", num)("k", ok)("q", quorum));
                return false;
            }

            wlog("Head #${n} ${h} has no QC, sibling ${id} has ${k}/${q} (round ${r}): switching head to it",
                 ("n", num)("h", head_block_id())("id", qc->block_id)("k", ok)("q", quorum)("r", qc->round));
            return make_sibling_head(sib, head_item, "Certified sibling");
        }

        bool database::make_sibling_head(const item_ptr &sib,
                                         const item_ptr &head_item,
                                         const char *why) {
            const uint32_t num = head_item->num;
            const auto &before_pop = get_dynamic_global_properties();
            const auto lib = before_pop.last_irreversible_block_num;
            const auto lib_id = before_pop.last_irreversible_block_id;
            const auto lib_ref_num = before_pop.last_irreversible_block_ref_num;
            const auto lib_ref_prefix = before_pop.last_irreversible_block_ref_prefix;
            pop_block();
            if (head_block_id() == head_item->id) {
                // Same guard as every other pop site: undo() had nothing to revert (committed or
                // empty undo session, e.g. right after a restart), so the state still holds head
                // while _fork_db already points at the parent. Applying the sibling on top of
                // that state fails the header check and the re-apply of head fails the same way,
                // leaving the two heads apart. Put the fork_db head back and keep waiting.
                wlog("${w} switch: pop_block() made no progress at head #${n}, keeping head", ("w", why)("n", num));
                _fork_db.set_head(head_item);
                return false;
            }

            // Both heads have the same parent and lie above LIB. Undo can restore
            // older properties, but any finality established there still covers the
            // same ancestor. Preserve it before the replacement block is applied.
            const auto &parent_properties = get_dynamic_global_properties();
            if (parent_properties.last_irreversible_block_num < lib) {
                modify(parent_properties, [&](dynamic_global_property_object &properties) {
                    properties.last_irreversible_block_num = lib;
                    properties.last_irreversible_block_id = lib_id;
                    properties.last_irreversible_block_ref_num = lib_ref_num;
                    properties.last_irreversible_block_ref_prefix = lib_ref_prefix;
                });
            }
            try {
                auto session = start_undo_session();
                apply_block(sib->data, skip_nothing);
                session.push();
                _fork_db.set_head(sib);
                return true;
            } catch (const shared_memory_corruption_exception &) {
                throw;
            } catch (const fc::exception &e) {
                wlog("${w} ${id} failed to apply, restoring head ${h}: ${e}",
                     ("w", why)("id", sib->id)("h", head_item->id)("e", e.to_string()));
                _fork_db.remove(sib->id);
            }
            auto session = start_undo_session();
            apply_block(head_item->data, skip_nothing);
            session.push();
            _fork_db.set_head(head_item);
            return false;
        }

        fc::optional<block_id_type> database::canonical_sibling_id(size_t *out_head_votes,
                                                                  size_t *out_best_votes) const {
            const auto &dpo = get_dynamic_global_properties();
            const uint32_t num = dpo.head_block_number;
            if (num <= dpo.last_irreversible_block_num) return fc::optional<block_id_type>();
            const auto head_item = _fork_db.fetch_block(head_block_id());
            if (!head_item) return fc::optional<block_id_type>();
            const block_id_type head_id = head_block_id();

            // A certified head is the network's answer, not a candidate. The certified path already
            // refuses to displace a head that holds its own QC (switch_head_to_certified_sibling,
            // own-QC guard); without the same guard here a sibling could win the ranking and pull the
            // node OFF a certified block. That is reachable without any fork: a vote is one per
            // validator per ROUND, not per height, so a validator may vote for head in one round and
            // for its sibling in the next, and the sibling then holds more distinct voters than the
            // block that already has a certificate. Mainnet 18.11.2026 was exactly a storm of rebuilds
            // at one height, so "more votes than a certified head" is a shape to expect, not a
            // hypothetical.
            {
                const auto own = get_block_qc(num);
                if (own && own->block_id == head_id) return fc::optional<block_id_type>();
            }

            // Distinct voters per block at this height, across every round: one validator may
            // vote at the same height in two rounds (a rebuild), and counting it twice would
            // rank a block by how often it was retried rather than by how many back it.
            std::map<block_id_type, std::set<account_name_type>> voters;
            {
                std::lock_guard<std::mutex> guard(_block_votes_mutex);
                for (auto it = _block_vote_tallies.lower_bound(std::make_tuple(num, 0u, block_id_type()));
                     it != _block_vote_tallies.end() && std::get<0>(it->first) == num; ++it) {
                    auto &set = voters[std::get<2>(it->first)];
                    for (const auto &v : it->second.votes) set.insert(v.first);
                }
            }

            const auto count_of = [&](const block_id_type &id) -> size_t {
                const auto it = voters.find(id);
                return it == voters.end() ? 0 : it->second.size();
            };

            block_id_type best = head_id;
            size_t best_count = count_of(head_id);
            const size_t head_count = best_count;
            // Only real siblings: same height, same parent. A different parent is a fork
            // switch, and compare_fork_branches owns that decision.
            for (const auto &entry : voters) {
                if (entry.first == head_id) continue;
                const auto item = _fork_db.fetch_block(entry.first);
                if (!item || item->invalid || item->anchor_only) continue;
                if (item->num != num || item->data.previous != head_item->data.previous) continue;
                const size_t n = entry.second.size();
                // Strictly more votes than head, or nothing: a move on silence would be a coin
                // flip between nodes that know different subsets of the siblings.
                if (n <= head_count) continue;
                if (best == head_id || n > best_count || (n == best_count && entry.first < best)) {
                    best = entry.first;
                    best_count = n;
                }
            }
            if (out_head_votes) *out_head_votes = head_count;
            if (out_best_votes) *out_best_votes = best_count;
            if (best == head_id) return fc::optional<block_id_type>();
            return best;
        }

        bool database::converge_to_canonical_sibling() {
            if (!has_hardfork(CHAIN_HARDFORK_16)) return false;
            const auto &dpo = get_dynamic_global_properties();
            if (dpo.emergency_consensus_active) return false;
            size_t head_votes = 0, sib_votes = 0;
            const auto target = canonical_sibling_id(&head_votes, &sib_votes);
            if (!target) return false;
            const uint32_t num = dpo.head_block_number;
            const auto head_item = _fork_db.fetch_block(head_block_id());
            const auto sib = _fork_db.fetch_block(*target);
            if (!head_item || !sib) return false;

            // Say WHY, with numbers: a silent preference is indistinguishable from a bug, and
            // the 18.11 stall was read for hours as "one vote short" while the real defect was
            // that no rule moved the heads together.
            wlog("Head #${n} ${h} is not canonical (${j} votes vs ${k} for ${id}): switching head to it",
                 ("n", num)("h", head_block_id())("id", *target)("j", head_votes)("k", sib_votes));
            return make_sibling_head(sib, head_item, "Canonical sibling");
        }

        bool database::qc_conflicts_with(const signed_block &b) const {
            const uint32_t num = b.block_num();
            if (num < 2) return false;
            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            for (auto it = _block_qcs.lower_bound(num - 1); it != _block_qcs.end(); ++it) {
                if (it->first == num - 1) { if (it->second.block_id != b.previous) return true; }
                else if (it->first == num) { if (it->second.block_id != b.id()) return true; }
                else return true;
            }
            return false;
        }

        std::string database::qc_state_report() const {
            const auto &dpo = get_dynamic_global_properties();
            const uint32_t head_num = dpo.head_block_number;
            const uint32_t head_round = round_of(dpo.time);
            const uint32_t now_round = round_of(fc::time_point_sec(fc::time_point::now()));

            std::string out = "QC STATE head #" + std::to_string(head_num) + " " + std::string(dpo.head_block_id) +
                              " round " + std::to_string(head_round) +
                              ", now round " + std::to_string(now_round) +
                              ", LIB #" + std::to_string(dpo.last_irreversible_block_num);

            std::lock_guard<std::mutex> guard(_block_votes_mutex);
            const uint32_t quorum = block_qc_quorum(uint32_t(get_validator_schedule_object().num_scheduled_validators)
                                                    / CHAIN_BLOCK_VALIDATOR_REPEAT);

            auto it = _block_qcs.find(head_num);
            if (it == _block_qcs.end()) {
                out += "\n  QC of head: none in memory";
            } else {
                const auto &qc = it->second;
                // The tally accepted these signatures once. A schedule or key change since
                // then is exactly what turns a head the timeout path calls "certified" into
                // one production cannot build on, so re-verify here and name the rejections.
                size_t good = 0;
                std::string rejected;
                for (const auto &sv : qc.signatures) {
                    if (verify_block_vote(qc.block_num, qc.block_id, qc.round, sv.first, sv.second)) ++good;
                    else { if (!rejected.empty()) rejected += ","; rejected += std::string(sv.first); }
                }
                out += "\n  QC of head: round " + std::to_string(qc.round) + ", " +
                       std::to_string(qc.signatures.size()) + " signatures, block " + std::string(qc.block_id);
                if (qc.block_id == dpo.head_block_id) out += " (matches head)";
                else out += " (IS ANOTHER BLOCK; head is " + std::string(dpo.head_block_id) + ")";
                out += "; re-verified now " + std::to_string(good) + "/" + std::to_string(quorum);
                if (!rejected.empty()) out += ", rejected: [" + rejected + "]";
            }

            if (!_block_qcs.empty()) {
                const auto &top = _block_qcs.rbegin()->second;
                out += "\n  highest QC in memory: #" + std::to_string(top.block_num) +
                       " round " + std::to_string(top.round);
                // Not "near": windef.h defines near and far as empty macros, so the MinGW
                // build of this line collapsed to "std::string ;" (Windows Release red on
                // master since #233). Keep the identifier Windows-agnostic.
                std::string near_qcs;
                for (auto q = _block_qcs.rbegin(); q != _block_qcs.rend() && q->first + 8 >= head_num; ++q) {
                    if (!near_qcs.empty()) near_qcs += ", ";
                    near_qcs += "#" + std::to_string(q->first) + " r" + std::to_string(q->second.round);
                }
                out += "\n  QCs near head: " + near_qcs;
            }

            // Who gave up on the head's round and what high QC they claimed. A pre-HF18 vote
            // names only the round, so this is the only place a node can see that peers hold a
            // QC it does not: the split that blocked every TC on 01.11.2026 (13 voters, 9 on
            // the head's QC round, 4 on the next one) is one line here. From HF18 the vote also
            // names the block, so two blocks of one round are reported apart, not merged.
            auto tv = _timeout_votes.find(head_round);
            if (tv == _timeout_votes.end()) {
                out += "\n  timeouts on head round " + std::to_string(head_round) + ": none";
            } else {
                std::map<std::string, std::string> claims;
                for (const auto &v : tv->second) {
                    std::string label = std::to_string(v.second.high_qc_round);
                    if (v.second.high_qc_block_id != block_id_type())
                        label += " on " + std::string(v.second.high_qc_block_id);
                    std::string &names = claims[label];
                    if (!names.empty()) names += ",";
                    names += std::string(v.first);
                }
                std::string line;
                for (const auto &c : claims) {
                    if (!line.empty()) line += "; ";
                    line += c.first + " <- " + c.second;
                }
                out += "\n  timeouts on head round " + std::to_string(head_round) + " (we hold " +
                       std::to_string(tv->second.size()) + "): " + line;
            }

            // Votes we hold at the head's height. More than one block id there is a fork
            // (or a rebuild in a later round) and says which side of it the votes went to.
            std::string tallies;
            for (const auto &t : _block_vote_tallies) {
                const uint32_t n = std::get<0>(t.first);
                if (n + 1 < head_num) continue;
                if (!tallies.empty()) tallies += ", ";
                tallies += "#" + std::to_string(n) + " " + std::string(std::get<2>(t.first)) +
                           " r" + std::to_string(std::get<1>(t.first)) + ": " +
                           std::to_string(t.second.votes.size()) + " votes";
            }
            if (!tallies.empty()) out += "\n  tallies at head: " + tallies;
            return out;
        }

        void database::create_block_post_validation(uint32_t block_num, block_id_type block_id, const account_name_type& validator_account){
            const dynamic_global_property_object &dpo = get_dynamic_global_properties();
            //remove blocks if they height is less than last irreversible block
            const auto& validation_list = get_index<validator_confirmation_index>().indices().get<by_id>();
            auto itr1 = validation_list.begin();
            while(itr1 != validation_list.end())
            {
                const auto& current = *itr1;
                ++itr1;
                if(current.block_num <= dpo.last_irreversible_block_num){
                    remove(current);
                }
            }
            //remove old blocks from post validation list if it is full
            const auto& validation_list2 = get_index<validator_confirmation_index>().indices().get<by_id>();
            size_t max_block_post_validation_size = 0;
            auto first=validation_list2.begin();
            for (auto itr = validation_list2.begin();
                    itr != validation_list2.end();
                    ++itr) {
                max_block_post_validation_size++;
                if(max_block_post_validation_size >= CHAIN_MAX_BLOCK_POST_VALIDATION_COUNT) {
                    const auto& first_item = *first;
                    first++;
                    remove(first_item);//remove first element, oldest block
                }
            }
            //create new block in post validation list
            create<validator_confirmation_object>([&](validator_confirmation_object& o) {
                o.block_num = block_num;
                o.block_id = block_id_type(block_id);
                const validator_schedule_object &wso = get_validator_schedule_object();
                // The producer is omitted. Unused slots retain an empty name and a false flag.
                size_t slot = 0;
                for (size_t i = 0; i < wso.num_scheduled_validators; i += CHAIN_BLOCK_VALIDATOR_REPEAT) {
                    const auto& name = wso.current_shuffled_validators[i];
                    if (name != validator_account) {
                        o.current_shuffled_validators[slot++] = name;
                    }
                }
            });
        }

        void database::update_signing_validator(const validator_object &signing_validator, const signed_block &new_block) {
            try {
                const dynamic_global_property_object &dpo = get_dynamic_global_properties();
                uint64_t new_block_aslot = dpo.current_aslot +
                                           get_slot_at_time(new_block.timestamp);

                modify(signing_validator, [&](validator_object &_wit) {
                    _wit.last_aslot = new_block_aslot;
                    _wit.last_confirmed_block_num = new_block.block_num();
                    if( _wit.current_run >= CHAIN_IRREVERSIBLE_SUPPORT_MIN_RUN ){
                        _wit.last_supported_block_num = _wit.last_confirmed_block_num;
                    }
                    _wit.current_run++;
                });
            } FC_CAPTURE_AND_RETHROW()
        }

        void database::schedule_dlt_block_log_truncation() {
            if (_dlt_block_log_max_blocks == 0) return;
            if (_dlt_block_log.num_blocks() <= _dlt_block_log_max_blocks * 2) return;
            _dlt_truncate_pending_start.store(
                _dlt_block_log.head_block_num() - _dlt_block_log_max_blocks + 1,
                std::memory_order_release);
        }

        void database::run_pending_dlt_block_log_truncation() {
            const uint32_t new_start = _dlt_truncate_pending_start.exchange(0, std::memory_order_acq_rel);
            if (new_start == 0) return;
            try {
                _dlt_block_log.truncate_before(new_start);
            } catch (const fc::exception &e) {
                wlog("DLT block log: deferred truncation failed: ${e}", ("e", e.to_detail_string()));
            } catch (const std::exception &e) {
                wlog("DLT block log: deferred truncation failed: ${e}", ("e", e.what()));
            }
            // Still over the threshold (aborted because the log changed under the rewrite, or
            // the attempt failed): ask for another pass on the next block.
            if (_dlt_block_log_max_blocks > 0 &&
                _dlt_block_log.num_blocks() > _dlt_block_log_max_blocks * 2) {
                _dlt_truncate_pending_start.store(
                    _dlt_block_log.head_block_num() - _dlt_block_log_max_blocks + 1,
                    std::memory_order_release);
            }
        }

        void database::update_last_irreversible_block(uint32_t skip) {
            try {
                const dynamic_global_property_object &dpo = get_dynamic_global_properties();
                const validator_schedule_object &wso = get_validator_schedule_object();

                // === HARDFORK 12: EMERGENCY LIB ===
                // During emergency mode, LIB advances normally using all validators
                // in the schedule (including committee). Committee produces every
                // block, so after current_run >= CHAIN_IRREVERSIBLE_SUPPORT_MIN_RUN
                // (3 blocks), LIB advances every block (capped at HEAD-1 to preserve
                // undo protection — see cap below). This keeps the gap between
                // LIB and head small, preventing fork_db overflow on long emergencies.
                // When operators re-enable real validators and emergency exits,
                // normal LIB computation continues seamlessly.
                // === END HARDFORK 12 EMERGENCY LIB ===

                // One entry per VALIDATOR, not per slot. The HF12 hybrid schedule hands the
                // committee every slot nobody holds a key for (13 of 21 on mainnet
                // 03.11.2026); counted per slot that is 13 of the 21 values this percentile
                // ranks, so the moment the committee key goes silent LIB freezes at its last
                // block however many real validators produce, and head walks every node into
                // the max_undo halt below. The normal schedule has no duplicates, so outside
                // emergency this is the same list.
                vector<const validator_object *> wit_objs;
                wit_objs.reserve(wso.num_scheduled_validators);
                for (int i = 0; i < wso.num_scheduled_validators; i+=CHAIN_BLOCK_VALIDATOR_REPEAT) {
                    const validator_object *w = &get_validator(wso.current_shuffled_validators[i]);
                    if (std::find(wit_objs.begin(), wit_objs.end(), w) == wit_objs.end())
                        wit_objs.push_back(w);
                }

                static_assert(CHAIN_IRREVERSIBLE_THRESHOLD >
                              0, "irreversible threshold must be nonzero");

                // 1 1 1 2 2 2 2 2 2 2 -> 2     .7*10 = 7
                // 1 1 1 1 1 1 1 2 2 2 -> 1
                // 3 3 3 3 3 3 3 3 3 3 -> 3

                size_t offset = ((CHAIN_100_PERCENT -
                                  CHAIN_IRREVERSIBLE_THRESHOLD) *
                                 wit_objs.size() / CHAIN_100_PERCENT);

                std::nth_element(wit_objs.begin(),
                        wit_objs.begin() + offset, wit_objs.end(),
                        [](const validator_object *a, const validator_object *b) {
                            return a->last_supported_block_num <
                                   b->last_supported_block_num;
                        });

                uint32_t new_last_irreversible_block_num = wit_objs[offset]->last_supported_block_num;

                // === HARDFORK 12: EMERGENCY LIB CAP ===
                // During emergency, all schedule slots point to the same committee
                // validator, so nth_element yields last_supported_block_num == HEAD.
                // If we commit(HEAD), the undo session for the CURRENT block is
                // destroyed. Any subsequent modify() in _apply_block (e.g.
                // update_validator_schedule) becomes permanent with NO rollback.
                // A crash after commit but before _apply_block finishes leaves
                // permanently corrupted state (e.g. zeroed schedule).
                // Cap LIB to HEAD-1 so the current block always has undo protection.
                if (has_hardfork(CHAIN_HARDFORK_12) && dpo.emergency_consensus_active &&
                    new_last_irreversible_block_num >= dpo.head_block_number) {
                    new_last_irreversible_block_num = dpo.head_block_number > 0
                        ? dpo.head_block_number - 1
                        : 0;
                }

                // === HARDFORK 16: LIB FROM QUORUM CERTIFICATES ===
                // A QC is >2/3 of scheduled validators signing one block id at one
                // height; the one-vote-per-height guard makes a conflicting QC at
                // the same height impossible without equivocation, so the certified
                // block and its ancestors are final. Take the highest certified
                // height that is on OUR main branch (a QC for a block we do not
                // have, or for a sibling, proves nothing about our chain).
                // Capped at HEAD-1, same reason as the emergency cap: committing
                // HEAD would drop the undo session of the block being applied.
                // Node-local, like the pre-DLT post-validation LIB it replaces:
                // no evaluator reads LIB, so state stays deterministic.
                if (has_hardfork(CHAIN_HARDFORK_16) && !dpo.emergency_consensus_active &&
                    dpo.head_block_number > 1) {
                    const uint32_t qc_lib = highest_qc_on_main_branch(dpo.head_block_number);
                    if (qc_lib > new_last_irreversible_block_num) {
                        new_last_irreversible_block_num = qc_lib;
                    }
                }
                // === END HARDFORK 16 ===

                if (_debug_block_production) ilog("DEBUG_CRASH: update_last_irreversible_block: new_lib=${lib} old_lib=${old} head=${h}",
                     ("lib", new_last_irreversible_block_num)("old", dpo.last_irreversible_block_num)("h", dpo.head_block_number));

                if (new_last_irreversible_block_num >
                    dpo.last_irreversible_block_num) {
                    modify(dpo, [&](dynamic_global_property_object &_dpo) {
                        _dpo.last_irreversible_block_num = new_last_irreversible_block_num;
                        _dpo.last_irreversible_block_id = block_id_type();
                        _dpo.last_irreversible_block_ref_num = 0;
                        _dpo.last_irreversible_block_ref_prefix = 0;
                    });
                }

                if (_debug_block_production) ilog("DEBUG_CRASH: committing LIB=${lib}", ("lib", dpo.last_irreversible_block_num));
                commit(dpo.last_irreversible_block_num);

                // Replay applies a block log without live votes, so the vote path
                // never trims the QC cache; keeping every replayed height made each
                // subsequent block pay for the whole cache (quadratic replay).
                prune_block_qc_cache(dpo.last_irreversible_block_num);

                if (!(skip & skip_block_log) && !_dlt_mode) {
                    // output to block log based on new last irreverisible block num
                    const auto &tmp_head = _block_log.head();
                    uint64_t log_head_num = 0;

                    if (tmp_head) {
                        log_head_num = tmp_head->block_num();
                    }

                    if (log_head_num < dpo.last_irreversible_block_num) {
                        while (log_head_num < dpo.last_irreversible_block_num) {
                            std::shared_ptr<fork_item> block = _fork_db.fetch_block_on_main_branch_by_number(
                                    log_head_num + 1);
                            FC_ASSERT(block, "Current fork in the fork database does not contain the last_irreversible_block");
                            _block_log.append(block->data);
                            log_head_num++;
                        }

                        _block_log.flush();
                    }
                } else if (!(skip & skip_block_log) && _dlt_mode && _dlt_block_log_max_blocks > 0) {
                    const auto &dlt_head = _dlt_block_log.head();
                    uint64_t dlt_head_num = 0;

                    if (dlt_head) {
                        dlt_head_num = dlt_head->block_num();
                    }

                    // If dlt_block_log is empty (fresh from snapshot), skip past
                    // already-irreversible blocks -- the snapshot is trusted.
                    // Use LIB-1 so the current newly-irreversible block IS written.
                    if (dlt_head_num == 0 && dpo.last_irreversible_block_num > 0) {
                        dlt_head_num = dpo.last_irreversible_block_num - 1;
                    }

                    if (dlt_head_num < dpo.last_irreversible_block_num) {
                        bool wrote_any = false;
                        while (dlt_head_num < dpo.last_irreversible_block_num) {
                            std::shared_ptr<fork_item> block = _fork_db.fetch_block_on_main_branch_by_number(
                                    dlt_head_num + 1);
                            if (!block) {
                                // Block not in fork database — gap between dlt_block_log
                                // and fork_db.  Search for the earliest available block
                                // and reset dlt_block_log to start from there.
                                uint32_t fork_start = 0;
                                for (uint32_t n = dlt_head_num + 2; n <= dpo.last_irreversible_block_num; ++n) {
                                    if (_fork_db.fetch_block_on_main_branch_by_number(n)) {
                                        fork_start = n;
                                        break;
                                    }
                                }
                                if (fork_start > 0) {
                                    ilog("DLT block log (update_lib): gap detected between "
                                         "dlt_end=${dlt_end} and fork_db_start=${fork_start} "
                                         "(LIB=${lib}). Resetting dlt_block_log to start from fork_db.",
                                         ("dlt_end", dlt_head_num)
                                         ("fork_start", fork_start)
                                         ("lib", dpo.last_irreversible_block_num));
                                    _dlt_block_log.reset();
                                    for (uint32_t n = fork_start; n <= dpo.last_irreversible_block_num; ++n) {
                                        auto fb = _fork_db.fetch_block_on_main_branch_by_number(n);
                                        if (fb) {
                                            _dlt_block_log.append(fb->data);
                                            wrote_any = true;
                                        } else {
                                            break;
                                        }
                                    }
                                    try { dlt_block_log_was_reset(); } catch (...) {}
                                } else {
                                    if (!_dlt_gap_logged) {
                                        _dlt_gap_logged = true;
                                        ilog("DLT block log (update_lib): block ${n} not in fork_db, "
                                             "no recoverable range found (dlt_head=${h}, LIB=${lib}).",
                                             ("n", dlt_head_num + 1)
                                             ("h", _dlt_block_log.head_block_num())
                                             ("lib", dpo.last_irreversible_block_num));
                                    }
                                }
                                break;
                            }
                            _dlt_block_log.append(block->data);
                            dlt_head_num++;
                            wrote_any = true;
                        }

                        if (wrote_any) {
                            _dlt_gap_logged = false;
                            _dlt_block_log.flush();
                        }
                    }

                    // Deferred: the rewrite runs once the chainbase write lock is released.
                    schedule_dlt_block_log_truncation();
                }

                //modify dpo after block log commit
                if (new_last_irreversible_block_num == dpo.last_irreversible_block_num) {
                    modify(dpo, [&](dynamic_global_property_object &_dpo) {
                        if (!_dlt_mode) {
                            auto irreversible_block = _block_log.read_block_by_num(_dpo.last_irreversible_block_num);
                            if (!irreversible_block.valid()) {
                                auto fork_block = _fork_db.fetch_block_on_main_branch_by_number(_dpo.last_irreversible_block_num);
                                if (fork_block) {
                                    irreversible_block = fork_block->data;
                                }
                            }
                            if (irreversible_block.valid()) {
                                _dpo.last_irreversible_block_id = irreversible_block->id();
                                _dpo.last_irreversible_block_ref_num = _dpo.last_irreversible_block_num & 0xFFFF;
                                _dpo.last_irreversible_block_ref_prefix= _dpo.last_irreversible_block_id._hash[1];
                            }
                        } else if (_dlt_block_log_max_blocks > 0) {
                            auto irreversible_block = _dlt_block_log.read_block_by_num(_dpo.last_irreversible_block_num);
                            if (!irreversible_block.valid()) {
                                auto fork_block = _fork_db.fetch_block_on_main_branch_by_number(_dpo.last_irreversible_block_num);
                                if (fork_block) {
                                    irreversible_block = fork_block->data;
                                }
                            }
                            if (irreversible_block.valid()) {
                                _dpo.last_irreversible_block_id = irreversible_block->id();
                                _dpo.last_irreversible_block_ref_num = _dpo.last_irreversible_block_num & 0xFFFF;
                                _dpo.last_irreversible_block_ref_prefix= _dpo.last_irreversible_block_id._hash[1];
                            }
                        }
                    });
                }

                if (_debug_block_production) ilog("DEBUG_CRASH: fork_db set_max_size=${s}", ("s", dpo.head_block_number - dpo.last_irreversible_block_num + 1));
                // fork_db may be ahead of applied state after linking a deferred batch.
                // Its pruning window is measured from ITS head, so retain through
                // our LIB rather than pruning still-needed ancestors during catchup.
                _fork_db.set_max_size(
                    std::max(dpo.head_block_number,
                             _fork_db.head() ? _fork_db.head()->num : uint32_t(0)) -
                    dpo.last_irreversible_block_num + 1);
                if (_debug_block_production) ilog("DEBUG_CRASH: update_last_irreversible_block done");
            } FC_CAPTURE_AND_RETHROW()
        }

        void database::clear_expired_transactions() {
            //Look for expired transactions in the deduplication list, and remove them.
            //Transactions must have expired by at least two forking windows in order to be removed.
            auto &transaction_idx = get_index<transaction_index>();
            const auto &dedupe_index = transaction_idx.indices().get<by_expiration>();
            while ((!dedupe_index.empty()) &&
                   (head_block_time() > dedupe_index.begin()->expiration)) {
                remove(*dedupe_index.begin());
            }
        }

        void database::clear_expired_delegations() {
            auto now = head_block_time();
            const auto& delegations_by_exp = get_index<vesting_delegation_expiration_index, by_expiration>();
            auto itr = delegations_by_exp.begin();
            while (itr != delegations_by_exp.end() && itr->expiration < now) {
                modify(get_account(itr->delegator), [&](account_object& a) {
                    a.delegated_vesting_shares -= itr->vesting_shares;
                    if(has_hardfork(CHAIN_HARDFORK_10)){
                        shares_sender_recalc_energy(a,itr->vesting_shares);
                    }
                });
                push_virtual_operation(return_vesting_delegation_operation(itr->delegator, itr->vesting_shares));
                remove(*itr);
                itr = delegations_by_exp.begin();
            }
        }

        void database::clear_used_invites() {
            fc::time_point_sec remove_time = head_block_time() - CHAIN_CLEAR_USED_INVITE_DELAY;
            const auto& invites_idx = get_index<invite_index, by_status>();
            auto itr = invites_idx.lower_bound(1);
            while (itr != invites_idx.end() && itr->status != 0){
                const auto &cur_invite = *itr;
                ++itr;
                if(remove_time > cur_invite.claim_time){
                    remove(cur_invite);
                }
            }
        }

        void database::clear_closed_committee_requests() {
            fc::time_point_sec remove_time = head_block_time() - CHAIN_CLEAR_CLOSED_COMMITTEE_REQUEST_DELAY;
            const auto& requests_idx = get_index<committee_request_index, by_status>();
            auto itr = requests_idx.lower_bound(1);
            while (itr != requests_idx.end() && itr->status != 0){
                const auto &cur_request = *itr;
                ++itr;
                if(4 != cur_request.status){
                    if(5 != cur_request.status){
                        if(remove_time > cur_request.conclusion_time){
                            const auto& votes_idx = get_index<committee_vote_index>().indices().get<by_request_id>();
                            auto votes_itr = votes_idx.lower_bound(cur_request.request_id);
                            while(votes_itr != votes_idx.end() &&
                                   votes_itr->request_id == cur_request.request_id) {
                                const auto &cur_vote = *votes_itr;
                                ++votes_itr;
                                remove(cur_vote);
                            }
                            remove(cur_request);
                        }
                    }
                }
            }
        }

        void database::adjust_balance(const account_object &a, const asset &delta) {
            modify(a, [&](account_object &acnt) {
                switch (delta.symbol) {
                    case TOKEN_SYMBOL:
                        acnt.balance += delta;
                        break;
                    default:
                        FC_ASSERT(false, "invalid symbol");
                }
            });
        }


        void database::burn_asset(const asset &delta) {
            const auto &props = get_dynamic_global_properties();
            modify(props, [&](dynamic_global_property_object &props) {
                switch (delta.symbol) {
                    case TOKEN_SYMBOL: {
                        props.current_supply += delta;
                        assert(props.current_supply.amount.value >= 0);
                        break;
                    }
                    default:
                        FC_ASSERT(false, "invalid symbol");
                }
            });
        }


        asset database::get_balance(const account_object &a, asset_symbol_type symbol) const {
            switch (symbol) {
                case TOKEN_SYMBOL:
                    return a.balance;
                default:
                    FC_ASSERT(false, "invalid symbol");
            }
        }


        // NOTE: init_hardforks / reset_virtual_schedule_time / process_hardforks /
        //       has_hardfork / set_hardfork / apply_hardfork were moved to
        //       database_hardfork.cpp to shrink this translation unit.

} } //graphene::chain
